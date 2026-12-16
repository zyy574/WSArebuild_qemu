/*
 * P0 local port of official platform/external/qemu
 *   android-qemu2-glue/emulation/virtio_vsock_device.cpp
 *
 * Behaviour kept identical on the paths we need:
 *   - guest OP_REQUEST to dst_port 5000 -> creates an AndroidPipe
 *     (android_pipe_guest_open) exactly like the official device, so the guest's
 *     "pipe:qemud:sensors" connect string is dispatched to host pipe services
 *   - OP_RW / CREDIT_UPDATE / CREDIT_REQUEST / SHUTDOWN / RST
 *   - dst_port 5001 (ping) -> wake all streams, then RST (never opened)
 * Dropped: snapshot save/load, AdbVsockPipe host callbacks, port 5002
 * "new transport" (needs android/utils + unix sockets, unused here).
 *
 * Implemented in C because QEMU's qom/object.h cannot be compiled by clang-cl
 * in C++ mode ('ObjectClass *class;' collides with the C++ keyword).
 */

#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "hw/virtio/virtio.h"
#include "hw/virtio/virtio-vsock.h"
#include "qemu/iov.h"
#include "standard-headers/linux/virtio_vsock.h"
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

/* aemu AndroidPipe device API (C++-mangled in aemu-host-common.lib), exposed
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

#define P0_VSOCK_CID_HOST 2u
#define P0_VSOCK_HOST_BUF_ALLOC (1024u * 1024u)
#define P0_DST_DATA_PORT 5000u
#define P0_DST_PING_PORT 5001u

typedef struct P0VSockStream {
    const P0PipeHwFuncs *vtblPtr;  /* MUST be first: aemu casts hwpipe to this */
    struct P0VSockStream *next;
    struct P0VSockDev *dev;
    uint64_t key;
    void *pipe;
    uint64_t guest_cid;
    uint64_t host_cid;
    uint32_t guest_port;
    uint32_t host_port;
    uint32_t guest_buf_alloc;
    uint32_t guest_fwd_cnt;
    uint32_t host_sent_cnt;
    uint32_t host_fwd_cnt;
    uint32_t send_op_mask;
    uint8_t *h2g_buf;
    size_t h2g_size;
    size_t h2g_off;
    /* P0: host-initiated adb relay (TCP <-> vsock :5555) */
#ifdef _WIN32
    SOCKET tcp_sock;
#else
    int tcp_sock;
#endif
    uint8_t *tcp_out_buf;   /* guest -> TCP pending bytes */
    size_t tcp_out_size;
    size_t tcp_out_off;
    QemuMutex lock;
    QemuCond thread_done_cond;
    bool thread_started;
    bool thread_done;
    bool dead;
    bool adb_relay;
    bool connected;
    uint64_t rxWaitNs;      /* P0_RXBUFPERF：有数据但无 RX buffer 的起始时刻 */
    uint64_t rxSumNs;       /*                         累计等待 */
    unsigned rxWaitCnt;     /*                         次数 */
} P0VSockStream;

typedef struct P0VSockDev {
    VirtIOVSock *s;
    P0VSockStream *streams;
    uint8_t *g2h_buf;
    size_t g2h_size;
    struct virtio_vsock_hdr *orphans;
    size_t orphans_count;
    size_t orphans_cap;
    /* 官方 virtio_vsock 的 host->guest 冲刷都在主循环（持 BQL）里做；
     * 渲染线程的 wake 回到这里时不在主循环，用 BH 转过去，避免抢 virtqueue。 */
    QEMUBH *h2g_bh;
    /* 兜底：wake 有可能在 channel 真正写入之前到达（渲染线程时序），
     * 用 1ms 定时器再 drain+flush 一次，保证回复一定送到 guest。 */
    QEMUTimer *h2g_timer;
    /* P0: adb vsock proxy listener state */
#ifdef _WIN32
    SOCKET adb_listen_sock;
#else
    int adb_listen_sock;
#endif
    GAsyncQueue *adb_pending;   /* SOCKET values cast to gpointer */
    QEMUBH *adb_bh;
    uint32_t adb_next_port;
    bool adb_proxy_on;
} P0VSockDev;

static void p0_flush_host_to_guest(P0VSockDev *dev);
static void p0_schedule_h2g_flush(P0VSockDev *dev);
static const P0PipeHwFuncs p0_pipe_hw_funcs;

/* ----------------------------- small helpers ----------------------------- */

static uint64_t p0_key(uint32_t guest_port, uint32_t host_port)
{
    return ((uint64_t)guest_port << 32) | host_port;
}

static const char *p0_op2str(int op)
{
    switch (op) {
    case VIRTIO_VSOCK_OP_REQUEST: return "REQUEST";
    case VIRTIO_VSOCK_OP_SHUTDOWN: return "SHUTDOWN";
    case VIRTIO_VSOCK_OP_RST: return "RST";
    case VIRTIO_VSOCK_OP_RESPONSE: return "RESPONSE";
    case VIRTIO_VSOCK_OP_RW: return "RW";
    case VIRTIO_VSOCK_OP_CREDIT_UPDATE: return "CREDIT_UPDATE";
    case VIRTIO_VSOCK_OP_CREDIT_REQUEST: return "CREDIT_REQUEST";
    default: return "(bad)";
    }
}

