#!/bin/bash
# 构建 AppImage：./packaging/appimage/build.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${OUT:-$ROOT/dist}"
APPDIR="$OUT/AppDir"

need() {
    command -v "$1" >/dev/null 2>&1 || {
        echo "缺少 $1" >&2
        exit 1
    }
}

need make
need gcc
need pkg-config
need curl

rm -rf "$APPDIR"
mkdir -p "$APPDIR/usr/bin"

echo "==> 编译 CLI"
make -C "$ROOT" clean all
cp "$ROOT/steam_ipv6_cdn" "$APPDIR/usr/bin/"

echo "==> 编译 GUI"
gcc -O2 -o "$APPDIR/usr/bin/steam-ipv6-cdn-gui" \
    "$ROOT/gui/steam_ipv6_cdn_gui.c" \
    $(pkg-config --cflags --libs libadwaita-1)

echo "==> 组装 AppDir"
install -m 755 "$ROOT/packaging/appimage/AppRun" "$APPDIR/AppRun"
install -m 644 "$ROOT/packaging/appimage/steam-ipv6-cdn.svg" "$APPDIR/steam-ipv6-cdn.svg"
install -m 644 "$ROOT/gui/steam-ipv6-cdn-gui.desktop" "$APPDIR/steam-ipv6-cdn-gui.desktop"
ln -sf steam-ipv6-cdn.svg "$APPDIR/.DirIcon"

TOOL="${APPIMAGETOOL:-$(command -v appimagetool || true)}"
if [ -z "$TOOL" ]; then
    TOOL="$OUT/appimagetool"
    if [ ! -x "$TOOL" ]; then
        echo "==> 下载 appimagetool"
        curl -L --fail -o "$TOOL" \
            https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-x86_64.AppImage
        chmod +x "$TOOL"
    fi
fi

echo "==> 生成 AppImage"
export ARCH=x86_64
export APPIMAGE_EXTRACT_AND_RUN=1
"$TOOL" --no-appstream "$APPDIR" "$OUT/steam-ipv6-cdn-x86_64.AppImage"

echo
ls -lh "$OUT/steam-ipv6-cdn-x86_64.AppImage"
