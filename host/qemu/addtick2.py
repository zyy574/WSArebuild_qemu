p='hw/misc/p0_qemud_timer.c'
s=open(p,encoding='utf-8').read()
s=s.replace('void p0_qemud_sensors_tick(void);','void p0_qemud_sensors_tick(int64_t now_ns);')
s=s.replace('    p0_qemud_sensors_tick();','    p0_qemud_sensors_tick(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));')
open(p,'w',encoding='utf-8',newline='').write(s)
print('ok2')
