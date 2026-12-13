/* Manual update host and local signed hook files. */
#ifndef SAFIR_FIX_NET_H
#define SAFIR_FIX_NET_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SAFIR_FIX_HOST "safir-fixes.yarak.workers.dev"
#define SAFIR_FIX_DIR "sdmc:/config/safir/fixes/"

int safir_fix_have_key(void);

#ifdef __cplusplus
}
#endif

#endif
