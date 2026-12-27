#include "focus_mod.h"
#include "zoom_mod.h"
#include "thumb_hook.h"
#include "egomod_config.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>

#define FOCUS_LOG "/tmp/egomod_eagle.log"

/*
 * Binary-verified fixed virtual addresses in eagle (ET_EXEC, update_v3.0.17.ego).
 */
#define ADDR_FOCUSCELL_SETVALUELIST       0x004c5c74u
#define ADDR_FOCUSCELL_SETVALUE           0x004c5c80u
#define ADDR_FOCUSCELL_SETAFSTATE         0x004c5ca8u
#define ADDR_OCULARFOCUSCELL_SETVALUELIST 0x004e8d74u
#define ADDR_CIRCLEHSLIDER_CALCPOS        0x00787718u
#define ADDR_CIRCLEHSLIDER_PAINTCIRCLE    0x00787898u
#define ADDR_FOCUSWIDGETPRIV_SETFOCUS     0x004c61f0u
#define ADDR_OCULARFOCUSWPRIV_SETFOCUS    0x004e91e4u
#define ADDR_GETNEXTFOCUSVAL_INT_BOOL     0x003bdb28u
#define ADDR_GETNEXTFOCUSVAL_BOOL         0x003bdc70u
#define ADDR_PREVIEWWIDGET_SETFOCUSVIS    0x004c3a0cu
#define ADDR_FOCUSWIDGET_ONENTER          0x004c6e40u
#define ADDR_CAMFOCUS_AFFINISHED          0x0052a03cu

/* Qt5 structs (ARM32 ABI verified in eagle) */
typedef struct {
    int x1, y1, x2, y2; /* inclusive Qt QRect */
} qt_rect_t;

typedef struct {
    double x, y, w, h;  /* Qt QRectF */
} qt_rectf_t;

typedef struct {
    uint32_t cspec;     /* 1 = QColor::Rgb */
    uint16_t a, r, g, b, pad;
} qt_color_t;

/* Internal Qt5 helper functions in eagle (Thumb bit set) */
typedef void *(*fn_qstring_from_utf8_t)(const char *str, int size);
typedef void  (*fn_qstring_dtor_t)(void *qstr);
typedef void  (*fn_qlabel_settext_t)(void *qlabel, const void *qstr);
typedef void  (*fn_qwidget_update_t)(void *qwidget);
typedef void  (*fn_qwidget_setgeom_t)(void *qwidget, const qt_rect_t *rect);
typedef int   (*fn_camfocus_is_af_t)(const void *svc);
typedef int   (*fn_camfocus_get_val_t)(const void *svc);

/* QPainter / QPainterPath / QBrush helpers verified in CircleHSlider & RoundVSlider */
typedef void  (*fn_qpainter_setrh_t)(void *painter, int hint, int on);
typedef void  (*fn_qpath_ctor_t)(void *path);
typedef void  (*fn_qpath_dtor_t)(void *path);
typedef void  (*fn_qpath_addrect_t)(void *path, const qt_rectf_t *r);
typedef void  (*fn_qpath_addellipse_t)(void *path, const qt_rectf_t *r);
typedef void  (*fn_qbrush_ctor_t)(void *brush, const qt_color_t *color, int style);
typedef void  (*fn_qbrush_dtor_t)(void *brush);
typedef void  (*fn_qpainter_fillpath_t)(void *painter, const void *path, const void *brush);

#define FN_QSTRING_FROM_UTF8   ((fn_qstring_from_utf8_t)(0x00ff7374u | 1u))
#define FN_QSTRING_DTOR        ((fn_qstring_dtor_t)(0x00385714u | 1u))
#define FN_QLABEL_SETTEXT      ((fn_qlabel_settext_t)(0x00a9b638u | 1u))
#define FN_QWIDGET_UPDATE      ((fn_qwidget_update_t)(0x00a2d3ccu | 1u))
#define FN_QWIDGET_SETGEOM     ((fn_qwidget_setgeom_t)(0x00a33bccu | 1u))
#define FN_CAMFOCUS_IS_AF      ((fn_camfocus_is_af_t)(0x003bdc68u | 1u))
#define FN_CAMFOCUS_GET_VAL    ((fn_camfocus_get_val_t)(0x003bdb20u | 1u))

