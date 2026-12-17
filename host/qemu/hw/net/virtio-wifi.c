/*
 * Virtio Wireless (mac80211_hwsim) device - WSArebuild plan 3, M3 backend.
 *
 * The virtqueue layout / device id follow AOSP platform/external/qemu
 * android-qemu2-glue/emulation/virtio-wifi.cpp 1:1. The emulator glue
 * (WifiService + hostapd + netsim) is replaced by an in-device open-network
 * AP plus one libslirp NAT instance, which gives the guest a real `wlan0`
 * with DHCP/DNS/gateway semantics identical to the official emulator
 * (10.0.2.16, gw 10.0.2.2, dns 10.0.2.3, SSID "AndroidWifi").
 *
 * Wire format between guest and device is the mac80211_hwsim generic netlink
 * protocol exactly as virtio_hwsim expects (HWSIM_CMD_FRAME / TX_INFO_FRAME).
 */
#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qemu/iov.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/virtio/virtio.h"
#include "hw/net/virtio-wifi.h"
#include "standard-headers/linux/virtio_ids.h"
#include <libslirp.h>
#include <stdarg.h>

/* ---- optional diagnostics (enabled by P0_WIFI_DIAG_LOG=<path>) ---- */
static FILE *wifi_diag_fp;
static int64_t wifi_diag_t0_us;
static struct {
    uint64_t tx_msg, tx_mgmt, tx_data, tx_other, tx_cmd_other;
    uint64_t data_drop_prot, data_drop_short, data_drop_llc;
    uint64_t inj_ok, inj_notready, inj_empty, inj_pop;
    uint64_t slirp_out, slirp_arp, slirp_dhcp, slirp_ip;
    uint64_t guest_arp, guest_dhcp, guest_arp_reply, guest_other;
    uint64_t beacon_ok, beacon_fail, polls;
    uint64_t polls_gap_big, beacons_gap_big;
    int64_t last_poll_ms, last_beacon_ms, last_stat_ms;
    int64_t max_poll_gap_ms, max_beacon_gap_ms;
    int empty_streak, pop_streak, pending_streak;
    int pending_drain_ticks;
} wd;

static bool wifi_diag_on(void)
{
    return wifi_diag_fp != NULL;
}

static void wifi_diag_open(void)
{
    const char *p = getenv("P0_WIFI_DIAG_LOG");

    if (!p || !*p) {
        return;
    }
    wifi_diag_fp = fopen(p, "w");
    if (!wifi_diag_fp) {
        return;
    }
    wifi_diag_t0_us = g_get_real_time();
    fprintf(wifi_diag_fp, "# virtio-wifi diag start (pid=%ld)\n", (long)getpid());
    fflush(wifi_diag_fp);
}

static void wifi_diag(const char *fmt, ...)
{
    va_list ap;

    if (!wifi_diag_fp) {
        return;
    }
    fprintf(wifi_diag_fp, "[%9.3f] ",
            (double)(g_get_real_time() - wifi_diag_t0_us) / 1000000.0);
    va_start(ap, fmt);
    vfprintf(wifi_diag_fp, fmt, ap);
    va_end(ap);
    fputc('\n', wifi_diag_fp);
    fflush(wifi_diag_fp);
}

#define WIFI_TX_BURST 256
#define WIFI_MAX_FRAME 2048
#define VIRTIO_LINK_UP 1
#define WIFI_SSID "AndroidWifi"
#define WIFI_SSID_LEN 11
#define WIFI_AP_CHANNEL 6
#define WIFI_AP_FREQ 2437
#define WIFI_BEACON_INT_MS 100
#define WIFI_SLIRP_POLL_MS 10

/* mac80211_hwsim protocol (include/net/mac80211_hwsim.h) */
enum {
    HWSIM_CMD_UNSPEC,
    HWSIM_CMD_REGISTER,
    HWSIM_CMD_FRAME,
    HWSIM_CMD_TX_INFO_FRAME,
    HWSIM_CMD_NEW_RADIO,
};

enum {
    HWSIM_ATTR_UNSPEC,
    HWSIM_ATTR_ADDR_RECEIVER,
    HWSIM_ATTR_ADDR_TRANSMITTER,
    HWSIM_ATTR_FRAME,
    HWSIM_ATTR_FLAGS,
    HWSIM_ATTR_RX_RATE,
    HWSIM_ATTR_SIGNAL,
    HWSIM_ATTR_TX_INFO,
    HWSIM_ATTR_COOKIE,
    HWSIM_ATTR_CHANNELS,
    HWSIM_ATTR_RADIO_ID,
    HWSIM_ATTR_REG_HINT_ALPHA2,
    HWSIM_ATTR_REG_CUSTOM_REG,
    HWSIM_ATTR_REG_STRICT_REG,
    HWSIM_ATTR_SUPPORT_P2P_DEVICE,
    HWSIM_ATTR_USE_CHANCTX,
    HWSIM_ATTR_DESTROY_RADIO_ON_CLOSE,
    HWSIM_ATTR_RADIO_NAME,
    HWSIM_ATTR_NO_VIF,
    HWSIM_ATTR_FREQ,
    HWSIM_ATTR_PAD,
    HWSIM_ATTR_TX_INFO_FLAGS,
    HWSIM_ATTR_PERM_ADDR,
    HWSIM_ATTR_IFTYPE_SUPPORT,
    HWSIM_ATTR_CIPHER_SUPPORT,
};

#define HWSIM_TX_STAT_ACK 0x04
#define HWSIM_ATTR_TYPE_MASK 0x3fff
#define NLMSG_MIN_TYPE 0x10

#define ETH_TYPE_IP 0x0800
#define ETH_TYPE_ARP 0x0806

static const uint8_t kBcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
/* 和官方 emulator 一致：wlan0 = 02:15:b2:00:00:00，
 * hwsim 的 netlink 查找键 addresses[1] = 首字节 |0x40 = 42:15:b2:00:00:00。 */
static const uint8_t kStaMac[6] = {0x42, 0x15, 0xb2, 0x00, 0x00, 0x00};
static const uint8_t kBssid[6] = {0x02, 0x15, 0xb2, 0x00, 0x00, 0x01};
static const uint8_t kIfAddr[6] = {0x02, 0x15, 0xb2, 0x00, 0x00, 0x00};

typedef struct WifiAp {
    VirtIOWifi *n;
    Slirp *slirp;
    QEMUTimer *poll_timer;
    QEMUTimer *beacon_timer;
    GArray *pollfds;
    uint8_t sta[6];          /* hwsim radio address (netlink receiver) */
    uint8_t vif_addr[6];     /* hwsim addresses[0] = 网卡/wdev 地址（= sta & ~0x40 首字节） */
    uint8_t if_addr[6];      /* 802.11 address of the station interface */
    uint16_t seq;
    bool assoc;
    bool radio_created;      /* 已向 guest 注入 HWSIM_CMD_NEW_RADIO */
    uint32_t cur_freq;
} WifiAp;

typedef struct ApSlirpTimer {
    QEMUTimer *t;
    SlirpTimerCb cb;
    void *cb_opaque;
} ApSlirpTimer;

/* ---------------- small byte writers ---------------- */

