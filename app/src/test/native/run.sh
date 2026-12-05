#!/bin/sh
# Builds and runs the pure C++ core tests on the development machine.
#
# Usage: app/src/test/native/run.sh
# Set CXX to pick a compiler (for example CXX="clang++") and CXXFLAGS for extra flags.
set -e
here=$(cd "$(dirname "$0")" && pwd)
core="$here/../../main/cpp/core"
settings="$here/../../main/cpp/settings"
capture="$here/../../main/cpp/capture"
out="${TMPDIR:-/tmp}/aimbuddy-core-tests"
mkdir -p "$out"
# detector/detector.cpp is compiled too, and it is the only part of the detector that the tests need: the shared
# half of every format — how a picture is read, how an answer is decoded — with no native library behind it. The
# concrete detectors (ncnn, LiteRT) and the factory that names them are app-only, and are not linked here.
${CXX:-c++} -std=c++17 -O2 -g -Wall -Wextra -Werror -pthread ${CXXFLAGS:-} \
  -I"$here" -I"$here/android_shim" -I"$core/.." -I"$here/../../main/cpp" \
  "$here/main.cpp" "$here"/*_test.cpp "$core"/*.cpp "$settings"/*.cpp \
  "$capture/screen_source.cpp" "$capture/root_capture_client.cpp" \
  "$here/../../main/cpp/detector/detector.cpp" "$here/host_stubs.cpp" \
  -o "$out/core_tests"
"$out/core_tests"
