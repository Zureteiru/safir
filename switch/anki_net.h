/*
 * switch/anki_net.h
 *
 * The network side of Anki mining: small BSD socket buffers opened only while a card is sent
 * or the PC is looked for, a plain HTTP POST, and the LAN scan for AnkiConnect's port (the
 * same /24 scan as vnreader's platform/sdl2/lan_scan.cpp). Blocking: call from a thread.
 */
#ifndef SAFIR_ANKI_NET_H
#define SAFIR_ANKI_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* socketInitialize with small buffers. 0 on success, else the libnx Result; diag gets each
 * config's result code ("config 1: 2xxx-yyyy, ..."). */
uint32_t safir_net_open(char *diag, size_t cap);
/* The same with the small socket configs only (the debug server keeps them open). */
uint32_t safir_net_open_small(char *diag, size_t cap);
/* This device's address, host order (0: none). */
uint32_t safir_net_local_address(void);
/* 1: connected to a network, 0: not, -1: nifm unavailable. */
int safir_net_wifi(void);
void safir_net_close(void);
/* Makes a running scan or post give up soon (on exit). */
void safir_net_cancel(void);

/* Gives the next bytes of a request: how many, with *p pointing at them until the next call; 0: that
 * was all, negative: give up. */
typedef long (*SafirNetSource)(void *user, const char **p);

/* Sends a request to host:port and reads the reply into resp (NUL-terminated). Bytes read, or -1
 * when there was no connection. */
int safir_net_send(const char *host, uint16_t port, SafirNetSource next, void *user, char *resp, size_t cap,
                   int timeout_ms);

/* Hosts on this device's /24 network with `port` open, as "a.b.c.d" into found[]. Returns how
 * many; *me gets this device's address (0 when there is no network). */
int safir_net_scan(uint16_t port, char found[][16], int max, uint32_t *me, int *checked);

void safir_ip_text(uint32_t host_order, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* SAFIR_ANKI_NET_H */
