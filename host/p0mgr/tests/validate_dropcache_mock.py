# -*- coding: utf-8 -*-
"""Phase 1 D (mem-opt branch): user close -> 15s debounce -> drop_caches once.

Mock end-to-end: launch two apps, close alpha, close beta 8s later.
Expected: alpha's 15s timer is reset by beta; drop_caches runs once about
15s after beta's force-stop completes, not at alpha's original deadline.
"""
import json
import os
import re
import socket
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
BIN = os.path.join(os.path.dirname(HERE), 'bin', 'x64')
EXE = os.path.join(BIN, 'p0mgr.exe')
MOCK = os.path.join(BIN, 'p0mock.exe')
MGR = os.path.join(BIN, 'logs', 'p0mgr.log')
TRACE = os.path.join(BIN, 'dropcache-trace.jsonl')
MOCK_OUT = os.path.join(BIN, 'dropcache-mock.txt')
AGENT = 17310
SERIAL = 17311
CTRL = 17312
CTL = r'\\.\pipe\p0ctl_memopt_drop'
SELF_PIPE = r'\\.\pipe\p0mgr_memopt_drop'
_ctrl = None
gui = None
mock = None


def log(m):
    print('[%s] %s' % (time.strftime('%H:%M:%S'), m), flush=True)


def mockctl(op, **kw):
    global _ctrl
    payload = {'op': op}
    payload.update(kw)
    line = (json.dumps(payload, ensure_ascii=False) + '\n').encode()
    for a in range(2):
        try:
            s = _ctrl or socket.create_connection(('127.0.0.1', CTRL), 5)
            _ctrl = s
            s.sendall(line)
            buf = b''
            while not buf.endswith(b'\n'):
                buf += s.recv(65536)
            return json.loads(buf.decode().strip())
        except Exception:
            try:
                _ctrl.close()
            except Exception:
                pass
            _ctrl = None
            if a == 1:
                raise


def wait(pred, timeout, label):
    t0 = time.time()
    while time.time() - t0 < timeout:
        if pred():
            return True
        time.sleep(0.25)
    log('TIMEOUT ' + label)
    return False


def logtext():
    try:
        return open(MGR, encoding='utf-8', errors='replace').read()
    except Exception:
        return ''


def log_has(pat):
    return re.search(pat, logtext()) is not None


def trace_drops():
    hits = []
    try:
        for line in open(TRACE, encoding='utf-8', errors='replace'):
            if '"DROP_CACHES"' in line:
                hits.append(line.strip())
    except Exception:
        pass
    return hits


def cleanup():
    global gui
    if gui is not None:
        try:
            gui.terminate()
            gui.wait(timeout=5)
        except Exception:
            try:
                gui.kill()
            except Exception:
                pass
        gui = None
    if mock is not None:
        try:
            mock.terminate()
            mock.wait(timeout=5)
        except Exception:
            try:
                mock.kill()
            except Exception:
                pass


