/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C 4.22 / r105 Zero-Fenestra Pure EL1)
 * 600x380 Flagship Nikon Visual Face Sample Inspector Wall Renderer,
 * Multi-Selector/DISP/OK/MENU Key Controller & On-Demand Scene Bridge.
 *
 * Linked strictly in .face_vault (0x40A14000..0x40A20000).
 * Strictly freestanding scalar C11 (-Oz -mgeneral-regs-only -mstrict-align):
 *   - 0 writable .data/.bss globals in ROM.
 *   - 0 FP, 0 SIMD, 0 Q-spills, 0 ARMv8.2+, 0 LL/SC.
 *   - 0 card/file I/O on GUI or display threads.
 */
#include "z8_face_vault.h"
#include "z8_enroll_hud_card.h"
#include "z8_p0_ux_bridge.h"
#include "p0_ui_labels.h"
#include "z8_ai_ui_abi.h"
#include <string.h>

/* ============================================================================
 * 1. Pure-Integer RGBA8 Drawing Primitives (600x380 Canvas)
 * ============================================================================ */

static inline void insp_set_px(uint8_t *rgba, int32_t x, int32_t y,
                               uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (x < 0 || y < 0 || x >= (int32_t)Z8_FACE_INSP_W || y >= (int32_t)Z8_FACE_INSP_H) return;
    uint8_t *p = rgba + ((uint32_t)y * Z8_FACE_INSP_W + (uint32_t)x) * 4u;
    p[0] = r; p[1] = g; p[2] = b; p[3] = a;
}

static void insp_fill_rect(uint8_t *rgba, int32_t x0, int32_t y0, int32_t w, int32_t h,
                           uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (w <= 0 || h <= 0) return;
    int32_t x1 = x0 + w, y1 = y0 + h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int32_t)Z8_FACE_INSP_W) x1 = (int32_t)Z8_FACE_INSP_W;
    if (y1 > (int32_t)Z8_FACE_INSP_H) y1 = (int32_t)Z8_FACE_INSP_H;
    for (int32_t y = y0; y < y1; ++y) {
        uint8_t *p = rgba + ((uint32_t)y * Z8_FACE_INSP_W + (uint32_t)x0) * 4u;
        for (int32_t x = x0; x < x1; ++x) {
            p[0] = r; p[1] = g; p[2] = b; p[3] = a;
            p += 4u;
        }
    }
}

static void insp_stroke_rect(uint8_t *rgba, int32_t x0, int32_t y0, int32_t w, int32_t h,
                             int32_t thick, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (w <= 0 || h <= 0 || thick <= 0) return;
    insp_fill_rect(rgba, x0, y0, w, thick, r, g, b, a);
    insp_fill_rect(rgba, x0, y0 + h - thick, w, thick, r, g, b, a);
    insp_fill_rect(rgba, x0, y0 + thick, thick, h - thick * 2, r, g, b, a);
    insp_fill_rect(rgba, x0 + w - thick, y0 + thick, thick, h - thick * 2, r, g, b, a);
}

static inline void rgb565_to_rgb8(uint16_t px, uint8_t *r, uint8_t *g, uint8_t *b) {
    uint32_t r5 = (px >> 11u) & 31u;
    uint32_t g6 = (px >> 5u)  & 63u;
    uint32_t b5 = px & 31u;
    *r = (uint8_t)((r5 << 3u) | (r5 >> 2u));
    *g = (uint8_t)((g6 << 2u) | (g6 >> 4u));
    *b = (uint8_t)((b5 << 3u) | (b5 >> 2u));
}

/* Native 1:1 64x64 RGB565 -> RGBA8 blit (razor sharp for grid tiles) */
static void insp_blit_thumb_1x(uint8_t *rgba, int32_t x0, int32_t y0,
                               const uint16_t rgb565[Z8_FACE_THUMB_PIXELS]) {
    for (uint32_t y = 0u; y < Z8_FACE_THUMB_H; ++y) {
        const uint16_t *src = rgb565 + y * Z8_FACE_THUMB_W;
        for (uint32_t x = 0u; x < Z8_FACE_THUMB_W; ++x) {
            uint8_t r, g, b;
            rgb565_to_rgb8(src[x], &r, &g, &b);
            insp_set_px(rgba, x0 + (int32_t)x, y0 + (int32_t)y, r, g, b, 255u);
        }
    }
}

/* Smooth integer 2x bilinear 64x64 -> 128x128 RGB565 -> RGBA8 blit for detail preview */
static void insp_blit_thumb_2x(uint8_t *rgba, int32_t x0, int32_t y0,
                               const uint16_t rgb565[Z8_FACE_THUMB_PIXELS]) {
    const uint32_t W = Z8_FACE_THUMB_W;
    const uint32_t H = Z8_FACE_THUMB_H;
    for (uint32_t dy = 0u; dy < H * 2u; ++dy) {
        uint32_t sy0 = dy >> 1u;
        uint32_t sy1 = (dy & 1u) && (sy0 + 1u < H) ? (sy0 + 1u) : sy0;
        const uint16_t *row0 = rgb565 + sy0 * W;
        const uint16_t *row1 = rgb565 + sy1 * W;
        for (uint32_t dx = 0u; dx < W * 2u; ++dx) {
            uint32_t sx0 = dx >> 1u;
            uint32_t sx1 = (dx & 1u) && (sx0 + 1u < W) ? (sx0 + 1u) : sx0;
            uint8_t r00, g00, b00, r01, g01, b01, r10, g10, b10, r11, g11, b11;
            rgb565_to_rgb8(row0[sx0], &r00, &g00, &b00);
            rgb565_to_rgb8(row0[sx1], &r01, &g01, &b01);
            rgb565_to_rgb8(row1[sx0], &r10, &g10, &b10);
            rgb565_to_rgb8(row1[sx1], &r11, &g11, &b11);
            uint8_t r = (uint8_t)(((uint32_t)r00 + r01 + r10 + r11 + 2u) >> 2u);
            uint8_t g = (uint8_t)(((uint32_t)g00 + g01 + g10 + g11 + 2u) >> 2u);
            uint8_t b = (uint8_t)(((uint32_t)b00 + b01 + b10 + b11 + 2u) >> 2u);
            insp_set_px(rgba, x0 + (int32_t)dx, y0 + (int32_t)dy, r, g, b, 255u);
        }
    }
}

/* Minimal freestanding UTF-8 string builder (zero snprintf / libc locale bloat!) */
typedef struct {
    char     buf[96];
    uint32_t len;
} InspStr;

static void istr_init(InspStr *s) { s->len = 0u; s->buf[0] = '\0'; }
static void istr_cat(InspStr *s, const char *txt) {
    if (!txt) return;
    while (*txt && s->len + 1u < sizeof(s->buf)) {
        s->buf[s->len++] = *txt++;
    }
    s->buf[s->len] = '\0';
}
static void istr_u32(InspStr *s, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) tmp[n++] = '0';
    else {
        while (v > 0u && n < 11u) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    }
    while (n > 0u && s->len + 1u < sizeof(s->buf)) s->buf[s->len++] = tmp[--n];
    s->buf[s->len] = '\0';
}
static void istr_i32_signed(InspStr *s, int32_t v) {
    if (v > 0) { istr_cat(s, "+"); istr_u32(s, (uint32_t)v); }
    else if (v < 0) { istr_cat(s, "-"); istr_u32(s, (uint32_t)(-v)); }
    else { istr_cat(s, "0"); }
}

static void insp_draw_text(uint8_t *rgba, int32_t x, int32_t y, int32_t max_x,
                           const char *s, int32_t track,
                           uint8_t r, uint8_t g, uint8_t b) {
    z8_font20_draw_utf8_buf(rgba, Z8_FACE_INSP_W, Z8_FACE_INSP_H,
                            x, y, max_x, s, track, r, g, b);
}

static const char *insp_slot_label(uint32_t s, int has_photo, uint8_t src) {
    static const char k_lbl[13][8] = {
        "正面", "左脸", "右脸", "补充", "空槽",
        "学习1", "学习2", "学习3", "学习4",
        "学1", "学2", "学3", "学4"
    };
    uint32_t idx;
    if (s < 4u) {
        if (has_photo) idx = (src <= Z8_FSRC_RIGHT) ? (uint32_t)src : 3u;
        else           idx = (s == 0u) ? 0u : 4u;
    } else {
        idx = (has_photo ? 9u : 5u) + (s - 4u);
    }
    return k_lbl[idx];
}

/* ============================================================================
 * 2. 600x380 Flagship Nikon Visual Sample Inspector Wall Renderer
 * ============================================================================ */