static struct virtio_vsock_hdr p0_hdr(const P0VSockStream *st,
                                      uint16_t op, uint32_t len)
{
    struct virtio_vsock_hdr hdr = {
        .src_cid = st->host_cid,
        .dst_cid = st->guest_cid,
        .src_port = st->host_port,
        .dst_port = st->guest_port,
        .len = len,
        .type = VIRTIO_VSOCK_TYPE_STREAM,
        .op = op,
        .flags = 0,
        .buf_alloc = P0_VSOCK_HOST_BUF_ALLOC,
        .fwd_cnt = st->host_fwd_cnt,
    };
    return hdr;
}

static void p0_orphan_push(P0VSockDev *dev, struct virtio_vsock_hdr hdr)
{
    if (dev->orphans_count == dev->orphans_cap) {
        dev->orphans_cap = dev->orphans_cap ? dev->orphans_cap * 2 : 8;
        dev->orphans = g_realloc(dev->orphans,
                                 dev->orphans_cap * sizeof(*dev->orphans));
    }
    dev->orphans[dev->orphans_count++] = hdr;
}

static void p0_orphan_push_rst(P0VSockDev *dev,
                               const struct virtio_vsock_hdr *request)
{
    struct virtio_vsock_hdr response = {
        .src_cid = request->dst_cid,
        .dst_cid = request->src_cid,
        .src_port = request->dst_port,
        .dst_port = request->src_port,
        .len = 0,
        .type = VIRTIO_VSOCK_TYPE_STREAM,
        .op = VIRTIO_VSOCK_OP_RST,
        .flags = 0,
        .buf_alloc = 0,
        .fwd_cnt = 0,
    };
    p0_orphan_push(dev, response);
}

/* ----------------------------- stream lifetime ----------------------------- */

static void p0_stream_send_op(P0VSockStream *st, uint16_t op)
{
    switch (op) {
    case VIRTIO_VSOCK_OP_SHUTDOWN:
        if (st->connected) {
            struct virtio_vsock_hdr hdr =
                p0_hdr(st, VIRTIO_VSOCK_OP_SHUTDOWN, 0);
            hdr.flags = VIRTIO_VSOCK_SHUTDOWN_RCV | VIRTIO_VSOCK_SHUTDOWN_SEND;
            p0_orphan_push(st->dev, hdr);
        }
        break;

    case VIRTIO_VSOCK_OP_RST:
        p0_orphan_push(st->dev, p0_hdr(st, VIRTIO_VSOCK_OP_RST, 0));
        break;

    default:
        st->send_op_mask |= (1u << op);
        break;
    }
}

static void p0_stream_free(P0VSockStream *st)
{
    if (st->pipe) {
        p0_pipe_close(st->pipe);
        st->pipe = NULL;
    }
#ifdef _WIN32
    if (st->tcp_sock != INVALID_SOCKET) {
        qemu_mutex_lock(&st->lock);
        st->dead = true;
        shutdown(st->tcp_sock, SD_BOTH);
        if (st->thread_started) {
            while (!st->thread_done) {
                qemu_cond_wait(&st->thread_done_cond, &st->lock);
            }
        }
        qemu_mutex_unlock(&st->lock);
        closesocket(st->tcp_sock);
        st->tcp_sock = INVALID_SOCKET;
    }
    g_free(st->tcp_out_buf);
    qemu_mutex_destroy(&st->lock);
    qemu_cond_destroy(&st->thread_done_cond);
#endif
    g_free(st->h2g_buf);
    g_free(st);
}

static P0VSockStream *p0_find_stream(P0VSockDev *dev, uint64_t key)
{
    P0VSockStream *st;
    for (st = dev->streams; st; st = st->next) {
        if (st->key == key) {
            return st;
        }
    }
    return NULL;
}

static void p0_close_stream(P0VSockDev *dev, P0VSockStream *st)
{
    P0VSockStream **pp = &dev->streams;
    while (*pp) {
        if (*pp == st) {
            *pp = st->next;
            p0_stream_free(st);
            return;
        }
        pp = &(*pp)->next;
    }
}

static P0VSockStream *p0_new_stream(P0VSockDev *dev,
                                    const struct virtio_vsock_hdr *request)
{
    const uint64_t key = p0_key(request->src_port, request->dst_port);
    if (p0_find_stream(dev, key)) {
        return NULL;
    }

    P0VSockStream *st = g_new0(P0VSockStream, 1);
    st->dev = dev;
    st->key = key;
    st->guest_cid = request->src_cid;
    st->host_cid = request->dst_cid;
    st->guest_port = request->src_port;
    st->host_port = request->dst_port;
    st->guest_buf_alloc = request->buf_alloc;
    st->guest_fwd_cnt = request->fwd_cnt;
#ifdef _WIN32
    st->tcp_sock = INVALID_SOCKET;
#endif
    qemu_mutex_init(&st->lock);
    qemu_cond_init(&st->thread_done_cond);

    st->vtblPtr = &p0_pipe_hw_funcs;
    st->pipe = p0_pipe_open(st);
    if (!st->pipe) {
        g_free(st);
        return NULL;
    }

    st->next = dev->streams;
    dev->streams = st;
    return st;
}


#ifdef _WIN32
/* ---- P0: host-initiated vsock streams relayed to a TCP listener (adb) ---- */

