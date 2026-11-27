#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu

case "$#" in
	2) image=boot-jiabo-z1-cdc.img ;;
	3)
		if [ "$2" != --android ]; then
			exit 2
		fi
		image=boot-jiabo-z1-android17.img
		;;
	*)
		echo "Usage: sh $0 KERNEL_BUILD_DIR STATIC_ARM_BUSYBOX" >&2
		echo "       sh $0 KERNEL_BUILD_DIR --android RAMDISK" >&2
		exit 2
		;;
esac

build=$(realpath "$1")
source=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

if [ "$#" = 3 ]; then
	cp -- "$3" "$tmp/ramdisk"
else
	busybox=$(realpath "$2")
	cat >"$tmp/initramfs.list" <<EOF
dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
dir /proc 0555 0 0
dir /sys 0555 0 0
dir /bin 0755 0 0
file /init $source/init 0755 0 0
file /bin/busybox $busybox 0755 0 0
slink /bin/sh busybox 0777 0 0
slink /bin/dmesg busybox 0777 0 0
EOF
	"$build/usr/gen_init_cpio" -t 0 "$tmp/initramfs.list" >"$tmp/initramfs.cpio"
	gzip -n -9 <"$tmp/initramfs.cpio" >"$tmp/ramdisk"
fi

# LK expects a 512-byte MediaTek header on each Android boot v0 payload.
python3 - "$build" "$tmp" <<'PY'
import pathlib
import struct
import sys

build, tmp = map(pathlib.Path, sys.argv[1:])
boot = build / "arch/arm/boot"
kernel = (boot / "zImage").read_bytes()
dtb = (boot / "dts/mediatek/mt6572-jiabo-z1.dtb").read_bytes()

if kernel[0x24:0x28] != bytes.fromhex("18286f01") or dtb[:4] != bytes.fromhex("d00dfeed"):
    raise SystemExit("Expected ARM zImage and a DTB")

for name, payload in ((b"KERNEL", kernel + dtb),
                      (b"ROOTFS", (tmp / "ramdisk").read_bytes())):
    header = struct.pack("<II32s", 0x58881688, len(payload), name)
    (tmp / name.decode().lower()).write_bytes(header.ljust(512, b"\xff") + payload)
PY

mkbootimg --header_version 0 --base 0x10000000 --pagesize 2048 \
	--kernel_offset 0x00008000 --ramdisk_offset 0x01000000 \
	--second_offset 0x00f00000 --tags_offset 0x00000100 \
	--kernel "$tmp/kernel" --ramdisk "$tmp/rootfs" -o "$tmp/boot.img"

size=$(wc -c <"$tmp/boot.img")
if [ "$size" -gt 6291456 ]; then
	echo "Image is $size bytes. Z1 boot/recovery can hold only 6291456 bytes." >&2
	exit 1
fi
install -m 0644 "$tmp/boot.img" "$build/$image"
echo "$build/$image ($size bytes)"
