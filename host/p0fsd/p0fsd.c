// p0fsd: guest-side raw-FUSE daemon that mounts a host shared directory (P0 FileService, 127.0.0.1:17007)
// into the Android storage stack. Freestanding C (no libc, raw syscalls), x86_64 + aarch64.
//
// Usage:
//   p0fsd --host 10.0.2.2 --port 17007 --token <hex32> --root <rootId> --mount <guestDir> [--ns 1]
//   p0fsd --unmount <guestDir> [--ns 1]
//
// Mount is performed inside /proc/<ns>/ns/mnt (default 1 = init mount namespace) so that the shared
// subtree propagation (/data is shared:36) makes the new mount visible to MediaProvider's FUSE lower
// lookups in every namespace view (/data/media/0/<dir>, /mnt/pass_through/..., /storage/emulated/0/<dir>).
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef int i32;
typedef unsigned long long u64;
typedef long long i64;
typedef unsigned long usize;

#ifdef __aarch64__
#define SYS_read 63
#define SYS_write 64
#define SYS_close 57
#define SYS_openat 56
#define SYS_nanosleep 101
#define SYS_socket 198
#define SYS_connect 203
#define SYS_setsockopt 208
#define SYS_recvfrom 207
#define SYS_sendto 206
#define SYS_exit 93
#define SYS_exit_group 94
#define SYS_mount 40
#define SYS_umount2 39
#define SYS_setns 268
#define SYS_getpid 172
#define SYS_prctl 167
static long sys6(long n, long a, long b, long c, long d, long e, long f) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    register long x5 __asm__("x5") = f;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
}
__asm__(".globl _start\n_start:\n mov x0, sp\n mov x1, #-16\n and x2, x0, x1\n mov sp, x2\n bl start_c\n");
#else
#define SYS_read 0
#define SYS_write 1
#define SYS_close 3
#define SYS_openat 257
#define SYS_nanosleep 35
#define SYS_socket 41
#define SYS_connect 42
#define SYS_setsockopt 54
#define SYS_recvfrom 45
#define SYS_sendto 44
#define SYS_exit 60
#define SYS_exit_group 231
#define SYS_mount 165
#define SYS_umount2 166
#define SYS_setns 308
#define SYS_getpid 39
#define SYS_prctl 157
static long sys6(long n, long a, long b, long c, long d, long e, long f) {
    long r;
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}
__asm__(".globl _start\n_start:\n xor %rbp, %rbp\n mov %rsp, %rdi\n and $-16, %rsp\n call start_c\n");
#endif

static long sys3(long n, long a, long b, long c) { return sys6(n, a, b, c, 0, 0, 0); }
static long sys4(long n, long a, long b, long c, long d) { return sys6(n, a, b, c, d, 0, 0); }

void *memset(void *d, int c, usize n) { u8 *p = (u8 *)d; while (n--) *p++ = (u8)c; return d; }
void *memcpy(void *d, const void *s, usize n) { u8 *a = (u8 *)d; const u8 *b = (const u8 *)s; while (n--) *a++ = *b++; return d; }
static void mmove(void *d, const void *s, usize n) { u8 *a = (u8 *)d; const u8 *b = (const u8 *)s; if (a < b) { while (n--) *a++ = *b++; } else { while (n--) a[n] = b[n]; } }
static long slen(const char *s) { long n = 0; while (s[n]) n++; return n; }
static int scmp(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return (unsigned char)*a - (unsigned char)*b; }
static int ssncmp(const char *a, const char *b, long n) { for (long i = 0; i < n; i++) { if (a[i] != b[i]) return (unsigned char)a[i] - (unsigned char)b[i]; if (!a[i]) return 0; } return 0; }

// ---------------- constants ----------------
#define AT_FDCWD -100
#define O_RDONLY 0
#define O_RDWR 2
#define O_CLOEXEC 02000000
#define CLONE_NEWNS 0x00020000
#define MS_NOSUID 2
#define MS_NODEV 4
#define MS_NOEXEC 8
#define MNT_DETACH 2
#define AF_INET 2
#define SOCK_STREAM 1
#define SOL_SOCKET 1
#define SO_RCVTIMEO 20
#define SO_SNDTIMEO 21
#define IPPROTO_TCP 6

// errno
#define EPERM 1
#define ENOENT 2
#define EIO 5
#define EBADF 9
#define EACCES 13
#define EEXIST 17
#define ENOTDIR 20
#define EISDIR 21
#define EINVAL 22
#define ENOSPC 28
#define EROFS 30
#define ENOTEMPTY 39
#define ENOSYS 38
#define ENODATA 61
#define EOPNOTSUPP 95
#define EBUSY 16
#define ENOTCONN 107
#define ENAMETOOLONG 36

// ---------------- logging ----------------
static void logstr(const char *s) { sys3(SYS_write, 2, (long)s, slen(s)); }
static void lognum(const char *tag, long v) {
    char b[96];
    int i = 0;
    while (tag[i] && i < 60) { b[i] = tag[i]; i++; }
    if (v < 0) { b[i++] = '-'; v = -v; }
    char t[24];
    int j = 0;
    unsigned long x = (unsigned long)v;
    if (!x) t[j++] = '0';
    while (x) { t[j++] = (char)('0' + (x % 10)); x /= 10; }
    while (j) b[i++] = t[--j];
    b[i++] = '\n';
    sys3(SYS_write, 2, (long)b, i);
}

// ---------------- string buffer ----------------
struct SB { char *p; long n; long cap; int ovf; };
static void sb_init(struct SB *s, char *buf, long cap) { s->p = buf; s->n = 0; s->cap = cap; s->ovf = 0; }
static void sb_add(struct SB *s, const char *d, long n) {
    if (s->n + n + 1 > s->cap) { s->ovf = 1; return; }
    memcpy(s->p + s->n, d, (usize)n);
    s->n += n;
    s->p[s->n] = 0;
}
static void sb_str(struct SB *s, const char *d) { sb_add(s, d, slen(d)); }
static void sb_ch(struct SB *s, char c) { sb_add(s, &c, 1); }
static void sb_u64(struct SB *s, u64 v) {
    char t[24];
    int j = 0;
    if (!v) t[j++] = '0';
    while (v) { t[j++] = (char)('0' + (v % 10)); v /= 10; }
    while (j) sb_ch(s, t[--j]);
}
// JSON string escape (UTF-8 bytes >= 0x20 pass through; control/quote/backslash escaped)
static void sb_jstr(struct SB *s, const char *d, long n) {
    static const char hex[] = "0123456789abcdef";
    sb_ch(s, '"');
    for (long i = 0; i < n; i++) {
        unsigned char c = (unsigned char)d[i];
        if (c == '"' || c == '\\') { sb_ch(s, '\\'); sb_ch(s, (char)c); }
        else if (c == '\n') sb_str(s, "\\n");
        else if (c == '\r') sb_str(s, "\\r");
        else if (c == '\t') sb_str(s, "\\t");
        else if (c < 0x20) { sb_str(s, "\\u00"); sb_ch(s, hex[c >> 4]); sb_ch(s, hex[c & 15]); }
        else sb_ch(s, (char)c);
    }
    sb_ch(s, '"');
}

