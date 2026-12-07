#!/bin/sh
# Pure ImGui rendering/interaction regression. No Android runtime or display server needed.
# Run from anywhere. Build outputs stay in the mounted project.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project=$(CDPATH= cd -- "$here/../../../.." && pwd)
cpp="$project/app/src/main/cpp"
out="${AIMBUDDY_UI_TEST_OUT:-$project/app/build/origin-ui-tests}"
mkdir -p "$out/tmp" "$out/objects"
export TMPDIR="$out/tmp"
for unit in imgui imgui_draw imgui_widgets imgui_tables; do
    ${CXX:-c++} -std=c++17 -O1 -g -DIMGUI_ENABLE_TEST_ENGINE ${CXXFLAGS:-} -I"$cpp" \
        -c "$cpp/imgui/$unit.cpp" -o "$out/objects/$unit.o"
done
${CXX:-c++} -std=c++17 -O1 -g -pthread -DIMGUI_ENABLE_TEST_ENGINE ${CXXFLAGS:-} -I"$cpp" \
    "$here/origin_menu_smoke.cpp" "$cpp/renderer/origin_menu.cpp" \
    "$cpp/renderer/menu_widgets.cpp" "$cpp/settings/settings_store.cpp" "$out/objects/"*.o \
    -o "$out/origin_ui_tests"
cd "$project"
${TEST_RUNNER:-} "$out/origin_ui_tests"