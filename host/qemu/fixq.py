p='hw/misc/p0_qemud_service.cpp'
s=open(p,encoding='utf-8').read()
s=s.replace('static const char* qemud_log_path = "..\\\\log\\\\p0-qemud.txt";','static const char* qemud_log_path = "log\\\\p0-qemud.txt";')
open(p,'w',encoding='utf-8',newline='').write(s)
print([l for l in s.split('\n') if 'qemud_log_path' in l][:1])
