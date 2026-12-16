/*
 * goldfish_pstore —— 照官方 output\emufork\qemu\hw\misc\goldfish_pstore.c 移植
 * 差异：去掉 QEMUFile / migration API（新版 QEMU 已无 qemu_fopen_channel_input/output），
 *       直接用 stdio 读写 RAM 指针，语义不变（realize 时读入，unrealize 时写出）。
 */
#ifndef _HW_GOLDFISH_PSTORE_H
#define _HW_GOLDFISH_PSTORE_H

#define TYPE_GOLDFISH_PSTORE     "goldfish_pstore"
#define GOLDFISH_PSTORE_DEV_ID   "goldfish_pstore"
#define GOLDFISH_PSTORE_MEM_BASE 0xff018000
#define GOLDFISH_PSTORE_MEM_SIZE 0x10000
#define GOLDFISH_PSTORE_ADDR_PROP "addr"
#define GOLDFISH_PSTORE_SIZE_PROP "size"
#define GOLDFISH_PSTORE_FILE_PROP "file"

#endif /* _HW_GOLDFISH_PSTORE_H */
