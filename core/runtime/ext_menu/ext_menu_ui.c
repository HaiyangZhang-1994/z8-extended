/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C3.11 Native Pure-EL1 Setup Menu UI Controller (Page 0x5D5).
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
#include "z8_diag_d1.h"
#ifndef V71R7_HOST_TEST
#include "z8_display_menu.h"
_Static_assert(sizeof(FxNativePage) == 96u, "C3.11 page stride");
#endif
#include "z8_voice_prompt.h"
#include "z8_face_vault.h"
#include "z8_p0_ux_bridge.h"
#include "z8_faceprio_abi.h"
#include "z8_subject_policy_abi.h"
#include "z8_subject_policy_v2_abi.h"
#include "z8_af_b1_abi.h"
#include <string.h>

#if defined(__aarch64__) && !defined(V71R7_HOST_TEST)
#define ENROLL_WIRE_SECTION __attribute__((section(".enroll_ux.wire"), noinline))
#else
#define ENROLL_WIRE_SECTION
#endif

#define FN(address, type) ((type)(uintptr_t)UINT64_C(address))
#define PHOTO_VIDEO_SW_VA         UINT64_C(0xA03BD062C)
#define PHOTO_VIDEO_LEVER_VA      UINT64_C(0x0A03D7C94C)

static inline int ext_is_video_mode(void) {
    return (*(const volatile uint32_t *)(uintptr_t)PHOTO_VIDEO_SW_VA != 0u ||
            *(const volatile uint32_t *)(uintptr_t)PHOTO_VIDEO_LEVER_VA != 0u) ? 1 : 0;
}
#define ROM_PLAY_ALLOWED          FN(0x403ac964, uint32_t (*)(void))
#define ROM_EXIT_MENU_TO_PLAYBACK FN(0x403b1bb0, void (*)(void))
#define ROM_EXIT_MENU_TO_LV       FN(0x403b1c1c, void (*)(void))
#define ROM_CURRENT_PAGE      FN(0x403dbdb4, void *(*)(void))
#define ROM_FIND_WIDGET       FN(0x4039e810, void *(*)(uint32_t, void *))
#define ROM_FIND_CHILD        FN(0x4050a6f0, void *(*)(void *, uint32_t, uint32_t))
#define ROM_DRAW_FENCE        FN(0x402e76d4, void (*)(void))
#define ROM_DIRTY             FN(0x403f62b4, void (*)(void *, uint32_t))
#define ROM_DYNAMIC           FN(0x403f621c, void (*)(void *, uint32_t))
#define ROM_WIDGET_ATTR       FN(0x403f6254, void (*)(void *, uint32_t, uint32_t))
#define ROM_SET_WIDE          FN(0x403f2a58, void (*)(const uint16_t *, uint32_t, uint32_t))
#define ROM_BIND_TEXT         FN(0x4031e178, int (*)(void *, uint32_t, uint32_t))
#define ROM_LANGUAGE          FN(0x4032db54, uint32_t (*)(void))
#define ROM_TEXT_FONT         FN(0x4032e19c, uint32_t (*)(uint32_t, uint32_t))
#define ROM_HELP_LAYOUT       FN(0x403b0c90, void (*)(void *))
#define ROM_ROW_COUNT         FN(0x403afed4, uint32_t (*)(void *))
#define ROM_ITEM_GRAY         FN(0x403b1a5c, void (*)(void *, uint32_t, uint32_t))
#define ROM_ROW_DISABLE       FN(0x403b1ed0, void (*)(void *, uint32_t, uint32_t))
#define ROM_ROW_FOCUS         FN(0x403aff78, void (*)(void *, uint32_t, uint32_t))
#define ROM_ROW_DRAW          UINT64_C(0x4031f060)
#define ROM_LIST_LAYOUT       FN(0x403ae874, void (*)(void *))
#define ROM_VIEW_LAYOUT       FN(0x403aeb38, void (*)(void *))
#define ROM_SCROLLBAR         FN(0x403aec24, void (*)(void *))
#define ROM_END_BAR_LAYOUT    FN(0x403aed8c, void (*)(void *))
#define ROM_BOUNCE_CANCEL     FN(0x403d8864, void (*)(void *, uint32_t))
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
    /* Must be strictly < UI_STAY (0x68c) because Nikon's target dispatcher 0x403af53c
     * executes `cmp w22(#0x68c), w20; b.ls return` and silently drops any target >= 0x68c!
     * Group 2 only uses 0x001..0x5d6 (0x5d7..0x68b belong to Group 5), so (group=2, id=0x68b)
     * is 100% free and intercepted cleanly by ext_menu_page_lookup. */
    FACE_NOTICE_PAGE = 0x68bu,
    FACE_NOTICE_TEXT = 0x1f5du,
    TIMER_SLOT     = 0x1au,
    TITLE_STATUS   = 0x1405u,
    END_BAR_ITEM   = 0x4ba3u,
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
    VIEW_ROOT        = 0u,
    VIEW_LIVE        = 1u,
    VIEW_FILMSIM     = 2u,
    VIEW_LUT         = 3u,
    VIEW_C64         = 4u,
    VIEW_DIAG        = 5u,
    VIEW_SQ          = 6u,
    VIEW_FACEPRIO    = 7u,
    VIEW_FACE_LIST   = 8u,
    VIEW_FACE_DETAIL = 9u,
    VIEW_AF_OPT      = 10u,
    VIEW_AF_MORE     = 11u,
    VIEW_PHOTO_SOURCE = 12u,
    VIEW_C64_DEL     = 13u,
    VIEW_LIVE_FORMAT = 14u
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
static const ExtLabel4 k_help        = LABEL4("Set up photo, movie, and AF\nextensions (Live Photo, Film,\nLUT, C64, S&Q, VIP Face, AI\nAF, Core 2 HD, Bird Radar).\nSelect an item and press ?\nfor detailed help.",
                                              "管理 Z8 全部扩展功能（实况、\n胶片柔光、LUT、64 槽、S&Q、\n人脸优先、AI 追焦、副路高清\n与飞鸟雷达）。\n进入子菜单选中项目后按 ?\n查看详细说明。",
                                              "管理 Z8 全部擴展功能（實況、\n膠片柔光、LUT、64 槽、S&Q、\n人臉優先、AI 追焦、副路高清\n與飛鳥雷達）。\n進入子選單選擇項目後按 ?\n檢視詳細說明。",
                                              "静止画・動画・AF 拡張設定\n（ライブフォト、グレイン、\nLUT、64 スロット、S&Q、VIP\n顔優先、AI AF、Core2 補助）。\n項目を選び ? で詳細を表示。");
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
static const ExtLabel4 k_r_face      = LABEL4("Face Priority & Reg", "人脸优先与注册", "人臉優先與註冊", "顔優先・登録");
static const ExtLabel4 k_r_afopt     = LABEL4("AF Strategy", "对焦策略", "對焦策略", "AF 方式");
static const ExtLabel4 k_r_diag      = LABEL4("Diagnostics & Reset", "诊断与恢复默认", "系統與恢復預設", "情報と初期化");

/* Safe bypass rows */
static const ExtLabel4 k_bp_dormant  = LABEL4("Extensions dormant (0 B)", "扩展已休眠 (0 占用)", "擴展已休眠 (0 佔用)", "全拡張は停止中 (0 B)");
static const ExtLabel4 k_bp_init_dir = LABEL4("Create FWEXT/ on Card", "在存储卡创建 FWEXT 目录", "在記憶卡建立 FWEXT 目錄", "カードに FWEXT 作成");
static const ExtLabel4 k_bp_rm_flag  = LABEL4("Delete SAFE.FLAG & restart", "删除卡上 SAFE.FLAG 后重启", "刪除卡上 SAFE.FLAG 後重啟", "SAFE.FLAG 削除後に再起動");

/* Live Photo sub-view */
static const ExtLabel4 k_lp_sw       = LABEL4("Live Capture", "实况开关", "實況開關", "ライブ撮影");
static const ExtLabel4 k_lp_fmt      = LABEL4("Live Format", "实况格式", "實況格式", "写真形式");
static const ExtLabel4 k_lp_fmt_dual = LABEL4("Dual output", "双格式输出", "雙格式輸出", "両形式で保存");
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
static const ExtLabel4 k_fs_raw      = LABEL4("RAW (NEF) Preview", "RAW 预览应用", "RAW 預覽套用", "RAW プレビュー");
static const ExtLabel4 k_raw_hdf     = LABEL4("HDF Only", "仅 HDF", "僅 HDF", "HDF のみ");
static const ExtLabel4 k_raw_all     = LABEL4("HDF + Grain", "HDF + 颗粒", "HDF + 顆粒", "HDF + グレイン");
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
static const ExtLabel4 k_c64_hide20  = LABEL4("Hide Stock C20", "屏蔽原厂 C20", "隱藏內建 C20", "内蔵 C20 非表示");
static const ExtLabel4 k_c64_del     = LABEL4("Delete C10-64", "删除机内 C10-64", "刪除機內 C10-64", "機内 C10-64 削除");
static const ExtLabel4 k_c64_del_emp = LABEL4("(No C10-C64 slots)", "(机内暂无 C10-64 槽位)", "(機內暫無 C10-64 槽位)", "(機内に C10-C64 なし)");
static const ExtLabel4 k_c64_del_cfm = LABEL4("Tap OK to delete:", "再按 OK 删除(不删卡)", "再按 OK 刪除(不刪卡)", "もう一度 OK で削除:");
static const ExtLabel4 k_c64_prev    = LABEL4("< Prev Page", "< 上一页", "< 上一頁", "< 前のページ");
static const ExtLabel4 k_c64_next    = LABEL4("Next Page >", "下一页 >", "下一頁 >", "次のページ >");
static const ExtLabel4 k_c64_drv     = LABEL4("Preferred Card", "首选存储卡", "首選記憶卡", "優先カード");
static const ExtLabel4 k_c64_sync    = LABEL4("Sync C64 to Card", "立即同步到存储卡", "立即同步到記憶卡", "カードへ同期");
static const ExtLabel4 k_c64_info    = LABEL4("Slots", "已载入", "已載入", "読込数");
static const ExtLabel4 k_c64_card    = LABEL4("Active Card", "活动存储卡", "活動記憶卡", "使用カード");

