#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
# Make the source archive that goes with a release's base firmware:
#   mk-source-archive.sh BOARD_DIR WORK OUT.tar.xz
# WORK is the folder build-base-firmware.sh used. The archive holds every repository at the commit that
# was built (no git history), the board patch, Buildroot's legal-info (source and licence of every
# root-file-system package), the board files and the build script, so the base firmware can be rebuilt.
set -euo pipefail
[ $# -eq 3 ] || { sed -n 4,8p "$0"; exit 2; }
BOARD_DIR=$(cd "$1" && pwd); WORK=$(cd "$2" && pwd); OUT=$3
R=$(cd "$(dirname "$0")/.." && pwd)
# shellcheck source=/dev/null
. "$BOARD_DIR/board.conf"
FW=$WORK/plutosdr-fw
NAME=$(basename "$OUT" .tar.xz)
STAGE=$(mktemp -d); trap 'rm -rf "$STAGE"' EXIT
D=$STAGE/$NAME; mkdir -p "$D/sources"

[ "$(git -C "$FW" rev-parse HEAD)" = "$FW_COMMIT" ] || { echo "plutosdr-fw not at $FW_COMMIT"; exit 1; }
git -C "$FW" archive --prefix=plutosdr-fw/ "$FW_COMMIT" | tar x -C "$D/sources"
for p in $FW_PINS; do
    sub=${p%%=*}; c=${p#*=}
    [ "$(git -C "$FW/$sub" rev-parse HEAD)" = "$c" ] || { echo "$sub is not at $c: not the pinned build"; exit 1; }
    git -C "$FW/$sub" archive --prefix="plutosdr-fw/$sub/" "$c" | tar x -C "$D/sources"
done
echo "$FW_PATCH_SHA256  $WORK/board.patch" | sha256sum -c --quiet -
cp "$WORK/board.patch" "$D/$(basename "$FW_PATCH_URL")"
LI=$(ls "$FW"/build/legal-info-*.tar.gz)
# repacked so that the archive carries no build-machine user names
mkdir "$STAGE/li"; tar -xzf "$LI" -C "$STAGE/li"
(cd "$STAGE/li" && tar --owner=0 --group=0 --numeric-owner --sort=name -c -- *) | gzip -n -6 > "$D/$(basename "$LI")"
rm -rf "$STAGE/li"
mkdir -p "$D/thaumas"
cp "$R/tools/build-base-firmware.sh" "$D/thaumas/"
cp -r "$BOARD_DIR" "$D/thaumas/"
cat > "$D/README.txt" <<TXT
Source of the base firmware (Linux, U-Boot, root file system, boot image) in the Thaumas release for
$NAME.

sources/plutosdr-fw/    ADI plutosdr-fw $FW_TAG ($FW_COMMIT) and its submodules at the built commits:
                        $FW_PINS
$(basename "$FW_PATCH_URL")
                        the board vendor's patch, applied before building (from $FW_PATCH_URL)
legal-info-*.tar.gz     Buildroot legal-info: source and licence of every root-file-system package
thaumas/                the build script and board files used; thaumas/<board>/patches/, if present,
                        holds our own corrections, applied after the vendor's patch

To rebuild: apply the vendor's patch to sources/plutosdr-fw (patch -p1), then any patches in
thaumas/<board>/patches/ in name order (patch -p1), then follow thaumas/build-base-firmware.sh (its
"build" step), with Vivado/Vitis 2022.2.
TXT
tar -C "$STAGE" --owner=0 --group=0 --numeric-owner --sort=name -c "$NAME" | xz -T8 -6 > "$OUT"
ls -la "$OUT"; sha256sum "$OUT"
