#ifndef EGOMOD_CONFIG_H
#define EGOMOD_CONFIG_H

#include "sstar_abi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>

static inline void egomod_cfg_defaults(egomod_cfg_t *c) {
    c->enable_stepless_focus = 1;
    c->focus_min_mm          = 80;
    c->focus_max_mm          = 5000;
    c->enable_preview_zoom   = 1;
    c->enable_album_zoom     = 1;
    c->preview_max_zoom      = 4.0f;
    c->album_max_zoom        = 8.0f;
    c->preview_zoom_backend  = 0; /* auto: Scl0(0,0,1) SetOutputPortParam, fallback MI_DISP_SetZoomInWindow */
    c->touch_swap_xy         = 1; /* rotate=270 swaps X/Y */
    c->touch_inv_x           = 1; /* matches :rotate=270:invertx (lx = 1 - ry) */
    c->touch_inv_y           = 1; /* matches :rotate=270:invertx (ly = 1 - rx) */
    c->pan_inv_x             = 0;
    c->pan_inv_y             = 0;
    c->enable_imu_sleep      = 1;
    c->enable_audio_sleep    = 1;
    c->enable_sensor_idle    = 1;
    c->idle_timeout_sec      = 8;
    c->idle_preview_fps      = 30;
    c->enable_album_snr_off  = 0;
    c->enable_idle_cpu_cap   = 0;
    c->enable_idle_dim       = 1;
    c->idle_dim_sec          = 15;
    c->idle_dim_pct          = 40;
    c->enable_cpu_dvfs       = 1;
    c->cpu_min_khz           = 400000;
    c->cpu_max_khz           = 800000;
    c->enable_sys_cleanup    = 1;
    c->unload_unused_wifi    = 0;
    c->eagle_date_check_ms   = 60000;
    c->eagle_battery_poll_ms = 2000;
    c->eagle_battery_dedupe  = 1;
    c->debug_log             = 0;
}

