#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Compile and execute pure-C Host ASan+UBSan unit tests across core/ and modules/.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CC="${CC:-clang}"
TMPDIR_TESTS="$(mktemp -d)"
trap 'rm -rf "$TMPDIR_TESTS"' EXIT

ASAN_FLAGS=(
  -std=c11 -D_POSIX_C_SOURCE=200809L -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
  -Wall -Wextra -Wno-unused-function -Wno-unused-parameter
)
DARWIN_SEC_FLAG=()
GC_LD_FLAGS=(-ffunction-sections -fdata-sections -Wl,--gc-sections)
if [[ "$(uname -s)" == "Darwin" ]]; then
  DARWIN_SEC_FLAG=("-Dsection(x)=unused")
  GC_LD_FLAGS=(-Wl,-dead_strip)
fi

echo "Host ASan+UBSan: card directory and model group selection"
"$CC" "${ASAN_FLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} \
  "$ROOT/tests/test_cardslot_paths.c" -o "$TMPDIR_TESTS/test_cardslot_paths"
"$TMPDIR_TESTS/test_cardslot_paths"

echo "Host ASan+UBSan: landscape S&Q badge clearance"
"$CC" "${ASAN_FLAGS[@]}" -I"$ROOT/modules/live-photo/src/ui" \
  "$ROOT/tests/test_sq_layout.c" -o "$TMPDIR_TESTS/test_sq_layout"
"$TMPDIR_TESTS/test_sq_layout"

echo "Host ASan+UBSan: dormant FilmSim config snapshot preservation (ext_cfg.c)"
"$CC" "${ASAN_FLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} -DV71R7_HOST_TEST=1 \
  -I"$ROOT/core/include" \
  -I"$ROOT/core/display/include" \
  -I"$ROOT/core/layer0" \
  -I"$ROOT/core/runtime/ext_menu" \
  -I"$ROOT/modules/c64-slots/src" \
  -I"$ROOT/modules/sq-video/src" \
  -I"$ROOT/modules/filmsim-hdf/src/include" \
  -I"$ROOT/modules/live-photo/src/ui" \
  -I"$ROOT/modules/face-priority/include" \
  -I"$ROOT/modules/face-priority/ui" \
  "$ROOT/tests/test_filmsim_dormant_cfg_host.c" \
  "$ROOT/core/runtime/ext_menu/ext_cfg.c" \
  -o "$TMPDIR_TESTS/test_filmsim_dormant_cfg_host"
"$TMPDIR_TESTS/test_filmsim_dormant_cfg_host"

echo "Host ASan+UBSan: S&Q playback reorder group fix (Hook 22 + Hook 19)"
"$CC" "${ASAN_FLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} -DV71R7_HOST_TEST=1 \
  -I"$ROOT/core/include" \
  -I"$ROOT/core/display/include" \
  -I"$ROOT/core/layer0" \
  -I"$ROOT/core/runtime/ext_menu" \
  -I"$ROOT/modules/c64-slots/src" \
  -I"$ROOT/modules/sq-video/src" \
  -I"$ROOT/modules/filmsim-hdf/src/include" \
  -I"$ROOT/modules/live-photo/src/ui" \
  -I"$ROOT/modules/face-priority/include" \
  -I"$ROOT/modules/face-priority/ui" \
  "$ROOT/tests/test_sq_pb_group_host.c" \
  "$ROOT/modules/sq-video/src/sq_engine.c" \
  "$ROOT/core/runtime/ext_menu/ext_cfg.c" \
  -o "$TMPDIR_TESTS/test_sq_pb_group_host"
"$TMPDIR_TESTS/test_sq_pb_group_host"

echo "Host ASan+UBSan: Video i-Menu rear touchscreen S&Q switch (Hook 23: 0x4048B2BC)"
"$CC" "${ASAN_FLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} -DV71R7_HOST_TEST=1 \
  -I"$ROOT/core/include" \
  -I"$ROOT/core/display/include" \
  -I"$ROOT/core/layer0" \
  -I"$ROOT/core/runtime/ext_menu" \
  -I"$ROOT/modules/c64-slots/src" \
  -I"$ROOT/modules/sq-video/src" \
  -I"$ROOT/modules/filmsim-hdf/src/include" \
  -I"$ROOT/modules/live-photo/src/ui" \
  -I"$ROOT/modules/face-priority/include" \
  -I"$ROOT/modules/face-priority/ui" \
  "$ROOT/tests/test_sq_imenu_touch_host.c" \
  "$ROOT/modules/sq-video/src/sq_engine.c" \
  "$ROOT/core/runtime/ext_menu/ext_cfg.c" \
  -o "$TMPDIR_TESTS/test_sq_imenu_touch_host"
"$TMPDIR_TESTS/test_sq_imenu_touch_host"

echo "Host ASan+UBSan: Nikon MakerNote Tag 0x006B Film Grain metadata (photo_hooks.c)"
"$CC" "${ASAN_FLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} -DFILMSIM_HOST_TEST=1 \
  -I"$ROOT/core/include" \
  -I"$ROOT/core/layer0" \
  -I"$ROOT/modules/filmsim-hdf/src/include" \
  -I"$ROOT/modules/filmsim-hdf/src/photo" \
  -I"$ROOT/modules/filmsim-hdf/src/runtime" \
  -I"$ROOT/modules/filmsim-hdf/src/pipeline" \
  -I"$ROOT/modules/filmsim-hdf/src/hdf" \
  -I"$ROOT/modules/filmsim-hdf/src/zf_grain" \
  -I"$ROOT/modules/filmsim-hdf/src/xm6" \
  -I"$ROOT/modules/lut-3d/lut_core" \
  -I"$ROOT/modules/live-photo/src" \
  "$ROOT/tests/test_mn_film_grain_host.c" \
  "$ROOT/modules/filmsim-hdf/src/photo/photo_hooks.c" \
  -o "$TMPDIR_TESTS/test_mn_film_grain_host"
"$TMPDIR_TESTS/test_mn_film_grain_host"

HDF_ROOT="$ROOT/modules/filmsim-hdf"
for mode in 0 1; do
  extra=()
  if [ "$mode" = 1 ]; then extra=(-DHDF_SCALAR); fi
  "$CC" "${ASAN_FLAGS[@]}" ${extra[@]+"${extra[@]}"} \
    -I"$HDF_ROOT/src/hdf" -I"$HDF_ROOT/xm6_src/tests" \
    "$ROOT/tests/test_hdf_reference.c" "$HDF_ROOT/src/hdf/z8_hdf.c" \
    "$HDF_ROOT/src/hdf/z8_hdf_kernels.c" -o "$TMPDIR_TESTS/test_hdf_reference"
  "$TMPDIR_TESTS/test_hdf_reference"
done