/* Diagnostics sub-view */
static const ExtLabel4 k_dg_fw       = LABEL4("Firmware", "固件", "韌體", "ファーム");
static const ExtLabel4 k_dg_rec      = LABEL4("Diag Recording", "诊断记录", "診斷記錄", "ログ記録");
static const ExtLabel4 k_dg_photo    = LABEL4("Photo AF Replay", "照片对焦记录", "相片對焦記錄", "写真AF記録");
static const ExtLabel4 k_dg_last     = LABEL4("Latest Fault", "最近错误", "最近異常", "最新エラー");
static const ExtLabel4 k_dg_exp      = LABEL4("Export Now", "立即导出", "立即匯出", "今すぐ出力");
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

/* Face Priority, Native Blue Focus Box & On-Camera Registration sub-views */
static const ExtLabel4 k_fp_mode     = LABEL4("Priority Mode", "优先模式", "優先模式", "優先モード");
static const ExtLabel4 k_fp_m_reid   = LABEL4("Registered VIP", "已注册优先", "已註冊優先", "登録優先");
static const ExtLabel4 k_fp_m_left   = LABEL4("Leftmost Face", "最左人脸", "最左人臉", "左優先");
static const ExtLabel4 k_fp_m_right  = LABEL4("Rightmost Face", "最右人脸", "最右人臉", "右優先");
extern int z8_fp_photo_session(uint32_t target, uint32_t capture);
static const ExtLabel4 shot_label  = LABEL4("Take a photo","拍摄照片注册","拍攝照片註冊","撮影して登録");
static const ExtLabel4 enable_review __attribute__((unused)) = LABEL4("Enable image review","请开启拍摄后显示","請開啟拍攝後顯示","撮影直後の画像確認をオン");
static const ExtLabel4 album_label = LABEL4("Choose from photos","从相册注册","從相簿註冊","画像から登録");
static const ExtLabel4 shot_add    = LABEL4("Take sample photo","拍摄照片补充","拍攝照片補充","撮影して追加");
static const ExtLabel4 album_add   = LABEL4("Choose sample photo","从相册补充","從相簿補充","画像から追加");
static const ExtLabel4 k_fp_enroll = LABEL4("Register person", "人像注册", "人像註冊", "人物登録");
static const ExtLabel4 k_fp_cancel = LABEL4("Cancel registration", "取消注册", "取消註冊", "登録を中止");
static const ExtLabel4 k_fp_busy = LABEL4("Try again later","请稍后重试","請稍後重試","しばらくお待ちください");
static const ExtLabel4 notice_text[] = {
    LABEL4("Switch to photo mode\nto register a face in live view.",
           "请切换至照片模式\n进行实时取景人脸注册",
           "請切換至相片模式\n進行即時取景人臉註冊",
           "静止画モードに切り替えて\nライブビューで顔を登録してください"),
    LABEL4("OK", "确定", "確定", "決定")
};
static const ExtLabel4 k_fp_enr_vid  = LABEL4("Switch to Photo Mode", "请先切换至照片模式", "請先切換至照片模式", "静止画モードへ切替");
static const ExtLabel4 k_fp_learn    = LABEL4("Auto Learn", "自动学习", "自動補充記憶", "自動最適化");
static const ExtLabel4 k_fp_list     = LABEL4("Registered People", "已注册人脸", "已註冊人臉列表", "登録リスト");
static const ExtLabel4 k_fp_bluebox  = LABEL4("VIP Blue Focus Box", "识别时显示蓝框", "識別成功藍色對焦框", "認識時ブルー枠");
static const ExtLabel4 k_fp_sens     = LABEL4("Match Sensitivity", "识别灵敏度", "識別靈敏度", "認識感度");
static const ExtLabel4 k_fp_s_loose  = LABEL4("Loose", "宽松", "寬容", "低");
static const ExtLabel4 k_fp_s_std    = LABEL4("Standard", "标准", "標準", "標準");
static const ExtLabel4 k_fp_s_strict = LABEL4("Strict", "严格", "精準", "高");
static const ExtLabel4 k_fp_mvip     = LABEL4("Multi-VIP Priority", "多目标优先级", "多目標優先級", "複数時の優先");
static const ExtLabel4 k_fp_mv_ord   = LABEL4("List Order (#1..#8)", "按列表顺序", "按列表順序", "リスト順");
static const ExtLabel4 k_fp_mv_best  = LABEL4("Best Match", "最佳匹配", "最佳匹配", "一致度優先");
static const ExtLabel4 k_fp_reload   = LABEL4("Reload Card Gallery", "重新载入人脸库", "重新載入人臉庫", "顔データ再読込");
static const ExtLabel4 k_fp_status   = LABEL4("Status", "状态", "狀態", "状態");
static const ExtLabel4 k_fp_empty    = LABEL4("(Empty - Tap OK to Reg)", "未注册人脸  按 OK 注册", "(無資料 - 按 OK 註冊)", "(未登録 - OK で登録)");

static const ExtLabel4 k_fpd_up      = LABEL4("Move Priority Up", "上移", "優先上移一位", "優先度を上げる");
static const ExtLabel4 k_fpd_down    = LABEL4("Move Priority Down", "下移", "優先下移一位", "優先度を下げる");
static const ExtLabel4 k_fpd_pin     = LABEL4("Pin as #1 Priority", "移至首位", "設為第一優先", "最優先 (#1) に固定");
static const ExtLabel4 k_fpd_inspect = LABEL4("View Sample Photos", "查看样本照片", "檢視樣本照片", "登録サンプル確認");
static const ExtLabel4 k_fpd_angle   = LABEL4("Add sample", "补充学习样本", "補充樣本", "サンプル追加");
static const ExtLabel4 k_fpd_rstlrn  = LABEL4("Reset Learned Data", "重置学习样本", "重設記憶樣本", "自動データ消去");
static const ExtLabel4 k_fpd_del     = LABEL4("Delete Person", "删除此人", "刪除此人物", "削除");
static const ExtLabel4 k_fpd_delcfm  = LABEL4("Tap OK again to Delete!", "再按 OK 确认删除", "再次按 OK 確認刪除!", "もう一度 OK で削除!");

/* Keep the existing action IDs independent of display order.
 * Both drawing and activation use this table. Zero is Back. */
static const uint8_t af_main_rows[] = {0, 1, 11, 2, 8, 4, 5, 12, 13, 10};
static const uint8_t af_more_rows[] = {0, 3, 6, 7, 9};
static uint32_t af_row(uint32_t view, uint32_t row) {
    if (view == VIEW_AF_MORE)
        return row < sizeof(af_more_rows) ? af_more_rows[row] : 0;
    return row < sizeof(af_main_rows) ? af_main_rows[row] : 0;
}
static const ExtLabel4 k_af_more = LABEL4("Advanced AF >", "高级设置 >", "進階設定 >", "詳細設定 >");
static const ExtLabel4 k_af_style = LABEL4("AF Style", "对焦风格", "對焦風格", "AF スタイル");
/* Strategy and scene preset are orthogonal. */
static const ExtLabel4 k_af_strategy[4] = {
    LABEL4("Standard", "标准", "標準", "標準"),
    LABEL4("Panasonic style", "松下风格", "松下風格", "パナソニック風"),
    LABEL4("Sony style", "索尼风格", "索尼風格", "ソニー風"),
    LABEL4("Hybrid", "融合", "融合", "MIX")
};
static const ExtLabel4 k_af_master   = LABEL4("AI AF Enhancement", "策略开关", "策略開關", "AI AF 強化");
static const ExtLabel4 k_af_follow   = LABEL4("Follow Subject Detection", "跟随主体识别", "跟隨主體識別", "被写体検出に連動");
static const ExtLabel4 k_af_preset   = LABEL4("Scene Preset", "场景预设", "場景預設", "シーン設定");
static const ExtLabel4 k_af_p_bird   = LABEL4("Bird & Wildlife", "飞鸟生态", "飛鳥生態", "鳥・動物");
static const ExtLabel4 k_af_p_port   = LABEL4("Portrait & Event", "人像活动", "人像活動", "人物・イベント");
static const ExtLabel4 k_af_p_sport  = LABEL4("Sports & Action", "运动抓拍", "運動抓拍", "スポーツ");
static const ExtLabel4 k_af_p_veh    = LABEL4("Motorsport & Air", "交通赛车", "交通與飛機", "乗り物");
static const ExtLabel4 k_af_p_cust   = LABEL4("Custom CFG", "自定义 CFG", "自訂 CFG", "カスタム CFG");
static const ExtLabel4 k_af_sticky   = LABEL4("Anti-Decoy Lock", "防背景抢焦", "防背景誤焦", "背景抜け防止");
static const ExtLabel4 k_af_coast    = LABEL4("Occlusion Coast", "遮挡续追", "遮擋續追", "一時見失い追尾");
static const ExtLabel4 k_af_part     = LABEL4("Part Stability", "部位稳定", "部位穩定", "瞳・部位安定");
static const ExtLabel4 k_af_depth    = LABEL4("AF Depth Shrink", "景深缩窗", "景深縮窗", "深度 ROI 最適化");
static const ExtLabel4 k_af_wave2    = LABEL4("Wave 2 AI Eye/Twig", "Wave2 眼部/防树枝", "Wave2 眼部/防枝木", "Wave2 AI 補助");
static const ExtLabel4 k_af_c2hd     = LABEL4("Core 2 HD Sub-NPU", "副路高清加速", "副路高清加速", "Core2 高画質補助");
static const ExtLabel4 k_af_c2_modes[Z8_AF_C2_COUNT] = {
    LABEL4("Off", "关闭", "關閉", "OFF"),
    LABEL4("On (Auto)", "开启 (自动联动)", "開啟 (自動連動)", "ON (自動連動)"),
    LABEL4("Birds Only", "仅飞鸟双路", "僅飛鳥雙路", "鳥のみ"),
    LABEL4("People Only", "仅人像放大", "僅人像放大", "人物のみ"),
    LABEL4("Auto HD 480", "仅自动高清", "僅自動高清", "自動 HD 480")
};
static const ExtLabel4 k_af_birdmdl  = LABEL4("Bird Main Model", "飞鸟主路模型", "飛鳥主路模型", "鳥メインモデル");
static const ExtLabel4 k_af_bird_modes[Z8_AF_BIRD_MDL_COUNT] = {
    LABEL4("Balanced (V4)", "稳健单路", "穩健單路", "標準 (V4)"),
    LABEL4("Radar (High-Recall)", "高召回雷达", "高召回雷達", "高感度レーダー")
};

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

enum { C64_DEL_PAGE_SIZE = 10u };

