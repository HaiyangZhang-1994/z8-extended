# USB 调试、HIL 与黑匣子诊断指南（`feat/usb-debug-diag` / `04.71.e1`）

[English](usb-debug-and-diagnostics.md) | **简体中文** · [返回 README](../README.zh-CN.md)

本文档介绍独立公开分支 **`feat/usb-debug-diag`**（`04.71.e1`，`bcdDevice = 0x0471`）在 `z8-extended` 主线基础上集成的两套诊断与调试子系统：

1. **防拔电池故障黑匣子 + 照片联动对焦轨迹与配方回放（`core/diag/`）**：常驻、零隐私泄露的机内诊断记录器，将结构化 TLV 故障包与逐张照片对焦轨迹写入 `FWEXT\DIAG\`。
2. **洁净室纯 EL1 USB 调试与 HIL 引擎（`modules/usb-diag/`）**：在本分支默认启用，提供只读内存/寄存器诊断、免手按虚拟按键与快门自动化、高速 `0x95E4` USB 3.2 免拔卡写文件与升级固件、以及插 USB 时的回放/录影/升级菜单解锁；同时支持通过 `--disable usb-diag` 一键彻底剥离。

---

## 1. 一键构建命令

所有配置均可直接基于官方 Nikon Z8 `C 3.11`（`Z_8_0311.bin`）通过 `build.py`（或 `compat/nfp/packager.py`）开箱即用编译，无需任何外部私有脚本：

```bash
git clone -b feat/usb-debug-diag https://github.com/YCX81/z8-extended.git && cd z8-extended

# A. 默认全功能诊断 + USB 调试/HIL 构建（04.71.e1）
python3 -B build.py \
  --stock /path/to/Z_8_0311.bin \
  --output-dir out/diag-full

# B. 诊断 + USB 调试/HIL 组合外部原版 NikonFirmwarePatch v0.5.2（非 Fork）
git clone https://github.com/XinmiaoZhao/NikonFirmwarePatch.git /tmp/NikonFirmwarePatch
python3 -B build.py \
  --stock /path/to/Z_8_0311.bin \
  --with-nfp /tmp/NikonFirmwarePatch \
  --output-dir out/diag-plus-nfp

# C. 高帧率 60 fps 无 3D LUT 诊断 + USB 调试版
python3 -B build.py \
  --stock /path/to/Z_8_0311.bin \
  --profile core-no-lut \
  --output-dir out/diag-nolut

# D. 仅保留防拔电池黑匣子 + 照片对焦回放，彻底关闭 USB/HIL Hook（0 个 USB Hook）
python3 -B build.py \
  --stock /path/to/Z_8_0311.bin \
  --disable usb-diag \
  --output-dir out/diag-no-usb