echo "[1/9] Host ASan+UBSan: modules/lut-3d/stub + core/layer0 symbol contract (--disable lut-3d)"
"$CC" "${ASAN_FLAGS[@]}" -DV71R7_HOST_TEST=1 \
  -I"$ROOT/core/include" \
  -I"$ROOT/core/layer0" \
  -I"$ROOT/modules/lut-3d/lut_core" \
  "$ROOT/tests/test_lut_stub_host.c" \
  "$ROOT/modules/lut-3d/stub/lut_stub.c" \
  "$ROOT/core/layer0/neon_sentinel.c" \
  "$ROOT/core/layer0/photo_flight.c" \
  "$ROOT/core/layer0/smp.c" \
  -lpthread -lm -o "$TMPDIR_TESTS/test_lut_stub_host"
"$TMPDIR_TESTS/test_lut_stub_host"

# Also compile layer0_provider.c & lut_stub.c as objects and prove 0 unresolved LUT/copy symbols
"$CC" -std=c11 -O2 -c -DV71R7_HOST_TEST=1 \
  -I"$ROOT/core/include" -I"$ROOT/core/layer0" -I"$ROOT/modules/lut-3d/lut_core" \
  "$ROOT/core/layer0/layer0_provider.c" -o "$TMPDIR_TESTS/layer0_provider.o"
"$CC" -std=c11 -O2 -c -DV71R7_HOST_TEST=1 \
  -I"$ROOT/core/include" -I"$ROOT/core/layer0" -I"$ROOT/modules/lut-3d/lut_core" \
  "$ROOT/modules/lut-3d/stub/lut_stub.c" -o "$TMPDIR_TESTS/lut_stub.o"
python3 - "$TMPDIR_TESTS/layer0_provider.o" "$TMPDIR_TESTS/lut_stub.o" <<'PY'
import subprocess, sys
l0_undef = {s.lstrip('_') for s in subprocess.check_output(['nm', '-u', sys.argv[1]], text=True).split()}
stub_def = {line.split()[-1].lstrip('_') for line in subprocess.check_output(['nm', '-g', '--defined-only', sys.argv[2]], text=True).splitlines() if line.strip()}
lut_needed = {s for s in l0_undef if s.startswith(('v71r7_lut_', 'v71r7_copy_plane_', 'v71r7_photo_menu_'))}
missing = sorted(lut_needed - stub_def)
assert not missing, f'lut_stub.c missing symbols needed by layer0_provider.c: {missing}'
print(f'PASS: lut_stub.o resolves all {len(lut_needed)} LUT/copy symbols required by layer0_provider.o ({sorted(lut_needed)})')
PY

echo "[2/9] Host ASan+UBSan: modules/usb-diag PTP + HIL engine & --disable usb-diag stub contract"
"$CC" "${ASAN_FLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} -DV71R7_HOST_TEST=1 -DZ8_USB_DEBUG_HOST_TEST=1 \
  -I"$ROOT/core/include" \
  -I"$ROOT/core/display/include" \
  -I"$ROOT/modules/live-photo/src/ui" \
  -I"$ROOT/modules/usb-diag/el1" \
  "$ROOT/modules/usb-diag/el1/test_nf_ptp_host.c" \
  "$ROOT/modules/usb-diag/el1/z8_nf_ptp.c" \
  "$ROOT/modules/usb-diag/el1/z8_hil_ctrl.c" \
  -o "$TMPDIR_TESTS/test_nf_ptp_host"
"$TMPDIR_TESTS/test_nf_ptp_host"

"$CC" "${ASAN_FLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} -DV71R7_HOST_TEST=1 -DZ8_USB_DEBUG_HOST_TEST=1 -DZ8_USB_DEBUG_READ_ONLY=1 \
  -I"$ROOT/core/include" \
  -I"$ROOT/core/display/include" \
  -I"$ROOT/modules/live-photo/src/ui" \
  -I"$ROOT/modules/usb-diag/el1" \
  "$ROOT/modules/usb-diag/el1/test_nf_ptp_host.c" \
  "$ROOT/modules/usb-diag/el1/z8_nf_ptp.c" \
  -o "$TMPDIR_TESTS/test_nf_ptp_host_ro"
"$TMPDIR_TESTS/test_nf_ptp_host_ro"

"$CC" "${ASAN_FLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} -DV71R7_HOST_TEST=1 -DZ8_USB_DEBUG_HOST_TEST=1 \
  -I"$ROOT/core/include" \
  -I"$ROOT/core/display/include" \
  -I"$ROOT/modules/live-photo/src/ui" \
  -I"$ROOT/modules/usb-diag/el1" \
  "$ROOT/tests/test_hil_ctrl_host.c" \
  "$ROOT/modules/usb-diag/el1/z8_nf_ptp.c" \
  "$ROOT/modules/usb-diag/el1/z8_hil_ctrl.c" \
  -o "$TMPDIR_TESTS/test_hil_ctrl_host"
"$TMPDIR_TESTS/test_hil_ctrl_host"

"$CC" -std=c11 -O2 -Wall -Wextra -Werror -c \
  "$ROOT/modules/usb-diag/stub/usb_diag_stub.c" -o "$TMPDIR_TESTS/usb_diag_stub.o"
python3 - "$TMPDIR_TESTS/usb_diag_stub.o" <<'PY'
import subprocess, sys
stub_def = {line.split()[-1].lstrip('_') for line in subprocess.check_output(['nm', '-g', '--defined-only', sys.argv[1]], text=True).splitlines() if line.strip()}
req = {
    'z8_nf_ptp_active', 'z8_nf_ptp_poll', 'z8_nf_ptp_quiesce', 'z8_nf_ptp_status_ui',
    'z8_hil_reset_dormant', 'z8_hil_worker_step', 'z8_hil_on_key_decode',
    'z8_hil_file_busy', 'z8_hil_storage_active',
}
missing = sorted(req - stub_def)
assert not missing, f'usb_diag_stub.c missing symbols: {missing}'
print(f'PASS: usb_diag_stub.o resolves all {len(req)} --disable usb-diag symbols ({sorted(req)})')
PY

"$CC" -std=c11 -O2 -Wall -Wextra -Werror -ffreestanding -c -I"$ROOT/core/include" \
  "$ROOT/modules/bird-af/stub/bird_af_stub.c" -o "$TMPDIR_TESTS/bird_af_stub.o"
python3 - "$TMPDIR_TESTS/bird_af_stub.o" <<'PY'
import subprocess, sys
stub_def = {line.split()[-1].lstrip('_') for line in subprocess.check_output(['nm', '-g', '--defined-only', sys.argv[1]], text=True).splitlines() if line.strip()}
req = {'z8_bird_af_on', 'z8_bird_af_packet', 'z8_bird_af_set', 'z8_bird_af_turn'}
missing = sorted(req - stub_def)
assert not missing, f'bird_af_stub.c missing symbols: {missing}'
print(f'PASS: bird_af_stub.o resolves all {len(req)} bird symbols ({sorted(req)})')
PY