#define FN_QPAINTER_SETRH      ((fn_qpainter_setrh_t)(0x00d4cd28u | 1u))
#define FN_QPATH_CTOR          ((fn_qpath_ctor_t)(0x00d592a4u | 1u))
#define FN_QPATH_DTOR          ((fn_qpath_dtor_t)(0x00d59380u | 1u))
#define FN_QPATH_ADDRECT       ((fn_qpath_addrect_t)(0x00d5a740u | 1u))
#define FN_QPATH_ADDELLIPSE    ((fn_qpath_addellipse_t)(0x00d5cea0u | 1u))
#define FN_QBRUSH_CTOR         ((fn_qbrush_ctor_t)(0x00d057b0u | 1u))
#define FN_QBRUSH_DTOR         ((fn_qbrush_dtor_t)(0x00d04a14u | 1u))
#define FN_QPAINTER_FILLPATH   ((fn_qpainter_fillpath_t)(0x00d523c0u | 1u))

/* Original stock 6 focus stops (mm) used by legacy icon/QSS tables */
static const int k_stock_stops[6] = { 300, 400, 500, 1100, 2000, 5000 };

/* Fine 22-step diopter-uniform table (8 cm .. 500 cm) for +/- buttons & Ocular mode */
static const int k_fine_stops[] = {
    80, 90, 100, 110, 125, 140, 160, 185, 215, 250,
    300, 360, 440, 540, 680, 880, 1150, 1500, 2000, 2800, 4000, 5000
};
#define NUM_FINE_STOPS ((int)(sizeof(k_fine_stops) / sizeof(k_fine_stops[0])))

/* Visual reference tick distances along the stepless track (mm) */
static const int k_ref_ticks_mm[] = { 80, 150, 300, 500, 1000, 5000 };
#define NUM_REF_TICKS ((int)(sizeof(k_ref_ticks_mm) / sizeof(k_ref_ticks_mm[0])))

static egomod_cfg_t g_cfg;

static void *g_focus_cell        = NULL;
static void *g_focus_slider      = NULL;
static void *g_unit_label_cm     = NULL;
static void *g_unit_label_ft     = NULL;
static void *g_ocular_slider     = NULL;

static volatile int g_cur_focus_mm    = 1100;
static volatile int g_focus_panel_vis = 0;

/* Hook objects */
static thumb_hook_t hk_fc_setlist;
static thumb_hook_t hk_fc_setval;
static thumb_hook_t hk_fc_setafstate;
static thumb_hook_t hk_ofc_setlist;
static thumb_hook_t hk_slider_calcpos;
static thumb_hook_t hk_slider_paint;
static thumb_hook_t hk_fw_setfocus;
static thumb_hook_t hk_ofw_setfocus;
static thumb_hook_t hk_nextval_ib;
static thumb_hook_t hk_nextval_b;
static thumb_hook_t hk_pv_setfocusvis;
static thumb_hook_t hk_fw_onenter;
static thumb_hook_t hk_af_finished;

static int g_fq_sock = -1;

/* ---- Optical diopter mapping: linear in 1/d (matches VCM DAC physics!) ---- */

static int slider_t_to_mm(double t) {
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    double inv_min = 1.0 / (double)g_cfg.focus_min_mm;
    double inv_max = 1.0 / (double)g_cfg.focus_max_mm;
    double inv_d   = inv_min * (1.0 - t) + inv_max * t;
    if (inv_d <= 1e-9) return g_cfg.focus_max_mm;
    int mm = (int)lround(1.0 / inv_d);
    if (mm < g_cfg.focus_min_mm) mm = g_cfg.focus_min_mm;
    if (mm > g_cfg.focus_max_mm) mm = g_cfg.focus_max_mm;
    return mm;
}

static double mm_to_slider_t(int mm) {
    if (mm <= g_cfg.focus_min_mm) return 0.0;
    if (mm >= g_cfg.focus_max_mm) return 1.0;
    double inv_min = 1.0 / (double)g_cfg.focus_min_mm;
    double inv_max = 1.0 / (double)g_cfg.focus_max_mm;
    double inv_d   = 1.0 / (double)mm;
    double t = (inv_min - inv_d) / (inv_min - inv_max);
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    return t;
}

