#define _GNU_SOURCE
#include "sstar_abi.h"
#include "egomod_config.h"
#include "thumb_hook.h"

#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>

#define CARDV_LOG "/tmp/egomod_cardv.log"
#define CFG_PATH  "/data/egomod.conf"

/*
 * SigmaStar M6 live 2D preview topology (verified from custom/bin/default.ini & hardware test):
 *   Cam0 -> MI_ISP (4000x3000 photo / 1920x1080 video)
 *        -> Scl0 (Dev=0, Chn=0, HW Scaler 0x1f):
 *             Port 0 (HWScl0, 1920x1080) -> Video Recording (UNTOUCHED!)
 *             Port 3 (HWScl3, 4000x3000) -> Photo Capture   (UNTOUCHED!)
 *             Port 1 (HWScl1, 1600x912 or 1600x1200) -> 2D Live Preview ONLY!
 *        -> Scl1 (Dev=3, Chn=0, HWScl5 0x20, ROTATE-ONLY - CANNOT SCALE!)
 *        -> Disp (Dev=0, Layer=1, Port=0, 912x1600 or 1200x1600)
 *
 * Therefore, to magnify live preview cleanly edge-to-edge (and with full ISP detail!),
 * we crop Scl0(Dev=0, Chn=0, Port=1) via MI_SCL_SetOutputPortParam while keeping
 * stSCLOutputSize fixed at 1600x912 (16:9) or 1600x1200 (4:3). HWScl1 hardware-scales
 * the cropped region UP to full output size, and Scl1 rotates the full frame!
 */

#define PREVIEW_SCL0_DEV  0u
#define PREVIEW_SCL0_CHN  0u
#define PREVIEW_SCL0_PORT 1u
#define PREVIEW_DISP_LYR  1u
#define PREVIEW_DISP_PORT 0u

typedef int32_t (*fn_disp_set_port_attr_t)(uint32_t layer, uint32_t port, const MI_DISP_InputPortAttr_t *attr);
typedef int32_t (*fn_disp_get_port_attr_t)(uint32_t layer, uint32_t port, MI_DISP_InputPortAttr_t *attr);
typedef int32_t (*fn_disp_enable_port_t)(uint32_t layer, uint32_t port);
typedef int32_t (*fn_disp_disable_port_t)(uint32_t layer, uint32_t port);
typedef int32_t (*fn_disp_show_port_t)(uint32_t layer, uint32_t port);
typedef int32_t (*fn_disp_hide_port_t)(uint32_t layer, uint32_t port);
typedef int32_t (*fn_disp_set_zoom_t)(uint32_t layer, uint32_t port, const MI_DISP_VidWinRect_t *crop);

typedef int32_t (*fn_scl_set_outparam_t)(uint32_t dev, uint32_t chn, uint32_t port, const MI_SCL_OutPortParam_t *param);
typedef int32_t (*fn_scl_get_outparam_t)(uint32_t dev, uint32_t chn, uint32_t port, MI_SCL_OutPortParam_t *param);
typedef int32_t (*fn_scl_port_ctrl_t)(uint32_t dev, uint32_t chn, uint32_t port);
typedef int32_t (*fn_scl_get_incrop_t)(uint32_t dev, uint32_t chn, MI_SYS_WindowRect_t *crop);
typedef int32_t (*fn_isp_set_incrop_t)(uint32_t dev, uint32_t chn, const MI_SYS_WindowRect_t *crop);
typedef int32_t (*fn_isp_get_incrop_t)(uint32_t dev, uint32_t chn, MI_SYS_WindowRect_t *crop);

static fn_disp_set_port_attr_t real_disp_set_port_attr = NULL;
static fn_disp_get_port_attr_t real_disp_get_port_attr = NULL;
static fn_disp_enable_port_t   real_disp_enable_port   = NULL;
static fn_disp_disable_port_t  real_disp_disable_port  = NULL;
static fn_disp_show_port_t     real_disp_show_port     = NULL;
static fn_disp_hide_port_t     real_disp_hide_port     = NULL;
static fn_disp_set_zoom_t      real_disp_set_zoom      = NULL;

static fn_scl_set_outparam_t   real_scl_set_outparam   = NULL;
static fn_scl_get_outparam_t   real_scl_get_outparam   = NULL;
static fn_scl_port_ctrl_t      real_scl_disable_port   = NULL;
static fn_scl_port_ctrl_t      real_scl_enable_port    = NULL;
static fn_scl_get_incrop_t     real_scl_get_incrop     = NULL;
static fn_isp_set_incrop_t     real_isp_set_incrop     = NULL;
static fn_isp_get_incrop_t     real_isp_get_incrop     = NULL;

static egomod_cfg_t    g_cfg;
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;

static int                   g_preview_active   = 0;
static uint16_t              g_disp_src_w       = 912;  /* 912 (16:9) or 1200 (4:3) */
static uint16_t              g_disp_src_h       = 1600;
static int                   g_has_base_outp    = 0;
static int                   g_base_live_valid  = 0;    /* 1 once fresh live Scl0 param captured before zoom */
static MI_SCL_OutPortParam_t g_base_outp;               /* unzoomed Scl0(0,0,1) param */
static uint16_t              g_isp_w            = 0;
static uint16_t              g_isp_h            = 0;
static int                   g_scl0_zoom_ok     = 1;
static float                 g_cur_zoom         = 1.0f;

static uint16_t align_down_u16(int v, int a) {
    if (v < 0) v = 0;
    return (uint16_t)((v / a) * a);
}

static float clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void resolve_sstar_syms(void) {
    if (!real_scl_set_outparam) real_scl_set_outparam = (fn_scl_set_outparam_t)dlsym(RTLD_NEXT, "MI_SCL_SetOutputPortParam");
    if (!real_scl_get_outparam) real_scl_get_outparam = (fn_scl_get_outparam_t)dlsym(RTLD_NEXT, "MI_SCL_GetOutputPortParam");
    if (!real_scl_disable_port) real_scl_disable_port = (fn_scl_port_ctrl_t)dlsym(RTLD_NEXT, "MI_SCL_DisableOutputPort");
    if (!real_scl_enable_port)  real_scl_enable_port  = (fn_scl_port_ctrl_t)dlsym(RTLD_NEXT, "MI_SCL_EnableOutputPort");
    if (!real_scl_get_incrop)   real_scl_get_incrop   = (fn_scl_get_incrop_t)dlsym(RTLD_NEXT, "MI_SCL_GetInputPortCrop");
    if (!real_isp_get_incrop)   real_isp_get_incrop   = (fn_isp_get_incrop_t)dlsym(RTLD_NEXT, "MI_ISP_GetInputPortCrop");
    if (!real_disp_set_zoom)    real_disp_set_zoom    = (fn_disp_set_zoom_t)dlsym(RTLD_NEXT, "MI_DISP_SetZoomInWindow");
    if (!real_disp_get_port_attr) real_disp_get_port_attr = (fn_disp_get_port_attr_t)dlsym(RTLD_NEXT, "MI_DISP_GetInputPortAttr");
}

static void query_scl0_base_dims_locked(int *out_bx, int *out_by, int *out_bw, int *out_bh) {
    resolve_sstar_syms();

    /*
     * Capture fresh unzoomed Scl0(0,0,1) param right before zooming in!
     * Verified in mi_scl.ko (_MI_SCL_IMPL_OnPreProcessInputTask @ 0x5d4e):
     * while unzoomed, the kernel populates stSCLOutCropRect every frame with
     * the exact active input rect (e.g. 4000x3000 in photo / 1920x1080 in video).
     */
    if (!g_base_live_valid && real_scl_get_outparam) {
        MI_SCL_OutPortParam_t p;
        memset(&p, 0, sizeof(p));
        if (real_scl_get_outparam(PREVIEW_SCL0_DEV, PREVIEW_SCL0_CHN, PREVIEW_SCL0_PORT, &p) == 0 &&
            p.u16OutWidth >= 320 && p.u16OutHeight >= 240) {
            g_base_outp       = p;
            g_has_base_outp   = 1;
            g_base_live_valid = 1;
            egomod_log(CARDV_LOG, g_cfg.debug_log,
                       "Captured live Scl0(0,0,1): out=%ux%u crop=(%u,%u,%u,%u) mir=%u flip=%u",
                       p.u16OutWidth, p.u16OutHeight,
                       p.stSCLOutCropRect.u16X, p.stSCLOutCropRect.u16Y,
                       p.stSCLOutCropRect.u16Width, p.stSCLOutCropRect.u16Height,
                       p.bMirror, p.bFlip);
        }
    }

    /* 1. If Scl0 Port 1 already has a non-zero base crop rect, zoom inside it */
    if (g_has_base_outp &&
        g_base_outp.stSCLOutCropRect.u16Width >= 320 &&
        g_base_outp.stSCLOutCropRect.u16Height >= 240) {
        *out_bx = g_base_outp.stSCLOutCropRect.u16X;
        *out_by = g_base_outp.stSCLOutCropRect.u16Y;
        *out_bw = g_base_outp.stSCLOutCropRect.u16Width;
        *out_bh = g_base_outp.stSCLOutCropRect.u16Height;
        return;
    }

    /* 2. Query Scl0 channel input crop (if active) */
    if (real_scl_get_incrop) {
        MI_SYS_WindowRect_t sc;
        memset(&sc, 0, sizeof(sc));
        if (real_scl_get_incrop(PREVIEW_SCL0_DEV, PREVIEW_SCL0_CHN, &sc) == 0 &&
            sc.u16Width >= 640 && sc.u16Height >= 360) {
            *out_bx = 0; *out_by = 0;
            *out_bw = sc.u16Width; *out_bh = sc.u16Height;
            return;
        }
    }

    /* 3. Query MI_ISP input/output crop for Chn 0 */
    if (real_isp_get_incrop) {
        MI_SYS_WindowRect_t ic;
        memset(&ic, 0, sizeof(ic));
        if (real_isp_get_incrop(0, 0, &ic) == 0 &&
            ic.u16Width >= 640 && ic.u16Height >= 360) {
            g_isp_w = ic.u16Width;
            g_isp_h = ic.u16Height;
        }
    }
    if (g_isp_w >= 640 && g_isp_h >= 360) {
        *out_bx = 0; *out_by = 0;
        *out_bw = g_isp_w; *out_bh = g_isp_h;
        return;
    }

    /* 4. Check Scl0 Port 3 (photo capture) or Port 0 (video recording) to infer live ISP mode */
    if (real_scl_get_outparam) {
        MI_SCL_OutPortParam_t p0;
        memset(&p0, 0, sizeof(p0));
        if (g_disp_src_w >= 1100) {
            /* 4:3 Photo mode -> OV48B 4000x3000 */
            *out_bx = 0; *out_by = 0;
            *out_bw = 4000; *out_bh = 3000;
            return;
        }
        if (real_scl_get_outparam(0, 0, 0, &p0) == 0 && p0.u16OutWidth >= 1280) {
            *out_bx = 0; *out_by = 0;
            *out_bw = p0.u16OutWidth; *out_bh = p0.u16OutHeight;
            return;
        }
    }

    /* 5. Safe default matching 16:9 1080p vs 4:3 4000x3000 */
    *out_bx = 0; *out_by = 0;
    if (g_disp_src_w >= 1100) {
        *out_bw = 4000; *out_bh = 3000;
    } else {
        *out_bw = 1920; *out_bh = 1080;
    }
}

static int apply_scl0_preview_zoom_locked(float zoom, float pan_x, float pan_y) {
    resolve_sstar_syms();
    if (!real_scl_set_outparam) return -1;

    int bx = 0, by = 0, bw = 1920, bh = 1080;
    query_scl0_base_dims_locked(&bx, &by, &bw, &bh);
    if (!g_has_base_outp) return -1;

    MI_SCL_OutPortParam_t param = g_base_outp;
    if (zoom <= 1.001f) {
        param.stSCLOutCropRect = g_base_outp.stSCLOutCropRect;
        g_base_live_valid = 0; /* re-query fresh kernel crop rect on next pinch */
    } else {
        int cw = align_down_u16((int)((float)bw / zoom), 4);
        int ch = align_down_u16((int)((float)bh / zoom), 4);
        if (cw < 160) cw = 160;
        if (ch < 96)  ch = 96;
        if (cw > bw)  cw = bw;
        if (ch > bh)  ch = bh;

        float eff_px = g_cfg.pan_inv_x ? (1.0f - pan_x) : pan_x;
        float eff_py = g_cfg.pan_inv_y ? (1.0f - pan_y) : pan_y;
        /* Account for hardware mirror/flip on Scl0 Port 1 if set */
        if (param.bMirror) eff_px = 1.0f - eff_px;
        if (param.bFlip)   eff_py = 1.0f - eff_py;

        int max_dx = bw - cw;
        int max_dy = bh - ch;
        int dx = align_down_u16((int)(eff_px * (float)max_dx), 2);
        int dy = align_down_u16((int)(eff_py * (float)max_dy), 2);
        if (dx > max_dx) dx = align_down_u16(max_dx, 2);
        if (dy > max_dy) dy = align_down_u16(max_dy, 2);

        param.stSCLOutCropRect.u16X      = (uint16_t)(bx + dx);
        param.stSCLOutCropRect.u16Y      = (uint16_t)(by + dy);
        param.stSCLOutCropRect.u16Width  = (uint16_t)cw;
        param.stSCLOutCropRect.u16Height = (uint16_t)ch;
    }

    /* Try live update first (stSCLOutputSize is unchanged so no buffer realloc!) */
    int32_t ret = real_scl_set_outparam(PREVIEW_SCL0_DEV, PREVIEW_SCL0_CHN, PREVIEW_SCL0_PORT, &param);
    if (ret != 0 && real_scl_disable_port && real_scl_enable_port) {
        /* Some SigmaStar builds require brief Disable -> Set -> Enable */
        real_scl_disable_port(PREVIEW_SCL0_DEV, PREVIEW_SCL0_CHN, PREVIEW_SCL0_PORT);
        ret = real_scl_set_outparam(PREVIEW_SCL0_DEV, PREVIEW_SCL0_CHN, PREVIEW_SCL0_PORT, &param);
        real_scl_enable_port(PREVIEW_SCL0_DEV, PREVIEW_SCL0_CHN, PREVIEW_SCL0_PORT);
    }

    if (ret != 0) {
        egomod_log(CARDV_LOG, g_cfg.debug_log,
                   "MI_SCL_SetOutputPortParam(0,0,1, crop={%u,%u,%u,%u} out=%ux%u) failed: 0x%x",
                   param.stSCLOutCropRect.u16X, param.stSCLOutCropRect.u16Y,
                   param.stSCLOutCropRect.u16Width, param.stSCLOutCropRect.u16Height,
                   param.u16OutWidth, param.u16OutHeight, (unsigned)ret);
    }
    return ret;
}

