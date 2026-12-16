/*
** Copyright (c) 2015, Intel Corporation
**
** This software is licensed under the terms of the GNU General Public
** License version 2, as published by the Free Software Foundation, and
** may be copied, distributed, and modified under those terms.
**
** This program is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
** GNU General Public License for more details.
*/

/* Defines I/O resources (memory regions, interrupts, etc.) required by Android-
 * specific virtual hardware for x86/x86_64 emulation. Shared between ASL and C
 * code.
 *
 * For I/O memory, we use 0xff001000 and above.
 * For interrupts, we use lines 16 through 24.
 */

#ifndef ACPI_GOLDFISH_DEFS_H
#define ACPI_GOLDFISH_DEFS_H

/* goldfish battery */
#define GOLDFISH_BATTERY_IOMEM_BASE   0xff010000
#define GOLDFISH_BATTERY_IOMEM_SIZE   0x00001000
#define GOLDFISH_BATTERY_IRQ          11   /* P0: 同 pipe/fb/sync，改到 ISA 段避免 PCI INTx GSI 冲突 */

/* goldfish events */
#define GOLDFISH_EVENTS_IOMEM_BASE    0xff011000
#define GOLDFISH_EVENTS_IOMEM_SIZE    0x00001000
#define GOLDFISH_EVENTS_IRQ           7

/* android pipe */
#define GOLDFISH_PIPE_IOMEM_BASE      0xff001000
#define GOLDFISH_PIPE_IOMEM_SIZE      0x00002000
#define GOLDFISH_PIPE_IRQ             6   /* P0: ISA-range IRQ, avoids PCI INTx GSI conflict */

/* goldfish framebuffer */
#define GOLDFISH_FB_IOMEM_BASE        0xff012000
#define GOLDFISH_FB_IOMEM_SIZE        0x00000100
#define GOLDFISH_FB_IRQ               5

/* goldfish audio */
#define GOLDFISH_AUDIO_IOMEM_BASE     0xff013000
#define GOLDFISH_AUDIO_IOMEM_SIZE     0x00000100
#define GOLDFISH_AUDIO_IRQ            20

/* goldfish sync */
#define GOLDFISH_SYNC_IOMEM_BASE      0xff014000
#define GOLDFISH_SYNC_IOMEM_SIZE      0x00002000
#define GOLDFISH_SYNC_IRQ             10

/* goldfish rtc */
#define GOLDFISH_RTC_IOMEM_BASE       0xff016000
#define GOLDFISH_RTC_IOMEM_SIZE       0x00001000
#define GOLDFISH_RTC_IRQ              9    /* P0: ISA 段 */

/* goldfish rotary */
#define GOLDFISH_ROTARY_IOMEM_BASE    0xff017000
#define GOLDFISH_ROTARY_IOMEM_SIZE    0x00001000
#define GOLDFISH_ROTARY_IRQ           3    /* P0: ISA 段 */

#define GOLDFISH_ADDRESS_SPACE_PCI_REVISION         1
#define GOLDFISH_ADDRESS_SPACE_PCI_SLOT             11
#define GOLDFISH_ADDRESS_SPACE_PCI_FUNCTION         0
#define GOLDFISH_ADDRESS_SPACE_NAME                 "goldfish_address_space"
#define GOLDFISH_ADDRESS_SPACE_PCI_VENDOR_ID        0x607D
#define GOLDFISH_ADDRESS_SPACE_PCI_DEVICE_ID        0xF153
#define GOLDFISH_ADDRESS_SPACE_PCI_INTERRUPT_PIN    2 /* pin B */
#define GOLDFISH_ADDRESS_SPACE_PCI_INTERRUPT_LINE   2
#define GOLDFISH_ADDRESS_SPACE_CONTROL_BAR          0
#define GOLDFISH_ADDRESS_SPACE_CONTROL_NAME         "goldfish_address_space_control"
#define GOLDFISH_ADDRESS_SPACE_CONTROL_SIZE         0x00001000
#define GOLDFISH_ADDRESS_SPACE_AREA_BAR             1
#define GOLDFISH_ADDRESS_SPACE_AREA_NAME            "goldfish_address_space_area"
#if defined(__APPLE__) && defined(__arm64__)
// Apple Silicon only has 36 bits of address space. Be more conservative here.
#define GOLDFISH_ADDRESS_SPACE_AREA_SIZE            (16ULL << 29ULL)
#else
/* P0 R50: Windows WHPX reports a small IPA width (<=39 bits, see
 * whpx_arm_get_ipa_bit_size), so virt.c disables the 512GB high PCIe
 * MMIO window (fits check in virt_set_high_memmap) and the guest only
 * sees the ~768MB low window [0x10000000,0x3efeffff]. The upstream
 * 16GB area BAR then fails assignment ("BAR 1: no space" in the
 * R49 guest log), ASG probe fails, and block IO wedges right after.
 * 256MB fits the low window at 0x20000000. Proper fix (restore a
 * large area) needs a high-window placement that fits small pa_bits. */
#define GOLDFISH_ADDRESS_SPACE_AREA_SIZE            (256ULL << 20ULL)
#endif

#endif  /* !ACPI_GOLDFISH_DEFS_H */

