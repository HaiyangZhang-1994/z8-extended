/* SPDX-License-Identifier: MIT
 * Nikon Z8 C3.11 Zero-Fenestra Native Setup Menu UI Controller (Page 0x5D5).
 *
 * ZERO-GLOBAL, STRICT SCALAR (-mgeneral-regs-only, 0 FP/NEON, 0 .data/.bss).
 * Follows the proven native Nikon page lifecycle from photo_ui.c:
 *   - Setup Menu (Page 0x297) Row 0 ("Z8 Extensions / Z8 扩展设置") -> Page 0x5D5.
 *   - Root view + 5 in-page sub-views (Live Photo, FilmSim/HDF, 3D LUT, C64/Card,
 *     Diagnostics & Reset) + inline Portrait Video toggle + Safe Bypass guidance.
 *   - 4-language UTF-16LE (EN, zh-CN, zh-TW, JA), 100% audited for 0 missing glyphs
 *     against Stage 3 CJK fonts by gen_ext_menu_tables.py!
 *   - ZERO card I/O on GUI thread; every toggle applies instantaneously in EL1 and
 *     marks a deferred save bit for CPU2 prio-30 worker ext_cfg.c.
 */
#include "ext_menu.h"
#include <string.h>

#define FN(address, type) ((type)(uintptr_t)UINT64_C(address))
#define ROM_CURRENT_PAGE      FN(0x403dbdb4, void *(*)(void))
#define ROM_FIND_WIDGET       FN(0x4039e810, void *(*)(uint32_t, void *))
#define ROM_FIND_CHILD        FN(0x4050a6f0, void *(*)(void *, uint32_t, uint32_t))
#define ROM_DRAW_FENCE        FN(0x402e76d4, void (*)(void))
#define ROM_DIRTY             FN(0x403f62b4, void (*)(void *, uint32_t))
#define ROM_DYNAMIC           FN(0x403f621c, void (*)(void *, uint32_t))
#define ROM_SET_WIDE          FN(0x403f2a58, void (*)(const uint16_t *, uint32_t, uint32_t))
#define ROM_BIND_TEXT         FN(0x4031e178, int (*)(void *, uint32_t, uint32_t))
#define ROM_LANGUAGE          FN(0x4032db54, uint32_t (*)(void))
#define ROM_TEXT_FONT         FN(0x4032e19c, uint32_t (*)(uint32_t, uint32_t))
#define ROM_ROW_COUNT         FN(0x403afed4, uint32_t (*)(void *))
#define ROM_ROW_DISABLE       FN(0x403b1ed0, void (*)(void *, uint32_t, uint32_t))
#define ROM_ROW_FOCUS         FN(0x403aff78, void (*)(void *, uint32_t, uint32_t))
#define ROM_ROW_DRAW          UINT64_C(0x4031f060)
#define ROM_LIST_LAYOUT       FN(0x403ae874, void (*)(void *))
#define ROM_VIEW_LAYOUT       FN(0x403aeb38, void (*)(void *))
#define ROM_SCROLLBAR         FN(0x403aec24, void (*)(void *))
#define ROM_RECT              FN(0x4031e2a8, void (*)(void *, const int16_t *))
#define ROM_VIEW_ID           FN(0x403f0db8, uint32_t (*)(uint32_t))
#define ROM_VIEW_SET          FN(0x4039ecc4, void (*)(uint32_t, const int16_t *))
#define ROM_VIEW_RECT         FN(0x4039ed6c, void (*)(uint32_t, int16_t *))
#define ROM_MARK              FN(0x4039e848, void (*)(void *, uintptr_t))
#define ROM_REDRAW            FN(0x403efed8, void (*)(uintptr_t, uint32_t, uint32_t))
#define ROM_TIMER_START       FN(0x403d7084, int (*)(uint32_t, uint32_t, void (*)(void)))
#define ROM_TIMER_CANCEL      FN(0x403d7144, void (*)(uint32_t))
#define ROM_STOCK_BACK_ACTION FN(0x403b1ba4, void (*)(void *))
#define ROM_HEAP_ALLOC        FN(0x40d2c408, void *(*)(uint32_t, uint32_t))

enum {
    TIMER_SLOT     = 0x1au,
    TITLE_STATUS   = 0x1405u,
    VALUE_CHILD    = 0x4ba7u,
    TEXT_BASE      = 0xfcu,
    EXT_STATUS_SLT = EXT_CHILD_ROWS, /* slot 14 for header status */
    FONT_FILE      = 0x207u,
    FONT_WIDE      = 0x21fu,
    UI_LEFT        = 0x285u,
    UI_TOUCH_BACK  = 0x2a0u,
    UI_STAY        = 0x68cu
};

enum ExtViewId {
    VIEW_ROOT    = 0u,
    VIEW_LIVE    = 1u,
    VIEW_FILMSIM = 2u,
    VIEW_LUT     = 3u,
    VIEW_C64     = 4u,
    VIEW_DIAG    = 5u,
    VIEW_SQ      = 6u
};

/* ============================================================================
 * 1. Multilingual UTF-16LE String Table (100% pure .rodata, Stage 3 audited)
 * ============================================================================ */
typedef struct {
    const uint16_t *en;
    const uint16_t *sc;
    const uint16_t *tc;
    const uint16_t *ja;
} ExtLabel4;

#define W(s) ((const uint16_t *)u##s)
#define LABEL4(en_s, sc_s, tc_s, ja_s) { W(en_s), W(sc_s), W(tc_s), W(ja_s) }

static const ExtLabel4 k_title       = LABEL4("Z8 Extensions", "Z8 扩展设置", "Z8 擴展設定", "Z8 拡張設定");
static const ExtLabel4 k_help        = LABEL4("Configure Live Photo, Film Sim, 3D LUT, C64 and Portrait Video.",
                                              "设置实况照片、胶片模拟、3D LUT、C64 滤镜槽与竖屏录像。",
                                              "設定實況照片、膠片模擬、3D LUT、C64 濾鏡槽與直拍錄影。",
                                              "ライブフォト、フィルム、3D LUT、C64、縦動画を設定します。");
static const ExtLabel4 k_empty       = LABEL4("", "", "", "");

/* Common values & labels */
static const ExtLabel4 k_back        = LABEL4("Back", "返回", "返回", "戻る");
static const ExtLabel4 k_back_up     = LABEL4("< Back", "< 返回上一级", "< 返回上一層", "< 戻る");
static const ExtLabel4 k_on          = LABEL4("On", "开启", "開啟", "ON");
static const ExtLabel4 k_off         = LABEL4("Off", "关闭", "關閉", "OFF");
static const ExtLabel4 k_none        = LABEL4("None", "无", "無", "なし");
static const ExtLabel4 k_auto        = LABEL4("Auto", "自动", "自動", "オート");
static const ExtLabel4 k_arm_only    = LABEL4("ARM Only", "仅 ARM", "僅 ARM", "ARM のみ");
static const ExtLabel4 k_small       = LABEL4("Small", "小", "小", "小");
static const ExtLabel4 k_medium      = LABEL4("Medium", "中", "中", "中");
static const ExtLabel4 k_large       = LABEL4("Large", "大", "大", "大");
static const ExtLabel4 k_sharp       = LABEL4("Sharp", "清晰", "清晰", "シャープ");
static const ExtLabel4 k_zf_exact    = LABEL4("Zf Exact", "Zf 原版", "Zf 原版", "Zf 標準");
static const ExtLabel4 k_weak        = LABEL4("Weak", "弱", "弱", "弱");
static const ExtLabel4 k_strong      = LABEL4("Strong", "强", "強", "強");
static const ExtLabel4 k_global      = LABEL4("Global", "全局", "全局", "全体");
static const ExtLabel4 k_per_np3     = LABEL4("Per-NP3", "按预设自动", "按預設自動", "ピクチャー別");
static const ExtLabel4 k_zf_grain    = LABEL4("Zf Grain", "Zf 颗粒", "Zf 顆粒", "Zf グレイン");

