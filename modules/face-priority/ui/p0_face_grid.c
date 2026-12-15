/* SPDX-License-Identifier: MIT
 * Nikon Z8 C 4.71r2 — Track C P0 Face Registration & Management UX Prototype
 * Deliverable 1: Sony-style 2x4 Avatar Grid UI in Nikon Native Menu Aesthetic
 *
 * Strictly freestanding scalar C11 (-Oz -mgeneral-regs-only -mstrict-align):
 *   - 0 writable .data/.bss globals.
 *   - 0 FP, 0 SIMD, 0 Q-spills, 0 ARMv8.2+, 0 LL/SC.
 *   - Reuses Z8FaceVault 64x64 RGB565 thumbnails & z8_font20_draw_utf8_buf.
 */
#include "p0_face_grid.h"
#include "p0_ui_labels.h"
#include <string.h>

#if defined(__aarch64__) && !defined(__APPLE__) && !defined(V71R7_HOST_TEST) && \
    !defined(Z8_FACEPRIO_HOST_TEST) && !defined(Z8_ENROLL_HOST_TEST) && !defined(P0_UX_HOST_TEST)
#pragma clang section text=".face_ux_p0" rodata=".face_ux_p0.rodata"
#endif

/* ============================================================================
 * 1. Pure-Integer RGBA8888 Primitives (600x380 Canvas, Nikon Charcoal/Yellow)
 * ============================================================================ */

static inline void grid_set_px(uint8_t *rgba, int32_t x, int32_t y,
                               uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (x < 0 || y < 0 || x >= (int32_t)P0_GRID_W || y >= (int32_t)P0_GRID_H) return;
    uint8_t *p = rgba + ((uint32_t)y * P0_GRID_W + (uint32_t)x) * 4u;
    p[0] = r; p[1] = g; p[2] = b; p[3] = a;
}

static void grid_fill_rect(uint8_t *rgba, int32_t x0, int32_t y0, int32_t w, int32_t h,
                           uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (w <= 0 || h <= 0) return;
    int32_t x1 = x0 + w, y1 = y0 + h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int32_t)P0_GRID_W) x1 = (int32_t)P0_GRID_W;
    if (y1 > (int32_t)P0_GRID_H) y1 = (int32_t)P0_GRID_H;
    for (int32_t y = y0; y < y1; ++y) {
        uint8_t *p = rgba + ((uint32_t)y * P0_GRID_W + (uint32_t)x0) * 4u;
        for (int32_t x = x0; x < x1; ++x) {
            p[0] = r; p[1] = g; p[2] = b; p[3] = a;
            p += 4u;
        }
    }
}

static void grid_dim_rect(uint8_t *rgba, int32_t x0, int32_t y0, int32_t w, int32_t h) {
    if (w <= 0 || h <= 0) return;
    int32_t x1 = x0 + w, y1 = y0 + h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int32_t)P0_GRID_W) x1 = (int32_t)P0_GRID_W;
    if (y1 > (int32_t)P0_GRID_H) y1 = (int32_t)P0_GRID_H;
    for (int32_t y = y0; y < y1; ++y) {
        uint8_t *p = rgba + ((uint32_t)y * P0_GRID_W + (uint32_t)x0) * 4u;
        for (int32_t x = x0; x < x1; ++x) {
            /* 35% luminance dim via pure integer shift: (c * 90) >> 8 */
            p[0] = (uint8_t)(((uint32_t)p[0] * 90u) >> 8u);
            p[1] = (uint8_t)(((uint32_t)p[1] * 90u) >> 8u);
            p[2] = (uint8_t)(((uint32_t)p[2] * 90u) >> 8u);
            p += 4u;
        }
    }
}

static void grid_stroke_rect(uint8_t *rgba, int32_t x0, int32_t y0, int32_t w, int32_t h,
                             int32_t thick, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (w <= 0 || h <= 0 || thick <= 0) return;
    if (thick * 2 > w) thick = w / 2;
    if (thick * 2 > h) thick = h / 2;
    if (thick <= 0) thick = 1;
    grid_fill_rect(rgba, x0, y0, w, thick, r, g, b, a);
    grid_fill_rect(rgba, x0, y0 + h - thick, w, thick, r, g, b, a);
    grid_fill_rect(rgba, x0, y0 + thick, thick, h - thick * 2, r, g, b, a);
    grid_fill_rect(rgba, x0 + w - thick, y0 + thick, thick, h - thick * 2, r, g, b, a);
}

static inline void grid_rgb565_to_rgb8(uint16_t px, uint8_t *r, uint8_t *g, uint8_t *b) {
    uint32_t r5 = (px >> 11u) & 31u;
    uint32_t g6 = (px >> 5u)  & 63u;
    uint32_t b5 = px & 31u;
    *r = (uint8_t)((r5 << 3u) | (r5 >> 2u));
    *g = (uint8_t)((g6 << 2u) | (g6 >> 4u));
    *b = (uint8_t)((b5 << 3u) | (b5 >> 2u));
}

/* Crisp integer bilinear RGB565 (64x64) -> arbitrary square (dw x dh) blit,
 * optional dimmed mode when VIP is disabled. */
