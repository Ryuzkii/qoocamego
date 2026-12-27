#define _GNU_SOURCE
#include "zoom_mod.h"
#include "focus_mod.h"
#include "thumb_hook.h"
#include "egomod_config.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>

#define ZOOM_LOG "/tmp/egomod_eagle.log"

/*
 * Binary-verified fixed virtual addresses in eagle (ET_EXEC, update_v3.0.17.ego).
 */
#define ADDR_PLAYER_CTOR           0x0056c294u
#define ADDR_PLAYER_DEINIT         0x0056bc9cu
#define ADDR_PLAYER_DISPLAYHALF    0x0056b894u
#define ADDR_PLAYER_DISPLAYYUV422  0x0056ba74u
#define ADDR_PLAYER_SCALEBUFDISP   0x0056b620u
#define ADDR_PLAYER_SETDISPRATIO   0x0056c19cu
#define ADDR_PLAYBACK_ONENTER      0x0046ae98u
#define ADDR_PLAYBACK_ONLEAVE      0x0046a394u
#define ADDR_PLAYBACK_SWITCHPAGE   0x00469c50u
#define ADDR_MAINWIN_OCULAR        0x005260b4u

/* Real libc / libmi_scl functions resolved via dlsym(RTLD_NEXT) */
typedef int     (*fn_open_t)(const char *, int, ...);
typedef int     (*fn_open64_t)(const char *, int, ...);
typedef int     (*fn_close_t)(int);
typedef ssize_t (*fn_read_t)(int, void *, size_t);
typedef int32_t (*fn_mi_scl_stretchbuf_t)(const MI_SCL_DirectBuf_t *,
                                          const MI_SYS_WindowRect_t *,
                                          const MI_SCL_DirectBuf_t *,
                                          uint32_t);

static fn_open_t              real_open              = NULL;
static fn_open64_t            real_open64            = NULL;
static fn_close_t             real_close             = NULL;
static fn_read_t              real_read              = NULL;
static fn_mi_scl_stretchbuf_t real_mi_scl_stretchbuf = NULL;

/* Inline hook handles */
static thumb_hook_t hk_player_ctor;
static thumb_hook_t hk_player_deinit;
static thumb_hook_t hk_player_displayhalf;
static thumb_hook_t hk_player_displayyuv422;
static thumb_hook_t hk_player_scalebufdisp;
static thumb_hook_t hk_player_setdispratio;
static thumb_hook_t hk_pb_onenter;
static thumb_hook_t hk_pb_onleave;
static thumb_hook_t hk_pb_switchpage;
static thumb_hook_t hk_mainwin_ocular;

/* Global configuration & shared state */
static egomod_cfg_t     g_cfg;
static pthread_mutex_t  g_zoom_mtx = PTHREAD_MUTEX_INITIALIZER;
static int              g_initialized = 0;

/* App UI mode */
static volatile int g_in_playback        = 0; /* 1 inside PlaybackWidget */
static volatile int g_playback_list_mode = 1; /* 1 = single media view, 0 = icon grid */
static volatile int g_in_ocular          = 0; /* 1 = 3D binocular eyepiece attached */

/* Current zoom & pan state (normalized landscape coordinates 0.0..1.0) */
static float    g_zoom       = 1.0f;
static float    g_pan_x      = 0.5f;
static float    g_pan_y      = 0.5f;
static uint32_t g_ipc_seq    = 0;
static uint64_t g_last_ipc_ms = 0;
static uint64_t g_last_act_ipc_ms = 0;
static int      g_ipc_sock   = -1;

/* Album playback redraw state */
static void                        *g_player_inst      = NULL;
static double                       g_player_ratio     = 1.0;
static int                          g_has_photo        = 0;
static int                          g_has_video        = 0;
static unsigned int                 g_photo_chn        = 0;
static MI_JPD_StreamInfo_raw_t      g_photo_info;
static MI_JPD_DirectOutputBuf_raw_t g_photo_outbuf;
static int                          g_photo_flag       = 0;
static double                       g_photo_ratio      = 1.0;
static uint64_t                     g_last_photo_id    = 0;

static pthread_mutex_t g_redraw_mtx  = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_redraw_cond = PTHREAD_COND_INITIALIZER;
static volatile int    g_redraw_pending = 0;

/* Thread-local marker so MI_SCL_StretchBuf only crops actual playback display calls (not thumbnails) */
static __thread int tls_in_player_display = 0;

/* Touch evdev tracking state */
#define MAX_MT_SLOTS 10

typedef struct {
    int   active;
    int   tracking_id;
    int   raw_x;
    int   raw_y;
    float nx; /* normalized landscape X [0..1] */
    float ny; /* normalized landscape Y [0..1] */
} mt_slot_t;

typedef enum {
    GESTURE_IDLE = 0,
    GESTURE_PINCH,
    GESTURE_PAN_1F,
    GESTURE_PASSTHROUGH_1F
} gesture_state_t;

static int             g_evdev_fd    = -1;
static int             g_abs_min_x   = 0;
static int             g_abs_max_x   = 1440;
static int             g_abs_min_y   = 0;
static int             g_abs_max_y   = 1600;
static int             g_cur_slot    = 0;
static mt_slot_t       g_slots[MAX_MT_SLOTS];
static gesture_state_t g_gstate      = GESTURE_IDLE;

