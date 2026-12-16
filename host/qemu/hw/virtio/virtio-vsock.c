/* Copyright (C) 2020 The Android Open Source Project
 *
 * P0 local port: official platform/external/qemu hw/virtio/virtio-vsock.c
 * (device shell). Snapshot impl hooks are dropped (we never save the VM).
 * Adapted to QEMU 11 virtio_init()/device_class_set_props().
 */

#include "qemu/osdep.h"
#include "hw/virtio/virtio.h"
#include "hw/virtio/virtio-vsock.h"
#include "hw/core/qdev-properties.h"
#include "qom/object.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "standard-headers/linux/virtio_vsock.h"

#define VIRTIO_VSOCK_QUEUE_SIZE 128

/* virtio spec 5.10.2 */
enum virtio_vsock_queue_id {
    VIRTIO_VSOCK_QUEUE_ID_RX = 0,    /* host to guest */
    VIRTIO_VSOCK_QUEUE_ID_TX = 1,    /* guest to host */
    VIRTIO_VSOCK_QUEUE_ID_EVENT = 2  /* host to guest */
};

static const Property virtio_vsock_properties[] = {
    DEFINE_PROP_UINT64("guest-cid", VirtIOVSock, guest_cid, 0),
};

static void virtio_vsock_device_realize(DeviceState *dev, Error **errp)
{
    VirtIOVSock *s = VIRTIO_VSOCK(dev);
    VirtIODevice *v = VIRTIO_DEVICE(dev);

    if (s->guest_cid <= 2 || s->guest_cid >= UINT32_MAX) {
        error_setg(errp, "guest-cid property is incorrect");
        return;
    }

    virtio_init(v, VIRTIO_ID_VSOCK, sizeof(struct virtio_vsock_config));
    s->host_to_guest_vq = virtio_add_queue(
        v, VIRTIO_VSOCK_QUEUE_SIZE, virtio_vsock_handle_host_to_guest);
    s->guest_to_host_vq = virtio_add_queue(
        v, VIRTIO_VSOCK_QUEUE_SIZE, virtio_vsock_handle_guest_to_host);
    s->host_to_guest_event_vq = virtio_add_queue(
        v, 16, virtio_vsock_handle_event_to_guest);

    virtio_vsock_ctor(s, errp);
}

static void virtio_vsock_device_unrealize(DeviceState *dev)
{
    VirtIOVSock *s = VIRTIO_VSOCK(dev);
    VirtIODevice *v = VIRTIO_DEVICE(dev);

    virtio_vsock_dctor(s);

    virtio_del_queue(v, VIRTIO_VSOCK_QUEUE_ID_EVENT);
    virtio_del_queue(v, VIRTIO_VSOCK_QUEUE_ID_TX);
    virtio_del_queue(v, VIRTIO_VSOCK_QUEUE_ID_RX);
    virtio_cleanup(v);
}

static uint64_t virtio_vsock_device_get_features(VirtIODevice *dev,
                                                 uint64_t requested_features,
                                                 Error **errp)
{
    return requested_features;
}

static void virtio_vsock_get_config(VirtIODevice *dev, uint8_t *raw)
{
    VirtIOVSock *s = VIRTIO_VSOCK(dev);
    struct virtio_vsock_config cfg = { .guest_cid = s->guest_cid };

    memcpy(raw, &cfg, sizeof(cfg));
}

static void virtio_vsock_set_config(VirtIODevice *dev, const uint8_t *raw)
{
    VirtIOVSock *s = VIRTIO_VSOCK(dev);
    struct virtio_vsock_config cfg;

    memcpy(&cfg, raw, sizeof(cfg));
    s->guest_cid = cfg.guest_cid;
}

static bool virtio_vsock_guest_notifier_pending(VirtIODevice *dev, int idx)
{
    return false;
}

static void virtio_vsock_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    VirtioDeviceClass *vdc = VIRTIO_DEVICE_CLASS(klass);

    device_class_set_props(dc, virtio_vsock_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);

    vdc->realize = virtio_vsock_device_realize;
    vdc->unrealize = virtio_vsock_device_unrealize;
    vdc->get_features = virtio_vsock_device_get_features;
    vdc->get_config = virtio_vsock_get_config;
    vdc->set_config = virtio_vsock_set_config;
    vdc->set_status = virtio_vsock_set_status;
    vdc->guest_notifier_pending = virtio_vsock_guest_notifier_pending;
}

static const TypeInfo virtio_vsock_typeinfo = {
    .name = TYPE_VIRTIO_VSOCK,
    .parent = TYPE_VIRTIO_DEVICE,
    .instance_size = sizeof(VirtIOVSock),
    .class_init = virtio_vsock_class_init,
};

static void virtio_vsock_register_types(void)
{
    if (virtio_vsock_is_enabled()) {
        type_register_static(&virtio_vsock_typeinfo);
    }
}

type_init(virtio_vsock_register_types);