void z8_face_insp_render_rgba(
    const Z8FaceVault          *vault,
    const Z8FaceInspPersonInfo *pinfo,
    uint32_t                    person_slot,
    uint32_t                    sel_sample,
    uint32_t                    del_armed,
    uint32_t                    del_err,
    uint8_t                    *rgba_out
) {
    if (!rgba_out) return;
    memset(rgba_out, 0, Z8_FACE_INSP_BYTES);
    if (person_slot >= Z8_FACE_VAULT_PERSONS) person_slot = 0u;
    if (sel_sample >= Z8_FACE_VAULT_SLOTS)    sel_sample  = 0u;

    const int32_t W = (int32_t)Z8_FACE_INSP_W;
    const int32_t H = (int32_t)Z8_FACE_INSP_H;

    /* Match the native menu header, background and rules. */
    insp_fill_rect(rgba_out, 0, 0, W, H, 34,34,34,255);
    insp_fill_rect(rgba_out, 0, 0, W, 43, 43,43,43,255);
    insp_fill_rect(rgba_out, 0, 43, W, 2, 0,0,0,255);
    insp_fill_rect(rgba_out, 356, 45, 2, 301, 0,0,0,255);
    insp_fill_rect(rgba_out, 0, 346, W, H-346, 0,0,0,255);

    /* Count photo-backed samples & gallery summary */
    uint32_t core_cnt = 0u, adapt_cnt = 0u;
    for (uint32_t s = 0u; s < Z8_FACE_VAULT_SLOTS; ++s) {
        if (vault && vault->hdr.magic == Z8_FACE_VAULT_MAGIC &&
            vault->entries[person_slot][s].meta.valid) {
            if (s < 4u) core_cnt++; else adapt_cnt++;
        }
    }
    uint32_t gal_core  = (pinfo && pinfo->angle_count > core_cnt) ? (uint32_t)pinfo->angle_count : core_cnt;
    uint32_t gal_adapt = (pinfo && pinfo->adaptive_count > adapt_cnt) ? (uint32_t)pinfo->adaptive_count : adapt_cnt;
    int has_unmatched_legacy = (pinfo && pinfo->angle_count > core_cnt) ? 1 : 0;

    InspStr title;
    istr_init(&title);
    istr_cat(&title, "#");
    istr_u32(&title, person_slot + 1u);
    istr_cat(&title, " ");
    if (pinfo && pinfo->label[0]) {
        for (size_t i=0; i<sizeof(pinfo->label) && pinfo->label[i]; ++i) {
            char ch[2] = {pinfo->label[i],0};
            istr_cat(&title, ch);
        }
    } else {
        istr_cat(&title, "VIP ");
        istr_u32(&title, person_slot + 1u);
    }
    volatile Z8EnrollSharedBlock *sh=z8_enroll_shared_state();
    uint32_t result=sh->check_person==person_slot ? sh->check_result : 0;
    istr_cat(&title, result==2 ? "    已匹配" : result==3 ? "    未确认" : "    样本照片");
    insp_draw_text(rgba_out, 16, 12, 412, title.buf, -1, 255u, 255u, 255u);

    InspStr stat;
    istr_init(&stat);
    istr_cat(&stat, "核心 ");
    istr_u32(&stat, gal_core);
    istr_cat(&stat, "/4   学习 ");
    istr_u32(&stat, gal_adapt);
    istr_cat(&stat, "/4");
    uint32_t sw = z8_font20_measure_utf8(stat.buf, -1);
    int32_t sx = (W - 14) - (int32_t)sw;
    if (sx < 414) sx = 414;
    insp_draw_text(rgba_out, sx, 12, W - 10, stat.buf, -1, 224,224,224);

    insp_draw_text(rgba_out, 14, 51, 350, "核心样本", 0, 255,255,255);
    insp_draw_text(rgba_out, 14, 199, 350, "自动学习样本", 0, 255,255,255);
    insp_fill_rect(rgba_out, 0, 191, 356, 2, 0,0,0,255);

    for (uint32_t s = 0u; s < Z8_FACE_VAULT_SLOTS; ++s) {
        uint32_t row = (s < 4u) ? 0u : 1u;
        uint32_t col = s & 3u;
        int32_t tx = 14 + (int32_t)col * 84;
        int32_t ty = (row == 0u) ? 78 : 226;
        const int32_t tw = 78;
        const int32_t th = 104;

        const Z8FaceSampleEntry *se = (vault && vault->hdr.magic == Z8_FACE_VAULT_MAGIC)
                                    ? &vault->entries[person_slot][s] : (const Z8FaceSampleEntry *)0;
        int has_photo = (se && se->meta.valid) ? 1 : 0;
        int is_legacy_nophoto = (!has_photo && has_unmatched_legacy && row == 0u && pinfo && col < pinfo->angle_count) ? 1 : 0;
        int is_sel = (s == sel_sample) ? 1 : 0;

        /* One yellow selection, with the image itself unobstructed. */
        insp_fill_rect(rgba_out,tx+7,ty+6,64,64,18,18,18,255);
        if (has_photo) {
            insp_blit_thumb_1x(rgba_out,tx+7,ty+6,se->rgb565);
        } else if (is_legacy_nophoto) {
            insp_draw_text(rgba_out,tx+21,ty+28,tx+tw,"无图",-1,204,204,204);
        } else {
            insp_fill_rect(rgba_out,tx+33,ty+37,12,2,112,112,112,255);
        }
        const char *label = insp_slot_label(s,has_photo,has_photo ? se->meta.source : 0u);
        int32_t x = tx+(tw-(int32_t)z8_font20_measure_utf8(label,0))/2;
        if (is_sel) {
            insp_stroke_rect(rgba_out,tx,ty,tw,th,2,251,214,36,255);
            insp_fill_rect(rgba_out,tx,ty+76,tw,th-76,251,214,36,255);
            insp_draw_text(rgba_out,x,ty+80,tx+tw,label,0,0,0,0);
        } else {
            uint8_t ink = has_photo ? 255 : 172;
            insp_draw_text(rgba_out,x,ty+80,tx+tw,label,0,ink,ink,ink);
        }
    }

    /* 4. Right Detail Inspection Pane (x=368..588) */
    const Z8FaceSampleEntry *cur = (vault && vault->hdr.magic == Z8_FACE_VAULT_MAGIC)
                                 ? &vault->entries[person_slot][sel_sample] : (const Z8FaceSampleEntry *)0;
    int cur_has_photo = (cur && cur->meta.valid) ? 1 : 0;
    int cur_is_legacy = (!cur_has_photo && has_unmatched_legacy && sel_sample < 4u && pinfo && sel_sample < pinfo->angle_count) ? 1 : 0;

    const int32_t px0 = 414, py0 = 54; /* 128x128 centered inside right pane x=368..588 */
    if (cur_has_photo) {
        insp_blit_thumb_2x(rgba_out, px0, py0, cur->rgb565);
        /* Line 1: Pose & yaw degrees */
        InspStr l1;
        istr_init(&l1);
        if (sel_sample >= 4u || cur->meta.source == Z8_FSRC_AUTO_LEARN) istr_cat(&l1, "自动学习");
        else if (cur->meta.source == Z8_FSRC_FRONT) istr_cat(&l1, "正面");
        else if (cur->meta.source == Z8_FSRC_LEFT)  istr_cat(&l1, "左脸");
        else if (cur->meta.source == Z8_FSRC_RIGHT) istr_cat(&l1, "右脸");
        else istr_cat(&l1, "补充角度");
        istr_cat(&l1, "   偏角 ");
        istr_i32_signed(&l1, (int32_t)cur->meta.yaw_deg);
        istr_cat(&l1, "°");
        insp_draw_text(rgba_out, 368, 190, 588, l1.buf, 0, 255u, 255u, 255u);

        /* Line 2: Focus lock & sharpness score */
        InspStr l2;
        istr_init(&l2);
        if ((cur->meta.focus_flags & Z8_FSF_BOTH_EYES) != 0u || cur->meta.hw_eye_cnt >= 2u) {
            istr_cat(&l2, "双眼检测   锐度 ");
        } else if ((cur->meta.focus_flags & Z8_FSF_HW_EYE_LOCK) != 0u || cur->meta.hw_eye_cnt == 1u) {
            istr_cat(&l2, "单眼检测   锐度 ");
        } else {
            istr_cat(&l2, "脸部锁定   锐度 ");
        }
        istr_u32(&l2, (uint32_t)cur->meta.sharpness);
        insp_draw_text(rgba_out, 368, 214, 588, l2.buf, 0, 255,255,255);

        /* Line 3: Face pixel size & occlusion pass */
        InspStr l3;
        istr_init(&l3);
        istr_cat(&l3, "脸宽 ");
        istr_u32(&l3, (uint32_t)cur->meta.face_px);
        istr_cat(&l3, "px   ");
        if ((cur->meta.focus_flags & Z8_FSF_OCCL_PASS) != 0u) {
            istr_cat(&l3, "无遮挡");
        } else {
            istr_cat(&l3, "遮挡高");
        }
        insp_draw_text(rgba_out, 368, 238, 588, l3.buf, 0, 225u, 225u, 225u);

        /* Line 4: Neural backend validity */
        const char *l4 = "旧模板 (建议重录)";
        uint8_t ff = cur->meta.focus_flags;
        if ((ff & Z8_FSF_HAS_FACENP) && (ff & Z8_FSF_HAS_A1A)) {
            l4 = "双引擎 FN+A1 有效";
        } else if (ff & Z8_FSF_HAS_FACENP) {
            l4 = "仅 FN 引擎有效";
        } else if (ff & Z8_FSF_HAS_A1A) {
            l4 = "仅 A1 引擎有效";
        }
        insp_draw_text(rgba_out, 368, 262, 588, l4, 0, 224,224,224);

        /* Line 5: Anchor similarity */
        if (sel_sample == 0u ||
            (cur->meta.source == Z8_FSRC_FRONT && cur->meta.anchor_sim_q15 >= 32000)) {
            insp_draw_text(rgba_out, 368, 286, 588, "正面基准", 0, 200u, 200u, 200u);
        } else {
            InspStr l5;
            istr_init(&l5);
            int is_side = (cur->meta.source == Z8_FSRC_LEFT || cur->meta.source == Z8_FSRC_RIGHT ||
                           cur->meta.yaw_deg <= -16 || cur->meta.yaw_deg >= 16) ? 1 : 0;
            int32_t ok_pct = is_side ? 34 : 42;
            int32_t pct = ((int32_t)cur->meta.anchor_sim_q15 * 100 + 16384) / 32768;
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
            int ok = (pct >= ok_pct) ? 1 : 0;
            istr_cat(&l5, "同人匹配 ");
            istr_u32(&l5, (uint32_t)pct);
            istr_cat(&l5, ok ? "% · 有效" : "% · 偏低");
            insp_draw_text(rgba_out, 368, 286, 588, l5.buf, 0,
                           ok ? 224 : 251, ok ? 224 : 214, ok ? 224 : 36);
        }
    } else if (cur_is_legacy) {
        insp_draw_text(rgba_out, 450, 146, 586, "旧模板", 0, 255,255,255);
        insp_draw_text(rgba_out, 431, 178, 586, "无样本照片", 0, 204,204,204);
    } else {
        const char *caption = (sel_sample >= 1u && sel_sample < 4u) ?
                              "补充角度" : insp_slot_label(sel_sample, 0, 0u);
        int32_t x = 478 - (int32_t)z8_font20_measure_utf8(caption,0)/2;
        insp_draw_text(rgba_out,x,146,588,caption,0,255,255,255);
        insp_draw_text(rgba_out,431,178,588,"无样本照片",0,204,204,204);
    }
    const char *note;
    if (del_err) note = "仅剩1张样本";
    else if (del_armed) note = "删除此样本";
    else if (!cur_has_photo && sel_sample>=4) note = "待自动学习";
    else if (!cur_has_photo) note = cur_is_legacy ? "按 OK 重录" : "按 OK 补拍";
    else if (cur->meta.quality_grade == Z8_FGRADE_EXCELLENT) note = "样本质量   优";
    else if (cur->meta.quality_grade == Z8_FGRADE_GOOD) note = "样本质量   良";
    else note = "样本偏弱  建议重拍";
    insp_draw_text(rgba_out,368,315,590,note,0,251,214,36);
    const char *keys = del_armed ? "方向键取消    再按 DISP 确认删除    MENU 关闭" :
        del_err ? "方向键选图    OK 补拍    MENU 关闭" :
        cur_has_photo ? "方向键选图    OK 重拍    DISP 删除    MENU 关闭" :
        cur_is_legacy ? "方向键选图    OK 重录    DISP 删除    MENU 关闭" :
                        "方向键选图    OK 补拍    MENU 关闭";
    if (sel_sample>=Z8_FACE_VAULT_CORE_SLOTS && !del_armed)
        keys=cur_has_photo ? "方向键选图    DISP 删除    MENU 关闭" : "方向键选图    MENU 关闭";
    insp_draw_text(rgba_out,14,353,586,keys,0,255,255,255);
}

