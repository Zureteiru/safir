/*
 * switch/anki_net.c
 *
 * See anki_net.h. Console-only: libnx sockets and nifm.
 */
#include "anki_net.h"

#include <switch.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

/* Socket configs, tried in order. One AnkiConnect request is a few KB; the transfer memory
 * libnx takes (about 120 KB, then 40 KB) is given back by safir_net_close(). The first keeps
 * libnx's own UDP sizes and session count, in case the service rejects smaller ones. bsd:u
 * (libnx's default) comes first: Auto asks for bsd:s, which failed in the overlay. */
static const SocketInitConfig kSockCfgs[] = {
    {
        .tcp_tx_buf_size = 0x4000,
        .tcp_rx_buf_size = 0x4000,
        .tcp_tx_buf_max_size = 0,
        .tcp_rx_buf_max_size = 0,
        .udp_tx_buf_size = 0x2400,
        .udp_rx_buf_size = 0xA500,
        .sb_efficiency = 2,
        .num_bsd_sessions = 3,
        .bsd_service_type = BsdServiceType_User,
    },
    {
        .tcp_tx_buf_size = 0x2000,
        .tcp_rx_buf_size = 0x2000,
        .tcp_tx_buf_max_size = 0,
        .tcp_rx_buf_max_size = 0,
        .udp_tx_buf_size = 0x400,
        .udp_rx_buf_size = 0x400,
        .sb_efficiency = 2,
        .num_bsd_sessions = 1,
        .bsd_service_type = BsdServiceType_User,
    },
    { /* the first build's config: bsd:s first (console: 2001-0114, invalid handle) */
        .tcp_tx_buf_size = 0x2000,
        .tcp_rx_buf_size = 0x2000,
        .tcp_tx_buf_max_size = 0,
        .tcp_rx_buf_max_size = 0,
        .udp_tx_buf_size = 0x400,
        .udp_rx_buf_size = 0x400,
        .sb_efficiency = 2,
        .num_bsd_sessions = 1,
        .bsd_service_type = BsdServiceType_Auto,
    },
};

/* Opens are counted: the debug server keeps sockets open while Anki jobs open and close them. */
static Mutex s_mx;
static int s_refs = 0;
static volatile bool s_cancel = false;

/* libtesla closes its sm session after initServices() (tesla.hpp doWithSmSession), so getting
 * a service later fails with 2001-0114 (invalid handle). Open sm around each service start. */
static Result sm_open(void) { return smInitialize(); }
static void sm_close(void) { smExit(); }

void safir_net_cancel(void) { s_cancel = true; }

static uint32_t net_open_from(size_t start, char *diag, size_t cap) {
    if (cap) diag[0] = '\0';
    mutexLock(&s_mx);
    if (s_refs > 0) {
        s_refs++;
        mutexUnlock(&s_mx);
        return 0;
    }
    s_cancel = false;
    Result rc = 0, first = 0;
    size_t used = 0;
    const Result smrc = sm_open();
    if (R_FAILED(smrc)) {
        snprintf(diag, cap, "sm: %04u-%04u", 2000u + R_MODULE(smrc), R_DESCRIPTION(smrc));
        mutexUnlock(&s_mx);
        return smrc;
    }
    for (size_t i = start; i < sizeof(kSockCfgs) / sizeof(kSockCfgs[0]); ++i) {
        rc = socketInitialize(&kSockCfgs[i]);
        if (used < cap) {
            const int w = snprintf(diag + used, cap - used, "%sconfig %u: %04u-%04u", used ? ", " : "",
                                   (unsigned)(i + 1), 2000u + R_MODULE(rc), R_DESCRIPTION(rc));
            if (w > 0) used += (size_t)w;
        }
        if (R_SUCCEEDED(rc)) {
            s_refs = 1;
            sm_close();
            mutexUnlock(&s_mx);
            return 0;
        }
        if (first == 0) first = rc;
    }
    sm_close();
    mutexUnlock(&s_mx);
    return first; /* the later tries can fail only because the first left a bad state */
}

uint32_t safir_net_open(char *diag, size_t cap) { return net_open_from(0, diag, cap); }
/* The debug server keeps sockets open: the small configs only (about 40 KB). */
uint32_t safir_net_open_small(char *diag, size_t cap) { return net_open_from(1, diag, cap); }

int safir_net_wifi(void) {
    if (R_FAILED(sm_open())) return -1;
    const Result irc = nifmInitialize(NifmServiceType_User);
    sm_close();
    if (R_FAILED(irc)) return -1;
    NifmInternetConnectionType type;
    u32 strength = 0;
    NifmInternetConnectionStatus status;
    const Result rc = nifmGetInternetConnectionStatus(&type, &strength, &status);
    nifmExit();
    if (R_FAILED(rc)) return 0; /* fails when there is no connection at all */
    return status == NifmInternetConnectionStatus_Connected ? 1 : 0;
}

void safir_net_close(void) {
    mutexLock(&s_mx);
    if (s_refs > 0 && --s_refs == 0) socketExit();
    mutexUnlock(&s_mx);
}

void safir_ip_text(uint32_t h, char *out, size_t cap) {
    snprintf(out, cap, "%u.%u.%u.%u", (unsigned)(h >> 24), (unsigned)((h >> 16) & 255), (unsigned)((h >> 8) & 255),
             (unsigned)(h & 255));
}

static bool set_nonblocking(int s, bool on) {
    const int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(s, F_SETFL, on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK)) == 0;
}

