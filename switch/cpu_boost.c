/*
 * switch/cpu_boost.c
 *
 * See cpu_boost.h. The same calls as sys-clk (sysmodule/src/board.cpp): clkrst from HOS 8.0.0,
 * pcv before. The service is open only between raise and restore. All calls come from the
 * thread that holds the scan state.
 */
#include "cpu_boost.h"

#include <switch.h>

#define BOOST_HZ 1785000000u

static bool s_open = false, s_failed = false;
static ClkrstSession s_session;
static u32 s_before = 0; /* rate before the first raise; 0: nothing raised */

static bool uses_clkrst(void) { return hosversionAtLeast(8, 0, 0); }

static bool service_open(void) {
    if (s_open) return true;
    if (s_failed) return false;
    Result rc = smInitialize(); /* libtesla closes its sm session after initServices */
    if (R_SUCCEEDED(rc)) {
        rc = uses_clkrst() ? clkrstInitialize() : pcvInitialize();
        smExit();
    }
    if (R_SUCCEEDED(rc) && uses_clkrst()) {
        rc = clkrstOpenSession(&s_session, PcvModuleId_CpuBus, 3);
        if (R_FAILED(rc)) clkrstExit();
    }
    s_open = R_SUCCEEDED(rc);
    s_failed = !s_open;
    return s_open;
}

static void service_close(void) {
    if (!s_open) return;
    if (uses_clkrst()) {
        clkrstCloseSession(&s_session);
        clkrstExit();
    } else {
        pcvExit();
    }
    s_open = false;
}

static u32 rate_get(void) {
    u32 hz = 0;
    const Result rc = uses_clkrst() ? clkrstGetClockRate(&s_session, &hz) : pcvGetClockRate(PcvModule_CpuBus, &hz);
    return R_SUCCEEDED(rc) ? hz : 0;
}

static bool rate_set(u32 hz) {
    return R_SUCCEEDED(uses_clkrst() ? clkrstSetClockRate(&s_session, hz) : pcvSetClockRate(PcvModule_CpuBus, hz));
}

void cpu_boost_raise(void) {
    if (!service_open()) return;
    const u32 now = rate_get();
    if (now == 0 || now >= BOOST_HZ) return;
    if (s_before == 0) s_before = now;
    if (!rate_set(BOOST_HZ)) {
        s_failed = true; /* do not try again at every scan */
        cpu_boost_restore();
    }
}

void cpu_boost_restore(void) {
    if (s_open && s_before != 0 && rate_get() == BOOST_HZ) rate_set(s_before);
    s_before = 0;
    service_close();
}

void cpu_boost_rates(unsigned *before_mhz, unsigned *now_mhz) {
    const u32 now = s_open ? rate_get() : 0;
    *now_mhz = now / 1000000u;
    *before_mhz = (s_before ? s_before : now) / 1000000u;
}