```

> [!NOTE]
> 传入 `--disable usb-diag` 后，构建流程会链接 `modules/usb-diag/stub/usb_diag_stub.c`，使整个 `.hil_lab` Bank（`0x40ADD000..0x40AE6000`）保持 0 字节，并安装 **0** 个 USB PTP / 解锁 ROM Hook，同时完整保留 Phase 1 故障黑匣子与 Phase 2 照片对焦轨迹回放。

---

## 2. Phase 1：防拔电池故障 / 死机黑匣子（`FWEXT\DIAG\`）

测试者在实际拍摄中如遇卡顿、死机拔电池、人脸注册异常、模型加载失败或异常掉电，固件会自动将带 IEEE CRC32 校验的结构化遥测写入 `<存储卡>:\FWEXT\DIAG\`：

| 文件 | 作用 |
| :--- | :--- |
| `SESS_0.BIN`、`SESS_1.BIN` | 双槽轮替开机账本（`boot_seq`、`build_id`、当前活跃卡槽、正常关机标记）。若上次异常断电或拔电池，下次开机即自动生成 `TRIG_PREV_CRASH` 事故记录。 |
| `LAST_OP.BIN` | 高风险操作（模型加载、人脸注册启动、异步卡 I/O）前的轻量检查点，卡死时可精确定位停留在哪个步骤。 |
| `ERR_0.BIN` .. `ERR_7.BIN` | 8 槽循环 TLV 故障包（24 项标准白名单 TLV，`PREV_CRASH` 时含 `PCRS` 共 25 项：含 `CARD`、`ECFG`、`NBOD`、`BRDC`、`MFBX`、`PCRS`、`PHRP`、`PVTR`、`AFDM`、`AFST`、事件环与自愈计数），逐包 IEEE CRC32 校验。 |

### `04.71.e1` 常驻预览撕裂、双模型协同与对焦策略 TLV

在核心故障/死机黑匣子之外，`04.71.e1` 在 `ERR_0..7.BIN` 内新增 3 项常驻白名单遥测 TLV（标准共 24 项，`PREV_CRASH` 时含 `PCRS` 共 25 项；依然严格保证零 PII、零人脸特征向量、零人名）：

| TLV / 事件 | 大小 | 覆盖范围 |
| :--- | :---: | :--- |
| **`PVTR`** + `0x0220..0x0222` | `128 B` | 常驻预览撕裂与 DMA 追尾果冻遥测（`stock_scan_wrap`、VSYNC 半帧翻转、25/40 ms ISP 间隔、L0 拷贝/lag0 撕裂中止、LivePhoto 缓冲池/全分辨率撕裂丢帧），联动 `PV_SCAN_OVERLAP`（`0x0220`）、`PV_L0_TEAR_DROP`（`0x0221`）、`PV_LIVE_TORN`（`0x0222`）事件。 |
| **`AFDM`** + `0x0223` | `192 B` | Core 1 + Core 2 双模型协同漏斗遥测，覆盖 `M1 Auto-HD`、`BIRD_C2`、`FACE_C2`（三引擎人物）、`ANI_C2`（动物缩放/巡航）与 `Route-B`，在 Core 2 错误、模型包不匹配或回退计数变化时触发 `AF_DUAL_ERR`（`0x0223`）事件。 |
| **`AFST`** | `192 B` | 对焦策略引擎快照，覆盖 `SubjectPolicy v2`（`ZSP1` 粘性/诱饵拦截/滑行/解剖姿态锁计数）、`CVT1` 双阶段消费阈值（含鸟类 `AF-ON` 600/400 低阈值帧统计）、`B1L4` 窗口同步、`OSB1` DET-TRK 偏置追踪及 `PLN1` 飞机驾驶舱精修/保持。 |

### 测试者隐私保护承诺

`ERR_0..7.BIN`、`SESS_*.BIN` 与 `LAST_OP.BIN` 在设计上严格保障隐私，可直接打包附在 GitHub Issue 中反馈：

- **零人脸特征向量 / Embedding**：绝不导出任何 VIP 特征数据。
- **零注册人名 / 标签**：绝不导出任何自定义姓名或注释。
- **零照片与像素数据**：`ERR_0..7.BIN` 内绝不嵌入原图、缩略图或像素缓冲。
- `tools/z8_diag_decode.py` 会对每份事故文件执行隐私审计并在报告中明确标注检查结果。

### 导出与解码 `FWEXT\DIAG\`

1. 将当前活跃 CFexpress / SD 卡中的 `FWEXT\DIAG\` 目录复制到电脑。
2. 运行离线解码器生成排查报告：

```bash
# 终端输出中文可读报告与自动根因假设排序
python3 tools/z8_diag_decode.py /path/to/FWEXT/DIAG