static void p0_adb_tcp_flush(P0VSockStream *st)
{
    while (st->tcp_out_off < st->tcp_out_size) {
        int n = send(st->tcp_sock,
                     (const char *)(st->tcp_out_buf + st->tcp_out_off),
                     (int)(st->tcp_out_size - st->tcp_out_off), 0);
        if (n > 0) {
            st->tcp_out_off += (size_t)n;
            continue;
        }
        if (n < 0 && (WSAGetLastError() == WSAEWOULDBLOCK ||
                      WSAGetLastError() == WSAEINTR)) {
            break;
        }
        shutdown(st->tcp_sock, SD_BOTH);
        break;
    }
    if (st->tcp_out_off >= st->tcp_out_size) {
        g_free(st->tcp_out_buf);
        st->tcp_out_buf = NULL;
        st->tcp_out_size = st->tcp_out_off = 0;
    } else if (st->tcp_out_off > 65536) {
        memmove(st->tcp_out_buf, st->tcp_out_buf + st->tcp_out_off,
                st->tcp_out_size - st->tcp_out_off);
        st->tcp_out_size -= st->tcp_out_off;
        st->tcp_out_off = 0;
    }
}

static gpointer p0_adb_relay_thread(gpointer arg)
{
    P0VSockStream *st = (P0VSockStream *)arg;
    P0VSockDev *dev = st->dev;
    uint8_t buf[16384];
    const uint64_t deadlineNs =
        qemu_clock_get_ns(QEMU_CLOCK_REALTIME) + 30000000000ULL;

    for (;;) {
        bool dead, conn;
        qemu_mutex_lock(&st->lock);
        dead = st->dead;
        conn = st->connected;
        qemu_mutex_unlock(&st->lock);
        if (dead) {
            break;
        }
        if (!conn && qemu_clock_get_ns(QEMU_CLOCK_REALTIME) > deadlineNs) {
            break;
        }
        int n = recv(st->tcp_sock, (char *)buf, sizeof(buf), 0);
        if (n == 0) {
            break;
        }
        if (n < 0) {
            int e = WSAGetLastError();
            if (e == WSAEWOULDBLOCK || e == WSAEINTR || e == WSAETIMEDOUT) {
                continue;
            }
            break;
        }
        qemu_mutex_lock(&st->lock);
        if (!st->dead) {
            st->h2g_buf = g_realloc(st->h2g_buf, st->h2g_size + (size_t)n);
            memcpy(st->h2g_buf + st->h2g_size, buf, (size_t)n);
            st->h2g_size += (size_t)n;
        }
        qemu_mutex_unlock(&st->lock);
        p0_schedule_h2g_flush(dev);
        if (dev->h2g_timer) {
            timer_mod(dev->h2g_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_REALTIME) + 1000000);
        }
    }
    qemu_mutex_lock(&st->lock);
    st->thread_done = true;
    qemu_cond_signal(&st->thread_done_cond);
    qemu_mutex_unlock(&st->lock);
    return NULL;
}

static P0VSockStream *p0_new_outgoing_stream(P0VSockDev *dev, uint32_t guest_port,
                                             uint32_t host_port, SOCKET tcp_sock)
{
    P0VSockStream *st = g_new0(P0VSockStream, 1);
    st->dev = dev;
    st->key = p0_key(guest_port, host_port);
    st->guest_cid = dev->s->guest_cid;
    st->host_cid = P0_VSOCK_CID_HOST;
    st->guest_port = guest_port;
    st->host_port = host_port;
    st->guest_buf_alloc = 0;
    st->guest_fwd_cnt = 0;
    st->vtblPtr = &p0_pipe_hw_funcs;
    st->pipe = NULL;
    st->tcp_sock = tcp_sock;
    st->adb_relay = true;
    qemu_mutex_init(&st->lock);
    qemu_cond_init(&st->thread_done_cond);
    st->next = dev->streams;
    dev->streams = st;
    st->send_op_mask |= (1u << VIRTIO_VSOCK_OP_REQUEST);
    st->thread_started = true;
    g_thread_new("p0-adb-relay", p0_adb_relay_thread, st);
    fprintf(stderr,
            "[p0-adbproxy] outgoing vsock stream host_port=%u -> guest %llu:%u\n",
            host_port, (unsigned long long)st->guest_cid, guest_port);
    fflush(stderr);
    return st;
}

static void p0_adb_bh(void *opaque)
{
    P0VSockDev *dev = (P0VSockDev *)opaque;
    gpointer item;
    while ((item = g_async_queue_try_pop(dev->adb_pending)) != NULL) {
        SOCKET cs = (SOCKET)(intptr_t)item;
        uint32_t host_port = dev->adb_next_port++;
        if (dev->adb_next_port < 41000) {
            dev->adb_next_port = 41000;
        }
        p0_new_outgoing_stream(dev, 5555, host_port, cs);
    }
    p0_schedule_h2g_flush(dev);
}

static gpointer p0_adb_accept_thread(gpointer arg)
{
    P0VSockDev *dev = (P0VSockDev *)arg;
    for (;;) {
        SOCKET cs = accept(dev->adb_listen_sock, NULL, NULL);
        if (cs == INVALID_SOCKET) {
            break;
        }
        struct timeval tv = {0, 500000};
        setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
        setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof(tv));
        g_async_queue_push(dev->adb_pending, (gpointer)(intptr_t)cs);
        qemu_bh_schedule(dev->adb_bh);
    }
    return NULL;
}