/* Waits until s is writable (connected) or the time is up. */
static bool wait_connected(int s, int timeout_ms) {
    fd_set wr, ex;
    FD_ZERO(&wr);
    FD_ZERO(&ex);
    FD_SET(s, &wr);
    FD_SET(s, &ex);
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    if (select(s + 1, NULL, &wr, &ex, &tv) <= 0 || !FD_ISSET(s, &wr)) return false;
    int err = 1;
    socklen_t len = sizeof(err);
    return getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0;
}

int safir_net_send(const char *host, uint16_t port, SafirNetSource next, void *user, char *resp, size_t cap,
                   int timeout_ms) {
    if (cap) resp[0] = '\0';
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    to.sin_addr.s_addr = inet_addr(host);
    if (to.sin_addr.s_addr == INADDR_NONE) return -1;
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    bool ok = set_nonblocking(s, true);
    if (ok && connect(s, (struct sockaddr *)&to, sizeof(to)) != 0 && errno != EINPROGRESS) ok = false;
    if (ok) ok = wait_connected(s, timeout_ms < 3000 ? timeout_ms : 3000) && set_nonblocking(s, false);
    while (ok && !s_cancel) {
        const char *p = NULL;
        const long len = next(user, &p);
        if (len == 0) break;
        if (len < 0) ok = false;
        for (long sent = 0; ok && sent < len;) {
            const ssize_t n = send(s, p + sent, (size_t)(len - sent), 0);
            if (n <= 0) ok = false;
            else sent += (long)n;
        }
    }
    if (!ok || s_cancel) {
        close(s);
        return -1;
    }
    size_t got = 0;
    while (got + 1 < cap) {
        const ssize_t n = recv(s, resp + got, cap - 1 - got, 0);
        if (n <= 0) break; /* closed (Connection: close), timeout or error */
        got += (size_t)n;
    }
    resp[got] = '\0';
    close(s);
    return (int)got;
}

uint32_t safir_net_local_address(void) {
    uint32_t ip = 0;
    if (R_FAILED(sm_open())) return 0;
    const Result irc = nifmInitialize(NifmServiceType_User);
    sm_close();
    if (R_SUCCEEDED(irc)) {
        u32 raw = 0;
        if (R_SUCCEEDED(nifmGetCurrentIpAddress(&raw)) && raw) ip = ntohl(raw);
        nifmExit();
    }
    return ip;
}

#define SCAN_BATCH 8     /* libnx's socket pool is small: many sockets at once fail with ENOBUFS */
#define SCAN_WAIT_MS 600 /* a LAN host answers a connect in a few ms */

int safir_net_scan(uint16_t port, char found[][16], int max, uint32_t *me_out, int *checked_out) {
    const uint32_t me = safir_net_local_address();
    if (me_out) *me_out = me;
    if (checked_out) *checked_out = 0;
    if (me == 0 || max <= 0) return 0;
    const uint32_t net = me & 0xFFFFFF00u;
    int count = 0, checked = 0;
    for (uint32_t first = 1; first < 255 && count < max && !s_cancel; first += SCAN_BATCH) {
        int socks[SCAN_BATCH];
        uint32_t ips[SCAN_BATCH];
        bool done[SCAN_BATCH];
        int n = 0;
        for (uint32_t h = first; h < first + SCAN_BATCH && h < 255; ++h) {
            const uint32_t ip = net | h;
            if (ip == me) continue;
            ++checked;
            const int s = socket(AF_INET, SOCK_STREAM, 0);
            if (s < 0) continue;
            if (!set_nonblocking(s, true)) {
                close(s);
                continue;
            }
            struct sockaddr_in to;
            memset(&to, 0, sizeof(to));
            to.sin_family = AF_INET;
            to.sin_port = htons(port);
            to.sin_addr.s_addr = htonl(ip);
            connect(s, (struct sockaddr *)&to, sizeof(to)); /* in progress */
            socks[n] = s;
            ips[n] = ip;
            done[n] = false;
            ++n;
        }
        const u64 deadline = armTicksToNs(armGetSystemTick()) / 1000000ULL + SCAN_WAIT_MS;
        for (;;) {
            fd_set wr, ex;
            FD_ZERO(&wr);
            FD_ZERO(&ex);
            int top = 0, open = 0;
            for (int i = 0; i < n; ++i) {
                if (done[i]) continue;
                FD_SET(socks[i], &wr);
                FD_SET(socks[i], &ex);
                if (socks[i] > top) top = socks[i];
                ++open;
            }
            const u64 now = armTicksToNs(armGetSystemTick()) / 1000000ULL;
            if (open == 0 || now >= deadline) break;
            const u64 left = deadline - now;
            struct timeval tv = { 0, (long)(left * 1000) };
            if (select(top + 1, NULL, &wr, &ex, &tv) <= 0) break;
            for (int i = 0; i < n; ++i) {
                if (done[i] || !(FD_ISSET(socks[i], &wr) || FD_ISSET(socks[i], &ex))) continue;
                done[i] = true;
                int err = 1;
                socklen_t len = sizeof(err);
                if (getsockopt(socks[i], SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0 &&
                    FD_ISSET(socks[i], &wr) && count < max)
                    safir_ip_text(ips[i], found[count++], 16);
            }
        }
        for (int i = 0; i < n; ++i) close(socks[i]);
    }
    if (checked_out) *checked_out = checked;
    return count;
}
