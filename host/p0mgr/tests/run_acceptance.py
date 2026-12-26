#!/usr/bin/env python3
"""TK-S4-A mock 验收（离线）：驱动 p0mgr.exe + p0mock.exe，断言工单第 2/3/4 条。

覆盖：
  1  单实例（双开只留一 GUI）
  2  attach 编排（ENUM + HIDE 全池窗）
  3  打开命令序：SET_APP → SHOW → am start；对账后 Live
  4  屏分配（三池窗 0/2/3）
  5  重复打开已 Live → 只 SHOW，不重发 am start
  6  CLOSE_REQ → force-stop + HIDE + CLEAR_APP
  7  根返回退出（对账 top 变化）→ 同 close 收尾
  8  池满 → LRU victim、FREEZE_APP 成功才换入（§42）
  9  CAPTURE 返回 ERR → 降级冻帧继续换入（§35，旧"中止"会让池满死循环）
 10  冷启编排：GUI 本体闲置不拉实例；--launch 起 APP 才 spawn 启动脚本 + boot_completed 轮询（0,0,1）
 11  快捷方式：.lnk 目标/参数/图标 + 双击（ShellExecute）触发转发
 12  零依赖自查：静态 CRT、无第三方 DLL 依赖；arm64 产物存在且为 ARM64
用法： python tests/run_acceptance.py [--keep]
"""
import ctypes
from ctypes import wintypes
import json
import os
import re
import shutil
import socket
import struct
import threading
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.join(ROOT, 'bin', 'x64')
EXE = os.path.join(BIN, 'p0mgr.exe')
MOCK = os.path.join(BIN, 'p0mock.exe')
ARM64_EXE = os.path.join(ROOT, 'bin', 'arm64', 'p0mgr.exe')
LOG = os.path.join(BIN, 'logs', 'p0mgr.log')
TRACE = os.path.join(BIN, 'mock-trace.jsonl')
MARKER = os.path.join(BIN, 'mock-launch-invoked.txt')
LAUNCH_SCRIPT = os.path.join(ROOT, 'tests', 'mock-launch.ps1')

CTL_PIPE = r'\\.\pipe\p0ctl_mock'   # 避开运行中 QEMU 的真实 p0ctl（TK-C 已实现）
CTRL_PORT = 17104
SELF_PIPE = r'\\.\pipe\p0mgr'
AGENT_PORT = 17103
SERIAL_PORT = 7102

FAILS = []
STEPS = []


LOGFILE = None
T0 = time.time()


def log(msg):
    print('%7.2fs %s' % (time.time() - T0, msg), flush=True)
    if LOGFILE:
        LOGFILE.write(msg + '\n')
        LOGFILE.flush()


def check(cond, msg, detail=''):
    if cond:
        STEPS.append((True, msg))
        print('%7.2fs   PASS %s' % (time.time() - T0, msg), flush=True)
    else:
        STEPS.append((False, msg))
        FAILS.append(msg + ((' | ' + str(detail)) if detail else ''))
        print('%7.2fs   FAIL %s %s' % (time.time() - T0, msg, detail), flush=True)


# ---------- 管道 / trace / log ----------
def pipe_call(pipe, obj, timeout=10.0):
    fd = os.open(pipe, os.O_RDWR | os.O_BINARY)
    try:
        data = obj.encode('utf-8')
        os.write(fd, struct.pack('<I', len(data)) + data)
        deadline = time.time() + timeout
        buf = b''
        while len(buf) < 4:
            if time.time() > deadline:
                raise TimeoutError('pipe header timeout')
            buf += os.read(fd, 4 - len(buf))
        n = struct.unpack('<I', buf)[0]
        body = b''
        while len(body) < n:
            if time.time() > deadline:
                raise TimeoutError('pipe body timeout')
            body += os.read(fd, n - len(body))
        return json.loads(body.decode('utf-8'))
    finally:
        os.close(fd)


_ctrl_sock = None


def _ctrl_conn():
    global _ctrl_sock
    if _ctrl_sock is None:
        s = socket.create_connection(('127.0.0.1', CTRL_PORT), timeout=5)
        _ctrl_sock = s
    return _ctrl_sock


def mockctl(op, **kw):
    """控制通道（mock 专用，TCP 17104，行分隔 JSON；不属于冻结协议）。"""
    global _ctrl_sock
    payload = {'op': op}
    payload.update(kw)
    line = (json.dumps(payload, ensure_ascii=False) + '\n').encode('utf-8')
    for attempt in range(2):
        try:
            s = _ctrl_conn()
            s.sendall(line)
            buf = b''
            while not buf.endswith(b'\n'):
                chunk = s.recv(65536)
                if not chunk:
                    raise EOFError('ctrl closed')
                buf += chunk
            return json.loads(buf.decode('utf-8').strip())
        except Exception:
            try:
                _ctrl_sock.close()
            except Exception:
                pass
            _ctrl_sock = None
            if attempt == 1:
                raise


def read_trace():
    out = []
    if not os.path.exists(TRACE):
        return out
    with open(TRACE, 'r', encoding='utf-8', errors='replace') as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            line = line[line.find('{'):]  # 去掉 "TRACE " 前缀（若有）
            try:
                out.append(json.loads(line))
            except Exception:
                pass
    return out


def trace_mark():
    t = read_trace()
    return (t[-1]['seq'] if t else 0)


def trace_since(mark):
    return [e for e in read_trace() if e['seq'] > mark]


def read_log():
    if not os.path.exists(LOG):
        return []
    with open(LOG, 'r', encoding='utf-8', errors='replace') as f:
        return f.read().splitlines()


def log_has(pat, since=0):
    lines = read_log()
    rx = re.compile(pat)
    for l in lines[since:]:
        if rx.search(l):
            return True
    return False


def log_count(pat):
    rx = re.compile(pat)
    return sum(1 for l in read_log() if rx.search(l))


def wait_for(pred, timeout=15.0, desc='', interval=0.2):
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            if pred():
                return True
        except Exception as e:  # noqa
            log('    (wait error: %r)' % (e,))
        time.sleep(interval)
    log('    (timeout waiting for %s after %.1fs)' % (desc, timeout))
    return False


def wait_trace(mark, pred, timeout=15.0, desc=''):
    return wait_for(lambda: any(pred(e) for e in trace_since(mark)), timeout, desc)


# ---------- 浏览器直通桥接（17006 同构测试端口） ----------
BROWSER_PORT = 17105
BROWSER_OFF_PORT = 17106


def browser_call_raw(raw, port=None, timeout=6.0):
    """Send one frame (4B LE length + payload bytes); return parsed JSON dict or None."""
    port = port or BROWSER_PORT
    s = socket.create_connection(('127.0.0.1', port), timeout=timeout)
    try:
        s.settimeout(timeout)
        s.sendall(struct.pack('<I', len(raw)) + raw)
        hdr = b''
        while len(hdr) < 4:
            c = s.recv(4 - len(hdr))
            if not c:
                return None
            hdr += c
        n = struct.unpack('<I', hdr)[0]
        body = b''
        while len(body) < n:
            c = s.recv(n - len(body))
            if not c:
                return None
            body += c
        return json.loads(body.decode('utf-8'))
    finally:
        s.close()


def browser_call(obj, port=None):
    return browser_call_raw(json.dumps(obj, ensure_ascii=False).encode('utf-8'), port)


