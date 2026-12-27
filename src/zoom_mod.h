#ifndef EGOMOD_ZOOM_MOD_H
#define EGOMOD_ZOOM_MOD_H

#include "sstar_abi.h"

/* Initialize pinch-to-zoom & pan engine in eagle (shooting preview + album playback). */
int zoom_mod_init(const egomod_cfg_t *cfg);

/* Query current zoom state (1.0 = unzoomed). */
float zoom_mod_get_zoom(void);

/*
 * Return the latest raw 1600px physical touch X coordinate normalized to [0.0, 1.0]
 * (in landscape screen space, matching Qt 0..320 logical X = nx * 320.0).
 */
int zoom_mod_get_last_touch_nx(double *out_nx);

#endif /* EGOMOD_ZOOM_MOD_H */