/* Header statuses */
static const ExtLabel4 k_st_pure_a   = LABEL4("Pure EL1 (A:)", "纯净模式 (A卡)", "純淨模式 (A卡)", "EL1 (A)");
static const ExtLabel4 k_st_pure_b   = LABEL4("Pure EL1 (B:)", "纯净模式 (B卡)", "純淨模式 (B卡)", "EL1 (B)");
static const ExtLabel4 k_st_bp_card  = LABEL4("Safe (No Card)", "安全旁路 (无卡)", "安全旁路 (無卡)", "セーフ (未検出)");
static const ExtLabel4 k_st_bp_flag  = LABEL4("Safe (SAFE.FLAG)", "安全旁路 (SAFE)", "安全旁路 (SAFE)", "セーフ (SAFE)");

/* Root menu rows */
static const ExtLabel4 k_r_live      = LABEL4("Live Photo", "实况照片", "實況照片", "ライブフォト");
static const ExtLabel4 k_r_filmsim   = LABEL4("Film Sim / HDF", "胶片模拟 / HDF", "膠片模擬 / HDF", "フィルム / HDF");
static const ExtLabel4 k_r_lut       = LABEL4("3D LUT Grading", "3D LUT 调色", "3D LUT 調色", "3D LUT 調整");
static const ExtLabel4 k_r_c64       = LABEL4("C64 Slots", "C64 滤镜槽", "C64 濾鏡槽", "C64 枠");
static const ExtLabel4 k_r_portrait  = LABEL4("Portrait Video", "竖屏录像", "直拍錄影", "縦動画モード");
static const ExtLabel4 k_r_sq        = LABEL4("Slow & Quick (S&Q)", "慢与快动作 (S&Q)", "慢與快動作 (S&Q)", "スロー&クイック (S&Q)");
static const ExtLabel4 k_r_diag      = LABEL4("Diagnostics & Reset", "诊断与恢复默认", "系統與恢復預設", "情報と初期化");

/* Safe bypass rows */
static const ExtLabel4 k_bp_dormant  = LABEL4("Extensions dormant (0 B)", "扩展已休眠 (0 占用)", "擴展已休眠 (0 佔用)", "全拡張は停止中 (0 B)");
static const ExtLabel4 k_bp_init_dir = LABEL4("Create FENESTRA/ on Card", "在存储卡创建 FENESTRA 目录", "在記憶卡建立 FENESTRA 目錄", "カードに FENESTRA 作成");
static const ExtLabel4 k_bp_rm_flag  = LABEL4("Delete SAFE.FLAG & restart", "删除卡上 SAFE.FLAG 后重启", "刪除卡上 SAFE.FLAG 後重啟", "SAFE.FLAG 削除後に再起動");

/* Live Photo sub-view */
static const ExtLabel4 k_lp_sw       = LABEL4("Live Capture", "实况开关", "實況開關", "ライブ撮影");
static const ExtLabel4 k_lp_mute     = LABEL4("Shutter Mute", "快门静音", "快門靜音", "シャッター静音");
static const ExtLabel4 k_lp_key      = LABEL4("Playback Key", "回放按键", "重播按鍵", "再生ボタン");
static const ExtLabel4 k_lp_store    = LABEL4("Live Folder", "实况存储位置", "實況儲存位置", "保存先フォルダ");
static const ExtLabel4 k_lp_st_100   = LABEL4("Primary 100LIVE_", "主卡 100LIVE_", "主卡 100LIVE_", "主カード 100LIVE_");
static const ExtLabel4 k_lp_st_leg   = LABEL4("Legacy LIVE\\", "兼容 LIVE\\", "相容 LIVE\\", "従来 LIVE\\");
static const ExtLabel4 k_lp_log      = LABEL4("Export Live Log", "导出实况诊断日志", "匯出實況記錄檔", "ログを出力");
static const ExtLabel4 k_lp_stat     = LABEL4("Stats", "统计", "統計", "回数");

/* FilmSim sub-view */
static const ExtLabel4 k_fs_style    = LABEL4("Film Grain", "胶片颗粒", "膠片顆粒", "グレイン効果");
static const ExtLabel4 k_fs_int      = LABEL4("Grain Strength", "颗粒强度", "顆粒強度", "グレイン強度");
static const ExtLabel4 k_fs_size     = LABEL4("Grain Size", "颗粒尺寸", "顆粒尺寸", "グレインサイズ");
static const ExtLabel4 k_fs_blur     = LABEL4("Grain Sharpness", "颗粒锐度", "顆粒銳度", "グレインシャープ");
static const ExtLabel4 k_fs_hdf      = LABEL4("Optical HDF", "光学柔焦 HDF", "光學柔焦 HDF", "HDF 効果");
static const ExtLabel4 k_fs_hdf_sty  = LABEL4("HDF Style", "光学柔焦风格", "光學柔焦風格", "HDF スタイル");
static const ExtLabel4 k_hdf_std     = LABEL4("Standard", "标准", "標準", "標準");
static const ExtLabel4 k_hdf_bm      = LABEL4("Black Mist", "黑柔 (通透)", "黑柔 (通透)", "ブラックミスト");
static const ExtLabel4 k_hdf_wm      = LABEL4("White Mist", "白柔 (柔雾)", "白柔 (柔和)", "ホワイトミスト");
static const ExtLabel4 k_fs_mode     = LABEL4("Apply Mode", "应用模式", "套用模式", "適用モード");
static const ExtLabel4 k_fs_live     = LABEL4("Live Link", "实况视频联动", "實況影片聯動", "ライブ連動");
static const ExtLabel4 k_fs_wysi     = LABEL4("Live View Preview", "取景实时预览", "取景即時預覽", "ライブプレビュー");
static const ExtLabel4 k_fs_xm6      = LABEL4("XM6 Engine", "XM6 加速", "XM6 加速", "XM6 エンジン");
static const ExtLabel4 k_fs_diag     = LABEL4("XM6 Self-Test", "XM6 硬件自检", "XM6 硬體自檢", "XM6 テスト");
static const ExtLabel4 k_diag_run    = LABEL4("Run", "点击运行", "按 OK 執行", "実行");
static const ExtLabel4 k_diag_busy   = LABEL4("Running...", "测试中...", "測試中...", "実行中...");
static const ExtLabel4 k_diag_pass   = LABEL4("PASS 4/4", "通过 4/4", "通過 4/4", "合格 4/4");
static const ExtLabel4 k_diag_fail   = LABEL4("FAIL", "失败", "失敗", "失敗");

/* 3D LUT sub-view */
static const ExtLabel4 k_lt_master   = LABEL4("3D LUT Master", "3D LUT 总开关", "3D LUT 總開關", "3D LUT 全体");
static const ExtLabel4 k_lt_prev     = LABEL4("Viewfinder Preview", "实时取景预览", "即時取景預覽", "ライブ表示");
static const ExtLabel4 k_lt_still    = LABEL4("Still JPEG", "照片直出应用", "照片直出套用", "静止画 JPEG");
static const ExtLabel4 k_lt_live     = LABEL4("Live Photo Video", "实况视频应用", "實況影片套用", "ライブ動画");
static const ExtLabel4 k_lt_clear    = LABEL4("Clear Active LUT", "清除当前 LUT", "清除目前 LUT", "LUT を解除");
static const ExtLabel4 k_lt_reset    = LABEL4("Reset Preview Pool", "重置预览缓冲", "重設預覽緩衝", "プレビュー再初期化");
static const ExtLabel4 k_lt_cur      = LABEL4("Active", "当前", "目前", "現在");

/* C64 & Card sub-view */
static const ExtLabel4 k_c64_lim     = LABEL4("C64 Slot Limit", "C64 槽位上限", "C64 槽位上限", "C64 上限");
static const ExtLabel4 k_c64_drv     = LABEL4("Preferred Card", "首选存储卡", "首選記憶卡", "優先カード");
static const ExtLabel4 k_c64_sync    = LABEL4("Sync C64 to Card", "立即同步到存储卡", "立即同步到記憶卡", "カードへ同期");
static const ExtLabel4 k_c64_info    = LABEL4("Slots", "已载入", "已載入", "読込数");
static const ExtLabel4 k_c64_card    = LABEL4("Active Card", "活动存储卡", "活動記憶卡", "使用カード");