static int apply_disp_preview_zoom_locked(float zoom, float pan_x, float pan_y) {
    resolve_sstar_syms();
    if (!real_disp_set_zoom) return -1;

    /* Always refresh live src dims (912x1600 in 16:9 video, 1200x1600 in 4:3 photo) */
    if (real_disp_get_port_attr) {
        MI_DISP_InputPortAttr_t a;
        memset(&a, 0, sizeof(a));
        if (real_disp_get_port_attr(PREVIEW_DISP_LYR, PREVIEW_DISP_PORT, &a) == 0 &&
            a.u16SrcWidth >= 240 && a.u16SrcHeight >= 320) {
            g_disp_src_w = a.u16SrcWidth;
            g_disp_src_h = a.u16SrcHeight;
        }
    }

    int src_w = g_disp_src_w;
    int src_h = g_disp_src_h;
    if (src_w < 240 || src_h < 320) {
        src_w = 912;
        src_h = 1600;
    }

    MI_DISP_VidWinRect_t crop;
    if (zoom <= 1.001f) {
        crop.u16X      = 0;
        crop.u16Y      = 0;
        crop.u16Width  = (uint16_t)src_w;
        crop.u16Height = (uint16_t)src_h;
    } else {
        int cw = align_down_u16((int)((float)src_w / zoom), 8);
        int ch = align_down_u16((int)((float)src_h / zoom), 8);
        if (cw < 128) cw = 128;
        if (ch < 200) ch = 200;
        if (cw > src_w) cw = src_w;
        if (ch > src_h) ch = src_h;

        /*
         * Hardware-verified portrait mapping (Scl1Rot=3 = 270 deg):
         *   Portrait (0, 0) is TOP-RIGHT of landscape screen.
         *   Portrait X (0..src_w) runs landscape TOP -> BOTTOM  => port_x = eff_py
         *   Portrait Y (0..src_h) runs landscape RIGHT -> LEFT  => port_y = 1.0 - eff_px
         */
        float eff_px = g_cfg.pan_inv_x ? (1.0f - pan_x) : pan_x;
        float eff_py = g_cfg.pan_inv_y ? (1.0f - pan_y) : pan_y;
        float port_x = eff_py;
        float port_y = 1.0f - eff_px;

        int max_x = src_w - cw;
        int max_y = src_h - ch;
        int cx = align_down_u16((int)(port_x * (float)max_x), 2);
        int cy = align_down_u16((int)(port_y * (float)max_y), 2);
        if (cx > max_x) cx = align_down_u16(max_x, 2);
        if (cy > max_y) cy = align_down_u16(max_y, 2);

        crop.u16X      = (uint16_t)cx;
        crop.u16Y      = (uint16_t)cy;
        crop.u16Width  = (uint16_t)cw;
        crop.u16Height = (uint16_t)ch;
    }

    int32_t ret = real_disp_set_zoom(PREVIEW_DISP_LYR, PREVIEW_DISP_PORT, &crop);
    if (ret != 0) {
        egomod_log(CARDV_LOG, g_cfg.debug_log,
                   "MI_DISP_SetZoomInWindow(1,0, {%u,%u,%u,%u} src=%dx%d) failed: 0x%x",
                   crop.u16X, crop.u16Y, crop.u16Width, crop.u16Height,
                   src_w, src_h, (unsigned)ret);
    }
    return ret;
}

static void apply_preview_zoom_locked(float zoom, float pan_x, float pan_y) {
    if (!g_preview_active) {
        resolve_sstar_syms();
        if (real_disp_get_port_attr) {
            MI_DISP_InputPortAttr_t a;
            memset(&a, 0, sizeof(a));
            if (real_disp_get_port_attr(PREVIEW_DISP_LYR, PREVIEW_DISP_PORT, &a) == 0 &&
                a.u16SrcWidth >= 240 && a.u16SrcHeight >= 320) {
                g_disp_src_w = a.u16SrcWidth;
                g_disp_src_h = a.u16SrcHeight;
                g_preview_active = 1;
            }
        }
        if (!g_preview_active) return;
    }

    zoom  = clampf(zoom, 1.0f, g_cfg.preview_max_zoom);
    pan_x = clampf(pan_x, 0.0f, 1.0f);
    pan_y = clampf(pan_y, 0.0f, 1.0f);
    g_cur_zoom = zoom;

    /*
     * Backend selection:
     *   0 (default) or 2: MI_DISP_SetZoomInWindow (Layer 1, Port 0) -> MHAL_DISP_InputPortSetCropAttr
     *                     Uses MOP hardware display scaler directly (60fps, zero latency, immune
     *                     to ISP sideband crop overwrites on Scl0 Dev 0!).
     *   1: force Scl0(0,0,1) MI_SCL_SetOutputPortParam
     */
    int backend = g_cfg.preview_zoom_backend;
    if (backend == 1) {
        apply_scl0_preview_zoom_locked(zoom, pan_x, pan_y);
        return;
    }

    if (apply_disp_preview_zoom_locked(zoom, pan_x, pan_y) != 0 && backend == 0 && g_scl0_zoom_ok) {
        egomod_log(CARDV_LOG, g_cfg.debug_log,
                   "MI_DISP_SetZoomInWindow failed -> trying Scl0(0,0,1)");
        if (apply_scl0_preview_zoom_locked(zoom, pan_x, pan_y) != 0) {
            g_scl0_zoom_ok = 0;
        }
    }
}

/* ---- Hooked libmi_scl.so / libmi_isp.so / libmi_disp.so Functions ---- */

int32_t MI_ISP_SetInputPortCrop(uint32_t dev, uint32_t chn, const MI_SYS_WindowRect_t *crop) {
    if (!real_isp_set_incrop) {
        real_isp_set_incrop = (fn_isp_set_incrop_t)dlsym(RTLD_NEXT, "MI_ISP_SetInputPortCrop");
    }
    int32_t ret = real_isp_set_incrop ? real_isp_set_incrop(dev, chn, crop) : -1;
    if (ret == 0 && dev == 0 && chn == 0 && crop && crop->u16Width >= 640 && crop->u16Height >= 360) {
        pthread_mutex_lock(&g_mtx);
        g_isp_w = crop->u16Width;
        g_isp_h = crop->u16Height;
        egomod_log(CARDV_LOG, g_cfg.debug_log, "ISP(0,0) crop=%ux%u", g_isp_w, g_isp_h);
        pthread_mutex_unlock(&g_mtx);
    }
    return ret;
}

int32_t MI_SCL_SetOutputPortParam(uint32_t dev, uint32_t chn, uint32_t port,
                                  const MI_SCL_OutPortParam_t *param) {
    if (!real_scl_set_outparam) {
        real_scl_set_outparam = (fn_scl_set_outparam_t)dlsym(RTLD_NEXT, "MI_SCL_SetOutputPortParam");
    }
    int32_t ret = real_scl_set_outparam ? real_scl_set_outparam(dev, chn, port, param) : -1;
    if (ret == 0 && param &&
        dev == PREVIEW_SCL0_DEV && chn == PREVIEW_SCL0_CHN && port == PREVIEW_SCL0_PORT) {
        pthread_mutex_lock(&g_mtx);
        g_base_outp       = *param;
        g_has_base_outp   = 1;
        g_base_live_valid = 0; /* wait for kernel to populate live input rect */
        g_cur_zoom        = 1.0f;
        egomod_log(CARDV_LOG, g_cfg.debug_log,
                   "cardv set Scl0(0,0,1): out=%ux%u crop=(%u,%u,%u,%u)",
                   param->u16OutWidth, param->u16OutHeight,
                   param->stSCLOutCropRect.u16X, param->stSCLOutCropRect.u16Y,
                   param->stSCLOutCropRect.u16Width, param->stSCLOutCropRect.u16Height);
        pthread_mutex_unlock(&g_mtx);
    }
    return ret;
}

int32_t MI_DISP_SetInputPortAttr(uint32_t layer, uint32_t port, const MI_DISP_InputPortAttr_t *attr) {
    if (!real_disp_set_port_attr) {
        real_disp_set_port_attr = (fn_disp_set_port_attr_t)dlsym(RTLD_NEXT, "MI_DISP_SetInputPortAttr");
    }
    int32_t ret = real_disp_set_port_attr ? real_disp_set_port_attr(layer, port, attr) : -1;
    if (ret == 0 && attr && layer == PREVIEW_DISP_LYR && port == PREVIEW_DISP_PORT) {
        pthread_mutex_lock(&g_mtx);
        if (attr->u16SrcWidth >= 240 && attr->u16SrcHeight >= 320) {
            g_disp_src_w = attr->u16SrcWidth;
            g_disp_src_h = attr->u16SrcHeight;
        }
        if (g_cur_zoom > 1.001f) {
            g_cur_zoom = 1.0f;
            apply_preview_zoom_locked(1.0f, 0.5f, 0.5f);
        }
        g_base_live_valid = 0;
        egomod_log(CARDV_LOG, g_cfg.debug_log,
                   "Preview0 SetInputPortAttr src=%ux%u", g_disp_src_w, g_disp_src_h);
        pthread_mutex_unlock(&g_mtx);
    }
    return ret;
}

int32_t MI_DISP_EnableInputPort(uint32_t layer, uint32_t port) {
    if (!real_disp_enable_port) {
        real_disp_enable_port = (fn_disp_enable_port_t)dlsym(RTLD_NEXT, "MI_DISP_EnableInputPort");
    }
    int32_t ret = real_disp_enable_port ? real_disp_enable_port(layer, port) : -1;
    if (ret == 0 && layer == PREVIEW_DISP_LYR && port == PREVIEW_DISP_PORT) {
        pthread_mutex_lock(&g_mtx);
        g_preview_active = 1;
        resolve_sstar_syms();
        if (real_disp_get_port_attr) {
            MI_DISP_InputPortAttr_t a;
            memset(&a, 0, sizeof(a));
            if (real_disp_get_port_attr(layer, port, &a) == 0 &&
                a.u16SrcWidth >= 240 && a.u16SrcHeight >= 320) {
                g_disp_src_w = a.u16SrcWidth;
                g_disp_src_h = a.u16SrcHeight;
            }
        }
        egomod_log(CARDV_LOG, g_cfg.debug_log,
                   "Preview0 ENABLED (src=%ux%u)", g_disp_src_w, g_disp_src_h);
        pthread_mutex_unlock(&g_mtx);
    }
    return ret;
}

int32_t MI_DISP_DisableInputPort(uint32_t layer, uint32_t port) {
    if (!real_disp_disable_port) {
        real_disp_disable_port = (fn_disp_disable_port_t)dlsym(RTLD_NEXT, "MI_DISP_DisableInputPort");
    }
    if (layer == PREVIEW_DISP_LYR && port == PREVIEW_DISP_PORT) {
        pthread_mutex_lock(&g_mtx);
        if (g_cur_zoom > 1.001f) {
            apply_preview_zoom_locked(1.0f, 0.5f, 0.5f);
        }
        g_preview_active = 0;
        g_cur_zoom = 1.0f;
        egomod_log(CARDV_LOG, g_cfg.debug_log, "Preview0 DISABLED");
        pthread_mutex_unlock(&g_mtx);
    }
    return real_disp_disable_port ? real_disp_disable_port(layer, port) : -1;
}

int32_t MI_DISP_ShowInputPort(uint32_t layer, uint32_t port) {
    if (!real_disp_show_port) {
        real_disp_show_port = (fn_disp_show_port_t)dlsym(RTLD_NEXT, "MI_DISP_ShowInputPort");
    }
    int32_t ret = real_disp_show_port ? real_disp_show_port(layer, port) : -1;
    if (ret == 0 && layer == PREVIEW_DISP_LYR && port == PREVIEW_DISP_PORT) {
        pthread_mutex_lock(&g_mtx);
        g_preview_active = 1;
        pthread_mutex_unlock(&g_mtx);
    }
    return ret;
}

int32_t MI_DISP_HideInputPort(uint32_t layer, uint32_t port) {
    if (!real_disp_hide_port) {
        real_disp_hide_port = (fn_disp_hide_port_t)dlsym(RTLD_NEXT, "MI_DISP_HideInputPort");
    }
    if (layer == PREVIEW_DISP_LYR && port == PREVIEW_DISP_PORT) {
        pthread_mutex_lock(&g_mtx);
        if (g_cur_zoom > 1.001f) {
            apply_preview_zoom_locked(1.0f, 0.5f, 0.5f);
        }
        g_preview_active = 0;
        g_cur_zoom = 1.0f;
        pthread_mutex_unlock(&g_mtx);
    }
    return real_disp_hide_port ? real_disp_hide_port(layer, port) : -1;
}

/* Binary-verified fixed addresses in cardv (ET_EXEC, update_v3.0.17.ego) */
typedef int (*fn_vcm_dist_get_t)(uint8_t cam_id, uint32_t *out_mm);
typedef uint32_t (*fn_vcm_dist_set_t)(uint8_t cam_id, uint32_t dist_mm);
typedef int (*fn_vcm_step_get_t)(uint8_t cam_id, uint16_t *out_step);
typedef int (*fn_imu_fifo_ctrl_t)(void);
typedef int (*fn_autofocus_work_mode_t)(void *self, int mode);
typedef int (*fn_stop_autofocus_t)(void *self);

#define FN_CARDV_VCM_DIST_GET   ((fn_vcm_dist_get_t)(0x00140040u | 1u))
#define FN_CARDV_VCM_DIST_SET   ((fn_vcm_dist_set_t)(0x00140df0u | 1u))
#define FN_CARDV_VCM_STEP_GET   ((fn_vcm_step_get_t)(0x0013fb2cu | 1u))
#define FN_CARDV_AF_WORK_MODE   ((fn_autofocus_work_mode_t)(0x0013a038u | 1u))
#define FN_CARDV_STOP_AUTOFOCUS ((fn_stop_autofocus_t)(0x0013a0c0u | 1u))
/* cardv global g_imu_fd @ 0x3fc14c; gyro.ko FIFO ioctls (avoids KD_ImuStopFifoProc pthread_join deadlock!) */
#define ADDR_CARDV_IMU_FD       ((volatile int *)0x003fc14cu)
#define IOCTL_IMU_START_FIFO    0xc0046901u
#define IOCTL_IMU_STOP_FIFO     0xc0046902u

/* ---- Power & Thermal Management (IMU sleep, AudioIn sleep, Sensor idle FPS) ---- */

typedef struct {
    uint32_t eModId;
    uint32_t u32DevId;
    uint32_t u32ChnId;
    uint32_t u32PortId;
} MI_SYS_ChnPort_t;

typedef int32_t (*fn_venc_start_t)(uint32_t dev, uint32_t chn);
typedef int32_t (*fn_venc_start_ex_t)(uint32_t dev, uint32_t chn, const void *param);
typedef int32_t (*fn_venc_stop_t)(uint32_t dev, uint32_t chn);
typedef int32_t (*fn_ai_get_frame_t)(int32_t dev, int32_t chn, void *frm, void *aec, int32_t ms);
typedef int32_t (*fn_ai_chn_ctrl_t)(int32_t dev, int32_t chn);
typedef int32_t (*fn_ai_dev_ctrl_t)(int32_t dev);
typedef int32_t (*fn_ai_get_vol_t)(int32_t dev, int32_t chn, int32_t *vol);
typedef int32_t (*fn_ai_set_vol_t)(int32_t dev, int32_t chn, int32_t vol);
typedef int32_t (*fn_sys_set_depth_t)(uint16_t soc_id, const MI_SYS_ChnPort_t *port, uint32_t user_depth, uint32_t buf_depth);
typedef int32_t (*fn_snr_set_fps_t)(uint32_t pad, uint32_t fps);
typedef int32_t (*fn_snr_get_fps_t)(uint32_t pad, uint32_t *fps);
typedef int32_t (*fn_snr_ctrl_t)(uint32_t pad);

