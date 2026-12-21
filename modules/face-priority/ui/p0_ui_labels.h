/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 C 4.71r2 — Track C P0 Face Registration & Management UX Prototype
 *
 * Dual-tier UI String Definitions:
 *   1. Native Nikon Menu 4-Language UTF-16LE Table (en, zh_cn, zh_tw, ja),
 *      audited for 0 missing glyphs against Z8 Stage 3 HIF fonts
 *      (Font[0]/Font[2]/Font[13] + Font[18] + cjk_ext_1.hif + cjk_ext_2.hif).
 *   2. 600x380 RGBA8 Canvas UTF-8 Labels, audited for 0 missing glyphs against
 *      Z8's existing 20x20 bitmap font (z8_enroll_font20.h, 0 extra font ROM B!).
 *
 * Bare-metal EL1 invariants: pure C11, 0 FP, 0 SIMD, 0 writable .data/.bss.
 */
#ifndef P0_UI_LABELS_H
#define P0_UI_LABELS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Native Nikon Setup Menu 4-Language HIF Table (en, zh_cn, zh_tw, ja)
 * ============================================================================ */

typedef struct p0_label4 {
    const uint16_t *en;
    const uint16_t *sc;
    const uint16_t *tc;
    const uint16_t *ja;
} P0Label4;

#define P0_W(s) ((const uint16_t *)u##s)
#define P0_LABEL4(en_s, sc_s, tc_s, ja_s) { P0_W(en_s), P0_W(sc_s), P0_W(tc_s), P0_W(ja_s) }

/* 2x4 Avatar Grid & Priority Management */
static const P0Label4 k_p0_grid_title      = P0_LABEL4("Registered People", "已注册人脸", "已註冊人臉", "登録済み人物");
static const P0Label4 k_p0_grid_pin_top    = P0_LABEL4("Pin as #1 Priority", "移至首位", "設為第一優先", "最優先 (#1) に固定");
static const P0Label4 k_p0_grid_pinned     = P0_LABEL4("Pinned to #1", "已移至首位", "已移至首位", "#1 に固定しました");
static const P0Label4 k_p0_grid_already1   = P0_LABEL4("Already #1 Priority", "已在首位", "已在首位", "既に #1 です");
static const P0Label4 k_p0_grid_empty_slot = P0_LABEL4("Empty Slot", "空槽", "空槽", "空き枠");
static const P0Label4 k_p0_grid_reg_new    = P0_LABEL4("Register Person", "人像注册", "人像註冊", "人物登録");
static const P0Label4 k_p0_grid_add_sample = P0_LABEL4("Add Sample", "补充样本", "補充樣本", "サンプル追加");
static const P0Label4 k_p0_grid_view_samp  = P0_LABEL4("View Samples", "查看样本", "檢視樣本", "サンプル確認");
static const P0Label4 k_p0_grid_toggle     = P0_LABEL4("Enable / Disable", "启用 / 停用", "啟用 / 停用", "有効 / 無効");
static const P0Label4 k_p0_grid_delete     = P0_LABEL4("Delete Person", "删除此人", "刪除此人物", "削除");
static const P0Label4 k_p0_grid_del_cfm    = P0_LABEL4("Tap OK again to Delete!", "再按 OK 确认删除", "再次按 OK 確認刪除!", "もう一度 OK で削除!");

/* Unified 3-Source Registration & Supplement Picker */
static const P0Label4 k_p0_src_title_new   = P0_LABEL4("Registration Source", "选择注册方式", "選擇註冊方式", "登録方法を選択");
static const P0Label4 k_p0_src_title_add   = P0_LABEL4("Add Sample Source", "选择补充方式", "選擇補充方式", "追加方法を選択");
static const P0Label4 k_p0_src_shot_new    = P0_LABEL4("Take a Photo", "实拍注册", "實拍註冊", "撮影して登録");
static const P0Label4 k_p0_src_album_new   = P0_LABEL4("Choose from Photos", "从相册选择", "從相簿選擇", "画像から選択");
static const P0Label4 k_p0_src_live_new    = P0_LABEL4("Direct Live View", "实时取景注册", "實時取景註冊", "ライブビュー登録");
static const P0Label4 k_p0_src_shot_add    = P0_LABEL4("Take Sample Photo", "实拍补充", "實拍補充", "撮影して追加");
static const P0Label4 k_p0_src_live_add    = P0_LABEL4("Live View Sample", "实时取景补充", "實時取景補充", "ライブビュー追加");

