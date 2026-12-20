#!/bin/sh
# Build the self-contained aarch64 source tarball used by the PKGBUILD.
#
#   armdeck-install-gui/
#     CMakeLists.txt, lv_conf.h, src/, packaging/
#     third_party/lvgl/   (vendored UI library, no taiji application sources)
set -eu
HERE=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
ROOT=$(CDPATH= cd -- "$HERE/.." && pwd)
VERSION=$(sed -n 's/^project(armdeck_install_gui VERSION \([0-9][0-9.]*\).*/\1/p' "$HERE/CMakeLists.txt")
[ -n "$VERSION" ] || VERSION=0.1.0
OUT="$HERE/packaging/arch-bin/armdeck-install-gui-$VERSION.tar.gz"
TMP=$(mktemp -d "${TMPDIR:-/tmp}/armdeck-install-gui.XXXXXX")
trap 'rm -rf "$TMP"' EXIT INT TERM

STAGE="$TMP/armdeck-install-gui-$VERSION"
mkdir -p "$STAGE/third_party"
cp -a "$HERE/CMakeLists.txt" "$HERE/lv_conf.h" "$HERE/src" "$HERE/packaging" "$STAGE/"
rm -rf "$STAGE/packaging/arch-bin/"*.pkg.tar.zst \
       "$STAGE/packaging/arch-bin/"*.tar.gz
if [ -d "$ROOT/third_party/lvgl/src" ]; then
  cp -a "$ROOT/third_party/lvgl" "$STAGE/third_party/lvgl"
else
  echo "warning: vendored LVGL not found at $ROOT/third_party/lvgl" >&2
fi
if [ -f "$ROOT/assets/fonts/TaijiCJK.ttf" ]; then
  mkdir -p "$STAGE/assets/fonts"
  cp -a "$ROOT/assets/fonts/TaijiCJK.ttf" "$ROOT/assets/fonts/OFL.txt" "$STAGE/assets/fonts/"
fi
( cd "$TMP" && tar -czf "$OUT" "armdeck-install-gui-$VERSION" )
echo "wrote $OUT"
if command -v sha256sum >/dev/null 2>&1; then sha256sum "$OUT"; else shasum -a 256 "$OUT"; fi
