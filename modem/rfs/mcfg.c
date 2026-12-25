// SPDX-License-Identifier: Apache-2.0
// Read-only spartan modem configuration plus a bounded volatile store for
// the SDX55 remote filesystem. No access to persist or the Sahara inputs.
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/qrtr.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define MCFG_ROOT "/vendor/firmware_mnt/image/modem_pr"
enum { MODEM_NODE = 3, RFS_SERVICE = 4096, RFS_ID = 3, MAX_FILE = 1024*1024,
       MAX_BLOCK = 8192, MAX_WINDOW = 16, REQUEST_CAP = 2048, PROBE_CAP = 4096,
       RAM_CAP = 256*1024, RAM_SLOTS = 16, KEY_CAP = 256 };

// Only fixed class names and numeric errors go into the log.
static const char *category;

static int profile(int root, char *name)
{
    static const char *const bases[] = {
        "/readonly/firmware/image/", "/readonly/vendor/firmware_mnt/image/",
        "/readonly/vendor/firmware/", "/readonly/firmware/",
    };
    const char prefix[] = "modem_pr/";
    // Normalize only redundant slashes. Never resolve a ".." component.
    char *dst = name;
    for (const char *src = name; *src; ++src) {
        if (*src == '/' && dst > name && dst[-1] == '/') continue;
        *dst++ = *src;
    }
    *dst = 0;
    char *path = NULL;
    for (size_t i = 0; i < sizeof(bases)/sizeof(*bases); ++i) {
        if (!strncmp(name, bases[i], strlen(bases[i]))) {
            path = name + strlen(bases[i]);
            break;
        }
    }
    if (!path) return -1;
    category = "firmware";
    if (strncmp(path, prefix, sizeof(prefix)-1)) return -1;
    category = "modem-pr";
    path += sizeof(prefix)-1;
    // Only the four module names in the spartan modem inventory. Do not
    // expose the rest of the mount, writable state, or the Sahara inputs.
    const char hw[] = "mcfg/configs/mcfg_hw/", sw[] = "mcfg/configs/mcfg_sw/";
    if (strncmp(path, hw, sizeof(hw)-1) && strncmp(path, sw, sizeof(sw)-1) &&
        strcmp(path, "so/811_0_0.mbn") && strcmp(path, "so/812_0_0.mbn") &&
        strcmp(path, "so/823_0_0.mbn") && strcmp(path, "so/824_0_0.mbn")) return -1;

    if (!strncmp(path, "so/", 3)) category = "module";
    else category = !strncmp(path, hw, sizeof(hw)-1) ? "mcfg-hw" : "mcfg-sw";
    int fd = dup(root);
    while (fd >= 0) {
        char *component = strsep(&path, "/");
        if (!*component || *component == '.' || strchr(component, '\\')) {
            close(fd);
            return -1;
        }
        int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
        int next = openat(fd, component, flags | (path ? O_DIRECTORY : 0));
        int saved = errno;
        close(fd);
        if (next < 0) { errno = saved; return -1; }
        fd = next;
        if (!path) break;
    }
    return fd;
}

static char *field(char **p, size_t *n)
{
    char *s = *p, *end = memchr(s, 0, *n);
    if (!end || end == s) return NULL;
    *n -= (size_t)(end-s)+1;
    *p = end+1;
    return s;
}

enum option { BLOCK, WINDOW, TMO, SIZE, SEEK, LIMIT, UNLINK_OPT, COUNT };
static const char *const names[COUNT] = {"blksize","wsize","timeoutms","tsize","seek","rsize","unlink"};
struct options { unsigned value[COUNT]; bool set[COUNT]; };

static bool parse(struct options *o, char *p, size_t n, bool writing, bool ram)
{
    static const unsigned min[COUNT] = {8, 1, 1, 0, 0, 1};
    const unsigned max[COUNT] = {MAX_BLOCK, MAX_WINDOW, 5000,
        writing ? (ram ? RAM_CAP : PROBE_CAP) : 0, MAX_FILE, MAX_FILE, 1};
    *o = (struct options){ .value = {512, 1, 1000, 0, 0, MAX_FILE} };
    while (n) {
        char *k = field(&p, &n);
        char *v = field(&p, &n);
        if (!k || !v) return false;
        int i = 0;
        while (i < COUNT && strcasecmp(k, names[i])) ++i;
        if (i == COUNT || o->set[i] || (writing && i == LIMIT) ||
            (i == UNLINK_OPT && (!writing || !ram))) return false;
        unsigned x = 0;
        for (; *v; ++v) {
            if (*v < '0' || *v > '9') return false;
            x = x*10 + (unsigned)(*v-'0');
            if (x > max[i]) return false;
        }
        if (x < min[i] || (writing && !ram && i == SEEK && x)) return false;
        o->set[i] = true;
        o->value[i] = x;
    }
    return true;
}