// ---------------- minimal JSON reader (zero-copy, works on NUL-terminated text) ----------------
static const char *j_ws(const char *p) { while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++; return p; }
static const char *j_skipv(const char *p) {
    p = j_ws(p);
    if (*p == '"') {
        p++;
        while (*p && *p != '"') { if (*p == '\\' && p[1]) p++; p++; }
        if (*p == '"') p++;
        return p;
    }
    if (*p == '{' || *p == '[') {
        char open = *p, close = open == '{' ? '}' : ']';
        p++;
        int depth = 1;
        while (*p && depth > 0) {
            if (*p == '"') { p = j_skipv(p); continue; }
            if (*p == open) depth++;
            else if (*p == close) depth--;
            p++;
        }
        return p;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\n' && *p != '\r' && *p != '\t') p++;
    return p;
}
// find key in the object starting at obj ('{'); returns pointer to value start or 0
static const char *j_get(const char *obj, const char *key) {
    if (!obj) return 0;
    const char *p = j_ws(obj);
    if (*p != '{') return 0;
    p++;
    long kl = slen(key);
    for (;;) {
        p = j_ws(p);
        if (*p == '}') return 0;
        if (*p != '"') return 0;
        const char *ks = p + 1;
        const char *ke = j_skipv(p);
        if (ke <= ks) return 0;
        long klen = (long)(ke - ks - 1);
        p = j_ws(ke);
        if (*p != ':') return 0;
        p = j_ws(p + 1);
        const char *vs = p;
        const char *ve = j_skipv(p);
        if (klen == kl && ssncmp(ks, key, kl) == 0) return vs;
        p = j_ws(ve);
        if (*p == ',') { p++; continue; }
        return 0;
    }
}
// copy decoded JSON string value at p into out
static int j_str(const char *p, char *out, long cap) {
    if (!p) return 0;
    p = j_ws(p);
    if (*p != '"') return 0;
    p++;
    long i = 0;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p) {
            char e = *p++;
            if (e == 'n') c = '\n';
            else if (e == 'r') c = '\r';
            else if (e == 't') c = '\t';
            else if (e == 'u') {
                // \uXXXX: only handle ASCII subset (rest -> '?')
                unsigned v = 0;
                for (int k = 0; k < 4 && *p; k++) {
                    char h = *p++;
                    v <<= 4;
                    if (h >= '0' && h <= '9') v |= (unsigned)(h - '0');
                    else if (h >= 'a' && h <= 'f') v |= (unsigned)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') v |= (unsigned)(h - 'A' + 10);
                }
                c = v < 0x80 ? (char)v : '?';
            } else c = e;
        }
        if (i + 1 < cap) out[i++] = c;
    }
    if (cap > 0) out[i] = 0;
    return 1;
}
static int j_u64(const char *p, u64 *out) {
    if (!p) return 0;
    p = j_ws(p);
    if (*p == '"') { p++; }
    u64 v = 0;
    int any = 0;
    for (;;) {
        if (*p >= '0' && *p <= '9') { v = v * 10 + (u64)(*p - '0'); p++; any = 1; }
        else if (*p == '.') { while (*p >= '0' && *p <= '9') p++; break; }
        else break;
    }
    if (!any) return 0;
    *out = v;
    return 1;
}
static int j_bool(const char *p, int *out) {
    if (!p) return 0;
    p = j_ws(p);
    if (ssncmp(p, "true", 4) == 0) { *out = 1; return 1; }
    if (ssncmp(p, "false", 5) == 0) { *out = 0; return 1; }
    return 0;
}

