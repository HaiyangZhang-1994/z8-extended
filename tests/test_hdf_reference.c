/* SPDX-License-Identifier: GPL-3.0-only */
/* Recompute still-image dcli expectations with the independent ARM kernels. */
#include "hdf_matrix_cases.h"
#include "hdf_expected.h"
#include "z8_hdf.h"
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>

int main(void) {
    unsigned checked = 0;
    for (unsigned i = 0; i < sizeof(k_hdf_cases) / sizeof(k_hdf_cases[0]); ++i) {
        const HdfMatrixCase *t = &k_hdf_cases[i];
        if (t->is_live || t->fused_flags) continue;
        uint32_t rows = t->is_nv12 ? (t->h + 1) / 2 : t->h;
        size_t ys = t->y_stride * t->h, cs = t->c_stride * rows;
        uint8_t *y = malloc(ys), *c = malloc(cs), *ws = malloc(Z8_HDF_WORKSPACE_BYTES);
        assert(y && c && ws);
        hdf_fill_pattern(y, c, t->w, t->h, t->y_stride, t->c_stride, t->is_nv12, t->pattern);
        z8_hdf_job job = {
            .abi = Z8_HDF_ABI, .shot_id = 1, .count = 1, .level = t->level,
            .monochrome = t->mono, .exposure_known = t->exposure_known,
            .scene_ev256 = t->scene_ev256,
        };
        memcpy(job.white, t->white, 3);
        job.planes[0] = (z8_hdf_plane){y, c, ys, cs, t->w, t->h, t->y_stride, t->c_stride, t->is_nv12, 1};
        z8_hdf_optics opts = {t->neutrality_q8, t->knee_q16};
        int rc = z8_hdf_apply_ex(&job, t->neutrality_q8 == 0xffff ? NULL : &opts,
                                 ws, Z8_HDF_WORKSPACE_BYTES);
        assert(rc == Z8_HDF_OK);
        assert(hdf_fnv1a_rows(y, t->w, t->h, t->y_stride) == k_hdf_arm_hashes[i].y_hash);
        assert(hdf_fnv1a_rows(c, t->w, rows, t->c_stride) == k_hdf_arm_hashes[i].c_hash);
        free(y);
        free(c);
        free(ws);
        ++checked;
    }
    assert(checked == 20);
    puts("[PASS] 20 still HDF XM6 references match the ARM kernels");
}
