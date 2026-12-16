# header: set_status returns int
p='include/hw/virtio/virtio-vsock.h'
s=open(p,encoding='utf-8').read()
s=s.replace("void virtio_vsock_set_status(VirtIODevice *dev, uint8_t status);","int virtio_vsock_set_status(VirtIODevice *dev, uint8_t status);")
open(p,'w',encoding='utf-8',newline='').write(s)

# virtio-vsock.c: drop DEFINE_PROP_END_OF_LIST
p='hw/virtio/virtio-vsock.c'
s=open(p,encoding='utf-8').read()
s=s.replace("    DEFINE_PROP_END_OF_LIST(),\n","")
open(p,'w',encoding='utf-8',newline='').write(s)

# p0_vsock_device.c: return int
p='hw/misc/p0_vsock_device.c'
s=open(p,encoding='utf-8').read()
s=s.replace("void virtio_vsock_set_status(VirtIODevice *dev, uint8_t status)","int virtio_vsock_set_status(VirtIODevice *dev, uint8_t status)")
s=s.replace("""        impl->orphans_count = 0;
    }
}""","""        impl->orphans_count = 0;
    }
    return 0;
}""")
open(p,'w',encoding='utf-8',newline='').write(s)
print('ok')