static fn_venc_start_t    real_venc_start     = NULL;
static fn_venc_start_ex_t real_venc_start_ex  = NULL;
static fn_venc_stop_t     real_venc_stop      = NULL;
static fn_ai_get_frame_t  real_ai_get_frame   = NULL;
static fn_ai_chn_ctrl_t   real_ai_disable_chn = NULL;
static fn_ai_chn_ctrl_t   real_ai_enable_chn  = NULL;
static fn_ai_dev_ctrl_t   real_ai_disable     = NULL;
static fn_ai_dev_ctrl_t   real_ai_enable      = NULL;
static fn_ai_dev_ctrl_t   real_ai_deinit_dev  = NULL;
static fn_ai_get_vol_t    real_ai_get_vol     = NULL;
static fn_ai_set_vol_t    real_ai_set_vol     = NULL;
static fn_sys_set_depth_t real_sys_set_depth  = NULL;
static fn_snr_set_fps_t   real_snr_set_fps    = NULL;
static fn_snr_get_fps_t   real_snr_get_fps    = NULL;
static fn_snr_ctrl_t      real_snr_disable    = NULL;
static fn_snr_ctrl_t      real_snr_enable     = NULL;
static int32_t            g_saved_ai_vol      = 0;
static int                g_has_saved_ai_vol  = 0;

static pthread_mutex_t g_pwr_mtx   = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_audio_cond = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t g_imu_mtx   = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_snr_mtx   = PTHREAD_MUTEX_INITIALIZER;

static volatile uint32_t g_venc_video_mask     = 0; /* active dev=0 video/rtsp channels */
static volatile int      g_uvc_active          = 0; /* dev=8 chn=3 UVC active */
static volatile int      g_in_playback         = 0;
static volatile uint64_t g_playback_enter_ms   = 0;
static volatile int      g_imu_sleeping        = 0;
static volatile int      g_audio_sleep_want    = 0;
static volatile int      g_audio_hw_disabled   = 0;
static volatile int      g_audio_shutting_down = 0;
static volatile uint32_t g_snr_target_fps      = 15;
static volatile int      g_snr_idle_throttled  = 0;
static volatile int      g_snr_album_disabled  = 0;
static volatile int      g_cpu_capped_low      = 0;
static volatile int      g_backlight_dimmed    = 0;
static int               g_saved_pwm_duty      = 0;
static int               g_dimmed_pwm_duty     = 0;
static volatile uint64_t g_last_activity_ms    = 0;
static volatile uint64_t g_last_rec_stop_ms    = 0;
static __thread int      tls_snr_internal_call = 0;
static __thread int      tls_ai_internal_call  = 0;
static int               g_audio_cond_mono     = 0;

#define SYSFS_CPU_MAX_FREQ "/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq"
#define SYSFS_PWM_DUTY     "/sys/devices/soc0/soc/1f203200.pwm/pwm/pwmchip0/pwm3/duty_cycle"

static int read_sysfs_int(const char *path, int *out_val) {
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    int v = 0;
    int ok = (fscanf(fp, "%d", &v) == 1) ? 0 : -1;
    fclose(fp);
    if (ok == 0 && out_val) *out_val = v;
    return ok;
}

static int write_sysfs_int(const char *path, int val) {
    FILE *fp = fopen(path, "w");
    if (!fp) return -1;
    int ok = (fprintf(fp, "%d\n", val) > 0) ? 0 : -1;
    fclose(fp);
    return ok;
}

static volatile int      g_uvc_mode6_active = 0;
static volatile uint32_t g_uvc_req_fps      = 30;
static volatile uint32_t g_uvc_format_fourcc = 0x47504a4du; /* "MJPG" */

#define UVC_FOURCC_MJPG 0x47504a4du
#define UVC_FOURCC_H264 0x34363248u /* "H264" */
static volatile int      g_rec_preset       = 0;
static volatile int      g_rec_custom_used  = 0;
static volatile int      g_rec_snr_mode     = 3; /* active OV48B sensor mode (3=1080p60 stock) */
static volatile int      g_in_settings_3fps   = 0; /* set when eagle drops sensor to 3fps upon entering Settings */
static volatile int      g_skip_pad1_fps_once = 0; /* skip pad1 SetFps right after pad0 synced sensor mode */
static pthread_mutex_t   g_rec_mtx            = PTHREAD_MUTEX_INITIALIZER;
static void rec_sync_sensor_mode(int p);
static void restore_preview_mode_if_idle(const char *reason);
static uint64_t g_cardv_boot_ms;

static void resolve_pwr_syms(void) {
    if (!real_venc_start)     real_venc_start     = (fn_venc_start_t)dlsym(RTLD_NEXT, "MI_VENC_StartRecvPic");
    if (!real_venc_start_ex)  real_venc_start_ex  = (fn_venc_start_ex_t)dlsym(RTLD_NEXT, "MI_VENC_StartRecvPicEx");
    if (!real_venc_stop)      real_venc_stop      = (fn_venc_stop_t)dlsym(RTLD_NEXT, "MI_VENC_StopRecvPic");
    if (!real_ai_get_frame)   real_ai_get_frame   = (fn_ai_get_frame_t)dlsym(RTLD_NEXT, "MI_AI_GetFrame");
    if (!real_ai_disable_chn) real_ai_disable_chn = (fn_ai_chn_ctrl_t)dlsym(RTLD_NEXT, "MI_AI_DisableChn");
    if (!real_ai_enable_chn)  real_ai_enable_chn  = (fn_ai_chn_ctrl_t)dlsym(RTLD_NEXT, "MI_AI_EnableChn");
    if (!real_ai_disable)     real_ai_disable     = (fn_ai_dev_ctrl_t)dlsym(RTLD_NEXT, "MI_AI_Disable");
    if (!real_ai_enable)      real_ai_enable      = (fn_ai_dev_ctrl_t)dlsym(RTLD_NEXT, "MI_AI_Enable");
    if (!real_ai_deinit_dev)  real_ai_deinit_dev  = (fn_ai_dev_ctrl_t)dlsym(RTLD_NEXT, "MI_AI_DeInitDev");
    if (!real_ai_get_vol)     real_ai_get_vol     = (fn_ai_get_vol_t)dlsym(RTLD_NEXT, "MI_AI_GetVqeVolume");
    if (!real_ai_set_vol)     real_ai_set_vol     = (fn_ai_set_vol_t)dlsym(RTLD_NEXT, "MI_AI_SetVqeVolume");
    if (!real_sys_set_depth)  real_sys_set_depth  = (fn_sys_set_depth_t)dlsym(RTLD_NEXT, "MI_SYS_SetChnOutputPortDepth");
    if (!real_snr_set_fps)    real_snr_set_fps    = (fn_snr_set_fps_t)dlsym(RTLD_NEXT, "MI_SNR_SetFps");
    if (!real_snr_get_fps)    real_snr_get_fps    = (fn_snr_get_fps_t)dlsym(RTLD_NEXT, "MI_SNR_GetFps");
    if (!real_snr_disable)    real_snr_disable    = (fn_snr_ctrl_t)dlsym(RTLD_NEXT, "MI_SNR_Disable");
    if (!real_snr_enable)     real_snr_enable     = (fn_snr_ctrl_t)dlsym(RTLD_NEXT, "MI_SNR_Enable");
}

static void cpu_cap_set(int low) {
    if (!g_cfg.enable_idle_cpu_cap || !g_cfg.enable_cpu_dvfs) return;
    if (low && !g_cpu_capped_low) {
        if (write_sysfs_int(SYSFS_CPU_MAX_FREQ, g_cfg.cpu_min_khz) == 0) {
            g_cpu_capped_low = 1;
            egomod_log(CARDV_LOG, g_cfg.debug_log, "PWR: CPU max capped -> %d kHz", g_cfg.cpu_min_khz);
        }
    } else if (!low && g_cpu_capped_low) {
        if (write_sysfs_int(SYSFS_CPU_MAX_FREQ, g_cfg.cpu_max_khz) == 0) {
            g_cpu_capped_low = 0;
            egomod_log(CARDV_LOG, g_cfg.debug_log, "PWR: CPU max restored -> %d kHz", g_cfg.cpu_max_khz);
        }
    }
}

static void backlight_dim_set(int dim) {
    if (!g_cfg.enable_idle_dim) return;
    if (dim && !g_backlight_dimmed) {
        int cur = 0;
        if (read_sysfs_int(SYSFS_PWM_DUTY, &cur) == 0 && cur > 2500) {
            int target = (cur * g_cfg.idle_dim_pct) / 100;
            if (target < 2000) target = 2000;
            if (target < cur && write_sysfs_int(SYSFS_PWM_DUTY, target) == 0) {
                g_saved_pwm_duty   = cur;
                g_dimmed_pwm_duty  = target;
                g_backlight_dimmed = 1;
                egomod_log(CARDV_LOG, g_cfg.debug_log, "PWR: Backlight DIM %d -> %d", cur, target);
            }
        }
    } else if (!dim && g_backlight_dimmed) {
        int cur = 0;
        /* Only restore if screen is still ON and still at our dimmed duty (never fight eagle screen-off or user brightness) */
        if (g_saved_pwm_duty > 0 &&
            read_sysfs_int(SYSFS_PWM_DUTY, &cur) == 0 &&
            cur == g_dimmed_pwm_duty) {
            write_sysfs_int(SYSFS_PWM_DUTY, g_saved_pwm_duty);
            egomod_log(CARDV_LOG, g_cfg.debug_log, "PWR: Backlight RESTORE %d -> %d", cur, g_saved_pwm_duty);
        }
        g_backlight_dimmed = 0;
        g_dimmed_pwm_duty  = 0;
    }
}

static void album_sensors_set(int suspend, const char *reason) {
    if (!g_cfg.enable_album_snr_off) return;
    resolve_pwr_syms();
    if (!real_snr_disable || !real_snr_enable) return;

    pthread_mutex_lock(&g_snr_mtx);
    if (suspend && !g_snr_album_disabled && g_in_playback &&
        g_venc_video_mask == 0 && !g_uvc_active) {
        int32_t r0 = real_snr_disable(0);
        int32_t r1 = real_snr_disable(1);
        g_snr_album_disabled = 1;
        egomod_log(CARDV_LOG, g_cfg.debug_log,
                   "PWR: Album sensors SUSPEND (r0=0x%x r1=0x%x)", (unsigned)r0, (unsigned)r1);
    } else if (!suspend && g_snr_album_disabled) {
        int32_t r0 = real_snr_enable(0);
        int32_t r1 = real_snr_enable(1);
        g_snr_album_disabled = 0;
        egomod_log(CARDV_LOG, g_cfg.debug_log,
                   "PWR: Album sensors RESUME (%s, r0=0x%x r1=0x%x)",
                   reason ? reason : "", (unsigned)r0, (unsigned)r1);
    }
    pthread_mutex_unlock(&g_snr_mtx);
}

static void imu_wake_now(void) {
    if (!g_cfg.enable_imu_sleep) return;
    pthread_mutex_lock(&g_imu_mtx);
    if (g_imu_sleeping) {
        int fd = *ADDR_CARDV_IMU_FD;
        int r = (fd >= 0) ? ioctl(fd, IOCTL_IMU_START_FIFO, 0) : -1;
        g_imu_sleeping = 0;
        egomod_log(CARDV_LOG, g_cfg.debug_log, "PWR: IMU FIFO WAKE fd=%d rc=%d", fd, r);
    }
    pthread_mutex_unlock(&g_imu_mtx);
}

static void imu_sleep_now(void) {
    if (!g_cfg.enable_imu_sleep) return;
    pthread_mutex_lock(&g_imu_mtx);
    if (!g_imu_sleeping && g_venc_video_mask == 0) {
        int fd = *ADDR_CARDV_IMU_FD;
        if (fd >= 0) {
            int r = ioctl(fd, IOCTL_IMU_STOP_FIFO, 0);
            g_imu_sleeping = 1;
            egomod_log(CARDV_LOG, g_cfg.debug_log, "PWR: IMU FIFO SLEEP fd=%d rc=%d", fd, r);
        }
    }
    pthread_mutex_unlock(&g_imu_mtx);
}

static void audio_wake_now(void) {
    if (!g_cfg.enable_audio_sleep) return;
    pthread_mutex_lock(&g_pwr_mtx);
    if (g_audio_sleep_want) {
        g_audio_sleep_want = 0;
        pthread_cond_broadcast(&g_audio_cond);
        egomod_log(CARDV_LOG, g_cfg.debug_log, "PWR: AudioIn WAKE requested");
    }
    pthread_mutex_unlock(&g_pwr_mtx);
}

static void sensor_wake_from_idle(const char *reason) {
    uint32_t restore_fps = 0;
    pthread_mutex_lock(&g_pwr_mtx);
    g_last_activity_ms = egomod_now_ms();
    if (g_uvc_active) {
        g_snr_idle_throttled = 0;
    } else if (g_snr_idle_throttled && !g_in_playback && g_snr_target_fps > 0) {
        g_snr_idle_throttled = 0;
        restore_fps = g_snr_target_fps;
    }
    pthread_mutex_unlock(&g_pwr_mtx);

    /* Always immediately restore backlight & CPU max freq on any user/record activity */
    backlight_dim_set(0);
    if (!g_in_playback) {
        cpu_cap_set(0);
    }

    if (restore_fps > 0) {
        resolve_pwr_syms();
        if (real_snr_set_fps) {
            tls_snr_internal_call = 1;
            real_snr_set_fps(0, restore_fps);
            real_snr_set_fps(1, restore_fps);
            tls_snr_internal_call = 0;
            egomod_log(CARDV_LOG, g_cfg.debug_log,
                       "PWR: Sensor WAKE -> %ufps (%s)", restore_fps, reason ? reason : "");
        }
    }
}

int32_t MI_SNR_SetFps(uint32_t pad, uint32_t fps) {
    resolve_pwr_syms();
    /*
     * Entering Settings: cardv drops sensor to 3fps. Track g_in_settings_3fps so we
     * detect Settings exit, and when OV48B mode 6 (120fps) is active NEVER let
     * MI_SNR_SetFps(3) overwrite mode 6's pCus_init VTS=833!
     */
    if (!tls_snr_internal_call && fps == 3u) {
        if (pad == 0u) g_in_settings_3fps = 1;
        if (g_uvc_mode6_active) {
            egomod_log(CARDV_LOG, g_cfg.debug_log,
                       "REC_MOD: skip MI_SNR_SetFps(%u, 3) to preserve mode6 VTS=833", pad);
            return 0;
        }
    }
    /*
     * Exiting Settings: cardv restores preview FPS (>3) on its own RPC thread.
     * Sync any pending sensor-mode switch right here so the ~1-2s mode transition
     * completes cleanly on Settings exit instead of delaying Record Start!
     */
    if (!tls_snr_internal_call && pad == 0u && fps > 3u && g_in_settings_3fps) {
        g_in_settings_3fps = 0;
        if (g_cardv_boot_ms > 0 && (egomod_now_ms() - g_cardv_boot_ms) > 12000ULL) {
            int want = g_rec_preset;
            int want_mode = (want > 0 && want < EGOMOD_VIDEO_PRESET_COUNT)
                                ? (int)g_egomod_video_presets[want].snr_mode
                                : 3;
            if (want_mode != g_rec_snr_mode) {
                egomod_log(CARDV_LOG, g_cfg.debug_log,
                           "REC_MOD: Settings exit (SetFps=%u) -> syncing preset %d (mode %d->%d)",
                           fps, want, g_rec_snr_mode, want_mode);
                rec_sync_sensor_mode(want);
                g_skip_pad1_fps_once = 1;
                return 0;
            }
        }
    }
    if (!tls_snr_internal_call && pad == 1u && g_skip_pad1_fps_once) {
        g_skip_pad1_fps_once = 0;
        return 0;
    }
    /*
     * In OV48B mode 6 (1280x720@120fps), pCus_init writes VTS=833 which delivers
     * true 120fps, whereas pCus_SetFPS(120) miscalculates VTS=1666 (halving to 60fps!).
     * So when mode 6 is active and fps>=120 (or restoring >3fps), keep VTS=833 untouched!
     */
    if (g_uvc_mode6_active && (fps >= 120u || (fps > 3u && g_uvc_req_fps >= 120u))) {
        egomod_log(CARDV_LOG, g_cfg.debug_log,
                   "UVC_120: skip MI_SNR_SetFps(%u, %u) to preserve mode6 VTS=833",
                   pad, fps);
        return 0;
    }
    /* If cardv is restoring normal preview FPS (>3) after album, resume dual sensors FIRST! */
    if (!tls_snr_internal_call && fps > 3 && g_snr_album_disabled) {
        album_sensors_set(0, "snr_set_fps");
    }
    int32_t ret = real_snr_set_fps ? real_snr_set_fps(pad, fps) : -1;
    if (ret == 0 && !tls_snr_internal_call && pad == 0 && fps >= 3) {
        pthread_mutex_lock(&g_pwr_mtx);
        g_snr_target_fps     = fps;
        g_snr_idle_throttled = 0;
        g_last_activity_ms   = egomod_now_ms();
        pthread_mutex_unlock(&g_pwr_mtx);
        if (fps == 3u) {
            g_in_settings_3fps = 1;
        }
        egomod_log(CARDV_LOG, g_cfg.debug_log, "cardv MI_SNR_SetFps(0, %u)", fps);
    }
    return ret;
}

