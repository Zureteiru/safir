/*
 * switch/dev_cmd.h
 *
 * Private test builds only (cmake -DSAFIR_DEV=ON): a small thread reads commands from
 * sdmc:/switch/safir/cmd, written over FTP by tools/console_harness.py. Public builds do not
 * compile this file. Nothing here uses the network or records game text.
 */
#ifndef SAFIR_DEV_CMD_H
#define SAFIR_DEV_CMD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct DevCmdCfg {
    void (*on_restart)(void); /* called on the command thread */
    void (*on_unload)(void);
    void (*on_show)(void);
    void (*on_state)(void);   /* also while the overlay is hidden (the UI thread sleeps then) */
    void (*on_tap)(const char *what); /* "tap probe|self|find|shot": switch/screen_tap.h */
} DevCmdCfg;

enum { DEV_RELOAD = 1, DEV_SHOT = 2, DEV_STATE = 4, DEV_HIDE = 8 };

int dev_cmd_start(const DevCmdCfg *cfg); /* 0 on success */
void dev_cmd_stop(void);                 /* joins the thread */
/* The UI thread takes a pending DEV_* command (true once per command). */
int dev_cmd_take(int which);
/* "replay <file>": the next scan reads sdmc:/switch/safir/bench/<file> instead of the screen, so
 * two builds can be timed on the same pictures. True once per command. */
int dev_cmd_take_replay(char *name, int cap);
/* Pending HidNpadButton_* mask from "key <NAME>", 0 when none. */
uint64_t dev_cmd_take_keys(void);

#ifdef __cplusplus
}
#endif

#endif /* SAFIR_DEV_CMD_H */