typedef struct ByteBuf {
    uint8_t *buf;
    size_t len;
    size_t cap;
} ByteBuf;

static void bb_put(ByteBuf *b, const void *p, size_t n)
{
    if (b->len + n > b->cap) {
        return;
    }
    memcpy(b->buf + b->len, p, n);
    b->len += n;
}

static void bb_u8(ByteBuf *b, uint8_t v)
{
    bb_put(b, &v, 1);
}

static void bb_u16(ByteBuf *b, uint16_t v)
{
    bb_put(b, &v, 2);
}

static void bb_u32(ByteBuf *b, uint32_t v)
{
    bb_put(b, &v, 4);
}

/* generic netlink / hwsim netlink message builder */
typedef struct NlBuf {
    ByteBuf bb;
    uint8_t raw[WIFI_MAX_FRAME + 128];
} NlBuf;

static void nl_attr(NlBuf *m, uint16_t type, const void *data, size_t len)
{
    uint16_t tlen = (uint16_t)(4 + len);
    uint16_t pad = (uint16_t)((4 - (tlen & 3)) & 3);

    bb_u16(&m->bb, tlen);
    bb_u16(&m->bb, type);
    if (len) {
        bb_put(&m->bb, data, len);
    }
    while (pad--) {
        bb_u8(&m->bb, 0);
    }
}

static void nl_init(NlBuf *m, uint8_t cmd)
{
    m->bb.buf = m->raw;
    m->bb.len = 0;
    m->bb.cap = sizeof(m->raw);
    /* nlmsghdr placeholder */
    bb_u32(&m->bb, 0);
    bb_u16(&m->bb, NLMSG_MIN_TYPE);
    bb_u16(&m->bb, 0);
    bb_u32(&m->bb, 0);
    bb_u32(&m->bb, 0);
    /* genlmsghdr */
    bb_u8(&m->bb, cmd);
    bb_u8(&m->bb, 0);
    bb_u16(&m->bb, 0);
}

static void nl_finish(NlBuf *m)
{
    uint32_t len = (uint32_t)m->bb.len;

    if (m->bb.cap >= 4) {
        memcpy(m->raw, &len, 4);
    }
}

/* ---------------- attribute parsing ---------------- */

static const uint8_t *nla_find(const uint8_t *attrs, size_t alen,
                               uint16_t type, size_t *out_len)
{
    size_t off = 0;

    while (off + 4 <= alen) {
        uint16_t tlen, ttype;

        memcpy(&tlen, attrs + off, 2);
        memcpy(&ttype, attrs + off + 2, 2);
        ttype &= HWSIM_ATTR_TYPE_MASK;
        if (tlen < 4 || off + tlen > alen) {
            break;
        }
        if (ttype == type) {
            *out_len = tlen - 4;
            return attrs + off + 4;
        }
        off += (tlen + 3) & ~3u;
    }
    return NULL;
}

/* ---------------- virtqueue helpers ---------------- */

static VirtQueue *wifi_rx_queue(VirtIOWifi *n)
{
    return n->vqs[0].rx;
}

static VirtQueue *wifi_tx_queue(VirtIOWifi *n)
{
    return n->vqs[0].tx;
}

static bool wifi_inject(VirtIOWifi *n, const uint8_t *msg, size_t len)
{
    VirtIODevice *vdev = VIRTIO_DEVICE(n);
    VirtQueue *vq = wifi_rx_queue(n);
    VirtQueueElement *elem;
    size_t written;
    static int dbg_drop;

    if (getenv("P0_WIFI_DEBUG") && dbg_drop < 40) {
        dbg_drop++;
        fprintf(stderr, "[wifi] inject len=%zu running=%d status=%d empty=%d\n",
                len, vdev->vm_running, vdev->status,
                virtio_queue_empty(vq));
    }

    if (!vdev->vm_running || len == 0) {
        wd.inj_notready++;
        return false;
    }
    if (!(vdev->status & VIRTIO_CONFIG_S_DRIVER_OK)) {
        wd.inj_notready++;
        return false;
    }
    if (virtio_queue_empty(vq)) {
        virtio_queue_set_notification(vq, 1);
        if (virtio_queue_empty(vq)) {
            wd.inj_empty++;
            if (wd.empty_streak++ == 0) {
                wifi_diag("INJ-EMPTY streak start len=%zu", len);
            }
            return false;
        }
    }
    virtio_queue_set_notification(vq, 0);

    elem = virtqueue_pop(vq, sizeof(VirtQueueElement));
    if (!elem) {
        virtio_queue_set_notification(vq, 1);
        wd.inj_pop++;
        if (wd.pop_streak++ == 0) {
            wifi_diag("INJ-POPFAIL streak start len=%zu", len);
        }
        if (getenv("P0_WIFI_DEBUG")) {
            static int dbg_ne;
            if ((dbg_ne++ % 100) == 0) {
                fprintf(stderr, "[wifi] inject pop_fail #%d\n", dbg_ne);
            }
        }
        return false;
    }
    if (wd.empty_streak > 0) {
        wifi_diag("INJ-EMPTY recovered after %d fails (len=%zu)", wd.empty_streak, len);
        wd.empty_streak = 0;
    }
    if (wd.pop_streak > 0) {
        wifi_diag("INJ-POPFAIL recovered after %d fails", wd.pop_streak);
        wd.pop_streak = 0;
    }
    if (elem->in_num < 1) {
        virtqueue_detach_element(vq, elem, 0);
        g_free(elem);
        wd.inj_pop++;
        return false;
    }
    written = iov_from_buf(elem->in_sg, elem->in_num, 0, msg, len);
    if (getenv("P0_WIFI_DEBUG")) {
        static int dbg_ok;
        if ((dbg_ok++ % 100) == 0) {
            fprintf(stderr, "[wifi] inject ok #%d written=%zu\n", dbg_ok, written);
        }
    }
    virtqueue_fill(vq, elem, written, 0);
    g_free(elem);
    virtqueue_flush(vq, 1);
    virtio_notify(vdev, vq);
    if (written > 0) {
        wd.inj_ok++;
    }
    return written > 0;
}

/* ---------------- 802.11 frame construction ---------------- */

static void wifi_mgmt_hdr(ByteBuf *b, uint8_t fc0, uint8_t fc1,
                          const uint8_t *da, const uint8_t *sa,
                          const uint8_t *bssid, uint16_t seq)
{
    bb_u8(b, fc0);
    bb_u8(b, fc1);
    bb_u16(b, 0);           /* duration */
    bb_put(b, da, 6);
    bb_put(b, sa, 6);
    bb_put(b, bssid, 6);
    bb_u16(b, (uint16_t)(seq << 4));
}

static void wifi_put_rates(ByteBuf *b)
{
    static const uint8_t rates[] = {0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24};
    static const uint8_t xrates[] = {0x30, 0x48, 0x60, 0x6c};

    bb_u8(b, 1);                /* supported rates */
    bb_u8(b, sizeof(rates));
    bb_put(b, rates, sizeof(rates));
    bb_u8(b, 50);               /* extended supported rates */
    bb_u8(b, sizeof(xrates));
    bb_put(b, xrates, sizeof(xrates));
}


