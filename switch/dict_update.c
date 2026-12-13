/* Two download slots. Never write into the slot used by the running overlay.
 * The signed manifest is written last, after all three files have verified. */
#include "dict_update.h"
#include "anki_net.h"
#include "fix_net.h"
#include "safir_fix.h"
#include "safir_fix_pubkey.h"
#include "safir_version.h"
#include <switch.h>
#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define BASE "sdmc:/switch/safir/"
#define BUNDLED BASE "use-bundled"
static const char *const dirs[] = {BASE "dict-a/", BASE "dict-b/"};
static const char *const names[] = {"dict.bin", "pitch.bin", "credits.txt", "manifest.bin"};
typedef struct { uint32_t size; uint8_t hash[32]; } Asset;
typedef struct { uint8_t sig[64], magic[4]; uint32_t version; Asset files[3]; } Manifest;
_Static_assert(sizeof(Manifest) == 180, "manifest wire format");
static int slot = -1, latest = -1;
static uint32_t version;
static Thread worker;
static bool started;
static int state, cancel;
static unsigned progress;
static char why[96];
#define FAIL(...) snprintf(why, sizeof(why), __VA_ARGS__)
const char *dict_update_error(void) { return why; }
/* Software updates: a signed manifest for one safir.ovl, from the latest GitHub app release. */
typedef struct { uint8_t sig[64], magic[4]; uint32_t version; Asset ovl; } AppManifest;
_Static_assert(sizeof(AppManifest) == 108, "app manifest wire format");
#define OVL "sdmc:/switch/.overlays/safir.ovl"
#define OVL_NEW BASE "safir.ovl.new"
#define OVL_BAK BASE "safir.ovl.bak"
#define STR2(x) #x
#define STR(x) STR2(x)
/* tools/app_release.js checks that a release's safir.ovl carries this exact tag. */
static const char version_tag[] = "SAFIR_APP_VERSION=" STR(SAFIR_APP_VERSION);
const char *app_update_tag(void) { return version_tag; }
static int job = UPDATE_DICT;
static uint32_t app_latest;
int update_job(void) { return __atomic_load_n(&job, __ATOMIC_ACQUIRE); }
uint32_t app_update_latest(void) { return app_latest; }
static char paths[2][80] = {BASE "dict.bin", BASE "pitch.bin"};
static void status(int value) { __atomic_store_n(&state, value, __ATOMIC_RELEASE); }
static bool stopped(void) { return __atomic_load_n(&cancel, __ATOMIC_ACQUIRE) != 0; }
static bool valid(const Manifest *m) {
    if (memcmp(m->magic, "SD01", 4) || !m->version) return false;
    for (int i = 0; i < 3; ++i)
        if (!m->files[i].size || m->files[i].size > 64*1024*1024) return false;
    return safir_ed25519_verify(m->sig, (const uint8_t *)m + 64, sizeof(*m)-64, kSafirFixPubKey);
}
static uint32_t installed(int id) {
    char path[80];
    snprintf(path, sizeof(path), "%smanifest.bin", dirs[id]);
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    Manifest m;
    bool ok = fread(&m, 1, sizeof(m), f) == sizeof(m) && fgetc(f) == EOF;
    fclose(f);
    if (!ok || !valid(&m)) return 0;
    for (int i = 0; i < 3; ++i) {
        struct stat st;
        snprintf(path, sizeof(path), "%s%s", dirs[id], names[i]);
        if (stat(path, &st) || st.st_size != m.files[i].size) return 0;
    }
    return m.version;
}
void dict_update_init(void) {
    uint32_t a = installed(0), b = installed(1);
    latest = a || b ? (a >= b ? 0 : 1) : -1;
    version = a >= b ? a : b;
    slot = access(BUNDLED, F_OK) == 0 ? -1 : latest;
    for (int i = 0; i < 2; ++i)
        snprintf(paths[i], sizeof(paths[i]), "%s%s", slot < 0 ? BASE : dirs[slot], names[i]);
}
const char *dict_update_path(bool pitch) { return paths[pitch ? 1 : 0]; }
uint32_t dict_update_version(void) { return slot < 0 ? 0 : version; }
bool dict_use_bundled(void) {
    if (access(BASE "dict.bin", F_OK)) return false;
    FILE *f = fopen(BUNDLED, "wb");
    return f && fclose(f) == 0;
}