/* Playback only. Caller pins an upright NV12 snapshot for this call.
 * No storage, task scheduling, keys or retained frame pointers here. */
#include "z8_pbface.h"
static uint8_t pb_u8(int c) {
    return c<=0 ? 0u : c>=255 ? 255u : (uint8_t)c;
}
static int pb_clamp(int x,int m) {return x<0?0:x>m?m:x;}
#ifndef PBF_462
#define PBF_462
#endif
static void pb_photo(uint8_t *rgba,const Z8PbfImage *im,Z8PbfBox src,Z8PbfBox dst) {
    /* Pixel centers. A fixed increment avoids division in the pixel loop. */
    int dx=(src.w*65536)/dst.w, dy=(src.h*65536)/dst.h;
    int sy=src.y*65536+dy/2;
    for (int j=0;j<dst.h;j++,sy+=dy) {
        uint8_t *out=rgba+4*((dst.y+j)*600+dst.x);
        unsigned row=pb_clamp(sy>>16,(int)im->h-1);
        const uint8_t *Y=im->y+row*im->stride;
        const uint8_t *UV=im->uv+(row>>1)*im->stride;
        int sx=src.x*65536+dx/2;
        for (int i=0;i<dst.w;i++,sx+=dx,out+=4) {
            unsigned x=pb_clamp(sx>>16,(int)im->w-1);
            int a=((int)Y[x]-16)*298+128, u=UV[x&~1u]-128, v=UV[x|1u]-128;
            out[0]=pb_u8((a+409*v)>>8);
            out[1]=pb_u8((a-100*u-208*v)>>8);
            out[2]=pb_u8((a+516*u)>>8);
        }
    }
}
static void pb_blit_rgb565(uint8_t *rgba,const uint16_t *src,uint32_t sw,uint32_t sh,Z8PbfBox dst) {
    int32_t dx=((int32_t)sw*65536)/dst.w, dy=((int32_t)sh*65536)/dst.h;
    int32_t max_x_q8=((int32_t)sw-1)*256, max_y_q8=((int32_t)sh-1)*256;
    int32_t sy=dy/2-32768;
    for (int32_t j=0;j<dst.h;j++,sy+=dy) {
        int32_t sy_q8=pb_clamp(sy>>8,max_y_q8);
        int32_t y0=sy_q8>>8, fy=sy_q8&255;
        int32_t y1=(y0+1<(int32_t)sh)?(y0+1):y0;
        int32_t wy0=256-fy;
        const uint16_t *row0=src+(uint32_t)y0*sw;
        const uint16_t *row1=src+(uint32_t)y1*sw;
        uint8_t *out=rgba+4u*((uint32_t)(dst.y+j)*600u+(uint32_t)dst.x);
        int32_t sx=dx/2-32768;
        for (int32_t i=0;i<dst.w;i++,sx+=dx,out+=4) {
            int32_t sx_q8=pb_clamp(sx>>8,max_x_q8);
            int32_t x0=sx_q8>>8, fx=sx_q8&255;
            int32_t x1=(x0+1<(int32_t)sw)?(x0+1):x0;
            int32_t wx0=256-fx;
            uint8_t r00,g00,b00,r01,g01,b01,r10,g10,b10,r11,g11,b11;
            rgb565_to_rgb8(row0[x0],&r00,&g00,&b00);
            rgb565_to_rgb8(row0[x1],&r01,&g01,&b01);
            rgb565_to_rgb8(row1[x0],&r10,&g10,&b10);
            rgb565_to_rgb8(row1[x1],&r11,&g11,&b11);
            int32_t rt=(int32_t)r00*wx0+(int32_t)r01*fx;
            int32_t rb=(int32_t)r10*wx0+(int32_t)r11*fx;
            int32_t gt=(int32_t)g00*wx0+(int32_t)g01*fx;
            int32_t gb=(int32_t)g10*wx0+(int32_t)g11*fx;
            int32_t bt=(int32_t)b00*wx0+(int32_t)b01*fx;
            int32_t bb=(int32_t)b10*wx0+(int32_t)b11*fx;
            out[0]=(uint8_t)((rt*wy0+rb*fy+32768)>>16);
            out[1]=(uint8_t)((gt*wy0+gb*fy+32768)>>16);
            out[2]=(uint8_t)((bt*wy0+bb*fy+32768)>>16);
            out[3]=255u;
        }
    }
}
static void pb_text(uint8_t *r,int x,int y,const char *s) {
    if(x<0)x=(600-(int)z8_font20_measure_utf8(s,0))/2;
    insp_draw_text(r,x,y,590,s,0,255,255,255);
}
PBF_462 void z8_pbface_draw(uint8_t *r,const Z8PbfView *v) {
    if(!r)return;
    insp_fill_rect(r,0,0,600,380,0,0,0,255);
    insp_fill_rect(r,0,0,600,43,43,43,43,255);
    unsigned phase=v?v->phase:PBF_ERROR;
    unsigned err=v?v->error:PBF_SOURCE;
    const char *title="照片    人脸";
    const char *foot="MENU  关闭";
    const char *status=0;
    int move=phase==PBF_MOVE;
    int has_preview=(phase==PBF_CONFIRM && v && v->preview &&
                     v->preview_w>=16u && v->preview_w<=96u &&
                     v->preview_h>=16u && v->preview_h<=96u);
    if (v) {
        if (v->fixed && (phase == PBF_LOADING || phase == PBF_READING || phase == PBF_ANALYZE)) {
            memset(r, 0, 600u * 380u * 4u);
            return;
        }
        if (v->fixed && phase == PBF_SAVING) {
            insp_fill_rect(r, 0, 0, 600, 380, 12, 12, 12, 255);
            pb_text(r, -1, 180, "正在保存");
            return;
        }
        const Z8FaceVault *vault = (const Z8FaceVault *)(uintptr_t)
            __atomic_load_n(&z8_face_vault_ctrl()->vault_ptr_va, __ATOMIC_ACQUIRE);
        if (z8_p0_pb_draw_confirm(r, phase, err, v->person, v->target, v->pose, v->fixed,
                                  v->auto_supp, v->auto_core_cnt,
                                  has_preview ? v->preview : (const uint16_t *)0,
                                  v->preview_w, v->preview_h, vault)) {
            return;
        }
    }
    if (phase==PBF_SELECT || phase==PBF_CONFIRM || move) {
        const Z8PbfBox *boxes=move?&v->rect:v->boxes;
        unsigned count=move?1u:v->count,selected=move?0u:v->sel;
        const Z8PbfImage *im=&v->image;
        int w=(int)im->w,h=(int)im->h;
        if (!has_preview) {
            err=PBF_SOURCE;
            if(!im->y || !im->uv || w<2 || h<2 || w>640 || h>640 ||
               ((w|h)&1) || im->stride<im->w || im->stride>4096u)goto bad;
            err=PBF_NOFACE;
            if(!count || count>8u || selected>=count || (move && boxes->w!=boxes->h))goto bad;
            for(unsigned i=0;i<count;i++) {
                Z8PbfBox b=boxes[i];
                if(b.x<0 || b.y<0 || b.w<1 || b.h<1 ||
                   b.x>w-b.w || b.y>h-b.h)goto bad;
            }
        }
        if(phase!=PBF_CONFIRM){
            if(move){
                title=v->error==PBF_SOURCE?"照片    此区域不可放大":"照片    移动选框";
                foot="方向  移动    拨盘  大小    OK  检测    MENU  取消";
            } else if(v->detail==2u){
                title="照片    未检测到人脸    请确认选框";
                foot="拨盘  选区    OK  确认    MENU  取消";
            } else {
                title=v->detail?"照片    放大    选择人脸":"照片    选择人脸";
                foot=v->detail?"◀▶  选择    拨盘  选区    OK  确认    MENU  取消":
                      "◀▶  选择    拨盘  选区    OK  确认    MENU  关闭";
                char number[]="1/1";number[0]+=(char)selected;number[2]+=(char)(count-1u);
                pb_text(r,553,12,number);
            }
            int pw=w>=2*h?600:(300*w+h/2)/h, ph=w>=2*h?(600*h+w/2)/w:300;
            if(pw<1||ph<1){err=PBF_SOURCE;goto bad;}
            Z8PbfBox d={(600-pw)/2,45+(300-ph)/2,pw,ph};
            pb_photo(r,im,(Z8PbfBox){0,0,w,h},d);
            /* Draw the selected face last so overlapping boxes stay legible. */
            for(unsigned n=0;n<count;n++){
                unsigned i=(selected+1u+n)%count;
                Z8PbfBox b=boxes[i];
                int x=b.x*pw/w,y=b.y*ph/h;
                int fw=((b.x+b.w)*pw+w-1)/w-x,fh=((b.y+b.h)*ph+h-1)/h-y;
                int sel=i==selected;
                int t=(sel && fw>=6 && fh>=6)?3:1;
                insp_stroke_rect(r,d.x+x,d.y+y,fw,fh,t,sel?251:255,sel?214:255,sel?36:255,255);
            }
        }else{
            title=v->hi_res?"照片    高清确认":"照片    确认人脸";
            foot="请确认人脸清晰";
            insp_fill_rect(r,0,45,600,300,34,34,34,255);
            if(has_preview){
                pb_blit_rgb565(r,v->preview,v->preview_w,v->preview_h,(Z8PbfBox){22,67,256,256});
            }else{
                Z8PbfBox b=v->boxes[v->sel];
                /* Mirror the registration tile extent, center and border replication. */
                int side=(b.w>b.h?b.w:b.h)*4/3;
                int x=b.x+(b.w-side)/2,y=b.y+(b.h-side)/2;
                pb_photo(r,im,(Z8PbfBox){x,y,side,side},(Z8PbfBox){22,67,256,256});
            }
            char target[]="VIP 1";
            if(v->target && v->target<=8u) {
                target[4]+=(char)(v->target-1u);
                pb_text(r,312,68,target);
            }
            pb_text(r,312,108,v->target?"补充此人脸样本":"保存此人脸");
            insp_fill_rect(r,300,160,288,42,251,214,36,255);
            insp_draw_text(r,312,171,586,"OK      保存",0,0,0,0);
            pb_text(r,312,221,"MENU  取消");
        }
    } else {
        if(phase==PBF_LOADING || phase==PBF_READING || phase==PBF_ANALYZE) {
            status=phase==PBF_READING?"正在放大检测":phase==PBF_ANALYZE?"正在核对人脸":"正在检测人脸";
            foot="MENU  取消";
        } else if(phase==PBF_SAVING) {
            status="正在保存";foot="请勿关机";
        } else if(phase==PBF_DONE) {
            status="人脸已保存";
        } else {
bad:
            switch(err){
                case PBF_SOURCE: status="高清照片不可用";break;
                case PBF_NOFACE: status="未检测到人脸";break;
                case PBF_MULTI_FACE: status="检测到多人 · 请单人重拍";break;
                case PBF_Q_BLUR: status="画面偏模糊    请选清晰照片";break;
                case PBF_Q_POSE: status="角度偏大    请换照片";break;
                case PBF_Q_EYE: status="未看清眼睛    请换清晰照片";break;
                case PBF_Q_LM: status="人脸特征定位失败    请重选";break;
                case PBF_Q_VERIFY: status="未确认有效人脸    请重选";break;
                case PBF_Q_SMALL: status="人脸偏小    请放大选区";break;
                case PBF_Q_CROP: status="选框偏离人脸    请重选";break;
                case PBF_QUALITY: status="请选择清晰照片";break;
                case PBF_DUP:status="检测到重复人脸";break;
                case PBF_DUP_CONFLICT:status="双模型不匹配 · 请重拍";break;
                case PBF_WRONG_VIP:status="未确认同一人";break;
                case PBF_NO_SLOT:status="样本已满";break;
                case PBF_UNTRUSTED:status="请重新注册人脸";break;
                case PBF_FULL:status="人物已满";break;
                case PBF_MODEL:status="模型未加载";break;
                case PBF_SAVE:status="保存失败    请检查存储卡";break;
                case PBF_CHANGED:status="照片已切换";break;
                case PBF_BUSY:status="请重试";break;
                default:status="此照片不可用";break;
            }
            if(PBF_IS_QUALITY_ERR(err)) foot="拨盘  选区    MENU  关闭";
        }
        insp_fill_rect(r,0,45,600,300,34,34,34,255);
        int numbered=v && (phase==PBF_DONE || (phase==PBF_ERROR && err==PBF_DUP))
                     && v->person>0 && v->person<=8u;
        pb_text(r,-1,numbered?159:185,status);
        if(numbered) {
            char label[]="人物 #0";
            label[sizeof(label)-2]+=(char)v->person;
            pb_text(r,-1,207,label);
        }
    }
    pb_text(r,16,12,title);
    pb_text(r,14,353,foot);
}