def browser_wait_port(port, timeout=15.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            s = socket.create_connection(('127.0.0.1', port), timeout=0.5)
            s.close()
            return True
        except Exception:
            time.sleep(0.2)
    return False


# ---------- 进程 ----------
def base_env(cold=False):
    e = dict(os.environ)
    e.update({
        'P0MGR_TEST': '1',
        # 管理器默认运行模式已改为 always；离线验收的“冷启闲置不拉实例”场景显式用 ondemand。
        'P0MGR_RUN_MODE': 'ondemand',
        'P0MGR_AGENT_HOST': '127.0.0.1',
        'P0MGR_AGENT_PORT': str(AGENT_PORT),
        'P0MGR_SERIAL_PORT': str(SERIAL_PORT),
        'P0MGR_CTL_PIPE': CTL_PIPE,
        'P0MGR_FREEZE_MASK': '0',  # 冻结遮罩默认改为勾选；旧流程用显式 0 保持实时帧，8b 单独设 1
        'P0MGR_LAUNCH_SCRIPT': LAUNCH_SCRIPT,
        'P0MGR_DISABLE_AMHELPER': '1',  # §44: mock has no guest helper; serial paths under test
        # 跨应用跳转要搬 guest task（AmHelper MOVETASK）；mock 没有 guest helper，
        # 用 fake 让对账侧的“保留原窗口 + 开新窗口”逻辑可测（见 6c）。
        'P0MGR_MOVETASK_FAKE': '1',
        # 无返回键证据的退出静默确认时长（默认 8000；测试收短以控时长）
        'P0MGR_EXIT_SILENT_MS': '3500',
        # 浏览器直通桥：测试端口 + dryrun（不真的拉起 Windows 浏览器）
        'P0MGR_BROWSER_PORT': str(BROWSER_PORT),
        'P0MGR_BROWSER_DRYRUN': '1',
        # 文件共享 FileService：测试端口，避免占用默认 17007
        'P0MGR_FILES_PORT': '17108',
    })
    if cold:
        e['P0MGR_FORCE_COLD'] = '1'
        e.pop('P0MGR_FORCE_ATTACH', None)
    else:
        e['P0MGR_FORCE_ATTACH'] = '1'
        e.pop('P0MGR_FORCE_COLD', None)
    return e


def count_p0mgr():
    try:
        out = subprocess.check_output(['tasklist', '/FI', 'IMAGENAME eq p0mgr.exe', '/FO', 'CSV', '/NH'],
                                      text=True, errors='replace')
    except Exception:
        return -1
    return sum(1 for l in out.splitlines() if 'p0mgr.exe' in l)


def run_cli(args, env, timeout=40):
    p = subprocess.run([EXE] + args, env=env, timeout=timeout, capture_output=True, text=True,
                       encoding='utf-8', errors='replace')
    return p.returncode, (p.stdout or '') + (p.stderr or '')


def cleanup():
    # 先杀残留（否则单实例 Mutex/管道被占，整轮假失败）
    for _ in range(3):
        subprocess.run(['taskkill', '/F', '/IM', 'p0mgr.exe'], capture_output=True)
        subprocess.run(['taskkill', '/F', '/IM', 'p0mock.exe'], capture_output=True)
        time.sleep(0.3)
    # 确认 p0ctl 管道名未被别的进程占用（多进程可同名建实例，残留 mock 会抢答）
    for _ in range(20):
        try:
            fd = os.open(CTL_PIPE, os.O_RDWR | os.O_BINARY)
            os.close(fd)
            subprocess.run(['taskkill', '/F', '/IM', 'p0mock.exe'], capture_output=True)
            time.sleep(0.3)
        except OSError:
            break
    for d in ('logs', 'data', 'snaps', os.path.join('data','icons')):
        os.makedirs(os.path.join(BIN, d), exist_ok=True)
    # 用截断而非删目录（沙箱对目录删除有安全策略）
    open(LOG, 'w', encoding='utf-8').close()
    for f in (TRACE, MARKER):
        try:
            if os.path.exists(f):
                os.remove(f)
        except Exception:
            pass
    for d in (os.path.join(BIN, 'data'), os.path.join(BIN, 'snaps')):
        if os.path.isdir(d):
            for name in os.listdir(d):
                p = os.path.join(d, name)
                try:
                    os.remove(p)
                except Exception:
                    pass


def main():
    global LOGFILE
    LOGFILE = open(os.path.join(ROOT, 'tests', 'acceptance-run.log'), 'w', encoding='utf-8')
    keep = '--keep' in sys.argv
    for f in (EXE, MOCK):
        if not os.path.exists(f):
            print('缺少产物：%s（先跑 build.ps1）' % f)
            return 2
    cleanup()

    # ---------- 0. 浏览器直通：总开关关闭（P0MGR_BROWSER=0 → disabled） ----------
    log('== 0. 浏览器直通桥：P0MGR_BROWSER=0 时返回 disabled')
    env_off = base_env()
    env_off['P0MGR_BROWSER'] = '0'
    env_off['P0MGR_BROWSER_PORT'] = str(BROWSER_OFF_PORT)
    offp = subprocess.Popen([EXE], env=env_off, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        ok = browser_wait_port(BROWSER_OFF_PORT, 20)
        check(ok, 'P0MGR_BROWSER=0 时桥接仍监听（返回 disabled 而非拒绝连接）')
        if ok:
            r = browser_call({'v': 1, 'op': 'open', 'url': 'https://example.com/a', 'pkg': 'com.demo.alpha'},
                             port=BROWSER_OFF_PORT)
            check(r is not None and r.get('ok') is False and r.get('err') == 'disabled',
                  '总开关关闭：open → disabled', r)
            r2 = browser_call({'v': 1, 'op': 'open', 'url': 'ftp://example.com/x', 'pkg': 'com.demo.alpha'},
                              port=BROWSER_OFF_PORT)
            check(r2 is not None and r2.get('err') == 'disabled', '总开关关闭优先于 URL 校验（先回 disabled）', r2)
    finally:
        try:
            offp.kill()
        except Exception:
            pass
        time.sleep(0.5)
    # 清掉 off 实例的日志，避免影响主实例的断言基线
    open(LOG, 'w', encoding='utf-8').close()

    log('== 启动 mock 假服务端')
    mock_out = open(os.path.join(BIN, 'mock-stdout.txt'), 'w', encoding='utf-8', errors='replace')
    mock = subprocess.Popen([MOCK, '--agent-port', str(AGENT_PORT), '--serial-port', str(SERIAL_PORT),
                             '--ctl-pipe', CTL_PIPE, '--ctrl-port', str(CTRL_PORT), '--trace', TRACE],
                            stdout=mock_out, stderr=subprocess.STDOUT)
    ok = wait_for(lambda: os.path.exists(TRACE) and mockctl('ping')['ok'], 10, 'MOCK_READY')
    if not ok:
        print('mock 未能就绪')
        mock.kill()
        return 2
    check(True, 'mock 假服务端就绪（agent %d / serial %d / p0ctl / ctrl）' % (AGENT_PORT, SERIAL_PORT))

    gui = None
    _gui_state = {'proc': None, 'reported': False}

    def gui_watch():
        while True:
            p = _gui_state['proc']
            if p is not None and not _gui_state['reported']:
                rc = p.poll()
                if rc is not None:
                    _gui_state['reported'] = True
                    log('    !! GUI 进程退出 rc=%s (t=%.1f)' % (rc, time.time() - _t0))
                    break
            time.sleep(0.2)

    _t0 = time.time()
    threading.Thread(target=gui_watch, daemon=True).start()

    try:
        # ---------- 1. 单实例 + attach ----------
        log('== 1. 单实例 + attach 编排')
        gui = subprocess.Popen([EXE], env=base_env(), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        _gui_state['proc'] = gui
        log('    GUI pid=%d' % gui.pid)
        ok = wait_for(lambda: log_has(r'GUI_READY'), 60, 'GUI_READY')
        check(ok, 'GUI 启动并完成 attach（GUI_READY）')
        hide_cnt = sum(1 for e in read_trace() if e['cmd'] == 'HIDE')
        enum_cnt = sum(1 for e in read_trace() if e['cmd'] == 'ENUM')
        check(enum_cnt >= 1, 'attach 发出 ENUM', enum_cnt)
        check(hide_cnt == 4, 'attach HIDE 全池窗（4 个，含被屏蔽主屏）', hide_cnt)
        ms = [e for e in read_trace() if e['cmd'] == 'SET_MAIN_SHIELD']
        check(ms and ms[-1]['args'].get('on') == 1, 'attach 下发 SET_MAIN_SHIELD on=1', ms[-1:])
        check(mockctl('state').get('mainShield') is True, 'mock 主屏屏蔽已开启')
        apps_in_catalog = log_has(r'CATALOG saved apps=5')
        check(apps_in_catalog, 'Agent LIST 拉取 5 个假应用并落 catalog')
        check(os.path.exists(os.path.join(BIN, 'data', 'icons', 'com.demo.alpha.ico')), '目录图标已生成 .ico')

        # ---------- 1b. 浏览器直通桥：协议校验/透传/去重/异常不崩 ----------
        log('== 1b. 浏览器直通桥（测试端口 %d；dryrun）' % BROWSER_PORT)
        check(log_has(r'BROWSER listen ok=1 port=%d' % BROWSER_PORT), '桥接监听日志 BROWSER listen ok=1')
        r = browser_call({'v': 1, 'op': 'open', 'url': 'https://example.com/a?b=1#c', 'pkg': 'com.demo.alpha'})
        check(r is not None and r.get('ok') is True, 'https + 查询串 + fragment → ok', r)
        r = browser_call({'v': 1, 'op': 'open', 'url': 'HTTP://Example.com/x?q=1', 'pkg': 'com.demo.alpha'})
        check(r is not None and r.get('ok') is True, 'http 大写 scheme → ok', r)
        exact = 'https://e.com/' + 'a' * (8192 - len('https://e.com/'))
        r = browser_call({'v': 1, 'op': 'open', 'url': exact, 'pkg': 'com.demo.alpha'})
        check(r is not None and r.get('ok') is True, '恰好 8192 字节 URL → ok（不截断）', r)
        r = browser_call({'v': 1, 'op': 'open', 'url': exact + 'a', 'pkg': 'com.demo.alpha'})
        check(r is not None and r.get('err') == 'too_long', '8193 字节 URL → too_long', r)
        for u in ('file:///etc/passwd', 'javascript:alert(1)', 'mailto:a@b.c', 'intent://x#Intent;end'):
            r = browser_call({'v': 1, 'op': 'open', 'url': u, 'pkg': 'com.demo.alpha'})
            check(r is not None and r.get('err') == 'bad_scheme', '非 http(s) 拒绝：%s → bad_scheme' % u, r)
        for label, u in (('CRLF', 'https://e.com/a\r\nb'), ('NUL', 'https://e.com/a\x00b'), ('空主机', 'https://')):
            r = browser_call({'v': 1, 'op': 'open', 'url': u, 'pkg': 'com.demo.alpha'})
            check(r is not None and r.get('err') == 'bad_url', '%s → bad_url' % label, r)
        # 去重：500ms 内同 (pkg,url) 只 open 一次，第二次 ok+dup
        dup_url = 'https://example.com/dedupe?' + str(int(time.time() * 1000))
        before = log_count(r'BROWSER open ok=1')
        r1 = browser_call({'v': 1, 'op': 'open', 'url': dup_url, 'pkg': 'com.demo.beta'})
        r2 = browser_call({'v': 1, 'op': 'open', 'url': dup_url, 'pkg': 'com.demo.beta'})
        after = log_count(r'BROWSER open ok=1')
        check(r1 is not None and r1.get('ok') is True and r2 is not None and r2.get('dup') is True,
              '同 (pkg,url) 500ms 内重复 → 第二次 dup:true', (r1, r2))
        check(after - before == 1, '去重只触发一次 BROWSER open 记录', after - before)
        r = browser_call({'v': 2, 'op': 'open', 'url': 'https://e.com/', 'pkg': 'x'})
        check(r is not None and r.get('err') == 'bad_version', 'v=2 → bad_version', r)
        r = browser_call({'v': 1, 'op': 'nope', 'url': 'https://e.com/'})
        check(r is not None and r.get('err') == 'bad_op', 'op=nope → bad_op', r)
        r = browser_call_raw(b'not-json')
        check(r is not None and r.get('err') == 'bad_json', '坏 JSON → bad_json（不崩）', r)
        # 畸形帧：len=0 与超大声明，连接被关，桥接继续服务
        for bad in (b'\x00\x00\x00\x00', struct.pack('<I', 20000)):
            try:
                s = socket.create_connection(('127.0.0.1', BROWSER_PORT), timeout=3)
                s.sendall(bad)
                s.settimeout(3)
                try:
                    s.recv(16)
                except Exception:
                    pass
                s.close()
            except Exception:
                pass
        r = browser_call({'v': 1, 'op': 'open', 'url': 'https://example.com/after-bad-frames', 'pkg': 'com.demo.gamma'})
        check(r is not None and r.get('ok') is True, '畸形帧后桥接仍可用', r)
        # 并发 4 连接
        import concurrent.futures
        urls = ['https://example.com/conc%d?t=%d' % (i, int(time.time() * 1000)) for i in range(4)]
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as ex:
            rs = list(ex.map(lambda u: browser_call({'v': 1, 'op': 'open', 'url': u, 'pkg': 'com.demo.alpha'}), urls))
        check(all(x is not None and x.get('ok') is True for x in rs), '4 条并发请求全部 ok', rs)
        check(log_has(r'BROWSER open ok=1 pkg=com\.demo\.alpha host=example\.com path=/a qlen=3 flen=1 len=27'),
              '日志记录 host/path/qlen/flen/len（查询串脱敏）')
        check(not log_has(r'qlen=3.*url=https://example\.com/a\?b=1'), '默认不记录完整 URL（未开 browserDebugLog）')

        rc2, out2 = run_cli([], base_env())
        time.sleep(1.0)
        n = count_p0mgr()
        check(n == 1, '双开只留一个 GUI 实例', 'p0mgr 进程数=%d rc=%d' % (n, n))
        check(gui.poll() is None, '驻留实例未退出')

        # ---------- 2. 打开命令序 ----------
        log('== 2. 打开 alpha：SET_APP（绑定即显示）→ am start')
        mark = trace_mark()
        rc, out = run_cli(['--launch', 'com.demo.alpha'], base_env())
        check(rc == 0, '--launch 转发进程退出码 0', rc)
        ok = wait_trace(mark, lambda e: e['cmd'] == 'AM_START' and e['args'].get('pkg') == 'com.demo.alpha', 20,
                        'am start alpha')
        check(ok, 'am start com.demo.alpha 已下发')
        wait_trace(mark, lambda e: e['cmd'] == 'REVEAL_APP' and e['args'].get('pkg') == 'com.demo.alpha', 20,
                   'reveal alpha')
        ev = trace_since(mark)
        seq = {}
        for e in ev:
            if e['cmd'] == 'SET_APP' and e['args'].get('dispGuest') is not None:
                seq.setdefault('SET_APP', e['seq'])
            if e['cmd'] == 'SHOW':
                seq.setdefault('SHOW', e['seq'])
            if e['cmd'] == 'AM_START' and e['args'].get('pkg') == 'com.demo.alpha':
                seq.setdefault('AM_START', e['seq'])
        dA = None
        for e in ev:
            if e['cmd'] == 'AM_START' and e['args'].get('pkg') == 'com.demo.alpha':
                dA = e['args'].get('disp')
        check('SET_APP' in seq and 'AM_START' in seq and
              seq['SET_APP'] < seq['AM_START'],
              '命令序 SET_APP（绑定即显示）< am start', seq)
        gate_seq = [e['seq'] for e in ev if e['cmd'] == 'INPUT_GATE' and e['args'].get('on') == 1]
        rev_seq = [e['seq'] for e in ev if e['cmd'] == 'REVEAL_APP' and e['args'].get('pkg') == 'com.demo.alpha']
        check(gate_seq and 'AM_START' in seq and gate_seq[0] < seq['AM_START'],
              '§36 am start 前先 INPUT_GATE 持门（点击不漏进上一个 app）', gate_seq)
        check(rev_seq and 'AM_START' in seq and rev_seq[0] > seq['AM_START'],
              '§36 WaitTop 确认后 REVEAL_APP 才揭示 GL', rev_seq)
        check(dA in (2, 3, 4), '目标屏为池屏之一（guest 2/3/4，主屏 0 被屏蔽）', dA)
        if dA is None:
            check(False, 'alpha 未拿到目标屏（后续断言无意义）')
        else:
            check(wait_for(lambda: log_has(r'STATE pkg=com\.demo\.alpha state=Live disp=%d' % dA), 10),
                  'alpha 对账确认后置 Live（disp=%s）' % dA)

        # ---------- 3. 第二/第三个应用 ----------
        log('== 3. 屏分配：beta/gamma 各占一屏')
        disp = {}
        for pkg in ('com.demo.beta', 'com.demo.gamma'):
            m = trace_mark()
            rc, _ = run_cli(['--launch', pkg], base_env())
            ok = wait_trace(m, lambda e, p=pkg: e['cmd'] == 'AM_START' and e['args'].get('pkg') == p, 20, pkg)
            check(ok and rc == 0, '打开 %s（rc=%d）' % (pkg, rc))
            for e in trace_since(m):
                if e['cmd'] == 'AM_START' and e['args'].get('pkg') == pkg:
                    disp[pkg] = e['args'].get('disp')
        disp['com.demo.alpha'] = dA
        check(len(set(disp.values())) == 3 and set(disp.values()) <= {2, 3, 4},
              '三应用占用三块不同副屏（2/3/4）', disp)

        # ---------- 4. 重复打开已 Live ----------
        log('== 4. 重复打开 Live 应用：只 SHOW')
        m = trace_mark()
        rc, _ = run_cli(['--launch', 'com.demo.alpha'], base_env())
        time.sleep(2.5)
        ev = trace_since(m)
        has_show = any(e['cmd'] == 'SHOW' and e['args'].get('pkg') == 'com.demo.alpha' for e in ev)
        has_start = any(e['cmd'] == 'AM_START' for e in ev)
        check(rc == 0 and has_show, '重复打开只发 SHOW（按包）')
        check(not has_start, '重复打开不重发 am start')
        check(log_has(r'ACT show-only pkg=com\.demo\.alpha'), '日志记录 show-only 分支')

        # ---------- 5. CLOSE_REQ ----------
        log('== 5. CLOSE_REQ → force-stop + HIDE + CLEAR_APP')
        dB = disp['com.demo.beta']
        m = trace_mark()
        r = mockctl('emit', event='CLOSE_REQ', disp=dB)
        check(r.get('ok'), 'CLOSE_REQ 事件已投递', r)
        ok = wait_for(lambda: log_has(r'EVENT CLOSE_REQ disp=%d pkg=com\.demo\.beta' % dB), 10)
        check(ok, '管理器收到 CLOSE_REQ（disp=%d）' % dB)
        wait_for(lambda: any(e['cmd'] == 'AM_FORCE_STOP' and e['args'].get('pkg') == 'com.demo.beta'
                             for e in trace_since(m)), 10, 'force-stop beta')
        wait_for(lambda: any(e['cmd'] == 'CLEAR_APP' and e['args'].get('dispGuest') == dB
                             for e in trace_since(m)), 10, 'clear_app beta')
        ev = trace_since(m)
        order = [e['cmd'] for e in ev if e['cmd'] in ('AM_FORCE_STOP', 'HIDE', 'CLEAR_APP')]
        check(order[:2] == ['AM_FORCE_STOP', 'CLEAR_APP'] and 'HIDE' not in order[:2],
              'close 时序 force-stop → CLEAR_APP（按包关框，无 HIDE）', order[:2])
        check(wait_for(lambda: log_has(r'STATE pkg=com\.demo\.beta state=NotRunning'), 8), 'beta 状态回 NotRunning')

        # ---------- 6. 根返回退出（对账 + 返回键证据） ----------
        log('== 6. 根返回退出：宿主返回键证据（BACK_KEY）→ 短确认 close 收尾')
        dG = disp['com.demo.gamma']
        m = trace_mark()
        lm = len(read_log())
        # 真实场景里 app 退出后这块屏 tops 整块缺失（不是变桌面），按这个形态模拟
        mockctl('cleartop', disp=dG)
        r = mockctl('emit', event='BACK_KEY', disp=dG, pkg='com.demo.gamma')
        check(r.get('ok'), 'BACK_KEY 事件已投递', r)
        check(wait_for(lambda: log_has(r'EVENT BACK_KEY disp=%d pkg=com\.demo\.gamma' % dG, since=lm), 8),
              '管理器收到 BACK_KEY（disp=%d）' % dG)
        ok = wait_for(lambda: log_has(r'RECON exit pkg=com\.demo\.gamma.*返回键证据', since=lm), 10,
                      'reconcile exit (back)')
        check(ok, '有返回键证据 + top 缺失：对账快速判退（返回键证据+重扫复核）')
        wait_for(lambda: any(e['cmd'] == 'AM_FORCE_STOP' and e['args'].get('pkg') == 'com.demo.gamma'
                             for e in trace_since(m)), 10, 'force-stop gamma')
        check(any(e['cmd'] == 'AM_FORCE_STOP' and e['args'].get('pkg') == 'com.demo.gamma' for e in trace_since(m)),
              '退出后执行 force-stop')
        check(wait_for(lambda: log_has(r'STATE pkg=com\.demo\.gamma state=NotRunning', since=lm), 8),
              'gamma 状态回 NotRunning')

        # ---------- 6a. 无返回键证据：静默确认（长）才退出，短窗不误杀 ----------
        log('== 6a. 无 BACK_KEY：top 缺失持续满静默期才退出，短确认窗口不误杀')
        m = trace_mark()
        lm = len(read_log())
        rc, _ = run_cli(['--launch', 'com.demo.gamma'], base_env())
        ok = wait_for(lambda: log_has(r'STATE pkg=com\.demo\.gamma state=Live', since=lm), 15, 'gamma relaunch')
        dG2 = None
        for e in trace_since(m):
            if e['cmd'] == 'AM_START' and e['args'].get('pkg') == 'com.demo.gamma':
                dG2 = e['args'].get('disp')
        check(ok and dG2 in (2, 3, 4), 'gamma 重新打开拿到池屏', dG2)
        time.sleep(2.5)  # 让一个对账周期看到 gamma top（topSeen_）
        mockctl('cleartop', disp=dG2)
        time.sleep(2.3)
        check(not log_has(r'RECON exit pkg=com\.demo\.gamma', since=lm),
              'top 缺失但无返回键证据：短确认窗口内不判退出（不误杀）')
        check(log_has(r'STATE pkg=com\.demo\.gamma state=Live', since=lm), 'gamma 仍是 Live（未误杀）')
        ok = wait_for(lambda: log_has(r'RECON exit pkg=com\.demo\.gamma.*静默确认', since=lm), 12,
                      'reconcile exit (silent)')
        check(ok, '静默期（P0MGR_EXIT_SILENT_MS=3500）满后判退（静默确认+重扫复核）')
        check(wait_for(lambda: log_has(r'STATE pkg=com\.demo\.gamma state=NotRunning', since=lm), 8),
              'gamma 状态回 NotRunning')

        # ---------- 6b. 跨应用跳转：系统 transient 沿用原窗口 ----------
        log('== 6b. 跳转设置/安装器：沿用原窗口（不换窗、不判退出）')
        mA = disp['com.demo.alpha']
        m = trace_mark()
        lm = len(read_log())
        mockctl('settop', disp=mA, pkg='com.android.packageinstaller')
        ok = wait_for(lambda: log_has(r'RECON transient disp=%d' % mA, since=lm), 14, 'transient keep')
        check(ok, '安装器盖顶：对账沿用原窗口（RECON transient）')
        mockctl('settop', disp=mA, pkg='com.android.settings')
        time.sleep(4.5)
        ev = trace_since(m)
        check(not [e for e in ev if e['cmd'] in ('AM_FORCE_STOP', 'CLEAR_APP')],
              '设置/安装器顶层不触发 force-stop / CLEAR_APP', [e['cmd'] for e in ev])
        check(not log_has(r'RECON exit pkg=com\.demo\.alpha', since=lm), 'alpha 未被判退出')
        check(not log_has(r'STATE pkg=com\.demo\.alpha state=Snapshot', since=lm), 'alpha 未被压成快照')
        check(log_has(r'STATE pkg=com\.demo\.alpha state=Live'), 'alpha 仍为 Live（窗口归它）')
        check(not any(e['cmd'] == 'SET_APP' for e in ev), '没有重新 SET_APP（窗口身份不变）',
              [e['cmd'] for e in ev])
        # 目录外的顶层（商店/系统组件等）同样沿用窗口，避免连跳时抢窗换标题
        mockctl('settop', disp=mA, pkg='com.vendor.unknownapp')
        ok = wait_for(lambda: log_has(r'RECON unknown-top disp=%d' % mA, since=lm), 14, 'unknown-top keep')
        check(ok, '目录外应用盖顶：同样沿用原窗口（RECON unknown-top）')
        mockctl('settop', disp=mA, pkg='com.demo.alpha')
        time.sleep(2.5)

        # ---------- 6c. 真正的跨应用跳转：原窗口保留 + 新窗口打开 ----------
        log('== 6c. A 里打开 B：alpha 原窗口保留，beta 在另一块屏开新窗')
        m = trace_mark()
        lm = len(read_log())
        mockctl('settop', disp=mA, pkg='com.demo.beta')
        ok = wait_for(lambda: log_has(r'RECON switch new-window disp=%d' % mA, since=lm), 25, 'new-window')
        check(ok, '跳转：给 beta 开了新窗口（RECON switch new-window）')
        check(log_has(r'RECON switch-pending disp=%d' % mA, since=lm),
              '跳转先挂起一轮确认（滤掉跑分软件连跳抖动）')
        ev = trace_since(m)
        setapp = [e for e in ev if e['cmd'] == 'SET_APP' and e['args'].get('pkg') == 'com.demo.beta']
        check(len(setapp) == 1, 'beta 只被绑定一次（新窗口）', [e['args'] for e in setapp])
        newdisp = setapp[0]['args'].get('dispGuest') if setapp else None
        check(newdisp in (2, 3, 4) and newdisp != mA, 'beta 的新窗口落在另一块池屏上', (newdisp, mA))
        check(not any(e['cmd'] == 'SET_APP' and e['args'].get('dispGuest') == mA for e in ev),
              'alpha 的原窗口没有被重绑（保留原窗口）')
        check(not any(e['cmd'] in ('AM_FORCE_STOP', 'CLEAR_APP') for e in ev),
              '跳转不 force-stop / 不清窗口', [e['cmd'] for e in ev])
        check(not log_has(r'STATE pkg=com\.demo\.alpha state=Snapshot', since=lm), 'alpha 没有被压成快照')
        check(log_has(r'MOVETASK pkg=com\.demo\.beta toDisp=%s' % newdisp),
              '先搬 task 到新屏，再绑窗口')
        check(wait_for(lambda: log_has(r'STATE pkg=com\.demo\.beta state=Live'), 10), 'beta 转 Live（新窗口）')
        # guest 侧任务已经在新屏：把 mock 的 top 跟上去，模拟真实跳转后的状态
        mockctl('settop', disp=newdisp, pkg='com.demo.beta')
        time.sleep(2.5)
        ev2 = trace_since(m)
        check(not [e for e in ev2 if e['cmd'] in ('AM_FORCE_STOP', 'CLEAR_APP')],
              '跳转落定后一个对账周期内两窗都活着', [e['cmd'] for e in ev2])
        check(log_has(r'STATE pkg=com\.demo\.alpha state=Live'),
              'alpha 仍是 Live（自己的窗口）')
        # 清理：guest 那边 task 已挪走 → 原屏回到 alpha；再关掉 beta 的新窗口
        mockctl('settop', disp=mA, pkg='com.demo.alpha')
        time.sleep(2.2)
        lm2 = len(read_log())
        r = mockctl('emit', event='CLOSE_REQ', disp=newdisp)
        check(r.get('ok'), '关闭 beta 新窗口事件已投递', r)
        ok = wait_for(lambda: log_has(r'STATE pkg=com\.demo\.beta state=NotRunning', since=lm2), 15,
                      'beta closed')
        check(ok, 'beta 新窗口关闭后回 NotRunning')
        check(not log_has(r'RECON exit pkg=com\.demo\.alpha', since=lm2), 'alpha 全程未被判退出')
        mockctl('settop', disp=newdisp, pkg='com.android.launcher3')
        time.sleep(1.5)

        # ---------- 6d. 主屏（disp0）被应用占用：兜底搬回受管屏 ----------
        log('== 6d. 主屏被应用占用：兜底把 task 搬回受管池屏')
        lm3 = len(read_log())
        mockctl('settop', disp=0, pkg='com.demo.alpha')
        ok = wait_for(lambda: log_has(r'RECON mainscreen-rescue pkg=com\.demo\.alpha toDisp=%d' % mA,
                                      since=lm3), 15, 'mainscreen rescue')
        check(ok, '主屏上的应用被搬回它自己的屏（RECON mainscreen-rescue）')
        check(not any(e['cmd'] == 'SET_APP' and e['args'].get('dispGuest') == 0 for e in trace_since(m)),
              '主屏仍然没有被绑定任何窗口')
        mockctl('settop', disp=0, pkg='com.android.launcher3')
        time.sleep(2.0)

        # ---------- 7. 池满 LRU + FREEZE_APP（§42 进程内冻帧）----------
        log('== 7. 池满：LRU victim + FREEZE_APP 换入')
        for pkg in ('com.demo.beta', 'com.demo.gamma'):
            m = trace_mark()
            run_cli(['--launch', pkg], base_env())
            wait_trace(m, lambda e, p=pkg: e['cmd'] == 'AM_START' and e['args'].get('pkg') == p, 20, pkg)
        live = [p for p in ('com.demo.alpha', 'com.demo.beta', 'com.demo.gamma')
                if log_has(r'STATE pkg=%s state=Live' % re.escape(p))]
        check(len(live) == 3, '三屏回满（alpha/beta/gamma Live）', live)
        m = trace_mark()
        rc, _ = run_cli(['--launch', 'com.demo.delta'], base_env())
        ok = wait_trace(m, lambda e: e['cmd'] == 'AM_START' and e['args'].get('pkg') == 'com.demo.delta', 25,
                        'am start delta')
        check(ok, '池满时第 4 个应用仍成功换入（delta）')
        check(log_has(r'ACT swap-out victim=com\.demo\.alpha'), 'victim 选 LRU 活屏（alpha）')
        ev = trace_since(m)
        # §42: fast path freezes in-process (FREEZE_APP); CAPTURE/SNAPSHOT_APP
        # file path is only the fallback when FREEZE_APP fails.
        caps = [e for e in ev if e['cmd'] == 'FREEZE_APP']
        check(len(caps) == 1 and caps[0]['result'] == 'ok', 'FREEZE_APP 成功（victim 进程内冻帧）', caps)
        cap_seq = caps[0]['seq'] if caps else 10 ** 9
        setapp = [e['seq'] for e in ev if e['cmd'] == 'SET_APP']
        check(setapp and cap_seq < min(setapp), 'FREEZE_APP 先于换入的 SET_APP', (cap_seq, setapp[:2]))
        dBmp = os.path.join(BIN, 'snaps', 'com.demo.alpha.bmp')
        check(not os.path.exists(dBmp), '§42 不再经 BMP 文件落盘', dBmp)
        check(wait_for(lambda: log_has(r'STATE pkg=com\.demo\.alpha state=Snapshot'), 8), 'alpha 转 Snapshot')
        check(wait_trace(m, lambda e: e['cmd'] == 'FREEZE_APP' and e['args'].get('pkg') == 'com.demo.alpha', 10,
                         'freeze_app alpha'), '冻帧指令 FREEZE_APP 已下发（app 在自己框架内冻住）')
        check(wait_for(lambda: log_has(r'STATE pkg=com\.demo\.delta state=Live'), 8), 'delta 置 Live')

        # ---------- 8. CAPTURE ERR 降级换入（§35 新策略）----------
        # 旧策略"中止换入"会让池满时同一 LRU victim 被反复选中、每次
        # 同样失败，启动队列在死循环里空转（管理器看起来卡死）。新策略：
        # 抓帧失败 → 降级冻帧（占位图）继续换入，屏幕照样腾出来。
        log('== 8. CAPTURE 返回 ERR → 降级冻帧继续换入')
        mockctl('failcapture', on=True)
        m = trace_mark()
        rc, _ = run_cli(['--launch', 'com.demo.epsilon'], base_env())
        ok = wait_for(lambda: log_has(r'SWAP_DEGRADED'), 15, 'SWAP_DEGRADED')
        check(ok, 'CAPTURE 失败时记 SWAP_DEGRADED（不再中止）')
        ok = wait_trace(m, lambda e: e['cmd'] == 'AM_START' and e['args'].get('pkg') == 'com.demo.epsilon', 20,
                        'am start epsilon')
        check(ok, '降级后继续换入（am start 已下发）')
        ev = trace_since(m)
        check(any(e['cmd'] == 'CAPTURE' and e['result'] == 'err' for e in ev), 'CAPTURE 返回 ERR 被正确处理')
        check(any(e['cmd'] == 'SNAPSHOT_APP' and e['result'] == 'ok' for e in ev),
              '降级冻帧 SNAPSHOT_APP 已下发并成功')
        mockctl('failcapture', on=False)

        # ---------- 8b. 冻结遮罩模式（task 1）----------
        log('== 8b. 冻结遮罩模式（P0MGR_FREEZE_MASK=1）：MASK_APP 冻帧、无抓帧、解冻正常')
        gui.terminate()
        gui.wait(timeout=10)
        wait_for(lambda: count_p0mgr() == 0, 10, 'p0mgr 全退出')
        for d in (0, 2, 3, 4):
            mockctl('cleartop', disp=d)
        ready_before = log_count(r'GUI_READY')
        m = trace_mark()
        env_mask = base_env()
        env_mask['P0MGR_FREEZE_MASK'] = '1'
        gui = subprocess.Popen([EXE], env=env_mask, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        _gui_state['proc'] = gui
        _gui_state['reported'] = False
        ok = wait_for(lambda: log_count(r'GUI_READY') > ready_before, 60, 'GUI_READY(mask)')
        check(ok, '遮罩模式 GUI 重新 attach（GUI_READY）')
        ev = trace_since(m)
        check(any(e['cmd'] == 'SET_FREEZE_MASK' and e['args'].get('on') == 1 for e in ev),
              'attach 下发 SET_FREEZE_MASK on=1', [e['cmd'] for e in ev])
        st = mockctl('state')
        check(st.get('freezeMask') is True, 'mock 收到遮罩模式开（freezeMask=true）', st.get('freezeMask'))
        check(log_has(r'SETTINGS freezeMask=1'), '管理器记录 freezeMask=1')
        md = {}
        for pkg in ('com.demo.alpha', 'com.demo.beta', 'com.demo.gamma'):
            mm = trace_mark()
            rc, _ = run_cli(['--launch', pkg], env_mask)
            ok = wait_trace(mm, lambda e, p=pkg: e['cmd'] == 'AM_START' and e['args'].get('pkg') == p, 20, pkg)
            check(ok and rc == 0, '遮罩模式打开 %s' % pkg)
            for e in trace_since(mm):
                if e['cmd'] == 'AM_START' and e['args'].get('pkg') == pkg:
                    md[pkg] = e['args'].get('disp')
        check(len(set(md.values())) == 3, '遮罩模式三应用占三块不同池屏', md)
        mm = trace_mark()
        lm = len(read_log())
        rc, _ = run_cli(['--launch', 'com.demo.delta'], env_mask)
        ok = wait_trace(mm, lambda e: e['cmd'] == 'AM_START' and e['args'].get('pkg') == 'com.demo.delta', 25,
                        'am start delta (mask)')
        check(ok and rc == 0, '遮罩模式池满换入 delta')
        check(wait_for(lambda: log_has(r'SWAP_FREEZE_MASK victim=', since=lm), 8, 'SWAP_FREEZE_MASK'),
              '遮罩模式走 SWAP_FREEZE_MASK（固定遮罩冻帧）')
        ev = trace_since(mm)
        masks = [e for e in ev if e['cmd'] == 'MASK_APP']
        check(len(masks) == 1 and masks[0]['result'] == 'ok', 'MASK_APP 下发成功（victim 遮罩冻帧）', masks)
        check(not any(e['cmd'] in ('FREEZE_APP', 'CAPTURE', 'SNAPSHOT_APP') for e in ev),
              '遮罩模式不调用 CAPTURE/FREEZE_APP/SNAPSHOT_APP', [e['cmd'] for e in ev])
        check(wait_for(lambda: log_has(r'STATE pkg=com\.demo\.alpha state=Snapshot', since=lm), 8),
              'alpha 转 Snapshot（遮罩）')
        check(wait_for(lambda: log_has(r'STATE pkg=com\.demo\.delta state=Live', since=lm), 8), 'delta 置 Live')
        # 解冻：alpha 回原屏需换出 delta（同样走 MASK_APP）
        mm = trace_mark()
        lm = len(read_log())
        rc, _ = run_cli(['--launch', 'com.demo.alpha'], env_mask)
        ok = wait_trace(mm, lambda e: e['cmd'] == 'AM_START' and e['args'].get('pkg') == 'com.demo.alpha', 25,
                        'thaw alpha (mask)')
        check(ok and rc == 0, '遮罩模式解冻 alpha 成功（重新 am start）')
        ev = trace_since(mm)
        check(any(e['cmd'] == 'MASK_APP' and e['result'] == 'ok' for e in ev),
              '解冻换出占用者（LRU victim）仍走 MASK_APP')
        check(not any(e['cmd'] in ('FREEZE_APP', 'CAPTURE', 'SNAPSHOT_APP') for e in ev),
              '解冻链路不调用抓帧命令', [e['cmd'] for e in ev])
        check(wait_for(lambda: log_has(r'STATE pkg=com\.demo\.alpha state=Live', since=lm), 10),
              '解冻后 alpha 置 Live')

        # 全程不得向屏蔽主屏 0 下发 SET_APP
        bad0 = [e for e in read_trace() if e['cmd'] == 'SET_APP' and e['args'].get('dispGuest') == 0]
        check(not bad0, '全程无 SET_APP dispGuest=0（主屏屏蔽）', bad0[:2])

        # ---------- 9. 冷启编排（新语义：GUI 本体不拉实例，起 APP 才拉） ----------
        log('== 9. GUI 冷启闲置不拉实例；--launch 起 APP 自动冷启 + boot_completed 轮询')
        gui.terminate()
        gui.wait(timeout=10)
        wait_for(lambda: count_p0mgr() == 0, 10, 'p0mgr 全退出')
        if os.path.exists(MARKER):
            os.remove(MARKER)
        mockctl('bootseq', seq='0,0,1')
        env_plain = base_env()
        env_plain.pop('P0MGR_FORCE_ATTACH', None)
        env_plain.pop('P0MGR_FORCE_COLD', None)
        gui = subprocess.Popen([EXE], env=env_plain, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        _gui_state['proc'] = gui
        _gui_state['reported'] = False
        check(wait_for(lambda: log_has(r'STARTUP idle'), 15, 'STARTUP idle'),
              'GUI 冷启进入闲置（不拉实例）')
        time.sleep(3)
        check(not os.path.exists(MARKER), 'GUI 闲置期间未 spawn 冷启脚本')
        m = trace_mark()
        rc, out = run_cli(['--launch', 'com.demo.epsilon'], env_plain, timeout=120)
        check(rc == 0, '冷启 --launch 退出码 0', rc)
        check(wait_for(lambda: os.path.exists(MARKER), 15), '起 APP 已 spawn 冷启脚本（launch-36-s3f.ps1 替身）')
        check(wait_trace(m, lambda e: e['cmd'] == 'AM_START' and e['args'].get('pkg') == 'com.demo.epsilon', 40,
                         'am start epsilon'), 'boot 完成后启动目标 app')
        getprops = [e for e in trace_since(m) if e['cmd'] == 'GETPROP']
        check(len(getprops) >= 2, 'boot_completed 轮询（≥2 次，0 后转 1）', len(getprops))
        check(any(e['args'].get('value') == 0 for e in getprops), '观察到 boot_completed=0 的轮询')
        check(wait_for(lambda: count_p0mgr() == 1, 10), '冷启后驻留实例存在（单进程）')

        # ---------- 10. 快捷方式 ----------
        log('== 10. 快捷方式：目标/参数/图标 + 双击转发')
        rc, out = run_cli(['--mk-link', 'desktop', 'com.demo.alpha'], base_env())
        check(rc == 0, '--mk-link 生成桌面快捷方式（rc=0）', out.strip()[:200])
        desktop = os.path.join(os.environ['USERPROFILE'], 'Desktop')
        lnks = [os.path.join(desktop, f) for f in os.listdir(desktop) if f.endswith('.lnk')]
        lnk = None
        for p in sorted(lnks, key=lambda p: os.path.getmtime(p), reverse=True):
            if 'Alpha' in os.path.basename(p) or 'com.demo.alpha' in os.path.basename(p):
                lnk = p
                break
        check(lnk is not None, '桌面找到 Alpha 快捷方式', lnks[:5])
        if lnk:
            ps = subprocess.run(['powershell', '-NoProfile', '-Command',
                                 "$s=New-Object -ComObject WScript.Shell; $l=$s.CreateShortcut('%s');"
                                 "Write-Output $l.TargetPath; Write-Output $l.Arguments;"
                                 "Write-Output $l.IconLocation; Write-Output $l.WorkingDirectory" % lnk],
                                capture_output=True, text=True, encoding='utf-8', errors='replace')
            vals = [v.strip() for v in (ps.stdout or '').splitlines() if v.strip()]
            check(len(vals) >= 4, '读取 .lnk 属性成功', vals)
            if len(vals) >= 4:
                check(os.path.normcase(vals[0]) == os.path.normcase(EXE), '.lnk 目标 = p0mgr.exe', vals[0])
                check(vals[1] == '--launch com.demo.alpha', '.lnk 参数 = --launch <pkg>', vals[1])
                check(vals[2].lower().split(',')[0].endswith('com.demo.alpha.ico'), '.lnk 图标 = data\\icons\\<pkg>.ico', vals[2])
                check(os.path.normcase(vals[3]) == os.path.normcase(BIN), '.lnk 工作目录 = exe 目录', vals[3])
            ico = os.path.join(BIN, 'data', 'icons', 'com.demo.alpha.ico')
            with open(ico, 'rb') as f:
                blob = f.read()
            check(blob[:4] == b'\x00\x00\x01\x00', 'ICO 头合法（type=1,count=1）', blob[:6])
            check(b'\x89PNG\r\n\x1a\n' in blob, 'ICO 内含 PNG 条目（Vista+）')
            # 双击等价：ShellExecute .lnk
            m = trace_mark()
            subprocess.run(['powershell', '-NoProfile', '-Command', "Start-Process -FilePath '%s'" % lnk],
                           capture_output=True, text=True)
            ok = wait_for(lambda: any(e['cmd'] in ('SHOW', 'AM_START') and
                                      (e['args'].get('pkg') == 'com.demo.alpha' or e['args'].get('dispGuest') is not None)
                                      for e in trace_since(m)), 20, 'lnk 触发转发')
            check(ok, '双击 .lnk 触发 --launch 转发（mock 收到命令）')

        # ---------- 11. 零依赖自查 ----------
        log('== 11. 零依赖自查')
        dumpbin = None
        for base in ('C:/Program Files/Microsoft Visual Studio/18/Community/VC/Tools/MSVC',
                     'C:/Program Files (x86)/Microsoft Visual Studio/2022/BuildTools/VC/Tools/MSVC',
                     'C:/Program Files/Microsoft Visual Studio/2022'):
            if os.path.isdir(base):
                for ver in sorted(os.listdir(base), reverse=True):
                    cand = os.path.join(base, ver, 'bin', 'Hostx64', 'x64', 'dumpbin.exe')
                    if os.path.exists(cand):
                        dumpbin = cand
                        break
            if dumpbin:
                break
        if dumpbin:
            ps = subprocess.run([dumpbin, '/nologo', '/dependents', EXE], capture_output=True, text=True,
                                encoding='utf-8', errors='replace')
            deps = re.findall(r'^\s+(\S+\.dll)\s*$', ps.stdout or '', re.M)
            log('    依赖：%s' % ', '.join(deps))
            banned = [d for d in deps if re.search(r'vcruntime|msvcp|mscor|clr|dotnet', d, re.I)]
            check(not banned, '无 VC 运行时/托管依赖（静态 CRT）', banned)
            # ImGui is vendored source (static); D3D11/D3DCompiler/IMM32 are
            # Windows system components, not third-party runtime DLLs.
            check(all(re.match(r'(kernel32|user32|gdi32|advapi32|shell32|ole32|oleaut32|comctl32|ws2_32|'
                               r'uuid|ntdll|api-ms-win|d3d11|dxgi|d3dcompiler_47|imm32|comdlg32|windowscodecs)',
                               d, re.I) for d in deps),
                  '依赖仅限系统 DLL（无第三方库）', deps)
        else:
            check(False, '找到 dumpbin 以自查依赖')
        srcs = []
        for dirpath, _, files in os.walk(os.path.join(ROOT, 'src')):
            srcs += [os.path.join(dirpath, f) for f in files if f.endswith(('.cpp', '.h', '.rc'))]
        bad = []
        for s in srcs:
            with open(s, 'r', encoding='utf-8', errors='replace') as f:
                txt = f.read()
            if re.search(r'#include\s*<(afx|atl|msclr)|using\s+namespace\s+System', txt):
                bad.append(s)
        check(not bad, '源码不含 MFC/ATL/.NET 头', bad)
        check(os.path.exists(ARM64_EXE), 'arm64 产物存在', ARM64_EXE)
        if os.path.exists(ARM64_EXE):
            with open(ARM64_EXE, 'rb') as f:
                f.seek(0x3C)
                off = struct.unpack('<I', f.read(4))[0]
                f.seek(off + 4)
                machine = struct.unpack('<H', f.read(2))[0]
            check(machine == 0xAA64, 'arm64 产物 PE 机器类型 = 0xAA64', hex(machine))

        # ---------- 12. 宿主关机/注销（WM_QUERYENDSESSION / WM_ENDSESSION） ----------
        log('== 12. 宿主关机：不返回 FALSE 阻止关机，在 WM_ENDSESSION 同步停实例并退出')
        user32 = ctypes.WinDLL('user32', use_last_error=True)
        user32.FindWindowW.argtypes = [wintypes.LPCWSTR, wintypes.LPCWSTR]
        user32.FindWindowW.restype = wintypes.HWND
        user32.SendMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
        user32.SendMessageW.restype = ctypes.c_ssize_t
        user32.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
        user32.PostMessageW.restype = wintypes.BOOL
        WM_QUERYENDSESSION = 0x0011
        WM_ENDSESSION = 0x0016
        hwnd = user32.FindWindowW('P0MgrMainWnd', None)
        check(bool(hwnd), '找到管理器主窗口句柄')
        if hwnd:
            lm = len(read_log())
            r = user32.SendMessageW(hwnd, WM_QUERYENDSESSION, 0, 0)
            check(r == 1, 'WM_QUERYENDSESSION 返回 TRUE（不取消系统关机）', r)
            check(wait_for(lambda: log_has(r'HOST_EXIT allow shutdown; cleanup deferred to WM_ENDSESSION', since=lm), 5),
                  'WM_QUERYENDSESSION 仅注册阻塞原因、未提前停实例')
            check(gui.poll() is None, 'WM_QUERYENDSESSION 后管理器仍在运行等待最终确认')
            user32.PostMessageW(hwnd, WM_ENDSESSION, 0, 0)  # 其它应用取消关机
            check(wait_for(lambda: log_has(r'HOST_EXIT session canceled before shutdown; block reason released',
                                           since=lm), 5),
                  'WM_ENDSESSION(FALSE) 释放阻塞原因、管理器继续驻留')
            time.sleep(0.5)
            check(gui.poll() is None, '会话取消后管理器未误退出')
            lm = len(read_log())
            r = user32.SendMessageW(hwnd, WM_QUERYENDSESSION, 0, 0)
            check(r == 1, '再次 WM_QUERYENDSESSION 仍返回 TRUE', r)
            user32.PostMessageW(hwnd, WM_ENDSESSION, 1, 0)  # 会话真正结束
            ok = wait_for(lambda: gui.poll() is not None, 20, '宿主关机后管理器退出')
            check(ok, 'WM_ENDSESSION(TRUE) 后管理器自动退出（不卡托盘）')
            check(gui.poll() == 0, '管理器退出码 0', gui.poll())
            check(log_has(r'HOST_EXIT block reason destroyed; exit manager', since=lm),
                  'WM_ENDSESSION 同步停完实例后销毁阻塞原因')
            check(log_has(r'UI exit', since=lm), '完成 UI/引擎清理退出')

    finally:
        log('== 清理')
        try:
            if gui:
                gui.terminate()
                gui.wait(timeout=10)
        except Exception:
            pass
        try:
            mockctl('quit')
        except Exception:
            pass
        time.sleep(0.5)
        try:
            mock.terminate()
        except Exception:
            pass
        if not keep:
            for _ in range(3):
                subprocess.run(['taskkill', '/F', '/IM', 'p0mgr.exe'], capture_output=True)
                subprocess.run(['taskkill', '/F', '/IM', 'p0mock.exe'], capture_output=True)
                time.sleep(0.3)
        mock_out.close()

    total = len(STEPS)
    passed = sum(1 for ok, _ in STEPS if ok)
    log('')
    log('==== 结果：%d/%d 通过 ====' % (passed, total))
    if FAILS:
        log('失败项：')
        for f in FAILS:
            log('  - ' + f)
        return 1
    log('全部通过（mock 离线验收；集成验收另行，需 TK-B/C/D 合入）')
    return 0


if __name__ == '__main__':
    sys.exit(main())
