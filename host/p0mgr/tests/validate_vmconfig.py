# -*- coding: utf-8 -*-
"""VM 配置集成验收：内存/CPU 注入 + 按需/始终运行两模式。
驱动真实 p0mgr.exe + 真 QEMU，不截图，按日志与 cmdline 判定。"""
import os, sys, time, socket, subprocess, shutil

_WSAR_ROOT = os.environ.get("WSAREBUILD_ROOT") or os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", "..", ".."))
ROOT = os.path.join(_WSAR_ROOT, "output", "p0")
EXE  = ROOT + r'\p0mgr\bin\x64\p0mgr.exe'
MGR_LOG = ROOT + r'\p0mgr\bin\x64\logs\p0mgr.log'
GFX_LOG = ROOT + r'\api36\log\p0-gfx-host.txt'
CMDLINE = ROOT + r'\api36\log\p0-s1-cmdline.txt'
CRASH   = ROOT + r'\log\p0-crash.txt'
EVI     = ROOT + r'\log\vmconfig-validate'
os.makedirs(EVI, exist_ok=True)

def log(m): print('[%s] %s' % (time.strftime('%H:%M:%S'), m), flush=True)

def clean():
    subprocess.run(['taskkill','/F','/IM','qemu-system-x86_64.exe'], capture_output=True)
    subprocess.run(['taskkill','/F','/IM','p0mgr.exe'], capture_output=True)
    time.sleep(2)

def arch_logs(tag):
    for f in (MGR_LOG, GFX_LOG, CMDLINE, CRASH):
        if os.path.exists(f):
            try: shutil.move(f, os.path.join(EVI, os.path.basename(f)+'.'+tag+'.bak'))
            except Exception: pass

def tail_log(path, n=400):
    try:
        with open(path, 'r', encoding='utf-8', errors='replace') as fh:
            return fh.read().splitlines()[-n:]
    except Exception:
        return []

def wait_for(pred, timeout, label):
    t0 = time.time()
    while time.time()-t0 < timeout:
        if pred(): return True
        time.sleep(1)
    log('TIMEOUT waiting '+label)
    return False

def qemu_alive():
    r = subprocess.run(['tasklist','/FI','IMAGENAME eq qemu-system-x86_64.exe','/FO','CSV','/NH'], capture_output=True, text=True)
    return 'qemu-system-x86_64.exe' in r.stdout

def serial_cmd(cmd):
    try:
        s = socket.create_connection(('127.0.0.1', 7002), 5)
        s.sendall(('\r\n'+cmd+'\r\n').encode())
        time.sleep(1); s.close(); return True
    except Exception as e:
        log('serial failed: %s' % e); return False

def base_env(mem, cpu, mode, idle):
    e = os.environ.copy()
    e.update({'P0MGR_QEMU_MEM_MB':str(mem), 'P0MGR_QEMU_CPU_CORES':str(cpu),
              'P0MGR_QEMU_E_CORES':'0',
              'P0MGR_RUN_MODE':mode, 'P0MGR_IDLE_TIMEOUT_SEC':str(idle),
              'P0MGR_SERIAL_PORT':'7002', 'P0MGR_SELF_PIPE':r'\\.\pipe\p0mgr'})
    return e

def phase_ondemand():
    log('== PHASE 1: ondemand + mem/cpu injection ==')
    clean(); arch_logs('ondemand')
    env = base_env(4096, 6, 'ondemand', 20)
    gui = subprocess.Popen([EXE], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(12)
    # must NOT auto-spawn
    lines = tail_log(MGR_LOG)
    if any('COLD spawn pid=' in l for l in lines):
        log('FAIL ondemand auto-spawned at startup'); gui.terminate(); return False
    log('PASS ondemand: no auto-spawn at GUI start')
    # trigger cold boot
    subprocess.run([EXE,'--launch','com.android.settings'], env=env, capture_output=True, timeout=30)
    ok = wait_for(lambda: (os.path.exists(CMDLINE) and boot_done()), 240, 'boot')
    if not ok:
        log('FAIL boot not completed'); log('\n'.join(tail_log(MGR_LOG,20))); gui.terminate(); return False
    # verify cmdline
    cl = open(CMDLINE, encoding='utf-8', errors='replace').read()
    mem_ok = '-m 4096' in cl; cpu_ok = '-smp cores=6' in cl
    log('CHECK mem_ok=%s cpu_ok=%s' % (mem_ok, cpu_ok))
    if not (mem_ok and cpu_ok):
        log('FAIL mem/cpu injection'); gui.terminate(); return False
    log('PASS mem=4096 cpu=6 injected into QEMU cmdline')
    # create no-window state
    log('force-stop settings -> no windows')
    serial_cmd('su 0 am force-stop com.android.settings')
    stopped = wait_for(lambda: any('INSTANCE stop requested reason=idle-timeout' in l for l in tail_log(MGR_LOG)), 90, 'idle stop')
    time.sleep(8)
    alive = qemu_alive()
    log('CHECK idle_stop=%s qemu_alive=%s' % (stopped, alive))
    gui.terminate()
    if not stopped or alive:
        log('FAIL idle auto-stop (stopped=%s alive=%s)' % (stopped, alive)); return False
    log('PASS ondemand idle auto-stop worked')
    return True

def boot_done():
    return any('COLD boot_completed after' in l for l in tail_log(MGR_LOG))

def phase_always():
    log('== PHASE 2: always mode + no idle stop ==')
    clean(); arch_logs('always')
    env = base_env(2560, 3, 'always', 15)
    gui = subprocess.Popen([EXE], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    ok = wait_for(lambda: any('STARTUP runMode=always: auto-starting instance' in l for l in tail_log(MGR_LOG)) and boot_done(), 240, 'always autoboot')
    if not ok:
        log('FAIL always did not auto-boot'); log('\n'.join(tail_log(MGR_LOG,20))); gui.terminate(); return False
    log('PASS always: auto-started QEMU (no --launch)')
    # verify cmdline 2560/3
    cl = open(CMDLINE, encoding='utf-8', errors='replace').read() if os.path.exists(CMDLINE) else ''
    log('CHECK always mem_ok=%s cpu_ok=%s' % ('-m 2560' in cl, '-smp cores=3' in cl))
    # observe past idle timeout 15s
    log('observe 32s past idle timeout; always must keep QEMU')
    deadline = time.time()+32
    while time.time() < deadline:
        if not qemu_alive():
            log('FAIL always stopped QEMU while idle'); gui.terminate(); return False
        time.sleep(3)
    idle_stop = any('INSTANCE stop requested reason=idle-timeout' in l for l in tail_log(MGR_LOG))
    log('CHECK qemu_alive=%s idle_stop=%s' % (qemu_alive(), idle_stop))
    serial_cmd('su 0 reboot -p </dev/null >/dev/null 2>&1')
    gui.terminate()
    if idle_stop:
        log('FAIL always attempted idle stop'); return False
    log('PASS always: no idle auto-stop')
    return True

if __name__ == '__main__':
    r1 = phase_ondemand()
    r2 = phase_always()
    clean()
    if r1 and r2:
        log('RESULT=PASS mem_cpu_injection=1 ondemand_no_autostart=1 idle_auto_stop=1 always_autostart=1 no_idle_stop=1')
        sys.exit(0)
    log('RESULT=FAIL ondemand=%s always=%s' % (r1, r2))
    sys.exit(1)