static size_t wifi_build_beacon(WifiAp *ap, uint8_t *out, size_t cap,
                                bool probe_resp)
{
    ByteBuf b = { out, 0, cap };
    static const uint8_t zero_ts[8] = {0};

    if (probe_resp) {
        wifi_mgmt_hdr(&b, 0x50, 0x00, ap->sta, kBssid, kBssid, ap->seq++);
    } else {
        wifi_mgmt_hdr(&b, 0x80, 0x00, kBcast, kBssid, kBssid, ap->seq++);
    }
    bb_put(&b, zero_ts, 8);
    bb_u16(&b, WIFI_BEACON_INT_MS);
    bb_u16(&b, 0x0401);         /* ESS | short slot, privacy bit 必须清 0（0x0411 会带 Privacy→框架判 WEP） */
    bb_u8(&b, 0);               /* SSID */
    bb_u8(&b, WIFI_SSID_LEN);
    bb_put(&b, WIFI_SSID, WIFI_SSID_LEN);
    wifi_put_rates(&b);

    return b.len;
}

static size_t wifi_build_auth(WifiAp *ap, const uint8_t *da, uint8_t *out,
                              size_t cap)
{
    ByteBuf b = { out, 0, cap };

    wifi_mgmt_hdr(&b, 0xB0, 0x00, da, kBssid, kBssid, ap->seq++);
    bb_u16(&b, 0);              /* open system */
    bb_u16(&b, 2);              /* auth seq: response */
    bb_u16(&b, 0);              /* status: success */
    return b.len;
}

static size_t wifi_build_assoc_resp(WifiAp *ap, const uint8_t *da, uint8_t *out,
                                    size_t cap)
{
    ByteBuf b = { out, 0, cap };

    wifi_mgmt_hdr(&b, 0x10, 0x00, da, kBssid, kBssid, ap->seq++);
    bb_u16(&b, 0x0401);         /* capability，同 beacon：privacy=0 才是 open AP */
    bb_u16(&b, 0);              /* status: success */
    bb_u16(&b, 0xC001);         /* AID */
    wifi_put_rates(&b);
    return b.len;
}

static size_t wifi_build_data(WifiAp *ap, const uint8_t *eth, size_t eth_len,
                              uint8_t *out, size_t cap)
{
    ByteBuf b = { out, 0, cap };
    static const uint8_t llc[8] = {0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00, 0, 0};

    if (eth_len < 14) {
        return 0;
    }
    /* fromDS: addr1 = DA, addr2 = BSSID, addr3 = SA */
    wifi_mgmt_hdr(&b, 0x08, 0x02, eth, kBssid, eth + 6, ap->seq++);
    bb_put(&b, llc, 6);
    bb_put(&b, eth + 12, 2);
    bb_put(&b, eth + 14, eth_len - 14);
    return b.len;
}

/* ---------------- frames to guest ---------------- */

/* The guest hwsim radio keeps no channel context (`use_chanctx` is off), so
 * the driver drops every RX frame whose HWSIM_ATTR_FREQ differs from the
 * radio's current channel. Until we can observe that channel from the host,
 * emit one copy per 2.4GHz channel next to each frame. */

static bool wifi_send_80211(WifiAp *ap, const uint8_t *frame, size_t len)
{
    NlBuf m;
    uint32_t rate = 1;
    uint32_t signal = (uint32_t)-50;
    uint32_t freq;

    if (len == 0 || len > WIFI_MAX_FRAME) {
        return false;
    }
    if (getenv("P0_WIFI_DEBUG")) {
        static int dbg_rx;
        /* 0x08 = data 帧：单独计数（beacon 会把配额吃光，之前就因此看不到 data） */
        static int dbg_data;
        if (len > 1 && frame[0] == 0x08) {
            if (dbg_data < 40) {
                dbg_data++;
                fprintf(stderr, "[wifi] rx-data n=%d da=%02x:%02x:%02x:%02x:%02x:%02x "
                        "sa=%02x:%02x:%02x:%02x:%02x:%02x et=%04x len=%zu freq=%u\n",
                        dbg_data, frame[4], frame[5], frame[6], frame[7], frame[8],
                        frame[9], frame[16], frame[17], frame[18], frame[19],
                        frame[20], frame[21],
                        len > 31 ? (unsigned)(frame[30] << 8 | frame[31]) : 0u,
                        len, ap->cur_freq);
            }
        } else if (dbg_rx < 20) {
            dbg_rx++;
            fprintf(stderr, "[wifi] rx sta=%02x:%02x:%02x:%02x:%02x:%02x len=%zu fc0=0x%02x\n",
                    ap->sta[0], ap->sta[1], ap->sta[2], ap->sta[3], ap->sta[4],
                    ap->sta[5], len, len ? frame[0] : 0);
        }
    }
    /* Always transmit on the AP's own channel.  ap->cur_freq tracks the
     * last TX frame from the guest (e.g. a scan probe request on another
     * channel); using it here leaves beacons/auth/assoc responses on a
     * stale channel after a scan or regulatory change, so the guest drops
     * them and cannot re-associate.  Probe requests for our channel are
     * sent while the guest is tuned to WIFI_AP_FREQ, so responding on the
     * fixed AP channel is correct for discovery as well. */
    freq = WIFI_AP_FREQ;
    (void)ap->cur_freq;
    nl_init(&m, HWSIM_CMD_FRAME);
    nl_attr(&m, HWSIM_ATTR_ADDR_RECEIVER, ap->sta, 6);
    nl_attr(&m, HWSIM_ATTR_FRAME, frame, len);
    nl_attr(&m, HWSIM_ATTR_RX_RATE, &rate, 4);
    nl_attr(&m, HWSIM_ATTR_SIGNAL, &signal, 4);
    nl_attr(&m, HWSIM_ATTR_FREQ, &freq, 4);
    nl_finish(&m);
    return wifi_inject(ap->n, m.raw, m.bb.len);
}

/* ---------------- slirp callbacks ---------------- */