/* Gesture anchor values */
static float    g_pinch_start_dist   = 0.0f;
static float    g_pinch_start_zoom   = 1.0f;
static float    g_pinch_last_mx      = 0.5f;
static float    g_pinch_last_my      = 0.5f;
static float    g_pan_start_nx       = 0.0f;
static float    g_pan_start_ny       = 0.0f;
static float    g_pan_last_nx        = 0.0f;
static float    g_pan_last_ny        = 0.0f;
static int      g_pan_moved          = 0;
static uint64_t g_tap_down_ms        = 0;
static uint64_t g_last_tap_up_ms     = 0;
static float    g_last_tap_nx        = 0.0f;
static float    g_last_tap_ny        = 0.0f;
static int      g_qt_touch_down      = 0; /* whether Qt currently thinks a finger is down */
static int      g_qt_down_slot       = 0; /* which MT slot Qt saw pressed down */

/* Latest 1600px physical touch X (normalized 0.0..1.0) for sub-pixel focus slider precision */
static volatile double   g_last_phys_nx    = 0.5;
static volatile uint64_t g_last_phys_nx_ms = 0;

/* ---- Utility helpers ---- */

static float clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static uint16_t align_down_u16(int v, int a) {
    if (v < 0) v = 0;
    return (uint16_t)((v / a) * a);
}

static int is_album_zoom_eligible(void) {
    return g_cfg.enable_album_zoom && !g_in_ocular && g_in_playback && g_playback_list_mode;
}

static int is_preview_zoom_eligible(void) {
    return g_cfg.enable_preview_zoom && !g_in_ocular && !g_in_playback;
}

static float active_max_zoom(void) {
    return is_album_zoom_eligible() ? g_cfg.album_max_zoom : g_cfg.preview_max_zoom;
}

/* ---- IPC to libegomod_cardv.so for Shooting Live Preview ---- */

static void send_cardv_zoom_locked(int force_send, int force_reset) {
    if (!g_cfg.enable_preview_zoom) return;
    uint64_t now = egomod_now_ms();
    if (!force_send && (now - g_last_ipc_ms) < 28) return;
    g_last_ipc_ms = now;

    if (g_ipc_sock < 0) {
        g_ipc_sock = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (g_ipc_sock < 0) return;
    }

    egomod_zoom_msg_t msg;
    msg.magic = EGOMOD_ZOOM_MAGIC;
    msg.seq   = ++g_ipc_seq;
    msg.zoom  = force_reset ? 1.0f : g_zoom;
    msg.pan_x = force_reset ? 0.5f : g_pan_x;
    msg.pan_y = force_reset ? 0.5f : g_pan_y;
    msg.flags = force_reset ? 1u : 0u;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t nlen = strlen(EGOMOD_ZOOM_SOCK_NAME);
    addr.sun_path[0] = '\0';
    memcpy(addr.sun_path + 1, EGOMOD_ZOOM_SOCK_NAME, nlen);

    socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nlen);
    (void)sendto(g_ipc_sock, &msg, sizeof(msg), MSG_DONTWAIT,
                 (const struct sockaddr *)&addr, alen);
}

static void send_cardv_ctrl(uint32_t flag, float val) {
    pthread_mutex_lock(&g_zoom_mtx);
    if (g_ipc_sock < 0) {
        g_ipc_sock = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (g_ipc_sock < 0) {
            pthread_mutex_unlock(&g_zoom_mtx);
            return;
        }
    }
    egomod_zoom_msg_t msg;
    msg.magic = EGOMOD_ZOOM_MAGIC;
    msg.seq   = ++g_ipc_seq;
    msg.zoom  = val;
    msg.pan_x = 0.5f;
    msg.pan_y = 0.5f;
    msg.flags = flag;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t nlen = strlen(EGOMOD_ZOOM_SOCK_NAME);
    addr.sun_path[0] = '\0';
    memcpy(addr.sun_path + 1, EGOMOD_ZOOM_SOCK_NAME, nlen);
    socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nlen);
    (void)sendto(g_ipc_sock, &msg, sizeof(msg), MSG_DONTWAIT,
                 (const struct sockaddr *)&addr, alen);
    pthread_mutex_unlock(&g_zoom_mtx);
}

static void notify_cardv_touch_activity(void) {
    uint64_t now = egomod_now_ms();
    if ((now - g_last_act_ipc_ms) < 1000) return;
    g_last_act_ipc_ms = now;
    send_cardv_ctrl(EGOMOD_FLAG_USER_ACTIVITY, 1.0f);
}

/* ---- Album Playback Redraw Thread (60fps still-photo & paused-video redraw) ---- */

typedef void (*fn_displayyuv422_t)(unsigned int, MI_JPD_StreamInfo_raw_t *,
                                   MI_JPD_DirectOutputBuf_raw_t *, int, double);
typedef int  (*fn_setdispratio_t)(void *, double);

static void request_album_redraw(void) {
    pthread_mutex_lock(&g_redraw_mtx);
    g_redraw_pending = 1;
    pthread_cond_signal(&g_redraw_cond);
    pthread_mutex_unlock(&g_redraw_mtx);
}