static void on_venc_started(uint32_t dev, uint32_t chn) {
    if (!g_cfg.enable_imu_sleep && !g_cfg.enable_audio_sleep && !g_cfg.enable_sensor_idle &&
        !g_cfg.enable_album_snr_off && !g_cfg.enable_idle_cpu_cap && !g_cfg.enable_idle_dim) {
        return;
    }
    album_sensors_set(0, "venc_start");
    cpu_cap_set(0);
    sensor_wake_from_idle("venc_start");
    if (dev == 0 && chn < 32) {
        pthread_mutex_lock(&g_pwr_mtx);
        g_venc_video_mask |= (1u << chn);
        pthread_mutex_unlock(&g_pwr_mtx);
        imu_wake_now();
        audio_wake_now();
    } else if (dev == 8 && chn == 3) {
        pthread_mutex_lock(&g_pwr_mtx);
        g_uvc_active = 1;
        pthread_mutex_unlock(&g_pwr_mtx);
        audio_wake_now();
    }
}

int32_t MI_VENC_StartRecvPic(uint32_t dev, uint32_t chn) {
    resolve_pwr_syms();
    on_venc_started(dev, chn);
    return real_venc_start ? real_venc_start(dev, chn) : -1;
}

int32_t MI_VENC_StartRecvPicEx(uint32_t dev, uint32_t chn, const void *param) {
    resolve_pwr_syms();
    on_venc_started(dev, chn);
    return real_venc_start_ex ? real_venc_start_ex(dev, chn, param) : -1;
}

int32_t MI_VENC_StopRecvPic(uint32_t dev, uint32_t chn) {
    resolve_pwr_syms();
    int32_t ret = real_venc_stop ? real_venc_stop(dev, chn) : -1;
    pthread_mutex_lock(&g_pwr_mtx);
    if (dev == 0 && chn < 32) {
        g_venc_video_mask &= ~(1u << chn);
        g_last_rec_stop_ms = egomod_now_ms();
    } else if (dev == 8 && chn == 3) {
        g_uvc_active = 0;
        g_last_rec_stop_ms = egomod_now_ms();
    }
    pthread_mutex_unlock(&g_pwr_mtx);
    return ret;
}

int32_t MI_AI_GetFrame(int32_t dev, int32_t chn, void *frm, void *aec, int32_t ms) {
    resolve_pwr_syms();
    if (g_cfg.enable_audio_sleep && dev == 0 && chn == 0) {
        pthread_mutex_lock(&g_pwr_mtx);
        if (g_audio_shutting_down) {
            pthread_mutex_unlock(&g_pwr_mtx);
            return -1;
        }
        if (g_audio_sleep_want) {
            if (!g_audio_hw_disabled) {
                /* Save VQE volume & disable AI ADC/DMA on AudioIn_Task's own thread (zero race!) */
                tls_ai_internal_call = 1;
                if (!g_has_saved_ai_vol && real_ai_get_vol &&
                    real_ai_get_vol(dev, chn, &g_saved_ai_vol) == 0) {
                    g_has_saved_ai_vol = 1;
                }
                if (real_ai_disable_chn) real_ai_disable_chn(dev, chn);
                if (real_ai_disable)     real_ai_disable(dev);
                tls_ai_internal_call = 0;
                g_audio_hw_disabled = 1;
                egomod_log(CARDV_LOG, g_cfg.debug_log, "PWR: AudioIn SLEEP (ADC/DMA disabled, vol=%d)", g_saved_ai_vol);
            }
            /*
             * Sleep up to 250ms then return -1 so AudioIn_Task can check its bExit
             * flag ([r5, #0x54]) and exit cleanly on camera power-off (<=250ms, 0% CPU).
             */
            struct timespec ts;
            clock_gettime(g_audio_cond_mono ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts);
            ts.tv_nsec += 250000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec += 1;
                ts.tv_nsec -= 1000000000L;
            }
            pthread_cond_timedwait(&g_audio_cond, &g_pwr_mtx, &ts);

            if (g_audio_sleep_want || g_audio_shutting_down) {
                pthread_mutex_unlock(&g_pwr_mtx);
                return -1;
            }
        }
        if (g_audio_hw_disabled && !g_audio_shutting_down) {
            tls_ai_internal_call = 1;
            int32_t r1 = real_ai_enable ? real_ai_enable(dev) : -1;
            int32_t r2 = 0;
            if (g_has_saved_ai_vol && real_ai_set_vol) {
                r2 = real_ai_set_vol(dev, chn, g_saved_ai_vol);
            }
            int32_t r3 = 0;
            if (real_sys_set_depth) {
                MI_SYS_ChnPort_t port = { 4u /* E_MI_MODULE_ID_AI */, (uint32_t)dev, (uint32_t)chn, 0u };
                r3 = real_sys_set_depth(0, &port, 9u, 10u);
            }
            int32_t r4 = real_ai_enable_chn ? real_ai_enable_chn(dev, chn) : -1;
            tls_ai_internal_call = 0;
            g_audio_hw_disabled = 0;
            egomod_log(CARDV_LOG, g_cfg.debug_log,
                       "PWR: AudioIn RESUMED (en=0x%x vol=0x%x depth=0x%x chn=0x%x)",
                       (unsigned)r1, (unsigned)r2, (unsigned)r3, (unsigned)r4);
        }
        pthread_mutex_unlock(&g_pwr_mtx);
    }
    return real_ai_get_frame ? real_ai_get_frame(dev, chn, frm, aec, ms) : -1;
}

int32_t MI_AI_DisableChn(int32_t dev, int32_t chn) {
    resolve_pwr_syms();
    if (g_cfg.enable_audio_sleep && !tls_ai_internal_call && dev == 0 && chn == 0) {
        pthread_mutex_lock(&g_pwr_mtx);
        g_audio_shutting_down = 1;
        g_audio_sleep_want    = 0;
        int already_off       = g_audio_hw_disabled;
        pthread_cond_broadcast(&g_audio_cond);
        pthread_mutex_unlock(&g_pwr_mtx);
        imu_wake_now(); /* Wake KD_IMU from imu_read_buf so cardv shutdown/reboot never hangs! */
        if (already_off) return 0;
    }
    return real_ai_disable_chn ? real_ai_disable_chn(dev, chn) : -1;
}

int32_t MI_AI_Disable(int32_t dev) {
    resolve_pwr_syms();
    if (g_cfg.enable_audio_sleep && !tls_ai_internal_call && dev == 0) {
        pthread_mutex_lock(&g_pwr_mtx);
        g_audio_shutting_down = 1;
        g_audio_sleep_want    = 0;
        int already_off       = g_audio_hw_disabled;
        g_audio_hw_disabled   = 0;
        pthread_cond_broadcast(&g_audio_cond);
        pthread_mutex_unlock(&g_pwr_mtx);
        imu_wake_now();
        if (already_off) return 0;
    }
    return real_ai_disable ? real_ai_disable(dev) : -1;
}

int32_t MI_AI_DeInitDev(int32_t dev) {
    resolve_pwr_syms();
    pthread_mutex_lock(&g_pwr_mtx);
    g_audio_shutting_down = 1;
    g_audio_sleep_want    = 0;
    pthread_cond_broadcast(&g_audio_cond);
    pthread_mutex_unlock(&g_pwr_mtx);
    imu_wake_now();
    return real_ai_deinit_dev ? real_ai_deinit_dev(dev) : -1;
}

static void *power_mgr_thread(void *arg) {
    (void)arg;
    /* Let cardv complete full boot initialization (IMU, AudioIn, Sensor) */
    sleep(11);
    resolve_pwr_syms();

    pthread_mutex_lock(&g_pwr_mtx);
    if (g_last_activity_ms == 0) g_last_activity_ms = egomod_now_ms();
    if (real_snr_get_fps) {
        uint32_t cur = 0;
        if (real_snr_get_fps(0, &cur) == 0 && cur >= 3) {
            g_snr_target_fps = cur;
        }
    }
    pthread_mutex_unlock(&g_pwr_mtx);

    for (;;) {
        sleep(1);
        uint64_t now = egomod_now_ms();

        /* 1. Put IMU FIFO to sleep when idle (not recording video, not shutting down) */
        if (g_cfg.enable_imu_sleep && !g_imu_sleeping && !g_audio_shutting_down &&
            g_venc_video_mask == 0 &&
            (g_last_rec_stop_ms == 0 || (now - g_last_rec_stop_ms) >= 2000ULL)) {
            imu_sleep_now();
        }

        /* 2. Put AudioIn ADC/DMA & AudioIn_Task to sleep when not recording/UVC */
        if (g_cfg.enable_audio_sleep && !g_audio_sleep_want && !g_audio_shutting_down &&
            g_venc_video_mask == 0 && !g_uvc_active &&
            (g_last_rec_stop_ms == 0 || (now - g_last_rec_stop_ms) >= 2000ULL)) {
            pthread_mutex_lock(&g_pwr_mtx);
            if (g_venc_video_mask == 0 && !g_uvc_active && !g_audio_shutting_down) {
                g_audio_sleep_want = 1;
            }
            pthread_mutex_unlock(&g_pwr_mtx);
        }

        /* 3. Smart Sensor Idle FPS throttling (60/120fps -> idle_preview_fps = 30fps) */
        if (g_cfg.enable_sensor_idle && real_snr_set_fps && !g_uvc_mode6_active) {
            uint32_t drop_to = 0;
            pthread_mutex_lock(&g_pwr_mtx);
            if (!g_in_playback && g_venc_video_mask == 0 && !g_uvc_active &&
                !g_snr_idle_throttled && g_snr_target_fps > (uint32_t)g_cfg.idle_preview_fps &&
                (now - g_last_activity_ms) >= (uint64_t)g_cfg.idle_timeout_sec * 1000ULL) {
                drop_to = (uint32_t)g_cfg.idle_preview_fps;
                g_snr_idle_throttled = 1;
            }
            pthread_mutex_unlock(&g_pwr_mtx);

            if (drop_to > 0) {
                tls_snr_internal_call = 1;
                real_snr_set_fps(0, drop_to);
                real_snr_set_fps(1, drop_to);
                tls_snr_internal_call = 0;
                egomod_log(CARDV_LOG, g_cfg.debug_log,
                           "PWR: Sensor IDLE -> %ufps (saved target=%ufps)", drop_to, g_snr_target_fps);
            }
        }

        /* 4. Album Playback: suspend dual OV48B sensors completely (0fps) after 1s */
        if (g_cfg.enable_album_snr_off && g_in_playback && !g_snr_album_disabled &&
            g_venc_video_mask == 0 && !g_uvc_active &&
            g_playback_enter_ms > 0 && (now - g_playback_enter_ms) >= 1000ULL) {
            album_sensors_set(1, "album_idle");
        }

        /* 5. Dynamic 400 MHz CPU cap when idle (>= idle_timeout_sec) or in Album Playback */
        if (g_cfg.enable_idle_cpu_cap && g_venc_video_mask == 0 && !g_uvc_active) {
            int want_low = g_in_playback ||
                           ((now - g_last_activity_ms) >= (uint64_t)g_cfg.idle_timeout_sec * 1000ULL);
            if (want_low) {
                cpu_cap_set(1);
            }
        }

        /* 6. Gentle idle LCD backlight dimming after idle_dim_sec untouched */
        if (g_cfg.enable_idle_dim && g_venc_video_mask == 0 && !g_uvc_active &&
            !g_backlight_dimmed &&
            (now - g_last_activity_ms) >= (uint64_t)g_cfg.idle_dim_sec * 1000ULL) {
            backlight_dim_set(1);
        }
    }
    return NULL;
}

static void handle_focus_query(int sock_fd, const struct sockaddr_un *peer, socklen_t peer_len) {
    egomod_focus_reply_t rep;
    memset(&rep, 0, sizeof(rep));
    rep.magic = EGOMOD_ZOOM_MAGIC;

    uint16_t dac0 = 0, dac1 = 0;
    uint32_t d0 = 0;
    (void)FN_CARDV_VCM_STEP_GET(0, &dac0);
    (void)FN_CARDV_VCM_STEP_GET(1, &dac1);
    rep.dac0 = dac0;
    rep.dac1 = dac1;

    if (dac0 > 0 && FN_CARDV_VCM_DIST_GET(0, &d0) == 0) {
        /*
         * When DAC <= DAC_inf (infinity focus), VFP vcvt.u32.f64 returns 0 (neg)
         * or 0xFFFFFFFF (+Inf). Map those cleanly to focus_max_mm!
         */
        if (d0 == 0 || d0 > (uint32_t)g_cfg.focus_max_mm) {
            d0 = (uint32_t)g_cfg.focus_max_mm;
        } else if (d0 < (uint32_t)g_cfg.focus_min_mm) {
            d0 = (uint32_t)g_cfg.focus_min_mm;
        }
        rep.dist_mm = d0;
    }

    egomod_log(CARDV_LOG, g_cfg.debug_log,
               "AF focus query -> dist=%umm (dac0=%u dac1=%u)",
               rep.dist_mm, rep.dac0, rep.dac1);

    if (peer && peer_len > (socklen_t)sizeof(sa_family_t)) {
        (void)sendto(sock_fd, &rep, sizeof(rep), MSG_DONTWAIT,
                     (const struct sockaddr *)peer, peer_len);
    }
}

/* ---- IPC Receiver Thread ---- */

