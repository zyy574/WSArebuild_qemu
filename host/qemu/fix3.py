p='hw/misc/p0_vsock_device.c'
s=open(p,encoding='utf-8').read()

# 1) replace aemu pipe includes with C bridge decls
s=s.replace('''#include "host-common/android_pipe_base.h"
#include "host-common/android_pipe_common.h"
#include "host-common/android_pipe_device.h"
''','''/* aemu AndroidPipe device API (C++-mangled in aemu-host-common.lib), exposed
 * through hw/misc/p0_pipe_bridge.cpp. */
typedef struct P0PipeHwFuncs {
    void (*closeFromHost)(void *hwpipe);
    void (*signalWake)(void *hwpipe, unsigned flags);
    int (*getPipeId)(void *hwpipe);
} P0PipeHwFuncs;

void *p0_pipe_open(void *hwpipe);
int p0_pipe_send(void **pipe, void *data, unsigned int size);
int p0_pipe_recv(void *pipe, void *data, unsigned int size);
void p0_pipe_close(void *pipe);
''')

# 2) stream struct: vtbl first (aemu casts hwpipe to a struct with vtbl at offset 0)
s=s.replace('''typedef struct P0VSockStream {
    struct P0VSockStream *next;''','''typedef struct P0VSockStream {
    const P0PipeHwFuncs *vtblPtr;  /* MUST be first: aemu casts hwpipe to this */
    struct P0VSockStream *next;''')

# 3) pipe calls
s=s.replace('android_pipe_guest_close(st->pipe, PIPE_CLOSE_GRACEFUL);','p0_pipe_close(st->pipe);')
s=s.replace('st->pipe = android_pipe_guest_open(st);','st->pipe = p0_pipe_open(st);')
s=s.replace('''        const int n = android_pipe_guest_recv(st->pipe, &abuf, 1);''','''        const int n = p0_pipe_recv(st->pipe, data, sizeof(data));''')
s=s.replace('''            AndroidPipeBuffer abuf;
            abuf.data = data;
            abuf.size = sizeof(data);

        const int n = p0_pipe_recv''','''        const int n = p0_pipe_recv''')
s=s.replace('''        if (st->pipe) {
            AndroidPipeBuffer abuf;
            abuf.data = (uint8_t *)(request + 1);
            abuf.size = request->len;
            android_pipe_guest_send(&st->pipe, &abuf, 1);
        }''','''        if (st->pipe) {
            p0_pipe_send(&st->pipe, (void *)(request + 1), request->len);
        }''')

# 4) vtbl definitions use P0PipeHwFuncs
s=s.replace('static const AndroidPipeHwFuncs p0_pipe_hw_funcs = {','static const P0PipeHwFuncs p0_pipe_hw_funcs = {')
s=s.replace('static void p0_pipe_signal_wake(void *hwpipe, unsigned flags);','static void p0_pipe_signal_wake(void *hwpipe, unsigned flags);')

# 5) set vtbl when creating stream
s=s.replace('''    st->pipe = p0_pipe_open(st);''','''    st->vtblPtr = &p0_pipe_hw_funcs;
    st->pipe = p0_pipe_open(st);''')

open(p,'w',encoding='utf-8',newline='').write(s)
print('ok')
