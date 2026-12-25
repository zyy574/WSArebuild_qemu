#!/usr/bin/env python3
"""文件共享 FileService（17007）mock 直连测试：协议 / 路径安全 / 只读 / 流 / 并发 / 64 位偏移。

用法： python tests/files_service_test.py
环境： p0mgr.exe + 测试端口（P0MGR_FILES_PORT=17107）+ 临时共享根（P0MGR_SHARE_TEST_BASE）。
不触碰真实用户目录；测试结束清理并恢复 bin/x64/data/settings.json。
"""
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.join(ROOT, 'bin', 'x64')
EXE = os.path.join(BIN, 'p0mgr.exe')
DATA = os.path.join(BIN, 'data')
SETTINGS = os.path.join(DATA, 'settings.json')
LOG = os.path.join(BIN, 'logs', 'p0mgr.log')
TESTBASE = os.path.normpath(os.path.join(ROOT, '..', 'tmp', 'files-test'))
PORT = 17107
ORD_PORT = 17109
TOKEN = 'a1b2c3d4e5f60718293a4b5c6d7e8f90'

FAILS = []
STEPS = []


def check(cond, msg, detail=''):
    STEPS.append((bool(cond), msg))
    print(('  PASS ' if cond else '  FAIL ') + msg + ('' if cond else (' | ' + str(detail))), flush=True)
    if not cond:
        FAILS.append(msg)


def log_has(pat):
    try:
        with open(LOG, 'r', encoding='utf-8', errors='replace') as f:
            return pat in f.read()
    except Exception:
        return False


def wait_for(pred, timeout, desc=''):
    t0 = time.time()
    while time.time() - t0 < timeout:
        if pred():
            return True
        time.sleep(0.15)
    print('  wait timeout: ' + desc, flush=True)
    return False


