#!/bin/bash
# 在 QEMU 里启动 MSDOS-ARM
set -e
cd "$(dirname "$0")"
ELF=${KERNEL:-build/msdos-arm.elf}
IMG=${DISK:-img/c.img}

[ -f "$ELF" ] || { echo "缺少 $ELF，先运行 ./build.sh"; exit 1; }
[ -f "$IMG" ] || { echo "缺少 $IMG，先运行 ./build.sh"; exit 1; }

echo "启动 MSDOS-ARM（Ctrl-A 再按 X 退出）"
exec qemu-system-aarch64 -M virt -cpu cortex-a72 -m 128M -nographic \
    -kernel "$ELF" \
    -drive if=none,file="$IMG",format=raw,id=hd,file.locking=off \
    -device virtio-blk-device,drive=hd
