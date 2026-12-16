#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Standalone freestanding AArch64 builder for the 16 FilmSim/HDF EL1 units
# (Nikon Zf Film Grain + 3-Style Optical HDF + HDA1 Async + CEVA-XM6 Core 0 Bridge).
# Compiles 14 non-kernel units strictly scalar (-mgeneral-regs-only) and ONLY
# the 2 CPU2 worker kernel units with AArch64 NEON (0 FP, 0 .data/.bss).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
SRC="${FILMSIM_SRC:-$SCRIPT_DIR/src}"
SRC_FIX37="${SRC_FIX37_DIR:-$REPO_ROOT/modules/live-photo/src}"
LAYER0_DIR="${LAYER0_DIR:-$REPO_ROOT/core/layer0}"
LUT_CORE_DIR="${LUT_CORE_DIR:-$REPO_ROOT/modules/lut-3d/lut_core}"
LUT_MENU_DIR="${LUT_MENU_DIR:-$REPO_ROOT/modules/lut-3d/lut_menu}"
CORE_INC="${CORE_INC_DIR:-$REPO_ROOT/core/include}"
DISPLAY_INC="${DISPLAY_INC_DIR:-$REPO_ROOT/core/display/include}"
OUT="${OUT_DIR:-$SCRIPT_DIR/build/objects}"
CC="${CC:-clang-21}"

mkdir -p "$OUT"

COMMON_FLAGS=(
  --target=aarch64-none-elf
  -Os
  -std=c11
  -ffreestanding
  -fno-builtin
  -fno-stack-protector
  -fno-unwind-tables
  -fno-asynchronous-unwind-tables
  -ffunction-sections
  -fdata-sections
  -mstrict-align
  -mno-outline-atomics
  -Wall
  -Wextra
  -Werror
  -I"$SRC_FIX37"
  -I"$SRC_FIX37/codec/freestanding"
  -I"$CORE_INC"
  -I"$DISPLAY_INC"
  -I"$LAYER0_DIR"
  -I"$LUT_CORE_DIR"
  -I"$LUT_MENU_DIR"
  -I"$SRC/include"
  -I"$SRC/hdf"
  -I"$SRC/zf_grain"
  -I"$SRC/pipeline"
  -I"$SRC/photo"
  -I"$SRC/runtime"
  -I"$SRC/xm6"
)

SCALAR_FLAGS=(
  "${COMMON_FLAGS[@]}"
  -mcpu=cortex-a53
  -Oz
  -moutline
  -mgeneral-regs-only
  -DHDF_SCALAR
  -DZF_GRAIN_SCALAR
)

SCALAR_UNITS=(
  "01:hdf/z8_hdf.c"
  "06:zf_grain/z8_zf_grain.c"
  "08:pipeline/z8_filmsim_pipeline.c"
  "09:pipeline/z8_filmsim_stage_hdf.c"
  "10:photo/z8_hdf_async.c"
  "11:pipeline/z8_filmsim_stage_grain.c"
  "12:pipeline/z8_filmsim_assets.c"
  "13:photo/z8_photo_source.c"
  "14:runtime/filmsim_runtime.c"
  "15:photo/z8_native_filmsim_photo.c"
  "16:photo/z8_native_photo_platform.c"
  "17:photo/photo_hooks.c"
  "18:photo/photo_hooks.S"
  "20:xm6/z8_xm6_bridge.c"
)

NEON_UNITS=(
  "02:hdf/z8_hdf_kernels.c"
  "07:zf_grain/z8_zf_grain_kernels.c"
)

pids=()
for entry in "${SCALAR_UNITS[@]}"; do
  idx="${entry%%:*}"
  rel="${entry#*:}"
  base="$(basename "$rel")"
  extra=()
  if [[ "$idx" == "14" || "$idx" == "20" ]]; then
    extra=(-mllvm -inline-threshold=0)
  fi
  "$CC" "${SCALAR_FLAGS[@]}" ${extra[@]+"${extra[@]}"} -c "$SRC/$rel" -o "$OUT/filmsim_${idx}-${base}.o" &
  pids+=($!)
done

for entry in "${NEON_UNITS[@]}"; do
  idx="${entry%%:*}"
  rel="${entry#*:}"
  base="$(basename "$rel")"
  "$CC" "${COMMON_FLAGS[@]}" -mcpu=cortex-a53 -moutline -c "$SRC/$rel" -o "$OUT/filmsim_${idx}-${base}.o" &
  pids+=($!)
done

fail=0
for pid in "${pids[@]}"; do
  wait "$pid" || fail=1
done
if [[ "$fail" -ne 0 ]]; then
  exit 1
fi

echo "Built 16 FilmSim/HDF EL1 objects in $OUT (14 scalar + 2 selective-NEON)"
