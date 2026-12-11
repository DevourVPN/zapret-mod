#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 5 && $# != 6 ]]; then
    echo "Usage: $0 BUILD_BINARY QT_PREFIX APPIMAGETOOL TYPE2_RUNTIME OUTPUT_APPIMAGE [ZAPRET_ARCHIVE]" >&2
    exit 2
fi
binary=$(realpath "$1")
qt=$(realpath "$2")
appimagetool=$(realpath "$3")
runtime=$(realpath "$4")
output=$(realpath -m "$5")
source=$(cd -- "$(dirname -- "$0")/.." && pwd)
work=$(mktemp -d -- "${TMPDIR:-/tmp}/zapret-appimage.XXXXXXXX")
appdir="$work/Zapret.AppDir"
resource="$appdir/usr/share/zapret-mod"
notices="$appdir/usr/share/doc/zapret-mod"
install -d "$appdir/usr/bin" "$appdir/usr/lib" "$notices" "$resource/nfq" "$resource/profiles"
install -m 755 "$binary" "$appdir/usr/bin/zapret-mod"
patchelf --force-rpath --set-rpath '$ORIGIN/../lib' "$appdir/usr/bin/zapret-mod"

# Build-time input only. Users receive the verified executable and its profiles
# in the same AppImage as the worker.
upstream=zapret-v72.13
if [[ $# == 6 ]]; then
    archive=$(realpath "$6")
else
    archive="$work/$upstream.tar.gz"
    curl --fail --silent --show-error --location --retry 2 -o "$archive" \
        "https://github.com/bol-van/zapret/releases/download/v72.13/$upstream.tar.gz"
fi
printf '%s  %s\n' 25c74e6c5f48963fa244c2955e76694a07c39447245a0457e2efdc74b3317e68 "$archive" | sha256sum -c -
tar -xOf "$archive" "$upstream/binaries/linux-x86_64/nfqws" > "$resource/nfq/nfqws"
printf '%s  %s\n' f34615964d7321650197cd69d3f7cbfdaabe8118b5a0d57c6e41dccdff658999 "$resource/nfq/nfqws" | sha256sum -c -
chmod 0755 "$resource/nfq/nfqws"
tar -xOf "$archive" "$upstream/docs/LICENSE.txt" > "$notices/Zapret-MIT.txt"
install -m 0644 "$source/packaging/profiles/"*.conf "$resource/profiles/"
install -m 0755 "$source/packaging/setup-linux.sh" "$resource/setup-linux.sh"
cc -std=c11 -O2 -Wall -Wextra -Werror "$source/packaging/grant-linux-access.c" \
    -o "$resource/grant-linux-access"

# Include Qt libraries and Qt-distributed runtime dependencies discovered by
# the linker. The process uses QtCore and QtNetwork; Devour renders the panel.
copy_qt_dependencies() {
    local file=$1 deps library location
    deps=$(ldd "$file")
    if [[ "$deps" == *'not found'* ]]; then printf '%s\n' "$deps" >&2; return 1; fi
    while IFS=$'\t' read -r library location; do
        if [[ $(realpath "$location") == "$qt/lib/"* && ! -e "$appdir/usr/lib/$library" ]]; then
            install -m 644 "$location" "$appdir/usr/lib/$library"
            patchelf --force-rpath --set-rpath '$ORIGIN' "$appdir/usr/lib/$library"
        fi
    done < <(awk '$2 == "=>" && $3 ~ /^\// { print $1 "\t" $3 }' <<< "$deps")
}
copy_qt_dependencies "$binary"
install -d "$appdir/usr/plugins/tls"
for plugin in "$qt/plugins/tls/"*.so; do
    [[ -f "$plugin" ]] || continue
    copy_qt_dependencies "$plugin"
    destination="$appdir/usr/plugins/tls/${plugin##*/}"
    install -m 644 "$plugin" "$destination"
    patchelf --force-rpath --set-rpath '$ORIGIN/../../lib' "$destination"
done
test -r "$appdir/usr/plugins/tls/libqopensslbackend.so"

printf '[Paths]\nPrefix=..\nPlugins=plugins\n' > "$appdir/usr/bin/qt.conf"
cat > "$appdir/AppRun" <<'RUN'
#!/bin/sh
set -eu
appdir=${APPDIR:-$(dirname -- "$0")}
unset QT_PLUGIN_PATH QT_QPA_PLATFORM_PLUGIN_PATH
exec "$appdir/usr/bin/zapret-mod" "$@"
RUN
chmod 755 "$appdir/AppRun"
cat > "$appdir/zapret-mod.desktop" <<'DESKTOP'
[Desktop Entry]
Name=Zapret for Devour
Exec=zapret-mod
Icon=zapret-mod
Type=Application
Categories=Network;
NoDisplay=true
DESKTOP
convert -size 256x256 xc:transparent -fill '#182c34' -stroke none \
    -draw 'roundrectangle 12,12 244,244 52,52' -fill none -stroke '#78efbc' -strokewidth 24 \
    -draw 'stroke-linecap round stroke-linejoin round polyline 68,80 188,80 68,176 188,176' \
    "$appdir/zapret-mod.png"
ln -s zapret-mod.png "$appdir/.DirIcon"
install -m 644 "$source/LICENSE" "$source/README.md" "$source/README.ru.md" "$notices/"
for sbom in "$qt/sbom/qtbase-"*.source.spdx; do
    [[ -f "$sbom" ]] || continue
    install -m 644 "$sbom" "$notices/"
done
install -m 644 "$source/packaging/NOTICE.qt" "$notices/NOTICE.qt"
install -m 644 "$source/packaging/licenses/"*.txt "$notices/"

mkdir -p "$(dirname -- "$output")"
ARCH=x86_64 APPIMAGE_EXTRACT_AND_RUN=1 "$appimagetool" \
    --no-appstream --runtime-file "$runtime" --mksquashfs-opt=-processors --mksquashfs-opt=2 \
    "$appdir" "$output"
