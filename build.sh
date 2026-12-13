#!/bin/bash
# 编译 hello.ko 并打包一个最小 initramfs（内置静态 busybox）
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
KDIR=${KDIR:-/home/lqc/share/linux-6.12.118}
ROOT="$HERE/initramfs-root"

echo ">>> building hello.ko against $KDIR"
make -C "$KDIR" M="$HERE" modules

echo ">>> building libHello.a, hello_app and hellod"
CC=${CC:-gcc}
AR=${AR:-ar}

$CC -static -O2 -Wall -Wextra -I"$HERE" \
	-c "$HERE/hello_lib.c" -o "$HERE/hello_lib.o"
$AR rcs "$HERE/libHello.a" "$HERE/hello_lib.o"
$CC -static -O2 -Wall -Wextra -I"$HERE" \
	"$HERE/hello_app.c" -L"$HERE" -lHello -o "$HERE/hello_app"
$CC -static -O2 -Wall -Wextra -I"$HERE" \
	"$HERE/hellod.c" -L"$HERE" -lHello -o "$HERE/hellod"

echo ">>> building initramfs"
rm -rf "$ROOT"
mkdir -p "$ROOT"/bin "$ROOT"/dev "$ROOT"/proc "$ROOT"/sys "$ROOT"/tmp

install -m 0755 /usr/bin/busybox "$ROOT/bin/busybox"
for applet in sh mount umount cat echo grep insmod rmmod ls dmesg \
	      poweroff sleep tail head mknod kill killall pidof; do
	ln -sf busybox "$ROOT/bin/$applet"
done

install -m 0644 "$HERE/hello.ko" "$ROOT/hello.ko"
install -m 0755 "$HERE/hello_app" "$ROOT/hello_app"
install -m 0755 "$HERE/hellod" "$ROOT/hellod"
install -m 0644 "$HERE/libHello.a" "$ROOT/libHello.a"
install -m 0755 "$HERE/init" "$ROOT/init"

(cd "$ROOT" && find . -print0 | cpio --null -o -H newc 2>/dev/null \
	| gzip -9) > "$HERE/initramfs.cpio.gz"

echo ">>> done: $HERE/initramfs.cpio.gz ($(du -h "$HERE/initramfs.cpio.gz" | cut -f1))"