/* Avatar Confirm & Auto-Detect Existing Person -> Auto-Supplement */
static const P0Label4 k_p0_cfm_new_title   = P0_LABEL4("Confirm Registration", "确认注册人脸", "確認註冊人臉", "顔登録の確認");
static const P0Label4 k_p0_cfm_auto_title  = P0_LABEL4("Existing Person Detected", "已注册此人 · 补充样本", "已有同人 · 補充樣本", "登録済み人物を検出");
static const P0Label4 k_p0_cfm_exp_title   = P0_LABEL4("Confirm Added Sample", "确认补充样本", "確認補充樣本", "サンプル追加の確認");
static const P0Label4 k_p0_cfm_ok_reg      = P0_LABEL4("OK Register", "OK 注册", "OK 註冊", "OK 登録");
static const P0Label4 k_p0_cfm_ok_add      = P0_LABEL4("OK Add Sample", "OK 补充样本", "OK 補充樣本", "OK サンプル追加");
static const P0Label4 k_p0_cfm_menu_cancel = P0_LABEL4("MENU Cancel", "MENU 取消", "MENU 取消", "MENU キャンセル");
static const P0Label4 k_p0_cfm_ok_close    = P0_LABEL4("OK Close", "OK 关闭", "OK 關閉", "OK 閉じる");
static const P0Label4 k_p0_cfm_keep_front  = P0_LABEL4("Keeps Frontal Anchor", "保持正面基准", "保留正面基準", "正面基準を保持");
static const P0Label4 k_p0_cfm_saved       = P0_LABEL4("Saved", "已保存", "已儲存", "保存しました");

/* Strict Single-Face Center Guide & Post-Capture HD Gate Errors */
static const P0Label4 k_p0_err_noface      = P0_LABEL4("No Face Detected", "未检测到人脸", "未檢測到人臉", "顔を検出できません");
static const P0Label4 k_p0_err_multiface   = P0_LABEL4("Multiple Faces Detected", "检测到多人", "檢測到多人", "複数の顔を検出");
static const P0Label4 k_p0_err_small       = P0_LABEL4("Face Too Small", "人脸偏小", "人臉偏小", "顔が小さすぎます");
static const P0Label4 k_p0_err_crop        = P0_LABEL4("Face Off-Center", "选框偏离人脸", "選框偏離人臉", "顔が枠から外れています");
static const P0Label4 k_p0_err_blur        = P0_LABEL4("Image Too Blurry", "画面偏模糊", "畫面偏模糊", "ピントが合いません");
static const P0Label4 k_p0_err_pose        = P0_LABEL4("Pose Angle Too Large", "角度偏大", "角度偏大", "顔の角度が大きいです");
static const P0Label4 k_p0_err_eye         = P0_LABEL4("Eyes Not Clear", "未看清眼睛", "未看清眼睛", "目を検出できません");
static const P0Label4 k_p0_err_lm          = P0_LABEL4("Landmark Mismatch", "人脸特征定位失败", "人臉五點定位失敗", "顔位置の検出に失敗");
static const P0Label4 k_p0_err_verify      = P0_LABEL4("Face Verification Failed", "未确认有效人脸", "未確認有效人臉", "有効な顔を確認不可");
static const P0Label4 k_p0_err_no_slot     = P0_LABEL4("Samples Full (4/4)", "样本已满 (4/4)", "樣本已滿 (4/4)", "サンプル上限 (4/4)");
static const P0Label4 k_p0_err_full        = P0_LABEL4("VIP List Full (8/8)", "人物已满 (8/8)", "人物已滿 (8/8)", "登録上限 (8/8)");
static const P0Label4 k_p0_err_conflict    = P0_LABEL4("Dual-Model Disagreement", "双模型不匹配", "雙模型不匹配", "モデル判定が不一致");
static const P0Label4 k_p0_err_wrong_vip   = P0_LABEL4("Not Same Person", "无法确认同一人", "無法確認同一人", "同一人物と確認不可");
static const P0Label4 k_p0_err_untrusted   = P0_LABEL4("Re-Register Face", "请重新注册人脸", "請重新註冊人臉", "再登録してください");
static const P0Label4 k_p0_err_save        = P0_LABEL4("Save Failed", "保存失败", "儲存失敗", "保存に失敗しました");

