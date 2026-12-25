# z8-extended — Nikon Z8 模块化纯 EL1 固件扩展套件（`C 4.71`）

[English](README.md) | **简体中文** · [USB 调试与黑匣子诊断指南（`04.71.e1`）](docs/usb-debug-and-diagnostics.zh-CN.md) · [完整功能与菜单手册](docs/features-and-usage.zh-CN.md) · [AI 一句话打包提示词](docs/ai-build-prompt.zh-CN.md) · [架构与 ROM Bank 地图](docs/architecture.md) · [外部 NFP `v0.5.2` 兼容说明](compat/nfp/README.md) · [macOS 图形打包器](compat/nfp/macos/README.zh-CN.md) · [贡献指南](CONTRIBUTING.zh-CN.md)

`z8-extended` 是面向 **Nikon Z8** 的独立、模块化 **纯 EL1** 固件扩展套件（`C 4.71`），严格基于用户自备的尼康官方 `C 3.11`（`Z_8_0311.bin`）固件从源码编译生成。

> [!IMPORTANT]
> **诊断与 USB 调试分支说明（`feat/usb-debug-diag` / `04.71.e1`，`bcdDevice = 0x0471`）**
>
> 本分支开箱集成完整 `z8-extended` 固件以及两套端到端诊断子系统（详见 **[USB 调试与黑匣子诊断指南](docs/usb-debug-and-diagnostics.zh-CN.md)**）：
> 1. **防拔电池故障黑匣子 + 照片联动对焦轨迹与配方回放（`core/diag/`）**：自动将带 CRC32 校验的故障包（`FWEXT\DIAG\ERR_0..7.BIN`、`SESS_0/1.BIN`、`LAST_OP.BIN`）与逐张照片对焦轨迹（`SHOTS_00..03.BIN`、`SHOT_IDX.CSV`）写入存储卡。**隐私保障**：`ERR_0..7.BIN` 绝不导出人脸特征向量、注册人名或照片像素，测试者可安全打包分享 `FWEXT\DIAG\` 提交 Issue。
> 2. **洁净室纯 EL1 USB 调试与 HIL 引擎（`modules/usb-diag/`，本分支默认开启）**：提供只读 PTP 内存/寄存器探测（`0x95E0..0x95E3`、`0x95E5`）、高速 `0x95E4` USB 3.2 免拔卡写文件与 `update-fw` 升级、`<= 15 s` 硬件看门狗虚拟按键/快门控制，以及 9 处 USB 连接下回放/录影/升级解锁（严格硬拒绝任意内存写入 / AT / Shell）。传入 **`--disable usb-diag`** 即可彻底剥离全部 USB/解锁 Hook（`.hil_lab` 占 `0 B`），同时保留故障黑匣子与照片对焦回放。
>
> ```bash
> # 编译默认诊断 + USB 调试固件（04.71.e1）；可按需附加 --with-nfp <目录> 或 --disable usb-diag
> python3 -B build.py --stock /path/to/Z_8_0311.bin --output-dir out/diag-full
>
> # 解码 FWEXT/DIAG/ 故障包或生成完全离线 HTML 照片对焦轨迹回放页
> python3 tools/z8_diag_decode.py /path/to/FWEXT/DIAG
> python3 tools/z8_photo_af_replay.py /path/to/FWEXT/DIAG --photos-dir /path/to/DCIM --html replay.html
>
> # 实机 USB 只读探针与免手按 HIL 控制（macOS 请先运行 z8_mac_usb_guard.sh prep）
> python3 modules/usb-diag/host/z8_nf_probe.py info
> python3 modules/usb-diag/host/z8_hil_ctl.py ping
> ```

---

## 一句话发给 AI Agent 自动打包固件

不想手动折腾工具链和编译命令？把下面这一句话复制发给任意带终端执行能力的 AI 编程 Agent（**Claude Code**、**Codex**、**Cursor**、**Antigravity** 等），把 `/path/to/Z_8_0311.bin` 换成你本机的官方固件路径即可（**macOS 原生**与 **Linux / WSL2** 均支持）：

```text
请严格按照 https://github.com/YCX81/z8-extended/blob/main/docs/ai-build-prompt.zh-CN.md 的步骤，使用我本机的尼康官方固件 /path/to/Z_8_0311.bin，拉取外部原版 XinmiaoZhao/NikonFirmwarePatch v0.5.2 并与 z8-extended C 4.71（04.71.p3，--profile full）自动重定位合体打包，跑完所有校验后生成 Z_8_0471.bin，并把成品路径、SHA-256 和存卡目录清单告诉我。
```

> 需要纯净版（不含 NFP）、`--profile core-no-lut`（移除 3D LUT 保 60 fps 稳帧）、可选 `--enable usb-diag`，或使用原生 macOS SwiftUI **`Z8 Extended Packager.app`**？详见 [AI 一句话打包提示词与完整执行指引](docs/ai-build-prompt.zh-CN.md) 或 [macOS 图形打包器说明](compat/nfp/macos/README.zh-CN.md)。

---

## 核心设计特点

- **独立内置纯 EL1 运行时与 0 字节安全旁路**：全部扩展原生编译进固件，无需任何外部加载器或插件文件。在存储卡根目录新建空文件夹 **`FWEXT/`**（或在机内 `设定 → Z8 扩展设置` 一键创建）即可启用全部扩展；同时移除 `FWEXT/` 和旧目录 `FENESTRA/`，或在卡根或任一目录放入空文件 `SAFE.FLAG` 即进入 **0 字节安全旁路**（100% 原厂行为）。
- **深度原生菜单与按键融合**：
  - **设定菜单第 0 行**：`Z8 扩展设置`（`Page 0x5D5`，10 行统一总控菜单），内置完整多行可滚动 **`?` 帮助查看页（`Page 0x7`）**，覆盖四语（`EN / zh-CN / zh-TW / JA`）共 91 项条目且 Stage 3 中文字形零缺失
  - **照片 `f2` 自定义控制**：`注册人脸优先`（`Page 0x1D1` / `0x221` 第 119 行，支持 A–D 拍摄库 × 16 颗按键 — 短按一键开/关，长按 `600 ms` 直达全屏 2×4 头像网格）
  - **视频拍摄菜单第 45 行**：`慢动作与快动作 (S&Q)`（`Page 0x551`，13 档速率），同步接入 **`g2` 自定义控制第 94 行**与 **`g1` 视频 `i` 菜单第 39 行**
  - **照片拍摄菜单第 47 行** *（可选 `lut-3d`）*：`选择 LUT`（`Page 0x5D6`）
- **本分支诊断与 USB 调试规范（`feat/usb-debug-diag`）**：本分支默认启用洁净室 `modules/usb-diag`（`0x95E0..0x95E5` 只读探测 + 有界 HIL 控制器 + 9 处 USB UI 解锁 Hook；任意 RAM 写入 / AT / Shell 保持硬拒绝），且支持通过 `--disable usb-diag` 一键关闭（链接零开销空桩，安装 **0 个 USB/解锁 ROM Hook** 且 `.hil_lab` 为 `0 B`）。如需不含 USB Hook 与黑匣子记录器的正式版，请使用 `main` 分支。
- **非 Fork 外部 `NikonFirmwarePatch v0.5.2` 兼容（`compat/nfp/`）**：本仓库不 Fork、不内置任何上游 `NikonFirmwarePatch` 源码或成品。传入 `--with-nfp /path/to/NikonFirmwarePatch` 即可动态重定位外部未修改原版 [`XinmiaoZhao/NikonFirmwarePatch`](https://github.com/XinmiaoZhao/NikonFirmwarePatch) **`v0.5.2`**（`b01d1a6`）至 `0x40B50000` 以下（原生 `.fp_f2_menu` 位于 `0x40B6B000..0x40B70000` 完整避让 NFP `precapture` + `FAIL_PAGE`；自动剔除 `About NFP` 保留设定菜单第 0 行；6 处共享 Hook 全部协调串联）。
- **可选单点 AF 外部适配器（`compat/spaf/`）**：面向 South-Bridge `z8-single-point-subject-detection` `v36-lite`。使用 `--with-spaf <外部仓库路径>` 在构建时读取未修改的 `data/`，把 1,552 B core 和 7,600 B arena 重定位到已注册的物理别名安全的 `spaf_core` bank（`0x40948000..0x4094B000`），动态串联 `live_ui_menu_text` 与 NFP Q3 钩子，并为运行期入口加 safe-bypass 门控。仓库不保存预生成二进制 diff。详见 [`compat/spaf/README.md`](compat/spaf/README.md)。实验性，z8-extended 适配层尚未真机验证。
- **零跨仓编译依赖**：内置纯 Python 标准库 `.bin` 封包编解码器（`core/package/z8_package.py`）、原生 macOS SwiftUI 打包器（`compat/nfp/macos/`）及独立 C64/竖屏工具链，单仓即可独立完成构建。

### 关联仓库

| 仓库 | 定位 | 许可证 |
| :--- | :--- | :--- |
| **[`YCX81/z8-extended`](https://github.com/YCX81/z8-extended)**（本仓库） | 模块化纯 EL1 固件扩展（`C 4.71`）+ 非 Fork `compat/nfp/`（`v0.5.2`）与 macOS 图形打包器 | `GPL-3.0-only`（[LICENSE](LICENSE)、[NOTICE.md](NOTICE.md)） |
| **[`YCX81/expeed7-models`](https://github.com/YCX81/expeed7-models)** | EXPEED 7 NeuPro-S 量化模型仓（`M1U480`、`FACE_C2`、`BODYNP`、`FACENP_V3_PCS16`、`FACEA1A` / `FACEMDL_A1A`、`LAND5`、`BIRDFIND` / `BIRDEXAM`, `PCNNP*` / `QDATA*`） | 详见仓库 `LICENSE` / `MANIFEST.json` |
| **[`YCX81/z8-qemu`](https://github.com/YCX81/z8-qemu)** | 统一 QEMU 11.1.1 Nikon Z8 硬件模拟器与交互式 `lab/` | GPL-2.0-or-later |

> [!IMPORTANT]
> **合规与安全声明**
> - **不含任何专有文件**：本仓库不含任何尼康官方固件（`.bin` / `.main`）、密钥、`ZF_GRAIN.BIN`、NeuPro-S 模型权重（单独托管于 `YCX81/expeed7-models`）或用户 `.cube` 文件。请自备官方 Nikon Z8 `C 3.11` `Z_8_0311.bin`（`99,051,117` 字节，SHA-256 `d67413c2ede6b9ce8887175f20700bd9fbad2a973a4820968c45503d15d80d96`）。
> - **刷机前全套安全门禁**：每次 `C 4.71`（`04.71.p3`）构建均强制执行全部不重叠 ROM 区域 0 碰撞检查（含 `+118.75 KiB` 9 个零碰撞 `reserve_*` 扩展区与 100% 零填充守卫的 `0x40B0E000..0x40B10000` NFP Log 录影工作区）、双模式物理地址别名门禁（同时扫描 64 位字面量与 ARM64 `MOVZ+MOVK` 指令对，硬锁 `.ai_ext` 严格 `< 0x4097F000`）、公开版零实验室/写 USB Hook 审计、主机 C11 ASan+UBSan+TSan（含 19-TU RG45 并发压力测试）以及 4 阶段 QEMU 验证。严禁在不可替代的重要商业拍摄任务中使用实验性固件。

---

## 功能模块总览（`C 4.71` / `04.71.p3`）

每个菜单项的详细操作步骤、快捷键、存卡目录与排障方法，请阅读 **[完整功能与菜单使用手册](docs/features-and-usage.zh-CN.md)**。

| 模块 | 可选开关 | 核心亮点 |
| :--- | :---: | :--- |
| **`core/`** | 必选 | 纯 EL1 运行时、设定菜单第 0 行（`Page 0x5D5`）、完整多行可滚动 `?` 帮助查看页（`Page 0x7`，91 项 × 4 语言）、0 字节安全旁路（`SAFE.FLAG` / 新旧目录均不存在）、双卡路由器、Layer 0 所见即所得预览引擎、四语 CJK 字库叠加层、独立 `.bin` 编解码器。 |
| **`modules/face-priority`** | 必选 | **VIP 人脸优先重识别与原生交互（`C 4.71`）**：全面支持照片与**视频模式** VIP 识别（**Core 2 `Slot 35 FACENP V3 + A1A`** + **`BODYNP.BIN`** 人体续追，自动适配 `16:9` 黑边与 Open Gate `3:2` 坐标映射并保持平滑 24 Hz / 120p 帧鲜度节拍）；P0 重识别状态机（1–3 有效帧滑动均值、切换迟滞、灰区 `A1A` 二次复核、交叉冲突暂停与影子保持、与尼康 GID 解耦的身份追踪、小脸冷启动快锁）；**`Z8FaceVault`** 免重录自动特征迁移 + 三级双模型复核；Plane 3 天蓝色 VIP 焦点框；统一照片注册入口（**现场拍照注册** / **从相册选择**，支持竖拍人像注册、相册非人脸误检拦截、单人直录陈旧缓存防护并修复相册注册黑屏）；**全屏 2×4 头像网格**（黑底大图、黄框焦点、白色 `#1` 星标、单一 `+` 号入口、`OK` 置顶、`DISP` 管理）；暗化遮罩 + 白转绿引导框；**1620×1080 零回放高速直出确认与双头像追加对比**；**原生照片 `f2` 自定义控制**（`Page 0x1D1` / `0x221` 第 119 行），支持**实时取景双角标共存**（`LIVE`/`S&Q` 与 `60×60` 人脸优先角标同时显示，并在 `i` 菜单、信息显示、快捷覆盖层和菜单内自动隐藏）。 |
| **`modules/filmsim-hdf`** | 必选 | **胶片模拟与光学 HDF（`C 4.71`）**：三风格光学 HDF（`标准` / `黑柔` / `白柔`）+ 18 档扭曲环面胶片颗粒（**固件内置洁净室算法合成，免外置文件开箱即用**；亦支持卡上自定义 `ZF_GRAIN.BIN` 自动优先覆盖）、**HDA1 后台异步调色**（连拍安全有界任务池 + 回放延迟提交 DCF，连拍与回放零卡顿）、**HIF10 10-bit HEIF XM6 DSP** 加速、**自动图像查看**等比缩放预览以及 **RAW（`.NEF`）预览**支持。 |
| **`modules/lut-3d`** | **可选** | 流式 `.cube` 解析器、照片拍摄菜单第 47 行（`Page 0x5D6`）、528 KiB L2 常驻实时预览、静态 JPEG 调色（`.NEF` 零差异）。使用 `--disable lut-3d` / `--profile core-no-lut` 关闭可释放 128 KiB ROM 并保证 EVF/AF-C 稳帧 60 fps（同时完整保留光学 HDF + Zf 颗粒）。 |
| **`modules/bird-af`** | **可选** | **鸟类对焦增强（beta）**：照片模式下主体识别选「鸟类」即自动运行；自定义设定 a1–a3 与对焦限位器对它同样有效。主路在全画面找鸟（`BIRDFIND.BIN`），副路逐个放大检查（`BIRDEXAM.BIN`，Core 2），同一套规则在树枝、多鸟与短暂丢失时锁住同一只鸟，并按距离层从相位格读取它的距离。使用 `--disable bird-af` 去掉；未装模块或缺少这两个文件时，鸟类由原厂固件处理。 |
| **`modules/ai-af`** | 必选 | **AI 对焦优化（`C 4.71`）**：**10+5 对焦策略菜单**，新增**第 8 行「副路高清加速」**（默认 **`开启 (自动联动)`**；照片模式支持 `自动` `M1U480.BIN` 480p 30 Hz 全幅高清、`人物` `FACE_C2.BIN` + `BODYNP.BIN`；视频模式全面支持人物 Core 2 `Slot 35` VIP 与 `Slot 36` `FACE_C2.BIN` + `BODYNP.BIN`，即便 VIP 关闭仍可工作，自动对齐 `16:9` / Open Gate `3:2` 并以 24 Hz 平滑运行；自动高清仅限照片），配合 RG45 无锁跨核保护、Hook B1 眼部领航 + `37×25` PDAF 景深收敛、CVT1 分模式阈值、Route B 热加载、FaceNP v3（`pcs <= 16`）。 |
| **`modules/sq-video`** | 必选 | **双通道慢动作与快动作（S&Q）**：A 通道（H.265/H.264/代理）+ B 通道（ProRes 422 HQ / ProRes RAW HQ / N-RAW）、双 VPS+SPS VUI 与 `NCTG` Tag `0x0016`/`0x0017` 改写、慢动作回放净化器、视频菜单第 45 行（`Page 0x551`）、`g2` 第 94 行、`g1` 视频 `i` 菜单第 39 行。 |
| **`modules/live-photo`** | 必选 | **连续实况照片**：12 Mbps HEVC 环形缓存（`DCIM/100LIVE_` 原生兼容苹果 iOS / macOS 实况导入）、`PAIRQ.BIN/.BAK` 掉电续传、AF-S `EV_C0` 真实曝光门控、实时取景双角标共存并在菜单/覆盖层自动隐藏、`REC` 键机内直播桥。 |
| **`modules/c64-slots`** | 必选 | **64 槽位自定义优化校准**：`[FC]C-10..C-64` 双卡持久化、拍摄库 A/B/C/D 切换隔离、独立轮询防抖与关机前同步落盘（切换优化校准后立刻关机也不丢槽位）、`i` 菜单摘要与 `Fn` + 拨盘快切。 |
| **`modules/portrait-video`** | 必选 | **9:16 竖屏视频**：持久化竖拍录制、原生竖排 OSD/直方图布局、MP4 `tkhd` 旋转标记与兼容 NFP 的回放比例修正。 |
| **`modules/usb-diag`** | **可选（本分支默认开启）** | 洁净室纯 EL1 USB 调试与 HIL 引擎（`0x95E0..0x95E5`、只读 RAM/寄存器探测、`0x95E4` 高速写卡、`<= 15 s` 虚拟按键/快门、免拔卡 `update-fw` 与 9 处 USB UI/录影解锁；硬拒绝原始内存写入）+ [`z8_nf_probe.py`](modules/usb-diag/host/z8_nf_probe.py) 与 [`z8_hil_ctl.py`](modules/usb-diag/host/z8_hil_ctl.py)。传 `--disable usb-diag` 可零残留关闭。 |
| **`compat/nfp`** | **可选（外部）** | 非 Fork 外部重定位适配器，兼容原版 [`XinmiaoZhao/NikonFirmwarePatch`](https://github.com/XinmiaoZhao/NikonFirmwarePatch) **`v0.5.2`**（`b01d1a6`）：Open-Gate 8.3K/4.1K 3:2 N-RAW、S-Log3/Log3G10、SDR HEIF（含机内 HEIF 润饰与视频角标）、4:3/2.39:1/65:24 裁切画幅（含不裁切 FX RAW、HLG 显影、实时遮罩、标记线、润饰剪裁、C120 剪裁）、像素位移合成、C15/C30 RAW 预拍。 |
| **`compat/spaf`** | **可选（外部适配器）** | `--with-spaf` 外部适配器，适配 South-Bridge 单点 AF 主体侦测 `v36-lite`：动态重定位 core/arena 到已注册的物理别名安全 `spaf_core` bank，串联当前菜单文本处理器与 NFP Q3 钩子，标题 id 迁到 `0xFAD`，运行期入口加 safe-bypass 门控；提供照片单点 AF 识别框、AF 点框共存、原生「活动拍摄对象侦测选项」菜单与持久化掩码。详见 [`compat/spaf/README.md`](compat/spaf/README.md)。 |

---

## 副路高清加速、对焦场景联动与 `?` 帮助页

在 **「设定 → Z8 扩展设置 → 对焦策略」**（主页 **10 行** + **高级设置 >** 5 行）：

- **第 1 行「开启鸟类对焦增强（beta）」（默认：`开启`）**：照片模式下主体识别选「鸟类」时，`modules/bird-af` 自动运行，不受下方各行影响；此时场景、风格与稳定类各行显示为灰色。`关闭` 后鸟类使用原厂对焦逻辑。未装该模块的固件没有这一行。
- **第 8 行「副路高清加速」（默认：`开启 (自动联动)`）**：提供 4 档模式——**`开启 (自动联动)`**、`仅人像放大`、`仅自动高清`、`关闭`。
  - **照片模式**：`自动` 启用 `M1U480.BIN` 480p 30 Hz 全幅高清检测；`人物` 启用 `FACE_C2.BIN` 远景/小脸/单人/交错高清放大与 `BODYNP.BIN` 人体 Re-ID。
  - **视频模式**：完整支持人物 Core 2——同时覆盖 `Slot 35` VIP 人脸识别（`FACENP V3 + A1A`）与 `Slot 36` `FACE_C2.BIN` + `BODYNP.BIN`（只要「副路高清加速」设为 `开启 (自动联动)` 或 `仅人像放大`，即便 VIP 关闭，视频人物模式也会自动启用高清放大与人体续追），自动处理 `16:9` 上下黑边与 Open Gate `3:2` 坐标对齐，保持平滑 24 Hz 节拍。关闭「副路高清加速」不影响视频 `Slot 35` VIP 识别。`M1U480.BIN` 严格仅限照片模式。
- **第 3 行「跟随主体识别」（默认：`关闭`）**：开启后，人物对应人像活动，动物对应野生动物，交通工具和飞机对应交通赛车；自动或关闭沿用手动预设；鸟类由 `bird-af` 处理，未装时使用原厂对焦逻辑。联动期间场景预设显示为灰色并标注 `A`，关闭联动即恢复手动设置；策略总开关与对焦风格始终独立。
- **完整多行可滚动 `?` 帮助页（`Page 0x7`）**：在 `Z8 扩展设置`（`Page 0x5D5`）任意行按机身 **`?`** 实体键或点击右上角 **`?`** 图标，即可呼出四语（`EN / zh-CN / zh-TW / JA`、91 项完整条目、Stage 3 中文字形零缺失）多行可滚动帮助说明。下方截图展示较早的菜单布局。

## 实机 / QEMU 界面一览（`C 4.71`）

| 设定菜单第 0 行：`Z8 扩展设置` | `C 4.71` 扩展设置 10 行主菜单 |
| :---: | :---: |
| ![设定菜单第 0 行](docs/images/v717r25-setup-menu-zh.png) | ![C 4.71 扩展设置主菜单](docs/images/c471-ext-root-zh.png) |
| **VIP 人脸优先 2×4 全屏头像网格（`C 4.71`）** | **原生照片 `f2` 第 119 行图标 & HUD + 人脸优先菜单** |
| ![VIP 2x4 头像网格](docs/images/c471-p0-grid-zh.png) | ![f2 图标](docs/images/c471-fp-f2-icon.png) &nbsp; ![HUD 开启](docs/images/c471-fp-hud-on.png) <br> ![VIP 人脸优先菜单](docs/images/c471-faceprio-menu-zh.png) |
| **AI 对焦优化 7+5 精简主菜单（`C 4.71`）** | **三风格光学 HDF（`标准` / `黑柔` / `白柔`）** |
| ![AI 对焦优化主菜单](docs/images/c471-afopt-main-zh.png) | ![HDF 标准](docs/images/v717r30-hdf-standard.png) ![HDF 黑柔](docs/images/v717r30-hdf-blackmist.png) ![HDF 白柔](docs/images/v717r30-hdf-whitemist.png) |
| **视频菜单第 45 行：`慢动作与快动作 (S&Q)`** | **原生 S&Q 速率菜单（`Page 0x551`）** |
| ![视频菜单第 45 行 S&Q](docs/images/v717r31-video-menu-row45-sq.png) | ![Page 0x551 S&Q 菜单](docs/images/c471-sq-page551-zh.png) |
| **`g2` 自定义控制：`Fn2` 绑定 S&Q** | **`g1` 视频 `i` 菜单：S&Q 磁贴（`0x810C`）** |
| ![g2 Fn2 绑定 S&Q](docs/images/v717r31-g2-fn2-bound-sq.png) | ![g1 视频 i 菜单 S&Q](docs/images/v717r31-g1-imenu-bound-sq.png) |
| **64 槽位 `i` 菜单 & 9:16 竖屏 / 实况照片** | **`C 4.71` 固件版本页** |
| ![C64 i 菜单](docs/images/v715-c64-imenu-zh.png) ![竖屏录制](docs/images/portrait-video-rec.png) | ![C 4.71 固件版本](docs/images/c471-firmware-zh.png) |

---

## 快速上手

### 1. 查看模块、规划并运行离线自检（无需固件包）

```bash
git clone https://github.com/YCX81/z8-extended.git && cd z8-extended

# 探测本机工具链（Python、Clang 21、LLVM 工具、字体与容器兜底）
python3 -B compat/nfp/packager.py --probe-toolchain

# 列出模块、配置档与无冲突 ROM Bank 规划
python3 -B build.py --list-modules
python3 -B build.py --plan --profile full
python3 -B build.py --plan --profile core-no-lut

# 执行源码审计、Python 标准库单测与主机 C11 ASan/UBSan/TSan 套件
python3 -B verify.py --audit-source
python3 -B -m unittest discover -s tests -v
bash tests/run_host_c_tests.sh
```

### 2. 基于官方 `Z_8_0311.bin` 从源码编译（macOS 原生 LLVM 21 或 Linux / WSL2）

macOS 通过 Homebrew 安装原生 LLVM 21（`brew install llvm@21` + `pip3 install -r requirements.txt`）即可直接编译，无需 Linux 虚拟机。既可直接调用 `build.py`，也可使用 NFP 兼容命令行打包器 `compat/nfp/packager.py`：

```bash
# 校验官方 Nikon Z8 C 3.11 固件包
python3 -B compat/nfp/packager.py --check-stock /path/to/Z_8_0311.bin

# A. 纯净版 z8-extended C 4.71（全套原生模块，0 USB PTP Hook，无外部 NFP）
python3 -B compat/nfp/packager.py --patch \
  --stock /path/to/Z_8_0311.bin \
  --output build/z8-extended-full/Z_8_0471.bin \
  --profile full \
  --version 04.71 --tag p3

# B. 高帧率 60 fps 无 3D LUT 版（释放 128 KiB ROM，完整保留 VIP 人脸优先 + AI 对焦 + 三风格 HDF + Zf 颗粒）
python3 -B compat/nfp/packager.py --patch \
  --stock /path/to/Z_8_0311.bin \
  --output build/z8-extended-nolut/Z_8_0471.bin \
  --profile core-no-lut \
  --version 04.71 --tag p3

# C. 组合 z8-extended C 4.71（full：同时保留 3D LUT + Bird AF 新打鸟 + AI 对焦 + VIP 人脸）+ 外部原版 NikonFirmwarePatch v0.5.2（非 Fork）
git clone https://github.com/XinmiaoZhao/NikonFirmwarePatch.git /tmp/NikonFirmwarePatch
python3 -B compat/nfp/packager.py --patch \
  --stock /path/to/Z_8_0311.bin \
  --output build/z8-extended-plus-nfp/Z_8_0471.bin \
  --profile full \
  --with-nfp /tmp/NikonFirmwarePatch \
  --groups video-recording,log-colour,still-photo-tools,raw-precapture \
  --version 04.71 --tag p3

# D. 可选：叠加外部单点 AF 主体侦测适配器（South-Bridge v36-lite，外部仓库，不内置数据）
git clone https://github.com/South-Bridge/z8-single-point-subject-detection.git /tmp/z8-single-point
# 支持直接传给 build.py，也支持与 --with-nfp 一并传给 compat/nfp/packager.py：
python3 -B compat/nfp/packager.py --patch \
  --stock /path/to/Z_8_0311.bin \
  --output build/z8-extended-plus-nfp-spaf/Z_8_0471.bin \
  --profile full \
  --with-nfp /tmp/NikonFirmwarePatch \
  --with-spaf /tmp/z8-single-point \
  --groups video-recording,log-colour,still-photo-tools,raw-precapture \
  --version 04.71 --tag e1

# 校验成品固件包（CRC-16、外层 SHA-1、非 MAIN 原厂区一致性、机型标识与 build_id）
python3 -B compat/nfp/packager.py --verify build/z8-extended-plus-nfp/Z_8_0471.bin
```

### 3. macOS 14+ 原生图形打包器（`Z8 Extended Packager.app`）

一键编译并启动 100% 原创 `GPL-3.0-only` SwiftUI 图形打包器（亦支持对外部原版 `Z8 Patch Builder.app` 生成非 Fork 桥接副本，详见 [`compat/nfp/macos/README.zh-CN.md`](compat/nfp/macos/README.zh-CN.md)）：

```bash
bash compat/nfp/macos/build_macos_app.sh
open "out/macos/Z8 Extended Packager.app"
```

> [!WARNING]
> - **3D LUT 帧率提示**：开启 3D LUT 实时预览在 EVF（`1280×852`）或连续追焦 AF-C 下会增加约 `5.7–11.7 ms/帧` 开销，可能引起 `60↔30 fps` 掉帧。若追求稳定 60 fps EVF/AF-C，建议使用 `--profile core-no-lut` 编译，或在 `Z8 扩展设置 → 3D LUT 调色` 中关闭 `实时取景预览`。
> - **合体版回退原厂必读**：如果使用 `--with-nfp` 并启用过 `4:3 / 2.39:1 / 65:24` 裁切画幅，日后刷回官方 `Z_8_0311.bin` 前，**务必先在「照片拍摄菜单 → 选择影像区域」切回 `FX`**。

---

## HLG 与 HEIF 人脸注册

现场拍照注册和从相册选择均调用原厂静态照片 HEVC 解码服务，读取 Z8 原生 `.HIF` 和 HLG `.NEF` 中的 1620×1080 预览。现场注册直接裁取中心 540×540。相册显示 540×360 概览，选框后再从高清预览取样。暂仅支持已核对的 Z8 10 位预览参数。解码失败时不回退到 160×120 缩略图。

部分调色 JPEG 在通过 PTP 传输时可能被截断，导致末尾预览丢失。对于可识别的 8256×5504 MPF 文件，注册功能可读取主图中能完整解码的上部区域或中心裁切。缺失的图像内容无法恢复。需要完整构图时请从存储卡重新复制原文件。

## 存储卡目录结构

在卡根目录新建一个空的 `FWEXT/` 文件夹即可激活全部纯 EL1 扩展；只保留旧目录 `FENESTRA/` 也可以正常使用。要进入安全旁路，可在卡根或任一目录放入空文件 `SAFE.FLAG`，也可以移除所有卡上的新旧目录。

所选卡上两个目录并存时，配置和人脸库继续使用 `FWEXT/`。人脸注册优先从 `FWEXT/` 读取整组模型。只有该目录缺文件且同一张卡的 `FENESTRA/` 能打开整组文件时，才整组回退。模型包括 `FACENP.BIN`、`LAND5.BIN`（也兼容 `LAND5MDL.BIN`）和 `FACEA1A.BIN`（也兼容 `FACEMDL_A1A.BIN`）。已有人脸库可通过 `Z8FaceVault` 自动无感迁移特征，无需重新注册。模型内容仍由加载器校验；固件不会跨目录或跨卡拼凑模型。

```text
<存储卡根目录>/
├── Z_8_0471.bin             # 固件升级完成后请立即删除
├── FWEXT/                   # 空文件夹即激活全部纯 EL1 扩展
│   ├── M1U480.BIN           # [可选] Core 2 Slot 36 自动模式 480p 30 Hz 全幅高清检测器（仅照片模式）
│   ├── FACE_C2.BIN          # [可选] Core 2 Slot 36 人物远景/小脸/交错高清放大（照片 + 视频）
│   ├── BODYNP.BIN           # [可选] 人体 Re-ID 续追模型（照片 + 视频）
│   ├── BIRDFIND.BIN         # [可选] bird-af 主路找鸟网络（照片鸟类；与 BIRDEXAM.BIN 成对）
│   ├── BIRDEXAM.BIN         # [可选] bird-af 副路检查网络，Core 2 Slot 35（照片鸟类；与 BIRDFIND.BIN 成对）
│   ├── FACENP.BIN           # [可选] VIP 人脸优先 96x96 模型（将 FACENP_V3_PCS16.BIN 复制重命名；照片 + 视频）
│   ├── FACEA1A.BIN          # [可选] ARM64 INT8 双模型交叉复核权重（同时兼容 FACEMDL_A1A.BIN）
│   ├── LAND5.BIN            # [可选] 5 点人脸关键点对齐模型（同时兼容 LAND5MDL.BIN）
│   ├── ZF_GRAIN.BIN         # [可选] 自定义 27,588 字节 ZFG1 颗粒表覆盖（非必需——固件内置默认颗粒开箱即用）
│   ├── LUTS/<分类名>/*.cube  # [可选] 3D/1D .cube LUT（启用 lut-3d 模块时生效）
│   └── SAFE.FLAG            # [可选] 空文件触发 0 字节安全旁路
├── DCIM/100LIVE_/           # 苹果 iOS / macOS 原生直导实况照片（.JPG/.HIF + .MOV）
└── LIVEDATA/                # 机内实况配对清单与 PAIRQ.BIN/.BAK 掉电续传队列
```

---

## USB 调试、HIL 与离线诊断工具（`feat/usb-debug-diag`）

本分支（`04.71.e1`）默认启用防拔电池故障黑匣子（`tools/z8_diag_decode.py`、`tools/z8_photo_af_replay.py`）与洁净室纯 EL1 USB 调试/HIL 模块（`0x95E0..0x95E5`；随时可传 `--disable usb-diag` 关闭全部 USB Hook）。完整说明见 [`docs/usb-debug-and-diagnostics.zh-CN.md`](docs/usb-debug-and-diagnostics.zh-CN.md)：

```bash
# 离线故障黑匣子解码与照片联动对焦轨迹回放
python3 tools/z8_diag_decode.py /path/to/FWEXT/DIAG
python3 tools/z8_photo_af_replay.py --diag /path/to/FWEXT/DIAG --dcim /path/to/DCIM --html af_replay.html

# 实机 USB 只读探针与免手按 HIL 控制（硬拒绝任意原始内存写入）
python3 modules/usb-diag/host/z8_nf_probe.py info
python3 modules/usb-diag/host/z8_nf_probe.py selftest-ro
python3 modules/usb-diag/host/z8_hil_ctl.py ping
```

---

## 开源协议与署名要求

本仓库整体采用 **`GPL-3.0-only`** 开源协议（详见 [LICENSE](LICENSE) 与 [NOTICE.md](NOTICE.md)）。依据 GPLv3 第 5 条与第 7(b) 条，任何基于本仓库的二次分发、衍生项目、固件打包工具或修改版**必须**：

1. 清晰保留原始版权声明与来源署名（`YCX81/z8-extended`）；
2. 显著标注修改内容与修改日期；
3. 以同样的 **`GPL-3.0-only`** 协议公开全部对应源代码（禁止闭源二次打包分发）。

上游致谢与协议边界：
- `core/layer0/` 与 `modules/lut-3d/` 改编自 PIPA 的 `GPL-3.0-only` LUT 预览与 `.cube` 调色模块（`Fenestra-Z8-C311-source`），用于纯 EL1 静态集成；
- `compat/nfp/` 面向外部原版 [`XinmiaoZhao/NikonFirmwarePatch`](https://github.com/XinmiaoZhao/NikonFirmwarePatch)（`v0.5.2`，`GPL-3.0-only`）提供非 Fork 动态重定位兼容层，仓库内零内置上游文件。
- `compat/spaf/` 提供 South-Bridge [`z8-single-point-subject-detection`](https://github.com/South-Bridge/z8-single-point-subject-detection) `v36-lite` 的 GPL-3.0 兼容叠加层；原始数据/功能为 GPL-3.0，默认模块配置不启用。