static void grid_blit_thumb_scaled(uint8_t *rgba, int32_t dst_x, int32_t dst_y,
                                   int32_t dw, int32_t dh,
                                   const uint16_t rgb565[Z8_FACE_THUMB_PIXELS],
                                   int dimmed) {
    if (dw <= 0 || dh <= 0 || !rgb565) return;
    const int32_t sw = (int32_t)Z8_FACE_THUMB_W;
    const int32_t sh = (int32_t)Z8_FACE_THUMB_H;
    const int32_t dx = (sw * 65536) / dw;
    const int32_t dy = (sh * 65536) / dh;
    const int32_t max_x_q8 = (sw - 1) * 256;
    const int32_t max_y_q8 = (sh - 1) * 256;
    int32_t sy = (dy >> 1) - 32768;

    for (int32_t j = 0; j < dh; ++j, sy += dy) {
        int32_t sy_q8 = sy >> 8;
        if (sy_q8 < 0) sy_q8 = 0;
        if (sy_q8 > max_y_q8) sy_q8 = max_y_q8;
        int32_t y0 = sy_q8 >> 8;
        int32_t fy = sy_q8 & 255;
        int32_t y1 = (y0 + 1 < sh) ? (y0 + 1) : y0;
        int32_t wy0 = 256 - fy;
        const uint16_t *row0 = rgb565 + (uint32_t)y0 * Z8_FACE_THUMB_W;
        const uint16_t *row1 = rgb565 + (uint32_t)y1 * Z8_FACE_THUMB_W;

        int32_t sx = (dx >> 1) - 32768;
        for (int32_t i = 0; i < dw; ++i, sx += dx) {
            int32_t sx_q8 = sx >> 8;
            if (sx_q8 < 0) sx_q8 = 0;
            if (sx_q8 > max_x_q8) sx_q8 = max_x_q8;
            int32_t x0 = sx_q8 >> 8;
            int32_t fx = sx_q8 & 255;
            int32_t x1 = (x0 + 1 < sw) ? (x0 + 1) : x0;
            int32_t wx0 = 256 - fx;

            uint8_t r00, g00, b00, r01, g01, b01, r10, g10, b10, r11, g11, b11;
            grid_rgb565_to_rgb8(row0[x0], &r00, &g00, &b00);
            grid_rgb565_to_rgb8(row0[x1], &r01, &g01, &b01);
            grid_rgb565_to_rgb8(row1[x0], &r10, &g10, &b10);
            grid_rgb565_to_rgb8(row1[x1], &r11, &g11, &b11);

            int32_t rt = (int32_t)r00 * wx0 + (int32_t)r01 * fx;
            int32_t rb = (int32_t)r10 * wx0 + (int32_t)r11 * fx;
            int32_t gt = (int32_t)g00 * wx0 + (int32_t)g01 * fx;
            int32_t gb = (int32_t)g10 * wx0 + (int32_t)g11 * fx;
            int32_t bt = (int32_t)b00 * wx0 + (int32_t)b01 * fx;
            int32_t bb = (int32_t)b10 * wx0 + (int32_t)b11 * fx;

            uint8_t r = (uint8_t)((rt * wy0 + rb * fy + 32768) >> 16);
            uint8_t g = (uint8_t)((gt * wy0 + gb * fy + 32768) >> 16);
            uint8_t b = (uint8_t)((bt * wy0 + bb * fy + 32768) >> 16);
            if (dimmed) {
                uint32_t luma = ((uint32_t)r * 77u + (uint32_t)g * 150u + (uint32_t)b * 29u) >> 9u;
                r = (uint8_t)luma;
                g = (uint8_t)luma;
                b = (uint8_t)luma;
            }
            grid_set_px(rgba, dst_x + i, dst_y + j, r, g, b, 255u);
        }
    }
}

/* Crisp 9x9 geometric 5-point star glyph (zero font dependency!) for active VIP */
static void grid_draw_star9(uint8_t *rgba, int32_t x0, int32_t y0,
                            uint8_t r, uint8_t g, uint8_t b) {
    static const uint16_t k_star[9] = {
        0x010u, /* ....#.... */
        0x038u, /* ...###... */
        0x038u, /* ...###... */
        0x1FFu, /* ######### */
        0x0FEu, /* .#######. */
        0x07Cu, /* ..#####.. */
        0x0FEu, /* .#######. */
        0x1C7u, /* ###...### */
        0x101u  /* #.......# */
    };
    for (int32_t y = 0; y < 9; ++y) {
        uint16_t row = k_star[y];
        for (int32_t x = 0; x < 9; ++x) {
            if ((row & (1u << (8 - x))) != 0u) {
                grid_fill_rect(rgba, x0 + 2*x, y0 + 2*y, 2, 2, r, g, b, 255u);
            }
        }
    }
}

/* Crisp geometric '+' icon for empty slots */
static void grid_draw_plus(uint8_t *rgba, int32_t cx, int32_t cy, int32_t arm, int32_t thick,
                           uint8_t r, uint8_t g, uint8_t b) {
    int32_t half = thick / 2;
    grid_fill_rect(rgba, cx - arm, cy - half, arm * 2 + 1, thick, r, g, b, 255u);
    grid_fill_rect(rgba, cx - half, cy - arm, thick, arm * 2 + 1, r, g, b, 255u);
}

