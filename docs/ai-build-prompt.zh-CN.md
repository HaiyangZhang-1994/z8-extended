[English](ai-build-prompt.md) | **简体中文** · [返回 README](../README.zh-CN.md) · [完整功能与菜单手册](features-and-usage.zh-CN.md)

# 一句话发给 AI Agent 自动打包固件（`C 4.71` + 可选 NFP `v0.5.2`）

无需自己记 `clang` 参数、LLVM 路径或 NFP 重定位命令。把下面这一句话复制发给任意带终端执行能力的 AI 编程 Agent（**Claude Code**、**OpenAI Codex**、**Cursor**、**Antigravity** 等），把 `/path/to/Z_8_0311.bin` 换成你本机官方 `Z_8_0311.bin` 的实际路径，Agent 就会自动完成环境检查、编译、全量安全校验，并输出可直接刷机的 `Z_8_0471.bin`。

---

## 1. 直接复制：一句话打包 Prompt

### 方案 A：纯净版 `z8-extended` `C 4.71`（全套原生扩展，零 USB Hook）

```text
请严格按照 https://github.com/YCX81/z8-extended/blob/main/docs/ai-build-prompt.zh-CN.md 的步骤，使用我本机的尼康官方固件 /path/to/Z_8_0311.bin，为我的 Nikon Z8 编译并通过全套安全校验，生成纯净版 z8-extended C 4.71（04.71.p3，--profile full）的 Z_8_0471.bin，完成后把成品路径、SHA-256 和存储卡拷卡步骤告诉我。
```

### 方案 B：`z8-extended` `C 4.71` + 外部原版 `NikonFirmwarePatch v0.5.2` 合体版（推荐全功能）

```text
请严格按照 https://github.com/YCX81/z8-extended/blob/main/docs/ai-build-prompt.zh-CN.md 的步骤，使用我本机的尼康官方固件 /path/to/Z_8_0311.bin，拉取外部原版 XinmiaoZhao/NikonFirmwarePatch v0.5.2 并与 z8-extended C 4.71（04.71.p3，--profile full）自动重定位合体打包，跑完所有校验后生成 Z_8_0471.bin，并把成品路径、SHA-256 和存卡目录清单告诉我。
```

### 方案 C：高帧率 60 fps 精简版（移除 3D LUT：`--profile core-no-lut`）

```text
请严格按照 https://github.com/YCX81/z8-extended/blob/main/docs/ai-build-prompt.zh-CN.md 的步骤，使用我本机的官方固件 /path/to/Z_8_0311.bin，打包 z8-extended C 4.71（04.71.p3）的 --profile core-no-lut 版本（如需也可叠加外部原版 NikonFirmwarePatch v0.5.2），完整保留副路高清加速（Core 2 HD Sub-NPU 拍照与视频人像）、VIP 人脸优先、多行 ? 帮助、三风格光学 HDF、Zf 胶片颗粒、S&Q、实况照片、C64 槽位和 9:16 竖屏视频，仅移除 3D LUT 以保证 EVF/AF-C 稳帧 60 fps。
```

> [!TIP]
> **可选附加开关（直接加在那句话末尾即可）**：
> - 加一句 **“并开启 `--enable usb-diag`”**：仅当你明确需要只读 USB PTP 诊断（`0x95E0..0x95E3`）时开启；公开默认构建安装 **0 个 USB PTP ROM Hook**。
> - 加一句 **“跳过中文字库（`--skip-fontzh`）”**：若相机界面只用英文，可跳过 Stage 3 字体光栅化以加快编译。
> - 在 **macOS 14+** 上，也可以直接说 **“顺便通过 `compat/nfp/macos/build_macos_app.sh` 编译出 `Z8 Extended Packager.app` 图形打包器”**，之后即可直接拖放固件打包。

---

## 2. 给 AI Agent 的完整自动化执行指引

> **AI Agent 执行规范**：请端到端完整跑完以下每一步，严禁跳过任何安全校验门禁；严禁把官方 `.bin` 固件或产物提交到 Git；严禁修改外部上游 `NikonFirmwarePatch` 仓库内的任何文件；一旦原厂 SHA-256 校验、源码审计、主机 C 测试或成品校验出现任意报错，立即停止并向用户汇报。

### 第一步：克隆 `z8-extended` 并探测本机工具链

```bash
git clone https://github.com/YCX81/z8-extended.git
cd z8-extended

# 自动探测 Python 3、Clang 21、LLVM 工具链（ld.lld / llvm-nm / llvm-objcopy / llvm-objdump / llvm-readelf）、
# Python 构建依赖、macOS 系统中文字体以及容器兜底（docker / orb / limactl / podman / wsl）：
python3 -B compat/nfp/packager.py --probe-toolchain
```

