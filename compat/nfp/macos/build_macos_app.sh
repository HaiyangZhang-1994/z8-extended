#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Build Z8 Extended Packager.app natively on macOS (14+) with zero repo pollution,
# OR attach the non-fork z8-extended bridge onto a copy of an upstream NFP macOS App.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
PKG_DIR="$SCRIPT_DIR/Z8ExtendedPackager"
BRIDGE_PY="$SCRIPT_DIR/nfp_app_bridge.py"

OUT_DIR="$REPO_ROOT/out/macos"
CONFIG="release"
SIGN_ADHOC=1
EMBED_REPO_PATH=1

ATTACH_NFP_APP=""
UPSTREAM_NFP=""
BRIDGE_PROFILE="full"
BRIDGE_ENABLE=()
BRIDGE_DISABLE=()
BRIDGE_SKIP_FONTZH=0
BRIDGE_ALLOW_SUPERSET=0
BRIDGE_FORCE=0

usage() {
  cat <<'EOF'
Usage:
  bash compat/nfp/macos/build_macos_app.sh [options]

Build standalone Z8 Extended Packager.app:
  --out <dir>                 Output directory (default: <repo>/out/macos)
  --config <release|debug>    Swift build configuration (default: release)
  --no-sign                   Skip ad-hoc codesign
  --no-embed-repo-path        Do not embed local repo path into generated Info.plist

Attach non-fork bridge to an external upstream NikonFirmwarePatch macOS App:
  --attach-nfp-app <App.app>  Create a bridged COPY of upstream Z8 Patch Builder.app
  --upstream-nfp <dir>        Path to unmodified upstream NikonFirmwarePatch checkout
  --profile <full|core-no-lut>
  --enable <module>           Optional module to enable (e.g. usb-diag; repeatable)
  --disable <module>          Optional module to disable (e.g. lut-3d; repeatable)
  --skip-fontzh               Skip Stage 3 CJK font overlay
  --allow-nfp-superset        Compose audited 4-group NFP bundle on subset selection
  --force                     Overwrite existing bridged app copy in --out
  -h, --help                  Show this help
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --out)
      OUT_DIR="$2"; shift 2 ;;
    --config)
      CONFIG="$2"; shift 2 ;;
    --no-sign)
      SIGN_ADHOC=0; shift ;;
    --no-embed-repo-path)
      EMBED_REPO_PATH=0; shift ;;
    --attach-nfp-app)
      ATTACH_NFP_APP="$2"; shift 2 ;;
    --upstream-nfp)
      UPSTREAM_NFP="$2"; shift 2 ;;
    --profile)
      BRIDGE_PROFILE="$2"; shift 2 ;;
    --enable)
      BRIDGE_ENABLE+=("$2"); shift 2 ;;
    --disable)
      BRIDGE_DISABLE+=("$2"); shift 2 ;;
    --skip-fontzh)
      BRIDGE_SKIP_FONTZH=1; shift ;;
    --allow-nfp-superset)
      BRIDGE_ALLOW_SUPERSET=1; shift ;;
    --force)
      BRIDGE_FORCE=1; shift ;;
    -h|--help)
      usage; exit 0 ;;
    *)
      echo "ERROR: Unknown option: $1" >&2
      usage >&2
      exit 1 ;;
  esac
done

# Mode 1: Non-fork attach to an external upstream NFP macOS App copy
if [[ -n "$ATTACH_NFP_APP" ]]; then
  PY_BIN="$(command -v python3)"
  CMD=(
    "$PY_BIN" -B "$BRIDGE_PY"
    --attach-nfp-app "$ATTACH_NFP_APP"
    --out "$OUT_DIR"
    --z8-extended-root "$REPO_ROOT"
    --profile "$BRIDGE_PROFILE"
  )
  if [[ -n "$UPSTREAM_NFP" ]]; then
    CMD+=(--upstream-nfp "$UPSTREAM_NFP")
  fi
  for m in "${BRIDGE_ENABLE[@]+"${BRIDGE_ENABLE[@]}"}"; do
    CMD+=(--enable "$m")
  done
  for m in "${BRIDGE_DISABLE[@]+"${BRIDGE_DISABLE[@]}"}"; do
    CMD+=(--disable "$m")
  done
  if [[ "$BRIDGE_SKIP_FONTZH" -eq 1 ]]; then
    CMD+=(--skip-fontzh)
  fi
  if [[ "$BRIDGE_ALLOW_SUPERSET" -eq 1 ]]; then
    CMD+=(--allow-nfp-superset)
  fi
  if [[ "$SIGN_ADHOC" -eq 0 ]]; then
    CMD+=(--no-sign)
  fi
  if [[ "$BRIDGE_FORCE" -eq 1 ]]; then
    CMD+=(--force)
  fi
  exec "${CMD[@]}"
