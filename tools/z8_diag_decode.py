#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Host Diagnostic Decoder & Root-Cause Analyzer for Nikon Z8 04.71.d1 (Phase 1.1).

Authoritative specification:
  - docs/usb-debug-and-diagnostics.md (Phase 1 fault black-box ABI & decoding)
  - core/include/z8_diag_d1.h
  - core/diag/z8_diag_d1.c

Supports:
  - FWEXT/DIAG directory, parent FWEXT directory, or single ERR_*.BIN / SESS_*.BIN / LAST_OP.BIN
  - Complete integrity verification (magic, version, header size, IEEE CRC32)
  - Full §4.2 Fixed Header, 9 AI model slots, EVA/EVB/Z8DiagEnrDetail/Z8PbfDiag/'MFBX' Z8DiagDetSnap,
    embedded FXCRASH (records + heartbeats + watchdog), all 21 whitelisted TLVs
    (original 16 + Phase 1.1 CARD/ECFG/NBOD/BRDC/PCRS), standalone LAST_OP.BIN,
    privacy compliance audit, and §4.7 LCD short-code reconstruction
  - All 22 PBF_* failure sub-details (PBF_SAVE 21..26, PBF_Q_VERIFY eye consistency,
    PBF_DUP/PBF_DUP_CONFLICT/PBF_WRONG_VIP similarity, PBF_BUSY stuck job, 'MFBX' boxes)
  - Unified chronological timeline (EVA + EVB + embedded FXCRASH)
  - All 11 §5.2 hypotheses (H1, H2, H1+H2, H3, H4, H5, H6, H7, H8, M1, M2) with
    explicit supporting_evidence AND contradicting_evidence (§9), plus:
    * Automatic CARD placement/dual-card findings
    * Hang/Stall diagnosis (TRIG_STALL + STALL_* + BRDC 6-lane breadcrumbs)
    * Hard-Freeze / Battery-Pull Crash post-mortem (TRIG_PREV_CRASH + PCRS + LAST_OP.BIN)
  - Both readable Chinese text report (default) and structured JSON (--json)