/* Diagnostics sub-view */
static const ExtLabel4 k_dg_fw       = LABEL4("Firmware", "固件", "韌體", "ファーム");
static const ExtLabel4 k_dg_saves    = LABEL4("Config Saves", "配置保存", "設定儲存", "設定保存");
static const ExtLabel4 k_dg_reset    = LABEL4("Reset All Defaults", "恢复全部默认设置", "恢復全部預設值", "全設定を初期化");
static const ExtLabel4 k_dg_confirm  = LABEL4("Tap OK again to Reset!", "再次按 OK 确认恢复默认!", "再次按 OK 確認恢復預設!", "もう一度 OK で初期化!");
static const ExtLabel4 k_dg_done     = LABEL4("Defaults Restored", "已恢复默认设置", "已恢復預設值", "初期化しました");

/* Slow & Quick Motion (S&Q) sub-view (LUT-style master switch & diagnostics) */
static const ExtLabel4 k_sq_master   = LABEL4("S&Q Master", "S&Q 总开关", "S&Q 總開關", "S&Q 全体");
static const ExtLabel4 k_sq_mode     = LABEL4("Active Mode", "当前模式", "目前模式", "現在モード");
static const ExtLabel4 k_sq_reset    = LABEL4("Reset Mode to Off", "重置当前模式 (关闭)", "重設目前模式 (關閉)", "S&Q を OFF に戻す");
static const ExtLabel4 k_sq_g2_bind  = LABEL4("Hotkey (g2)", "快捷键 (g2)", "快捷鍵 (g2)", "ボタン (g2)");
static const ExtLabel4 k_sq_g1_bind  = LABEL4("i-Menu (g1)", "i 菜单 (g1)", "i 選單 (g1)", "i メニュー (g1)");
static const ExtLabel4 k_sq_stat     = LABEL4("Stats", "统计", "統計", "回数");

/* Video i-menu centered banner titles for Tile 10 (text IDs 0x1F60..0x1F6B) */
static const ExtLabel4 k_sq_imenu_banner[Z8_SQ_MODE_COUNT] = {
    LABEL4("S&Q Motion: Off",           "慢与快动作 (S&Q): 关闭",          "慢與快動作 (S&Q): 關閉",          "S&Q: OFF"),
    LABEL4("S&Q Motion: Slow -> 24p",   "慢与快动作 (S&Q): 升格 -> 24p",   "慢與快動作 (S&Q): 升格 -> 24p",   "S&Q: スロー -> 24p"),
    LABEL4("S&Q Motion: Slow -> 25p",   "慢与快动作 (S&Q): 升格 -> 25p",   "慢與快動作 (S&Q): 升格 -> 25p",   "S&Q: スロー -> 25p"),
    LABEL4("S&Q Motion: Slow -> 30p",   "慢与快动作 (S&Q): 升格 -> 30p",   "慢與快動作 (S&Q): 升格 -> 30p",   "S&Q: スロー -> 30p"),
    LABEL4("S&Q Motion: Slow -> 50p",   "慢与快动作 (S&Q): 升格 -> 50p",   "慢與快動作 (S&Q): 升格 -> 50p",   "S&Q: スロー -> 50p"),
    LABEL4("S&Q Motion: Slow -> 60p",   "慢与快动作 (S&Q): 升格 -> 60p",   "慢與快動作 (S&Q): 升格 -> 60p",   "S&Q: スロー -> 60p"),
    LABEL4("S&Q Motion: Fast 2x",       "慢与快动作 (S&Q): 降格 2x",       "慢與快動作 (S&Q): 降格 2x",       "S&Q: クイック 2x"),
    LABEL4("S&Q Motion: Fast 4x",       "慢与快动作 (S&Q): 降格 4x",       "慢與快動作 (S&Q): 降格 4x",       "S&Q: クイック 4x"),
    LABEL4("S&Q Motion: Fast 8x",       "慢与快动作 (S&Q): 降格 8x",       "慢與快動作 (S&Q): 降格 8x",       "S&Q: クイック 8x"),
    LABEL4("S&Q Motion: Fast 12x",      "慢与快动作 (S&Q): 降格 12x",      "慢與快動作 (S&Q): 降格 12x",      "S&Q: クイック 12x"),
    LABEL4("S&Q Motion: Fast 24x",      "慢与快动作 (S&Q): 降格 24x",      "慢與快動作 (S&Q): 降格 24x",      "S&Q: クイック 24x"),
    LABEL4("S&Q Motion: Fast 30x",      "慢与快动作 (S&Q): 降格 30x",      "慢與快動作 (S&Q): 降格 30x",      "S&Q: クイック 30x"),
};

static const ExtLabel4 k_sq_modes[Z8_SQ_MODE_COUNT] = {
    LABEL4("Off",               "关闭",              "關閉",              "OFF"),
    LABEL4("Slow -> 24p",       "升格慢放 -> 24p",   "升格慢放 -> 24p",   "スロー -> 24p"),
    LABEL4("Slow -> 25p",       "升格慢放 -> 25p",   "升格慢放 -> 25p",   "スロー -> 25p"),
    LABEL4("Slow -> 30p",       "升格慢放 -> 30p",   "升格慢放 -> 30p",   "スロー -> 30p"),
    LABEL4("Slow -> 50p",       "升格慢放 -> 50p",   "升格慢放 -> 50p",   "スロー -> 50p"),
    LABEL4("Slow -> 60p",       "升格慢放 -> 60p",   "升格慢放 -> 60p",   "スロー -> 60p"),
    LABEL4("Fast 2x (1/2)",     "降格快放 2x",       "降格快放 2x",       "クイック 2x"),
    LABEL4("Fast 4x (1/4)",     "降格快放 4x",       "降格快放 4x",       "クイック 4x"),
    LABEL4("Fast 8x (1/8)",     "降格快放 8x",       "降格快放 8x",       "クイック 8x"),
    LABEL4("Fast 12x (1/12)",   "降格快放 12x",      "降格快放 12x",      "クイック 12x"),
    LABEL4("Fast 24x (1/24)",   "降格快放 24x",      "降格快放 24x",      "クイック 24x"),
    LABEL4("Fast 30x (1/30)",   "降格快放 30x",      "降格快放 30x",      "クイック 30x"),
};

static const ExtLabel4 k_sq_short[Z8_SQ_MODE_COUNT] = {
    LABEL4("Off",      "关闭",    "關閉",    "OFF"),
    LABEL4("Slow 24p", "慢 24p",  "慢 24p",  "24p"),
    LABEL4("Slow 25p", "慢 25p",  "慢 25p",  "25p"),
    LABEL4("Slow 30p", "慢 30p",  "慢 30p",  "30p"),
    LABEL4("Slow 50p", "慢 50p",  "慢 50p",  "50p"),
    LABEL4("Slow 60p", "慢 60p",  "慢 60p",  "60p"),
    LABEL4("Fast 2x",  "快 2x",   "快 2x",   "2x"),
    LABEL4("Fast 4x",  "快 4x",   "快 4x",   "4x"),
    LABEL4("Fast 8x",  "快 8x",   "快 8x",   "8x"),
    LABEL4("Fast 12x", "快 12x",  "快 12x",  "12x"),
    LABEL4("Fast 24x", "快 24x",  "快 24x",  "24x"),
    LABEL4("Fast 30x", "快 30x",  "快 30x",  "30x"),
};

static const uint16_t *pick4(const ExtLabel4 *l, uint32_t lang) {
    if (lang == EXT_LANG_ZH_CN) return l->sc;
    if (lang == EXT_LANG_ZH_TW) return l->tc;
    if (lang == EXT_LANG_JA)    return l->ja;
    return l->en;
}

/* ============================================================================
 * 2. Public Text Resolution (called from live_ui_menu_text for 0x1F50..0x1F5F)
 * ============================================================================ */
int v71nf_ext_menu_lookup_text(int32_t language, uint32_t text_id,
                               const uint16_t **text_out, uint32_t *bytes_out) {
    if (!text_out || !bytes_out) return 0;
    const ExtLabel4 *lbl = NULL;
    if (text_id == EXT_TITLE_TEXT_ID) lbl = &k_title;
    else if (text_id == EXT_HELP_TEXT_ID) lbl = &k_help;
    else if (text_id >= EXT_EMPTY_TEXT_ID && text_id <= EXT_LAST_TEXT_ID) lbl = &k_empty;
    else if (text_id >= Z8_SQ_IMENU_TEXT_BASE && text_id <= Z8_SQ_IMENU_TEXT_LAST)
        lbl = &k_sq_imenu_banner[text_id - Z8_SQ_IMENU_TEXT_BASE];
    else
        return sq_native_lookup_text(language, text_id, text_out, bytes_out);
    const uint16_t *s = pick4(lbl, (uint32_t)language);
    uint32_t n = 0u;
    while (s[n]) ++n;
    *text_out = s;
    *bytes_out = n * (uint32_t)sizeof(uint16_t);
    return 1;
}