static void *album_redraw_thread(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_redraw_mtx);
        while (!g_redraw_pending) {
            pthread_cond_wait(&g_redraw_cond, &g_redraw_mtx);
        }
        g_redraw_pending = 0;
        pthread_mutex_unlock(&g_redraw_mtx);

        if (!is_album_zoom_eligible()) continue;

        /* Snapshot redraw state under lock */
        pthread_mutex_lock(&g_zoom_mtx);
        int do_photo = g_has_photo;
        int do_video = g_has_video;
        void *player = g_player_inst;
        double pratio = g_player_ratio;
        unsigned int chn = g_photo_chn;
        MI_JPD_StreamInfo_raw_t info = g_photo_info;
        MI_JPD_DirectOutputBuf_raw_t outbuf = g_photo_outbuf;
        int pflag = g_photo_flag;
        double jratio = g_photo_ratio;
        pthread_mutex_unlock(&g_zoom_mtx);

        if (do_photo && hk_player_displayyuv422.trampoline) {
            tls_in_player_display = 1;
            ((fn_displayyuv422_t)hk_player_displayyuv422.trampoline)(
                chn, &info, &outbuf, pflag, jratio);
            tls_in_player_display = 0;
        } else if (do_video && player && hk_player_setdispratio.trampoline) {
            /* For paused videos, setDisplayRatio acquires player's mutex & redraws outputBuf */
            tls_in_player_display = 1;
            ((fn_setdispratio_t)hk_player_setdispratio.trampoline)(player, pratio);
            tls_in_player_display = 0;
        }

        /* Throttle redraws to ~40 Hz max so MI_SCL/MI_DISP stays silky smooth */
        usleep(22000);
    }
    return NULL;
}

static void reset_zoom_all(const char *reason) {
    pthread_mutex_lock(&g_zoom_mtx);
    int was_zoomed = (g_zoom > 1.001f);
    g_zoom  = 1.0f;
    g_pan_x = 0.5f;
    g_pan_y = 0.5f;
    send_cardv_zoom_locked(1, 1);
    pthread_mutex_unlock(&g_zoom_mtx);

    if (was_zoomed) {
        egomod_log(ZOOM_LOG, g_cfg.debug_log, "zoom reset -> 1.0x (%s)", reason ? reason : "");
        if (is_album_zoom_eligible()) {
            request_album_redraw();
        }
    }
}

static void apply_zoom_pan(float new_zoom, float new_px, float new_py, int force_send) {
    float max_z = active_max_zoom();
    new_zoom = clampf(new_zoom, 1.0f, max_z);
    if (new_zoom <= 1.02f) {
        new_zoom = 1.0f;
        new_px   = 0.5f;
        new_py   = 0.5f;
    } else {
        new_px = clampf(new_px, 0.0f, 1.0f);
        new_py = clampf(new_py, 0.0f, 1.0f);
    }

    pthread_mutex_lock(&g_zoom_mtx);
    g_zoom  = new_zoom;
    g_pan_x = new_px;
    g_pan_y = new_py;
    int in_pb = is_album_zoom_eligible();
    int in_pv = is_preview_zoom_eligible();
    if (in_pv) {
        send_cardv_zoom_locked(force_send, new_zoom <= 1.001f);
    }
    pthread_mutex_unlock(&g_zoom_mtx);

    if (in_pb) {
        request_album_redraw();
    }
}

/* ---- MI_SCL_StretchBuf Hook (Album Playback Hardware Crop+Scale) ---- */

int32_t MI_SCL_StretchBuf(const MI_SCL_DirectBuf_t *pstSrcBuf,
                          const MI_SYS_WindowRect_t *pstSrcCrop,
                          const MI_SCL_DirectBuf_t *pstDstBuf,
                          uint32_t eFilterType) {
    if (!real_mi_scl_stretchbuf) {
        real_mi_scl_stretchbuf = (fn_mi_scl_stretchbuf_t)dlsym(RTLD_NEXT, "MI_SCL_StretchBuf");
        if (!real_mi_scl_stretchbuf) return -1;
    }

    if (tls_in_player_display && pstSrcCrop && is_album_zoom_eligible()) {
        pthread_mutex_lock(&g_zoom_mtx);
        float z  = g_zoom;
        float px = g_pan_x;
        float py = g_pan_y;
        pthread_mutex_unlock(&g_zoom_mtx);

        if (z > 1.001f && pstSrcCrop->u16Width >= 64 && pstSrcCrop->u16Height >= 64) {
            int x0 = pstSrcCrop->u16X;
            int y0 = pstSrcCrop->u16Y;
            int w0 = pstSrcCrop->u16Width;
            int h0 = pstSrcCrop->u16Height;

            int cw = align_down_u16((int)((float)w0 / z), 4);
            int ch = align_down_u16((int)((float)h0 / z), 4);
            if (cw < 64) cw = 64;
            if (ch < 64) ch = 64;
            if (cw > w0) cw = w0;
            if (ch > h0) ch = h0;

            float eff_px = g_cfg.pan_inv_x ? (1.0f - px) : px;
            float eff_py = g_cfg.pan_inv_y ? (1.0f - py) : py;

            int max_dx = w0 - cw;
            int max_dy = h0 - ch;
            int dx = align_down_u16((int)(eff_px * (float)max_dx), 2);
            int dy = align_down_u16((int)(eff_py * (float)max_dy), 2);
            if (dx > max_dx) dx = align_down_u16(max_dx, 2);
            if (dy > max_dy) dy = align_down_u16(max_dy, 2);

            MI_SYS_WindowRect_t zoomed;
            zoomed.u16X      = (uint16_t)(x0 + dx);
            zoomed.u16Y      = (uint16_t)(y0 + dy);
            zoomed.u16Width  = (uint16_t)cw;
            zoomed.u16Height = (uint16_t)ch;

            return real_mi_scl_stretchbuf(pstSrcBuf, &zoomed, pstDstBuf, eFilterType);
        }
    }

    return real_mi_scl_stretchbuf(pstSrcBuf, pstSrcCrop, pstDstBuf, eFilterType);
}

