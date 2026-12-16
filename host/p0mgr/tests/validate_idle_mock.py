# -*- coding: utf-8 -*-
"""空闲自动关端到端验证（mock）：attach 起 app → CLOSE_REQ 制造无窗口 → idle 超时自动关实例。"""
import os, sys, json, time, socket, subprocess
_WSAR_ROOT = os.environ.get("WSAREBUILD_ROOT") or os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", "..", ".."))
BIN = os.path.join(_WSAR_ROOT, "output", "p0", "p0mgr", "bin", "x64")
EXE=BIN+r'\p0mgr.exe'; MOCK=BIN+r'\p0mock.exe'
MGR=BIN+r'\logs\p0mgr.log'; TRACE=BIN+r'\vm-idle-trace.jsonl'
AGENT=17110; SERIAL=17111; CTRL=17112; CTL=r'\\.\pipe\p0ctl_vmidle'
_ctrl=None
def log(m): print('[%s] %s'%(time.strftime('%H:%M:%S'),m),flush=True)
def mockctl(op,**kw):
    global _ctrl
    payload={'op':op}; payload.update(kw)
    line=(json.dumps(payload,ensure_ascii=False)+'\n').encode()
    for a in range(2):
        try:
            s=_ctrl or socket.create_connection(('127.0.0.1',CTRL),5); _ctrl=s
            s.sendall(line); buf=b''
            while not buf.endswith(b'\n'): buf+=s.recv(65536)
            return json.loads(buf.decode().strip())
        except Exception:
            try: _ctrl.close()
            except: pass
            _ctrl=None
            if a==1: raise
def wait(pred,t,label):
    t0=time.time()
    while time.time()-t0<t:
        if pred(): return True
        time.sleep(.5)
    log('TIMEOUT '+label); return False
def logtail(n=800):
    try: return open(MGR,encoding='utf-8',errors='replace').read().splitlines()[-n:]
    except: return []
def log_has(pat):
    import re
    return any(re.search(pat,l) for l in logtail())
def cleanup():
    subprocess.run(['taskkill','/F','/IM','p0mgr.exe'],capture_output=True)
    subprocess.run(['taskkill','/F','/IM','p0mock.exe'],capture_output=True)
    time.sleep(2)
    for f in (MGR,TRACE):
        if os.path.exists(f):
            try: os.remove(f)
            except: pass

cleanup()
mo=open(BIN+r'\vm-idle-mock.txt','w',encoding='utf-8',errors='replace')
mock=subprocess.Popen([MOCK,'--agent-port',str(AGENT),'--serial-port',str(SERIAL),'--ctl-pipe',CTL,'--ctrl-port',str(CTRL),'--trace',TRACE],stdout=mo,stderr=subprocess.STDOUT)
if not wait(lambda: os.path.exists(TRACE) and mockctl('ping')['ok'],10,'mock ready'):
    log('FAIL mock not ready'); mock.kill(); sys.exit(1)
log('mock ready')

e=os.environ.copy(); e.update({
 'P0MGR_TEST':'1','P0MGR_AGENT_HOST':'127.0.0.1','P0MGR_AGENT_PORT':str(AGENT),
 'P0MGR_SERIAL_PORT':str(SERIAL),'P0MGR_CTL_PIPE':CTL,'P0MGR_FORCE_ATTACH':'1',
 'P0MGR_DISABLE_AMHELPER':'1','P0MGR_RUN_MODE':'ondemand','P0MGR_IDLE_TIMEOUT_SEC':'6',
 'P0MGR_QMP_PORT':'19999'})  # QMP 无监听，StopQemu 走快速失败路径
gui=subprocess.Popen([EXE],env=e,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
if not wait(lambda: log_has(r'GUI_READY|ATTACH freezeMask'),30,'attach ready'):
    log('FAIL attach not ready'); gui.terminate(); sys.exit(1)
log('manager attached (ready)')

# launch an app -> Live
r=subprocess.run([EXE,'--launch','com.demo.alpha'],env=e,capture_output=True,timeout=30)
if not wait(lambda: log_has(r'STATE pkg=com\.demo\.alpha state=Live'),20,'app live'):
    log('FAIL app not live'); gui.terminate(); sys.exit(1)
log('app alpha Live')
time.sleep(2)

# emit CLOSE_REQ -> DoClose -> NotRunning -> no window
r=mockctl('emit',event='CLOSE_REQ',disp=2,pkg='com.demo.alpha')
log('emit CLOSE_REQ: %s'%r)
if not wait(lambda: log_has(r'STATE pkg=com\.demo\.alpha state=NotRunning'),15,'app closed'):
    log('FAIL app not closed'); gui.terminate(); sys.exit(1)
log('app closed -> no windows')

# idle timeout 6s -> auto stop instance
ok=wait(lambda: log_has(r'IDLE start timeout=6s'),15,'idle start')
if not ok:
    log('FAIL idle timer not started'); gui.terminate(); sys.exit(1)
log('idle timer started')
ok=wait(lambda: log_has(r'INSTANCE stop requested reason=idle-timeout'),25,'idle auto stop')
stopped_log=ok
log('CHECK idle_stop_log=%s'%stopped_log)
logtail_lines=logtail()
log('SETTINGS line: %s'%[l for l in logtail_lines if 'SETTINGS vm' in l][:1])

gui.terminate(); subprocess.run(['taskkill','/F','/IM','p0mock.exe'],capture_output=True)
if stopped_log:
    log('RESULT=PASS idle_auto_stop=1 (mock)'); sys.exit(0)
log('RESULT=FAIL idle_auto_stop=0'); sys.exit(1)
