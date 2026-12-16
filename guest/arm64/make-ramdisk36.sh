#!/bin/bash
set -eu
W=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36
cd "$W"
lz4 -l -9 -f seg1-trim.cpio seg1.lz4
lz4 -l -9 -f seg2.cpio seg2.lz4
cat seg1.lz4 seg2.lz4 bootcfg-trailer.bin > ramdisk-arm64.img
ls -l ramdisk-arm64.img
od -An -tx1 -N4 seg1.lz4
cat seg1.lz4 seg2.lz4 | lz4 -dc > verify36.cpio
ls -l verify36.cpio
echo RAMDISK36-DONE