static uint32_t c64_del_layout(uint32_t total, uint32_t page,
                               uint32_t *start_out, uint32_t *items_out,
                               uint32_t *has_prev_out, uint32_t *has_next_out) {
    if (total == 0u) {
        if (start_out) *start_out = 0u;
        if (items_out) *items_out = 0u;
        if (has_prev_out) *has_prev_out = 0u;
        if (has_next_out) *has_next_out = 0u;
        return 2u; /* Row 0 = Back, Row 1 = Empty notice */
    }
    uint32_t max_page = (total - 1u) / C64_DEL_PAGE_SIZE;
    if (page > max_page) page = max_page;
    uint32_t start = page * C64_DEL_PAGE_SIZE;
    uint32_t rem = total - start;
    uint32_t items = (rem > C64_DEL_PAGE_SIZE) ? C64_DEL_PAGE_SIZE : rem;
    uint32_t has_prev = (page > 0u) ? 1u : 0u;
    uint32_t has_next = (start + items < total) ? 1u : 0u;
    if (start_out) *start_out = start;
    if (items_out) *items_out = items;
    if (has_prev_out) *has_prev_out = has_prev;
    if (has_next_out) *has_next_out = has_next;
    return 1u + items + has_prev + has_next;
}

static uint32_t view_row_count(uint32_t view, const ExtSnapshot *s) {
    if (s->safe_bypass && view == VIEW_ROOT) return 4u;
    switch (view) {
    case VIEW_ROOT:        return 10u;
    case VIEW_LIVE:        return 8u;
    case VIEW_LIVE_FORMAT: return 4u;
    case VIEW_FILMSIM:     return 13u;
    case VIEW_LUT:         return 8u;
    case VIEW_C64:         return 8u;
    case VIEW_C64_DEL:     return c64_del_layout(s->c64_used_slots, 0u, NULL, NULL, NULL, NULL);
    case VIEW_SQ:          return 7u;
    case VIEW_FACEPRIO:    return 10u;
    case VIEW_FACE_LIST: {
        uint32_t n = s->fp_person_count;
        if (n > Z8_ENROLL_MAX_UI_PERSONS) n = Z8_ENROLL_MAX_UI_PERSONS;
        return (n == 0u) ? 2u : (1u + n);
    }
    case VIEW_FACE_DETAIL: return 9u;
    case VIEW_PHOTO_SOURCE: return 3u;
    case VIEW_AF_OPT:      return sizeof(af_main_rows);
    case VIEW_AF_MORE:     return sizeof(af_more_rows);
    case VIEW_DIAG:        return 10u;
    default:               return 1u;
    }
}

#include "ext_help.h"

static const uint16_t *pick4(const ExtLabel4 *l, uint32_t lang) {
    if (lang == EXT_LANG_ZH_CN) return l->sc;
    if (lang == EXT_LANG_ZH_TW) return l->tc;
    if (lang == EXT_LANG_JA)    return l->ja;
    return l->en;
}

/* ============================================================================
 * 2. Public Text Resolution (called from live_ui_menu_text for 0x1F50..0x1F5F)
 * ============================================================================ */