static ssize_t wifi_slirp_send_packet(const void *buf, size_t len, void *opaque)
{
    WifiAp *ap = opaque;
    uint8_t frame[WIFI_MAX_FRAME];
    size_t n = wifi_build_data(ap, buf, len, frame, sizeof(frame));
    bool ok;
    const uint8_t *eth = buf;
    bool is_arp = false, is_dhcp = false;

    wd.slirp_out++;
    if (len >= 14) {
        if (eth[12] == 0x08 && eth[13] == 0x06) {
            is_arp = true;
            wd.slirp_arp++;
            if (wifi_diag_on() && len >= 42) {
                const uint8_t *a = eth + 14;
                wifi_diag("SLIRP-ARP-REP op=%u %u.%u.%u.%u->%u.%u.%u.%u eth_dst=%02x:%02x:%02x:%02x:%02x:%02x",
                          a[6] << 8 | a[7],
                          eth[28], eth[29], eth[30], eth[31],
                          eth[38], eth[39], eth[40], eth[41],
                          eth[0], eth[1], eth[2], eth[3], eth[4], eth[5]);
            }
        } else if (eth[12] == 0x08 && eth[13] == 0x00) {
            wd.slirp_ip++;
            if (len >= 14 + 20 + 8 && eth[14 + 9] == 17) {
                unsigned sp = (unsigned)(eth[14 + 20] << 8 | eth[14 + 21]);
                unsigned dp = (unsigned)(eth[14 + 22] << 8 | eth[14 + 23]);
                if (sp == 67 || dp == 67 || sp == 68 || dp == 68) {
                    is_dhcp = true;
                    wd.slirp_dhcp++;
                    if (wifi_diag_on()) {
                        wifi_diag("SLIRP-DHCP-OUT udp %u->%u len=%zu", sp, dp, len);
                    }
                }
            }
        }
    }

    if (getenv("P0_WIFI_DEBUG")) {
        static int dbg_out;
        if (dbg_out < 40) {
            dbg_out++;
            fprintf(stderr, "[slirp] out n=%d dmac=%02x:%02x:%02x:%02x:%02x:%02x "
                    "et=%04x ethlen=%zu wlen=%zu\n",
                    dbg_out, eth[0], eth[1], eth[2], eth[3], eth[4], eth[5],
                    len >= 14 ? (unsigned)(eth[12] << 8 | eth[13]) : 0u,
                    len, n);
        }
    }
    ok = wifi_send_80211(ap, frame, n);
    if (wifi_diag_on() && !ok) {
        if (is_arp) {
            wifi_diag("SLIRP-ARP-REP-INJECT fail len=%zu", n);
        } else if (is_dhcp) {
            wifi_diag("SLIRP-DHCP-INJECT fail len=%zu", n);
        }
    }
    return (ssize_t)len;
}

static void wifi_slirp_guest_error(const char *msg, void *opaque)
{
    qemu_log_mask(LOG_GUEST_ERROR, "virtio-wifi slirp: %s\n", msg);
}

static int64_t wifi_slirp_clock_ns(void *opaque)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static void wifi_ap_timer_fire(void *opaque)
{
    ApSlirpTimer *at = opaque;

    at->cb(at->cb_opaque);
}

static void *wifi_slirp_timer_new(SlirpTimerCb cb, void *cb_opaque, void *opaque)
{
    ApSlirpTimer *at = g_new0(ApSlirpTimer, 1);

    at->cb = cb;
    at->cb_opaque = cb_opaque;
    at->t = timer_new_ms(QEMU_CLOCK_VIRTUAL, wifi_ap_timer_fire, at);
    return at;
}

static void wifi_slirp_timer_free(void *timer, void *opaque)
{
    ApSlirpTimer *at = timer;

    timer_free(at->t);
    g_free(at);
}

static void wifi_slirp_timer_mod(void *timer, int64_t expire_time, void *opaque)
{
    ApSlirpTimer *at = timer;

    timer_mod(at->t, expire_time * 1000);
}

static void wifi_slirp_register_poll_fd(int fd, void *opaque)
{
}

static void wifi_slirp_unregister_poll_fd(int fd, void *opaque)
{
}

static void wifi_slirp_notify(void *opaque)
{
}

static int wifi_slirp_add_poll(int fd, int events, void *opaque)
{
    GArray *pollfds = opaque;
    GPollFD pfd = { .fd = fd, .events = 0, .revents = 0 };

    if (events & SLIRP_POLL_IN) {
        pfd.events |= G_IO_IN;
    }
    if (events & SLIRP_POLL_OUT) {
        pfd.events |= G_IO_OUT;
    }
    if (events & SLIRP_POLL_PRI) {
        pfd.events |= G_IO_PRI;
    }
    g_array_append_val(pollfds, pfd);
    return pollfds->len - 1;
}

static int wifi_slirp_get_revents(int idx, void *opaque)
{
    GArray *pollfds = opaque;
    GPollFD pfd = g_array_index(pollfds, GPollFD, idx);
    int revents = 0;

    if (pfd.revents & G_IO_IN) {
        revents |= SLIRP_POLL_IN;
    }
    if (pfd.revents & G_IO_OUT) {
        revents |= SLIRP_POLL_OUT;
    }
    if (pfd.revents & G_IO_PRI) {
        revents |= SLIRP_POLL_PRI;
    }
    if (pfd.revents & (G_IO_ERR | G_IO_HUP | G_IO_NVAL)) {
        revents |= SLIRP_POLL_ERR;
    }
    return revents;
}

/*
 * GLib 的 g_poll() 在 Windows 上对 Winsock 句柄不返回 revents（实测 slirp 的
 * UDP 回复已经在 socket 里排队，select 立即就绪，而 g_poll 一直给 re=0，
 * 导致 DNS/TCP 的所有回复都读不出来）。这里直接用 Winsock select()，
 * 语义按 GPollFD 的 G_IO_* 位对上，行为与 GLib 的实现等价但可靠。
 * 注意 FD_SETSIZE（默认 64）：slirp 同时打开的 socket 远小于这个数。
 */
static int wifi_gpoll_winsock(GArray *pollfds, int timeout_ms)
{
    GPollFD *p = (GPollFD *)pollfds->data;
    uint32_t n = pollfds->len, i;
    fd_set rf, wf, ef;
    struct timeval tv;
    int rc;

    FD_ZERO(&rf);
    FD_ZERO(&wf);
    FD_ZERO(&ef);
    for (i = 0; i < n; i++) {
        p[i].revents = 0;
        if (p[i].events & G_IO_IN) {
            FD_SET((SOCKET)p[i].fd, &rf);
        }
        if (p[i].events & G_IO_OUT) {
            FD_SET((SOCKET)p[i].fd, &wf);
        }
        FD_SET((SOCKET)p[i].fd, &ef);
    }
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    rc = select(0, &rf, &wf, &ef, &tv);
    if (rc <= 0) {
        return rc == 0 ? 0 : rc;
    }
    for (i = 0; i < n; i++) {
        if (FD_ISSET((SOCKET)p[i].fd, &rf)) {
            p[i].revents |= G_IO_IN;
        }
        if (FD_ISSET((SOCKET)p[i].fd, &wf)) {
            p[i].revents |= G_IO_OUT;
        }
        if (FD_ISSET((SOCKET)p[i].fd, &ef)) {
            p[i].revents |= G_IO_ERR;
        }
    }
    return rc;
}

