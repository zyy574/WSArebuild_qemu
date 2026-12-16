p='hw/misc/meson.build'
s=open(p,encoding='utf-8').read()
s=s.replace("system_ss.add(files('p0_vsock_device.cpp'))","system_ss.add(files('p0_vsock_device.c'))")
open(p,'w',encoding='utf-8',newline='').write(s)
print('ok')
