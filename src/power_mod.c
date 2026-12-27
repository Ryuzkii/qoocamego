#define _GNU_SOURCE
#include "power_mod.h"
#include "thumb_hook.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define EAGLE_LOG "/tmp/egomod_eagle.log"

/*
 * Binary-verified fixed virtual addresses in eagle (update_v3.0.17.ego).
 *
 * The stock 500 ms timers account for almost all idle user-space CPU in the
 * Qt main thread:
 *   - EagleApplicationImpPrivate::init() checks the RTC range every 500 ms.
 *   - CameraDeviceModuleService::startScan() polls battery/storage every
 *     500 ms. Each response reaches TopBarPrivate::setBatteryInfo(), which
 *     rebuilds QStrings, calls setProperty(), and unconditionally invokes
 *     QWidget::update() (about 50-65 ms per wakeup on the 800 MHz A7).
 *
 * Refactoring here keeps all status updates functional, but runs the RTC
 * guard once a minute, polls battery/storage every 2 s, and drops identical
 * top-bar battery updates before they reach the expensive Qt repaint path.
 */
#define ADDR_DATE_SLOT_IMPL        0x00521740u
#define ADDR_DEVICE_START_SCAN     0x003acb48u
#define ADDR_TOPBAR_BATTERY_SLOT   0x004d16b0u
#define FN_QTIMER_SET_INTERVAL     ((void (*)(void *, int))0x010b6c11u)

/* Offsets into CameraDeviceModuleService private object and QTimer object. */
#define DEVICE_PRIVATE_OFF        16u
#define DEVICE_SCAN_TIMER_OFF     84u

/*
 * BatteryParam is 32 bytes. TopBarPrivate::setBatteryInfo() only consumes:
 *   +0   state/enum       (r1, selects the display branch)
 *   +8   charging state   (r3, chooses charge/flash/normal)
 *   +20  capacity percent ([sp,#160], converted to 0..9 icon decile)
 *   +24  value            ([sp,#164])
 *   +28  float temperature([sp,#168], LED protection threshold)
 * Other fields (e.g. voltage/current) do not affect this widget.
 */
static const unsigned int g_battery_key_offsets[] = { 0u, 8u, 20u, 24u, 28u };
#define BATTERY_KEY_WORDS (sizeof(g_battery_key_offsets) / sizeof(g_battery_key_offsets[0]))
#define BATTERY_FORCE_REFRESH_MS 30000ULL

typedef int (*qslot_impl_fn_t)(int, void *, void *, void **, bool *);
typedef void (*start_scan_fn_t)(void *);

static thumb_hook_t   g_hk_date_slot;
static thumb_hook_t   g_hk_start_scan;
static thumb_hook_t   g_hk_topbar_battery;

static int            g_cfg_date_check_ms = 60000;
static int            g_cfg_battery_poll_ms = 2000;
static int            g_cfg_battery_dedupe = 1;
static int            g_cfg_debug_log = 0;

static uint64_t       g_date_last_ms = 0;

static pthread_mutex_t g_battery_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint32_t       g_battery_key[BATTERY_KEY_WORDS];
static void          *g_battery_topbar = NULL;
static uint64_t       g_battery_last_ms = 0;
static uint64_t       g_battery_skipped = 0;

static int hooked_date_slot_impl(int which, void *slot, void *receiver,
                                 void **args, bool *ret) {
    qslot_impl_fn_t orig = (qslot_impl_fn_t)g_hk_date_slot.trampoline;
    if (which == 1 && g_cfg_date_check_ms > 500) {
        uint64_t now = egomod_now_ms();
        if (g_date_last_ms &&
            (now - g_date_last_ms) < (uint64_t)g_cfg_date_check_ms) {
            return 0;
        }
        g_date_last_ms = now;
    }
    return orig ? orig(which, slot, receiver, args, ret) : 0;
}

