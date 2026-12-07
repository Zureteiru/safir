/*
 * switch/fix_net.h: the fix server on the console (opt-in, hook thread only).
 *
 * safir_fix_fetch() downloads the running title's signed fix over plain HTTP and keeps it in
 * sdmc:/config/safir/fixes/<title id>.fix only when its signature checks out (the key is
 * compiled in: include/safir_fix_pubkey.h); a 404 keeps the old file. safir_fix_report()
 * sends a short debug report. Sockets are open only during the request.
 */
#ifndef SAFIR_FIX_NET_H
#define SAFIR_FIX_NET_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SAFIR_FIX_HOST "safir-fixes.yarak.workers.dev"
#define SAFIR_FIX_DIR "sdmc:/config/safir/fixes/"

/* 1: the compiled-in key is set (else fixes are never downloaded or used). */
int safir_fix_have_key(void);
/* buf: scratch for the response (cap bytes). note gets one line for the status. */
void safir_fix_fetch(const char *tid, const char *ver, void *buf, size_t cap, char *note, size_t note_cap);
/* 1: sent. */
int safir_fix_report(const char *body, size_t len, char *note, size_t note_cap);

#ifdef __cplusplus
}
#endif

#endif