echo "[3/9] Host ASan+UBSan: modules/lut-3d Photo Menu Row 47 (Page 0x5D6)"
"$CC" "${ASAN_FLAGS[@]}" -DV71R7_HOST_TEST=1 \
  -I"$ROOT/core/include" \
  -I"$ROOT/core/layer0" \
  -I"$ROOT/modules/lut-3d/lut_core" \
  -I"$ROOT/modules/lut-3d/lut_menu" \
  "$ROOT/modules/lut-3d/lut_menu/photo_catalog.c" \
  "$ROOT/modules/lut-3d/lut_menu/photo_journal.c" \
  "$ROOT/modules/lut-3d/lut_menu/photo_ui.c" \
  "$ROOT/modules/lut-3d/lut_menu/photo_worker.c" \
  "$ROOT/modules/lut-3d/lut_menu/photo_menu_ro_tables.c" \
  "$ROOT/modules/lut-3d/lut_menu/test_photo_menu_host.c" \
  -o "$TMPDIR_TESTS/test_photo_menu_host"
"$TMPDIR_TESTS/test_photo_menu_host"

echo "[4/9] Host ASan+UBSan: modules/filmsim-hdf (CEVA-XM6 Bridge + 3-Style HDF + Zf Grain + Auto Review)"
bash "$ROOT/modules/filmsim-hdf/tests/run_xm6_bridge_test.sh"
"$CC" "${ASAN_FLAGS[@]}" -pthread -DFILMSIM_HOST_TEST=1 \
  -I"$ROOT/modules/filmsim-hdf/src/include" \
  -I"$ROOT/modules/filmsim-hdf/src/photo" \
  -I"$ROOT/modules/filmsim-hdf/src/runtime" \
  -I"$ROOT/modules/filmsim-hdf/src/pipeline" \
  -I"$ROOT/modules/filmsim-hdf/src/hdf" \
  -I"$ROOT/modules/filmsim-hdf/src/zf_grain" \
  -I"$ROOT/modules/filmsim-hdf/src/xm6" \
  -I"$ROOT/core/include" \
  -I"$ROOT/core/layer0" \
  -I"$ROOT/modules/lut-3d/lut_core" \
  -I"$ROOT/modules/live-photo/src" \
  "$ROOT/modules/filmsim-hdf/tests/test_review_scaler_host.c" \
  "$ROOT/modules/filmsim-hdf/src/photo/z8_native_filmsim_photo.c" \
  "$ROOT/modules/filmsim-hdf/src/photo/z8_photo_source.c" \
  "$ROOT/modules/filmsim-hdf/src/pipeline/z8_filmsim_pipeline.c" \
  "$ROOT/modules/filmsim-hdf/src/pipeline/z8_filmsim_stage_hdf.c" \
  "$ROOT/modules/filmsim-hdf/src/pipeline/z8_filmsim_stage_grain.c" \
  "$ROOT/modules/filmsim-hdf/src/pipeline/z8_filmsim_assets.c" \
  "$ROOT/modules/filmsim-hdf/src/hdf/z8_hdf.c" \
  "$ROOT/modules/filmsim-hdf/src/hdf/z8_hdf_kernels.c" \
  "$ROOT/modules/filmsim-hdf/src/zf_grain/z8_zf_grain.c" \
  "$ROOT/modules/filmsim-hdf/src/zf_grain/z8_zf_grain_kernels.c" \
  -lm -o "$TMPDIR_TESTS/test_review_scaler_host"
"$TMPDIR_TESTS/test_review_scaler_host"

echo "[5/9] Host ASan+UBSan: modules/filmsim-hdf HDA1 Async Burst & Fault-Injection Stress"
"$CC" "${ASAN_FLAGS[@]}" -pthread -DFILMSIM_HOST_TEST=1 \
  -I"$ROOT/modules/filmsim-hdf/src/include" \
  -I"$ROOT/modules/filmsim-hdf/src/photo" \
  -I"$ROOT/modules/filmsim-hdf/src/runtime" \
  -I"$ROOT/modules/filmsim-hdf/src/pipeline" \
  -I"$ROOT/modules/filmsim-hdf/src/hdf" \
  -I"$ROOT/modules/filmsim-hdf/src/zf_grain" \
  -I"$ROOT/modules/filmsim-hdf/src/xm6" \
  -I"$ROOT/core/include" \
  -I"$ROOT/core/layer0" \
  -I"$ROOT/modules/lut-3d/lut_core" \
  -I"$ROOT/modules/live-photo/src" \
  "$ROOT/modules/filmsim-hdf/tests/test_hdf_async_burst.c" \
  "$ROOT/modules/filmsim-hdf/src/photo/z8_hdf_async.c" \
  "$ROOT/modules/filmsim-hdf/src/photo/z8_photo_source.c" \
  "$ROOT/modules/filmsim-hdf/src/pipeline/z8_filmsim_pipeline.c" \
  "$ROOT/modules/filmsim-hdf/src/pipeline/z8_filmsim_stage_hdf.c" \
  "$ROOT/modules/filmsim-hdf/src/pipeline/z8_filmsim_stage_grain.c" \
  "$ROOT/modules/filmsim-hdf/src/pipeline/z8_filmsim_assets.c" \
  "$ROOT/modules/filmsim-hdf/src/hdf/z8_hdf.c" \
  "$ROOT/modules/filmsim-hdf/src/hdf/z8_hdf_kernels.c" \
  "$ROOT/modules/filmsim-hdf/src/zf_grain/z8_zf_grain.c" \
  "$ROOT/modules/filmsim-hdf/src/zf_grain/z8_zf_grain_kernels.c" \
  -lm -o "$TMPDIR_TESTS/test_hdf_async_burst"
"$TMPDIR_TESTS/test_hdf_async_burst"

echo "[6/9] Host ASan+UBSan: modules/ai-af + modules/face-priority + core/runtime/ext_menu (C 4.71)"
"$CC" "${ASAN_FLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} -DV71R7_HOST_TEST=1 \
  -I"$ROOT/core/include" \
  -I"$ROOT/core/display/include" \
  -I"$ROOT/core/layer0" \
  -I"$ROOT/core/runtime/ext_menu" \
  -I"$ROOT/modules/c64-slots/src" \
  -I"$ROOT/modules/sq-video/src" \
  -I"$ROOT/modules/filmsim-hdf/src/include" \
  -I"$ROOT/modules/live-photo/src/ui" \
  -I"$ROOT/modules/ai-af" \
  -I"$ROOT/modules/ai-af/include" \
  -I"$ROOT/modules/face-priority" \
  -I"$ROOT/modules/face-priority/include" \
  -I"$ROOT/modules/face-priority/integration" \
  -I"$ROOT/modules/face-priority/reid_engine" \
  -I"$ROOT/modules/face-priority/ui" \
  "$ROOT/tests/test_ext_help_host.c" -o "$TMPDIR_TESTS/test_ext_help_host"
"$TMPDIR_TESTS/test_ext_help_host"