def wait_port(port, timeout=25.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            s = socket.create_connection(('127.0.0.1', port), timeout=0.5)
            s.close()
            return True
        except Exception:
            time.sleep(0.2)
    return False


def port_open(port, timeout=0.5):
    try:
        s = socket.create_connection(('127.0.0.1', port), timeout=timeout)
        s.close()
        return True
    except Exception:
        return False


def mkframe(kind, payload):
    body = bytes([kind]) + payload
    return struct.pack('<I', len(body)) + body


def send_ctrl_raw(s, obj):
    s.sendall(mkframe(1, json.dumps(obj, ensure_ascii=False).encode('utf-8')))


def recv_exact(s, n):
    b = b''
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c:
            raise EOFError('closed')
        b += c
    return b


def recv_frame(s):
    hdr = recv_exact(s, 4)
    n = struct.unpack('<I', hdr)[0]
    body = recv_exact(s, n)
    return body[0], body[1:]


def call(obj, token=TOKEN, timeout=8.0):
    """One control request per connection; token injected unless obj has 'token'."""
    o = dict(obj)
    if token is not None and 'token' not in o:
        o['token'] = token
    s = socket.create_connection(('127.0.0.1', PORT), timeout=timeout)
    try:
        s.settimeout(timeout)
        send_ctrl_raw(s, o)
        kind, payload = recv_frame(s)
        assert kind == 1, 'expected ctrl, got kind %d' % kind
        return json.loads(payload.decode('utf-8'))
    finally:
        s.close()


class StreamConn:
    def __init__(self, token=TOKEN, timeout=10.0):
        self.s = socket.create_connection(('127.0.0.1', PORT), timeout=timeout)
        self.s.settimeout(timeout)
        self.token = token

    def ctrl(self, obj):
        o = dict(obj)
        if 'token' not in o and self.token:
            o['token'] = self.token
        send_ctrl_raw(self.s, o)
        kind, payload = recv_frame(self.s)
        if kind != 1:
            raise RuntimeError('expected ctrl reply, got kind %d' % kind)
        return json.loads(payload.decode('utf-8'))

    def open(self, root, path, mode, trunc=False):
        return self.ctrl({'v': 1, 'op': 'open', 'root': root, 'path': path, 'mode': mode, 'trunc': trunc})

    def write(self, sid, off, data):
        payload = struct.pack('<I', sid) + struct.pack('<Q', off) + struct.pack('<I', len(data)) + data
        self.s.sendall(mkframe(2, payload))
        kind, pl = recv_frame(self.s)
        assert kind == 1
        return json.loads(pl.decode('utf-8'))

    def read(self, sid, off, length):
        send_ctrl_raw(self.s, {'op': 'read', 'off': str(off), 'len': str(length)})
        kind, pl = recv_frame(self.s)
        if kind != 2:
            return {'err': json.loads(pl.decode('utf-8'))}
        s2, o2, n2 = struct.unpack('<IQI', pl[:16])
        return {'stream': s2, 'off': o2, 'data': pl[16:16 + n2]}

    def close(self):
        try:
            self.s.close()
        except Exception:
            pass


def start_mgr(extra_env=None, settings_text=None):
    os.makedirs(DATA, exist_ok=True)
    if settings_text is not None:
        with open(SETTINGS, 'w', encoding='utf-8') as f:
            f.write(settings_text)
    env = dict(os.environ)
    env.update({
        'P0MGR_TEST': '1',
        'P0MGR_RUN_MODE': 'ondemand',
        'P0MGR_FILES_PORT': str(PORT),
        'P0MGR_SHARE_TEST_BASE': TESTBASE,
        'P0MGR_SHARE_TOKEN': TOKEN,
        'P0MGR_SELF_PIPE': r'\\.\pipe\p0mgr_files_test',
        'P0MGR_DISABLE_AMHELPER': '1',
        'P0MGR_BROWSER_PORT': '17119',
    })
    if extra_env:
        env.update(extra_env)
    return subprocess.Popen([EXE], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def kill_mgr(p):
    try:
        p.kill()
    except Exception:
        pass
    try:
        p.wait(timeout=5)
    except Exception:
        pass
    time.sleep(0.4)


def main():
    for f in (EXE,):
        if not os.path.exists(f):
            print('缺少产物：' + f)
            return 2
    if port_open(PORT):
        print('端口 %d 已被占用（有 p0mgr 在跑？先关掉）' % PORT)
        return 2

    backup = None
    if os.path.exists(SETTINGS):
        with open(SETTINGS, 'r', encoding='utf-8', errors='replace') as f:
            backup = f.read()
    try:
        if os.path.isdir(TESTBASE):
            shutil.rmtree(TESTBASE, ignore_errors=True)
        for sub in ('Downloads', 'Documents', 'Pictures', 'Music', 'Videos', 'custom'):
            os.makedirs(os.path.join(TESTBASE, sub), exist_ok=True)
        # 放一个隐藏目标供 junction 逃逸测试
        os.makedirs(os.path.join(TESTBASE, 'custom', 'secret'), exist_ok=True)
        with open(os.path.join(TESTBASE, 'custom', 'secret', 'secret.txt'), 'w', encoding='utf-8') as f:
            f.write('top-secret')

        fs = {
            'enabled': True, 'recycleBin': True, 'debugLog': True,
            'presets': {
                'downloads': {'enabled': True, 'mode': 'rw'},
                'documents': {'enabled': True, 'mode': 'ro'},
                'pictures': {'enabled': False, 'mode': 'ro'},
                'music': {'enabled': False, 'mode': 'ro'},
                'videos': {'enabled': False, 'mode': 'ro'},
            },
            'custom': {'enabled': True, 'name': '自定义', 'hostPath': os.path.join(TESTBASE, 'custom'), 'mode': 'ro'},
        }
        cfg = {'memMb': 2048, 'fileShare': fs, 'browserPassThrough': False}
        try:
            open(LOG, 'w', encoding='utf-8').close()
        except Exception:
            pass
        p = start_mgr(settings_text=json.dumps(cfg, ensure_ascii=False))
        ok = wait_port(PORT)
        check(ok, 'FileService 监听 %d（P0MGR_FILES_PORT）' % PORT)
        if not ok:
            kill_mgr(p)
            return 1

        print('== A. 鉴权 / 帧', flush=True)
        r = call({'v': 1, 'op': 'list', 'root': 'downloads', 'path': ''}, token=None)
        check(r.get('err') == 'auth', '无 token → auth', r)
        r = call({'v': 1, 'op': 'hello'}, token='0' * 32)
        check(r.get('err') == 'auth', '坏 token → auth', r)
        r = call({'v': 1, 'op': 'hello'})
        check(r.get('ok') is True and r.get('v') == 1 and 'stream' in r.get('features', []) and
              'watch' in r.get('features', []), 'hello → ok/v1/features', r)
        r = call({'v': 1, 'op': 'nope'})
        check(r.get('err') == 'bad_op', '未知 op → bad_op', r)
        # 坏 JSON
        try:
            s = socket.create_connection(('127.0.0.1', PORT), timeout=5)
            s.sendall(mkframe(1, b'not-json'))
            k, pl = recv_frame(s)
            rj = json.loads(pl.decode('utf-8'))
            s.close()
            check(k == 1 and rj.get('err') == 'bad_json', '坏 JSON → bad_json', rj)
        except Exception as e:
            check(False, '坏 JSON → bad_json', e)
        # 超长帧头（> 1MiB 限制）
        try:
            s = socket.create_connection(('127.0.0.1', PORT), timeout=5)
            s.sendall(struct.pack('<I', 2 * 1024 * 1024) + b'\x01' + b'x')
            s.settimeout(2.0)
            got = s.recv(16)
            s.close()
            check(got == b'', '超长帧被拒绝关闭', got)
        except Exception as e:
            check(isinstance(e, (socket.timeout, ConnectionResetError, OSError)), '超长帧被拒绝关闭', e)
        # hello 与业务同连接、后续 op 继承已认证
        try:
            s = socket.create_connection(('127.0.0.1', PORT), timeout=5)
            s.settimeout(6)
            send_ctrl_raw(s, {'v': 1, 'op': 'hello', 'token': TOKEN})
            k1, _ = recv_frame(s)
            send_ctrl_raw(s, {'v': 1, 'op': 'roots'})
            k2, p2 = recv_frame(s)
            s.close()
            rj = json.loads(p2.decode('utf-8'))
            check(k1 == 1 and k2 == 1 and rj.get('ok') is True and len(rj.get('roots', [])) == 3,
                  'hello 后同连接 roots 继承认证', rj)
        except Exception as e:
            check(False, 'hello 后同连接 roots 继承认证', e)

        print('== B. roots / stat / statfs', flush=True)
        r = call({'v': 1, 'op': 'roots'})
        roots = {x['id']: x for x in r.get('roots', [])}
        check(r.get('ok') and set(roots.keys()) == {'downloads', 'documents', 'custom'},
              'roots = 已启用项（downloads/documents/custom）', roots)
        check(roots.get('downloads', {}).get('mode') == 'rw' and roots.get('documents', {}).get('mode') == 'ro'
              and roots.get('custom', {}).get('mode') == 'ro', 'mode 正确（rw/ro/ro）', roots)
        check(roots.get('downloads', {}).get('name') == '下载' and roots.get('custom', {}).get('name') == '自定义',
              'root 显示名（下载 / 自定义）', roots)
        check(int(roots.get('downloads', {}).get('availBytes', '0')) > 0, 'availBytes > 0', roots)
        r = call({'v': 1, 'op': 'stat', 'root': 'downloads', 'path': ''})
        check(r.get('ok') and r['st']['isDir'] is True, 'stat root → isDir', r)
        r = call({'v': 1, 'op': 'statfs', 'root': 'downloads'})
        check(r.get('ok') and int(r.get('totalBytes', '0')) > 0 and int(r.get('availBytes', '0')) > 0,
              'statfs → total/avail 字符串数字', r)
        r = call({'v': 1, 'op': 'stat', 'root': 'nope', 'path': ''})
        check(r.get('err') == 'no_root', '未知 root → no_root', r)

        print('== C. 路径安全（bad_name / escape）', flush=True)
        dldir = os.path.join(TESTBASE, 'Downloads')
        with open(os.path.join(dldir, 'hello.txt'), 'w', encoding='utf-8') as f:
            f.write('hello-world')
        bads = ['../x', 'a/../b', 'C:/x', 'a\\b', '/abs', 'CON', 'nul.txt', 'a.', 'a ', 'a:b', 'a?b',
                'a"b', 'a<b', 'a|b', 'a*b', 'x/./y', 'com1.log', 'x//y', 'a\x01b']
        allbad = True
        detail = []
        for b in bads:
            rr = call({'v': 1, 'op': 'stat', 'root': 'downloads', 'path': b})
            if rr.get('err') != 'bad_name':
                allbad = False
                detail.append((b, rr))
        check(allbad, '各类非法相对路径 → bad_name（%d 条）' % len(bads), detail)
        # 保留名作为普通子路径也被拒（任一深度的段）
        r = call({'v': 1, 'op': 'create', 'root': 'downloads', 'path': 'sub/CON.txt', 'kind': 'file'})
        check(r.get('err') == 'bad_name', '深路径中的保留名 → bad_name', r)

        print('== D. create / list / list 隐藏重解析点', flush=True)
        r = call({'v': 1, 'op': 'create', 'root': 'downloads', 'path': 'sub', 'kind': 'dir'})
        check(r.get('ok') and r['st']['isDir'] is True, 'create dir → ok', r)
        r = call({'v': 1, 'op': 'create', 'root': 'downloads', 'path': 'sub', 'kind': 'dir'})
        check(r.get('err') == 'exists', 'create 已存在 dir → exists', r)
        r = call({'v': 1, 'op': 'create', 'root': 'downloads', 'path': 'sub/a.txt', 'kind': 'file'})
        check(r.get('ok') and r['st']['isDir'] is False, 'create file in sub → ok', r)
        check(os.path.exists(os.path.join(dldir, 'sub', 'a.txt')), '宿主磁盘出现 sub/a.txt')
        r = call({'v': 1, 'op': 'create', 'root': 'downloads', 'path': 'missing/x.txt', 'kind': 'file'})
        check(r.get('err') == 'not_found', '父目录不存在 → not_found', r)
        r = call({'v': 1, 'op': 'create', 'root': 'documents', 'path': 'x.txt', 'kind': 'file'})
        check(r.get('err') == 'read_only', 'ro root create → read_only', r)
        r = call({'v': 1, 'op': 'create', 'root': 'documents', 'path': 'd', 'kind': 'dir'})
        check(r.get('err') == 'read_only', 'ro root mkdir → read_only', r)
        r = call({'v': 1, 'op': 'create', 'root': 'downloads', 'path': '中文 名字.txt', 'kind': 'file'})
        check(r.get('ok') is True, '中文/空格文件名 create → ok', r)
        # junction 逃逸
        jdir = os.path.join(dldir, 'jx')
        subprocess.run(['cmd', '/c', 'mklink', '/J', jdir, os.path.join(TESTBASE, 'custom', 'secret')],
                       capture_output=True)
        r = call({'v': 1, 'op': 'list', 'root': 'downloads', 'path': ''})
        names = [e['name'] for e in r.get('entries', [])]
        check(r.get('ok') and 'hello.txt' in names and 'sub' in names and 'jx' not in names,
              'list 按名列出且跳过 junction', names)
        check(names == sorted(names), 'list 排序稳定', names)
        ent = {e['name']: e for e in r.get('entries', [])}
        check(ent.get('hello.txt', {}).get('size') == '11' and ent.get('hello.txt', {}).get('fileId'),
              'entry size/fileId 正确', ent.get('hello.txt'))
        r = call({'v': 1, 'op': 'stat', 'root': 'downloads', 'path': 'jx'})
        check(r.get('err') == 'escape', 'stat junction → escape', r)
        r = call({'v': 1, 'op': 'stat', 'root': 'downloads', 'path': 'jx/secret.txt'})
        check(r.get('err') == 'escape', '经 junction 访问 → escape', r)
        r = call({'v': 1, 'op': 'list', 'root': 'downloads', 'path': 'hello.txt'})
        check(r.get('err') == 'not_dir', 'list 文件 → not_dir', r)

        print('== E. 流 open/read/write/truncate/fsync/close（含 64 位偏移）', flush=True)
        sc = StreamConn()
        r = sc.open('downloads', 'stream.bin', 'w', trunc=True)
        check(r.get('ok') is True and isinstance(r.get('stream'), int), 'open w 创建流', r)
        sid = r['stream']
        r = sc.write(sid, 0, b'abcdefghij')
        check(r.get('ok') is True and r.get('n') == '10', 'DATA 写 10 字节 → ok n=10', r)
        r = sc.read(sid, 0, 100)
        check(r.get('data') == b'abcdefghij' and r.get('off') == 0 and r.get('stream') == sid,
              'read 回读一致', r)
        r = sc.read(sid, 10, 100)
        check(r.get('data') == b'', 'EOF → n=0', r)
        r = sc.ctrl({'op': 'truncate', 'size': '4'})
        check(r.get('ok') is True, 'stream truncate → ok', r)
        r = sc.ctrl({'op': 'fsync'})
        check(r.get('ok') is True, 'stream fsync → ok', r)
        r = sc.ctrl({'op': 'close'})
        check(r.get('ok') is True, 'stream close → ok', r)
        sc.close()
        with open(os.path.join(dldir, 'stream.bin'), 'rb') as f:
            check(f.read() == b'abcd', 'truncate 后宿主文件 = abcd')
        # 4GB+ 偏移（稀疏写）
        sc = StreamConn()
        r = sc.open('downloads', 'big.bin', 'rw', trunc=True)
        sid = r.get('stream')
        off = 4 * 1024 * 1024 * 1024 + 123
        r = sc.write(sid, off, b'BIG')
        check(r.get('ok') is True, '4GB+ 偏移写 → ok', r)
        r = sc.read(sid, off, 3)
        check(r.get('data') == b'BIG', '4GB+ 偏移读回一致', r)
        sc.ctrl({'op': 'close'})
        sc.close()
        with open(os.path.join(dldir, 'big.bin'), 'rb') as f:
            f.seek(off)
            check(f.read(3) == b'BIG', '宿主 big.bin 在 4GB+ 偏移处有 BIG')
        r = call({'v': 1, 'op': 'stat', 'root': 'downloads', 'path': 'big.bin'})
        check(int(r['st']['size']) == off + 3, 'stat size 64 位正确', r)
        os.remove(os.path.join(dldir, 'big.bin'))
        # 只读 root open w / 读 ro 文件
        sc = StreamConn()
        r = sc.open('documents', 'ro_missing.txt', 'w')
        check(r.get('err') == 'read_only', 'ro root open w → read_only', r)
        sc.close()
        sc = StreamConn()
        r = sc.open('documents', 'doc.txt', 'r')
        check(r.get('err') == 'not_found', 'ro root open r 不存在 → not_found', r)
        sc.close()
        with open(os.path.join(TESTBASE, 'Documents', 'doc.txt'), 'w', encoding='utf-8') as f:
            f.write('DOCDATA')
        sc = StreamConn()
        r = sc.open('documents', 'doc.txt', 'r')
        check(r.get('ok') is True, 'ro root open r 存在 → ok', r)
        sid = r.get('stream')
        rr = sc.read(sid, 0, 100)
        check(rr.get('data') == b'DOCDATA', 'ro root 读内容正确', rr)
        sc.ctrl({'op': 'close'})
        sc.close()
        # 写模式写只读流？先测 open r 的流发 DATA → read_only
        sc = StreamConn()
        r = sc.open('documents', 'doc.txt', 'r')
        sid = r.get('stream')
        r = sc.write(sid, 0, b'X')
        check(r.get('err') == 'read_only', '只读流收到 DATA → read_only', r)
        sc.ctrl({'op': 'close'})
        sc.close()

        print('== F. rename / truncate / unlink / rmdir', flush=True)
        r = call({'v': 1, 'op': 'rename', 'root': 'downloads', 'from': 'hello.txt', 'to': 'renamed.txt'})
        check(r.get('ok') is True and os.path.exists(os.path.join(dldir, 'renamed.txt'))
              and not os.path.exists(os.path.join(dldir, 'hello.txt')), 'rename → ok', r)
        r = call({'v': 1, 'op': 'rename', 'root': 'downloads', 'from': 'renamed.txt', 'to': 'stream.bin'})
        check(r.get('err') == 'exists', 'rename 目标存在且 replace=false → exists', r)
        r = call({'v': 1, 'op': 'rename', 'root': 'downloads', 'from': 'renamed.txt', 'to': 'stream.bin',
                  'replace': True})
        check(r.get('ok') is True, 'rename replace=true → ok', r)
        r = call({'v': 1, 'op': 'rename', 'root': 'downloads', 'from': 'stream.bin', 'to': '../escape.txt'})
        check(r.get('err') == 'bad_name', 'rename 目标非法 → bad_name', r)
        r = call({'v': 1, 'op': 'rename', 'root': 'documents', 'from': 'doc.txt', 'to': 'd2.txt'})
        check(r.get('err') == 'read_only', 'ro root rename → read_only', r)
        r = call({'v': 1, 'op': 'truncate', 'root': 'documents', 'path': 'doc.txt', 'size': '1'})
        check(r.get('err') == 'read_only', 'ro root truncate → read_only', r)
        r = call({'v': 1, 'op': 'truncate', 'root': 'downloads', 'path': 'stream.bin', 'size': '2'})
        check(r.get('ok') is True and os.path.getsize(os.path.join(dldir, 'stream.bin')) == 2,
              'truncate → ok 且宿主 size=2', r)
        r = call({'v': 1, 'op': 'rmdir', 'root': 'downloads', 'path': 'sub'})
        check(r.get('err') == 'not_empty', 'rmdir 非空 → not_empty', r)
        r = call({'v': 1, 'op': 'rmdir', 'root': 'downloads', 'path': 'stream.bin'})
        check(r.get('err') == 'not_dir', 'rmdir 文件 → not_dir', r)
        r = call({'v': 1, 'op': 'unlink', 'root': 'documents', 'path': 'doc.txt'})
        check(r.get('err') == 'read_only', 'ro root unlink → read_only', r)
        r = call({'v': 1, 'op': 'unlink', 'root': 'downloads', 'path': 'sub'})
        check(r.get('err') == 'is_dir', 'unlink 目录 → is_dir', r)
        # 回收站：删除后文件不在原地
        r = call({'v': 1, 'op': 'unlink', 'root': 'downloads', 'path': 'stream.bin'})
        check(r.get('ok') is True and not os.path.exists(os.path.join(dldir, 'stream.bin')),
              'unlink（回收站）→ ok 且宿主原位置消失', r)
        r = call({'v': 1, 'op': 'rmdir', 'root': 'downloads', 'path': 'sub/a.txt'})
        check(r.get('err') == 'not_dir', 'rmdir 普通文件 → not_dir', r)
        r = call({'v': 1, 'op': 'unlink', 'root': 'downloads', 'path': 'sub/a.txt'})
        check(r.get('ok') is True, 'unlink sub/a.txt → ok', r)
        r = call({'v': 1, 'op': 'rmdir', 'root': 'downloads', 'path': 'sub'})
        check(r.get('ok') is True and not os.path.exists(os.path.join(dldir, 'sub')), 'rmdir 空目录 → ok', r)

        print('== G. 并发 / 日志', flush=True)
        import threading
        errs = []

        def worker(i):
            try:
                rr = call({'v': 1, 'op': 'roots'}, timeout=10)
                if not rr.get('ok'):
                    errs.append((i, rr))
            except Exception as e:
                errs.append((i, repr(e)))

        ths = [threading.Thread(target=worker, args=(i,)) for i in range(16)]
        for t in ths:
            t.start()
        for t in ths:
            t.join()
        check(len(errs) == 0, '16 并发短连接全部 ok', errs)
        check(log_has('SHARE listen ok=1 port=%d' % PORT), '日志 SHARE listen ok=1')
        check(log_has('SHARE open ok=1'), '日志 SHARE open ok=1')
        check(log_has('SHARE deny op=open reason=read_only'), '日志 SHARE deny reason=read_only')
        kill_mgr(p)
        check(not port_open(PORT), '进程退出后端口释放')

        print('== H. 总开关关闭（fileShare.enabled=false → 不监听）', flush=True)
        fs['enabled'] = False
        cfg['fileShare'] = fs
        p = start_mgr(settings_text=json.dumps(cfg, ensure_ascii=False))
        time.sleep(3.0)
        check(not port_open(PORT), 'enabled=false → 不监听 %d' % PORT)
        check(log_has('SHARE skip disabled'), '日志 SHARE skip disabled')
        kill_mgr(p)

        print('== I. P0MGR_FILES=0 → 不监听', flush=True)
        fs['enabled'] = True
        cfg['fileShare'] = fs
        p = start_mgr(extra_env={'P0MGR_FILES': '0'}, settings_text=json.dumps(cfg, ensure_ascii=False))
        time.sleep(3.0)
        check(not port_open(PORT), 'P0MGR_FILES=0 → 不监听')
        check(log_has('SHARE skip disabled env'), '日志 SHARE skip disabled env')
        kill_mgr(p)

        print('== J. bin 目录清理', flush=True)
        # settings.json 其它字段未被破坏
        kill_mgr(p)
        try:
            with open(SETTINGS, 'r', encoding='utf-8') as f:
                got = json.load(f)
            check(got.get('fileShare', {}).get('enabled') is True and got.get('memMb') == 2048 and
                  'fileShare' in got and got.get('browserPassThrough') is False,
                  'settings.json 读取-保留其它字段', list(got.keys()))
        except Exception as e:
            check(False, 'settings.json 读取-保留其它字段', e)
    finally:
        if os.path.isdir(TESTBASE):
            shutil.rmtree(TESTBASE, ignore_errors=True)
        if backup is not None:
            with open(SETTINGS, 'w', encoding='utf-8') as f:
                f.write(backup)
        else:
            try:
                os.remove(SETTINGS)
            except Exception:
                pass

    print('\n==== 文件共享 FileService 测试：%d PASS / %d FAIL ====' % (
        len(STEPS) - len(FAILS), len(FAILS)), flush=True)
    for f in FAILS:
        print('  FAILED: ' + f)
    return 0 if not FAILS else 1


if __name__ == '__main__':
    sys.exit(main())