/* ============================================================================
 * 2. 600x380 Canvas UTF-8 Strings (100% covered by existing z8_enroll_font20.h)
 * ============================================================================ */

#define P0_F20_GRID_TITLE          "已注册人脸"
#define P0_F20_TOP_BADGE           "首位"
#define P0_F20_EMPTY_SLOT          "空槽"
#define P0_F20_REG_FACE            "注册人脸"
#define P0_F20_NO_PHOTO            "无图"
#define P0_F20_PINNED_OK           "✓ 已移至首位"
#define P0_F20_ALREADY_TOP         "已在首位"
#define P0_F20_DELETED_OK          "✓ 已删除"
#define P0_F20_TOGGLED_OK          "✓ 已切换"

/* Quick Action Bar */
#define P0_F20_ACT_ADD_SAMPLE      "补充样本"
#define P0_F20_ACT_REPLACE_SAMPLE  "重拍样本"
#define P0_F20_ACT_VIEW_SAMPLES    "查看样本"
#define P0_F20_ACT_PIN_TOP         "移至首位"
#define P0_F20_ACT_TOGGLE          "开关此人"
#define P0_F20_ACT_TOGGLE_OFF      "关闭此人"
#define P0_F20_ACT_TOGGLE_ON       "开关此人 (已关)"
#define P0_F20_ACT_DELETE          "删除此人"
#define P0_F20_ACT_DELETE_CFM      "再按 OK 确认删除"

/* Unified 2-Source Registration & Supplement Picker (r4: LiveView direct removed) */
#define P0_F20_PICK_TITLE_NEW      "选择注册方式"
#define P0_F20_PICK_TITLE_ADD      "选择补充方式"
#define P0_F20_SRC_PHOTO_NEW       "拍摄照片注册"
#define P0_F20_SRC_ALBUM           "相册注册"
#define P0_F20_SRC_ALBUM_ADD       "相册补充"
#define P0_F20_SRC_LIVE_NEW        "拍摄照片注册"
#define P0_F20_SRC_PHOTO_ADD       "拍摄照片补充"
#define P0_F20_SRC_LIVE_ADD        "拍摄照片补充"

/* Footer legends (canvas font20) */
#define P0_F20_FOOT_OCC_OTHER      "OK 菜单   DISP 样本   DEL 删除   MENU 关闭"
#define P0_F20_FOOT_OCC_TOP        "OK 菜单   DISP 样本   DEL 删除   MENU 关闭"
#define P0_F20_FOOT_EMPTY          "OK 注册人脸   MENU 关闭"
#define P0_F20_FOOT_MODAL          "OK 确认   MENU 取消"
#define P0_F20_DEL_CONFIRM_Q       "是否删除?"
#define P0_F20_DEL_CONFIRM_CANCEL  "取消"
#define P0_F20_DEL_CONFIRM_YES     "是"

/* Confirm & Auto-Supplement screens (canvas font20) */
#define P0_F20_CFM_NEW_TITLE       "人物注册"
#define P0_F20_CFM_AUTO_TITLE      "已注册此人 · 补充样本"
#define P0_F20_CFM_EXP_TITLE       "补充学习样本"
#define P0_F20_CFM_NEW_SUB         "确认保存此人脸"
#define P0_F20_CFM_AUTO_HINT       "保持基准 · 保存新样本"
#define P0_F20_CFM_BTN_CANCEL      "MENU  取消"
#define P0_F20_CFM_BTN_REG         "OK  注册"
#define P0_F20_CFM_BTN_ADD         "OK  补充样本"
#define P0_F20_CFM_BTN_CLOSE       "OK  关闭"
#define P0_F20_CFM_SAVED           "✓ 已保存"
#define P0_F20_POSE_FRONT          "正面"
#define P0_F20_POSE_LEFT           "左脸"
#define P0_F20_POSE_RIGHT          "右脸"
#define P0_F20_POSE_EXTRA          "补充"

