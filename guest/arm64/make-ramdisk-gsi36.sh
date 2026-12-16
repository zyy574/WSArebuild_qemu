#!/bin/bash
set -eu
W=/mnt/f/WorkBuddy/WSArebuild/output/p0/arm64port36
cd "$W"
lz4 -l -9 -f seg1-trim.cpio seg1-gsi.lz4
lz4 -l -9 -f seg2-gsi.cpio seg2-gsi.lz4
cat seg1-gsi.lz4 seg2-gsi.lz4 bootcfg-trailer.bin > ramdisk-gsi36.img
ls -l ramdisk-gsi36.img
od -An -tx1 -N4 seg1-gsi.lz4
cat seg1-gsi.lz4 seg2-gsi.lz4 | lz4 -dc > verify-gsi36.cpio
ls -l verify-gsi36.cpio
echo RAMDISK-GSI36-DONE
