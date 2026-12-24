<!-- SPDX-License-Identifier: GPL-3.0-only -->
# macOS 图形打包器与 NFP 兼容桥接（`compat/nfp/macos/`）

[English](README.md) | **简体中文**

本目录提供 **100% 原创、`GPL-3.0-only` 协议** 的原生 macOS SwiftUI 打包应用（`Z8 Extended Packager.app`）以及非 Fork 运行时桥接器（`nfp_app_bridge.py`），用于一键打包 `z8-extended` 固件，并支持在不 Fork、不内置任何上游源码的前提下，与外部原版 [XinmiaoZhao/NikonFirmwarePatch](https://github.com/XinmiaoZhao/NikonFirmwarePatch)（`v0.5.2`）或其 macOS 应用无缝协同。

> **非 Fork 协议边界：** `z8-extended` 仓库内不复制、不内置任何上游 `NikonFirmwarePatch` 的源码、预编译二进制、目录 JSON 或 macOS App 代码。`compat/nfp/` 与 `compat/nfp/macos/` 中全部文件均为独立原创并采用 `GPL-3.0-only` 许可（署名要求见 `NOTICE.md`）；上游 `NikonFirmwarePatch` 保持完全外部独立并受其自身 `GPL-3.0-only` 许可约束。

---

## 1. macOS 原生工具链安装（无需 Linux 虚拟机）

`z8-extended` 使用 `clang`（21.x）、`ld.lld`、`llvm-nm`、`llvm-objcopy`、`llvm-objdump` 与 `llvm-readelf` 编译裸机 AArch64 EL1 C/汇编模块。在 Apple Silicon 或 Intel Mac 上，通过 Homebrew 安装原生 LLVM 即可直接编译，无需额外配置 Linux 虚拟机：

```bash
# 安装原生 LLVM 21 + lld（包含 clang、ld.lld、llvm-nm、llvm-objcopy、llvm-objdump、llvm-readelf）
brew install llvm@21

# 若本机已安装 Xcode 26（自带 Apple clang 21.0.0），也可直接安装 Homebrew 最新 `llvm`
# 提供 ld.lld 与全套 llvm-* 工具，packager.py 会自动配对检测：
# brew install llvm

# 安装 Python 构建依赖（keystone-engine、capstone、Pillow）
pip3 install -r requirements.txt
```

随时检查本机工具链就绪状态（未安装 LLVM 也可运行）：

```bash
python3 -B compat/nfp/packager.py --probe-toolchain
```

- **Dry-Run 方案预检（`--dry-run`）**、原厂包校验（`--check-stock`）、统一功能目录（`--list` / `--catalog-json`）以及成品校验（`--verify`）均仅依赖 Python 标准库，无需安装 LLVM 即可在 macOS 上直接运行。
- 若希望在容器/虚拟机内编译，`packager.py --probe-toolchain` 与 `nfp_app_bridge.py --probe-toolchain` 也会自动检测本机的 `docker`、`orb`（OrbStack）、`limactl`（Lima）、`podman` 与 `wsl.exe`。

---

## 2. 编译并启动 `Z8 Extended Packager.app`

需要 **macOS 14 及以上** 与 Swift 5.10+（Xcode 或 Command Line Tools）。构建脚本在临时目录中执行 Swift 编译并在退出时自动清理，不会在仓库内残留 `.build/` 目录：

```bash
bash compat/nfp/macos/build_macos_app.sh
open "out/macos/Z8 Extended Packager.app"
```

如需输出到自定义目录（例如 `/tmp/z8ext-app`）：

```bash
bash compat/nfp/macos/build_macos_app.sh --out /tmp/z8ext-app
```

### 应用主要功能

- **拖放即验原厂固件：** 拖放或浏览官方 Nikon Z8 C 3.11（`Z_8_0311.bin`，99,051,117 字节），界面通过 `CryptoKit` 后台流式校验 SHA-256（`d67413c2...`）。
- **配置档案与可选模块开关（`C 4.71`，默认 `04.71.p3`）：**
  - `Full`（`--profile full`）与 `Core (No 3D LUT · 60fps)`（`--profile core-no-lut`）。两套档案均默认内置副路高清加速（Core 2 HD Sub-NPU，默认 `开启 (自动联动)`，覆盖拍照与视频人像）、VIP 人脸优先（`Z8FaceVault` 零重录自动迁移、竖拍注册与相册选脸改进）、C64 拍摄库隔离与关机持久化、实时取景双角标共存与完整多行 `?` 帮助页（`Page 0x7`）。
  - `Read-only USB Diagnostics (--enable usb-diag)` —— **默认关闭**（关闭时零 USB ROM Hook，仅在用户显式勾选后编译只读 PTP 诊断模块）。
  - `Stage 3 CJK Font Overlay` 中文叠加字库开关（关闭时自动传 `--skip-fontzh` 仅保留英文菜单；开启时覆盖全部 91 项 4 语言多行 `?` 帮助且 0 缺字），并自动检测 macOS 系统 CJK 字体（如 `STHeiti Medium.ttc` / `PingFang.ttc`）。
- **外部上游 NFP 组合（非 Fork）：** 勾选后指定本地未修改的 `NikonFirmwarePatch` 仓库目录，即可实时解析上游 `resources/gui-catalog.json` 中的 4 个功能组，并明确标注 `About NFP` 因 Setup Menu 第 0 行兼容而被安全省略，同时提示 `+118.75 KiB` 9-Bank 布局对 `0x40B0E000..0x40B10000` NFP Log 工作区的 100% 保护。
- **内置 `FWEXT/` AI 模型速查清单：** 应用内可直接展开查看并复制 [`YCX81/expeed7-models`](https://github.com/YCX81/expeed7-models) 的存卡模型清单（`M1U480.BIN`、`FACE_C2.BIN`、`BODYNP.BIN`、`FACENP.BIN`、`FACEA1A.BIN`、`LAND5.BIN`）。
- **实时工具链面板与构建日志：** 展示 Python 3、Clang 21、LLVM 工具、Python 依赖及容器后备状态，支持 **Dry Run Plan**、**Build Firmware**、**Verify `.bin`**、**Cancel** 与 **Reveal in Finder**。

---

## 3. 使用 NFP 兼容命令行打包器（`compat/nfp/packager.py`）

`compat/nfp/packager.py` 提供与上游 NFP `patch.py` / `verify.py` 风格一致的命令行体验，底层直接调用 `build.py` 与 `core/package/z8_package.py`，并动态读取 `compat/nfp/manifest.json`：

```bash
# 查看 z8-extended 档案/可选模块（传入 --with-nfp 时同时读取上游 NFP 功能目录）
python3 -B compat/nfp/packager.py --list
python3 -B compat/nfp/packager.py --catalog-json --with-nfp /path/to/NikonFirmwarePatch

# 校验官方 Nikon Z8 C 3.11 Z_8_0311.bin
python3 -B compat/nfp/packager.py --check-stock /path/to/Z_8_0311.bin

# Dry-Run 方案预检（校验 ROM bank 无碰撞、仓库路径、原厂包、NFP 目录与工具链，无需 ld.lld）
python3 -B compat/nfp/packager.py --patch \
  --stock /path/to/Z_8_0311.bin \
  --output /tmp/Z_8_0471.bin \
  --profile core-no-lut \
  --enable usb-diag \
  --version 04.71 --tag p3 \
  --dry-run

# 组合构建 z8-extended + 外部未修改上游 NikonFirmwarePatch v0.5.2
# （3D LUT + NFP 用 --profile full --disable bird-af；Bird AF + NFP 用 --profile core-no-lut）
git clone https://github.com/XinmiaoZhao/NikonFirmwarePatch.git /tmp/NikonFirmwarePatch
python3 -B compat/nfp/packager.py --patch \
  /path/to/Z_8_0311.bin /tmp/Z_8_0471.bin \
  --profile full --disable bird-af \
  --with-nfp /tmp/NikonFirmwarePatch \
  --groups video-recording,log-colour,still-photo-tools,raw-precapture \
  --version 04.71 --tag p3

# 独立校验任意生成的或原厂 Nikon Z8 .bin 容器（CRC-16、外层 SHA-1、非 EG 模块哈希、版本号、build_id）
python3 -B compat/nfp/packager.py --verify /tmp/Z_8_0471.bin
```

> **关于 `About NFP`、NFP Log 保护与功能组选择：** 与上游 `NikonFirmwarePatch` 组合时，上游的 `About NFP` 设定菜单条目会被干净省略，以确保 Setup Menu 第 0 行（`Page 0x5D5`）由 `z8-extended` 独占；同时 `+118.75 KiB` 9-Bank 布局将 `.auto_hd_aux` 置于 `0x401E1000..0x401E2000`，确保 `0x40B0E000..0x40B10000` NFP Log 工作区保持 100% 零污染保护。`compat/nfp/relocate_nfp.py` 当前生成并审计完整的 4 组重定位组合（`video-recording`、`log-colour`、`still-photo-tools`、`raw-precapture`）。

---

## 4. 一键挂载到外部上游 NFP macOS 应用（非 Fork 模式）

若你本地已有通过上游仓库构建或下载的 `Z8 Patch Builder.app`，可通过 `--attach-nfp-app` 生成一个**独立的桥接副本**，全程不改动原版 `.app` 与上游 Git 仓库：

```bash
# Bird AF + NFP 用 --profile core-no-lut；3D LUT + NFP 用 --profile full --disable bird-af
bash compat/nfp/macos/build_macos_app.sh \
  --attach-nfp-app "/path/to/Z8 Patch Builder.app" \
  --upstream-nfp /path/to/NikonFirmwarePatch \
  --profile core-no-lut \
  --out /tmp/z8ext-bridged-app
```

也可直接在 **Z8 Extended Packager.app** 左下角展开 **Attach Bridge to Upstream NFP Mac App (Non-Fork)** 图形化完成上述操作。

工作原理：
1. 将原版 `Z8 Patch Builder.app` 复制为 `<out>/Z8 Patch Builder + z8-extended.app`（原应用完全不受影响）。
2. 将 `nfp_app_bridge.py` 与 `bridge_config.json` 写入 `Contents/Resources/z8_extended/`（位于 `toolkit/` 外部）。
3. 仅在副本中用轻量的 `GPL-3.0-only` 委托垫片替换 `Contents/Resources/toolkit/{patch.py,verify.py}`，并同步更新副本 `release-manifest.json` 中这两个条目的大小与 SHA-256，使应用启动自检 100% 通过。
4. 对本地副本执行 ad-hoc 重签名（`codesign --force --deep --sign -`）。
5. 构建时，`nfp_app_bridge.py` 将上游应用的 `patch.py` / `verify.py` 调用翻译为 `compat/nfp/packager.py` 与 `build.py`，构建日志流向 `stderr`，`stdout` 仅输出严格兼容的 JSON，并在新建输出目录中仅保留上游应用校验要求的 3 个文件（`Z_8_NNNN.bin`、`manifest.json`、`SHA256SUMS.txt`）。