/* ---- KSSCameraPlayer & UI Lifecycle Hooks ---- */

typedef void *(*fn_player_ctor_t)(void *self, void *cam);
static void *my_player_ctor(void *self, void *cam) {
    void *ret = ((fn_player_ctor_t)hk_player_ctor.trampoline)(self, cam);
    pthread_mutex_lock(&g_zoom_mtx);
    g_player_inst = self;
    pthread_mutex_unlock(&g_zoom_mtx);
    return ret;
}

typedef int (*fn_player_deinit_t)(void *self);
static int my_player_deinit(void *self) {
    pthread_mutex_lock(&g_zoom_mtx);
    g_has_photo = 0;
    g_has_video = 0;
    pthread_mutex_unlock(&g_zoom_mtx);
    reset_zoom_all("player_deinit");
    return ((fn_player_deinit_t)hk_player_deinit.trampoline)(self);
}

typedef void (*fn_displayhalf_t)(unsigned int, const MI_SCL_DirectBuf_t *, int, int, int, double);
static void my_player_displayhalf(unsigned int chn, const MI_SCL_DirectBuf_t *src,
                                  int dstW, int dstH, int isLeft, double ratio) {
    int prev = tls_in_player_display;
    tls_in_player_display = 1;
    ((fn_displayhalf_t)hk_player_displayhalf.trampoline)(chn, src, dstW, dstH, isLeft, ratio);
    tls_in_player_display = prev;
}

static void my_player_displayyuv422(unsigned int chn, MI_JPD_StreamInfo_raw_t *info,
                                    MI_JPD_DirectOutputBuf_raw_t *outBuf, int flag, double ratio) {
    if (info && outBuf) {
        /* Detect if a brand new photo was decoded by checking stream dims + output buf bytes */
        uint64_t sig = ((uint64_t)info->u32Width << 32) ^ info->u32Height;
        uint32_t w0 = 0, w1 = 0;
        memcpy(&w0, outBuf->raw, 4);
        memcpy(&w1, outBuf->raw + 24, 4);
        sig ^= ((uint64_t)w0 << 16) ^ w1;

        pthread_mutex_lock(&g_zoom_mtx);
        if (g_has_photo && sig != g_last_photo_id && g_zoom > 1.001f) {
            /* New photo displayed: reset zoom cleanly */
            g_zoom  = 1.0f;
            g_pan_x = 0.5f;
            g_pan_y = 0.5f;
        }
        g_last_photo_id = sig;
        g_photo_chn     = chn;
        g_photo_info    = *info;
        g_photo_outbuf  = *outBuf;
        g_photo_flag    = flag;
        g_photo_ratio   = ratio;
        g_has_photo     = 1;
        g_has_video     = 0;
        pthread_mutex_unlock(&g_zoom_mtx);
    }

    int prev = tls_in_player_display;
    tls_in_player_display = 1;
    ((fn_displayyuv422_t)hk_player_displayyuv422.trampoline)(chn, info, outBuf, flag, ratio);
    tls_in_player_display = prev;
}

typedef void (*fn_scalebufdisp_t)(long, const MI_SCL_DirectBuf_t *, int, double, int);
static void my_player_scalebufdisp(long chn, const MI_SCL_DirectBuf_t *src,
                                   int mode, double ratio, int flag) {
    pthread_mutex_lock(&g_zoom_mtx);
    if (!g_has_photo) {
        g_has_video    = 1;
        g_player_ratio = ratio;
    }
    pthread_mutex_unlock(&g_zoom_mtx);

    int prev = tls_in_player_display;
    tls_in_player_display = 1;
    ((fn_scalebufdisp_t)hk_player_scalebufdisp.trampoline)(chn, src, mode, ratio, flag);
    tls_in_player_display = prev;
}

static int my_player_setdispratio(void *self, double ratio) {
    pthread_mutex_lock(&g_zoom_mtx);
    g_player_inst  = self;
    g_player_ratio = ratio;
    pthread_mutex_unlock(&g_zoom_mtx);

    int prev = tls_in_player_display;
    tls_in_player_display = 1;
    int r = ((fn_setdispratio_t)hk_player_setdispratio.trampoline)(self, ratio);
    tls_in_player_display = prev;
    return r;
}

typedef void (*fn_pb_enterleave_t)(void *self, void *cb);
static void my_pb_onenter(void *self, void *cb) {
    g_in_playback = 1;
    g_playback_list_mode = 1;
    reset_zoom_all("playback_enter");
    send_cardv_ctrl(EGOMOD_FLAG_PLAYBACK_STATE, 1.0f);
    egomod_log(ZOOM_LOG, g_cfg.debug_log, "Entered PlaybackWidget");
    ((fn_pb_enterleave_t)hk_pb_onenter.trampoline)(self, cb);
}

