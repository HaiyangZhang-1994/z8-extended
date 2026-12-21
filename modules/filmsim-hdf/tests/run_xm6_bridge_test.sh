#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Build & run Host ASan + UBSan acceptance tests for EL1 ARM64 <-> CEVA-XM6 bridge
# against both ARM NEON (default) and Scalar reference kernel builds.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../../.." && pwd)"
FILMSIM_DIR="${REPO_ROOT}/modules/filmsim-hdf"
FIX37_DIR="${REPO_ROOT}/modules/live-photo/src"
CORE_INC="${REPO_ROOT}/core/include"
DISPLAY_INC="${REPO_ROOT}/core/display/include"
LAYER0_DIR="${REPO_ROOT}/core/layer0"
LUT_CORE_DIR="${REPO_ROOT}/modules/lut-3d/lut_core"
XM6_SRC="${FILMSIM_DIR}/xm6_src"

CC="${CC:-clang}"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "${TMP_DIR}"' EXIT

COMMON_CFLAGS=(
    -std=c11 -D_POSIX_C_SOURCE=200809L -O2 -g
    -Wall -Wextra -Werror
    -fsanitize=address,undefined -fno-omit-frame-pointer
    -DFILMSIM_HOST_TEST=1
    "-I${FILMSIM_DIR}/src/include"
    "-I${FILMSIM_DIR}/src/xm6"
    "-I${FILMSIM_DIR}/src/runtime"
    "-I${FILMSIM_DIR}/src/photo"
    "-I${FILMSIM_DIR}/src/pipeline"
    "-I${FILMSIM_DIR}/src/hdf"
    "-I${FILMSIM_DIR}/src/zf_grain"
    "-I${FIX37_DIR}"
    "-I${CORE_INC}"
    "-I${DISPLAY_INC}"
    "-I${LAYER0_DIR}"
    "-I${LUT_CORE_DIR}"
    "-I${XM6_SRC}"
)

SRCS=(
    "${SCRIPT_DIR}/test_xm6_bridge.c"
    "${FILMSIM_DIR}/src/xm6/z8_xm6_bridge.c"
    "${FILMSIM_DIR}/src/photo/z8_hdf_async.c"
    "${FILMSIM_DIR}/src/photo/z8_native_filmsim_photo.c"
    "${FILMSIM_DIR}/src/photo/z8_photo_source.c"
    "${FILMSIM_DIR}/src/pipeline/z8_filmsim_pipeline.c"
    "${FILMSIM_DIR}/src/pipeline/z8_filmsim_stage_hdf.c"
    "${FILMSIM_DIR}/src/pipeline/z8_filmsim_stage_grain.c"
    "${FILMSIM_DIR}/src/pipeline/z8_filmsim_assets.c"
    "${FILMSIM_DIR}/src/hdf/z8_hdf.c"
    "${FILMSIM_DIR}/src/hdf/z8_hdf_kernels.c"
    "${FILMSIM_DIR}/src/zf_grain/z8_zf_grain.c"
    "${FILMSIM_DIR}/src/zf_grain/z8_zf_grain_kernels.c"
    "${XM6_SRC}/zf_grain_xm6_ref.c"
    "${XM6_SRC}/ricoh_hdf_xm6_v2_host.c"
)

echo "=== [1/2] Building & running test_xm6_bridge (NEON + ASan/UBSan) ==="
"${CC}" "${COMMON_CFLAGS[@]}" "${SRCS[@]}" -lm -o "${TMP_DIR}/test_xm6_bridge_neon"
"${TMP_DIR}/test_xm6_bridge_neon"

echo "=== [2/2] Building & running test_xm6_bridge (SCALAR + ASan/UBSan) ==="
"${CC}" "${COMMON_CFLAGS[@]}" -DHDF_SCALAR=1 -DZF_GRAIN_SCALAR=1 "${SRCS[@]}" -lm -o "${TMP_DIR}/test_xm6_bridge_scalar"
"${TMP_DIR}/test_xm6_bridge_scalar"

echo "=== ALL XM6 BRIDGE HOST ACCEPTANCE TESTS PASSED (NEON + SCALAR) ==="