static void wifi_slirp_poll(void *opaque)
{
    WifiAp *ap = opaque;
    uint32_t timeout = WIFI_SLIRP_POLL_MS;
    int64_t now_ms = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);

    if (!ap->slirp) {
        return;
    }
    wd.polls++;
    if (wd.last_poll_ms) {
        int64_t gap = now_ms - wd.last_poll_ms;
        if (gap > wd.max_poll_gap_ms) {
            wd.max_poll_gap_ms = gap;
        }
        if (gap > 200) {
            wd.polls_gap_big++;
            wifi_diag("POLL-GAP %lldms (polls=%llu)", (long long)gap,
                      (unsigned long long)wd.polls);
        }
    }
    wd.last_poll_ms = now_ms;
    g_array_set_size(ap->pollfds, 0);
    slirp_pollfds_fill(ap->slirp, &timeout, wifi_slirp_add_poll, ap->pollfds);
    if (ap->pollfds->len) {
        wifi_gpoll_winsock(ap->pollfds, 0);
    }
    if (getenv("P0_WIFI_DEBUG")) {
        static int dbg_poll;
        if (ap->pollfds->len && dbg_poll < 200) {
            GPollFD *p = (GPollFD *)ap->pollfds->data;
            uint32_t i;
            int any = 0;
            for (i = 0; i < ap->pollfds->len; i++) {
                if (p[i].revents) {
                    any = 1;
                }
            }
            /* 只在真的有就绪事件时打印，否则 10ms 一次会刷爆日志 */
            if (any) {
                dbg_poll++;
                fprintf(stderr, "[wifi] poll-ready n=%u", ap->pollfds->len);
                for (i = 0; i < ap->pollfds->len && i < 8; i++) {
                    fprintf(stderr, " fd=%" PRId64 " ev=%u re=%u", (int64_t)p[i].fd,
                            (unsigned)p[i].events, (unsigned)p[i].revents);
                }
                fprintf(stderr, "\n");
            }
        }
    }
    slirp_pollfds_poll(ap->slirp, 0, wifi_slirp_get_revents, ap->pollfds);
    timer_mod(ap->poll_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
              MAX(1, MIN(timeout, WIFI_SLIRP_POLL_MS)));
}

/* Must outlive the Slirp instance: slirp_new() only keeps the pointer. */
static const SlirpCb wifi_slirp_cb = {
    .send_packet = wifi_slirp_send_packet,
    .guest_error = wifi_slirp_guest_error,
    .clock_get_ns = wifi_slirp_clock_ns,
    .timer_new = wifi_slirp_timer_new,
    .timer_free = wifi_slirp_timer_free,
    .timer_mod = wifi_slirp_timer_mod,
    .register_poll_fd = wifi_slirp_register_poll_fd,
    .unregister_poll_fd = wifi_slirp_unregister_poll_fd,
    .notify = wifi_slirp_notify,
};

static bool wifi_slirp_init(WifiAp *ap)
{
    SlirpConfig cfg;
    struct in_addr net, mask, host, dhcp, dns;

    memset(&cfg, 0, sizeof(cfg));

    net.s_addr = htonl(0x0a000200);         /* 10.0.2.0 */
    mask.s_addr = htonl(0xffffff00);        /* 255.255.255.0（曾误写 0x0affff00，guest 拿到 /18） */
    host.s_addr = htonl(0x0a000202);        /* 10.0.2.2 */
    dhcp.s_addr = htonl(0x0a000210);        /* 10.0.2.16 */
    dns.s_addr = htonl(0x0a000203);         /* 10.0.2.3 */

    cfg.version = SLIRP_CONFIG_VERSION_MAX;
    cfg.restricted = 0;
    cfg.in_enabled = true;
    cfg.vnetwork = net;
    cfg.vnetmask = mask;
    cfg.vhost = host;
    cfg.in6_enabled = false;
    cfg.vhostname = "wifi";
    cfg.vdhcp_start = dhcp;
    cfg.vnameserver = dns;
    cfg.if_mtu = 0;
    cfg.if_mru = 0;

    ap->slirp = slirp_new(&cfg, &wifi_slirp_cb, ap);
    if (!ap->slirp) {
        return false;
    }
    ap->pollfds = g_array_new(false, false, sizeof(GPollFD));
    ap->poll_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, wifi_slirp_poll, ap);
    timer_mod(ap->poll_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + WIFI_SLIRP_POLL_MS);
    return true;
}

/* ---------------- frames from guest ---------------- */

static void wifi_handle_80211(WifiAp *ap, const uint8_t *f, size_t len)
{
    uint8_t fc0, fc1;
    uint8_t type, subtype;
    uint8_t frame[WIFI_MAX_FRAME];
    size_t n;

    if (len < 24) {
        return;
    }
    fc0 = f[0];
    fc1 = f[1];
    type = (fc0 >> 2) & 3;
    subtype = (fc0 >> 4) & 0xf;

    if (type == 0) {            /* management */
        const uint8_t *sa = f + 10;

        wd.tx_mgmt++;
        if (memcmp(sa, kBcast, 6) != 0) {
            memcpy(ap->if_addr, sa, 6);
        }
        switch (subtype) {
        case 4:                 /* probe request */
            n = wifi_build_beacon(ap, frame, sizeof(frame), true);
            /* mac80211 的 ieee80211_scan_accept_presp 只接受 DA == vif.addr（或开了
             * RANDOM_ADDR 才认 scan_addr），所以 DA 必须是 addresses[0]，
             * 不能用扫描期随机地址，也不能用 radio 的 netlink 地址。 */
            memcpy(frame + 4, ap->vif_addr, 6);
            wifi_send_80211(ap, frame, n);
            break;
        case 11:                /* authentication */
            n = wifi_build_auth(ap, ap->if_addr, frame, sizeof(frame));
            wifi_diag("GUEST-AUTH if=%02x:%02x:%02x:%02x:%02x:%02x",
                      ap->if_addr[0], ap->if_addr[1], ap->if_addr[2],
                      ap->if_addr[3], ap->if_addr[4], ap->if_addr[5]);
            wifi_send_80211(ap, frame, n);
            break;
        case 0:                 /* association request */
            n = wifi_build_assoc_resp(ap, ap->if_addr, frame, sizeof(frame));
            wifi_diag("GUEST-ASSOC");
            wifi_send_80211(ap, frame, n);
            ap->assoc = true;
            break;
        case 10:                /* disassociation */
        case 12:                /* deauthentication */
            wifi_diag("GUEST-DEAUTH subtype=%u", subtype);
            ap->assoc = false;
            break;
        default:
            break;
        }
        return;
    }

    if (type == 2) {            /* data */
        size_t hdr = 24;
        const uint8_t *eth;
        uint8_t ethbuf[WIFI_MAX_FRAME];
        const uint8_t *payload;
        size_t plen;
        uint16_t etype;
        unsigned etype_net;

        wd.tx_data++;
        if (fc1 & 0x40) {       /* protected: no encryption on open network */
            wd.data_drop_prot++;
            return;
        }
        if (subtype & 0x8) {    /* QoS data */
            hdr += 2;
        }
        if (len < hdr + 8) {
            wd.data_drop_short++;
            return;
        }
        if (f[hdr] != 0xaa || f[hdr + 1] != 0xaa || f[hdr + 2] != 0x03) {
            wd.data_drop_llc++;
            return;
        }
        memcpy(&etype, f + hdr + 6, 2);
        etype_net = (unsigned)(f[hdr + 6] << 8 | f[hdr + 7]);
        payload = f + hdr + 8;
        plen = len - hdr - 8;

        /* toDS: addr1 = BSSID, addr2 = SA, addr3 = DA */
        eth = ethbuf;
        memcpy(ethbuf, f + 16, 6);          /* DA (addr3) */
        memcpy(ethbuf + 6, f + 10, 6);      /* SA (addr2) */
        memcpy(ethbuf + 12, &etype, 2);
        if (plen > sizeof(ethbuf) - 14) {
            plen = sizeof(ethbuf) - 14;
        }
        memcpy(ethbuf + 14, payload, plen);
        if (etype_net == 0x0806) {
            wd.guest_arp++;
            if (plen >= 28) {
                const uint8_t *a = ethbuf + 14;
                unsigned op = (unsigned)(a[6] << 8 | a[7]);
                if (op == 2) {
                    wd.guest_arp_reply++;
                }
                if (wifi_diag_on()) {
                    wifi_diag("GUEST-ARP op=%u %u.%u.%u.%u->%u.%u.%u.%u da=%02x:%02x:%02x:%02x:%02x:%02x",
                              op, a[14], a[15], a[16], a[17],
                              a[24], a[25], a[26], a[27],
                              ethbuf[0], ethbuf[1], ethbuf[2], ethbuf[3],
                              ethbuf[4], ethbuf[5]);
                }
            }
        } else if (etype_net == 0x0800) {
            if (plen >= 20 + 8 && ethbuf[14 + 9] == 17) {
                unsigned sp = (unsigned)(ethbuf[14 + 20] << 8 | ethbuf[14 + 21]);
                unsigned dp = (unsigned)(ethbuf[14 + 22] << 8 | ethbuf[14 + 23]);
                if (sp == 67 || dp == 67 || sp == 68 || dp == 68) {
                    wd.guest_dhcp++;
                    if (wifi_diag_on()) {
                        wifi_diag("GUEST-DHCP udp %u->%u len=%zu da=%02x:%02x:%02x:%02x:%02x:%02x",
                                  sp, dp, plen, ethbuf[0], ethbuf[1], ethbuf[2],
                                  ethbuf[3], ethbuf[4], ethbuf[5]);
                    }
                }
            }
        } else {
            wd.guest_other++;
        }
        if (getenv("P0_WIFI_DEBUG")) {
            static int dbg_d;
            if (dbg_d < 60) {
                dbg_d++;
                fprintf(stderr,
                        "[wifi] guest-data etype=0x%04x plen=%zu dst=%02x:%02x:%02x:%02x:%02x:%02x slirp=%p\n",
                        etype, plen, ethbuf[0], ethbuf[1], ethbuf[2], ethbuf[3],
                        ethbuf[4], ethbuf[5], (void *)ap->slirp);
            }
        }
        if (ap->slirp) {
            slirp_input(ap->slirp, eth, (int)(14 + plen));
        }
        return;
    }
    wd.tx_other++;
}

