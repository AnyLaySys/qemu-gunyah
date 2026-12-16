#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD="$ROOT/build"

: "${GH_SDK_VER:=10.0.26100.0}"
: "${GH_MSVC_VER:=14.52.37025}"
: "${GH_MSVC_ROOT:=/mnt/c/Program Files/Microsoft Visual Studio/18/Insiders/VC/Tools/MSVC/$GH_MSVC_VER}"
: "${GH_SDK_INC:=/mnt/c/Program Files (x86)/Windows Kits/10/Include/$GH_SDK_VER}"
: "${GH_SDK_LIB:=/mnt/c/Program Files (x86)/Windows Kits/10/Lib/$GH_SDK_VER}"
: "${GH_VK_INC:=/mnt/c/DESIGN/WoA/out/mesa/source/include}"

CLANG="${CLANG:-clang}"
DRIVER_SRC="${GH_DRIVER_SRC:-/mnt/c/DESIGN/WoA/src/qcom-gh}"
LINK="$GH_MSVC_ROOT/bin/Hostx64/arm64/link.exe"

CFLAGS=(--target=aarch64-pc-windows-msvc -O2
  -D_WIN64 -D_ARM64_ -D_UNICODE -D_CRT_SECURE_NO_WARNINGS
  -I"$DRIVER_SRC" -I"$GH_VK_INC"
  -isystem "$GH_MSVC_ROOT/include" -isystem "$GH_SDK_INC/ucrt"
  -isystem "$GH_SDK_INC/um" -isystem "$GH_SDK_INC/shared")

die() { printf 'build.sh: %s\n' "$*" >&2; exit 1; }

[ "$#" -eq 0 ] || die "usage: ./build.sh"
[ -x "$LINK" ] || die "ARM64 linker not found at $LINK"
[ -f "$DRIVER_SRC/gh_abi.h" ] || die "Gunyah ABI header not found under $DRIVER_SRC"
command -v "$CLANG" >/dev/null || die "clang not found"

mkdir -p "$BUILD"
objects=()
for src in main.c virtio.c virtio-blk.c virtio-net.c virtio-snd.c virtio-gpu.c virtio-vsock.c display.c \
           display-d3d11.cpp virgl-d3d11.cpp virgl-tgsi.cpp; do
  obj="$BUILD/${src%.*}.obj"
  extra_flags=()
  if [[ $src == *.cpp ]]; then
    extra_flags=(-std=c++17 -isystem "$GH_SDK_INC/winrt")
  fi
  printf '  CC   vmm/%s\n' "$src"
  "$CLANG" "${CFLAGS[@]}" "${extra_flags[@]}" -c "$ROOT/vmm/$src" -o "$obj"
  objects+=("$(wslpath -w "$obj")")
done

printf '  LD   qemu-system-aarch64.exe\n'
"$LINK" /nologo /machine:arm64 /subsystem:console /nodefaultlib \
  /out:"$(wslpath -w "$BUILD/qemu-system-aarch64.exe")" "${objects[@]}" \
  "$(wslpath -w "$GH_SDK_LIB/ucrt/arm64/ucrt.lib")" \
  "$(wslpath -w "$GH_SDK_LIB/um/arm64/kernel32.lib")" \
  "$(wslpath -w "$GH_SDK_LIB/um/arm64/advapi32.lib")" \
  "$(wslpath -w "$GH_SDK_LIB/um/arm64/winmm.lib")" \
  "$(wslpath -w "$GH_SDK_LIB/um/arm64/ws2_32.lib")" \
  "$(wslpath -w "$GH_SDK_LIB/um/arm64/virtdisk.lib")" \
  "$(wslpath -w "$GH_SDK_LIB/um/arm64/user32.lib")" \
  "$(wslpath -w "$GH_SDK_LIB/um/arm64/d3d11.lib")" \
  "$(wslpath -w "$GH_SDK_LIB/um/arm64/d3dcompiler.lib")" \
  "$(wslpath -w "$GH_SDK_LIB/um/arm64/dcomp.lib")" \
  "$(wslpath -w "$GH_SDK_LIB/um/arm64/gdi32.lib")" \
  "$(wslpath -w "$GH_MSVC_ROOT/lib/arm64/libcmt.lib")" \
  "$(wslpath -w "$GH_MSVC_ROOT/lib/arm64/libvcruntime.lib")"