/* ============================================================================
 * 3. Inspector Lifecycle & Key Controller (0 LL/SC, Lock-Free)
 * ============================================================================ */

void z8_face_insp_open(uint32_t person_slot) {
    if (person_slot >= Z8_FACE_VAULT_PERSONS) person_slot = 0u;
    Z8FaceVaultCtrl *c = z8_face_vault_ctrl_ensure_init();
    c->insp_person_slot    = person_slot;
    c->insp_sel_sample     = 0u;
    c->insp_del_armed      = 0u;
    c->insp_del_err        = 0u;
    c->insp_seen_lv        = 0u;
    c->insp_nav_prev       = 0xFFu; /* Ignore held OK key coming out of menu */
    c->insp_reenter_enroll = 0u;
    __atomic_store_n(&c->insp_dirty_seq, c->insp_dirty_seq + 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&c->insp_active, 1u, __ATOMIC_RELEASE);
}

void z8_face_insp_close(void) {
    volatile Z8FaceVaultCtrl *c = z8_face_vault_ctrl();
    if (__atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) != Z8_FACE_VAULT_CTRL_MAGIC) return;
    c->insp_del_armed = 0u;
    c->insp_del_err   = 0u;
    c->insp_seen_lv   = 0u;
    __atomic_store_n(&c->insp_active, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&c->insp_dirty_seq, c->insp_dirty_seq + 1u, __ATOMIC_RELEASE);
}

int z8_face_insp_is_active(void) {
    const volatile Z8FaceVaultCtrl *c = z8_face_vault_ctrl();
    if (__atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) != Z8_FACE_VAULT_CTRL_MAGIC) return 0;
    return (__atomic_load_n(&c->insp_active, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
}

int z8_face_insp_handle_keys(
    int            in_lv,
    const uint8_t *raw_body,
    uint32_t      *decoded_words,
    int32_t       *out_reenter_slot,
    uint32_t      *out_del_gal_arg
) {
    if (out_reenter_slot) *out_reenter_slot = -1;
    if (out_del_gal_arg)  *out_del_gal_arg  = UINT32_MAX;
    if (!raw_body || !decoded_words) return 0;
    volatile Z8FaceVaultCtrl *c = z8_face_vault_ctrl();
    if (__atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) != Z8_FACE_VAULT_CTRL_MAGIC) return 0;
    if (__atomic_load_n(&c->insp_active, __ATOMIC_ACQUIRE) == 0u) return 0;

    if (!in_lv) {
        if (c->insp_seen_lv != 0u) {
            /* User switched out of LiveView (e.g. physical Playback / Menu) -> close cleanly */
            z8_face_insp_close();
        }
        return 0;
    }
    c->insp_seen_lv = 1u;

    /* Hardware-verified Nikon Z8 MCU contacts (z8_capture_probe.py + 0x41020B68) */
    uint8_t b_right = ((raw_body[0x22u] != 0u) || ((decoded_words[0] & UINT32_C(0x00000080)) != 0u)) ? 1u : 0u;
    uint8_t b_left  = ((raw_body[0x23u] != 0u) || ((decoded_words[0] & UINT32_C(0x00000040)) != 0u)) ? 1u : 0u;
    uint8_t b_up    = ((raw_body[0x24u] != 0u) || ((decoded_words[0] & UINT32_C(0x00000020)) != 0u)) ? 1u : 0u;
    uint8_t b_down  = ((raw_body[0x25u] != 0u) || ((decoded_words[0] & UINT32_C(0x00000010)) != 0u)) ? 1u : 0u;
    uint8_t b_ok    = ((raw_body[0x2Au] != 0u) || (raw_body[0x4Au] != 0u) ||
                       ((decoded_words[0] & UINT32_C(0x00008000)) != 0u) ||
                       ((decoded_words[1] & UINT32_C(0x00000001)) != 0u) ||
                       ((decoded_words[2] & UINT32_C(0x00008000)) != 0u)) ? 1u : 0u;
    uint8_t b_disp  = ((decoded_words[2] & UINT32_C(0x00100000)) != 0u) ? 1u : 0u;
    uint8_t b_menu  = ((raw_body[0x43u] != 0u) ||
                       ((decoded_words[1] & UINT32_C(0x00008002)) != 0u)) ? 1u : 0u;
    uint8_t b_s1    = ((decoded_words[0] & UINT32_C(0x80000000)) != 0u) ? 1u : 0u;

    /* Strip nav/OK/DISP/S2 so inspector never moves AF box or fires shutter */
    decoded_words[0] &= ~UINT32_C(0x400080F0);
    decoded_words[1] &= ~UINT32_C(0x00000001);
    decoded_words[2] &= ~UINT32_C(0x00108000);

    uint8_t cur_mask = (uint8_t)((b_right << 0u) | (b_left << 1u) | (b_up << 2u) | (b_down << 3u) |
                                 (b_ok << 4u) | (b_disp << 5u) | (b_menu << 6u) | (b_s1 << 7u));
    uint8_t prev = c->insp_nav_prev;
    c->insp_nav_prev = cur_mask;
    uint8_t edge = (uint8_t)(cur_mask & (uint8_t)(~prev));

    /* MENU / Play / Half-press S1 closes Inspector Wall immediately */
    if ((edge & (1u << 6u)) != 0u || (edge & (1u << 7u)) != 0u) {
        decoded_words[1] &= ~UINT32_C(0x00008002);
        z8_face_insp_close();
        return 1;
    }

    uint32_t sel = c->insp_sel_sample & 7u;
    int dirty = 0;
    if (edge & (1u << 0u)) { /* Right */
        sel = (sel & 4u) | ((sel + 1u) & 3u);
        c->insp_del_armed = 0u; c->insp_del_err = 0u; dirty = 1;
    } else if (edge & (1u << 1u)) { /* Left */
        sel = (sel & 4u) | ((sel + 3u) & 3u);
        c->insp_del_armed = 0u; c->insp_del_err = 0u; dirty = 1;
    } else if ((edge & (1u << 2u)) || (edge & (1u << 3u))) { /* Up / Down toggles core <-> auto-learn */
        sel ^= 4u;
        c->insp_del_armed = 0u; c->insp_del_err = 0u; dirty = 1;
    } else if (edge & (1u << 5u)) { /* DISP: 2-tap delete selected sample */
        if (!c->insp_del_armed) {
            c->insp_del_armed = 1u;
            c->insp_del_err   = 0u;
            dirty = 1;
        } else {
            c->insp_del_armed = 0u;
            if (out_del_gal_arg) {
                *out_del_gal_arg = ((c->insp_person_slot & 7u) << 4u) | sel;
            }
            dirty = 1;
        }
    } else if (edge & (1u << 4u)) { /* OK / Sub-C: jump to re-shoot/supplement this VIP */
        if (sel>=Z8_FACE_VAULT_CORE_SLOTS || c->insp_del_armed) return 1;
        int32_t ps = (int32_t)(c->insp_person_slot & 7u);
        z8_face_insp_close();
        if (out_reenter_slot) *out_reenter_slot = ps;
        return 1;
    }

    if (dirty) {
        c->insp_sel_sample = sel;
        __atomic_store_n(&c->insp_dirty_seq, c->insp_dirty_seq + 1u, __ATOMIC_RELEASE);
    }
    return 1;
}

