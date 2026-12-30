#!/usr/bin/env bash
# Package a deployed AppDir on the oldest Ubuntu release this build targets.
set -euo pipefail
if [[ $# != 5 && $# != 6 ]]; then
    printf 'Usage: %s APPDIR OUTPUT.deb VERSION WORKDIR BUNDLED-LICENSES-DIR [PRIVATE-RUNTIME-DIR]\n' "$0" >&2
    exit 2
fi
appdir=$(realpath "$1")
output=$(realpath -m "$2")
version=$3
work=$(realpath "$4")
licenses=$(realpath "$5")
legacy_runtime=${6:-}
repo=$(cd -- "$(dirname -- "$0")/.." && pwd)
app_id=io.github.wtfml.WTFML

dpkg --validate-version "$version"
[[ $(dpkg --print-architecture) == amd64 ]]
[[ -d "$licenses" && -n $(find "$licenses" -type f -print -quit) ]]
stage=$(mktemp -d "$work/WTFML-deb.XXXXXXXX")
pkg="$stage/package"
private="$pkg/usr/lib/wtfml"

install -Dm755 "$appdir/usr/bin/WTFMinecraftLauncher" "$private/bin/WTFMinecraftLauncher"
install -m644 "$appdir/usr/bin/qt.conf" "$private/bin/qt.conf"
mkdir -p "$private/lib" "$pkg/DEBIAN"
for library in "$appdir"/usr/lib/libQt6*.so.6 "$appdir"/usr/lib/libicu*.so.*; do
    if [[ -f "$library" ]]; then
        install -m644 "$library" "$private/lib/"
    fi
done
if [[ -n "$legacy_runtime" ]]; then
    for library in libssl.so.3 libcrypto.so.3 libstdc++.so.6 libgcc_s.so.1; do
        [[ -f "$legacy_runtime/$library" ]]
    done
    for library in "$legacy_runtime"/*.so.*; do
        install -m644 "$library" "$private/lib/"
    done
fi
cp -a "$appdir/usr/plugins" "$private/plugins"
if [[ -d "$appdir/usr/translations" ]]; then
    cp -a "$appdir/usr/translations" "$private/translations"
fi
mkdir -p "$pkg/usr/bin"
ln -s ../lib/wtfml/bin/WTFMinecraftLauncher "$pkg/usr/bin/wtfml"

install -Dm644 "$repo/assets/app/$app_id.desktop" "$pkg/usr/share/applications/$app_id.desktop"
for size in 16 32 48 256; do
    install -Dm644 "$repo/assets/app/wtfml-$size.png" \
        "$pkg/usr/share/icons/hicolor/${size}x$size/apps/$app_id.png"
done
install -Dm644 "$repo/assets/app/wtfml.svg" "$pkg/usr/share/icons/hicolor/scalable/apps/$app_id.svg"
doc="$pkg/usr/share/doc/wtfml"
install -Dm644 "$repo/LICENSE" "$doc/copyright"
install -m644 "$repo/assets/pinyin/LICENSE" "$doc/Unicode-Pinyin-LICENSE.txt"
cp -a "$licenses" "$doc/bundled-licenses"

# Inspect every shipped ELF against the baseline system, with the private Qt
# runtime first. dpkg-shlibdeps derives package names and minimum versions from
# the baseline's symbols database. Private libraries have no system metadata.
mapfile -d '' files < <(find "$private/lib" "$private/plugins" -type f -name '*.so*' -print0)
files+=("$private/bin/WTFMinecraftLauncher")
mkdir "$stage/debian"
cat > "$stage/debian/control" <<'CONTROL'
Source: wtfml
Section: games
Priority: optional
Maintainer: WTFML Linux contributors

Package: wtfml
Architecture: amd64
Description: WTFML Minecraft Launcher
CONTROL
dependencies=$(cd "$stage" && dpkg-shlibdeps --ignore-missing-info -l"$private/lib" -O "${files[@]}")
[[ "$dependencies" == shlibs:Depends=?* ]]
depends=${dependencies#shlibs:Depends=}
if [[ -z "$legacy_runtime" ]]; then
    ssl_package=$(dpkg-query -S '*/libssl.so.3' | sed -n '1s/:.*//p')
    [[ "$ssl_package" == libssl3 || "$ssl_package" == libssl3t64 ]]
    if [[ ", $depends," != *", $ssl_package,"* && ", $depends," != *", $ssl_package ("* ]]; then
        depends="$depends, $ssl_package"
    fi
fi

cat > "$pkg/DEBIAN/control" <<CONTROL
Package: wtfml
Version: $version
Section: games
Priority: optional
Architecture: amd64
Maintainer: WTFML Linux contributors
Installed-Size: $(du -sk "$pkg/usr" | cut -f1)
Depends: $depends, hicolor-icon-theme, ca-certificates
Recommends: xdg-utils, fonts-noto-cjk, gnome-keyring | kwalletmanager
Homepage: https://github.com/Hyperlands/WTFML
Description: WTFML Minecraft Launcher
 A desktop launcher for managing and playing Minecraft instances.
CONTROL

dpkg-deb --root-owner-group -Zxz --build "$pkg" "$output"