def main():
    global gui, mock
    for f in (TRACE, MOCK_OUT):
        try:
            os.remove(f)
        except FileNotFoundError:
            pass
    if os.path.exists(MGR):
        try:
            os.remove(MGR)
        except Exception:
            pass

    mo = open(MOCK_OUT, 'w', encoding='utf-8', errors='replace')
    mock = subprocess.Popen([
        MOCK, '--agent-port', str(AGENT), '--serial-port', str(SERIAL),
        '--ctl-pipe', CTL, '--ctrl-port', str(CTRL), '--trace', TRACE,
    ], stdout=mo, stderr=subprocess.STDOUT)
    if not wait(lambda: os.path.exists(TRACE) and mockctl('ping')['ok'], 10, 'mock ready'):
        log('RESULT=FAIL mock_not_ready')
        return 1
    log('mock ready')

    e = os.environ.copy()
    e.update({
        'P0MGR_TEST': '1',
        'P0MGR_AGENT_HOST': '127.0.0.1',
        'P0MGR_AGENT_PORT': str(AGENT),
        'P0MGR_SERIAL_PORT': str(SERIAL),
        'P0MGR_CTL_PIPE': CTL,
        'P0MGR_SELF_PIPE': SELF_PIPE,
        'P0MGR_FORCE_ATTACH': '1',
        'P0MGR_DISABLE_AMHELPER': '1',
        'P0MGR_RUN_MODE': 'ondemand',
        'P0MGR_IDLE_TIMEOUT_SEC': '0',
        'P0MGR_QMP_PORT': '19999',
    })
    # Ensure default delay 15s is used (no P0MGR_DROPCACHE_DELAY_MS override).
    e.pop('P0MGR_DROPCACHE_DELAY_MS', None)
    e.pop('P0MGR_DROPCACHE', None)
    gui = subprocess.Popen([EXE], env=e, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if not wait(lambda: log_has(r'GUI_READY|ATTACH freezeMask'), 30, 'attach ready'):
        log('RESULT=FAIL attach_not_ready')
        return 1
    log('manager attached')

    for pkg in ('com.demo.alpha', 'com.demo.beta'):
        subprocess.run([EXE, '--launch', pkg], env=e, capture_output=True, timeout=30)
        if not wait(lambda p=pkg: log_has(r'STATE pkg=%s state=Live' % re.escape(p)), 20, pkg + ' live'):
            log('RESULT=FAIL launch_' + pkg)
            return 1
        log('%s Live' % pkg)

    r = mockctl('emit', event='CLOSE_REQ', disp=2, pkg='com.demo.alpha')
    log('emit CLOSE_REQ alpha: %s' % r)
    if not wait(lambda: log_has(r'STATE pkg=com\.demo\.alpha state=NotRunning'), 15, 'alpha closed'):
        log('RESULT=FAIL alpha_not_closed')
        return 1
    t1 = time.time()
    if not wait(lambda: log_has(r'DROPCACHE arm pkg=com\.demo\.alpha delay_ms=15000'), 5, 'alpha arm'):
        log('RESULT=FAIL no_arm_log')
        return 1
    log('alpha closed, timer armed (default 15s)')

    time.sleep(8.0)
    r = mockctl('emit', event='CLOSE_REQ', disp=3, pkg='com.demo.beta')
    log('emit CLOSE_REQ beta: %s' % r)
    if not wait(lambda: log_has(r'STATE pkg=com\.demo\.beta state=NotRunning'), 15, 'beta closed'):
        log('RESULT=FAIL beta_not_closed')
        return 1
    t2 = time.time()
    if not wait(lambda: log_has(r'DROPCACHE reset pkg=com\.demo\.beta delay_ms=15000'), 5, 'beta reset'):
        log('RESULT=FAIL no_reset_log')
        return 1
    log('beta closed, timer reset')

    # After alpha's original deadline (t1+15s) but before beta's deadline (t2+15s):
    target = t1 + 16.0
    if target > time.time():
        time.sleep(target - time.time())
    drops_early = trace_drops()
    has_run_early = log_has(r'DROPCACHE run ')
    log('check before beta deadline: drops=%d run_log=%s' % (len(drops_early), has_run_early))

    remaining = max(0.0, t2 + 15.0 - time.time())
    log('waiting %.1fs for beta deadline' % remaining)
    if remaining:
        time.sleep(remaining)
    ok_run = wait(lambda: log_has(r'DROPCACHE run ok=1'), 5, 'drop run')
    drops_final = trace_drops()
    log('drops final=%d, run_log=%s' % (len(drops_final), ok_run))

    passed = (len(drops_early) == 0 and not has_run_early and
              len(drops_final) == 1 and ok_run)
    gui.terminate()
    gui.wait(timeout=5)
    mock.terminate()
    mock.wait(timeout=5)
    if passed:
        log('RESULT=PASS dropcache_debounce=1 drops=1 delay=15000')
        return 0
    log('RESULT=FAIL dropcache_debounce=0 early=%d final=%d run=%s' %
        (len(drops_early), len(drops_final), ok_run))
    return 1


if __name__ == '__main__':
    try:
        rc = main()
    except Exception as ex:
        log('EXCEPTION %r' % (ex,))
        rc = 1
    finally:
        cleanup()
    sys.exit(rc)