/* ============================================================================
 * 4. Bare-Metal live_ui.c 600x380 Scene Image Bridge (0 Heap When Closed!)
 * ============================================================================ */

#if defined(__aarch64__) && !defined(V71R7_HOST_TEST) && !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST)
typedef struct {
    uint32_t width, height, stride, format, pixels, reserved;
} Z8InspSceneImage;

_Static_assert(sizeof(Z8InspSceneImage) == 24u, "FxSceneImage header must be 24 B");

int z8_face_insp_compose_scene_img(uint32_t status,
                                   uint8_t **out_scene_data,
                                   uint32_t *out_scene_cap,
                                   uint32_t *out_scene_bytes) {
    (void)status;
    if (!out_scene_data || !out_scene_cap || !out_scene_bytes) return 0;
    volatile Z8FaceVaultCtrl *c = z8_face_vault_ctrl();
    int grid_on = z8_p0_grid_is_active();
    int insp_on = (__atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) == Z8_FACE_VAULT_CTRL_MAGIC &&
                   __atomic_load_n(&c->insp_active, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
    if (!grid_on && !insp_on) {
        return 0;
    }
    if (__atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) != Z8_FACE_VAULT_CTRL_MAGIC) {
        c = z8_face_vault_ctrl_ensure_init();
    }

    const uint32_t need = (uint32_t)sizeof(Z8InspSceneImage) + Z8_FACE_INSP_BYTES;
    uintptr_t buf_va = (uintptr_t)__atomic_load_n(&c->insp_heap_buf_va, __ATOMIC_ACQUIRE);
    if (buf_va == 0u) {
        void *p = ((void *(*)(uint32_t, uint32_t))(uintptr_t)UINT64_C(0x40D2C408))(need, 0u);
        if (!p) return 0;
        buf_va = (uintptr_t)p;
        __atomic_store_n(&c->insp_heap_buf_va, (uint64_t)buf_va, __ATOMIC_RELEASE);
    }

    uint32_t pslot = c->insp_person_slot & 7u;
    Z8FaceInspPersonInfo pinfo;
    memset(&pinfo, 0, sizeof(pinfo));
    const volatile Z8AiUiState *ui = z8_ai_ui_state();
    if (__atomic_load_n(&ui->magic, __ATOMIC_ACQUIRE) == Z8_AI_UI_STATE_MAGIC &&
        pslot < Z8_ENROLL_MAX_UI_PERSONS) {
        const volatile Z8AiPersonSummary *ps = &ui->persons[pslot];
        pinfo.valid          = ps->valid;
        pinfo.enabled        = ps->enabled;
        pinfo.angle_count    = ps->angle_count;
        pinfo.adaptive_count = (uint8_t)(ps->flags & 0xFFu);
        pinfo.facenp_cnt     = ps->facenp_cnt;
        pinfo.a1a_cnt        = ps->a1a_cnt;
        pinfo.legacy_cnt     = ps->legacy_cnt;
        for (uint32_t i = 0u; i < 16u; ++i) pinfo.label[i] = ps->label[i];
        pinfo.label[15] = '\0';
    }

    const Z8FaceVault *vault = (const Z8FaceVault *)(uintptr_t)__atomic_load_n(&c->vault_ptr_va, __ATOMIC_ACQUIRE);
    uint8_t *buf = (uint8_t *)buf_va;
    Z8InspSceneImage im = {
        Z8_FACE_INSP_W, Z8_FACE_INSP_H, Z8_FACE_INSP_W * 4u,
        1u /* FX_SCENE_RGBA8 */, (uint32_t)sizeof(Z8InspSceneImage), 0u
    };
    memcpy(buf, &im, sizeof(im));
    if (grid_on) {
        uint64_t t = 0ULL, f = 0ULL;
        __asm__ volatile("mrs %0, cntpct_el0; mrs %1, cntfrq_el0" : "=r"(t), "=r"(f));
        uint64_t now_us = f ? (t / f) * UINT64_C(1000000) + ((t % f) * UINT64_C(1000000)) / f : 0ULL;
        /* P0: Reuse exact ZFV1.insp_heap_buf_va (912,024 B) canvas — 0 B extra heap! */
        z8_p0_grid_render_into_buf(vault, now_us, buf + sizeof(im));
    } else {
        z8_face_insp_render_rgba(vault, &pinfo, pslot,
                                 c->insp_sel_sample & 7u,
                                 c->insp_del_armed,
                                 c->insp_del_err,
                                 buf + sizeof(im));
    }

    *out_scene_data  = buf;
    *out_scene_cap   = need;
    *out_scene_bytes = need;
    return 1;
}

void z8_face_insp_release_heap_buf(void) {
    volatile Z8FaceVaultCtrl *c = z8_face_vault_ctrl();
    if (__atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) != Z8_FACE_VAULT_CTRL_MAGIC) return;
    if (__atomic_load_n(&c->insp_active, __ATOMIC_ACQUIRE) != 0u ||
        z8_p0_grid_is_active() ||
        z8_p0_direct_is_active() ||
        z8_p0_guide_is_active()) return;
    uint64_t va = __atomic_load_n(&c->insp_heap_buf_va, __ATOMIC_ACQUIRE);
    if (va != 0ULL) {
        __atomic_store_n(&c->insp_heap_buf_va, 0ULL, __ATOMIC_RELEASE);
        ((void (*)(void *))(uintptr_t)UINT64_C(0x40D2C448))((void *)(uintptr_t)va);
    }
}
#else
int z8_face_insp_compose_scene_img(uint32_t status, uint8_t **d, uint32_t *c, uint32_t *b) {
    (void)status; (void)d; (void)c; (void)b;
    return 0;
}
void z8_face_insp_release_heap_buf(void) {}
#endif

/* ============================================================================
 * 5. r5 Canon-Style Dimmed Outer Scrim Guide & Full-Screen Dark Confirm Dialog
 *    STRICTLY placed in .face_ux.text.p0dir / .face_ux.rodata.p0dir (5,056 B free!)
 *    -> 0 B added to tight .face_ux_grid (664 B free)!
 * ============================================================================ */

#if defined(__aarch64__) && !defined(__APPLE__) && !defined(V71R7_HOST_TEST) && \
    !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST) && \
    !defined(P0_UX_HOST_TEST) && !defined(Z8_CONC_HOST_TEST)
#pragma clang section text=".fp_f2_menu.text.p0dir" rodata=".rodata.fp_f2.p0dir"
#endif

static __attribute__((unused)) void p0_pick_full_canvas(uint32_t vw, uint32_t vh, uint32_t *out_w, uint32_t *out_h) {
    if (vw >= vh) {
        /* 4:3 EVF (1280x960 -> 544x408) vs 3:2 LCD (720x480 / 1024x682 -> 576x384) */
        if (vw * 10u <= vh * 14u) { *out_w = 544u; *out_h = 408u; }
        else                      { *out_w = 576u; *out_h = 384u; }
    } else {
        if (vh * 10u <= vw * 14u) { *out_w = 408u; *out_h = 544u; }
        else                      { *out_w = 384u; *out_h = 576u; }
    }
}

static void p0_cfill(uint8_t *rgba, uint32_t cw, uint32_t ch,
                     int32_t x0, int32_t y0, int32_t w, int32_t h,
                     uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (w <= 0 || h <= 0) return;
    int32_t x1 = x0 + w, y1 = y0 + h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int32_t)cw) x1 = (int32_t)cw;
    if (y1 > (int32_t)ch) y1 = (int32_t)ch;
    for (int32_t y = y0; y < y1; ++y) {
        uint8_t *p = rgba + ((uint32_t)y * cw + (uint32_t)x0) * 4u;
        for (int32_t x = x0; x < x1; ++x) {
            p[0] = r; p[1] = g; p[2] = b; p[3] = a;
            p += 4u;
        }
    }
}

static void p0_cstroke(uint8_t *rgba, uint32_t cw, uint32_t ch,
                       int32_t x0, int32_t y0, int32_t w, int32_t h, int32_t thick,
                       uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (w <= 0 || h <= 0 || thick <= 0) return;
    if (thick * 2 > w) thick = w / 2;
    if (thick * 2 > h) thick = h / 2;
    if (thick <= 0) thick = 1;
    p0_cfill(rgba, cw, ch, x0, y0, w, thick, r, g, b, a);
    p0_cfill(rgba, cw, ch, x0, y0 + h - thick, w, thick, r, g, b, a);
    p0_cfill(rgba, cw, ch, x0, y0 + thick, thick, h - thick * 2, r, g, b, a);
    p0_cfill(rgba, cw, ch, x0 + w - thick, y0 + thick, thick, h - thick * 2, r, g, b, a);
}

static void p0_ctext_center(uint8_t *rgba, uint32_t cw, uint32_t ch,
                            int32_t cx, int32_t y, int32_t max_w,
                            const char *s, uint8_t r, uint8_t g, uint8_t b) {
    if (!s || !*s) return;
    int32_t tw = (int32_t)z8_font20_measure_utf8(s, 0);
    int32_t track = (tw > max_w) ? -1 : 0;
    if (track < 0) tw = (int32_t)z8_font20_measure_utf8(s, track);
    int32_t x = cx - (tw / 2);
    if (x < 6) x = 6;
    z8_font20_draw_utf8_buf(rgba, cw, ch, x, y, (int32_t)cw - 6, s, track, r, g, b);
}

