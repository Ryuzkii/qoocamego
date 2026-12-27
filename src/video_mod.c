#define _GNU_SOURCE
#include "video_mod.h"
#include "thumb_hook.h"
#include "egomod_config.h"

#include <dlfcn.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>

#define EAGLE_LOG       "/tmp/egomod_eagle.log"
#define VIDEO_MENU_TAG  99
#define VIDEO_PAGE_ID   26  /* Unused stock createPage slot; no existing menu binds it */

/* Binary-verified fixed virtual addresses in eagle (ET_EXEC, update_v3.0.17.ego) */
#define ADDR_SETTING_MAIN_PRIV_INIT   0x0048c5dcu
#define ADDR_SETTING_MAIN_ENTER       0x0048d1a8u
#define ADDR_SETTING_CREATE_PAGE      0x00491390u
#define ADDR_CREATE_PAGE_TBH          0x004913aeu
#define ADDR_AUTOPLAY_PAGE_CTOR       0x0049feb4u
#define ADDR_PAGEMAP_INSERT           0x00491260u
#define ADDR_CELL_MOUSE_RELEASE       0x0078f224u

#define CREATE_PAGE_SLOT26_ORIG       0x01efu  /* Original no-op epilogue */
#define CREATE_PAGE_SLOT27_AUTOPLAY   0x01f2u  /* SettingAutoPlayingPage shell */

#define FN_QSTR_CTOR_UTF8             ((void (*)(void *, const char *))(0x00385f68u | 1u))
#define FN_QSTR_DTOR                  ((void (*)(void *))(0x00385714u | 1u))
#define FN_MENU_CELL_CTOR             ((void (*)(void *, void *, void *, void *, void *, int))(0x0078f7e4u | 1u))
#define FN_MENU_CELL_SET_MENU_STR     ((void (*)(void *, void *))(0x0078f9d4u | 1u))
#define FN_ABSTRACT_PAGE_CTOR         ((void (*)(void *, void *))(0x0078d98cu | 1u))
#define FN_CHECK_CELL_CTOR            ((void (*)(void *, void *, void *, int))(0x0078e50cu | 1u))
#define FN_CHECK_CELL_SET_CHECKED     ((void (*)(void *, int))(0x0078e4ecu | 1u))

typedef void (*fn_void_ptr_t)(void *self);
typedef void (*fn_create_page_t)(void *priv, int page_id);
typedef void (*fn_page_ctor_t)(void *self, void *parent);
typedef void *(*fn_pagemap_insert_t)(void *map, const int *key, const void *val);
typedef void (*fn_mouse_release_t)(void *self, void *ev);
typedef void (*fn_add_item_t)(void *page, int tag, void *cell);

typedef struct {
    int   page_id;
    void *title_qstr;
    void *page_ptr;
    void *scroll_area;
} setting_page_data_t; /* 16 bytes, matches SettingWidgetPrivate::createPage */

static egomod_cfg_t g_vcfg;
static thumb_hook_t g_hk_main_init;
static thumb_hook_t g_hk_main_enter;
static thumb_hook_t g_hk_create_page;
static thumb_hook_t g_hk_autoplay_ctor;
static thumb_hook_t g_hk_pagemap_insert;
static thumb_hook_t g_hk_mouse_release;

static int   g_video_preset       = 0;
static int   g_hijack_autoplay_ctor = 0;
static int   g_create_video_page  = 0;
static int   g_video_dispatch_ready = 0;
static void *g_video_cell         = NULL;
static void *g_video_page         = NULL;
static void *g_check_cells[EGOMOD_VIDEO_PRESET_COUNT];

static int load_video_preset(void) {
    FILE *fp = fopen(EGOMOD_VIDEO_CFG_PATH, "r");
    if (!fp) return 0;
    int v = 0;
    if (fscanf(fp, "%d", &v) != 1) v = 0;
    fclose(fp);
    if (v < 0 || v >= EGOMOD_VIDEO_PRESET_COUNT) v = 0;
    return v;
}

static void save_video_preset(int preset) {
    FILE *fp = fopen(EGOMOD_VIDEO_CFG_PATH, "w");
    if (!fp) return;
    fprintf(fp, "%d\n", preset);
    fclose(fp);
}

static void send_video_preset_ipc(int preset) {
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t nlen = strlen(EGOMOD_ZOOM_SOCK_NAME);
    addr.sun_path[0] = '\0';
    memcpy(addr.sun_path + 1, EGOMOD_ZOOM_SOCK_NAME, nlen);
    socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nlen);

    egomod_zoom_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.magic = EGOMOD_ZOOM_MAGIC;
    msg.zoom  = (float)preset;
    msg.flags = EGOMOD_FLAG_VIDEO_CFG;

    (void)sendto(fd, &msg, sizeof(msg), MSG_DONTWAIT,
                 (const struct sockaddr *)&addr, alen);
    close(fd);
}