static void my_pb_onleave(void *self, void *cb) {
    g_in_playback = 0;
    pthread_mutex_lock(&g_zoom_mtx);
    g_has_photo = 0;
    g_has_video = 0;
    pthread_mutex_unlock(&g_zoom_mtx);
    reset_zoom_all("playback_leave");
    send_cardv_ctrl(EGOMOD_FLAG_PLAYBACK_STATE, 0.0f);
    egomod_log(ZOOM_LOG, g_cfg.debug_log, "Left PlaybackWidget");
    ((fn_pb_enterleave_t)hk_pb_onleave.trampoline)(self, cb);
}

typedef void (*fn_pb_switchpage_t)(void *self, int page, int idx);
static void my_pb_switchpage(void *self, int page, int idx) {
    /* EM_PLAYBACK_PAGE: 0 = list/single view, 1 = icon grid */
    g_playback_list_mode = (page == 0) ? 1 : 0;
    reset_zoom_all("playback_switch_page");
    egomod_log(ZOOM_LOG, g_cfg.debug_log, "Playback switch page=%d idx=%d", page, idx);
    ((fn_pb_switchpage_t)hk_pb_switchpage.trampoline)(self, page, idx);
}

typedef void (*fn_ocular_t)(void *self, int is_ocular);
static void my_mainwin_ocular(void *self, int is_ocular) {
    g_in_ocular = is_ocular ? 1 : 0;
    reset_zoom_all(is_ocular ? "ocular_on" : "ocular_off");
    egomod_log(ZOOM_LOG, g_cfg.debug_log, "Ocular status=%d", g_in_ocular);
    ((fn_ocular_t)hk_mainwin_ocular.trampoline)(self, is_ocular);
}

/* ---- Raw Linux Multi-Touch Evdev Interceptor (/dev/input/event1) ---- */

static void normalize_slot(mt_slot_t *s) {
    float rx = (float)(s->raw_x - g_abs_min_x) / (float)(g_abs_max_x - g_abs_min_x);
    float ry = (float)(s->raw_y - g_abs_min_y) / (float)(g_abs_max_y - g_abs_min_y);
    rx = clampf(rx, 0.0f, 1.0f);
    ry = clampf(ry, 0.0f, 1.0f);

    float lx, ly;
    if (g_cfg.touch_swap_xy) {
        /* Portrait panel (1440x1600) rotated 270 deg -> landscape (1600x1440) */
        lx = g_cfg.touch_inv_x ? (1.0f - ry) : ry;
        ly = g_cfg.touch_inv_y ? (1.0f - rx) : rx;
    } else {
        lx = g_cfg.touch_inv_x ? (1.0f - rx) : rx;
        ly = g_cfg.touch_inv_y ? (1.0f - ry) : ry;
    }
    s->nx = clampf(lx, 0.0f, 1.0f);
    s->ny = clampf(ly, 0.0f, 1.0f);
}

static int count_active_slots(int out_idx[2]) {
    int cnt = 0;
    for (int i = 0; i < MAX_MT_SLOTS; i++) {
        if (g_slots[i].active) {
            if (cnt < 2) out_idx[cnt] = i;
            cnt++;
        }
    }
    return cnt;
}

static int is_in_central_canvas(float nx, float ny) {
    /*
     * Leave top bar (ny < 0.16), bottom bar / focus slider (ny > 0.68 / 0.78),
     * and left/right edge control buttons (nx < 0.12 or nx > 0.86, e.g. focus
     * icon & mode buttons) completely free so UI controls remain single-tap
     * responsive even while zoomed in!
     */
    float bottom_cut = focus_mod_is_panel_open() ? 0.68f : 0.78f;
    return (nx >= 0.12f && nx <= 0.86f && ny >= 0.16f && ny <= bottom_cut);
}

static size_t emit_qt_lift(struct input_event *dst, size_t max_ev, struct timeval tv) {
    if (!g_qt_touch_down || max_ev < 5) return 0;
    g_qt_touch_down = 0;
    size_t n = 0;
    dst[n++] = (struct input_event){ .time = tv, .type = EV_ABS, .code = ABS_MT_SLOT,        .value = g_qt_down_slot };
    dst[n++] = (struct input_event){ .time = tv, .type = EV_ABS, .code = ABS_MT_TRACKING_ID, .value = -1 };
    dst[n++] = (struct input_event){ .time = tv, .type = EV_KEY, .code = BTN_TOUCH,          .value = 0 };
    dst[n++] = (struct input_event){ .time = tv, .type = EV_SYN, .code = SYN_REPORT,         .value = 0 };
    return n;
}

/*
 * Process one complete evdev frame (terminated by SYN_REPORT).
 * Returns number of input_events to forward to Qt (0 = swallowed by gesture engine).
 */