static void wifi_beacon_fire(void *opaque)
{
    WifiAp *ap = opaque;
    uint8_t frame[WIFI_MAX_FRAME];
    size_t n;

    if (!ap->radio_created && getenv("P0_WIFI_INJECT_RADIO")) {
        /* 照官方 netsimd：radio 由 host 侧用 HWSIM_CMD_NEW_RADIO 建，
         * 并且显式带 USE_CHANCTX（否则 mac80211 不走 chanctx，hwsim 的 RX
         * 门（data->started/channel）会把所有帧静默丢掉）。
         * guest 的 RX 队列还没就绪时 wifi_inject 返回 false，下一个 tick 再试。 */
        NlBuf m;
        uint32_t chans = 1;
        static const uint8_t perm[6] = {0x02, 0x15, 0xb2, 0x00, 0x00, 0x00};
        static const char rname[] = "wlan0";

        nl_init(&m, HWSIM_CMD_NEW_RADIO);
        nl_attr(&m, HWSIM_ATTR_PERM_ADDR, perm, 6);
        nl_attr(&m, HWSIM_ATTR_CHANNELS, &chans, 4);
        nl_attr(&m, HWSIM_ATTR_USE_CHANCTX, NULL, 0);
        nl_attr(&m, HWSIM_ATTR_RADIO_NAME, rname, sizeof(rname) - 1);
        nl_finish(&m);
        if (!wifi_inject(ap->n, m.raw, m.bb.len)) {
            timer_mod(ap->beacon_timer,
                      qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + WIFI_BEACON_INT_MS);
            return;
        }
        ap->radio_created = true;
        if (getenv("P0_WIFI_DEBUG")) {
            fprintf(stderr, "[wifi] NEW_RADIO injected len=%zu\n", m.bb.len);
        }
    }

    {
        int64_t now_ms = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
        int txpend, rxempty;

        if (wd.last_beacon_ms) {
            int64_t gap = now_ms - wd.last_beacon_ms;

            if (gap > wd.max_beacon_gap_ms) {
                wd.max_beacon_gap_ms = gap;
            }
            if (gap > 300) {
                wd.beacons_gap_big++;
                wifi_diag("BEACON-GAP %lldms", (long long)gap);
            }
        }
        wd.last_beacon_ms = now_ms;
        txpend = !virtio_queue_empty(wifi_tx_queue(ap->n));
        rxempty = virtio_queue_empty(wifi_rx_queue(ap->n));
        if (txpend && !ap->n->vqs[0].tx_waiting &&
            (VIRTIO_DEVICE(ap->n)->status & VIRTIO_CONFIG_S_DRIVER_OK) &&
            VIRTIO_DEVICE(ap->n)->vm_running) {
            /* Safety net: if a kick was ever lost, drain the TX ring from the
             * periodic tick instead of waiting for the guest to kick again. */
            wifi_diag("TXQ-POLL-WAKE");
            virtio_queue_set_notification(wifi_tx_queue(ap->n), 0);
            ap->n->vqs[0].tx_waiting = 1;
            qemu_bh_schedule(ap->n->vqs[0].tx_bh);
        }
        if (txpend) {
            wd.pending_streak++;
            if (wd.pending_streak == 3) {
                wifi_diag("TXQ-PENDING >=300ms (rxempty=%d)", rxempty);
            }
        } else if (wd.pending_streak) {
            if (wd.pending_streak >= 3) {
                wifi_diag("TXQ-PENDING cleared after %d ticks", wd.pending_streak);
            }
            wd.pending_streak = 0;
        }
        if (now_ms - wd.last_stat_ms >= 1000) {
            wd.last_stat_ms = now_ms;
            if (wifi_diag_on()) {
                wifi_diag("STAT tx_msg=%llu mg=%llu data=%llu oth=%llu dcnt=%llu drop=%llu/%llu/%llu "
                          "inj=%llu/%llu/%llu/%llu slirp=%llu arp=%llu dhcp=%llu ip=%llu "
                          "garp=%llu gdhcp=%llu bcn=%llu/%llu q=%d/%d gapP=%lld/%lld gapB=%lld/%lld",
                          (unsigned long long)wd.tx_msg,
                          (unsigned long long)wd.tx_mgmt,
                          (unsigned long long)wd.tx_data,
                          (unsigned long long)wd.tx_other,
                          (unsigned long long)wd.data_drop_prot,
                          (unsigned long long)(wd.data_drop_prot + wd.data_drop_short + wd.data_drop_llc),
                          (unsigned long long)wd.data_drop_short,
                          (unsigned long long)wd.data_drop_llc,
                          (unsigned long long)wd.inj_ok,
                          (unsigned long long)wd.inj_empty,
                          (unsigned long long)wd.inj_pop,
                          (unsigned long long)wd.inj_notready,
                          (unsigned long long)wd.slirp_out,
                          (unsigned long long)wd.slirp_arp,
                          (unsigned long long)wd.slirp_dhcp,
                          (unsigned long long)wd.slirp_ip,
                          (unsigned long long)wd.guest_arp,
                          (unsigned long long)wd.guest_dhcp,
                          (unsigned long long)wd.beacon_ok,
                          (unsigned long long)wd.beacon_fail,
                          txpend, rxempty,
                          (long long)wd.polls_gap_big,
                          (long long)wd.max_poll_gap_ms,
                          (long long)wd.beacons_gap_big,
                          (long long)wd.max_beacon_gap_ms);
            }
        }
    }
    n = wifi_build_beacon(ap, frame, sizeof(frame), false);
    if (wifi_send_80211(ap, frame, n)) {
        wd.beacon_ok++;
    } else {
        wd.beacon_fail++;
    }
    timer_mod(ap->beacon_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + WIFI_BEACON_INT_MS);
}