static void hooked_start_scan(void *self) {
    start_scan_fn_t orig = (start_scan_fn_t)g_hk_start_scan.trampoline;
    if (orig) orig(self);

    if (!self || g_cfg_battery_poll_ms <= 500) return;
    void *priv = *(void **)((char *)self + DEVICE_PRIVATE_OFF);
    if (!priv) return;

    /* QTimer::setInterval() on an active timer restarts it with the new period. */
    void *timer = (char *)priv + DEVICE_SCAN_TIMER_OFF;
    FN_QTIMER_SET_INTERVAL(timer, g_cfg_battery_poll_ms);
}

static void copy_battery_key(const void *param, uint32_t *key) {
    const unsigned char *p = (const unsigned char *)param;
    for (size_t i = 0; i < BATTERY_KEY_WORDS; ++i) {
        memcpy(&key[i], p + g_battery_key_offsets[i], sizeof(uint32_t));
    }
}

static int hooked_topbar_battery_slot(int which, void *slot, void *receiver,
                                      void **args, bool *ret) {
    qslot_impl_fn_t orig = (qslot_impl_fn_t)g_hk_topbar_battery.trampoline;
    if (!orig) return 0;
    if (which != 1 || !g_cfg_battery_dedupe || !slot || !args) {
        return orig(which, slot, receiver, args, ret);
    }

    void *topbar = *(void **)((char *)slot + 8);
    void *param = args[1];
    if (!topbar || !param) {
        return orig(which, slot, receiver, args, ret);
    }

    uint32_t key[BATTERY_KEY_WORDS];
    copy_battery_key(param, key);
    uint64_t now = egomod_now_ms();

    int skip = 0;
    uint64_t skipped_count = 0;
    pthread_mutex_lock(&g_battery_mtx);
    if (g_battery_topbar == topbar &&
        g_battery_last_ms &&
        (now - g_battery_last_ms) < BATTERY_FORCE_REFRESH_MS &&
        memcmp(key, g_battery_key, sizeof(key)) == 0) {
        skip = 1;
        g_battery_skipped++;
        skipped_count = g_battery_skipped;
    } else {
        memcpy(g_battery_key, key, sizeof(key));
        g_battery_topbar = topbar;
        g_battery_last_ms = now;
        g_battery_skipped = 0;
    }
    pthread_mutex_unlock(&g_battery_mtx);

    if (skip && g_cfg_debug_log &&
        (skipped_count == 1 || (skipped_count % 10) == 0)) {
        egomod_log(EAGLE_LOG, g_cfg_debug_log,
                   "POWER_MOD: skipped unchanged TopBar battery update (count=%llu)",
                   (unsigned long long)skipped_count);
    }
    if (skip) return 0;
    return orig(which, slot, receiver, args, ret);
}

void power_mod_init(const egomod_cfg_t *cfg) {
    if (!cfg) return;
    g_cfg_date_check_ms   = cfg->eagle_date_check_ms;
    g_cfg_battery_poll_ms = cfg->eagle_battery_poll_ms;
    g_cfg_battery_dedupe  = cfg->eagle_battery_dedupe;
    g_cfg_debug_log       = cfg->debug_log;

    int rc = 0;
    rc |= thumb_hook_install(&g_hk_date_slot, ADDR_DATE_SLOT_IMPL,
                             (void *)hooked_date_slot_impl, 1);
    rc |= thumb_hook_install(&g_hk_start_scan, ADDR_DEVICE_START_SCAN,
                             (void *)hooked_start_scan, 1);
    rc |= thumb_hook_install(&g_hk_topbar_battery, ADDR_TOPBAR_BATTERY_SLOT,
                             (void *)hooked_topbar_battery_slot, 1);

    egomod_log(EAGLE_LOG, g_cfg_debug_log,
               "POWER_MOD: hooks rc=%d date=%dms battery_poll=%dms dedupe=%d",
               rc, g_cfg_date_check_ms, g_cfg_battery_poll_ms,
               g_cfg_battery_dedupe);
}