fi

# Mode 2: Build standalone native SwiftUI Z8 Extended Packager.app
if [[ "$(uname -s)" != "Darwin" ]]; then
  echo "ERROR: Building Z8 Extended Packager.app requires macOS (Darwin) with Swift 5.10+ / Xcode." >&2
  exit 1
fi
if ! command -v swift >/dev/null 2>&1; then
  echo "ERROR: swift toolchain not found. Install Xcode or Command Line Tools." >&2
  exit 1
fi
if [[ "$CONFIG" != "release" && "$CONFIG" != "debug" ]]; then
  echo "ERROR: --config must be 'release' or 'debug' (got: $CONFIG)" >&2
  exit 1
fi

SCRATCH_DIR="$(mktemp -d -t z8ext-swift-build.XXXXXX)"
cleanup() {
  rm -rf "$SCRATCH_DIR"
}
trap cleanup EXIT

echo "=== Building Z8ExtendedPackager ($CONFIG) in temporary scratch dir ==="
swift build \
  -c "$CONFIG" \
  --package-path "$PKG_DIR" \
  --scratch-path "$SCRATCH_DIR"

BIN_DIR="$(swift build -c "$CONFIG" --package-path "$PKG_DIR" --scratch-path "$SCRATCH_DIR" --show-bin-path)"
EXECUTABLE="$BIN_DIR/Z8ExtendedPackager"
if [[ ! -x "$EXECUTABLE" ]]; then
  echo "ERROR: Compiled binary not found at $EXECUTABLE" >&2
  exit 1
fi

mkdir -p "$OUT_DIR"
APP_NAME="Z8 Extended Packager"
APP_BUNDLE="$OUT_DIR/${APP_NAME}.app"
CONTENTS="$APP_BUNDLE/Contents"
rm -rf "$APP_BUNDLE"
mkdir -p "$CONTENTS/MacOS" "$CONTENTS/Resources"

cp "$EXECUTABLE" "$CONTENTS/MacOS/Z8ExtendedPackager"
chmod +x "$CONTENTS/MacOS/Z8ExtendedPackager"
printf 'APPL????' > "$CONTENTS/PkgInfo"

REPO_PLIST_ENTRY=""
if [[ "$EMBED_REPO_PATH" -eq 1 ]]; then
  REPO_PLIST_ENTRY="  <key>Z8ExtendedRepoPath</key>
  <string>${REPO_ROOT}</string>"
fi

cat > "$CONTENTS/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleDevelopmentRegion</key>
  <string>en</string>
  <key>CFBundleDisplayName</key>
  <string>${APP_NAME}</string>
  <key>CFBundleExecutable</key>
  <string>Z8ExtendedPackager</string>
  <key>CFBundleIdentifier</key>
  <string>io.github.z8extended.packager</string>
  <key>CFBundleInfoDictionaryVersion</key>
  <string>6.0</string>
  <key>CFBundleName</key>
  <string>${APP_NAME}</string>
  <key>CFBundlePackageType</key>
  <string>APPL</string>
  <key>CFBundleShortVersionString</key>
  <string>1.1.0</string>
  <key>CFBundleVersion</key>
  <string>2</string>
  <key>LSApplicationCategoryType</key>
  <string>public.app-category.photography</string>
  <key>LSMinimumSystemVersion</key>
  <string>14.0</string>
  <key>NSHighResolutionCapable</key>
  <true/>
  <key>NSSupportsAutomaticTermination</key>
  <false/>
${REPO_PLIST_ENTRY}
</dict>
</plist>
EOF

if [[ "$SIGN_ADHOC" -eq 1 ]] && command -v codesign >/dev/null 2>&1; then
  echo "=== Ad-hoc signing ${APP_BUNDLE} ==="
  codesign --force --sign - --timestamp=none "$APP_BUNDLE"
  codesign --verify --strict --verbose=2 "$APP_BUNDLE"
fi

echo "=== Running headless --self-test on built app bundle ==="
"$CONTENTS/MacOS/Z8ExtendedPackager" --self-test

echo "=== Built cleanly: ${APP_BUNDLE} ==="