"""

from __future__ import annotations

import argparse
import json
import re
import struct
import sys
import zlib
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

# =============================================================================
# 1. Exact Binary Wire ABI Constants (z8_diag_d1.h & firmware headers)
# =============================================================================

MAGIC_ZSES = 0x5345535A  # 'ZSES'
MAGIC_ZERR = 0x5252455A  # 'ZERR'
MAGIC_ZDG1 = 0x3147445A  # 'ZDG1'
MAGIC_ZLOP = 0x504F4C5A  # 'ZLOP'
MAGIC_MFBX = 0x5842464D  # 'MFBX'
MAGIC_V717 = 0x56373137  # 'V717'
MAGIC_Z8NP = 0x504E385A  # 'Z8NP'
MAGIC_Z8BN = 0x4E42385A  # 'Z8BN'
MAGIC_Z8FG = 0x4746385A  # 'Z8FG' (FORBIDDEN gallery magic!)
MAGIC_FPF2 = 0x32465046  # 'FPF2'

SESS_VER = 1
LAST_OP_VER = 1
ERR_VER = 1
ERR_HDR_BYTES = 416
ERR_PKG_MAX_BYTES = 16384
SESS_REC_BYTES = 64
LAST_OP_BYTES = 64
EVA_BYTES = 64
EVB_BYTES = 128
ENR_DETAIL_BYTES = 96
PBF_DIAG_BYTES = 48
DET_SNAP_BYTES = 48
FX_REC_BYTES = 32
FX_HB_BYTES = 32
FX_WD_BYTES = 32
TLV_HDR_BYTES = 8
FX_TICKS_PER_MS = 24000
FX_HEARTBEAT_BUSY = 1 << 63

# P0DC npu_latch_meta bitfield (z8_p0_dcf_cap.h)
Z8_P0_NPU_LATCH_VALID = 1 << 0
Z8_P0_NPU_LATCH_HAS_EYES = 1 << 1
Z8_P0_NPU_LATCH_HAS_HEAD = 1 << 2
Z8_P0_NPU_LATCH_MISS_SH = 8
Z8_P0_NPU_LATCH_MISS_MASK = 0xFF
Z8_P0_NPU_LATCH_GID_SH = 16

# Event IDs (z8_diag_d1.h)
EV_BOOT_EARLY = 0x0001
EV_BOOT_SESSION = 0x0002
EV_SYS_EVENT = 0x0003
EV_WARM_RESUME = 0x0004
EV_SHUTDOWN_CLEAN = 0x0005
EV_CARD_CHANGE = 0x0006
EV_HEAP_FAIL = 0x0007
EV_TMP_RECOVERED = 0x0008

EV_ENR_START = 0x0101
EV_ENR_WAIT = 0x0102
EV_ENR_DETECT = 0x0103
EV_ENR_ORIGIN = 0x0104
EV_ENR_FAIL = 0x0105
EV_ENR_SAVE = 0x0106
EV_LDR_ROLLBACK = 0x0107
EV_LDR_COMMIT = 0x0108
EV_LDR_ERR = 0x0109
EV_C2_STATE = 0x010A
EV_HEAL_NEED_LV = 0x0110
EV_HEAL_REQUEUE = 0x0111
EV_HEAL_CLEAR_LATCH = 0x0112
EV_HEAL_SKIP_UNSAFE = 0x0113
EV_HEAL_DISABLED = 0x0114
EV_HEAL_RETRY_RES = 0x0115
EV_HEAL_STBY_PAUSE = 0x0116
EV_HEAL_CARD_FALLBACK = 0x0117
EV_HEAL_HAAR_FP = 0x0118

EV_MOD_CFG_ERR = 0x0201
EV_MOD_C2L3_CHG = 0x0202
EV_MOD_RG45_CHG = 0x0203
EV_MOD_HDA1_ERR = 0x0204
EV_MOD_FXCRASH_CHG = 0x0205
EV_MOD_LLG2_ERR = 0x0206
EV_MOD_C64_CHG = 0x0207
EV_MOD_SQ_CHG = 0x0208
EV_STALL_FACE = 0x0210
EV_STALL_LOADER = 0x0211
EV_STALL_LIVEPHOTO = 0x0212
EV_STALL_HDA1 = 0x0213
EV_STALL_PB_DECODE = 0x0214
EV_STALL_CORE2 = 0x0215
EV_STALL_CPU2 = 0x0216
EV_PREV_CRASH_BOOT = 0x0217
EV_PV_SCAN_OVERLAP = 0x0220
EV_PV_L0_TEAR_DROP = 0x0221
EV_PV_LIVE_TORN = 0x0222
EV_AF_DUAL_ERR = 0x0223

EV_WARN = 0x0301
EV_MANUAL_EXPORT = 0x0302
EV_IO_ERR = 0x0303

STALL_EVENT_IDS = (
    EV_STALL_FACE,
    EV_STALL_LOADER,
    EV_STALL_LIVEPHOTO,
    EV_STALL_HDA1,
    EV_STALL_PB_DECODE,
    EV_STALL_CORE2,
    EV_STALL_CPU2,
)

EVENT_NAMES: Dict[int, str] = {
    EV_BOOT_EARLY: "BOOT_EARLY",
    EV_BOOT_SESSION: "BOOT_SESSION",
    EV_SYS_EVENT: "SYS_EVENT",
    EV_WARM_RESUME: "WARM_RESUME",
    EV_SHUTDOWN_CLEAN: "SHUTDOWN_CLEAN",
    EV_CARD_CHANGE: "CARD_CHANGE",
    EV_HEAP_FAIL: "HEAP_FAIL",
    EV_TMP_RECOVERED: "TMP_RECOVERED",
    EV_ENR_START: "ENR_START",
    EV_ENR_WAIT: "ENR_WAIT",
    EV_ENR_DETECT: "ENR_DETECT",
    EV_ENR_ORIGIN: "ENR_ORIGIN",
    EV_ENR_FAIL: "ENR_FAIL",
    EV_ENR_SAVE: "ENR_SAVE",
    EV_LDR_ROLLBACK: "LDR_ROLLBACK",
    EV_LDR_COMMIT: "LDR_COMMIT",
    EV_LDR_ERR: "LDR_ERR",
    EV_C2_STATE: "C2_STATE",
    EV_HEAL_NEED_LV: "HEAL_NEED_LV",
    EV_HEAL_REQUEUE: "HEAL_REQUEUE",
    EV_HEAL_CLEAR_LATCH: "HEAL_CLEAR_LATCH",
    EV_HEAL_SKIP_UNSAFE: "HEAL_SKIP_UNSAFE",
    EV_HEAL_DISABLED: "HEAL_DISABLED",
    EV_HEAL_RETRY_RES: "HEAL_RETRY_RES",
    EV_HEAL_STBY_PAUSE: "HEAL_STBY_PAUSE",
    EV_HEAL_CARD_FALLBACK: "HEAL_CARD_FALLBACK",
    EV_HEAL_HAAR_FP: "HEAL_HAAR_FP",
    EV_MOD_CFG_ERR: "MOD_CFG_ERR",
    EV_MOD_C2L3_CHG: "MOD_C2L3_CHG",
    EV_MOD_RG45_CHG: "MOD_RG45_CHG",
    EV_MOD_HDA1_ERR: "MOD_HDA1_ERR",
    EV_MOD_FXCRASH_CHG: "MOD_FXCRASH_CHG",
    EV_MOD_LLG2_ERR: "MOD_LLG2_ERR",
    EV_MOD_C64_CHG: "MOD_C64_CHG",
    EV_MOD_SQ_CHG: "MOD_SQ_CHG",
    EV_STALL_FACE: "STALL_FACE",
    EV_STALL_LOADER: "STALL_LOADER",
    EV_STALL_LIVEPHOTO: "STALL_LIVEPHOTO",
    EV_STALL_HDA1: "STALL_HDA1",
    EV_STALL_PB_DECODE: "STALL_PB_DECODE",
    EV_STALL_CORE2: "STALL_CORE2",
    EV_STALL_CPU2: "STALL_CPU2",
    EV_PREV_CRASH_BOOT: "PREV_CRASH_BOOT",
    EV_PV_SCAN_OVERLAP: "PV_SCAN_OVERLAP",
    EV_PV_L0_TEAR_DROP: "PV_L0_TEAR_DROP",
    EV_PV_LIVE_TORN: "PV_LIVE_TORN",
    EV_AF_DUAL_ERR: "AF_DUAL_ERR",
    EV_WARN: "WARN",
    EV_MANUAL_EXPORT: "MANUAL_EXPORT",
    EV_IO_ERR: "IO_ERR",
}

SESS_STATE_NAMES: Dict[int, str] = {
    0: "NONE",
    1: "OPEN",
    2: "CLEAN",
}

BOOT_KIND_NAMES: Dict[int, str] = {
    0: "UNKNOWN",
    1: "WARM_RESUME (待机唤醒, DRAM保留)",
    2: "COLD_CLEAN (正常关机后冷启动)",
    3: "COLD_ABNORMAL (异常中断: 死机/重启/拔电池/换卡)",
    4: "COLD_FIRST (首次使用或换卡)",
}

TRIG_ERR = 1
TRIG_WARN = 2
TRIG_MANUAL = 3
TRIG_SHUTDOWN = 4
TRIG_PREV_CRASH = 5
TRIG_STALL = 6

TRIGGER_KIND_NAMES: Dict[int, str] = {
    TRIG_ERR: "ERR (报错触发)",
    TRIG_WARN: "WARN (警告空闲刷盘)",
    TRIG_MANUAL: "MANUAL (菜单立即导出)",
    TRIG_SHUTDOWN: "SHUTDOWN (关机刷盘)",
    TRIG_PREV_CRASH: "PREV_CRASH (上次死机/断电追认包)",
    TRIG_STALL: "STALL (运行期卡死自动抓包)",
}

# PBF error codes (z8_pbface.h)
PBF_SOURCE = 1
PBF_NOFACE = 2
PBF_QUALITY = 3
PBF_DUP = 4
PBF_FULL = 5
PBF_MODEL = 6
PBF_SAVE = 7
PBF_CHANGED = 8
PBF_BUSY = 9
PBF_Q_BLUR = 10
PBF_Q_POSE = 11
PBF_Q_EYE = 12
PBF_Q_LM = 13
PBF_Q_VERIFY = 14
PBF_Q_SMALL = 15
PBF_Q_CROP = 16
PBF_WRONG_VIP = 17
PBF_NO_SLOT = 18
PBF_UNTRUSTED = 19
PBF_MULTI_FACE = 20
PBF_DUP_CONFLICT = 21

PBF_ERR_NAMES: Dict[int, str] = {
    0: "PBF_OK",
    1: "PBF_SOURCE",
    2: "PBF_NOFACE",
    3: "PBF_QUALITY",
    4: "PBF_DUP",
    5: "PBF_FULL",
    6: "PBF_MODEL",
    7: "PBF_SAVE",
    8: "PBF_CHANGED",
    9: "PBF_BUSY",
    10: "PBF_Q_BLUR",
    11: "PBF_Q_POSE",
    12: "PBF_Q_EYE",
    13: "PBF_Q_LM",
    14: "PBF_Q_VERIFY",
    15: "PBF_Q_SMALL",
    16: "PBF_Q_CROP",
    17: "PBF_WRONG_VIP",
    18: "PBF_NO_SLOT",
    19: "PBF_UNTRUSTED",
    20: "PBF_MULTI_FACE",
    21: "PBF_DUP_CONFLICT",
    0xF0: "STALL_FACE",
    0xF1: "STALL_LOADER",
    0xF2: "STALL_LIVEPHOTO",
    0xF3: "STALL_HDA1",
    0xF4: "STALL_PB_DECODE",
    0xF5: "STALL_CORE2",
}

PBJ_STAGE_NAMES: Dict[int, str] = {
    0: "PBJ_IDLE",
    1: "PBJ_LOAD",
    2: "PBJ_QUEUE",
    3: "PBJ_RUN",
    4: "PBJ_READY",
    5: "PBJ_COMMIT",
    6: "PBJ_WRITING",
    7: "PBJ_REPLY",
    8: "PBJ_ABORT",
}

PBF_MODEL_SUBCODE_NAMES: Dict[int, str] = {
    0: "NONE",
    1: "NO_CTX (!hub||!ctx)",
    2: "WS_LOCK_BUSY",
    3: "READER_LEASE_FAIL",
    4: "GAL_V2_NOT_LOADED",
    5: "LOADER_NOT_IDLE",
    6: "QUEUE_MASK_PENDING",
    7: "FACENP_MISSING_OR_BAD",
    8: "FACE_A1A_MISSING",
    9: "FACE_LAND5_MISSING",
    10: "MODELS_LOADING",
    11: "BACKEND_NOT_NEUPRO_XL",
    12: "SLOT3_ARENA_UNAVAIL",
    13: "FACENP_INFER_FAIL",
    14: "EMBED_DIM_MISMATCH",
    15: "A1A_INFER_FAIL",
    17: "PBJ_LOAD_PAIR_RECOVER_FAIL (人脸库配对恢复失败)",
    18: "PBJ_LOAD_MOD_NOT_READY (人脸模块未就绪)",
    19: "PBJ_LOAD_VAULT_FAIL (人脸保险库载入失败)",
    20: "PBJ_LOAD_USER_CANCEL (用户取消)",
}

PBF_SAVE_SUBCODE_NAMES: Dict[int, str] = {
    21: "SAVE_VAULT_UNLOADED (人脸保险库未加载)",
    22: "SAVE_GAL_CRC (人脸库 GalleryV2 CRC 校验失败)",
    23: "SAVE_VAULT_CRC (人脸保险库 Vault CRC 校验失败)",
    24: "SAVE_VALID_MISMATCH (Gallery/Vault 人物槽有效位不一致)",
    25: "SAVE_ASSET_GAL_BAD (保存阶段人脸库异常)",
    26: "SAVE_COMMIT_IO_FAIL (写卡或双文件原子改名失败)",
}

DET_SUB_REASON_NAMES: Dict[int, str] = {
    0: "NONE",
    1: "NPU700_MULTI (NPU 700 检出多张人脸)",
    2: "CPU_HAAR_NO_LATCH (无有效 NPU 锁存, CPU Haar 检出多脸)",
    3: "INTRUSION_OUTER (外围闯入第二张大脸)",
    4: "STRICT_PRECHECK (严格单脸预检拦截)",
    5: "ALBUM_MULTI (相册多脸)",
    6: "DECODE_FAIL (JPEG/HEIF 解码失败)",
    7: "ZERO_FACES (未检出人脸)",
}

# CARD TLV bitmasks (z8_diag_d1.h)
CARD_DIR_FWEXT = 1 << 0
CARD_DIR_FENESTRA = 1 << 1
CARD_DIR_DOUBLE_FW = 1 << 2
CARD_DIR_DCIM_FW = 1 << 3
CARD_DIR_DIAG = 1 << 4

CARD_DIR_BITS: List[Tuple[int, str]] = [
    (CARD_DIR_FWEXT, "FWEXT"),
    (CARD_DIR_FENESTRA, "FENESTRA"),
    (CARD_DIR_DOUBLE_FW, "FWEXT\\FWEXT"),
    (CARD_DIR_DCIM_FW, "DCIM\\FWEXT"),
    (CARD_DIR_DIAG, "FWEXT\\DIAG"),
]

CARD_MIS_BITS: List[Tuple[int, str]] = [
    (1 << 0, "FACENP.BIN"),
    (1 << 1, "LAND5MDL.BIN"),
    (1 << 2, "PCNNP744.BIN"),
    (1 << 3, "SAFE.FLAG"),
]

CARD_FILE_BITS: List[Tuple[int, str]] = [
    (1 << 0, "FACENP.BIN"),
    (1 << 1, "FACEMDL_A1A.BIN"),
    (1 << 2, "FACEA1A.BIN"),
    (1 << 3, "LAND5MDL.BIN"),
    (1 << 4, "PCNNP700.BIN"),
    (1 << 5, "PCNNP744.BIN"),
    (1 << 6, "PCNNP74R.BIN"),
    (1 << 7, "PCNNP740.BIN"),
    (1 << 8, "PCNNP750.BIN"),
    (1 << 9, "PCNNP754.BIN"),
    (1 << 10, "BIRDNP.BIN"),
    (1 << 11, "BODYNP.BIN"),
    (1 << 12, "FACEGAL2.BIN"),
    (1 << 13, "FVAULT2.BIN"),
    (1 << 14, "SAFE.FLAG"),
    (1 << 15, "NO_HEAL.REQ"),
    (1 << 16, "SLTCARD*.CFG"),
    (1 << 17, "FACECFG*.CFG"),
    (1 << 18, "AFOPT*.CFG"),
    (1 << 19, "FACETHM.BIN"),
]

CARD_F_FACENP = 1 << 0
CARD_F_FACEMDL_A1A = 1 << 1
CARD_F_FACEA1A = 1 << 2
CARD_F_LAND5MDL = 1 << 3
CARD_FACE_ANY_MASK = CARD_F_FACENP | CARD_F_FACEMDL_A1A | CARD_F_FACEA1A | CARD_F_LAND5MDL

# Breadcrumb lanes & stages (z8_diag_d1.h)
LANE_NAMES: List[str] = [
    "CPU2_WORKER",
    "FACE_CPU1",
    "AI_LOADER",
    "LIVEPHOTO",
    "HDA1",
    "PB_DECODE",
]

C2_WORKER_STAGE_NAMES: Dict[int, str] = {
    0: "IDLE",
    1: "BOOT_PROBE",
    2: "FACE_START",
    3: "LOADER",
    4: "C64",
    5: "DIAG_IO",
    6: "FACEGAL",
    7: "XM6_DIAG",
}

PB_DECODE_STAGE_NAMES: Dict[int, str] = {
    0: "IDLE",
    1: "SHOOT_DIRECT_DECODE",
    2: "ALBUM_DECODE",
}

LAST_OP_NAMES: Dict[int, str] = {
    0: "NONE",
    1: "FACE_START",
    2: "RELOAD_FACE",
    3: "XM6_DIAG",
    4: "C64_SYNC",
}

FOCUS_MODE_NAMES: Dict[int, str] = {
    0: "MF",
    1: "AF-S",
    2: "AF-C",
}

SLOT_NAMES: List[str] = [
    "Slot0:BIRD744",
    "Slot1:FACENP",
    "Slot2:FACE_A1A",
    "Slot3:FACE_LAND5",
    "Slot4:AIRPLANE754",
    "Slot5:PEOPLE700",
    "Slot6:ANIMAL740",
    "Slot7:VEHICLE750",
    "Slot8:BIRDNP(Slot3)",
]

SLOT_STATE_EMPTY = 0
SLOT_STATE_STAGING = 1
SLOT_STATE_WAITING_QUIESCE = 2
SLOT_STATE_COMMITTED = 3
SLOT_STATE_ROLLING_BACK = 4
SLOT_STATE_ROLLED_BACK = 5
SLOT_STATE_ERROR = 6

SLOT_STATE_NAMES: Dict[int, str] = {
    0: "EMPTY",
    1: "STAGING",
    2: "WAITING_QUIESCE",
    3: "COMMITTED",
    4: "ROLLING_BACK",
    5: "ROLLED_BACK",
    6: "ERROR",
}

LDR_IDLE = 0
LDR_WAIT_QUIESCE_ROLLBACK = 4

LOADER_STATE_NAMES: Dict[int, str] = {
    0: "IDLE",
    1: "OPENING",
    2: "STREAMING",
    3: "WAIT_QUIESCE_COMMIT",
    4: "WAIT_QUIESCE_ROLLBACK",
    5: "WAIT_QUIESCE_L744",
    6: "STREAMING_L744_WRITE",
}

AI_ERR_OPEN_FAIL = 3

AI_ERR_NAMES: Dict[int, str] = {
    0: "OK",
    1: "BAD_ARG",
    2: "BUSY",
    3: "OPEN_FAIL",
    4: "READ_FAIL",
    5: "BAD_MANIFEST",
    6: "BAD_MAGIC",
    7: "SIZE_MISMATCH",
    8: "CRC_MISMATCH",
    9: "STAGING_UNAVAIL",
    10: "TARGET_UNAVAIL",
    11: "BOUNCE_UNALIGNED",
    12: "HEAP_LIMIT",
    13: "ROM_VERIFY_FAIL",
    14: "QUIESCE_ABORT",
    15: "NO_MEM",
}

ROUTE_REASON_NAMES: Dict[int, str] = {
    0: "OK_NEUPRO_XL",
    1: "FALLBACK_MODE",
    2: "FALLBACK_VIDEO (c2_state!=2)",
    3: "FALLBACK_C2_FW",
    4: "FALLBACK_C2_BUSY",
    5: "FALLBACK_NO_MODEL (Slot3非Z8NP)",
    6: "FALLBACK_BREAKER (熔断/隔离)",
    7: "DISABLED_SAFE",
}

FACE_BACKEND_NAMES: Dict[int, str] = {
    0: "NONE",
    1: "CPU1_A1A",
    2: "NEUPRO_XL",
}

CARD_CLASS_NAMES: Dict[int, str] = {
    0: "UNPROBED",
    1: "HAS_FWEXT",
    2: "MOUNTED_NO_FWEXT",
    3: "ABSENT",
    4: "PENDING",
    5: "UNCERTAIN",
}

BYPASS_REASON_NAMES: Dict[int, str] = {
    0: "NONE",
    1: "NO_CARD",
    2: "SAFE_FLAG",
}

SUBJ_DETECT_NAMES: Dict[int, str] = {
    0: "OFF",
    1: "AUTO",
    2: "PEOPLE",
    3: "ANIMAL",
    4: "VEHICLE",
    5: "BIRD",
    6: "AIRPLANE",
}

C2_STATE_NAMES: Dict[int, str] = {
    0: "OFF",
    1: "TRANSITION",
    2: "RUNNING",
}

C64_STATUS_NAMES: Dict[int, str] = {
    0: "IDLE",
    1: "LOADING",
    2: "READY",
    3: "EMPTY",
    4: "ERR",
    5: "DISABLED",
}

ENABLED_MASK_BITS: List[Tuple[int, str]] = [
    (1 << 0, "LivePhoto"),
    (1 << 1, "FilmSim"),
    (1 << 2, "LUT"),
    (1 << 3, "C64"),
    (1 << 4, "Portrait"),
    (1 << 5, "SQ"),
    (1 << 6, "FacePrio"),
    (1 << 7, "SubjPolicy"),
    (1 << 8, "AF_B1"),
]

P0_GATE_SUB_NAMES: Dict[int, str] = {
    0: "OK",
    1: "BAD_ROI",
    2: "ZERO_DET",
    3: "MULTI_DET",
    4: "DET_BOUNDS",
    5: "DET_TOO_SMALL",
    6: "DET_TOO_LARGE",
    7: "DET_OFF_CENTER",
    8: "BLUR",
    9: "LM_MISSING",
    10: "LM_OUTSIDE_BOX",
    11: "LM_ANATOMY",
    12: "LM_IOD_SMALL",
    13: "LM_IOD_LARGE",
    14: "POSE_ROLL",
    15: "POSE_YAW",
    16: "POSE_MOUTH_YAW",
    17: "EYE_DETAIL",
    18: "FLIP_ERR",
    19: "VERIFY_FAIL",
}

P0_PB_STATE_NAMES: Dict[int, str] = {
    0: "IDLE",
    1: "DECODING",
    2: "AWAIT_CONFIRM",
    3: "SAVING",
    4: "DONE",
    5: "ERR",
}

HDA_ERR_NAMES: Dict[int, str] = {
    0: "NONE",
    1: "POOL_OOM",
    2: "BACKPRESSURE",
    3: "SNAPSHOT",
    4: "COPY",
    5: "NO_JPEG",
    6: "GRADE_FAIL",
    7: "XM6_HUNG",
    8: "HW_JPEG",
    9: "DCF_TIMEOUT",
    10: "SPLICE",
    11: "FILE_IO",
    12: "RENAME",
    13: "SUSPENDED",
    14: "RECOVERY",
    15: "IDENTITY",
    16: "IDENTITY_RETRY",
    17: "HW_JDEC",
}

SQ_MODE_NAMES: Dict[int, str] = {
    0: "OFF",
    1: "SLOW_24P",
    2: "SLOW_25P",
    3: "SLOW_30P",
    4: "SLOW_50P",
    5: "SLOW_60P",
    6: "FAST_2X",
    7: "FAST_4X",
    8: "FAST_8X",
    9: "FAST_12X",
    10: "FAST_24X",
    11: "FAST_30X",
}

FX_EVENT_NAMES: Dict[int, str] = {
    1: "JPEG_MAIN_ENTER",
    2: "JPEG_QUEUE_WAIT",
    3: "JPEG_GRADE_START",
    4: "JPEG_GRADE_DONE",
    5: "JPEG_ENCODE_START",
    6: "JPEG_ENCODE_DONE",
    7: "JPEG_FALLBACK",
    8: "JPEG_YIELD",
    9: "PREVIEW_ROUTE_SWITCH",
    10: "PREVIEW_CAPTURE_ABORT",
    11: "PREVIEW_POWER_OFF",
    12: "PACK_FAULT",
    13: "PACK_STOP",
    14: "STALL",
    15: "SMP_QUARANTINE",
    16: "POOL_SUSPEND",
    17: "POOL_RESUME",
    18: "XM6_SUBMIT",
    19: "XM6_TIMEOUT",
    20: "XM6_SPACER",
    21: "NEON_SENTINEL_FAIL",
    22: "POWER_CANCEL",
    23: "L0_WYSIWYG",
    24: "BOOT",
    25: "PV_TEAR_GUARD",
}

PV_ANOM_KIND_NAMES: Dict[int, str] = {
    0: "NONE",
    1: "STOCK_SCAN_WRAP (C0 6槽DMA环追尾覆盖正在扫屏的DISP_CACHE_DESC)",
    2: "MID_VSYNC_FLIP (同一VSync周期内Layer0双翻页造成上下半屏不同步)",
    3: "ISP_GAP_40MS (APPLV入队调度停顿>=40ms, 触发120Hz环回与预览果冻跳帧)",
    4: "L0_COPY_TEAR (Layer0 16带源拷贝首尾校验捕获撕裂并丢弃)",
    5: "L0_LAG0_TEAR (Layer0 lag=0出帧二次抽检捕获覆盖并丢弃)",
    6: "LP_POOL_WRAP (LivePhoto P0TP检测到Pool0推进>=5帧环回并丢弃)",
    7: "LP_ROW_TEAR (LivePhoto 16行哈希捕获DMA撕裂并丢弃)",
}

PV_C2_MODEL_NAMES: Dict[int, str] = {
    0: "NONE",
    1: "M1U384",
    2: "M1U480",
    3: "EXT_MODEL_3",
}

FX_HB_SLOT_NAMES: List[str] = [
    "JPEG_LANE0",
    "JPEG_LANE1",
    "JPEG_HELPER1",
    "JPEG_HELPER2",
    "REAR_STEP",
    "REAR_HELPER1",
    "REAR_HELPER2",
    "WORKER",
]

FX_STAGE_NAMES: Dict[int, str] = {
    0: "IDLE",
    1: "JPEG_QUEUE_WAIT",
    2: "JPEG_SMP_DISPATCH",
    3: "JPEG_GRADE",
    4: "JPEG_SMP_JOIN",
    5: "JPEG_CACHE_MAINT",
    6: "JPEG_ENCODE_STAGED",
    7: "JPEG_ENCODE_STOCK",
    8: "JPEG_XM6",
    9: "REAR_COPY",
    10: "REAR_GRADE",
    11: "REAR_JOIN",
    12: "WORKER_CARD_IO",
    13: "WORKER_STEP",
    14: "REAR_HDF_GRAIN",
    15: "POOL_SUSPEND",
}

RG45_OWNER_NAMES: List[str] = [
    "CPU1_BIRD",
    "CPU1_FACE",
    "CPU1_ENROLL",
    "CPU2_ALBUM",
    "C2_DISPATCH",
    "C2_PROBE",
    "C2_M1",
    "CPU1_OWNED",
]

BHAF_FSM_NAMES: Dict[int, str] = {
    0: "SEARCH",
    1: "ACQUIRE",
    2: "TRACK_BODY",
    3: "TRACK_HEAD",
    4: "TRACK_EYE",
    5: "OCCL_HOLD",
    6: "LOCAL_RESEARCH",
}

AFDM_C2_MODEL_NAMES: Dict[int, str] = {
    0: "NONE",
    1: "M1U384/480",
    2: "BIRD_C2",
    3: "FACE_C2",
    4: "ANI_C2",
}

AFDM_HANDOFF_OWNER_NAMES: Dict[int, str] = {
    0: "IDLE",
    1: "STOCK_ASYNC",
    2: "ACTIVE_WORKER",
}

AFDM_M1_LERR_NAMES: Dict[int, str] = {
    0: "OK",
    1: "SAFE_FLAG",
    2: "ABSENT",
    3: "BAD_POOL",
    4: "NO_BOUNCE",
    5: "READ_IO",
    6: "BAD_HDR",
    7: "HDR_CRC",
    8: "PAYLOAD_CRC",
    9: "REG_MAGIC",
    10: "IOMMU",
    11: "DIAG_OFF",
    12: "BAD_REQ",
    13: "BAD_IMG_IOMMU",
    14: "BAD_RESP",
    15: "BUSY_SKIP",
    16: "STALE_SEQ",
    17: "MODE_MISMATCH",
    18: "RESTORE_FAIL",
}

AFDM_ROUTEB_STATE_NAMES: Dict[int, str] = {
    0: "NONE",
    1: "COMMITTED",
    2: "REJECTED",
    3: "SKIPPED",
}

AFDM_AC2Z_TRIG_NAMES: Dict[int, str] = {
    0: "NONE",
    1: "PATROL_1X",
    2: "NO_EYE_ZOOM",
    3: "TINY_HEAD",
    4: "COAST_RESCUE",
}

AFDM_PRESENT_BITS: List[Tuple[int, str]] = [
    (1 << 0, "ASY1"),
    (1 << 1, "M1B1"),
    (1 << 2, "AHD1"),
    (1 << 3, "FC2Z"),
    (1 << 4, "AC2Z"),
    (1 << 5, "ZRB1"),
]

AFST_PRESENT_BITS: List[Tuple[int, str]] = [
    (1 << 0, "ZSP1"),
    (1 << 1, "CVT1"),
    (1 << 2, "B1L4"),
    (1 << 3, "OSB1"),
    (1 << 4, "PLN1"),
]

AFST_POLICY_PROFILE_NAMES: Dict[int, str] = {
    0: "STOCK",
    1: "BIRD_ANIMAL",
    2: "PEOPLE",
    3: "VEHICLE",
    4: "FOREGROUND",
}

AFST_PLN_REF_KIND_NAMES: Dict[int, str] = {
    0: "NONE",
    1: "NOSE",
    2: "WHOLE",
}

AFST_CVT_SUBJ_NAMES: Dict[int, str] = {
    0: "OFF",
    1: "AUTO",
    2: "PEOPLE",
    3: "ANIMAL",
    4: "VEHICLE",
    5: "BIRDS",
    6: "AIRPLANES",
    7: "TRAINS",
}

TLV_WHITELIST: Dict[int, str] = {
    0x314C5343: "CSL1",
    0x59425453: "STBY",
    0x31464E5A: "ZNF1",
    0x31484941: "AIH1",
    0x31454941: "AIE1",
    0x35344752: "RG45",
    0x4D52444C: "LDRM",
    0x31563243: "C2V1",
    0x334C3243: "C2L3",
    0x58553050: "P0UX",
    0x43443050: "P0DC",
    0x31424641: "AFB1",
    0x46414842: "BHAF",
    0x31414448: "HDA1",
    0x31545046: "FPT1",
    0x3151535A: "ZSQ1",
    # Phase 1.1 + Hang/Crash + Phase 2 TLVs
    0x44524143: "CARD",
    0x47464345: "ECFG",
    0x444F424E: "NBOD",
    0x43445242: "BRDC",
    0x53524350: "PCRS",
    0x50524850: "PHRP",
    0x52545650: "PVTR",
    0x4D444641: "AFDM",
    0x54534641: "AFST",
}

FORBIDDEN_PRIVACY_MARKERS: List[Tuple[bytes, str]] = [
    (b"Z8FG", "Forbidden Z8FaceGallery magic 'Z8FG'"),
    (b"ZFV1", "Forbidden Z8FaceVault magic 'ZFV1'"),
    (b"FACEGAL2", "Forbidden gallery signature 'FACEGAL2'"),
    (b"FVAULT2", "Forbidden vault signature 'FVAULT2'"),
]

# Struct formats (little-endian, exact natural alignment verified against C _Static_assert)
FMT_SESS = "<16I"  # 64 B
FMT_LAST_OP = "<16I"  # 64 B
FMT_ERR_HDR_PREFIX = (
    "<IHHII"        # 0x000..0x00F: magic, format_ver, hdr_bytes, total_bytes, payload_crc32
    "16sIIII"       # 0x010..0x02F: fw_ver, build_id, trigger_kind, err_slot_idx, save_req_seq
    "IIIIQII"       # 0x030..0x04F: boot_seq, boot_kind, prev_sess_state, warm_resumes, uptime_ms, eva_drops, evb_drops
    "HHIIIIIII"     # 0x050..0x06F: err_event_id, err_code, err_subcode, active_drive, preferred_drive, card_a_class, card_b_class, safe_bypass, bypass_reason
    "12I"           # 0x070..0x09F: enabled_mask..sq_mode
    "14IQ"          # 0x0A0..0x0DF: c2_state..card_change_seen, eva_head
    "QIII"          # 0x0E0..0x0F3: evb_head, evb_offset, evb_count, eva_offset
    "IIHBBIIII"     # 0x0F4..0x10F: eva_count, fx_offset, fx_rec_count, fx_hb_count, fx_wd_present, tlv_offset, tlv_bytes, tlv_count, reserved0
)
FMT_SLOT_SNAP = "<4I"  # 16 B
FMT_EVA = "<IIQHHHH10I"  # 64 B
FMT_EVB = "<IIQHHIHHI96s"  # 128 B
FMT_ENR_DETAIL = "<12I48s"  # 96 B
FMT_PBF_DIAG = "<IHH9h3H10BHI"  # 48 B
FMT_DET_SNAP = "<I6B3H16h"  # 48 B ('MFBX' Z8DiagDetSnap)
FMT_CARD_SLOT = "<BBBB5I"  # 24 B
FMT_ECFG_BODY = "<IIii8BII24BII"  # 64 B after 64 B fpf2 = 128 B total
FMT_NBOD = "<12I"  # 48 B
FMT_BRDC_ENTRY = "<IIQ"  # 16 B
FMT_FX_REC = "<QHH5I"  # 32 B
FMT_FX_HB = "<4I2Q"  # 32 B
FMT_FX_WD = "<4I2Q"  # 32 B
FMT_TLV_HDR = "<IHH"  # 8 B

assert struct.calcsize(FMT_SESS) == SESS_REC_BYTES
assert struct.calcsize(FMT_LAST_OP) == LAST_OP_BYTES
assert struct.calcsize(FMT_ERR_HDR_PREFIX) + 9 * struct.calcsize(FMT_SLOT_SNAP) == ERR_HDR_BYTES
assert struct.calcsize(FMT_EVA) == EVA_BYTES
assert struct.calcsize(FMT_EVB) == EVB_BYTES
assert struct.calcsize(FMT_ENR_DETAIL) == ENR_DETAIL_BYTES
assert struct.calcsize(FMT_PBF_DIAG) == PBF_DIAG_BYTES
assert struct.calcsize(FMT_DET_SNAP) == DET_SNAP_BYTES
assert struct.calcsize(FMT_CARD_SLOT) == 24
assert 64 + struct.calcsize(FMT_ECFG_BODY) == 128
assert struct.calcsize(FMT_NBOD) == 48
assert struct.calcsize(FMT_BRDC_ENTRY) == 16
assert struct.calcsize(FMT_FX_REC) == FX_REC_BYTES
assert struct.calcsize(FMT_FX_HB) == FX_HB_BYTES
assert struct.calcsize(FMT_FX_WD) == FX_WD_BYTES
assert struct.calcsize(FMT_TLV_HDR) == TLV_HDR_BYTES


# =============================================================================
# 2. Low-Level Helpers
# =============================================================================


def crc32_ieee(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def u32_to_ascii(val: int, fallback: str = "0000") -> str:
    raw = struct.pack("<I", val & 0xFFFFFFFF)
    if all(0x20 <= b <= 0x7E for b in raw):
        return raw.decode("ascii")
    return fallback


def s8(val: int) -> int:
    v = val & 0xFF
    return v - 0x100 if v >= 0x80 else v


def s16(val: int) -> int:
    v = val & 0xFFFF
    return v - 0x10000 if v >= 0x8000 else v


def normalize_drive(val: int) -> Optional[str]:
    if val in (1, ord("A"), ord("a")):
        return "A"
    if val in (2, ord("B"), ord("b")):
        return "B"
    return None


def drive_label(val: int) -> str:
    d = normalize_drive(val)
    if d == "A":
        return "A (CFexpress)"
    if d == "B":
        return "B (SD)"
    if val == 0:
        return "NONE/Auto"
    return f"0x{val:X}"


def af_area_label(mode: int) -> str:
    if mode == 0xFFFFFFFF:
        return "UNMAPPED/UNSET (0xFFFFFFFF)"
    if mode == 0x8011:
        return "0x8011 (Auto-Area AF / 真自动区域)"
    if mode == 0x8019:
        return "0x8019 (Wide-L / 注意: 非Auto-Area)"
    if mode == 0:
        return "0x0000 (Unset/Unknown)"
    return f"0x{mode:04X}"


def decode_mask_names(mask: int, table: List[Tuple[int, str]]) -> List[str]:
    return [name for bit, name in table if mask & bit]


def decode_enabled_mask(mask: int) -> List[str]:
    return decode_mask_names(mask, ENABLED_MASK_BITS)


def decode_c2_menu_word(w: int) -> Dict[str, Any]:
    c2_hd_modes = {0: "Off", 1: "Auto(All)", 2: "Birds", 3: "People", 4: "Auto480"}
    bird_mdls = {0: "Balanced_V4(744)", 1: "Radar(74R)"}
    mode = w & 0xF
    bmdl = (w >> 4) & 0xF
    return {
        "raw": w,
        "c2_hd_mode": mode,
        "c2_hd_mode_name": c2_hd_modes.get(mode, f"mode_{mode}"),
        "bird_model_mode": bmdl,
        "bird_model_name": bird_mdls.get(bmdl, f"mdl_{bmdl}"),
        "radar_fallback": bool(w & (1 << 8)),
        "radar_loaded": bool(w & (1 << 9)),
        "req_override": bool(w & (1 << 10)),
        "bird_reload_req": bool(w & (1 << 11)),
        "menu_epoch": (w >> 16) & 0xFF,
    }


def decode_c2_fw_fault_mb(val: int) -> Dict[str, Any]:
    return {
        "raw": val,
        "fw2_loaded": val & 0xFF,
        "loader_fault": (val >> 8) & 0xFF,
        "mb_idle": (val >> 16) & 0x1,
    }


def decode_latch_meta(meta: int) -> Dict[str, Any]:
    return {
        "raw": meta,
        "valid": bool(meta & Z8_P0_NPU_LATCH_VALID),
        "has_eyes": bool(meta & Z8_P0_NPU_LATCH_HAS_EYES),
        "has_head": bool(meta & Z8_P0_NPU_LATCH_HAS_HEAD),
        "missing_frames": (meta >> Z8_P0_NPU_LATCH_MISS_SH) & Z8_P0_NPU_LATCH_MISS_MASK,
        "gid": (meta >> Z8_P0_NPU_LATCH_GID_SH) & 0xFF,
    }


def decode_lane_stage_name(lane_idx: int, stage: int) -> str:
    if lane_idx == 0:
        return C2_WORKER_STAGE_NAMES.get(stage, f"C2STAGE_{stage}")
    if lane_idx == 1:
        return PBJ_STAGE_NAMES.get(stage, f"FACE_STG_{stage}")
    if lane_idx == 2:
        return LOADER_STATE_NAMES.get(stage, f"LDR_STG_{stage}")
    if lane_idx == 5:
        return PB_DECODE_STAGE_NAMES.get(stage, f"PB_STG_{stage}")
    return "IDLE" if stage == 0 else f"STAGE_{stage}"


def decode_pbf_subcode(err_code: int, subcode: int) -> Dict[str, Any]:
    sub_lo = subcode & 0xFF
    if err_code == PBF_MODEL:
        name = PBF_MODEL_SUBCODE_NAMES.get(sub_lo, f"SUB_{sub_lo}")
        extra: Dict[str, Any] = {}
        hi1 = (subcode >> 8) & 0xFF
        hi2 = (subcode >> 16) & 0xFF
        if sub_lo == 5 and hi1:
            extra["packed_loader_state"] = LOADER_STATE_NAMES.get(hi1, str(hi1))
        elif sub_lo == 6 and (subcode >> 8):
            extra["packed_qmask"] = f"0x{(subcode >> 8) & 0xFFFF:04X}"
        elif sub_lo == 7 and (hi1 or hi2):
            extra["facenp_pcs_bad"] = hi1
            extra["slot1_state"] = SLOT_STATE_NAMES.get(hi2, str(hi2))
        elif sub_lo == 8 and hi1:
            extra["slot2_state"] = SLOT_STATE_NAMES.get(hi1, str(hi1))
        elif sub_lo == 9 and hi1:
            extra["slot3_state"] = SLOT_STATE_NAMES.get(hi1, str(hi1))
        elif sub_lo == 11 and (hi1 or hi2):
            extra["packed_route_reason"] = hi1
            extra["packed_route_reason_name"] = ROUTE_REASON_NAMES.get(hi1, f"R{hi1}")
            extra["slot1_state"] = SLOT_STATE_NAMES.get(hi2, str(hi2))
        return {"raw": subcode, "sub_lo": sub_lo, "name": name, "extra": extra}
    if err_code == PBF_SAVE:
        name = PBF_SAVE_SUBCODE_NAMES.get(sub_lo, f"SAVE_SUB_{sub_lo}" if sub_lo else "NONE")
        extra = {}
        if sub_lo == 24 and ((subcode >> 8) & 0xFF):
            extra["mismatch_person_slot"] = (subcode >> 8) & 0xFF
        return {"raw": subcode, "sub_lo": sub_lo, "name": name, "extra": extra}
    if err_code in (PBF_MULTI_FACE, PBF_NOFACE, PBF_SOURCE):
        name = DET_SUB_REASON_NAMES.get(sub_lo, f"DET_SUB_{sub_lo}")
        return {"raw": subcode, "sub_lo": sub_lo, "name": name, "extra": {}}
    return {
        "raw": subcode,
        "sub_lo": sub_lo,
        "name": P0_GATE_SUB_NAMES.get(sub_lo, f"SUB_{sub_lo}") if sub_lo else "NONE",
        "extra": {},
    }


def cstr_from_bytes(buf: bytes) -> str:
    nul = buf.find(b"\x00")
    if nul >= 0:
        buf = buf[:nul]
    return buf.decode("ascii", errors="replace")


# =============================================================================
# 3. Parsers: SESS_0/1.BIN, LAST_OP.BIN, ERR_*.BIN, TLVs, FXCRASH.LOG
# =============================================================================


def parse_sess_bytes(data: bytes, path: Optional[str] = None) -> Dict[str, Any]:
    errors: List[str] = []
    if len(data) != SESS_REC_BYTES:
        errors.append(f"size={len(data)} != expected {SESS_REC_BYTES}")
    if len(data) < SESS_REC_BYTES:
        return {
            "path": path,
            "size": len(data),
            "valid": False,
            "crc_ok": False,
            "errors": errors,
        }
    vals = struct.unpack_from(FMT_SESS, data, 0)
    (
        magic,
        version,
        rec_seq,
        boot_seq,
        state,
        boot_kind,
        build_id,
        uptime_ms,
        warm_resumes,
        err_dumps,
        last_err_slot,
        _r0,
        _r1,
        _r2,
        _r3,
        stored_crc,
    ) = vals
    calc_crc = crc32_ieee(data[:0x3C])
    magic_ok = magic == MAGIC_ZSES
    ver_ok = version == SESS_VER
    crc_ok = calc_crc == stored_crc
    state_ok = state in (1, 2)
    if not magic_ok:
        errors.append(f"bad magic 0x{magic:08X} ('{u32_to_ascii(magic, '????')}')")
    if not ver_ok:
        errors.append(f"bad version {version}")
    if not crc_ok:
        errors.append(f"CRC32 mismatch: stored=0x{stored_crc:08X}, calc=0x{calc_crc:08X}")
    if not state_ok:
        errors.append(f"invalid session state {state}")
    if rec_seq == 0:
        errors.append("rec_seq == 0")

    valid = magic_ok and ver_ok and crc_ok and state_ok and rec_seq > 0 and len(data) == SESS_REC_BYTES
    return {
        "path": path,
        "size": len(data),
        "valid": valid,
        "crc_ok": crc_ok,
        "magic": u32_to_ascii(magic, f"0x{magic:08X}"),
        "version": version,
        "rec_seq": rec_seq,
        "boot_seq": boot_seq,
        "state": state,
        "state_name": SESS_STATE_NAMES.get(state, f"STATE_{state}"),
        "boot_kind": boot_kind,
        "boot_kind_name": BOOT_KIND_NAMES.get(boot_kind, f"KIND_{boot_kind}"),
        "build_id": f"0x{build_id:08X}",
        "uptime_ms": uptime_ms,
        "warm_resumes": warm_resumes,
        "err_dumps": err_dumps,
        "last_err_slot": None if last_err_slot == 0xFFFFFFFF else last_err_slot,
        "stored_crc32": f"0x{stored_crc:08X}",
        "calc_crc32": f"0x{calc_crc:08X}",
        "errors": errors,
    }


def parse_last_op_bytes(data: bytes, path: Optional[str] = None) -> Dict[str, Any]:
    errors: List[str] = []
    if len(data) != LAST_OP_BYTES:
        errors.append(f"size={len(data)} != expected {LAST_OP_BYTES}")
    if len(data) < LAST_OP_BYTES:
        return {
            "path": path,
            "size": len(data),
            "valid": False,
            "crc_ok": False,
            "present": False,
            "errors": errors,
        }
    vals = struct.unpack_from(FMT_LAST_OP, data, 0)
    (
        magic,
        version,
        boot_seq,
        op_id,
        stage,
        arg0,
        arg1,
        c2_state,
        loader_state,
        slot3_magic,
        uptime_ms,
        in_progress,
        _r0,
        _r1,
        _r2,
        stored_crc,
    ) = vals
    if magic == 0 and version == 0 and stored_crc == 0:
        return {
            "path": path,
            "size": len(data),
            "valid": False,
            "crc_ok": False,
            "present": False,
            "errors": [],
        }
    calc_crc = crc32_ieee(data[:0x3C])
    magic_ok = magic == MAGIC_ZLOP
    ver_ok = version == LAST_OP_VER
    crc_ok = calc_crc == stored_crc
    if not magic_ok:
        errors.append(f"bad magic 0x{magic:08X} ('{u32_to_ascii(magic, '????')}')")
    if not ver_ok:
        errors.append(f"bad version {version}")
    if not crc_ok:
        errors.append(f"CRC32 mismatch: stored=0x{stored_crc:08X}, calc=0x{calc_crc:08X}")
    valid = magic_ok and ver_ok and crc_ok and len(data) == LAST_OP_BYTES
    return {
        "path": path,
        "size": len(data),
        "valid": valid,
        "crc_ok": crc_ok,
        "present": True,
        "magic": u32_to_ascii(magic, f"0x{magic:08X}"),
        "version": version,
        "boot_seq": boot_seq,
        "op_id": op_id,
        "op_name": LAST_OP_NAMES.get(op_id, f"OP_{op_id}"),
        "stage": stage,
        "arg0": arg0,
        "arg1": arg1,
        "c2_state": c2_state,
        "c2_state_name": C2_STATE_NAMES.get(c2_state, f"C2_{c2_state}"),
        "loader_state": loader_state,
        "loader_state_name": LOADER_STATE_NAMES.get(loader_state, f"LDR_{loader_state}"),
        "slot3_magic": slot3_magic,
        "slot3_magic_ascii": u32_to_ascii(slot3_magic, "0000"),
        "uptime_ms": uptime_ms,
        "in_progress": in_progress,
        "stored_crc32": f"0x{stored_crc:08X}",
        "calc_crc32": f"0x{calc_crc:08X}",
        "errors": errors,
    }


def analyze_sessions(sessions: List[Dict[str, Any]]) -> Dict[str, Any]:
    valid_list = [s for s in sessions if s.get("valid")]
    valid_list.sort(key=lambda s: s["rec_seq"], reverse=True)
    active = valid_list[0] if valid_list else None
    older = valid_list[1] if len(valid_list) > 1 else None

    interpretation = "无有效会话文件 (首次使用、新卡或会话文件损坏)"
    abnormal_flag = False
    if active:
        st = active["state"]
        bk = active["boot_kind"]
        parts: List[str] = []
        if bk == 3:
            parts.append("本次开机检测到上次会话异常中断 (ZDG1为空且上次为OPEN: 死机/重启/拔电池/换卡)")
            abnormal_flag = True
        elif bk == 2:
            parts.append("本次开机为正常关机后的冷启动 (上次会话CLEAN)")
        elif bk == 1:
            parts.append("待机唤醒 (ZDG1保留, DRAM未清)")
        elif bk == 4:
            parts.append("本次开机为首次建档或新卡冷启动")

        if st == 1:
            parts.append("当前最新会话仍处于 OPEN 状态 (拔卡时未经过正常关机, 或发生异常中断/关机写卡超时)")
            abnormal_flag = True
        elif st == 2:
            parts.append("当前最新会话已标记 CLEAN (正常关机落盘完成)")
        interpretation = "；".join(parts)

    return {
        "records": sessions,
        "active": active,
        "older": older,
        "abnormal_detected": abnormal_flag,
        "interpretation": interpretation,
    }


def decode_pbf_diag(raw48: bytes) -> Dict[str, Any]:
    if len(raw48) < PBF_DIAG_BYTES:
        return {}
    vals = struct.unpack_from(FMT_PBF_DIAG, raw48, 0)
    (
        seq,
        sharp,
        iod_q8,
        yaw_q8,
        roll_q8,
        mouth_yaw_q8,
        ver_cl,
        ver_norm,
        v_le,
        v_re,
        v_no,
        v_lip,
        em_v_q8,
        nv_q8,
        mw_u_q8,
        fail_code,
        fail_stage,
        flip_err_q8,
        eye_detail,
        eye_std_min,
        mouth_std_min,
        face_std,
        mean_y,
        pos_cnt,
        src_detail,
        face_px,
        lm_pack,
    ) = vals
    return {
        "seq": seq,
        "sharp": sharp,
        "iod_px": round(iod_q8 / 256.0, 2),
        "iod_q8": iod_q8,
        "yaw_q8": yaw_q8,
        "roll_q8": roll_q8,
        "mouth_yaw_q8": mouth_yaw_q8,
        "ver_cl": ver_cl,
        "ver_norm": ver_norm,
        "v_le": v_le,
        "v_re": v_re,
        "v_no": v_no,
        "v_lip": v_lip,
        "em_v_q8": em_v_q8,
        "nv_q8": nv_q8,
        "mw_u_q8": mw_u_q8,
        "fail_code": fail_code,
        "fail_code_name": PBF_ERR_NAMES.get(fail_code, f"PBF_{fail_code}"),
        "fail_stage": fail_stage,
        "flip_err_q8": flip_err_q8,
        "eye_detail": eye_detail,
        "eye_std_min": eye_std_min,
        "mouth_std_min": mouth_std_min,
        "face_std": face_std,
        "mean_y": mean_y,
        "pos_cnt": pos_cnt,
        "src_detail": src_detail,
        "face_px": face_px,
        "lm_pack": f"0x{lm_pack:08X}",
    }


def decode_det_snap(raw48: bytes) -> Dict[str, Any]:
    """Decode 48-byte 'MFBX' Z8DiagDetSnap (Phase 1.1)."""
    vals = struct.unpack_from(FMT_DET_SNAP, raw48, 0)
    magic, sub_reason, npu_n, cpu_n, filtered_fp_n, orient, tier, img_w, img_h, flags = vals[:10]
    coords = vals[10:]
    latched = {"x": coords[0], "y": coords[1], "w": coords[2], "h": coords[3]}
    boxes = [
        {"x": coords[4 + i * 4], "y": coords[5 + i * 4], "w": coords[6 + i * 4], "h": coords[7 + i * 4]}
        for i in range(3)
    ]
    return {
        "magic": u32_to_ascii(magic, f"0x{magic:08X}"),
        "sub_reason": sub_reason,
        "sub_reason_name": DET_SUB_REASON_NAMES.get(sub_reason, f"DET_SUB_{sub_reason}"),
        "npu_n": npu_n,
        "cpu_n": cpu_n,
        "filtered_fp_n": filtered_fp_n,
        "orient": orient,
        "tier": tier,
        "img_w": img_w,
        "img_h": img_h,
        "flags": flags,
        "has_latch": bool(flags & 1),
        "from_direct": bool(flags & 2),
        "latched_box": latched,
        "boxes": boxes,
    }


def decode_enr_detail(raw96: bytes) -> Dict[str, Any]:
    (
        request_seq,
        err_code,
        subcode,
        loader_state,
        safe_rollback_latched,
        c2_state,
        slot3_magic,
        route_reason,
        extra0,
        extra1,
        extra2,
        extra3,
        pbf_diag_raw,
    ) = struct.unpack_from(FMT_ENR_DETAIL, raw96, 0)
    res: Dict[str, Any] = {
        "request_seq": request_seq,
        "err_code": err_code,
        "err_code_name": PBF_ERR_NAMES.get(err_code, f"ERR_{err_code}"),
        "subcode": decode_pbf_subcode(err_code, subcode),
        "loader_state": loader_state,
        "loader_state_name": LOADER_STATE_NAMES.get(loader_state, f"LDR_{loader_state}"),
        "safe_rollback_latched": safe_rollback_latched,
        "c2_state": c2_state,
        "c2_state_name": C2_STATE_NAMES.get(c2_state, f"C2_{c2_state}"),
        "slot3_magic": slot3_magic,
        "slot3_magic_ascii": u32_to_ascii(slot3_magic, "0000"),
        "route_reason": route_reason,
        "route_reason_name": ROUTE_REASON_NAMES.get(route_reason, f"R{route_reason}"),
        "extra0": extra0,
        "extra1": extra1,
        "extra2": decode_c2_fw_fault_mb(extra2),
        "extra3_quiesce_busy_waits": extra3,
    }

    # Check if pbf_diag[48] is overlaid with 'MFBX' Z8DiagDetSnap or classic Z8PbfDiag
    first_u32 = struct.unpack_from("<I", pbf_diag_raw, 0)[0]
    if first_u32 == MAGIC_MFBX:
        res["pbf_diag_kind"] = "MFBX"
        res["det_snap"] = decode_det_snap(pbf_diag_raw)
        res["pbf_diag"] = {}
    else:
        res["pbf_diag_kind"] = "Z8PbfDiag"
        res["pbf_diag"] = decode_pbf_diag(pbf_diag_raw)

    # Error-code-specific Phase 1.1 extra0/extra1 decoders across all 22 PBF_* codes
    if err_code == PBF_MULTI_FACE:
        res["multi_face"] = {
            "det_count": extra0,
            "latch_meta": decode_latch_meta(extra1),
        }
    elif err_code == PBF_Q_VERIFY and extra1:
        res["eye_verify"] = {
            "disp_pct": extra1 & 0xFF,
            "ratio_pct": (extra1 >> 8) & 0x3FF,
            "dmax_e": (extra1 >> 18) & 0x3FF,
        }
    elif err_code in (PBF_DUP, PBF_DUP_CONFLICT, PBF_WRONG_VIP) and (extra0 or extra1):
        fn_q15 = s16(extra1 & 0xFFFF)
        a1a_q15 = s16((extra1 >> 16) & 0xFFFF)
        res["dup_match"] = {
            "dup_person": extra0 & 0xFF,
            "meta_raw": extra0,
            "facenp_sim_q15": fn_q15,
            "facenp_sim": round(fn_q15 / 32768.0, 4),
            "a1a_sim_q15": a1a_q15,
            "a1a_sim": round(a1a_q15 / 32768.0, 4),
        }
    elif err_code == PBF_BUSY:
        # In pbf_page(): extra0 = view.count, extra1 = PBF_GET(p->job)
        # In z8_diag_on_pbf_origin(): extra0 = job, extra1 = screening
        job_stage = extra1 if extra1 in PBJ_STAGE_NAMES and extra1 != 0 else extra0
        res["busy_timeout"] = {
            "stuck_job_stage": job_stage,
            "stuck_job_name": PBJ_STAGE_NAMES.get(job_stage, f"PBJ_{job_stage}"),
            "extra0": extra0,
            "extra1": extra1,
        }
    return res


def decode_stall_evb_detail(ev_id: int, raw: bytes, dlen: int) -> Dict[str, Any]:
    """Decode EVB detail emitted by diag_check_stall() (32 B) or FXCRASH dump trigger (16 B)."""
    if dlen >= 32:
        idx, prog, aux_bc, l_stage, l_arg0, l_age_ms, c2_st, ldr_st = struct.unpack_from("<8I", raw, 0)
        lidx = (idx + 1) if idx < 5 else 0
        lane_name = LANE_NAMES[lidx] if lidx < len(LANE_NAMES) else f"LANE_{lidx}"
        return {
            "kind": "stall_tracker",
            "tracker_idx": idx,
            "subsystem": EVENT_NAMES.get(ev_id, f"STALL_{idx}"),
            "progress": prog,
            "aux_bc": f"0x{aux_bc:08X}",
            "lane": lane_name,
            "lane_stage": l_stage,
            "lane_stage_name": decode_lane_stage_name(lidx, l_stage),
            "lane_arg0": l_arg0,
            "lane_age_ms": l_age_ms,
            "c2_state": c2_st,
            "c2_state_name": C2_STATE_NAMES.get(c2_st, f"C2_{c2_st}"),
            "loader_state": ldr_st,
            "loader_state_name": LOADER_STATE_NAMES.get(ldr_st, f"LDR_{ldr_st}"),
        }
    if dlen >= 16:
        dumps, prev_d, stalled_slots, last_err = struct.unpack_from("<4I", raw, 0)
        return {
            "kind": "fxcrash_dump_delta",
            "dumps_written": dumps,
            "prev_dumps": prev_d,
            "stalled_slots_mask": stalled_slots,
            "stalled_slot_names": [FX_HB_SLOT_NAMES[i] for i in range(8) if stalled_slots & (1 << i)],
            "last_err": last_err,
        }
    return {}


def decode_pvtr_state_pack(pack: int) -> Dict[str, Any]:
    route = pack & 0xF
    route_name = "LCD" if route == 0 else ("EVF" if route == 3 else f"ROUTE_{route}")
    c2_fp = (pack >> 24) & 0xFF
    c2_model = c2_fp & 0x3
    fp_mode = (c2_fp >> 2) & 0x3
    return {
        "raw": f"0x{pack:08X}",
        "route": route,
        "route_name": route_name,
        "layer0_active": bool((pack >> 4) & 1),
        "lut_active": bool((pack >> 5) & 1),
        "livephoto_active": bool((pack >> 6) & 1),
        "isp_120hz": bool((pack >> 7) & 1),
        "hdf_level": (pack >> 8) & 0xFF,
        "grain_level": (pack >> 16) & 0xFF,
        "c2_active_model": c2_model,
        "c2_active_model_name": PV_C2_MODEL_NAMES.get(c2_model, f"MODEL_{c2_model}"),
        "fp_mode": fp_mode,
        "c2_ho_busy": bool((c2_fp >> 4) & 1),
        "c2_ho_defers_nonzero": bool((c2_fp >> 5) & 1),
        "fp_pool_lock_skips_nonzero": bool((c2_fp >> 6) & 1),
        "c2_tear_skips_nonzero": bool((c2_fp >> 7) & 1),
    }


def format_eva_summary(ev: Dict[str, Any]) -> str:
    eid = ev["id"]
    arg16 = ev["arg16"]
    a, b, c, d, e, f, g, h = (
        ev["a"], ev["b"], ev["c"], ev["d"], ev["e"], ev["f"], ev["g"], ev["h"]
    )
    if eid == EV_BOOT_SESSION:
        return (
            f"slot=SESS_{arg16} boot_kind={BOOT_KIND_NAMES.get(a, a)} "
            f"boot_seq={b} prev_state={SESS_STATE_NAMES.get(c, c)}"
        )
    if eid == EV_WARM_RESUME:
        return f"warm_resume_count={a}"
    if eid == EV_SHUTDOWN_CLEAN:
        return f"boot_seq={a} uptime_ms={b}"
    if eid == EV_CARD_CHANGE:
        return f"old={drive_label(a)} new={drive_label(b)} csl1_reason={c}"
    if eid == EV_TMP_RECOVERED:
        action = "renamed" if arg16 else "deleted"
        return f"action={action} slot_or_bytes={a} bytes={b}"
    if eid == EV_SYS_EVENT:
        return f"sys_ev={arg16} a=0x{a:X} b=0x{b:X} c=0x{c:X}"
    if eid == EV_ENR_START:
        src = (arg16 >> 8) & 0xFF
        tgt = arg16 & 0xFF
        return f"src={src} target={tgt} req_or_t={a} drv={drive_label(b)} subj={SUBJ_DETECT_NAMES.get(c, c)} warm={d}"
    if eid == EV_ENR_WAIT:
        # Handle both legacy unpacked (a=ldr,b=latch,c=rb,d=qwaits) and Phase 1.1 z8_diag_on_enr_wait packed form
        if (b >> 8) != 0 or (c >> 8) != 0 or (d > 0x10000 and u32_to_ascii(d, "") != ""):
            ldr_s = b & 0xFF
            lat = (b >> 8) & 0xFF
            c2_s = (b >> 16) & 0xFF
            r_s = (b >> 24) & 0xFF
            return (
                f"elapsed={arg16}ms req={a} ldr={LOADER_STATE_NAMES.get(ldr_s, ldr_s)} latch={lat} "
                f"c2={c2_s} R{r_s} S3={u32_to_ascii(d)} qmask=0x{e:X} rb_tot={f} qwaits={g}"
            )
        return (
            f"sec={arg16} ldr={LOADER_STATE_NAMES.get(a & 0xFF, a)} latch={b & 1} "
            f"rb_tot={c} qwaits={d} qmask=0x{e:X} slots=0x{f:X} c2={g} reason={h}"
        )
    if eid == EV_ENR_DETECT:
        return (
            f"dec_ms={arg16 & 0x7FFF} a=0x{a:X} b=0x{b:X} c=0x{c:X} "
            f"d=0x{d:08X} e=0x{e:08X} f=0x{f:08X} g=0x{g:08X}"
        )
    if eid == EV_LDR_ROLLBACK:
        return f"need_rb={arg16} standby={a & 0xFFFF} bypass={(a >> 16) & 1} slots=0x{b:X} rb_tot={c}"
    if eid == EV_LDR_COMMIT:
        sname = SLOT_NAMES[arg16] if arg16 < len(SLOT_NAMES) else f"Slot{arg16}"
        return f"{sname} bytes={a} crc=0x{b:08X} ms={c}"
    if eid == EV_LDR_ERR:
        sname = SLOT_NAMES[arg16] if arg16 < len(SLOT_NAMES) else f"Slot{arg16}"
        return f"{sname} err={AI_ERR_NAMES.get(a, a)} drv={drive_label(b)} aux=0x{c:X}"
    if eid == EV_C2_STATE:
        return f"{C2_STATE_NAMES.get(a, a)} -> {C2_STATE_NAMES.get(b, b)} flags=0x{c:X}"
    if eid == EV_HEAL_NEED_LV:
        return f"sub={arg16} c2={C2_STATE_NAMES.get(a, a)} ldr={LOADER_STATE_NAMES.get(b, b)} latch={c}"
    if eid == EV_HEAL_REQUEUE:
        return f"sub={arg16} drv={drive_label(a)} ldr={LOADER_STATE_NAMES.get(b, b)} qmask=0x{c:X}"
    if eid == EV_HEAL_CLEAR_LATCH:
        return f"sub={arg16} drv={drive_label(a)} rb_total={b}"
    if eid == EV_HEAL_SKIP_UNSAFE:
        why = "H6_ROLLBACK_ACTIVE" if arg16 == 1 else "REASON6_BREAKER_OR_QUAR"
        return f"why={why} a={a} b={b} c={c}"
    if eid == EV_HEAL_DISABLED:
        return f"NO_HEAL.REQ present on {drive_label(a)}"
    if eid == EV_HEAL_STBY_PAUSE:
        return f"standby paused loader={LOADER_STATE_NAMES.get(arg16, arg16)} slot={a} qmask=0x{b:X}"
    if eid == EV_HEAL_CARD_FALLBACK:
        return f"auto dual-card fallback {drive_label(a)} -> {drive_label(b)} cs_drive={c}"
    if eid == EV_HEAL_HAAR_FP:
        return f"NPU700 filtered Haar false-positive req={arg16} a={a} b={b} c={c}"
    if eid == EV_STALL_CPU2:
        return (
            f"PB watchdog saw CPU2 hung >=8s! stage={C2_WORKER_STAGE_NAMES.get(arg16, arg16)} "
            f"arg0={a} hung_ms={b} ldr={LOADER_STATE_NAMES.get(c, c)}"
        )
    if eid == EV_PREV_CRASH_BOOT:
        op_name = LAST_OP_NAMES.get(arg16, f"OP_{arg16}")
        in_prog = c & 1
        stg = (c >> 8) & 0xFFFF
        return (
            f"recovered previous OPEN boot_seq={a} uptime={b}ms "
            f"last_op={op_name} stage={stg} in_progress={in_prog}"
        )
    if eid in (
        EV_STALL_FACE, EV_STALL_LOADER, EV_STALL_LIVEPHOTO,
        EV_STALL_HDA1, EV_STALL_PB_DECODE, EV_STALL_CORE2,
    ):
        return f"zero progress stall: prog={a} aux_lo={b} aux_hi={c}"
    if eid in (EV_PV_SCAN_OVERLAP, EV_PV_L0_TEAR_DROP, EV_PV_LIVE_TORN):
        st = decode_pvtr_state_pack(c)
        anom = PV_ANOM_KIND_NAMES.get(arg16, f"ANOM_{arg16}").split(" ", 1)[0]
        return (
            f"cnt={a}->{b} anom={anom} route={st['route_name']} "
            f"120Hz={int(st['isp_120hz'])} L0={int(st['layer0_active'])} "
            f"LUT={int(st['lut_active'])} HDF={st['hdf_level']} Grain={st['grain_level']} "
            f"LP={int(st['livephoto_active'])} C2={st['c2_active_model_name']} "
            f"ho_busy={int(st['c2_ho_busy'])} fp={st['fp_mode']}"
        )
    if eid == EV_AF_DUAL_ERR:
        c2_mdl_name = AFDM_C2_MODEL_NAMES.get(arg16, f"MODEL_{arg16}")
        present_mask = c & 0xFF
        bundle_mismatch = (c >> 8) & 0xFF
        ac2z_err = (c >> 16) & 0xFF
        m1_load_err = (c >> 24) & 0xFF
        m1_err_name = AFDM_M1_LERR_NAMES.get(m1_load_err, str(m1_load_err))
        return (
            f"cnt={a}->{b} active_c2_model={arg16}({c2_mdl_name}) "
            f"present_mask=0x{present_mask:02X} bundle_mismatch=0x{bundle_mismatch:02X} "
            f"ac2z_err={ac2z_err} m1_load_err={m1_load_err}({m1_err_name})"
        )
    if eid == EV_MANUAL_EXPORT:
        return f"drv={drive_label(a)}"
    if eid in (
        EV_MOD_CFG_ERR,
        EV_MOD_C2L3_CHG,
        EV_MOD_RG45_CHG,
        EV_MOD_HDA1_ERR,
        EV_MOD_FXCRASH_CHG,
        EV_MOD_LLG2_ERR,
        EV_MOD_C64_CHG,
        EV_MOD_SQ_CHG,
    ):
        return f"prev=0x{a:08X} -> cur=0x{b:08X}"
    return f"arg16={arg16} a=0x{a:X} b=0x{b:X} c=0x{c:X}"


def _analyze_card_tlv(slots_decoded: List[Dict[str, Any]]) -> List[str]:
    """Generate human-meaningful card/folder placement warnings from physical A & B slots."""
    warnings: List[str] = []
    if len(slots_decoded) < 2:
        return warnings
    sa, sb = slots_decoded[0], slots_decoded[1]

    for s in (sa, sb):
        if not s["phys_present"]:
            continue
        lbl = f"{s['drive']} 卡"
        dm = s["dir_mask"]
        mm = s["misplaced_root_mask"]
        if dm & CARD_DIR_DOUBLE_FW:
            warnings.append(f"{lbl}发现套娃目录 {s['drive']}:\\FWEXT\\FWEXT (请将内层文件移到顶层 FWEXT\\)")
        if dm & CARD_DIR_DCIM_FW:
            warnings.append(f"{lbl}发现误放目录 {s['drive']}:\\DCIM\\FWEXT (正确路径为 {s['drive']}:\\FWEXT\\)")
        if mm:
            warnings.append(
                f"{lbl}根目录散放了模型/标志文件: {', '.join(s['misplaced_root_files'])} "
                f"(应放进 {s['drive']}:\\FWEXT\\)"
            )
        if (dm & CARD_DIR_FWEXT) and (dm & CARD_DIR_FENESTRA):
            warnings.append(
                f"{lbl}同时存在新旧目录 FWEXT ({len(s['fwext_files'])}项) 与 FENESTRA ({len(s['fenestra_files'])}项) 混放"
            )

    # Dual-card empty A:\FWEXT preempting B:\FWEXT models!
    if sa["phys_present"] and sb["phys_present"]:
        a_has_fw = bool(sa["dir_mask"] & CARD_DIR_FWEXT)
        a_face_bits = (sa["fwext_file_mask"] | sa["fenestra_file_mask"]) & CARD_FACE_ANY_MASK
        b_face_bits = (sb["fwext_file_mask"] | sb["fenestra_file_mask"]) & CARD_FACE_ANY_MASK
        if a_has_fw and a_face_bits == 0 and b_face_bits != 0:
            warnings.append(
                f"A 卡存在空/缺模型的 FWEXT 目录 (fwext_mask=0x{sa['fwext_file_mask']:X})，抢占了 B 卡的模型文件 "
                f"(B 卡含: {', '.join(sb['fwext_files'] or sb['fenestra_files'])})"
            )

    # Missing required face model files across all present cards
    combined_face = 0
    any_present = False
    for s in (sa, sb):
        if s["phys_present"]:
            any_present = True
            combined_face |= s["fwext_file_mask"] | s["fenestra_file_mask"]
    if any_present and combined_face != 0:
        missing = []
        if not (combined_face & CARD_F_FACENP):
            missing.append("FACENP.BIN")
        if not (combined_face & CARD_F_LAND5MDL):
            missing.append("LAND5MDL.BIN")
        if not (combined_face & (CARD_F_FACEMDL_A1A | CARD_F_FACEA1A)):
            missing.append("FACEMDL_A1A.BIN(或FACEA1A.BIN)")
        if missing:
            warnings.append(f"卡上缺少人脸注册必需模型文件: {', '.join(missing)}")

    return warnings


def decode_tlv_payload(
    tag_name: str, payload: bytes, flags: int, dump_uptime_ms: int = 0
) -> Dict[str, Any]:
    n = len(payload)
    out: Dict[str, Any] = {"len": n, "flags": flags, "scrubbed": bool(flags & 1)}

    def u32(off: int) -> int:
        return struct.unpack_from("<I", payload, off)[0] if off + 4 <= n else 0

    def i32(off: int) -> int:
        return struct.unpack_from("<i", payload, off)[0] if off + 4 <= n else 0

    def u64(off: int) -> int:
        return struct.unpack_from("<Q", payload, off)[0] if off + 8 <= n else 0

    def u8(off: int) -> int:
        return payload[off] if off < n else 0

    if tag_name == "CSL1" and n >= 72:
        out.update({
            "magic": u32_to_ascii(u32(0x00)),
            "drive": drive_label(u32(0x04)),
            "drive_raw": u32(0x04),
            "reason": u32(0x08),
            "probes": u32(0x0C),
            "code_a": f"0x{u32(0x20):08X}",
            "code_b": f"0x{u32(0x24):08X}",
            "rewrites": u32(0x38),
            "refused": u32(0x3C),
            "class_a": CARD_CLASS_NAMES.get(u32(0x40), str(u32(0x40))),
            "class_b": CARD_CLASS_NAMES.get(u32(0x44), str(u32(0x44))),
            "paths_mode": f"0x{u32(0x4C):08X}" if n >= 80 else "N/A",
        })
    elif tag_name == "STBY" and n >= 28:
        out.update({
            "standby_quiesce": u32(0x00),
            "wlm_inflight": u32(0x04),
            "pb_io_inflight": u32(0x08),
            "standby_epoch": u32(0x0C),
            "pb_mux_seq": u32(0x10),
            "drive_override": drive_label(u32(0x18)),
        })
    elif tag_name == "ZNF1" and n >= 112:
        out.update({
            "magic": u32_to_ascii(u32(0x00)),
            "boot_phase": u32(0x04),
            "safe_bypass": u32(0x08),
            "bypass_reason": BYPASS_REASON_NAMES.get(u32(0x0C), str(u32(0x0C))),
            "enabled_mask": f"0x{u32(0x10):03X}",
            "enabled_modules": decode_enabled_mask(u32(0x10)),
            "active_drive": drive_label(u32(0x14)),
            "preferred_drive": drive_label(u32(0x18)),
            "c64_limit": u32(0x1C),
            "c64_used_slots": u32(0x20),
            "c64_commits": u32(0x28),
            "c64_status": C64_STATUS_NAMES.get(u32(0x2C), str(u32(0x2C))),
            "portrait_on": u32(0x30),
            "save_dirty_mask": f"0x{u32(0x34):08X}",
            "cfg_saves_ok": u32(0x38),
            "cfg_saves_err": u32(0x3C),
            "card_change_seen": u32(0x48),
            "fp_mode": u32(0x64),
            "c2_menu_word": decode_c2_menu_word(u32(0x6C)),
        })
    elif tag_name == "AIH1" and n >= 0x340:
        slot_details = []
        for idx in range(4):
            base = 0x140 + idx * 0x60
            slot_details.append({
                "slot": SLOT_NAMES[idx],
                "state": SLOT_STATE_NAMES.get(u32(base + 0x04), str(u32(base + 0x04))),
                "state_raw": u32(base + 0x04),
                "last_err": AI_ERR_NAMES.get(u32(base + 0x0C), str(u32(base + 0x0C))),
                "last_err_raw": u32(base + 0x0C),
                "payload_bytes": u32(base + 0x2C),
                "computed_crc32": f"0x{u32(base + 0x3C):08X}",
                "commit_count": u32(base + 0x48),
                "rollback_count": u32(base + 0x4C),
                "rollback_pending": u32(base + 0x54),
            })
        out.update({
            "magic": u32_to_ascii(u32(0x00)),
            "loader_state": LOADER_STATE_NAMES.get(u32(0x08), str(u32(0x08))),
            "loader_state_raw": u32(0x08),
            "active_slot": u32(0x0C),
            "drive_letter": drive_label(u32(0x10)),
            "drive_letter_raw": u32(0x10),
            "quiesce_streak": u32(0x1C),
            "bytes_read": u32(0x24),
            "heap_used_bytes": u32(0x4C),
            "total_chunks_read": u32(0x54),
            "crc_rejects": u32(0x58),
            "size_rejects": u32(0x5C),
            "quiesce_busy_waits": u32(0x60),
            "commit_total": u32(0x64),
            "rollback_total": u32(0x68),
            "ipu_reboots": u32(0x6C),
            "last_err": AI_ERR_NAMES.get(u32(0x70), str(u32(0x70))),
            "safe_rollback_latched": u32(0x78),
            "router_last_backend": FACE_BACKEND_NAMES.get(u32(0x80), str(u32(0x80))),
            "router_last_reason": ROUTE_REASON_NAMES.get(u32(0x84), str(u32(0x84))),
            "router_last_reason_raw": u32(0x84),
            "router_core2_state": u32(0x8C),
            "router_breaker_tripped": u32(0xA4),
            "loader_queue_mask": f"0x{u32(0x124):04X}",
            "loader_queue_mask_raw": u32(0x124),
            "loader_queue_drive": drive_label(u32(0x128)),
            "loader_queue_drive_raw": u32(0x128),
            "cur_path": cstr_from_bytes(payload[0x300:0x340]),
            "slots": slot_details,
        })
    elif tag_name == "AIE1" and n >= 256:
        ext_slots = []
        for idx in range(4):
            base = 0x20 + idx * 0x38
            ext_slots.append({
                "slot": SLOT_NAMES[4 + idx],
                "model_id": u32(base + 0x04),
                "state": SLOT_STATE_NAMES.get(u32(base + 0x08), str(u32(base + 0x08))),
                "state_raw": u32(base + 0x08),
                "payload_bytes": u32(base + 0x20),
                "computed_crc32": f"0x{u32(base + 0x2C):08X}",
                "commit_count": u8(base + 0x34),
                "rollback_count": u8(base + 0x35),
                "rollback_pending": u8(base + 0x36),
                "last_err": AI_ERR_NAMES.get(u8(base + 0x37), str(u8(base + 0x37))),
            })
        out.update({
            "magic": u32_to_ascii(u32(0x00)),
            "committed_mask": f"0x{u32(0x18):02X}",
            "slots": ext_slots,
        })
    elif tag_name == "RG45" and n >= 256:
        active_owners = [RG45_OWNER_NAMES[i] for i in range(8) if u32(0x20 + i * 4) != 0]
        out.update({
            "magic": u32_to_ascii(u32(0x00)),
            "c2_quarantine_active": u32(0x08),
            "c2_quarantine_seq": u32(0x0C),
            "m1_quarantine_active": u32(0x14),
            "m1_model_epoch": u32(0x1C),
            "active_owners": active_owners,
            "loader_partial_write": u32(0xD0),
            "stale_cb_dropped": u32(0xD4),
            "stale_result_dropped": u32(0xD8),
            "quarantine_trips": u32(0xDC),
            "quarantine_clears": u32(0xE0),
            "lease_rejects": u32(0xE4),
            "ws_contentions": u32(0xE8),
            "c2_contentions": u32(0xEC),
            "loader_busy_aborts": u32(0xF0),
            "m1_inflight_seq": u32(0xF4),
            "c2_active_slot35_seq": u32(0xFC),
        })
    elif tag_name == "LDRM" and n >= 64:
        out.update({
            "active": u32(0x18),
            "slot_id": u32(0x1C),
            "file_bytes": u32(0x34),
            "payload_bytes": u32(0x38),
            "expected_crc32": f"0x{u32(0x24):08X}",
            "computed_crc32": f"0x{u32(0x28):08X}",
            "flags": f"0x{u32(0x30):08X}",
        })
    elif tag_name == "C2V1" and n >= 64:
        out.update({
            "magic": u32_to_ascii(u32(0x00)),
            "hook1_calls": u32(0x08),
            "hook1_start_core": u32(0x0C),
            "hook1_poweroff_core": u32(0x10),
            "hook1_busy_defers": u32(0x14),
            "hook2_video_frames": u32(0x18),
            "last_want_on": u32(0x30),
            "last_c2_state": u32(0x34),
            "last_cv_mode": u32(0x38),
            "last_vid_subj": u32(0x3C),
        })
    elif tag_name == "C2L3" and n >= 256:
        ho_state = u32(0xC4)
        out.update({
            "magic": u32_to_ascii(u32(0x00)),
            "active_model": u32(0x08),
            "cfg_model_sel": u32(0x0C),
            "active_bundle_magic": u32_to_ascii(u32(0x10)),
            "last_subj_mode": SUBJ_DETECT_NAMES.get(u32(0x18), str(u32(0x18))),
            "restore_state": u32(0x20),
            "restore_err": u32(0x24),
            "last_restore_reason": u32(0x28),
            "restore_inflight": u32(0x2C),
            "restore_pending": u32(0x30),
            "restore_attempts": u32(0x40),
            "restore_ok_cnt": u32(0x44),
            "restore_err_cnt": u32(0x48),
            "model_switch_cnt": u32(0x78),
            "standby_reset_cnt": u32(0xB0),
            "safe_restore_cnt": u32(0xB4),
            "handoff_state": ho_state,
            "handoff_owner": ho_state & 0x0F,
            "stock_waiting": bool(ho_state & 0x10),
            "tear_skips": u32(0xE0),
            "active_ticks_ok": u32(0xF4),
            "stock_coalesced": u32(0xF8),
            "handoff_defers": u32(0xFC),
        })
    elif tag_name == "P0UX" and n >= 256:
        out.update({
            "magic": u32_to_ascii(u32(0x00)),
            "ui_cmd_op": u32(0x0C),
            "target_person": i32(0x10),
            "source_mode": u32(0x14),
            "c1_strict_gate_reason": P0_GATE_SUB_NAMES.get(u32(0x48), str(u32(0x48))),
            "c1_cand_face_count": u32(0x4C),
            "c1_last_err": PBF_ERR_NAMES.get(u32(0x68), str(u32(0x68))),
            "c1_model_subcode": u32(0x70),
            "pb_state": P0_PB_STATE_NAMES.get(u32(0x84), str(u32(0x84))),
            "pb_face_count": u32(0x88),
            "pb_selected_face": u32(0x8C),
            "pb_last_err": PBF_ERR_NAMES.get(u32(0x94), str(u32(0x94))),
            "pb_det_box": {"x": i32(0x98), "y": i32(0x9C), "w": i32(0xA0), "h": i32(0xA4)},
            "pb_roi": {"w": u32(0xA8), "h": u32(0xAC)},
            "pb_sub_reason": P0_GATE_SUB_NAMES.get(u32(0xB4), str(u32(0xB4))),
        })
    elif tag_name == "P0DC" and n >= 256:
        stem = cstr_from_bytes(payload[0x70:0x90])
        lm = decode_latch_meta(u32(0xDC))
        fxy = u32(0xE0)
        fwh = u32(0xE4)
        out.update({
            "magic": u32_to_ascii(u32(0x00)),
            "arm_seq": u32(0x08),
            "arm_active": u32(0x0C),
            "open_req_seq": u32(0x40),
            "closed_req_seq": u32(0x44),
            "file_size": u64(0x58),
            "total_closed": u32(0x68),
            "open_flags": u32(0x6C),
            "dcf_path_stem": stem,
            "stem_match_cnt": u32(0xC8),
            "stem_wait_cnt": u32(0xCC),
            "npu_latch_req": u32(0xD8),
            "npu_latch_meta": lm,
            "npu_face_box": {
                "x": fxy & 0xFFFF,
                "y": (fxy >> 16) & 0xFFFF,
                "w": fwh & 0xFFFF,
                "h": (fwh >> 16) & 0xFFFF,
            },
            "dec_orient": u32(0xF0),
        })
    elif tag_name == "AFB1" and n >= 256:
        out.update({
            "magic": u32_to_ascii(u32(0x00)),
            "enabled": u32(0x08),
            "feature_mask": f"0x{u32(0x0C):02X}",
            "flags": f"0x{u32(0x10):02X}",
            "last_frame_id": u32(0x5C),
            "hook_calls": u32(0xA0),
            "part_tighten_hits": u32(0xB0),
            "depth_shrink_hits": u32(0xB4),
            "bias_cancel_hits": u32(0xB8),
            "coast_refresh_hits": u32(0xBC),
            "wave2_eye_hits": u32(0xC4),
            "wave2_twig_vetoes": u32(0xC8),
            "last_af_in_focus": u32(0xDC),
        })
    elif tag_name == "BHAF" and n >= 256:
        out.update({
            "magic": u32_to_ascii(u32(0x00)),
            "ctrl_flags": f"0x{u32(0x08):08X}",
            "active": u32(0x0C),
            "model_ready": u32(0x14),
            "last_err": u32(0x18),
            "last_subj_mode": SUBJ_DETECT_NAMES.get(u32(0x1C), str(u32(0x1C))),
            "last_af_on": u32(0x20),
            "worker_ticks": u32(0x80),
            "c2_submits": u32(0x8C),
            "c2_completes": u32(0x90),
            "c2_errors": u32(0x94),
            "c2_last_us": u32(0x98),
            "b1_rescue_hits": u32(0xA8),
            "fsm_state": BHAF_FSM_NAMES.get(u8(0xC0), str(u8(0xC0))),
            "last_infer_seq": u32(0xC8),
        })
    elif tag_name == "HDA1" and n >= 256:
        out.update({
            "magic": u32_to_ascii(u32(0x00)),
            "pool_slots_active": u32(0x14),
            "queue_depth": u32(0x28),
            "enqueued_total": u32(0x38),
            "completed_total": u32(0x3C),
            "committed_total": u32(0x40),
            "backpressure_drops": u32(0x44),
            "commit_errors": u32(0x4C),
            "playback_priority": u32(0x50),
            "xm6_hung_quarantines": u32(0x68),
            "hw_jpeg_errors": u32(0x74),
            "last_error": HDA_ERR_NAMES.get(u32(0x80), str(u32(0x80))),
            "last_error_raw": u32(0x80),
            "dcf_timeouts": u32(0x8C),
        })
    elif tag_name == "FPT1" and n >= 176:
        out.update({
            "magic": u32_to_ascii(u32(0x00)),
            "seq": u32(0x0C),
            "route_nfsp_jpg_only": u32(0x10),
            "route_hda_overflow": u32(0x1C),
            "nfsp_xm6_main_ok": u32(0x2C),
            "nfsp_arm_main_fb": u32(0x34),
            "nfsp_last_xm6_err": u32(0x3C),
            "nfsp_last_total_us": u32(0x50),
            "nfsp_max_total_us": u32(0x54),
            "hda_main_xm6_ok": u32(0x68),
            "hda_main_arm_fb": u32(0x70),
            "review_wait_count": u32(0x9C),
            "review_max_wait_us": u32(0xA4),
        })
    elif tag_name == "ZSQ1" and n >= 216:
        out.update({
            "magic": u32_to_ascii(u32(0x00)),
            "mode": SQ_MODE_NAMES.get(u32(0x04), str(u32(0x04))),
            "active_mode": SQ_MODE_NAMES.get(u32(0x10), str(u32(0x10))),
            "sessions": u32(0x20),
            "isp_seen": u32(0x2C),
            "isp_kept": u32(0x30),
            "isp_dropped": u32(0x34),
            "rec_lock_active": u32(0x80),
            "rec_orient_blocked": u32(0x88),
            "master_on": u32(0x90),
            "cached_cap_fps": u32(0xD4),
        })
    # =========================================================================
    # Phase 1.1 + Hang/Crash TLVs: CARD, ECFG, NBOD, BRDC, PCRS
    # =========================================================================
    elif tag_name == "CARD" and n >= 48:
        slots_dec = []
        for idx, drv in enumerate(("A", "B")):
            pres, root_m, dmask, mmask, fw_m, fen_m, raw_r, _r0, _r1 = struct.unpack_from(
                FMT_CARD_SLOT, payload, idx * 24
            )
            slots_dec.append({
                "drive": drv,
                "phys_present": bool(pres),
                "root_mounted": bool(root_m),
                "dir_mask": dmask,
                "dirs": decode_mask_names(dmask, CARD_DIR_BITS),
                "misplaced_root_mask": mmask,
                "misplaced_root_files": decode_mask_names(mmask, CARD_MIS_BITS),
                "fwext_file_mask": fw_m,
                "fwext_files": decode_mask_names(fw_m, CARD_FILE_BITS),
                "fenestra_file_mask": fen_m,
                "fenestra_files": decode_mask_names(fen_m, CARD_FILE_BITS),
                "raw_reg": f"0x{raw_r:08X}",
            })
        out.update({
            "slot_a": slots_dec[0],
            "slot_b": slots_dec[1],
            "slots": slots_dec,
            "warnings": _analyze_card_tlv(slots_dec),
        })
    elif tag_name == "ECFG" and n >= 128:
        # First 64 B: Z8FpF2State
        f2_magic, f2_bank, f2_a, f2_b, f2_c, f2_d, f2_sync, f2_heal = struct.unpack_from("<8I", payload, 0)
        (
            boot_cfg_loaded,
            fp_mode,
            fp_sim_thresh_q15,
            fp_margin_q15,
            fp_confirm_frames,
            fp_hold_frames,
            fp_blue_box_on,
            fp_sensitivity,
            fp_multi_vip_policy,
            fp_hotkey_btn,
            enroll_trigger_mode,
            auto_learn_on,
            af_pol_feat_mask,
            af_b1_feat_mask,
            af_master_on,
            af_preset,
            af_wave2_on,
            af_b1_enabled,
            fs_film_style,
            fs_hdf_level,
            fs_hdf_style,
            fs_zf_intensity,
            fs_zf_size,
            fs_apply_mode,
            fs_xm6_mode,
            fs_wysiwyg_preview,
            fs_raw_apply,
            fs_live_link,
            lut_master_on,
            lut_stage_mask,
            lp_requested,
            lp_mute,
            lp_pb_key,
            lp_storage_target,
            no_heal_req,
            _p0,
            _p1,
            _p2,
            person_count,
            active_models_mask,
        ) = struct.unpack_from(FMT_ECFG_BODY, payload, 64)
        out.update({
            "fpf2": {
                "valid": f2_magic == MAGIC_FPF2,
                "magic": u32_to_ascii(f2_magic, "0000"),
                "active_bank": f2_bank,
                "active_bank_name": "ABCD"[f2_bank] if f2_bank < 4 else str(f2_bank),
                "f2_btn_masks": {
                    "A": f"0x{f2_a:04X}",
                    "B": f"0x{f2_b:04X}",
                    "C": f"0x{f2_c:04X}",
                    "D": f"0x{f2_d:04X}",
                },
                "sync_count": f2_sync,
                "heal_count": f2_heal,
            },
            "boot_cfg_loaded": f"0x{boot_cfg_loaded:08X}",
            "boot_cfg_loaded_raw": boot_cfg_loaded,
            "face": {
                "fp_mode": fp_mode,
                "sim_thresh_q15": fp_sim_thresh_q15,
                "sim_thresh": round(fp_sim_thresh_q15 / 32768.0, 4),
                "margin_q15": fp_margin_q15,
                "margin": round(fp_margin_q15 / 32768.0, 4),
                "confirm_frames": fp_confirm_frames,
                "hold_frames": fp_hold_frames,
                "blue_box_on": bool(fp_blue_box_on),
                "sensitivity": fp_sensitivity,
                "multi_vip_policy": fp_multi_vip_policy,
                "hotkey_btn": fp_hotkey_btn,
                "enroll_trigger_mode": enroll_trigger_mode,
                "auto_learn_on": bool(auto_learn_on),
                "person_count": person_count,
            },
            "af": {
                "master_on": bool(af_master_on),
                "preset": af_preset,
                "pol_feat_mask": f"0x{af_pol_feat_mask:08X}",
                "b1_feat_mask": f"0x{af_b1_feat_mask:08X}",
                "wave2_on": bool(af_wave2_on),
                "b1_enabled": bool(af_b1_enabled),
            },
            "filmsim": {
                "film_style": fs_film_style,
                "hdf_level": fs_hdf_level,
                "hdf_style": fs_hdf_style,
                "zf_intensity": fs_zf_intensity,
                "zf_size": fs_zf_size,
                "apply_mode": fs_apply_mode,
                "xm6_mode": fs_xm6_mode,
                "wysiwyg_preview": bool(fs_wysiwyg_preview),
                "raw_apply": fs_raw_apply,
                "live_link": bool(fs_live_link),
            },
            "lut": {
                "master_on": bool(lut_master_on),
                "stage_mask": f"0x{lut_stage_mask:02X}",
            },
            "livephoto": {
                "requested": bool(lp_requested),
                "mute": bool(lp_mute),
                "pb_key": lp_pb_key,
                "storage_target": lp_storage_target,
            },
            "no_heal_req": bool(no_heal_req),
            "person_count": person_count,
            "active_models_mask": f"0x{active_models_mask:08X}",
            "active_models_mask_raw": active_models_mask,
        })
    elif tag_name == "NBOD" and n >= 48:
        (
            pv_sw,
            af_area_p,
            af_area_v,
            focus_m,
            subj_p,
            subj_v,
            pic_rev,
            c64_p,
            c64_v,
            af_infocus,
            usb_conn,
            stby_kept,
        ) = struct.unpack_from(FMT_NBOD, payload, 0)
        out.update({
            "photo_video_sw": pv_sw,
            "photo_video_name": "Video" if pv_sw else "Photo",
            "af_area_photo": af_area_p,
            "af_area_photo_name": af_area_label(af_area_p),
            "af_area_video": af_area_v,
            "af_area_video_name": af_area_label(af_area_v),
            "focus_mode": focus_m,
            "focus_mode_name": FOCUS_MODE_NAMES.get(focus_m, f"FOCUS_{focus_m}"),
            "subj_detect_photo": subj_p,
            "subj_detect_photo_name": SUBJ_DETECT_NAMES.get(subj_p, f"SUBJ_{subj_p}"),
            "subj_detect_video": subj_v,
            "subj_detect_video_name": SUBJ_DETECT_NAMES.get(subj_v, f"SUBJ_{subj_v}"),
            "picture_review": pic_rev,
            "c64_photo_pc": c64_p,
            "c64_video_pc": c64_v,
            "af_in_focus": bool(af_infocus),
            "usb_connected": bool(usb_conn),
            "standby_kept": bool(stby_kept),
        })
    elif tag_name == "BRDC" and n >= 96:
        lanes = []
        active_lanes = []
        for idx, lname in enumerate(LANE_NAMES):
            stg, arg0, ts_us = struct.unpack_from(FMT_BRDC_ENTRY, payload, idx * 16)
            ts_ms = ts_us // 1000
            age_ms = (dump_uptime_ms - ts_ms) if (ts_us > 0 and dump_uptime_ms >= ts_ms) else None
            entry = {
                "lane_id": idx,
                "lane": lname,
                "stage": stg,
                "stage_name": decode_lane_stage_name(idx, stg),
                "arg0": arg0,
                "ts_us": ts_us,
                "ts_ms": ts_ms,
                "age_ms": age_ms,
                "active": stg != 0,
            }
            lanes.append(entry)
            if stg != 0:
                active_lanes.append(entry)
        out.update({
            "lanes": lanes,
            "active_lanes": active_lanes,
        })
    elif tag_name == "PCRS" and n >= 128:
        prev_sess = parse_sess_bytes(payload[:64], path="PCRS:prev_sess")
        last_op = parse_last_op_bytes(payload[64:128], path="PCRS:last_op")
        out.update({
            "prev_sess": prev_sess,
            "last_op": last_op,
        })
    elif tag_name == "PHRP" and n >= 64:
        w = struct.unpack_from("<16I", payload, 0)
        gen_slot = w[15]
        out.update({
            "photo_replay_enabled": bool(w[0]),
            "photo_heap_ready": bool(w[1]),
            "photo_heap_oom": bool(w[2]),
            "snap_req_suspended": bool(w[3]),
            "trk_merged_total": w[4],
            "trk_gap_events": w[5],
            "mrk_shots_total": w[6],
            "mrk_flushed_total": w[7],
            "mrk_lost_total": w[8],
            "trk_lost_total": w[9],
            "e1_press_cnt": w[10],
            "e1_resize_cnt": w[11],
            "e1_open_cnt": w[12],
            "e1_paired_files": w[13],
            "e1_unpaired_opens": w[14],
            "shots_file_gen": (gen_slot >> 8) & 0xFFFFFF,
            "shots_active_slot": gen_slot & 0xFF,
        })
    elif tag_name == "PVTR" and n >= 128:
        magic = u32(0x00)
        ver, bsz = struct.unpack_from("<HH", payload, 0x04)
        max_ring_dist, nbufs_seen = struct.unpack_from("<HH", payload, 0x3C)
        tear_info = u32(0x4C)
        torn_masks = u32(0x70)
        state_pack = u32(0x74)
        anom_kind = u32(0x7C)
        t_route = (tear_info >> 24) & 0xF
        out.update({
            "valid": magic == 0x52545650 and ver == 1 and bsz == 128,
            "magic": u32_to_ascii(magic, f"0x{magic:08X}"),
            "version": ver,
            "bytes": bsz,
            "isp_frames_total": u32(0x08),
            "vsync_frames_total": u32(0x0C),
            "isp_last_dt_us": u32(0x10),
            "isp_min_dt_us": u32(0x14),
            "isp_max_dt_us": u32(0x18),
            "isp_120hz_frames": u32(0x1C),
            "isp_gap_25ms_cnt": u32(0x20),
            "isp_gap_40ms_cnt": u32(0x24),
            "vsync_last_dt_us": u32(0x28),
            "vsync_max_dt_us": u32(0x2C),
            "vsync_gap_25ms_cnt": u32(0x30),
            "stock_scan_wrap_cnt": u32(0x34),
            "disp_mid_vsync_flip_cnt": u32(0x38),
            "max_scan_ring_dist": max_ring_dist,
            "pool0_nbufs_seen": nbufs_seen,
            "l0_copy_tear_aborts": u32(0x40),
            "l0_lag0_tear_drops": u32(0x44),
            "l0_recycled_skips": u32(0x48),
            "l0_last_tear_info": {
                "raw": f"0x{tear_info:08X}",
                "row": tear_info & 0xFFFF,
                "band": (tear_info >> 16) & 0xFF,
                "route": t_route,
                "route_name": "LCD" if t_route == 0 else ("EVF" if t_route == 3 else f"ROUTE_{t_route}"),
                "plane": "UV" if ((tear_info >> 28) & 1) else "Y",
            },
            "l0_pool_lock_waits": u32(0x50),
            "l0_pool_lock_fails": u32(0x54),
            "l0_lcd_120_holds": u32(0x58),
            "l0_reverse_pushes": u32(0x5C),
            "l0_live_reuse_hits": u32(0x60),
            "lp_tap_frames": u32(0x64),
            "lp_pool_wrap_drops": u32(0x68),
            "lp_fr_torn_drops": u32(0x6C),
            "lp_last_torn_masks": {
                "raw": f"0x{torn_masks:08X}",
                "y_mask": f"0x{torn_masks & 0xFFFF:04X}",
                "uv_mask": f"0x{(torn_masks >> 16) & 0xFFFF:04X}",
            },
            "state": decode_pvtr_state_pack(state_pack),
            "last_anom_uptime_ms": u32(0x78),
            "last_anom_kind": anom_kind,
            "last_anom_kind_name": PV_ANOM_KIND_NAMES.get(anom_kind, f"ANOM_{anom_kind}"),
        })
    elif tag_name == "AFDM" and n >= 192:
        w = struct.unpack_from("<48I", payload, 0)
        present_mask = w[0]
        m1_pk = w[1]
        c2_pk = w[2]
        active_model = c2_pk & 0xFF
        ho_state = (c2_pk >> 8) & 0xFF
        ho_owner = ho_state & 0x0F
        zrb_veh_st = (c2_pk >> 16) & 0x0F
        zrb_ani_st = (c2_pk >> 20) & 0x0F
        zrb_err = (c2_pk >> 24) & 0xFF
        m1_load_err = m1_pk & 0xFF
        m1_last_err = (m1_pk >> 8) & 0xFF
        drop_pk = w[31]
        ppl_err_pk = w[35]
        ac2z_st = w[36]
        ac2z_trig = (ac2z_st >> 4) & 0x0F
        ac2z_zoom_q8 = w[45] & 0xFFFF
        fc2z_pk = w[47]
        fc2z_zoom_q8 = fc2z_pk & 0xFFFF
        out.update({
            "present_mask": present_mask,
            "present": decode_mask_names(present_mask, AFDM_PRESENT_BITS),
            "core2_coord": {
                "active_model": active_model,
                "active_model_name": AFDM_C2_MODEL_NAMES.get(active_model, f"MODEL_{active_model}"),
                "handoff_owner": ho_owner,
                "handoff_owner_name": AFDM_HANDOFF_OWNER_NAMES.get(ho_owner, f"OWNER_{ho_owner}"),
                "stock_waiting": bool(ho_state & 0x10),
                "active_30hz_ticks_ok": w[3],
                "stock_coalesced_pings": w[4],
                "handoff_defers": w[5],
                "m1_load_err": m1_load_err,
                "m1_load_err_name": AFDM_M1_LERR_NAMES.get(m1_load_err, f"LERR_{m1_load_err}"),
                "m1_last_err": m1_last_err,
                "m1_stage_req": (m1_pk >> 16) & 0x0F,
                "m1_slot29_done": bool((m1_pk >> 20) & 1),
                "m1_load_attempted": bool((m1_pk >> 21) & 1),
                "m1_active": bool((m1_pk >> 22) & 1),
                "m1_qdata_clobbered": bool((m1_pk >> 23) & 1),
                "m1_req_parse_flags": (m1_pk >> 24) & 0xFF,
                "route_b": {
                    "veh_state": zrb_veh_st,
                    "veh_state_name": AFDM_ROUTEB_STATE_NAMES.get(zrb_veh_st, f"RB_{zrb_veh_st}"),
                    "ani_state": zrb_ani_st,
                    "ani_state_name": AFDM_ROUTEB_STATE_NAMES.get(zrb_ani_st, f"RB_{zrb_ani_st}"),
                    "last_err": zrb_err,
                },
            },
            "auto_hd": {
                "frames_ok": w[6],
                "frames_err": w[7],
                "crop_us": w[8] & 0xFFFF,
                "infer_us": (w[8] >> 16) & 0xFFFF,
                "dec_us": w[9] & 0xFFFF,
                "e2e_us": (w[9] >> 16) & 0xFFFF,
                "stale_drops": w[10] & 0xFFFF,
                "tear_skips": (w[10] >> 16) & 0xFFFF,
                "ani_std": w[11] & 0xFF,
                "veh_std": (w[11] >> 8) & 0xFF,
                "spikes_gt20ms": (w[11] >> 16) & 0xFF,
                "l0_fallback_cnt": (w[11] >> 24) & 0xFF,
            },
            "birds_dual": {
                "real_nn_frames": w[12],
                "pred_hold_frames": w[13],
                "stale_drops": w[14],
                "eye_fallbacks": w[15],
                "strict_eye_vetoes": w[16],
                "subj_confirm_vetoes": w[17],
                "b1_real_nn_applied": w[18],
                "load_shed_skips": w[19],
                "c2_err_count": w[20],
                "ewma_total_us": w[21],
                "b1_last_meta": f"0x{w[22]:08X}",
                "b1_last_confs": {
                    "max_hb_conf": w[23] & 0xFFFF,
                    "c2_top_score": (w[23] >> 16) & 0xFFFF,
                },
            },
            "people_dual": {
                "b1_hook_calls": w[24],
                "fc2z_b1_entries": w[25],
                "fc2z_b1_mbox_valid": w[26],
                "fc2z_b1_subj_matched": w[27],
                "fc2z_b1_rescues": w[28],
                "fc2z_b1_eye_refines": w[29],
                "fc2z_b1_geom_rejects": w[30],
                "drops": {
                    "native_eye": drop_pk & 0xFF,
                    "non_human": (drop_pk >> 8) & 0xFF,
                    "age_drop": (drop_pk >> 16) & 0xFF,
                    "no_match": (drop_pk >> 24) & 0xFF,
                },
                "over_33ms_frames": w[32],
                "ewma_tick_us": w[33],
                "competing_strict_cnt": w[34],
                "c2_err_count": ppl_err_pk & 0xFFFF,
                "bundle_mismatch_flags": (ppl_err_pk >> 16) & 0xFFFF,
                "fc2z_live": {
                    "active": bool((fc2z_pk >> 16) & 1),
                    "zoom_q8": fc2z_zoom_q8,
                    "zoom_x": round(fc2z_zoom_q8 / 256.0, 2),
                    "face_count": (fc2z_pk >> 20) & 0x0F,
                },
            },
            "animal_dual": {
                "enabled": bool(ac2z_st & 1),
                "active": bool((ac2z_st >> 1) & 1),
                "bundle_ready": bool((ac2z_st >> 2) & 1),
                "restore_requested": bool((ac2z_st >> 3) & 1),
                "trigger": ac2z_trig,
                "trigger_name": AFDM_AC2Z_TRIG_NAMES.get(ac2z_trig, f"TRIG_{ac2z_trig}"),
                "animal_count": (ac2z_st >> 8) & 0x0F,
                "sw1_active": bool((ac2z_st >> 12) & 1),
                "miss_streak": (ac2z_st >> 16) & 0xFF,
                "last_err": (ac2z_st >> 24) & 0xFF,
                "s36_runs": w[37],
                "zoom_runs": w[38],
                "patrol_1x_runs": w[39],
                "slot31_publishes": w[40],
                "b1_eye_refines": w[41],
                "b1_rescues": w[42],
                "b1_geom_rejects": w[43],
                "crop_us": w[44] & 0xFFFF,
                "s36_us": (w[44] >> 16) & 0xFFFF,
                "zoom_q8": ac2z_zoom_q8,
                "zoom_x": round(ac2z_zoom_q8 / 256.0, 2),
                "eye_score": (w[45] >> 16) & 0xFFFF,
                "head_score": w[46] & 0xFFFF,
                "body_score": (w[46] >> 16) & 0xFFFF,
            },
        })
    elif tag_name == "AFST" and n >= 192:
        w = struct.unpack_from("<IIii44I", payload, 0)
        present_mask = w[0]
        zsp_ctrl = w[1]
        zsp_profile = (zsp_ctrl >> 1) & 0x07
        zsp_pd = w[4]
        zsp_byp = w[13]
        zsp_p4 = w[15]
        cvt_ctrl = w[20]
        cvt_subj = (cvt_ctrl >> 8) & 0xFF
        cvt_s1_d = w[25]
        cvt_s2_d = w[30]
        cvt_s1_th = w[32]
        cvt_s1_meta = w[33]
        cvt_s2_th = w[34]
        cvt_s2_meta = w[35]
        l4_wh = w[39]
        b1l4_pk = w[40]
        b1l4_fl = b1l4_pk & 0xFF
        osb_xy = w[43]
        bias_x_q8 = s16(osb_xy & 0xFFFF)
        bias_y_q8 = s16((osb_xy >> 16) & 0xFFFF)
        pln_pk = w[47]
        pln_ref_kind = pln_pk & 0xFF
        out.update({
            "present_mask": present_mask,
            "present": decode_mask_names(present_mask, AFST_PRESENT_BITS),
            "subject_policy": {
                "enabled": bool(zsp_ctrl & 1),
                "profile": zsp_profile,
                "profile_name": AFST_POLICY_PROFILE_NAMES.get(zsp_profile, f"PROFILE_{zsp_profile}"),
                "feature_mask": (zsp_ctrl >> 8) & 0xFF,
                "flags": (zsp_ctrl >> 16) & 0xFF,
                "coast_active": bool((zsp_ctrl >> 24) & 1),
                "pan_active": bool((zsp_ctrl >> 25) & 1),
                "anat_pose_lock": (zsp_ctrl >> 26) & 0x03,
                "vip_kin_armed": bool((zsp_ctrl >> 28) & 1),
                "depth_spike_streak": (zsp_ctrl >> 29) & 0x07,
                "active_gid": w[2],
                "last_orig_gid": w[3],
                "part_active_cat": s8(zsp_pd & 0xFF),
                "active_depth_bin": s8((zsp_pd >> 8) & 0xFF),
                "active_vz_q4": s16((zsp_pd >> 16) & 0xFFFF),
                "hook_calls": w[5],
                "sticky_holds": w[6],
                "decoy_blocks": w[7],
                "pan_switches": w[8],
                "coast_holds": w[9],
                "coast_reacqs": w[10],
                "part_stabilizations": w[11],
                "promotions": w[12],
                "bypass_manual": zsp_byp & 0xFFFF,
                "bypass_vip": (zsp_byp >> 16) & 0xFFFF,
                "depth_decoy_blocks": w[14],
                "p4_fast_releases": zsp_p4 & 0xFFFF,
                "p4_blink_holds": (zsp_p4 >> 16) & 0xFFFF,
                "b1_coast_handoffs": w[16],
                "cross_gid_reacqs": w[17],
                "anat_lock_holds": w[18],
                "af_area_acqs": w[19],
            },
            "cv_thresh": {
                "enabled": bool(cvt_ctrl & 1),
                "flags": (cvt_ctrl >> 1) & 0x7F,
                "last_subj_mode": cvt_subj,
                "last_subj_mode_name": AFST_CVT_SUBJ_NAMES.get(cvt_subj, f"SUBJ_{cvt_subj}"),
                "last_birds_afon": bool((cvt_ctrl >> 16) & 1),
                "state_176ad": bool((cvt_ctrl >> 17) & 1),
                "active_rules_cnt": (cvt_ctrl >> 18) & 0x3F,
                "named_active_cnt": (cvt_ctrl >> 24) & 0xFF,
                "s1": {
                    "calls": w[21],
                    "admits": w[22],
                    "rejects": w[23],
                    "overrides": w[24],
                    "delta_admits": cvt_s1_d & 0xFFFF,
                    "delta_rejects": (cvt_s1_d >> 16) & 0xFFFF,
                    "last_stock_th": s16(cvt_s1_th & 0xFFFF),
                    "last_eff_th": s16((cvt_s1_th >> 16) & 0xFFFF),
                    "last_score": s16(cvt_s1_meta & 0xFFFF),
                    "last_part": (cvt_s1_meta >> 16) & 0xFF,
                    "last_tbl": (cvt_s1_meta >> 24) & 0x7F,
                    "last_is_track": bool((cvt_s1_meta >> 31) & 1),
                },
                "s2": {
                    "calls": w[26],
                    "admits": w[27],
                    "rejects": w[28],
                    "overrides": w[29],
                    "delta_admits": cvt_s2_d & 0xFFFF,
                    "delta_rejects": (cvt_s2_d >> 16) & 0xFFFF,
                    "last_stock_th": s16(cvt_s2_th & 0xFFFF),
                    "last_eff_th": s16((cvt_s2_th >> 16) & 0xFFFF),
                    "last_score": s16(cvt_s2_meta & 0xFFFF),
                    "last_part": (cvt_s2_meta >> 16) & 0xFF,
                    "last_tbl": (cvt_s2_meta >> 24) & 0xFF,
                },
                "birds_afon_frames": w[31],
            },
            "b1_l4_sync": {
                "l4_hook_calls": w[36],
                "l4_sync_hits": w[37],
                "l4_eye_floor_hits": w[38],
                "last_sensor_w": l4_wh & 0xFFFF,
                "last_sensor_h": (l4_wh >> 16) & 0xFFFF,
                "last_valid": bool(b1l4_fl & 1),
                "last_mutated": bool(b1l4_fl & 2),
                "last_vetoed": bool(b1l4_fl & 4),
                "last_same_grp": bool(b1l4_fl & 8),
                "last_orig_slot": (b1l4_fl >> 4) & 0x0F,
                "last_subj_type": (b1l4_pk >> 8) & 0xFF,
                "last_aux_code": (b1l4_pk >> 16) & 0xFF,
                "last_final_slot": s8((b1l4_pk >> 24) & 0xFF),
            },
            "osd_bias": {
                "total_calls": w[41],
                "trk_corrections": w[42],
                "bias_x_q8": bias_x_q8,
                "bias_y_q8": bias_y_q8,
                "bias_x_px": round(bias_x_q8 / 256.0, 2),
                "bias_y_px": round(bias_y_q8 / 256.0, 2),
            },
            "airplane_stab": {
                "cockpit_refines": w[44],
                "cockpit_holds": w[45],
                "whole_steers": w[46],
                "ref_kind": pln_ref_kind,
                "ref_kind_name": AFST_PLN_REF_KIND_NAMES.get(pln_ref_kind, f"REF_{pln_ref_kind}"),
                "hold_ttl": (pln_pk >> 8) & 0xFF,
                "coh_dir": s8((pln_pk >> 16) & 0xFF),
                "coh_streak": (pln_pk >> 24) & 0xFF,
            },
        })
    return out


def reconstruct_shortcode(
    hdr: Dict[str, Any],
    tlvs: Dict[str, Dict[str, Any]],
    evb_list: List[Dict[str, Any]],
    save_suffix: str = "SAVED",
) -> str:
    """Reconstruct exact §4.7 LCD ASCII short-code matching z8_diag_format_shortcode()."""
    ec = hdr["err_code"]
    sub_lo = hdr["err_subcode"]["sub_lo"]
    warm = hdr["warm_resumes"]
    if ec == 0 and hdr["err_event_id"] == 0:
        return "NONE"

    latest_enr = None
    for ev in reversed(evb_list):
        if ev["id"] == EV_ENR_FAIL and ev.get("enr_detail"):
            latest_enr = ev["enr_detail"]
            break
    if latest_enr is None:
        for ev in reversed(evb_list):
            if ev["id"] == EV_ENR_ORIGIN and ev.get("enr_detail"):
                latest_enr = ev["enr_detail"]
                break

    prefix = f"E{ec:02X}.{sub_lo:02X}"
    if ec == PBF_MULTI_FACE:
        det_n = 0
        lm_raw = 0
        if "P0UX" in tlvs:
            det_n = tlvs["P0UX"].get("pb_face_count", 0)
        if "P0DC" in tlvs:
            lm_raw = tlvs["P0DC"].get("npu_latch_meta", {}).get("raw", 0)
        if latest_enr:
            if not det_n:
                det_n = latest_enr.get("extra0", 0)
            if not lm_raw:
                lm_raw = latest_enr.get("extra1", 0)
        lm = decode_latch_meta(lm_raw)
        return (
            f"{prefix} N{det_n} L{1 if lm['valid'] else 0} "
            f"M{lm['missing_frames']} W{warm} {save_suffix}"
        )

    route_r = hdr["router_last_reason"]
    s3_val = hdr["slot3_magic"]
    c2_st = hdr["c2_state"]
    if latest_enr:
        if latest_enr.get("route_reason"):
            route_r = latest_enr["route_reason"]
        if latest_enr.get("slot3_magic"):
            s3_val = latest_enr["slot3_magic"]
        if latest_enr.get("err_code") or latest_enr.get("request_seq"):
            c2_st = latest_enr["c2_state"]
    s3_str = u32_to_ascii(s3_val, "0000")
    return f"{prefix} R{route_r} C2:{c2_st} S3:{s3_str} W{warm} {save_suffix}"


def parse_err_bytes(data: bytes, path: Optional[str] = None) -> Dict[str, Any]:
    integrity: Dict[str, Any] = {
        "ok": True,
        "magic_ok": False,
        "ver_ok": False,
        "hdr_ok": False,
        "size_ok": False,
        "crc_ok": False,
        "errors": [],
        "warnings": [],
    }
    if len(data) < ERR_HDR_BYTES:
        integrity["ok"] = False
        integrity["errors"].append(f"文件过短: {len(data)} B < 固定头 {ERR_HDR_BYTES} B")
        return {
            "path": path,
            "file_bytes": len(data),
            "integrity": integrity,
            "header": None,
            "evb": [],
            "eva": [],
            "fxcrash": {"records": [], "heartbeats": [], "watchdog": None},
            "tlvs": {},
            "tlv_order": [],
            "privacy": {"ok": True, "alerts": []},
            "timeline": [],
            "expected_shortcode": "NONE",
            "classification": None,
        }

    prefix_sz = struct.calcsize(FMT_ERR_HDR_PREFIX)
    pvals = struct.unpack_from(FMT_ERR_HDR_PREFIX, data, 0)
    (
        magic,
        format_ver,
        hdr_bytes,
        total_bytes,
        payload_crc32,
        fw_ver_raw,
        build_id,
        trigger_kind,
        err_slot_idx,
        save_req_seq,
        boot_seq,
        boot_kind,
        prev_sess_state,
        warm_resumes,
        uptime_ms,
        eva_drops,
        evb_drops,
        err_event_id,
        err_code,
        err_subcode,
        active_drive,
        preferred_drive,
        card_a_class,
        card_b_class,
        safe_bypass,
        bypass_reason,
        enabled_mask,
        fp_mode,
        af_master_on,
        af_preset,
        c2_menu_word,
        photo_video_sw,
        subj_detect_mode,
        af_area_mode,
        c64_limit,
        c64_status,
        portrait_on,
        sq_mode,
        c2_state,
        c2_fw_fault_mb,
        loader_state,
        safe_rollback_latched,
        rollback_total,
        quiesce_busy_waits,
        standby_quiesce,
        router_breaker_tripped,
        c2_quarantine_active,
        slot3_magic,
        router_last_reason,
        loader_queue_mask,
        loader_queue_drive,
        card_change_seen,
        eva_head,
        evb_head,
        evb_offset,
        evb_count,
        eva_offset,
        eva_count,
        fx_offset,
        fx_rec_count,
        fx_hb_count,
        fx_wd_present,
        tlv_offset,
        tlv_bytes,
        tlv_count,
        reserved0,
    ) = pvals

    slots: List[Dict[str, Any]] = []
    for idx in range(9):
        st, sb, scrc, serr = struct.unpack_from(FMT_SLOT_SNAP, data, prefix_sz + idx * 16)
        slots.append({
            "index": idx,
            "name": SLOT_NAMES[idx],
            "state": st,
            "state_name": SLOT_STATE_NAMES.get(st, f"STATE_{st}"),
            "bytes": sb,
            "crc32": f"0x{scrc:08X}",
            "crc32_raw": scrc,
            "last_err": serr,
            "last_err_name": AI_ERR_NAMES.get(serr, f"ERR_{serr}"),
        })

    # Integrity checks
    integrity["magic_ok"] = magic == MAGIC_ZERR
    integrity["ver_ok"] = format_ver == ERR_VER
    integrity["hdr_ok"] = hdr_bytes == ERR_HDR_BYTES
    integrity["size_ok"] = (
        ERR_HDR_BYTES <= total_bytes <= ERR_PKG_MAX_BYTES and total_bytes <= len(data)
    )
    if not integrity["magic_ok"]:
        integrity["errors"].append(f"Magic 错误: 0x{magic:08X} ('{u32_to_ascii(magic, '????')}')")
    if not integrity["ver_ok"]:
        integrity["errors"].append(f"格式版本不支持: {format_ver}")
    if not integrity["hdr_ok"]:
        integrity["errors"].append(f"固定头长度异常: {hdr_bytes} != {ERR_HDR_BYTES}")
    if total_bytes > ERR_PKG_MAX_BYTES:
        integrity["errors"].append(f"total_bytes={total_bytes} 超过 16,384 B 上限")
    if total_bytes > len(data):
        integrity["errors"].append(f"文件被截断: 实际 {len(data)} B < total_bytes {total_bytes} B")
    elif total_bytes < len(data):
        integrity["warnings"].append(f"文件尾部多余 {len(data) - total_bytes} B")

    crc_end = min(total_bytes, len(data)) if total_bytes >= 16 else len(data)
    calc_crc = crc32_ieee(data[16:crc_end]) if crc_end > 16 else 0
    integrity["stored_crc32"] = f"0x{payload_crc32:08X}"
    integrity["calc_crc32"] = f"0x{calc_crc:08X}"
    integrity["crc_ok"] = integrity["size_ok"] and (calc_crc == payload_crc32)
    if not integrity["crc_ok"]:
        integrity["errors"].append(
            f"Payload CRC32 校验失败: stored=0x{payload_crc32:08X}, calc=0x{calc_crc:08X}"
        )
    integrity["ok"] = (
        integrity["magic_ok"]
        and integrity["ver_ok"]
        and integrity["hdr_ok"]
        and integrity["size_ok"]
        and integrity["crc_ok"]
    )

    header: Dict[str, Any] = {
        "magic": u32_to_ascii(magic, f"0x{magic:08X}"),
        "format_ver": format_ver,
        "hdr_bytes": hdr_bytes,
        "total_bytes": total_bytes,
        "fw_ver": cstr_from_bytes(fw_ver_raw),
        "build_id": f"0x{build_id:08X}",
        "trigger_kind": trigger_kind,
        "trigger_kind_name": TRIGGER_KIND_NAMES.get(trigger_kind, f"TRIG_{trigger_kind}"),
        "err_slot_idx": err_slot_idx,
        "save_req_seq": save_req_seq,
        "boot_seq": boot_seq,
        "boot_kind": boot_kind,
        "boot_kind_name": BOOT_KIND_NAMES.get(boot_kind, f"KIND_{boot_kind}"),
        "prev_sess_state": prev_sess_state,
        "prev_sess_state_name": SESS_STATE_NAMES.get(prev_sess_state, f"STATE_{prev_sess_state}"),
        "warm_resumes": warm_resumes,
        "uptime_ms": uptime_ms,
        "eva_drops": eva_drops,
        "evb_drops": evb_drops,
        "err_event_id": err_event_id,
        "err_event_name": EVENT_NAMES.get(err_event_id, f"EV_0x{err_event_id:04X}"),
        "err_code": err_code,
        "err_code_name": PBF_ERR_NAMES.get(err_code, f"ERR_{err_code}"),
        "err_subcode": decode_pbf_subcode(err_code, err_subcode),
        "active_drive": active_drive,
        "active_drive_name": drive_label(active_drive),
        "preferred_drive": preferred_drive,
        "preferred_drive_name": drive_label(preferred_drive),
        "card_a_class": card_a_class,
        "card_a_class_name": CARD_CLASS_NAMES.get(card_a_class, f"CLS_{card_a_class}"),
        "card_b_class": card_b_class,
        "card_b_class_name": CARD_CLASS_NAMES.get(card_b_class, f"CLS_{card_b_class}"),
        "safe_bypass": safe_bypass,
        "bypass_reason": bypass_reason,
        "bypass_reason_name": BYPASS_REASON_NAMES.get(bypass_reason, f"BYP_{bypass_reason}"),
        "enabled_mask": enabled_mask,
        "enabled_modules": decode_enabled_mask(enabled_mask),
        "fp_mode": fp_mode,
        "af_master_on": af_master_on,
        "af_preset": af_preset,
        "c2_menu_word": decode_c2_menu_word(c2_menu_word),
        "photo_video_sw": photo_video_sw,
        "photo_video_name": "Video" if photo_video_sw else "Photo",
        "subj_detect_mode": subj_detect_mode,
        "subj_detect_name": SUBJ_DETECT_NAMES.get(subj_detect_mode, f"SUBJ_{subj_detect_mode}"),
        "af_area_mode": af_area_mode,
        "af_area_mode_name": af_area_label(af_area_mode),
        "c64_limit": c64_limit,
        "c64_status": c64_status,
        "c64_status_name": C64_STATUS_NAMES.get(c64_status, f"C64_{c64_status}"),
        "portrait_on": portrait_on,
        "sq_mode": sq_mode,
        "sq_mode_name": SQ_MODE_NAMES.get(sq_mode, f"SQ_{sq_mode}"),
        "c2_state": c2_state,
        "c2_state_name": C2_STATE_NAMES.get(c2_state, f"C2_{c2_state}"),
        "c2_fw_fault_mb": decode_c2_fw_fault_mb(c2_fw_fault_mb),
        "loader_state": loader_state,
        "loader_state_name": LOADER_STATE_NAMES.get(loader_state, f"LDR_{loader_state}"),
        "safe_rollback_latched": safe_rollback_latched,
        "rollback_total": rollback_total,
        "quiesce_busy_waits": quiesce_busy_waits,
        "standby_quiesce": standby_quiesce,
        "router_breaker_tripped": router_breaker_tripped,
        "c2_quarantine_active": c2_quarantine_active,
        "slot3_magic": slot3_magic,
        "slot3_magic_ascii": u32_to_ascii(slot3_magic, "0000"),
        "router_last_reason": router_last_reason,
        "router_last_reason_name": ROUTE_REASON_NAMES.get(router_last_reason, f"R{router_last_reason}"),
        "loader_queue_mask": loader_queue_mask,
        "loader_queue_drive": loader_queue_drive,
        "loader_queue_drive_name": drive_label(loader_queue_drive),
        "card_change_seen": card_change_seen,
        "eva_head": eva_head,
        "evb_head": evb_head,
        "sections": {
            "evb_offset": evb_offset,
            "evb_count": evb_count,
            "eva_offset": eva_offset,
            "eva_count": eva_count,
            "fx_offset": fx_offset,
            "fx_rec_count": fx_rec_count,
            "fx_hb_count": fx_hb_count,
            "fx_wd_present": fx_wd_present,
            "tlv_offset": tlv_offset,
            "tlv_bytes": tlv_bytes,
            "tlv_count": tlv_count,
        },
        "slots": slots,
    }

    bound = min(total_bytes, len(data)) if total_bytes >= ERR_HDR_BYTES else len(data)

    # Parse EVB
    evb_list: List[Dict[str, Any]] = []
    if evb_offset >= ERR_HDR_BYTES and evb_count <= 128:
        for i in range(evb_count):
            pos = evb_offset + i * EVB_BYTES
            if pos + EVB_BYTES > bound:
                integrity["warnings"].append(f"EVB[{i}] 越界截断")
                break
            seq, seq_hi, ts_ms, eid, ec, sub, core, dlen, suppr, raw_det = struct.unpack_from(
                FMT_EVB, data, pos
            )
            full_seq = (seq_hi << 31) | (seq & 0x7FFFFFFF)
            rec: Dict[str, Any] = {
                "seq": full_seq,
                "ts_ms": ts_ms,
                "id": eid,
                "name": EVENT_NAMES.get(eid, f"EV_0x{eid:04X}"),
                "err_code": ec,
                "err_code_name": PBF_ERR_NAMES.get(ec, f"ERR_{ec}"),
                "subcode": decode_pbf_subcode(ec, sub),
                "core": core,
                "detail_len": dlen,
                "suppr_cnt": suppr,
            }
            if dlen == ENR_DETAIL_BYTES and eid in (EV_ENR_ORIGIN, EV_ENR_FAIL):
                rec["enr_detail"] = decode_enr_detail(raw_det)
            elif eid in STALL_EVENT_IDS and dlen in (16, 32):
                rec["stall_detail"] = decode_stall_evb_detail(eid, raw_det, dlen)
            elif dlen > 0:
                rec["detail_hex"] = raw_det[: min(dlen, ENR_DETAIL_BYTES)].hex()
            evb_list.append(rec)

    # Parse EVA
    eva_list: List[Dict[str, Any]] = []
    if eva_offset >= ERR_HDR_BYTES and eva_count <= 256:
        for i in range(eva_count):
            pos = eva_offset + i * EVA_BYTES
            if pos + EVA_BYTES > bound:
                integrity["warnings"].append(f"EVA[{i}] 越界截断")
                break
            (
                seq, seq_hi, ts_ms, eid, arg16, core, flags,
                a, b, c, d, e, f, g, h, _r0, _r1,
            ) = struct.unpack_from(FMT_EVA, data, pos)
            full_seq = (seq_hi << 31) | (seq & 0x7FFFFFFF)
            rec = {
                "seq": full_seq,
                "ts_ms": ts_ms,
                "id": eid,
                "name": EVENT_NAMES.get(eid, f"EV_0x{eid:04X}"),
                "arg16": arg16,
                "core": core,
                "flags": flags,
                "early_boot": bool(flags & 1),
                "warn": bool(flags & 2),
                "a": a, "b": b, "c": c, "d": d,
                "e": e, "f": f, "g": g, "h": h,
            }
            rec["summary"] = format_eva_summary(rec)
            eva_list.append(rec)

    # Parse embedded FXCRASH
    fx_records: List[Dict[str, Any]] = []
    fx_hbs: List[Dict[str, Any]] = []
    fx_wd: Optional[Dict[str, Any]] = None
    if fx_offset >= ERR_HDR_BYTES and fx_offset <= bound:
        pos = fx_offset
        for i in range(min(fx_rec_count, 64)):
            if pos + FX_REC_BYTES > bound:
                integrity["warnings"].append(f"FXCRASH rec[{i}] 越界截断")
                break
            tick, ev_id, core_flags, seq, a, b, c, seq_hi = struct.unpack_from(
                FMT_FX_REC, data, pos
            )
            pos += FX_REC_BYTES
            fx_records.append({
                "seq": (seq_hi << 31) | (seq & 0x7FFFFFFF),
                "tick": tick,
                "ts_ms": tick // FX_TICKS_PER_MS,
                "event": ev_id,
                "name": FX_EVENT_NAMES.get(ev_id, f"FX_{ev_id}"),
                "core": core_flags & 0xF,
                "flags": core_flags & 0xFFF0,
                "a": a, "b": b, "c": c,
            })
        for i in range(min(fx_hb_count, 8)):
            if pos + FX_HB_BYTES > bound:
                integrity["warnings"].append(f"FXCRASH hb[{i}] 越界截断")
                break
            stage, cap_num, core, aux, enter_tick, prog_tick = struct.unpack_from(
                FMT_FX_HB, data, pos
            )
            pos += FX_HB_BYTES
            busy = bool(enter_tick & FX_HEARTBEAT_BUSY)
            enter_raw = enter_tick & ~FX_HEARTBEAT_BUSY
            fx_hbs.append({
                "slot": i,
                "slot_name": FX_HB_SLOT_NAMES[i] if i < len(FX_HB_SLOT_NAMES) else f"HB{i}",
                "busy": busy,
                "stage": stage,
                "stage_name": FX_STAGE_NAMES.get(stage, f"STAGE_{stage}"),
                "cap_num": cap_num,
                "core": core,
                "aux": aux,
                "enter_ms": enter_raw // FX_TICKS_PER_MS,
                "progress_ms": prog_tick // FX_TICKS_PER_MS,
            })
        if fx_wd_present and pos + FX_WD_BYTES <= bound:
            wd_magic, stalled_slots, dumps_written, last_err, last_dump_tick, _wd_res = (
                struct.unpack_from(FMT_FX_WD, data, pos)
            )
            stalled_names = [
                FX_HB_SLOT_NAMES[i] for i in range(8) if stalled_slots & (1 << i)
            ]
            fx_wd = {
                "magic": u32_to_ascii(wd_magic, f"0x{wd_magic:08X}"),
                "valid": wd_magic == MAGIC_V717,
                "stalled_slots_mask": stalled_slots,
                "stalled_slot_names": stalled_names,
                "dumps_written": dumps_written,
                "last_err": last_err,
                "last_dump_ms": last_dump_tick // FX_TICKS_PER_MS,
            }

    # Parse TLVs & Privacy Audit
    tlvs: Dict[str, Dict[str, Any]] = {}
    tlv_order: List[str] = []
    privacy_alerts: List[str] = []

    if tlv_offset >= ERR_HDR_BYTES and tlv_offset <= bound:
        pos = tlv_offset
        tlv_end = min(bound, tlv_offset + tlv_bytes) if tlv_bytes else bound
        for i in range(min(tlv_count, 32)):
            if pos + TLV_HDR_BYTES > tlv_end:
                integrity["warnings"].append(f"TLV[{i}] 头部越界")
                break
            tag, tlen, tflags = struct.unpack_from(FMT_TLV_HDR, data, pos)
            pos += TLV_HDR_BYTES
            if pos + tlen > tlv_end:
                integrity["warnings"].append(f"TLV[{i}] 负载越界 ({tlen} B)")
                break
            payload = data[pos : pos + tlen]
            pos += tlen
            tag_name = TLV_WHITELIST.get(tag)
            if tag_name is None:
                ascii_tag = u32_to_ascii(tag, f"0x{tag:08X}")
                privacy_alerts.append(f"发现非白名单 TLV 标签: '{ascii_tag}' (0x{tag:08X}, {tlen} B)")
                tag_name = ascii_tag
            for marker, desc in FORBIDDEN_PRIVACY_MARKERS:
                if marker in payload:
                    privacy_alerts.append(f"TLV '{tag_name}' 内发现禁止导出标记: {desc}")
            decoded = decode_tlv_payload(tag_name, payload, tflags, dump_uptime_ms=uptime_ms)
            if tag_name == "P0DC":
                stem = decoded.get("dcf_path_stem", "")
                if any(ch in stem for ch in ("\\", "/", ":", ".")):
                    privacy_alerts.append(f"P0DC.dcf.path 未正确脱敏为纯文件名基干: '{stem}'")
            tlvs[tag_name] = decoded
            tlv_order.append(tag_name)

    # Full-buffer forbidden magic scan
    for marker, desc in FORBIDDEN_PRIVACY_MARKERS:
        if marker in data[ERR_HDR_BYTES:bound]:
            msg = f"现场包负载区检测到禁止特征: {desc}"
            if not any(desc in a for a in privacy_alerts):
                privacy_alerts.append(msg)

    # Unified Chronological Timeline (EVA + EVB + embedded FXCRASH)
    timeline: List[Dict[str, Any]] = []
    for ev in eva_list:
        timeline.append({
            "ts_ms": ev["ts_ms"],
            "source": "EVA",
            "seq": ev["seq"],
            "core": ev["core"],
            "event_id": f"0x{ev['id']:04X}",
            "event_name": ev["name"],
            "warn": ev["warn"] or (ev["id"] in STALL_EVENT_IDS) or (ev["id"] in (EV_PREV_CRASH_BOOT, EV_AF_DUAL_ERR)),
            "summary": ev["summary"],
        })
    for ev in evb_list:
        sub = ev["subcode"]
        det = ev.get("enr_detail")
        sdet = ev.get("stall_detail")
        det_str = ""
        if det:
            det_str = (
                f" req={det['request_seq']} c2={det['c2_state']} "
                f"ldr={det['loader_state_name']} latch={det['safe_rollback_latched']} "
                f"R{det['route_reason']} S3={det['slot3_magic_ascii']} "
                f"qwaits={det['extra3_quiesce_busy_waits']}"
            )
            if det.get("multi_face"):
                mf = det["multi_face"]
                lm = mf["latch_meta"]
                det_str += f" detN={mf['det_count']} L={int(lm['valid'])} M={lm['missing_frames']}"
            if det.get("det_snap"):
                ds = det["det_snap"]
                det_str += (
                    f" MFBX({ds['sub_reason_name']} npu={ds['npu_n']} cpu={ds['cpu_n']} "
                    f"fp={ds['filtered_fp_n']} {ds['img_w']}x{ds['img_h']})"
                )
            if det.get("eye_verify"):
                evy = det["eye_verify"]
                det_str += f" eye_verify(disp={evy['disp_pct']}% ratio={evy['ratio_pct']}% dmax={evy['dmax_e']})"
            if det.get("dup_match"):
                dm = det["dup_match"]
                det_str += (
                    f" dup(VIP#{dm['dup_person']} fn={dm['facenp_sim']} a1a={dm['a1a_sim']})"
                )
            if det.get("busy_timeout"):
                bt = det["busy_timeout"]
                det_str += f" stuck_job={bt['stuck_job_name']}"
        elif sdet:
            if sdet.get("kind") == "stall_tracker":
                det_str = (
                    f" lane={sdet['lane']} stage={sdet['lane_stage_name']}({sdet['lane_stage']}) "
                    f"arg0={sdet['lane_arg0']} age={sdet['lane_age_ms']}ms prog={sdet['progress']} "
                    f"c2={sdet['c2_state']} ldr={sdet['loader_state_name']}"
                )
            elif sdet.get("kind") == "fxcrash_dump_delta":
                det_str = (
                    f" fx_dumps={sdet['prev_dumps']}->{sdet['dumps_written']} "
                    f"stalled={sdet['stalled_slot_names']}"
                )
        timeline.append({
            "ts_ms": ev["ts_ms"],
            "source": "EVB",
            "seq": ev["seq"],
            "core": ev["core"],
            "event_id": f"0x{ev['id']:04X}",
            "event_name": ev["name"],
            "warn": True,
            "summary": (
                f"err={ev['err_code_name']}({ev['err_code']}) "
                f"sub={sub['sub_lo']}({sub['name']}) suppr={ev['suppr_cnt']}{det_str}"
            ),
        })
    for fx in fx_records:
        timeline.append({
            "ts_ms": fx["ts_ms"],
            "source": "FXCRASH",
            "seq": fx["seq"],
            "core": fx["core"],
            "event_id": f"FX:{fx['event']}",
            "event_name": fx["name"],
            "warn": fx["event"] in (12, 14, 15, 19, 21),
            "summary": f"a=0x{fx['a']:X} b=0x{fx['b']:X} c=0x{fx['c']:X} flags=0x{fx['flags']:X}",
        })
    src_rank = {"EVA": 0, "EVB": 1, "FXCRASH": 2}
    timeline.sort(key=lambda item: (item["ts_ms"], src_rank[item["source"]], item["seq"]))

    shortcode = reconstruct_shortcode(header, tlvs, evb_list)
    pkg: Dict[str, Any] = {
        "path": path,
        "file_bytes": len(data),
        "integrity": integrity,
        "header": header,
        "evb": evb_list,
        "eva": eva_list,
        "fxcrash": {
            "records": fx_records,
            "heartbeats": fx_hbs,
            "watchdog": fx_wd,
        },
        "tlvs": tlvs,
        "tlv_order": tlv_order,
        "privacy": {
            "ok": len(privacy_alerts) == 0,
            "alerts": privacy_alerts,
        },
        "timeline": timeline,
        "expected_shortcode": shortcode,
    }
    pkg["classification"] = classify_incident(pkg)
    return pkg


def parse_fxcrash_log(path: Path) -> Dict[str, Any]:
    raw = path.read_text(encoding="utf-8", errors="replace")
    lines = [ln.rstrip("\r\n") for ln in raw.splitlines()]
    info: Dict[str, Any] = {
        "path": str(path),
        "bytes": path.stat().st_size,
        "line_count": len(lines),
        "build": None,
        "reason": None,
        "stalled_slots": None,
        "preview_lines": lines[:25],
    }
    for ln in lines[:15]:
        m_b = re.search(r"build=([^\s,;]+)", ln)
        if m_b and not info["build"]:
            info["build"] = m_b.group(1)
        m_r = re.search(r"reason=([^\s,;]+)", ln)
        if m_r and not info["reason"]:
            info["reason"] = m_r.group(1)
        m_s = re.search(r"stalled[_a-z]*=([^\s,;]+)", ln, re.IGNORECASE)
        if m_s and not info["stalled_slots"]:
            info["stalled_slots"] = m_s.group(1)
    return info


# =============================================================================
# 4. 11-Hypothesis Root-Cause Classifier + Hang/Crash/Card Diagnostics
# =============================================================================


def _unpack_packed_box(word: int) -> Optional[Tuple[int, int, int, int]]:
    if word == 0:
        return None
    w16 = word & 0xFFFF
    h16 = (word >> 16) & 0xFFFF
    if 16 <= w16 <= 4096 and 16 <= h16 <= 4096:
        return (0, 0, w16, h16)
    return None


def _extract_incident_facts(pkg: Dict[str, Any]) -> Dict[str, Any]:
    hdr = pkg["header"]
    evb = pkg["evb"]
    eva = pkg["eva"]
    tlvs = pkg["tlvs"]
    slots = hdr["slots"]

    enr_fail = None
    enr_origin = None
    for ev in reversed(evb):
        if ev["id"] == EV_ENR_FAIL and enr_fail is None:
            enr_fail = ev
        elif ev["id"] == EV_ENR_ORIGIN and enr_origin is None:
            enr_origin = ev

    detail = None
    if enr_fail and enr_fail.get("enr_detail"):
        detail = enr_fail["enr_detail"]
    elif enr_origin and enr_origin.get("enr_detail"):
        detail = enr_origin["enr_detail"]

    err_code = hdr["err_code"]
    subcode_raw = hdr["err_subcode"]["raw"]
    if err_code == 0 and enr_fail:
        err_code = enr_fail["err_code"]
        subcode_raw = enr_fail["subcode"]["raw"]
    elif err_code == 0 and enr_origin:
        err_code = enr_origin["err_code"]
        subcode_raw = enr_origin["subcode"]["raw"]
    sub_lo = subcode_raw & 0xFF

    detail_active = bool(
        detail and (detail["err_code"] != 0 or detail["request_seq"] != 0 or detail["subcode"]["raw"] != 0)
    )

    c2_state = detail["c2_state"] if detail_active else hdr["c2_state"]
    c2_changed_after = detail_active and (detail["c2_state"] != hdr["c2_state"])

    loader_state = detail["loader_state"] if detail_active else hdr["loader_state"]
    latch = detail["safe_rollback_latched"] if detail_active else hdr["safe_rollback_latched"]

    route_reason = hdr["router_last_reason"]
    if detail_active and detail["route_reason"]:
        route_reason = detail["route_reason"]
    elif sub_lo == 11 and ((subcode_raw >> 8) & 0xFF):
        route_reason = (subcode_raw >> 8) & 0xFF

    slot3_magic = hdr["slot3_magic"]
    if detail_active and detail["slot3_magic"]:
        slot3_magic = detail["slot3_magic"]

    quiesce_waits = max(
        hdr["quiesce_busy_waits"],
        detail["extra3_quiesce_busy_waits"] if detail_active else 0,
    )

    enr_wait_evs = [e for e in eva if e["id"] == EV_ENR_WAIT]
    enr_detect_evs = [e for e in eva if e["id"] == EV_ENR_DETECT]
    ldr_rb_evs = [e for e in eva if e["id"] == EV_LDR_ROLLBACK]
    ldr_err_evs = [e for e in eva if e["id"] == EV_LDR_ERR]
    heal_evs = [
        e for e in eva
        if e["id"] in (
            EV_HEAL_NEED_LV, EV_HEAL_REQUEUE, EV_HEAL_CLEAR_LATCH,
            EV_HEAL_SKIP_UNSAFE, EV_HEAL_DISABLED, EV_HEAL_RETRY_RES,
            EV_HEAL_STBY_PAUSE, EV_HEAL_CARD_FALLBACK, EV_HEAL_HAAR_FP,
        )
    ]
    stall_eva_evs = [e for e in eva if e["id"] in STALL_EVENT_IDS]
    stall_evb_evs = [e for e in evb if e["id"] in STALL_EVENT_IDS]

    wait_qwaits_seq = []
    for e in enr_wait_evs:
        # Phase 1.1 z8_diag_on_enr_wait stores qwaits in g; legacy test form stores it in d
        if (e["b"] >> 8) != 0 or (e["c"] >> 8) != 0:
            wait_qwaits_seq.append(e["g"])
        else:
            wait_qwaits_seq.append(e["d"])
    qwaits_increasing = len(wait_qwaits_seq) >= 2 and wait_qwaits_seq[-1] > wait_qwaits_seq[0]

    face_slots = [slots[1], slots[2], slots[3]]
    all_face_committed = all(s["state"] == SLOT_STATE_COMMITTED for s in face_slots)
    uncommitted_face_slots = [s for s in face_slots if s["state"] != SLOT_STATE_COMMITTED]
    rolled_back_face_slots = [
        s for s in face_slots if s["state"] in (SLOT_STATE_ROLLING_BACK, SLOT_STATE_ROLLED_BACK)
    ]
    open_fail_face_slots = [s for s in face_slots if s["last_err"] == AI_ERR_OPEN_FAIL]
    open_fail_any_slots = [s for s in slots if s["last_err"] == AI_ERR_OPEN_FAIL]

    aih = tlvs.get("AIH1", {})
    aie = tlvs.get("AIE1", {})
    any_rollback_pending = False
    for s in aih.get("slots", []):
        if s.get("rollback_pending") or s.get("state_raw") == SLOT_STATE_ROLLING_BACK:
            any_rollback_pending = True
    for s in aie.get("slots", []):
        if s.get("rollback_pending") or s.get("state_raw") == SLOT_STATE_ROLLING_BACK:
            any_rollback_pending = True

    active_drv = normalize_drive(hdr["active_drive"])
    queue_drv = normalize_drive(hdr["loader_queue_drive"])
    aih_drv = normalize_drive(aih.get("drive_letter_raw", 0)) if aih else None
    cur_path = aih.get("cur_path", "") if aih else ""
    cur_path_drv = cur_path[0].upper() if len(cur_path) >= 2 and cur_path[1] == ":" else None

    wrong_drive_reasons: List[str] = []
    if active_drv and queue_drv and queue_drv != active_drv:
        wrong_drive_reasons.append(f"loader_queue_drive={queue_drv} != active_drive={active_drv}")
    if active_drv and aih_drv and aih_drv != active_drv:
        wrong_drive_reasons.append(f"AIH1.drive_letter={aih_drv} != active_drive={active_drv}")
    if active_drv and cur_path_drv and cur_path_drv != active_drv:
        wrong_drive_reasons.append(f"AIH1.cur_path='{cur_path}' 与当前盘 {active_drv} 不一致")
    for le in ldr_err_evs:
        edrv = normalize_drive(le["b"])
        if le["a"] == AI_ERR_OPEN_FAIL and active_drv and edrv and edrv != active_drv:
            wrong_drive_reasons.append(f"LDR_ERR OPEN_FAIL 发生在非当前盘 {edrv}")

    # Multi-face facts (M1 / M2) — combine P0UX, P0DC, ENR_DETECT, and 'MFBX' det_snap
    p0ux = tlvs.get("P0UX", {})
    p0dc = tlvs.get("P0DC", {})
    det_count = p0ux.get("pb_face_count", 0)
    latch_meta_raw = p0dc.get("npu_latch_meta", {}).get("raw", 0)
    if detail_active and err_code == PBF_MULTI_FACE:
        if not det_count:
            det_count = detail["extra0"]
        if not latch_meta_raw:
            latch_meta_raw = detail["extra1"]
    latch_meta = decode_latch_meta(latch_meta_raw)

    det_snap = detail.get("det_snap") if detail_active else None
    det_second_box_wh: Optional[Tuple[int, int]] = None
    det_disjoint_ge_108: Optional[bool] = None
    if det_snap:
        boxes = [b for b in det_snap["boxes"] if b["w"] > 0 and b["h"] > 0]
        if det_count == 0 and det_snap["cpu_n"]:
            det_count = det_snap["cpu_n"]
        if len(boxes) >= 2:
            b1 = boxes[1]
            det_second_box_wh = (b1["w"], b1["h"])
            det_disjoint_ge_108 = b1["w"] >= 108 and b1["h"] >= 108
    elif enr_detect_evs:
        last_det = enr_detect_evs[-1]
        if det_count == 0:
            cpu_n = (last_det["b"] >> 16) & 0xFFFF
            if cpu_n:
                det_count = cpu_n
        b1 = _unpack_packed_box(last_det["e"])
        if b1 is not None:
            det_second_box_wh = (b1[2], b1[3])
            det_disjoint_ge_108 = b1[2] >= 108 and b1[3] >= 108

    total_enr_err_cnt = sum(1 for ev in evb if ev["id"] in (EV_ENR_FAIL, EV_ENR_ORIGIN))
    total_suppr = sum(ev.get("suppr_cnt", 0) for ev in evb)

    return {
        "err_code": err_code,
        "subcode_raw": subcode_raw,
        "sub_lo": sub_lo,
        "c2_state": c2_state,
        "hdr_c2_state": hdr["c2_state"],
        "c2_changed_after": c2_changed_after,
        "loader_state": loader_state,
        "safe_rollback_latched": latch,
        "rollback_total": hdr["rollback_total"],
        "quiesce_busy_waits": quiesce_waits,
        "qwaits_increasing": qwaits_increasing,
        "wait_qwaits_seq": wait_qwaits_seq,
        "standby_quiesce": hdr["standby_quiesce"],
        "router_breaker_tripped": hdr["router_breaker_tripped"],
        "c2_quarantine_active": hdr["c2_quarantine_active"],
        "rg45_quarantine_trips": tlvs.get("RG45", {}).get("quarantine_trips", 0),
        "slot3_magic": slot3_magic,
        "slot3_magic_ascii": u32_to_ascii(slot3_magic, "0000"),
        "route_reason": route_reason,
        "loader_queue_mask": hdr["loader_queue_mask"],
        "active_drv": active_drv,
        "queue_drv": queue_drv,
        "wrong_drive_reasons": wrong_drive_reasons,
        "face_slots": face_slots,
        "all_face_committed": all_face_committed,
        "uncommitted_face_slots": uncommitted_face_slots,
        "rolled_back_face_slots": rolled_back_face_slots,
        "open_fail_face_slots": open_fail_face_slots,
        "open_fail_any_slots": open_fail_any_slots,
        "any_rollback_pending": any_rollback_pending,
        "enr_wait_evs": enr_wait_evs,
        "enr_detect_evs": enr_detect_evs,
        "ldr_rb_evs": ldr_rb_evs,
        "ldr_err_evs": ldr_err_evs,
        "heal_evs": heal_evs,
        "stall_eva_evs": stall_eva_evs,
        "stall_evb_evs": stall_evb_evs,
        "det_count": det_count,
        "latch_meta": latch_meta,
        "det_snap": det_snap,
        "det_second_box_wh": det_second_box_wh,
        "det_disjoint_ge_108": det_disjoint_ge_108,
        "retry_observed": total_enr_err_cnt >= 2 or total_suppr > 0,
        "safe_bypass": hdr["safe_bypass"],
        "birdnp_committed": slots[8]["state"] == SLOT_STATE_COMMITTED,
        "detail_active": detail_active,
        "enr_fail": enr_fail,
        "enr_origin": enr_origin,
    }


def _diagnose_hang(pkg: Dict[str, Any], f: Dict[str, Any]) -> Optional[Dict[str, Any]]:
    hdr = pkg["header"]
    tlvs = pkg["tlvs"]
    wd = pkg["fxcrash"].get("watchdog")
    wd_stalled = bool(wd and wd.get("valid") and wd.get("stalled_slots_mask"))
    has_stall = (
        hdr["trigger_kind"] == TRIG_STALL
        or bool(f["stall_eva_evs"])
        or bool(f["stall_evb_evs"])
        or wd_stalled
    )
    if not has_stall:
        return None

    stalled_subsystems: List[str] = []
    evidence: List[str] = []
    if hdr["trigger_kind"] == TRIG_STALL:
        evidence.append("trigger_kind=STALL(6) (运行期卡死看门狗自动抓包)")
    for ev in f["stall_evb_evs"]:
        stalled_subsystems.append(ev["name"])
        sd = ev.get("stall_detail")
        if sd and sd.get("kind") == "stall_tracker":
            evidence.append(
                f"{ev['name']}: lane={sd['lane']} 卡在 stage={sd['lane_stage_name']}({sd['lane_stage']}), "
                f"arg0={sd['lane_arg0']}, 停留 {sd['lane_age_ms']} ms, prog={sd['progress']}"
            )
        elif sd and sd.get("kind") == "fxcrash_dump_delta":
            evidence.append(
                f"{ev['name']}: FXCRASH 触发新增转储 ({sd['prev_dumps']}->{sd['dumps_written']}), "
                f"stalled_slots={sd['stalled_slot_names']}"
            )
    for ev in f["stall_eva_evs"]:
        if ev["name"] not in stalled_subsystems:
            stalled_subsystems.append(ev["name"])
        evidence.append(f"{ev['name']} @ {ev['ts_ms']} ms ({ev['summary']})")

    brdc = tlvs.get("BRDC", {})
    stuck_lanes = []
    for ln in brdc.get("active_lanes", []):
        stuck_lanes.append(ln)
        evidence.append(
            f"BRDC 活跃面包屑: {ln['lane']} @ stage={ln['stage_name']}({ln['stage']}) "
            f"arg0={ln['arg0']} age={ln['age_ms']}ms"
        )
    if wd_stalled:
        evidence.append(f"FXCRASH 看门狗: stalled_slots={wd['stalled_slot_names']} dumps={wd['dumps_written']}")

    return {
        "detected": True,
        "stalled_subsystems": stalled_subsystems,
        "active_breadcrumbs": stuck_lanes,
        "evidence": evidence,
        "summary": (
            f"检测到运行期卡死: {', '.join(stalled_subsystems) if stalled_subsystems else 'FXCRASH 看门狗超时'}"
        ),
    }


def _diagnose_prev_crash(pkg: Dict[str, Any]) -> Optional[Dict[str, Any]]:
    hdr = pkg["header"]
    tlvs = pkg["tlvs"]
    pcrs = tlvs.get("PCRS")
    prev_ev = [e for e in pkg["eva"] if e["id"] == EV_PREV_CRASH_BOOT]

    if hdr["trigger_kind"] != TRIG_PREV_CRASH and not pcrs and not prev_ev:
        return None

    evidence: List[str] = []
    if hdr["trigger_kind"] == TRIG_PREV_CRASH:
        evidence.append("trigger_kind=PREV_CRASH(5) (冷重启时发现上次会话未正常关闭，自动生成追认现场包)")
    if hdr["boot_kind"] == 3:
        evidence.append(f"boot_kind=COLD_ABNORMAL(3), prev_sess_state={hdr['prev_sess_state_name']}")

    prev_sess = pcrs.get("prev_sess") if pcrs else None
    last_op = pcrs.get("last_op") if pcrs else None

    if prev_sess and prev_sess.get("valid"):
        evidence.append(
            f"中断会话 SESS: boot_seq={prev_sess['boot_seq']}, state={prev_sess['state_name']}, "
            f"uptime={prev_sess['uptime_ms']}ms, warm_resumes={prev_sess['warm_resumes']}, "
            f"err_dumps={prev_sess['err_dumps']}"
        )

    crash_kind = "ABNORMAL_POWER_LOSS_OR_IDLE_HANG"
    summary = "上次会话异常中断（死机/自动重启/运行中拔电池），但无进行中的 LAST_OP 高危操作标记"
    if last_op and last_op.get("valid"):
        if last_op["in_progress"]:
            crash_kind = "HARD_FREEZE_IN_FLIGHT_OP"
            summary = (
                f"硬死机/强断电发生在高危操作 {last_op['op_name']} (stage={last_op['stage']}, "
                f"boot_seq={last_op['boot_seq']}, uptime={last_op['uptime_ms']}ms) 执行中途！"
            )
            evidence.append(
                f"LAST_OP.BIN ('ZLOP') 处于未完成状态 (in_progress=1): op={last_op['op_name']}({last_op['op_id']}), "
                f"stage={last_op['stage']}, arg0=0x{last_op['arg0']:X}, arg1=0x{last_op['arg1']:X}, "
                f"c2_state={last_op['c2_state']}({last_op['c2_state_name']}), "
                f"loader={last_op['loader_state_name']}, slot3='{last_op['slot3_magic_ascii']}'"
            )
        else:
            evidence.append(
                f"LAST_OP.BIN ('ZLOP') 已正常完成 (in_progress=0): 上次操作 op={last_op['op_name']} @ {last_op['uptime_ms']}ms"
            )

    return {
        "detected": True,
        "crash_kind": crash_kind,
        "prev_sess": prev_sess,
        "last_op": last_op,
        "evidence": evidence,
        "summary": summary,
    }


def _diagnose_preview_tearing(pkg: Dict[str, Any]) -> Optional[Dict[str, Any]]:
    pv = pkg["tlvs"].get("PVTR")
    pv_evs = [
        e for e in pkg["eva"]
        if e["id"] in (EV_PV_SCAN_OVERLAP, EV_PV_L0_TEAR_DROP, EV_PV_LIVE_TORN)
    ]
    wrap_cnt = pv.get("stock_scan_wrap_cnt", 0) if pv else 0
    mid_cnt = pv.get("disp_mid_vsync_flip_cnt", 0) if pv else 0
    gap40_cnt = pv.get("isp_gap_40ms_cnt", 0) if pv else 0
    gap25_cnt = pv.get("isp_gap_25ms_cnt", 0) if pv else 0
    vgap25_cnt = pv.get("vsync_gap_25ms_cnt", 0) if pv else 0
    l0_copy_aborts = pv.get("l0_copy_tear_aborts", 0) if pv else 0
    l0_lag0_drops = pv.get("l0_lag0_tear_drops", 0) if pv else 0
    l0_lock_fails = pv.get("l0_pool_lock_fails", 0) if pv else 0
    lp_wrap_drops = pv.get("lp_pool_wrap_drops", 0) if pv else 0
    lp_torn_drops = pv.get("lp_fr_torn_drops", 0) if pv else 0

    total_anom = (
        wrap_cnt + mid_cnt + gap40_cnt + l0_copy_aborts + l0_lag0_drops
        + l0_lock_fails + lp_wrap_drops + lp_torn_drops
    )
    if total_anom == 0 and not pv_evs:
        return None

    causes: List[str] = []
    evidence: List[str] = []
    st = pv.get("state", {}) if pv else {}

    if wrap_cnt > 0:
        causes.append("STOCK_SCAN_WRAP")
        evidence.append(
            f"原厂 C0 6槽 Pool 0 DMA 环追尾覆盖正在扫屏的 DISP_CACHE_DESC: "
            f"stock_scan_wrap_cnt={wrap_cnt}, max_scan_ring_dist={pv.get('max_scan_ring_dist', 0)}, "
            f"pool0_nbufs_seen={pv.get('pool0_nbufs_seen', 0)} (直接导致上下半屏水平撕裂)"
        )
    if mid_cnt > 0:
        causes.append("MID_VSYNC_FLIP")
        evidence.append(
            f"同一硬件 VSync 周期内发生多次 Layer 0 显示翻页: disp_mid_vsync_flip_cnt={mid_cnt}"
        )
    if gap40_cnt > 0:
        causes.append("ISP_GAP_40MS")
        evidence.append(
            f"APPLV 入队线程出现 >=40ms 调度停顿: isp_gap_40ms_cnt={gap40_cnt} "
            f"(25..40ms={gap25_cnt}, isp_max_dt={pv.get('isp_max_dt_us', 0)}us, "
            f"vsync_gap_25ms={vgap25_cnt}, vsync_max_dt={pv.get('vsync_max_dt_us', 0)}us) — "
            f"120Hz 下 >41.7ms 即跨过 5 帧安全窗口触发果冻跳帧与 DMA 环追尾"
        )
    if l0_copy_aborts > 0 or l0_lag0_drops > 0 or l0_lock_fails > 0:
        causes.append("LAYER0_TEAR_GUARD")
        ti = pv.get("l0_last_tear_info", {}) if pv else {}
        evidence.append(
            f"Layer 0 源撕裂门禁/锁竞争统计: copy_tear_aborts={l0_copy_aborts}, "
            f"lag0_tear_drops={l0_lag0_drops}, recycled_skips={pv.get('l0_recycled_skips', 0)}, "
            f"pool_lock_waits={pv.get('l0_pool_lock_waits', 0)}, pool_lock_fails={l0_lock_fails}, "
            f"last_tear={ti.get('route_name', '?')}:{ti.get('plane', '?')}@row={ti.get('row', 0)}/band={ti.get('band', 0)}"
        )
    if lp_wrap_drops > 0 or lp_torn_drops > 0:
        causes.append("LIVEPHOTO_TEAR_DROP")
        tm = pv.get("lp_last_torn_masks", {}) if pv else {}
        evidence.append(
            f"Live Photo P0TP 撕裂拦截: lp_pool_wrap_drops={lp_wrap_drops}, "
            f"lp_fr_torn_drops={lp_torn_drops} (masks Y={tm.get('y_mask')}, UV={tm.get('uv_mask')})"
        )
    if st:
        evidence.append(
            f"异常现场状态快照: route={st.get('route_name')} 120Hz={int(st.get('isp_120hz', False))} "
            f"L0={int(st.get('layer0_active', False))} LUT={int(st.get('lut_active', False))} "
            f"HDF={st.get('hdf_level', 0)} Grain={st.get('grain_level', 0)} "
            f"LivePhoto={int(st.get('livephoto_active', False))} | "
            f"C2={st.get('c2_active_model_name', 'NONE')}(ho_busy={int(st.get('c2_ho_busy', False))}, "
            f"ho_defers>0={int(st.get('c2_ho_defers_nonzero', False))}, "
            f"tear_skips>0={int(st.get('c2_tear_skips_nonzero', False))}) "
            f"FP(mode={st.get('fp_mode', 0)}, lock_skips>0={int(st.get('fp_pool_lock_skips_nonzero', False))})"
        )
    for ev in pv_evs:
        evidence.append(f"1Hz 遥测告警 EVA {ev['name']} @ {ev['ts_ms']}ms: {ev['summary']}")

    visible_tear = (wrap_cnt + mid_cnt + gap40_cnt + l0_lock_fails) > 0
    severity = "VISIBLE_TEAR_OR_JELLY" if visible_tear else "GUARD_INTERCEPTED_CLEANLY"
    if visible_tear:
        summary = (
            f"捕获到可见预览撕裂/果冻根因信号 ({', '.join(causes)}): "
            f"scan_wrap={wrap_cnt}, mid_vsync={mid_cnt}, isp_gap>=40ms={gap40_cnt}, "
            f"last_anom={pv.get('last_anom_kind_name', 'N/A') if pv else 'EVA'}"
        )
    else:
        summary = (
            f"捕获到源缓冲 DMA 竞争但已被门禁无损拦截 ({', '.join(causes)}): "
            f"l0_aborts={l0_copy_aborts + l0_lag0_drops}, lp_drops={lp_wrap_drops + lp_torn_drops}"
        )

    return {
        "detected": True,
        "severity": severity,
        "causes": causes,
        "state": st,
        "evidence": evidence,
        "summary": summary,
    }


def _diagnose_af_and_dual_model(pkg: Dict[str, Any]) -> Optional[Dict[str, Any]]:
    """Analyze AFDM + AFST + AFB1 + EV_AF_DUAL_ERR for actionable dual-model & AF strategy insights."""
    tlvs = pkg["tlvs"]
    hdr = pkg["header"]
    afdm = tlvs.get("AFDM")
    afst = tlvs.get("AFST")
    afb1 = tlvs.get("AFB1", {})
    af_dual_evs = [e for e in pkg["eva"] if e["id"] == EV_AF_DUAL_ERR]

    c2c = afdm.get("core2_coord", {}) if afdm else {}
    rb = c2c.get("route_b", {})
    ahd = afdm.get("auto_hd", {}) if afdm else {}
    bd = afdm.get("birds_dual", {}) if afdm else {}
    pd = afdm.get("people_dual", {}) if afdm else {}
    pd_drops = pd.get("drops", {})
    fc2z_live = pd.get("fc2z_live", {})
    ad = afdm.get("animal_dual", {}) if afdm else {}

    zsp = afst.get("subject_policy", {}) if afst else {}
    cvt = afst.get("cv_thresh", {}) if afst else {}
    cvt_s1 = cvt.get("s1", {})
    cvt_s2 = cvt.get("s2", {})
    b1l4 = afst.get("b1_l4_sync", {}) if afst else {}
    osb = afst.get("osd_bias", {}) if afst else {}
    pln = afst.get("airplane_stab", {}) if afst else {}

    afdm_active = bool(
        afdm and (
            afdm.get("present")
            or c2c.get("active_model", 0) != 0
            or c2c.get("active_30hz_ticks_ok", 0) > 0
            or c2c.get("m1_load_err", 0) not in (0, 11)
            or rb.get("veh_state", 0) != 0
            or rb.get("ani_state", 0) != 0
            or ahd.get("frames_ok", 0) > 0
            or ahd.get("frames_err", 0) > 0
            or bd.get("real_nn_frames", 0) > 0
            or bd.get("c2_err_count", 0) > 0
            or pd.get("b1_hook_calls", 0) > 0
            or pd.get("c2_err_count", 0) > 0
            or pd.get("bundle_mismatch_flags", 0) != 0
            or ad.get("s36_runs", 0) > 0
            or ad.get("last_err", 0) != 0
            or ad.get("active", False)
        )
    )
    afst_active = bool(
        afst and (
            afst.get("present")
            or zsp.get("hook_calls", 0) > 0
            or cvt_s1.get("calls", 0) > 0
            or cvt_s2.get("calls", 0) > 0
            or b1l4.get("l4_hook_calls", 0) > 0
            or osb.get("total_calls", 0) > 0
            or pln.get("cockpit_refines", 0) > 0
            or pln.get("cockpit_holds", 0) > 0
            or pln.get("whole_steers", 0) > 0
        )
    )
    if not afdm_active and not afst_active and not af_dual_evs:
        return None

    # Determine active pipeline
    c2_mdl = c2c.get("active_model", 0)
    if c2_mdl != 0:
        active_pipeline = c2c.get("active_model_name", f"MODEL_{c2_mdl}")
    elif ahd.get("frames_ok", 0) > 0 or ahd.get("frames_err", 0) > 0:
        active_pipeline = "AUTO_HD(M1U480)"
    elif bd.get("real_nn_frames", 0) > 0 or bd.get("b1_real_nn_applied", 0) > 0:
        active_pipeline = "BIRD_C2"
    elif pd.get("fc2z_b1_entries", 0) > 0 or fc2z_live.get("active", False):
        active_pipeline = "FACE_C2"
    elif ad.get("s36_runs", 0) > 0 or ad.get("active", False):
        active_pipeline = "ANI_C2"
    elif pln.get("cockpit_refines", 0) > 0 or pln.get("cockpit_holds", 0) > 0 or pln.get("whole_steers", 0) > 0:
        active_pipeline = "AIRPLANE_PLN1"
    elif c2c.get("m1_load_err", 0) == 2 or ad.get("last_err", 0) != 0 or pd.get("bundle_mismatch_flags", 0) != 0:
        active_pipeline = "SINGLE_MODEL_FALLBACK"
    else:
        active_pipeline = "AF_STRATEGY_ONLY"

    findings: List[str] = []
    recs: List[str] = []

    def add_rec(r: str) -> None:
        if r not in recs:
            recs.append(r)

    # 1. Dual-Model Fallback / Missing Bundle / Route-B Rejection
    m1_lerr = c2c.get("m1_load_err", 0)
    ac2z_err = ad.get("last_err", 0)
    ppl_mismatch = pd.get("bundle_mismatch_flags", 0)
    rb_veh_rej = rb.get("veh_state", 0) == 2
    rb_ani_rej = rb.get("ani_state", 0) == 2
    rb_err = rb.get("last_err", 0)
    c2_errs_total = ahd.get("frames_err", 0) + bd.get("c2_err_count", 0) + pd.get("c2_err_count", 0)

    if m1_lerr == 2:
        findings.append(
            "双模型回退 (M1 ABSENT): M1 增强模型加载返回 ABSENT(2)，当前退化为单模型 Core 1 IPU 检测，未启用 Core 2 高分协同。"
        )
        add_rec("检查卡内 FWEXT\\ 目录下是否齐全放置 M1U480.BIN / BIRD_C2.BIN / FACE_C2.BIN / ANI_C2.BIN 等 Core 2 协同模型包。")
    elif m1_lerr not in (0, 11):
        findings.append(
            f"双模型加载异常 (M1): m1_load_err={m1_lerr}({c2c.get('m1_load_err_name', m1_lerr)}), "
            f"m1_last_err={c2c.get('m1_last_err', 0)}，Core 2 协同可能已降级回退。"
        )
        add_rec("核对 M1U480.BIN / BIRD_C2.BIN 完整性 (CRC32/Manifest) 及 M1DIAG.REQ 配置，确认未触发安全回退。")
    if ac2z_err != 0:
        findings.append(
            f"动物双模型异常 (AC2Z): last_err={ac2z_err} (bundle_ready={int(ad.get('bundle_ready', False))})，"
            "动物高分眼部协同回退至单模型 Core 1 IPU。"
        )
        add_rec("检查卡内 FWEXT\\ANI_C2.BIN 是否存在且校验无损，并在切换主体模式后观察 Slot 29 恢复状态。")
    if ppl_mismatch != 0:
        findings.append(
            f"人物三引擎组合不匹配 (People Bundle Mismatch): bundle_mismatch_flags=0x{ppl_mismatch:04X}，"
            "GalleryV2 与当前加载的 FACENP/A1A/LAND5 指纹不一致。"
        )
        add_rec("核对卡内 FWEXT\\FACENP.BIN、FACEMDL_A1A.BIN 与 LAND5MDL.BIN 版本是否与 FACEGAL2.BIN 匹配，必要时重新同步模型包。")
    if rb_veh_rej or rb_ani_rej or rb_err != 0:
        findings.append(
            f"Route-B QData 热替换被拒绝 (ZRB1): veh_state={rb.get('veh_state_name', rb.get('veh_state'))}, "
            f"ani_state={rb.get('ani_state_name', rb.get('ani_state'))}, last_err={rb_err}（已安全保留原厂 ROM 权重）。"
        )
        add_rec("校验卡内 QDATA_VEH.BIN / QDATA_ANI.BIN 文件大小与 CRC32，避免使用已重定位或损坏的权重文件。")
    if c2_errs_total > 0:
        findings.append(
            f"Core 2 推理报错累计: auto_hd_err={ahd.get('frames_err', 0)}, "
            f"bird_c2_err={bd.get('c2_err_count', 0)}, ppl_c2_err={pd.get('c2_err_count', 0)}。"
        )
        add_rec("排查 Core 2 Slot 36 超时或邮箱竞争，检查对应模式模型文件与 RG45 隔离记录。")

    # 2. Core 2 Mailbox Staleness / Worker Tick Overrun
    ppl_over33 = pd.get("over_33ms_frames", 0)
    ppl_age_drop = pd_drops.get("age_drop", 0)
    bird_stale = bd.get("stale_drops", 0)
    bird_shed = bd.get("load_shed_skips", 0)
    ahd_stale = ahd.get("stale_drops", 0)
    ahd_tear = ahd.get("tear_skips", 0)
    ahd_spikes = ahd.get("spikes_gt20ms", 0)
    ahd_l0_fb = ahd.get("l0_fallback_cnt", 0)
    ho_defers = c2c.get("handoff_defers", 0)

    if (
        ppl_over33 > 0 or ppl_age_drop > 0 or bird_stale > 0 or bird_shed > 0
        or ahd_stale > 0 or ahd_tear > 0 or ahd_spikes > 0 or ahd_l0_fb > 0
    ):
        findings.append(
            f"Core 2 邮箱过期 / 30Hz 帧预算超限: ppl_over_33ms={ppl_over33} (ewma={pd.get('ewma_tick_us', 0)}us, "
            f"age_drop={ppl_age_drop}), bird_stale={bird_stale} (shed={bird_shed}, ewma={bd.get('ewma_total_us', 0)}us), "
            f"auto_hd(e2e={ahd.get('e2e_us', 0)}us, crop={ahd.get('crop_us', 0)}us, infer={ahd.get('infer_us', 0)}us, "
            f"stale={ahd_stale}, tear_skips={ahd_tear}, spikes>20ms={ahd_spikes}, l0_fb={ahd_l0_fb}, ho_defers={ho_defers})。"
        )
        add_rec("Core 2 推理或裁剪落后于 30 Hz AF 帧节奏：建议检查裁剪带宽、Layer 0 条带拷贝预算及多引擎减载 (load-shedding) 门限。")

    # 3. Eye Geometry / Twig Veto Ratio
    bird_strict_v = bd.get("strict_eye_vetoes", 0)
    bird_subj_v = bd.get("subj_confirm_vetoes", 0)
    bird_eye_fb = bd.get("eye_fallbacks", 0)
    bird_applied = bd.get("b1_real_nn_applied", 0)
    w2_twig_v = afb1.get("wave2_twig_vetoes", 0)
    w2_eye_h = afb1.get("wave2_eye_hits", 0)
    ppl_geom_rej = pd.get("fc2z_b1_geom_rejects", 0)
    ppl_eye_ref = pd.get("fc2z_b1_eye_refines", 0)
    ppl_rescues = pd.get("fc2z_b1_rescues", 0)
    ani_geom_rej = ad.get("b1_geom_rejects", 0)
    ani_eye_ref = ad.get("b1_eye_refines", 0)
    ani_rescues = ad.get("b1_rescues", 0)

    total_vetoes = bird_strict_v + bird_subj_v + w2_twig_v + ppl_geom_rej + ani_geom_rej
    total_eye_refines = bird_applied + w2_eye_h + ppl_eye_ref + ani_eye_ref
    if total_vetoes > 0 or total_eye_refines > 0 or ppl_rescues > 0 or ani_rescues > 0:
        if total_vetoes > 0 and total_eye_refines == 0:
            findings.append(
                f"眼部几何 / 树枝误检门禁拦截偏严: 总拦截={total_vetoes} "
                f"(bird_strict={bird_strict_v}, bird_subj_confirm={bird_subj_v}, twig={w2_twig_v}, "
                f"ppl_geom={ppl_geom_rej}, ani_geom={ani_geom_rej})，但有效眼部精修=0 (bird_eye_fb={bird_eye_fb})。"
            )
            add_rec("拦截数较高且无有效眼部精修：请检查被摄主体眼部像素尺寸、Core 2 放大裁剪倍率 (zoom_x) 以及眼部几何容差门限是否过严。")
        elif total_vetoes > 0:
            findings.append(
                f"眼部几何 / 树枝反误检工作正常: 拦截背景/异常眼={total_vetoes} "
                f"(bird_strict={bird_strict_v}, bird_subj_confirm={bird_subj_v}, twig={w2_twig_v}, "
                f"ppl_geom={ppl_geom_rej}, ani_geom={ani_geom_rej})，同时完成眼部精修={total_eye_refines} "
                f"(bird_nn={bird_applied}, w2_eye={w2_eye_h}, ppl_ref={ppl_eye_ref}/rescue={ppl_rescues}, "
                f"ani_ref={ani_eye_ref}/rescue={ani_rescues})。"
            )
        else:
            findings.append(
                f"双模型眼部精修与救援活跃: 眼部精修={total_eye_refines} "
                f"(bird_nn={bird_applied}, ppl_ref={ppl_eye_ref}/rescue={ppl_rescues}, "
                f"ani_ref={ani_eye_ref}/rescue={ani_rescues}, fc2z_zoom={fc2z_live.get('zoom_x', 0)}x, "
                f"ac2z_zoom={ad.get('zoom_x', 0)}x)。"
            )

    # 4. SubjectPolicy Decoy & Occlusion Behavior (ZSP1)
    if zsp.get("hook_calls", 0) > 0:
        depth_blk = zsp.get("depth_decoy_blocks", 0)
        decoy_blk = zsp.get("decoy_blocks", 0)
        coast_h = zsp.get("coast_holds", 0)
        coast_r = zsp.get("coast_reacqs", 0)
        xgid_r = zsp.get("cross_gid_reacqs", 0)
        anat_h = zsp.get("anat_lock_holds", 0)
        sticky_h = zsp.get("sticky_holds", 0)
        pan_sw = zsp.get("pan_switches", 0)
        findings.append(
            f"主体策略防干扰与遮挡滑行 (ZSP1, profile={zsp.get('profile_name')}): "
            f"calls={zsp.get('hook_calls', 0)}, sticky_holds={sticky_h}, "
            f"37x25深度防抢焦={depth_blk}, 诱饵拦截={decoy_blk}, "
            f"4D遮挡滑行={coast_h} -> 重捕(coast={coast_r}, cross_gid={xgid_r}), "
            f"解剖姿态锁={anat_h}, 摇拍切主={pan_sw}, P4(fast={zsp.get('p4_fast_releases', 0)}, "
            f"blink_hold={zsp.get('p4_blink_holds', 0)})。"
        )
        if coast_h > 0 and (coast_r + xgid_r) == 0:
            add_rec("ZSP1 发生遮挡滑行但未触发重捕 (coast_reacqs+cross_gid_reacqs=0)：若主体经常短暂穿障脱锁，可适当放宽遮挡记忆帧数或重捕半径。")

    # 5. Birds Dual-Threshold (800 Standby vs 600/400 AF-ON) & CVT1 Admission
    s1_calls = cvt_s1.get("calls", 0)
    s2_calls = cvt_s2.get("calls", 0)
    if s1_calls > 0 or s2_calls > 0:
        s1_rej = cvt_s1.get("rejects", 0)
        s1_adm = cvt_s1.get("admits", 0)
        afon_frames = cvt.get("birds_afon_frames", 0)
        cvt_subj = cvt.get("last_subj_mode", 0)
        cvt_subj_name = cvt.get("last_subj_mode_name", str(cvt_subj))
        findings.append(
            f"CV 门槛准入统计 (CVT1, mode={cvt_subj_name}, en={int(cvt.get('enabled', False))}): "
            f"S1(calls={s1_calls}, admit={s1_adm}, rej={s1_rej}, ovr={cvt_s1.get('overrides', 0)}, "
            f"d_adm=+{cvt_s1.get('delta_admits', 0)}/d_rej=+{cvt_s1.get('delta_rejects', 0)}, "
            f"th={cvt_s1.get('last_stock_th', 0)}->{cvt_s1.get('last_eff_th', 0)}, score={cvt_s1.get('last_score', 0)}), "
            f"S2(calls={s2_calls}, admit={cvt_s2.get('admits', 0)}, rej={cvt_s2.get('rejects', 0)}), "
            f"birds_afon_frames={afon_frames}。"
        )
        is_birds_mode = (cvt_subj == 5) or (hdr and hdr.get("subj_detect_mode") == 5)
        if is_birds_mode and s1_rej > 0 and afon_frames == 0:
            findings.append(
                f"飞鸟双门槛提醒 (Birds Idle 800/801 vs AF-ON 600/400): 飞鸟模式下 S1 拒绝 {s1_rej} 次 "
                f"(admit={s1_adm})，但全程未观测到 AF-ON 降阈帧 (birds_afon_frames=0) — 相机停留在待机高门槛 800 易漏检小鸟/远鸟。"
            )
            add_rec("飞鸟拍摄时请长按 AF-ON / 半按快门触发 600/400 降阈档，或在 CVT1 中微调飞鸟待机 (Idle) 准入门槛。")

    # 6. Airplane Canopy Stabilization (PLN1)
    pln_ref = pln.get("cockpit_refines", 0)
    pln_hold = pln.get("cockpit_holds", 0)
    pln_steer = pln.get("whole_steers", 0)
    if pln_ref > 0 or pln_hold > 0 or pln_steer > 0:
        findings.append(
            f"飞机座舱刚体稳框 (PLN1): cockpit_refines={pln_ref}, "
            f"cockpit_holds={pln_hold} (刚体座舱桥接短暂漏检), whole_steers={pln_steer}, "
            f"ref={pln.get('ref_kind_name', 'NONE')}, hold_ttl={pln.get('hold_ttl', 0)}, "
            f"coh_dir={pln.get('coh_dir', 0)}/streak={pln.get('coh_streak', 0)}。"
        )

    # 7. B1->L4 Sync & OSD Bias Canceller
    if b1l4.get("l4_hook_calls", 0) > 0 or osb.get("total_calls", 0) > 0:
        findings.append(
            f"B1->L4 对焦窗同步与 OSD 偏移补偿: B1L4(calls={b1l4.get('l4_hook_calls', 0)}, "
            f"hits={b1l4.get('l4_sync_hits', 0)}, eye_floor={b1l4.get('l4_eye_floor_hits', 0)}, "
            f"sens={b1l4.get('last_sensor_w', 0)}x{b1l4.get('last_sensor_h', 0)}), "
            f"OSB1(calls={osb.get('total_calls', 0)}, trk_corr={osb.get('trk_corrections', 0)}, "
            f"bias=({osb.get('bias_x_px', 0.0)}, {osb.get('bias_y_px', 0.0)})px)。"
        )

    # 8. 1 Hz AF_DUAL_ERR EVA events
    for ev in af_dual_evs:
        findings.append(f"1Hz 双模型异常事件 EVA {ev['name']} @ {ev['ts_ms']}ms: {ev['summary']}")

    if not findings:
        findings.append(
            f"双模型与对焦策略模块在线 (AFDM={afdm.get('present', []) if afdm else []}, "
            f"AFST={afst.get('present', []) if afst else []})，当前未见异常瓶颈。"
        )

    has_issue = bool(
        m1_lerr not in (0, 11) or ac2z_err != 0 or ppl_mismatch != 0 or rb_veh_rej or rb_ani_rej
        or c2_errs_total > 0 or ppl_over33 > 0 or ahd_spikes > 0 or af_dual_evs
        or (total_vetoes > 0 and total_eye_refines == 0)
    )
    if has_issue:
        summary = (
            f"双模型协同/对焦策略 [{active_pipeline}] 检测到性能瓶颈或降级信号 "
            f"(共 {len(findings)} 条诊断, {len(recs)} 条调优建议)"
        )
    else:
        summary = (
            f"双模型协同/对焦策略 [{active_pipeline}] 运行活跃 "
            f"(30Hz_ok={c2c.get('active_30hz_ticks_ok', 0)}, zsp_calls={zsp.get('hook_calls', 0)}, "
            f"cvt_s1={s1_calls})"
        )

    return {
        "detected": True,
        "active_pipeline": active_pipeline,
        "findings": findings,
        "tuning_recommendations": recs,
        "metrics": {
            "c2_active_model": c2c.get("active_model_name", "NONE"),
            "c2_active_30hz_ticks_ok": c2c.get("active_30hz_ticks_ok", 0),
            "c2_errors_total": c2_errs_total,
            "total_eye_vetoes": total_vetoes,
            "total_eye_refines": total_eye_refines,
            "zsp_depth_decoy_blocks": zsp.get("depth_decoy_blocks", 0),
            "zsp_coast_holds": zsp.get("coast_holds", 0),
            "zsp_coast_reacqs": zsp.get("coast_reacqs", 0) + zsp.get("cross_gid_reacqs", 0),
            "cvt_s1_calls": s1_calls,
            "cvt_s1_rejects": cvt_s1.get("rejects", 0),
            "cvt_birds_afon_frames": cvt.get("birds_afon_frames", 0),
            "pln_cockpit_holds": pln_hold,
        },
        "summary": summary,
    }


def _collect_non_enroll_findings(pkg: Dict[str, Any], f: Dict[str, Any]) -> List[str]:
    findings: List[str] = []
    hdr = pkg["header"]
    tlvs = pkg["tlvs"]
    if hdr["boot_kind"] == 3:
        findings.append("本次会话启动检测到上次异常中断 (COLD_ABNORMAL: 上次会话仍为 OPEN 且 DRAM 清零)")
    for w in tlvs.get("CARD", {}).get("warnings", []):
        findings.append(f"卡目录/模型摆放异常: {w}")
    for ev in f["stall_eva_evs"]:
        findings.append(f"卡死告警 (EVA): {ev['name']} @ {ev['ts_ms']} ms ({ev['summary']})")
    for ev in f["stall_evb_evs"]:
        findings.append(f"卡死告警 (EVB): {ev['name']} @ {ev['ts_ms']} ms (err=0x{ev['err_code']:X})")
    wd = pkg["fxcrash"].get("watchdog")
    if wd and wd.get("valid") and wd.get("stalled_slots_mask"):
        findings.append(
            f"FXCRASH 看门狗告警: stalled_slots=0x{wd['stalled_slots_mask']:X} "
            f"({', '.join(wd['stalled_slot_names'])}), dumps={wd['dumps_written']}"
        )
    for hb in pkg["fxcrash"].get("heartbeats", []):
        if hb["busy"]:
            findings.append(
                f"FXCRASH 活跃心跳槽: {hb['slot_name']} stage={hb['stage_name']} "
                f"enter={hb['enter_ms']}ms progress={hb['progress_ms']}ms"
            )
    hda = tlvs.get("HDA1", {})
    if hda.get("last_error_raw", 0) or hda.get("commit_errors", 0) or hda.get("xm6_hung_quarantines", 0):
        findings.append(
            f"HDA1 异常计数: last_error={hda.get('last_error')}, "
            f"commit_errors={hda.get('commit_errors', 0)}, "
            f"xm6_hung_quarantines={hda.get('xm6_hung_quarantines', 0)}"
        )
    znf = tlvs.get("ZNF1", {})
    if znf.get("cfg_saves_err", 0):
        findings.append(f"配置保存失败累计: cfg_saves_err={znf['cfg_saves_err']}")
    pv_diag = _diagnose_preview_tearing(pkg)
    if pv_diag:
        findings.append(f"预览撕裂/果冻遥测 (PVTR): {pv_diag['summary']}")
    af_diag = _diagnose_af_and_dual_model(pkg)
    if af_diag and af_diag.get("tuning_recommendations"):
        findings.append(f"双模型/对焦策略诊断 (AFDM/AFST): {af_diag['summary']}")
    if hdr["eva_drops"] or hdr["evb_drops"]:
        findings.append(f"锁竞争丢事件计数: eva_drops={hdr['eva_drops']}, evb_drops={hdr['evb_drops']}")
    return findings


def classify_incident(pkg: Dict[str, Any]) -> Dict[str, Any]:
    """Evaluate all 11 §5.2 hypotheses + Phase 1.1 Card/Hang/Crash post-mortem."""
    f = _extract_incident_facts(pkg)
    ec = f["err_code"]
    sub = f["sub_lo"]
    c2 = f["c2_state"]
    ldr = f["loader_state"]
    latch = f["safe_rollback_latched"]
    rreason = f["route_reason"]
    s3_ascii = f["slot3_magic_ascii"]
    lm = f["latch_meta"]
    is_model = ec == PBF_MODEL
    is_multi = ec == PBF_MULTI_FACE
    card_warnings = pkg["tlvs"].get("CARD", {}).get("warnings", [])

    face_state_str = "/".join(f"{s['name'].split(':')[1]}={s['state_name']}" for s in f["face_slots"])
    uncommitted_str = ", ".join(f"{s['name']}({s['state_name']})" for s in f["uncommitted_face_slots"])
    open_fail_str = ", ".join(s["name"] for s in f["open_fail_face_slots"])

    results: List[Dict[str, Any]] = []

    def add_hyp(
        hid: str,
        title: str,
        score: int,
        matched: bool,
        sup: List[str],
        con: List[str],
        recommendation: str,
    ) -> None:
        results.append({
            "id": hid,
            "title": title,
            "score": max(0, min(100, score)),
            "matched": matched,
            "supporting_evidence": sup,
            "contradicting_evidence": con,
            "recommendation": recommendation,
        })

    # H1: Core 2 没有上电
    sup, con = [], []
    score = 0
    if is_model:
        if c2 != 2:
            score += 38
            sup.append(f"c2_state={c2} ({C2_STATE_NAMES.get(c2, c2)}, != 2 RUNNING)")
        else:
            con.append("c2_state=2 (Core 2 已处于运行态)")
        if f["all_face_committed"]:
            score += 22
            sup.append(f"3 个人脸模型均已提交 ({face_state_str})")
        else:
            con.append(f"存在未提交的人脸模型 ({uncommitted_str})，更接近 H1+H2 或加载故障")
        if sub == 11:
            score += 20
            sup.append("err_code=PBF_MODEL(6), subcode=11 (BACKEND_NOT_NEUPRO_XL)")
        else:
            con.append(f"subcode={sub} ({PBF_MODEL_SUBCODE_NAMES.get(sub, sub)}) != 11")
        if rreason == 2:
            score += 16
            sup.append("router_last_reason=2 (FALLBACK_VIDEO: Core 2 未就绪)")
        else:
            con.append(f"router_last_reason={rreason} ({ROUTE_REASON_NAMES.get(rreason, rreason)}) != 2")
        if f["router_breaker_tripped"] or f["c2_quarantine_active"]:
            score -= 10
            con.append(
                f"同时存在熔断/隔离残留 (breaker={f['router_breaker_tripped']}, "
                f"c2_quarantine={f['c2_quarantine_active']})，需排查 H3 叠加"
            )
        if f["slot3_magic"] == MAGIC_Z8BN:
            score -= 10
            con.append("Slot 3 当前仍是鸟类模型 'Z8BN'，存在 H5 叠加信号")
        if latch:
            score -= 8
            con.append(f"safe_rollback_latched={latch} (存在回滚锁存，需排查 H6/H7)")
        if f["c2_changed_after"]:
            con.append(f"报错瞬间 c2_state={c2}，但写包时已变为 {f['hdr_c2_state']}")
        if any(e["id"] == EV_HEAL_NEED_LV for e in f["heal_evs"]):
            sup.append("后置恢复记录了 HEAL_NEED_LV (确认 c2_state != 2)")
    else:
        con.append(f"错误码为 {PBF_ERR_NAMES.get(ec, ec)}({ec})，非 PBF_MODEL(6)")
    add_hyp(
        "H1",
        "Core 2 没有上电",
        score,
        is_model and c2 != 2 and f["all_face_committed"] and sub == 11,
        sup,
        con,
        "按 §5.4 提示用户返回实时取景界面触发 Core 2 上电后再重试注册；主线排查回放/待机/视频切回时的 Core 2 上电时机。",
    )

    # H2: 模型回滚后没有恢复
    sup, con = [], []
    score = 0
    if is_model:
        if c2 == 2:
            score += 22
            sup.append("c2_state=2 (Core 2 已正常运行)")
        else:
            con.append(f"c2_state={c2} (!=2)，存在 Core 2 未上电叠加，更符合 H1+H2")
        if 5 <= sub <= 9:
            score += 26
            sup.append(f"subcode={sub} ({PBF_MODEL_SUBCODE_NAMES.get(sub, sub)}) 位于模型未就绪区间 5–9")
        else:
            con.append(f"subcode={sub} 不在 5–9 区间")
        if f["rollback_total"] > 0 or f["ldr_rb_evs"]:
            score += 24
            sup.append(f"rollback_total={f['rollback_total']} (发生过模型回滚)")
        else:
            con.append("rollback_total=0 且无 LDR_ROLLBACK 事件，无回滚证据")
        if f["rolled_back_face_slots"]:
            score += 22
            sup.append(f"人脸模型槽处于已回滚/回滚中: {uncommitted_str}")
        elif f["uncommitted_face_slots"]:
            score += 10
            sup.append(f"人脸模型槽未提交: {uncommitted_str}")
            con.append("未提交的人脸槽状态不是 ROLLED_BACK(5)，可能从未成功加载")
        else:
            con.append(f"3 个人脸模型槽均已 COMMITTED ({face_state_str})")
        if ldr == LDR_WAIT_QUIESCE_ROLLBACK:
            score -= 28
            con.append("loader_state=WAIT_QUIESCE_ROLLBACK(4)，属于更具体的 H6 (回滚卡住)")
        if ldr == LDR_IDLE and latch == 1 and sub in (6, 7):
            score -= 26
            con.append("loader_state=IDLE 且 safe_rollback_latched=1，属于更具体的 H7 (锁存残留)")
        if f["wrong_drive_reasons"]:
            score -= 26
            con.append(f"存在跨卡错误 ({'; '.join(f['wrong_drive_reasons'])})，属于更具体的 H4")
    else:
        con.append(f"错误码为 {PBF_ERR_NAMES.get(ec, ec)}({ec})，非 PBF_MODEL(6)")
    add_hyp(
        "H2",
        "模型回滚后没有恢复",
        score,
        is_model and c2 == 2 and (5 <= sub <= 9) and (f["rollback_total"] > 0 or bool(f["rolled_back_face_slots"])),
        sup,
        con,
        "检查 STANDBY_QUIESCE 触发回滚后的自动重排队路径，确认 HEAL_REQUEUE 后重试是否恢复。",
    )

    # H1+H2: Core 2 未上电叠加模型未提交
    sup, con = [], []
    score = 0
    if is_model:
        if c2 != 2:
            score += 36
            sup.append(f"c2_state={c2} ({C2_STATE_NAMES.get(c2, c2)}, != 2)")
        else:
            con.append("c2_state=2 (Core 2 已上电，不符合 H1+H2)")
        if f["uncommitted_face_slots"]:
            score += 32
            sup.append(f"存在未提交的人脸模型槽: {uncommitted_str}")
        else:
            con.append(f"3 个人脸模型均已 COMMITTED ({face_state_str})，属纯 H1")
        if 5 <= sub <= 9:
            score += 27
            sup.append(f"subcode={sub} ({PBF_MODEL_SUBCODE_NAMES.get(sub, sub)}) 在 5–9 区间（因先查模型后查后端而掩盖了子码 11）")
        else:
            con.append(f"subcode={sub} 不在 5–9 区间")
        if f["rollback_total"] > 0:
            sup.append(f"rollback_total={f['rollback_total']} (模型此前经历过回滚)")
        if ldr == LDR_WAIT_QUIESCE_ROLLBACK and latch:
            score -= 10
            con.append("同时存在 H6 特征 (WAIT_QUIESCE_ROLLBACK + latch=1)")
        if ldr == LDR_IDLE and latch and sub in (6, 7):
            score -= 8
            con.append("同时存在 H7 特征 (IDLE + safe_rollback_latched=1)")
        if f["wrong_drive_reasons"]:
            score -= 10
            con.append(f"同时存在 H4 错卡排队特征 ({'; '.join(f['wrong_drive_reasons'])})")
    else:
        con.append(f"错误码为 {PBF_ERR_NAMES.get(ec, ec)}({ec})，非 PBF_MODEL(6)")
    add_hyp(
        "H1+H2",
        "Core 2 未上电且模型未提交 (两者同时存在)",
        score,
        is_model and c2 != 2 and bool(f["uncommitted_face_slots"]) and (5 <= sub <= 9),
        sup,
        con,
        "按 §5.1/§5.4：仅重装模型后会退化为 H1，必须先返回拍摄界面让 Core 2 上电并恢复模型后再重试。",
    )

    # H3: 熔断或隔离残留
    sup, con = [], []
    score = 0
    if is_model:
        if sub == 11:
            score += 24
            sup.append("subcode=11 (BACKEND_NOT_NEUPRO_XL)")
        else:
            con.append(f"subcode={sub} != 11")
        if rreason == 6:
            score += 40
            sup.append("router_last_reason=6 (FALLBACK_BREAKER: 熔断/隔离)")
        else:
            con.append(f"router_last_reason={rreason} ({ROUTE_REASON_NAMES.get(rreason, rreason)}) != 6")
        if f["router_breaker_tripped"] or f["c2_quarantine_active"]:
            score += 32
            sup.append(
                f"熔断/隔离标志置位 (router_breaker_tripped={f['router_breaker_tripped']}, "
                f"c2_quarantine_active={f['c2_quarantine_active']}, "
                f"RG45.quarantine_trips={f['rg45_quarantine_trips']})"
            )
        else:
            con.append("router_breaker_tripped=0 且 c2_quarantine_active=0 (写包时未见激活态熔断/隔离)")
        if c2 != 2:
            score -= 12
            con.append(f"c2_state={c2} (!=2)，需同时留意 Core 2 供电状态")
        if f["slot3_magic"] == MAGIC_Z8BN:
            score -= 8
            con.append("Slot 3 标记为 'Z8BN'，存在 H5 叠加可能")
    else:
        con.append(f"错误码为 {PBF_ERR_NAMES.get(ec, ec)}({ec})，非 PBF_MODEL(6)")
    add_hyp(
        "H3",
        "熔断或隔离残留",
        score,
        is_model and sub == 11 and (rreason == 6 or bool(f["router_breaker_tripped"]) or bool(f["c2_quarantine_active"])),
        sup,
        con,
        "按 §5.4 仅记录不强制清熔断；结合 RG45.c2_quarantine_seq 与时间线排查此前哪次 Core 2 Slot 35 超时触发了隔离。",
    )

    # H4: 从错误的卡读模型
    sup, con = [], []
    score = 0
    dual_card_preempt = any("抢占了 B 卡" in w for w in card_warnings)
    if is_model:
        if f["wrong_drive_reasons"]:
            score += 52
            sup.extend(f["wrong_drive_reasons"])
        elif dual_card_preempt:
            score += 48
            sup.append("CARD 物理双卡审计: A 卡存在空 FWEXT 抢占 B 卡模型")
        else:
            con.append(
                f"未见盘符不一致 (active_drive={f['active_drv']}, loader_queue_drive={f['queue_drv']})"
            )
        if f["open_fail_face_slots"]:
            score += 36
            sup.append(f"人脸模型槽最近错误为 OPEN_FAIL(3): {open_fail_str}")
        elif f["open_fail_any_slots"]:
            score += 22
            sup.append("存在非人脸槽 OPEN_FAIL(3): " + ", ".join(s["name"] for s in f["open_fail_any_slots"]))
            con.append("人脸模型槽 1..3 本身未报告 OPEN_FAIL(3)")
        else:
            con.append("所有模型槽均无 OPEN_FAIL(3) 错误记录")
        if f["uncommitted_face_slots"] and (5 <= sub <= 10):
            score += 9
            sup.append(f"人脸模型未就绪 (subcode={sub}, {uncommitted_str})")
        elif f["all_face_committed"]:
            score -= 15
            con.append("3 个人脸模型均已提交，无缺模型阻塞")
        if c2 != 2:
            score -= 8
            con.append(f"c2_state={c2} (!=2)，同时存在 Core 2 未上电")
    else:
        con.append(f"错误码为 {PBF_ERR_NAMES.get(ec, ec)}({ec})，非 PBF_MODEL(6)")
    add_hyp(
        "H4",
        "从错误的卡读模型",
        score,
        is_model and (bool(f["wrong_drive_reasons"]) or dual_card_preempt) and (bool(f["open_fail_face_slots"]) or bool(f["uncommitted_face_slots"])),
        sup,
        con,
        "核对双卡 CARD/CSL1 分类与 z8_allinone_ensure_face_models_queued() 传入盘符，清理空 FWEXT 目录或切换首选卡。",
    )

    # H5: Slot 3 仍是鸟类模型
    sup, con = [], []
    score = 0
    if is_model:
        if sub == 11:
            score += 22
            sup.append("subcode=11 (BACKEND_NOT_NEUPRO_XL)")
        else:
            con.append(f"subcode={sub} != 11")
        if rreason == 5:
            score += 34
            sup.append("router_last_reason=5 (FALLBACK_NO_MODEL: Slot 3 非 FACENP)")
        else:
            con.append(f"router_last_reason={rreason} ({ROUTE_REASON_NAMES.get(rreason, rreason)}) != 5")
        if f["slot3_magic"] == MAGIC_Z8BN:
            score += 40
            sup.append("slot3_magic='Z8BN' (BIRDNP 仍占用 DSP Slot 3)")
            if f["birdnp_committed"]:
                sup.append("Slot8:BIRDNP 状态为 COMMITTED")
        else:
            con.append(f"slot3_magic='{s3_ascii}' != 'Z8BN'")
        if c2 != 2:
            score -= 12
            con.append(f"c2_state={c2} (!=2)，同时存在 Core 2 未上电")
        if f["router_breaker_tripped"] or f["c2_quarantine_active"]:
            score -= 10
            con.append("同时存在熔断/隔离标志 (需排查 H3)")
    else:
        con.append(f"错误码为 {PBF_ERR_NAMES.get(ec, ec)}({ec})，非 PBF_MODEL(6)")
    add_hyp(
        "H5",
        "Slot 3 仍是鸟类模型 (BIRDNP 未切回 FACENP)",
        score,
        is_model and sub == 11 and f["slot3_magic"] == MAGIC_Z8BN,
        sup,
        con,
        "检查从飞鸟模式切入人脸注册时 Slot 3 热切换 (Z8BN -> Z8NP) 的触发与等待超时逻辑。",
    )

    # H6: 回滚卡住
    sup, con = [], []
    score = 0
    if is_model:
        if ldr == LDR_WAIT_QUIESCE_ROLLBACK:
            score += 44
            sup.append("loader_state=WAIT_QUIESCE_ROLLBACK(4)")
        else:
            con.append(f"loader_state={LOADER_STATE_NAMES.get(ldr, ldr)}({ldr}) != WAIT_QUIESCE_ROLLBACK(4)")
        if latch == 1:
            score += 20
            sup.append("safe_rollback_latched=1")
        else:
            con.append("safe_rollback_latched=0")
        if f["quiesce_busy_waits"] > 0:
            score += 18
            if f["qwaits_increasing"]:
                sup.append(f"quiesce_busy_waits 持续递增: {f['wait_qwaits_seq']} (当前 {f['quiesce_busy_waits']})")
            else:
                sup.append(f"quiesce_busy_waits={f['quiesce_busy_waits']} (> 0，静默等待被阻塞)")
        else:
            con.append("quiesce_busy_waits=0，未观测到静默等待阻塞计数")
        if sub == 5:
            score += 15
            sup.append("subcode=5 (LOADER_NOT_IDLE)")
        else:
            con.append(f"subcode={sub} != 5")
        if f["any_rollback_pending"]:
            sup.append("存在未完成的 slot rollback_pending / ROLLING_BACK 状态")
        if c2 != 2:
            score -= 8
            con.append(f"c2_state={c2} (!=2)，同时存在 Core 2 未上电")
    else:
        con.append(f"错误码为 {PBF_ERR_NAMES.get(ec, ec)}({ec})，非 PBF_MODEL(6)")
    add_hyp(
        "H6",
        "模型回滚卡住 (等待静默超时)",
        score,
        is_model and ldr == LDR_WAIT_QUIESCE_ROLLBACK and latch == 1,
        sup,
        con,
        "按 §5.4 绝不强行清锁存；查看 RG45.active_owners 与 c2_fw_fault_mb.mb_idle 定位是哪个读者租约或 Core 2 邮箱阻断了静默。",
    )

    # H7: 锁存残留
    sup, con = [], []
    score = 0
    if is_model:
        if ldr == LDR_IDLE:
            score += 24
            sup.append("loader_state=IDLE(0)")
        else:
            con.append(f"loader_state={LOADER_STATE_NAMES.get(ldr, ldr)}({ldr}) != IDLE(0)")
        if latch == 1:
            score += 42
            sup.append("safe_rollback_latched=1 (加载器已空闲但锁存未清除)")
        else:
            con.append("safe_rollback_latched=0")
        if sub in (6, 7):
            score += 24
            sup.append(f"subcode={sub} ({PBF_MODEL_SUBCODE_NAMES.get(sub, sub)}) 符合锁存阻断重加载特征")
        else:
            con.append(f"subcode={sub} 不在 6 或 7")
        if not f["any_rollback_pending"]:
            score += 6
            sup.append("各模型槽无 rollback_pending 待办，确认系残留锁存而非进行中回滚")
        else:
            score -= 22
            con.append("存在未完成的 rollback_pending，更接近 H6 而非纯粹 H7 残留")
        if f["retry_observed"]:
            sup.append("日志显示多次重试仍停留在相同锁存失败")
        if f["standby_quiesce"]:
            score -= 10
            con.append("当前 standby_quiesce != 0 (仍处于休眠静默态)")
        if c2 != 2:
            score -= 10
            con.append(f"c2_state={c2} (!=2)，同时存在 Core 2 未上电")
    else:
        con.append(f"错误码为 {PBF_ERR_NAMES.get(ec, ec)}({ec})，非 PBF_MODEL(6)")
    add_hyp(
        "H7",
        "回滚锁存残留 (IDLE 下 safe_rollback_latched=1)",
        score,
        is_model and ldr == LDR_IDLE and latch == 1 and sub in (6, 7) and not f["any_rollback_pending"],
        sup,
        con,
        "符合 §5.4 H7 安全自愈条件（诊断版应在写盘后自动清锁存并重排队）；主线修复 request_rollback() 无已提交模型时的锁存清理。",
    )

    # H8: PBJ_LOAD 加载阶段即失败
    sup, con = [], []
    score = 0
    if is_model:
        if 17 <= sub <= 20:
            score += 92
            sup.append(
                f"err_code=PBF_MODEL(6), subcode={sub} ({PBF_MODEL_SUBCODE_NAMES.get(sub, sub)}) "
                "属于 PBJ_LOAD 阶段前置错误 (17..20)"
            )
            if not f["enr_wait_evs"]:
                score += 4
                sup.append("无 ENR_WAIT 等待记录，确认在进入 pbf_infer_body() 推理前即返回")
            else:
                score -= 6
                con.append(f"检测到 {len(f['enr_wait_evs'])} 条 ENR_WAIT 事件（可能来自前一次注册尝试）")
            if c2 != 2:
                con.append(f"注: 当前 c2_state={c2} (!=2)，解决 PBJ_LOAD 问题后仍需确认 Core 2 上电")
        else:
            con.append(f"subcode={sub} 不在 PBJ_LOAD 补充子码 17–20 范围内")
    else:
        con.append(f"错误码为 {PBF_ERR_NAMES.get(ec, ec)}({ec})，非 PBF_MODEL(6)")
    add_hyp(
        "H8",
        "PBJ_LOAD 加载阶段即失败 (未进入推理)",
        score,
        is_model and (17 <= sub <= 20),
        sup,
        con,
        "检查 ext_cfg.c PBJ_LOAD 阶段对应子码 (17=人脸库配对恢复/18=模块未就绪/19=保险库载入/20=用户取消) 的卡文件与初始化顺序。",
    )

    # M1: 拍照注册快门前 NPU 锁存框无效
    sup, con = [], []
    score = 0
    if is_multi:
        score += 36
        sup.append("err_code=PBF_MULTI_FACE(20)")
        if not lm["valid"] or lm["missing_frames"] > 0:
            score += 54
            if not lm["valid"]:
                sup.append("P0DC.npu_latch_meta valid=0 (快门前 NPU 锁存框无效)")
            if lm["missing_frames"] > 0:
                sup.append(f"P0DC.npu_latch_meta missing_frames={lm['missing_frames']} (> 0，锁存帧缺帧/过期)")
        else:
            con.append("P0DC.npu_latch_meta valid=1 且 missing_frames=0 (NPU 锁存有效且新鲜，更符合 M2)")
        if f["det_snap"] and f["det_snap"]["sub_reason"] == 2:
            sup.append("MFBX sub_reason=CPU_HAAR_NO_LATCH(2)")
        if f["det_count"] >= 2:
            score += 6
            sup.append(f"CPU 检测框数 det_count={f['det_count']} (>= 2)")
        elif f["det_count"] == 1:
            con.append("det_count=1 (< 2)，与 PBF_MULTI_FACE 存在偏差")
        if f["det_disjoint_ge_108"] is True:
            con.append(f"同时存在 >=108x108 第二框 {f['det_second_box_wh']}，可能叠加 M2 假脸")
    else:
        con.append(f"错误码为 {PBF_ERR_NAMES.get(ec, ec)}({ec})，非 PBF_MULTI_FACE(20)")
    add_hyp(
        "M1",
        "拍照注册快门前 NPU 锁存框无效",
        score,
        is_multi and (not lm["valid"] or lm["missing_frames"] > 0),
        sup,
        con,
        "排查快门前引导框 NPU 锁存刷新与缺失计数，避免锁存失效时退化为无 NPU 过滤的纯 CPU 检测。",
    )

    # M2: 拍照注册 CPU Haar 检测出假脸
    sup, con = [], []
    score = 0
    if is_multi:
        score += 32
        sup.append("err_code=PBF_MULTI_FACE(20)")
        if lm["valid"] and lm["missing_frames"] == 0:
            score += 38
            sup.append(
                f"P0DC.npu_latch_meta valid=1, missing_frames=0 "
                f"(has_eyes={int(lm['has_eyes'])}, gid={lm['gid']}，快门前 NPU 锁存有效且新鲜)"
            )
        else:
            con.append(
                f"NPU 锁存无效或存在缺帧 (valid={int(lm['valid'])}, missing_frames={lm['missing_frames']})，更符合 M1"
            )
        if f["det_count"] >= 2:
            score += 22
            sup.append(f"CPU Haar 检测数 det_count={f['det_count']} (>= 2)")
        else:
            con.append(f"det_count={f['det_count']} (< 2)")
        if f["det_disjoint_ge_108"] is True:
            score += 6
            src_tag = "MFBX" if f["det_snap"] else "ENR_DETECT"
            sup.append(f"{src_tag} 确认第二不相交检测框尺寸 {f['det_second_box_wh'][0]}x{f['det_second_box_wh'][1]} (>= 108x108)")
        elif f["det_disjoint_ge_108"] is False:
            score -= 20
            con.append(f"第二框尺寸 {f['det_second_box_wh']} < 108x108，与 M2 大假脸特征不符")
    else:
        con.append(f"错误码为 {PBF_ERR_NAMES.get(ec, ec)}({ec})，非 PBF_MULTI_FACE(20)")
    add_hyp(
        "M2",
        "拍照注册 CPU Haar 检测出假脸 (缺少 NPU 过滤)",
        score,
        is_multi and lm["valid"] and lm["missing_frames"] == 0 and f["det_count"] >= 2,
        sup,
        con,
        "主线为拍照注册 (pb_direct_shoot_work) 补齐与相册注册一致的 NPU 锁存交叉过滤，滤除 CPU Haar 背景误检框。",
    )

    results.sort(key=lambda r: (1 if r["matched"] else 0, r["score"]), reverse=True)
    best = results[0] if (results and (results[0]["matched"] or results[0]["score"] >= 50)) else None
    secondary = [
        r for r in results[1:]
        if r["score"] >= 40 and (best is None or r["id"] != best["id"])
    ][:3]

    return {
        "best_hypothesis": best,
        "secondary_candidates": secondary,
        "all_hypotheses": results,
        "card_findings": card_warnings,
        "hang_diagnosis": _diagnose_hang(pkg, f),
        "crash_postmortem": _diagnose_prev_crash(pkg),
        "preview_tearing_diagnosis": _diagnose_preview_tearing(pkg),
        "af_strategy_diagnosis": _diagnose_af_and_dual_model(pkg),
        "non_enroll_findings": _collect_non_enroll_findings(pkg, f),
    }


# =============================================================================
# 5. Directory / File Discovery & Top-Level Analysis
# =============================================================================


def _find_case_insensitive(directory: Path, name_upper: str) -> Optional[Path]:
    if not directory.is_dir():
        return None
    for entry in directory.iterdir():
        if entry.is_file() and entry.name.upper() == name_upper:
            return entry
    return None


def _load_photo_replay_summary(path: Path) -> Optional[Dict[str, Any]]:
    tools_dir = str(Path(__file__).resolve().parent)
    if tools_dir not in sys.path:
        sys.path.insert(0, tools_dir)
    try:
        import z8_photo_af_replay as replay_mod
    except Exception:
        return None
    return replay_mod.summarize_for_diag_decode(path)


def analyze_path(target: Path) -> Dict[str, Any]:
    target = Path(target)
    report: Dict[str, Any] = {
        "input_path": str(target),
        "mode": None,
        "sessions": None,
        "last_op": None,
        "incidents": [],
        "leftover_tmp": None,
        "fxcrash_log": None,
        "photo_replay": None,
        "warnings": [],
    }

    if not target.exists():
        raise FileNotFoundError(f"路径不存在: {target}")

    if target.is_file():
        raw = target.read_bytes()
        magic = struct.unpack_from("<I", raw, 0)[0] if len(raw) >= 4 else 0
        uname = target.name.upper()
        if magic == MAGIC_ZSES or uname.startswith("SESS_"):
            report["mode"] = "single_sess"
            s = parse_sess_bytes(raw, str(target))
            report["sessions"] = analyze_sessions([s])
        elif magic == MAGIC_ZLOP or uname == "LAST_OP.BIN":
            report["mode"] = "single_last_op"
            report["last_op"] = parse_last_op_bytes(raw, str(target))
        elif magic == 0x4648535A or uname.startswith("SHOTS_") or uname == "SHOT_IDX.CSV":
            report["mode"] = "single_photo_replay"
            report["photo_replay"] = _load_photo_replay_summary(target)
        else:
            report["mode"] = "single_err"
            report["incidents"] = [parse_err_bytes(raw, str(target))]
        return report

    # Directory mode: support both FWEXT/ and FWEXT/DIAG/
    report["mode"] = "directory"
    diag_dir = target
    fwext_dir = target.parent if target.name.upper() == "DIAG" else target
    for sub in target.iterdir():
        if sub.is_dir() and sub.name.upper() == "DIAG":
            diag_dir = sub
            fwext_dir = target
            break

    # 1. Discover SESS_0.BIN & SESS_1.BIN
    sess_records: List[Dict[str, Any]] = []
    for idx in (0, 1):
        p = _find_case_insensitive(diag_dir, f"SESS_{idx}.BIN")
        if p:
            sess_records.append(parse_sess_bytes(p.read_bytes(), str(p)))
    report["sessions"] = analyze_sessions(sess_records)

    # 2. Discover standalone LAST_OP.BIN (Phase 1.1 hard-freeze checkpoint)
    lop_p = _find_case_insensitive(diag_dir, "LAST_OP.BIN")
    if lop_p:
        lop = parse_last_op_bytes(lop_p.read_bytes(), str(lop_p))
        report["last_op"] = lop
        if lop.get("valid") and lop.get("in_progress"):
            report["warnings"].append(
                f"LAST_OP.BIN 处于未完成状态 (in_progress=1): op={lop['op_name']} "
                f"stage={lop['stage']} boot_seq={lop['boot_seq']} uptime={lop['uptime_ms']}ms — 高度疑似硬死机或运行中断电"
            )

    # 3. Check leftover ERR_NEW.TMP
    tmp_p = _find_case_insensitive(diag_dir, "ERR_NEW.TMP")
    if tmp_p:
        tmp_bytes = tmp_p.read_bytes()
        tmp_parsed = parse_err_bytes(tmp_bytes, str(tmp_p))
        report["leftover_tmp"] = {
            "path": str(tmp_p),
            "bytes": len(tmp_bytes),
            "complete_valid": tmp_parsed["integrity"]["ok"],
            "errors": tmp_parsed["integrity"]["errors"],
        }
        report["warnings"].append(
            f"发现残留临时文件 {tmp_p.name} ({len(tmp_bytes)} B, "
            f"{'CRC完整-写盘后未完成改名' if tmp_parsed['integrity']['ok'] else '不完整或损坏-写卡中途断电'})"
        )

    # 4. Discover ERR_0..7.BIN (and any ERR_*.BIN such as ERR_PREV_CRASH.BIN)
    incidents: List[Dict[str, Any]] = []
    seen_paths = set()
    for entry in sorted(diag_dir.iterdir(), key=lambda x: x.name.upper()):
        if not entry.is_file():
            continue
        un = entry.name.upper()
        if un.startswith("ERR_") and un.endswith(".BIN"):
            rp = str(entry.resolve())
            if rp not in seen_paths:
                seen_paths.add(rp)
                incidents.append(parse_err_bytes(entry.read_bytes(), str(entry)))

    def inc_sort_key(inc: Dict[str, Any]) -> Tuple[int, int, int, str]:
        h = inc.get("header")
        if not h:
            return (0, 0, 0, inc.get("path") or "")
        return (h["boot_seq"], h["save_req_seq"], h["uptime_ms"], inc.get("path") or "")

    incidents.sort(key=inc_sort_key)
    report["incidents"] = incidents

    # 5. Discover sibling FXCRASH.LOG
    for cand_dir in (fwext_dir, diag_dir):
        fp = _find_case_insensitive(cand_dir, "FXCRASH.LOG")
        if fp:
            report["fxcrash_log"] = parse_fxcrash_log(fp)
            break

    # 6. Discover Phase 2 Photo AF Replay files (SHOT_IDX.CSV / SHOTS_00..03.BIN)
    pr = _load_photo_replay_summary(diag_dir)
    if pr is not None:
        report["photo_replay"] = pr
        if pr.get("chunks_corrupt", 0) > 0:
            report["warnings"].append(
                f"照片轨迹库存在 {pr['chunks_corrupt']} 个损坏分块 (CRC32/截断)，详见 photo_replay.errors"
            )

    return report


# =============================================================================
# 6. Human-Readable Chinese Text Report Formatter
# =============================================================================


def format_text_report(report: Dict[str, Any], incident_sel: str = "all") -> str:
    lines: List[str] = []
    lines.append("=" * 78)
    lines.append("Nikon Z8 诊断固件 04.71.d1 (Phase 1.1) — 黑匣子日志解析与根因分析报告")
    lines.append(f"输入路径: {report['input_path']} (模式: {report['mode']})")
    lines.append("=" * 78)

    for w in report.get("warnings", []):
        lines.append(f"[警告] {w}")

    # Sessions
    sess = report.get("sessions")
    if sess is not None:
        lines.append("\n[1] 会话状态 (SESS_0/1.BIN, §4.3)")
        if not sess["records"]:
            lines.append("  未发现 SESS_0.BIN / SESS_1.BIN")
        else:
            active_path = sess["active"]["path"] if sess["active"] else None
            for s in sess["records"]:
                tag = " [当前活跃]" if s["path"] == active_path else " [较旧/备槽]"
                crc_tag = "CRC OK" if s["crc_ok"] else "CRC FAIL"
                lines.append(
                    f"  - {Path(s['path']).name}{tag}: valid={s['valid']} ({crc_tag}) "
                    f"rec_seq={s.get('rec_seq')} boot_seq={s.get('boot_seq')} "
                    f"state={s.get('state_name')} boot_kind={s.get('boot_kind_name')} "
                    f"uptime={s.get('uptime_ms')}ms warm={s.get('warm_resumes')} "
                    f"err_dumps={s.get('err_dumps')} build={s.get('build_id')}"
                )
                for err in s.get("errors", []):
                    lines.append(f"      ! 错误: {err}")
            lines.append(f"  结论: {sess['interpretation']}")

    # Standalone LAST_OP.BIN
    lop = report.get("last_op")
    if lop is not None:
        lines.append("\n[1b] 硬死机检查点 (LAST_OP.BIN / 'ZLOP')")
        if lop.get("valid"):
            st_flag = "IN_PROGRESS (未完成!)" if lop["in_progress"] else "DONE (已结束)"
            lines.append(
                f"  op={lop['op_name']}({lop['op_id']}) stage={lop['stage']} [{st_flag}] "
                f"boot_seq={lop['boot_seq']} uptime={lop['uptime_ms']}ms "
                f"c2={lop['c2_state']}({lop['c2_state_name']}) ldr={lop['loader_state_name']} "
                f"S3='{lop['slot3_magic_ascii']}' arg0=0x{lop['arg0']:X} arg1=0x{lop['arg1']:X}"
            )
        else:
            lines.append(f"  无效/空 LAST_OP.BIN: errors={lop.get('errors', [])}")

    # Sibling FXCRASH.LOG
    fxl = report.get("fxcrash_log")
    if fxl:
        lines.append("\n[2] 同级 FXCRASH.LOG 摘要")
        lines.append(
            f"  文件: {fxl['path']} ({fxl['bytes']} B, {fxl['line_count']} 行) "
            f"build={fxl['build']} reason={fxl['reason']} stalled={fxl['stalled_slots']}"
        )

    # Phase 2 Photo AF Replay summary (SHOT_IDX.CSV / SHOTS_00..03.BIN)
    pr = report.get("photo_replay")
    if pr:
        lines.append("\n[2b] 照片联动轨迹摘要 (Phase 2: SHOT_IDX.CSV / SHOTS_00..03.BIN)")
        lines.append(
            f"  照片数: {pr['shot_count']} (已配对={pr['paired_count']}, 未配对={pr['unpaired_count']}) | "
            f"轨迹块: {pr['chunks_verified']} 通过 / {pr['chunks_corrupt']} 损坏 | "
            f"统一时间轴帧数: {pr['total_timeline_frames']} | "
            f"连拍去重重建: {pr['burst_reconstructed_shots']} 张"
        )
        if pr.get("integrity_flag_counts"):
            fl_s = ", ".join(f"{k}={v}" for k, v in sorted(pr["integrity_flag_counts"].items()))
            lines.append(f"  完整性标志统计: {fl_s}")
        else:
            lines.append("  完整性标志统计: 全部正常 (OK)")
        lines.append("  提示: 可运行 z8_photo_af_replay.py <DIAG_DIR> --html replay.html 进行离线交互轨迹复盘")

    incidents = report.get("incidents", [])
    if not incidents:
        if report["mode"] not in ("single_sess", "single_last_op", "single_photo_replay"):
            lines.append("\n未发现任何 ERR_*.BIN 现场包。")
        return "\n".join(lines)

    if incident_sel == "latest":
        chosen = [(len(incidents) - 1, incidents[-1])]
    elif incident_sel == "all":
        chosen = list(enumerate(incidents))
    else:
        idx = int(incident_sel)
        if idx < 0 or idx >= len(incidents):
            raise IndexError(f"incident 索引 {idx} 超出范围 (共 {len(incidents)} 份)")
        chosen = [(idx, incidents[idx])]

    lines.append(f"\n共发现 {len(incidents)} 份现场包 (按 boot_seq / save_req_seq / uptime_ms 排序)")

    for idx, inc in chosen:
        lines.append("\n" + "-" * 78)
        fname = Path(inc["path"]).name if inc.get("path") else f"ERR_{idx}"
        integ = inc["integrity"]
        status_str = "PASS" if integ["ok"] else "FAIL"
        lines.append(f"现场包 #{idx}: {fname} ({inc['file_bytes']} B) | 完整性校验: {status_str}")
        if not integ["ok"]:
            for e in integ["errors"]:
                lines.append(f"  [!] 完整性错误: {e}")
        for w in integ["warnings"]:
            lines.append(f"  [!] 完整性警告: {w}")

        hdr = inc.get("header")
        if not hdr:
            continue

        lines.append(f"  预期屏幕短码 (§4.7 核对照片): {inc['expected_shortcode']}")
        lines.append(
            f"  固件: {hdr['fw_ver']} build={hdr['build_id']} | "
            f"触发: {hdr['trigger_kind_name']} | 槽位=ERR_{hdr['err_slot_idx']} req_seq={hdr['save_req_seq']}"
        )
        lines.append(
            f"  会话: boot_seq={hdr['boot_seq']} ({hdr['boot_kind_name']}) "
            f"prev={hdr['prev_sess_state_name']} uptime={hdr['uptime_ms']}ms warm={hdr['warm_resumes']}"
        )
        lines.append(
            f"  存储卡: active={hdr['active_drive_name']} preferred={hdr['preferred_drive_name']} "
            f"A={hdr['card_a_class_name']} B={hdr['card_b_class_name']} "
            f"safe_bypass={hdr['safe_bypass']}({hdr['bypass_reason_name']})"
        )
        lines.append(
            f"  配置: {hdr['photo_video_name']} 主体={hdr['subj_detect_name']} "
            f"对焦区域={hdr['af_area_mode_name']} fp_mode={hdr['fp_mode']} "
            f"enabled=[{','.join(hdr['enabled_modules'])}]"
        )
        fw_mb = hdr["c2_fw_fault_mb"]
        lines.append(
            f"  运行状态: c2_state={hdr['c2_state']}({hdr['c2_state_name']}) "
            f"[fw2={fw_mb['fw2_loaded']} fault={fw_mb['loader_fault']} mb_idle={fw_mb['mb_idle']}] | "
            f"loader={hdr['loader_state_name']}({hdr['loader_state']}) latch={hdr['safe_rollback_latched']} "
            f"rb_total={hdr['rollback_total']} qwaits={hdr['quiesce_busy_waits']} "
            f"standby={hdr['standby_quiesce']}"
        )
        lines.append(
            f"  路由与保护: reason={hdr['router_last_reason']}({hdr['router_last_reason_name']}) "
            f"breaker={hdr['router_breaker_tripped']} c2_quar={hdr['c2_quarantine_active']} "
            f"slot3='{hdr['slot3_magic_ascii']}' qmask=0x{hdr['loader_queue_mask']:04X} "
            f"qdrv={hdr['loader_queue_drive_name']}"
        )

        # 9 AI model slots
        lines.append("  9 个 AI 模型槽位:")
        for s in hdr["slots"]:
            lines.append(
                f"    - {s['name']:<19} state={s['state_name']:<15} "
                f"bytes={s['bytes']:<9} crc={s['crc32']} err={s['last_err_name']}"
            )

        # Privacy check
        priv = inc["privacy"]
        if priv["ok"]:
            lines.append(f"  隐私合规审计: PASS (全部 {len(inc['tlv_order'])} 个 TLV 均在白名单内，未见 Z8FG/人脸特征泄露)")
        else:
            lines.append("  隐私合规审计: [ALERT] 发现异常!")
            for a in priv["alerts"]:
                lines.append(f"    ! {a}")

        # Root-cause conclusions
        cls = inc["classification"]

        # Crash post-mortem (if TRIG_PREV_CRASH / PCRS)
        cpm = cls.get("crash_postmortem")
        if cpm:
            lines.append("\n  [硬死机 / 异常断电追认分析 (PREV_CRASH / PCRS)]")
            lines.append(f"  >>> 结论: {cpm['summary']}")
            for ev_l in cpm["evidence"]:
                lines.append(f"    * {ev_l}")

        # Hang diagnosis (if TRIG_STALL / STALL_*)
        hdiag = cls.get("hang_diagnosis")
        if hdiag:
            lines.append("\n  [运行期卡死诊断 (STALL / BRDC)]")
            lines.append(f"  >>> 结论: {hdiag['summary']}")
            for ev_l in hdiag["evidence"]:
                lines.append(f"    * {ev_l}")

        # Preview tearing & jelly diagnosis (if PVTR / EV_PV_* detected)
        pvdiag = cls.get("preview_tearing_diagnosis")
        if pvdiag:
            lines.append("\n  [预览撕裂与果冻诊断 (PVTR)]")
            lines.append(f"  >>> 结论 [{pvdiag['severity']}]: {pvdiag['summary']}")
            for ev_l in pvdiag["evidence"]:
                lines.append(f"    * {ev_l}")

        # Dual-model & AF strategy diagnosis (AFDM / AFST)
        afdiag = cls.get("af_strategy_diagnosis")
        if afdiag:
            lines.append("\n  [双模型协同与对焦策略诊断 (AFDM / AFST)]")
            lines.append(f"  >>> 结论 [{afdiag['active_pipeline']}]: {afdiag['summary']}")
            for fl in afdiag["findings"]:
                lines.append(f"    * {fl}")
            if afdiag["tuning_recommendations"]:
                lines.append("  调优建议:")
                for rec in afdiag["tuning_recommendations"]:
                    lines.append(f"    -> {rec}")

        # Card/folder findings
        if cls.get("card_findings"):
            lines.append("\n  [物理双卡与目录审计告警 (CARD)]")
            for cw in cls["card_findings"]:
                lines.append(f"    ! {cw}")

        # 11-Hypothesis Root-Cause Conclusion (§5.2 & §9)
        lines.append("\n  [根因判定 (§5.2 11项假设分析)]")
        best = cls["best_hypothesis"]
        if best:
            lines.append(f"  >>> 最符合的假设: {best['id']} — {best['title']} (匹配分 {best['score']}/100)")
            lines.append("  支持该结论的证据:")
            for ev_s in best["supporting_evidence"]:
                lines.append(f"    + {ev_s}")
            lines.append("  不支持该结论或需留意的反面证据:")
            if best["contradicting_evidence"]:
                for ev_c in best["contradicting_evidence"]:
                    lines.append(f"    - {ev_c}")
            else:
                lines.append("    (无直接矛盾证据)")
            lines.append(f"  建议动作: {best['recommendation']}")
        else:
            lines.append("  >>> 无匹配的人脸注册故障假设 (非注册报错包或未触发 5.2 故障特征)")

        if cls["secondary_candidates"]:
            lines.append("  次选/叠加候选:")
            for cand in cls["secondary_candidates"]:
                lines.append(f"    * {cand['id']} ({cand['title']}): score={cand['score']}/100")

        if cls["non_enroll_findings"]:
            lines.append("  其他系统/模块异常线索:")
            for nf in cls["non_enroll_findings"]:
                lines.append(f"    ! {nf}")

        # Unified Timeline
        lines.append(
            f"\n  [统一时间线] (共 {len(inc['timeline'])} 条: EVB={len(inc['evb'])}, "
            f"EVA={len(inc['eva'])}, FX={len(inc['fxcrash']['records'])})"
        )
        for item in inc["timeline"]:
            mark = "!" if item["warn"] else " "
            lines.append(
                f"    {mark} {item['ts_ms']:>8} ms | {item['source']:<7} #{item['seq']:<4} "
                f"C{item['core']} | {item['event_name']:<18} | {item['summary']}"
            )

        # EVB Z8PbfDiag / MFBX details
        for ev in inc["evb"]:
            det = ev.get("enr_detail")
            if not det:
                continue
            if det.get("det_snap"):
                ds = det["det_snap"]
                lb = ds["latched_box"]
                bxs = ", ".join(
                    f"({b['x']},{b['y']},{b['w']}x{b['h']})"
                    for b in ds["boxes"]
                    if b["w"] or b["h"]
                )
                lines.append(
                    f"  [MFBX 检测框快照] sub={ds['sub_reason_name']} npu={ds['npu_n']} cpu={ds['cpu_n']} "
                    f"filtered_fp={ds['filtered_fp_n']} img={ds['img_w']}x{ds['img_h']} orient={ds['orient']} "
                    f"tier={ds['tier']} latch=({lb['x']},{lb['y']},{lb['w']}x{lb['h']}) boxes=[{bxs}]"
                )
            elif det.get("pbf_diag") and det["pbf_diag"].get("seq", 0):
                pd = det["pbf_diag"]
                lines.append(
                    f"  [Z8PbfDiag] seq={pd['seq']} fail={pd['fail_code_name']}@{pd['fail_stage']} "
                    f"face_px={pd['face_px']} sharp={pd['sharp']} iod={pd['iod_px']}px "
                    f"yaw={pd['yaw_q8']} roll={pd['roll_q8']} eye_det={pd['eye_detail']} mean_y={pd['mean_y']}"
                )

        # TLV summary
        if inc["tlv_order"]:
            lines.append(f"\n  [白名单状态块 TLV] ({len(inc['tlv_order'])} 块: {', '.join(inc['tlv_order'])})")
            for tag in inc["tlv_order"]:
                tv = inc["tlvs"][tag]
                if tag == "CARD":
                    for cs in tv.get("slots", []):
                        lines.append(
                            f"    - CARD[{cs['drive']}]: present={int(cs['phys_present'])} "
                            f"root={int(cs['root_mounted'])} dirs={cs['dirs']} "
                            f"misplaced={cs['misplaced_root_files']} "
                            f"fwext={cs['fwext_files']} fenestra={cs['fenestra_files']}"
                        )
                elif tag == "ECFG":
                    f2 = tv.get("fpf2", {})
                    fc = tv.get("face", {})
                    af = tv.get("af", {})
                    fs = tv.get("filmsim", {})
                    lines.append(
                        f"    - ECFG: fpf2(bank={f2.get('active_bank_name')} heal={f2.get('heal_count')}) "
                        f"face(mode={fc.get('fp_mode')} thresh={fc.get('sim_thresh')} sens={fc.get('sensitivity')} "
                        f"persons={fc.get('person_count')}) af(master={int(af.get('master_on', False))} "
                        f"preset={af.get('preset')}) fs(style={fs.get('film_style')} hdf={fs.get('hdf_level')} "
                        f"grain={fs.get('zf_intensity')}) no_heal={int(tv.get('no_heal_req', False))}"
                    )
                elif tag == "NBOD":
                    lines.append(
                        f"    - NBOD: {tv.get('photo_video_name')} focus={tv.get('focus_mode_name')} "
                        f"af_area_photo={tv.get('af_area_photo_name')} subj_p={tv.get('subj_detect_photo_name')} "
                        f"review={tv.get('picture_review')} in_focus={int(tv.get('af_in_focus', False))} "
                        f"usb={int(tv.get('usb_connected', False))} stby_kept={int(tv.get('standby_kept', False))}"
                    )
                elif tag == "BRDC":
                    lane_strs = []
                    for l in tv.get("lanes", []):
                        age_s = f"{l['age_ms']}ms" if l.get("age_ms") is not None else "N/A"
                        lane_strs.append(f"{l['lane']}={l['stage_name']}(age={age_s})")
                    lines.append(f"    - BRDC: {', '.join(lane_strs)}")
                elif tag == "PCRS":
                    ps = tv.get("prev_sess", {})
                    lo = tv.get("last_op", {})
                    lines.append(
                        f"    - PCRS: prev_sess(valid={ps.get('valid')} boot={ps.get('boot_seq')} "
                        f"state={ps.get('state_name')} up={ps.get('uptime_ms')}ms) "
                        f"last_op(valid={lo.get('valid')} op={lo.get('op_name')} "
                        f"stg={lo.get('stage')} in_prog={lo.get('in_progress')})"
                    )
                elif tag == "PHRP":
                    lines.append(
                        f"    - PHRP: en={int(tv.get('photo_replay_enabled', False))} "
                        f"heap={int(tv.get('photo_heap_ready', False))} oom={int(tv.get('photo_heap_oom', False))} "
                        f"trk={tv.get('trk_merged_total', 0)} gap={tv.get('trk_gap_events', 0)} "
                        f"shots={tv.get('mrk_shots_total', 0)} flushed={tv.get('mrk_flushed_total', 0)} "
                        f"e1(p={tv.get('e1_press_cnt', 0)},r={tv.get('e1_resize_cnt', 0)},o={tv.get('e1_open_cnt', 0)},"
                        f"pair={tv.get('e1_paired_files', 0)},unp={tv.get('e1_unpaired_opens', 0)}) "
                        f"gen={tv.get('shots_file_gen', 0)} slot={tv.get('shots_active_slot', 0)}"
                    )
                elif tag == "PVTR":
                    st_p = tv.get("state", {})
                    lines.append(
                        f"    - PVTR: valid={int(tv.get('valid', False))} isp={tv.get('isp_frames_total', 0)}"
                        f"(120Hz={tv.get('isp_120hz_frames', 0)}, max_dt={tv.get('isp_max_dt_us', 0)}us, "
                        f"gap25={tv.get('isp_gap_25ms_cnt', 0)}, gap40={tv.get('isp_gap_40ms_cnt', 0)}) "
                        f"vsync={tv.get('vsync_frames_total', 0)}(gap25={tv.get('vsync_gap_25ms_cnt', 0)}) "
                        f"scan_wrap={tv.get('stock_scan_wrap_cnt', 0)}(max_dist={tv.get('max_scan_ring_dist', 0)}) "
                        f"mid_vsync={tv.get('disp_mid_vsync_flip_cnt', 0)} "
                        f"l0(tear={tv.get('l0_copy_tear_aborts', 0)}+{tv.get('l0_lag0_tear_drops', 0)}, "
                        f"lock_w/f={tv.get('l0_pool_lock_waits', 0)}/{tv.get('l0_pool_lock_fails', 0)}, "
                        f"lcd_hold={tv.get('l0_lcd_120_holds', 0)}, rev={tv.get('l0_reverse_pushes', 0)}) "
                        f"lp(tap={tv.get('lp_tap_frames', 0)}, wrap={tv.get('lp_pool_wrap_drops', 0)}, "
                        f"torn={tv.get('lp_fr_torn_drops', 0)}) "
                        f"state({st_p.get('route_name', '?')},L0={int(st_p.get('layer0_active', False))},"
                        f"LUT={int(st_p.get('lut_active', False))},LP={int(st_p.get('livephoto_active', False))},"
                        f"C2={st_p.get('c2_active_model_name', 'NONE')})"
                    )
                elif tag == "AFDM":
                    c2c = tv.get("core2_coord", {})
                    rb = c2c.get("route_b", {})
                    ahd = tv.get("auto_hd", {})
                    bd = tv.get("birds_dual", {})
                    pd = tv.get("people_dual", {})
                    ad = tv.get("animal_dual", {})
                    lines.append(
                        f"    - AFDM: present={tv.get('present', [])} "
                        f"c2(mdl={c2c.get('active_model_name', 'NONE')},30Hz={c2c.get('active_30hz_ticks_ok', 0)},"
                        f"ho_def={c2c.get('handoff_defers', 0)},m1_err={c2c.get('m1_load_err', 0)},"
                        f"rb={rb.get('veh_state_name', 'NONE')}/{rb.get('ani_state_name', 'NONE')}) "
                        f"ahd(ok={ahd.get('frames_ok', 0)},err={ahd.get('frames_err', 0)},e2e={ahd.get('e2e_us', 0)}us,"
                        f"spikes={ahd.get('spikes_gt20ms', 0)}) "
                        f"bird(nn={bd.get('real_nn_frames', 0)},b1={bd.get('b1_real_nn_applied', 0)},"
                        f"stale={bd.get('stale_drops', 0)},veto={bd.get('strict_eye_vetoes', 0)}+{bd.get('subj_confirm_vetoes', 0)}) "
                        f"ppl(ent={pd.get('fc2z_b1_entries', 0)},ref={pd.get('fc2z_b1_eye_refines', 0)},"
                        f"rsc={pd.get('fc2z_b1_rescues', 0)},over33={pd.get('over_33ms_frames', 0)},"
                        f"mm=0x{pd.get('bundle_mismatch_flags', 0):X}) "
                        f"ani(s36={ad.get('s36_runs', 0)},ref={ad.get('b1_eye_refines', 0)},"
                        f"trig={ad.get('trigger_name', 'NONE')},zoom={ad.get('zoom_x', 0)}x,err={ad.get('last_err', 0)})"
                    )
                elif tag == "AFST":
                    zsp = tv.get("subject_policy", {})
                    cvt = tv.get("cv_thresh", {})
                    s1 = cvt.get("s1", {})
                    s2 = cvt.get("s2", {})
                    l4 = tv.get("b1_l4_sync", {})
                    osb = tv.get("osd_bias", {})
                    pln = tv.get("airplane_stab", {})
                    lines.append(
                        f"    - AFST: present={tv.get('present', [])} "
                        f"zsp(en={int(zsp.get('enabled', False))},prof={zsp.get('profile_name', 'STOCK')},"
                        f"calls={zsp.get('hook_calls', 0)},depth_blk={zsp.get('depth_decoy_blocks', 0)},"
                        f"coast={zsp.get('coast_holds', 0)}->{zsp.get('coast_reacqs', 0)}+{zsp.get('cross_gid_reacqs', 0)},"
                        f"anat={zsp.get('anat_lock_holds', 0)}) "
                        f"cvt(en={int(cvt.get('enabled', False))},mode={cvt.get('last_subj_mode_name', 'OFF')},"
                        f"s1={s1.get('admits', 0)}/{s1.get('rejects', 0)},s2={s2.get('admits', 0)}/{s2.get('rejects', 0)},"
                        f"bird_afon={cvt.get('birds_afon_frames', 0)}) "
                        f"b1l4(hits={l4.get('l4_sync_hits', 0)},eye_fl={l4.get('l4_eye_floor_hits', 0)}) "
                        f"osb(corr={osb.get('trk_corrections', 0)},bias={osb.get('bias_x_px', 0)}/{osb.get('bias_y_px', 0)}px) "
                        f"pln(ref={pln.get('cockpit_refines', 0)},hold={pln.get('cockpit_holds', 0)},"
                        f"steer={pln.get('whole_steers', 0)})"
                    )
                elif tag == "P0DC":
                    lm = tv.get("npu_latch_meta", {})
                    lines.append(
                        f"    - P0DC: stem='{tv.get('dcf_path_stem', '')}' "
                        f"latch(valid={int(lm.get('valid', False))}, miss={lm.get('missing_frames', 0)}, "
                        f"eyes={int(lm.get('has_eyes', False))}, gid={lm.get('gid', 0)})"
                    )
                elif tag == "P0UX":
                    lines.append(
                        f"    - P0UX: pb_state={tv.get('pb_state')} pb_face_count={tv.get('pb_face_count')} "
                        f"pb_last_err={tv.get('pb_last_err')} sub={tv.get('pb_sub_reason')}"
                    )
                elif tag == "RG45":
                    lines.append(
                        f"    - RG45: c2_quar={tv.get('c2_quarantine_active')} trips={tv.get('quarantine_trips')} "
                        f"owners={tv.get('active_owners')} lease_rejects={tv.get('lease_rejects')}"
                    )
                elif tag == "HDA1":
                    lines.append(
                        f"    - HDA1: q={tv.get('queue_depth')} done={tv.get('completed_total')} "
                        f"err={tv.get('last_error')} commit_err={tv.get('commit_errors')} "
                        f"bp_drops={tv.get('backpressure_drops')} xm6_quar={tv.get('xm6_hung_quarantines')}"
                    )
                elif tag == "AIH1":
                    lines.append(
                        f"    - AIH1: ldr={tv.get('loader_state')} drv={tv.get('drive_letter')} "
                        f"qdrv={tv.get('loader_queue_drive')} qmask={tv.get('loader_queue_mask')} "
                        f"cur_path='{tv.get('cur_path', '')}'"
                    )

    return "\n".join(lines)


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Nikon Z8 诊断固件 04.71.d1 (Phase 1.1) 日志解析器与根因分析工具"
    )
    parser.add_argument(
        "path",
        help="FWEXT/DIAG 目录、FWEXT 目录、或单个 ERR_*.BIN / SESS_*.BIN / LAST_OP.BIN 文件路径",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="输出结构化 JSON 报告",
    )
    parser.add_argument(
        "--incident",
        default="all",
        help="选择要输出的现场包: all (默认), latest, 或数字索引 (0..7)",
    )
    args = parser.parse_args(argv)

    try:
        report = analyze_path(Path(args.path))
    except Exception as exc:
        print(f"错误: {exc}", file=sys.stderr)
        return 1

    if args.json:
        out = report
        if args.incident != "all" and report["incidents"]:
            if args.incident == "latest":
                out = dict(report, incidents=[report["incidents"][-1]])
            else:
                idx = int(args.incident)
                out = dict(report, incidents=[report["incidents"][idx]])
        print(json.dumps(out, ensure_ascii=False, indent=2))
    else:
        print(format_text_report(report, incident_sel=args.incident))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