static void *zoom_ipc_thread(void *arg) {
    (void)arg;
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        egomod_log(CARDV_LOG, g_cfg.debug_log, "socket() failed: %s", strerror(errno));
        return NULL;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t nlen = strlen(EGOMOD_ZOOM_SOCK_NAME);
    addr.sun_path[0] = '\0';
    memcpy(addr.sun_path + 1, EGOMOD_ZOOM_SOCK_NAME, nlen);
    socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nlen);

    if (bind(fd, (const struct sockaddr *)&addr, alen) != 0) {
        egomod_log(CARDV_LOG, g_cfg.debug_log, "bind(\\0%s) failed: %s",
                   EGOMOD_ZOOM_SOCK_NAME, strerror(errno));
        close(fd);
        return NULL;
    }

    egomod_log(CARDV_LOG, g_cfg.debug_log, "Listening on abstract UNIX socket \\0%s",
               EGOMOD_ZOOM_SOCK_NAME);

    egomod_zoom_msg_t msg;
    for (;;) {
        struct sockaddr_un peer;
        socklen_t peer_len = sizeof(peer);
        memset(&peer, 0, sizeof(peer));
        ssize_t n = recvfrom(fd, &msg, sizeof(msg), 0,
                             (struct sockaddr *)&peer, &peer_len);
        if (n != (ssize_t)sizeof(msg)) continue;
        if (msg.magic != EGOMOD_ZOOM_MAGIC) continue;

        if (msg.flags == EGOMOD_FLAG_QUERY_FOCUS) {
            sensor_wake_from_idle("focus_query");
            handle_focus_query(fd, &peer, peer_len);
            continue;
        }
        if (msg.flags == EGOMOD_FLAG_USER_ACTIVITY) {
            sensor_wake_from_idle("touch");
            continue;
        }
        if (msg.flags == EGOMOD_FLAG_VIDEO_CFG) {
            int p = (int)(msg.zoom + 0.5f);
            if (p < 0 || p >= EGOMOD_VIDEO_PRESET_COUNT) p = 0;
            g_rec_preset = p;
            /* Applied lazily at record start: changing sensor mode outside the record/preview state machine blacks out the viewfinder */
            egomod_log(CARDV_LOG, g_cfg.debug_log,
                       "REC_MOD: preset updated -> %d (%s)",
                       p, g_egomod_video_presets[p].label);
            continue;
        }
        if (msg.flags == EGOMOD_FLAG_PLAYBACK_STATE) {
            int pb = (msg.zoom > 0.5f) ? 1 : 0;
            uint64_t now = egomod_now_ms();
            pthread_mutex_lock(&g_pwr_mtx);
            g_in_playback = pb;
            g_last_activity_ms = now;
            if (pb) {
                g_playback_enter_ms  = now;
                g_snr_idle_throttled = 0;
            } else {
                g_playback_enter_ms = 0;
            }
            pthread_mutex_unlock(&g_pwr_mtx);

            backlight_dim_set(0);
            if (!pb) {
                cpu_cap_set(0);
                album_sensors_set(0, "leave_album");
            }
            continue;
        }

        if (!g_cfg.enable_preview_zoom) continue;
        sensor_wake_from_idle("zoom");

        pthread_mutex_lock(&g_mtx);
        if (msg.flags & EGOMOD_FLAG_RESET_ZOOM) {
            apply_preview_zoom_locked(1.0f, 0.5f, 0.5f);
        } else {
            apply_preview_zoom_locked(msg.zoom, msg.pan_x, msg.pan_y);
        }
        pthread_mutex_unlock(&g_mtx);
    }
    return NULL;
}

/* ---- Dynamic UVC Multi-Resolution & 120fps Pipeline Reconfiguration ---- */

typedef struct {
    uint16_t u16Width;
    uint16_t u16Height;
} MI_SYS_WindowSize_t;

typedef struct {
    uint32_t u32OutX;
    uint32_t u32OutY;
    uint32_t u32OutWidth;
    uint32_t u32OutHeight;
    int32_t  s32IsFreeRun;
} MI_VDISP_InputChnAttr_t;

typedef struct {
    uint32_t ePixelFormat;
    uint32_t u32BgColor;
    uint64_t u64pts;
    uint32_t u32FrmRate;
    uint32_t u32Width;
    uint32_t u32Height;
} MI_VDISP_OutputPortAttr_t;

typedef int32_t (*fn_vdisp_dev_t)(uint32_t dev);
typedef int32_t (*fn_vdisp_chn_t)(uint32_t dev, uint32_t chn);
typedef int32_t (*fn_vdisp_set_in_t)(uint32_t dev, uint32_t chn, const MI_VDISP_InputChnAttr_t *attr);
typedef int32_t (*fn_vdisp_get_out_t)(uint32_t dev, uint32_t port, MI_VDISP_OutputPortAttr_t *attr);
typedef int32_t (*fn_vdisp_set_out_t)(uint32_t dev, uint32_t port, const MI_VDISP_OutputPortAttr_t *attr);

typedef struct {
    uint32_t expMinUs;
    uint32_t expMaxUs;
    uint32_t snrGainMin;
    uint32_t snrGainMax;
    uint32_t ispGainMin;
    uint32_t ispGainMax;
} kdISP_AE_RANGE_t;

typedef int (*fn_scl_change_sz_t)(uint32_t dev, uint32_t chn, uint32_t port, MI_SYS_WindowSize_t *sz);
typedef int (*fn_set_sensor_mode_t)(void *self, uint32_t res_idx);
typedef int (*fn_venc_set_res_t)(void *self, uint32_t w, uint32_t h);
typedef int (*fn_venc_set_fps_t)(void *self, uint32_t num, uint32_t den);
typedef int (*fn_venc_set_gop_t)(void *self, uint32_t gop);
typedef int (*fn_venc_void_t)(void *self);
typedef int (*fn_isp_set_ae_t)(uint8_t cam_id, kdISP_AE_RANGE_t *range);
typedef int (*fn_uvc_start_cap_t)(void *dev, uint32_t r1, uint32_t r2, uint32_t r3);
typedef int (*fn_uvc_stop_cap_t)(void *dev);
typedef void *(*fn_uvc_fill_ctrl_t)(void *ctrl, const void *req, int iframe, int iformat);
typedef int (*fn_uvc_init_t)(const char *devpath);
typedef int (*fn_usb_funcs_init_t)(int uvc_mode);
typedef void (*fn_usb_funcs_uninit_t)(void);

#define ADDR_UVC_START_CAP          0x00153094u
#define ADDR_UVC_STOP_CAP           0x00153030u
#define ADDR_UVC_FILL_CTRL          0x00153910u
#define ADDR_UVC_INIT               0x001544a8u
#define ADDR_USB_FUNCS_INIT         0x00124e40u
#define ADDR_USB_FUNCS_UNINIT       0x0012509cu
#define ADDR_UVC_DEV_PTR            ((void *volatile *)0x0040d4c4u)
#define ADDR_UVC_VIDEO_ENC_PTR      ((void *volatile *)0x0040d4c0u)
#define FN_CARDV_UVC_UPDATE_ENC     ((int (*)(void))(0x00154424u | 1u))
#define FN_CARDV_SCL_CHANGE_SIZE    ((fn_scl_change_sz_t)(0x0012a5b4u | 1u))
#define FN_CARDV_SET_SENSOR_MODE    ((fn_set_sensor_mode_t)(0x00139cf8u | 1u))
#define FN_CARDV_VENC_UNINIT        ((fn_venc_void_t)(0x0011c7c4u | 1u))
#define FN_CARDV_VENC_INIT          ((fn_venc_void_t)(0x0011c900u | 1u))
#define FN_CARDV_VENC_SET_RES       ((fn_venc_set_res_t)(0x0011dc24u | 1u))
#define FN_CARDV_VENC_SET_FPS       ((fn_venc_set_fps_t)(0x0011de10u | 1u))
#define FN_CARDV_VENC_SET_GOP       ((fn_venc_set_gop_t)(0x0011e4fcu | 1u))
#define FN_CARDV_ISP_SET_AE_RANGE   ((fn_isp_set_ae_t)(0x00166548u | 1u))

static thumb_hook_t      g_hk_uvc_start;
static thumb_hook_t      g_hk_uvc_stop;
static thumb_hook_t      g_hk_uvc_fill_ctrl;
static thumb_hook_t      g_hk_uvc_init;
static thumb_hook_t      g_hk_usb_funcs_init;
static thumb_hook_t      g_hk_usb_funcs_uninit;
typedef int32_t (*fn_sys_bind2_t)(uint16_t soc, const MI_SYS_ChnPort_t *src, const MI_SYS_ChnPort_t *dst,
                                  uint32_t src_fps, uint32_t dst_fps, uint32_t bind_type, uint32_t bind_param);
static uint64_t          g_cardv_boot_ms      = 0;
static volatile int      g_uvc_force_bind_120 = 0;
static volatile int      g_uvc_vdisp_override    = 0;
static volatile int      g_uvc_vdisp2_started    = 0;
static volatile uint32_t g_uvc_req_w             = 3840;
static volatile uint32_t g_uvc_req_h          = 1080;

/* ---- UVC Focus Absolute control (Camera Terminal selector 0x06) ---- */

#define UVC_IOC_VIDIOC_DQEVENT   0x80805659UL
#define UVC_IOC_SEND_RESPONSE    0x40405501UL
#define UVC_EVT_SETUP            0x08000004u
#define UVC_EVT_DATA             0x08000005u
#define UVC_CTRL_FOCUS_ABS       0x06u
#define UVC_ENTITY_CAMERA_TERM   0x01u
#define UVC_REQ_SET_CUR          0x01u
#define UVC_REQ_GET_CUR          0x81u
#define UVC_REQ_GET_MIN          0x82u
#define UVC_REQ_GET_MAX          0x83u
#define UVC_REQ_GET_RES          0x84u
#define UVC_REQ_GET_LEN          0x85u
#define UVC_REQ_GET_INFO         0x86u
#define UVC_REQ_GET_DEF          0x87u
#define UVC_REQUEST_DATA_SIZE    60u
#define UVC_FOCUS_DEFAULT_MM     1100

typedef struct {
    uint32_t type;
    uint32_t pad;
    uint8_t  data[64];
    uint8_t  tail[56];
} uvc_v4l2_event_t;

typedef struct {
    int32_t length;
    uint8_t data[UVC_REQUEST_DATA_SIZE];
} uvc_request_data_t;

typedef int (*fn_ioctl_t)(int fd, unsigned long request, ...);

static fn_ioctl_t real_ioctl = NULL;
static volatile int g_uvc_event_fd = -1;
static volatile int g_uvc_focus_pending = 0;
static volatile int g_uvc_focus_rsp_pending = 0;
static volatile int g_uvc_focus_manual = 0;
static volatile int g_uvc_focus_mm = UVC_FOCUS_DEFAULT_MM;
static int32_t g_uvc_focus_rsp_len = -EINVAL;
static uint8_t g_uvc_focus_rsp_data[UVC_REQUEST_DATA_SIZE];

static uint16_t uvc_get_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t uvc_get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void uvc_put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)(v >> 8);
}

static int uvc_focus_clamp_mm(int mm) {
    int lo = g_cfg.focus_min_mm;
    int hi = g_cfg.focus_max_mm;
    if (lo < 80) lo = 80;
    if (hi < lo) hi = 5000;
    if (mm < lo) return lo;
    if (mm > hi) return hi;
    return mm;
}

static int uvc_focus_hardware_mm(void) {
    uint32_t dist = 0;
    uint16_t dac = 0;
    (void)FN_CARDV_VCM_STEP_GET(0, &dac);
    if (dac > 0 && FN_CARDV_VCM_DIST_GET(0, &dist) == 0) {
        if (dist == 0 || dist > (uint32_t)g_cfg.focus_max_mm) {
            dist = (uint32_t)uvc_focus_clamp_mm(g_cfg.focus_max_mm);
        }
        return uvc_focus_clamp_mm((int)dist);
    }
    return uvc_focus_clamp_mm(g_uvc_focus_mm);
}

static int uvc_focus_current_mm(void) {
    if (g_uvc_focus_manual) return uvc_focus_clamp_mm(g_uvc_focus_mm);
    return uvc_focus_hardware_mm();
}

static void uvc_focus_apply_mm(int mm) {
    mm = uvc_focus_clamp_mm(mm);
    if (!g_uvc_focus_manual) {
        /* Manual UVC control must win over any touch/autofocus motor loop. */
        int sr = FN_CARDV_STOP_AUTOFOCUS(NULL);
        int mr = FN_CARDV_AF_WORK_MODE(NULL, 0);
        egomod_log(CARDV_LOG, g_cfg.debug_log,
                   "UVC_FOCUS: enter manual mode stopAF=%d mode=%d", sr, mr);
        g_uvc_focus_manual = 1;
    }
    uint32_t c0 = FN_CARDV_VCM_DIST_SET(0, (uint32_t)mm);
    uint32_t c1 = FN_CARDV_VCM_DIST_SET(1, (uint32_t)mm);
    g_uvc_focus_mm = mm;
    egomod_log(CARDV_LOG, g_cfg.debug_log,
               "UVC_FOCUS: SET_CUR %dmm -> code0=%u code1=%u", mm, c0, c1);
}

static void uvc_focus_handle_event(uvc_v4l2_event_t *ev) {
    if (!ev) return;

    if (ev->type == UVC_EVT_DATA) {
        if (!g_uvc_focus_pending) return;
        g_uvc_focus_pending = 0;
        uint32_t payload_len = uvc_get_le32(ev->data);
        if (payload_len >= 2u) {
            uvc_focus_apply_mm((int)uvc_get_le16(ev->data + 4u));
        } else {
            egomod_log(CARDV_LOG, g_cfg.debug_log,
                       "UVC_FOCUS: DATA payload too short (%u)", payload_len);
        }
        return;
    }

    if (ev->type != UVC_EVT_SETUP) return;

    /* A new setup transaction invalidates any stale response from the last one. */
    g_uvc_focus_rsp_pending = 0;
    const uint8_t *setup = ev->data;
    uint8_t  req_type = setup[0];
    uint8_t  request  = setup[1];
    uint16_t wValue   = uvc_get_le16(setup + 2u);
    uint16_t wIndex   = uvc_get_le16(setup + 4u);
    uint16_t wLength  = uvc_get_le16(setup + 6u);

    if ((req_type & 0x60u) != 0x20u || (req_type & 0x1fu) != 0x01u) return;
    if ((wIndex >> 8) != UVC_ENTITY_CAMERA_TERM ||
        (wValue >> 8) != UVC_CTRL_FOCUS_ABS) {
        return;
    }

    uint8_t value[2] = {0, 0};
    int32_t response_len = -EINVAL;

    switch (request) {
    case UVC_REQ_SET_CUR:
        if (wLength != 2u) break;
        g_uvc_focus_pending = 1;
        response_len = 2;
        break;
    case UVC_REQ_GET_CUR:
        if (wLength < 2u) break;
        uvc_put_le16(value, (uint16_t)uvc_focus_current_mm());
        response_len = 2;
        break;
    case UVC_REQ_GET_MIN:
        if (wLength < 2u) break;
        uvc_put_le16(value, (uint16_t)uvc_focus_clamp_mm(g_cfg.focus_min_mm));
        response_len = 2;
        break;
    case UVC_REQ_GET_MAX:
        if (wLength < 2u) break;
        uvc_put_le16(value, (uint16_t)uvc_focus_clamp_mm(g_cfg.focus_max_mm));
        response_len = 2;
        break;
    case UVC_REQ_GET_RES:
        if (wLength < 2u) break;
        uvc_put_le16(value, 1u);
        response_len = 2;
        break;
    case UVC_REQ_GET_DEF:
        if (wLength < 2u) break;
        uvc_put_le16(value, (uint16_t)uvc_focus_clamp_mm(UVC_FOCUS_DEFAULT_MM));
        response_len = 2;
        break;
    case UVC_REQ_GET_LEN:
        uvc_put_le16(value, 2u);
        response_len = 2;
        if (wLength < 2u) response_len = (int32_t)wLength;
        break;
    case UVC_REQ_GET_INFO:
        value[0] = 0x03u; /* GET and SET supported, value is not auto-updated */
        response_len = 1;
        if (wLength < 1u) response_len = 0;
        break;
    default:
        break;
    }

    memset(g_uvc_focus_rsp_data, 0, sizeof(g_uvc_focus_rsp_data));
    if (response_len > 0) {
        size_t n = (size_t)response_len;
        if (n > sizeof(g_uvc_focus_rsp_data)) n = sizeof(g_uvc_focus_rsp_data);
        memcpy(g_uvc_focus_rsp_data, value, n);
    }
    g_uvc_focus_rsp_len = response_len;
    g_uvc_focus_rsp_pending = 1;
    egomod_log(CARDV_LOG, g_cfg.debug_log,
               "UVC_FOCUS: setup type=%02x req=%02x sel=%u len=%u -> rsp=%d",
               req_type, request, (unsigned)(wValue >> 8), wLength, response_len);
}