static size_t process_evdev_frame(const struct input_event *frame, size_t fcount,
                                  struct input_event *out, size_t out_cap) {
    struct timeval tv = frame[fcount - 1].time;

    /* Update MT slot table */
    for (size_t i = 0; i < fcount; i++) {
        const struct input_event *ev = &frame[i];
        if (ev->type == EV_ABS) {
            if (ev->code == ABS_MT_SLOT) {
                if (ev->value >= 0 && ev->value < MAX_MT_SLOTS) {
                    g_cur_slot = ev->value;
                }
            } else if (ev->code == ABS_MT_TRACKING_ID) {
                mt_slot_t *s = &g_slots[g_cur_slot];
                if (ev->value >= 0) {
                    s->active      = 1;
                    s->tracking_id = ev->value;
                } else {
                    s->active      = 0;
                    s->tracking_id = -1;
                }
            } else if (ev->code == ABS_MT_POSITION_X) {
                g_slots[g_cur_slot].raw_x = ev->value;
                normalize_slot(&g_slots[g_cur_slot]);
            } else if (ev->code == ABS_MT_POSITION_Y) {
                g_slots[g_cur_slot].raw_y = ev->value;
                normalize_slot(&g_slots[g_cur_slot]);
            }
        }
    }

    int eligible = is_album_zoom_eligible() || is_preview_zoom_eligible();
    int active_idx[2] = { -1, -1 };
    int n_active = count_active_slots(active_idx);

    if (n_active > 0) {
        notify_cardv_touch_activity();
    }

    if (n_active == 1) {
        mt_slot_t *s = &g_slots[active_idx[0]];
        double rx = (double)(s->raw_x - g_abs_min_x) / (double)(g_abs_max_x - g_abs_min_x);
        double ry = (double)(s->raw_y - g_abs_min_y) / (double)(g_abs_max_y - g_abs_min_y);
        if (rx < 0.0) rx = 0.0; else if (rx > 1.0) rx = 1.0;
        if (ry < 0.0) ry = 0.0; else if (ry > 1.0) ry = 1.0;
        double lx;
        if (g_cfg.touch_swap_xy) {
            lx = g_cfg.touch_inv_x ? (1.0 - ry) : ry;
        } else {
            lx = g_cfg.touch_inv_x ? (1.0 - rx) : rx;
        }
        g_last_phys_nx    = lx;
        g_last_phys_nx_ms = egomod_now_ms();
    }

    if (!eligible) {
        g_gstate = GESTURE_IDLE;
        if (n_active > 0) g_qt_touch_down = 1;
        else g_qt_touch_down = 0;
        size_t cp = fcount < out_cap ? fcount : out_cap;
        memcpy(out, frame, cp * sizeof(struct input_event));
        return cp;
    }

    /* ---- 2+ Fingers: PINCH-TO-ZOOM + TWO-FINGER PAN ---- */
    if (n_active >= 2) {
        mt_slot_t *s0 = &g_slots[active_idx[0]];
        mt_slot_t *s1 = &g_slots[active_idx[1]];
        float dx = s1->nx - s0->nx;
        float dy = s1->ny - s0->ny;
        float dist = sqrtf(dx * dx + dy * dy);
        if (dist < 0.02f) dist = 0.02f;
        float mx = 0.5f * (s0->nx + s1->nx);
        float my = 0.5f * (s0->ny + s1->ny);

        if (g_gstate != GESTURE_PINCH) {
            g_gstate           = GESTURE_PINCH;
            g_pinch_start_dist = dist;
            pthread_mutex_lock(&g_zoom_mtx);
            g_pinch_start_zoom = g_zoom;
            pthread_mutex_unlock(&g_zoom_mtx);
            g_pinch_last_mx    = mx;
            g_pinch_last_my    = my;
            egomod_log(ZOOM_LOG, g_cfg.debug_log,
                       "Pinch START (%s) z=%.2f d=%.3f",
                       is_album_zoom_eligible() ? "album" : "preview",
                       g_pinch_start_zoom, dist);
            /* Cancel any single-finger press Qt already saw */
            return emit_qt_lift(out, out_cap, tv);
        }

        float scale = dist / g_pinch_start_dist;
        float new_z = g_pinch_start_zoom * scale;

        float dmx = mx - g_pinch_last_mx;
        float dmy = my - g_pinch_last_my;
        g_pinch_last_mx = mx;
        g_pinch_last_my = my;

        pthread_mutex_lock(&g_zoom_mtx);
        float cur_px = g_pan_x;
        float cur_py = g_pan_y;
        pthread_mutex_unlock(&g_zoom_mtx);

        if (new_z > 1.02f) {
            float pan_gain = 1.0f / (new_z - 1.0f + 0.35f);
            cur_px -= dmx * pan_gain;
            cur_py -= dmy * pan_gain;
        }
        apply_zoom_pan(new_z, cur_px, cur_py, 0);
        return 0; /* Swallow 2-finger events from Qt */
    }

    /* ---- 1 Finger ---- */
    if (n_active == 1) {
        mt_slot_t *s0 = &g_slots[active_idx[0]];

        if (g_gstate == GESTURE_PINCH) {
            /* Stay swallowed until all fingers lift after a pinch */
            return 0;
        }

        pthread_mutex_lock(&g_zoom_mtx);
        float cur_z = g_zoom;
        pthread_mutex_unlock(&g_zoom_mtx);

        if (g_gstate == GESTURE_IDLE) {
            if (cur_z > 1.01f && is_in_central_canvas(s0->nx, s0->ny)) {
                g_gstate       = GESTURE_PAN_1F;
                g_pan_start_nx = s0->nx;
                g_pan_start_ny = s0->ny;
                g_pan_last_nx  = s0->nx;
                g_pan_last_ny  = s0->ny;
                g_pan_moved    = 0;
                g_tap_down_ms  = egomod_now_ms();
                return 0; /* Intercept for pan / double-tap reset */
            } else {
                g_gstate = GESTURE_PASSTHROUGH_1F;
                g_qt_touch_down = 1;
                g_qt_down_slot  = active_idx[0];
                size_t n = 0;
                if (out_cap > 0) {
                    out[n++] = (struct input_event){ .time = tv, .type = EV_ABS, .code = ABS_MT_SLOT, .value = g_qt_down_slot };
                }
                size_t cp = fcount < (out_cap - n) ? fcount : (out_cap - n);
                memcpy(out + n, frame, cp * sizeof(struct input_event));
                return n + cp;
            }
        }

        if (g_gstate == GESTURE_PAN_1F) {
            float dx = s0->nx - g_pan_last_nx;
            float dy = s0->ny - g_pan_last_ny;
            g_pan_last_nx = s0->nx;
            g_pan_last_ny = s0->ny;

            float total_d = fabsf(s0->nx - g_pan_start_nx) + fabsf(s0->ny - g_pan_start_ny);
            if (total_d > 0.015f) g_pan_moved = 1;

            if (g_pan_moved && cur_z > 1.01f) {
                pthread_mutex_lock(&g_zoom_mtx);
                float px = g_pan_x - dx * (1.0f / (cur_z - 1.0f + 0.25f));
                float py = g_pan_y - dy * (1.0f / (cur_z - 1.0f + 0.25f));
                pthread_mutex_unlock(&g_zoom_mtx);
                apply_zoom_pan(cur_z, px, py, 0);
            }
            return 0;
        }

        /* GESTURE_PASSTHROUGH_1F */
        g_qt_touch_down = 1;
        size_t cp = fcount < out_cap ? fcount : out_cap;
        memcpy(out, frame, cp * sizeof(struct input_event));
        return cp;
    }

    /* ---- 0 Fingers (All Lifted) ---- */
    gesture_state_t prev = g_gstate;
    g_gstate = GESTURE_IDLE;

    if (prev == GESTURE_PINCH) {
        /* Send final unthrottled zoom/pan packet */
        pthread_mutex_lock(&g_zoom_mtx);
        float z = g_zoom, px = g_pan_x, py = g_pan_y;
        pthread_mutex_unlock(&g_zoom_mtx);
        apply_zoom_pan(z, px, py, 1);
        egomod_log(ZOOM_LOG, g_cfg.debug_log, "Pinch END z=%.2f pan=(%.2f,%.2f)", z, px, py);
        return 0;
    }

    if (prev == GESTURE_PAN_1F) {
        uint64_t now = egomod_now_ms();
        if (!g_pan_moved && (now - g_tap_down_ms) < 260) {
            /* Check double-tap -> instant 1.0x reset! */
            float d = fabsf(g_pan_start_nx - g_last_tap_nx) + fabsf(g_pan_start_ny - g_last_tap_ny);
            if ((now - g_last_tap_up_ms) < 350 && d < 0.08f) {
                g_last_tap_up_ms = 0;
                reset_zoom_all("double_tap");
            } else {
                g_last_tap_up_ms = now;
                g_last_tap_nx    = g_pan_start_nx;
                g_last_tap_ny    = g_pan_start_ny;
            }
        } else {
            /* Final pan settle */
            pthread_mutex_lock(&g_zoom_mtx);
            float z = g_zoom, px = g_pan_x, py = g_pan_y;
            pthread_mutex_unlock(&g_zoom_mtx);
            apply_zoom_pan(z, px, py, 1);
        }
        return 0;
    }

    g_qt_touch_down = 0;
    size_t cp = fcount < out_cap ? fcount : out_cap;
    memcpy(out, frame, cp * sizeof(struct input_event));
    return cp;
}