static void wifi_ack_tx(WifiAp *ap, const uint8_t *attrs, size_t alen)
{
    NlBuf m;
    size_t tlen = 0, flen = 0, ilen = 0;
    const uint8_t *tx = nla_find(attrs, alen, HWSIM_ATTR_ADDR_TRANSMITTER, &tlen);
    const uint8_t *flags_p = nla_find(attrs, alen, HWSIM_ATTR_FLAGS, &flen);
    const uint8_t *cookie = nla_find(attrs, alen, HWSIM_ATTR_COOKIE, &ilen);
    uint32_t flags = 0;
    uint32_t signal = (uint32_t)-50;
    uint64_t cookie64 = 0;      /* kernel policy: HWSIM_ATTR_COOKIE is NLA_U64 */

    if (flen >= 4) {
        memcpy(&flags, flags_p, 4);
    }
    flags |= HWSIM_TX_STAT_ACK;
    if (cookie && ilen >= 4) {
        memcpy(&cookie64, cookie, MIN(ilen, sizeof(cookie64)));
    }

    nl_init(&m, HWSIM_CMD_TX_INFO_FRAME);
    nl_attr(&m, HWSIM_ATTR_ADDR_TRANSMITTER, tx ? tx : ap->sta, 6);
    nl_attr(&m, HWSIM_ATTR_FLAGS, &flags, 4);
    nl_attr(&m, HWSIM_ATTR_COOKIE, &cookie64, sizeof(cookie64));
    nl_attr(&m, HWSIM_ATTR_SIGNAL, &signal, 4);
    if (tx) {
        uint8_t tmp[64];
        size_t copy = MIN(tlen, sizeof(tmp));

        memcpy(tmp, tx, copy);
        nl_attr(&m, HWSIM_ATTR_TX_INFO, tmp, copy);
    }
    nl_finish(&m);
    wifi_inject(ap->n, m.raw, m.bb.len);
}

static void wifi_handle_tx_msg(WifiAp *ap, const uint8_t *buf, size_t len)
{
    uint32_t nl_len = 0;
    uint8_t cmd;
    size_t hdr_len = 16 + 4;
    const uint8_t *attrs;
    size_t alen, flen = 0;
    const uint8_t *frame;
    size_t frame_len = 0;
    const uint8_t *trans;

    if (len < hdr_len) {
        return;
    }
    memcpy(&nl_len, buf, 4);
    cmd = buf[16];
    if (nl_len && nl_len <= len) {
        len = nl_len;
    }
    attrs = buf + hdr_len;
    alen = len - hdr_len;

    wd.tx_msg++;
    if (cmd != HWSIM_CMD_FRAME) {
        wd.tx_cmd_other++;
        return;
    }
    trans = nla_find(attrs, alen, HWSIM_ATTR_ADDR_TRANSMITTER, &flen);
    if (trans && flen == 6) {
        memcpy(ap->sta, trans, 6);
        /* hwsim 的 addresses[0]（网卡/STA 地址）与 addresses[1]（netlink 查找键）
         * 只差首字节 bit6，见 mac80211_hwsim_new_radio。 */
        memcpy(ap->vif_addr, trans, 6);
        ap->vif_addr[0] &= (uint8_t)~0x40;
    }
    {
        size_t freq_len = 0;
        const uint8_t *freq_p = nla_find(attrs, alen, HWSIM_ATTR_FREQ, &freq_len);

        if (freq_p && freq_len >= 4) {
            uint32_t f;

            memcpy(&f, freq_p, 4);
            if (f) {
                ap->cur_freq = f;
            }
        }
    }
    if (getenv("P0_WIFI_DEBUG")) {
        static int dbg_dump;
        if (dbg_dump < 2) {
            size_t off = 0;
            dbg_dump++;
            fprintf(stderr, "[wifi] dump alen=%zu\n", alen);
            while (off + 4 <= alen) {
                uint16_t l, ty;

                memcpy(&l, attrs + off, 2);
                memcpy(&ty, attrs + off + 2, 2);
                fprintf(stderr, "[wifi]   attr type=%u len=%u data0=%02x\n",
                        ty & HWSIM_ATTR_TYPE_MASK, l - 4,
                        l > 4 ? attrs[off + 4] : 0);
                if (l < 4) {
                    break;
                }
                off += (l + 3) & ~3u;
            }
        }
    }
    frame = nla_find(attrs, alen, HWSIM_ATTR_FRAME, &frame_len);
    if (getenv("P0_WIFI_DEBUG")) {
        static int dbg_tx;
        if (dbg_tx < 40) {
            dbg_tx++;
            {
                size_t dl = 0;
                const uint8_t *dp = nla_find(attrs, alen, HWSIM_ATTR_FREQ, &dl);
                uint32_t dv = 0;

                if (dp && dl >= 4) {
                    memcpy(&dv, dp, 4);
                }
                fprintf(stderr,
                        "[wifi] tx cmd=%u len=%zu fc0=0x%02x fc1=0x%02x freqattr=%u cur=%u trans=%02x:%02x:%02x:%02x:%02x:%02x\n",
                        cmd, frame_len, frame_len > 1 ? frame[0] : 0,
                        frame_len > 1 ? frame[1] : 0, dv, ap->cur_freq,
                        ap->sta[0], ap->sta[1], ap->sta[2], ap->sta[3],
                        ap->sta[4], ap->sta[5]);
            }
        }
    }
    if (frame && frame_len) {
        wifi_handle_80211(ap, frame, frame_len);
    }
    wifi_ack_tx(ap, attrs, alen);
}

/* ---------------- virtio device ---------------- */

struct virtio_wifi_config {
    uint8_t mac[6];
    uint16_t mtu;
} __attribute__((packed));

static size_t virtio_wifi_flush_tx(VirtIOWifi *n, VirtIOWifiQueue *q)
{
    VirtIODevice *vdev = VIRTIO_DEVICE(n);
    VirtQueue *vq = q->tx;
    WifiAp *ap = n->opaque;
    size_t num_packets = 0;

    while (num_packets < WIFI_TX_BURST) {
        VirtQueueElement *elem = virtqueue_pop(vq, sizeof(VirtQueueElement));
        uint8_t msg[WIFI_MAX_FRAME + 128];
        size_t len;

        if (!elem) {
            break;
        }
        if (elem->out_num >= 1) {
            len = iov_to_buf(elem->out_sg, elem->out_num, 0, msg, sizeof(msg));

            if (ap) {
                wifi_handle_tx_msg(ap, msg, len);
            }
        }
        virtqueue_push(vq, elem, 0);
        virtio_notify(vdev, vq);
        g_free(elem);
        num_packets++;
    }
    return num_packets;
}

