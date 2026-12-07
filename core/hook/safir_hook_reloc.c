/*
 * core/hook/safir_hook_reloc.c: hooks/relocs.txt lines (include/safir_hook.h).
 */
#include "safir_hook.h"

#include <stdio.h>
#include <string.h>

int safir_hook_reloc_parse(const char *line, SafirHookReloc *r) {
    if (!line || !r) return 0;
    while (*line == ' ' || *line == '\t') ++line;
    if (*line == '#' || *line == 0) return 0;
    unsigned long long a = 0, b = 0;
    char tid[24], ver[24], from[24];
    if (sscanf(line, "%23s %23s %23s %llx %llx", tid, ver, from, &a, &b) != 5) return 0;
    if (strlen(tid) != 16 || a == 0 || b == 0) return 0;
    memset(r, 0, sizeof(*r));
    for (int i = 0; i < 16; ++i) r->tid[i] = (char)((tid[i] >= 'a' && tid[i] <= 'f') ? tid[i] - 32 : tid[i]);
    memcpy(r->ver, ver, strlen(ver) + 1);
    memcpy(r->from, from, strlen(from) + 1);
    r->old_emu = a;
    r->new_emu = b;
    return 1;
}
