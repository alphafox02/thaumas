#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
set -eu

linkage=dynamic
link_flags=
if [ "${1:-}" = --static ]; then
    linkage=static
    link_flags=-static
    shift
fi
if [ "$#" -ne 4 ]; then
    printf 'Usage: %s [--static] CROSS_GCC SYSROOT LIBACARS_ARCHIVE OUTPUT_DIR\n' "$0" >&2
    exit 2
fi

repo=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
compiler=$(command -v "$1")
sdk=$(realpath "$2")
archive=$(realpath "$3")
output=$(realpath -m "$4")
version=2.2.3
commit=88402846bd0521627503e13c7c69e513f37979a0
checksum=8539cc9570e43b1a9257bf33c724cb9b2825c034d43e81f2cfef21bb96a52a86
if [ ! -d "$sdk" ] || [ "$sdk" = / ]; then
    printf 'Supply a target SDK or ARM runtime sysroot.\n' >&2
    exit 2
fi
printf '%s  %s\n' "$checksum" "$archive" | sha256sum -c -

work=$(mktemp -d "${TMPDIR:-/tmp}/thaumas-cross.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
stage=$work/stage
mkdir -p "$stage" "$output"
tar -xzf "$archive" -C "$work"
source=$work/libacars-$version

compiler_sysroot=$sdk
# Debian's cross libc linker scripts use absolute /usr/arm-linux-gnueabihf paths.
if [ "$sdk" = /usr/arm-linux-gnueabihf ] && [ "$("$compiler" -print-sysroot)" = / ]; then
    compiler_sysroot=/
fi
unset PKG_CONFIG_PATH PKG_CONFIG_DIR CPATH C_INCLUDE_PATH CPLUS_INCLUDE_PATH LIBRARY_PATH
export PKG_CONFIG_LIBDIR="$stage/lib/pkgconfig"
export PKG_CONFIG_SYSROOT_DIR="$compiler_sysroot"
arm_flags='-mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard'
# -ffile-prefix-map (below): no temporary or checkout paths in the binary, so a commit always builds the
# same bytes.
cmake -S "$source" -B "$work/build" \
    -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=arm \
    -DCMAKE_C_COMPILER="$compiler" -DCMAKE_SYSROOT="$compiler_sysroot" \
    -DCMAKE_FIND_ROOT_PATH="$sdk" -DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER \
    -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY \
    -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY -DCMAKE_C_FLAGS="$arm_flags -ffile-prefix-map=$work=libacars-build" \
    -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DZLIB=OFF -DLIBXML2=OFF -DJANSSON=OFF \
    -DCMAKE_INSTALL_PREFIX="$stage" -DCMAKE_INSTALL_LIBDIR=lib >"$output/libacars-config.log" 2>&1
cmake --build "$work/build" --parallel "${JOBS:-4}" >"$output/libacars-build.log" 2>&1
cmake --install "$work/build" >"$output/libacars-install.log" 2>&1

make_cross() {
    make -C "$repo" BUILD_DIR="$output" CC="$compiler" PKG_CONFIG=false \
        CPPFLAGS= CFLAGS="-O2 -std=c11 -Wall -Wextra -Wpedantic $arm_flags -ffile-prefix-map=$repo=. --sysroot=$compiler_sysroot" \
        LDFLAGS="--sysroot=$compiler_sysroot $link_flags" LDLIBS= \
        ACARS_CFLAGS="-I$stage/include/libacars-2" ACARS_LIBS="$work/build/libacars/libacars-2.a" "$@"
}

make_cross clean
make_cross all
decoder=$output/thaumas-decoder
readelf -h -A -l -d -n --version-info "$decoder" >"$output/elf.txt"
grep -q 'Class:.*ELF32' "$output/elf.txt"
grep -q 'Data:.*little endian' "$output/elf.txt"
grep -q 'Machine:.*ARM' "$output/elf.txt"
grep -q 'Tag_ABI_VFP_args: VFP registers' "$output/elf.txt"
interpreter=$(sed -n 's/.*Requesting program interpreter: \([^]]*\)].*/\1/p' "$output/elf.txt")
runner="${QEMU_ARM:-qemu-arm} -cpu cortex-a9"
if [ "$linkage" = static ]; then
    if [ -n "$interpreter" ] || grep -q '(NEEDED)' "$output/elf.txt"; then
        printf 'Static binary has an ELF interpreter or a shared-library dependency.\n' >&2
        exit 1
    fi
    if nm "$decoder" | grep -Eq '[[:space:]](getaddrinfo|getpwnam(_r)?|iconv(_open|_close)?)$'; then
        printf 'Static decoder links a prohibited glibc plug-in entry point.\n' >&2
        exit 1
    fi
    interpreter=none
    printf 'Fully static ELF. No interpreter or shared-library dependencies.\n' >"$output/runtime.txt"
else
    if [ -z "$interpreter" ] || [ ! -r "$sdk$interpreter" ]; then
        printf 'The target ELF interpreter is missing from the sysroot.\n' >&2
        exit 1
    fi
    runner="$runner -L $sdk"
    "${QEMU_ARM:-qemu-arm}" -cpu cortex-a9 -L "$sdk" "$sdk$interpreter" --list "$decoder" >"$output/runtime.txt"
fi
cp "$source/LICENSE.md" "$output/libacars-LICENSE.md"
sed -n '/^## Licenses/,$p' "$source/README.md" >"$output/libacars-bundled-notices.md"
{
    printf 'libacars=%s\ncommit=%s\narchive_sha256=%s\n' "$version" "$commit" "$checksum"
    printf 'compiler=%s\ntriplet=%s\nsysroot=%s\nlinkage=%s\ninterpreter=%s\n' \
        "$compiler" "$("$compiler" -dumpmachine)" "$sdk" "$linkage" "$interpreter"
    "$compiler" --version | sed -n '1p'
    sha256sum "$decoder"
} >"$output/build-info.txt"
make_cross check TEST_RUNNER="$runner"
