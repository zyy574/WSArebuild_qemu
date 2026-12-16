p='hw/misc/p0_vsock_device.c'
s=open(p,encoding='utf-8').read()
s=s.replace("static void p0_flush_host_to_guest(P0VSockDev *dev);","static void p0_flush_host_to_guest(P0VSockDev *dev);\nstatic const P0PipeHwFuncs p0_pipe_hw_funcs;")
open(p,'w',encoding='utf-8',newline='').write(s)
print('ok')