static fn_ioctl_t get_real_ioctl(void) {
    fn_ioctl_t fn = __atomic_load_n(&real_ioctl, __ATOMIC_ACQUIRE);
    if (!fn) {
        fn = (fn_ioctl_t)dlsym(RTLD_NEXT, "ioctl");
        if (fn) __atomic_store_n(&real_ioctl, fn, __ATOMIC_RELEASE);
    }
    return fn;
}

int ioctl(int fd, unsigned long request, ...) {
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);

    fn_ioctl_t fn = get_real_ioctl();
    if (fn && request == UVC_IOC_SEND_RESPONSE && arg &&
        g_uvc_event_fd >= 0 && fd == g_uvc_event_fd && g_uvc_focus_rsp_pending) {
        uvc_request_data_t resp;
        memset(&resp, 0, sizeof(resp));
        resp.length = g_uvc_focus_rsp_len;
        if (resp.length > 0) {
            size_t n = (size_t)resp.length;
            if (n > sizeof(resp.data)) n = sizeof(resp.data);
            memcpy(resp.data, g_uvc_focus_rsp_data, n);
        }
        g_uvc_focus_rsp_pending = 0;
        return fn(fd, request, &resp);
    }

    int ret = fn ? fn(fd, request, arg) : -1;
    if (ret == 0 && request == UVC_IOC_VIDIOC_DQEVENT && arg &&
        g_uvc_event_fd >= 0 && fd == g_uvc_event_fd) {
        uvc_focus_handle_event((uvc_v4l2_event_t *)arg);
    }
    return ret;
}

int32_t MI_SYS_BindChnPort2(uint16_t soc, const MI_SYS_ChnPort_t *src, const MI_SYS_ChnPort_t *dst,
                            uint32_t src_fps, uint32_t dst_fps, uint32_t bind_type, uint32_t bind_param) {
    static fn_sys_bind2_t real_bind2 = NULL;
    if (!real_bind2) real_bind2 = (fn_sys_bind2_t)dlsym(RTLD_NEXT, "MI_SYS_BindChnPort2");
    if (src && dst) {
        /*
         * Always unlock ISP(33)->SCL(34) bind cap to 120/120 at boot (has zero
         * effect when sensor runs at 30/60fps, and prevents SCL from capping
         * 120fps sensor mode down to 60fps!). Also unlock all UVC pipeline binds
         * when g_uvc_force_bind_120 is set.
         */
        int is_isp_to_scl = (src->eModId == 33u && dst->eModId == 34u);
        int is_uvc_pipe   = g_uvc_force_bind_120 &&
                            (dst->eModId == 33u || dst->eModId == 34u ||
                             dst->eModId == 14u || dst->eModId == 2u);
        if ((is_isp_to_scl || is_uvc_pipe) && (dst_fps > 0 && dst_fps < 120u)) {
            egomod_log(CARDV_LOG, g_cfg.debug_log,
                       "UVC_120: BindChnPort2 mod %u(%u,%u)->%u(%u,%u) fps (%u/%u -> 120/120)",
                       src->eModId, src->u32DevId, src->u32ChnId,
                       dst->eModId, dst->u32DevId, dst->u32ChnId, src_fps, dst_fps);
            src_fps = 120u;
            dst_fps = 120u;
        }
    }
    return real_bind2 ? real_bind2(soc, src, dst, src_fps, dst_fps, bind_type, bind_param) : -1;
}

int32_t MI_VDISP_StartDev(uint32_t dev) {
    static fn_vdisp_dev_t real_start_dev = NULL;
    if (!real_start_dev) real_start_dev = (fn_vdisp_dev_t)dlsym(RTLD_NEXT, "MI_VDISP_StartDev");
    int32_t ret = real_start_dev ? real_start_dev(dev) : -1;
    if (dev == 2u && ret == 0) g_uvc_vdisp2_started = 1;
    return ret;
}

int32_t MI_VDISP_StopDev(uint32_t dev) {
    static fn_vdisp_dev_t real_stop_dev = NULL;
    if (!real_stop_dev) real_stop_dev = (fn_vdisp_dev_t)dlsym(RTLD_NEXT, "MI_VDISP_StopDev");
    int32_t ret = real_stop_dev ? real_stop_dev(dev) : -1;
    if (dev == 2u && ret == 0) g_uvc_vdisp2_started = 0;
    return ret;
}

int32_t MI_VDISP_SetOutputPortAttr(uint32_t dev, uint32_t port, const MI_VDISP_OutputPortAttr_t *attr) {
    static fn_vdisp_set_out_t real_set_out = NULL;
    if (!real_set_out) real_set_out = (fn_vdisp_set_out_t)dlsym(RTLD_NEXT, "MI_VDISP_SetOutputPortAttr");
    if (g_uvc_vdisp_override && dev == 2u && port == 0u && attr) {
        MI_VDISP_OutputPortAttr_t mod = *attr;
        mod.u32Width   = g_uvc_req_w;
        mod.u32Height  = g_uvc_req_h;
        mod.u32FrmRate = g_uvc_req_fps;
        egomod_log(CARDV_LOG, g_cfg.debug_log,
                   "UVC: VDISP2 SetOutputPortAttr (%ux%u@%u -> %ux%u@%u)",
                   attr->u32Width, attr->u32Height, attr->u32FrmRate,
                   mod.u32Width, mod.u32Height, mod.u32FrmRate);
        return real_set_out ? real_set_out(dev, port, &mod) : -1;
    }
    return real_set_out ? real_set_out(dev, port, attr) : -1;
}

int32_t MI_VDISP_SetInputChannelAttr(uint32_t dev, uint32_t chn, const MI_VDISP_InputChnAttr_t *attr) {
    static fn_vdisp_set_in_t  real_set_in  = NULL;
    static fn_vdisp_get_out_t real_get_out = NULL;
    static fn_vdisp_set_out_t real_set_out = NULL;
    if (!real_set_in)  real_set_in  = (fn_vdisp_set_in_t)dlsym(RTLD_NEXT, "MI_VDISP_SetInputChannelAttr");
    if (!real_get_out) real_get_out = (fn_vdisp_get_out_t)dlsym(RTLD_NEXT, "MI_VDISP_GetOutputPortAttr");
    if (!real_set_out) real_set_out = (fn_vdisp_set_out_t)dlsym(RTLD_NEXT, "MI_VDISP_SetOutputPortAttr");

    if (dev == 2u && (chn == 0u || chn == 1u) && attr) {
        MI_VDISP_InputChnAttr_t mod = *attr;
        uint32_t want_w   = g_uvc_vdisp_override ? g_uvc_req_w   : (attr->u32OutWidth * 2u);
        uint32_t want_h   = g_uvc_vdisp_override ? g_uvc_req_h   : attr->u32OutHeight;
        uint32_t want_fps = g_uvc_vdisp_override ? g_uvc_req_fps : 60u;

        /*
         * CRITICAL SigmaStar mi_vdisp quirk: MI_VDISP_CloseDevice(2) retains the
         * previous OutputPortAttr (e.g. 1280x360), and MI_VDISP_SetInputChannelAttr
         * rejects any channel rect exceeding the retained OutputWidth/Height!
         * Because CarDV_VdispModuleInit(2) calls SetInputChannelAttr BEFORE
         * SetOutputPortAttr, switching UP in resolution (e.g. 360P -> 720P/1080P)
         * fails unless we update OutputPortAttr FIRST on chn 0!
         */
        if (chn == 0u && real_get_out && real_set_out) {
            MI_VDISP_OutputPortAttr_t out_attr;
            memset(&out_attr, 0, sizeof(out_attr));
            /*
             * Only pre-expand OutputPortAttr when Vdisp2 was previously configured
             * at a SMALLER resolution (e.g. 1280x360 -> 2560x720 or 3840x1080).
             * At first boot out_attr.u32Width is 0 (uninitialized), so skip!
             */
            if (real_get_out(2, 0, &out_attr) == 0 && out_attr.u32Width > 0 &&
                (out_attr.u32Width < want_w || out_attr.u32Height < want_h)) {
                out_attr.u32Width   = want_w;
                out_attr.u32Height  = want_h;
                out_attr.u32FrmRate = want_fps;
                int pr = real_set_out(2, 0, &out_attr);
                egomod_log(CARDV_LOG, g_cfg.debug_log,
                           "VDISP2: pre-expand OutputPortAttr(%ux%u@%u) rc=%d",
                           want_w, want_h, want_fps, pr);
            }
        }

        if (g_uvc_vdisp_override) {
            uint32_t eye_w = g_uvc_req_w / 2u;
            uint32_t eye_h = g_uvc_req_h;
            mod.u32OutX      = (chn == 0u) ? eye_w : 0u;
            mod.u32OutY      = 0u;
            mod.u32OutWidth  = eye_w;
            mod.u32OutHeight = eye_h;
            int rc = real_set_in ? real_set_in(dev, chn, &mod) : -1;
            egomod_log(CARDV_LOG, g_cfg.debug_log,
                       "UVC: VDISP2 SetInputChn(%u) (%u,%u %ux%u -> %u,%u %ux%u) rc=%d",
                       chn, attr->u32OutX, attr->u32OutY, attr->u32OutWidth, attr->u32OutHeight,
                       mod.u32OutX, mod.u32OutY, mod.u32OutWidth, mod.u32OutHeight, rc);
            return rc;
        }
    }
    return real_set_in ? real_set_in(dev, chn, attr) : -1;
}

static int               g_uvc_custom_active = 0;
static uint32_t          g_uvc_cur_w         = 3840;
static uint32_t          g_uvc_cur_h         = 1080;
static uint32_t          g_uvc_cur_fps       = 30;

typedef struct {
    uint32_t w;
    uint32_t h;
} uvc_res_entry_t;

static const uvc_res_entry_t g_uvc_frames[4] = {
    { 3840, 1080 }, /* bFrameIndex = 1 */
    { 2560,  720 }, /* bFrameIndex = 2 */
    { 1920,  540 }, /* bFrameIndex = 3 */
    { 1280,  360 }, /* bFrameIndex = 4 */
};

static const uint32_t g_uvc_intervals[5] = {
    83333u, 166666u, 333333u, 666666u, 1000000u
};

static uint32_t uvc_pick_interval(uint32_t req_iv) {
    if (req_iv == 0) return 333333u;
    uint32_t best = g_uvc_intervals[0];
    uint32_t best_diff = (req_iv > best) ? (req_iv - best) : (best - req_iv);
    for (int i = 1; i < 5; ++i) {
        uint32_t iv = g_uvc_intervals[i];
        uint32_t d = (req_iv > iv) ? (req_iv - iv) : (iv - req_iv);
        if (d < best_diff) {
            best_diff = d;
            best = iv;
        }
    }
    return best;
}

static void *hooked_uvc_fill_ctrl(void *ctrl, const void *req, int iframe, int iformat) {
    fn_uvc_fill_ctrl_t orig = (fn_uvc_fill_ctrl_t)g_hk_uvc_fill_ctrl.trampoline;
    void *ret = orig ? orig(ctrl, req, iframe, iformat) : ctrl;
    if (!ctrl || !req) return ret;

    /* Host sent SET_CUR PROBE/COMMIT with requested bFrameIndex & dwFrameInterval */
    const uint8_t *r = (const uint8_t *)req;
    uint8_t *c = (uint8_t *)ctrl;
    uint8_t fidx = r[3];
    if (fidx < 1 || fidx > 4) fidx = 1;

    uint32_t req_iv = 0;
    memcpy(&req_iv, r + 4, 4);
    uint32_t iv = uvc_pick_interval(req_iv);
    uint32_t w = g_uvc_frames[fidx - 1].w;
    uint32_t h = g_uvc_frames[fidx - 1].h;
    uint32_t fps = (uint32_t)((10000000u + iv / 2u) / iv);
    uint32_t max_frame = w * h * 2u;

    c[3] = fidx;
    memcpy(c + 4, &iv, 4);
    memcpy(c + 18, &max_frame, 4);

    void *dev = *ADDR_UVC_DEV_PTR;
    if (dev) {
        *(uint32_t *)((uint8_t *)dev + 0x80u) = g_uvc_format_fourcc;
        *(uint32_t *)((uint8_t *)dev + 0x84u) = 0u;
        *(uint32_t *)((uint8_t *)dev + 0x8cu) = w;
        *(uint32_t *)((uint8_t *)dev + 0x90u) = h;
        *(double   *)((uint8_t *)dev + 0x98u) = (double)fps;
        *(uint32_t *)((uint8_t *)dev + 0xa0u) = max_frame;
        if (*(uint32_t *)((uint8_t *)dev + 0x60u) == 1u) {
            /* Bulk transfer mode: update dwMaxPayloadTransferSize too */
            memcpy(c + 22, &max_frame, 4);
        }
    }
    egomod_log(CARDV_LOG, g_cfg.debug_log,
               "UVC_FillCtrl SET_CUR fidx=%u %ux%u@%ufps (req_iv=%u -> iv=%u)",
               (unsigned)fidx, w, h, fps, req_iv, iv);
    return ret;
}

static void vdisp2_update_geometry(uint32_t w, uint32_t h, uint32_t fps) {
    resolve_pwr_syms();
    fn_vdisp_dev_t     vdisp_stop    = (fn_vdisp_dev_t)dlsym(RTLD_NEXT, "MI_VDISP_StopDev");
    fn_vdisp_chn_t     vdisp_dis_in  = (fn_vdisp_chn_t)dlsym(RTLD_NEXT, "MI_VDISP_DisableInputChannel");
    fn_vdisp_chn_t     vdisp_en_in   = (fn_vdisp_chn_t)dlsym(RTLD_NEXT, "MI_VDISP_EnableInputChannel");
    fn_vdisp_set_in_t  vdisp_set_in  = (fn_vdisp_set_in_t)dlsym(RTLD_NEXT, "MI_VDISP_SetInputChannelAttr");
    fn_vdisp_get_out_t vdisp_get_out = (fn_vdisp_get_out_t)dlsym(RTLD_NEXT, "MI_VDISP_GetOutputPortAttr");
    fn_vdisp_set_out_t vdisp_set_out = (fn_vdisp_set_out_t)dlsym(RTLD_NEXT, "MI_VDISP_SetOutputPortAttr");
    if (!vdisp_stop || !vdisp_dis_in || !vdisp_en_in || !vdisp_set_in ||
        !vdisp_get_out || !vdisp_set_out) return;

    MI_VDISP_OutputPortAttr_t out_attr;
    memset(&out_attr, 0, sizeof(out_attr));
    if (vdisp_get_out(2, 0, &out_attr) != 0) {
        out_attr.ePixelFormat = 11u;
        out_attr.u32BgColor   = 0x800080u;
    }
    out_attr.u32Width   = w;
    out_attr.u32Height  = h;
    out_attr.u32FrmRate = fps;

    uint32_t eye_w = w / 2u;
    MI_VDISP_InputChnAttr_t chn0 = { eye_w, 0, eye_w, h, 0 };
    MI_VDISP_InputChnAttr_t chn1 = { 0,     0, eye_w, h, 0 };
    int sp = vdisp_stop(2);
    g_uvc_vdisp2_started = 0;
    vdisp_dis_in(2, 0);
    vdisp_dis_in(2, 1);
    int oo = vdisp_set_out(2, 0, &out_attr);
    int i0 = vdisp_set_in(2, 0, &chn0);
    int i1 = vdisp_set_in(2, 1, &chn1);
    int e0 = vdisp_en_in(2, 0);
    int e1 = vdisp_en_in(2, 1);
    egomod_log(CARDV_LOG, g_cfg.debug_log,
               "UVC: Vdisp2 update %ux%u@%u sp=%d oo=%d i=%d,%d e=%d,%d",
               w, h, fps, sp, oo, i0, i1, e0, e1);
}