"$CC" "${ASAN_FLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} -DV71R7_HOST_TEST=1 \
  -I"$ROOT/core/include" \
  -I"$ROOT/core/display/include" \
  -I"$ROOT/core/layer0" \
  -I"$ROOT/core/runtime/ext_menu" \
  -I"$ROOT/modules/c64-slots/src" \
  -I"$ROOT/modules/sq-video/src" \
  -I"$ROOT/modules/filmsim-hdf/src/include" \
  -I"$ROOT/modules/live-photo/src/ui" \
  -I"$ROOT/modules/ai-af" \
  -I"$ROOT/modules/ai-af/include" \
  -I"$ROOT/modules/face-priority" \
  -I"$ROOT/modules/face-priority/include" \
  -I"$ROOT/modules/face-priority/integration" \
  -I"$ROOT/modules/face-priority/reid_engine" \
  -I"$ROOT/modules/face-priority/ui" \
  "$ROOT/tests/test_ai_af_faceprio_host.c" \
  "$ROOT/modules/ai-af/z8_face_geom_v2.c" \
  "$ROOT/modules/face-priority/ui/z8_ai_bluebox.c" \
  "$ROOT/modules/face-priority/ui/z8_enroll_hud_card.c" \
  "$ROOT/modules/face-priority/ui/z8_face_vault.c" \
  "$ROOT/modules/face-priority/ui/z8_face_inspector.c" \
  "$ROOT/modules/face-priority/ui/fp_f2_ui.c" \
  "$ROOT/modules/face-priority/ui/p0_face_grid.c" \
  "$ROOT/modules/face-priority/ui/p0_strict_enroll.c" \
  "$ROOT/modules/face-priority/ui/p0_enroll_plan.c" \
  "$ROOT/modules/face-priority/ui/p0_vault_auto_migrate.c" \
  "$ROOT/modules/face-priority/ui/z8_p0_ux_bridge.c" \
  "$ROOT/core/runtime/ext_menu/ext_cfg.c" \
  -o "$TMPDIR_TESTS/test_ai_af_faceprio_host"
"$TMPDIR_TESTS/test_ai_af_faceprio_host"

echo "[7/9] Host ASan+UBSan: Native Photo f2 Face Priority UI (Pages 0x1D1 & 0x221)"
"$CC" "${ASAN_FLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} -DV71R7_HOST_TEST=1 \
  -I"$ROOT/core/include" \
  -I"$ROOT/core/display/include" \
  -I"$ROOT/core/layer0" \
  -I"$ROOT/core/runtime/ext_menu" \
  -I"$ROOT/modules/c64-slots/src" \
  -I"$ROOT/modules/sq-video/src" \
  -I"$ROOT/modules/live-photo/src/ui" \
  -I"$ROOT/modules/ai-af" \
  -I"$ROOT/modules/ai-af/include" \
  -I"$ROOT/modules/ai-af/m1" \
  -I"$ROOT/modules/face-priority" \
  -I"$ROOT/modules/face-priority/include" \
  -I"$ROOT/modules/face-priority/reid_engine" \
  -I"$ROOT/modules/face-priority/ui" \
  -I"$ROOT/modules/face-priority/ui" \
  -I"$ROOT/modules/usb-diag/el1" \
  -I"$ROOT/modules/filmsim-hdf/src/include" \
  -I"$ROOT/modules/lut-3d/lut_core" \
  "$ROOT/tests/test_fp_f2_host.c" \
  "$ROOT/modules/face-priority/ui/fp_f2_ui.c" \
  "$ROOT/modules/face-priority/ui/fp_f2_ro_tables.c" \
  "$ROOT/modules/sq-video/src/sq_native_ui.c" \
  -o "$TMPDIR_TESTS/test_fp_f2_host"
"$TMPDIR_TESTS/test_fp_f2_host"

echo "Host ASan+UBSan: C1/C2 native primary and AF packets"
"$CC" "${ASAN_FLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} \
  -I"$ROOT/core/include" \
  -I"$ROOT/core/layer0" \
  -I"$ROOT/modules/ai-af" \
  -I"$ROOT/modules/ai-af/include" \
  -I"$ROOT/modules/ai-af/m1" \
  -I"$ROOT/modules/face-priority" \
  -I"$ROOT/modules/face-priority/include" \
  -I"$ROOT/modules/face-priority/reid_engine" \
  -I"$ROOT/modules/face-priority/ui" \
  -I"$ROOT/modules/face-priority/el1_hook" \
  -I"$ROOT/modules/face-priority/ui" \
  -DZ8_AF_B1_HOST_TEST=1 -DZ8_SILICON_EXACT_REPLAY=1 \
  -DZ8_SUBJ_POLICY_HOST_TEST=1 \
  "$ROOT/modules/ai-af/z8_subject_policy_v2.c" \
  "$ROOT/modules/ai-af/z8_hook_b1_af_roi.c" \
  "$ROOT/tests/test_custom_wide.c" -o "$TMPDIR_TESTS/test_custom_wide"
"$TMPDIR_TESTS/test_custom_wide"

echo "[8/9] Host ASan+UBSan: P0 Re-ID FSM + Worker + A0/A1/B1 Integration"
"$CC" "${ASAN_FLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} \
  -DZ8_FACEPRIO_HOST_TEST=1 -DV71R7_HOST_TEST=1 -DZ8_ENROLL_DETAIL=1 -DZ8_BODYNP_HOST_TEST=1 \
  -I"$ROOT/tests" \
  -I"$ROOT/core/include" \
  -I"$ROOT/core/display/include" \
  -I"$ROOT/core/layer0" \
  -I"$ROOT/core/runtime/ext_menu" \
  -I"$ROOT/modules/c64-slots/src" \
  -I"$ROOT/modules/sq-video/src" \
  -I"$ROOT/modules/ai-af" \
  -I"$ROOT/modules/ai-af/include" \
  -I"$ROOT/modules/face-priority" \
  -I"$ROOT/modules/face-priority/include" \
  -I"$ROOT/modules/face-priority/reid_engine" \
  -I"$ROOT/modules/face-priority/a1a" \
  -I"$ROOT/modules/face-priority/el1_hook" \
  -I"$ROOT/modules/face-priority/integration" \
  -I"$ROOT/modules/face-priority/xm6_neupro" \
  -I"$ROOT/modules/face-priority/bodynp" \
  -I"$ROOT/modules/face-priority/ui" \
  -I"$ROOT/modules/live-photo/src/ui" \
  -I"$ROOT/modules/filmsim-hdf/src/include" \
  -DZ8_AF_B1_HOST_TEST=1 -DZ8_SILICON_EXACT_REPLAY=1 \
  "$ROOT/modules/ai-af/z8_hook_b1_af_roi.c" \
  "$ROOT/tests/test_p0_reid_integration.c" \
  "$ROOT/modules/face-priority/p0_reid_body_fsm.c" \
  "$ROOT/modules/face-priority/bodynp/z8_bodynp_runtime.c" \
  "$ROOT/modules/face-priority/bodynp/z8_bodynp_neon.c" \
  "$ROOT/modules/face-priority/el1_hook/z8_faceprio_hook.c" \
  "$ROOT/modules/ai-af/z8_face_geom_v2.c" \
  "$ROOT/modules/face-priority/ui/z8_ai_bluebox.c" \
  "$ROOT/modules/face-priority/ui/fp_f2_ui.c" \
  "$ROOT/modules/face-priority/ui/z8_enroll_hud_card.c" \
  "$ROOT/modules/face-priority/ui/z8_voice_prompt.c" \
  "$ROOT/modules/face-priority/ui/z8_face_vault.c" \
  "$ROOT/modules/face-priority/ui/z8_face_inspector.c" \
  "$ROOT/modules/face-priority/ui/p0_face_grid.c" \
  "$ROOT/modules/face-priority/ui/p0_strict_enroll.c" \
  "$ROOT/modules/face-priority/ui/p0_enroll_plan.c" \
  "$ROOT/modules/face-priority/ui/p0_vault_auto_migrate.c" \
  "$ROOT/modules/face-priority/ui/z8_p0_ux_bridge.c" \
  "$ROOT/modules/face-priority/reid_engine/z8_nv12_crop.c" \
  -o "$TMPDIR_TESTS/test_p0_reid_integration"
