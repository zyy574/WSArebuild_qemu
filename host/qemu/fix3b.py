p='hw/misc/meson.build'
s=open(p,encoding='utf-8').read()
if 'p0_pipe_bridge.cpp' not in s:
    s=s.replace("system_ss.add(files('p0_vsock_device.c'))","system_ss.add(files('p0_vsock_device.c'))\nsystem_ss.add(files('p0_pipe_bridge.cpp'))")
    open(p,'w',encoding='utf-8',newline='').write(s)
print('ok2')
