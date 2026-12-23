/* SPDX-License-Identifier: GPL-3.0-only */
/* Birds: when the module is on, and the subject that the camera shows and focuses on.  Whole numbers only. */
#include "z8_bird_af.h"
#include "bird_link.h"
#include "z8_faceprio_abi.h"
#include "z8_subject_select_abi.h"

int z8_bird_af_on(void)
{
    const volatile Z8NfControlState *c = z8_nf_ctrl();

    return c->magic == Z8_NF_CTRL_MAGIC && !c->safe_bypass && !*(const volatile uint32_t *)Z8_NF_STANDBY_QUIESCE_VA
        && !*(const volatile uint32_t *)Z8_DRAM_PHOTO_VIDEO_SW_VA && (*(const volatile uint32_t *)Z8_DRAM_PHOTO_SUBJ_DETECT_VA & 15u) == BIRD_SUBJECT
        && !__atomic_load_n(&bird_anchor()->off_flag, __ATOMIC_ACQUIRE);
}

void z8_bird_af_set(int on)
{
    __atomic_store_n(&bird_anchor()->off_flag, on ? 0u : 1u, __ATOMIC_RELEASE);
}

/* The stock firmware makes its own subject out of the parts that bird_hits hands it, some looks late.  Here it gets the places of now. */
int z8_bird_af_packet(z8_af_subject_packet_t *pkt)
{
    static const uint8_t at[BIRD_PARTS] = { offsetof(z8_af_subject_entry_t, head), offsetof(z8_af_subject_entry_t, face), offsetof(z8_af_subject_entry_t, eye_right), offsetof(z8_af_subject_entry_t, eye_left) };          /* an animal has its body where people have the head */
    struct bird_memory *m = bird_mem();
    const uint32_t now = bird_ms();
    struct bird_target t;
    z8_af_subject_entry_t *e = pkt->entries;

    if (!m || !bird_runs_m(m) || !bird_get(&t, &m->target, sizeof t) || !t.area)
        return 0;
    pkt->entry_count = t.shown != 0;
    if (!t.shown)
        return 1;
    for (unsigned i = 0; i < sizeof *e / 4u; i++)
        ((uint32_t *)e)[i] = 0;
    e->group_id = t.shown;
    e->subject_type = 1u;
    e->aux_code = 2u;
    e->eye_left.detect_status = e->eye_right.detect_status = e->face.detect_status = e->head.detect_status = e->body_alt.detect_status = e->body.detect_status = 8u;
    for (int i = 0; i < BIRD_PARTS; i++) {
        z8_af_subject_part_t *p = (z8_af_subject_part_t *)((uint8_t *)e + at[i]);

        if (!t.part[i].on)
            continue;
        p->detect_status = 1u;
        p->cx = bird_now(&t, t.part[i].x, t.vx, now, 384);
        p->cy = bird_now(&t, t.part[i].y, t.vy, now, 256);
        p->w = t.part[i].w;
        p->h = t.part[i].h;
        p->conf = t.part[i].score;
    }
    return 1;
}
