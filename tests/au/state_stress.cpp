// Regression test for issue #259: NAM crashed Logic when presets were changed
// or saved while the plugin was processing audio.
//
// This program uses the plugin from two threads at once: an audio thread keeps
// processing audio while the main thread loads and saves presets. If loading a
// preset frees something the audio thread is still using (fixed in #298),
// the program crashes and the CI step fails.

#include <AudioToolbox/AudioToolbox.h>
#include <CoreFoundation/CoreFoundation.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

constexpr double kSampleRate = 48000.0;
constexpr UInt32 kBlockSize = 512;
constexpr UInt32 kNumChannels = 2;
constexpr double kTestSeconds = 20.0;

std::atomic<bool> gStop{false};
std::atomic<uint64_t> gBlocks{0};
std::atomic<uint64_t> gRenderErrors{0};

// Errors

void Require(bool ok, const char* message)
{
  if (!ok)
  {
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::fflush(nullptr);
    std::_Exit(1);
  }
}

void RequireNoError(OSStatus status, const char* what)
{
  if (status != noErr)
    std::fprintf(stderr, "OSStatus %d\n", (int)status);
  Require(status == noErr, what);
}

// Plugin state

struct PluginState
{
  std::string header, version, modelPath, cabPath;
  std::vector<uint8_t> params; // The remainder of the state string.
};

std::string ReadString(const std::vector<uint8_t>& bytes, size_t& pos)
{
  int32_t length = 0;
  Require(pos + sizeof(length) <= bytes.size(), "saved state is short");
  std::memcpy(&length, bytes.data() + pos, sizeof(length));
  pos += sizeof(length);
  Require(length >= 0 && pos + length <= bytes.size(), "saved state is short");
  std::string s(reinterpret_cast<const char*>(bytes.data() + pos), length);
  pos += length;
  return s;
}

void WriteString(std::vector<uint8_t>& bytes, const std::string& s)
{
  const int32_t length = (int32_t)s.size();
  const auto* p = reinterpret_cast<const uint8_t*>(&length);
  bytes.insert(bytes.end(), p, p + sizeof(length));
  bytes.insert(bytes.end(), s.begin(), s.end());
}

PluginState ParseState(const std::vector<uint8_t>& bytes)
{
  size_t pos = 0;
  PluginState state;
  state.header = ReadString(bytes, pos);
  Require(state.header == "###NeuralAmpModeler###", "unexpected header in saved state");
  state.version = ReadString(bytes, pos);
  state.modelPath = ReadString(bytes, pos);
  state.cabPath = ReadString(bytes, pos);
  state.params.assign(bytes.begin() + pos, bytes.end());
  return state;
}

std::vector<uint8_t> SerializeState(const PluginState& state)
{
  std::vector<uint8_t> bytes;
  WriteString(bytes, state.header);
  WriteString(bytes, state.version);
  WriteString(bytes, state.modelPath);
  WriteString(bytes, state.cabPath);
  bytes.insert(bytes.end(), state.params.begin(), state.params.end());
  return bytes;
}

// Presets

CFDictionaryRef SavePreset(AudioUnit unit)
{
  CFPropertyListRef preset = nullptr;
  UInt32 size = sizeof(preset);
  RequireNoError(AudioUnitGetProperty(unit, kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, 0, &preset, &size),
                 "saving a preset");
  Require(preset != nullptr && CFGetTypeID(preset) == CFDictionaryGetTypeID(), "saved preset is not a dictionary");
  return (CFDictionaryRef)preset;
}

void LoadPreset(AudioUnit unit, CFDictionaryRef preset)
{
  RequireNoError(
    AudioUnitSetProperty(unit, kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, 0, &preset, sizeof(preset)),
    "loading a preset");
}

CFDictionaryRef MakePreset(CFDictionaryRef saved, const std::string& modelPath, const std::string& cabPath)
{
  const void* value = CFDictionaryGetValue(saved, CFSTR(kAUPresetDataKey));
  Require(value != nullptr && CFGetTypeID(value) == CFDataGetTypeID(), "saved preset has no plugin data");
  CFDataRef data = (CFDataRef)value;
  const UInt8* p = CFDataGetBytePtr(data);
  PluginState state = ParseState(std::vector<uint8_t>(p, p + CFDataGetLength(data)));

  state.modelPath = modelPath;
  state.cabPath = cabPath;
  const std::vector<uint8_t> bytes = SerializeState(state);

  CFMutableDictionaryRef preset = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, saved);
  CFDataRef newData = CFDataCreate(kCFAllocatorDefault, bytes.data(), (CFIndex)bytes.size());
  CFDictionarySetValue(preset, CFSTR(kAUPresetDataKey), newData);
  CFRelease(newData);
  return preset;
}

