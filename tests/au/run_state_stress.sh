#!/usr/bin/env bash
# Builds and runs the AU state stress test (issue #259) against the installed
# NeuralAmpModeler.component.
#
# Usage: tests/au/run_state_stress.sh
# Set OUT_DIR to choose where the test program is built.

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT_DIR="${OUT_DIR:-$ROOT/build-au-tests}"
MODELS="$ROOT/NeuralAmpModelerCore/example_models"

mkdir -p "$OUT_DIR"
clang++ -std=c++17 -O2 -g -Wall \
  "$ROOT/tests/au/state_stress.cpp" \
  -framework AudioToolbox -framework CoreFoundation \
  -o "$OUT_DIR/state_stress"

# Fill freed memory with 0x55 so any code that tries to read freed memory gets
# deterministic invalid data.
export MallocScribble=1

set +e
"$OUT_DIR/state_stress" \
  "$MODELS/wavenet_a1_standard.nam" \
  "$MODELS/wavenet.nam" \
  "$MODELS/lstm.nam"
status=$?
set -e

if (( status == 139 )); then
  echo "::error::AU state stress test crashed (segmentation fault): the plugin may have accessed freed memory (potential #259 bug)."
elif (( status > 128 )); then
  echo "::error::AU state stress test crashed (signal $((status - 128)))"
elif (( status != 0 )); then
  echo "::error::AU state stress test failed (exit code $status)"
fi
exit "$status"
