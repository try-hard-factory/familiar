#!/usr/bin/env bash
set -euo pipefail

# Run from the directory containing AppDir and the linuxdeploy AppImages.
QMAKE="${QMAKE:-$(command -v qmake6 || command -v qmake)}"
export QMAKE
plugins="$("$QMAKE" -query QT_INSTALL_PLUGINS)"

# PureRef only uses SQLite. The Qt plugin scans every installed SQL driver
# and fails if an unrelated client library (e.g. libmimerapi.so) is missing.
# Pass exclusions directly to the plugin via its semicolon-separated list.
excluded=${LINUXDEPLOY_EXCLUDED_LIBRARIES:-}
for driver in "$plugins"/sqldrivers/*.so; do
  name=${driver##*/}
  if [[ -f "$driver" && "$name" != libqsqlite.so ]]; then
    excluded+="${excluded:+;}$name"
  fi
done
export LINUXDEPLOY_EXCLUDED_LIBRARIES="$excluded"

install -Dm755 "$plugins/sqldrivers/libqsqlite.so" AppDir/usr/plugins/sqldrivers/libqsqlite.so

# FUSE mounting is unreliable in CI and Docker.
export APPIMAGE_EXTRACT_AND_RUN=1
./linuxdeploy-x86_64.AppImage --appdir AppDir --plugin qt --output appimage
