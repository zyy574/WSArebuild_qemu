# meson: add qemud service
p='hw/misc/meson.build'
s=open(p,encoding='utf-8').read()
if 'p0_qemud_service.cpp' not in s:
    s=s.replace("system_ss.add(files('p0_pipe_bridge.cpp'))","system_ss.add(files('p0_pipe_bridge.cpp'))\n# P0: 官方 qemud over AndroidPipe（sensors / boot-properties / camera 服务）\nsystem_ss.add(files('p0_qemud_service.cpp'))")
    open(p,'w',encoding='utf-8',newline='').write(s)

# p0_pipe_services.cpp: drop the sink stubs for qemud/sensors, register real one
p='hw/misc/p0_pipe_services.cpp'
s=open(p,encoding='utf-8').read()
import re
s=s.replace('''    android::AndroidPipe::Service::add(
            std::unique_ptr<android::AndroidPipe::Service>(new SinkService("qemud")));
    android::AndroidPipe::Service::add(
            std::unique_ptr<android::AndroidPipe::Service>(new SinkService("sensors")))'''
, '''    /* qemud: 见 p0_qemud_service.cpp（照官方 QemudPipeService 实现） */
    extern void p0_qemud_service_register(void);
    p0_qemud_service_register();
    android::AndroidPipe::Service::add(
            std::unique_ptr<android::AndroidPipe::Service>(new SinkService("sensors")))
''' if False else s)
open(p,'w',encoding='utf-8',newline='').write(s)
print('ok')
