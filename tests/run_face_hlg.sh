#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# HEVC media tests require ffmpeg on PATH. The firmware uses the native decoder.
# Pass native Z8 .HIF, HLG/SDR .NEF or .JPG paths to exercise actual media.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT
link=(-Wl,--gc-sections)
if [[ "$(uname -s)" == Darwin ]]; then link=(-Wl,-dead_strip); fi
(
  cd "$root"
  "${CC:-clang}" -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
    -ffunction-sections -fdata-sections "${link[@]}" -DV71R7_HOST_TEST=1 \
    -Icore/include -Icore/display/include -Icore/layer0 -Icore/runtime/ext_menu \
    -Imodules/sq-video/src -Imodules/ai-af -Imodules/ai-af/include \
    -Imodules/face-priority/{include,ui,integration,reid_engine} \
    -Imodules/face-priority -Imodules/live-photo/src/ui tests/test_face_hlg.c \
    modules/face-priority/ui/{z8_p0_ux_bridge,p0_strict_enroll}.c -o "$out/check"
)
"$out/check" "$@"
