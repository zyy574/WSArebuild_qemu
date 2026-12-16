p='hw/virtio/meson.build'
s=open(p,encoding='utf-8').read()
s=s.replace("virtio_pci_ss.add(files('virtio-vsock-pci.c'))\n","")
s=s.replace("system_virtio_ss.add(files('virtio-vsock.c'))","system_virtio_ss.add(files('virtio-vsock.c', 'virtio-vsock-pci.c'))")
open(p,'w',encoding='utf-8',newline='').write(s)
print('ok')
