#!/bin/bash
# Build the Z1 r4p0 compatibility libraries against Android's ARMv7 NDK.
set -euo pipefail
if [[ $# != 2 ]]; then
    echo "usage: $0 ANDROID_TREE STAGED_VENDOR_LIB_DIR" >&2
    exit 2
fi

android=$(realpath "$1")
staging=$(realpath "$2")
source_dir=$(cd -- "$(dirname -- "$0")" && pwd)
kernel_dir=$(cd -- "$source_dir/../../.." && pwd)
sysroot=$android/out/soong/ndk/sysroot
clang=$android/prebuilts/clang/host/linux-x86/clang-r547379/bin/clang
cflags=(--target=armv7a-linux-androideabi30 --sysroot="$sysroot" -O2 -Wall -Wextra
        -Werror -nostdlib -shared -fPIC -L"$sysroot/usr/lib/arm-linux-androideabi/30")

"$clang" "${cflags[@]}" \
    -I"$kernel_dir/drivers/gpu/arm/mali-utgard/include/linux/mali" \
    "$source_dir/z1-mali-r4-compat.c" "$source_dir/z1-gralloc-r4.c" \
    -lc -ldl -llog -Wl,-soname,libz1_r4_compat.so -o "$staging/libz1_r4_compat.so"
"$clang" "${cflags[@]}" "$source_dir/z1-egl-window.c" -L"$staging" -l:libz1_r4_Mali.so \
    -lc -ldl -llog -Wl,-soname,libz1_r4_window.so -o "$staging/libz1_r4_window.so"