/* Minimal freestanding UTF-8 string builder (zero snprintf bloat) */
typedef struct p0_gstr {
    char     buf[96];
    uint32_t len;
} P0GStr;

static void gstr_init(P0GStr *s) { s->len = 0u; s->buf[0] = '\0'; }
static void gstr_cat(P0GStr *s, const char *txt) {
    if (!txt) return;
    while (*txt && s->len + 1u < sizeof(s->buf)) s->buf[s->len++] = *txt++;
    s->buf[s->len] = '\0';
}
static void gstr_u32(P0GStr *s, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    if (v == 0u) tmp[n++] = '0';
    else {
        while (v > 0u && n < 11u) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    }
    while (n > 0u && s->len + 1u < sizeof(s->buf)) s->buf[s->len++] = tmp[--n];
    s->buf[s->len] = '\0';
}

static void grid_draw_text(uint8_t *rgba, int32_t x, int32_t y, int32_t max_x,
                           const char *s, int32_t track,
                           uint8_t r, uint8_t g, uint8_t b) {
    z8_font20_draw_utf8_buf(rgba, P0_GRID_W, P0_GRID_H, x, y, max_x, s, track, r, g, b);
}

static const uint16_t *grid_find_thumb(const Z8FaceVault *vault, uint32_t pslot) {
    if (!vault || vault->hdr.magic != Z8_FACE_VAULT_MAGIC || pslot >= Z8_FACE_VAULT_PERSONS) {
        return (const uint16_t *)0;
    }
    /* Prefer frontal anchor slot 0, then first valid core slot 1..3 */
    for (uint32_t s = 0u; s < Z8_FACE_VAULT_CORE_SLOTS; ++s) {
        if (vault->entries[pslot][s].meta.valid) {
            return vault->entries[pslot][s].rgb565;
        }
    }
    return (const uint16_t *)0;
}

/* ============================================================================
 * 2. Lifecycle & Key-Handling State Machine (0 Globals, Anti-Leak)
 * ============================================================================ */

/* The gallery is packed. Only the first free slot can append a person. */
static unsigned grid_add_slot(const P0GridPersonSlot *slots) {
    unsigned i=0;
    while (i<P0_GRID_SLOTS && slots[i].valid) ++i;
    return i;
}

void p0_face_grid_open(P0FaceGridState *st, uint8_t initial_cursor) {
    if (!st) return;
    uint32_t prev_seq = st->dirty_seq;
    memset(st, 0, sizeof(*st));
    st->active             = 1u;
    st->mode               = (uint8_t)P0_GRID_MODE_BROWSE;
    st->cursor             = (initial_cursor < P0_GRID_SLOTS) ? initial_cursor : 0u;
    st->nav_prev           = 0xFFu; /* Ignore held OK/MENU coming out of Setup Menu */
    st->source_target_slot = -1;
    st->dirty_seq          = prev_seq + 1u;
}

void p0_face_grid_close(P0FaceGridState *st) {
    if (!st) return;
    st->active              = 0u;
    st->mode                = (uint8_t)P0_GRID_MODE_BROWSE;
    st->action_cursor       = 0u;
    st->source_cursor       = 0u;
    st->del_armed           = 0u;
    st->toast               = (uint8_t)P0_GRID_TOAST_NONE;
    st->toast_until_us      = 0u;
    st->source_target_slot  = -1;
    st->source_from_actions = 0u;
    st->seen_lv             = 0u;
    st->dirty_seq++;
}

uint8_t p0_face_grid_decode_hw_keys(const uint8_t *raw_body,
                                    uint32_t      *decoded_words,
                                    int            strip_keys) {
    if (!raw_body || !decoded_words) return 0u;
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

    if (strip_keys) {
        decoded_words[0] &= ~UINT32_C(0x400080F0);
        decoded_words[1] &= ~UINT32_C(0x00000001);
        decoded_words[2] &= ~UINT32_C(0x00108000);
        if (b_menu) decoded_words[1] &= ~UINT32_C(0x00008002);
    }

    return (uint8_t)((b_right << 0u) | (b_left << 1u) | (b_up << 2u) | (b_down << 3u) |
                     (b_ok << 4u) | (b_disp << 5u) | (b_menu << 6u) | (b_s1 << 7u));
}

