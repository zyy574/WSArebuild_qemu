p='hw/misc/meson.build'
s=open(p,encoding='utf-8').read()
s=s.replace("\nsystem_ss.add(files('p0_qemud_timer.c'))","")
open(p,'w',encoding='utf-8',newline='').write(s)
print('ok2')
