// P0 local: C bridge to aemu's AndroidPipe device API.
//
// aemu-host-common.lib exports these functions with C++ mangling (the aemu
// headers are not wrapped in extern "C"), so C translation units cannot link
// them directly. This tiny C++ TU exposes plain C wrappers.

#include "qemu/osdep.h"

#include "host-common/android_pipe_base.h"
#include "host-common/android_pipe_common.h"
#include "host-common/android_pipe_device.h"

extern "C" {

void *p0_pipe_open(void *hwpipe)
{
    return android_pipe_guest_open(hwpipe);
}

int p0_pipe_send(void **pipe, void *data, unsigned int size)
{
    AndroidPipeBuffer buf;
    buf.data = static_cast<uint8_t *>(data);
    buf.size = size;
    return android_pipe_guest_send(pipe, &buf, 1);
}

int p0_pipe_recv(void *pipe, void *data, unsigned int size)
{
    AndroidPipeBuffer buf;
    buf.data = static_cast<uint8_t *>(data);
    buf.size = size;
    int n = android_pipe_guest_recv(pipe, &buf, 1);
    if (getenv("P0_VSOCK_TRACE")) {
        fprintf(stderr, "[p0-bridge] recv pipe=%p n=%d\n", pipe, n);
        fflush(stderr);
    }
    return n;
}

void p0_pipe_close(void *pipe)
{
    android_pipe_guest_close(pipe, PIPE_CLOSE_GRACEFUL);
}

}  // extern "C"