int p0_face_grid_handle_key_mask(P0FaceGridState        *st,
                                 const P0GridPersonSlot  slots[P0_GRID_SLOTS],
                                 uint8_t                 cur_mask,
                                 int                     in_lv,
                                 uint64_t                now_us,
                                 P0GridEvent            *out_ev) {
    if (out_ev) memset(out_ev, 0, sizeof(*out_ev));
    if (!st || !slots || !st->active) return 0;

    if (!in_lv) {
        if (st->seen_lv != 0u) {
            p0_face_grid_close(st);
            if (out_ev) {
                out_ev->action = (uint32_t)P0_GRID_ACT_CLOSE;
                out_ev->target_slot = -1;
                out_ev->dirty = 1u;
            }
        }
        return 0;
    }
    st->seen_lv = 1u;

    /* Auto-expire transient toast */
    if (st->toast != (uint8_t)P0_GRID_TOAST_NONE && st->toast_until_us != 0u &&
        now_us >= st->toast_until_us) {
        st->toast = (uint8_t)P0_GRID_TOAST_NONE;
        st->toast_until_us = 0u;
        st->dirty_seq++;
        if (out_ev) out_ev->dirty = 1u;
    }

    uint8_t prev = st->nav_prev;
    st->nav_prev = cur_mask;
    uint8_t edge = (uint8_t)(cur_mask & (uint8_t)(~prev));
    if (edge == 0u) return 1;

    /* Half-press S1 always exits cleanly without stale state */
    if ((edge & P0_KEY_S1) != 0u) {
        p0_face_grid_close(st);
        if (out_ev) {
            out_ev->action = (uint32_t)P0_GRID_ACT_CLOSE;
            out_ev->target_slot = -1;
            out_ev->dirty = 1u;
        }
        return 1;
    }

    uint8_t cur = st->cursor & 7u;
    unsigned add=grid_add_slot(slots);
    if (cur>add) st->cursor=cur=(uint8_t)add;
    int occupied = (slots[cur].valid != 0u) ? 1 : 0;
    int dirty = 0;

    if (st->mode == (uint8_t)P0_GRID_MODE_BROWSE) {
        if ((edge & P0_KEY_MENU) != 0u) {
            p0_face_grid_close(st);
            if (out_ev) {
                out_ev->action = (uint32_t)P0_GRID_ACT_CLOSE;
                out_ev->target_slot = -1;
                out_ev->dirty = 1u;
            }
            return 1;
        } else if ((edge & (P0_KEY_RIGHT|P0_KEY_LEFT|P0_KEY_UP|P0_KEY_DOWN)) != 0u) {
            unsigned last=add<8 ? add : 7;
            if (edge & P0_KEY_RIGHT) cur=cur==last ? 0 : cur+1;
            else if (edge & P0_KEY_LEFT) cur=cur ? cur-1 : last;
            else if (last>=4) cur=(cur^4u)>last ? last : (cur^4u);
            else if (edge & P0_KEY_DOWN) cur=last;
            else cur=0;
            st->cursor=cur;
            dirty=1;
        } else if ((edge & P0_KEY_OK) != 0u) {
            if (!occupied) {
                /* Empty slot -> directly open Unified 2-Source Registration Picker */
                st->mode                = (uint8_t)P0_GRID_MODE_SOURCE_PICK;
                st->source_cursor       = (uint8_t)P0_SRC_PHOTO_CAPTURE;
                st->source_target_slot  = -1;
                st->source_from_actions = 0u;
                st->del_armed           = 0u;
                dirty = 1;
            } else if (cur > 0u) {
                /* Occupied slot #2..#8 -> 1-tap fast-pin as #1 priority VIP! */
                if (out_ev) {
                    out_ev->action      = (uint32_t)P0_GRID_ACT_PIN_TOP;
                    out_ev->target_slot = (int32_t)cur;
                    out_ev->dirty       = 1u;
                }
                st->cursor         = 0u;
                st->toast          = (uint8_t)P0_GRID_TOAST_PINNED;
                st->toast_until_us = now_us + P0_GRID_TOAST_DURATION_US;
                dirty = 1;
            } else {
                /* Occupied slot #1 (already top priority):
                 * if disabled, re-enable immediately; else open Quick Action Bar */
                if (!slots[0].enabled) {
                    if (out_ev) {
                        out_ev->action      = (uint32_t)P0_GRID_ACT_TOGGLE_ENABLE;
                        out_ev->target_slot = 0;
                        out_ev->dirty       = 1u;
                    }
                    st->toast          = (uint8_t)P0_GRID_TOAST_TOGGLED;
                    st->toast_until_us = now_us + P0_GRID_TOAST_DURATION_US;
                } else {
                    st->mode          = (uint8_t)P0_GRID_MODE_ACTIONS;
                    st->action_cursor = (uint8_t)P0_QACT_ADD_SAMPLE;
                    st->del_armed     = 0u;
                    st->toast         = (uint8_t)P0_GRID_TOAST_ALREADY_TOP;
                    st->toast_until_us = now_us + P0_GRID_TOAST_DURATION_US;
                }
                dirty = 1;
            }
        } else if ((edge & P0_KEY_DISP) != 0u) {
            if (occupied) {
                /* Secondary key DISP: open Quick Action Bar (or direct inspector if #1?)
                 * Always open Quick Action Bar so Add Sample / View Samples / Delete
                 * are uniformly 1 click away on ANY occupied VIP slot! */
                st->mode          = (uint8_t)P0_GRID_MODE_ACTIONS;
                st->action_cursor = (uint8_t)((cur == 0u) ? P0_QACT_VIEW_SAMPLES : P0_QACT_ADD_SAMPLE);
                st->del_armed     = 0u;
                dirty = 1;
            }
        }
    } else if (st->mode == (uint8_t)P0_GRID_MODE_ACTIONS) {
        if ((edge & (P0_KEY_MENU | P0_KEY_DISP)) != 0u) {
            st->mode      = (uint8_t)P0_GRID_MODE_BROWSE;
            st->del_armed = 0u;
            dirty = 1;
        } else if ((edge & (P0_KEY_UP | P0_KEY_LEFT)) != 0u) {
            st->action_cursor = (uint8_t)((st->action_cursor + P0_QACT_COUNT - 1u) % P0_QACT_COUNT);
            st->del_armed = 0u;
            dirty = 1;
        } else if ((edge & (P0_KEY_DOWN | P0_KEY_RIGHT)) != 0u) {
            st->action_cursor = (uint8_t)((st->action_cursor + 1u) % P0_QACT_COUNT);
            st->del_armed = 0u;
            dirty = 1;
        } else if ((edge & P0_KEY_OK) != 0u) {
            if (!occupied) {
                st->mode = (uint8_t)P0_GRID_MODE_BROWSE;
                st->del_armed = 0u;
                dirty = 1;
            } else if (st->action_cursor == (uint8_t)P0_QACT_ADD_SAMPLE) {
                st->mode                = (uint8_t)P0_GRID_MODE_SOURCE_PICK;
                st->source_cursor       = (uint8_t)P0_SRC_PHOTO_CAPTURE;
                st->source_target_slot  = (int8_t)cur;
                st->source_from_actions = 1u;
                st->del_armed           = 0u;
                dirty = 1;
            } else if (st->action_cursor == (uint8_t)P0_QACT_VIEW_SAMPLES) {
                st->mode      = (uint8_t)P0_GRID_MODE_BROWSE;
                st->del_armed = 0u;
                if (out_ev) {
                    out_ev->action      = (uint32_t)P0_GRID_ACT_OPEN_INSPECTOR;
                    out_ev->target_slot = (int32_t)cur;
                    out_ev->dirty       = 1u;
                }
                dirty = 1;
            } else if (st->action_cursor == (uint8_t)P0_QACT_PIN_OR_TOGGLE) {
                st->mode      = (uint8_t)P0_GRID_MODE_BROWSE;
                st->del_armed = 0u;
                if (cur > 0u) {
                    if (out_ev) {
                        out_ev->action      = (uint32_t)P0_GRID_ACT_PIN_TOP;
                        out_ev->target_slot = (int32_t)cur;
                        out_ev->dirty       = 1u;
                    }
                    st->cursor         = 0u;
                    st->toast          = (uint8_t)P0_GRID_TOAST_PINNED;
                    st->toast_until_us = now_us + P0_GRID_TOAST_DURATION_US;
                } else {
                    if (out_ev) {
                        out_ev->action      = (uint32_t)P0_GRID_ACT_TOGGLE_ENABLE;
                        out_ev->target_slot = 0;
                        out_ev->dirty       = 1u;
                    }
                    st->toast          = (uint8_t)P0_GRID_TOAST_TOGGLED;
                    st->toast_until_us = now_us + P0_GRID_TOAST_DURATION_US;
                }
                dirty = 1;
            } else if (st->action_cursor == (uint8_t)P0_QACT_DELETE) {
                if (!st->del_armed) {
                    st->del_armed = 1u;
                    dirty = 1;
                } else {
                    st->del_armed = 0u;
                    st->mode      = (uint8_t)P0_GRID_MODE_BROWSE;
                    st->toast     = (uint8_t)P0_GRID_TOAST_DELETED;
                    st->toast_until_us = now_us + P0_GRID_TOAST_DURATION_US;
                    if (out_ev) {
                        out_ev->action      = (uint32_t)P0_GRID_ACT_DELETE_PERSON;
                        out_ev->target_slot = (int32_t)cur;
                        out_ev->dirty       = 1u;
                    }
                    dirty = 1;
                }
            }
        }
    } else if (st->mode == (uint8_t)P0_GRID_MODE_SOURCE_PICK) {
        if ((edge & P0_KEY_MENU) != 0u) {
            st->mode = st->source_from_actions ? (uint8_t)P0_GRID_MODE_ACTIONS
                                               : (uint8_t)P0_GRID_MODE_BROWSE;
            st->source_target_slot  = -1;
            st->source_from_actions = 0u;
            st->del_armed           = 0u;
            dirty = 1;
        } else if ((edge & (P0_KEY_UP | P0_KEY_LEFT)) != 0u) {
            st->source_cursor = (uint8_t)((st->source_cursor + P0_SRC_USER_COUNT - 1u) % P0_SRC_USER_COUNT);
            dirty = 1;
        } else if ((edge & (P0_KEY_DOWN | P0_KEY_RIGHT)) != 0u) {
            st->source_cursor = (uint8_t)((st->source_cursor + 1u) % P0_SRC_USER_COUNT);
            dirty = 1;
        } else if ((edge & P0_KEY_OK) != 0u) {
            int32_t tgt = (int32_t)st->source_target_slot;
            uint32_t src = (uint32_t)(st->source_cursor % P0_SRC_USER_COUNT);
            p0_face_grid_close(st);
            if (out_ev) {
                out_ev->action        = (uint32_t)P0_GRID_ACT_START_ENROLL;
                out_ev->target_slot   = tgt;
                out_ev->enroll_source = src;
                out_ev->dirty         = 1u;
            }
            return 1;
        }
    }

    if (dirty) {
        st->dirty_seq++;
        if (out_ev) out_ev->dirty = 1u;
    }
    return 1;
}

