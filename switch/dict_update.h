#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum { DICT_IDLE, DICT_CHECKING, DICT_FETCHING, DICT_CURRENT, DICT_READY, DICT_FAILED, DICT_CANCELLED };
void dict_update_init(void);
const char *dict_update_path(bool pitch);
uint32_t dict_update_version(void);
void dict_update_start(void);
int dict_update_state(unsigned *percent);
void dict_update_cancel(void);
void dict_update_join(void);
const char *dict_update_error(void);
/* Software update of safir.ovl; shares the worker and the states above with the dictionaries. */
enum { UPDATE_DICT, UPDATE_APP };
int update_job(void);                /* which update the states above belong to */
void app_update_start(void);
uint32_t app_update_latest(void);    /* the version the last check found, 0 before one */
const char *app_update_tag(void);    /* "SAFIR_APP_VERSION=..." */
bool dict_use_bundled(void);
#ifdef __cplusplus
}
#endif