static int nearest_stock_stop(int mm) {
    int best = k_stock_stops[0];
    int best_diff = mm > best ? (mm - best) : (best - mm);
    for (int i = 1; i < 6; i++) {
        int d = mm > k_stock_stops[i] ? (mm - k_stock_stops[i]) : (k_stock_stops[i] - mm);
        if (d < best_diff) {
            best_diff = d;
            best = k_stock_stops[i];
        }
    }
    return best;
}

/* ---- Qt5 UI Helpers ---- */

static void set_qlabel_ascii(void *qlabel, const char *text) {
    if (!qlabel || !text) return;
    void *qstr = FN_QSTRING_FROM_UTF8(text, (int)strlen(text));
    if (!qstr) return;
    FN_QLABEL_SETTEXT(qlabel, &qstr);
    FN_QSTRING_DTOR(&qstr);
}

static void relayout_focus_cell_widgets(void) {
    /*
     * Stock FocusCell (width=320, height=54) gave unitLabel only 20px (x=240..259),
     * clipping "13.9cm" -> "3.9cr". The QooCam EGO LCD also has a diagonal corner
     * chamfer on the bottom-right (starting around x~284 at the bottom), so place
     * the widened readout labels at x=220..286 (cm, 67px) and x=220..280 (ft, 61px)
     * to fit "500cm"/"16.4ft" cleanly inside the visible bezel!
     */
    if (g_focus_slider) {
        qt_rect_t r = { 42, 4, 216, 47 }; /* w=175, h=44 */
        FN_QWIDGET_SETGEOM(g_focus_slider, &r);
    }
    if (g_unit_label_cm) {
        qt_rect_t r = { 220, 4, 286, 24 }; /* w=67, h=21 */
        FN_QWIDGET_SETGEOM(g_unit_label_cm, &r);
    }
    if (g_unit_label_ft) {
        qt_rect_t r = { 220, 27, 280, 47 }; /* w=61, h=21 */
        FN_QWIDGET_SETGEOM(g_unit_label_ft, &r);
    }
}

static void update_focus_readout_labels(int mm) {
    char cm_buf[32];
    char ft_buf[32];
    double cm = (double)mm / 10.0;
    double ft = (double)mm / 304.8;

    if (mm < 300) {
        snprintf(cm_buf, sizeof(cm_buf), "%.1fcm", cm);
        snprintf(ft_buf, sizeof(ft_buf), "%.2fft", ft);
    } else if (mm < 1000) {
        snprintf(cm_buf, sizeof(cm_buf), "%.0fcm", cm);
        snprintf(ft_buf, sizeof(ft_buf), "%.1fft", ft);
    } else if (mm < 10000) {
        snprintf(cm_buf, sizeof(cm_buf), "%.2fm", (double)mm / 1000.0);
        snprintf(ft_buf, sizeof(ft_buf), "%.1fft", ft);
    } else {
        snprintf(cm_buf, sizeof(cm_buf), "%.1fm", (double)mm / 1000.0);
        snprintf(ft_buf, sizeof(ft_buf), "%.0fft", ft);
    }

    set_qlabel_ascii(g_unit_label_cm, cm_buf);
    set_qlabel_ascii(g_unit_label_ft, ft_buf);
}

static qt_color_t make_qcolor(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    qt_color_t c;
    c.cspec = 1; /* QColor::Rgb */
    c.a     = (uint16_t)a * 257u;
    c.r     = (uint16_t)r * 257u;
    c.g     = (uint16_t)g * 257u;
    c.b     = (uint16_t)b * 257u;
    c.pad   = 0;
    return c;
}

static void fill_capsule(void *painter, double x, double y, double w, double h, const qt_color_t *col) {
    if (w <= 0.5 || h <= 0.5) return;
    void *path = NULL;
    void *brush = NULL;
    FN_QPATH_CTOR(&path);
    if (w <= h) {
        qt_rectf_t e = { x, y, w, h };
        FN_QPATH_ADDELLIPSE(&path, &e);
    } else {
        double r = h * 0.5;
        qt_rectf_t left  = { x, y, h, h };
        qt_rectf_t right = { x + w - h, y, h, h };
        qt_rectf_t mid   = { x + r, y, w - h, h };
        FN_QPATH_ADDELLIPSE(&path, &left);
        FN_QPATH_ADDELLIPSE(&path, &right);
        FN_QPATH_ADDRECT(&path, &mid);
    }
    FN_QBRUSH_CTOR(&brush, col, 1); /* Qt::SolidPattern */
    FN_QPAINTER_FILLPATH(painter, &path, &brush);
    FN_QBRUSH_DTOR(&brush);
    FN_QPATH_DTOR(&path);
}