/* ============================================================================
 * 3. 600x380 Flagship Nikon-Aesthetic 2x4 Avatar Grid Renderer
 * ============================================================================ */

/* Space-separated key / action pairs. Right align to the safe area. */
void p0_key_strip(uint8_t *rgba, uint32_t w, uint32_t h, int y, const char *labels) {
    char words[8][32];
    int widths[8], n=0, total=0;
    while (*labels && n<8) {
        while (*labels==' ') ++labels;
        if (!*labels) break;
        unsigned len=0;
        while (*labels && *labels!=' ') {
            if (len+1<sizeof(words[0])) words[n][len++]=*labels;
            ++labels;
        }
        words[n][len]=0;
        ++n;
    }
    int size=24;
    do {
        total=10;
        for(int i=0;i<n;i++) {
            widths[i]=z8_face_width(words[i],size);
            total+=widths[i]+16;
        }
        if(total<=(int)w || size==18) break;
        size-=2;
    } while(1);
    int x=(int)w-total;
    if(x<0) x=0;
    for(int i=0;i<n;i++) {
        int badge=words[i][0]>='A' && words[i][0]<='Z';
        if(badge) {
            int width=widths[i]+10;
            int radius=words[i][0]=='O'?15:6;
            for(int r=0;r<30;r++) {
                int py=y-5+r;
                if((unsigned)py>=h) continue;
                int dy=2*radius-1-2*(r<15?r:29-r);
                if(dy<0) dy=0;
                for(int c=0;c<width;c++) {
                    if((unsigned)(x+c)>=w) continue;
                    int dx=2*radius-1-2*(c<width/2?c:width-1-c);
                    if(dx<0) dx=0;
                    int d=4*radius*radius-dx*dx-dy*dy;
                    if(d< -4*radius) continue;
                    uint8_t *q=rgba+4*((unsigned)py*w+(unsigned)(x+c));
                    int edge=16*(radius-1)-d;
                    if(d<edge) edge=d;
                    int ink=128+edge*28/radius;
                    if(ink<0) ink=0;
                    if(ink>225) ink=225;
                    q[0]=q[1]=q[2]=(uint8_t)(22+ink);
                    q[3]=255;
                }
            }
        }
        z8_face_text(rgba,w,h,x+5,y+(20-size)/2,w-2,words[i],size,248);
        x+=widths[i]+16;
    }
}

