# z8-extended — Nikon Z8 (`C 3.11`) 模块化纯净 EL1 固件扩展

[English](README.md) | **简体中文** · [架构与 ROM Bank 地图](docs/architecture.md) · [外部 NFP 非 Fork 兼容说明](compat/nfp/README.md)

`z8-extended` 是面向 **Nikon Z8（原厂固件 `C 3.11`）** 的独立、模块化 **无 Fenestra 纯净 EL1** 固件扩展仓库。

本仓库与 Fenestra 插件运行时、QEMU 硬件模拟器彻底解耦，并且**不是 `NikonFirmwarePatch` 的 fork**：
- **100% 零 Fenestra**：零 Fenestra Core、零 `.wlm`、零 `STARTUP-Z8.0`、零 `BOOT-Z8.FLAG`。全部功能原生常驻 EL1，深度融入 **设定菜单第 0 项（`Z8 扩展设置`，Page `0x5D5`）**、**视频拍摄菜单第 45 项（`慢与快动作 (S&Q)`，Page `0x551`）**、**`f2` 照片自定义控制（Page `0x1D1`/`0x221` 第 119 项）**、**`g2` 自定义控制第 94 项**、**`g1` 视频自定义 `i` 菜单第 39 项**，以及可选的 **照片拍摄菜单第 47 项（`选择 LUT`，Page `0x5D6`）**。
- **模块化自由组合**：共享底座 `core/` + 按功能解耦的 `modules/`。其中 **`modules/lut-3d` 支持编译期自由开关**（`--profile core-no-lut` 或 `--disable lut-3d` 会自动链接零开销标量 stub，释放 Bank 1 + Bank 2 共 128 KiB ROM 空间，同时完整保留 60 fps 三风格光学 HDF 与动态 Zf 颗粒实时取景）；**默认公开发布构建零 USB PTP 挂钩**（`usb-diag` 默认关闭，仅在显式传入 `--enable usb-diag` 时启用纯只读 `0x95E0..0x95E3` 遥测）。
- **非 Fork 外部 NFP 兼容层（`compat/nfp/`）**：本仓库**不拷贝、不 fork** 上游 `XinmiaoZhao/NikonFirmwarePatch` 源码或 8 MB 工具包。需要叠加 NFP（Open-Gate 8.3K/4.1K 3:2 N-RAW、S-Log3/Log3G10、SDR HEIF、4:3/2.39:1/65:24 裁切、像素位移合成、C15/C30 RAW 预拍）时，传入 `--with-nfp /path/to/NikonFirmwarePatch`，适配器会自动只读读取官方上游仓库、完成冲突地址段重定位与超集钩子协调并零冲突合成。
- **零跨仓依赖**：内置纯 Python 标准库 `.bin` 封装/解包器（[`core/package/z8_package.py`](core/package/z8_package.py)）与自包含 C64/竖屏工具链，构建时无需克隆 `z8-qemu` 或 `fenestra-z8`。

### 四仓解耦生态导航