static inline void egomod_cfg_load(egomod_cfg_t *c, const char *path) {
    egomod_cfg_defaults(c);
    FILE *fp = fopen(path, "r");
    if (!fp) return;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || *p == '\r' || *p == '\0') continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = p;
        char *val = eq + 1;
        /* trim key trailing spaces */
        char *ke = eq - 1;
        while (ke >= key && (*ke == ' ' || *ke == '\t')) *ke-- = '\0';
        while (*val == ' ' || *val == '\t') val++;

        if (strcmp(key, "enable_stepless_focus") == 0) c->enable_stepless_focus = atoi(val);
        else if (strcmp(key, "focus_min_mm") == 0)     c->focus_min_mm = atoi(val);
        else if (strcmp(key, "focus_max_mm") == 0)     c->focus_max_mm = atoi(val);
        else if (strcmp(key, "enable_preview_zoom") == 0) c->enable_preview_zoom = atoi(val);
        else if (strcmp(key, "enable_album_zoom") == 0)   c->enable_album_zoom = atoi(val);
        else if (strcmp(key, "preview_max_zoom") == 0)    c->preview_max_zoom = (float)atof(val);
        else if (strcmp(key, "album_max_zoom") == 0)      c->album_max_zoom = (float)atof(val);
        else if (strcmp(key, "preview_zoom_backend") == 0) c->preview_zoom_backend = atoi(val);
        else if (strcmp(key, "touch_swap_xy") == 0)    c->touch_swap_xy = atoi(val);
        else if (strcmp(key, "touch_inv_x") == 0)      c->touch_inv_x = atoi(val);
        else if (strcmp(key, "touch_inv_y") == 0)      c->touch_inv_y = atoi(val);
        else if (strcmp(key, "pan_inv_x") == 0)        c->pan_inv_x = atoi(val);
        else if (strcmp(key, "pan_inv_y") == 0)        c->pan_inv_y = atoi(val);
        else if (strcmp(key, "enable_imu_sleep") == 0)   c->enable_imu_sleep = atoi(val);
        else if (strcmp(key, "enable_audio_sleep") == 0) c->enable_audio_sleep = atoi(val);
        else if (strcmp(key, "enable_sensor_idle") == 0) c->enable_sensor_idle = atoi(val);
        else if (strcmp(key, "idle_timeout_sec") == 0)     c->idle_timeout_sec = atoi(val);
        else if (strcmp(key, "idle_preview_fps") == 0)     c->idle_preview_fps = atoi(val);
        else if (strcmp(key, "enable_album_snr_off") == 0) c->enable_album_snr_off = atoi(val);
        else if (strcmp(key, "enable_idle_cpu_cap") == 0)  c->enable_idle_cpu_cap = atoi(val);
        else if (strcmp(key, "enable_idle_dim") == 0)      c->enable_idle_dim = atoi(val);
        else if (strcmp(key, "idle_dim_sec") == 0)         c->idle_dim_sec = atoi(val);
        else if (strcmp(key, "idle_dim_pct") == 0)         c->idle_dim_pct = atoi(val);
        else if (strcmp(key, "enable_cpu_dvfs") == 0)      c->enable_cpu_dvfs = atoi(val);
        else if (strcmp(key, "cpu_min_khz") == 0)        c->cpu_min_khz = atoi(val);
        else if (strcmp(key, "cpu_max_khz") == 0)        c->cpu_max_khz = atoi(val);
        else if (strcmp(key, "enable_sys_cleanup") == 0) c->enable_sys_cleanup = atoi(val);
        else if (strcmp(key, "unload_unused_wifi") == 0) c->unload_unused_wifi = atoi(val);
        else if (strcmp(key, "eagle_date_check_ms") == 0) c->eagle_date_check_ms = atoi(val);
        else if (strcmp(key, "eagle_battery_poll_ms") == 0) c->eagle_battery_poll_ms = atoi(val);
        else if (strcmp(key, "eagle_battery_dedupe") == 0) c->eagle_battery_dedupe = atoi(val);
        else if (strcmp(key, "debug_log") == 0)        c->debug_log = atoi(val);
    }
    fclose(fp);
    if (c->focus_min_mm < 80) c->focus_min_mm = 80;
    if (c->focus_max_mm < c->focus_min_mm + 100) c->focus_max_mm = 5000;
    if (c->preview_max_zoom < 1.5f) c->preview_max_zoom = 1.5f;
    if (c->album_max_zoom < 1.5f) c->album_max_zoom = 1.5f;
    if (c->idle_timeout_sec < 3) c->idle_timeout_sec = 3;
    if (c->idle_preview_fps < 3) c->idle_preview_fps = 3;
    if (c->idle_preview_fps > 30) c->idle_preview_fps = 30;
    if (c->idle_dim_sec < 5) c->idle_dim_sec = 5;
    if (c->idle_dim_pct < 10) c->idle_dim_pct = 10;
    if (c->idle_dim_pct > 90) c->idle_dim_pct = 90;
    if (c->eagle_date_check_ms < 500) c->eagle_date_check_ms = 500;
    if (c->eagle_date_check_ms > 3600000) c->eagle_date_check_ms = 3600000;
    if (c->eagle_battery_poll_ms < 500) c->eagle_battery_poll_ms = 500;
    if (c->eagle_battery_poll_ms > 60000) c->eagle_battery_poll_ms = 60000;
    c->eagle_battery_dedupe = c->eagle_battery_dedupe ? 1 : 0;
}

static inline void egomod_log(const char *logpath, int enabled, const char *fmt, ...) {
    if (!enabled) return;
    FILE *fp = fopen(logpath, "a");
    if (!fp) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    fprintf(fp, "[%ld.%03ld] ", (long)ts.tv_sec, ts.tv_nsec / 1000000L);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(fp, fmt, ap);
    va_end(ap);
    fprintf(fp, "\n");
    fclose(fp);
}

static inline uint64_t egomod_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

#endif /* EGOMOD_CONFIG_H */
