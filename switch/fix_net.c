/*
 * switch/fix_net.c: see fix_net.h. Console-only: libnx sockets (switch/anki_net.c opens them).
 */
#include "fix_net.h"

#include <switch.h>

#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "anki_net.h"
#include "safir_fix.h"
#include "safir_fix_pubkey.h"

int safir_fix_have_key(void) {
    for (size_t i = 0; i < sizeof(kSafirFixPubKey); ++i)
        if (kSafirFixPubKey[i]) return 1;
    return 0;
}

/* One HTTP/1.0 request (the server closes after the response). Returns the bytes read into
 * buf, or -1. */
static int http(const char *request, size_t req_len, char *buf, size_t cap, char *note, size_t note_cap) {
    struct addrinfo hints, *ai = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    /* libnx opens sfdnsres through sm on every lookup; libtesla closed its sm session after
     * initServices(), so without this every lookup fails (EAI_SYSTEM, errno EFAULT). */
    const bool sm_ok = R_SUCCEEDED(smInitialize());
    int gai = getaddrinfo(SAFIR_FIX_HOST, "80", &hints, &ai);
    if (gai != 0 || !ai) { /* once more: the first lookup after a game start can fail while the network wakes */
        if (ai) freeaddrinfo(ai);
        ai = NULL;
        svcSleepThread(500000000ULL);
        gai = getaddrinfo(SAFIR_FIX_HOST, "80", &hints, &ai);
    }
    const int lookup_errno = errno;
    if (sm_ok) smExit();
    if (gai != 0 || !ai) {
        if (ai) freeaddrinfo(ai);
        snprintf(note, note_cap, "fix server: name lookup failed (%d, errno %d)", gai, lookup_errno);
        return -1;
    }
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        freeaddrinfo(ai);
        snprintf(note, note_cap, "fix server: no socket");
        return -1;
    }
    struct timeval tv = { 6, 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    const int crc = connect(s, ai->ai_addr, ai->ai_addrlen);
    freeaddrinfo(ai);
    if (crc != 0) {
        close(s);
        snprintf(note, note_cap, "fix server: cannot connect");
        return -1;
    }
    size_t sent = 0;
    while (sent < req_len) {
        const ssize_t w = send(s, request + sent, req_len - sent, 0);
        if (w <= 0) {
            close(s);
            snprintf(note, note_cap, "fix server: send failed");
            return -1;
        }
        sent += (size_t)w;
    }
    size_t got = 0;
    for (;;) {
        if (got == cap) { /* larger than the buffer: refuse rather than cut */
            close(s);
            snprintf(note, note_cap, "fix server: response too large");
            return -1;
        }
        const ssize_t r = recv(s, buf + got, cap - got, 0);
        if (r < 0) {
            close(s);
            snprintf(note, note_cap, "fix server: no answer");
            return -1;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    close(s);
    return (int)got;
}

static int net_up(char *note, size_t note_cap) {
    if (safir_net_wifi() != 1) {
        snprintf(note, note_cap, "fix server: no network");
        return 0;
    }
    char diag[96];
    if (safir_net_open(diag, sizeof(diag)) != 0) {
        snprintf(note, note_cap, "fix server: network did not start (%s)", diag);
        return 0;
    }
    return 1;
}

void safir_fix_fetch(const char *tid, const char *ver, void *buf, size_t cap, char *note, size_t note_cap) {
    note[0] = 0;
    if (!safir_fix_have_key()) {
        snprintf(note, note_cap, "fix server: this build has no key");
        return;
    }
    if (!net_up(note, note_cap)) return;
    char req[256];
    const int rl = snprintf(req, sizeof(req),
                            "GET /v1/fix/%s?v=%s HTTP/1.0\r\nHost: " SAFIR_FIX_HOST "\r\nUser-Agent: Safir\r\n\r\n", tid,
                            ver && ver[0] ? ver : "unknown");
    const int got = http(req, (size_t)rl, (char *)buf, cap, note, note_cap);
    safir_net_close();
    if (got < 0) return;
    int status = 0;
    const char *body = NULL;
    size_t blen = 0;
    if (!safir_http_response((const char *)buf, (size_t)got, &status, &body, &blen)) {
        snprintf(note, note_cap, "fix server: bad response");
        return;
    }
    char path[96], tmp[100];
    snprintf(path, sizeof(path), SAFIR_FIX_DIR "%s.fix", tid);
    if (status == 404) {
        /* The card's fix stays: over plain HTTP a 404 can come from anything on the way (a
         * captive portal). To withdraw a fix, publish a signed one without entries. */
        snprintf(note, note_cap, "fix server: no fix for this game");
        return;
    }
    if (status != 200) {
        snprintf(note, note_cap, "fix server: HTTP %d", status);
        return;
    }
    const char *sbody = NULL;
    size_t sblen = 0;
    SafirFixIter it;
    SafirFixEntry e;
    if (!safir_fix_verify(body, blen, kSafirFixPubKey, &sbody, &sblen) || !safir_fix_begin(&it, sbody, sblen) ||
        safir_fix_next(&it, &e) != 1 || e.kind != SAFIR_FIX_TITLE || strcmp(e.title, tid) != 0) {
        snprintf(note, note_cap, "fix server: the fix failed its signature check (not used)");
        return;
    }
    /* Same as the file on the card: nothing to write. */
    FILE *f = fopen(path, "rb");
    if (f) {
        bool same = true;
        char chunk[512];
        size_t off = 0, n;
        while (same && (n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
            if (off + n > blen || memcmp(chunk, body + off, n) != 0) same = false;
            off += n;
        }
        fclose(f);
        if (same && off == blen) {
            snprintf(note, note_cap, "fix server: fix up to date");
            return;
        }
    }
    mkdir("sdmc:/config/safir/fixes", 0777);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    f = fopen(tmp, "wb");
    if (!f || fwrite(body, 1, blen, f) != blen) {
        if (f) fclose(f);
        remove(tmp);
        snprintf(note, note_cap, "fix server: could not save the fix");
        return;
    }
    fclose(f);
    remove(path);
    rename(tmp, path);
    snprintf(note, note_cap, "fix server: new fix saved (%u bytes)", (unsigned)blen);
}

int safir_fix_report(const char *body, size_t len, char *note, size_t note_cap) {
    note[0] = 0;
    if (!net_up(note, note_cap)) return 0;
    static char req[4096 + 256];
    static char resp[4096]; /* Cloudflare's headers alone are ~600 bytes */
    const int hl = snprintf(req, sizeof(req),
                            "POST /v1/report HTTP/1.0\r\nHost: " SAFIR_FIX_HOST
                            "\r\nUser-Agent: Safir\r\nContent-Type: text/plain\r\nContent-Length: %u\r\n\r\n",
                            (unsigned)len);
    if (hl < 0 || (size_t)hl + len > sizeof(req)) {
        safir_net_close();
        snprintf(note, note_cap, "report too long");
        return 0;
    }
    memcpy(req + hl, body, len);
    const int got = http(req, (size_t)hl + len, resp, sizeof(resp) - 1, note, note_cap);
    safir_net_close();
    if (got < 0) return 0;
    int status = 0;
    if (!safir_http_response(resp, (size_t)got, &status, NULL, NULL) || status != 200) {
        snprintf(note, note_cap, "report refused (HTTP %d)", status);
        return 0;
    }
    snprintf(note, note_cap, "report sent");
    return 1;
}
