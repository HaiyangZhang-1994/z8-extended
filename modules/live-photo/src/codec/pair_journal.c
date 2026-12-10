#include "pair_journal.h"
#include <string.h>

static void pj_str_copy(char *dst, const char *src, size_t cap) {
    if (!dst || !cap) return;
    size_t i = 0u;
    if (src) {
        while (i + 1u < cap && src[i]) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static int pj_str_eq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void pj_make_path(char out[32], char drive, int bak) {
    static const char k_bin[] = ":\\LIVEDATA\\PAIRQ.BIN";
    static const char k_bak[] = ":\\LIVEDATA\\PAIRQ.BAK";
    const char *s = bak ? k_bak : k_bin;
    out[0] = (drive == 'B') ? 'B' : 'A';
    pj_str_copy(out + 1, s, 31u);
}

static void pj_make_dir(char out[16], char drive) {
    static const char k_dir[] = ":\\LIVEDATA";
    out[0] = (drive == 'B') ? 'B' : 'A';
    pj_str_copy(out + 1, k_dir, 15u);
}

static int pj_make_mov_from_jpg(char out[32], const char *dst_jpg) {
    if (!dst_jpg) return -1;
    size_t n = 0u;
    while (n < 31u && dst_jpg[n]) { out[n] = dst_jpg[n]; n++; }
    out[n] = '\0';
    if (n < 4u || dst_jpg[n] != '\0' || out[n - 4u] != '.') return -1;
    out[n - 3u] = 'M'; out[n - 2u] = 'O'; out[n - 1u] = 'V';
    return 0;
}

static int pj_build_src_from_stem(char out[32], char drive, const char *folder_stem) {
    if (!folder_stem || !folder_stem[0]) return -1;
    size_t n = 0u;
    out[n++] = (drive == 'B') ? 'B' : 'A';
    size_t k = 0u;
    while (folder_stem[k] && n < 27u) out[n++] = folder_stem[k++];
    if (folder_stem[k]) return -1;
    out[n++] = '.'; out[n++] = 'J'; out[n++] = 'P'; out[n++] = 'G';
    out[n] = '\0';
    return 0;
}

static uint32_t pj_crc32_update(uint32_t crc, const uint8_t *p, size_t n) {
    for (size_t i = 0u; i < n; i++) {
        crc ^= (uint32_t)p[i];
        for (unsigned b = 0u; b < 8u; b++) {
            uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xedb88320u & mask);
        }
    }
    return crc;
}

uint32_t live_pair_journal_crc32(const struct live_pair_journal_disk *d) {
    const uint8_t *raw = (const uint8_t *)d;
    uint32_t crc = 0xffffffffu;
    /* Hash everything except the 4-byte crc32 field at offset 16. */
    crc = pj_crc32_update(crc, raw, 16u);
    crc = pj_crc32_update(crc, raw + 20u, sizeof(*d) - 20u);
    return ~crc;
}

static uint32_t pj_recount(struct live_pair_journal_disk *d) {
    uint32_t n = 0u;
    for (unsigned i = 0u; i < LIVE_PAIR_JOURNAL_MAX; i++) {
        if (d->entries[i].state == 1u) n++;
        else if (d->entries[i].state != 0u) d->entries[i].state = 0u;
    }
    d->count = n;
    return n;
}

int live_pair_journal_validate(const struct live_pair_journal_disk *d) {
    if (!d) return -1;
    if (d->magic != LIVE_PAIR_JOURNAL_MAGIC || d->version != LIVE_PAIR_JOURNAL_VERSION) return -1;
    if (d->count > LIVE_PAIR_JOURNAL_MAX) return -1;
    if (live_pair_journal_crc32(d) != d->crc32) return -1;
    uint32_t n = 0u;
    for (unsigned i = 0u; i < LIVE_PAIR_JOURNAL_MAX; i++) {
        if (d->entries[i].state == 1u) n++;
        else if (d->entries[i].state != 0u) return -1;
    }
    return (n == d->count) ? 0 : -1;
}

void live_pair_journal_init(struct live_pair_journal *j) {
    if (!j) return;
    memset(j, 0, sizeof(*j));
    j->disk.magic = LIVE_PAIR_JOURNAL_MAGIC;
    j->disk.version = LIVE_PAIR_JOURNAL_VERSION;
    j->drive = 'A';
}

static int pj_read_file(const live_file_ops *ops, const char *path, struct live_pair_journal_disk *out) {
    int fd = -1;
    if (ops->open_read(ops->opaque, path, &fd)) return -1;
    uint8_t *dst = (uint8_t *)out;
    size_t off = 0u, rem = sizeof(*out);
    int rc = 0;
    while (rem) {
        size_t got = 0u;
        if (ops->read(ops->opaque, fd, dst + off, rem, &got) || !got) { rc = -1; break; }
        off += got; rem -= got;
    }
    if (ops->close(ops->opaque, fd)) rc = -1;
    if (rc) return -1;
    return live_pair_journal_validate(out);
}

static int pj_write_file(const live_file_ops *ops, const char *path, const struct live_pair_journal_disk *d) {
    (void)ops->remove_owned(ops->opaque, path);
    int fd = -1;
    if (ops->create_exclusive(ops->opaque, path, &fd)) return -1;
    const uint8_t *src = (const uint8_t *)d;
    size_t off = 0u, rem = sizeof(*d);
    int rc = 0;
    while (rem) {
        size_t put = 0u;
        if (ops->write(ops->opaque, fd, src + off, rem, &put) || !put) { rc = -1; break; }
        off += put; rem -= put;
    }
    if (ops->close(ops->opaque, fd)) rc = -1;
    if (rc) (void)ops->remove_owned(ops->opaque, path);
    return rc;
}

int live_pair_journal_load(struct live_pair_journal *j, const live_file_ops *ops, char drive) {
    if (!j || !ops || !ops->open_read || !ops->read || !ops->close) return -1;
    char p_bin[32], p_bak[32];
    char drv = (drive == 'B') ? 'B' : 'A';
    pj_make_path(p_bin, drv, 0);
    pj_make_path(p_bak, drv, 1);

    struct live_pair_journal_disk tmp_bin;
    int ok_bin = !pj_read_file(ops, p_bin, &tmp_bin);
    struct live_pair_journal_disk tmp_bak;
    int ok_bak = !pj_read_file(ops, p_bak, &tmp_bak);

    if (ok_bin && ok_bak) {
        if ((int32_t)(tmp_bak.seq_next - tmp_bin.seq_next) > 0) j->disk = tmp_bak;
        else j->disk = tmp_bin;
    } else if (ok_bin) {
        j->disk = tmp_bin;
    } else if (ok_bak) {
        j->disk = tmp_bak;
    } else {
        live_pair_journal_init(j);
        j->drive = (uint8_t)drv;
        j->loaded = 1u;
        return 0;
    }
    j->drive = (uint8_t)drv;
    j->loaded = 1u;
    pj_recount(&j->disk);
    return 0;
}

int live_pair_journal_save(struct live_pair_journal *j, const live_file_ops *ops, char drive) {
    if (!j || !ops || !ops->create_exclusive || !ops->write || !ops->close || !ops->remove_owned) return -1;
    char drv = (drive == 'B') ? 'B' : 'A';
    j->drive = (uint8_t)drv;
    char p_bin[32], p_bak[32], dir[16];
    pj_make_path(p_bin, drv, 0);
    pj_make_path(p_bak, drv, 1);
    pj_make_dir(dir, drv);

    j->disk.magic = LIVE_PAIR_JOURNAL_MAGIC;
    j->disk.version = LIVE_PAIR_JOURNAL_VERSION;
    uint32_t cnt = pj_recount(&j->disk);
    if (cnt == 0u) {
        (void)ops->remove_owned(ops->opaque, p_bin);
        (void)ops->remove_owned(ops->opaque, p_bak);
        return 0;
    }
    if (ops->ensure_dir && ops->ensure_dir(ops->opaque, dir)) return -1;
    j->disk.crc32 = live_pair_journal_crc32(&j->disk);
    int r1 = pj_write_file(ops, p_bin, &j->disk);
    if (r1) return -1;
    /* Write backup mirror AFTER primary succeeds so at least one CRC-valid copy always exists. */
    (void)pj_write_file(ops, p_bak, &j->disk);
    return 0;
}

int live_pair_journal_add(struct live_pair_journal *j, const live_file_ops *ops,
                          const char *folder_stem, const char *src_jpg, uint64_t src_size,
                          const char *dst_jpg, const char uuid[36]) {
    if (!j || !dst_jpg || !dst_jpg[0] || !uuid) return -1;
    char drv = (dst_jpg[0] == 'B') ? 'B' : 'A';

    /* Reuse existing slot if same dst_jpg already present, else free slot, else oldest slot. */
    struct live_pair_journal_entry *slot = 0, *free_slot = 0, *oldest = 0;
    for (unsigned i = 0u; i < LIVE_PAIR_JOURNAL_MAX; i++) {
        struct live_pair_journal_entry *e = &j->disk.entries[i];
        if (e->state == 1u) {
            if (pj_str_eq(e->dst_jpg, dst_jpg)) { slot = e; break; }
            if (!oldest || (int32_t)(e->seq - oldest->seq) < 0) oldest = e;
        } else if (!free_slot) {
            free_slot = e;
        }
    }
    if (!slot) slot = free_slot ? free_slot : oldest;
    if (!slot) return -1;

    memset(slot, 0, sizeof(*slot));
    slot->state = 1u;
    slot->flags = (src_jpg && src_jpg[0] && src_size) ? 1u : 0u;
    slot->drive_hint = (uint8_t)drv;
    slot->retries = 0u;
    slot->seq = ++j->disk.seq_next;
    slot->src_size = src_size;
    pj_str_copy(slot->folder_stem, folder_stem, sizeof(slot->folder_stem));
    pj_str_copy(slot->src_jpg, src_jpg, sizeof(slot->src_jpg));
    pj_str_copy(slot->dst_jpg, dst_jpg, sizeof(slot->dst_jpg));
    memcpy(slot->uuid, uuid, 36u);
    pj_recount(&j->disk);
    return ops ? live_pair_journal_save(j, ops, drv) : 0;
}

int live_pair_journal_set_src(struct live_pair_journal *j, const live_file_ops *ops,
                              const char *dst_jpg, const char *src_jpg, uint64_t src_size) {
    if (!j || !dst_jpg || !src_jpg || !src_jpg[0]) return -1;
    for (unsigned i = 0u; i < LIVE_PAIR_JOURNAL_MAX; i++) {
        struct live_pair_journal_entry *e = &j->disk.entries[i];
        if (e->state == 1u && pj_str_eq(e->dst_jpg, dst_jpg)) {
            pj_str_copy(e->src_jpg, src_jpg, sizeof(e->src_jpg));
            e->src_size = src_size;
            e->flags = src_size ? 1u : 0u;
            return ops ? live_pair_journal_save(j, ops, (char)e->drive_hint) : 0;
        }
    }
    return 0;
}

int live_pair_journal_remove(struct live_pair_journal *j, const live_file_ops *ops,
                             const char *dst_jpg) {
    if (!j || !dst_jpg) return -1;
    int removed = 0;
    char drv = (dst_jpg[0] == 'B') ? 'B' : 'A';
    for (unsigned i = 0u; i < LIVE_PAIR_JOURNAL_MAX; i++) {
        struct live_pair_journal_entry *e = &j->disk.entries[i];
        if (e->state == 1u && pj_str_eq(e->dst_jpg, dst_jpg)) {
            drv = (char)e->drive_hint;
            memset(e, 0, sizeof(*e));
            removed = 1;
        }
    }
    if (!removed) return 0;
    pj_recount(&j->disk);
    return ops ? live_pair_journal_save(j, ops, drv) : 0;
}

int live_pair_journal_has_pending(const struct live_pair_journal *j) {
    if (!j) return 0;
    return j->disk.count != 0u;
}

static int pj_file_exists_and_size(const live_file_ops *ops, const char *path, uint64_t *size_out) {
    if (!path || !path[0]) return -1;
    int fd = -1;
    if (ops->open_read(ops->opaque, path, &fd)) return -1;
    uint64_t sz = 0u;
    int rc = 0;
    if (size_out) {
        if (!ops->file_size || ops->file_size(ops->opaque, fd, &sz)) rc = -1;
        else *size_out = sz;
    }
    if (ops->close(ops->opaque, fd)) rc = -1;
    return rc;
}

int live_pair_journal_process_one(struct live_pair_journal *j, const live_file_ops *ops,
                                  uint8_t *io_buf, size_t io_bytes,
                                  int (*skip_dst)(void *ctx, const char *dst_jpg), void *skip_ctx,
                                  uint32_t *out_copied, uint32_t *out_pruned,
                                  uint32_t *out_cleaned, uint32_t *out_paused,
                                  uint32_t *out_errors) {
    if (!j || !ops || !io_buf || io_bytes < 65536u) return -1;
    if (ops->cancelled && ops->cancelled(ops->opaque)) return -2;

    /* Pick oldest pending entry not skipped by live session queue. */
    struct live_pair_journal_entry *best = 0;
    for (unsigned i = 0u; i < LIVE_PAIR_JOURNAL_MAX; i++) {
        struct live_pair_journal_entry *e = &j->disk.entries[i];
        if (e->state != 1u) continue;
        if (skip_dst && skip_dst(skip_ctx, e->dst_jpg)) continue;
        if (!best || (int32_t)(e->seq - best->seq) < 0) best = e;
    }
    if (!best) return 0;

    char drv = (best->drive_hint == 'B') ? 'B' : 'A';
    char mov_path[32];
    if (pj_make_mov_from_jpg(mov_path, best->dst_jpg) ||
        pj_file_exists_and_size(ops, mov_path, 0)) {
        /* Corresponding .MOV was deleted (or invalid path): prune journal entry cleanly. */
        memset(best, 0, sizeof(*best));
        pj_recount(&j->disk);
        (void)live_pair_journal_save(j, ops, drv);
        if (out_pruned) (*out_pruned)++;
        return 1;
    }

    /* Locate source native JPG (explicit src_jpg first, then drive_hint & other_drive by folder_stem). */
    char cands[3][32];
    unsigned nc = 0u;
    if (best->src_jpg[0]) {
        pj_str_copy(cands[nc++], best->src_jpg, 32u);
    }
    if (best->folder_stem[0]) {
        char p1[32], p2[32];
        if (!pj_build_src_from_stem(p1, drv, best->folder_stem) &&
            (!nc || !pj_str_eq(p1, cands[0]))) {
            pj_str_copy(cands[nc++], p1, 32u);
        }
        char other = (drv == 'A') ? 'B' : 'A';
        if (!pj_build_src_from_stem(p2, other, best->folder_stem) &&
            (!nc || !pj_str_eq(p2, cands[0])) &&
            (nc < 2u || !pj_str_eq(p2, cands[1]))) {
            pj_str_copy(cands[nc++], p2, 32u);
        }
    }

    const char *found_src = 0;
    uint64_t found_sz = 0u;
    for (unsigned k = 0u; k < nc; k++) {
        uint64_t sz = 0u;
        if (!pj_file_exists_and_size(ops, cands[k], &sz) && sz >= 4u) {
            found_src = cands[k];
            found_sz = sz;
            break;
        }
    }

    if (!found_src || (best->src_size != 0u && found_sz != best->src_size)) {
        /* Original photo deleted, NEF-only without JPG, or filename wrapped to different size -> prune. */
        memset(best, 0, sizeof(*best));
        pj_recount(&j->disk);
        (void)live_pair_journal_save(j, ops, drv);
        if (out_pruned) (*out_pruned)++;
        return 1;
    }

    if (ops->cancelled && ops->cancelled(ops->opaque)) return -2;

    /* Power-loss residue protection: entry is STILL pending in journal, so any pre-existing
     * dst_jpg on card is guaranteed to be an incomplete orphan from a prior sudden power cut. */
    if (ops->remove_owned(ops->opaque, best->dst_jpg) == 0) {
        if (out_cleaned) (*out_cleaned)++;
    }

    int rc = live_pair_copy_jpg_buf(ops, found_src, found_sz, best->dst_jpg, best->uuid, io_buf, io_bytes);
    if (rc == 0) {
        memset(best, 0, sizeof(*best));
        pj_recount(&j->disk);
        (void)live_pair_journal_save(j, ops, drv);
        if (out_copied) (*out_copied)++;
        return 1;
    }
    if (rc == -2) {
        /* Cancelled mid-copy (copy_file_raw already deleted partial dst_jpg); keep journal pending! */
        if (out_paused) (*out_paused)++;
        return -2;
    }

    /* Hard error (e.g. invalid MakerNote / unrecoverable I/O): bounded retries then prune. */
    best->retries++;
    if (best->retries >= 2u) {
        memset(best, 0, sizeof(*best));
        pj_recount(&j->disk);
        (void)live_pair_journal_save(j, ops, drv);
        if (out_errors) (*out_errors)++;
    } else {
        (void)live_pair_journal_save(j, ops, drv);
    }
    return -1;
}
