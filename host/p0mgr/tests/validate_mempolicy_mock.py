# -*- coding: utf-8 -*-
"""v0.5 BUG-03 内存管理偏好（p0mgr 侧）mock 验证：

  S1 智能管理关窗：drop_caches -> 独立 FPR（不再因 guest MemAvailable 压力做完整回收）
  S2 智能管理 + 宿主低内存（P0MGR_HOST_LOW_MB 强制触发）：进入宿主低内存压力 -> 触发完整回收
  S3 最小化内存占用关窗：drop_caches -> FPR 合并进完整回收（不单独发 FPR）
  S4 智能管理 reconcile-exit（应用内退出/返回键/被杀）：同样触发 drop_caches + 独立 FPR
  S5 最小化内存占用 reconcile-exit：同样触发 drop_caches + 合并 FPR 的完整回收

用法： python tests/validate_mempolicy_mock.py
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
TRACE = os.path.join(BIN, 'mempolicy-trace.jsonl')
MOCK_OUT = os.path.join(BIN, 'mempolicy-mock.txt')


def log(m):
    print('[%s] %s' % (time.strftime('%H:%M:%S'), m), flush=True)


class Runner:
    def __init__(self, tag, ports, policy, extra_env=None):
        self.tag = tag
        self.agent, self.serial, self.ctrl = ports
        self.ctl_pipe = r'\\.\pipe\p0ctl_pol_' + tag
        self.self_pipe = r'\\.\pipe\p0mgr_pol_' + tag
        self.policy = policy
        self.extra = extra_env or {}
        self.gui = None
        self.mock = None
        self._sock = None

    # ---- mock ctl ----
    def mockctl(self, op, **kw):
        payload = {'op': op}
        payload.update(kw)
        line = (json.dumps(payload, ensure_ascii=False) + '\n').encode()
        for a in range(2):
            try:
                s = self._sock or socket.create_connection(('127.0.0.1', self.ctrl), 5)
                self._sock = s
                s.sendall(line)
                buf = b''
                while not buf.endswith(b'\n'):
                    buf += s.recv(65536)
                return json.loads(buf.decode().strip())
            except Exception:
                try:
                    self._sock.close()
                except Exception:
                    pass
                self._sock = None
                if a == 1:
                    raise

    def logtext(self):
        try:
            return open(MGR, encoding='utf-8', errors='replace').read()
        except Exception:
            return ''

    def log_has(self, pat, since=0):
        return re.search(pat, self.logtext()[since:]) is not None

    def wait(self, pred, timeout, label):
        t0 = time.time()
        while time.time() - t0 < timeout:
            if pred():
                return True
            time.sleep(0.25)
        log('TIMEOUT ' + label)
        return False

    def start(self):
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
        self.mock = subprocess.Popen([
            MOCK, '--agent-port', str(self.agent), '--serial-port', str(self.serial),
            '--ctl-pipe', self.ctl_pipe, '--ctrl-port', str(self.ctrl), '--trace', TRACE,
        ], stdout=mo, stderr=subprocess.STDOUT)
        if not self.wait(lambda: os.path.exists(TRACE) and self.mockctl('ping')['ok'], 10, 'mock ready'):
            return False
        self.env = os.environ.copy()
        self.env.update({
            'P0MGR_TEST': '1',
            'P0MGR_AGENT_HOST': '127.0.0.1',
            'P0MGR_AGENT_PORT': str(self.agent),
            'P0MGR_SERIAL_PORT': str(self.serial),
            'P0MGR_CTL_PIPE': self.ctl_pipe,
            'P0MGR_SELF_PIPE': self.self_pipe,
            'P0MGR_FORCE_ATTACH': '1',
            'P0MGR_DISABLE_AMHELPER': '1',
            'P0MGR_RUN_MODE': 'ondemand',
            'P0MGR_IDLE_TIMEOUT_SEC': '0',
            'P0MGR_QMP_PORT': '19999',
            'P0MGR_DROPCACHE_DELAY_MS': '800',
            'P0MGR_MEM_POLICY': self.policy,
            'P0MGR_HOST_LOW_MB': '0',  # 默认关闭宿主低内存触发，S2 单独打开
        })
        self.env.update(self.extra)
        self.gui = subprocess.Popen([EXE], env=self.env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        return self.wait(lambda: self.log_has(r'GUI_READY|ATTACH freezeMask'), 30, 'attach ready')

    def stop(self):
        if self.gui is not None:
            try:
                self.gui.terminate()
                self.gui.wait(timeout=5)
            except Exception:
                try:
                    self.gui.kill()
                except Exception:
                    pass
            self.gui = None
        if self.mock is not None:
            try:
                self.mock.terminate()
                self.mock.wait(timeout=5)
            except Exception:
                try:
                    self.mock.kill()
                except Exception:
                    pass
            self.mock = None
        try:
            if self._sock:
                self._sock.close()
        except Exception:
            pass
        self._sock = None


def run_s1():
    r = Runner('smart', (17320, 17321, 17322), 'smart')
    try:
        if not r.start():
            return False, 'attach_not_ready'
        subprocess.run([EXE, '--launch', 'com.demo.alpha'], env=r.env, capture_output=True, timeout=30)
        if not r.wait(lambda: r.log_has(r'STATE pkg=com\.demo\.alpha state=Live'), 20, 'alpha live'):
            return False, 'launch'
        lm = len(r.logtext())
        r.mockctl('emit', event='CLOSE_REQ', disp=2, pkg='com.demo.alpha')
        if not r.wait(lambda: r.log_has(r'STATE pkg=com\.demo\.alpha state=NotRunning', since=lm), 15, 'closed'):
            return False, 'close'
        ok_drop = r.wait(lambda: r.log_has(r'DROPCACHE run ok=1', since=lm), 8, 'drop')
        ok_trig = r.wait(lambda: r.log_has(r'FPR trigger reason=close-smart policy=smart', since=lm), 8, 'fpr trigger')
        ok_act = r.wait(lambda: r.log_has(r'FPR (skip|run) reason=close-smart', since=lm), 8, 'fpr action')
        tail = r.logtext()[lm:]
        no_reclaim = re.search(r'RECLAIM (trigger|start) reason=close', tail) is None
        ok = ok_drop and ok_trig and ok_act and no_reclaim
        return ok, 'drop=%s trig=%s act=%s no_close_reclaim=%s' % (ok_drop, ok_trig, ok_act, no_reclaim)
    finally:
        r.stop()


def run_s2():
    r = Runner('hostlow', (17330, 17331, 17332), 'smart', {
        'P0MGR_HOST_LOW_MB': '99999999',
        'P0MGR_HOST_HIGH_MB': '99999999',
        'P0MGR_HOST_RECLAIM_RETRY_SEC': '5',
    })
    try:
        if not r.start():
            return False, 'attach_not_ready'
        r.wait(lambda: r.log_has(r'GUI_READY'), 25, 'gui ready')
        lm = 0  # 宿主压力在 GUI_READY 之后由 worker 轮询判定；检查整份日志
        ok_enter = r.wait(lambda: r.log_has(r'HOSTMEM pressure enter avail_mb=', since=lm), 10, 'pressure enter')
        ok_trig = r.wait(lambda: r.log_has(r'RECLAIM trigger reason=host-low-pressure policy=smart', since=lm), 10, 'host reclaim trigger')
        ok_act = r.wait(lambda: r.log_has(r'RECLAIM (skip|start) reason=host-low-pressure', since=lm), 10, 'host reclaim action')
        ok = ok_enter and ok_trig and ok_act
        return ok, 'enter=%s trigger=%s action=%s' % (ok_enter, ok_trig, ok_act)
    finally:
        r.stop()


def run_s3():
    r = Runner('minimize', (17340, 17341, 17342), 'minimize')
    try:
        if not r.start():
            return False, 'attach_not_ready'
        subprocess.run([EXE, '--launch', 'com.demo.alpha'], env=r.env, capture_output=True, timeout=30)
        if not r.wait(lambda: r.log_has(r'STATE pkg=com\.demo\.alpha state=Live'), 20, 'alpha live'):
            return False, 'launch'
        lm = len(r.logtext())
        r.mockctl('emit', event='CLOSE_REQ', disp=2, pkg='com.demo.alpha')
        if not r.wait(lambda: r.log_has(r'STATE pkg=com\.demo\.alpha state=NotRunning', since=lm), 15, 'closed'):
            return False, 'close'
        ok_drop = r.wait(lambda: r.log_has(r'DROPCACHE run ok=1', since=lm), 8, 'drop')
        ok_merged = r.wait(lambda: r.log_has(r'FPR merged reason=close-minimize policy=minimize', since=lm), 8, 'fpr merged')
        ok_trig = r.wait(lambda: r.log_has(r'RECLAIM trigger reason=close-minimize policy=minimize pkg=com\.demo\.alpha fpr=merged', since=lm), 8, 'reclaim trigger')
        ok_act = r.wait(lambda: r.log_has(r'RECLAIM (skip|start) reason=close-minimize', since=lm), 8, 'reclaim action')
        tail = r.logtext()[lm:]
        no_sep_fpr = re.search(r'FPR (trigger|run|skip) reason=close-(smart|minimize)', tail) is None
        ok = ok_drop and ok_merged and ok_trig and ok_act and no_sep_fpr
        return ok, 'drop=%s merged=%s trigger=%s action=%s no_separate_fpr=%s' % (
            ok_drop, ok_merged, ok_trig, ok_act, no_sep_fpr)
    finally:
        r.stop()


def run_s4():
    r = Runner('smart_exit', (17350, 17351, 17352), 'smart', {
        'P0MGR_EXIT_SILENT_MS': '600',
        'P0MGR_FPR_WAIT_MS': '100',
    })
    try:
        if not r.start():
            return False, 'attach_not_ready'
        subprocess.run([EXE, '--launch', 'com.demo.alpha'], env=r.env, capture_output=True, timeout=30)
        if not r.wait(lambda: r.log_has(r'STATE pkg=com\.demo\.alpha state=Live'), 20, 'alpha live'):
            return False, 'launch'
        lm = len(r.logtext())
        # guest back/in-app exit/crash path: alpha leaves disp2, launcher becomes top
        r.mockctl('settop', disp=0, pkg='com.android.launcher3')
        r.mockctl('cleartop', disp=2)
        ok_close = r.wait(lambda: r.log_has(r'ACT close pkg=com\.demo\.alpha .*reason=reconcile-exit', since=lm), 8, 'reconcile close')
        ok_drop = r.wait(lambda: r.log_has(r'DROPCACHE run ok=1', since=lm), 8, 'drop')
        ok_trig = r.wait(lambda: r.log_has(r'FPR trigger reason=close-smart policy=smart', since=lm), 8, 'fpr trigger')
        tail = r.logtext()[lm:]
        no_reclaim = re.search(r'RECLAIM (trigger|start) reason=close', tail) is None
        ok = ok_close and ok_drop and ok_trig and no_reclaim
        return ok, 'close=%s drop=%s trig=%s no_close_reclaim=%s' % (ok_close, ok_drop, ok_trig, no_reclaim)
    finally:
        r.stop()


def run_s5():
    r = Runner('min_exit', (17360, 17361, 17362), 'minimize', {
        'P0MGR_EXIT_SILENT_MS': '600',
    })
    try:
        if not r.start():
            return False, 'attach_not_ready'
        subprocess.run([EXE, '--launch', 'com.demo.alpha'], env=r.env, capture_output=True, timeout=30)
        if not r.wait(lambda: r.log_has(r'STATE pkg=com\.demo\.alpha state=Live'), 20, 'alpha live'):
            return False, 'launch'
        lm = len(r.logtext())
        r.mockctl('settop', disp=0, pkg='com.android.launcher3')
        r.mockctl('cleartop', disp=2)
        ok_close = r.wait(lambda: r.log_has(r'ACT close pkg=com\.demo\.alpha .*reason=reconcile-exit', since=lm), 8, 'reconcile close')
        ok_drop = r.wait(lambda: r.log_has(r'DROPCACHE run ok=1', since=lm), 8, 'drop')
        ok_trig = r.wait(lambda: r.log_has(r'RECLAIM trigger reason=close-minimize policy=minimize', since=lm), 8, 'reclaim trigger')
        ok = ok_close and ok_drop and ok_trig
        return ok, 'close=%s drop=%s reclaim_trigger=%s' % (ok_close, ok_drop, ok_trig)
    finally:
        r.stop()


def run_s6():
    """关 A 后延迟窗口内马上启动 B：应取消尚未执行的 drop_caches/回收，不得卡住 B。"""
    r = Runner('min_cancel', (17370, 17371, 17372), 'minimize', {
        'P0MGR_DROPCACHE_DELAY_MS': '3000',
    })
    try:
        if not r.start():
            return False, 'attach_not_ready'
        subprocess.run([EXE, '--launch', 'com.demo.alpha'], env=r.env, capture_output=True, timeout=30)
        if not r.wait(lambda: r.log_has(r'STATE pkg=com\.demo\.alpha state=Live'), 20, 'alpha live'):
            return False, 'launch'
        lm = len(r.logtext())
        r.mockctl('emit', event='CLOSE_REQ', disp=2, pkg='com.demo.alpha')
        if not r.wait(lambda: r.log_has(r'STATE pkg=com\.demo\.alpha state=NotRunning', since=lm), 15, 'closed'):
            return False, 'close'
        if not r.wait(lambda: r.log_has(r'DROPCACHE arm pkg=com\.demo\.alpha', since=lm), 8, 'drop armed'):
            return False, 'drop_arm'
        subprocess.run([EXE, '--launch', 'com.demo.beta'], env=r.env, capture_output=True, timeout=30)
        ok_cancel = r.wait(lambda: r.log_has(r'DROPCACHE cancel reason=launch', since=lm), 8, 'drop cancel')
        ok_live = r.wait(lambda: r.log_has(r'STATE pkg=com\.demo\.beta state=Live'), 20, 'beta live')
        time.sleep(3.6)
        tail = r.logtext()[lm:]
        no_reclaim = re.search(r'RECLAIM (trigger|start).*reason=close-minimize', tail) is None
        no_drop = re.search(r'DROPCACHE run ok=1', tail) is None
        ok = ok_cancel and ok_live and no_reclaim and no_drop
        return ok, 'cancel=%s beta_live=%s no_reclaim=%s no_drop=%s' % (
            ok_cancel, ok_live, no_reclaim, no_drop)
    finally:
        r.stop()


def run_s7():
    """关 A 时 B 窗口仍可见：close-minimize 应跳过完整回收，不干扰 B。"""
    r = Runner('min_visible', (17380, 17381, 17382), 'minimize', {
        'P0MGR_DROPCACHE_DELAY_MS': '1200',
    })
    try:
        if not r.start():
            return False, 'attach_not_ready'
        subprocess.run([EXE, '--launch', 'com.demo.alpha'], env=r.env, capture_output=True, timeout=30)
        if not r.wait(lambda: r.log_has(r'STATE pkg=com\.demo\.alpha state=Live'), 20, 'alpha live'):
            return False, 'launch_alpha'
        subprocess.run([EXE, '--launch', 'com.demo.beta'], env=r.env, capture_output=True, timeout=30)
        if not r.wait(lambda: r.log_has(r'STATE pkg=com\.demo\.beta state=Live'), 20, 'beta live'):
            return False, 'launch_beta'
        lm = len(r.logtext())
        r.mockctl('emit', event='CLOSE_REQ', disp=2, pkg='com.demo.alpha')
        if not r.wait(lambda: r.log_has(r'STATE pkg=com\.demo\.alpha state=NotRunning', since=lm), 15, 'closed'):
            return False, 'close'
        ok_skip = r.wait(lambda: r.log_has(r'RECLAIM skip reason=close-minimize visible_app=1', since=lm), 8, 'skip visible')
        time.sleep(0.8)
        tail = r.logtext()[lm:]
        no_reclaim = re.search(r'RECLAIM (trigger|start).*reason=close-minimize', tail) is None
        ok = ok_skip and no_reclaim
        return ok, 'skip=%s no_reclaim=%s' % (ok_skip, no_reclaim)
    finally:
        r.stop()


def main():
    all_ok = True
    for name, fn in (('S1_smart_close', run_s1), ('S2_smart_host_low', run_s2), ('S3_minimize_close', run_s3),
                     ('S4_smart_reconcile_exit', run_s4), ('S5_minimize_reconcile_exit', run_s5),
                     ('S6_minimize_launch_cancel', run_s6), ('S7_minimize_visible_skip', run_s7)):
        try:
            ok, detail = fn()
        except Exception as ex:
            ok, detail = False, repr(ex)
        log('%s %s (%s)' % (name, 'PASS' if ok else 'FAIL', detail))
        all_ok = all_ok and ok
    log('RESULT=%s' % ('PASS' if all_ok else 'FAIL'))
    return 0 if all_ok else 1


if __name__ == '__main__':
    sys.exit(main())