static void grid_render_tile(uint8_t *rgba, const Z8FaceVault *vault,
                             const P0GridPersonSlot *ps, uint32_t slot, int is_sel, int add) {
    const int tw=138, th=134, tx=12+(int)(slot&3u)*146, ty=54+(int)(slot>>2)*143;
    const uint8_t y_r=251,y_g=214,y_b=36;
    grid_fill_rect(rgba,tx,ty,tw,th,16,16,16,255);
    if (is_sel) grid_stroke_rect(rgba,tx,ty,tw,th,3,y_r,y_g,y_b,255);
    else grid_stroke_rect(rgba,tx,ty,tw,th,2,83,83,83,255);
    z8_face_corners(rgba,P0_GRID_W,P0_GRID_H,tx,ty,tw,th,10,is_sel?3:2,is_sel?0xfbd624ffu:0x535353ffu);
    if (ps->valid) {
        int enabled=ps->enabled;
        const uint16_t *thumb=ps->has_thumb ? grid_find_thumb(vault,slot) : NULL;
        if (thumb) grid_blit_thumb_scaled(rgba,tx+19,ty+5,100,100,thumb,!enabled);
        else grid_draw_text(rgba,tx+49,ty+45,tx+tw,P0_F20_NO_PHOTO,0,190,190,190);
        if (slot==0u) grid_draw_star9(rgba,tx+4,ty+9,255,255,255);
        P0GStr lbl;
        gstr_init(&lbl);
        if (ps->label[0] != '\0') {
            for (uint32_t i = 0u; i < 15u && ps->label[i] != '\0'; ++i) {
                char c[2] = { ps->label[i], '\0' };
                gstr_cat(&lbl, c);
            }
        } else {
            gstr_cat(&lbl, "VIP ");
            gstr_u32(&lbl, slot + 1u);
        }
        uint32_t lw = z8_font20_measure_utf8(lbl.buf, -1);
        int32_t lx = tx + (tw - (int32_t)lw) / 2;
        if (lx < tx + 6) lx = tx + 6;

        if (is_sel) {
            grid_fill_rect(rgba, tx + 3, ty + 106, tw - 6, th - 109, y_r, y_g, y_b, 255u);
            grid_draw_text(rgba, lx, ty + 109, tx + tw - 5, lbl.buf, -1, 0u, 0u, 0u);
        } else {
            uint8_t ink=enabled ? 244 : 136;
            grid_fill_rect(rgba,tx+2,ty+106,tw-4,th-108,40,40,40,255);
            grid_draw_text(rgba,lx,ty+109,tx+tw-5,lbl.buf,-1,ink,ink,ink);
        }
    } else if (add) {
        uint8_t v=is_sel?255:148;
        grid_draw_plus(rgba,tx+tw/2,ty+th/2,16,4,v,v,v);
    }
}