// Requests are serialized. Only fixed failure labels and numeric codes are
// logged, never modem-supplied names, options, error messages or data.
static const char *failure;
static int detail;
static bool fail(const char *where, int code)
{
    failure = where;
    detail = code;
    return false;
}

static bool transmit(int sock, const void *buf, size_t size)
{
    for (int attempt = 0; attempt < 12; ++attempt) {
        // net/qrtr/af_qrtr.c rejects any send flag other than MSG_DONTWAIT.
        ssize_t n = send(sock, buf, size, MSG_DONTWAIT);
        if (n >= 0) return (size_t)n == size || fail("short-send", 0);
        if (errno == EINTR) continue;
        if (errno != ENOBUFS && errno != EAGAIN && errno != EWOULDBLOCK) return fail("send", errno);
        struct pollfd wait = {.fd = sock, .events = POLLOUT};
        if (poll(&wait, 1, 100) < 0 && errno != EINTR) return fail("poll-out", errno);
        if (wait.revents & (POLLERR | POLLHUP | POLLNVAL)) return fail("poll-out", EIO);
    }
    return fail("send", EAGAIN);
}

static bool reject(int sock, unsigned code)
{
    uint8_t error[] = {0, 5, 0, (uint8_t)code, 0};
    fail("reject", (int)code);
    transmit(sock, error, sizeof(error));
    return false;
}

static int ack(int sock, unsigned ms)
{
    struct pollfd wait = {.fd = sock, .events = POLLIN};
    int rc = poll(&wait, 1, (int)ms);
    if (!rc) return -2;
    uint8_t a[5];
    ssize_t n = rc < 0 ? -1 : recv(sock, a, sizeof(a), MSG_DONTWAIT);
    if (n < 4 || a[0]) return -1;
    int code = (a[2]<<8) | a[3];
    if (a[1] == 5) {
        fail("peer-error", code);
        return -1;
    }
    return n == 4 && a[1] == 4 ? code : -1;
}

// A /readwrite key is only ever compared in memory. It is never passed to
// open/openat. Slots are cleared on deletion and discarded at service exit.
#define PROBE_PATH "/readwrite/server_check.txt"
struct object { uint8_t *bytes; unsigned size; bool present; };
static uint8_t probe_data[PROBE_CAP];
static struct object probe = { .bytes = probe_data };
struct slot {
    char key[KEY_CAP];
    uint8_t data[RAM_CAP];
    struct object file;
};
static struct slot slots[RAM_SLOTS];

static bool valid_key(const char *key)
{
    if (!*key || strlen(key) >= KEY_CAP) return false;
    const char *part = key;
    for (const char *p = key; ; ++p) {
        if (!*p || *p == '/') {
            if (p == part || (p-part == 1 && *part == '.') ||
                (p-part == 2 && !memcmp(part, "..", 2))) return false;
            if (!*p) break;
            part = p+1;
        } else if (*p == '\\' || (unsigned char)*p < 32 || (unsigned char)*p > 126) {
            return false;
        }
    }
    return strncasecmp(part,"server_check.txt",16) &&
           strcasecmp(part,"efs1.bin") && strcasecmp(part,"efs2.bin") &&
           strcasecmp(part,"efs3.bin") && strcasecmp(part,"mdmddr.mbn");
}

static bool send_ack(int sock, unsigned block)
{
    uint8_t a[] = {0, 4, (uint8_t)(block >> 8), (uint8_t)block};
    return transmit(sock, a, sizeof(a));
}

static bool negotiate(int sock, const struct options *o, bool writing)
{
    const unsigned *v = o->value;
    char reply[256] = {0, 6};
    size_t used = 2;
    for (int i = 0; i < COUNT; ++i) {
        if (!o->set[i]) continue;
        int n = snprintf(reply+used, sizeof(reply)-used, "%s%c%u", names[i], 0, v[i]);
        if (n < 0 || (size_t)n >= sizeof(reply)-used) return reject(sock, 8);
        used += (size_t)n+1;
    }
    if (used == 2) return !writing || send_ack(sock, 0);
    return transmit(sock, reply, used) && (writing || ack(sock, v[TMO]) == 0);
}

