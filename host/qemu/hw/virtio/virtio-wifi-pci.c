/*
 * Virtio Wireless PCI bindings (WSArebuild plan 3, M2).
 * Mirrors hw/virtio/virtio-net-pci.c minus netclient-specific bits.
 */
#include "qemu/osdep.h"
#include "hw/core/qdev-properties.h"
#include "hw/virtio/virtio-pci.h"
#include "hw/net/virtio-wifi.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qom/object.h"

/* modern virtio-pci device id = 0x1040 + VIRTIO_ID_MAC80211_HWSIM(29) */
#define PCI_DEVICE_ID_VIRTIO_WIFI 0x105d

typedef struct VirtIOWifiPCI VirtIOWifiPCI;

#define TYPE_VIRTIO_WIFI_PCI "virtio-wifi-pci-base"
DECLARE_INSTANCE_CHECKER(VirtIOWifiPCI, VIRTIO_WIFI_PCI, TYPE_VIRTIO_WIFI_PCI)

struct VirtIOWifiPCI {
    VirtIOPCIProxy parent_obj;
    VirtIOWifi vdev;
};

static const Property virtio_wifi_pci_properties[] = {
    DEFINE_PROP_BIT("ioeventfd", VirtIOPCIProxy, flags,
                    VIRTIO_PCI_FLAG_USE_IOEVENTFD_BIT, true),
};

static void virtio_wifi_pci_realize(VirtIOPCIProxy *vpci_dev, Error **errp)
{
    VirtIOWifiPCI *dev = VIRTIO_WIFI_PCI(vpci_dev);
    DeviceState *vdev = DEVICE(&dev->vdev);

    if (vpci_dev->nvectors == DEV_NVECTORS_UNSPECIFIED) {
        /* one queue set: rx + tx, plus config interrupt */
        vpci_dev->nvectors = 2 + 1;
    }

    qdev_realize(vdev, BUS(&vpci_dev->bus), errp);
}

static void virtio_wifi_pci_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    VirtioPCIClass *vpciklass = VIRTIO_PCI_CLASS(klass);

    k->vendor_id = PCI_VENDOR_ID_REDHAT_QUMRANET;
    k->device_id = PCI_DEVICE_ID_VIRTIO_WIFI;
    k->revision = VIRTIO_PCI_ABI_VERSION;
    k->class_id = PCI_CLASS_NETWORK_OTHER;
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    device_class_set_props(dc, virtio_wifi_pci_properties);
    pci_qdev_property_add_specifics(dc);
    vpciklass->realize = virtio_wifi_pci_realize;
}

static void virtio_wifi_pci_instance_init(Object *obj)
{
    VirtIOWifiPCI *dev = VIRTIO_WIFI_PCI(obj);

    virtio_instance_init_common(obj, &dev->vdev, sizeof(dev->vdev),
                                TYPE_VIRTIO_WIFI);
}

static const VirtioPCIDeviceTypeInfo virtio_wifi_pci_info = {
    .base_name             = TYPE_VIRTIO_WIFI_PCI,
    .generic_name          = "virtio-wifi-pci",
    .non_transitional_name = "virtio-wifi-pci-non-transitional",
    .instance_size = sizeof(VirtIOWifiPCI),
    .instance_init = virtio_wifi_pci_instance_init,
    .class_init    = virtio_wifi_pci_class_init,
};

static void virtio_wifi_pci_register(void)
{
    virtio_pci_types_register(&virtio_wifi_pci_info);
}

type_init(virtio_wifi_pci_register)