static void grid_render_source_modal(uint8_t *rgba, const P0FaceGridState *st) {
    grid_dim_rect(rgba, 0, 45, (int32_t)P0_GRID_W, 301);

    const int32_t mx = 120, my = 104, mw = 360, mh = 172;
    grid_fill_rect(rgba, mx, my, mw, mh, 34u, 34u, 34u, 255u);
    grid_fill_rect(rgba, mx, my, mw, 40, 46u, 46u, 46u, 255u);
    grid_fill_rect(rgba, mx, my + 40, mw, 2, 0u, 0u, 0u, 255u);
    grid_stroke_rect(rgba, mx, my, mw, mh, 2, 251u, 214u, 36u, 255u);

    int is_supp = (st->source_target_slot >= 0 && st->source_target_slot < (int8_t)P0_GRID_SLOTS) ? 1 : 0;
    P0GStr hdr;
    gstr_init(&hdr);
    if (is_supp) {
        gstr_cat(&hdr, "VIP ");
        gstr_u32(&hdr, (uint32_t)st->source_target_slot + 1u);
        gstr_cat(&hdr, " · ");
        gstr_cat(&hdr, P0_F20_PICK_TITLE_ADD);
    } else {
        gstr_cat(&hdr, P0_F20_PICK_TITLE_NEW);
    }
    grid_draw_text(rgba, mx + 16, my + 10, mx + mw - 14, hdr.buf, 0, 255u, 255u, 255u);

    const char *items[P0_SRC_USER_COUNT];
    items[0] = is_supp ? P0_F20_SRC_PHOTO_ADD : P0_F20_SRC_PHOTO_NEW;
    items[1] = is_supp ? P0_F20_SRC_ALBUM_ADD : P0_F20_SRC_ALBUM;

    for (uint32_t i = 0u; i < P0_SRC_USER_COUNT; ++i) {
        int32_t ry = my + 54 + (int32_t)i * 52;
        int sel = (st->source_cursor == i) ? 1 : 0;
        if (sel) {
            grid_fill_rect(rgba, mx + 14, ry, mw - 28, 42, 251u, 214u, 36u, 255u);
            grid_draw_text(rgba, mx + 30, ry + 11, mx + mw - 24, items[i], 0, 0u, 0u, 0u);
        } else {
            grid_fill_rect(rgba, mx + 14, ry, mw - 28, 42, 44u, 44u, 44u, 255u);
            grid_stroke_rect(rgba, mx + 14, ry, mw - 28, 42, 1, 70u, 70u, 70u, 255u);
            grid_draw_text(rgba, mx + 30, ry + 11, mx + mw - 24, items[i], 0, 240u, 240u, 240u);
        }
    }
}

static void grid_render_actions_modal(uint8_t *rgba,
                                      const P0FaceGridState *st,
                                      const Z8FaceVault *vault,
                                      const P0GridPersonSlot slots[P0_GRID_SLOTS]) {
    grid_dim_rect(rgba, 0, 45, (int32_t)P0_GRID_W, 301);

    uint32_t cur = st->cursor & 7u;
    const P0GridPersonSlot *ps = &slots[cur];

    const int32_t mx = 116, my = 60, mw = 368, mh = 266;
    grid_fill_rect(rgba, mx, my, mw, mh, 34u, 34u, 34u, 255u);
    grid_fill_rect(rgba, mx, my, mw, 58, 46u, 46u, 46u, 255u);
    grid_fill_rect(rgba, mx, my + 58, mw, 2, 0u, 0u, 0u, 255u);
    grid_stroke_rect(rgba, mx, my, mw, mh, 2, 251u, 214u, 36u, 255u);

    /* Selected VIP 44x44 mini portrait in modal header */
    const uint16_t *thumb = ps->has_thumb ? grid_find_thumb(vault, cur) : (const uint16_t *)0;
    grid_fill_rect(rgba, mx + 14, my + 7, 44, 44, 18u, 18u, 18u, 255u);
    if (thumb) {
        grid_blit_thumb_scaled(rgba, mx + 14, my + 7, 44, 44, thumb, !ps->enabled);
    }
    grid_stroke_rect(rgba, mx + 13, my + 6, 46, 46, 1,
                     ps->is_active_vip ? 56u : 90u,
                     ps->is_active_vip ? 180u : 90u,
                     ps->is_active_vip ? 255u : 90u, 255u);

    P0GStr hdr;
    gstr_init(&hdr);
    gstr_cat(&hdr, "#");
    gstr_u32(&hdr, cur + 1u);
    gstr_cat(&hdr, "  ");
    if (ps->label[0] != '\0') gstr_cat(&hdr, ps->label);
    else { gstr_cat(&hdr, "VIP "); gstr_u32(&hdr, cur + 1u); }
    gstr_cat(&hdr, "   ");
    gstr_u32(&hdr, ps->core_count > 4u ? 4u : ps->core_count);
    gstr_cat(&hdr, "/4");
    grid_draw_text(rgba, mx + 70, my + 19, mx + mw - 12, hdr.buf, 0, 255u, 255u, 255u);

    const char *opts[P0_QACT_COUNT];
    opts[0] = P0_F20_ACT_ADD_SAMPLE;
    opts[1] = P0_F20_ACT_VIEW_SAMPLES;
    opts[2] = (cur > 0u) ? P0_F20_ACT_PIN_TOP : P0_F20_ACT_TOGGLE;
    opts[3] = st->del_armed ? P0_F20_ACT_DELETE_CFM : P0_F20_ACT_DELETE;

    for (uint32_t i = 0u; i < P0_QACT_COUNT; ++i) {
        int32_t ry = my + 70 + (int32_t)i * 46;
        int sel = (st->action_cursor == i) ? 1 : 0;
        if (sel) {
            uint8_t fr = (i == P0_QACT_DELETE && st->del_armed) ? 214u : 251u;
            uint8_t fg = (i == P0_QACT_DELETE && st->del_armed) ? 60u  : 214u;
            uint8_t fb = (i == P0_QACT_DELETE && st->del_armed) ? 48u  : 36u;
            uint8_t ink = (i == P0_QACT_DELETE && st->del_armed) ? 255u : 0u;
            grid_fill_rect(rgba, mx + 14, ry, mw - 28, 38, fr, fg, fb, 255u);
            grid_draw_text(rgba, mx + 28, ry + 9, mx + mw - 20, opts[i], 0, ink, ink, ink);
        } else {
            grid_fill_rect(rgba, mx + 14, ry, mw - 28, 38, 44u, 44u, 44u, 255u);
            grid_stroke_rect(rgba, mx + 14, ry, mw - 28, 38, 1, 68u, 68u, 68u, 255u);
            grid_draw_text(rgba, mx + 28, ry + 9, mx + mw - 20, opts[i], 0, 236u, 236u, 236u);
        }
    }
}