// Single-threaded. Do not replace an existing object on partial DATA,
// timeout, overflow or protocol error. A final ACK can be lost after commit.
static bool write_object(int sock, const struct options *o, struct object *file, unsigned cap)
{
    const unsigned *v = o->value;
    const unsigned start = v[SEEK];
    if (start > cap || v[SIZE] > cap-start) return reject(sock, 3);
    if (!negotiate(sock, o, true)) return false;
    static uint8_t pending[RAM_CAP];
    unsigned length = 0;
    unsigned done = 0, duplicates = 0;
    for (;;) {
        struct pollfd wait = {.fd = sock, .events = POLLIN};
        int ready = poll(&wait, 1, (int)v[TMO]);
        if (ready != 1) return fail("wait-data", ready ? errno : ETIMEDOUT);
        uint8_t data[4 + MAX_BLOCK + 1];
        ssize_t n = recv(sock, data, sizeof(data), MSG_DONTWAIT);
        if (n < 0) return fail("receive", errno);
        if (n < 4 || data[0]) return fail("malformed", 0);
        if (data[1] == 5) return fail("peer-error", (data[2]<<8) | data[3]);
        if (data[1] != 3 || n > (ssize_t)v[BLOCK]+4) return reject(sock, 4);
        unsigned block = (data[2] << 8) | data[3];
        if (block != done+1) {
            if (++duplicates > 3 || !send_ack(sock, done)) return false;
            continue;
        }
        unsigned size = (unsigned)n-4;
        if (size > cap-start-length) return reject(sock, 3);
        memcpy(pending+length, data+4, size);
        length += size;
        if (o->set[SIZE] && length > v[SIZE]) return reject(sock, 3);
        done = block;
        if (size < v[BLOCK]) {
            if (o->set[SIZE] && length != v[SIZE]) return reject(sock, 4);
            if (!o->set[SEEK]) file->size = 0;
            if (file->size < start) memset(file->bytes+file->size, 0, start-file->size);
            memcpy(file->bytes+start, pending, length);
            if (file->size < start+length) file->size = start+length;
            file->present = true;
            return send_ack(sock, done);
        }
        if (!(done % v[WINDOW]) && !send_ack(sock, done)) return false;
    }
}

// A negative descriptor selects the supplied volatile object.
static bool transfer(int sock, int fd, struct options *o, const struct object *file)
{
    unsigned *v = o->value;
    if (fd < 0) {
        if (!file || !file->present) return reject(sock, 1);
        v[SIZE] = file->size;
    } else {
        struct stat st;
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > MAX_FILE)
            return reject(sock, 2);
        v[SIZE] = (unsigned)st.st_size;
    }
    if (v[SEEK] > v[SIZE]) return reject(sock, 8);
    unsigned len = v[SIZE] - v[SEEK];
    if (len > v[LIMIT]) len = v[LIMIT];
    // Block numbers are 16-bit. Include the final short or empty block.
    if (len / v[BLOCK] >= UINT16_MAX) return reject(sock, 8);
    if (!negotiate(sock, o, false)) {
        // Qualcomm TFTP_STAT ends after the size response with ERROR 9.
        // Distinguish it from both a file transfer and a failed read.
        if (o->set[SIZE] && !strcmp(failure, "peer-error") && detail == 9) {
            failure = "stat-end";
        }
        return false;
    }

    // Include a final empty DATA packet for exact multiples of blksize.
    unsigned last = len/v[BLOCK]+1, done = 0, retries = 0;
    while (done < last) {
        unsigned end = done + v[WINDOW];
        if (end > last) end = last;
        for (unsigned b = done+1; b <= end; ++b) {
            uint8_t data[4+MAX_BLOCK] = {0, 3, (uint8_t)(b>>8), (uint8_t)b};
            unsigned pos = (b-1)*v[BLOCK], n = len-pos;
            if (n > v[BLOCK]) n = v[BLOCK];
            if (fd < 0) memcpy(data+4, file->bytes+v[SEEK]+pos, n);
            else if (pread(fd, data+4, n, v[SEEK]+pos) != (ssize_t)n) return reject(sock, 0);
            if (!transmit(sock, data, n+4)) return false;
        }
        int a = ack(sock, v[TMO]);
        if (a == -2 || a == (int)done) {
            if (++retries > 2) return false;
            continue;
        }
        if (a < (int)done || a > (int)end) return false;
        done = (unsigned)a;
        retries = 0;
    }
    return true;
}

static bool volatile_request(int sock, const char *key, struct options *o, bool writing)
{
    struct slot *match = NULL, *empty = NULL;
    for (size_t i=0; i<RAM_SLOTS; ++i) {
        if (!slots[i].file.present) { if (!empty) empty = &slots[i]; }
        else if (!strcmp(slots[i].key, key)) { match = &slots[i]; break; }
    }
    if (!writing) {
        if (!match) {
            category = "ram-miss";
            return reject(sock, 1);
        }
        return transfer(sock, -1, o, &match->file);
    }
    if (o->set[UNLINK_OPT]) {
        category = "ram-unlink";
        if (match) memset(match, 0, sizeof(*match));
        return negotiate(sock, o, true);
    }
    if (!match) {
        if (!empty) return reject(sock, 3);
        match = empty;
        memcpy(match->key, key, strlen(key)+1);
        match->file.bytes = match->data;
    }
    return write_object(sock, o, &match->file, RAM_CAP);
}

