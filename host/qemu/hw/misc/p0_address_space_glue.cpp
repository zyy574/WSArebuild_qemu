/*
 * P0 P3: goldfish_address_space 的宿主侧胶水（照官方 android-qemu2-glue/
 * emulation/android_address_space_device.cpp 与 qemu-setup.cpp 的等价实现）。
 *
 * 官方在该胶水里做三件事：
 *   1) goldfish_address_space_set_service_ops(&ops) —— 只服务 snapshot 的
 *      load/save；本项目已去掉 VMState（见设备内注释），故不需要。
 *   2) address_space_set_hw_funcs(&address_space_hw_funcs) —— 把设备里
 *      alloc/free shared host region、getPhysAddrStart、getGuestPageSize
 *      这几个函数登记给 aemu 的地址空间设备；
 *   3) qemu_set_address_space_device_control_ops((struct
 *      qemu_address_space_device_control_ops*)
 *      get_address_space_device_control_ops()) —— 官方在 exec.c 里存一个指针，
 *      并把 aemu 的控制表直接 cast 进去；这里没有 early-setup 阶段，故直接
 *      让 qemu_get_address_space_device_control_ops() 返回同一张表。
 *
 * 另外 qemu-setup.cpp 还调 address_space_set_vm_operations(vm)，本树没有
 * 那套 VM 对象，这里用最小实现顶上：只补 aemu 地址空间设备真正会用的
 * 几项（physicalMemoryGetAddr / map+unmapUserBackedRam / hostmem 注册）。
 * QEMU 内存相关部分在 hw/misc/p0_address_space_vmops.c（C 实现）。
 */
#include "qemu/osdep.h"

extern "C" {
#include "hw/pci/goldfish_address_space.h"
}

#include "host-common/address_space_device.h"
#include "host-common/vm_operations.h"
#include "host-common/HostmemIdMapping.h"

extern "C" {
void p0_address_space_device_init(void);
void *p0_physical_memory_get_addr(uint64_t gpa);
void p0_map_user_backed_ram(uint64_t gpa, void *hva, uint64_t size);
void p0_unmap_user_backed_ram(uint64_t gpa, uint64_t size);
void p0_address_space_vmops_init(void);
}

/* ---------------- 1) 官方 exec.c 的 control ops 访问器 ---------------- */

extern "C" struct qemu_address_space_device_control_ops *
qemu_get_address_space_device_control_ops(void)
{
    return (struct qemu_address_space_device_control_ops *)
        get_address_space_device_control_ops();
}

/* ---------------- 2) 官方 android_address_space_device.cpp 的 hw funcs ---------------- */

static const AddressSpaceHwFuncs p0_address_space_hw_funcs = {
    /* allocSharedHostRegion */
    goldfish_address_space_alloc_shared_host_region,
    /* freeSharedHostRegion */
    goldfish_address_space_free_shared_host_region,
    /* allocSharedHostRegionLocked */
    goldfish_address_space_alloc_shared_host_region_locked,
    /* freeSharedHostRegionLocked */
    goldfish_address_space_free_shared_host_region_locked,
    /* getPhysAddrStart */
    goldfish_address_space_get_phys_addr_start,
    /* getPhysAddrStartLocked */
    goldfish_address_space_get_phys_addr_start_locked,
    /* getGuestPageSize */
    goldfish_address_space_get_guest_page_size,
    /* allocSharedHostRegionFixedLocked */
    goldfish_address_space_alloc_shared_host_region_fixed_locked,
};

/* ---------------- 3) 官方 qemu-setup.cpp 的 vm operations（最小集） ---------------- */

static QAndroidVmOperations p0_vm_ops;

extern "C" void p0_address_space_device_init(void)
{
    p0_address_space_vmops_init();

    p0_vm_ops.physicalMemoryGetAddr = p0_physical_memory_get_addr;
    p0_vm_ops.mapUserBackedRam = p0_map_user_backed_ram;
    p0_vm_ops.unmapUserBackedRam = p0_unmap_user_backed_ram;
    /* 官方 qemu-setup.cpp 直接拿 HostmemIdMapping 的三个 C 接口 */
    p0_vm_ops.hostmemRegister = android_emulation_hostmem_register;
    p0_vm_ops.hostmemUnregister = android_emulation_hostmem_unregister;
    p0_vm_ops.hostmemGetInfo = android_emulation_hostmem_get_info;

    address_space_set_vm_operations(&p0_vm_ops);
    address_space_set_hw_funcs(&p0_address_space_hw_funcs);

    if (getenv("P0_AS_LOG")) {
        fprintf(stderr, "[p0-as] init vm_ops=%p phys=%p sizeof=%zu off_phys=%zu setter=%p\n",
                (void *)&p0_vm_ops, (void *)p0_vm_ops.physicalMemoryGetAddr,
                sizeof(QAndroidVmOperations),
                offsetof(QAndroidVmOperations, physicalMemoryGetAddr),
                (void *)&address_space_set_vm_operations);
        fflush(stderr);
    }
}