static void p0_adb_proxy_start(P0VSockDev *dev)
{
    dev->adb_listen_sock = INVALID_SOCKET;
    dev->adb_pending = g_async_queue_new();
    dev->adb_bh = qemu_bh_new(p0_adb_bh, dev);
    dev->adb_next_port = 41000;
    if (!getenv("P0_ADB_VSOCK_PROXY")) {
        return;
    }
    int port = 5561;
    const char *pp = getenv("P0_ADB_VSOCK_PORT");
    if (pp && atoi(pp) > 0) {
        port = atoi(pp);
    }
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return;
    }
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) {
        return;
    }
    BOOL on = TRUE;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char *)&on, sizeof(on));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u_short)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(ls, 4) != 0) {
        fprintf(stderr, "[p0-adbproxy] listen 127.0.0.1:%d failed err=%d\n",
                port, WSAGetLastError());
        fflush(stderr);
        closesocket(ls);
        return;
    }
    dev->adb_listen_sock = ls;
    dev->adb_proxy_on = true;
    g_thread_new("p0-adb-accept", p0_adb_accept_thread, dev);
    fprintf(stderr, "[p0-adbproxy] listening 127.0.0.1:%d -> guest vsock :5555\n", port);
    fflush(stderr);
}
#endif /* _WIN32 */

/* pipe hw funcs: host -> device */

static void p0_pipe_close_from_host(void *hwpipe)
{
    P0VSockStream *st = hwpipe;
    st->pipe = NULL;
    p0_close_stream(st->dev, st);
}

static void p0_pipe_signal_wake(void *hwpipe, unsigned flags);

static int p0_pipe_get_id(void *hwpipe)
{
    return 0;
}

static const P0PipeHwFuncs p0_pipe_hw_funcs = {
    .closeFromHost = p0_pipe_close_from_host,
    .signalWake = p0_pipe_signal_wake,
    .getPipeId = p0_pipe_get_id,
};

/* ----------------------------- host -> guest ----------------------------- */

static void p0_vq_push_frame(VirtQueue *vq, const struct virtio_vsock_hdr *hdr,
                             const uint8_t *data)
{
    VirtQueueElement *e = virtqueue_pop(vq, sizeof(VirtQueueElement));
    if (!e) {
        return;
    }
    const size_t e_size = iov_size(e->in_sg, e->in_num);
    if (e_size < sizeof(*hdr)) {
        virtqueue_push(vq, e, 0);
        g_free(e);
        return;
    }
    iov_from_buf(e->in_sg, e->in_num, 0, hdr, sizeof(*hdr));
    if (hdr->len) {
        iov_from_buf(e->in_sg, e->in_num, sizeof(*hdr), data, hdr->len);
    }
    virtqueue_push(vq, e, sizeof(*hdr) + hdr->len);
    g_free(e);
}

static bool p0_write_control_frames(P0VSockDev *dev, VirtQueue *vq)
{
    P0VSockStream *st;

    for (st = dev->streams; st; st = st->next) {
        while (st->send_op_mask) {
            if (!virtio_queue_ready(vq)) {
                return true;
            }
            VirtQueueElement *e = virtqueue_pop(vq,
                                                sizeof(VirtQueueElement));
            if (!e) {
                return true;
            }
            const size_t e_size = iov_size(e->in_sg, e->in_num);
            if (e_size < sizeof(struct virtio_vsock_hdr)) {
                virtqueue_push(vq, e, 0);
                g_free(e);
                return true;
            }

            uint16_t op;
            if (st->send_op_mask & (1u << VIRTIO_VSOCK_OP_REQUEST)) {
                op = VIRTIO_VSOCK_OP_REQUEST;
            } else if (st->send_op_mask & (1u << VIRTIO_VSOCK_OP_RESPONSE)) {
                op = VIRTIO_VSOCK_OP_RESPONSE;
                st->connected = true;
            } else if (st->send_op_mask &
                       (1u << VIRTIO_VSOCK_OP_CREDIT_UPDATE)) {
                op = VIRTIO_VSOCK_OP_CREDIT_UPDATE;
            } else if (st->send_op_mask &
                       (1u << VIRTIO_VSOCK_OP_CREDIT_REQUEST)) {
                op = VIRTIO_VSOCK_OP_CREDIT_REQUEST;
            } else {
                fprintf(stderr, "[p0-vsock] unexpected send_op_mask=%x\n",
                        st->send_op_mask);
                st->send_op_mask = 0;
                virtqueue_push(vq, e, 0);
                g_free(e);
                break;
            }

            struct virtio_vsock_hdr hdr = p0_hdr(st, op, 0);
            fprintf(stderr, "[p0-vsock] tx op=%s to guest\n", p0_op2str(op));
            fflush(stderr);
            iov_from_buf(e->in_sg, e->in_num, 0, &hdr, sizeof(hdr));
            virtqueue_push(vq, e, sizeof(hdr));
            g_free(e);
            st->send_op_mask &= ~(1u << op);
        }
    }
    return false;
}

/* P0_RT2PERF：最近一次真的把帧推进 virtqueue 的时刻 */
static uint64_t g_pushNs;