static void inspect_evdev_caps(int fd) {
    struct input_absinfo absx, absy;
    if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &absx) == 0 && absx.maximum > absx.minimum) {
        g_abs_min_x = absx.minimum;
        g_abs_max_x = absx.maximum;
    }
    if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &absy) == 0 && absy.maximum > absy.minimum) {
        g_abs_min_y = absy.minimum;
        g_abs_max_y = absy.maximum;
    }
    struct input_absinfo absslot;
    int max_slot = -1;
    if (ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &absslot) == 0) {
        max_slot = absslot.maximum;
    }
    egomod_log(ZOOM_LOG, g_cfg.debug_log,
               "Touch evdev fd=%d X=[%d..%d] Y=[%d..%d] max_mt_slot=%d",
               fd, g_abs_min_x, g_abs_max_x, g_abs_min_y, g_abs_max_y, max_slot);
}

int open(const char *pathname, int flags, ...) {
    if (!real_open) real_open = (fn_open_t)dlsym(RTLD_NEXT, "open");
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    int fd = (flags & O_CREAT) ? real_open(pathname, flags, mode) : real_open(pathname, flags);
    if (fd >= 0 && strcmp(pathname, "/dev/input/event1") == 0) {
        g_evdev_fd = fd;
        memset(g_slots, 0, sizeof(g_slots));
        g_cur_slot = 0;
        g_gstate = GESTURE_IDLE;
        inspect_evdev_caps(fd);
    }
    return fd;
}

int open64(const char *pathname, int flags, ...) {
    if (!real_open64) real_open64 = (fn_open64_t)dlsym(RTLD_NEXT, "open64");
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    int fd = (flags & O_CREAT) ? real_open64(pathname, flags, mode) : real_open64(pathname, flags);
    if (fd >= 0 && strcmp(pathname, "/dev/input/event1") == 0) {
        g_evdev_fd = fd;
        memset(g_slots, 0, sizeof(g_slots));
        g_cur_slot = 0;
        g_gstate = GESTURE_IDLE;
        inspect_evdev_caps(fd);
    }
    return fd;
}

