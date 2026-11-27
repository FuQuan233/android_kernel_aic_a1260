#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu

case "$#" in
	4|6) ;;
	*)
		echo "Usage: sh $0 KERNEL_BUILD_DIR INIT FSTAB E2FSCK [ARM_BUSYBOX ADB_PUBLIC_KEYS]" >&2
		exit 2
		;;
esac

build=$(realpath "$1")
init=$(realpath "$2")
fstab=$(realpath "$3")
e2fsck=$(realpath "$4")
source=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cat >"$tmp/initramfs.list" <<EOF
dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
dir /proc 0555 0 0
dir /sys 0555 0 0
dir /mnt 0755 0 0
dir /system 0755 0 0
dir /system/bin 0755 0 0
dir /debug_ramdisk 0755 0 0
dir /second_stage_resources 0755 0 0
file /system/bin/e2fsck $e2fsck 0755 0 0
file /fstab.mt6572 $fstab 0644 0 0
EOF

if [ "$#" = 6 ]; then
	busybox=$(realpath "$5")
	pubkey=$(realpath "$6")
	cat >>"$tmp/initramfs.list" <<EOF
dir /userdata 0700 0 0
dir /bin 0755 0 0
file /bin/busybox $busybox 0755 0 0
slink /bin/sh busybox 0777 0 0
file /adbkey.pub $pubkey 0600 0 0
file /init $source/init-android 0755 0 0
file /init.android $init 0755 0 0
EOF
else
	echo "file /init $init 0755 0 0" >>"$tmp/initramfs.list"
fi

"$build/usr/gen_init_cpio" -t 0 "$tmp/initramfs.list" >"$tmp/initramfs.cpio"
xz --check=crc32 --arm --lzma2=preset=9,dict=4MiB \
	<"$tmp/initramfs.cpio" >"$tmp/ramdisk.xz"
sh "$source/pack.sh" "$build" --android "$tmp/ramdisk.xz"