#ifndef V71R7_HOST_TEST
static const ExtLabel4 *current_help(void);
#endif
int v71nf_ext_menu_lookup_text(int32_t language, uint32_t text_id,
                               const uint16_t **text_out, uint32_t *bytes_out) {
    if (!text_out || !bytes_out) return 0;
    const ExtLabel4 *lbl = NULL;
    if (text_id == EXT_TITLE_TEXT_ID) lbl = &k_title;
#ifndef V71R7_HOST_TEST
    else if (text_id == EXT_ROW_HELP_ID) lbl = current_help();
#endif
    else if (text_id == EXT_HELP_TEXT_ID) lbl = &k_help;
    else if (text_id >= FACE_NOTICE_TEXT && text_id <= FACE_NOTICE_TEXT + 1u)
        lbl = &notice_text[text_id - FACE_NOTICE_TEXT];
    else if (text_id >= 0x1f54u && text_id <= 0x1f5au) {
        static const uint8_t extra[] = {H_normal, H_slow, H_fast, H_back, H_lut_off, H_prev, H_next};
        uint32_t id = extra[text_id - 0x1f54u];
#ifndef V71R7_HOST_TEST
        if (text_id <= 0x1f55u && !z8_sq_is_enabled())
            id = text_id == 0x1f54u ? H_speed : H_back;
#endif
        lbl = &help_labels[id];
    } else if (text_id >= EXT_EMPTY_TEXT_ID && text_id <= EXT_LAST_TEXT_ID) lbl = &k_empty;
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
    uint32_t face_sel_slot;
    uint32_t face_del_armed;
    uint32_t face_video_warn;
    uint32_t row_count;
    uint32_t last_hash;
    ExtTextLease saved_text[EXT_CHILD_ROWS + 1u];
    uint8_t  saved_fonts[2][16];
    uint8_t  saved_disabled[EXT_CHILD_ROWS];
    uint8_t  saved_gray[EXT_CHILD_ROWS];
    uint32_t resume_source;
    FxNativePage notice;
    ExtMenuDescriptor desc;
    uint32_t layout[6][17];
    ExtMenuRow button;
    ExtMenuEventEntry handlers[16];
    const ExtMenuEventEntry *events;
    uint32_t help_safe, help_empty;
    uint32_t help_pending, help_saved_view, help_saved_row;
    uint32_t c64_del_page;
    uint32_t c64_del_armed_idx; /* 0 = none, else (slot_idx + 1) */
    uint32_t c64_del_count;
    ExtC64SlotSummary c64_del_items[110];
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

/* C3.11 group 2 has no free static page after LUT, Extensions and S&Q.
 * Only this private ID needs heap backing. Keep the stock 16-bit lookup
 * and group bounds for every other page (0x403db694..0x403db6c4). */
void *ext_menu_page_lookup(uint32_t group, uint32_t id) {
    id &= 0xffffu;
    if (group == 2u && id == FACE_NOTICE_PAGE) {
        ExtUiCtx *u = ui_ctx_get(0);
        return u && u->notice.identity ? &u->notice : NULL;
    }
    if (group > 6u) return NULL;
    const volatile uintptr_t *tables = (const volatile uintptr_t *)UINT64_C(0xa032b50c8);
    return (void *)(tables[group] + id * sizeof(FxNativePage));
}

static int notice_dismiss(void *arg) {
    ExtMenuAction *a = arg;
    ExtUiCtx *u = ui_ctx_get(0);
    if (a && u && a->page == (uint8_t *)&u->notice) {
        u->resume_source = 1u;
        a->target = EXT_CHILD_PAGE;
    }
    return 0;
}

static void show_photo_notice(ExtUiCtx *u, ExtMenuAction *a) {
    /* Stock page 0x2ea supplies Nikon Z8's genuine native multi-line alert dialog:
     * dark translucent panel (0x1e), border (0x20), centered (!) icon (0x21),
     * single multi-line text area (0x1f — zero stray box), native [OK] footer pill
     * (0x23, text 0xa99), and hidden dummy row (0x43d6c398, no yellow list bar). */
    static const ExtMenuCallback callbacks[5] = {
        NULL, NULL, (ExtMenuCallback)(uintptr_t)UINT64_C(0x403b2210), NULL, NULL
    };
    memcpy(u->layout, (const void *)UINT64_C(0x43d6c200), 5u * sizeof(u->layout[0]));
    memset(u->layout[5], 0, sizeof(u->layout[5]));
    u->layout[3][0] = FACE_NOTICE_TEXT;
    memcpy(&u->button, (const void *)UINT64_C(0x43d6c398), sizeof(u->button));
    memcpy(u->handlers, v71nf_ext_child_event_table, sizeof(u->handlers));
    for (unsigned i = 0; i < 16u; ++i) {
        ExtMenuEventEntry *e = &u->handlers[i];
        if (e->callback == ext_menu_activate || e->callback == ext_menu_back_action)
            e->callback = notice_dismiss;
        else if (e->event == 0x2b0u) {
            e->event = 0x3bbu;
            e->callback = NULL;
            e->guard = 0u;
            e->target = 0x68cu;
        }
    }
    u->events = u->handlers;
    u->desc = (ExtMenuDescriptor){ .flags = 0x80000118u, .layout = u->layout,
        .rows = &u->button, .events = &u->events, .count = 1u };
    u->notice = (FxNativePage){ .identity = (FACE_NOTICE_PAGE << 16) | 2u,
        .previous = (uintptr_t)u->page, .callbacks = (uintptr_t)callbacks,
        .descriptor = (uintptr_t)&u->desc };
    u->face_video_warn = 0u;
    u->resume_source = 0u;
    a->target = FACE_NOTICE_PAGE;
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

/* The stock help overlay resolves the selected row on demand. No synthetic
 * button events, second navigation stack or writes to the selected option. */
__attribute__((section(".menu_render"), noinline))
static const ExtLabel4 *current_help(void) {
    ExtUiCtx *u = ui_ctx_get(0);
    if (!u) return &k_help;
    if (u->active && same_ext_page(u->page)) {
        uint32_t row = abs_row(u->page);
        if (row >= u->row_count) return &k_help;
        return help_for_row(u->view, row, u->help_safe, u->help_empty);
    }
    if (u->help_pending) {
        return help_for_row(u->help_saved_view, u->help_saved_row, u->help_safe, u->help_empty);
    }
    return &k_help;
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
    void *gray = (void *)(uintptr_t)(UINT64_C(0xa032acac8) + EXT_ROW_BASE_ITEM - 0x2921u);
    if (save) memcpy(u->saved_gray, gray, EXT_CHILD_ROWS);
    else memcpy(gray, u->saved_gray, EXT_CHILD_ROWS);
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
void ext_menu_cancel_bounce(void *page) {
    if (page) ROM_BOUNCE_CANCEL(page, 0u);
}

int ext_menu_touch_busy(void) {
    /* True while Nikon's native list touch drag (0xA032B5020), flick inertia
     * (0xA032B507C), overscroll bounce (0xA032B5078), or ROM_REDRAW suppress
     * gates (0xA032BBDF0 / 0xA032BBDF4) are active. Defer timer redraws until
     * idle so we never mutate scroll/layout mid-swipe or lose a repaint. */
    return (*(const volatile uint32_t *)(uintptr_t)UINT64_C(0xa032b5020) != 0u) ||
           (*(const volatile uint8_t  *)(uintptr_t)UINT64_C(0xa032b507c) != 0u) ||
           (*(const volatile uint32_t *)(uintptr_t)UINT64_C(0xa032b5078) != 0u) ||
           (*(const volatile uint8_t  *)(uintptr_t)UINT64_C(0xa032bbdf0) != 0u) ||
           (*(const volatile uint8_t  *)(uintptr_t)UINT64_C(0xa032bbdf4) != 0u);
}

void ext_menu_relayout_end_bar(void *page) {
    if (!page) return;
    /* Stock 0x403AED8C hides 0x4BA3 (vis=0, dirty=0) on non-scrollable views and
     * only repositions it (without restoring vis/attr) when scrolling returns.
     * Restore baseline state first so scrollable views match stock page open and
     * non-scrollable views are cleanly hidden by ROM_END_BAR_LAYOUT. */
    void *bar = ROM_FIND_WIDGET(END_BAR_ITEM, (uint8_t *)page + 0x18u);
    if (bar) {
        ROM_WIDGET_ATTR(bar, 0x1000u, 0xfau);
        ROM_DYNAMIC(bar, 1u);
        ROM_DIRTY(bar, 1u);
    }
    ROM_END_BAR_LAYOUT(page);
}

static void apply_layout(ExtUiCtx *u, uint8_t *page, uint32_t count, int restore_root) {
    ext_menu_cancel_bounce(page);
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
    uint32_t rc = ROM_ROW_COUNT(page);
    /* Stock ROM_LIST_LAYOUT (0x403ae8b0) adds a 1-row top indent when row_count <= 2,
     * while ROM_VIEW_LAYOUT clips the viewport to row_count rows (hiding row 1).
     * Clamp page+0x30 >= 3 across ROM_LIST_LAYOUT so 1-2 row views start flush at top. */
    st_u16(page + 0x30u, (uint16_t)(rc <= 2u ? 3u : rc));
    st_u16(page + 0x32u, restore_root ? u->root_row : 0u);
    st_u16(page + 0x58u, restore_root ? u->root_scroll : 0u);
    ROM_LIST_LAYOUT(page);
    st_u16(page + 0x30u, (uint16_t)rc);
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
    ext_menu_relayout_end_bar(page);
}

static Z8_DIAG_SEC_IO Z8_DIAG_NOINLINE void format_diag_view_row(
    const ExtUiCtx *u, const ExtSnapshot *s, uint32_t row, uint32_t lang, WBuf *b) {
    if (row == 0u) {
        wb_cat_w(b, pick4(&k_back_up, lang));
    } else if (row == 1u) {
        wb_kv_a(b, &k_dg_fw, "04.71.d4 AI+S&Q EL1", lang);
    } else if (row == 2u) {
        const volatile Z8DiagAnchor *anc = z8_diag_anchor();
        uint32_t oom = (anc && __atomic_load_n(&anc->magic, __ATOMIC_ACQUIRE) == Z8_DIAG_ANCHOR_MAGIC &&
                        anc->heap_alloc_failed) ? 1u : 0u;
        if (oom) wb_kv_a(b, &k_dg_rec, "OOM", lang);
        else     wb_kv_lbl(b, &k_dg_rec, z8_diag_is_enabled() ? &k_on : &k_off, lang);
    } else if (row == 3u) {
        const volatile Z8DiagAnchor *anc = z8_diag_anchor();
        uint32_t poom = (anc && __atomic_load_n(&anc->magic, __ATOMIC_ACQUIRE) == Z8_DIAG_ANCHOR_MAGIC &&
                         anc->photo_heap_oom) ? 1u : 0u;
        if (poom) wb_kv_a(b, &k_dg_photo, "OOM", lang);
        else      wb_kv_lbl(b, &k_dg_photo, z8_diag_photo_replay_enabled() ? &k_on : &k_off, lang);
    } else if (row == 4u) {
        char sc[64];
        if (z8_diag_format_shortcode(sc, sizeof(sc), z8_diag_now_us()) > 0) {
            wb_kv_a(b, &k_dg_last, sc, lang);
        } else {
            wb_kv_a(b, &k_dg_last, "NONE", lang);
        }
    } else if (row == 5u) {
        const volatile Z8DiagAnchor *anc = z8_diag_anchor();
        uint32_t st = (anc && __atomic_load_n(&anc->magic, __ATOMIC_ACQUIRE) == Z8_DIAG_ANCHOR_MAGIC)
                    ? __atomic_load_n(&anc->save_status, __ATOMIC_ACQUIRE) : Z8_DIAG_SAVE_NONE;
        if (st == Z8_DIAG_SAVE_PENDING)     wb_kv_a(b, &k_dg_exp, "WAIT", lang);
        else if (st == Z8_DIAG_SAVE_SAVED)  wb_kv_a(b, &k_dg_exp, "SAVED", lang);
        else if (st == Z8_DIAG_SAVE_IO_ERR) wb_kv_a(b, &k_dg_exp, "IO_ERR", lang);
        else                                wb_kv_lbl(b, &k_dg_exp, &k_diag_run, lang);
    } else if (row == 6u) {
        wb_cat_w(b, pick4(&k_dg_saves, lang));
        wb_cat_a(b, ": OK "); wb_cat_u32(b, s->cfg_saves_ok);
        wb_cat_a(b, " ERR "); wb_cat_u32(b, s->cfg_saves_err);
    } else if (row == 7u) {
        wb_cat_a(b, "LP:"); wb_cat_u32(b, s->live_tx);
        wb_cat_a(b, " FS:"); wb_cat_u32(b, s->fs_status.photo_applied);
        wb_cat_a(b, " XM6:"); wb_cat_u32(b, s->fs_status.xm6_still_ok);
    } else if (row == 8u) {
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
        } else if (row == 6u) {
            const ExtLabel4 *ml = (s->fp_mode == Z8_FP_MODE_REID)      ? &k_fp_m_reid :
                                  (s->fp_mode == Z8_FP_MODE_LEFTMOST)  ? &k_fp_m_left :
                                  (s->fp_mode == Z8_FP_MODE_RIGHTMOST) ? &k_fp_m_right : &k_off;
            wb_kv_lbl(b, &k_r_face, ml, lang);
            if (s->fp_person_count > 0u) {
                wb_cat_a(b, " (");
                wb_cat_u32(b, s->fp_person_count);
                wb_cat_a(b, ")");
            }
        } else if (row == 7u) {
            wb_kv_lbl(b, &k_r_afopt, s->af_master_on ?
                      &k_af_strategy[s->af_b1_feat_mask >> Z8_AF_STRATEGY_SHIFT] : &k_off, lang);
        } else if (row == 8u) wb_cat_w(b, pick4(&k_r_diag, lang));
        else wb_cat_w(b, pick4(&k_back, lang));
        break;

    case VIEW_LIVE:
        if (row == 0u) wb_cat_w(b, pick4(&k_back_up, lang));
        else if (row == 1u) wb_kv_lbl(b, &k_lp_sw, s->live_req ? &k_on : &k_off, lang);
        else if (row == 2u) {
            wb_cat_w(b, pick4(&k_lp_fmt, lang));
            wb_cat_a(b, ": ");
            if (s->live_format == EXT_LP_FMT_DUAL) wb_cat_w(b, pick4(&k_lp_fmt_dual, lang));
            else wb_cat_a(b, (s->live_format == EXT_LP_FMT_ANDROID) ? "Android Motion Photo" : "Apple Live Photo");
        } else if (row == 3u) wb_kv_lbl(b, &k_lp_mute, s->live_mute ? &k_on : &k_off, lang);
        else if (row == 4u) {
            wb_cat_w(b, pick4(&k_lp_key, lang));
            wb_cat_a(b, ": ");
            if (s->live_pb_key == 9u) wb_cat_a(b, "REC");
            else wb_cat_w(b, pick4(&k_off, lang));
        } else if (row == 5u) {
            wb_kv_lbl(b, &k_lp_store, (s->live_storage == 2u) ? &k_lp_st_leg : &k_lp_st_100, lang);
        } else if (row == 6u) wb_cat_w(b, pick4(&k_lp_log, lang));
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

    case VIEW_LIVE_FORMAT:
        if (row == 0u) wb_cat_w(b, pick4(&k_back_up, lang));
        else {
            uint32_t idx = row - 1u;
            wb_cat_a(b, (idx == s->live_format) ? "* " : "  ");
            if (idx == EXT_LP_FMT_DUAL) wb_cat_w(b, pick4(&k_lp_fmt_dual, lang));
            else wb_cat_a(b, (idx == EXT_LP_FMT_ANDROID) ? "Android Motion Photo" : "Apple Live Photo");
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
        else if (row == 8u) {
            const ExtLabel4 *rm = (s->fs_cfg.raw_apply == Z8_RAW_APPLY_HDF_ONLY)  ? &k_raw_hdf :
                                  (s->fs_cfg.raw_apply == Z8_RAW_APPLY_HDF_GRAIN) ? &k_raw_all : &k_off;
            wb_kv_lbl(b, &k_fs_raw, rm, lang);
        } else if (row == 9u) wb_kv_lbl(b, &k_fs_live, s->fs_cfg.live_link ? &k_on : &k_off, lang);
        else if (row == 10u) wb_kv_lbl(b, &k_fs_wysi, s->fs_cfg.wysiwyg_preview ? &k_on : &k_off, lang);
        else if (row == 11u) wb_kv_lbl(b, &k_fs_xm6, s->fs_cfg.xm6_mode ? &k_arm_only : &k_auto, lang);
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
            wb_kv_lbl(b, &k_c64_hide20, s->c64_hide_c20 ? &k_on : &k_off, lang);
        } else if (row == 3u) {
            wb_cat_w(b, pick4(&k_c64_del, lang));
            wb_cat_a(b, " ("); wb_cat_u32(b, s->c64_used_slots); wb_cat_a(b, ") >");
        } else if (row == 4u) {
            wb_cat_w(b, pick4(&k_c64_drv, lang));
            wb_cat_a(b, ": ");
            if (s->pref_drive == SC_DRIVE_A) wb_cat_a(b, "CFx (A)");
            else if (s->pref_drive == SC_DRIVE_B) wb_cat_a(b, "SD (B)");
            else wb_cat_w(b, pick4(&k_auto, lang));
        } else if (row == 5u) wb_cat_w(b, pick4(&k_c64_sync, lang));
        else if (row == 6u) {
            wb_cat_w(b, pick4(&k_c64_info, lang));
            wb_cat_a(b, ": "); wb_cat_u32(b, s->c64_used_slots);
            wb_cat_a(b, "  Gen "); wb_cat_u32(b, s->c64_head_gen);
            wb_cat_a(b, "  Save "); wb_cat_u32(b, s->c64_commits);
        } else {
            wb_kv_a(b, &k_c64_card, s->active_drive == 2u ? "B: (SD)" : "A: (CFx)", lang);
        }
        break;

    case VIEW_C64_DEL: {
        if (row == 0u) {
            wb_cat_w(b, pick4(&k_back_up, lang));
            break;
        }
        uint32_t start = 0u, items = 0u, has_prev = 0u, has_next = 0u;
        (void)c64_del_layout(u->c64_del_count, u->c64_del_page, &start, &items, &has_prev, &has_next);
        if (u->c64_del_count == 0u) {
            wb_cat_w(b, pick4(&k_c64_del_emp, lang));
            break;
        }
        if (row >= 1u && row <= items) {
            const ExtC64SlotSummary *it = &u->c64_del_items[start + (row - 1u)];
            if (u->c64_del_armed_idx == (uint32_t)it->idx + 1u) {
                wb_cat_w(b, pick4(&k_c64_del_cfm, lang));
                wb_cat_a(b, " ");
                wb_cat_a(b, it->bank ? "V" : "P");
                wb_cat_a(b, " C-"); wb_cat_u32(b, it->slot_num);
            } else {
                wb_cat_a(b, it->bank ? "[V] " : "[P] ");
                wb_cat_a(b, "C-"); wb_cat_u32(b, it->slot_num);
                if (it->name[0]) {
                    wb_cat_a(b, "  ");
                    wb_cat_a(b, it->name);
                }
            }
        } else if (has_prev && row == 1u + items) {
            wb_cat_w(b, pick4(&k_c64_prev, lang));
        } else if (has_next) {
            wb_cat_w(b, pick4(&k_c64_next, lang));
        }
        break;
    }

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

    case VIEW_FACEPRIO:
        if (row == 0u) wb_cat_w(b, pick4(&k_back_up, lang));
        else if (row == 1u) {
            const ExtLabel4 *ml = (s->fp_mode == Z8_FP_MODE_REID)      ? &k_fp_m_reid :
                                  (s->fp_mode == Z8_FP_MODE_LEFTMOST)  ? &k_fp_m_left :
                                  (s->fp_mode == Z8_FP_MODE_RIGHTMOST) ? &k_fp_m_right : &k_off;
            wb_kv_lbl(b, &k_fp_mode, ml, lang);
        } else if (row == 2u) {
            int idle = (s->fp_enroll_state == Z8_ENROLL_IDLE);
            wb_cat_w(b, pick4(idle ? &k_fp_enroll : &k_fp_cancel, lang));
            if (idle) wb_cat_a(b, " >");
        } else if (row == 3u) {
            wb_cat_w(b, pick4(&k_fp_list, lang));
            wb_cat_a(b, ": ");
            wb_cat_u32(b, s->fp_person_count);
            wb_cat_a(b, "/8 >");
        } else if (row == 4u) {
            wb_kv_lbl(b, &k_fp_bluebox, s->fp_blue_box_on ? &k_on : &k_off, lang);
        } else if (row == 5u) {
            const ExtLabel4 *sl = (s->fp_sensitivity == Z8_FP_SENS_LOOSE)  ? &k_fp_s_loose :
                                  (s->fp_sensitivity == Z8_FP_SENS_STRICT) ? &k_fp_s_strict : &k_fp_s_std;
            wb_kv_lbl(b, &k_fp_sens, sl, lang);
        } else if (row == 6u) {
            wb_kv_lbl(b, &k_fp_mvip, (s->fp_multi_vip_policy == Z8_FP_VIP_POLICY_BEST) ? &k_fp_mv_best : &k_fp_mv_ord, lang);
        } else if (row == 7u) {
            wb_kv_lbl(b, &k_fp_learn, s->fp_auto_learn_on ? &k_on : &k_off, lang);
        } else if (row == 8u) {
            wb_cat_w(b, pick4(&k_fp_reload, lang));
        } else {
            wb_cat_w(b, pick4(&k_fp_status, lang));
            wb_cat_a(b, ": ");
            if (s->fp_models_mask & Z8_AI_MDL_FACENP_V2) wb_cat_a(b, "FN ");
            if (s->fp_models_mask & Z8_AI_MDL_A1A)       wb_cat_a(b, "A1 ");
            if (s->fp_models_mask & Z8_AI_MDL_LAND5)     wb_cat_a(b, "L5 ");
            if (s->fp_models_mask == 0u)                 wb_cat_a(b, "IDLE ");
            wb_cat_a(b, "P:"); wb_cat_u32(b, s->fp_promotions);
            wb_cat_a(b, " B:"); wb_cat_u32(b, s->fp_blue_recolors);
            if (s->fp_auto_learn_updates > 0u) {
                wb_cat_a(b, " L:"); wb_cat_u32(b, s->fp_auto_learn_updates);
            }
            if (s->fp_active_vip_blue && s->fp_active_vip_person >= 0) {
                wb_cat_a(b, " #");
                wb_cat_u32(b, (uint32_t)(s->fp_active_vip_person + 1));
            }
        }
        break;

    case VIEW_PHOTO_SOURCE: {
        const ExtLabel4 *label = (row == 0u) ? &k_back_up :
            (row == 1u) ? &shot_label : &album_label;
        if (u->face_sel_slot < 8u && row == 1u) label = &shot_add;
        if (u->face_sel_slot < 8u && row == 2u) label = &album_add;
        if (row && u->face_video_warn == 1u && (row == 2u || u->face_sel_slot < 8u))
            label = &k_fp_enr_vid;
        if (row && u->face_video_warn == 4u + row) label = &k_fp_busy;
        wb_cat_w(b, pick4(label, lang));
        if (row && u->face_sel_slot < 8u) { wb_cat_a(b, "  VIP "); wb_cat_u32(b, u->face_sel_slot + 1u); }
        break;
    }
    case VIEW_FACE_LIST:
        if (row == 0u) {
            wb_cat_w(b, pick4(&k_back_up, lang));
        } else if (s->fp_person_count == 0u) {
            wb_cat_w(b, pick4(&k_fp_empty, lang));
            wb_cat_a(b, " >");
        } else {
            uint32_t slot = row - 1u;
            if (slot < Z8_ENROLL_MAX_UI_PERSONS && s->fp_persons[slot].valid) {
                const Z8AiPersonSummary *ps = &s->fp_persons[slot];
                uint32_t lcnt = ps->flags & 0xFFu;
                wb_cat_a(b, "#"); wb_cat_u32(b, slot + 1u);
                wb_cat_a(b, "  ");
                wb_cat_w(b, pick4(ps->enabled ? &k_on : &k_off, lang));
                wb_cat_a(b, "  ");
                if (ps->label[0]) wb_cat_a(b, ps->label);
                else { wb_cat_a(b, "VIP "); wb_cat_u32(b, slot + 1u); }
                wb_cat_a(b, " ("); wb_cat_u32(b, ps->angle_count); wb_cat_a(b, "/4");
                if (lcnt > 0u) { wb_cat_a(b, "+"); wb_cat_u32(b, lcnt); }
                wb_cat_a(b, ")");
                if (s->fp_active_vip_blue && s->fp_active_vip_person == (int32_t)slot) {
                    wb_cat_a(b, " *");
                }
                wb_cat_a(b, " >");
            } else {
                wb_cat_a(b, "VIP "); wb_cat_u32(b, slot + 1u); wb_cat_a(b, " ...");
            }
        }
        break;

    case VIEW_FACE_DETAIL: {
        uint32_t slot = u->face_sel_slot;
        if (slot >= Z8_ENROLL_MAX_UI_PERSONS) slot = 0u;
        const Z8AiPersonSummary *ps = &s->fp_persons[slot];
        uint32_t lcnt = ps->flags & 0xFFu;
        if (row == 0u) wb_cat_w(b, pick4(&k_back_up, lang));
        else if (row == 1u) {
            wb_cat_a(b, "#"); wb_cat_u32(b, slot + 1u); wb_cat_a(b, " ");
            if (ps->valid && ps->label[0]) wb_cat_a(b, ps->label);
            else { wb_cat_a(b, "VIP "); wb_cat_u32(b, slot + 1u); }
            wb_cat_a(b, ": ");
            wb_cat_w(b, pick4(ps->enabled ? &k_on : &k_off, lang));
        } else if (row == 2u) wb_cat_w(b, pick4(&k_fpd_up, lang));
        else if (row == 3u) wb_cat_w(b, pick4(&k_fpd_down, lang));
        else if (row == 4u) wb_cat_w(b, pick4(&k_fpd_pin, lang));
        else if (row == 5u) {
            wb_cat_w(b, pick4(&k_fpd_inspect, lang));
            wb_cat_a(b, " ("); wb_cat_u32(b, ps->angle_count); wb_cat_a(b, "/4");
            if (lcnt > 0u) { wb_cat_a(b, "+"); wb_cat_u32(b, lcnt); }
            wb_cat_a(b, ") >");
        } else if (row == 6u) {
            wb_cat_w(b, pick4(&k_fpd_angle, lang));
            wb_cat_a(b, " ("); wb_cat_u32(b, ps->angle_count); wb_cat_a(b, "/4");
            if (lcnt > 0u) { wb_cat_a(b, "+"); wb_cat_u32(b, lcnt); }
            wb_cat_a(b, ") >");
        } else if (row == 7u) {
            wb_cat_w(b, pick4(&k_fpd_rstlrn, lang));
            wb_cat_a(b, " ("); wb_cat_u32(b, lcnt); wb_cat_a(b, "/4)");
        } else {
            wb_cat_w(b, pick4(u->face_del_armed ? &k_fpd_delcfm : &k_fpd_del, lang));
        }
        break;
    }

    case VIEW_AF_OPT:
    case VIEW_AF_MORE:
        row = af_row(u->view, row);
        if (row == 10u) wb_cat_w(b, pick4(&k_af_more, lang));
        else if (row == 0u) wb_cat_w(b, pick4(&k_back_up, lang));
        else if (row == 11u) wb_kv_lbl(b, &k_af_follow, s->af_follow_subject ? &k_on : &k_off, lang);
        else if (row == 1u) wb_kv_lbl(b, &k_af_master, s->af_master_on ? &k_on : &k_off, lang);
        else if (row == 2u) {
            const ExtLabel4 *pl = (s->af_preset == Z8_AF_PRESET_PORTRAIT) ? &k_af_p_port :
                                  (s->af_preset == Z8_AF_PRESET_SPORTS)   ? &k_af_p_sport :
                                  (s->af_preset == Z8_AF_PRESET_VEHICLE)  ? &k_af_p_veh :
                                  (s->af_preset == Z8_AF_PRESET_CUSTOM)   ? &k_af_p_cust : &k_af_p_bird;
            wb_kv_lbl(b, &k_af_preset, pl, lang);
            if (s->af_follow_subject) wb_cat_a(b, " A");
        } else if (row == 3u) {
            wb_kv_lbl(b, &k_af_sticky, (s->af_pol_feat_mask & Z8_POL_FEAT_STICKY) ? &k_on : &k_off, lang);
        } else if (row == 4u) {
            wb_kv_lbl(b, &k_af_coast, (s->af_pol_feat_mask & Z8_POL_FEAT_COAST_REACQ) ? &k_on : &k_off, lang);
        } else if (row == 5u) {
            wb_kv_lbl(b, &k_af_part, (s->af_pol_feat_mask & Z8_POL_FEAT_PART_STAB) ? &k_on : &k_off, lang);
        } else if (row == 6u) {
            wb_kv_lbl(b, &k_af_depth, (Z8_AF_EFFECTIVE_B1(s->af_preset, s->af_b1_feat_mask) & Z8_B1_FEAT_DEPTH_SHRINK) ? &k_on : &k_off, lang);
        } else if (row == 7u) {
            wb_kv_lbl(b, &k_af_wave2, s->af_wave2_on ? &k_on : &k_off, lang);
        } else if (row == 8u) {
            wb_kv_lbl(b, &k_af_style, &k_af_strategy[s->af_b1_feat_mask >> Z8_AF_STRATEGY_SHIFT], lang);
        } else if (row == 12u) {
            uint32_t cm = (s->af_c2_hd_mode < Z8_AF_C2_COUNT) ? s->af_c2_hd_mode : Z8_AF_C2_OFF;
            wb_kv_lbl(b, &k_af_c2hd, &k_af_c2_modes[cm], lang);
        } else if (row == 13u) {
            uint32_t bm = (s->af_bird_model_mode < Z8_AF_BIRD_MDL_COUNT) ? s->af_bird_model_mode : Z8_AF_BIRD_MDL_BALANCED;
            wb_kv_lbl(b, &k_af_birdmdl, &k_af_bird_modes[bm], lang);
            if (s->af_bird_radar_fallback) wb_cat_a(b, " (FB)");
            else if (bm == Z8_AF_BIRD_MDL_RADAR && s->af_bird_radar_loaded) wb_cat_a(b, " (RD)");
        } else {
            wb_cat_w(b, pick4(&k_fp_status, lang));
            wb_cat_a(b, ": P "); wb_cat_u32(b, s->af_pol_hits);
            wb_cat_a(b, " B1 "); wb_cat_u32(b, s->af_b1_hits);
            wb_cat_a(b, " W2 "); wb_cat_u32(b, s->af_w2_hits);
            if (s->af_c2_submits) { wb_cat_a(b, " C2 "); wb_cat_u32(b, s->af_c2_submits); }
            if (s->af_cfg_override) wb_cat_a(b, " CFG");
        }
        break;

    case VIEW_DIAG:
        format_diag_view_row(u, s, row, lang, b);
        break;
    }
}

static void release_ui(ExtUiCtx *u) {
    if (!u || !u->page) return;
    uint8_t *page = u->page;
    if (ROM_CURRENT_PAGE() == page && same_ext_page(page)) ext_menu_cancel_bounce(page);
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

__attribute__((section(".menu_render")))
static void render_view(ExtUiCtx *u, uint8_t *page, int relayout, int restore_root) {
    ExtSnapshot snap;
    ext_cfg_snapshot(&snap);
    uint32_t lang = ROM_LANGUAGE();
    u->help_safe = !snap.safe_bypass ? 0u : (snap.bypass_reason == Z8_NF_BYPASS_SAFE_FLAG ? 2u : 1u);
    u->help_empty = !snap.fp_person_count;
    uint32_t cnt = view_row_count(u->view, &snap);
    if (u->view == VIEW_C64_DEL) {
        u->c64_del_count = ext_cfg_list_c64_slots(u->c64_del_items, 110u);
        if (u->c64_del_count > 110u) u->c64_del_count = 110u;
        uint32_t max_p = (u->c64_del_count > 0u) ? ((u->c64_del_count - 1u) / C64_DEL_PAGE_SIZE) : 0u;
        if (u->c64_del_page > max_p) u->c64_del_page = max_p;
        cnt = c64_del_layout(u->c64_del_count, u->c64_del_page, NULL, NULL, NULL, NULL);
    }

    /* Do not dirty the native touch-scroll backing surface on unrelated AF counters.
     * Hash the actual localized rows and header, never struct padding. */
    uint32_t h = snap.safe_bypass ^ (snap.bypass_reason << 4) ^ (snap.active_drive << 12);
    for (uint32_t i=0; i<cnt; ++i) {
        WBuf row;
        format_row(u,&snap,i,lang,&row);
        h = (h * 16777619u) ^ ext_crc32_ieee((const uint8_t *)row.buf, (row.len+1u)*2u);
    }
    h ^= (u->view << 24u) ^ (lang << 16u) ^ (u->reset_armed << 8u) ^
         (u->face_sel_slot << 4u) ^ (u->face_video_warn << 3u) ^ (u->face_del_armed << 2u) ^ u->reset_done ^
         (u->c64_del_page << 12u) ^ (u->c64_del_armed_idx << 5u);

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
            ROM_ITEM_GRAY(page, EXT_ROW_BASE_ITEM + i,
                          u->view == VIEW_AF_OPT && af_row(u->view, i) == 2u && snap.af_follow_subject);
        }
        /* Focus after binding the actual text, including the native row cursor. */
        if ((u->view == VIEW_FACE_LIST || u->view == VIEW_PHOTO_SOURCE) && relayout && cnt > 1u) {
            ROM_ROW_FOCUS(page, 0u, 0u);
            st_u16(page + 0x32u, 1u);
            ROM_ROW_FOCUS(page, 1u, 1u);
            ROM_SCROLLBAR(page);
        }
        void *st = ROM_FIND_WIDGET(TITLE_STATUS, page + 0x18u);
        if (st) {
            const ExtLabel4 *sl = snap.safe_bypass
                ? ((snap.bypass_reason == Z8_NF_BYPASS_SAFE_FLAG) ? &k_st_bp_flag : &k_st_bp_card)
                : ((snap.active_drive == 2u) ? &k_st_pure_b : &k_st_pure_a);
            ROM_DYNAMIC(st, 1u);
            bind_wide_slot(st, EXT_STATUS_SLT, lang, pick4(sl, lang));
        }
        ROM_HELP_LAYOUT(page);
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
    uint32_t restore_help = 0u, saved_row = 0u;
    if (!u->active || u->page != page) {
        uint32_t hp = u->help_pending, hv = u->help_saved_view, hr = u->help_saved_row;
        release_ui(u);
        u->page = (uint8_t *)page;
        u->active = 1u;
        ++u->epoch;
        u->view = hp ? hv : VIEW_ROOT;
        u->help_pending = 0u;
        restore_help = hp;
        saved_row = hr;
        u->bound = 0u;
        u->root_focus = 0u;
        u->reset_armed = 0u;
        u->reset_done = 0u;
        u->language = UINT32_MAX;
        widgets_lease(u, 1);
    } else {
        u->help_pending = 0u;
    }
    if (u->resume_source) {
        u->resume_source = 0u;
        u->view = VIEW_PHOTO_SOURCE;
    }
    render_view(u, (uint8_t *)page, 1, 0);
    if (restore_help && saved_row < u->row_count && abs_row(u->page) != saved_row) {
        ROM_ROW_FOCUS(u->page, abs_row(u->page), 0u);
        st_u16(u->page + 0x58u, 0u);
        st_u16(u->page + 0x32u, (uint16_t)saved_row);
        ROM_ROW_FOCUS(u->page, saved_row, 1u);
        ROM_SCROLLBAR(u->page);
        ROM_MARK(u->page + 0x18u, UINT64_C(0x403efe48));
        ROM_REDRAW(UINT64_C(0x403efe74), 3u, 7u);
    }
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
    u->resume_source = 0u; /* Parent stayed on the navigation stack. */
    u->help_pending = 0u;
    /* Do NOT consume u->bound==1 here: Nikon may still run ROM_LIST_LAYOUT right after
     * refresh during page open. Re-apply layout now AND let the first 200ms timer confirm it. */
    render_view(u, (uint8_t *)page, (u->bound == 1u) ? 1 : 0, 0);
    return 0;
}

void ext_menu_timer(void) {
    ExtUiCtx *u = ui_ctx_get(0);
    if (!u || !u->active || !u->timer_epoch || u->timer_epoch != u->epoch) return;
    void *cur = ROM_CURRENT_PAGE();
    if (!cur || !same_ext_page(u->page)) {
        release_ui(u);
        return;
    }
    if (cur != u->page) {
        if (ld_ptr((const uint8_t *)cur + 8u) == (uintptr_t)u->page || u->help_pending) return;
        release_ui(u);
        return;
    }
    if (ext_menu_touch_busy()) {
        maybe_timer(u);
        return;
    }
    int first_post_entry = (u->bound == 1u);
    if (first_post_entry) {
        u->bound = 2u;
        int16_t cur_rect[4] = { 0, 0, 0, 0 };
        ROM_VIEW_RECT(ROM_VIEW_ID(2u), cur_rect);
        if (cur_rect[1] != 0 || abs_row(u->page) != 0u) first_post_entry = 0;
    }
    render_view(u, u->page, first_post_entry, 0);
}

static void leave_subview(ExtUiCtx *u) {
    if (u->bound == 1u) u->bound = 2u;
    u->reset_armed = 0u;
    u->reset_done = 0u;
    u->face_del_armed = 0u;
    u->face_video_warn = 0u;
    u->c64_del_armed_idx = 0u;
    if (u->view == VIEW_LIVE_FORMAT) {
        u->view = VIEW_LIVE;
        render_view(u, u->page, 1, 0);
        return;
    }
    if (u->view == VIEW_C64_DEL) {
        u->c64_del_page = 0u;
        u->view = VIEW_C64;
        render_view(u, u->page, 1, 0);
        return;
    }
    if (u->view == VIEW_AF_MORE) {
        u->view = VIEW_AF_OPT;
        render_view(u, u->page, 1, 0);
        return;
    }
    if (u->view == VIEW_PHOTO_SOURCE) {
        uint32_t origin = (u->face_sel_slot < 8u) ? 6u : (u->face_sel_slot == 9u) ? 1u : 2u;
        u->view = (u->face_sel_slot < 8u) ? VIEW_FACE_DETAIL :
            (u->face_sel_slot == 9u) ? VIEW_FACE_LIST : VIEW_FACEPRIO;
        if (u->face_sel_slot >= 8u) u->face_sel_slot = 0u;
        render_view(u, u->page, 1, 0);
        if (origin < u->row_count && abs_row(u->page) != origin) {
            ROM_ROW_FOCUS(u->page, abs_row(u->page), 0u);
            st_u16(u->page + 0x32u, (uint16_t)origin);
            ROM_ROW_FOCUS(u->page, origin, 1u);
            ROM_SCROLLBAR(u->page);
            ROM_MARK(u->page + 0x18u, UINT64_C(0x403efe48));
            ROM_REDRAW(UINT64_C(0x403efe74), 3u, 7u);
        }
        return;
    }
    if (u->view == VIEW_FACE_DETAIL) {
        u->view = VIEW_FACE_LIST;
        render_view(u, u->page, 1, 0);
        return;
    }
    if (u->view == VIEW_FACE_LIST) {
        u->view = VIEW_FACEPRIO;
        render_view(u, u->page, 1, 0);
        return;
    }
    u->view = VIEW_ROOT;
    render_view(u, u->page, 1, 1);
}

int ext_menu_help_action(void *action_arg) {
    ExtMenuAction *a = (ExtMenuAction *)action_arg;
    ExtUiCtx *u = ui_ctx_get(0);
    if (a && u && u->active && u->page == a->page && same_ext_page(a->page)) {
        u->help_saved_view = u->view;
        u->help_saved_row = abs_row(u->page);
        u->help_pending = 1u;
    }
    return 0;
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

ENROLL_WIRE_SECTION __attribute__((unused)) static int ext_try_start_face_enroll(ExtUiCtx *u, int32_t slot) {
    if (ext_is_video_mode()) {
        u->face_video_warn = 1u;
        return 0; /* Video mode: remain in menu displaying "Switch to Photo Mode" */
    }
    u->face_video_warn = 0u;
    z8_face_enroll_start(slot);
    release_ui(u);
    ROM_EXIT_MENU_TO_LV();
    return 1;
}

int ext_menu_activate(void *action_arg) {
    ExtMenuAction *a = (ExtMenuAction *)action_arg;
    ExtUiCtx *u = ui_ctx_get(0);
    if (!a || !u || !u->active || u->page != a->page || !same_ext_page(a->page)) return 0;
    uint32_t ev = a->event;
    if (ev != 0x286u && ev != 0x28bu && ev != 0x29fu && ev != 0x2aeu) return 0;
    uint32_t row = abs_row(u->page);
    if (row >= u->row_count) return 0;

    int first_post_entry = (u->bound == 1u);
    if (first_post_entry) u->bound = 2u;

    ExtSnapshot s;
    ext_cfg_snapshot(&s);

    if (s.safe_bypass && u->view == VIEW_ROOT) {
        if (row == 1u && s.bypass_reason != Z8_NF_BYPASS_SAFE_FLAG) {
            ext_cfg_request_action(Z8_NF_ACT_INIT_DIR);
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
        if (row <= 3u || row == 5u || row == 6u || row == 7u || row == 8u) {
            u->root_row = (uint16_t)ld_u16(u->page + 0x32u);
            u->root_scroll = (uint16_t)ld_u16(u->page + 0x58u);
            u->root_focus = row;
            ROM_VIEW_RECT(ROM_VIEW_ID(2u), u->root_view);
            u->view = (row == 0u) ? VIEW_LIVE :
                      (row == 1u) ? VIEW_FILMSIM :
                      (row == 2u) ? VIEW_LUT :
                      (row == 3u) ? VIEW_C64 :
                      (row == 5u) ? VIEW_SQ :
                      (row == 6u) ? VIEW_FACEPRIO :
                      (row == 7u) ? VIEW_AF_OPT : VIEW_DIAG;
            u->reset_armed = 0u;
            u->reset_done = 0u;
            u->face_del_armed = 0u;
            u->face_video_warn = 0u;
            render_view(u, u->page, 1, 0);
        } else if (row == 4u) {
            ext_cfg_apply_portrait(s.portrait_on ? 0u : 1u);
            render_view(u, u->page, first_post_entry, 0);
        } else if (row == 9u) {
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
        else if (row == 2u) {
            u->view = VIEW_LIVE_FORMAT;
            render_view(u, u->page, 1, 0);
            return 0;
        }
        else if (row == 3u) ext_cfg_apply_live(s.live_req, s.live_mute ? 0u : 1u, s.live_pb_key);
        else if (row == 4u) ext_cfg_apply_live(s.live_req, s.live_mute, s.live_pb_key ? 0u : 9u);
        else if (row == 5u) ext_cfg_apply_live_storage((s.live_storage == 2u) ? 0u : 2u);
        else if (row == 6u) ext_cfg_request_action(Z8_NF_ACT_FLUSH_LP_LOG);
        break;

    case VIEW_LIVE_FORMAT:
        ext_cfg_apply_live_format((uint8_t)(row - 1u));
        leave_subview(u);
        return 0;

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
            c.raw_apply = (uint8_t)((c.raw_apply + 1u) % Z8_RAW_APPLY_COUNT);
            ext_cfg_apply_filmsim(&c);
        } else if (row == 9u) {
            c.live_link = c.live_link ? 0u : 1u;
            ext_cfg_apply_filmsim(&c);
        } else if (row == 10u) {
            c.wysiwyg_preview = c.wysiwyg_preview ? 0u : 1u;
            ext_cfg_apply_filmsim(&c);
        } else if (row == 11u) {
            c.xm6_mode = c.xm6_mode ? 0u : 1u;
            ext_cfg_apply_filmsim(&c);
        } else if (row == 12u) {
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
            ext_cfg_apply_c64_hide_c20(s.c64_hide_c20 ? 0u : 1u);
        } else if (row == 3u) {
            u->c64_del_page = 0u;
            u->c64_del_armed_idx = 0u;
            u->view = VIEW_C64_DEL;
            render_view(u, u->page, 1, 0);
            return 0;
        } else if (row == 4u) {
            uint32_t next = (s.pref_drive + 1u) % 3u;
            ext_cfg_apply_pref_drive(next);
        } else if (row == 5u) {
            ext_cfg_request_action(Z8_NF_ACT_C64_SYNC);
        }
        break;

    case VIEW_C64_DEL: {
        uint32_t start = 0u, items = 0u, has_prev = 0u, has_next = 0u;
        (void)c64_del_layout(u->c64_del_count, u->c64_del_page, &start, &items, &has_prev, &has_next);
        if (u->c64_del_count == 0u) break;
        if (row >= 1u && row <= items) {
            uint32_t idx = u->c64_del_items[start + (row - 1u)].idx;
            if (u->c64_del_armed_idx == idx + 1u) {
                u->c64_del_armed_idx = 0u;
                (void)ext_cfg_delete_c64_slot(idx);
                render_view(u, u->page, 1, 0);
                return 0;
            }
            u->c64_del_armed_idx = idx + 1u;
        } else if (has_prev && row == 1u + items) {
            u->c64_del_armed_idx = 0u;
            if (u->c64_del_page > 0u) --u->c64_del_page;
            render_view(u, u->page, 1, 0);
            return 0;
        } else if (has_next) {
            u->c64_del_armed_idx = 0u;
            ++u->c64_del_page;
            render_view(u, u->page, 1, 0);
            return 0;
        }
        break;
    }

    case VIEW_SQ:
        if (row == 1u) {
            ext_cfg_apply_sq_master(s.sq_master_on ? 0u : 1u);
        } else if (row == 3u) {
            ext_cfg_apply_sq_reset_mode();
        }
        break;

    case VIEW_FACEPRIO:
        if (row == 1u) {
            /* Cycle: Off -> Registered VIP -> Leftmost -> Rightmost -> Off */
            uint32_t nxt = (s.fp_mode == Z8_FP_MODE_OFF)      ? Z8_FP_MODE_REID :
                           (s.fp_mode == Z8_FP_MODE_REID)     ? Z8_FP_MODE_LEFTMOST :
                           (s.fp_mode == Z8_FP_MODE_LEFTMOST) ? Z8_FP_MODE_RIGHTMOST : Z8_FP_MODE_OFF;
            ext_cfg_apply_faceprio(nxt, s.fp_blue_box_on, s.fp_sensitivity,
                                   s.fp_multi_vip_policy, s.fp_hotkey_btn);
        } else if (row == 2u) {
            if (s.fp_enroll_state != Z8_ENROLL_IDLE) {
                z8_face_enroll_cancel();
            } else if (!s.safe_bypass) {
                u->face_sel_slot = 8u;
                u->view = VIEW_PHOTO_SOURCE;
                u->face_video_warn = 0u;
                render_view(u, u->page, 1, 0);
                return 0;
            }
        } else if (row == 3u) {
            if (!s.safe_bypass && s.fp_enroll_state == Z8_ENROLL_IDLE) {
                /* P0: Launch Nikon-aesthetic 2x4 Avatar Grid (reuses 912 KB inspector canvas!) */
                z8_p0_grid_open(0u);
                release_ui(u);
                ROM_EXIT_MENU_TO_LV();
                return 0;
            }
            u->face_del_armed = 0u;
            u->view = VIEW_FACE_LIST;
            render_view(u, u->page, 1, 0);
            return 0;
        } else if (row == 4u) {
            ext_cfg_apply_faceprio(s.fp_mode, s.fp_blue_box_on ? 0u : 1u, s.fp_sensitivity,
                                   s.fp_multi_vip_policy, s.fp_hotkey_btn);
        } else if (row == 5u) {
            uint32_t ns = (s.fp_sensitivity + 1u) % Z8_FP_SENS_COUNT;
            ext_cfg_apply_faceprio(s.fp_mode, s.fp_blue_box_on, ns,
                                   s.fp_multi_vip_policy, s.fp_hotkey_btn);
        } else if (row == 6u) {
            uint32_t np = (s.fp_multi_vip_policy + 1u) % Z8_FP_VIP_POLICY_COUNT;
            ext_cfg_apply_faceprio(s.fp_mode, s.fp_blue_box_on, s.fp_sensitivity,
                                   np, s.fp_hotkey_btn);
        } else if (row == 7u) {
            ext_cfg_apply_face_auto_learn(s.fp_auto_learn_on ? 0u : 1u);
        } else if (row == 8u) {
            ext_cfg_request_action(Z8_NF_ACT_RELOAD_FACE);
        }
        break;

    case VIEW_PHOTO_SOURCE: {
        uint32_t target = (u->face_sel_slot < 8u) ? (u->face_sel_slot + 1u) : 0u;
        if (s.safe_bypass || s.fp_enroll_state != Z8_ENROLL_IDLE ||
            (target && (target > s.fp_person_count || !s.fp_persons[target - 1u].valid))) return 0;
        if (row != 1u && row != 2u) return 0;
        if (ext_is_video_mode()) {
            if (row == 1u) {
                show_photo_notice(u, a);
                return 0;
            }
            u->face_video_warn = 1u;
            break;
        }
        /* r4: Shoot-Photo (row==1) works independently of Picture Review (0x02000408) via P0DC DCF
         * write-complete observer; Album (row==2) requires playback allowed. */
        if (row == 2u && !ROM_PLAY_ALLOWED()) { u->face_video_warn = 4u + row; break; }
        if (!z8_fp_photo_session(target, row == 1u ? 1u : 0u)) { u->face_video_warn = 4u + row; break; }
        release_ui(u);
        if (row == 1u) ROM_EXIT_MENU_TO_LV(); else ROM_EXIT_MENU_TO_PLAYBACK();
        return 0;
    }
    case VIEW_FACE_LIST:
        if (s.fp_person_count == 0u) {
            if (s.safe_bypass || s.fp_enroll_state != Z8_ENROLL_IDLE) return 0;
            u->face_sel_slot = 9u; /* return to empty list */
            u->face_video_warn = 0u;
            u->view = VIEW_PHOTO_SOURCE;
            render_view(u, u->page, 1, 0);
            return 0;
        }
        if (row >= 1u && (row - 1u) < s.fp_person_count && (row - 1u) < Z8_ENROLL_MAX_UI_PERSONS &&
            s.fp_persons[row - 1u].valid) {
            u->face_sel_slot  = row - 1u;
            u->face_del_armed = 0u;
            u->view = VIEW_FACE_DETAIL;
            render_view(u, u->page, 1, 0);
            return 0;
        }
        break;

    case VIEW_FACE_DETAIL: {
        uint32_t slot = u->face_sel_slot;
        if (slot >= Z8_ENROLL_MAX_UI_PERSONS) slot = 0u;
        if (row != 8u) u->face_del_armed = 0u;
        if (row == 1u) {
            ext_cfg_apply_face_gal_op(Z8_GAL_OP_TOGGLE_ENABLE, slot);
        } else if (row == 2u) {
            if (slot > 0u) {
                ext_cfg_apply_face_gal_op(Z8_GAL_OP_MOVE_UP, slot);
                u->face_sel_slot = slot - 1u;
            }
        } else if (row == 3u) {
            if (slot + 1u < s.fp_person_count && slot + 1u < Z8_ENROLL_MAX_UI_PERSONS) {
                ext_cfg_apply_face_gal_op(Z8_GAL_OP_MOVE_DOWN, slot);
                u->face_sel_slot = slot + 1u;
            }
        } else if (row == 4u) {
            if (slot > 0u) {
                ext_cfg_apply_face_gal_op(Z8_GAL_OP_PIN_TOP, slot);
                u->face_sel_slot = 0u;
            }
        } else if (row == 5u) {
            z8_face_insp_open(slot);
            release_ui(u);
            ROM_EXIT_MENU_TO_LV();
            return 0;
        } else if (row == 6u) {
            u->view = VIEW_PHOTO_SOURCE;
            u->face_video_warn = 0u;
            render_view(u, u->page, 1, 0);
            return 0;
        } else if (row == 7u) {
            ext_cfg_apply_face_gal_op(Z8_GAL_OP_RESET_ADAPTIVE, slot);
        } else if (row == 8u) {
            if (!u->face_del_armed) {
                u->face_del_armed = 1u;
            } else {
                u->face_del_armed = 0u;
                ext_cfg_apply_face_gal_op(Z8_GAL_OP_DELETE, slot);
                u->view = VIEW_FACE_LIST;
                render_view(u, u->page, 1, 0);
                return 0;
            }
        }
        break;
    }

    case VIEW_AF_OPT:
    case VIEW_AF_MORE:
        row = af_row(u->view, row);
        if (row == 10u) {
            u->view = VIEW_AF_MORE;
            render_view(u, u->page, 1, 0);
            return 0;
        }
        if (row == 11u) {
            ext_cfg_follow_subject(!s.af_follow_subject);
        } else if (row == 1u) {
            ext_cfg_apply_af_opt(s.af_master_on ? 0u : 1u, s.af_preset,
                                 s.af_pol_feat_mask, s.af_b1_feat_mask, s.af_wave2_on);
        } else if (row == 2u) {
            if (s.af_follow_subject) return 0;
            uint32_t np = (s.af_preset + 1u) % Z8_AF_PRESET_COUNT;
            uint32_t pfm = s.af_pol_feat_mask, bfm = s.af_b1_feat_mask;
            uint8_t  w2  = (uint8_t)s.af_wave2_on;
            if (np < Z8_AF_PRESET_CUSTOM) {
                z8_af_preset_params(np, NULL, &pfm, &bfm, &w2);
                bfm |= s.af_b1_feat_mask & Z8_AF_STRATEGY_MASK;
            }
            ext_cfg_apply_af_opt(s.af_master_on, np, pfm, bfm, w2);
        } else if (row == 3u) {
            uint32_t pfm = s.af_pol_feat_mask ^ Z8_POL_FEAT_STICKY;
            ext_cfg_apply_af_opt(s.af_master_on, s.af_preset, pfm, s.af_b1_feat_mask, s.af_wave2_on);
        } else if (row == 4u) {
            uint32_t on = (s.af_pol_feat_mask & Z8_POL_FEAT_COAST_REACQ) ? 0u : 1u;
            uint32_t pfm = on ? (s.af_pol_feat_mask | Z8_POL_FEAT_COAST_REACQ)
                              : (s.af_pol_feat_mask & ~Z8_POL_FEAT_COAST_REACQ);
            uint32_t bfm = on ? (s.af_b1_feat_mask | Z8_B1_FEAT_COAST_REFRESH)
                              : (s.af_b1_feat_mask & ~Z8_B1_FEAT_COAST_REFRESH);
            ext_cfg_apply_af_opt(s.af_master_on, s.af_preset, pfm, bfm, s.af_wave2_on);
        } else if (row == 5u) {
            uint32_t on = (s.af_pol_feat_mask & Z8_POL_FEAT_PART_STAB) ? 0u : 1u;
            uint32_t pfm = on ? (s.af_pol_feat_mask | Z8_POL_FEAT_PART_STAB)
                              : (s.af_pol_feat_mask & ~Z8_POL_FEAT_PART_STAB);
            uint32_t bfm = on ? (s.af_b1_feat_mask | Z8_B1_FEAT_BIAS_CANCEL)
                              : (s.af_b1_feat_mask & ~Z8_B1_FEAT_BIAS_CANCEL);
            ext_cfg_apply_af_opt(s.af_master_on, s.af_preset, pfm, bfm, s.af_wave2_on);
        } else if (row == 6u) {
            uint32_t on = (Z8_AF_EFFECTIVE_B1(s.af_preset, s.af_b1_feat_mask) & Z8_B1_FEAT_DEPTH_SHRINK) ? 0u : 1u;
            uint32_t mask = Z8_B1_FEAT_PART_TIGHTEN | Z8_B1_FEAT_DEPTH_SHRINK;
            uint32_t bfm = on ? ((s.af_b1_feat_mask | mask) & ~Z8_AF_DEPTH_VETO)
                              : ((s.af_b1_feat_mask & ~mask) | Z8_AF_DEPTH_VETO);
            ext_cfg_apply_af_opt(s.af_master_on, s.af_preset, s.af_pol_feat_mask, bfm, s.af_wave2_on);
        } else if (row == 7u) {
            uint32_t nw2 = s.af_wave2_on ? 0u : 1u;
            uint32_t bfm = nw2 ? (s.af_b1_feat_mask | Z8_B1_FEAT_WAVE2_MBOX)
                               : (s.af_b1_feat_mask & ~Z8_B1_FEAT_WAVE2_MBOX);
            ext_cfg_apply_af_opt(s.af_master_on, s.af_preset, s.af_pol_feat_mask, bfm, nw2);
        } else if (row == 8u) {
            uint32_t next = ((s.af_b1_feat_mask >> Z8_AF_STRATEGY_SHIFT) + 1u) & 3u;
            uint32_t bfm = (s.af_b1_feat_mask & (Z8_B1_FEAT_ALL | Z8_AF_DEPTH_VETO)) | (next << Z8_AF_STRATEGY_SHIFT);
            ext_cfg_apply_af_opt(s.af_master_on, s.af_preset, s.af_pol_feat_mask, bfm, s.af_wave2_on);
        } else if (row == 12u) {
            uint32_t next_c2 = (s.af_c2_hd_mode + 1u) % Z8_AF_C2_COUNT;
            uint32_t next_bm = s.af_bird_model_mode;
            if (next_c2 == Z8_AF_C2_OFF && next_bm == Z8_AF_BIRD_MDL_RADAR) {
                next_bm = Z8_AF_BIRD_MDL_BALANCED;
            }
            ext_cfg_apply_af_c2(next_c2, next_bm);
        } else if (row == 13u) {
            uint32_t next_bm = (s.af_bird_model_mode + 1u) % Z8_AF_BIRD_MDL_COUNT;
            uint32_t next_c2 = s.af_c2_hd_mode;
            if (next_bm == Z8_AF_BIRD_MDL_RADAR && next_c2 == Z8_AF_C2_OFF) {
                next_c2 = Z8_AF_C2_AUTO;
            }
            ext_cfg_apply_af_c2(next_c2, next_bm);
        }
        break;

    case VIEW_DIAG:
        if (row == 2u && !s.safe_bypass) {
            z8_diag_set_enabled(!z8_diag_is_enabled());
        } else if (row == 3u && !s.safe_bypass) {
            z8_diag_set_photo_replay(!z8_diag_photo_replay_enabled());
        } else if (row == 5u && !s.safe_bypass) {
            z8_diag_request_manual_export();
        } else if (row == 9u && !s.safe_bypass) {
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

    render_view(u, u->page, first_post_entry, 0);
    return 0;
}

#endif /* !V71R7_HOST_TEST */
