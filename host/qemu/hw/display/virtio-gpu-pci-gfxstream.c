/*
 * Virtio video device
 *
 * Copyright Red Hat
 *
 * Authors:
 *  Dave Airlie
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "hw/pci/pci.h"
#include "hw/core/qdev-properties.h"
#include "hw/virtio/virtio.h"
#include "hw/virtio/virtio-bus.h"
#include "hw/virtio/virtio-gpu-pci.h"
#include "qom/object.h"

#define TYPE_VIRTIO_GPU_GFXSTREAM_PCI "virtio-gpu-gfxstream-pci"
/* 与 virtio-gpu-gfxstream-gl.c 注册的类型同名（子设备类型） */
#define TYPE_VIRTIO_GPU_GFXSTREAM "virtio-gpu-gfxstream-device"
typedef struct VirtIOGPUGFXSTREAMPCI VirtIOGPUGFXSTREAMPCI;
DECLARE_INSTANCE_CHECKER(VirtIOGPUGFXSTREAMPCI, VIRTIO_GPU_GFXSTREAM_PCI,
                         TYPE_VIRTIO_GPU_GFXSTREAM_PCI)

struct VirtIOGPUGFXSTREAMPCI {
    VirtIOGPUPCIBase parent_obj;
    VirtIOGPUGL vdev;
};

static void virtio_gpu_gfxstream_initfn(Object *obj)
{
    VirtIOGPUGFXSTREAMPCI *dev = VIRTIO_GPU_GFXSTREAM_PCI(obj);

    virtio_instance_init_common(obj, &dev->vdev, sizeof(dev->vdev),
                                TYPE_VIRTIO_GPU_GFXSTREAM);
    VIRTIO_GPU_PCI_BASE(obj)->vgpu = VIRTIO_GPU_BASE(&dev->vdev);
}

static const VirtioPCIDeviceTypeInfo VIRTIO_GPU_GFXSTREAM_PCI_info = {
    .generic_name = TYPE_VIRTIO_GPU_GFXSTREAM_PCI,
    .parent = TYPE_VIRTIO_GPU_PCI_BASE,
    .instance_size = sizeof(VirtIOGPUGFXSTREAMPCI),
    .instance_init = virtio_gpu_gfxstream_initfn,
};
module_obj(TYPE_VIRTIO_GPU_GFXSTREAM_PCI);
module_kconfig(VIRTIO_PCI);

static void VIRTIO_GPU_GFXSTREAM_PCI_register_types(void)
{
    virtio_pci_types_register_insecure(&VIRTIO_GPU_GFXSTREAM_PCI_info);
}

type_init(VIRTIO_GPU_GFXSTREAM_PCI_register_types)

module_dep("hw-display-virtio-gpu-pci");