# 导出结构化 JSON 供提交 Issue 使用
python3 tools/z8_diag_decode.py /path/to/FWEXT/DIAG --json > diag_report.json
```

提交问题单时，压缩上传 `FWEXT\DIAG\` 目录（无需上传 `DCIM/` 照片，除非仅在本地做照片对焦回放）并附上屏幕或 `z8_diag_decode.py` 输出的短码即可。

---

## 3. Phase 2：照片联动对焦轨迹、策略诊断与调色配方回放

正常静态照片拍摄期间，Phase 2 记录器会自动将每次快门触发与前后对焦帧环（`AFT1` / `L2T1` / `AFX_B1` / `AFX_L4` / `PDAF_DEPTH` 策略轨迹、主体框、30 档 PDAF 景深、含 `c2_kind = 4` `ANI_C2` 在内的 Core 2 副路 NPU 状态，以及当前胶片模拟/HDF/颗粒/LUT 配方）配对，以 4 × 1 MiB 有界循环文件落盘：

- `<存储卡>:\FWEXT\DIAG\SHOTS_00.BIN` .. `SHOTS_03.BIN`
- `<存储卡>:\FWEXT\DIAG\SHOT_IDX.CSV`

每条 96 字节 `Z8DiagTrkFrame` 在 `b1_ext_flags16[15:8]` 中完整携带 8 位增强 `Z8DiagAfxB1.b1_ext_flags` 标志：
- `bits [3:0]`：`VIP_LOCKED`、`L5_EYE`、`BIRD_ASYM`、`C2_ACTIVE`
- `bits [7:4]`：`C2_ZOOM`（Core 2 高清局部裁剪缩放 > 1.0×）、`RESCUE_OR_HOLD`（Core 2 IPU 掉帧救援或飞机 `PLN1` 驾驶舱刚性保持）、`POL_GUARD`（`ZSP1` 解剖姿态锁或双边 PDAF 深度尖峰保护）、`CVT_ACTIVE`（`CVT1` 阈值覆盖或鸟类 `AF-ON` 600/400 低阈值）

### 逐张对焦策略自动诊断与离线单文件 HTML 回放

运行 `tools/z8_photo_af_replay.py` 并可选传入 `DCIM/` 目录，即可将每条 `DSC_XXXX` 轨迹与对应 JPEG 或 `.NEF` 内嵌预览自动配对，并执行逐张与会话级对焦策略诊断（`af_diagnosis` 与 `af_strategy_summary`）：

- **快门前目标稳定性**：统计快门前 `[-1000 ms .. 0 ms]` 内 `final_gid` 跳变次数（`PRE_SHUTTER_GID_SWITCH`），并识别 `SubjectPolicy v2` / `VIP` 抵御原厂目标劫持的锁定保持（`POLICY_ANTI_HIJACK_HELD`）。
- **部位层级与 B1 精修**：检测快门前眼部/驾驶舱锁定在快门瞬间退化为头部/身体的情况（`EYE_DROP_AT_SHUTTER`），并统计 `b1_mutated_rate` 与 `l4_window_area_ratio`。
- **追踪来源与遮挡滑行**：分解快门前 `DET` / `TRK` / `PRED` / `COAST` / `MANUAL` 占比，标记滑行态释放快门（`SHUTTER_DURING_COAST`）或高检测器老化（`det_age >= 6`）。
- **双模型 Core 1 + Core 2 贡献**：汇总主导 `c2_kind`（`BIRD_C2`、`FACE_C2`、`M1_AUTO`、`ANI_C2`）、`DUAL_NPU_ZOOM_LOCK`、峰值 `c2_zoom_x`、平均/快门帧 `c2_conf` 及 `RESCUE_OR_HOLD` / `POL_GUARD` / `CVT_ACTIVE` 帧数。
- **37×25 PDAF 双峰景深冲突**：识别前景主体与背景诱饵分离（`bin_gap >= 3`）、Hook B1 裁剪背景渗入（`B1_DEPTH_DECOY_TRIMMED`），并在快门帧出现 `bin_gap >= 4` 且未触发 `DEPTH_SHRUNK` 时提示 `BIMODAL_BG_RISK`。

```bash
# 在终端查看拍摄轨迹摘要表（含会话级对焦策略结论与标签计数）
python3 tools/z8_photo_af_replay.py /path/to/FWEXT/DIAG

# 生成 100% 离线单文件 HTML 交互式回放页与 JSON 数据
python3 tools/z8_photo_af_replay.py \
  /path/to/FWEXT/DIAG \
  --photos-dir /path/to/DCIM \
  --html af_replay.html \
  --json af_replay.json
```

生成的 HTML5 回放器**零外部链接**，预览图以 Data URL 本地内嵌，并在右侧检查面板直接展示双模型徽章（`ANI_C2`/`BIRD_C2`/`FACE_C2`/`M1_AUTO`、缩放倍率与 `b1_ext_flags` 标签）以及逐张照片的 **AF Strategy Diagnosis** 标签与诊断说明。

> [!IMPORTANT]
> **光学合焦声明**：轨迹中的主体框、`in_focus` 与 `AFT1` 遥测仅代表快门时刻前后相机 DRAM 内记录的对焦决策状态，用于诊断分析，**不构成**最终焦平面光学锐度的保证。

---

## 4. 洁净室纯 EL1 USB 调试与 HIL 引擎（`modules/usb-diag/`）

启用 `usb-diag`（`feat/usb-debug-diag` 分支默认开启）后，固件在 `.hil_lab`（`0x40ADD000..0x40AE6000`）安装洁净室 PTP 协议栈（`0x95E0..0x95E5`）与 HIL 控制器。

### 安全边界与硬件护栏

- **严格禁止任意内存写入 / AT / Shell**：所有原始 RAM 写请求、AT 命令与 Shell 执行均在 EL1 分发层直接硬拒绝（`NF_PTP_UNSUPPORTED`）。
- **只读内存与寄存器探测**：`0x95E0..0x95E3` 与 `0x95E5` 大块只读转储仅允许读取已校验的 DRAM（`0x0A...`，自动将 `0x0E...` 指针归一化为 `0x0A...`）及 ROM/RODATA（`0x40..0x50`）地址窗口。
- **虚拟按键与快门硬上限（`<= 15.0 s`）**：所有虚拟按键或 MC-N10 S1/S2 快门按住指令均受 EL1 硬件定时器看门狗强制截断在 `15,000 ms` 以内，且按下机身实体 **`MENU`** 或 **`PLAY`** 键立即中止。
- **0 字节安全旁路**：在卡根或 `FWEXT/` 放入 `SAFE.FLAG`（或移除卡目录）时，HIL 引擎进入休眠旁路，拒绝一切 HIL RPC（返回 `NF_PTP_CLOSED`），全部 USB 解锁门控同步恢复原厂行为。
- **USB UI 解锁安全联锁**：9 处插 USB 解锁 Hook（设定菜单固件升级、回放 + 5 个子视图、USB MTP/PTP 下视频录制）在 UVC 摄像头模式、MC-N10 配件模式、HIL 正在写卡、待机休眠或 `SAFE.FLAG` 下均自动重新上锁。

### 主机端命令行工具（`modules/usb-diag/host/`）

在 macOS 上占用 USB 接口前，先终止系统 `PTPCamera` / `ptpcamerad` 进程（可直接调用配套脚本 [`modules/usb-diag/host/scripts/z8_mac_usb_guard.sh`](../modules/usb-diag/host/scripts/z8_mac_usb_guard.sh)）：

```bash
# 仅 macOS：释放系统 PTP 守护进程占用
bash modules/usb-diag/host/scripts/z8_mac_usb_guard.sh prep