"$TMPDIR_TESTS/test_p0_reid_integration"

echo "[9/9] Host ASan+UBSan + TSan: RG45 Concurrency Hardening across 19 Real Production TUs"
CONC_COMMON=(
  -std=gnu11 -O1 -g -pthread -Wall -Wextra -Wno-unused-function -Wno-unused-parameter
  ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"}
  -DZ8_CONC_HOST_TEST=1 -DV71R7_HOST_TEST=1 -DZ8_AI_HUB_HOST_TEST=1 -DZ8_XM6_C2_HOST_TEST=1
  -DZ8_M1_ARM64_HOST_TEST=1 -DZ8_FACEPRIO_HOST_TEST=1 -DZ8_AF_B1_HOST_TEST=1 -DZ8_SUBJ_POLICY_HOST_TEST=1
  -DZ8_CV_THRESH_HOST_TEST=1 -DZ8_VOICE_HOST_TEST=1 -DZ8_ENROLL_HOST_TEST=1 -DZ8_FACE_VAULT_HOST_TEST=1
  -DZ8_FACENP_HOST_TEST=1 -DZ8_BODYNP_HOST_TEST=1 -DZ8_ENROLL_DETAIL=1 -DPB_SETTINGS_DISABLED=1 -DLIVE_HOST_TEST=1
  -I"$ROOT/tests"
  -I"$ROOT/core/include"
  -I"$ROOT/core/display/include"
  -I"$ROOT/core/layer0"
  -I"$ROOT/core/runtime/ext_menu"
  -I"$ROOT/core/runtime/pb-fix37"
  -I"$ROOT/modules/c64-slots/src"
  -I"$ROOT/modules/usb-diag/el1"
  -I"$ROOT/modules/sq-video/src"
  -I"$ROOT/modules/filmsim-hdf/src/include"
  -I"$ROOT/modules/lut-3d/lut_core"
  -I"$ROOT/modules/ai-af"
  -I"$ROOT/modules/ai-af/include"
  -I"$ROOT/modules/ai-af/m1"
  -I"$ROOT/modules/face-priority"
  -I"$ROOT/modules/face-priority/include"
  -I"$ROOT/modules/face-priority/reid_engine"
  -I"$ROOT/modules/face-priority/a1a"
  -I"$ROOT/modules/face-priority/el1_hook"
  -I"$ROOT/modules/face-priority/integration"
  -I"$ROOT/modules/face-priority/xm6_neupro"
  -I"$ROOT/modules/face-priority/bodynp"
  -I"$ROOT/modules/face-priority/ui"
  -I"$ROOT/modules/live-photo/src/codec"
  -I"$ROOT/modules/live-photo/src/ui"
)
CONC_SRCS=(
  "$ROOT/modules/ai-af/z8_ai_async_loader.c"
  "$ROOT/modules/face-priority/integration/z8_xm6_c2_probe.c"
  "$ROOT/modules/ai-af/m1/z8_auto_hd_decode.c"
  "$ROOT/modules/ai-af/m1/z8_m1_u384_arm64.c"
  "$ROOT/modules/face-priority/integration/z8_faceprio_worker.c"
  "$ROOT/modules/ai-af/z8_hook_b1_af_roi.c"
  "$ROOT/modules/ai-af/z8_face_geom_v2.c"
  "$ROOT/modules/face-priority/p0_reid_body_fsm.c"
  "$ROOT/modules/face-priority/bodynp/z8_bodynp_runtime.c"
  "$ROOT/modules/face-priority/bodynp/z8_bodynp_neon.c"
  "$ROOT/modules/face-priority/el1_hook/z8_faceprio_hook.c"
  "$ROOT/modules/face-priority/ui/z8_ai_bluebox.c"
  "$ROOT/modules/face-priority/ui/fp_f2_ui.c"
  "$ROOT/modules/face-priority/ui/z8_enroll_hud_card.c"
  "$ROOT/modules/face-priority/ui/z8_voice_prompt.c"
  "$ROOT/modules/face-priority/ui/z8_face_vault.c"
  "$ROOT/modules/face-priority/ui/z8_face_inspector.c"
  "$ROOT/modules/face-priority/ui/p0_face_grid.c"
  "$ROOT/modules/face-priority/ui/p0_strict_enroll.c"
  "$ROOT/modules/face-priority/ui/p0_enroll_plan.c"
  "$ROOT/modules/face-priority/ui/p0_vault_auto_migrate.c"
  "$ROOT/modules/face-priority/ui/z8_p0_ux_bridge.c"
  "$ROOT/modules/face-priority/reid_engine/z8_nv12_crop.c"
  "$ROOT/tests/conc_prod_harness.c"
  "$ROOT/tests/test_conc_prod.c"
)
"$CC" "${CONC_COMMON[@]}" -fsanitize=address,undefined -fno-sanitize-recover=all "${CONC_SRCS[@]}" -o "$TMPDIR_TESTS/test_conc_prod_asan"
"$TMPDIR_TESTS/test_conc_prod_asan"
"$CC" "${CONC_COMMON[@]}" -fsanitize=thread "${CONC_SRCS[@]}" -o "$TMPDIR_TESTS/test_conc_prod_tsan"
"$TMPDIR_TESTS/test_conc_prod_tsan"

echo "Host ASan+UBSan: clean-room core/display (memory, scene, glyph, OpenVG lifecycle)"
"$CC" "${ASAN_FLAGS[@]}" \
  -I"$ROOT/core/display/include" \
  -I"$ROOT/core/include" \
  "$ROOT/tests/test_display_cleanroom_host.c" \
  "$ROOT/core/display/memory.c" \
  "$ROOT/core/display/scene.c" \
  "$ROOT/core/display/fx_glyph_export.c" \
  "$ROOT/core/display/native_display.c" \
  -o "$TMPDIR_TESTS/test_display_cleanroom_host"
"$TMPDIR_TESTS/test_display_cleanroom_host"

echo "Host ASan+UBSan: clean-room pb-fix37 native_ui detach contract"
cat > "$TMPDIR_TESTS/pb_ui_stubs.c" <<'EOF'
#include "native_ui.h"
const FxDemoScene *pb_icon32_scene(FxNativeDisplay *d, const FxDemoScene *s) { (void)d; return s; }
void pb_icon32_label(FxDemoScene *s, FxSceneCommand *c, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    (void)s; (void)c; (void)x; (void)y; (void)w; (void)h;
}
EOF
"$CC" "${ASAN_FLAGS[@]}" \
  -I"$ROOT/core/runtime/pb-fix37" \
  -I"$ROOT/core/display/include" \
  -I"$ROOT/core/include" \
  "$ROOT/core/runtime/pb-fix37/test_native_restore.c" \
  "$ROOT/core/runtime/pb-fix37/native_ui.c" \
  "$ROOT/core/display/scene.c" \
  "$ROOT/core/display/fx_glyph_export.c" \
  "$TMPDIR_TESTS/pb_ui_stubs.c" \
  -o "$TMPDIR_TESTS/test_pb_native_restore"
