p='hw/virtio/virtio-vsock.c'
s=open(p,encoding='utf-8').read()
s=s.replace('#include "hw/core/qdev-properties.h"','#include "hw/core/qdev-properties.h"\n#include "qom/object.h"')
s=s.replace("static void virtio_vsock_set_status(VirtIODevice *dev, uint8_t status);","")
s=s.replace("static void virtio_vsock_device_realize","static void virtio_vsock_device_realize")
s=s.replace("static void virtio_vsock_device_unrealize(DeviceState *dev)","static void virtio_vsock_device_unrealize(DeviceState *dev)")
open(p,'w',encoding='utf-8',newline='').write(s)
print('done')