static void update_video_cell_label(void) {
    if (!g_video_cell) return;
    const char *lbl = g_egomod_video_presets[g_video_preset].label;
    void *qval = NULL;
    FN_QSTR_CTOR_UTF8(&qval, lbl);
    FN_MENU_CELL_SET_MENU_STR(g_video_cell, &qval);
    FN_QSTR_DTOR(&qval);
}

static void update_check_cells_state(void) {
    for (int i = 0; i < EGOMOD_VIDEO_PRESET_COUNT; ++i) {
        if (g_check_cells[i]) {
            FN_CHECK_CELL_SET_CHECKED(g_check_cells[i], (i == g_video_preset) ? 1 : 0);
        }
    }
}

static void hooked_main_priv_init(void *priv) {
    fn_void_ptr_t orig = (fn_void_ptr_t)g_hk_main_init.trampoline;
    if (orig) orig(priv);
    if (!g_video_dispatch_ready || !priv) return;

    void *main_page = *(void **)priv;
    if (!main_page) return;

    void *(*op_new)(size_t) = (void *(*)(size_t))dlsym(RTLD_DEFAULT, "_Znwj");
    if (!op_new) return;

    void *cell = op_new(0x30u);
    if (!cell) return;

    void *qicon = NULL, *qtitle = NULL, *qval = NULL;
    FN_QSTR_CTOR_UTF8(&qicon, "");
    FN_QSTR_CTOR_UTF8(&qtitle, "录像模式");
    FN_QSTR_CTOR_UTF8(&qval, g_egomod_video_presets[g_video_preset].label);

    /* bindPage = VIDEO_PAGE_ID -> native QScrollArea & QStackedWidget submenu */
    FN_MENU_CELL_CTOR(cell, main_page, &qicon, &qtitle, &qval, VIDEO_PAGE_ID);

    void **vtable = *(void ***)main_page;
    fn_add_item_t add_item = (fn_add_item_t)vtable[0xd0 / sizeof(void *)];
    if (add_item) {
        add_item(main_page, VIDEO_MENU_TAG, cell);
        g_video_cell = cell;
        egomod_log(EAGLE_LOG, g_vcfg.debug_log,
                   "VIDEO_MOD: injected Settings menu item (tag=%d, page=%d, preset=%d '%s')",
                   VIDEO_MENU_TAG, VIDEO_PAGE_ID, g_video_preset, g_egomod_video_presets[g_video_preset].label);
    }

    FN_QSTR_DTOR(&qval);
    FN_QSTR_DTOR(&qtitle);
    FN_QSTR_DTOR(&qicon);
}

static void hooked_main_enter(void *main_page) {
    fn_void_ptr_t orig = (fn_void_ptr_t)g_hk_main_enter.trampoline;
    if (orig) orig(main_page);
    update_video_cell_label();
}

static void hooked_autoplay_ctor(void *self, void *parent) {
    if (g_hijack_autoplay_ctor && self) {
        memset(self, 0, 0x40u);
        FN_ABSTRACT_PAGE_CTOR(self, parent);

        void *(*op_new)(size_t) = (void *(*)(size_t))dlsym(RTLD_DEFAULT, "_Znwj");
        void **vtable = *(void ***)self;
        fn_add_item_t add_item = (fn_add_item_t)vtable[0xd0 / sizeof(void *)];
        if (op_new && add_item) {
            for (int i = 0; i < EGOMOD_VIDEO_PRESET_COUNT; ++i) {
                void *ccell = op_new(0x38u);
                if (!ccell) continue;
                void *qtxt = NULL;
                FN_QSTR_CTOR_UTF8(&qtxt, g_egomod_video_presets[i].detail);
                FN_CHECK_CELL_CTOR(ccell, self, &qtxt, (i == g_video_preset) ? 1 : 0);
                FN_QSTR_DTOR(&qtxt);
                FN_CHECK_CELL_SET_CHECKED(ccell, (i == g_video_preset) ? 1 : 0);
                add_item(self, 200 + i, ccell);
                g_check_cells[i] = ccell;
            }
        }
        g_video_page = self;
        egomod_log(EAGLE_LOG, g_vcfg.debug_log,
                   "VIDEO_MOD: built native radio submenu page=%p (%d presets)",
                   self, EGOMOD_VIDEO_PRESET_COUNT);
        return;
    }
    fn_page_ctor_t orig = (fn_page_ctor_t)g_hk_autoplay_ctor.trampoline;
    if (orig) orig(self, parent);
}