/* Error messages (canvas font20) */
#define P0_F20_ERR_NOFACE          "未检测到人脸"
#define P0_F20_ERR_MULTI           "检测到多人 · 请单人重拍"
#define P0_F20_ERR_SMALL           "人脸偏小"
#define P0_F20_ERR_CROP            "选框偏离人脸"
#define P0_F20_ERR_BLUR            "画面偏模糊"
#define P0_F20_ERR_POSE            "角度偏大"
#define P0_F20_ERR_EYE             "未看清眼睛"
#define P0_F20_ERR_LM              "人脸特征定位失败"
#define P0_F20_ERR_VERIFY          "未确认有效人脸"
#define P0_F20_ERR_NO_SLOT         "样本已满 (4/4)"
#define P0_F20_ERR_FULL            "人物已满 (8/8)"
#define P0_F20_ERR_CONFLICT        "双模型不匹配 · 请重拍"
#define P0_F20_ERR_WRONG_VIP       "未确认同一人"
#define P0_F20_ERR_UNTRUSTED       "请重新注册人脸"
#define P0_F20_ERR_SAVE            "保存失败"
#define P0_F20_ERR_GENERIC         "提取失败"

/* r5 Canon-style Dimmed Guide & Direct Confirm Dialog labels (0 missing glyphs in z8_enroll_font20.h) */
#define P0_F20_GUIDE_HINT_AIM      "请对准方框"
#define P0_F20_GUIDE_HINT_READY    "✓ 请按快门拍照"
#define P0_F20_AIM_SMALL "人脸偏小 · 请靠近"
#define P0_F20_AIM_LARGE "人脸偏大 · 请后移"
#define P0_F20_AIM_MULTI "检测到多人 · 请单人拍摄"
#define P0_F20_AIM_HOLD "请保持稳定"
#define P0_F20_AIM_TITLE "注册人脸"
#define P0_F20_RETRY "请对准方框后重拍"
#define P0_F20_GUIDE_FOOTER        "MENU 取消"

#define P0_F20_DIR_EXTRACTING      "正在提取人脸"
#define P0_F20_DIR_DETECTING       "正在检测人脸"
#define P0_F20_DIR_TITLE_NEW       "注册"
#define P0_F20_DIR_CAP_BASE        "已有样本"
#define P0_F20_DIR_CAP_NEW         "新样本"
#define P0_F20_DIR_BTN_CANCEL      "取消"
#define P0_F20_DIR_BTN_CONFIRM     "确定"
#define P0_F20_DIR_BTN_CLOSE       "关闭"
#define P0_F20_DIR_BTN_RESHOOT     "重拍"
#define P0_F20_DIR_BTN_FINISH      "完成"
#define P0_F20_DIR_BTN_NEXT_SHOT   "再拍一张"
#define P0_F20_DIR_BTN_NEXT_ALBUM  "再选一张"
#define P0_F20_DIR_FOOTER_CFM      "◀▶ 选择   OK 确定   MENU 取消"
#define P0_F20_DIR_FOOTER_ALBUM    "OK 确定   MENU 取消"
#define P0_F20_DIR_FOOTER_BATCH    "◀▶ 选择   OK 确定   MENU 完成"
#define P0_F20_DIR_FOOTER_ALB_NEXT "OK 再选一张   MENU 完成"
#define P0_F20_DIR_SAVING          "正在保存"
#define P0_F20_DIR_SAVED_TO        "已保存至 P"
#define P0_F20_DIR_OK_CLOSE        "OK 关闭"
#define P0_F20_DIR_ERR_SMALL       "人脸偏小 · 请靠近"
#define P0_F20_DIR_ERR_BLUR        "画面偏模糊 · 请重拍"
#define P0_F20_DIR_ERR_POSE        "角度偏大 · 请正对镜头"
#define P0_F20_DIR_ERR_DUP         "此人已注册"
#define P0_F20_DIR_ERR_SAVE        "保存失败 · 请重试"
#define P0_F20_DIR_ERR_GENERIC     "提取失败 · 请重拍"

#ifdef __cplusplus
}
#endif

#endif /* P0_UI_LABELS_H */
