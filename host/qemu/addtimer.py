p='hw/misc/meson.build'
s=open(p,encoding='utf-8').read()
if 'p0_qemud_timer.c' not in s:
    s=s.replace("system_ss.add(files('p0_qemud_service.cpp'))","system_ss.add(files('p0_qemud_service.cpp'))\nsystem_ss.add(files('p0_qemud_timer.c'))")
    open(p,'w',encoding='utf-8',newline='').write(s)
print('ok')
