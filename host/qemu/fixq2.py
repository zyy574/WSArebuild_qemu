p='hw/misc/p0_qemud_service.cpp'
s=open(p,encoding='utf-8').read()
s=s.replace('''std::atomic<bool> gTickStop{true};''','''class QemudPipe;

std::atomic<bool> gTickStop{true};''',1)
s=s.replace("    p0_qemud_timer_init();\n","")
s=s.replace('''class QemudPipe;

class QemudPipe : public android::AndroidPipe''','''class QemudPipe : public android::AndroidPipe''')
open(p,'w',encoding='utf-8',newline='').write(s)
print('ok')
