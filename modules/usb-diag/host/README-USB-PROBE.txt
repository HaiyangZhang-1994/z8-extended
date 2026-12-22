================================================================================
Nikon Z8 Pure-EL1 USB Debug, HIL & Diagnostics Toolkit (modules/usb-diag/host/)
Nikon Z8 纯 EL1 USB 调试、免拔卡刷机与诊断工具包
================================================================================

Safety Guarantees / 安全保证
  This branch enables the Pure-EL1 USB Debug & HIL engine (`usb-diag`) by
  default (disable cleanly via `python3 build.py --disable usb-diag`).
  Even in full USB Debug/HIL mode, the firmware strictly enforces:
    - Arbitrary raw RAM write (RTOS_MONITOR subop 3), AT translate (subop 1),
      Linux bridge, and RTOS shell/call are ALWAYS rejected.
    - Memory reads (0x95E1 subop 2 and 0x95E5 bulk read) are bounded strictly
      to valid DRAM (0x0A00000000..0x0A40000000) and ROM (0x40000000..0x50000000).
    - Virtual key/shutter holds enforce a hard <= 15.0 s hardware watchdog and
      abort immediately on any physical MENU or Playback button press.
    - Under SAFE.FLAG or No-Card Safe Bypass, all USB/HIL hooks stay dormant
      with 0 bytes allocated.

================================================================================
1. Host Tools / 主机工具清单
================================================================================
  - z8_ptp_link.py     : Cross-platform PTP transport (Windows native WPD COM
                         without driver replacement + macOS/Linux PyUSB/libusb)
  - z8_nf_probe.py     : Live telemetry probe (`info`, `snap`, `peek`, `selftest-ro`)
  - z8_hil_ctl.py      : Hands-free USB HIL & card-free firmware updater
                         (`ping`, `vkey`, `push`, `update-fw`, `verify-fw`, `clean-fw`)
  - scripts/z8_mac_usb_guard.sh : macOS `ptpcamerad` release & USB reconnect guard

================================================================================
2. Quick Commands / 常用命令
================================================================================
  Windows (native WPD, no Zadig needed):
    pip install comtypes
    python z8_nf_probe.py info
    python z8_nf_probe.py selftest-ro
    python z8_hil_ctl.py ping
    python z8_hil_ctl.py update-fw out/Z_8_0471.bin --auto-reboot

  macOS / Linux (PyUSB + libusb):
    # macOS: brew install libusb && pip3 install pyusb
    # Linux: sudo apt install libusb-1.0-0 && pip3 install pyusb
    bash scripts/z8_mac_usb_guard.sh prep
    python3 z8_nf_probe.py info
    python3 z8_nf_probe.py snap --out z8_snap.json
    python3 z8_hil_ctl.py ping
    python3 z8_hil_ctl.py push path/to/file.bin --dest FILE.BIN --dir FWEXT

See docs/usb-debug-and-diagnostics.md (and .zh-CN.md) for full documentation.
