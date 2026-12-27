#include "egomod_config.h"
#include "focus_mod.h"
#include "zoom_mod.h"
#include "video_mod.h"
#include "power_mod.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define EAGLE_LOG "/tmp/egomod_eagle.log"
#define CFG_PATH  "/data/egomod.conf"

static int is_eagle_process(void) {
    char exe[256];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0) return 0;
    exe[n] = '\0';
    const char *base = strrchr(exe, '/');
    base = base ? (base + 1) : exe;
    return (strcmp(base, "eagle") == 0);
}

__attribute__((constructor))
static void egomod_eagle_init(void) {
    if (!is_eagle_process()) {
        return; /* Safe guard if LD_PRELOAD is inherited by child shells/utilities */
    }

    egomod_cfg_t cfg;
    egomod_cfg_load(&cfg, CFG_PATH);

    egomod_log(EAGLE_LOG, cfg.debug_log,
               "=== libegomod_eagle loaded (pid=%d) ===", (int)getpid());

    focus_mod_init(&cfg);
    zoom_mod_init(&cfg);
    video_mod_init(&cfg);
    power_mod_init(&cfg);
}
