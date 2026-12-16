/*
 * Virtio Wireless (mac80211_hwsim) device - minimal port for WSArebuild plan 3.
 *
 * Derived from AOSP platform/external/qemu android-qemu2-glue/emulation/virtio-wifi.cpp
 * (Apache-2.0). Emulator glue (WifiService / hostapd / netsim) is replaced by a
 * pluggable backend; the virtqueue layout and device id are kept identical.
 */
#ifndef HW_NET_VIRTIO_WIFI_H
#define HW_NET_VIRTIO_WIFI_H

#include "hw/virtio/virtio.h"
#include "qom/object.h"
#include "standard-headers/linux/if_ether.h"

#define TYPE_VIRTIO_WIFI "virtio-wifi-device"
OBJECT_DECLARE_SIMPLE_TYPE(VirtIOWifi, VIRTIO_WIFI)

#define VIRTIO_WIFI_QUEUE_SETS 1
#define VIRTIO_WIFI_TX_QUEUE_SIZE 256
#define VIRTIO_WIFI_RX_QUEUE_SIZE 256

typedef struct VirtIOWifiQueue {
    struct VirtIOWifi *parent;
    VirtQueue *rx;
    VirtQueue *tx;
    QEMUBH *tx_bh;
    uint32_t tx_waiting;
} VirtIOWifiQueue;

struct VirtIOWifi {
    VirtIODevice parent_obj;

    uint8_t mac[ETH_ALEN];
    uint16_t status;
    int32_t tx_burst;
    VirtIOWifiQueue *vqs;
    DeviceState *qdev;

    /* injected rx frame, used by the (future) netsim backend */
    void *opaque;
};

#endif /* HW_NET_VIRTIO_WIFI_H */
