#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 5 ]]; then
    echo "Usage: $0 BUILD_BINARY QT_PREFIX APPIMAGETOOL TYPE2_RUNTIME OUTPUT_APPIMAGE" >&2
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
install -d "$appdir/usr/bin" "$appdir/usr/lib" "$appdir/usr/share/doc/zapret-mod"
install -m 755 "$binary" "$appdir/usr/bin/zapret-mod"
patchelf --force-rpath --set-rpath '$ORIGIN/../lib' "$appdir/usr/bin/zapret-mod"

# Include Qt libraries and Qt-distributed runtime dependencies discovered by
# the linker. The system continues to supply glibc and desktop display libraries.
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
for group in platforms tls wayland-decoration-client wayland-graphics-integration-client wayland-shell-integration; do
    install -d "$appdir/usr/plugins/$group"
    for plugin in "$qt/plugins/$group/"*.so; do
        [[ -f "$plugin" ]] || continue
        if [[ "$group" == platforms ]]; then
            case "${plugin##*/}" in
                libqwayland.so|libqxcb.so|libqoffscreen.so) ;;
                *) continue ;;
            esac
        fi
        if [[ "$group" == wayland-graphics-integration-client && "${plugin##*/}" != libqt-plugin-wayland-egl.so ]]; then
            continue
        fi
        copy_qt_dependencies "$plugin"
        destination="$appdir/usr/plugins/$group/${plugin##*/}"
        install -m 644 "$plugin" "$destination"
        patchelf --force-rpath --set-rpath '$ORIGIN/../../lib' "$destination"
    done
done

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
Name=Zapret Profile Manager
Exec=zapret-mod
Icon=zapret-mod
Type=Application
Categories=Network;
DESKTOP
convert -size 256x256 xc:transparent -fill '#182c34' -stroke none \
    -draw 'roundrectangle 12,12 244,244 52,52' -fill none -stroke '#78efbc' -strokewidth 24 \
    -draw 'stroke-linecap round stroke-linejoin round polyline 68,80 188,80 68,176 188,176' \
    "$appdir/zapret-mod.png"
ln -s zapret-mod.png "$appdir/.DirIcon"
notices="$appdir/usr/share/doc/zapret-mod"
install -m 644 "$source/LICENSE" "$source/README.md" "$source/README.ru.md" "$notices/"
for module in qtbase qtwayland; do
    for sbom in "$qt/sbom/$module-"*.source.spdx; do
        [[ -f "$sbom" ]] || continue
        install -m 644 "$sbom" "$notices/"
    done
done
install -m 644 "$source/packaging/NOTICE.qt" "$notices/NOTICE.qt"
install -m 644 "$source/packaging/licenses/"*.txt "$notices/"

mkdir -p "$(dirname -- "$output")"
ARCH=x86_64 APPIMAGE_EXTRACT_AND_RUN=1 "$appimagetool" \
    --no-appstream --runtime-file "$runtime" --mksquashfs-opt=-processors --mksquashfs-opt=2 \
    "$appdir" "$output"
