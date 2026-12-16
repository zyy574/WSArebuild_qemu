# -*- coding: utf-8 -*-
import os, time, socket, subprocess
_WSAR_ROOT = os.environ.get("WSAREBUILD_ROOT") or os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", "..", ".."))
ROOT = os.path.join(_WSAR_ROOT, "output", "p0"); EXE=os.path.join(ROOT, "p0mgr", "bin", "x64", "p0mgr.exe")
MGR=ROOT+r'\p0mgr\bin\x64\logs\p0mgr.log'; CMDLINE=ROOT+r'\api36\log\p0-s1-cmdline.txt'
def log(m): print('[%s] %s'%(time.strftime('%H:%M:%S'),m),flush=True)
def tail(n=600):
    try: return open(MGR,encoding='utf-8',errors='replace').read().splitlines()[-n:]
    except: return []
def alive():
    r=subprocess.run(['tasklist','/FI','IMAGENAME eq qemu-system-x86_64.exe','/FO','CSV','/NH'],capture_output=True,text=True)
    return 'qemu-system-x86_64.exe' in r.stdout
def sc(cmd):
    s=socket.create_connection(('127.0.0.1',7002),5); s.sendall(('\r\n'+cmd+'\r\n').encode()); time.sleep(1); s.close()
e=os.environ.copy(); e.update({'P0MGR_QEMU_MEM_MB':'4096','P0MGR_QEMU_CPU_CORES':'6','P0MGR_RUN_MODE':'ondemand','P0MGR_IDLE_TIMEOUT_SEC':'15','P0MGR_SERIAL_PORT':'7002','P0MGR_SELF_PIPE':r'\\.\pipe\p0mgr'})
gui=subprocess.Popen([EXE],env=e,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
time.sleep(10)
log('launch settings'); subprocess.run([EXE,'--launch','com.android.settings'],env=e,capture_output=True,timeout=30)
t0=time.time()
while time.time()-t0<240:
    if any('COLD boot_completed after' in l for l in tail()): break
    time.sleep(2)
log('boot done; state snapshot:')
for l in tail():
    if 'STATE pkg=' in l or 'SETTINGS vm' in l or 'IDLE' in l: log('  '+l)
log('force-stop settings'); sc('su 0 am force-stop com.android.settings')
for i in range(14):
    time.sleep(3)
    ls=tail()
    idle=[l for l in ls if 'IDLE' in l]
    stop=[l for l in ls if 'INSTANCE stop requested reason=idle' in l]
    states=[l.split('STATE pkg=')[1] for l in ls if 'STATE pkg=' in l][-6:]
    log('t+%ds alive=%s idle=%s stop=%s states=%s'%(i*3,alive(),idle[-1:] if idle else [],stop[-1:] if stop else [],states))
    if stop: break
log('DONE final alive=%s'%alive())
subprocess.run(['taskkill','/F','/IM','qemu-system-x86_64.exe'],capture_output=True)
gui.terminate()