static void fill_circle(void *painter, double cx, double cy, double r, const qt_color_t *col) {
    void *path = NULL;
    void *brush = NULL;
    qt_rectf_t e = { cx - r, cy - r, r * 2.0, r * 2.0 };
    FN_QPATH_CTOR(&path);
    FN_QPATH_ADDELLIPSE(&path, &e);
    FN_QBRUSH_CTOR(&brush, col, 1);
    FN_QPAINTER_FILLPATH(painter, &path, &brush);
    FN_QBRUSH_DTOR(&brush);
    FN_QPATH_DTOR(&path);
}

/* ---- Hooked Functions ---- */

typedef void (*fn_setvaluelist_t)(void *self, const void *qlist);
static void my_focuscell_setvaluelist(void *self, const void *qlist) {
    g_focus_cell = self;
    void *ui = *(void **)((uint8_t *)self + 0x20);
    if (ui) {
        g_focus_slider  = *(void **)((uint8_t *)ui + 0x08);
        g_unit_label_cm = *(void **)((uint8_t *)ui + 0x0c);
        g_unit_label_ft = *(void **)((uint8_t *)ui + 0x10);
        egomod_log(FOCUS_LOG, g_cfg.debug_log,
                   "FocusCell::setValueList captured slider=%p cm=%p ft=%p",
                   g_focus_slider, g_unit_label_cm, g_unit_label_ft);
    }
    ((fn_setvaluelist_t)hk_fc_setlist.trampoline)(self, qlist);
    relayout_focus_cell_widgets();
    update_focus_readout_labels(g_cur_focus_mm);
}

static void my_ocularfocuscell_setvaluelist(void *self, const void *qlist) {
    void *ui = *(void **)((uint8_t *)self + 0x20);
    if (ui) {
        g_ocular_slider = *(void **)((uint8_t *)ui + 0x10);
    }
    ((fn_setvaluelist_t)hk_ofc_setlist.trampoline)(self, qlist);
}

static int slider_track_bounds(uint8_t *sl, int *out_x1, int *out_w, int *out_h, int *out_pad) {
    uint8_t *wd = *(uint8_t **)(sl + 0x14);
    if (!wd) return 0;
    int x1 = *(int *)(wd + 0x10);
    int y1 = *(int *)(wd + 0x14);
    int x2 = *(int *)(wd + 0x18);
    int y2 = *(int *)(wd + 0x1c);
    int w = x2 - x1 + 1;
    int h = y2 - y1 + 1;
    if (w < 24) w = 175;
    if (h < 16) h = 44;
    if (out_x1) *out_x1 = x1;
    *out_w   = w;
    *out_h   = h;
    *out_pad = 10; /* thumb radius margin on left & right */
    return 1;
}

typedef void (*fn_qwidget_setvis_t)(void *qwidget, int visible);

static void show_focus_readout_labels(void) {
    if (g_unit_label_cm) {
        void **vt = *(void ***)g_unit_label_cm;
        ((fn_qwidget_setvis_t)vt[0x34 / 4])(g_unit_label_cm, 1);
    }
    if (g_unit_label_ft) {
        void **vt = *(void ***)g_unit_label_ft;
        ((fn_qwidget_setvis_t)vt[0x34 / 4])(g_unit_label_ft, 1);
    }
}