// Audio

// Creates input for the plugin: a 110Hz sine wave (a guitar's open A string)
OSStatus MakeInput(void* phasePointer, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32, UInt32 numFrames,
                   AudioBufferList* buffers)
{
  double& phase = *static_cast<double*>(phasePointer);
  const double step = 2.0 * M_PI * 110.0 / kSampleRate;
  for (UInt32 i = 0; i < numFrames; i++, phase += step)
    for (UInt32 c = 0; c < buffers->mNumberBuffers; c++)
      static_cast<Float32*>(buffers->mBuffers[c].mData)[i] = (Float32)(0.3 * std::sin(phase));
  return noErr;
}

void AudioThread(AudioUnit unit)
{
  std::vector<Float32> left(kBlockSize), right(kBlockSize);
  struct
  {
    UInt32 mNumberBuffers;
    AudioBuffer mBuffers[kNumChannels];
  } buffers;
  AudioTimeStamp time{};
  time.mFlags = kAudioTimeStampSampleTimeValid;

  while (!gStop)
  {
    buffers.mNumberBuffers = kNumChannels;
    buffers.mBuffers[0] = {1, UInt32(kBlockSize * sizeof(Float32)), left.data()};
    buffers.mBuffers[1] = {1, UInt32(kBlockSize * sizeof(Float32)), right.data()};

    AudioUnitRenderActionFlags flags = 0;
    if (AudioUnitRender(unit, &flags, &time, 0, kBlockSize, (AudioBufferList*)&buffers) == noErr)
      gBlocks++;
    else
      gRenderErrors++;
    time.mSampleTime += kBlockSize;
  }
}

AudioUnit OpenPlugin(double* phase)
{
  AudioComponentDescription description{kAudioUnitType_Effect, '1YEo', 'SDAa', 0, 0};
  AudioComponent component = AudioComponentFindNext(nullptr, &description);
  Require(component != nullptr, "NAM AU (aufx 1YEo SDAa) not found");
  AudioUnit unit = nullptr;
  RequireNoError(AudioComponentInstanceNew(component, &unit), "opening the plugin");

  // Start from the plugin's default audio format: 32-bit float, one buffer per channel
  AudioStreamBasicDescription format{};
  UInt32 size = sizeof(format);
  RequireNoError(AudioUnitGetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 0, &format, &size),
                 "reading the audio format");
  format.mSampleRate = kSampleRate;
  format.mChannelsPerFrame = kNumChannels;
  RequireNoError(
    AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &format, sizeof(format)),
    "setting the input format");
  RequireNoError(
    AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 0, &format, sizeof(format)),
    "setting the output format");

  UInt32 maxFrames = kBlockSize;
  RequireNoError(AudioUnitSetProperty(unit, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0,
                                      &maxFrames, sizeof(maxFrames)),
                 "setting the block size");

  AURenderCallbackStruct input{MakeInput, phase};
  RequireNoError(
    AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &input, sizeof(input)),
    "connecting the input");

  RequireNoError(AudioUnitInitialize(unit), "initializing the plugin");
  return unit;
}

// Main

int main(int argc, char** argv)
{
  Require(argc == 4, "usage: state_stress <model-a.nam> <model-b.nam> <cab.nam>");

  double phase = 0.0;
  AudioUnit unit = OpenPlugin(&phase);

  CFDictionaryRef initial = SavePreset(unit);
  CFDictionaryRef presets[2] = {MakePreset(initial, argv[1], argv[3]), MakePreset(initial, argv[2], "")};

  // Audio Thread
  std::thread audio(AudioThread, unit);

  // Main Thread
  int loads = 0;
  const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(kTestSeconds);
  while (std::chrono::steady_clock::now() < end)
  {
    LoadPreset(unit, presets[loads % 2]);
    loads++;
    CFRelease(SavePreset(unit));
  }

  gStop = true;
  audio.join();

  std::printf("%d presets loaded and saved, %llu blocks processed\n", loads, (unsigned long long)gBlocks.load());
  Require(gRenderErrors == 0, "processing audio returned an error");
  Require(gBlocks > 0, "no audio was processed");

  for (CFDictionaryRef preset : presets)
    CFRelease(preset);
  CFRelease(initial);
  AudioUnitUninitialize(unit);
  AudioComponentInstanceDispose(unit);
  std::printf("AU STATE STRESS TEST PASSED\n");
  return 0;
}
