#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
# Make the source archive for the libraries linked statically into the release's ARM programs
# (the decoder, iri_ring and iri_sntp):
#   mk-libs-source.sh LIBACARS_ARCHIVE OUT.tar.xz
# LIBACARS_ARCHIVE is libacars-v2.2.3.tar.gz, checked against the same SHA-256 as the decoder build.
# The C library is the build machine's Ubuntu cross toolchain (libc6-dev-armhf-cross). Its source
# packages, glibc and cross-toolchain-base at the installed versions, are downloaded from Launchpad
# and every file is checked against the SHA-256 sums in its .dsc.
set -euo pipefail
[ $# -eq 2 ] || { sed -n 4,10p "$0"; exit 2; }
ACARS=$1; OUT=$2
ACARS_SHA256=8539cc9570e43b1a9257bf33c724cb9b2825c034d43e81f2cfef21bb96a52a86
LP=https://launchpad.net/ubuntu/+archive/primary/+files
R=$(cd "$(dirname "$0")/.." && pwd)

echo "$ACARS_SHA256  $ACARS" | sha256sum -c --quiet -
cross=$(dpkg-query -W -f='${Version}' libc6-dev-armhf-cross)     # e.g. 2.39-0ubuntu8cross1
glibc=${cross%cross*}                                             # the glibc it was built from
ctb=$(dpkg-query -W -f='${source:Version}' libc6-dev-armhf-cross) # cross-toolchain-base version

NAME=$(basename "$OUT" .tar.xz)
STAGE=$(mktemp -d); trap 'rm -rf "$STAGE"' EXIT
D=$STAGE/$NAME; mkdir -p "$D/libacars" "$D/glibc" "$D/cross-toolchain-base"

fetch() {   # fetch PACKAGE VERSION DIR: the .dsc and every file it lists, each checked
    local dsc=$1_$2.dsc
    curl -fsSL -o "$3/$dsc" "$LP/$dsc"
    awk '/^Checksums-Sha256:/ { s = 1; next } /^[^ ]/ { s = 0 } s && NF == 3 { print $1, $3 }' "$3/$dsc" |
        while read -r sum file; do
            curl -fsSL -o "$3/$file" "$LP/$file"
            echo "$sum  $3/$file" | sha256sum -c --quiet -
        done
}
cp "$ACARS" "$D/libacars/"
fetch glibc "$glibc" "$D/glibc"
fetch cross-toolchain-base "$ctb" "$D/cross-toolchain-base"
cp "$R/decoder/THIRD_PARTY_NOTICES.md" "$D/"

cat > "$D/README.txt" <<TXT
Source of the libraries linked statically into the Thaumas ARM programs (iri/decoder, iri/iri_ring,
iri/iri_sntp) in this release.

libacars/              libacars 2.2.3 (MIT; its asn1c code BSD-2-Clause), $(basename "$ACARS"),
                       SHA-256 $ACARS_SHA256
glibc/                 the GNU C library (LGPL-2.1-or-later), Ubuntu source package glibc $glibc
cross-toolchain-base/  the Ubuntu package that builds glibc for ARM (libc6-dev-armhf-cross $cross),
                       source package cross-toolchain-base $ctb
THIRD_PARTY_NOTICES.md the notices for everything linked into the decoder

The Thaumas programs themselves are GPL-3.0-or-later; their source is the project repository at
this release's tag. To relink them against a modified C library, build them from that source
(decoder/tools/build-armhf.sh and common/host/Makefile) with your library in the cross sysroot.
The GCC runtime (libgcc) is covered by the GCC Runtime Library Exception.
TXT
tar -C "$STAGE" --owner=0 --group=0 --numeric-owner --sort=name -c "$NAME" | xz -T8 -6 > "$OUT"
ls -la "$OUT"; sha256sum "$OUT"