static int open_request(const char *name) { /* name: path under /v1/ */
    struct addrinfo hints = {0}, *ai = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    /* libnx opens sfdnsres through sm on every lookup, and libtesla closed its sm session after
     * initServices(): without this each lookup fails with EAI_SYSTEM / EFAULT. The first lookup
     * after the network opens can also fail (fix_net.c retries too). */
    Result smrc = smInitialize();
    if (R_FAILED(smrc)) { FAIL("sm: %04u-%04u", 2000u + R_MODULE(smrc), R_DESCRIPTION(smrc)); return -1; }
    int gai = -1;
    for (int tries = 0; tries < 3 && !stopped(); ++tries) {
        if (tries) svcSleepThread(700000000ULL);
        if (ai) { freeaddrinfo(ai); ai = NULL; }
        if (!(gai = getaddrinfo(SAFIR_FIX_HOST, "80", &hints, &ai)) && ai) break;
    }
    int lookup_errno = errno;
    smExit();
    if (gai || !ai) {
        FAIL("%s: name lookup failed (%d, errno %d, rc %08x)", name, gai, lookup_errno, (unsigned)socketGetLastResult());
        if (ai) freeaddrinfo(ai);
        return -1;
    }
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s >= 0) {
        struct timeval timeout = {8, 0};
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        if (connect(s, ai->ai_addr, ai->ai_addrlen)) { FAIL("%s: connect errno %d", name, errno); close(s); s = -1; }
    } else FAIL("%s: socket errno %d", name, errno);
    freeaddrinfo(ai);
    if (s < 0) return -1;
    char request[256];
    int len = snprintf(request, sizeof(request), "GET /v1/%s HTTP/1.0\r\nHost: " SAFIR_FIX_HOST
                       "\r\nAccept-Encoding: identity\r\nConnection: close\r\nUser-Agent: Safir\r\n\r\n", name);
    for (int pos = 0; pos < len;) {
        int sent = send(s, request + pos, len - pos, 0);
        if (sent <= 0) { FAIL("%s: send errno %d", name, errno); close(s); return -1; }
        pos += sent;
    }
    return s;
}

/* HTTP/1.0 requests identity bodies. Read exactly the authenticated size: into mem (a
 * manifest, checked by the caller) or into out with a SHA-256 check against hash. */
static bool fetch(const char *name, uint8_t *mem, FILE *out, size_t target, const uint8_t *hash,
                  uint32_t done, uint32_t total) {
    int s = open_request(name);
    if (s < 0) return false;
    char buf[8192];
    size_t used = 0;
    bool ok = false;
    Sha256Context sha;
    sha256ContextCreate(&sha);
    while (!stopped() && used < sizeof(buf)-1) {
        ssize_t n = recv(s, buf + used, sizeof(buf)-1-used, 0);
        if (n <= 0) break;
        used += n;
        buf[used] = 0;
        char *body = strstr(buf, "\r\n\r\n");
        if (!body) continue;
        if (strncmp(buf, "HTTP/1.1 200 ", 13) && strncmp(buf, "HTTP/1.0 200 ", 13)) {
            FAIL("%s: %.24s", name, buf);
            break;
        }
        body += 4;
        size_t received = 0, bytes = used - (size_t)(body-buf);
        while (!stopped() && bytes <= target-received) {
            if (out) {
                if (fwrite(body, 1, bytes, out) != bytes) break;
                sha256ContextUpdate(&sha, body, bytes);
            } else memcpy(mem + received, body, bytes);
            received += bytes;
            if (out) __atomic_store_n(&progress, (unsigned)((done+received)*100ULL/total), __ATOMIC_RELEASE);
            if (received == target) {
                if (out) {
                    uint8_t digest[32];
                    sha256ContextGetHash(&sha, digest);
                    ok = !memcmp(digest, hash, sizeof(digest));
                    if (!ok) FAIL("%s: SHA-256 mismatch", name);
                } else ok = true;
                break;
            }
            n = recv(s, buf, sizeof(buf), 0);
            if (n <= 0) break;
            body = buf;
            bytes = n;
        }
        break;
    }
    if (!ok && !why[0]) FAIL("%s: stopped (errno %d)", name, errno);
    close(s);
    return ok;
}
static bool transfer(int id, Manifest *m, FILE *out, uint32_t done, uint32_t total) {
    char name[48];
    snprintf(name, sizeof(name), "dictionaries/%s", names[id]);
    if (out) return fetch(name, NULL, out, m->files[id].size, m->files[id].hash, done, total);
    if (!fetch(name, (uint8_t *)m, NULL, sizeof(*m), NULL, 0, 0)) return false;
    if (valid(m)) return true;
    FAIL("manifest: bad signature or format");
    return false;
}
/* The running overlay stays in memory; nx-ovlloader reads the file again on the next start.
 * The old file is kept as safir.ovl.bak and put back if the swap fails. */
