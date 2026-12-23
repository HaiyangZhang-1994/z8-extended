/* SPDX-License-Identifier: GPL-3.0-only */
/* Built with --disable bird-af: birds are left to the stock firmware. */
#include "z8_bird_af.h"

int z8_bird_af_on(void) { return 0; }
void z8_bird_af_set(int on) { (void)on; }
uint32_t z8_bird_af_turn(void) { return 0u; }
int z8_bird_af_packet(struct z8_af_subject_packet *pkt) { (void)pkt; return 0; }
