import socket, threading, struct
HOST='127.0.0.1'; PORT=7001
LOCAL_NAME=(b'Android Emulator'+b'\x00'*248)[:248]
VERSION=bytes([0x0b,0x00,0x00,0x0b,0x00,0x00,0x00,0x00])
FEATURES=b'\xff'*8
CMDS=b'\xff'*64
def cc(op, params=b''):
    payload=bytes([1])+struct.pack('<H',op)+bytes([0x00])+params
    return b'\x04\x0e'+bytes([len(payload)])+payload
TABLE={
 0x0c03: b'',
 0x1001: FEATURES,
 0x1002: CMDS,
 0x1003: VERSION,
 0x1005: struct.pack('<HBHB',1021,0,8,0),
 0x1009: bytes([0x11,0x22,0x33,0x44,0x55,0x66]),
 0x0c14: LOCAL_NAME,
 0x0c23: bytes([0x00,0x00,0x00]),
 0x0c25: bytes([0x01,0x02,0x03]),
 0x2002: struct.pack('<HB',1021,8),
 0x2003: b'\x00'*8,
 0x0c6d: b'',
}
def build(op):
    return cc(op, TABLE.get(op, b''))
def handle(c):
    print('client connected', flush=True)
    while True:
        try: hdr=c.recv(1)
        except Exception: break
        if not hdr: break
        if hdr[0]!=0x01: continue
        rest=b''
        while len(rest)<3:
            b=c.recv(3-len(rest))
            if not b: return
            rest+=b
        op=struct.unpack('<H',rest[0:2])[0]; plen=rest[2]
        params=b''
        while len(params)<plen:
            b=c.recv(plen-len(params))
            if not b: return
            params+=b
        print('cmd 0x%04x plen=%d'%(op,plen), flush=True)
        try: c.sendall(build(op))
        except Exception: return
    print('client closed', flush=True)
s=socket.socket(); s.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1)
s.bind((HOST,PORT)); s.listen(4)
print('fake HCI listening %s:%d'%(HOST,PORT), flush=True)
while True:
    c,_=s.accept(); threading.Thread(target=handle,args=(c,),daemon=True).start()
