#ifndef SAFIR_GAMES_INI_H
#define SAFIR_GAMES_INI_H

#include <stdint.h>
#include <stdbool.h>
#include "safir_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SAFIR_GAMES_INI_DEFAULT_PATH "sdmc:/config/safir/games.ini"

/**
 * Loads the saved dialogue box rectangle for a given Switch TitleID.
 * Returns true if a valid section and coordinates were found, false otherwise.
 * If false, caller falls back to safir_default_dialogue_rect().
 */
bool safir_games_ini_load(const char *ini_path, uint64_t title_id, SafirRect *out_rect);

/**
 * Saves or updates the dialogue box rectangle for a given Switch TitleID in the INI file.
 * Creates parent directory if possible and updates the section in-place or appends it.
 * Zero dynamic heap allocations.
 */
bool safir_games_ini_save(const char *ini_path, uint64_t title_id, SafirRect rect);

/* Where a game's section comes from: the user, the automatic textbox ("textbox=auto"), or the user
 * who does not want an automatic textbox in this game ("textbox=off", no rectangle). */
enum { SAFIR_REGION_HAND = 0, SAFIR_REGION_AUTO, SAFIR_REGION_OFF };
/** As safir_games_ini_load / _save; *kind (may be NULL) also when it returns false. */
bool safir_games_ini_load_kind(const char *ini_path, uint64_t title_id, SafirRect *out_rect, int *kind);
bool safir_games_ini_save_kind(const char *ini_path, uint64_t title_id, SafirRect rect, int kind);

/** Removes the TitleID's section (the game goes back to full-screen scans). */
bool safir_games_ini_remove(const char *ini_path, uint64_t title_id);

#ifdef __cplusplus
}
#endif

#endif /* SAFIR_GAMES_INI_H */