按本机操作系统补齐缺失工具：

- **macOS（Apple Silicon / Intel 均可原生编译，无需 Linux 虚拟机）**：
  ```bash
  brew install llvm@21
  # 若本机已安装 Xcode 26（自带 Apple clang 21.0.0），安装 `brew install llvm` 提供 ld.lld 与 llvm-* 工具即可
  python3 -m pip install -r requirements.txt
  ```
- **Ubuntu / Debian Linux 或 WSL2**：
  ```bash
  # 安装 LLVM/Clang 21 + lld-21（可通过 apt.llvm.org llvm.sh 21 或发行版仓库）以及 Python 依赖
  python3 -m pip install -r requirements.txt
  ```
- **容器兜底（若宿主机不便装 LLVM 21）**：
  若 `packager.py --probe-toolchain` 检测到 `docker`、`orb`（OrbStack）、`limactl` 或 `podman`，可在挂载工作目录的 Ubuntu 24.04 容器中安装 LLVM 21 与 `requirements.txt` 执行编译。

重新运行 `python3 -B compat/nfp/packager.py --probe-toolchain`，确认 `clang 21`、`ld.lld`、`llvm-nm`、`llvm-objcopy`、`llvm-objdump`、`llvm-readelf`、`keystone`、`capstone`、`PIL`（未跳过中文字库时）全部就绪。

---

### 第二步：准备并严格校验尼康官方 Z8 `C 3.11` 固件（`Z_8_0311.bin`）

严禁使用未经哈希校验的固件，也严禁使用非 **`C 3.11`** 版本的官方包。

若用户尚未下载 `Z_8_0311.bin`，请优先从尼康官网下载；如官网已下架旧版，官方 CDN 存档链接如下：

```text
https://web.archive.org/web/20260921081340id_/https://download.nikonimglib.com/archive8/wP5Vr003qbpC07ibhJ666rmRfF47/Z_8_0311.bin
```

执行原厂固件验真：

```bash
python3 -B compat/nfp/packager.py --check-stock /path/to/Z_8_0311.bin
```

必须 100% 精确匹配以下基准（任意一项不符立即中止）：
- **外层固件包体积**：`99,051,117` 字节
- **外层固件包 SHA-256**：`d67413c2ede6b9ce8887175f20700bd9fbad2a973a4820968c45503d15d80d96`
- **内层 `MAIN` 体积**：`81,807,709` 字节
- **内层 `MAIN` SHA-256**：`2b43a31c9de838f84b12416de4348a7004e65be07f853ec56ec2b10f3a8e3853`

---

### 第三步：运行编译前源码安全审计与主机 C 测试套件

```bash
python3 -B verify.py --audit-source
python3 -B -m unittest discover -s tests -v
bash tests/run_host_c_tests.sh
```

所有检查必须保持 **0 违规、0 失败**。

---

### 第四步（可选）：拉取外部未修改原版 `NikonFirmwarePatch v0.5.2`

仅在用户要求叠加 NFP（`--with-nfp`）时执行。务必克隆到 `z8-extended` 目录**外部**，且不要修改其中的任何文件：

```bash
git clone https://github.com/XinmiaoZhao/NikonFirmwarePatch.git /tmp/NikonFirmwarePatch
git -C /tmp/NikonFirmwarePatch log -1 --oneline
```

检查合体功能目录与 ROM Bank 排布计划（确认 `+118.75 KiB` 9-Bank `reserve_*` 扩容全段 0 碰撞、所有重定位段严格低于 `0x40B50000`、`.fp_f2_menu` 位于 `0x40B6B000..0x40B70000`、`.auto_hd_aux` 迁至 `0x401E1000..0x401E2000` 使 `0x40B0E000..0x40B10000` NFP Log 工作区保持 100% 零污染保护、自动剔除 `About NFP` 以完整保留设定菜单第 0 行 `Z8 扩展设置`）：

```bash
python3 -B compat/nfp/packager.py --list --with-nfp /tmp/NikonFirmwarePatch
# 保留 3D LUT + 完整 NFP（禁用被 NFP v0.5.2 占用独立 Bank 的 bird-af）：
python3 -B build.py --plan --profile full --disable bird-af --with-nfp /tmp/NikonFirmwarePatch
# 或保留 Bird AF + 完整 NFP（将 bird-af 折入释放的 LUT Bank）：
python3 -B build.py --plan --profile core-no-lut --with-nfp /tmp/NikonFirmwarePatch
```

---

### 第五步：编译生成 `Z_8_0471.bin`（`C 4.71`，Tag `p3`）

