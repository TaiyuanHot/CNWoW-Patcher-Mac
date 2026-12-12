#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$ROOT/build"
APP="${CNWOW_DMG_APP:-$BUILD/CN-WoW Patcher.app}"
HDIUTIL="${CNWOW_HDIUTIL:-hdiutil}"

if [ ! -d "$APP" ]; then
    echo "error: $APP not found; run ./scripts/build_app.sh first" >&2
    exit 1
fi

codesign --verify --deep --strict "$APP"

APP_VER="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$APP/Contents/Info.plist")"
APP_BUILD="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$APP/Contents/Info.plist" 2>/dev/null || true)"
if [ -z "$APP_VER" ]; then
    echo "error: failed to read CFBundleShortVersionString from $APP" >&2
    exit 1
fi

case "$APP_VER" in
    *-*)
        if [ -n "$APP_BUILD" ]; then
            DEFAULT_DMG="$BUILD/CN-WoW-Patcher-Mac-${APP_VER}-b${APP_BUILD}-arm64.dmg"
        else
            DEFAULT_DMG="$BUILD/CN-WoW-Patcher-Mac-${APP_VER}-arm64.dmg"
        fi
        ;;
    *)
        DEFAULT_DMG="$BUILD/CN-WoW-Patcher-Mac-${APP_VER}-arm64.dmg"
        ;;
esac
OUT_DMG="${1:-$DEFAULT_DMG}"
OUT_DIR="$(dirname "$OUT_DMG")"
mkdir -p "$OUT_DIR"

# R30 (C40): Create & verify in a same-filesystem temp file so failures never clobber an existing DMG!
STAGE="$(mktemp -d "${TMPDIR:-/tmp}/cnwow-dmg-stage.XXXXXX")"
TMP_DMG="${OUT_DIR}/.$(basename "$OUT_DMG").tmp.$$.dmg"
trap 'rm -rf "$STAGE" "$TMP_DMG"' EXIT

echo "[1/3] Staging CN-WoW Patcher ${APP_VER} for DMG..."
ditto "$APP" "$STAGE/CN-WoW Patcher.app"
xattr -cr "$STAGE/CN-WoW Patcher.app" 2>/dev/null || true
ln -s /Applications "$STAGE/Applications"

cat > "$STAGE/安装说明.txt" << EOF
CN-WoW Patcher for macOS (${APP_VER}) 安装说明
==================================================

1. 拖拽安装
   将「CN-WoW Patcher.app」拖入右侧「Applications（应用程序）」文件夹即可完成安装。

2. 若首次打开提示“已损坏”或“无法验证开发者”
   本工具为开源自签名构建，未向 Apple 付费公证。打开「终端」执行：
   xattr -cr "/Applications/CN-WoW Patcher.app"
   然后重新双击打开即可。

3. 首次使用前提（仅需配置一次）
   - 架构要求：Apple Silicon（M 系列芯片），macOS 14.0 及以上
   - SIP 调试放行：关机后长按电源键进入恢复模式 -> 实用工具 -> 终端，执行：
       csrutil enable --without debug
     重启后即可生效（仅放行调试附加权限，其余 SIP 保护保持开启；软件内亦提供一键复制引导与还原命令）。

4. 使用方式与安全说明
   - 打开软件后点击「安装后台服务」（输入一次管理员密码），后续开机自动静默待命。
   - 纯内存生效，不修改任何暴雪游戏文件。
   - 若游戏安装在外置硬盘并提示权限受限，点击软件内「打开权限设置」与「在 Finder 定位后台」，
     将后台程序拖入「完全磁盘访问权限」列表勾选即可。
EOF

echo "[2/3] Creating compressed UDZO disk image..."
rm -f "$TMP_DMG"
"$HDIUTIL" create \
    -volname "CN-WoW Patcher ${APP_VER}" \
    -srcfolder "$STAGE" \
    -ov \
    -format UDZO \
    -imagekey zlib-level=9 \
    "$TMP_DMG" >/dev/null

echo "[3/3] Verifying DMG checksum & atomic replace..."
"$HDIUTIL" verify "$TMP_DMG" >/dev/null
mv -f "$TMP_DMG" "$OUT_DMG"

DMG_SHA256="$(shasum -a 256 "$OUT_DMG" | awk '{print $1}')"
DMG_SIZE="$(du -h "$OUT_DMG" | awk '{print $1}')"

echo "  [OK] verified DMG: $OUT_DMG (${DMG_SIZE}, ver=${APP_VER}, build=${APP_BUILD:-none})"
echo "  [OK] sha256=${DMG_SHA256}"
