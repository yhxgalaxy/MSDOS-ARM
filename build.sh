#!/bin/bash
# MSDOS-ARM 构建脚本
set -e
cd "$(dirname "$0")"
CC=${CROSS_CC:-aarch64-linux-gnu-gcc}
LD=${CROSS_LD:-aarch64-linux-gnu-ld}
OBJCOPY=${CROSS_OBJCOPY:-aarch64-linux-gnu-objcopy}

mkdir -p build img

CFLAGS="-ffreestanding -nostdlib -O2 -march=armv8-a -mgeneral-regs-only \
        -fno-builtin -fno-stack-protector -fno-pic -fno-asynchronous-unwind-tables \
        -Wall -Wextra -Wno-unused-parameter -Wno-unused-variable -Wno-sign-compare \
        -Isrc/kernel"

SRC_C=$(ls src/kernel/*.c)
echo "[1/3] 编译内核 C 源码: $(echo $SRC_C | wc -w) 个文件"
for f in $SRC_C; do
    o=build/$(basename "$f" .c).o
    $CC $CFLAGS -c "$f" -o "$o"
done
$CC $CFLAGS -c src/boot/boot.S -o build/boot.o

echo "[2/3] 链接"
$LD -T src/boot/link.ld -o build/msdos-arm.elf build/*.o
$OBJCOPY -O binary build/msdos-arm.elf build/msdos-arm.bin
aarch64-linux-gnu-size build/msdos-arm.elf

echo "[3/3] 生成 C: 磁盘镜像"
bash tools/mkdisk.sh

echo "构建完成："
ls -l build/msdos-arm.elf build/msdos-arm.bin img/c.img