static bool request(int sock, int root, char *buf, size_t len)
{
    failure = "protocol";
    detail = 0;
    category = "malformed";
    if (len < 2 || len > REQUEST_CAP || buf[0] || (buf[1] != 1 && buf[1] != 2))
        return reject(sock, 2);
    bool writing = buf[1] == 2;
    buf += 2;
    len -= 2;
    char *name = field(&buf, &len);
    char *mode = field(&buf, &len);
    if (!name || !mode || strcasecmp(mode, "octet")) return reject(sock, 4);
    bool check = !strcmp(name, PROBE_PATH);
    category = check ? "probe" : !strncmp(name, "/readwrite/", 11) ? "rw-other" :
               !strncmp(name, "/readonly/", 10) ? "readonly" : "other";
    bool ram = !check && !strncmp(name, "/readwrite/", 11) && valid_key(name+11);
    if (ram) category = "ram";
    if (writing && !check && !ram) return reject(sock, 2);
    struct options o;
    if (!parse(&o, buf, len, writing, ram)) {
        category = check ? "probe-bad-options" : ram ? "ram-bad-options" : "bad-options";
        return reject(sock, 8);
    }
    if (ram) return volatile_request(sock, name+11, &o, writing);
    if (writing) return write_object(sock, &o, &probe, PROBE_CAP);
    if (check) return transfer(sock, -1, &o, &probe);
    errno = 0;
    int fd = profile(root, name);
    if (fd < 0) {
        int saved = errno;
        reject(sock, 1);
        if (saved) return fail("open", saved);
        return false;
    }
    bool ok = transfer(sock, fd, &o, NULL);
    close(fd);
    return ok;
}

static struct qrtr_ctrl_pkt announcement(void)
{
    // Raw QRTR wire value 3, equivalent to qrtr_publish(fd, 4096, 3, 0).
    return (struct qrtr_ctrl_pkt){.cmd = htole32(QRTR_TYPE_NEW_SERVER),
        .server = {.service = htole32(RFS_SERVICE), .instance = htole32(RFS_ID)}};
}

#ifndef MCFG_TEST
#ifdef __ANDROID__
#include <android/log.h>
#include <sys/system_properties.h>
#define REPORT(...) __android_log_print(ANDROID_LOG_INFO, "spartan-mcfg", __VA_ARGS__)
#else
#define REPORT(...) fprintf(stderr, __VA_ARGS__)
#endif
int main(void)
{
    int root = open(MCFG_ROOT, O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC);
    if (root < 0) { REPORT("MCFG root failed: %s", strerror(errno)); return 1; }
    int server = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct sockaddr_qrtr ns = {0};
    socklen_t sl = sizeof(ns);
    if (server < 0 || getsockname(server, (void *)&ns, &sl) ||
        sl != sizeof(ns) || ns.sq_family != AF_QIPCRTR) {
        REPORT("QRTR socket failed: %s", strerror(errno));
        return 1;
    }
    ns.sq_port = QRTR_PORT_CTRL;
    struct qrtr_ctrl_pkt pkt = announcement();
    if (sendto(server, &pkt, sizeof(pkt), 0, (void *)&ns, sl) != sizeof(pkt)) {
        REPORT("QRTR publish failed: %s", strerror(errno));
        return 1;
    }
#ifdef __ANDROID__
    if (__system_property_set("vendor.spartan.mcfg.ready", "1") != 0)
        REPORT("Could not signal readiness");
#endif
    REPORT("SDX55 MCFG reader published 4096/3\n");
    for (;;) {
        struct sockaddr_qrtr peer = {0};
        socklen_t n = sizeof(peer);
        char buf[REQUEST_CAP+1];
        ssize_t len = recvfrom(server, buf, sizeof(buf), 0, (void *)&peer, &n);
        if (len < 0 && errno == EINTR) continue;
        if (len < 0) { REPORT("QRTR receive failed: %s", strerror(errno)); return 1; }
        if (n != sizeof(peer) || peer.sq_family != AF_QIPCRTR ||
            peer.sq_node != MODEM_NODE || peer.sq_port == QRTR_PORT_CTRL) continue;
        int sock = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (sock < 0) { REPORT("QRTR transfer failed: %s", strerror(errno)); return 1; }
        category = "connect-failed";
        bool ok = connect(sock, (void *)&peer, n) ? fail("connect", errno) :
                  request(sock, root, buf, (size_t)len);
        const char *result = ok ? "complete" :
            !strcmp(failure, "stat-end") ? "stat" : "denied or incomplete";
        REPORT("SDX55 MCFG opcode=%u %s class=%s stage=%s code=%d\n",
               len >= 2 ? (unsigned char)buf[1] : 0,
               result, category,
               ok ? "done" : failure, ok ? 0 : detail);
        close(sock);
    }
}
#endif
