# declare init in service and call it in register
p='hw/misc/p0_qemud_service.cpp'
s=open(p,encoding='utf-8').read()
s=s.replace('''extern "C" {
void p0_qemud_timer_start(int delay_ms);
void p0_qemud_timer_stop(void);
}''','''extern "C" {
void p0_qemud_timer_init(void);
void p0_qemud_timer_start(int delay_ms);
void p0_qemud_timer_stop(void);
}''')
s=s.replace('''    done = true;
    android::AndroidPipe::Service::add(''','''    done = true;
    p0_qemud_timer_init();
    android::AndroidPipe::Service::add(''')
open(p,'w',encoding='utf-8',newline='').write(s)
print('ok')
