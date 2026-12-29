#!/bin/sh
# Assembles the generic setup kit (run on Linux with mingw-w64 posix). NOT YET RUN: check it on first use.
#   BW   MinGW build of the runtime (ps2_runtime and ps2EntryRunner, PS2X_ENABLE_VULKAN_GS=ON)
#   RW   MinGW build of ps2_recomp and ps2_analyzer
#   SDL  SDL3 for MinGW (lib/libSDL3.a, share/licenses)
# Use: BW=... RW=... SDL=... sh setup/make_kit.sh <out folder>
set -e
: "${BW:?}" "${RW:?}" "${SDL:?}" "${1:?out folder}"
OUT="$1"; K="$OUT/kit"; HERE=$(cd "$(dirname "$0")" && pwd); SRC=$(dirname "$HERE")
CXX=x86_64-w64-mingw32-g++-posix
rm -rf "$K"; mkdir -p "$K/tools" "$K/licenses" "$OUT/profiles" \
  "$K/include/runtime" "$K/include/kernel" "$K/include/raylib" "$K/include/glfw" "$K/include/iop"
cp "$RW/ps2xAnalyzer/ps2_analyzer.exe" "$RW/ps2xRecomp/ps2_recomp.exe" "$K/tools/"
x86_64-w64-mingw32-strip "$K/tools/"*.exe
headers() { (cd "$1" && find . \( -name '*.h' -o -name '*.hpp' -o -name '*.inl' -o -name '*.inc' \) -exec cp --parents {} "$2" \;); }
OUTABS=$(cd "$OUT" && pwd); I="$OUTABS/kit/include"
headers "$SRC/ps2xRuntime/include" "$I/runtime"
headers "$SRC/ps2xRuntime/src/lib/Kernel" "$I/kernel"
headers "$BW/_deps/raylib-src/src" "$I/raylib"
headers "$BW/_deps/raylib-src/src/external/glfw/include" "$I/glfw"
headers "$SRC/ps2xIOP/include" "$I/iop"
# what the profile's own menu and notices use
cp "$BW/_deps/imgui-src/imgui.h" "$BW/_deps/imgui-src/imconfig.h" "$I/runtime/"
mkdir -p "$I/runtime/host"
cp "$SRC/ps2xRuntime/src/lib/host/host_overlay.h" "$I/runtime/host/"

L=$(mktemp -d)
# the two runner objects that do not depend on the game
F="-O2 -w -std=gnu++20 -msse4.1 -Wa,-mbig-obj -DNDEBUG -DPLATFORM_DESKTOP -DGRAPHICS_API_OPENGL_33 -DPS2X_ENABLE_IOP_RPC_TRACE=1 -DPS2_RUNTIME_LOGS=1 -DPS2X_ENABLE_DEBUG_UI=1"
INC="-I$I/runtime -I$I/kernel -I$I/raylib -I$I/glfw -I$I/iop -I$BW/_deps/rlimgui-src -I$BW/_deps/imgui-src"
$CXX $F $INC -c "$SRC/ps2xRuntime/src/main.cpp" -o "$L/main.o"
$CXX $F $INC -c "$SRC/ps2xRuntime/src/lib/ps2_debug_panel.cpp" -o "$L/ps2_debug_panel.o"
find_lib() { p=$(find "$BW" -name "$1" | head -1); [ -n "$p" ] || { echo "missing $1" >&2; exit 1; }; cp "$p" "$L/"; }
LIBS="libps2_runtime.a librlImGui.a libimgui.a libraylib.a libparallel-gs.a libgranite-vulkan.a libgranite-volk.a libgranite-util.a libgranite-math.a libps2_state_zstd.a libps2_iop.a"
for a in $LIBS; do find_lib "$a"; done
cp "$SDL/lib/libSDL3.a" "$L/"
x86_64-w64-mingw32-strip -g "$L/"*.a "$L/"*.o
# same order as the link line of ps2EntryRunner
{
  printf '%s\n' main.o ps2_debug_panel.o libps2_runtime.a librlImGui.a libimgui.a libraylib.a libSDL3.a \
    -lm -lkernel32 -luser32 -lgdi32 -limm32 -lole32 -loleaut32 -lversion -luuid -ladvapi32 -lsetupapi -lshell32 -ldinput8 \
    libparallel-gs.a libgranite-vulkan.a libgranite-volk.a libgranite-util.a libgranite-math.a libps2_state_zstd.a \
    libps2_iop.a libraylib.a -lopengl32 -lglu32 -lwinmm -lkernel32 -luser32 -lgdi32 -lwinspool -lshell32 -lole32 \
    -loleaut32 -luuid -lcomdlg32 -ladvapi32
} > "$L/order.txt"
(cd "$L" && zip -q -9 -r "$OUTABS/kit/lib.zip" .)
rm -rf "$L"

cp "$SRC/LICENSE" "$K/licenses/ps2recomp-GPL.txt"
cp "$SRC/ps2xRuntime/src/lib/host/Inter-LICENSE.txt" "$K/licenses/Inter.txt"
cp "$BW/_deps/raylib-src/LICENSE" "$K/licenses/raylib.txt"
find "$SDL/share/licenses" -type f -exec cp {} "$K/licenses/SDL3.txt" \;
cp "$HERE/GUIDE.md" "$OUT/GUIDE.md"
sh "$HERE/build_setup.sh" "$OUTABS/PS2RecompPlus-Setup.exe"