#ifndef V71R7_HOST_TEST

/* ============================================================================
 * 3. Heap-Backed UI State (ZERO static .data/.bss!)
 * ============================================================================ */
#define EXT_UI_CTX_MAGIC UINT32_C(0x3155464E) /* 'NFU1' */

typedef struct {
    uint8_t record[24];
    uint8_t buffer[128];
} ExtTextLease;

typedef struct {
    uint32_t magic;
    uint8_t *page;
    uint32_t active;
    uint32_t epoch;
    uint32_t timer_epoch;
    uint32_t view;
    uint32_t language;
    uint32_t bound;
    uint32_t root_focus;
    uint16_t root_row;
    uint16_t root_scroll;
    int16_t  root_view[4];
    uint32_t reset_armed;
    uint32_t reset_done;
    uint32_t row_count;
    uint32_t last_hash;
    ExtTextLease saved_text[EXT_CHILD_ROWS + 1u];
    uint8_t  saved_fonts[2][16];
    uint8_t  saved_disabled[EXT_CHILD_ROWS];
} ExtUiCtx;

/* Exact Nikon Z8 C3.11 action request ABI (0x403DB910 -> 0x40508DA0 -> 0x40508E04). */
typedef struct {
    uint8_t  *page;
    uint32_t  event;
    uint32_t  target;
} ExtMenuAction;
_Static_assert(offsetof(ExtMenuAction, page) == 0u, "ExtMenuAction.page offset");
_Static_assert(offsetof(ExtMenuAction, event) == 8u, "ExtMenuAction.event offset");
_Static_assert(offsetof(ExtMenuAction, target) == 12u, "ExtMenuAction.target offset");