/* Query live hardware VCM focus distance (mm) from libegomod_cardv.so */
static int query_cardv_focus_mm(int *out_mm) {
    if (!out_mm) return 0;
    if (g_fq_sock < 0) {
        int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return 0;

        /* Bind an abstract client address so cardv can sendto() our reply */
        struct sockaddr_un local;
        memset(&local, 0, sizeof(local));
        local.sun_family = AF_UNIX;
        char cname[32];
        int clen = snprintf(cname, sizeof(cname), "egomod_fq_%d", (int)getpid());
        local.sun_path[0] = '\0';
        memcpy(local.sun_path + 1, cname, (size_t)clen);
        socklen_t llen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + clen);
        if (bind(fd, (const struct sockaddr *)&local, llen) != 0) {
            close(fd);
            return 0;
        }
        struct timeval tv = { .tv_sec = 0, .tv_usec = 120000 }; /* 120ms timeout */
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        g_fq_sock = fd;
    }

    /* Drain any stale reply */
    egomod_focus_reply_t rep;
    while (recv(g_fq_sock, &rep, sizeof(rep), MSG_DONTWAIT) > 0) {}

    egomod_zoom_msg_t req;
    memset(&req, 0, sizeof(req));
    req.magic = EGOMOD_ZOOM_MAGIC;
    req.flags = EGOMOD_FLAG_QUERY_FOCUS;

    struct sockaddr_un dst;
    memset(&dst, 0, sizeof(dst));
    dst.sun_family = AF_UNIX;
    size_t nlen = strlen(EGOMOD_ZOOM_SOCK_NAME);
    dst.sun_path[0] = '\0';
    memcpy(dst.sun_path + 1, EGOMOD_ZOOM_SOCK_NAME, nlen);
    socklen_t dlen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nlen);

    if (sendto(g_fq_sock, &req, sizeof(req), MSG_DONTWAIT,
               (const struct sockaddr *)&dst, dlen) != (ssize_t)sizeof(req)) {
        return 0;
    }

    ssize_t n = recv(g_fq_sock, &rep, sizeof(rep), 0);
    if (n == (ssize_t)sizeof(rep) && rep.magic == EGOMOD_ZOOM_MAGIC && rep.dist_mm > 0) {
        *out_mm = (int)rep.dist_mm;
        return 1;
    }
    return 0;
}

static void sync_focus_slider_ui(int dist_mm) {
    if (dist_mm < g_cfg.focus_min_mm) dist_mm = g_cfg.focus_min_mm;
    if (dist_mm > g_cfg.focus_max_mm) dist_mm = g_cfg.focus_max_mm;
    g_cur_focus_mm = dist_mm;

    if (g_focus_slider) {
        uint8_t *sl = (uint8_t *)g_focus_slider;
        int x1 = 42, w = 175, h = 44, pad = 10;
        if (slider_track_bounds(sl, &x1, &w, &h, &pad)) {
            int span = w - 2 * pad;
            if (span < 1) span = 1;
            int px = pad + (int)lround(mm_to_slider_t(dist_mm) * (double)span);
            *(int *)(sl + 0x8c) = px;
            *(int *)(sl + 0xa4) = dist_mm;
            *(int *)(sl + 0x20) = dist_mm;
            *(int *)(sl + 0x24) = dist_mm;
        }
    }
    relayout_focus_cell_widgets();
    update_focus_readout_labels(dist_mm);
    show_focus_readout_labels();
    if (g_focus_slider) FN_QWIDGET_UPDATE(g_focus_slider);
}

static void sync_from_cardv_af(const char *tag) {
    int af_mm = 0;
    if (query_cardv_focus_mm(&af_mm)) {
        egomod_log(FOCUS_LOG, g_cfg.debug_log,
                   "AF sync (%s) -> %dmm (%.1fcm)", tag, af_mm, (double)af_mm / 10.0);
        sync_focus_slider_ui(af_mm);
    } else {
        relayout_focus_cell_widgets();
        update_focus_readout_labels(g_cur_focus_mm);
        show_focus_readout_labels();
        if (g_focus_slider) FN_QWIDGET_UPDATE(g_focus_slider);
    }
}

typedef void (*fn_focuscell_setval_t)(void *self, int val);
static void my_focuscell_setvalue(void *self, int val) {
    if (self == g_focus_cell && g_focus_slider != NULL) {
        /*
         * FocusWidgetPrivate::setFocus calls FocusCell::setValue(index) with
         * index in 0..5, whereas direct stepless updates pass distance in mm (>= 80).
         * Never mistake an index (0..5) for 80mm!
         */
        int dist_mm;
        if (val >= 0 && val < 6) {
            dist_mm = g_cur_focus_mm;
            if (dist_mm < g_cfg.focus_min_mm || dist_mm > g_cfg.focus_max_mm) {
                dist_mm = k_stock_stops[val];
            }
        } else {
            dist_mm = val;
        }
        sync_focus_slider_ui(dist_mm);
        return;
    }
    ((fn_focuscell_setval_t)hk_fc_setval.trampoline)(self, val);
}