"$TMPDIR_TESTS/test_pb_native_restore"

echo "Host ASan+UBSan: Phases 1-4 Production AF/HD/Re-ID/Auto suite"
"$CC" "${ASAN_FLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} \
  -DZ8_BHAF_HOST_TEST=1 -DZ8_FC2Z_HOST_TEST=1 -DZ8_BODYNP_HOST_TEST=1 -DZ8_FACENP_V3_STEM_HOST_TEST=1 \
  -DV71R7_HOST_TEST=1 \
  -I"$ROOT/core/include" \
  -I"$ROOT/modules/ai-af" \
  -I"$ROOT/modules/ai-af/include" \
  -I"$ROOT/modules/ai-af/m1" \
  -I"$ROOT/modules/face-priority" \
  -I"$ROOT/modules/face-priority/include" \
  -I"$ROOT/modules/face-priority/reid_engine" \
  -I"$ROOT/modules/face-priority/integration" \
  -I"$ROOT/modules/face-priority/xm6_neupro" \
  -I"$ROOT/modules/face-priority/bodynp" \
  "$ROOT/tests/test_prod_phase1_to_4_host.c" \
  "$ROOT/modules/ai-af/z8_face_geom_v2.c" \
  "$ROOT/modules/ai-af/z8_hd_crop.c" \
  "$ROOT/modules/ai-af/z8_hd_crop_neon.c" \
  "$ROOT/modules/ai-af/z8_c2_hd.c" \
  "$ROOT/modules/ai-af/m1/z8_auto_hd_decode.c" \
  "$ROOT/modules/face-priority/reid_engine/z8_facenp_v3_stem_neon.c" \
  "$ROOT/modules/face-priority/p0_reid_body_fsm.c" \
  "$ROOT/modules/face-priority/bodynp/z8_bodynp_runtime.c" \
  "$ROOT/modules/face-priority/bodynp/z8_bodynp_neon.c" \
  "$ROOT/modules/face-priority/integration/z8_face_c2_zoom.c" \
  -o "$TMPDIR_TESTS/test_prod_phase1_to_4_host"
"$TMPDIR_TESTS/test_prod_phase1_to_4_host"

echo "[Track 2] Host ASan+UBSan + TSan: HD 480/576 Decoupled L1-NEON Cropper (30 Hz)"
"$CC" "${ASAN_FLAGS[@]}" -pthread -DZ8_BHC_STANDALONE_NEON=1 \
  -I"$ROOT/modules/ai-af" \
  "$ROOT/tests/test_track2_hd_crop_host.c" \
  "$ROOT/modules/ai-af/z8_hd_crop.c" \
  "$ROOT/modules/ai-af/z8_hd_crop_neon.c" \
  -o "$TMPDIR_TESTS/test_track2_asan"
"$TMPDIR_TESTS/test_track2_asan"
"$CC" -std=c11 -D_POSIX_C_SOURCE=200809L -O1 -g -pthread -fsanitize=thread -DZ8_BHC_STANDALONE_NEON=1 \
  -I"$ROOT/modules/ai-af" \
  "$ROOT/tests/test_track2_hd_crop_host.c" \
  "$ROOT/modules/ai-af/z8_hd_crop.c" \
  "$ROOT/modules/ai-af/z8_hd_crop_neon.c" \
  -o "$TMPDIR_TESTS/test_track2_tsan"
"$TMPDIR_TESTS/test_track2_tsan"

echo "[Track 3] Host ASan+UBSan + TSan: Auto HD 480 Fake-Tear Fix & 30 Hz Active Scheduler"
"$CC" -std=gnu11 -O1 -g -pthread -fsanitize=address,undefined -fno-sanitize-recover=all \
  ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} \
  -DZ8_CONC_HOST_TEST=1 -DZ8_M1_ARM64_HOST_TEST=1 -DV71R7_HOST_TEST=1 \
  -I"$ROOT/core/include" -I"$ROOT/modules/ai-af" -I"$ROOT/modules/ai-af/include" -I"$ROOT/modules/ai-af/m1" \
  -I"$ROOT/modules/face-priority/include" \
  "$ROOT/tests/test_track3_autohd_retry_and_pace_host.c" \
  "$ROOT/modules/ai-af/m1/z8_m1_u384_arm64.c" \
  "$ROOT/modules/ai-af/m1/z8_auto_hd_decode.c" \
  -o "$TMPDIR_TESTS/test_track3_asan"
"$TMPDIR_TESTS/test_track3_asan"
"$CC" -std=gnu11 -O1 -g -pthread -fsanitize=thread \
  ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} \
  -DZ8_CONC_HOST_TEST=1 -DZ8_M1_ARM64_HOST_TEST=1 -DV71R7_HOST_TEST=1 \
  -I"$ROOT/core/include" -I"$ROOT/modules/ai-af" -I"$ROOT/modules/ai-af/include" -I"$ROOT/modules/ai-af/m1" \
  -I"$ROOT/modules/face-priority/include" \
  "$ROOT/tests/test_track3_autohd_retry_and_pace_host.c" \
  "$ROOT/modules/ai-af/m1/z8_m1_u384_arm64.c" \
  "$ROOT/modules/ai-af/m1/z8_auto_hd_decode.c" \
  -o "$TMPDIR_TESTS/test_track3_tsan"
"$TMPDIR_TESTS/test_track3_tsan"

echo "[Track 5] Host ASan+UBSan + TSan: Z8FaceVault Auto-Migration & VIP 3-Tier Permissions"
for san_mode in asan tsan; do
  if [[ "$san_mode" == "asan" ]]; then
    SFLAGS=(-fsanitize=address,undefined -fno-sanitize-recover=all)
  else
    SFLAGS=(-fsanitize=thread)
  fi
  "$CC" -std=gnu11 -O1 -g -pthread "${SFLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} \
    -DTRACK5_HOST_TEST=1 -DV71R7_HOST_TEST=1 -DZ8_FACE_VAULT_HOST_TEST=1 -DZ8_BODYNP_HOST_TEST=1 \
    -I"$ROOT/core/include" -I"$ROOT/core/display/include" -I"$ROOT/modules/ai-af" -I"$ROOT/modules/ai-af/include" \
    -I"$ROOT/modules/live-photo/src/ui" \
    -I"$ROOT/modules/face-priority" -I"$ROOT/modules/face-priority/include" -I"$ROOT/modules/face-priority/reid_engine" \
    -I"$ROOT/modules/face-priority/bodynp" -I"$ROOT/modules/face-priority/ui" \
    "$ROOT/tests/test_track5_vip_host.c" \
    "$ROOT/modules/face-priority/ui/p0_vault_auto_migrate.c" \
    "$ROOT/modules/face-priority/ui/z8_face_vault.c" \
    "$ROOT/modules/face-priority/ui/p0_enroll_plan.c" \
    "$ROOT/modules/face-priority/p0_reid_body_fsm.c" \
    "$ROOT/modules/face-priority/bodynp/z8_bodynp_runtime.c" \
    "$ROOT/modules/face-priority/bodynp/z8_bodynp_neon.c" \
    "$ROOT/modules/ai-af/z8_face_geom_v2.c" \
    "${GC_LD_FLAGS[@]}" -lm -o "$TMPDIR_TESTS/test_track5_${san_mode}"
  "$TMPDIR_TESTS/test_track5_${san_mode}"