static bool p0_write_rw_frames(P0VSockDev *dev, VirtQueue *vq)
{
    P0VSockStream *st;
    const bool trace = getenv("P0_VSOCK_TRACE") != NULL;

    for (st = dev->streams; st; st = st->next) {
        qemu_mutex_lock(&st->lock);
        if (!st->connected) {
            qemu_mutex_unlock(&st->lock);
            continue;
        }
        if (trace) {
            static int s_t = 0;
            if (s_t++ < 60)
                fprintf(stderr, "[p0-vst] rw %p avail=%zu space=%u ready=%d\n",
                        (void*)st, (size_t)(st->h2g_size - st->h2g_off),
                        (unsigned)(st->guest_buf_alloc -
                                   (st->host_sent_cnt - st->guest_fwd_cnt)),
                        (int)virtio_queue_ready(vq));
            fflush(stderr);
        }
        while (true) {
            const size_t avail = st->h2g_size - st->h2g_off;
            const uint32_t space = st->guest_buf_alloc -
                                   (st->host_sent_cnt - st->guest_fwd_cnt);
            size_t data_size = MIN(avail, (size_t)space);
            if (!data_size) {
                break;
            }
            if (!virtio_queue_ready(vq)) {
                qemu_mutex_unlock(&st->lock);
                return true;
            }
            VirtQueueElement *e = virtqueue_pop(vq,
                                                sizeof(VirtQueueElement));
            if (!e) {
                if (trace) {
                    static int s_nb = 0;
                    if (s_nb++ < 40)
                        fprintf(stderr, "[p0-vst] NO_RXBUF %p pending=%zu\n",
                                (void*)st, (size_t)data_size);
                    fflush(stderr);
                }
                /* P0_RXBUFPERF：记录 "有数据但没有 guest RX buffer" 的时刻，
                 * 下一次成功推送时结算等待时长——用来验证 guest 重新挂 buffer
                 * 是不是那条 ~20ms 的固定延迟来源。 */
                if (getenv("P0_RXBUFPERF")) {
                    if (!st->rxWaitNs) {
                        st->rxWaitNs = qemu_clock_get_ns(QEMU_CLOCK_REALTIME) ?: 1;
                    }
                }
                qemu_mutex_unlock(&st->lock);
                return true;
            }
            const size_t e_size = iov_size(e->in_sg, e->in_num);
            if (e_size < sizeof(struct virtio_vsock_hdr)) {
                virtqueue_push(vq, e, 0);
                g_free(e);
                qemu_mutex_unlock(&st->lock);
                return true;
            }
            data_size = MIN(data_size, e_size - sizeof(struct virtio_vsock_hdr));

            struct virtio_vsock_hdr hdr =
                p0_hdr(st, VIRTIO_VSOCK_OP_RW, (uint32_t)data_size);
            iov_from_buf(e->in_sg, e->in_num, 0, &hdr, sizeof(hdr));
            iov_from_buf(e->in_sg, e->in_num, sizeof(hdr),
                         st->h2g_buf + st->h2g_off, data_size);
            virtqueue_push(vq, e, sizeof(hdr) + data_size);
            g_free(e);

            st->h2g_off += data_size;
            st->host_sent_cnt += data_size;
            if (getenv("P0_RT2PERF")) {
                g_pushNs = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            }
            if (getenv("P0_RXBUFPERF") && st->rxWaitNs) {
                const uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
                st->rxSumNs += now - st->rxWaitNs;
                st->rxWaitNs = 0;
                if (++st->rxWaitCnt % 200 == 0) {
                    fprintf(stderr, "[p0-rxbuf] n=%u avg_norbuf_wait=%.0fus\n",
                            st->rxWaitCnt, (double)st->rxSumNs / 200.0 / 1000.0);
                    st->rxSumNs = 0;
                    fflush(stderr);
                }
            }
            if (st->h2g_off >= st->h2g_size) {
                g_free(st->h2g_buf);
                st->h2g_buf = NULL;
                st->h2g_size = 0;
                st->h2g_off = 0;
            }
        }
        qemu_mutex_unlock(&st->lock);
    }
    return false;
}

static bool p0_write_orphan_frames(P0VSockDev *dev, VirtQueue *vq)
{
    while (dev->orphans_count) {
        if (!virtio_queue_ready(vq)) {
            return true;
        }
        VirtQueueElement *e = virtqueue_pop(vq, sizeof(VirtQueueElement));
        if (!e) {
            return true;
        }
        const size_t e_size = iov_size(e->in_sg, e->in_num);
        if (e_size < sizeof(struct virtio_vsock_hdr)) {
            virtqueue_push(vq, e, 0);
            g_free(e);
            return true;
        }
        iov_from_buf(e->in_sg, e->in_num, 0, &dev->orphans[0],
                     sizeof(struct virtio_vsock_hdr));
        virtqueue_push(vq, e, sizeof(struct virtio_vsock_hdr));
        g_free(e);
        dev->orphans_count--;
        memmove(&dev->orphans[0], &dev->orphans[1],
                dev->orphans_count * sizeof(*dev->orphans));
    }
    return false;
}

static void p0_flush_host_to_guest(P0VSockDev *dev)
{
    VirtQueue *vq = dev->s->host_to_guest_vq;
    const bool trace = getenv("P0_VSOCK_TRACE") != NULL;
    const uint64_t t0 = trace ? qemu_clock_get_ns(QEMU_CLOCK_REALTIME)/1000 : 0;

    p0_write_control_frames(dev, vq) ||
        p0_write_rw_frames(dev, vq) ||
        p0_write_orphan_frames(dev, vq);

    if (virtio_queue_ready(vq)) {
        virtio_notify(&dev->s->parent, vq);
        if (trace) {
            static int s_f = 0;
            if (s_f++ < 60) {
                fprintf(stderr, "[p0-vst] notify t=%llu\n", (unsigned long long)t0);
                fflush(stderr);
            }
        }
    }
}

static void p0_flush_host_to_guest_external(P0VSockDev *dev)
{
    VirtIODevice *vdev = VIRTIO_DEVICE(dev->s);
    if (vdev->vm_running) {
        p0_flush_host_to_guest(dev);
    }
}

static void p0_drain_stream(P0VSockStream *st);

/* P0_WAKEPERF: 把 "wake 到达 → BH 执行" 的延迟单独量出来，和 gfx 侧的
 * avg_wake（"回复可读 → 下一条 guest 命令"）对照，定位这 ~19ms 花在哪一段。 */