static int install_app(void) {
    AppManifest m;
    if (!fetch("app/manifest.bin", (uint8_t *)&m, NULL, sizeof(m), NULL, 0, 0)) return DICT_FAILED;
    if (memcmp(m.magic, "SA01", 4) || !m.version || !m.ovl.size || m.ovl.size > 16*1024*1024 ||
        !safir_ed25519_verify(m.sig, (const uint8_t *)&m + 64, sizeof(m)-64, kSafirFixPubKey)) {
        FAIL("app manifest: bad signature or format");
        return DICT_FAILED;
    }
    app_latest = m.version;
    if (m.version <= (uint32_t)SAFIR_APP_VERSION) return DICT_CURRENT;
    mkdir("sdmc:/switch", 0777);
    mkdir(BASE, 0777);
    FILE *f = fopen(OVL_NEW, "wb");
    if (!f) { FAIL("%s: open errno %d", OVL_NEW, errno); return DICT_FAILED; }
    status(DICT_FETCHING);
    char name[48];
    snprintf(name, sizeof(name), "app/%u/safir.ovl", (unsigned)m.version);
    bool ok = fetch(name, NULL, f, m.ovl.size, m.ovl.hash, 0, m.ovl.size);
    if (fclose(f) || !ok || stopped()) { remove(OVL_NEW); return stopped() ? DICT_CANCELLED : DICT_FAILED; }
    remove(OVL_BAK);
    if (rename(OVL, OVL_BAK) && errno != ENOENT) {
        FAIL("keep old overlay: errno %d", errno);
        remove(OVL_NEW);
        return DICT_FAILED;
    }
    if (rename(OVL_NEW, OVL)) {
        int e = errno;
        rename(OVL_BAK, OVL);
        FAIL("install overlay: errno %d", e);
        return DICT_FAILED;
    }
    return DICT_READY;
}
static int install(void) {
    Manifest m;
    if (!transfer(3, &m, NULL, 0, 0)) return DICT_FAILED;
    if (m.version < version) { FAIL("server version %u older than %u", m.version, version); return DICT_FAILED; }
    if (m.version == version && slot >= 0) return DICT_CURRENT;
    if (m.version > version) {
        int dest = latest == 0 ? 1 : 0;
        mkdir("sdmc:/switch", 0777);
        mkdir(BASE, 0777);
        mkdir(dirs[dest], 0777);
        char path[80], marker[80];
        snprintf(marker, sizeof(marker), "%smanifest.bin", dirs[dest]);
        if (remove(marker) && errno != ENOENT) return DICT_FAILED;
        uint32_t done = 0, total = m.files[0].size + m.files[1].size + m.files[2].size;
        status(DICT_FETCHING);
        for (int i = 0; i < 3; ++i) {
            if (stopped()) return DICT_CANCELLED;
            snprintf(path, sizeof(path), "%s%s", dirs[dest], names[i]);
            FILE *f = fopen(path, "wb");
            if (!f) { FAIL("%s: open errno %d", path, errno); return DICT_FAILED; }
            bool ok = transfer(i, &m, f, done, total);
            if (fclose(f) || !ok) { remove(path); return DICT_FAILED; }
            done += m.files[i].size;
        }
        if (stopped()) return DICT_CANCELLED;
        FILE *f = fopen(marker, "wb");
        if (!f) return DICT_FAILED;
        bool ok = fwrite(&m, 1, sizeof(m), f) == sizeof(m);
        if (fclose(f) || !ok) { remove(marker); return DICT_FAILED; }
    }
    if (remove(BUNDLED) && errno != ENOENT) return DICT_FAILED;
    return DICT_READY;
}
static void run(void *arg) {
    (void)arg;
    char diagnostic[96];
    int result = DICT_FAILED;
    if (!safir_net_open_small(diagnostic, sizeof(diagnostic))) {
        result = update_job() == UPDATE_APP ? install_app() : install();
        safir_net_close();
    } else FAIL("network: %s", diagnostic);
    status(stopped() && result != DICT_READY ? DICT_CANCELLED : result);
}
int dict_update_state(unsigned *percent) {
    if (percent) *percent = __atomic_load_n(&progress, __ATOMIC_ACQUIRE);
    return __atomic_load_n(&state, __ATOMIC_ACQUIRE);
}
void dict_update_cancel(void) { __atomic_store_n(&cancel, 1, __ATOMIC_RELEASE); }
void dict_update_join(void) {
    if (started) { threadWaitForExit(&worker); threadClose(&worker); started = false; }
}
static void start(int which) {
    dict_update_join();
    __atomic_store_n(&job, which, __ATOMIC_RELEASE);
    __atomic_store_n(&cancel, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&progress, 0, __ATOMIC_RELEASE);
    why[0] = 0;
    status(DICT_CHECKING);
    Result rc = threadCreate(&worker, run, NULL, NULL, 48*1024, 0x32, -2);
    if (R_FAILED(rc)) { FAIL("thread: %04u-%04u", 2000u + R_MODULE(rc), R_DESCRIPTION(rc)); status(DICT_FAILED); return; }
    if (R_FAILED(rc = threadStart(&worker))) { FAIL("thread start: %04u-%04u", 2000u + R_MODULE(rc), R_DESCRIPTION(rc)); threadClose(&worker); status(DICT_FAILED); return; }
    started = true;
}
void dict_update_start(void) { start(UPDATE_DICT); }
void app_update_start(void) { start(UPDATE_APP); }
