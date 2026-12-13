#include "fix_net.h"
#include "safir_fix_pubkey.h"

int safir_fix_have_key(void) {
    for (size_t i = 0; i < sizeof(kSafirFixPubKey); ++i)
        if (kSafirFixPubKey[i]) return 1;
    return 0;
}