根据用户要求的配置（`full` 或 `core-no-lut`、纯净版或 `--with-nfp`、是否附加 `--enable usb-diag` / `--skip-fontzh`）执行打包。`build.py` 与 NFP 兼容打包器 `compat/nfp/packager.py` 共享同一套 Stage 0–3 编译与防砖门禁管线。

#### 先执行 Dry-Run 方案预检（推荐）

```bash
python3 -B compat/nfp/packager.py --patch \
  --stock /path/to/Z_8_0311.bin \
  --output /tmp/z8-out/Z_8_0471.bin \
  --profile full \
  --version 04.71 --tag p3 \
  --dry-run
```

#### 构建方案 1：纯净版 `z8-extended`（`full` 或 `core-no-lut`）

```bash
python3 -B compat/nfp/packager.py --patch \
  --stock /path/to/Z_8_0311.bin \
  --output /tmp/z8-out/Z_8_0471.bin \
  --profile full \
  --version 04.71 --tag p3
```

*（高帧率无 3D LUT 版把 `--profile full` 改为 `--profile core-no-lut`；仅当用户明确要求只读 USB 诊断时再追加 `--enable usb-diag`；英文界面无需中文字库可追加 `--skip-fontzh`。）*

#### 构建方案 2：`z8-extended` + 外部原版 NFP `v0.5.2` 合体版

上游 NFP `v0.5.2` 占用 `bird-af` 的 4 个独立 Bank（`0x408C0000` / `0x40974000` / `0x40A20000` / `0x40A30000`）。组合 `--with-nfp` 时请二选一：**3D LUT + 完整 NFP**（`--profile full --disable bird-af`）或 **Bird AF + 完整 NFP**（`--profile core-no-lut` / `--profile bird-only` / `--profile full --disable lut-3d`，自动将 `bird-af` 折入释放的 LUT Bank）：

```bash
# 方案 2a：3D LUT + 完整 NFP v0.5.2（不含 bird-af）
python3 -B compat/nfp/packager.py --patch \
  --stock /path/to/Z_8_0311.bin \
  --output /tmp/z8-out/Z_8_0471.bin \
  --profile full --disable bird-af \
  --with-nfp /tmp/NikonFirmwarePatch \
  --groups video-recording,log-colour,still-photo-tools,raw-precapture \
  --version 04.71 --tag p3

# 方案 2b：Bird AF + 完整 NFP v0.5.2（无 lut-3d；自动将 bird-af 折入释放的 LUT Bank）
python3 -B compat/nfp/packager.py --patch \
  --stock /path/to/Z_8_0311.bin \
  --output /tmp/z8-out/Z_8_0471.bin \
  --profile core-no-lut \
  --with-nfp /tmp/NikonFirmwarePatch \
  --groups video-recording,log-colour,still-photo-tools,raw-precapture \
  --version 04.71 --tag p3
```

*（如果希望严格输出与 NFP App 一致的 3 文件目录结构 `Z_8_0471.bin` + `manifest.json` + `SHA256SUMS.txt`，可将 `--output` 指向新目录并追加 `--nfp-clean-dir`。）*

#### 可选方式：macOS 14+ 原生图形打包器（`Z8 Extended Packager.app`）

若用户需要 macOS 图形界面或把外部原版 `Z8 Patch Builder.app` 桥接到 `z8-extended`，详见 [`compat/nfp/macos/README.zh-CN.md`](../compat/nfp/macos/README.zh-CN.md)：

```bash
# 编译并打开原创 SwiftUI 图形打包器 Z8 Extended Packager.app
bash compat/nfp/macos/build_macos_app.sh
open "out/macos/Z8 Extended Packager.app"

# 或对已有的外部原版 Z8 Patch Builder.app 生成非 Fork 桥接副本
# （Bird AF + NFP 选 --profile core-no-lut；3D LUT + NFP 选 --profile full --disable bird-af）
bash compat/nfp/macos/build_macos_app.sh \
  --attach-nfp-app "/path/to/Z8 Patch Builder.app" \
  --upstream-nfp /tmp/NikonFirmwarePatch \
  --profile core-no-lut \
  --out /tmp/z8ext-bridged-app
```

---

### 第六步：成品固件包强制验真（不可跳过）

在把成品交给用户前，必须运行 `packager.py --verify`（内部调用 `verify.py --check-package`）并通过全部检查：

```bash
python3 -B compat/nfp/packager.py --verify /tmp/z8-out/Z_8_0471.bin
shasum -a 256 /tmp/z8-out/Z_8_0471.bin
```

