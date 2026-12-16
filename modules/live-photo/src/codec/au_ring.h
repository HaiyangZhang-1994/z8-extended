/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LIVE_AU_RING_H
#define LIVE_AU_RING_H
#include <stddef.h>
#include <stdint.h>
#define AU_RING_SLOTS 256u
#define LIVE_CONT_AU_SLOTS 512u
struct au_entry { uint64_t pts; uint32_t offset, size; unsigned idr; };
struct au_ring { uint8_t *data; uint32_t capacity, used, head, count, write; struct au_entry entries[AU_RING_SLOTS]; };
/* V71.7-r13 Model 2A: non-wrapping contiguous AU ring with lock-free mux_pin_seq
 * protection. Entries are indexed by (seq & (LIVE_CONT_AU_SLOTS - 1u)) so mux_worker
 * reads [au_start_seq, au_end_seq) zero-copy while worker keeps encoding continuously. */
struct live_cont_ring {
 uint8_t *data;
 uint32_t capacity, count, write_pos, used_bytes;
 uint64_t base_seq, next_seq, evict_seq, mux_pin_seq;
 struct au_entry entries[LIVE_CONT_AU_SLOTS];
};
void au_ring_init(struct au_ring *, uint8_t *, uint32_t);
int au_ring_push(struct au_ring *, const uint8_t *, uint32_t, uint64_t, unsigned);
int au_ring_find_start(const struct au_ring *, uint64_t, unsigned *);
int au_ring_copy(const struct au_ring *, unsigned, uint8_t *, uint32_t);
void live_fast_copy(uint8_t *d, const uint8_t *s, size_t n);
void cont_ring_init(struct live_cont_ring *, uint8_t *, uint32_t);
/* Returns 0 on success, -1 on invalid/non-monotonic input, -2 if eviction hit mux_pin_seq. */
int cont_ring_push(struct live_cont_ring *, const uint8_t *, uint32_t, uint64_t, unsigned);
int cont_ring_find_idr(const struct live_cont_ring *, uint64_t max_pts, int earliest, uint64_t *seq_out);
static inline int cont_ring_find_start(const struct live_cont_ring *r, uint64_t target, uint64_t *seq_out) {
 return cont_ring_find_idr(r, target, 0, seq_out);
}
static inline int cont_ring_find_earliest_idr(const struct live_cont_ring *r, uint64_t max_pts, uint64_t *seq_out) {
 return cont_ring_find_idr(r, max_pts, 1, seq_out);
}
void cont_ring_headroom(const struct live_cont_ring *, uint64_t oldest_pin_seq, uint32_t *bytes_out, uint32_t *slots_out);
static inline const struct au_entry *cont_ring_entry(const struct live_cont_ring *r, uint64_t seq) {
 return &r->entries[seq & (LIVE_CONT_AU_SLOTS - 1u)];
}
#endif
