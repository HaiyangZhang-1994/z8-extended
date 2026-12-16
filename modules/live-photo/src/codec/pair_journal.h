/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LIVE_PAIR_JOURNAL_H
#define LIVE_PAIR_JOURNAL_H

#include <stddef.h>
#include <stdint.h>
#include "live_transaction.h"

/* On-card crash-safe persistent journal for deferred DCIM/100LIVE_ Apple paired JPGs.
 * Stored at <drive>:\LIVEDATA\PAIRQ.BIN (with power-loss backup PAIRQ.BAK).
 * Deleted cleanly from the card when count == 0. */
#define LIVE_PAIR_JOURNAL_MAGIC   0x31305150u /* "PQ01" */
#define LIVE_PAIR_JOURNAL_VERSION 1u
#define LIVE_PAIR_JOURNAL_MAX     64u

struct live_pair_journal_entry {
    uint8_t  state;           /* 0 = empty, 1 = pending */
    uint8_t  flags;           /* bit 0: src_known */
    uint8_t  drive_hint;      /* 'A' or 'B' (volume of dst_jpg) */
    uint8_t  retries;         /* hard-error retry counter */
    uint32_t seq;             /* monotonic FIFO sequence */
    uint64_t src_size;        /* 0 if NEF-first and JPG not yet observed */
    char     folder_stem[32]; /* extract_stem format, e.g. ":\\DCIM\\108NCZ_8\\DSC_9501" */
    char     src_jpg[32];     /* e.g. "A:\\DCIM\\108NCZ_8\\DSC_9501.JPG" or "" */
    char     dst_jpg[32];     /* e.g. "A:\\DCIM\\100LIVE_\\DSC_9501.JPG" */
    char     uuid[36];        /* 36-char Apple Content Identifier UUID */
    uint8_t  reserved[12];
};

struct live_pair_journal_disk {
    uint32_t magic;
    uint32_t version;
    uint32_t count;
    uint32_t seq_next;
    uint32_t crc32;
    uint32_t reserved[3];
    struct live_pair_journal_entry entries[LIVE_PAIR_JOURNAL_MAX];
};

_Static_assert(sizeof(struct live_pair_journal_entry) == 160u, "pair journal entry must be 160 B");
_Static_assert(sizeof(struct live_pair_journal_disk) == 32u + LIVE_PAIR_JOURNAL_MAX * 160u,
               "pair journal disk must be 10272 B");

struct live_pair_journal {
    struct live_pair_journal_disk disk;
    uint8_t loaded;
    uint8_t drive;
    uint8_t pad[2];
};

void live_pair_journal_init(struct live_pair_journal *j);
uint32_t live_pair_journal_crc32(const struct live_pair_journal_disk *d);
int live_pair_journal_validate(const struct live_pair_journal_disk *d);
int live_pair_journal_load(struct live_pair_journal *j, const live_file_ops *ops, char drive);
int live_pair_journal_save(struct live_pair_journal *j, const live_file_ops *ops, char drive);
int live_pair_journal_add(struct live_pair_journal *j, const live_file_ops *ops,
                          const char *folder_stem, const char *src_jpg, uint64_t src_size,
                          const char *dst_jpg, const char uuid[36]);
int live_pair_journal_set_src(struct live_pair_journal *j, const live_file_ops *ops,
                              const char *dst_jpg, const char *src_jpg, uint64_t src_size);
int live_pair_journal_remove(struct live_pair_journal *j, const live_file_ops *ops,
                             const char *dst_jpg);
int live_pair_journal_has_pending(const struct live_pair_journal *j);
int live_pair_journal_process_one(struct live_pair_journal *j, const live_file_ops *ops,
                                  uint8_t *io_buf, size_t io_bytes,
                                  int (*skip_dst)(void *ctx, const char *dst_jpg), void *skip_ctx,
                                  uint32_t *out_copied, uint32_t *out_pruned,
                                  uint32_t *out_cleaned, uint32_t *out_paused,
                                  uint32_t *out_errors);

#endif /* LIVE_PAIR_JOURNAL_H */