int close(int fd) {
    if (!real_close) real_close = (fn_close_t)dlsym(RTLD_NEXT, "close");
    if (fd >= 0 && fd == g_evdev_fd) {
        g_evdev_fd = -1;
    }
    return real_close(fd);
}

ssize_t read(int fd, void *buf, size_t count) {
    if (!real_read) real_read = (fn_read_t)dlsym(RTLD_NEXT, "read");
    if (!g_initialized || fd < 0 || fd != g_evdev_fd || count < sizeof(struct input_event)) {
        return real_read(fd, buf, count);
    }

    static struct input_event pending_frame[64];
    static size_t pending_cnt = 0;

    struct input_event raw[64];
    size_t max_in = count / sizeof(struct input_event);
    if (max_in > 64) max_in = 64;

    ssize_t nbytes = real_read(fd, raw, max_in * sizeof(struct input_event));
    if (nbytes <= 0) return nbytes;

    size_t nev = (size_t)nbytes / sizeof(struct input_event);
    struct input_event *out = (struct input_event *)buf;
    size_t out_cap = count / sizeof(struct input_event);
    size_t out_cnt = 0;

    for (size_t i = 0; i < nev; i++) {
        if (pending_cnt < 64) {
            pending_frame[pending_cnt++] = raw[i];
        }
        if (raw[i].type == EV_SYN && raw[i].code == SYN_REPORT) {
            if (out_cnt < out_cap) {
                out_cnt += process_evdev_frame(pending_frame, pending_cnt,
                                               out + out_cnt, out_cap - out_cnt);
            }
            pending_cnt = 0;
        }
    }

    if (out_cnt == 0) {
        /* Tell Qt's non-blocking evdev reader there are no events right now */
        errno = EAGAIN;
        return -1;
    }
    return (ssize_t)(out_cnt * sizeof(struct input_event));
}

float zoom_mod_get_zoom(void) {
    return g_zoom;
}

int zoom_mod_get_last_touch_nx(double *out_nx) {
    if (!out_nx) return 0;
    uint64_t ts = g_last_phys_nx_ms;
    if (ts == 0 || (egomod_now_ms() - ts) > 300) return 0;
    *out_nx = g_last_phys_nx;
    return 1;
}

int zoom_mod_init(const egomod_cfg_t *cfg) {
    g_cfg = *cfg;
    if (!g_cfg.enable_preview_zoom && !g_cfg.enable_album_zoom) return 0;

    if (!real_open)              real_open              = (fn_open_t)dlsym(RTLD_NEXT, "open");
    if (!real_open64)            real_open64            = (fn_open64_t)dlsym(RTLD_NEXT, "open64");
    if (!real_close)             real_close             = (fn_close_t)dlsym(RTLD_NEXT, "close");
    if (!real_read)              real_read              = (fn_read_t)dlsym(RTLD_NEXT, "read");
    if (!real_mi_scl_stretchbuf) real_mi_scl_stretchbuf = (fn_mi_scl_stretchbuf_t)dlsym(RTLD_NEXT, "MI_SCL_StretchBuf");

    int rc = 0;
    rc |= thumb_hook_install(&hk_player_ctor,          ADDR_PLAYER_CTOR,          (void *)my_player_ctor,          1);
    rc |= thumb_hook_install(&hk_player_deinit,        ADDR_PLAYER_DEINIT,        (void *)my_player_deinit,        1);
    rc |= thumb_hook_install(&hk_player_displayhalf,   ADDR_PLAYER_DISPLAYHALF,   (void *)my_player_displayhalf,   1);
    rc |= thumb_hook_install(&hk_player_displayyuv422, ADDR_PLAYER_DISPLAYYUV422, (void *)my_player_displayyuv422, 1);
    rc |= thumb_hook_install(&hk_player_scalebufdisp,  ADDR_PLAYER_SCALEBUFDISP,  (void *)my_player_scalebufdisp,  1);
    rc |= thumb_hook_install(&hk_player_setdispratio,  ADDR_PLAYER_SETDISPRATIO,  (void *)my_player_setdispratio,  1);
    rc |= thumb_hook_install(&hk_pb_onenter,           ADDR_PLAYBACK_ONENTER,     (void *)my_pb_onenter,           1);
    rc |= thumb_hook_install(&hk_pb_onleave,           ADDR_PLAYBACK_ONLEAVE,     (void *)my_pb_onleave,           1);
    rc |= thumb_hook_install(&hk_pb_switchpage,        ADDR_PLAYBACK_SWITCHPAGE,  (void *)my_pb_switchpage,        1);
    rc |= thumb_hook_install(&hk_mainwin_ocular,       ADDR_MAINWIN_OCULAR,       (void *)my_mainwin_ocular,       1);

    pthread_t th;
    if (pthread_create(&th, NULL, album_redraw_thread, NULL) == 0) {
        pthread_detach(th);
    }

    g_initialized = 1;
    egomod_log(ZOOM_LOG, g_cfg.debug_log,
               "zoom_mod_init rc=%d preview_max=%.1fx album_max=%.1fx",
               rc, g_cfg.preview_max_zoom, g_cfg.album_max_zoom);
    return rc;
}