static void *hooked_pagemap_insert(void *map, const int *key, const void *val) {
    fn_pagemap_insert_t orig = (fn_pagemap_insert_t)g_hk_pagemap_insert.trampoline;
    if (g_create_video_page && key && *key == VIDEO_PAGE_ID && val) {
        setting_page_data_t mod = *(const setting_page_data_t *)val;
        mod.page_id = VIDEO_PAGE_ID;
        mod.title_qstr = NULL;
        FN_QSTR_CTOR_UTF8(&mod.title_qstr, "录像模式");
        void *ret = orig ? orig(map, key, &mod) : NULL;
        FN_QSTR_DTOR(&mod.title_qstr);
        return ret;
    }
    return orig ? orig(map, key, val) : NULL;
}

static void hooked_create_page(void *priv, int page_id) {
    fn_create_page_t orig = (fn_create_page_t)g_hk_create_page.trampoline;
    if (g_video_dispatch_ready && page_id == VIDEO_PAGE_ID && orig) {
        /* Slot 26 is patched to execute slot 27's page-framework path. */
        g_create_video_page = 1;
        g_hijack_autoplay_ctor = 1;
        orig(priv, page_id);
        g_hijack_autoplay_ctor = 0;
        g_create_video_page = 0;
        return;
    }
    if (orig) orig(priv, page_id);
}

static void hooked_mouse_release(void *self, void *ev) {
    /* Only trigger on pure tap (m_isMoved at offset +28 == 0), never on list scroll! */
    int hit_idx = -1;
    if (self && *(const uint8_t *)((const uint8_t *)self + 28u) == 0u) {
        for (int i = 0; i < EGOMOD_VIDEO_PRESET_COUNT; ++i) {
            if (g_check_cells[i] == self) {
                hit_idx = i;
                break;
            }
        }
    }

    fn_mouse_release_t orig = (fn_mouse_release_t)g_hk_mouse_release.trampoline;
    if (orig) orig(self, ev);

    if (hit_idx >= 0) {
        g_video_preset = hit_idx;
        save_video_preset(g_video_preset);
        update_check_cells_state();
        update_video_cell_label();
        send_video_preset_ipc(g_video_preset);
        egomod_log(EAGLE_LOG, g_vcfg.debug_log,
                   "VIDEO_MOD: submenu selected preset -> %d (%s)",
                   g_video_preset, g_egomod_video_presets[g_video_preset].detail);
    }
}

static int patch_video_page_dispatch(void) {
    size_t page_sz = (size_t)sysconf(_SC_PAGESIZE);
    if (page_sz < 4096) page_sz = 4096;

    uintptr_t slot_addr = (uintptr_t)ADDR_CREATE_PAGE_TBH + VIDEO_PAGE_ID * 2u;
    uintptr_t page_start = slot_addr & ~(page_sz - 1);
    if (mprotect((void *)page_start, page_sz,
                 PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        return -1;
    }

    volatile uint16_t *slot = (volatile uint16_t *)slot_addr;
    if (*slot != CREATE_PAGE_SLOT26_ORIG) {
        return -2;
    }
    *slot = CREATE_PAGE_SLOT27_AUTOPLAY;
    __builtin___clear_cache((char *)slot_addr, (char *)(slot_addr + 2u));
    return 0;
}

void video_mod_init(const egomod_cfg_t *cfg) {
    if (cfg) g_vcfg = *cfg;
    memset(g_check_cells, 0, sizeof(g_check_cells));
    g_video_preset = load_video_preset();
    send_video_preset_ipc(g_video_preset);

    g_video_dispatch_ready = (patch_video_page_dispatch() == 0);
    if (!g_video_dispatch_ready) {
        egomod_log(EAGLE_LOG, g_vcfg.debug_log,
                   "VIDEO_MOD: failed to enable page slot %d", VIDEO_PAGE_ID);
    }

    thumb_hook_install(&g_hk_main_init,      (uintptr_t)ADDR_SETTING_MAIN_PRIV_INIT, (void *)hooked_main_priv_init, 1);
    thumb_hook_install(&g_hk_main_enter,     (uintptr_t)ADDR_SETTING_MAIN_ENTER,     (void *)hooked_main_enter,     1);
    thumb_hook_install(&g_hk_create_page,    (uintptr_t)ADDR_SETTING_CREATE_PAGE,    (void *)hooked_create_page,    1);
    thumb_hook_install(&g_hk_autoplay_ctor,  (uintptr_t)ADDR_AUTOPLAY_PAGE_CTOR,     (void *)hooked_autoplay_ctor,  1);
    thumb_hook_install(&g_hk_pagemap_insert, (uintptr_t)ADDR_PAGEMAP_INSERT,         (void *)hooked_pagemap_insert, 1);
    thumb_hook_install(&g_hk_mouse_release,  (uintptr_t)ADDR_CELL_MOUSE_RELEASE,     (void *)hooked_mouse_release,  1);
}
