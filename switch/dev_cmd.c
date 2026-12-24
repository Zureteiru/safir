/*
 * switch/dev_cmd.c
 *
 * See dev_cmd.h. Commands, one per line or separated by ';':
 *   restart  unload  show  hide  reload  shot  state  key <NAME>  replay <file>
 *   keepawake  allowidle  tap <probe|open|self|find|shot|close>
 */
#include "dev_cmd.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <switch.h>

#define CMD_PATH "sdmc:/switch/safir/cmd"

static DevCmdCfg s_cfg;
static Thread s_thread;
static UEvent s_wake;
static bool s_started = false;
static volatile bool s_quit = false;
static int s_pending = 0;
static uint64_t s_keys = 0;
static char s_replay[48];
static bool s_replay_set = false;
static u64 s_awake_until = 0, s_next_report = 0;

static u64 now_ms(void) { return armTicksToNs(armGetSystemTick()) / 1000000ULL; }

static uint64_t key_mask(const char *s) {
    static const struct { const char *name; uint64_t mask; } keys[] = {
        { "A", HidNpadButton_A }, { "B", HidNpadButton_B }, { "X", HidNpadButton_X }, { "Y", HidNpadButton_Y },
        { "L", HidNpadButton_L }, { "R", HidNpadButton_R }, { "ZL", HidNpadButton_ZL }, { "ZR", HidNpadButton_ZR },
        { "LEFT", HidNpadButton_Left }, { "RIGHT", HidNpadButton_Right }, { "UP", HidNpadButton_Up },
        { "DOWN", HidNpadButton_Down }, { "PLUS", HidNpadButton_Plus }, { "MINUS", HidNpadButton_Minus },
        { "LS", HidNpadButton_StickL }, { "RS", HidNpadButton_StickR },
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i)
        if (strcmp(s, keys[i].name) == 0) return keys[i].mask;
    return 0;
}

/* "keepawake": reports activity to idle:sys every 30 s, for 10 minutes. */
static void report_activity(u64 t) {
    if (t >= s_awake_until || t < s_next_report) return;
    s_next_report = t + 30000;
    Service idle = {0};
    if (R_FAILED(smInitialize())) return; /* libtesla closes its sm session after initServices */
    const Result rc = smGetService(&idle, "idle:sys");
    smExit();
    if (R_FAILED(rc)) return;
    serviceDispatch(&idle, 5);
    serviceClose(&idle);
}

static void run_command(const char *c) {
    int flag = 0;
    if (strcmp(c, "reload") == 0) flag = DEV_RELOAD;
    else if (strcmp(c, "shot") == 0) flag = DEV_SHOT;
    else if (strcmp(c, "state") == 0) flag = DEV_STATE;
    else if (strcmp(c, "hide") == 0) flag = DEV_HIDE;
    if (flag) __atomic_or_fetch(&s_pending, flag, __ATOMIC_SEQ_CST);
    if (flag == DEV_STATE) s_cfg.on_state();
    if (flag) return;
    if (strcmp(c, "show") == 0) {
        __atomic_and_fetch(&s_pending, ~DEV_HIDE, __ATOMIC_SEQ_CST); /* a "hide" sent while hidden */
        s_cfg.on_show();
    } else if (strcmp(c, "restart") == 0) s_cfg.on_restart();
    else if (strcmp(c, "unload") == 0) s_cfg.on_unload();
    else if (strcmp(c, "allowidle") == 0) s_awake_until = 0;
    else if (strcmp(c, "keepawake") == 0) {
        s_awake_until = now_ms() + 600000;
        s_next_report = 0;
    } else if (strncmp(c, "replay ", 7) == 0 && !__atomic_load_n(&s_replay_set, __ATOMIC_ACQUIRE)) {
        snprintf(s_replay, sizeof(s_replay), "%s", c + 7);
        __atomic_store_n(&s_replay_set, true, __ATOMIC_RELEASE);
    } else if (strncmp(c, "tap ", 4) == 0) {
        s_cfg.on_tap(c + 4);
    } else if (strncmp(c, "key ", 4) == 0) {
        __atomic_or_fetch(&s_keys, key_mask(c + 4), __ATOMIC_SEQ_CST);
    }
}

static void check_file(void) {
    FILE *f = fopen(CMD_PATH, "rb");
    if (!f) return;
    char b[256];
    const size_t n = fread(b, 1, sizeof(b) - 1, f);
    fclose(f);
    remove(CMD_PATH); /* before it is acted on: a command never runs twice */
    b[n] = 0;
    for (char *save = NULL, *t = strtok_r(b, "\r\n;", &save); t; t = strtok_r(NULL, "\r\n;", &save)) {
        while (*t == ' ') t++;
        char *end = t + strlen(t);
        while (end > t && end[-1] == ' ') *--end = 0;
        run_command(t);
    }
}

static void cmd_thread(void *arg) {
    (void)arg;
    while (!s_quit) {
        check_file();
        report_activity(now_ms());
        waitSingle(waiterForUEvent(&s_wake), 200000000ULL);
    }
}

int dev_cmd_start(const DevCmdCfg *cfg) {
    s_cfg = *cfg;
    s_quit = false;
    ueventCreate(&s_wake, true);
    if (R_FAILED(threadCreate(&s_thread, cmd_thread, NULL, NULL, 0x4000, 0x3B, -2))) return -1;
    if (R_FAILED(threadStart(&s_thread))) {
        threadClose(&s_thread);
        return -1;
    }
    s_started = true;
    return 0;
}

void dev_cmd_stop(void) {
    if (!s_started) return;
    s_quit = true;
    ueventSignal(&s_wake);
    threadWaitForExit(&s_thread);
    threadClose(&s_thread);
    s_started = false;
}

int dev_cmd_take(int which) {
    return (__atomic_fetch_and(&s_pending, ~which, __ATOMIC_SEQ_CST) & which) != 0;
}

uint64_t dev_cmd_take_keys(void) { return __atomic_exchange_n(&s_keys, 0, __ATOMIC_SEQ_CST); }

int dev_cmd_take_replay(char *name, int cap) {
    if (!__atomic_load_n(&s_replay_set, __ATOMIC_ACQUIRE)) return 0;
    snprintf(name, (size_t)cap, "%s", s_replay);
    __atomic_store_n(&s_replay_set, false, __ATOMIC_RELEASE);
    return 1;
}