typedef void (*fn_calcpos_t)(void *self, int pt_x, int pt_y);
static void my_slider_calcpos(void *self, int pt_x, int pt_y) {
    if (self == g_focus_slider) {
        uint8_t *sl = (uint8_t *)self;
        int x1 = 42, w = 175, h = 44, pad = 10;
        if (!slider_track_bounds(sl, &x1, &w, &h, &pad)) return;

        int span = w - 2 * pad;
        if (span < 1) span = 1;

        /*
         * Use raw 1600px physical touchscreen coordinate (5x finer than Qt's
         * 320px integer logical coordinate -> ~775 discrete steps along track!).
         */
        double sub_px = (double)pt_x;
        double raw_nx = 0.0;
        if (zoom_mod_get_last_touch_nx(&raw_nx)) {
            double phys_px = raw_nx * 320.0 - (double)x1;
            if (fabs(phys_px - (double)pt_x) <= 3.5) {
                sub_px = phys_px;
            }
        }

        if (sub_px < (double)pad) sub_px = (double)pad;
        if (sub_px > (double)(w - pad)) sub_px = (double)(w - pad);

        double t = (sub_px - (double)pad) / (double)span;
        int dist_mm = slider_t_to_mm(t);

        *(int *)(sl + 0x8c) = (int)lround(sub_px);
        *(int *)(sl + 0xa4) = dist_mm;
        *(int *)(sl + 0x20) = dist_mm;
        g_cur_focus_mm = dist_mm;
        update_focus_readout_labels(dist_mm);
        FN_QWIDGET_UPDATE(g_focus_slider);
        return;
    }
    ((fn_calcpos_t)hk_slider_calcpos.trampoline)(self, pt_x, pt_y);
}

typedef void (*fn_paintcircle_t)(void *self, void *qpainter);
static void my_slider_paintcircle(void *self, void *qpainter) {
    if (self == g_focus_slider && qpainter != NULL) {
        /*
         * Completely replace the legacy 6-dot + "40-70" pixmap UI with a clean
         * continuous stepless bar + reference ticks + smooth circular thumb!
         */
        uint8_t *sl = (uint8_t *)self;
        int x1 = 42, w = 175, h = 44, pad = 10;
        if (!slider_track_bounds(sl, &x1, &w, &h, &pad)) return;

        int span = w - 2 * pad;
        if (span < 1) span = 1;

        int dist_mm = g_cur_focus_mm;
        if (dist_mm < g_cfg.focus_min_mm) dist_mm = g_cfg.focus_min_mm;
        if (dist_mm > g_cfg.focus_max_mm) dist_mm = g_cfg.focus_max_mm;

        /* Active manual mode flag at [this + 0xc9] (1 = MF active, 0 = AF dimmed) */
        int mf_active = (*(uint8_t *)(sl + 0xc9) != 0);

        double t = mm_to_slider_t(dist_mm);
        double thumb_x = (double)pad + t * (double)span;
        double cy = (double)h * 0.5;
        double track_h = 6.0;

        FN_QPAINTER_SETRH(qpainter, 1, 1); /* QPainter::Antialiasing */

        /* 1. Background track (dark translucent gray) */
        qt_color_t col_bg = make_qcolor(80, 80, 86, 220);
        fill_capsule(qpainter, (double)pad, cy - track_h * 0.5, (double)span, track_h, &col_bg);

        /* 2. Active filled track from 8cm up to current focus position */
        qt_color_t col_fill = mf_active
            ? make_qcolor(255, 203, 3, 255)   /* Kandao gold #FFCB03 */
            : make_qcolor(150, 150, 156, 200);
        double fill_w = thumb_x - (double)pad;
        if (fill_w > 1.0) {
            fill_capsule(qpainter, (double)pad, cy - track_h * 0.5, fill_w, track_h, &col_fill);
        }

        /* 3. Subtle reference tick dots along the bar (8cm, 15cm, 30cm, 50cm, 1m, 5m) */
        qt_color_t col_tick = make_qcolor(220, 220, 225, 160);
        for (int i = 0; i < NUM_REF_TICKS; i++) {
            double rt = mm_to_slider_t(k_ref_ticks_mm[i]);
            double tx = (double)pad + rt * (double)span;
            fill_circle(qpainter, tx, cy + 12.0, 1.8, &col_tick);
        }

        /* 4. Smooth continuous circular thumb */
        qt_color_t col_ring = mf_active
            ? make_qcolor(255, 255, 255, 255)
            : make_qcolor(190, 190, 195, 220);
        qt_color_t col_core = mf_active
            ? make_qcolor(255, 203, 3, 255)
            : make_qcolor(110, 110, 115, 220);
        fill_circle(qpainter, thumb_x, cy, 8.5, &col_ring);
        fill_circle(qpainter, thumb_x, cy, 4.5, &col_core);
        return;
    }
    ((fn_paintcircle_t)hk_slider_paint.trampoline)(self, qpainter);
}

