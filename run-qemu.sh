#!/bin/bash
# 在 QEMU virt 机器上启动内核并跑 hello.ko 测试
#
#   ./run-qemu.sh                         正常启动，自动测试后关机
#   DEBUG=1 ./run-qemu.sh                 带 gdbserver(-s)，并让 init 等 60s 方便调试
#   DEBUG=1 STOP=1 ./run-qemu.sh          额外 -S，从第一条指令开始停住（配合 gdb -x debug.gdb）
#   EXTRA_APPEND="hello_shell=1" ./run-qemu.sh   测试完进入交互 shell
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
KDIR=${KDIR:-/home/lqc/share/linux-6.12.118}
QEMU=${QEMU:-$HOME/.local/bin/qemu-system-aarch64}
IMAGE=${IMAGE:-$KDIR/arch/arm64/boot/Image}
INITRD=${INITRD:-$HERE/initramfs.cpio.gz}
MEM=${MEM:-1024}

APPEND="console=ttyAMA0 rdinit=/init loglevel=7"
if [ "${EXTRA_APPEND:-}" != "" ]; then
	APPEND="$APPEND $EXTRA_APPEND"
fi

DEBUG_ARGS=()
if [ "${DEBUG:-0}" = "1" ]; then
	APPEND="$APPEND hello_dbg=1 nokaslr hello_dbg_wait=${DBG_WAIT:-60}"
	DEBUG_ARGS+=(-s)
	if [ "${STOP:-0}" = "1" ]; then
		DEBUG_ARGS+=(-S)
	fi
fi

echo "QEMU: $QEMU"
echo "KERNEL: $IMAGE"
echo "INITRD: $INITRD"
echo "APPEND: $APPEND ${DEBUG_ARGS[*]:-}"

exec "$QEMU" \
	-M virt -cpu max -smp 2 -m "$MEM" \
	-nographic -no-reboot -nic none \
	-kernel "$IMAGE" -initrd "$INITRD" \
	-append "$APPEND" \
	"${DEBUG_ARGS[@]}"