static void uvc_reconfigure_pre_start(uint32_t w, uint32_t h, uint32_t fps) {
    if (w < 640 || w > 3840 || h < 240 || h > 1080 || (w & 3u) || (h & 1u)) return;
    if (fps < 10) fps = 30;
    if (fps > 120) fps = 120;

    resolve_pwr_syms();

    /* 1. Set sensor FPS + AE cap (keep mode6 VTS=833 untouched for true 120fps!) */
    if (real_snr_set_fps) {
        if (g_uvc_mode6_active && fps >= 120u) {
            egomod_log(CARDV_LOG, g_cfg.debug_log,
                       "UVC: keep mode6 VTS=833 for true 120fps (skip SetFps)");
        } else {
            tls_snr_internal_call = 1;
            int f0 = real_snr_set_fps(0, fps);
            int f1 = real_snr_set_fps(1, fps);
            tls_snr_internal_call = 0;
            egomod_log(CARDV_LOG, g_cfg.debug_log, "UVC: MI_SNR_SetFps(%u) r0=%d r1=%d", fps, f0, f1);
        }
        pthread_mutex_lock(&g_pwr_mtx);
        g_snr_target_fps     = fps;
        g_snr_idle_throttled = 0;
        g_last_activity_ms   = egomod_now_ms();
        pthread_mutex_unlock(&g_pwr_mtx);
    }
    kdISP_AE_RANGE_t ae = { 1u, 1000000u / fps, 0u, 0u, 0u, 0u };
    int ae0 = FN_CARDV_ISP_SET_AE_RANGE(0, &ae);
    int ae1 = FN_CARDV_ISP_SET_AE_RANGE(1, &ae);
    egomod_log(CARDV_LOG, g_cfg.debug_log, "UVC: setAeRange(maxUs=%u) r0=%d r1=%d", ae.expMaxUs, ae0, ae1);

    /* 2. Resize Scl0 port 0 to per-eye (w/2 x h) BEFORE orig() binds Vdisp2 */
    uint32_t eye_w = w / 2u;
    uint32_t eye_h = h;
    MI_SYS_WindowSize_t eye_sz = { (uint16_t)eye_w, (uint16_t)eye_h };
    int sc0 = FN_CARDV_SCL_CHANGE_SIZE(0, 0, 0, &eye_sz);
    int sc1 = FN_CARDV_SCL_CHANGE_SIZE(0, 1, 0, &eye_sz);
    egomod_log(CARDV_LOG, g_cfg.debug_log, "UVC: pre Scl0(%ux%u) r0=%d r1=%d", eye_w, eye_h, sc0, sc1);

    /*
     * Leave Vdisp2 initialization and binding to stock startVideoEncoder().
     * Reconfiguring it here creates a second bind attempt and makes the
     * subsequent encoder bind fail. The MI_VDISP wrappers already inject
     * the requested output size while stock performs the single bind.
     */
    vdisp2_update_geometry(w, h, fps);

    /* 3. Configure UVC VideoEncoder BEFORE orig() starts it */
    void *enc = *ADDR_UVC_VIDEO_ENC_PTR;
    if (enc) {
        int er = FN_CARDV_VENC_SET_RES(enc, w, h);
        int ef = FN_CARDV_VENC_SET_FPS(enc, fps, 0);
        int eg = FN_CARDV_VENC_SET_GOP(enc, fps);
        egomod_log(CARDV_LOG, g_cfg.debug_log,
                   "UVC: Venc(%p) res=%d fps=%d gop=%d", enc, er, ef, eg);
    }

    g_uvc_cur_w   = w;
    g_uvc_cur_h   = h;
    g_uvc_cur_fps = fps;
}

static void uvc_reinit_encoder_for_mode(uint32_t w, uint32_t h, uint32_t fps) {
    void *enc = *ADDR_UVC_VIDEO_ENC_PTR;
    if (!enc) {
        FN_CARDV_UVC_UPDATE_ENC();
        enc = *ADDR_UVC_VIDEO_ENC_PTR;
    }
    if (!enc) return;

    egomod_log(CARDV_LOG, g_cfg.debug_log,
               "UVC: reinit enc=%p id=%u/%u mode=%u src=%u/%u wh=%ux%u target=%ux%u@%u",
               enc, *(uint32_t *)enc, *(uint32_t *)((uint8_t *)enc + 4u),
               *(uint8_t *)((uint8_t *)enc + 0x48u),
               *(uint32_t *)((uint8_t *)enc + 0x78u),
               *(uint32_t *)((uint8_t *)enc + 0x7cu),
               *(uint32_t *)((uint8_t *)enc + 0x24u),
               *(uint32_t *)((uint8_t *)enc + 0x28u), w, h, fps);
    FN_CARDV_VENC_UNINIT(enc);
    if (g_uvc_format_fourcc == UVC_FOURCC_MJPG) {
        *(uint8_t *)((uint8_t *)enc + 0x48u) = 2u;
        *(uint32_t *)enc = 8u;
    } else {
        *(uint8_t *)((uint8_t *)enc + 0x48u) = 0u;
        *(uint32_t *)enc = 0u;
    }
    FN_CARDV_VENC_INIT(enc);
    FN_CARDV_VENC_SET_RES(enc, w, h);
    FN_CARDV_VENC_SET_FPS(enc, fps, 0);
    FN_CARDV_VENC_SET_GOP(enc, fps);
    int (*venc_get_attr)(uint32_t, uint32_t, void *) =
        (int (*)(uint32_t, uint32_t, void *))dlsym(RTLD_DEFAULT, "MI_VENC_GetChnAttr");
    if (venc_get_attr) {
        uint8_t attr[80];
        memset(attr, 0, sizeof(attr));
        int gr = venc_get_attr(*(uint32_t *)enc,
                               *(uint32_t *)((uint8_t *)enc + 4u), attr);
        egomod_log(CARDV_LOG, g_cfg.debug_log,
                   "UVC: VENC attr rc=%d id=%u/%u wh=%ux%u",
                   gr, *(uint32_t *)enc,
                   *(uint32_t *)((uint8_t *)enc + 4u),
                   *(uint32_t *)(attr + 24u), *(uint32_t *)(attr + 28u));
    }
}

static void uvc_ensure_encoder_for_mode(uint32_t w, uint32_t h, uint32_t fps) {
    void *enc = *ADDR_UVC_VIDEO_ENC_PTR;
    if (!enc) {
        FN_CARDV_UVC_UPDATE_ENC();
        enc = *ADDR_UVC_VIDEO_ENC_PTR;
    }
    if (!enc) return;

    uint32_t want_dev = (g_uvc_format_fourcc == UVC_FOURCC_MJPG) ? 8u : 0u;
    uint8_t  want_mode = (g_uvc_format_fourcc == UVC_FOURCC_MJPG) ? 2u : 0u;
    uint32_t have_dev = *(uint32_t *)enc;
    uint8_t  have_mode = *(uint8_t *)((uint8_t *)enc + 0x48u);
    if (have_dev == want_dev && have_mode == want_mode) return;

    egomod_log(CARDV_LOG, g_cfg.debug_log,
               "UVC: restoring encoder format id=%u mode=%u -> id=%u mode=%u",
               have_dev, have_mode, want_dev, want_mode);
    uvc_reinit_encoder_for_mode(w, h, fps);
}

static int hooked_usb_funcs_init(int uvc_mode) {
    /* KD_USB_UVC_E: 0=mjpeg@30, 1=h264@30, 2=h264@60 */
    g_uvc_format_fourcc = (uvc_mode == 0) ? UVC_FOURCC_MJPG : UVC_FOURCC_H264;
    g_uvc_focus_pending = 0;
    g_uvc_focus_rsp_pending = 0;
    g_uvc_focus_manual = 0;

    /* Match the selected stock UVC mode before cardv opens /dev/video. */
    uint64_t now = egomod_now_ms();
    if (g_cardv_boot_ms > 0 && (now - g_cardv_boot_ms) > 10000ULL) {
        resolve_pwr_syms();
        int init_preset = (uvc_mode == 2) ? 1 : 2; /* H264@60=1080p60, otherwise 1080p30 */
        rec_sync_sensor_mode(init_preset);
        egomod_log(CARDV_LOG, g_cfg.debug_log,
                   "UVC_PreInit(mode=%d): selected sensor mode %d",
                   uvc_mode, g_rec_snr_mode);
    }
    fn_usb_funcs_init_t orig = (fn_usb_funcs_init_t)g_hk_usb_funcs_init.trampoline;
    int ret = orig ? orig(uvc_mode) : -1;
    egomod_log(CARDV_LOG, g_cfg.debug_log,
               "UVC_PreInit(mode=%d): orig=%d enc=%p",
               uvc_mode, ret, *ADDR_UVC_VIDEO_ENC_PTR);
    return ret;
}

static void hooked_usb_funcs_uninit(void) {
    fn_usb_funcs_uninit_t orig = (fn_usb_funcs_uninit_t)g_hk_usb_funcs_uninit.trampoline;
    if (orig) orig();
    g_uvc_event_fd = -1;
    g_uvc_focus_pending = 0;
    g_uvc_focus_rsp_pending = 0;
    g_uvc_focus_manual = 0;
    restore_preview_mode_if_idle("usb_uninit");
}

static int hooked_uvc_init(const char *devpath) {
    /*
     * Fix stock cardv bug: if a previous CarDV_UVC_Init failed to open /dev/video0,
     * g_uvc_dev is left non-NULL with status bit 7 == 0, which CarDV_UVC_Uninit
     * refuses to free and every subsequent CarDV_UVC_Init aborts with "already Init".
     */
    void *dev = *ADDR_UVC_DEV_PTR;
    if (dev) {
        int8_t st = *(const int8_t *)((const uint8_t *)dev + 0x138u);
        if (st >= 0) {
            egomod_log(CARDV_LOG, g_cfg.debug_log, "UVC_Init: clearing zombie g_uvc_dev=%p (st=0x%02x)", dev, (unsigned)(uint8_t)st);
            free(dev);
            *ADDR_UVC_DEV_PTR = NULL;
        }
    }
    /* Wait up to 400ms for mdev to create /dev/video0 (or /dev/video1..3 if minor 0 was busy) */
    char resolved_dev[32] = {0};
    const char *use_path = devpath;
    if (devpath && devpath[0]) {
        for (int i = 0; i < 20; ++i) {
            if (access(devpath, R_OK | W_OK) == 0) {
                use_path = devpath;
                break;
            }
            int found = 0;
            for (int n = 0; n < 4; ++n) {
                snprintf(resolved_dev, sizeof(resolved_dev), "/dev/video%d", n);
                if (access(resolved_dev, R_OK | W_OK) == 0) {
                    use_path = resolved_dev;
                    found = 1;
                    break;
                }
            }
            if (found) break;
            usleep(20000);
        }
        if (use_path != devpath) {
            egomod_log(CARDV_LOG, g_cfg.debug_log, "UVC_Init: %s missing, using %s", devpath, use_path);
        }
    }
    fn_uvc_init_t orig = (fn_uvc_init_t)g_hk_uvc_init.trampoline;
    int ret = orig ? orig(use_path) : -1;
    g_uvc_event_fd = -1;
    g_uvc_focus_pending = 0;
    g_uvc_focus_rsp_pending = 0;
    if (ret == 0) {
        void *active = *ADDR_UVC_DEV_PTR;
        if (active) g_uvc_event_fd = *(const int *)active;
    }
    if (ret != 0) {
        void *d2 = *ADDR_UVC_DEV_PTR;
        if (d2 && *(const int8_t *)((const uint8_t *)d2 + 0x138u) >= 0) {
            free(d2);
            *ADDR_UVC_DEV_PTR = NULL;
        }
    }
    return ret;
}

static int hooked_uvc_start_capture(void *dev, uint32_t r1, uint32_t r2, uint32_t r3) {
    uint32_t w = 3840, h = 1080, fps = 30;
    int is_custom = 0;
    if (dev) {
        w   = *(const uint32_t *)((const uint8_t *)dev + 0x8cu);
        h   = *(const uint32_t *)((const uint8_t *)dev + 0x90u);
        double fps_d = *(const double *)((const uint8_t *)dev + 0x98u);
        fps = (fps_d >= 1.0 && fps_d <= 300.0) ? (uint32_t)(fps_d + 0.5) : 30u;
        egomod_log(CARDV_LOG, g_cfg.debug_log, "UVC_StartCapture negotiated %ux%u@%ufps", w, h, fps);

        pthread_mutex_lock(&g_pwr_mtx);
        g_uvc_active = 1;
        pthread_mutex_unlock(&g_pwr_mtx);
        album_sensors_set(0, "uvc_start");
        cpu_cap_set(0);
        backlight_dim_set(0);
        audio_wake_now();

        int sensor_preset = (fps >= 120u) ? 3 : ((fps <= 30u) ? 2 : 1);
        rec_sync_sensor_mode(sensor_preset);
        /* Sensor-mode switches reset the UVC VENC to its default codec. */
        uvc_ensure_encoder_for_mode(w, h, fps);
        is_custom = (w != 3840 || h != 1080 || fps > 60);
        if (is_custom || g_uvc_custom_active) {
            uvc_reconfigure_pre_start(w, h, fps);
            g_uvc_req_w          = w;
            g_uvc_req_h          = h;
            g_uvc_req_fps        = fps;
            g_uvc_vdisp_override = 1;
            g_uvc_custom_active  = is_custom;
        }
    }
    fn_uvc_start_cap_t orig = (fn_uvc_start_cap_t)g_hk_uvc_start.trampoline;
    int ret = orig ? orig(dev, r1, r2, r3) : 0;
    egomod_log(CARDV_LOG, g_cfg.debug_log,
               "UVC_StartCapture pipeline ret=%d", ret);
    g_uvc_vdisp_override = 0;
    if (!g_uvc_vdisp2_started) {
        fn_vdisp_dev_t vdisp_start = (fn_vdisp_dev_t)dlsym(RTLD_NEXT, "MI_VDISP_StartDev");
        if (vdisp_start) {
            int st = vdisp_start(2);
            if (st == 0) g_uvc_vdisp2_started = 1;
            egomod_log(CARDV_LOG, g_cfg.debug_log, "UVC: post Vdisp2 StartDev rc=%d", st);
        }
    }
    return ret;
}

static int hooked_uvc_stop_capture(void *dev) {
    fn_uvc_stop_cap_t orig = (fn_uvc_stop_cap_t)g_hk_uvc_stop.trampoline;
    int ret = orig ? orig(dev) : 0;
    pthread_mutex_lock(&g_pwr_mtx);
    g_uvc_active = 0;
    g_last_rec_stop_ms = egomod_now_ms();
    pthread_mutex_unlock(&g_pwr_mtx);
    restore_preview_mode_if_idle("uvc_stop");
    return ret;
}

typedef int (*fn_venc_set_bitrate_t)(void *self, uint32_t bps);
typedef int (*fn_muxer_set_fps_t)(uint8_t chn, uint16_t num, uint16_t den, uint8_t b_slow, uint32_t slow_status);
typedef int (*fn_record_start_t)(const char *path, uint32_t len);
typedef int (*fn_start_preview_t)(void *self, int mode);

