import io
# hw/virtio/meson.build
p='hw/virtio/meson.build'
s=open(p,encoding='utf-8').read()
if 'virtio-vsock.c' not in s:
    anchor="system_virtio_ss.add(files('virtio.c'))"
    add=("system_virtio_ss.add(files('virtio-vsock.c'))\n"
         "virtio_pci_ss.add(files('virtio-vsock-pci.c'))\n")
    s=s.replace(anchor, add+anchor,1)
    open(p,'w',encoding='utf-8',newline='').write(s)
# hw/misc/meson.build
p2='hw/misc/meson.build'
s2=open(p2,encoding='utf-8').read()
if 'p0_vsock_device.cpp' not in s2:
    anchor2="system_ss.add(files('p0_pipe_services.cpp'))"
    s2=s2.replace(anchor2, anchor2+"\n# P0: 官方 virtio-vsock 用户态后端（guest 5000 端口 -> AndroidPipe 代理）\nsystem_ss.add(files('p0_vsock_device.cpp'))",1)
    open(p2,'w',encoding='utf-8',newline='').write(s2)
print('ok')
