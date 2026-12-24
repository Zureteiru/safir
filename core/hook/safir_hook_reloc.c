/*
 * core/hook/safir_hook_reloc.c: hooks/relocs.txt and hooks/index.txt lines (include/safir_hook.h).
 */
#include "safir_hook.h"

#include <stdio.h>
#include <stdlib.h>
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

int safir_hook_index_line(const char *line, const char *title, const char *ver, char *script, size_t cap, unsigned *arena_kb) {
    if (strncmp(line, title, 16) != 0 || line[16] != ' ') return 0;
    const char *name = line + 17;
    const size_t n = strcspn(name, " \r\n");
    if (n == 0 || n >= cap) return 0;
    const char *v = strstr(name + n, " ver=");
    if (v) {
        v += 5;
        const size_t nv = strcspn(v, " \r\n");
        if (nv == 0 || nv != strlen(ver) || memcmp(v, ver, nv) != 0) return 0;
    }
    const char *a = strstr(name + n, " arena=");
    *arena_kb = a ? (unsigned)strtoul(a + 7, NULL, 10) : 0;
    memcpy(script, name, n);
    script[n] = 0;
    return v ? 2 : 1;
}