static uint64_t g_wakeNs, g_bhSumNs;
static unsigned g_wakeCnt;

static void p0_h2g_bh(void *opaque)
{
    P0VSockDev *dev = (P0VSockDev *)opaque;
    P0VSockStream *st;

    if (getenv("P0_WAKEPERF")) {
        const uint64_t w = g_wakeNs;
        if (w) {
            const uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            g_bhSumNs += now - w;
            if (++g_wakeCnt % 200 == 0) {
                fprintf(stderr, "[p0-wakelat] n=%u avg_wake_to_bh=%.0fus\n",
                        g_wakeCnt, (double)g_bhSumNs / 200.0 / 1000.0);
                g_bhSumNs = 0;
                fflush(stderr);
            }
        }
    }

    /* 和定时器回调保持同一口径：先把 pipe 里的回复搬进 vsock 队列，再推 virtqueue。
     * 之前 BH 只 flush 不 drain，导致每条 host->guest 回复都必须等 1ms 兜底定时器
     * 才真正发出（GLES 每条命令都有一次往返，于是每帧被放大成几十 ms）。
     * 本 BH 跑在主循环线程上，不会和渲染线程构成 ABBA，可以安全 drain。 */
    for (st = dev->streams; st; st = st->next) {
        if (st->connected) {
            p0_drain_stream(st);
        }
    }
    p0_flush_host_to_guest_external(dev);

#ifdef _WIN32
    /* P0: relay threads that finished (TCP EOF / timeout) -> close streams */
    for (st = dev->streams; st;) {
        P0VSockStream *next = st->next;
        bool done = false;
        if (st->adb_relay) {
            qemu_mutex_lock(&st->lock);
            done = st->thread_done;
            qemu_mutex_unlock(&st->lock);
        }
        if (done) {
            p0_stream_send_op(st, VIRTIO_VSOCK_OP_RST);
            p0_close_stream(dev, st);
        }
        st = next;
    }
#endif

    /* 兜底：确实还有没推完的（比如 guest 没挂 RX buffer），再 arm 一次定时器。 */
    for (st = dev->streams; st; st = st->next) {
        if (st->connected && st->h2g_size > st->h2g_off) {
            if (dev->h2g_timer) {
                timer_mod(dev->h2g_timer,
                          qemu_clock_get_ns(QEMU_CLOCK_REALTIME) + 1000000);
            }
            break;
        }
    }
}

/* 从任意线程触发一次 h2g 冲刷：转成主循环的 BH。 */
static void p0_schedule_h2g_flush(P0VSockDev *dev)
{
    if (dev && dev->h2g_bh) {
        qemu_bh_schedule(dev->h2g_bh);
    }
}

/* 把某个流 pipe 里积压的 host->guest 数据搬到 vsock 缓冲。 */
static void p0_drain_stream(P0VSockStream *st)
{
    while (st->pipe) {
        uint8_t data[1024];
        const int n = p0_pipe_recv(st->pipe, data, sizeof(data));
        if (n <= 0) {
            break;
        }
        qemu_mutex_lock(&st->lock);
        st->h2g_buf = g_realloc(st->h2g_buf, st->h2g_size + (size_t)n);
        memcpy(st->h2g_buf + st->h2g_size, data, (size_t)n);
        st->h2g_size += (size_t)n;
        qemu_mutex_unlock(&st->lock);
    }
}

static void p0_h2g_timer_cb(void *opaque)
{
    P0VSockDev *dev = opaque;
    P0VSockStream *st;

    for (st = dev->streams; st; st = st->next) {
        if (st->connected) {
            p0_drain_stream(st);
        }
#ifdef _WIN32
        if (st->adb_relay && st->tcp_sock != INVALID_SOCKET) {
            p0_adb_tcp_flush(st);
        }
#endif
    }
    p0_flush_host_to_guest_external(dev);
}

static void p0_pipe_signal_wake(void *hwpipe, unsigned flags)
{
    P0VSockStream *st = hwpipe;
    const size_t before = st->h2g_size;

    /* P0：这里绝对不能在渲染线程上 drain。
     * 调用链是：渲染线程持有 RenderChannel 的 mLock → signalWake → 本函数；
     * 而 guest vCPU 线程在 pipe recv 里持有 vsock dev 锁后又会去拿 RenderChannel 的
     * mLock（onGuestRecv → readBefore）→ 两个线程 ABBA 互锁，整机 App 全挂。
     * 官方是"先把数据搬进 h2g 队列（这一步由 EmuglPipe 在通道写入时自己做），
     * 只发唤醒"，真正把帧推进 virtqueue 到主循环里做。这里照此：只调度 BH/定时器。 */
    if (getenv("P0_VSOCK_TRACE")) {
        static int s_w = 0;
        if (s_w++ < 60) {
            fprintf(stderr, "[p0-vst] wake %p in flags=%u h2g=%zu port=%u\n",
                    hwpipe, flags, (size_t)st->h2g_size, (unsigned)st->host_port);
            fflush(stderr);
        }
    }
    (void)before;
    (void)flags;
    /* 不在渲染线程上碰 virtqueue：转到主循环 BH 里 drain+flush（BH 里会立即 drain，
     * 所以正常路径下不需要再等 1ms 定时器；定时器只在 BH 没推完时由 BH 自己 arm）。 */
    if (getenv("P0_WAKEPERF")) {
        g_wakeNs = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    }
    p0_schedule_h2g_flush(st->dev);
    /* drain 现在是非阻塞的（见 p0_gfx_host.cpp onGuestRecv 的说明），所以 BH 一定
     * 会很快返回；但"wake 早于 channel 真正写入"这种竞态仍然存在，用 1ms 兜底重试，
     * 避免回复被永久留在 channel 里。 */
    if (st->dev->h2g_timer) {
        timer_mod(st->dev->h2g_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_REALTIME) + 1000000);
    }
}

