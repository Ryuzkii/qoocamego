#ifndef EGOMOD_FOCUS_MOD_H
#define EGOMOD_FOCUS_MOD_H

#include "sstar_abi.h"

/* Initialize all stepless manual focus hooks in eagle. */
int focus_mod_init(const egomod_cfg_t *cfg);

/* Returns 1 if FocusWidget panel is currently open / active. */
int focus_mod_is_panel_open(void);

/* Returns current focus distance in mm (80..5000). */
int focus_mod_get_current_mm(void);

#endif /* EGOMOD_FOCUS_MOD_H */
