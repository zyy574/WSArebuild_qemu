/* Copyright (C) 2016 The Android Open Source Project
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
#ifndef _HW_GOLDFISH_ADDRESS_SPACE_H
#define _HW_GOLDFISH_ADDRESS_SPACE_H

#include "qemu/typedefs.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct GoldfishAddressSpaceOpsTag {
    int (*load)(QEMUFile *file);
    int (*save)(QEMUFile *file);
} GoldfishAddressSpaceOps;

extern int goldfish_as_oob_access;

extern void
goldfish_address_space_set_service_ops(const GoldfishAddressSpaceOps* ops);

extern void goldfish_address_space_map_hook(uint64_t gpa, uint64_t size);
extern int goldfish_address_space_is_oob(uint64_t offset, uint64_t size);

/* Called by the host to reserve a shared region. Guest users can then
 * suballocate into this region. This saves us a lot of KVM slots.
 * Returns the relative offset to the starting phys addr in |offset|
 * and returns 0 if successful, -errno otherwise. */
extern int
goldfish_address_space_alloc_shared_host_region(
    uint64_t page_aligned_size, uint64_t* offset);

/* Called by the host to free a shared region. Only useful on teardown
 * or when loading a snapshot while the emulator is running.
 * Returns 0 if successful, -errno otherwise. */
extern int
goldfish_address_space_free_shared_host_region(uint64_t offset);

/* Versions of the above but when the state is already locked. */
extern int
goldfish_address_space_alloc_shared_host_region_locked(
    uint64_t page_aligned_size, uint64_t* offset);
extern int
goldfish_address_space_free_shared_host_region_locked(uint64_t offset);

/* Called by the host to get the starting physical address,
 * which is determined by the kernel. */
extern uint64_t
goldfish_address_space_get_phys_addr_start(void);
extern uint64_t
goldfish_address_space_get_phys_addr_start_locked(void);
extern uint32_t
goldfish_address_space_get_guest_page_size(void);

/* Version of alloc for a fixed offset */
extern int goldfish_address_space_alloc_shared_host_region_fixed_locked(uint64_t page_aligned_size, uint64_t offset);


/* P0 P3: 官方 emu fork 在 sysemu/sysemu.h 里声明的 address space device
 * control ops 访问器（官方实现见 exec.c，直接 cast aemu-host-common 的
 * get_address_space_device_control_ops()）。本树 sysemu/sysemu.h 无此定义，
 * 在此按官方 typedef 原样补声明，实现在 hw/misc/p0_address_space_glue.cpp。 */
typedef uint32_t (*qemu_address_space_device_gen_handle_t)(void);
typedef void (*qemu_address_space_device_destroy_handle_t)(uint32_t);
typedef void (*qemu_address_space_device_tell_ping_info_t)(uint32_t handle, uint64_t gpa);
typedef void (*qemu_address_space_device_ping_t)(uint32_t handle);
typedef void (*qemu_address_space_device_add_memory_mapping_t)(uint64_t gpa, void *ptr, uint64_t size);
typedef void (*qemu_address_space_device_remove_memory_mapping_t)(uint64_t gpa, void *ptr, uint64_t size);
typedef void *(*qemu_address_space_device_get_host_ptr_t)(uint64_t gpa);
typedef void *(*qemu_address_space_device_handle_to_context_t)(uint32_t handle);
typedef void (*qemu_address_space_device_clear_t)(void);
typedef uint64_t (*qemu_address_space_device_hostmem_register_t)(uint64_t hva, uint64_t size);
typedef void (*qemu_address_space_device_hostmem_unregister_t)(uint64_t id);
typedef void (*qemu_address_space_device_ping_at_hva_t)(uint32_t handle, void *hva);
typedef void (*qemu_address_space_device_deallocation_callback_t)(void *context, uint64_t gpa);
typedef void (*qemu_address_space_device_register_deallocation_callback_t)(
    void *context, uint64_t gpa, qemu_address_space_device_deallocation_callback_t);
typedef void (*qemu_address_space_device_run_deallocation_callbacks_t)(uint64_t gpa);

struct qemu_address_space_device_control_ops {
    qemu_address_space_device_gen_handle_t gen_handle;
    qemu_address_space_device_destroy_handle_t destroy_handle;
    qemu_address_space_device_tell_ping_info_t tell_ping_info;
    qemu_address_space_device_ping_t ping;
    qemu_address_space_device_add_memory_mapping_t add_memory_mapping;
    qemu_address_space_device_remove_memory_mapping_t remove_memory_mapping;
    qemu_address_space_device_get_host_ptr_t get_host_ptr;
    qemu_address_space_device_handle_to_context_t handle_to_context;
    qemu_address_space_device_clear_t clear;
    qemu_address_space_device_hostmem_register_t hostmem_register;
    qemu_address_space_device_hostmem_unregister_t hostmem_unregister;
    qemu_address_space_device_ping_at_hva_t ping_at_hva;
    qemu_address_space_device_register_deallocation_callback_t
        register_deallocation_callback;
    qemu_address_space_device_run_deallocation_callbacks_t
        run_deallocation_callbacks;
};

struct qemu_address_space_device_control_ops *
qemu_get_address_space_device_control_ops(void);

#endif /* _HW_GOLDFISH_ADDRESS_SPACE_H */