/* ----------------------------- guest -> host ----------------------------- */

static void p0_handle_request(P0VSockDev *dev,
                              const struct virtio_vsock_hdr *request)
{
    if (request->type != VIRTIO_VSOCK_TYPE_STREAM) {
        return;
    }

    if (request->op == VIRTIO_VSOCK_OP_REQUEST) {
        fprintf(stderr, "[p0-vsock] CONNECT guest_port=%u dst_port=%u\n",
                (unsigned)request->src_port, (unsigned)request->dst_port);
        fflush(stderr);

        if (request->dst_port == P0_DST_DATA_PORT) {
            P0VSockStream *st = p0_new_stream(dev, request);
            if (st) {
                p0_stream_send_op(st, VIRTIO_VSOCK_OP_RESPONSE);
            } else {
                fprintf(stderr,
                        "[p0-vsock] %s {src=%u dst=%u} stream create failed\n",
                        __func__, (unsigned)request->src_port,
                        (unsigned)request->dst_port);
                p0_orphan_push_rst(dev, request);
            }
        } else if (request->dst_port == P0_DST_PING_PORT) {
            P0VSockStream *st;
            for (st = dev->streams; st; st = st->next) {
                p0_pipe_signal_wake(st, 0);
            }
            p0_orphan_push_rst(dev, request);
        } else {
            fprintf(stderr,
                    "[p0-vsock] %s: {src=%u dst=%u} unexpected dst_port\n",
                    __func__, (unsigned)request->src_port,
                    (unsigned)request->dst_port);
            fflush(stderr);
            p0_orphan_push_rst(dev, request);
        }
        return;
    }

    P0VSockStream *st =
        p0_find_stream(dev, p0_key(request->src_port, request->dst_port));
    if (!st) {
        switch (request->op) {
        case VIRTIO_VSOCK_OP_RST:
        case VIRTIO_VSOCK_OP_SHUTDOWN:
            break;
        default:
            p0_orphan_push_rst(dev, request);
            break;
        }
        return;
    }

    switch (request->op) {
    case VIRTIO_VSOCK_OP_SHUTDOWN:
        p0_stream_send_op(st, VIRTIO_VSOCK_OP_SHUTDOWN);
        p0_close_stream(dev, st);
        break;

    case VIRTIO_VSOCK_OP_RST:
        p0_close_stream(dev, st);
        break;

    case VIRTIO_VSOCK_OP_RW: {
        st->guest_buf_alloc = request->buf_alloc;
        st->guest_fwd_cnt = request->fwd_cnt;
        /* P0_RT2PERF：量 "回复帧推给 guest" → "guest 发出下一条命令" 的间隔，
         * 用来区分剩余的延迟是宿主侧还是 guest 侧。 */
        if (getenv("P0_RT2PERF") && g_pushNs) {
            static unsigned s_n = 0;
            static uint64_t s_sum = 0;
            const uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            s_sum += now - g_pushNs;
            if (++s_n % 200 == 0) {
                fprintf(stderr, "[p0-rt2] n=%u avg_push_to_next_rw=%.0fus\n",
                        s_n, (double)s_sum / 200.0 / 1000.0);
                s_sum = 0;
                fflush(stderr);
            }
        }
#ifdef _WIN32
        if (st->adb_relay && st->tcp_sock != INVALID_SOCKET) {
            st->tcp_out_buf = g_realloc(st->tcp_out_buf,
                                        st->tcp_out_size + request->len);
            memcpy(st->tcp_out_buf + st->tcp_out_size, request + 1,
                   request->len);
            st->tcp_out_size += request->len;
            p0_adb_tcp_flush(st);
        } else
#endif
        if (st->pipe) {
            {
                const int r = p0_pipe_send(&st->pipe, (void *)(request + 1),
                                           request->len);
                fprintf(stderr, "[p0-vsock] RW t=%llu len=%u send=%d first=[%.*s]\n",
                        (unsigned long long)(qemu_clock_get_ns(QEMU_CLOCK_REALTIME)/1000),
                        (unsigned)request->len, r,
                        request->len > 32 ? 32 : (int)request->len,
                        (const char *)(request + 1));
                fflush(stderr);
            }
        }
        st->host_fwd_cnt += request->len;
        p0_stream_send_op(st, VIRTIO_VSOCK_OP_CREDIT_UPDATE);
    } break;

    case VIRTIO_VSOCK_OP_RESPONSE:
        st->connected = true;
        st->guest_buf_alloc = request->buf_alloc;
        st->guest_fwd_cnt = request->fwd_cnt;
        break;

    case VIRTIO_VSOCK_OP_CREDIT_UPDATE:
    case VIRTIO_VSOCK_OP_CREDIT_REQUEST:
        st->guest_buf_alloc = request->buf_alloc;
        st->guest_fwd_cnt = request->fwd_cnt;
        if (request->op == VIRTIO_VSOCK_OP_CREDIT_REQUEST) {
            p0_stream_send_op(st, VIRTIO_VSOCK_OP_CREDIT_UPDATE);
        }
        break;

    default:
        fprintf(stderr, "[p0-vsock] unexpected op %s (%d)\n",
                p0_op2str(request->op), (int)request->op);
        p0_stream_send_op(st, VIRTIO_VSOCK_OP_RST);
        p0_close_stream(dev, st);
        break;
    }
}

