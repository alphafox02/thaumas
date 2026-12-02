#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
# Build a pinned libacars for the PC build into a local prefix (no system install), with the same
# options as the ARM release (tools/build-armhf.sh): static, no zlib, libxml2 or jansson.
#
# Usage: tools/build-libacars-host.sh LIBACARS_ARCHIVE PREFIX
#   then: make ACARS_CFLAGS=-IPREFIX/include/libacars-2 ACARS_LIBS=PREFIX/lib/libacars-2.a check
#   or:   PKG_CONFIG_PATH=PREFIX/lib/pkgconfig make check    (links the same static library)
set -eu

if [ "$#" -ne 2 ]; then
    printf 'Usage: %s LIBACARS_ARCHIVE PREFIX\n' "$0" >&2
    exit 2
fi
archive=$(realpath "$1")
prefix=$(realpath -m "$2")
version=2.2.3
checksum=8539cc9570e43b1a9257bf33c724cb9b2825c034d43e81f2cfef21bb96a52a86
printf '%s  %s\n' "$checksum" "$archive" | sha256sum -c -

work=$(mktemp -d "${TMPDIR:-/tmp}/thaumas-libacars.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
tar -xzf "$archive" -C "$work"
mkdir -p "$prefix/lib"
cmake -S "$work/libacars-$version" -B "$work/build" -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
    -DZLIB=OFF -DLIBXML2=OFF -DJANSSON=OFF -DCMAKE_INSTALL_PREFIX="$prefix" -DCMAKE_INSTALL_LIBDIR=lib \
    >"$prefix/libacars-config.log" 2>&1
cmake --build "$work/build" --parallel "${JOBS:-4}" >"$prefix/libacars-build.log" 2>&1
cmake --install "$work/build" >"$prefix/libacars-install.log" 2>&1
# libacars installs only the shared library; the static one is what the decoder links. The shared
# objects are removed from this prefix, so that -lacars-2 (pkg-config) also finds the static one and
# the decoder never loads a different libacars at run time.
cp "$work/build/libacars/libacars-2.a" "$prefix/lib/"
rm -f -- "$prefix"/lib/libacars-2.so*
printf 'libacars %s in %s\n' "$version" "$prefix"