void p0_face_grid_render_rgba(const P0FaceGridState  *st,
                              const Z8FaceVault      *vault,
                              const P0GridPersonSlot  slots[P0_GRID_SLOTS],
                              uint64_t                now_us,
                              uint8_t                *rgba_out) {
    if (!rgba_out) return;
    memset(rgba_out, 0, P0_GRID_BYTES);
    if (!st || !slots) return;

    const int32_t W = (int32_t)P0_GRID_W;
    const int32_t H = (int32_t)P0_GRID_H;

    /* Nikon native menu dark-charcoal chrome */
    grid_fill_rect(rgba_out, 0, 0, W, H, 0u, 0u, 0u, 255u);
    grid_fill_rect(rgba_out, 0, 0, W, 43, 43u, 43u, 43u, 255u);
    grid_fill_rect(rgba_out, 0, 43, W, 2, 0u, 0u, 0u, 255u);
    grid_fill_rect(rgba_out, 0, 346, W, H - 346, 43u, 43u, 43u, 255u);

    uint32_t occ_cnt = 0u;
    for (uint32_t i = 0u; i < P0_GRID_SLOTS; ++i) {
        if (slots[i].valid) occ_cnt++;
    }

    /* Header left: Title + occupancy counter */
    P0GStr title;
    gstr_init(&title);
    gstr_cat(&title, P0_F20_GRID_TITLE);
    gstr_cat(&title, "  ");
    gstr_u32(&title, occ_cnt);
    gstr_cat(&title, "/8");
    z8_face_text(rgba_out,W,H,16,8,340,title.buf,28,255);

    /* Header right: immediate visual toast OR priority indicator */
    int show_toast = (st->toast != (uint8_t)P0_GRID_TOAST_NONE &&
                      (st->toast_until_us == 0u || now_us < st->toast_until_us)) ? 1 : 0;
    if (show_toast) {
        const char *tstr = (st->toast == (uint8_t)P0_GRID_TOAST_PINNED)      ? P0_F20_PINNED_OK :
                           (st->toast == (uint8_t)P0_GRID_TOAST_ALREADY_TOP) ? P0_F20_ALREADY_TOP :
                           (st->toast == (uint8_t)P0_GRID_TOAST_DELETED)     ? P0_F20_DELETED_OK :
                                                                               P0_F20_TOGGLED_OK;
        uint32_t tw = z8_font20_measure_utf8(tstr, 0);
        int32_t tx = W - 18 - (int32_t)tw;
        if (tx < 340) tx = 340;
        grid_fill_rect(rgba_out, tx - 10, 7, (int32_t)tw + 20, 29, 251u, 214u, 36u, 255u);
        grid_draw_text(rgba_out, tx, 12, W - 12, tstr, 0, 0u, 0u, 0u);
    }

    /* Render all 8 slots in 2x4 grid */
    uint32_t cur = st->cursor & 7u;
    for (uint32_t s = 0u; s < P0_GRID_SLOTS; ++s) {
        int is_sel = (st->mode == (uint8_t)P0_GRID_MODE_BROWSE && s == cur) ? 1 : 0;
        grid_render_tile(rgba_out, vault, &slots[s], s, is_sel, s == grid_add_slot(slots));
    }

    /* Optional modal overlays */
    const char *foot;
    if (st->mode == (uint8_t)P0_GRID_MODE_SOURCE_PICK) {
        grid_render_source_modal(rgba_out, st);
        foot = P0_F20_FOOT_MODAL;
    } else if (st->mode == (uint8_t)P0_GRID_MODE_ACTIONS) {
        grid_render_actions_modal(rgba_out, st, vault, slots);
        foot = P0_F20_FOOT_MODAL;
    } else {
        if (!slots[cur].valid) foot = P0_F20_FOOT_EMPTY;
        else if (cur == 0u)    foot = P0_F20_FOOT_OCC_TOP;
        else                   foot = P0_F20_FOOT_OCC_OTHER;
    }

    p0_key_strip(rgba_out,W,H,353,foot);
}