static void p0_parse_guest_to_host(P0VSockDev *dev)
{
    while (true) {
        if (dev->g2h_size < sizeof(struct virtio_vsock_hdr)) {
            break;
        }
        const struct virtio_vsock_hdr *request =
            (const struct virtio_vsock_hdr *)dev->g2h_buf;
        const size_t request_size = sizeof(*request) + request->len;
        if (dev->g2h_size < request_size) {
            break;
        }

        p0_handle_request(dev, request);

        if (request_size == dev->g2h_size) {
            g_free(dev->g2h_buf);
            dev->g2h_buf = NULL;
            dev->g2h_size = 0;
        } else {
            memmove(dev->g2h_buf, dev->g2h_buf + request_size,
                    dev->g2h_size - request_size);
            dev->g2h_size -= request_size;
        }
    }
}

static void p0_read_guest_to_host(P0VSockDev *dev, VirtQueue *vq)
{
    while (virtio_queue_ready(vq)) {
        VirtQueueElement *e = virtqueue_pop(vq, sizeof(VirtQueueElement));
        if (!e) {
            break;
        }
        const size_t sz = iov_size(e->out_sg, e->out_num);
        dev->g2h_buf = g_realloc(dev->g2h_buf, dev->g2h_size + sz);
        iov_to_buf(e->out_sg, e->out_num, 0, dev->g2h_buf + dev->g2h_size, sz);
        dev->g2h_size += sz;
        virtqueue_push(vq, e, 0);
        g_free(e);

        p0_parse_guest_to_host(dev);
    }

    /* 官方 virtio_vsock_device：处理完 guest 包后要重试一次 host->guest 的冲刷，
     * 因为 guest 的 RW/CREDIT_UPDATE 会刷新 buf_alloc/fwd_cnt，之前被
     * space==0 挡住的数据这时才能发出去。 */
    p0_flush_host_to_guest_external(dev);

    if (virtio_queue_ready(vq)) {
        virtio_notify(&dev->s->parent, vq);
    }
}

/* ----------------------------- virtio entry points ----------------------------- */

void virtio_vsock_handle_host_to_guest(VirtIODevice *dev, VirtQueue *vq)
{
    VirtIOVSock *s = VIRTIO_VSOCK(dev);
    p0_flush_host_to_guest((P0VSockDev *)s->impl);
}

void virtio_vsock_handle_guest_to_host(VirtIODevice *dev, VirtQueue *vq)
{
    VirtIOVSock *s = VIRTIO_VSOCK(dev);
    P0VSockDev *impl = s->impl;

    p0_read_guest_to_host(impl, vq);
    p0_flush_host_to_guest(impl);
}

void virtio_vsock_handle_event_to_guest(VirtIODevice *dev, VirtQueue *vq) {}

void virtio_vsock_ctor(VirtIOVSock *s, Error **errp)
{
    P0VSockDev *impl = g_new0(P0VSockDev, 1);
    impl->s = s;
    impl->h2g_bh = qemu_bh_new(p0_h2g_bh, impl);
    impl->h2g_timer = timer_new_ns(QEMU_CLOCK_REALTIME, p0_h2g_timer_cb, impl);
#ifdef _WIN32
    impl->adb_listen_sock = INVALID_SOCKET;
    p0_adb_proxy_start(impl);
#endif
    s->impl = impl;
}

void virtio_vsock_dctor(VirtIOVSock *s)
{
    P0VSockDev *impl = s->impl;

    if (!impl) {
        return;
    }
    while (impl->streams) {
        P0VSockStream *st = impl->streams;
        impl->streams = st->next;
        p0_stream_free(st);
    }
    g_free(impl->g2h_buf);
    g_free(impl->orphans);
#ifdef _WIN32
    if (impl->adb_listen_sock != INVALID_SOCKET) {
        closesocket(impl->adb_listen_sock);
        impl->adb_listen_sock = INVALID_SOCKET;
    }
    if (impl->adb_pending) {
        gpointer it;
        while ((it = g_async_queue_try_pop(impl->adb_pending)) != NULL) {
            closesocket((SOCKET)(intptr_t)it);
        }
        g_async_queue_unref(impl->adb_pending);
        impl->adb_pending = NULL;
    }
    if (impl->adb_bh) {
        qemu_bh_delete(impl->adb_bh);
        impl->adb_bh = NULL;
    }
#endif
    qemu_bh_delete(impl->h2g_bh);
    timer_free(impl->h2g_timer);
    g_free(impl);
    s->impl = NULL;
}

int virtio_vsock_set_status(VirtIODevice *dev, uint8_t status)
{
    VirtIOVSock *s = VIRTIO_VSOCK(dev);
    P0VSockDev *impl = s->impl;

    if ((status & VIRTIO_CONFIG_S_DRIVER_OK) == 0) {
        while (impl->streams) {
            P0VSockStream *st = impl->streams;
            impl->streams = st->next;
            p0_stream_free(st);
        }
        g_free(impl->g2h_buf);
        impl->g2h_buf = NULL;
        impl->g2h_size = 0;
        impl->orphans_count = 0;
    }
    return 0;
}

int virtio_vsock_is_enabled(void)
{
    /* Registered unconditionally; the device only exists if the cmdline
     * passes -device virtio-vsock-pci. */
    return 1;
}