| 仓库 | 职责定位 | 许可证 |
| :--- | :--- | :--- |
| **[`YCX81/z8-extended`](https://github.com/YCX81/z8-extended)**（本仓） | 纯净 EL1 模块化固件扩展主仓（`C 4.71`）+ 非 fork `compat/nfp/` 兼容模块 | MIT + 分模块 SPDX（见 [NOTICE.md](NOTICE.md)） |
| **[`YCX81/expeed7-models`](https://github.com/YCX81/expeed7-models)** | EXPEED 7 NeuPro-S QAT 权重与检测器配置仓（`FACENP_V3_PCS16`、`BIRDNP_V2`、`PCNNP*`/`QDATA*`） | 见该仓 `LICENSE` / `MANIFEST.json` |
| **[`YCX81/fenestra-z8`](https://github.com/YCX81/fenestra-z8)** | Fenestra Z8 移植、Core 运行时与 `.wlm` 插件生态（`V71.7-r17`） | CC BY-NC-SA 4.0 + `EXCEPTIONS.md` |
| **[`YCX81/z8-qemu`](https://github.com/YCX81/z8-qemu)** | 统一版 QEMU 11.1.1 Nikon Z8 硬件模拟器与交互式 `lab/` | GPL-2.0-or-later |

> [!IMPORTANT]
> **合规与安全说明**
> - **不分发专有文件**：本仓库不含任何尼康固件（`.bin` / `.main`）、密钥、`ZF_GRAIN.BIN`、NeuPro-S 权重二进制（独立托管于 `YCX81/expeed7-models`）或 `.cube` 文件。请自行准备官方未修改的 Nikon Z8 `C 3.11` `Z_8_0311.bin`（`99,051,117` 字节，SHA-256 `d67413c2ede6b9ce8887175f20700bd9fbad2a973a4820968c45503d15d80d96`）。
> - **防砖门禁与发布洁净**：`C 4.71`（`04.71.p1`）构建链路内置 29 个零重叠 ROM Bank 校验（彻底退役并清零原 `.enroll_ux` `0x40A06000..0x40A10000`）、双模 ROM 物理别名碰撞门禁（64 位字面量 + ARM64 `MOVZ+MOVK` 扫描，硬锁 `.ai_ext < 0x4097F000`）、零实验性 HIL/写内存/USB 解锁钩子、9 组 Host C11 ASan+UBSan+TSan 测试（含 19 个实产文件 RG45 并发加固）以及四阶段 QEMU 仿真门禁。请勿用于不可替代的商业拍摄。

---

## 模块一览

| 模块目录 | 是否可选 | 核心功能 |
| :--- | :---: | :--- |
| **`core/`** | 必选底座 | 纯净 EL1 运行时、`Z8 扩展设置`（Page `0x5D5`）、0 字节安全旁路（`SAFE.FLAG`/无目录）、双卡路由、Layer 0 实时取景管线、四语 CJK 字库叠加、独立 `.bin` 读写器 |
| **`modules/live-photo`** | 必选 | 连续 `12 Mbps` HEVC 实况照片（主卡 `DCIM/100LIVE_` 苹果 iOS/macOS 直扫 Live Photo）、`PAIRQ.BIN/.BAK` 断电续传、AF-S `EV_C0` 真实曝光门控、`REC` 键原厂播放器桥接 |
| **`modules/filmsim-hdf`** | 必选 | **三风格光学柔焦 HDF**（标准 / 黑柔通透 / 白柔柔雾）+ **18 档动态扭曲环面 Zf 银盐颗粒**、**HDA1 异步后台出图**（连拍零卡顿、回放期间延迟 DCF 提交）、**HIF10 10-bit HEIF XM6 硬件 DSP**、拍后自动回放缩放与 RAW 预览支持 |
| **`modules/lut-3d`** | **可选开关** | 流式 `.cube` 解析、528 KiB 3D LUT 预览、JPEG 调色（`.NEF` 严格 0 改动）与照片拍摄菜单第 47 项（Page `0x5D6`）。使用 `--profile core-no-lut` 或 `--disable lut-3d` 即可关闭并释放 128 KiB ROM，保留 60 fps HDF/颗粒取景 |
| **`modules/c64-slots`** | 必选 | 自包含 64 档自定义优化校准槽位（`[FC]C-10..C-64`），双卡持久化与 `Fn`+拨盘切换 |
| **`modules/portrait-video`** | 必选 | 持久化 9:16 竖屏录像、原生竖屏 OSD/直方图重排、MP4 `tkhd` 旋转矩阵、NFP 感知回放比例修复 |
| **`modules/sq-video`** | 必选 | 全编码双管线 S&Q（Pipeline A H.265/H.264/Proxy + Pipeline B ProRes 422 HQ/ProRes RAW HQ/N-RAW）、双 VPS+SPS VUI 与 `NCTG` Tag `0x0016`/`0x0017` 帧率覆写、慢动作回放配置净化、视频菜单第 45 项（Page `0x551`）/`g2` 第 94 项/`g1` 视频 `i` 菜单第 39 项 |
| **`modules/usb-diag`** | **可选（默认关闭）** | 纯只读 USB PTP 诊断（仅 `0x95E0..0x95E3`，零写内存/HIL）+ 跨平台宿主机探针 [`z8_nf_probe.py`](modules/usb-diag/host/z8_nf_probe.py)。默认公开发布构建链接零开销桩，**安装 0 个 USB PTP ROM 钩子**；按需通过 `--enable usb-diag` 开启 |
| **`modules/ai-af`** | 必选 | **AI 对焦优化（`C 4.71`）**：RG45 无锁跨核资源守卫与 Core 2 Slot 35/36 隔离、SubjectPolicy v2 与精简 7+5 AF 菜单（`策略开关` + 四种追焦风格且与人脸注册严格隔离）、Hook B1 眼部提前量 + `37×25` PDAF 深度收紧、CVT1 分模式 CV 阈值、Route B NeuPro-S 热加载、BirdNP v2 与 FaceNP v3（`pcs <= 16`）运行时 |
| **`modules/face-priority`** | 必选 | **VIP 人脸优先识别与全新交互（`C 4.71`）**：P0 Re-ID 状态机（滑动均值、交叉冲突暂停与换人迟滞、身份与原厂追踪框解耦、小脸快速冷锁）、`FACENP_V3_PCS16` + `A1A` 双模型复核、原生 Plane 3 天蓝色 VIP 蓝框、**全屏黑底 2×4 头像网格**（放大头像/黄色光标/白色首位星标/唯一添加入口）、**暗幕中央框动态引导**、**1620×1080 零回放直出确认与双头像补样对照**，以及 **原生照片 `f2` 自定义控制**（Page `0x1D1`/`0x221` 第 119 项） |
| **`compat/nfp`** | **外部可选（非 Fork）** | 对接官方 [XinmiaoZhao/NikonFirmwarePatch](https://github.com/XinmiaoZhao/NikonFirmwarePatch) `v0.5.1` 的重定位兼容模块（Open-Gate 3:2 N-RAW、S-Log3/Log3G10、SDR HEIF、4:3/2.39:1/65:24 裁切、像素位移、RAW 预拍） |

---

## 界面一览（`V71.7-r31` 纯净 EL1 基线）

| 视频拍摄菜单第 45 项：`慢与快动作 (S&Q)` | 原生 S&Q 子菜单（`Page 0x551`） |
| :---: | :---: |
| ![视频拍摄菜单第 45 项 S&Q](docs/images/v717r31-video-menu-row45-sq.png) | ![Page 0x551 S&Q 菜单](docs/images/v717r31-page551-sq-menu.png) |
| **`g2` 自定义控制：`Fn2` 绑定 S&Q** | **`g1` 视频 `i` 菜单：原生 `S&Q` 磁贴** |
| ![g2 Fn2 绑定 S&Q](docs/images/v717r31-g2-fn2-bound-sq.png) | ![g1 视频 i 菜单 S&Q](docs/images/v717r31-g1-imenu-bound-sq.png) |
| **设定菜单第 0 项：`Z8 扩展设置`** | **`Z8 扩展设置` 根目录（纯净模式）** |
| ![设定菜单第 0 项](docs/images/v717r25-setup-menu-zh.png) | ![Z8 扩展设置根目录](docs/images/v717r25-ext-root-zh.png) |

| 三风格 HDF：`标准` | `黑柔 (通透)` | `白柔 (柔雾)` |
| :---: | :---: | :---: |
| ![HDF 标准](docs/images/v717r30-hdf-standard.png) | ![HDF 黑柔](docs/images/v717r30-hdf-blackmist.png) | ![HDF 白柔](docs/images/v717r30-hdf-whitemist.png) |

---

## 快速上手

### 1. 查看模块、规划 ROM 映射并运行离线自检（无需原厂固件）

```bash
git clone https://github.com/YCX81/z8-extended.git && cd z8-extended

# 查看全部底座、模块、外部兼容适配器与预置方案
python3 build.py --list-modules

# 查看不同组合的零冲突 ROM Bank 规划
python3 build.py --plan --profile full
python3 build.py --plan --profile core-no-lut
python3 build.py --plan --profile full --with-nfp /path/to/NikonFirmwarePatch

# 运行开源合规审计、Python 单测与 Host C11 ASan/UBSan（含 LUT 关闭桩实测）
python3 verify.py --audit-source
python3 -B -m unittest discover -s tests -v
bash tests/run_host_c_tests.sh
```

### 2. 从官方 `Z_8_0311.bin` 模块化编译（Linux / WSL2，需 LLVM/Clang 21）

```bash
# 核对官方原厂输入
python3 build.py --check-stock /path/to/Z_8_0311.bin

# 方式 A：纯净自研全模块（默认零 USB PTP 钩子，不含外部 NFP）
python3 build.py \
  --stock /path/to/Z_8_0311.bin \
  --profile full \
  --version 04.71 --tag p1 \
  --output-dir build/z8-extended-full

# 方式 B：60 fps 高帧率精简版（关闭 3D LUT，释放 128 KiB ROM，完整保留 AI AF + 人脸优先 + HDF + Zf 颗粒 + 实况 + S&Q）
python3 build.py \
  --stock /path/to/Z_8_0311.bin \
  --profile core-no-lut \
  --version 04.71 --tag p1 \
  --output-dir build/z8-extended-nolut

# 方式 C：叠加外部官方上游 NikonFirmwarePatch v0.5.1（非 fork！）
git clone https://github.com/XinmiaoZhao/NikonFirmwarePatch.git /tmp/NikonFirmwarePatch
python3 build.py \
  --stock /path/to/Z_8_0311.bin \
  --profile full \
  --with-nfp /tmp/NikonFirmwarePatch \
  --version 04.71 --tag p1 \
  --output-dir build/z8-extended-plus-nfp
```

> [!WARNING]
> - **3D LUT 帧数提醒**：在 EVF（`1280×852`）或持续 AF-C 下开启 3D LUT 实时预览会增加 `~5.7–11.7 ms`/帧，可能导致取景在 `60↔30 fps` 间波动。追求稳定顺滑请使用 `--profile core-no-lut` 构建，或在机内 `Z8 扩展设置 → 3D LUT 调色` 中关闭「实时取景预览」。
> - **刷回原厂前提醒**：若使用 `--with-nfp` 并切过 `4:3 / 2.39:1 / 65:24` 裁切，**刷回官方原厂固件前务必先在照片拍摄菜单将「选择图像区域」改回 `FX`**。

## 存储卡目录与可选只读 USB 诊断（`--enable usb-diag`）

只需在存储卡根目录建一个空 **`FENESTRA/`** 文件夹即可激活纯净 EL1 扩展（零 `.wlm`、零 `STARTUP-Z8.0`；放入空文件 `SAFE.FLAG` 即进入 0 字节安全旁路）。默认公开发布构建**不安装任何 USB PTP ROM 钩子**；如需只读诊断（`0x95E0..0x95E3`），可在构建时附加 `--enable usb-diag`：

```bash
# 只读 USB PTP 诊断探针（Windows 免换驱动 / macOS & Linux 需 pyusb+libusb）
python3 modules/usb-diag/host/z8_nf_probe.py info
python3 modules/usb-diag/host/z8_nf_probe.py selftest-ro
python3 modules/usb-diag/host/z8_nf_probe.py snap --count 5 --interval 1.0 --out z8.json
```