static P0_UX_AIEXT_SEC void p0_cblit_rgb565(uint8_t *rgba, uint32_t cw, uint32_t ch,
                            const uint16_t *src, uint32_t sw, uint32_t sh,
                            int32_t dst_x, int32_t dst_y, int32_t dw, int32_t dh) {
    if (!src || sw < 2u || sh < 2u || dw <= 0 || dh <= 0) return;
    int32_t dx = ((int32_t)sw * 65536) / dw;
    int32_t dy = ((int32_t)sh * 65536) / dh;
    int32_t max_x_q8 = ((int32_t)sw - 1) * 256;
    int32_t max_y_q8 = ((int32_t)sh - 1) * 256;
    int32_t sy = (dy >> 1) - 32768;
    for (int32_t j = 0; j < dh; ++j, sy += dy) {
        int32_t py = dst_y + j;
        if (py < 0 || py >= (int32_t)ch) continue;
        int32_t sy_q8 = sy >> 8;
        if (sy_q8 < 0) sy_q8 = 0;
        if (sy_q8 > max_y_q8) sy_q8 = max_y_q8;
        int32_t y0 = sy_q8 >> 8, fy = sy_q8 & 255;
        int32_t y1 = (y0 + 1 < (int32_t)sh) ? (y0 + 1) : y0;
        int32_t wy0 = 256 - fy;
        const uint16_t *row0 = src + (uint32_t)y0 * sw;
        const uint16_t *row1 = src + (uint32_t)y1 * sw;
        int32_t sx = (dx >> 1) - 32768;
        for (int32_t i = 0; i < dw; ++i, sx += dx) {
            int32_t px = dst_x + i;
            if (px < 0 || px >= (int32_t)cw) continue;
            int32_t sx_q8 = sx >> 8;
            if (sx_q8 < 0) sx_q8 = 0;
            if (sx_q8 > max_x_q8) sx_q8 = max_x_q8;
            int32_t x0 = sx_q8 >> 8, fx = sx_q8 & 255;
            int32_t x1 = (x0 + 1 < (int32_t)sw) ? (x0 + 1) : x0;
            int32_t wx0 = 256 - fx;
            uint8_t r00, g00, b00, r01, g01, b01, r10, g10, b10, r11, g11, b11;
            rgb565_to_rgb8(row0[x0], &r00, &g00, &b00);
            rgb565_to_rgb8(row0[x1], &r01, &g01, &b01);
            rgb565_to_rgb8(row1[x0], &r10, &g10, &b10);
            rgb565_to_rgb8(row1[x1], &r11, &g11, &b11);
            int32_t rt = (int32_t)r00 * wx0 + (int32_t)r01 * fx;
            int32_t rb = (int32_t)r10 * wx0 + (int32_t)r11 * fx;
            int32_t gt = (int32_t)g00 * wx0 + (int32_t)g01 * fx;
            int32_t gb = (int32_t)g10 * wx0 + (int32_t)g11 * fx;
            int32_t bt = (int32_t)b00 * wx0 + (int32_t)b01 * fx;
            int32_t bb = (int32_t)b10 * wx0 + (int32_t)b11 * fx;
            uint8_t *o = rgba + ((uint32_t)py * cw + (uint32_t)px) * 4u;
            o[0] = (uint8_t)((rt * wy0 + rb * fy + 32768) >> 16);
            o[1] = (uint8_t)((gt * wy0 + gb * fy + 32768) >> 16);
            o[2] = (uint8_t)((bt * wy0 + bb * fy + 32768) >> 16);
            o[3] = 255u;
        }
    }
}

static void p0_dir_str_cat(char *dst, uint32_t cap, uint32_t *len, const char *src) {
    if (!dst || !len || !src) return;
    while (*src && *len + 1u < cap) dst[(*len)++] = *src++;
    dst[*len] = '\0';
}

static P0_UX_AIEXT_SEC const char *p0_dir_err_text(uint32_t err) {
    switch (err) {
        case PBF_NOFACE:       return P0_F20_ERR_NOFACE;
        case PBF_MULTI_FACE:   return P0_F20_ERR_MULTI;
        case PBF_Q_SMALL:      return P0_F20_DIR_ERR_SMALL;
        case PBF_Q_CROP:       return P0_F20_ERR_CROP;
        case PBF_Q_BLUR:       return P0_F20_DIR_ERR_BLUR;
        case PBF_Q_POSE:       return P0_F20_DIR_ERR_POSE;
        case PBF_Q_EYE:        return P0_F20_ERR_EYE;
        case PBF_Q_LM:         return P0_F20_ERR_LM;
        case PBF_Q_VERIFY:     return P0_F20_ERR_VERIFY;
        case PBF_DUP:          return P0_F20_DIR_ERR_DUP;
        case PBF_DUP_CONFLICT: return P0_F20_ERR_CONFLICT;
        case PBF_FULL:         return P0_F20_ERR_FULL;
        case PBF_WRONG_VIP:    return P0_F20_ERR_WRONG_VIP;
        case PBF_NO_SLOT:      return P0_F20_ERR_NO_SLOT;
        case PBF_UNTRUSTED:    return P0_F20_ERR_UNTRUSTED;
        case PBF_SAVE:         return P0_F20_DIR_ERR_SAVE;
        default:               return P0_F20_DIR_ERR_GENERIC;
    }
}

static P0_UX_AIEXT_SEC void p0_dir_draw_btn(uint8_t *rgba, uint32_t cw, uint32_t ch,
                            int32_t x, int32_t y, int32_t bw, int32_t bh,
                            const char *label, int focused) {
    uint8_t ink = focused ? 0 : 236;
    p0_cfill(rgba,cw,ch,x,y,bw,bh,focused?251:38,focused?214:38,focused?36:38,255);
    p0_ctext_center(rgba,cw,ch,x+bw/2,y+(bh-20)/2,bw-12,label,ink,ink,ink);
}

/* Canon-style Dimmed Outer Scrim + Bright Single Center Box */
P0_UX_P0_SEC void z8_p0_guide_render_rgba(uint8_t *rgba, uint32_t cw, uint32_t ch,
                                           uint32_t cue, uint32_t target_1based) {
    if (!rgba || cw < 128u || ch < 128u) return;

    /* 1. 58% dark outer matte veil RGBA(0, 0, 0, 148) across full viewport */
    p0_cfill(rgba, cw, ch, 0, 0, (int32_t)cw, (int32_t)ch, 0u, 0u, 0u, 148u);

    /* 2. 100% transparent center 50% short-edge square RGBA(0, 0, 0, 0) */
    uint32_t side = ((cw < ch ? cw : ch) / 2u) & ~1u;
    int32_t bx = (int32_t)((cw - side) / 2u);
    int32_t by = (int32_t)((ch - side) / 2u);
    int32_t iside = (int32_t)side;
    p0_cfill(rgba, cw, ch, bx, by, iside, iside, 0u, 0u, 0u, 0u);

    /* 3. Outer 1 px dark halo + 2 px crisp border + 4 px corner L-brackets (White -> Emerald Green) */
    int ready = cue == P0_READY;
    uint8_t fr = ready ? 40u  : 255u;
    uint8_t fg = ready ? 236u : 255u;
    uint8_t fb = ready ? 112u : 255u;
    p0_cstroke(rgba, cw, ch, bx - 1, by - 1, iside + 2, iside + 2, 1, 0u, 0u, 0u, 220u);
    p0_cstroke(rgba, cw, ch, bx, by, iside, iside, 2, fr, fg, fb, 255u);

    int32_t arm = iside / 6;
    if (arm < 16) arm = 16;
    const int32_t bt = 4;
    /* Top-left */
    p0_cfill(rgba, cw, ch, bx, by, arm, bt, fr, fg, fb, 255u);
    p0_cfill(rgba, cw, ch, bx, by, bt, arm, fr, fg, fb, 255u);
    /* Top-right */
    p0_cfill(rgba, cw, ch, bx + iside - arm, by, arm, bt, fr, fg, fb, 255u);
    p0_cfill(rgba, cw, ch, bx + iside - bt, by, bt, arm, fr, fg, fb, 255u);
    /* Bottom-left */
    p0_cfill(rgba, cw, ch, bx, by + iside - bt, arm, bt, fr, fg, fb, 255u);
    p0_cfill(rgba, cw, ch, bx, by + iside - arm, bt, arm, fr, fg, fb, 255u);
    /* Bottom-right */
    p0_cfill(rgba, cw, ch, bx + iside - arm, by + iside - bt, arm, bt, fr, fg, fb, 255u);
    p0_cfill(rgba, cw, ch, bx + iside - bt, by + iside - arm, bt, arm, fr, fg, fb, 255u);

    /* 4. Top compact header pill */
    char hdr[48];
    uint32_t hlen = 0u;
    hdr[0] = '\0';
    if (target_1based >= 1u && target_1based <= 8u) {
        char dig[4] = { ' ', 'P', (char)('0' + target_1based), '\0' };
        p0_dir_str_cat(hdr, sizeof(hdr), &hlen, P0_F20_ACT_ADD_SAMPLE);
        p0_dir_str_cat(hdr, sizeof(hdr), &hlen, dig);
    } else {
        p0_dir_str_cat(hdr, sizeof(hdr), &hlen, P0_F20_AIM_TITLE);
    }
    int32_t cx = (int32_t)(cw / 2u);
    int32_t htw = (int32_t)z8_font20_measure_utf8(hdr, 0);
    int32_t pill_w = htw + 28;
    if (pill_w > (int32_t)cw - 24) pill_w = (int32_t)cw - 24;
    int32_t pill_y = (by >= 52) ? ((by - 32) / 2) : 10;
    p0_cfill(rgba, cw, ch, cx - pill_w / 2, pill_y, pill_w, 30, 14u, 14u, 16u, 204u);
    p0_ctext_center(rgba, cw, ch, cx, pill_y + 5, pill_w - 10, hdr, 255u, 255u, 255u);

    /* 5. Bottom primary hint + MENU cancel cue */
    const char *hint = ready ? P0_F20_GUIDE_HINT_READY :
        cue==P0_MULTI ? P0_F20_AIM_MULTI : cue==P0_SMALL ? P0_F20_AIM_SMALL :
        cue==P0_LARGE ? P0_F20_AIM_LARGE : cue==P0_STEADY ? P0_F20_AIM_HOLD : P0_F20_GUIDE_HINT_AIM;
    int32_t hint_y = by + iside + 18;
    if (hint_y > (int32_t)ch - 56) hint_y = (int32_t)ch - 56;
    int32_t hw=(int32_t)z8_font20_measure_utf8(hint,0)/2+14;
    p0_cfill(rgba,cw,ch,cx-hw,hint_y-5,2*hw,30,0,0,0,200);
    if (cue==P0_MULTI) p0_cfill(rgba,cw,ch,cx-hw,hint_y-5,4,30,251,214,36,255);
    p0_ctext_center(rgba,cw,ch,cx,hint_y,(int32_t)cw-20,hint,fr,fg,fb);
    p0_key_strip(rgba,cw,ch,(int32_t)ch-27,P0_F20_GUIDE_FOOTER);
}