static ExtUiCtx *ui_ctx_get(int create) {
    volatile Z8NfControlState *c = z8_nf_ctrl();
    uintptr_t p = __atomic_load_n(&c->ext_ui_ctx, __ATOMIC_ACQUIRE);
    if (p > 1u) {
        ExtUiCtx *u = (ExtUiCtx *)p;
        return (u->magic == EXT_UI_CTX_MAGIC) ? u : NULL;
    }
    if (!create || p == 1u) return NULL;
    uintptr_t exp = 0u;
    if (!__atomic_compare_exchange_n(&c->ext_ui_ctx, &exp, (uintptr_t)1u,
                                     0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return NULL;
    ExtUiCtx *u = (ExtUiCtx *)ROM_HEAP_ALLOC((uint32_t)sizeof(ExtUiCtx), 0u);
    if (!u) {
        __atomic_store_n(&c->ext_ui_ctx, 0u, __ATOMIC_RELEASE);
        return NULL;
    }
    memset(u, 0, sizeof(*u));
    __atomic_store_n(&u->magic, EXT_UI_CTX_MAGIC, __ATOMIC_RELEASE);
    __atomic_store_n(&c->ext_ui_ctx, (uintptr_t)u, __ATOMIC_RELEASE);
    return u;
}

static uintptr_t ld_ptr(const uint8_t *m) {
    uintptr_t v;
    memcpy(&v, m, sizeof(v));
    return v;
}

static uint32_t ld_u16(const uint8_t *m) {
    return (uint32_t)m[0] | ((uint32_t)m[1] << 8u);
}

static void st_u16(uint8_t *m, uint16_t v) {
    memcpy(m, &v, sizeof(v));
}

static int same_ext_page(const void *page) {
    return page && ld_ptr((const uint8_t *)page + 0x50u) == (uintptr_t)&v71nf_ext_child_desc;
}

static uint32_t abs_row(const uint8_t *page) {
    return ld_u16(page + 0x32u) + ld_u16(page + 0x58u);
}

static void *font_rec_ptr(uint32_t font) {
    return (void *)(uintptr_t)(UINT64_C(0xa032bf0c8) + 16u * font);
}

static void *text_rec_ptr(uint32_t idx) {
    return (void *)(uintptr_t)(UINT64_C(0xa032bd4a8) + 24u * (TEXT_BASE + idx));
}

static void *dis_flags_ptr(void) {
    return (void *)(uintptr_t)(UINT64_C(0xa032aa850) + EXT_ROW_BASE_ITEM - 0x2921u);
}

static int timer_active(void (**cb_out)(void)) {
    int act = *(const volatile uint8_t *)(uintptr_t)UINT64_C(0xa032b4ba0) != 0u;
    if (cb_out) *cb_out = (void (*)(void))ld_ptr((const uint8_t *)(uintptr_t)UINT64_C(0xa032b4bb0));
    return act;
}

static void widgets_lease(ExtUiCtx *u, int save) {
    for (uint32_t i = 0u; i <= EXT_STATUS_SLT; ++i) {
        ExtTextLease *l = &u->saved_text[i];
        uint8_t *rec = (uint8_t *)text_rec_ptr(i);
        if (!rec) continue;
        uintptr_t buf = 0u;
        if (save) memcpy(l->record, rec, sizeof(l->record));
        memcpy(&buf, l->record + 8u, sizeof(buf));
        if (save) {
            if (buf) memcpy(l->buffer, (const void *)buf, sizeof(l->buffer));
        } else {
            if (buf) memcpy((void *)buf, l->buffer, sizeof(l->buffer));
            memcpy(rec, l->record, sizeof(l->record));
        }
    }
    const uint32_t fonts[2] = { FONT_FILE, FONT_WIDE };
    for (uint32_t i = 0u; i < 2u; ++i) {
        void *rec = font_rec_ptr(fonts[i]);
        if (!rec) continue;
        if (save) memcpy(u->saved_fonts[i], rec, sizeof(u->saved_fonts[i]));
        else memcpy(rec, u->saved_fonts[i], sizeof(u->saved_fonts[i]));
    }
    void *fl = dis_flags_ptr();
    if (fl) {
        if (save) memcpy(u->saved_disabled, fl, EXT_CHILD_ROWS);
        else memcpy(fl, u->saved_disabled, EXT_CHILD_ROWS);
    }
}

/* ============================================================================
 * 4. UTF-16LE Formatting Helpers (zero libc, zero overflow, strict scalar)
 * ============================================================================ */
typedef struct {
    uint16_t buf[64];
    uint32_t len;
} WBuf;

static void wb_init(WBuf *b) { b->len = 0u; b->buf[0] = 0u; }

static void wb_cat_w(WBuf *b, const uint16_t *s) {
    if (!s) return;
    while (*s && b->len < 62u) b->buf[b->len++] = *s++;
    b->buf[b->len] = 0u;
}

static void wb_cat_a(WBuf *b, const char *s) {
    if (!s) return;
    while (*s && b->len < 62u) b->buf[b->len++] = (uint16_t)(uint8_t)*s++;
    b->buf[b->len] = 0u;
}

static void wb_cat_u32(WBuf *b, uint32_t v) {
    char tmp[12];
    uint32_t n = 0u;
    do { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; } while (v && n < 11u);
    while (n && b->len < 62u) b->buf[b->len++] = (uint16_t)(uint8_t)tmp[--n];
    b->buf[b->len] = 0u;
}

static void wb_kv_lbl(WBuf *b, const ExtLabel4 *k, const ExtLabel4 *v, uint32_t lang) {
    wb_init(b);
    wb_cat_w(b, pick4(k, lang));
    wb_cat_a(b, ": ");
    wb_cat_w(b, pick4(v, lang));
}

static void wb_kv_a(WBuf *b, const ExtLabel4 *k, const char *v, uint32_t lang) {
    wb_init(b);
    wb_cat_w(b, pick4(k, lang));
    wb_cat_a(b, ": ");
    wb_cat_a(b, v);
}

static void bind_wide_slot(void *node, uint32_t slot_idx, uint32_t lang, const uint16_t *val) {
    if (!node) return;
    ROM_SET_WIDE(val, TEXT_BASE + slot_idx, FONT_WIDE);
    if (lang == EXT_LANG_JA || lang == EXT_LANG_ZH_CN || lang == EXT_LANG_ZH_TW) {
        uint8_t *fr = (uint8_t *)font_rec_ptr(FONT_WIDE);
        if (fr) *fr = (uint8_t)ROM_TEXT_FONT(lang, 0x8aeu);
    }
    (void)ROM_BIND_TEXT(node, 0u, 0u);
    (void)ROM_BIND_TEXT(node, TEXT_BASE + slot_idx, 4u);
    ROM_DIRTY(node, 1u);
}

/* ============================================================================
 * 5. Layout, Rendering & View Row Builders
 * ============================================================================ */
static uint32_t view_row_count(uint32_t view, const ExtSnapshot *s) {
    if (s->safe_bypass && view == VIEW_ROOT) return 4u;
    switch (view) {
    case VIEW_ROOT:    return 8u;
    case VIEW_LIVE:    return 7u;
    case VIEW_FILMSIM: return 12u;
    case VIEW_LUT:     return 8u;
    case VIEW_C64:     return 6u;
    case VIEW_SQ:      return 7u;
    case VIEW_DIAG:    return 6u;
    default:           return 1u;
    }
}

static void apply_layout(ExtUiCtx *u, uint8_t *page, uint32_t count, int restore_root) {
    uint32_t old = abs_row(page);
    if (old < EXT_CHILD_ROWS) ROM_ROW_FOCUS(page, old, 0u);
    for (uint32_t i = 0u; i < EXT_CHILD_ROWS; ++i) {
        uint32_t item = EXT_ROW_BASE_ITEM + i;
        int show = (i < count);
        void *widget = ROM_FIND_WIDGET(item, page + 0x18u);
        ROM_ROW_DISABLE(page, i, (uint32_t)!show);
        if (!widget) continue;
        uintptr_t rdraw = (uintptr_t)ROM_ROW_DRAW;
        memcpy((uint8_t *)widget + 0x48u, &rdraw, sizeof(rdraw));
        ROM_DIRTY(widget, (uint32_t)show);
        for (uint32_t cid = VALUE_CHILD; cid <= 0x4baau; ++cid) {
            void *ch = ROM_FIND_CHILD(page, item, cid);
            if (ch) ROM_DYNAMIC(ch, 0u);
        }
    }
    st_u16(page + 0x30u, (uint16_t)ROM_ROW_COUNT(page));
    st_u16(page + 0x32u, restore_root ? u->root_row : 0u);
    st_u16(page + 0x58u, restore_root ? u->root_scroll : 0u);
    ROM_LIST_LAYOUT(page);
    for (uint32_t i = 0u; i < EXT_CHILD_ROWS; ++i) {
        uint8_t *w = (uint8_t *)ROM_FIND_WIDGET(EXT_ROW_BASE_ITEM + i, page + 0x18u);
        if (!w) continue;
        int16_t b[4];
        memcpy(b, w + 0x10u, sizeof(b));
        b[2] = (int16_t)(b[0] + 632);
        ROM_RECT(w, b);
        const int16_t t[4] = {
            (int16_t)(b[0] + 8), (int16_t)(b[1] + 8),
            (int16_t)(b[2] - 8), (int16_t)(b[1] + 48)
        };
        memcpy(w + 0xc0u, t, sizeof(t));
    }
    ROM_VIEW_LAYOUT(page);
    if (restore_root) {
        st_u16(page + 0x32u, u->root_row);
        st_u16(page + 0x58u, u->root_scroll);
    }
    uint32_t vid = ROM_VIEW_ID(2u);
    int16_t rect[4] = { 0, 0, 0, 0 };
    if (restore_root) {
        memcpy(rect, u->root_view, sizeof(rect));
    } else {
        ROM_VIEW_RECT(vid, rect);
        rect[3] = (int16_t)(rect[3] - rect[1]);
        rect[1] = 0;
    }
    ROM_VIEW_SET(vid, rect);
    uint32_t focus = restore_root ? u->root_focus : 0u;
    if (focus >= count) focus = 0u;
    ROM_ROW_FOCUS(page, focus, 1u);
    ROM_SCROLLBAR(page);
}

static void format_row(const ExtUiCtx *u, const ExtSnapshot *s, uint32_t row, uint32_t lang, WBuf *b) {
    wb_init(b);
    if (s->safe_bypass && u->view == VIEW_ROOT) {
        if (row == 0u) wb_cat_w(b, pick4(&k_bp_dormant, lang));
        else if (row == 1u) wb_cat_w(b, pick4((s->bypass_reason == Z8_NF_BYPASS_SAFE_FLAG) ? &k_bp_rm_flag : &k_bp_init_dir, lang));
        else if (row == 2u) wb_cat_w(b, pick4(&k_r_diag, lang));
        else wb_cat_w(b, pick4(&k_back, lang));
        return;
    }

    switch (u->view) {
    case VIEW_ROOT:
        if (row == 0u) wb_kv_lbl(b, &k_r_live, s->live_req ? &k_on : &k_off, lang);
        else if (row == 1u) {
            int fs_on = (s->fs_cfg.film_style == Z8_STYLE_NIKON_ZF && s->fs_cfg.zf_intensity > 0u) ||
                        (s->fs_cfg.hdf_level > 0u);
            wb_kv_lbl(b, &k_r_filmsim, fs_on ? &k_on : &k_off, lang);
        } else if (row == 2u) wb_kv_lbl(b, &k_r_lut, s->lut_state.master_on ? &k_on : &k_off, lang);
        else if (row == 3u) {
            wb_cat_w(b, pick4(&k_r_c64, lang));
            wb_cat_a(b, ": ");
            wb_cat_u32(b, s->c64_limit ? s->c64_limit : 9u);
            wb_cat_a(b, s->active_drive == 2u ? " (B:)" : " (A:)");
        } else if (row == 4u) wb_kv_lbl(b, &k_r_portrait, s->portrait_on ? &k_on : &k_off, lang);
        else if (row == 5u) {
            if (!s->sq_master_on) {
                wb_kv_lbl(b, &k_r_sq, &k_off, lang);
            } else {
                uint32_t sqm = (s->sq_mode < Z8_SQ_MODE_COUNT) ? s->sq_mode : 0u;
                wb_kv_lbl(b, &k_r_sq, (sqm == 0u) ? &k_on : &k_sq_short[sqm], lang);
            }
        } else if (row == 6u) wb_cat_w(b, pick4(&k_r_diag, lang));
        else wb_cat_w(b, pick4(&k_back, lang));
        break;

    case VIEW_LIVE:
        if (row == 0u) wb_cat_w(b, pick4(&k_back_up, lang));
        else if (row == 1u) wb_kv_lbl(b, &k_lp_sw, s->live_req ? &k_on : &k_off, lang);
        else if (row == 2u) wb_kv_lbl(b, &k_lp_mute, s->live_mute ? &k_on : &k_off, lang);
        else if (row == 3u) {
            wb_cat_w(b, pick4(&k_lp_key, lang));
            wb_cat_a(b, ": ");
            if (s->live_pb_key == 9u) wb_cat_a(b, "REC");
            else wb_cat_w(b, pick4(&k_off, lang));
        } else if (row == 4u) {
            wb_kv_lbl(b, &k_lp_store, (s->live_storage == 2u) ? &k_lp_st_leg : &k_lp_st_100, lang);
        } else if (row == 5u) wb_cat_w(b, pick4(&k_lp_log, lang));
        else {
            const char *phs = (s->live_phase == 0u) ? "OFF" :
                              (s->live_phase == 1u) ? "PRP" :
                              (s->live_phase == 2u) ? "WRM" :
                              (s->live_phase == 3u) ? "RDY" :
                              (s->live_phase == 4u) ? "BSY" :
                              (s->live_phase == 5u) ? "ERR" :
                              (s->live_phase == 6u) ? "CRD" : "?";
            wb_cat_w(b, pick4(&k_lp_stat, lang));
            wb_cat_a(b, ": "); wb_cat_a(b, phs);
            wb_cat_a(b, " TX "); wb_cat_u32(b, s->live_tx);
            if (s->live_tx_err) { wb_cat_a(b, " E"); wb_cat_u32(b, s->live_tx_err); }
            wb_cat_a(b, " ENC "); wb_cat_u32(b, s->live_encoded);
            wb_cat_a(b, " PB "); wb_cat_u32(b, s->live_pb_frames);
        }
        break;

    case VIEW_FILMSIM:
        if (row == 0u) wb_cat_w(b, pick4(&k_back_up, lang));
        else if (row == 1u) wb_kv_lbl(b, &k_fs_style, (s->fs_cfg.film_style == Z8_STYLE_NIKON_ZF) ? &k_zf_grain : &k_off, lang);
        else if (row == 2u) {
            wb_cat_w(b, pick4(&k_fs_int, lang));
            wb_cat_a(b, ": ");
            wb_cat_u32(b, s->fs_cfg.zf_intensity);
        } else if (row == 3u) {
            const ExtLabel4 *sz = (s->fs_cfg.zf_size == 1u) ? &k_small :
                                  (s->fs_cfg.zf_size == 3u) ? &k_large : &k_medium;
            wb_kv_lbl(b, &k_fs_size, sz, lang);
        } else if (row == 4u) wb_kv_lbl(b, &k_fs_blur, s->fs_cfg.zf_blur_mode ? &k_sharp : &k_zf_exact, lang);
        else if (row == 5u) {
            const ExtLabel4 *hl = (s->fs_cfg.hdf_level == 1u) ? &k_weak :
                                  (s->fs_cfg.hdf_level == 2u) ? &k_medium :
                                  (s->fs_cfg.hdf_level == 3u) ? &k_strong : &k_off;
            wb_kv_lbl(b, &k_fs_hdf, hl, lang);
        } else if (row == 6u) {
            const ExtLabel4 *hs = (s->fs_cfg.hdf_style == Z8_HDF_STYLE_BLACK_MIST) ? &k_hdf_bm :
                                  (s->fs_cfg.hdf_style == Z8_HDF_STYLE_WHITE_MIST) ? &k_hdf_wm : &k_hdf_std;
            wb_kv_lbl(b, &k_fs_hdf_sty, hs, lang);
        } else if (row == 7u) wb_kv_lbl(b, &k_fs_mode, s->fs_cfg.apply_mode ? &k_per_np3 : &k_global, lang);
        else if (row == 8u) wb_kv_lbl(b, &k_fs_live, s->fs_cfg.live_link ? &k_on : &k_off, lang);
        else if (row == 9u) wb_kv_lbl(b, &k_fs_wysi, s->fs_cfg.wysiwyg_preview ? &k_on : &k_off, lang);
        else if (row == 10u) wb_kv_lbl(b, &k_fs_xm6, s->fs_cfg.xm6_mode ? &k_arm_only : &k_auto, lang);
        else {
            const ExtLabel4 *ds = (s->xm6_diag_state == Z8_NF_XM6_DIAG_RUNNING) ? &k_diag_busy :
                                  (s->xm6_diag_state == Z8_NF_XM6_DIAG_PASS)    ? &k_diag_pass :
                                  (s->xm6_diag_state == Z8_NF_XM6_DIAG_FAIL)    ? &k_diag_fail : &k_diag_run;
            wb_kv_lbl(b, &k_fs_diag, ds, lang);
        }
        break;

    case VIEW_LUT:
        if (row == 0u) wb_cat_w(b, pick4(&k_back_up, lang));
        else if (row == 1u) wb_kv_lbl(b, &k_lt_master, s->lut_state.master_on ? &k_on : &k_off, lang);
        else if (row == 2u) wb_kv_lbl(b, &k_lt_prev, s->lut_state.preview_on ? &k_on : &k_off, lang);
        else if (row == 3u) wb_kv_lbl(b, &k_lt_still, s->lut_state.still_on ? &k_on : &k_off, lang);
        else if (row == 4u) wb_kv_lbl(b, &k_lt_live, s->lut_state.live_on ? &k_on : &k_off, lang);
        else if (row == 5u) wb_cat_w(b, pick4(&k_lt_clear, lang));
        else if (row == 6u) wb_cat_w(b, pick4(&k_lt_reset, lang));
        else {
            if (s->lut_state.active_path[0]) wb_kv_a(b, &k_lt_cur, s->lut_state.active_path, lang);
            else wb_kv_lbl(b, &k_lt_cur, &k_none, lang);
        }
        break;

    case VIEW_C64:
        if (row == 0u) wb_cat_w(b, pick4(&k_back_up, lang));
        else if (row == 1u) {
            wb_cat_w(b, pick4(&k_c64_lim, lang));
            wb_cat_a(b, ": ");
            wb_cat_u32(b, s->c64_limit ? s->c64_limit : 9u);
        } else if (row == 2u) {
            wb_cat_w(b, pick4(&k_c64_drv, lang));
            wb_cat_a(b, ": ");
            if (s->pref_drive == SC_DRIVE_A) wb_cat_a(b, "CFx (A)");
            else if (s->pref_drive == SC_DRIVE_B) wb_cat_a(b, "SD (B)");
            else wb_cat_w(b, pick4(&k_auto, lang));
        } else if (row == 3u) wb_cat_w(b, pick4(&k_c64_sync, lang));
        else if (row == 4u) {
            wb_cat_w(b, pick4(&k_c64_info, lang));
            wb_cat_a(b, ": "); wb_cat_u32(b, s->c64_used_slots);
            wb_cat_a(b, "  Gen "); wb_cat_u32(b, s->c64_head_gen);
            wb_cat_a(b, "  Save "); wb_cat_u32(b, s->c64_commits);
        } else {
            wb_kv_a(b, &k_c64_card, s->active_drive == 2u ? "B: (SD)" : "A: (CFx)", lang);
        }
        break;

    case VIEW_SQ:
        if (row == 0u) wb_cat_w(b, pick4(&k_back_up, lang));
        else if (row == 1u) wb_kv_lbl(b, &k_sq_master, s->sq_master_on ? &k_on : &k_off, lang);
        else if (row == 2u) {
            uint32_t sqm = (s->sq_mode < Z8_SQ_MODE_COUNT) ? s->sq_mode : 0u;
            wb_kv_lbl(b, &k_sq_mode, &k_sq_modes[sqm], lang);
        } else if (row == 3u) wb_cat_w(b, pick4(&k_sq_reset, lang));
        else if (row == 4u) {
            uint32_t bank = s->sq_active_bank & 3u;
            uint32_t g2m  = s->sq_g2_btn_mask[bank] & 0xFFFFu;
            char bk[5] = { '[', (char)('A' + bank), ']', ' ', '\0' };
            wb_cat_w(b, pick4(&k_sq_g2_bind, lang));
            wb_cat_a(b, ": ");
            wb_cat_a(b, bk);
            if (g2m == 0u) {
                wb_cat_w(b, pick4(&k_none, lang));
            } else {
                uint32_t shown = 0u;
                for (uint32_t i = 0u; i < Z8_SQ_G2_BTN_COUNT; ++i) {
                    if ((g2m & (1u << i)) == 0u) continue;
                    const Z8SqG2BtnInfo *bi = z8_sq_g2_btn_info(i);
                    if (!bi) continue;
                    if (shown > 0u) wb_cat_a(b, "/");
                    if (shown < 3u) {
                        wb_cat_a(b, bi->short_name);
                    } else {
                        wb_cat_a(b, "+");
                        break;
                    }
                    ++shown;
                }
            }
            if (s->sq_f6_on) wb_cat_a(b, " (f6)");
        } else if (row == 5u) {
            uint32_t g1m = s->sq_g1_slot_mask & 0x0FFFu;
            wb_cat_w(b, pick4(&k_sq_g1_bind, lang));
            wb_cat_a(b, ": ");
            if (g1m == 0u) {
                wb_cat_w(b, pick4(&k_none, lang));
            } else {
                uint32_t shown = 0u;
                for (uint32_t s_idx = 0u; s_idx < Z8_SQ_G1_SLOT_COUNT; ++s_idx) {
                    if ((g1m & (1u << s_idx)) == 0u) continue;
                    if (shown > 0u) wb_cat_a(b, " ");
                    wb_cat_a(b, "#");
                    wb_cat_u32(b, s_idx + 1u);
                    ++shown;
                    if (shown >= 4u) { wb_cat_a(b, "+"); break; }
                }
            }
        } else {
            wb_cat_w(b, pick4(&k_sq_stat, lang));
            wb_cat_a(b, ": R "); wb_cat_u32(b, s->sq_sessions);
            wb_cat_a(b, " D "); wb_cat_u32(b, s->sq_isp_dropped);
            wb_cat_a(b, " K "); wb_cat_u32(b, s->sq_hotkey_cycles);
            wb_cat_a(b, " i "); wb_cat_u32(b, s->sq_imenu_hits);
        }
        break;

    case VIEW_DIAG:
        if (row == 0u) wb_cat_w(b, pick4(&k_back_up, lang));
        else if (row == 1u) wb_kv_a(b, &k_dg_fw, "C 4.16 Pure EL1 +USB", lang);
        else if (row == 2u) {
            wb_cat_w(b, pick4(&k_dg_saves, lang));
            wb_cat_a(b, ": OK "); wb_cat_u32(b, s->cfg_saves_ok);
            wb_cat_a(b, " ERR "); wb_cat_u32(b, s->cfg_saves_err);
        } else if (row == 3u) {
            wb_cat_a(b, "LP:"); wb_cat_u32(b, s->live_tx);
            wb_cat_a(b, " FS:"); wb_cat_u32(b, s->fs_status.photo_applied);
            wb_cat_a(b, " XM6:"); wb_cat_u32(b, s->fs_status.xm6_still_ok);
        } else if (row == 4u) {
            extern uint32_t z8_nf_ptp_status_ui(uint32_t *executions_out);
            uint32_t usb_reqs = 0u;
            uint32_t usb_on = z8_nf_ptp_status_ui(&usb_reqs);
            wb_cat_a(b, "LUT:"); wb_cat_u32(b, s->lut_state.grades);
            wb_cat_a(b, " C64:"); wb_cat_u32(b, s->c64_used_slots);
            wb_cat_a(b, " USB:"); wb_cat_a(b, usb_on ? "ON" : "OFF");
            if (usb_reqs) { wb_cat_a(b, "("); wb_cat_u32(b, usb_reqs); wb_cat_a(b, ")"); }
        } else {
            const ExtLabel4 *rl = u->reset_done ? &k_dg_done :
                                  u->reset_armed ? &k_dg_confirm : &k_dg_reset;
            wb_cat_w(b, pick4(rl, lang));
        }
        break;
    }
}

static void release_ui(ExtUiCtx *u) {
    if (!u || !u->page) return;
    u->page = NULL;
    ++u->epoch;
    u->timer_epoch = 0u;
    void (*cb)(void) = NULL;
    if (timer_active(&cb) && cb == ext_menu_timer) ROM_TIMER_CANCEL(TIMER_SLOT);
    ROM_DRAW_FENCE();
    widgets_lease(u, 0);
    u->active = 0u;
    u->bound = 0u;
}

static void maybe_timer(ExtUiCtx *u) {
    if (u && u->active && !timer_active(NULL)) {
        u->timer_epoch = u->epoch;
        if (!ROM_TIMER_START(TIMER_SLOT, 200u, ext_menu_timer)) u->timer_epoch = 0u;
    }
}

static void render_view(ExtUiCtx *u, uint8_t *page, int relayout, int restore_root) {
    ExtSnapshot snap;
    ext_cfg_snapshot(&snap);
    uint32_t lang = ROM_LANGUAGE();
    uint32_t cnt = view_row_count(u->view, &snap);

    /* Hash snapshot + UI state so periodic timer only repaints on real changes */
    uint32_t h = ext_crc32_ieee((const uint8_t *)&snap, sizeof(snap));
    h ^= (u->view << 24u) ^ (lang << 16u) ^ (u->reset_armed << 8u) ^ u->reset_done;

    if (!u->bound || relayout || cnt != u->row_count || lang != u->language || h != u->last_hash) {
        if (lang != u->language && u->bound) {
            void *ff = font_rec_ptr(FONT_FILE);
            void *fw = font_rec_ptr(FONT_WIDE);
            if (ff) memcpy(ff, u->saved_fonts[0], sizeof(u->saved_fonts[0]));
            if (fw) memcpy(fw, u->saved_fonts[1], sizeof(u->saved_fonts[1]));
        }
        if (!u->bound || relayout || cnt != u->row_count) {
            apply_layout(u, page, cnt, restore_root);
            u->row_count = cnt;
        }
        for (uint32_t i = 0u; i < cnt; ++i) {
            WBuf wb;
            format_row(u, &snap, i, lang, &wb);
            void *node = ROM_FIND_WIDGET(EXT_ROW_BASE_ITEM + i, page + 0x18u);
            bind_wide_slot(node, i, lang, wb.buf);
        }
        void *st = ROM_FIND_WIDGET(TITLE_STATUS, page + 0x18u);
        if (st) {
            const ExtLabel4 *sl = snap.safe_bypass
                ? ((snap.bypass_reason == Z8_NF_BYPASS_SAFE_FLAG) ? &k_st_bp_flag : &k_st_bp_card)
                : ((snap.active_drive == 2u) ? &k_st_pure_b : &k_st_pure_a);
            ROM_DYNAMIC(st, 1u);
            bind_wide_slot(st, EXT_STATUS_SLT, lang, pick4(sl, lang));
        }
        if (!u->bound) u->bound = 1u;
        u->language = lang;
        u->last_hash = h;
        ROM_MARK(page + 0x18u, UINT64_C(0x403efe48));
        ROM_REDRAW(UINT64_C(0x403efe74), 3u, 7u);
    }
    maybe_timer(u);
}

/* ============================================================================
 * 6. Native Page 0x5D5 Lifecycle & Input Callbacks
 * ============================================================================ */
int ext_menu_entry(void *page) {
    if (!same_ext_page(page)) return 0;
    ExtUiCtx *u = ui_ctx_get(1);
    if (!u) return 0;
    if (!u->active || u->page != page) {
        release_ui(u);
        u->page = (uint8_t *)page;
        u->active = 1u;
        ++u->epoch;
        u->view = VIEW_ROOT;
        u->bound = 0u;
        u->root_focus = 0u;
        u->reset_armed = 0u;
        u->reset_done = 0u;
        u->language = UINT32_MAX;
        widgets_lease(u, 1);
    }
    render_view(u, (uint8_t *)page, 1, 0);
    return 0;
}

int ext_menu_exit(void *page) {
    ExtUiCtx *u = ui_ctx_get(0);
    if (u && u->active && u->page == page) release_ui(u);
    return 0;
}

int ext_menu_refresh(void *page) {
    ExtUiCtx *u = ui_ctx_get(0);
    if (!u || !u->active || u->page != page || !same_ext_page(page)) return 0;
    /* Do NOT consume u->bound==1 here: Nikon may still run ROM_LIST_LAYOUT right after
     * refresh during page open. Re-apply layout now AND let the first 200ms timer confirm it. */
    render_view(u, (uint8_t *)page, (u->bound == 1u) ? 1 : 0, 0);
    return 0;
}

void ext_menu_timer(void) {
    ExtUiCtx *u = ui_ctx_get(0);
    if (!u || !u->active || !u->timer_epoch || u->timer_epoch != u->epoch) return;
    if (ROM_CURRENT_PAGE() != u->page || !same_ext_page(u->page)) {
        release_ui(u);
        return;
    }
    int first_post_entry = (u->bound == 1u);
    if (first_post_entry) u->bound = 2u;
    render_view(u, u->page, first_post_entry, 0);
}

static void leave_subview(ExtUiCtx *u) {
    u->view = VIEW_ROOT;
    u->reset_armed = 0u;
    u->reset_done = 0u;
    render_view(u, u->page, 1, 1);
}

int ext_menu_back_action(void *action_arg) {
    ExtMenuAction *a = (ExtMenuAction *)action_arg;
    if (!a) return 0;
    ExtUiCtx *u = ui_ctx_get(0);
    if (u && u->active && u->page == a->page && same_ext_page(a->page) && u->view != VIEW_ROOT) {
        a->target = UI_STAY;
        leave_subview(u);
    } else if (a->event == UI_LEFT || a->event == UI_TOUCH_BACK) {
        ROM_STOCK_BACK_ACTION(a);
    }
    return 0;
}

int ext_menu_activate(void *action_arg) {
    ExtMenuAction *a = (ExtMenuAction *)action_arg;
    ExtUiCtx *u = ui_ctx_get(0);
    if (!a || !u || !u->active || u->page != a->page || !same_ext_page(a->page)) return 0;
    uint32_t ev = a->event;
    if (ev != 0x286u && ev != 0x28bu && ev != 0x29fu && ev != 0x2aeu) return 0;
    uint32_t row = abs_row(u->page);
    if (row >= u->row_count) return 0;

    ExtSnapshot s;
    ext_cfg_snapshot(&s);

    if (s.safe_bypass && u->view == VIEW_ROOT) {
        if (row == 1u && s.bypass_reason != Z8_NF_BYPASS_SAFE_FLAG) {
            ext_cfg_request_action(Z8_NF_ACT_INIT_DIR);
            int first_post_entry = (u->bound == 1u);
    if (first_post_entry) u->bound = 2u;
    render_view(u, u->page, first_post_entry, 0);
        } else if (row == 2u) {
            u->root_row = (uint16_t)ld_u16(u->page + 0x32u);
            u->root_scroll = (uint16_t)ld_u16(u->page + 0x58u);
            u->root_focus = row;
            ROM_VIEW_RECT(ROM_VIEW_ID(2u), u->root_view);
            u->view = VIEW_DIAG;
            render_view(u, u->page, 1, 0);
        } else if (row == 3u) {
            a->target = EXT_PARENT_PAGE;
        }
        return 0;
    }

    if (u->view == VIEW_ROOT) {
        if (row <= 3u || row == 5u || row == 6u) {
            u->root_row = (uint16_t)ld_u16(u->page + 0x32u);
            u->root_scroll = (uint16_t)ld_u16(u->page + 0x58u);
            u->root_focus = row;
            ROM_VIEW_RECT(ROM_VIEW_ID(2u), u->root_view);
            u->view = (row == 0u) ? VIEW_LIVE :
                      (row == 1u) ? VIEW_FILMSIM :
                      (row == 2u) ? VIEW_LUT :
                      (row == 3u) ? VIEW_C64 :
                      (row == 5u) ? VIEW_SQ : VIEW_DIAG;
            u->reset_armed = 0u;
            u->reset_done = 0u;
            render_view(u, u->page, 1, 0);
        } else if (row == 4u) {
            ext_cfg_apply_portrait(s.portrait_on ? 0u : 1u);
            int first_post_entry = (u->bound == 1u);
    if (first_post_entry) u->bound = 2u;
    render_view(u, u->page, first_post_entry, 0);
        } else if (row == 7u) {
            a->target = EXT_PARENT_PAGE;
        }
        return 0;
    }

    if (row == 0u) {
        leave_subview(u);
        return 0;
    }

    switch (u->view) {
    case VIEW_LIVE:
        if (row == 1u) ext_cfg_apply_live(s.live_req ? 0u : 1u, s.live_mute, s.live_pb_key);
        else if (row == 2u) ext_cfg_apply_live(s.live_req, s.live_mute ? 0u : 1u, s.live_pb_key);
        else if (row == 3u) ext_cfg_apply_live(s.live_req, s.live_mute, s.live_pb_key ? 0u : 9u);
        else if (row == 4u) ext_cfg_apply_live_storage((s.live_storage == 2u) ? 0u : 2u);
        else if (row == 5u) ext_cfg_request_action(Z8_NF_ACT_FLUSH_LP_LOG);
        break;

    case VIEW_FILMSIM: {
        Z8FilmSimConfig c = s.fs_cfg;
        if (row == 1u) {
            c.film_style = (c.film_style == Z8_STYLE_NIKON_ZF) ? Z8_STYLE_OFF : Z8_STYLE_NIKON_ZF;
            if (c.film_style == Z8_STYLE_NIKON_ZF && c.zf_intensity == 0u) c.zf_intensity = 3u;
            ext_cfg_apply_filmsim(&c);
        } else if (row == 2u) {
            c.zf_intensity = (uint8_t)((c.zf_intensity + 1u) % (Z8_ZF_INTENSITY_MAX + 1u));
            c.film_style = c.zf_intensity ? Z8_STYLE_NIKON_ZF : Z8_STYLE_OFF;
            ext_cfg_apply_filmsim(&c);
        } else if (row == 3u) {
            c.zf_size = (uint8_t)((c.zf_size % Z8_ZF_SIZE_MAX) + 1u);
            ext_cfg_apply_filmsim(&c);
        } else if (row == 4u) {
            c.zf_blur_mode = c.zf_blur_mode ? 0u : 1u;
            ext_cfg_apply_filmsim(&c);
        } else if (row == 5u) {
            c.hdf_level = (uint8_t)((c.hdf_level + 1u) % (Z8_HDF_STRONG + 1u));
            ext_cfg_apply_filmsim(&c);
        } else if (row == 6u) {
            c.hdf_style = (uint8_t)((c.hdf_style + 1u) % Z8_HDF_STYLE_COUNT);
            ext_cfg_apply_filmsim(&c);
        } else if (row == 7u) {
            c.apply_mode = c.apply_mode ? 0u : 1u;
            ext_cfg_apply_filmsim(&c);
        } else if (row == 8u) {
            c.live_link = c.live_link ? 0u : 1u;
            ext_cfg_apply_filmsim(&c);
        } else if (row == 9u) {
            c.wysiwyg_preview = c.wysiwyg_preview ? 0u : 1u;
            ext_cfg_apply_filmsim(&c);
        } else if (row == 10u) {
            c.xm6_mode = c.xm6_mode ? 0u : 1u;
            ext_cfg_apply_filmsim(&c);
        } else if (row == 11u) {
            ext_cfg_request_action(Z8_NF_ACT_XM6_DIAG);
        }
        break;
    }

    case VIEW_LUT:
        if (row == 1u) ext_cfg_apply_lut(s.lut_state.master_on ? 0u : 1u, s.lut_state.preview_on, s.lut_state.still_on, s.lut_state.live_on);
        else if (row == 2u) ext_cfg_apply_lut(s.lut_state.master_on, s.lut_state.preview_on ? 0u : 1u, s.lut_state.still_on, s.lut_state.live_on);
        else if (row == 3u) ext_cfg_apply_lut(s.lut_state.master_on, s.lut_state.preview_on, s.lut_state.still_on ? 0u : 1u, s.lut_state.live_on);
        else if (row == 4u) ext_cfg_apply_lut(s.lut_state.master_on, s.lut_state.preview_on, s.lut_state.still_on, s.lut_state.live_on ? 0u : 1u);
        else if (row == 5u) ext_cfg_clear_lut();
        else if (row == 6u) ext_cfg_reset_lut_preview();
        break;

    case VIEW_C64:
        if (row == 1u) {
            uint32_t next = (s.c64_limit == 64u) ? 32u : (s.c64_limit == 32u) ? 9u : 64u;
            ext_cfg_apply_c64_limit(next);
        } else if (row == 2u) {
            uint32_t next = (s.pref_drive + 1u) % 3u;
            ext_cfg_apply_pref_drive(next);
        } else if (row == 3u) {
            ext_cfg_request_action(Z8_NF_ACT_C64_SYNC);
        }
        break;

    case VIEW_SQ:
        if (row == 1u) {
            ext_cfg_apply_sq_master(s.sq_master_on ? 0u : 1u);
        } else if (row == 3u) {
            ext_cfg_apply_sq_reset_mode();
        }
        break;

    case VIEW_DIAG:
        if (row == 5u && !s.safe_bypass) {
            if (!u->reset_armed) {
                u->reset_armed = 1u;
                u->reset_done = 0u;
            } else {
                u->reset_armed = 0u;
                u->reset_done = 1u;
                ext_cfg_request_action(Z8_NF_ACT_RESET_ALL);
            }
        }
        break;
    }

    int first_post_entry = (u->bound == 1u);
    if (first_post_entry) u->bound = 2u;
    render_view(u, u->page, first_post_entry, 0);
    return 0;
}

#endif /* !V71R7_HOST_TEST */