typedef void (*fn_fw_setfocus_t)(void *priv, int dist_mm, int b);
static void my_fw_setfocus(void *priv, int dist_mm, int b) {
    if (dist_mm >= g_cfg.focus_min_mm && dist_mm <= g_cfg.focus_max_mm) {
        g_cur_focus_mm = dist_mm;
    }
    /* Update stock focus-mode icon QSS via nearest stock stop, without clobbering slider via index */
    int mapped = nearest_stock_stop(g_cur_focus_mm);
    ((fn_fw_setfocus_t)hk_fw_setfocus.trampoline)(priv, mapped, 0);
    if (b) {
        sync_focus_slider_ui(g_cur_focus_mm);
    } else {
        relayout_focus_cell_widgets();
        update_focus_readout_labels(g_cur_focus_mm);
        if (g_focus_slider) FN_QWIDGET_UPDATE(g_focus_slider);
    }
}

typedef void (*fn_ofw_setfocus_t)(void *priv, int dist_mm);
static void my_ofw_setfocus(void *priv, int dist_mm) {
    g_cur_focus_mm = dist_mm;
    int mapped = nearest_stock_stop(dist_mm);
    ((fn_ofw_setfocus_t)hk_ofw_setfocus.trampoline)(priv, mapped);
}

static int find_next_fine_mm(int cur_mm, int is_plus) {
    if (is_plus) {
        for (int i = 0; i < NUM_FINE_STOPS; i++) {
            if (k_fine_stops[i] > cur_mm && k_fine_stops[i] >= g_cfg.focus_min_mm) {
                return k_fine_stops[i] <= g_cfg.focus_max_mm ? k_fine_stops[i] : g_cfg.focus_max_mm;
            }
        }
        return g_cfg.focus_max_mm;
    } else {
        for (int i = NUM_FINE_STOPS - 1; i >= 0; i--) {
            if (k_fine_stops[i] < cur_mm && k_fine_stops[i] <= g_cfg.focus_max_mm) {
                return k_fine_stops[i] >= g_cfg.focus_min_mm ? k_fine_stops[i] : g_cfg.focus_min_mm;
            }
        }
        return g_cfg.focus_min_mm;
    }
}

static int my_get_next_focus_val_ib(void *svc, int cur_mm, int is_plus) {
    (void)svc;
    int next = find_next_fine_mm(cur_mm, is_plus);
    egomod_log(FOCUS_LOG, g_cfg.debug_log, "getNextFocusValue(%d, %d) -> %d", cur_mm, is_plus, next);
    return next;
}

static int my_get_next_focus_val_b(void *svc, int is_plus) {
    int cur = FN_CAMFOCUS_GET_VAL(svc);
    if (cur < g_cfg.focus_min_mm || cur > g_cfg.focus_max_mm) {
        cur = g_cur_focus_mm;
    }
    int next = find_next_fine_mm(cur, is_plus);
    egomod_log(FOCUS_LOG, g_cfg.debug_log, "getNextFocusValue(cur=%d, plus=%d) -> %d", cur, is_plus, next);
    return next;
}

typedef void (*fn_setfocusvis_t)(void *self, int visible);
static void my_preview_setfocusvis(void *self, int visible) {
    g_focus_panel_vis = visible ? 1 : 0;
    void *priv = *(void **)((uint8_t *)self + 0x18);
    if (priv) {
        void *w = *(void **)((uint8_t *)priv + 0x10);
        if (w) {
            void **vtable = *(void ***)w;
            ((fn_setfocusvis_t)vtable[0x34 / 4])(w, visible);
        }
    }
}