/* R6 full-screen confirmation (all 5 phases + From-Album unified) */
P0_UX_AIEXT_SEC void z8_p0_direct_confirm_render_rgba(uint8_t           *rgba,
                                                    uint32_t           cw,
                                                    uint32_t           ch,
                                                    uint32_t           phase,
                                                    uint32_t           err,
                                                    uint32_t           person_1based,
                                                    uint32_t           flags,
                                                    uint32_t           focus_btn,
                                                    const uint16_t    *portrait,
                                                    uint16_t           pw,
                                                    uint16_t           ph,
                                                    const Z8FaceVault *vault) {
    if (!rgba || cw < 128u || ch < 128u) return;

    p0_cfill(rgba,cw,ch,0,0,cw,ch,0,0,0,255);
    p0_cfill(rgba,cw,ch,0,ch-42,cw,42,43,43,43,255);
    int supplement=(flags & Z8_P0_DIR_FLAG_AUTO_SUPP) || ((flags>>4u)&15u);
    if (phase==Z8_P0_DIR_CONFIRM || phase==Z8_P0_DIR_ERROR) {
        p0_cfill(rgba,cw,ch,0,0,cw,44,43,43,43,255);
        z8_font20_draw_utf8_buf(rgba,cw,ch,14,12,cw-8,
            supplement ? P0_F20_ACT_ADD_SAMPLE : P0_F20_AIM_TITLE,0,255,255,255);
    }
    int32_t cx = (int32_t)(cw / 2u);
    int32_t top_pad = (ch > 420u) ? ((int32_t)(ch - 384u) / 2) : 0;
    int32_t foot_y = (int32_t)ch - 34;
    int32_t btn_y = top_pad + 264;
    if (btn_y + 52 > foot_y) btn_y = foot_y - 54;
    const int32_t bw = cw>=410 ? 188 : 164, bh = 44, gap = 6;
    int32_t lbx = cx - (gap / 2) - bw;
    int32_t rbx = cx + (gap / 2);

    int has_port = (portrait && pw >= 16u && pw <= 160u && ph >= 16u && ph <= 160u) ? 1 : 0;
    int from_album = ((flags & Z8_P0_DIR_FLAG_FROM_ALBUM) != 0u) ? 1 : 0;
    uint32_t pnum = (person_1based >= 1u && person_1based <= 8u) ? person_1based : 1u;

    if (phase == (uint32_t)Z8_P0_DIR_EXTRACTING) {
        int32_t card_w = ((int32_t)cw >= 360) ? 312 : ((int32_t)cw - 32);
        int32_t card_y = top_pad + 114;
        p0_cfill(rgba, cw, ch, cx - card_w / 2, card_y, card_w, 132, 23u, 24u, 28u, 255u);
        p0_cstroke(rgba, cw, ch, cx - card_w / 2, card_y, card_w, 132, 1, 64u, 68u, 78u, 255u);
        p0_ctext_center(rgba, cw, ch, cx, card_y + 42, card_w - 20,
                        P0_F20_DIR_EXTRACTING, 255u, 255u, 255u);
        /* 3 subtle Nikon amber progress pips */
        p0_cfill(rgba, cw, ch, cx - 22, card_y + 84, 8, 8, 247u, 215u, 35u, 255u);
        p0_cfill(rgba, cw, ch, cx - 4,  card_y + 84, 8, 8, 168u, 150u, 52u, 255u);
        p0_cfill(rgba, cw, ch, cx + 14, card_y + 84, 8, 8, 88u,  93u,  104u, 255u);
        p0_ctext_center(rgba, cw, ch, cx, foot_y, (int32_t)cw - 20,
                        P0_F20_GUIDE_FOOTER, 142u, 149u, 162u);
        return;
    }

    if (phase == (uint32_t)Z8_P0_DIR_CONFIRM) {
        int auto_supp = ((flags & Z8_P0_DIR_FLAG_AUTO_SUPP) != 0u) ? 1 : 0;
        uint32_t target = (flags >> 4u) & 0xFu;
        int is_supp = (auto_supp || (target >= 1u && target <= 8u)) ? 1 : 0;

        if (!is_supp) {
            /* New person registration confirm: clean centered 160x160 portrait */
            p0_ctext_center(rgba,cw,ch,cx,top_pad+229,cw-24,P0_F20_CFM_NEW_SUB,255,255,255);
            const int32_t ps = 160;
            int32_t px = cx - ps / 2, py = top_pad + 56;
            p0_cfill(rgba, cw, ch, px, py, ps, ps, 24u, 25u, 30u, 255u);
            if (has_port) {
                p0_cblit_rgb565(rgba, cw, ch, portrait, pw, ph, px, py, ps, ps);
            }
            p0_cstroke(rgba, cw, ch, px - 2, py - 2, ps + 4, ps + 4, 2, 88u, 93u, 104u, 255u);
        } else {
            /* Auto-Supplement or Explicit Supplement: side-by-side 2x 128x128 portraits */
            p0_ctext_center(rgba,cw,ch,cx,top_pad+229,cw-24,
                            auto_supp ? P0_F20_CFM_AUTO_TITLE : P0_F20_CFM_AUTO_HINT,255,255,255);
            const int32_t p2 = 128, pgap = 36;
            int32_t lx = cx - pgap / 2 - p2;
            int32_t rx = cx + pgap / 2;
            int32_t py = top_pad + 56;

            /* Left: existing Z8FaceVault Slot 0 anchor */
            p0_cfill(rgba, cw, ch, lx, py, p2, p2, 24u, 25u, 30u, 255u);
            const uint16_t *base_px = (const uint16_t *)0;
            if (vault && vault->hdr.magic == Z8_FACE_VAULT_MAGIC &&
                vault->entries[pnum - 1u][0].meta.valid) {
                base_px = vault->entries[pnum - 1u][0].rgb565;
            }
            if (base_px) {
                p0_cblit_rgb565(rgba, cw, ch, base_px, Z8_FACE_THUMB_W, Z8_FACE_THUMB_H,
                                lx, py, p2, p2);
            } else {
                p0_ctext_center(rgba, cw, ch, lx + p2 / 2, py + 54, p2 - 8,
                                P0_F20_NO_PHOTO, 168u, 174u, 184u);
            }
            p0_cstroke(rgba, cw, ch, lx - 2, py - 2, p2 + 4, p2 + 4, 2, 88u, 93u, 104u, 255u);

            char lcap[24];
            uint32_t ll = 0u;
            char ptag[4] = { 'P', (char)('0' + pnum), ' ', '\0' };
            lcap[0] = '\0';
            p0_dir_str_cat(lcap, sizeof(lcap), &ll, ptag);
            p0_dir_str_cat(lcap, sizeof(lcap), &ll, P0_F20_DIR_CAP_BASE);
            p0_ctext_center(rgba, cw, ch, lx + p2 / 2, py + p2 + 8, p2 + 24,
                            lcap, 168u, 174u, 184u);

            /* Center arrow */
            p0_ctext_center(rgba, cw, ch, cx, py + 52, pgap, "▶", 255u, 255u, 255u);

            /* Right: new captured portrait */
            p0_cfill(rgba, cw, ch, rx, py, p2, p2, 24u, 25u, 30u, 255u);
            if (has_port) {
                p0_cblit_rgb565(rgba, cw, ch, portrait, pw, ph, rx, py, p2, p2);
            }
            p0_cstroke(rgba, cw, ch, rx - 2, py - 2, p2 + 4, p2 + 4, 2, 247u, 215u, 35u, 255u);
            p0_ctext_center(rgba, cw, ch, rx + p2 / 2, py + p2 + 8, p2 + 24,
                            P0_F20_DIR_CAP_NEW, 247u, 215u, 35u);
        }

        int foc_r = (focus_btn != 0u) ? 1 : 0;
        p0_dir_draw_btn(rgba, cw, ch, lbx, btn_y, bw, bh,
                        from_album ? P0_F20_GUIDE_FOOTER : P0_F20_DIR_BTN_CANCEL,
                        from_album ? 0 : !foc_r);
        p0_dir_draw_btn(rgba, cw, ch, rbx, btn_y, bw, bh,
                        is_supp ? P0_F20_ACT_ADD_SAMPLE : P0_F20_DIR_TITLE_NEW,
                        from_album ? 1 : foc_r);
        p0_key_strip(rgba,cw,ch,foot_y,from_album ? P0_F20_DIR_FOOTER_ALBUM : P0_F20_DIR_FOOTER_CFM);
        return;
    }

    if (phase == (uint32_t)Z8_P0_DIR_SAVING) {
        if (has_port) {
            const int32_t ps = 128;
            int32_t px = cx - ps / 2, py = top_pad + 76;
            p0_cblit_rgb565(rgba, cw, ch, portrait, pw, ph, px, py, ps, ps);
            p0_cstroke(rgba, cw, ch, px - 2, py - 2, ps + 4, ps + 4, 2, 88u, 93u, 104u, 255u);
            p0_ctext_center(rgba, cw, ch, cx, py + ps + 28, (int32_t)cw - 24,
                            P0_F20_DIR_SAVING, 255u, 255u, 255u);
        } else {
            p0_ctext_center(rgba, cw, ch, cx, top_pad + 172, (int32_t)cw - 24,
                            P0_F20_DIR_SAVING, 255u, 255u, 255u);
        }
        return;
    }

    if (phase == (uint32_t)Z8_P0_DIR_DONE) {
        p0_ctext_center(rgba, cw, ch, cx, top_pad + 24, (int32_t)cw - 24,
                        P0_F20_CFM_SAVED, 40u, 236u, 112u);
        if (has_port) {
            const int32_t ps = 160;
            int32_t px = cx - ps / 2, py = top_pad + 72;
            p0_cblit_rgb565(rgba, cw, ch, portrait, pw, ph, px, py, ps, ps);
            p0_cstroke(rgba, cw, ch, px - 2, py - 2, ps + 4, ps + 4, 2, 247u, 215u, 35u, 255u);
        }
        char sub[32];
        uint32_t sl = 0u;
        char dig[2] = { (char)('0' + pnum), '\0' };
        sub[0] = '\0';
        p0_dir_str_cat(sub, sizeof(sub), &sl, P0_F20_DIR_SAVED_TO);
        p0_dir_str_cat(sub, sizeof(sub), &sl, dig);
        p0_ctext_center(rgba, cw, ch, cx, has_port ? (top_pad + 258) : (top_pad + 172),
                        (int32_t)cw - 24, sub, 255u, 255u, 255u);
        p0_ctext_center(rgba, cw, ch, cx, foot_y, (int32_t)cw - 20,
                        P0_F20_DIR_OK_CLOSE, 142u, 149u, 162u);
        return;
    }

    /* Z8_P0_DIR_ERROR: High-contrast dark error card + [ 关闭 ] [ 重拍 ] */
    /* Non-fatal capture failure. The album has no retake action. */
    for (int k=0;k<24;++k) {
        int dx=k*3/5;
        p0_cfill(rgba,cw,ch,cx-dx-1,top_pad+78+k,2*dx+3,1,251,214,36,255);
    }
    p0_cfill(rgba,cw,ch,cx-1,top_pad+85,3,9,0,0,0,255);
    p0_cfill(rgba,cw,ch,cx-1,top_pad+96,3,3,0,0,0,255);
    p0_ctext_center(rgba,cw,ch,cx,top_pad+127,cw-24,p0_dir_err_text(err),255,255,255);
    if (!from_album && err==PBF_NOFACE)
        p0_ctext_center(rgba,cw,ch,cx,top_pad+170,cw-24,P0_F20_RETRY,204,204,204);

    if (from_album) {
        p0_dir_draw_btn(rgba, cw, ch, cx - bw / 2, btn_y, bw, bh, P0_F20_DIR_OK_CLOSE, 1);
    } else {
        int foc_r = (focus_btn != 0u) ? 1 : 0;
        p0_dir_draw_btn(rgba, cw, ch, lbx, btn_y, bw, bh, P0_F20_DIR_BTN_CLOSE, !foc_r);
        p0_dir_draw_btn(rgba, cw, ch, rbx, btn_y, bw, bh, P0_F20_DIR_BTN_RESHOOT, foc_r);
        p0_key_strip(rgba,cw,ch,foot_y,"◀▶ 选择   OK 确定   MENU 关闭");
    }
}

