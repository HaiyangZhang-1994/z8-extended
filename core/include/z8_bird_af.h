/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Birds: what the rest of the firmware calls of the optional module bird-af.
 * Its stub, and every test on the host, answers 0: birds are left to the
 * stock firmware.
 */
#ifndef Z8_BIRD_AF_H
#define Z8_BIRD_AF_H

#include <stdint.h>

struct z8_af_subject_packet;

#if __STDC_HOSTED__
static inline int z8_bird_af_on(void) { return 0; }
static inline void z8_bird_af_set(int on) { (void)on; }
static inline uint32_t z8_bird_af_turn(void) { return 0u; }
static inline int z8_bird_af_packet(struct z8_af_subject_packet *pkt) { (void)pkt; return 0; }
#else
int z8_bird_af_on(void);                                /* photo mode, subject birds, not switched off in the menu */
void z8_bird_af_set(int on);                            /* the menu */
uint32_t z8_bird_af_turn(void);                         /* one turn on the worker of CPU 1: ms until the next, 0 if birds are not its business */
int z8_bird_af_packet(struct z8_af_subject_packet *pkt);          /* 1: the subject of the AF packet is ours */
#endif

#endif