typedef void (*fn_fw_onenter_t)(void *self, void *cb);
static void my_fw_onenter(void *self, void *cb) {
    g_focus_panel_vis = 1;
    ((fn_fw_onenter_t)hk_fw_onenter.trampoline)(self, cb);
    sync_from_cardv_af("FocusWidget::onEnter");
}

typedef void (*fn_fc_setafstate_t)(void *self, int is_af);
static void my_focuscell_setafstate(void *self, int is_af) {
    /*
     * Stock FocusCell::setAutoFocusState(true) hides unitLabel/unitLabel_2!
     * Keep the real-time distance readout visible in AF mode too, while letting
     * slider[0xc9] = !is_af show gray (AF) vs Kandao gold (MF).
     */
    ((fn_fc_setafstate_t)hk_fc_setafstate.trampoline)(self, is_af);
    if (self == g_focus_cell) {
        show_focus_readout_labels();
        if (is_af) {
            sync_from_cardv_af("setAutoFocusState");
        }
    }
}

typedef void (*fn_af_finished_t)(void *self, int ok);
static void my_autofocus_finished(void *self, int ok) {
    ((fn_af_finished_t)hk_af_finished.trampoline)(self, ok);
    sync_from_cardv_af(ok ? "AF_ok" : "AF_fail");
}

int focus_mod_is_panel_open(void) {
    return g_focus_panel_vis;
}

int focus_mod_get_current_mm(void) {
    return g_cur_focus_mm;
}

int focus_mod_init(const egomod_cfg_t *cfg) {
    g_cfg = *cfg;
    if (!g_cfg.enable_stepless_focus) return 0;

    int rc = 0;
    rc |= thumb_hook_install(&hk_fc_setlist,     ADDR_FOCUSCELL_SETVALUELIST,       (void *)my_focuscell_setvaluelist, 1);
    rc |= thumb_hook_install(&hk_fc_setval,      ADDR_FOCUSCELL_SETVALUE,           (void *)my_focuscell_setvalue,     1);
    rc |= thumb_hook_install(&hk_fc_setafstate,  ADDR_FOCUSCELL_SETAFSTATE,         (void *)my_focuscell_setafstate,   1);
    rc |= thumb_hook_install(&hk_ofc_setlist,    ADDR_OCULARFOCUSCELL_SETVALUELIST, (void *)my_ocularfocuscell_setvaluelist, 1);
    rc |= thumb_hook_install(&hk_slider_calcpos, ADDR_CIRCLEHSLIDER_CALCPOS,        (void *)my_slider_calcpos,         1);
    rc |= thumb_hook_install(&hk_slider_paint,   ADDR_CIRCLEHSLIDER_PAINTCIRCLE,    (void *)my_slider_paintcircle,     1);
    rc |= thumb_hook_install(&hk_fw_setfocus,    ADDR_FOCUSWIDGETPRIV_SETFOCUS,     (void *)my_fw_setfocus,            1);
    rc |= thumb_hook_install(&hk_ofw_setfocus,   ADDR_OCULARFOCUSWPRIV_SETFOCUS,    (void *)my_ofw_setfocus,           1);
    rc |= thumb_hook_install(&hk_nextval_ib,     ADDR_GETNEXTFOCUSVAL_INT_BOOL,     (void *)my_get_next_focus_val_ib,  0);
    rc |= thumb_hook_install(&hk_nextval_b,      ADDR_GETNEXTFOCUSVAL_BOOL,         (void *)my_get_next_focus_val_b,   0);
    rc |= thumb_hook_install(&hk_pv_setfocusvis, ADDR_PREVIEWWIDGET_SETFOCUSVIS,    (void *)my_preview_setfocusvis,    0);
    rc |= thumb_hook_install(&hk_fw_onenter,     ADDR_FOCUSWIDGET_ONENTER,          (void *)my_fw_onenter,             1);
    rc |= thumb_hook_install(&hk_af_finished,    ADDR_CAMFOCUS_AFFINISHED,          (void *)my_autofocus_finished,     1);

    egomod_log(FOCUS_LOG, g_cfg.debug_log,
               "focus_mod_init v4 rc=%d range=[%dmm..%dmm]",
               rc, g_cfg.focus_min_mm, g_cfg.focus_max_mm);
    return rc;
}
