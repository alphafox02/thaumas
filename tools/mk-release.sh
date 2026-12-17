#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
# Package a release for one board:
#   mk-release.sh BOARD_DIR BASE_DIR BITSTREAM DECODER VERSION OUTDIR
#     BASE_DIR   the base firmware's SD files (build_sdimg/ from build-base-firmware.sh):
#                BOOT.bin devicetree.dtb uImage uramdisk.image.gz uEnv.txt
#     BITSTREAM  the Thaumas bitstream for this board (.bit.bin)
#     DECODER    the decoder binary (static ARMv7 hard-float)
# Output: OUTDIR/thaumas-<board>-<version>.zip (sd/ plus licence files), and its lines in OUTDIR/SHA256SUMS
# (kept for the other boards already released into OUTDIR).
# The two source archives must already be in OUTDIR, or nothing is released:
#   thaumas-<board>-<version>-base-source.tar.xz  mk-source-archive.sh, from the same base build
#   thaumas-<board>-<version>-libs-source.tar.xz  mk-libs-source.sh, on the machine that built DECODER
set -euo pipefail
[ $# -eq 6 ] || { sed -n 4,15p "$0"; exit 2; }
BOARD_DIR=$(cd "$1" && pwd); BASE=$2; BIT=$3; DEC=$4; VER=$5; OUT=$6
R=$(cd "$(dirname "$0")/.." && pwd)
# shellcheck source=/dev/null
. "$BOARD_DIR/board.conf"
BOARD_NAME=$NAME; REL=thaumas-$BOARD-$VER
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
for s in base libs; do
    [ -s "$OUT/$REL-$s-source.tar.xz" ] || { echo "missing $OUT/$REL-$s-source.tar.xz: not releasing"; exit 1; }
done
STAGE=$(mktemp -d); trap 'rm -rf "$STAGE"' EXIT
SD=$STAGE/$REL/sd
mkdir -p "$SD/iri"

for f in BOOT.bin devicetree.dtb uImage uramdisk.image.gz uEnv.txt; do
    [ -f "$BASE/$f" ] || { echo "missing $BASE/$f"; exit 1; }
    cp "$BASE/$f" "$SD/"
done
cp "$BASE/uEnv.txt" "$SD/uEnv.txt.orig"
cat "$BOARD_DIR/uEnv-iri.txt" >> "$SD/uEnv.txt"
python3 -I "$R/tools/mk-uramdisk-iri.py" "$BASE/uramdisk.image.gz" "$SD/uramdisk_iri.image.gz" > /dev/null
cp "$BIT" "$SD/iri.bit.bin"
: > "$SD/iri_enable"
echo "$VER for the $BOARD_NAME" > "$SD/iri/VERSION"

cp "$R"/common/sd/iri/{autorun.sh,iri_cfg.sh,iri.cgi,iri_supervise.sh,iri.conf} "$SD/iri/"
make -s -C "$R/common/host" clean all > /dev/null
cp "$R/common/host/iri_ring" "$R/common/host/iri_sntp" "$SD/iri/"
make -s -C "$R/common/host" clean
cp "$DEC" "$SD/iri/decoder"
chmod 755 "$SD/iri/"*.sh "$SD/iri/iri.cgi" "$SD/iri/iri_ring" "$SD/iri/iri_sntp" "$SD/iri/decoder"

cat > "$SD/README.txt" <<EOF
Thaumas $VER for the $BOARD_NAME

Only for the $BOARD_NAME. Every board has its own release zip:
this card's FPGA design and boot files must not be used on any other board.

Copy everything in this folder to the root of a FAT32 SD card, edit iri/iri.conf, insert, power on.
Delete iri_enable to boot the plain base firmware instead.
Full instructions, source and licences: see the files next to this folder and the project repository.
EOF

cp -r "$R/LICENSES" "$R/COPYING" "$R/LICENSING.md" "$R/BITSTREAM-LICENSE.md" "$STAGE/$REL/"
cp "$R/decoder/THIRD_PARTY_NOTICES.md" "$STAGE/$REL/"
cat > "$STAGE/$REL/SOURCE.txt" <<EOF
Source code for everything in sd/

- Thaumas programs and scripts (GPL-3.0-or-later): the project repository at tag $VER.
- The base firmware (Linux, U-Boot, root file system; GPL and other licences): the release file
  $REL-base-source.tar.xz, published next to this zip. It holds every repository at the commit
  that was built, the board patch, the source of every root-file-system package, and the build script.
  SHA-256 $(sha256sum < "$OUT/$REL-base-source.tar.xz" | cut -d' ' -f1)
- The libraries linked into the Thaumas programs (libacars, the GNU C library): the release file
  $REL-libs-source.tar.xz, published next to this zip.
  SHA-256 $(sha256sum < "$OUT/$REL-libs-source.tar.xz" | cut -d' ' -f1)
- The FPGA bitstream (iri.bit.bin) is not open source: see BITSTREAM-LICENSE.md.
EOF

# checks: nothing private or per-board may ship
for f in dropbear_ed25519_host_key root.shadow eth_mac; do [ ! -e "$SD/iri/$f" ] || { echo "per-board file $f in release"; exit 1; }; done
if ! grep -q '^STATION= ' "$SD/iri/iri.conf" || ! grep -q '^FEED1= ' "$SD/iri/iri.conf"; then
    echo "iri.conf is not the template"; exit 1
fi
# strings that must never ship (user names, host names, private paths): one extended regex per line in
# .private-patterns at the repository root.  That file is local and never committed.
# Without that file the scan is skipped with a warning.
bad=
[ -f "$R/.private-patterns" ] && bad=$(grep -v '^#' "$R/.private-patterns" | grep . | paste -sd'|' || true)
# shellcheck disable=SC2016  # a literal pattern that matches nothing
[ -n "$bad" ] || { echo "note: no .private-patterns, so the private-string scan is skipped"; bad='^$NEVER^'; }
python3 -I -c 'import gzip, sys; sys.stdout.buffer.write(gzip.decompress(open(sys.argv[1], "rb").read()[64:]))' \
    "$SD/uramdisk_iri.image.gz" > "$STAGE/rootfs.cpio"
if find "$STAGE" -type f -print0 | xargs -0 strings -n 6 | grep -E "$bad" | sort -u | head -5 | grep .; then
    echo "private strings found above: not releasing"; exit 1
fi
rm -f "$STAGE/rootfs.cpio"

(cd "$STAGE" && rm -f "$OUT/$REL.zip" && zip -q -r -X "$OUT/$REL.zip" "$REL")
# SHA256SUMS covers every board released into OUTDIR: this board's lines replace its old ones
(cd "$OUT" && { [ -f SHA256SUMS ] && grep -v -F -e "  $REL.zip" -e "  $REL-base-source.tar.xz" \
    -e "  $REL-libs-source.tar.xz" SHA256SUMS
    sha256sum "$REL.zip" "$REL-base-source.tar.xz" "$REL-libs-source.tar.xz"; } | sort -k2 > SHA256SUMS.new &&
    mv SHA256SUMS.new SHA256SUMS && cat SHA256SUMS)