必须逐项确认通过：
- 外层固件包体积精确为 **`99,051,117` 字节**。
- 内层 `MAIN` 体积精确为 **`81,807,709` 字节**。
- 外层 SHA-1、内层全部 CRC-16、全部非 `MAIN` 分区（与原厂逐字节一致）、机型标识（`Z 8`）及版本标记（`04.71.p3`）全部通过。
- 构建日志确认 `z8-extended` 全部 ROM Bank（含 `+118.75 KiB` 9-Bank `reserve_*` 扩容与 6 张共享语言表）**0 字节碰撞**、双模式物理地址别名 **0 碰撞**（`.ai_ext` 严格 `< 0x4097F000`）、**`0x40B0E000..0x40B10000` NFP Log 工作区 100% 零污染保护**（`.auto_hd_aux` 位于 `0x401E1000..0x401E2000`），且默认公开构建包含 **0 个 USB PTP ROM Hook**（除非用户主动开启 `--enable usb-diag`）。

---

### 第七步：向用户交付成品与存卡清单

向用户汇报时，请一并附上：
1. 成品路径、字节大小（`99,051,117`）和 `SHA-256` 哈希值。
2. 本次配置摘要（`full` / `core-no-lut`、纯净版 / `+NFP v0.5.2`、`usb-diag` 开/关状态）。
3. 实机刷机与存卡 checklist：
   - 将 `Z_8_0471.bin` 拷到机内格式化过的 CFexpress Type B 或 SD 卡**根目录**，电量 ≥ 70% 时进入 **设定菜单 → 固件版本** 完成更新，重启后**立即删除卡根 `Z_8_0471.bin`**。
   - 在卡根目录新建一个**空文件夹 `FWEXT/`** 即可激活全部 Pure-EL1 扩展。
   - *（可选 — 副路高清加速与 VIP 人脸优先模型）* 副路高清加速在 **设定菜单 → Z8 扩展设置 → AI 对焦优化** 中默认开启为 **`开启 (自动联动)`**（第 8 行 `副路高清加速`：`开启 (自动联动)` / `仅人像` / `自动 480 高清` / `关闭`）。在全部 91 项扩展菜单中按机身 `?` 键（`Page 0x7`）即可查看 4 语言（`EN/zh-CN/zh-TW/JA`）自动换行帮助说明。从 [`YCX81/expeed7-models`](https://github.com/YCX81/expeed7-models) 下载所需模型并按运行时文件名放入 `FWEXT/`：
     - **`FWEXT/M1U480.BIN`** — Core 2 `自动 480 高清` 全画面检测模型（拍照模式，30 Hz 全画幅高清）
     - **`FWEXT/FACE_C2.BIN`** — Core 2 远距/小脸/RC1/交错局部高清放大模型（拍照与视频人像；视频模式 24 Hz 自动适配 `16:9` 黑边与 Open Gate `3:2` 对齐）
     - **`FWEXT/BODYNP.BIN`** — 人体 ReID 连续性追踪模型（拍照与视频人像）
     - **`FWEXT/BIRDFIND.BIN`** + **`FWEXT/BIRDEXAM.BIN`** — `modules/bird-af` 的主路与副路网络（照片鸟类），须成对放置
     - **`FWEXT/FACENP.BIN`**（`FACENP_V3_PCS16`）、**`FWEXT/FACEA1A.BIN`**（`FACEMDL_A1A`）、**`FWEXT/LAND5.BIN`**（`LAND5MDL`） — VIP 人脸优先三层双模型校验（支持 `Z8FaceVault` 零重录自动特征迁移及相册照片选脸修复；完整模型说明见 [完整功能与菜单手册](features-and-usage.zh-CN.md#5-ai-对焦策略75-精简菜单rg45-跨核守卫hook-b1cvt1-与-expeed-7-模型)）
   - *（可选 — 3D LUT / 自定义颗粒覆盖）* 胶片颗粒已由固件内置洁净室算法直接提供、免外置文件开箱即用；按需可将 `.cube` LUT 放入 `FWEXT/LUTS/<分类名>/`，或放入自定义 `27,588` 字节 `ZFG1` 文件 `FWEXT/ZF_GRAIN.BIN` 覆盖默认颗粒。
   - **安全旁路**：无 `FWEXT/` 目录或在卡根 / `FWEXT/` 内放入空文件 `SAFE.FLAG`，开机即进入 0 字节安全旁路（等同原厂）。
   - **合体版回退原厂必读**：若打包了 `--with-nfp` 并使用过 `4:3 / 2.39:1 / 65:24` 裁切画幅，日后如需刷回官方 `Z_8_0311.bin`，务必先在 **照片拍摄菜单 → 选择影像区域** 切回 **`FX`**！