#if defined(__aarch64__) && !defined(V71R7_HOST_TEST) && !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST)
static uint8_t *p0_ensure_shared_canvas(uint32_t *cap_out) {
    volatile Z8FaceVaultCtrl *c = z8_face_vault_ctrl();
    if (__atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) != Z8_FACE_VAULT_CTRL_MAGIC) {
        c = z8_face_vault_ctrl_ensure_init();
    }
    const uint32_t need = (uint32_t)sizeof(Z8InspSceneImage) + Z8_FACE_INSP_BYTES; /* 912,024 B */
    uintptr_t buf_va = (uintptr_t)__atomic_load_n(&c->insp_heap_buf_va, __ATOMIC_ACQUIRE);
    if (buf_va == 0u) {
        void *p = ((void *(*)(uint32_t, uint32_t))(uintptr_t)UINT64_C(0x40D2C408))(need, 0u);
        if (!p) return (uint8_t *)0;
        buf_va = (uintptr_t)p;
        __atomic_store_n(&c->insp_heap_buf_va, (uint64_t)buf_va, __ATOMIC_RELEASE);
    }
    if (cap_out) *cap_out = need;
    return (uint8_t *)buf_va;
}

P0_UX_DIR_SEC int z8_p0_guide_compose_scene_img(uint32_t status, uint32_t vw, uint32_t vh,
                                                uint8_t **data_out, uint32_t *cap_out,
                                                uint32_t *bytes_out) {
    if (!data_out || !cap_out || !bytes_out || !vw || !vh) return 0;
    uint32_t cap = 0u;
    uint8_t *buf = p0_ensure_shared_canvas(&cap);
    if (!buf) return 0;

    uint32_t cw = 576u, ch = 384u;
    p0_pick_full_canvas(vw, vh, &cw, &ch);
    uint32_t img_bytes = cw * ch * 4u;
    if ((uint32_t)sizeof(Z8InspSceneImage) + img_bytes > cap) return 0;

    Z8InspSceneImage im = {
        cw, ch, cw * 4u, 1u /* FX_SCENE_RGBA8 */, (uint32_t)sizeof(Z8InspSceneImage), 0u
    };
    memcpy(buf, &im, sizeof(im));
    z8_p0_guide_render_rgba(buf + sizeof(im), cw, ch, status & 15u, (status >> 4u) & 0xFu);

    *data_out  = buf;
    *cap_out   = cap;
    *bytes_out = (uint32_t)sizeof(im) + img_bytes;
    return 1;
}

P0_UX_AIEXT_SEC int z8_p0_direct_confirm_compose_scene_img(uint32_t status, uint32_t vw, uint32_t vh,
                                                         uint8_t **data_out, uint32_t *cap_out,
                                                         uint32_t *bytes_out) {
    (void)status;
    if (!data_out || !cap_out || !bytes_out || !vw || !vh) return 0;
    if (!z8_p0_direct_is_active()) return 0;
    uint32_t cap = 0u;
    uint8_t *buf = p0_ensure_shared_canvas(&cap);
    if (!buf) return 0;

    uint32_t cw = 576u, ch = 384u;
    p0_pick_full_canvas(vw, vh, &cw, &ch);
    uint32_t img_bytes = cw * ch * 4u;
    if ((uint32_t)sizeof(Z8InspSceneImage) + img_bytes > cap) return 0;

    const volatile Z8FaceP0GridState *gv = z8_p0_grid_view();
    uint32_t phase  = __atomic_load_n(&gv->dir_c2.direct_phase, __ATOMIC_ACQUIRE);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint32_t err    = gv->dir_c2.direct_err;
    uint32_t person = gv->dir_c2.person_1based;
    uint32_t flags  = gv->dir_c2.flags;
    uint64_t pva    = __atomic_load_n(&gv->dir_c2.portrait_va, __ATOMIC_ACQUIRE);
    uint16_t pw     = gv->dir_c2.portrait_w;
    uint16_t ph     = gv->dir_c2.portrait_h;
    uint32_t fbtn   = (__atomic_load_n(&gv->dir_c0.magic, __ATOMIC_ACQUIRE) == Z8_P0_DIRECT_MAGIC)
                    ? (__atomic_load_n(&gv->dir_c0.focus_btn, __ATOMIC_ACQUIRE) & 1u) : 1u;

    const uint16_t *portrait = (const uint16_t *)(uintptr_t)pva;
    if (!portrait) {
        const volatile Z8EnrollSharedBlock *sh = z8_enroll_shared_state();
        if (__atomic_load_n(&sh->magic, __ATOMIC_ACQUIRE) == Z8_ENROLL_SHARED_MAGIC &&
            sh->version == Z8_ENROLL_SHARED_VERSION) {
            const Z8Pbf *p = (const Z8Pbf *)(uintptr_t)__atomic_load_n(&sh->pbf, __ATOMIC_ACQUIRE);
            if (p && __atomic_load_n(&p->preview_valid, __ATOMIC_ACQUIRE) &&
                p->preview_w >= 16u && p->preview_h >= 16u) {
                portrait = p->preview_rgb565;
                pw = p->preview_w;
                ph = p->preview_h;
            }
        }
    }

    const volatile Z8FaceVaultCtrl *vc = z8_face_vault_ctrl();
    const Z8FaceVault *vault = (__atomic_load_n(&vc->magic, __ATOMIC_ACQUIRE) == Z8_FACE_VAULT_CTRL_MAGIC)
                             ? (const Z8FaceVault *)(uintptr_t)__atomic_load_n(&vc->vault_ptr_va, __ATOMIC_ACQUIRE)
                             : (const Z8FaceVault *)0;

    Z8InspSceneImage im = {
        cw, ch, cw * 4u, 1u /* FX_SCENE_RGBA8 */, (uint32_t)sizeof(Z8InspSceneImage), 0u
    };
    memcpy(buf, &im, sizeof(im));
    z8_p0_direct_confirm_render_rgba(buf + sizeof(im), cw, ch,
                                     phase, err, person, flags, fbtn,
                                     portrait, pw, ph, vault);

    *data_out  = buf;
    *cap_out   = cap;
    *bytes_out = (uint32_t)sizeof(im) + img_bytes;
    return 1;
}
#else
P0_UX_DIR_SEC int z8_p0_guide_compose_scene_img(uint32_t status, uint32_t vw, uint32_t vh,
                                                uint8_t **d, uint32_t *c, uint32_t *b) {
    (void)status; (void)vw; (void)vh; (void)d; (void)c; (void)b;
    return 0;
}
P0_UX_AIEXT_SEC int z8_p0_direct_confirm_compose_scene_img(uint32_t status, uint32_t vw, uint32_t vh,
                                                         uint8_t **d, uint32_t *c, uint32_t *b) {
    (void)status; (void)vw; (void)vh; (void)d; (void)c; (void)b;
    return 0;
}
#endif