#define ADDR_START_PREVIEW          0x00139628u
#define ADDR_RECORD_START           0x001446f4u
#define ADDR_VENC_ARRAY             ((void *volatile *)0x0040d628u)
#define FN_CARDV_VENC_SET_BITRATE   ((fn_venc_set_bitrate_t)(0x0011e3ccu | 1u))
#define FN_CARDV_MUXER_SET_FPS      ((fn_muxer_set_fps_t)(0x00144f1cu | 1u))
#define FN_CARDV_VDISP_UNINIT       ((int (*)(int))(0x001509e4u | 1u))
#define FN_CARDV_VDISP_BIND         ((int (*)(int, uint8_t))(0x00151160u | 1u))
#define FN_CARDV_VENC_BIND          ((int (*)(void *, uint8_t))(0x0011c604u | 1u))

static thumb_hook_t g_hk_start_preview;
static thumb_hook_t g_hk_record_start;

static int load_rec_preset_file(void) {
    FILE *fp = fopen(EGOMOD_VIDEO_CFG_PATH, "r");
    if (!fp) return 0;
    int v = 0;
    if (fscanf(fp, "%d", &v) != 1) v = 0;
    fclose(fp);
    if (v < 0 || v >= EGOMOD_VIDEO_PRESET_COUNT) v = 0;
    return v;
}

static void rec_fix_preview_scl_crop(void) {
    /*
     * After switching sensor resolution (e.g. 1920x1080 -> 1280x720 in mode 6),
     * stock Scl0 preview port 1 may still carry a stale 1600x912 input crop rect
     * (> 1280x720!), causing mi_scl to stall the viewfinder. Clearing the crop rect
     * to (0,0,0,0) makes HWScl1 hardware-scale the full sensor frame cleanly to LCD!
     */
    resolve_sstar_syms();
    if (!real_scl_get_outparam || !real_scl_set_outparam) return;
    for (uint32_t chn = 0; chn < 2u; ++chn) {
        MI_SCL_OutPortParam_t p;
        memset(&p, 0, sizeof(p));
        if (real_scl_get_outparam(PREVIEW_SCL0_DEV, chn, PREVIEW_SCL0_PORT, &p) == 0 &&
            p.u16OutWidth >= 320 && p.u16OutHeight >= 240) {
            p.stSCLOutCropRect.u16X      = 0;
            p.stSCLOutCropRect.u16Y      = 0;
            p.stSCLOutCropRect.u16Width  = 0;
            p.stSCLOutCropRect.u16Height = 0;
            if (real_scl_disable_port) real_scl_disable_port(PREVIEW_SCL0_DEV, chn, PREVIEW_SCL0_PORT);
            int sr = real_scl_set_outparam(PREVIEW_SCL0_DEV, chn, PREVIEW_SCL0_PORT, &p);
            if (real_scl_enable_port)  real_scl_enable_port(PREVIEW_SCL0_DEV, chn, PREVIEW_SCL0_PORT);
            egomod_log(CARDV_LOG, g_cfg.debug_log,
                       "REC_MOD: cleared Scl0(0,%u,1) crop -> full frame (out=%ux%u rc=%d)",
                       chn, p.u16OutWidth, p.u16OutHeight, sr);
        }
    }
    pthread_mutex_lock(&g_mtx);
    g_base_live_valid = 0;
    pthread_mutex_unlock(&g_mtx);
}

static void rec_sync_sensor_mode(int preset_idx) {
    pthread_mutex_lock(&g_rec_mtx);
    resolve_pwr_syms();
    uint32_t fps = 60, snr_mode = 3;
    if (preset_idx > 0 && preset_idx < EGOMOD_VIDEO_PRESET_COUNT) {
        fps      = g_egomod_video_presets[preset_idx].fps;
        snr_mode = g_egomod_video_presets[preset_idx].snr_mode;
    }

    if ((int)snr_mode != g_rec_snr_mode) {
        if (fps > 60u) {
            g_uvc_force_bind_120 = 1;
            g_uvc_mode6_active   = 1;
            g_uvc_req_fps        = fps;
            int sr = FN_CARDV_SET_SENSOR_MODE(NULL, snr_mode);
            if (sr == 0) g_rec_snr_mode = (int)snr_mode;
            egomod_log(CARDV_LOG, g_cfg.debug_log,
                       "REC_MOD: setSensorMode(%u, VTS=833) rc=%d", snr_mode, sr);
        } else {
            g_uvc_force_bind_120 = 0;
            g_uvc_mode6_active   = 0;
            g_uvc_req_fps        = fps;
            int sr = FN_CARDV_SET_SENSOR_MODE(NULL, snr_mode);
            if (sr == 0) g_rec_snr_mode = (int)snr_mode;
            if (real_snr_set_fps) {
                tls_snr_internal_call = 1;
                real_snr_set_fps(0, fps);
                real_snr_set_fps(1, fps);
                tls_snr_internal_call = 0;
            }
            egomod_log(CARDV_LOG, g_cfg.debug_log,
                       "REC_MOD: restore setSensorMode(%u, %ufps) rc=%d", snr_mode, fps, sr);
        }
        rec_fix_preview_scl_crop();
    } else if (fps <= 60u && real_snr_set_fps) {
        g_uvc_force_bind_120 = 0;
        g_uvc_mode6_active   = 0;
        g_uvc_req_fps        = fps;
        tls_snr_internal_call = 1;
        real_snr_set_fps(0, fps);
        real_snr_set_fps(1, fps);
        tls_snr_internal_call = 0;
    }

    kdISP_AE_RANGE_t ae = { 1u, 1000000u / fps, 0u, 0u, 0u, 0u };
    (void)FN_CARDV_ISP_SET_AE_RANGE(0, &ae);
    (void)FN_CARDV_ISP_SET_AE_RANGE(1, &ae);
    pthread_mutex_unlock(&g_rec_mtx);

    pthread_mutex_lock(&g_pwr_mtx);
    g_snr_target_fps     = fps;
    g_snr_idle_throttled = 0;
    g_last_activity_ms   = egomod_now_ms();
    pthread_mutex_unlock(&g_pwr_mtx);
}

static void restore_preview_mode_if_idle(const char *reason) {
    int should_restore = 0;
    pthread_mutex_lock(&g_pwr_mtx);
    if (g_venc_video_mask == 0 && !g_uvc_active && !g_in_settings_3fps &&
        (g_rec_custom_used || g_uvc_mode6_active || g_rec_snr_mode != 3)) {
        should_restore = 1;
    }
    pthread_mutex_unlock(&g_pwr_mtx);
    if (!should_restore) return;

    egomod_log(CARDV_LOG, g_cfg.debug_log,
               "PWR: restore preview mode 3 after %s (was mode %d)",
               reason ? reason : "stream_stop", g_rec_snr_mode);
    g_skip_pad1_fps_once = 0;
    rec_sync_sensor_mode(0);
    if (g_rec_snr_mode == 3) {
        pthread_mutex_lock(&g_pwr_mtx);
        g_rec_custom_used = 0;
        pthread_mutex_unlock(&g_pwr_mtx);
    }
}

static void rec_apply_encoder_only(int preset_idx) {
    uint32_t w = 3840, h = 1080, fps = 60, bitrate = 60000000;
    if (preset_idx > 0 && preset_idx < EGOMOD_VIDEO_PRESET_COUNT) {
        const egomod_video_preset_t *p = &g_egomod_video_presets[preset_idx];
        w = p->w; h = p->h; fps = p->fps; bitrate = p->bitrate;
    }

    /*
     * Let cardv's own MI_VideoEncoder::startVideoEncoder run CarDV_VdispModuleInit(2)
     * + CarDV_VdispModuleBind(2, 1) naturally! We just:
     *   1. Ensure Vdisp2 is cleanly uninited (no-op if stopVideoEncoder already closed it),
     *   2. Set g_uvc_vdisp_override so our LD_PRELOAD MI_VDISP_SetInputChannelAttr /
     *      SetOutputPortAttr wrappers inject w x h @ fps during CarDV_VdispModuleInit(2),
     *   3. Resize Scl0(port 0) and Venc0 + MuxerFps.
     */
    g_uvc_req_w          = w;
    g_uvc_req_h          = h;
    g_uvc_req_fps        = fps;
    g_uvc_vdisp_override = (preset_idx > 0) ? 1 : 0;
    g_uvc_force_bind_120 = (fps > 60u) ? 1 : 0;

    void *venc0 = ADDR_VENC_ARRAY[0];
    int vb = venc0 ? FN_CARDV_VENC_BIND(venc0, 0) : 0;
    int ub = FN_CARDV_VDISP_BIND(2, 0);
    int ui = FN_CARDV_VDISP_UNINIT(2);

    uint32_t eye_w = w / 2u;
    uint32_t eye_h = h;
    MI_SYS_WindowSize_t eye_sz = { (uint16_t)eye_w, (uint16_t)eye_h };
    int sc0 = FN_CARDV_SCL_CHANGE_SIZE(0, 0, 0, &eye_sz);
    int sc1 = FN_CARDV_SCL_CHANGE_SIZE(0, 1, 0, &eye_sz);

    int er = -1, ef = -1, eg = -1, eb = -1;
    if (venc0) {
        er = FN_CARDV_VENC_SET_RES(venc0, w, h);
        ef = FN_CARDV_VENC_SET_FPS(venc0, fps, 1);
        eg = FN_CARDV_VENC_SET_GOP(venc0, fps);
        eb = FN_CARDV_VENC_SET_BITRATE(venc0, bitrate);
    }
    int mf = FN_CARDV_MUXER_SET_FPS(0, (uint16_t)fps, 1, 0, 0);
    egomod_log(CARDV_LOG, g_cfg.debug_log,
               "REC_MOD: native enc %ux%u@%ufps br=%u (vb=%d ub=%d ui=%d scl=%d,%d venc=%p r=%d f=%d g=%d b=%d mux=%d)",
               w, h, fps, bitrate, vb, ub, ui, sc0, sc1, venc0, er, ef, eg, eb, mf);
}

static int hooked_start_preview(void *self, int mode) {
    /*
     * Runs strictly serialized on cardv's own RPC thread when eagle exits Settings
     * and restarts the viewfinder! Applying any pending sensor-mode switch HERE
     * before stock StartPreview avoids both background-thread races and record-start lag.
     */
    if (g_in_settings_3fps && g_cardv_boot_ms > 0 &&
        (egomod_now_ms() - g_cardv_boot_ms) > 12000ULL) {
        g_in_settings_3fps = 0;
        int want = g_rec_preset;
        int want_mode = (want > 0 && want < EGOMOD_VIDEO_PRESET_COUNT)
                            ? (int)g_egomod_video_presets[want].snr_mode
                            : 3;
        if (want_mode != g_rec_snr_mode) {
            egomod_log(CARDV_LOG, g_cfg.debug_log,
                       "REC_MOD: StartPreview(Settings exit) -> syncing preset %d (mode %d->%d)",
                       want, g_rec_snr_mode, want_mode);
            rec_sync_sensor_mode(want);
        }
    }
    fn_start_preview_t orig = (fn_start_preview_t)g_hk_start_preview.trampoline;
    return orig ? orig(self, mode) : -1;
}

static int hooked_record_start(const char *path, uint32_t len) {
    int p = g_rec_preset;
    if (p > 0 && p < EGOMOD_VIDEO_PRESET_COUNT) {
        rec_sync_sensor_mode(p); /* no-op if already switched on Settings exit! */
        rec_apply_encoder_only(p);
        pthread_mutex_lock(&g_pwr_mtx);
        g_rec_custom_used = 1;
        pthread_mutex_unlock(&g_pwr_mtx);
    } else if (g_rec_custom_used) {
        rec_sync_sensor_mode(0);
        rec_apply_encoder_only(0);
        pthread_mutex_lock(&g_pwr_mtx);
        g_rec_custom_used = 0;
        pthread_mutex_unlock(&g_pwr_mtx);
    }
    fn_record_start_t orig = (fn_record_start_t)g_hk_record_start.trampoline;
    return orig ? orig(path, len) : -1;
}

static int is_cardv_process(void) {
    char exe[256];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0) return 0;
    exe[n] = '\0';
    const char *base = strrchr(exe, '/');
    base = base ? (base + 1) : exe;
    return (strcmp(base, "cardv") == 0);
}

__attribute__((constructor))
static void egomod_cardv_init(void) {
    if (!is_cardv_process()) {
        return;
    }

    egomod_cfg_load(&g_cfg, CFG_PATH);
    if (!g_cfg.enable_preview_zoom && !g_cfg.enable_stepless_focus &&
        !g_cfg.enable_imu_sleep && !g_cfg.enable_audio_sleep && !g_cfg.enable_sensor_idle &&
        !g_cfg.enable_album_snr_off && !g_cfg.enable_idle_cpu_cap && !g_cfg.enable_idle_dim) {
        return;
    }

    pthread_condattr_t cattr;
    if (pthread_condattr_init(&cattr) == 0) {
        if (pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC) == 0 &&
            pthread_cond_init(&g_audio_cond, &cattr) == 0) {
            g_audio_cond_mono = 1;
        }
        pthread_condattr_destroy(&cattr);
    }

    egomod_log(CARDV_LOG, g_cfg.debug_log,
               "=== libegomod_cardv v8 loaded (pid=%d, imu_slp=%d, aud_slp=%d, snr_idle=%d, alb_off=%d, dim=%d) ===",
               (int)getpid(), g_cfg.enable_imu_sleep, g_cfg.enable_audio_sleep,
               g_cfg.enable_sensor_idle, g_cfg.enable_album_snr_off, g_cfg.enable_idle_dim);

    g_cardv_boot_ms = egomod_now_ms();
    g_rec_preset    = load_rec_preset_file();

    /* Install Thumb-2 hooks for dynamic UVC multi-resolution, 120fps & custom video recording */
    thumb_hook_install(&g_hk_usb_funcs_init, (uintptr_t)ADDR_USB_FUNCS_INIT, (void *)hooked_usb_funcs_init,    1);
    thumb_hook_install(&g_hk_uvc_init,       (uintptr_t)ADDR_UVC_INIT,       (void *)hooked_uvc_init,          1);
    thumb_hook_install(&g_hk_uvc_fill_ctrl,  (uintptr_t)ADDR_UVC_FILL_CTRL,  (void *)hooked_uvc_fill_ctrl,     1);
    thumb_hook_install(&g_hk_uvc_start,      (uintptr_t)ADDR_UVC_START_CAP,  (void *)hooked_uvc_start_capture, 1);
    thumb_hook_install(&g_hk_uvc_stop,       (uintptr_t)ADDR_UVC_STOP_CAP,   (void *)hooked_uvc_stop_capture,  1);
    thumb_hook_install(&g_hk_usb_funcs_uninit, (uintptr_t)ADDR_USB_FUNCS_UNINIT, (void *)hooked_usb_funcs_uninit, 1);
    thumb_hook_install(&g_hk_start_preview,  (uintptr_t)ADDR_START_PREVIEW,  (void *)hooked_start_preview,     1);
    thumb_hook_install(&g_hk_record_start,   (uintptr_t)ADDR_RECORD_START,   (void *)hooked_record_start,      1);

    pthread_t th;
    if (pthread_create(&th, NULL, zoom_ipc_thread, NULL) == 0) {
        pthread_detach(th);
    }
    if (g_cfg.enable_imu_sleep || g_cfg.enable_audio_sleep || g_cfg.enable_sensor_idle ||
        g_cfg.enable_album_snr_off || g_cfg.enable_idle_cpu_cap || g_cfg.enable_idle_dim) {
        pthread_t pth;
        if (pthread_create(&pth, NULL, power_mgr_thread, NULL) == 0) {
            pthread_detach(pth);
        }
    }
}
