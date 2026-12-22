#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 YCX81 (z8-usb-debug)
#
# macOS USB guard & accessory-policy helper for Nikon Z8 hands-free USB workflows.
#
# Usage:
#   z8_mac_usb_guard.sh prep                 # Release PTPCamera daemons & verify Z8 visibility
#   z8_mac_usb_guard.sh wait-usb [timeout_s] # Wait for Z8 reconnect; detect accessory dialog block
#   z8_mac_usb_guard.sh open-usb-policy      # Open System Settings -> Privacy & Security
#   z8_mac_usb_guard.sh keep-awake <cmd...>  # Run command under caffeinate -di

set -euo pipefail

PY="${PYTHON:-python3}"

kill_ptp_daemons() {
  killall -9 PTPCamera ptpcamerad 2>/dev/null || true
}

ioreg_sees_z8() {
  ioreg -p IOUSB -l -w 0 2>/dev/null | grep -qiE '"USB Product Name" = "Z 8"|"idVendor" = 1200'
}

pyusb_probe_z8() {
  "$PY" - <<'PY' 2>/dev/null
import sys
try:
    import usb.core
except Exception as e:
    print(f"ERR:pyusb_import:{e}")
    sys.exit(2)
devs = list(usb.core.find(find_all=True, idVendor=0x04B0))
if not devs:
    print("NO_DEVICE")
    sys.exit(1)
d = devs[0]
bcd = getattr(d, "bcdDevice", 0)
pid = getattr(d, "idProduct", 0)
try:
    prod = d.product or "Nikon"
except Exception:
    prod = "Nikon"
print(f"OK:{prod}:pid=0x{pid:04x}:bcdDevice=0x{bcd:04x}")
sys.exit(0)
PY
}

cmd_prep() {
  kill_ptp_daemons
  local res rc=0
  res="$(pyusb_probe_z8)" || rc=$?
  if [[ "$rc" -eq 0 ]]; then
    echo "[Z8-USB-GUARD] READY: $res"
    return 0
  fi
  if ioreg_sees_z8; then
    echo "[Z8-USB-GUARD] BLOCKED: Z8 is on USB bus (ioreg), but pyusb cannot open it ($res)." >&2
    echo "[Z8-USB-GUARD] Likely waiting for macOS 'Allow accessory to connect?' prompt." >&2
    echo "[Z8-USB-GUARD] Fix once: System Settings -> Privacy & Security -> Allow accessories to connect -> Always." >&2
    echo "[Z8-USB-GUARD] Run: $0 open-usb-policy" >&2
    return 3
  fi
  echo "[Z8-USB-GUARD] NOT_FOUND: Nikon Z8 not enumerated on USB bus." >&2
  return 1
}

cmd_wait_usb() {
  local timeout_s="${1:-300}"
  local start_ts now_ts elapsed res rc warned=0
  start_ts="$(date +%s)"
  echo "[Z8-USB-GUARD] Waiting up to ${timeout_s}s for Nikon Z8 USB reconnect..."
  while true; do
    kill_ptp_daemons
    rc=0
    res="$(pyusb_probe_z8)" || rc=$?
    if [[ "$rc" -eq 0 ]]; then
      echo "[Z8-USB-GUARD] RECONNECTED: $res"
      return 0
    fi
    if ioreg_sees_z8 && [[ "$warned" -eq 0 ]]; then
      echo "[Z8-USB-GUARD] WARNING: Z8 appeared on USB bus but pyusb cannot open it — check macOS accessory dialog!" >&2
      warned=1
    fi
    now_ts="$(date +%s)"
    elapsed=$(( now_ts - start_ts ))
    if (( elapsed >= timeout_s )); then
      echo "[Z8-USB-GUARD] TIMEOUT after ${elapsed}s (last probe: $res)." >&2
      return 1
    fi
    sleep 2
  done
}

cmd_open_usb_policy() {
  echo "[Z8-USB-GUARD] Opening macOS Privacy & Security settings..."
  echo "  -> Scroll to 'Allow accessories to connect' and set to 'Always'."
  open "x-apple.systempreferences:com.apple.settings.PrivacySecurity.extension"
}

cmd_keep_awake() {
  if [[ $# -lt 1 ]]; then
    echo "Usage: $0 keep-awake <command...>" >&2
    exit 2
  fi
  exec caffeinate -di -- "$@"
}

case "${1:-}" in
  prep) cmd_prep ;;
  wait-usb) shift; cmd_wait_usb "${1:-300}" ;;
  open-usb-policy) cmd_open_usb_policy ;;
  keep-awake) shift; cmd_keep_awake "$@" ;;
  *)
    cat <<'EOF' >&2
Usage:
  z8_mac_usb_guard.sh prep
  z8_mac_usb_guard.sh wait-usb [timeout_s]
  z8_mac_usb_guard.sh open-usb-policy
  z8_mac_usb_guard.sh keep-awake <command...>
EOF
    exit 2
    ;;
esac
