================================================================================
Nikon Z8 无 Fenestra 纯净版 只读 USB 诊断工具 (TOOLS/)
Nikon Z8 Zero-Fenestra Read-Only USB Diagnostic Toolkit
================================================================================

安全保证 / Read-Only Safety Guarantee
  本固件（C 4.08 / v71r7r23-NoFenestra-WinLab）内置独立纯 EL1 只读 USB PTP
  诊断响应器，不包含 Fenestra Core、不包含 .wlm、不包含 Linux 桥、不包含 RTOS
  Shell，且在固件端强制拒绝所有内存写入（subop 3）、AT 翻译（subop 1）及
  MMIO/越界地址访问，仅允许只读读取有效 DRAM（0xA00000000..0xA40000000）与
  ROM（0x40000000..0x50000000）区间，在安全旁路模式下自动 0 字节休眠。

================================================================================
一、Windows 10 / 11 / WinLab 使用方式（推荐，免换驱动！）
================================================================================
使用系统原生 WPD MTP 扩展接口，无需 Zadig / WinUSB 替换驱动：

1. 安装 Python 3.10+ 后安装依赖（仅 1 个包）：
     pip install comtypes

2. 相机准备：
   - 刷入本包内的 Z_8_0408.bin（机身版本菜单显示 C 4.08）。
   - 插入含 FENESTRA/ 目录的存储卡（无需任何 .wlm 或启动标志文件）；
     在「设定菜单 → Z8 扩展设置 → 诊断与恢复默认」中可确认显示：
     固件: C 4.08 Pure EL1 +USB  /  USB:ON
   - 用 USB-C 线将 Z8 连接到 Windows 电脑并开机（确保未处于安全旁路）。

3. 常用命令（在 TOOLS 目录下执行）：
   - 握手并查看 Build ID、EL1 寄存器、Z8NfControlState 与根指针：
       python z8_nf_probe.py info

   - 验证只读安全边界（确认写入/Shell/Linux 桥/MMIO 全部被固件拒绝）：
       python z8_nf_probe.py selftest-ro

   - 抓取一次完整实时诊断快照（实况状态/徽标、回放、EVF/LCD Layer0、3D LUT、
     FilmSim、XM6、C64、Flight Ring 全部解码）：
       python z8_nf_probe.py snap --out z8_snap.json

   - 连续采样 10 次（每 1 秒一次，用于分析 EVF/LCD 取景帧率与实况预录）：
       python z8_nf_probe.py snap --count 10 --interval 1.0 --out z8_trace.json

   - 只读查看任意 DRAM/ROM 地址（例如查看 Z8NfControlState 112 字节）：
       python z8_nf_probe.py peek 0xA1171B090 112

4. 兼容现有 WinLab 脚本：
   - 本固件 FXP2 握手回报 firmware="C 3.11" / model="Nikon Z8" / capabilities=0x143，
     兼容 WinLab 现有的 ptp_client.py / ptp_wpd.py / z8_audio_probe.py 只读读取路径。
   - 注意：旧版 r17probe.py / livectl.py 的根指针基于 Fenestra 的 0xA032B50C8，
     在无 Fenestra 纯净版中已不存在；请直接使用本目录的 z8_nf_probe.py
     （自动读取纯净版 0xA1171B080 FxRegistry 与 0xA1171B090 Z8NfControlState）。

================================================================================
二、macOS / Linux 使用方式（PyUSB + libusb）
================================================================================
1. 安装依赖：
   - macOS:  brew install libusb && pip3 install pyusb
   - Linux:  sudo apt install libusb-1.0-0 && pip3 install pyusb

2. macOS 注意事项：
   - macOS 会由系统进程 ptpcamerad 占用 PTP 接口，连接 Z8 后如报接口占用，
     执行：killall ptpcamerad  后立即运行 python3 z8_nf_probe.py info。

3. 命令与 Windows 完全一致：
     python3 z8_nf_probe.py info
     python3 z8_nf_probe.py snap --count 5 --interval 1.0 --out z8_diag.json
     python3 z8_nf_probe.py selftest-ro
