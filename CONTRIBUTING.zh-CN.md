# `z8-extended` 贡献指南

[English](CONTRIBUTING.md) | **简体中文**

感谢你为 `z8-extended` 贡献代码或适配方案！由于本仓库直接面向实机固件，内部包含紧密排布的 ROM Bank、共享 Hook 链以及硬件物理写别名约束，在动手或提交 PR 前请先花两分钟阅读以下约定，可以大幅减少不必要的返工。

---

## 1. 改固件代码前先对齐地址（避免撞区）

如果你的改动涉及以下任意一项，建议先提 **GitHub Issue** 或 **Draft PR** 沟通确认，避免撞上正在开发或保留的区域：

- 新增或调整任意 **ROM Bank** 区间
- 新增或挂载任意 **ROM Hook 位点**
- 新增固定 **DRAM 共享区 / 跨核邮箱 / NVM** 地址
- 新增或占用原生 **菜单页、菜单行或自定义按键（`f2` / `g1` / `g2`）**

当前完整的 ROM Bank 分布见 [docs/architecture.md](docs/architecture.md) 与 [modules/registry.json](modules/registry.json)。

---

## 2. 选择正确的集成方式

- **原生纯源码模块（`modules/<name>/`）**
  - 适用于纯源码（C/ASM）编写的功能模块，直接由 `core/pipeline/builder.py` 编入固件。
  - 若为可选模块，请提供零开销空桩（参考 `modules/lut-3d/stub/` 与 `modules/usb-diag/stub/`），并在 `modules/registry.json` 中登记。
- **外部第三方兼容适配（`compat/<name>/`）**
  - 对接外部固件补丁或独立开源项目时，请遵循 `compat/nfp/` 的 **非 Fork 外部动态重定位器** 模式（例如 `--with-<name> /path/to/upstream`）。
  - **不要**把预编译二进制、上游转储文件或编码后的大体积二进制 diff（例如包在 `.json` 里的 zlib/base64 补丁）直接提交进本仓库。

---

## 3. 不可妥协的安全与仓库红线

1. **ROM Bank 登记与物理写别名双模门禁（`ALIAS_DELTA = 0x9CF600000`）**
   - 所有自定义 ROM Bank 必须登记在 `modules/registry.json` 中，并在 `core/pipeline/builder.py` 构建流程内完成链接（不要用绕过门禁的 post-build 外部覆写），确保全部纳入 `scan_physical_aliases_dual()` 扫描。
   - 严禁触碰以下禁区：
     - `.ai_ext` 必须严格 **`< 0x4097F000`**（避让 NFP 可写状态页别名 `0x0A0FF7F000`）。
     - **`0x40A06000..0x40A10000`** 为永久退役清零禁区（与 `movie_hook.c` 可写工作区 `0xA10006000` 物理别名重合）。
     - **`0x40B0E000..0x40B10000`** 为 NFP Log 录制工作区 100% 清零保护区。
2. **禁止硬编码跨模块地址与单版本静态 preimage**
   - 禁止写死其他模块编译后的函数地址或某个特定构建的静态 preimage；共享 Hook 必须在构建期动态解码并串联。
   - 必须兼顾全部构建矩阵：**`--profile full`**、**`--profile core-no-lut`** 以及 **`--with-nfp`**（注意 `share_tables.py` 与多语言表重定位在纯版和 NFP 版下的差异）。
3. **0 字节安全旁路与默认零 USB 写/HIL 钩子**
   - 运行时扩展须遵循 `FWEXT/`（及兼容旧目录 `FENESTRA/`）与 **`SAFE.FLAG`** 的 0 字节安全旁路语义，旁路时保持 100% 原厂行为。
   - 默认公开构建必须保持 **0 个 USB PTP 写/HIL 钩子**；只读 USB 诊断仅在显式开启 `--enable usb-diag` 时链接。
4. **协议与洁净室边界（`GPL-3.0-only`）**
   - 所有源码文件（`.c` / `.h` / `.S` / `.py` / `.sh` / `.swift`）头部必须包含 `SPDX-License-Identifier: GPL-3.0-only`。
   - 严禁提交尼康原厂固件（`.bin` / `.main`）、密钥、神经网络权重（独立托管于 [`YCX81/expeed7-models`](https://github.com/YCX81/expeed7-models)）、个人绝对路径或凭据。
5. **统一 LF 换行与精简 Diff**
   - 所有文本文件必须使用 **LF（`\n`）** 换行（`verify.py` 会直接拦截 CRLF）。
   - 保持 PR 改动聚焦；若涉及用户可见功能或菜单变更，请同步更新 `README.md` / `README.zh-CN.md` 或 `docs/features-and-usage*.md`。

---

## 4. 提交 PR 前的验证清单

### 必跑离线门禁（与 GitHub Actions CI 一致）

所有 PR 均须在无需原厂固件的离线环境下跑通以下命令：

```bash
python3 -B verify.py --audit-source
python3 -B build.py --check-paths --profile full
python3 -B build.py --check-paths --profile core-no-lut
python3 -B -m unittest discover -s tests -v
bash tests/run_host_c_tests.sh
```

建议为新增逻辑或 Bug 修复补充对应的 Python 单测（`tests/test_*.py`）或 Host C11 ASan/UBSan/TSan 回归测试（接入 `tests/run_host_c_tests.sh`）。

### 固件 / Hook 改动的进阶验证

如涉及固件代码、ROM 布局或构建管线改动，请在 PR 模板中如实勾选并说明当前验证进度：

- **完整实编与包体校验**：使用自备官方 `Z_8_0311.bin` 构建并通过 `python3 -B verify.py --check-package <output.bin>`（覆盖 `full`、`core-no-lut` 及适用的 `--with-nfp`）。
- **QEMU 11.1.1 仿真验证**：基于 [`YCX81/z8-qemu`](https://github.com/YCX81/z8-qemu) 验证无卡、有卡、重启与 `SAFE.FLAG` 旁路启动。
- **Nikon Z8 真机共存回归**：说明实机已验证场景（重点关注与 `ai-af`、`face-priority`、`live-photo`、`filmsim-hdf` 及 `NFP` 的交互）。若暂不具备某项真机测试条件，请在 PR 中直接注明，QEMU 门禁通过后我也可以协助进行真机共存验证。
