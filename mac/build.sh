#!/usr/bin/env bash
# 构建 CarDisplay.app 并安装到 /Applications（或第一个参数指定的目录）。仅 Apple 芯片。
set -euo pipefail
cd "$(dirname "$0")"

DEST="${1:-/Applications}"
APP="$DEST/CarDisplay.app"
# 屏幕录制和辅助功能权限跟签名身份绑定：用固定证书签名，更新后才不用重新授权。
# 证书取自环境变量 SIGN_IDENTITY 或本地文件 .signing-identity（不提交），都没有就用临时签名。
IDENTITY="${SIGN_IDENTITY:-$(cat .signing-identity 2>/dev/null || echo -)}"

swift build -c release --arch arm64
BIN="$(swift build -c release --arch arm64 --show-bin-path)/CarDisplay"

pkill -x CarDisplay 2>/dev/null && sleep 1 || true
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
cp "$BIN" "$APP/Contents/MacOS/CarDisplay"
cp Info.plist "$APP/Contents/Info.plist"
cp -R Resources/AppIcon.icns Resources/*.lproj "$APP/Contents/Resources/"
# 应用能录屏、能控制鼠标，开启 Hardened Runtime 防止其他程序注入代码借用这些权限
codesign --force --options runtime --sign "$IDENTITY" "$APP"
echo "$APP"