done

echo "[k1 Menu] Host ASan+UBSan: Page 0x5D5 Core 2 HD Sub-NPU Menu + Video/SAFE Lockout"
"$CC" "${ASAN_FLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} \
  -DV71R7_HOST_TEST=1 -DZ8_AI_HUB_HOST_TEST=1 -DZ8_M1_ARM64_HOST_TEST=1 \
  -I"$ROOT/core/include" \
  -I"$ROOT/core/display/include" \
  -I"$ROOT/core/layer0" \
  -I"$ROOT/core/runtime/ext_menu" \
  -I"$ROOT/modules/c64-slots/src" \
  -I"$ROOT/modules/sq-video/src" \
  -I"$ROOT/modules/filmsim-hdf/src/include" \
  -I"$ROOT/modules/live-photo/src/ui" \
  -I"$ROOT/modules/ai-af" \
  -I"$ROOT/modules/ai-af/include" \
  -I"$ROOT/modules/ai-af/m1" \
  -I"$ROOT/modules/face-priority" \
  -I"$ROOT/modules/face-priority/include" \
  -I"$ROOT/modules/face-priority/integration" \
  -I"$ROOT/modules/face-priority/reid_engine" \
  -I"$ROOT/modules/face-priority/ui" \
  "$ROOT/tests/test_k1_c2_radar_menu_host.c" \
  "$ROOT/modules/ai-af/z8_face_geom_v2.c" \
  "$ROOT/modules/face-priority/ui/z8_ai_bluebox.c" \
  "$ROOT/modules/face-priority/ui/z8_enroll_hud_card.c" \
  "$ROOT/modules/face-priority/ui/z8_face_vault.c" \
  "$ROOT/modules/face-priority/ui/z8_face_inspector.c" \
  "$ROOT/modules/face-priority/ui/fp_f2_ui.c" \
  "$ROOT/modules/face-priority/ui/p0_face_grid.c" \
  "$ROOT/modules/face-priority/ui/p0_strict_enroll.c" \
  "$ROOT/modules/face-priority/ui/p0_enroll_plan.c" \
  "$ROOT/modules/face-priority/ui/z8_p0_ux_bridge.c" \
  "$ROOT/core/runtime/ext_menu/ext_cfg.c" \
  "$ROOT/modules/ai-af/z8_ai_async_loader.c" \
  "$ROOT/modules/ai-af/m1/z8_m1_u384_arm64.c" \
  "$ROOT/modules/ai-af/m1/z8_auto_hd_decode.c" \
  -o "$TMPDIR_TESTS/test_k1_c2_radar_menu_host"
"$TMPDIR_TESTS/test_k1_c2_radar_menu_host"

echo "[k8 B1+L4] Host ASan+UBSan + TSan: Hook B1 ROM Subject-Type ABI + 'B1L4'->L4 0x40DFF990 Sync + Static Bird Lead Guard"
for san_mode in asan tsan; do
  if [[ "$san_mode" == "asan" ]]; then
    SFLAGS=(-fsanitize=address,undefined -fno-sanitize-recover=all)
  else
    SFLAGS=(-fsanitize=thread)
  fi
  "$CC" -std=c11 -D_POSIX_C_SOURCE=200809L -O1 -g -pthread "${SFLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} \
    -DZ8_AF_B1_HOST_TEST=1 -DZ8_B1_TEST_PRE_OVERRIDE=1 -DZ8_BHAF_HOST_TEST=1 -DZ8_FC2Z_HOST_TEST=1 -DZ8_BHC_STANDALONE_NEON=1 -DV71R7_HOST_TEST=1 \
    -I"$ROOT/core/include" \
    -I"$ROOT/modules/ai-af" \
    -I"$ROOT/modules/ai-af/include" \
    -I"$ROOT/modules/ai-af/m1" \
    -I"$ROOT/modules/face-priority" \
    -I"$ROOT/modules/face-priority/include" \
    -I"$ROOT/modules/face-priority/reid_engine" \
    -I"$ROOT/modules/face-priority/integration" \
    -I"$ROOT/modules/face-priority/xm6_neupro" \
    -I"$ROOT/modules/face-priority/bodynp" \
    "$ROOT/tests/test_b1_l4_three_bugs_host.c" \
    "$ROOT/modules/ai-af/z8_hook_b1_af_roi.c" \
    "$ROOT/modules/ai-af/z8_c2_hd.c" \
    "$ROOT/modules/ai-af/z8_hd_crop.c" \
    "$ROOT/modules/ai-af/z8_hd_crop_neon.c" \
    -o "$TMPDIR_TESTS/test_b1_l4_three_bugs_${san_mode}"
  "$TMPDIR_TESTS/test_b1_l4_three_bugs_${san_mode}"
done

echo "Host ASan+UBSan: C64 in-camera delete & Hide Stock C20 persistence (slotcard.c)"
"$CC" "${ASAN_FLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} \
  -I"$ROOT/modules/c64-slots/src" \
  "$ROOT/tests/test_c64_delete_hide_c20_host.c" \
  "$ROOT/modules/c64-slots/src/slotcard.c" \
  -o "$TMPDIR_TESTS/test_c64_delete_hide_c20_host"
"$TMPDIR_TESTS/test_c64_delete_hide_c20_host"

echo "Host ASan+UBSan: Android Motion Photo (MP02) config, XMP/MPF packer, single-file & twin-card"
"$CC" "${ASAN_FLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} \
  -DV71R7_HOST_TEST=1 -DLIVE_HOST_TEST=1 \
  -I"$ROOT/core/include" \
  -I"$ROOT/core/display/include" \
  -I"$ROOT/core/layer0" \
  -I"$ROOT/core/runtime/ext_menu" \
  -I"$ROOT/modules/c64-slots/src" \
  -I"$ROOT/modules/sq-video/src" \
  -I"$ROOT/modules/filmsim-hdf/src/include" \
  -I"$ROOT/modules/live-photo/src/ui" \
  -I"$ROOT/modules/live-photo/src/capture" \
  -I"$ROOT/modules/live-photo/src/codec" \
  -I"$ROOT/modules/ai-af" \
  -I"$ROOT/modules/ai-af/include" \
  -I"$ROOT/modules/ai-af/m1" \
  -I"$ROOT/modules/face-priority" \
  -I"$ROOT/modules/face-priority/include" \
  -I"$ROOT/modules/face-priority/reid_engine" \
  -I"$ROOT/modules/face-priority/ui" \
  "$ROOT/tests/test_motion_photo_host.c" \
  "$ROOT/core/runtime/ext_menu/ext_cfg.c" \
  "$ROOT/modules/live-photo/src/codec/mp_pack.c" \
  "$ROOT/modules/live-photo/src/codec/live_transaction.c" \
  "$ROOT/modules/live-photo/src/codec/live_mov.c" \
  "$ROOT/modules/live-photo/src/codec/live_jpeg.c" \
  "$ROOT/modules/live-photo/src/codec/live_hevc.c" \
  "$ROOT/modules/live-photo/src/codec/au_ring.c" \
  "$ROOT/modules/live-photo/src/codec/preview_writer.c" \
  -o "$TMPDIR_TESTS/test_motion_photo_host"
