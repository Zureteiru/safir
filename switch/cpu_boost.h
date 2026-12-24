/*
 * switch/cpu_boost.h
 *
 * Raises the CPU clock while a scan computes, then puts the old rate back. 1,785 MHz is the
 * rate of the system's own "boost mode" (games use it while they load), so it is inside
 * Nintendo's limits, docked or handheld. The GPU and the memory clock are not touched.
 */
#ifndef SAFIR_CPU_BOOST_H
#define SAFIR_CPU_BOOST_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Call at the start of every heavy stage: sys-clk puts its own rate back at each poll (about
 * 300 ms) when the game has a profile, so one raise at the start would not last. Never lowers a
 * rate. Does nothing (and stays off) when the clock service refuses. */
void cpu_boost_raise(void);
/* The rate from before the first raise, unless something else changed the clock meanwhile. */
void cpu_boost_restore(void);
/* For the log: the rate before the first raise and the rate now, in MHz (0: unknown). */
void cpu_boost_rates(unsigned *before_mhz, unsigned *now_mhz);

#ifdef __cplusplus
}
#endif

#endif /* SAFIR_CPU_BOOST_H */