static void virtio_wifi_handle_tx(VirtIODevice *vdev, VirtQueue *vq)
{
    VirtIOWifi *n = VIRTIO_WIFI(vdev);
    VirtIOWifiQueue *q = &n->vqs[0];

    if (!(n->status & VIRTIO_LINK_UP) || q->tx_waiting) {
        return;
    }
    q->tx_waiting = 1;
    if (!vdev->vm_running) {
        return;
    }
    virtio_queue_set_notification(vq, 0);
    qemu_bh_schedule(q->tx_bh);
}

static void virtio_wifi_tx_bh(void *opaque)
{
    VirtIOWifiQueue *q = opaque;
    VirtIOWifi *n = q->parent;
    VirtIODevice *vdev = VIRTIO_DEVICE(n);
    size_t ret;

    q->tx_waiting = 0;
    if (!vdev->vm_running) {
        return;
    }
    ret = virtio_wifi_flush_tx(n, q);
    if (ret >= WIFI_TX_BURST) {
        /* Hit the burst cap: more frames may be pending.  Keep guest kicks
         * suppressed and schedule another round. */
        virtio_queue_set_notification(q->tx, 0);
        q->tx_waiting = 1;
        qemu_bh_schedule(q->tx_bh);
        return;
    }
    /*
     * Re-enable guest kicks and drain anything the guest queued while kicks
     * were suppressed.  A kick issued in that window is dropped by the
     * driver (used->flags NO_NOTIFY), so without this re-check the remaining
     * frame(s) can sit in the avail ring forever and stall the whole queue.
     */
    virtio_queue_set_notification(q->tx, 1);
    ret = virtio_wifi_flush_tx(n, q);
    if (ret > 0) {
        virtio_queue_set_notification(q->tx, 0);
        q->tx_waiting = 1;
        qemu_bh_schedule(q->tx_bh);
    }
}

static void virtio_wifi_handle_rx(VirtIODevice *vdev, VirtQueue *vq)
{
    /* device-initiated; nothing to do */
}

static void virtio_wifi_device_realize(DeviceState *dev, Error **errp)
{
    VirtIODevice *vdev = VIRTIO_DEVICE(dev);
    VirtIOWifi *n = VIRTIO_WIFI(dev);
    WifiAp *ap;
    struct virtio_wifi_config *cfg;

    virtio_init(vdev, VIRTIO_ID_MAC80211_HWSIM, sizeof(struct virtio_wifi_config));
    virtio_add_feature(&vdev->host_features, VIRTIO_F_VERSION_1);

    cfg = vdev->config;
    memcpy(cfg->mac, kStaMac, 6);
    cfg->mtu = 1500;

    n->vqs = g_new0(VirtIOWifiQueue, VIRTIO_WIFI_QUEUE_SETS);
    n->vqs[0].parent = n;
    n->vqs[0].tx = virtio_add_queue(vdev, VIRTIO_WIFI_TX_QUEUE_SIZE,
                                    virtio_wifi_handle_tx);
    n->vqs[0].tx_bh = qemu_bh_new(virtio_wifi_tx_bh, &n->vqs[0]);
    n->vqs[0].rx = virtio_add_queue(vdev, VIRTIO_WIFI_RX_QUEUE_SIZE,
                                    virtio_wifi_handle_rx);
    n->vqs[0].tx_waiting = 0;
    n->tx_burst = WIFI_TX_BURST;
    memcpy(n->mac, kStaMac, 6);
    n->status = VIRTIO_LINK_UP;
    n->qdev = dev;

    ap = g_new0(WifiAp, 1);
    ap->n = n;
    wifi_diag_open();
    ap->seq = 1;
    ap->cur_freq = WIFI_AP_FREQ;
    memcpy(ap->if_addr, kIfAddr, 6);
    memcpy(ap->sta, kStaMac, 6);
    memcpy(ap->vif_addr, kIfAddr, 6);
    n->opaque = ap;
    if (!wifi_slirp_init(ap)) {
        error_setg(errp, "virtio-wifi: failed to create slirp instance");
        return;
    }
    ap->beacon_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, wifi_beacon_fire, ap);
    timer_mod(ap->beacon_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + WIFI_BEACON_INT_MS);
    qemu_log_mask(LOG_UNIMP, "virtio-wifi: open AP AndroidWifi + slirp ready\n");
}

static void virtio_wifi_device_unrealize(DeviceState *dev)
{
    VirtIODevice *vdev = VIRTIO_DEVICE(dev);
    VirtIOWifi *n = VIRTIO_WIFI(dev);
    WifiAp *ap = n->opaque;

    virtio_del_queue(vdev, 0);
    virtio_del_queue(vdev, 1);
    qemu_bh_delete(n->vqs[0].tx_bh);
    g_free(n->vqs);
    n->vqs = NULL;
    if (ap) {
        timer_del(ap->beacon_timer);
        timer_free(ap->beacon_timer);
        timer_del(ap->poll_timer);
        timer_free(ap->poll_timer);
        if (ap->slirp) {
            slirp_cleanup(ap->slirp);
        }
        g_array_unref(ap->pollfds);
        g_free(ap);
        n->opaque = NULL;
    }
    virtio_cleanup(vdev);
}

static uint64_t virtio_wifi_get_features(VirtIODevice *vdev, uint64_t features,
                                         Error **errp)
{
    return vdev->host_features;
}

static void virtio_wifi_set_features(VirtIODevice *vdev, uint64_t features)
{
}

static int virtio_wifi_set_status(VirtIODevice *vdev, uint8_t status)
{
    VirtIOWifi *n = VIRTIO_WIFI(vdev);
    VirtIOWifiQueue *q = &n->vqs[0];
    bool started = (status & VIRTIO_CONFIG_S_DRIVER_OK) &&
                   (n->status & VIRTIO_LINK_UP) && vdev->vm_running;

    if (started) {
        qemu_bh_schedule(q->tx_bh);
    } else {
        qemu_bh_cancel(q->tx_bh);
        if ((status & VIRTIO_CONFIG_S_DRIVER_OK) && vdev->vm_running) {
            virtio_queue_set_notification(q->tx, 1);
        }
    }
    return 0;
}

static void virtio_wifi_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    VirtioDeviceClass *vdc = VIRTIO_DEVICE_CLASS(klass);

    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    vdc->realize = virtio_wifi_device_realize;
    vdc->unrealize = virtio_wifi_device_unrealize;
    vdc->get_features = virtio_wifi_get_features;
    vdc->set_features = virtio_wifi_set_features;
    vdc->set_status = virtio_wifi_set_status;
}

static const TypeInfo virtio_wifi_info = {
    .name = TYPE_VIRTIO_WIFI,
    .parent = TYPE_VIRTIO_DEVICE,
    .instance_size = sizeof(VirtIOWifi),
    .class_init = virtio_wifi_class_init,
};

static void virtio_register_types(void)
{
    type_register_static(&virtio_wifi_info);
}

type_init(virtio_register_types)

