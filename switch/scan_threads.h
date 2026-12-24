/*
 * switch/scan_threads.h
 *
 * Runs the OCR network's lines on more than one CPU core (safir_ocr_vocr_set_runner). The helper
 * threads exist only while a scan the user asked for is running.
 */
#ifndef SAFIR_SCAN_THREADS_H
#define SAFIR_SCAN_THREADS_H

#include "safir_ocr.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAFIR_SCAN_WORKERS 3 /* the overlay's core 3 plus cores 1 and 2 */

/* A SafirOcrRunner. Items a helper cannot take (no memory for a thread) run on the caller. */
void scan_threads_run(SafirOcrItem item, void *user, int count, int workers);

#ifdef __cplusplus
}
#endif

#endif /* SAFIR_SCAN_THREADS_H */