// ---------------- TCP ----------------
static u16 htons(u16 x) { return (u16)((x >> 8) | (x << 8)); }
static long tcp_connect(const char *host, int port) {
    u32 ip = 0;
    int dots = 0;
    for (const char *p = host; *p;) {
        if (*p < '0' || *p > '9') { dots = 99; break; }
        u32 v = 0;
        while (*p >= '0' && *p <= '9') v = v * 10 + (u32)(*p++ - '0');
        ip = (ip << 8) | (v & 0xff);
        if (*p == '.') { p++; dots++; }
        else break;
    }
    if (dots != 3) return -EINVAL;
    ip = ((ip & 0xff) << 24) | ((ip & 0xff00) << 8) | ((ip >> 8) & 0xff00) | ((ip >> 24) & 0xff);
    long fd = sys3(SYS_socket, AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return fd;
    struct { u16 fam; u16 port; u32 addr; u8 zero[8]; } sa;
    memset(&sa, 0, sizeof(sa));
    sa.fam = AF_INET;
    sa.port = htons((u16)port);
    sa.addr = ip;
    long r = sys3(SYS_connect, fd, (long)&sa, (long)sizeof(sa));
    if (r < 0) { sys3(SYS_close, fd, 0, 0); return r; }
    struct { long s, us; } tv;
    tv.s = 30;
    tv.us = 0;
    sys6(SYS_setsockopt, fd, SOL_SOCKET, SO_RCVTIMEO, (long)&tv, 16, 0);
    sys6(SYS_setsockopt, fd, SOL_SOCKET, SO_SNDTIMEO, (long)&tv, 16, 0);
    return fd;
}
static long sock_write_all(long fd, const void *buf, long n) {
    const u8 *p = (const u8 *)buf;
    long off = 0;
    while (off < n) {
        long w = sys6(SYS_sendto, fd, (long)(p + off), n - off, 0, 0, 0);
        if (w <= 0) return w < 0 ? w : -EIO;
        off += w;
    }
    return 0;
}
static long sock_read_all(long fd, void *buf, long n) {
    u8 *p = (u8 *)buf;
    long off = 0;
    while (off < n) {
        long r = sys6(SYS_recvfrom, fd, (long)(p + off), n - off, 0, 0, 0);
        if (r <= 0) return r < 0 ? r : -EIO;
        off += r;
    }
    return 0;
}

// frame: u32 LE len + u8 kind + payload
static long send_frame(long fd, u8 kind, const void *payload, long plen) {
    u8 hdr[5];
    u32 len = (u32)(1 + plen);
    memcpy(hdr, &len, 4);
    hdr[4] = kind;
    long r = sock_write_all(fd, hdr, 5);
    if (r < 0) return r;
    if (plen > 0) return sock_write_all(fd, payload, plen);
    return 0;
}
static long recv_frame(long fd, u8 *body, long cap, long *out_plen) {
    u8 hdr[4];
    long r = sock_read_all(fd, hdr, 4);
    if (r < 0) return r;
    u32 len;
    memcpy(&len, hdr, 4);
    if (len < 1 || (long)len > cap) return -EIO;
    r = sock_read_all(fd, body, (long)len);
    if (r < 0) return r;
    *out_plen = (long)len;
    return 0;
}

// ---------------- host RPC ----------------
static const char *g_host = "10.0.2.2";
static int g_port = 17007;
static const char *g_token = "";
static const char *g_root = "downloads";

static int err_str_to_errno(const char *e) {
    if (!e || !*e) return -EIO;
    if (scmp(e, "auth") == 0) return -EACCES;
    if (scmp(e, "disabled") == 0) return -ENOENT;
    if (scmp(e, "no_root") == 0) return -ENOENT;
    if (scmp(e, "read_only") == 0) return -EROFS;
    if (scmp(e, "not_found") == 0) return -ENOENT;
    if (scmp(e, "exists") == 0) return -EEXIST;
    if (scmp(e, "not_empty") == 0) return -ENOTEMPTY;
    if (scmp(e, "not_dir") == 0) return -ENOTDIR;
    if (scmp(e, "is_dir") == 0) return -EISDIR;
    if (scmp(e, "bad_name") == 0) return -EINVAL;
    if (scmp(e, "bad_op") == 0) return -EINVAL;
    if (scmp(e, "bad_json") == 0) return -EIO;
    if (scmp(e, "bad_frame") == 0) return -EIO;
    if (scmp(e, "escape") == 0) return -EACCES;
    if (scmp(e, "nospc") == 0) return -ENOSPC;
    if (scmp(e, "denied") == 0) return -EACCES;
    if (scmp(e, "busy") == 0) return -EBUSY;
    if (scmp(e, "too_many_open") == 0) return -EIO;
    if (scmp(e, "internal") == 0) return -EIO;
    return -EIO;
}

static u8 g_rx[600 * 1024];  // shared receive buffer (single-threaded)
static u8 g_tx[600 * 1024];
static char g_tmp[600 * 1024];

// sends hello; returns 0 ok or negative errno; keeps fd open
static long rpc_hello(long fd) {
    char hb[1024];
    struct SB s;
    sb_init(&s, hb, sizeof(hb));
    sb_str(&s, "{\"token\":");
    sb_jstr(&s, g_token, slen(g_token));
    sb_str(&s, ",\"op\":\"hello\"}");
    if (s.ovf) return -EIO;
    long r = send_frame(fd, 0x01, s.p, s.n);
    if (r < 0) return r;
    long plen = 0;
    r = recv_frame(fd, g_rx, sizeof(g_rx), &plen);
    if (r < 0) return r;
    if (g_rx[0] != 0x01) return -EIO;
    g_rx[plen] = 0;
    int ok = 0;
    j_bool(j_get((const char *)g_rx + 1, "ok"), &ok);
    if (!ok) {
        char eb[64] = {0};
        j_str(j_get((const char *)g_rx + 1, "err"), eb, sizeof(eb));
        logstr("p0fsd: hello rejected err=");
        logstr(eb);
        logstr("\n");
        return -EACCES;
    }
    return 0;
}

// one-shot control RPC: connect + hello + request -> response JSON text into out (NUL terminated)
static long rpc_once(const char *req, char *out, long outcap) {
    long fd = tcp_connect(g_host, g_port);
    if (fd < 0) return fd;
    long r = rpc_hello(fd);
    if (r < 0) { sys3(SYS_close, fd, 0, 0); return r; }
    long rl = slen(req);
    // req already built with leading '{'; we need token in the first frame? token only needed first frame (hello) — ok.
    r = send_frame(fd, 0x01, req, rl);
    if (r < 0) { sys3(SYS_close, fd, 0, 0); return r; }
    long plen = 0;
    r = recv_frame(fd, g_rx, sizeof(g_rx) - 1, &plen);
    sys3(SYS_close, fd, 0, 0);
    if (r < 0) return r;
    if (g_rx[0] != 0x01) return -EIO;
    g_rx[plen] = 0;
    long n = plen - 1;
    if (n >= outcap) n = outcap - 1;
    memcpy(out, g_rx + 1, (usize)n);
    out[n] = 0;
    return 0;
}

// check response ok/err; returns 0 if ok else negative errno; fills err text in *eout (optional)
static int resp_status(const char *j, const char **errfield) {
    int ok = 0;
    if (!j_bool(j_get(j, "ok"), &ok)) return -EIO;
    if (ok) return 0;
    const char *ep = j_get(j, "err");
    char eb[64] = {0};
    j_str(ep, eb, sizeof(eb));
    if (errfield) *errfield = ep;
    return err_str_to_errno(eb);
}

// ---------------- file stats ----------------
struct st {
    int isdir;
    u64 size;
    u64 mtime_ms;
    u64 fileid;
};
static int parse_st(const char *stobj, struct st *o) {
    int b = 0;
    if (!j_bool(j_get(stobj, "isDir"), &b)) return 0;
    o->isdir = b;
    u64 v = 0;
    if (j_u64(j_get(stobj, "size"), &v)) o->size = v;
    if (j_u64(j_get(stobj, "mtimeMs"), &v)) o->mtime_ms = v; else o->mtime_ms = 0;
    char fid[32] = {0};
    o->fileid = 0;
    if (j_str(j_get(stobj, "fileId"), fid, sizeof(fid))) {
        for (int i = 0; fid[i]; i++) {
            char c = fid[i];
            int d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            else break;
            o->fileid = (o->fileid << 4) | (u64)d;
        }
    }
    return 1;
}

// build "{\"op\":\"stat\",\"root\":..,\"path\":..}"
static void req_path(struct SB *s, const char *op, const char *rel, int allow) {
    sb_str(s, "{\"op\":\"");
    sb_str(s, op);
    sb_str(s, "\",\"root\":");
    sb_jstr(s, g_root, slen(g_root));
    sb_str(s, ",\"path\":");
    sb_jstr(s, rel, slen(rel));
    (void)allow;
}
static long do_stat(const char *rel, struct st *o) {
    struct SB s;
    sb_init(&s, (char *)g_tx, 2048);
    req_path(&s, "stat", rel, 1);
    sb_ch(&s, '}');
    if (s.ovf) return -EIO;
    long r = rpc_once(s.p, g_tmp, sizeof(g_tmp));
    if (r < 0) return r;
    int st = resp_status(g_tmp, 0);
    if (st < 0) return st;
    if (!parse_st(j_get(g_tmp, "st"), o)) return -EIO;
    return 0;
}

// ---------------- FUSE protocol ----------------
struct fuse_in_header { u32 len; u32 opcode; u64 unique; u64 nodeid; u32 uid; u32 gid; u32 pid; u32 padding; };
struct fuse_out_header { u32 len; i32 error; u64 unique; };
struct fuse_attr {
    u64 ino, size, blocks, atime, mtime, ctime;
    u32 atimensec, mtimensec, ctimensec, mode, nlink, uid, gid, rdev, blksize, padding;
};
struct fuse_attr_out { u64 attr_valid; u32 attr_valid_nsec; u32 dummy; struct fuse_attr attr; };
struct fuse_entry_out {
    u64 nodeid, generation, entry_valid, attr_valid;
    u32 entry_valid_nsec, attr_valid_nsec;
    struct fuse_attr attr;
};
struct fuse_open_out { u64 fh; u32 open_flags; u32 padding; };
struct fuse_init_in { u32 major, minor, max_readahead, flags, flags2, unused[11]; };
struct fuse_init_out {
    u32 major, minor, max_readahead, flags;
    u16 max_background, congestion_threshold;
    u32 max_write, time_gran;
    u16 max_pages, map_alignment;
    u32 flags2, unused[7];
};
struct fuse_read_in { u64 fh, offset; u32 size, read_flags; u64 lock_owner; u32 flags, padding; };
struct fuse_write_in { u64 fh, offset; u32 size, write_flags; u64 lock_owner; u32 flags, padding; };
struct fuse_write_out { u32 size; u32 padding; };
struct fuse_open_in { u32 flags; u32 open_flags; };
struct fuse_create_in { u32 flags; u32 mode; u32 umask; u32 open_flags; };
struct fuse_mknod_in { u32 mode; u32 rdev; u32 umask; u32 padding; };
struct fuse_mkdir_in { u32 mode; u32 umask; };
struct fuse_rename_in { u64 newdir; };
struct fuse_rename2_in { u64 newdir; u32 flags; u32 padding; };
struct fuse_release_in { u64 fh; u32 flags; u32 release_flags; u64 lock_owner; };
struct fuse_flush_in { u64 fh; u32 unused; u32 padding; u64 lock_owner; };
struct fuse_fsync_in { u64 fh; u32 fsync_flags; u32 padding; };
struct fuse_access_in { u32 mask; u32 padding; };
struct fuse_setattr_in {
    u32 valid;
    u32 padding;
    u64 fh;
    u64 size;
    u64 lock_owner;
    u64 atime, mtime, ctime;
    u32 atimensec, mtimensec, ctimensec;
    u32 mode, unused4, uid, gid, unused5;
};
struct fuse_dirent { u64 ino, off; u32 namelen, type; char name[]; };
struct fuse_statfs_out {
    u64 blocks, bfree, bavail, files, ffree;
    u32 bsize, namelen, frsize, padding, spare[6];
};

#define FUSE_LOOKUP 1
#define FUSE_FORGET 2
#define FUSE_GETATTR 3
#define FUSE_SETATTR 4
#define FUSE_READLINK 5
#define FUSE_SYMLINK 6
#define FUSE_MKNOD 8
#define FUSE_MKDIR 9
#define FUSE_UNLINK 10
#define FUSE_RMDIR 11
#define FUSE_RENAME 12
#define FUSE_LINK 13
#define FUSE_OPEN 14
#define FUSE_READ 15
#define FUSE_WRITE 16
#define FUSE_STATFS 17
#define FUSE_RELEASE 18
#define FUSE_FSYNC 20
#define FUSE_SETXATTR 21
#define FUSE_GETXATTR 22
#define FUSE_LISTXATTR 23
#define FUSE_FLUSH 25
#define FUSE_INIT 26
#define FUSE_OPENDIR 27
#define FUSE_READDIR 28
#define FUSE_RELEASEDIR 29
#define FUSE_FSYNCDIR 30
#define FUSE_ACCESS 34
#define FUSE_CREATE 35
#define FUSE_INTERRUPT 36
#define FUSE_DESTROY 38
#define FUSE_IOCTL 39
#define FUSE_BATCH_FORGET 42
#define FUSE_FALLOCATE 43
#define FUSE_READDIRPLUS 44
#define FUSE_RENAME2 45
#define FUSE_LSEEK 46
#define FUSE_COPY_FILE_RANGE 47

#define FATTR_SIZE (1u << 3)
#define RENAME_NOREPLACE 1
#define RENAME_EXCHANGE 2

#define ROOT_UID 10085
#define ROOT_GID 1023

// inode table: nodeid -> relative path (UTF-8, no leading slash, "" = root)
#define MAX_INODES 8192
#define REL_MAX 768
struct inode {
    u64 nodeid;
    char rel[REL_MAX];
};
static struct inode g_inodes[MAX_INODES];
static int g_inode_count = 0;
static u64 g_next_nodeid = 2;

static const char *inode_rel(u64 nodeid) {
    if (nodeid == 1) return "";
    for (int i = 0; i < g_inode_count; i++)
        if (g_inodes[i].nodeid == nodeid) return g_inodes[i].rel;
    return 0;
}
static u64 inode_add(const char *rel) {
    if (!rel[0]) return 1;
    for (int i = 0; i < g_inode_count; i++)
        if (scmp(g_inodes[i].rel, rel) == 0) return g_inodes[i].nodeid;
    if (g_inode_count >= MAX_INODES) return 0;
    long l = slen(rel);
    if (l >= REL_MAX) return 0;
    struct inode *in = &g_inodes[g_inode_count++];
    in->nodeid = g_next_nodeid++;
    memcpy(in->rel, rel, (usize)l + 1);
    return in->nodeid;
}
static void inode_drop_rel(const char *rel) {
    long l = slen(rel);
    for (int i = 0; i < g_inode_count; i++) {
        if (scmp(g_inodes[i].rel, rel) == 0 || (ssncmp(g_inodes[i].rel, rel, l) == 0 && g_inodes[i].rel[l] == '/')) {
            g_inodes[i].rel[0] = 0;  // tombstone
            g_inodes[i].nodeid = 0;
        }
    }
}
static void inode_drop_subtree(const char *rel, const char *newrel) {
    // after rename: replace prefix rel -> newrel for all cached inodes
    long l = slen(rel), nl = slen(newrel);
    for (int i = 0; i < g_inode_count; i++) {
        if (g_inodes[i].nodeid == 0) continue;
        if (scmp(g_inodes[i].rel, rel) == 0) {
            if (nl >= REL_MAX) continue;
            memcpy(g_inodes[i].rel, newrel, (usize)nl + 1);
        } else if (ssncmp(g_inodes[i].rel, rel, l) == 0 && g_inodes[i].rel[l] == '/') {
            long tail = slen(g_inodes[i].rel + l);
            if (nl + tail >= REL_MAX) continue;
            mmove(g_inodes[i].rel + nl, g_inodes[i].rel + l, (usize)tail + 1);
            memcpy(g_inodes[i].rel, newrel, (usize)nl);
        }
    }
}
static int join_rel(const char *parent, const char *name, char *out, long cap) {
    long pl = slen(parent), nl = slen(name);
    if (pl + nl + 2 > cap) return 0;
    if (pl) {
        memcpy(out, parent, (usize)pl);
        out[pl] = '/';
        memcpy(out + pl + 1, name, (usize)nl + 1);
    } else {
        memcpy(out, name, (usize)nl + 1);
    }
    return 1;
}

static u8 g_out[600 * 1024];

static void put_attr(struct fuse_attr *a, u64 nodeid, const struct st *s) {
    memset(a, 0, sizeof(*a));
    a->ino = s->fileid ? s->fileid : (nodeid ? nodeid : 2);
    a->size = s->isdir ? 0 : s->size;
    a->blocks = (a->size + 511) / 512;
    u64 sec = s->mtime_ms / 1000;
    u32 ns = (u32)((s->mtime_ms % 1000) * 1000000ULL);
    a->mtime = sec;
    a->mtimensec = ns;
    a->atime = sec;
    a->atimensec = ns;
    a->ctime = sec;
    a->ctimensec = ns;
    a->mode = s->isdir ? 0040770u : 0100660u;
    a->nlink = s->isdir ? 2 : 1;
    a->uid = ROOT_UID;
    a->gid = ROOT_GID;
    a->blksize = 4096;
}
static long reply_err(long fd, u64 unique, long err) {
    struct fuse_out_header *oh = (struct fuse_out_header *)g_out;
    oh->len = sizeof(*oh);
    oh->error = (i32)err;
    oh->unique = unique;
    return sys3(SYS_write, fd, (long)g_out, sizeof(*oh));
}
static long reply_body(long fd, u64 unique, const void *body, long blen) {
    struct fuse_out_header *oh = (struct fuse_out_header *)g_out;
    oh->len = (u32)(sizeof(*oh) + blen);
    oh->error = 0;
    oh->unique = unique;
    if (blen > 0 && body != (const void *)(g_out + sizeof(*oh))) memcpy(g_out + sizeof(*oh), body, (usize)blen);
    return sys3(SYS_write, fd, (long)g_out, (long)sizeof(*oh) + blen);
}

// ---------------- stream handles ----------------
struct fh {
    int used;
    u64 fh;
    long fd;      // socket
    u32 sid;
    u64 nodeid;
    char rel[REL_MAX];
    int writable;
    int append;
    int isdir;
};
#define MAX_FH 256
static struct fh g_fhs[MAX_FH];
static u64 g_next_fh = 1;

static struct fh *fh_get(u64 id) {
    for (int i = 0; i < MAX_FH; i++)
        if (g_fhs[i].used && g_fhs[i].fh == id) return &g_fhs[i];
    return 0;
}

static int fh_open_stream(struct fh *h, const char *rel, const char *mode, int trunc) {
    long fd = tcp_connect(g_host, g_port);
    if (fd < 0) return (int)fd;
    long r = rpc_hello(fd);
    if (r < 0) { sys3(SYS_close, fd, 0, 0); return (int)r; }
    struct SB s;
    sb_init(&s, (char *)g_tx, 4096);
    req_path(&s, "open", rel, 0);
    sb_str(&s, ",\"mode\":");
    sb_jstr(&s, mode, slen(mode));
    sb_str(&s, ",\"trunc\":");
    sb_str(&s, trunc ? "true" : "false");
    sb_ch(&s, '}');
    if (s.ovf) return -EIO;
    r = send_frame(fd, 0x01, s.p, s.n);
    if (r < 0) { sys3(SYS_close, fd, 0, 0); return (int)r; }
    long plen = 0;
    r = recv_frame(fd, g_rx, sizeof(g_rx) - 1, &plen);
    if (r < 0) { sys3(SYS_close, fd, 0, 0); return (int)r; }
    if (g_rx[0] != 0x01) { sys3(SYS_close, fd, 0, 0); return -EIO; }
    g_rx[plen] = 0;
    int st = resp_status((const char *)g_rx + 1, 0);
    if (st < 0) { sys3(SYS_close, fd, 0, 0); return st; }
    u64 sid = 0;
    if (!j_u64(j_get((const char *)g_rx + 1, "stream"), &sid)) { sys3(SYS_close, fd, 0, 0); return -EIO; }
    int idx = -1;
    for (int i = 0; i < MAX_FH; i++) if (!g_fhs[i].used) { idx = i; break; }
    if (idx < 0) { sys3(SYS_close, fd, 0, 0); return -EIO; }
    struct fh *o = &g_fhs[idx];
    memset(o, 0, sizeof(*o));
    o->used = 1;
    o->fh = g_next_fh++;
    o->fd = fd;
    o->sid = (u32)sid;
    o->writable = (mode[0] == 'w' || scmp(mode, "rw") == 0);
    long l = slen(rel);
    if (l >= REL_MAX) l = REL_MAX - 1;
    memcpy(o->rel, rel, (usize)l);
    o->rel[l] = 0;
    h->fh = o->fh;
    h->fd = fd;
    return 0;
}

static int ctrl_expect_ok(long fd, const char *req, u64 *n_out) {
    if (send_frame(fd, 0x01, req, slen(req)) < 0) return -EIO;
    long plen = 0;
    if (recv_frame(fd, g_rx, sizeof(g_rx) - 1, &plen) < 0) return -EIO;
    if (g_rx[0] != 0x01) return -EIO;
    g_rx[plen] = 0;
    int st = resp_status((const char *)g_rx + 1, 0);
    if (st < 0) return st;
    if (n_out) j_u64(j_get((const char *)g_rx + 1, "n"), n_out);
    return 0;
}
static int stream_read_at(struct fh *h, u64 off, u32 len, u8 *dst, u32 *got) {
    *got = 0;
    char req[96];
    struct SB s;
    sb_init(&s, req, sizeof(req));
    sb_str(&s, "{\"op\":\"read\",\"off\":\"");
    sb_u64(&s, off);
    sb_str(&s, "\",\"len\":\"");
    sb_u64(&s, len);
    sb_str(&s, "\"}");
    if (send_frame(h->fd, 0x01, req, s.n) < 0) return -EIO;
    long plen = 0;
    if (recv_frame(h->fd, g_rx, sizeof(g_rx), &plen) < 0) return -EIO;
    if (g_rx[0] == 0x01) {
        g_rx[plen] = 0;
        return resp_status((const char *)g_rx + 1, 0);
    }
    if (g_rx[0] != 0x02) return -EIO;
    if (plen < 17) return -EIO;
    u32 sid, n32;
    u64 roff;
    memcpy(&sid, g_rx + 1, 4);
    memcpy(&roff, g_rx + 5, 8);
    memcpy(&n32, g_rx + 13, 4);
    if (sid != h->sid || plen < 17 + (long)n32) return -EIO;
    if (n32 > len) n32 = len;
    memcpy(dst, g_rx + 17, n32);
    *got = n32;
    return 0;
}
static int stream_write_at(struct fh *h, u64 off, const u8 *src, u32 len, u32 *written) {
    *written = 0;
    u32 done = 0;
    while (done < len) {
        u32 chunk = len - done;
        if (chunk > 240 * 1024) chunk = 240 * 1024;
        // build body payload: sid(4) off(8) n(4) data
        u8 *p = g_tx;
        memcpy(p, &h->sid, 4);
        u64 o = off + done;
        memcpy(p + 4, &o, 8);
        memcpy(p + 12, &chunk, 4);
        memcpy(p + 16, src + done, chunk);
        if (send_frame(h->fd, 0x02, p, 16 + chunk) < 0) return -EIO;
        long plen = 0;
        if (recv_frame(h->fd, g_rx, sizeof(g_rx) - 1, &plen) < 0) return -EIO;
        if (g_rx[0] != 0x01) return -EIO;
        g_rx[plen] = 0;
        u64 n = 0;
        int st = resp_status((const char *)g_rx + 1, 0);
        if (st < 0) { *written = done; return st; }
        if (!j_u64(j_get((const char *)g_rx + 1, "n"), &n)) return -EIO;
        if (n != chunk) { done += (u32)n; *written = done; return -EIO; }
        done += chunk;
    }
    *written = done;
    return 0;
}
static int stream_simple(struct fh *h, const char *op, u64 size) {
    char req[128];
    struct SB s;
    sb_init(&s, req, sizeof(req));
    sb_str(&s, "{\"op\":\"");
    sb_str(&s, op);
    if (size != (u64)-1) {
        sb_str(&s, "\",\"size\":\"");
        sb_u64(&s, size);
        sb_str(&s, "\"}");
    } else {
        sb_str(&s, "\"}");
    }
    return ctrl_expect_ok(h->fd, req, 0);
}
static void fh_close(struct fh *h) {
    if (!h->used) return;
    stream_simple(h, "close", (u64)-1);
    sys3(SYS_close, h->fd, 0, 0);
    h->used = 0;
}

// ---------------- dir listing helper ----------------
struct dirent_s {
    char name[256];
    int isdir;
    u64 size;
    u64 mtime;
    u64 fid;
};

// returns count (>=0), negative errno; fills up to max entries
static int do_list(const char *rel, struct dirent_s *out, int max) {
    struct SB s;
    sb_init(&s, (char *)g_tx, 2048);
    req_path(&s, "list", rel, 1);
    sb_ch(&s, '}');
    if (s.ovf) return -EIO;
    long r = rpc_once(s.p, g_tmp, sizeof(g_tmp));
    if (r < 0) return (int)r;
    int st = resp_status(g_tmp, 0);
    if (st < 0) return st;
    const char *arr = j_get(g_tmp, "entries");
    if (!arr) return 0;
    arr = j_ws(arr);
    if (*arr != '[') return 0;
    arr++;
    int n = 0;
    for (;;) {
        arr = j_ws(arr);
        if (*arr == ']' || !*arr) break;
        if (*arr != '{') break;
        const char *eend = j_skipv(arr);
        if (n >= max) break;
        struct dirent_s *d = &out[n];
        memset(d, 0, sizeof(*d));
        j_str(j_get(arr, "name"), d->name, sizeof(d->name));
        int b = 0;
        if (j_bool(j_get(arr, "isDir"), &b)) d->isdir = b;
        u64 v = 0;
        if (j_u64(j_get(arr, "size"), &v)) d->size = v;
        if (j_u64(j_get(arr, "mtimeMs"), &v)) d->mtime = v;
        char fid[32] = {0};
        if (j_str(j_get(arr, "fileId"), fid, sizeof(fid))) {
            for (int i = 0; fid[i]; i++) {
                char c = fid[i];
                int dd;
                if (c >= '0' && c <= '9') dd = c - '0';
                else if (c >= 'a' && c <= 'f') dd = c - 'a' + 10;
                else if (c >= 'A' && c <= 'F') dd = c - 'A' + 10;
                else break;
                d->fid = (d->fid << 4) | (u64)dd;
            }
        }
        n++;
        arr = j_ws(eend);
        if (*arr == ',') { arr++; continue; }
        break;
    }
    return n;
}

static int do_create(const char *rel, int isdir, struct st *o) {
    struct SB s;
    sb_init(&s, (char *)g_tx, 2048);
    req_path(&s, "create", rel, 0);
    sb_str(&s, ",\"kind\":");
    sb_str(&s, isdir ? "\"dir\"" : "\"file\"");
    sb_ch(&s, '}');
    if (s.ovf) return -EIO;
    long r = rpc_once(s.p, g_tmp, sizeof(g_tmp));
    if (r < 0) return (int)r;
    int st = resp_status(g_tmp, 0);
    if (st < 0) return st;
    if (!parse_st(j_get(g_tmp, "st"), o)) return -EIO;
    return 0;
}
static int do_simple(const char *op, const char *rel) {
    struct SB s;
    sb_init(&s, (char *)g_tx, 2048);
    req_path(&s, op, rel, 0);
    sb_ch(&s, '}');
    if (s.ovf) return -EIO;
    long r = rpc_once(s.p, g_tmp, sizeof(g_tmp));
    if (r < 0) return (int)r;
    return resp_status(g_tmp, 0);
}
static int do_rename(const char *from, const char *to, int replace) {
    struct SB s;
    sb_init(&s, (char *)g_tx, 2048);
    sb_str(&s, "{\"op\":\"rename\",\"root\":");
    sb_jstr(&s, g_root, slen(g_root));
    sb_str(&s, ",\"from\":");
    sb_jstr(&s, from, slen(from));
    sb_str(&s, ",\"to\":");
    sb_jstr(&s, to, slen(to));
    sb_str(&s, ",\"replace\":");
    sb_str(&s, replace ? "true" : "false");
    sb_ch(&s, '}');
    if (s.ovf) return -EIO;
    long r = rpc_once(s.p, g_tmp, sizeof(g_tmp));
    if (r < 0) return (int)r;
    return resp_status(g_tmp, 0);
}
static int do_truncate(const char *rel, u64 size) {
    struct SB s;
    sb_init(&s, (char *)g_tx, 2048);
    req_path(&s, "truncate", rel, 0);
    sb_str(&s, ",\"size\":\"");
    sb_u64(&s, size);
    sb_str(&s, "\"}");
    if (s.ovf) return -EIO;
    long r = rpc_once(s.p, g_tmp, sizeof(g_tmp));
    if (r < 0) return (int)r;
    return resp_status(g_tmp, 0);
}

// ---------------- name helpers ----------------
static long trim_nul(const char *n, long l) { while (l > 0 && n[l - 1] == 0) l--; return l; }
static int name_ok(const char *n, long l) {
    if (l <= 0 || l >= 255) return 0;
    if ((l == 1 && n[0] == '.') || (l == 2 && n[0] == '.' && n[1] == '.')) return 0;
    for (long i = 0; i < l; i++)
        if (n[i] == '/' || n[i] == 0) return 0;
    return 1;
}

// ---------------- request dispatch ----------------
static long handle_req(long ff, const struct fuse_in_header *in) {
    const u8 *arg = (const u8 *)in + sizeof(*in);
    long alen = (long)in->len - (long)sizeof(*in);
    u64 uniq = in->unique;
    switch (in->opcode) {
    case FUSE_INIT: {
        struct fuse_init_out oo;
        memset(&oo, 0, sizeof(oo));
        oo.major = 7;
        oo.minor = 31;
        oo.max_readahead = 131072;
        oo.flags = 0;
        oo.max_background = 8;
        oo.congestion_threshold = 6;
        oo.max_write = 262144;
        oo.time_gran = 1;
        return reply_body(ff, uniq, &oo, sizeof(oo));
    }
    case FUSE_FORGET:
    case FUSE_BATCH_FORGET:
    case FUSE_INTERRUPT:
        return 0;
    case FUSE_DESTROY:
        return reply_body(ff, uniq, 0, 0);
    case FUSE_GETATTR: {
        const char *rel = inode_rel(in->nodeid);
        if (!rel) return reply_err(ff, uniq, -ENOENT);
        struct st st;
        int r = do_stat(rel, &st);
        if (r < 0) return reply_err(ff, uniq, r);
        struct fuse_attr_out ao;
        memset(&ao, 0, sizeof(ao));
        put_attr(&ao.attr, in->nodeid, &st);
        return reply_body(ff, uniq, &ao, sizeof(ao));
    }
    case FUSE_LOOKUP: {
        const char *prel = inode_rel(in->nodeid);
        if (!prel) return reply_err(ff, uniq, -ENOENT);
        long nl0 = trim_nul((const char *)arg, alen);
        if (nl0 <= 0 || !name_ok((const char *)arg, nl0)) return reply_err(ff, uniq, -ENOENT);
        char name[256];
        memcpy(name, arg, (usize)nl0);
        name[nl0] = 0;
        char rel[REL_MAX];
        if (!join_rel(prel, name, rel, REL_MAX)) return reply_err(ff, uniq, -ENAMETOOLONG);
        struct st st;
        int r = do_stat(rel, &st);
        if (r < 0) return reply_err(ff, uniq, r);
        u64 nid = inode_add(rel);
        if (!nid) return reply_err(ff, uniq, -EIO);
        struct fuse_entry_out eo;
        memset(&eo, 0, sizeof(eo));
        eo.nodeid = nid;
        eo.generation = 1;
        put_attr(&eo.attr, nid, &st);
        return reply_body(ff, uniq, &eo, sizeof(eo));
    }
    case FUSE_SETATTR: {
        const char *rel = inode_rel(in->nodeid);
        if (!rel) return reply_err(ff, uniq, -ENOENT);
        if (alen < (long)sizeof(struct fuse_setattr_in)) return reply_err(ff, uniq, -EINVAL);
        const struct fuse_setattr_in *sa = (const struct fuse_setattr_in *)arg;
        if (sa->valid & FATTR_SIZE) {
            int r = do_truncate(rel, sa->size);
            if (r < 0) return reply_err(ff, uniq, r);
        }
        struct st st;
        int r = do_stat(rel, &st);
        if (r < 0) return reply_err(ff, uniq, r);
        struct fuse_attr_out ao;
        memset(&ao, 0, sizeof(ao));
        put_attr(&ao.attr, in->nodeid, &st);
        return reply_body(ff, uniq, &ao, sizeof(ao));
    }
    case FUSE_OPENDIR: {
        const char *rel = inode_rel(in->nodeid);
        if (!rel) return reply_err(ff, uniq, -ENOENT);
        struct st st;
        int r = do_stat(rel, &st);
        if (r < 0) return reply_err(ff, uniq, r);
        if (!st.isdir) return reply_err(ff, uniq, -ENOTDIR);
        struct fuse_open_out oo;
        memset(&oo, 0, sizeof(oo));
        oo.fh = in->nodeid;
        return reply_body(ff, uniq, &oo, sizeof(oo));
    }
    case FUSE_RELEASEDIR:
    case FUSE_FSYNCDIR:
        return reply_body(ff, uniq, 0, 0);
    case FUSE_READDIR:
    case FUSE_READDIRPLUS: {
        const char *rel = inode_rel(in->nodeid);
        if (!rel) return reply_err(ff, uniq, -ENOENT);
        if (alen < (long)sizeof(struct fuse_read_in)) return reply_err(ff, uniq, -EINVAL);
        const struct fuse_read_in *ri = (const struct fuse_read_in *)arg;
        static struct dirent_s ents[4096];
        int n = do_list(rel, ents, 4096);
        if (n < 0) return reply_err(ff, uniq, n);
        long cap = (long)ri->size;
        u8 *p = g_out + sizeof(struct fuse_out_header);
        long used = 0;
        // entry index: 0=".", 1="..", 2..n+1=entries
        long parent = 1;
        for (long idx = ri->offset; idx < n + 2; idx++) {
            const char *nm;
            u64 ino;
            u32 type;
            if (idx == 0) { nm = "."; ino = in->nodeid; type = 4; }
            else if (idx == 1) { nm = ".."; ino = (u64)parent; type = 4; }
            else {
                struct dirent_s *d = &ents[idx - 2];
                nm = d->name;
                ino = d->fid ? d->fid : (u64)(idx + 1);
                type = d->isdir ? 4 : 8;
            }
            u32 nl = (u32)slen(nm);
            long rec = (long)(sizeof(struct fuse_dirent) + nl);
            long pad = (rec + 7) & ~7L;
            if (used + pad > cap) break;
            struct fuse_dirent *de = (struct fuse_dirent *)(p + used);
            memset(de, 0, (usize)pad);
            de->ino = ino;
            de->off = (u64)(idx + 1);
            de->namelen = nl;
            de->type = type;
            memcpy(de->name, nm, nl);
            used += pad;
        }
        return reply_body(ff, uniq, p, used);
    }
    case FUSE_OPEN: {
        const char *rel = inode_rel(in->nodeid);
        if (!rel) return reply_err(ff, uniq, -ENOENT);
        if (alen < (long)sizeof(struct fuse_open_in)) return reply_err(ff, uniq, -EINVAL);
        const struct fuse_open_in *oi = (const struct fuse_open_in *)arg;
        int acc = (int)(oi->flags & 3);
        int trunc = (oi->flags & 01000) != 0;
        int append = (oi->flags & 02000) != 0;
        const char *mode = (acc == 0 && !trunc) ? "r" : "rw";
        struct fh tmp;
        memset(&tmp, 0, sizeof(tmp));
        int r = fh_open_stream(&tmp, rel, mode, trunc);
        if (r < 0) return reply_err(ff, uniq, r);
        struct fh *h = fh_get(tmp.fh);
        h->nodeid = in->nodeid;
        h->append = append;
        struct fuse_open_out oo;
        memset(&oo, 0, sizeof(oo));
        oo.fh = h->fh;
        return reply_body(ff, uniq, &oo, sizeof(oo));
    }
    case FUSE_CREATE: {
        const char *prel = inode_rel(in->nodeid);
        if (!prel) return reply_err(ff, uniq, -ENOENT);
        if (alen < (long)sizeof(struct fuse_create_in)) return reply_err(ff, uniq, -EINVAL);
        const struct fuse_create_in *ci = (const struct fuse_create_in *)arg;
        const char *name = (const char *)(arg + sizeof(*ci));
        long nlen = trim_nul(name, alen - (long)sizeof(*ci));
        if (nlen <= 0 || !name_ok(name, nlen)) return reply_err(ff, uniq, -EINVAL);
        char nm[256];
        memcpy(nm, name, (usize)nlen);
        nm[nlen] = 0;
        char rel[REL_MAX];
        if (!join_rel(prel, nm, rel, REL_MAX)) return reply_err(ff, uniq, -ENAMETOOLONG);
        struct st st;
        int r = do_create(rel, 0, &st);
        if (r < 0) return reply_err(ff, uniq, r);
        int trunc = (ci->flags & 01000) != 0;
        struct fh tmp;
        memset(&tmp, 0, sizeof(tmp));
        r = fh_open_stream(&tmp, rel, "rw", trunc);
        if (r < 0) {
            do_simple("unlink", rel);
            return reply_err(ff, uniq, r);
        }
        struct fh *h = fh_get(tmp.fh);
        u64 nid = inode_add(rel);
        if (!nid) nid = 1;
        h->nodeid = nid;
        u8 resp[sizeof(struct fuse_entry_out) + sizeof(struct fuse_open_out)];
        memset(resp, 0, sizeof(resp));
        struct fuse_entry_out *eo = (struct fuse_entry_out *)resp;
        eo->nodeid = nid;
        eo->generation = 1;
        put_attr(&eo->attr, nid, &st);
        struct fuse_open_out *oo = (struct fuse_open_out *)(resp + sizeof(*eo));
        oo->fh = h->fh;
        return reply_body(ff, uniq, resp, sizeof(resp));
    }
    case FUSE_MKNOD: {
        const char *prel = inode_rel(in->nodeid);
        if (!prel) return reply_err(ff, uniq, -ENOENT);
        if (alen < (long)sizeof(struct fuse_mknod_in)) return reply_err(ff, uniq, -EINVAL);
        const struct fuse_mknod_in *mi = (const struct fuse_mknod_in *)arg;
        u32 fmt = mi->mode & 0170000u;
        if (fmt != 0 && fmt != 0100000u) return reply_err(ff, uniq, -EOPNOTSUPP);
        const char *name = (const char *)(arg + sizeof(*mi));
        long nlen = trim_nul(name, alen - (long)sizeof(*mi));
        if (nlen <= 0 || !name_ok(name, nlen)) return reply_err(ff, uniq, -EINVAL);
        char nm[256];
        memcpy(nm, name, (usize)nlen);
        nm[nlen] = 0;
        char rel[REL_MAX];
        if (!join_rel(prel, nm, rel, REL_MAX)) return reply_err(ff, uniq, -ENAMETOOLONG);
        struct st st;
        int r = do_create(rel, 0, &st);
        if (r < 0) return reply_err(ff, uniq, r);
        u64 nid = inode_add(rel);
        if (!nid) return reply_err(ff, uniq, -EIO);
        struct fuse_entry_out eo;
        memset(&eo, 0, sizeof(eo));
        eo.nodeid = nid;
        eo.generation = 1;
        put_attr(&eo.attr, nid, &st);
        return reply_body(ff, uniq, &eo, sizeof(eo));
    }
    case FUSE_MKDIR: {
        const char *prel = inode_rel(in->nodeid);
        if (!prel) return reply_err(ff, uniq, -ENOENT);
        if (alen < (long)sizeof(struct fuse_mkdir_in)) return reply_err(ff, uniq, -EINVAL);
        const char *name = (const char *)(arg + sizeof(struct fuse_mkdir_in));
        long nlen = trim_nul(name, alen - (long)sizeof(struct fuse_mkdir_in));
        if (nlen <= 0 || !name_ok(name, nlen)) return reply_err(ff, uniq, -EINVAL);
        char nm[256];
        memcpy(nm, name, (usize)nlen);
        nm[nlen] = 0;
        char rel[REL_MAX];
        if (!join_rel(prel, nm, rel, REL_MAX)) return reply_err(ff, uniq, -ENAMETOOLONG);
        struct st st;
        int r = do_create(rel, 1, &st);
        if (r < 0) return reply_err(ff, uniq, r);
        u64 nid = inode_add(rel);
        if (!nid) return reply_err(ff, uniq, -EIO);
        struct fuse_entry_out eo;
        memset(&eo, 0, sizeof(eo));
        eo.nodeid = nid;
        eo.generation = 1;
        put_attr(&eo.attr, nid, &st);
        return reply_body(ff, uniq, &eo, sizeof(eo));
    }
    case FUSE_UNLINK:
    case FUSE_RMDIR: {
        const char *prel = inode_rel(in->nodeid);
        if (!prel) return reply_err(ff, uniq, -ENOENT);
        long nl1 = trim_nul((const char *)arg, alen);
        if (nl1 <= 0 || !name_ok((const char *)arg, nl1)) return reply_err(ff, uniq, -EINVAL);
        char nm[256];
        memcpy(nm, arg, (usize)nl1);
        nm[nl1] = 0;
        char rel[REL_MAX];
        if (!join_rel(prel, nm, rel, REL_MAX)) return reply_err(ff, uniq, -ENAMETOOLONG);
        int r = do_simple(in->opcode == FUSE_UNLINK ? "unlink" : "rmdir", rel);
        if (r < 0) return reply_err(ff, uniq, r);
        inode_drop_rel(rel);
        return reply_body(ff, uniq, 0, 0);
    }
    case FUSE_RENAME:
    case FUSE_RENAME2: {
        const char *prel = inode_rel(in->nodeid);
        if (!prel) return reply_err(ff, uniq, -ENOENT);
        u64 newdir = 0;
        u32 flags = 0;
        const char *names = 0;
        long nrem = 0;
        if (in->opcode == FUSE_RENAME) {
            if (alen < (long)sizeof(struct fuse_rename_in)) return reply_err(ff, uniq, -EINVAL);
            const struct fuse_rename_in *ri = (const struct fuse_rename_in *)arg;
            newdir = ri->newdir;
            names = (const char *)(arg + sizeof(*ri));
            nrem = alen - (long)sizeof(*ri);
        } else {
            if (alen < (long)sizeof(struct fuse_rename2_in)) return reply_err(ff, uniq, -EINVAL);
            const struct fuse_rename2_in *ri = (const struct fuse_rename2_in *)arg;
            newdir = ri->newdir;
            flags = ri->flags;
            names = (const char *)(arg + sizeof(*ri));
            nrem = alen - (long)sizeof(*ri);
        }
        if (flags & RENAME_EXCHANGE) return reply_err(ff, uniq, -EINVAL);
        if (flags & ~(u32)RENAME_NOREPLACE) return reply_err(ff, uniq, -EINVAL);
        const char *nprel = inode_rel(newdir);
        if (!nprel) return reply_err(ff, uniq, -ENOENT);
        const char *n1 = names;
        long l1 = 0;
        while (l1 < nrem && n1[l1]) l1++;
        if (l1 >= nrem) return reply_err(ff, uniq, -EINVAL);
        const char *n2 = n1 + l1 + 1;
        long l2 = nrem - l1 - 1;
        while (l2 > 0 && n2[l2 - 1] == 0) l2--;
        if (!name_ok(n1, l1) || !name_ok(n2, l2)) return reply_err(ff, uniq, -EINVAL);
        char a[256], b[256];
        memcpy(a, n1, (usize)l1);
        a[l1] = 0;
        memcpy(b, n2, (usize)l2);
        b[l2] = 0;
        char from[REL_MAX], to[REL_MAX];
        if (!join_rel(prel, a, from, REL_MAX) || !join_rel(nprel, b, to, REL_MAX))
            return reply_err(ff, uniq, -ENAMETOOLONG);
        int replace = !(flags & RENAME_NOREPLACE);
        int r = do_rename(from, to, replace);
        if (r < 0) return reply_err(ff, uniq, r);
        inode_drop_subtree(from, to);
        return reply_body(ff, uniq, 0, 0);
    }
    case FUSE_READ: {
        if (alen < (long)sizeof(struct fuse_read_in)) return reply_err(ff, uniq, -EINVAL);
        const struct fuse_read_in *ri = (const struct fuse_read_in *)arg;
        struct fh *h = fh_get(ri->fh);
        if (!h) return reply_err(ff, uniq, -EBADF);
        u32 want = ri->size;
        if (want > 240 * 1024) want = 240 * 1024;
        u32 got = 0;
        int r = stream_read_at(h, ri->offset, want, g_out + sizeof(struct fuse_out_header), &got);
        if (r < 0) return reply_err(ff, uniq, r);
        return reply_body(ff, uniq, g_out + sizeof(struct fuse_out_header), (long)got);
    }
    case FUSE_WRITE: {
        if (alen < (long)sizeof(struct fuse_write_in)) return reply_err(ff, uniq, -EINVAL);
        const struct fuse_write_in *wi = (const struct fuse_write_in *)arg;
        struct fh *h = fh_get(wi->fh);
        if (!h) return reply_err(ff, uniq, -EBADF);
        if (!h->writable) return reply_err(ff, uniq, -EBADF);
        if ((long)wi->size + (long)sizeof(*wi) > alen) return reply_err(ff, uniq, -EINVAL);
        const u8 *data = arg + sizeof(*wi);
        u64 off = wi->offset;
        if (h->append) {
            struct st st;
            int sr = do_stat(h->rel, &st);
            if (sr < 0) return reply_err(ff, uniq, sr);
            off = st.size;
        }
        u32 done = 0;
        int r = stream_write_at(h, off, data, wi->size, &done);
        if (r < 0) return reply_err(ff, uniq, r);
        struct fuse_write_out wo;
        wo.size = done;
        wo.padding = 0;
        return reply_body(ff, uniq, &wo, sizeof(wo));
    }
    case FUSE_FLUSH: {
        return reply_body(ff, uniq, 0, 0);
    }
    case FUSE_FSYNC: {
        if (alen >= (long)sizeof(struct fuse_fsync_in)) {
            const struct fuse_fsync_in *fi = (const struct fuse_fsync_in *)arg;
            struct fh *h = fh_get(fi->fh);
            if (h && h->writable) stream_simple(h, "fsync", (u64)-1);
        }
        return reply_body(ff, uniq, 0, 0);
    }
    case FUSE_RELEASE: {
        if (alen >= (long)sizeof(struct fuse_release_in)) {
            const struct fuse_release_in *ri = (const struct fuse_release_in *)arg;
            struct fh *h = fh_get(ri->fh);
            if (h) fh_close(h);
        }
        return reply_body(ff, uniq, 0, 0);
    }
    case FUSE_STATFS: {
        struct SB s;
        sb_init(&s, (char *)g_tx, 512);
        sb_str(&s, "{\"op\":\"statfs\",\"root\":");
        sb_jstr(&s, g_root, slen(g_root));
        sb_str(&s, "}");
        long r = rpc_once(s.p, g_tmp, sizeof(g_tmp));
        if (r < 0) return reply_err(ff, uniq, (int)r);
        int es = resp_status(g_tmp, 0);
        if (es < 0) return reply_err(ff, uniq, es);
        u64 total = 0, avail = 0;
        j_u64(j_get(g_tmp, "totalBytes"), &total);
        j_u64(j_get(g_tmp, "availBytes"), &avail);
        struct fuse_statfs_out so;
        memset(&so, 0, sizeof(so));
        u64 bs = 4096;
        so.blocks = total / bs;
        so.bfree = avail / bs;
        so.bavail = avail / bs;
        so.files = 1 << 20;
        so.ffree = 1 << 19;
        so.bsize = (u32)bs;
        so.frsize = (u32)bs;
        so.namelen = 255;
        return reply_body(ff, uniq, &so, sizeof(so));
    }
    case FUSE_ACCESS:
        return reply_body(ff, uniq, 0, 0);
    case FUSE_GETXATTR:
    case FUSE_LISTXATTR:
        return reply_err(ff, uniq, -ENODATA);
    case FUSE_SETXATTR:
    case FUSE_FALLOCATE:
    case FUSE_COPY_FILE_RANGE:
    case FUSE_LSEEK:
    case FUSE_READLINK:
    case FUSE_SYMLINK:
    case FUSE_LINK:
    case FUSE_IOCTL:
    default:
        return reply_err(ff, uniq, -ENOSYS);
    }
}

// ---------------- mount / unmount ----------------
static long enter_ns(long pid) {
    char path[64];
    struct SB s;
    sb_init(&s, path, sizeof(path));
    sb_str(&s, "/proc/");
    sb_u64(&s, (u64)pid);
    sb_str(&s, "/ns/mnt");
    if (s.ovf) return -EINVAL;
    long fd = sys4(SYS_openat, AT_FDCWD, (long)path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return fd;
    long r = sys3(SYS_setns, fd, CLONE_NEWNS, 0);
    sys3(SYS_close, fd, 0, 0);
    return r;
}

static int g_ns_pid = 1;
static u8 g_fuse_in[600 * 1024];  // FUSE request buffer (network recv uses g_rx)

static int do_mount(const char *mountpt) {
    long r = enter_ns(g_ns_pid);
    if (r < 0) { lognum("p0fsd: setns err=", r); return (int)r; }
    long ff = sys4(SYS_openat, AT_FDCWD, (long)"/dev/fuse", O_RDWR | O_CLOEXEC, 0);
    if (ff < 0) { lognum("p0fsd: open /dev/fuse err=", ff); return (int)ff; }
    char opts[256];
    struct SB s;
    sb_init(&s, opts, sizeof(opts));
    sb_str(&s, "fd=");
    sb_u64(&s, (u64)ff);
    sb_str(&s, ",rootmode=40770,user_id=10085,group_id=1023,allow_other,max_read=262144");
    if (s.ovf) return -EINVAL;
    r = sys6(SYS_mount, (long)"p0fsd", (long)mountpt, (long)"fuse", MS_NOSUID | MS_NODEV | MS_NOEXEC, (long)opts, 0);
    if (r < 0) { lognum("p0fsd: mount err=", r); return (int)r; }
    logstr("p0fsd: MOUNTED (v2) ");
    logstr(mountpt);
    logstr("\n");
    // service loop
    for (;;) {
        long n = sys3(SYS_read, ff, (long)g_fuse_in, sizeof(g_fuse_in));
        if (n <= 0) {
            if (n == -4) continue;
            lognum("p0fsd: fuse read err=", n);
            return (int)n;
        }
        long consumed = 0;
        while (consumed + (long)sizeof(struct fuse_in_header) <= n) {
            const struct fuse_in_header *ih = (const struct fuse_in_header *)(g_fuse_in + consumed);
            if (ih->len < sizeof(struct fuse_in_header) || consumed + (long)ih->len > n) break;
            handle_req(ff, ih);
            consumed += (long)ih->len;
        }
    }
}

static void do_unmount(const char *mountpt) {
    long r = enter_ns(g_ns_pid);
    if (r < 0) { lognum("p0fsd: setns err=", r); sys3(SYS_exit, 1, 0, 0); }
    r = sys3(SYS_umount2, (long)mountpt, MNT_DETACH, 0);
    if (r < 0) lognum("p0fsd: umount2 err=", r);
    else logstr("p0fsd: unmounted\n");
    sys3(SYS_exit, r < 0 ? 1 : 0, 0, 0);
}

void start_c(long *sp) {
    long argc = sp[0];
    char **argv = (char **)(sp + 1);
    (void)argc;
    const char *mountpt = 0;
    const char *unmountpt = 0;
    for (int i = 1; i + 1 < argc + 1 && argv[i]; i++) {
        if (scmp(argv[i], "--host") == 0 && argv[i + 1]) { g_host = argv[++i]; }
        else if (scmp(argv[i], "--port") == 0 && argv[i + 1]) { g_port = 0; for (const char *p = argv[++i]; *p >= '0' && *p <= '9'; p++) g_port = g_port * 10 + (*p - '0'); }
        else if (scmp(argv[i], "--token") == 0 && argv[i + 1]) { g_token = argv[++i]; }
        else if (scmp(argv[i], "--root") == 0 && argv[i + 1]) { g_root = argv[++i]; }
        else if (scmp(argv[i], "--mount") == 0 && argv[i + 1]) { mountpt = argv[++i]; }
        else if (scmp(argv[i], "--unmount") == 0 && argv[i + 1]) { unmountpt = argv[++i]; }
        else if (scmp(argv[i], "--ns") == 0 && argv[i + 1]) { g_ns_pid = 0; for (const char *p = argv[++i]; *p >= '0' && *p <= '9'; p++) g_ns_pid = g_ns_pid * 10 + (*p - '0'); }
    }
    if (unmountpt) do_unmount(unmountpt);
    if (!mountpt) { logstr("p0fsd: usage: --mount <dir> | --unmount <dir>\n"); sys3(SYS_exit, 2, 0, 0); }
    // verify connectivity before mounting (auth + root)
    struct SB s;
    sb_init(&s, (char *)g_tx, 512);
    sb_str(&s, "{\"op\":\"roots\"}");
    long r = rpc_once(s.p, g_tmp, sizeof(g_tmp));
    if (r < 0) { lognum("p0fsd: host unreachable err=", r); sys3(SYS_exit, 3, 0, 0); }
    int st = resp_status(g_tmp, 0);
    if (st < 0) { lognum("p0fsd: hello/roots fail err=", st); sys3(SYS_exit, 4, 0, 0); }
    // prime inode table with root
    g_inode_count = 0;
    g_next_nodeid = 2;
    inode_add("");
    long m = do_mount(mountpt);
    sys3(SYS_exit, m < 0 ? 1 : 0, 0, 0);
}