# 1. 只读固件身份查询、运行态快照与只读安全边界自检
python3 modules/usb-diag/host/z8_nf_probe.py info
python3 modules/usb-diag/host/z8_nf_probe.py selftest-ro
python3 modules/usb-diag/host/z8_nf_probe.py snap --count 5 --interval 1.0 --out z8_snap.json

# 2. 实时 HIL 遥测与免手按机身控制
python3 modules/usb-diag/host/z8_hil_ctl.py ping
python3 modules/usb-diag/host/z8_hil_ctl.py liveview
python3 modules/usb-diag/host/z8_hil_ctl.py af-area auto    # 真自动区域 AF（0x8011）
python3 modules/usb-diag/host/z8_hil_ctl.py af-mode af-c
python3 modules/usb-diag/host/z8_hil_ctl.py subj-detect --photo birds

# 3. 高速 0x95E4 批量推送模型/文件到 FWEXT\（带回读 IEEE CRC32 校验）
python3 modules/usb-diag/host/z8_hil_ctl.py push-file \
  --src /path/to/PCNNP744.BIN \
  --name PCNNP744.BIN \
  --drive A

# 4. USB 3.2 免拔卡刷写固件（自动走原厂电量与 CRC-HQX 校验）
python3 modules/usb-diag/host/z8_hil_ctl.py update-fw \
  --bin out/diag-full/Z_8_0471.bin \
  --drive A
```

---

## 5. ROM Bank 布局与刷机前验证门禁

全部诊断与 USB 调试 Bank 均严格互不重叠，并由 `verify.py` 与 `build.py` 强制门禁校验：

| Bank 名称 | 地址范围 | 大小 | 归属 | 说明 |
| :--- | :--- | :---: | :--- | :--- |
| `.diag_d1` | `0x40B7F000..0x40B8A000` | `44 KiB` | `core` | Phase 1/2 黑匣子诊断专用 Bank（与 NFP 预拍区之间留有 `4 KiB` 隔离页） |
| `.diag_p2_fzh` | `0x401FF200..0x401FFF80` | `3.375 KiB` | `core` | Phase 2 照片对焦回放辅助段（`font_zh` 尾部） |
| `.diag_p2_csp` | `0x40A2F900..0x40A30000` | `1.75 KiB` | `core` | Phase 2 照片对焦回放辅助段（`cardslot_paths` 尾部） |
| `.hil_lab` | `0x40ADD000..0x40AE6000` | `36 KiB` | `module:usb-diag` | PTP + HIL 控制器 + USB 解锁 Hook（`--disable usb-diag` 时为 `0 B`） |
| `.ai_ext` | `<= 0x4097EF4F` | 硬上限 | `module:ai-af` | 严格 `< 0x4097F000`，彻底避让 NFP `v0.50+` 物理地址别名页 |

每次刷入实机前均需全部通过以下门禁：

1. `python3 -B verify.py --audit-source`（0 违规、`GPL-3.0-only` SPDX 完整、ROM Bank 零重叠）。
2. `bash tests/run_host_c_tests.sh`（主机 C11 ASan+UBSan+TSan 全量套测，覆盖 PTP、HIL、USB 解锁矩阵、Phase 1 黑匣子、Phase 2 照片回放与 RG45 并发压力测试）。
3. `python3 -m pytest tests/`（Python 单测与 C-to-Python 端到端解码/回放/HIL CLI 套测）。
4. ARM64 交叉编译成品审计（`verify.py --check-package`、逐 `.o` `0 FP / 0 sdot / 0 非 NEON SIMD`、`0` Split-LL/SC、`.ai_ext < 0x4097F000`）及 QEMU `11.1.1` 启动校验。