"$TMPDIR_TESTS/test_motion_photo_host"

echo "Host ASan+UBSan: CEVA-XM6 Core 2 Slot 36 unified/HD runtime (z8_m1_u384_xm6_runtime.c)"
"$CC" "${ASAN_FLAGS[@]}" \
  -I"$ROOT/modules/face-priority/xm6_neupro/src" \
  "$ROOT/tests/test_xm6_c2_runtime_host.c" \
  "$ROOT/modules/face-priority/xm6_neupro/src/z8_m1_u384_xm6_runtime.c" \
  -o "$TMPDIR_TESTS/test_xm6_c2_runtime_host"
"$TMPDIR_TESTS/test_xm6_c2_runtime_host"

echo "Host ASan+UBSan: Display Layer 0 WYSIWYG Preview 27-suite provider (layer0_provider.c)"
"$CC" "${ASAN_FLAGS[@]}" -O2 -DV71R7_HOST_TEST=1 \
  -I"$ROOT/core/layer0" \
  "$ROOT/core/layer0/test_layer0_host.c" \
  "$ROOT/core/layer0/layer0_provider.c" \
  "$ROOT/core/layer0/photo_workspace.c" \
  -o "$TMPDIR_TESTS/test_layer0_host"
"$TMPDIR_TESTS/test_layer0_host"

echo "Host ASan+UBSan: modules/bird-af rules, math, focus, motion & fail-closed anchor (test_bird_af_host.c)"
"$CC" -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror \
  -I"$ROOT/core/include" \
  -I"$ROOT/modules/bird-af" \
  "$ROOT/tests/test_bird_af_host.c" \
  -lm \
  -o "$TMPDIR_TESTS/test_bird_af_host"
"$TMPDIR_TESTS/test_bird_af_host"

echo "[d1 Diag] Host ASan+UBSan + TSan: Phase 1 Black-Box Diagnostics (04.71.d1)"
for san_mode in asan tsan; do
  if [[ "$san_mode" == "asan" ]]; then
    SFLAGS=(-fsanitize=address,undefined -fno-sanitize-recover=all)
  else
    SFLAGS=(-fsanitize=thread)
  fi
  "$CC" -std=c11 -D_POSIX_C_SOURCE=200809L -O1 -g -pthread "${SFLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} \
    -Wall -Wextra -Wno-unused-function -Wno-unused-parameter \
    -DZ8_DIAG_HOST_TEST=1 -DV71R7_HOST_TEST=1 -DZ8_AI_HUB_HOST_TEST=1 -DZ8_FACEPRIO_HOST_TEST=1 \
    -I"$ROOT/core/include" \
    -I"$ROOT/core/layer0" \
    -I"$ROOT/modules/ai-af" \
    -I"$ROOT/modules/ai-af/include" \
    -I"$ROOT/modules/face-priority" \
    -I"$ROOT/modules/face-priority/include" \
    -I"$ROOT/modules/face-priority/ui" \
    -I"$ROOT/modules/filmsim-hdf/src/include" \
    -I"$ROOT/modules/filmsim-hdf/src/photo" \
    -I"$ROOT/modules/filmsim-hdf/src/pipeline" \
    -I"$ROOT/modules/filmsim-hdf/src/hdf" \
    -I"$ROOT/modules/filmsim-hdf/src/zf_grain" \
    -I"$ROOT/modules/filmsim-hdf/src/xm6" \
    -I"$ROOT/modules/lut-3d/lut_core" \
    -I"$ROOT/modules/sq-video/src" \
    "$ROOT/tests/test_diag_d1_host.c" \
    "$ROOT/core/diag/z8_diag_d1.c" \
    -o "$TMPDIR_TESTS/test_diag_d1_${san_mode}"
  "$TMPDIR_TESTS/test_diag_d1_${san_mode}"
done

echo "[d4 Phase 2 Photo AF Replay] Host ASan+UBSan + TSan: AFX1 + 200ms Merger + 95min Wrap + Pairing + 4x1MiB Rotation + Silicon Regressions (04.71.d4)"
for san_mode in asan tsan; do
  if [[ "$san_mode" == "asan" ]]; then
    SFLAGS=(-fsanitize=address,undefined -fno-sanitize-recover=all)
  else
    SFLAGS=(-fsanitize=thread)
  fi
  "$CC" -std=c11 -D_POSIX_C_SOURCE=200809L -O1 -g -pthread "${SFLAGS[@]}" ${DARWIN_SEC_FLAG[@]+"${DARWIN_SEC_FLAG[@]}"} \
    -Wall -Wextra -Wno-unused-function -Wno-unused-parameter \
    -DZ8_DIAG_HOST_TEST=1 -DV71R7_HOST_TEST=1 -DZ8_AI_HUB_HOST_TEST=1 -DZ8_FACEPRIO_HOST_TEST=1 \
    -I"$ROOT/core/include" \
    -I"$ROOT/core/layer0" \
    -I"$ROOT/modules/ai-af" \
    -I"$ROOT/modules/ai-af/include" \
    -I"$ROOT/modules/face-priority" \
    -I"$ROOT/modules/face-priority/include" \
    -I"$ROOT/modules/face-priority/ui" \
    -I"$ROOT/modules/filmsim-hdf/src/include" \
    -I"$ROOT/modules/filmsim-hdf/src/photo" \
    -I"$ROOT/modules/filmsim-hdf/src/pipeline" \
    -I"$ROOT/modules/filmsim-hdf/src/hdf" \
    -I"$ROOT/modules/filmsim-hdf/src/zf_grain" \
    -I"$ROOT/modules/filmsim-hdf/src/xm6" \
    -I"$ROOT/modules/lut-3d/lut_core" \
    -I"$ROOT/modules/sq-video/src" \
    "$ROOT/tests/test_diag_d2_photo_host.c" \
    "$ROOT/core/diag/z8_diag_d1.c" \
    -o "$TMPDIR_TESTS/test_diag_d2_photo_${san_mode}"
  "$TMPDIR_TESTS/test_diag_d2_photo_${san_mode}"
done

echo "ALL HOST C11 ASAN+UBSAN+TSAN TESTS (BASE + LAYER0 + BIRD-AF + USB-DIAG/HIL + J10 + SERIES 41 TRACKS 1..5 + K1 MENU + K8 B1/L4 + C64 DEL/HIDE20 + XM6 C2 RUNTIME + D1/D3 DIAG) PASSED!"
