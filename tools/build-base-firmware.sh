#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
# Rebuild a board's base firmware (Linux, U-Boot, root file system, BOOT.bin) from the pinned public
# sources, so that the published SD image comes with its exact source.
#
#   build-base-firmware.sh fetch BOARD_DIR WORK         clone, check every pin, apply the board patch(es)
#   build-base-firmware.sh build BOARD_DIR WORK VIVADO_SETTINGS
#   build-base-firmware.sh build-neutral BOARD_DIR WORK VIVADO_SETTINGS   (same, recorded paths are /mnt/build)
#
# Needs: Vivado/Vitis 2022.2 (for the vendor's reference FPGA design and the boot image), git, and the
# usual Buildroot host tools. On newer distributions Vivado 2022.2 needs libtinfo.so.5: point
# LD_LIBRARY_PATH at a folder with libtinfo.so.5 -> libtinfo.so.6 (and libncurses.so.5 -> .so.6).
# The kernel's GCC plugin needs the GMP, MPFR and MPC headers (Debian/Ubuntu: libgmp-dev libmpfr-dev
# libmpc-dev). Without root, unpack those packages somewhere (apt-get download, dpkg -x) and set CPATH.
# The result is in WORK/plutosdr-fw/build_sdimg/.
set -euo pipefail
[ $# -ge 3 ] || { sed -n 4,9p "$0"; exit 2; }
step=$1; BOARD_DIR=$(cd "$2" && pwd); mkdir -p "$3"; WORK=$(cd "$3" && pwd)   # absolute: the steps cd
# shellcheck source=/dev/null
. "$BOARD_DIR/board.conf"
FW=$WORK/plutosdr-fw

case $step in
fetch)
    [ -d "$FW" ] || git clone --recursive --branch "$FW_TAG" "$FW_REPO" "$FW"
    cd "$FW"
    [ "$(git rev-parse HEAD)" = "$FW_COMMIT" ] || { echo "plutosdr-fw is not at $FW_COMMIT"; exit 1; }
    for p in $FW_PINS; do
        sub=${p%%=*}; want=${p#*=}; got=$(git -C "$sub" rev-parse HEAD)
        if [ "$got" != "$want" ]; then echo "pin MISMATCH: $sub $got, want $want"; exit 1; fi
        echo "pin ok: $sub $want"
    done
    curl -fsSL -o "$WORK/board.patch" "$FW_PATCH_URL"
    echo "$FW_PATCH_SHA256  $WORK/board.patch" | sha256sum -c -
    if patch -p1 --dry-run -R -s -f < "$WORK/board.patch" > /dev/null 2>&1; then
        echo "board patch already applied"
    else
        patch -p1 < "$WORK/board.patch"
    fi
    # our own corrections for the board, if any, on top of the vendor's patch, in name order
    for bp in "$BOARD_DIR"/patches/*.patch; do
        [ -e "$bp" ] || continue
        if patch -p1 --dry-run -R -s -f < "$bp" > /dev/null 2>&1; then
            echo "already applied: $(basename "$bp")"
        else
            patch -p1 < "$bp"
        fi
    done
    ;;
build)
    VIVADO_SETTINGS=$4
    cd "$FW"
    export VIVADO_SETTINGS
    # neutral build identity: the kernel stamps user@host into its version string
    export KBUILD_BUILD_USER=thaumas KBUILD_BUILD_HOST=thaumas-build
    grep -q '^sdimg:' Makefile || { echo "no sdimg target: is the board patch applied?"; exit 1; }
    # the vendor's sdimg target packages what "make" built; "make" also runs legal-info (the source and
    # licence of every root-fs package).
    # the kernel's uImage and sdimg both call mkimage: build U-Boot's first and put it on the PATH
    # NCORES is not passed: a command-line variable reaches ADI's HDL make through MAKEFLAGS and
    # changes its project path. Priority stays low instead (nice), so other work on the machine wins.
    nice -n 10 make u-boot-xlnx/tools/mkimage
    export PATH="$FW/u-boot-xlnx/tools:$PATH"
    # Build the files the SD image needs with the vendor's own rules, target by target ("make all" would
    # also make the flash images and starts by wiping build/). The one step done differently is the FSBL:
    # the vendor's Vitis project flow needs an X server (Xvfb) even in batch mode, so the same "Zynq FSBL"
    # template is generated and compiled with HSI instead, and the bitstream is taken from the .xsa, giving
    # the two files sdimg expects.
    nice -n 10 make build/system_top.xsa
    if [ ! -f build/sdk/fsbl/Release/fsbl.elf ]; then
        rm -Rf build/sdk; mkdir -p build/sdk/fsbl/Release build/sdk/system_top/hw
        cat > build/fsbl_hsi.tcl <<'TCL'
hsi open_hw_design build/system_top.xsa
set cpu [lindex [hsi get_cells -filter {IP_TYPE==PROCESSOR}] 0]
hsi generate_app -hw [hsi current_hw_design] -os standalone -proc $cpu -app zynq_fsbl -compile -sw fsbl -dir build/sdk/fsbl_hsi
TCL
        # shellcheck disable=SC1090  # the settings file is given on the command line
        bash -c 'source "$1" && nice -n 10 xsct -nodisp build/fsbl_hsi.tcl' _ "$VIVADO_SETTINGS"
        cp build/sdk/fsbl_hsi/executable.elf build/sdk/fsbl/Release/fsbl.elf
        unzip -o -j build/system_top.xsa system_top.bit -d build/sdk/system_top/hw
    fi
    nice -n 10 make build/u-boot.elf build/uboot-env.txt build/uImage build/zynq-pluto-sdr.dtb \
        build/rootfs.cpio.gz build/LICENSE.html
    nice -n 10 make legal-info
    nice -n 10 make sdimg
    ls -la build_sdimg/ build/legal-info-*.tar.gz
    ;;
build-neutral)
    # As "build", but in a private mount namespace where WORK appears as /mnt/build, so no file in the
    # image or the source archive records the real build path or user. Needs unprivileged user
    # namespaces (util-linux unshare); nothing outside the namespace changes.
    VIVADO_SETTINGS=$4; SELF=$(readlink -f "$0")
    # shellcheck disable=SC2016  # $1..$6 belong to the inner bash, not to this one
    exec unshare -Urm bash -c 'mount -t tmpfs none /mnt && mkdir /mnt/build && mount --bind "$1" /mnt/build &&
        exec unshare --user --map-user="$2" --map-group="$3" bash "$4" build "$5" /mnt/build "$6"' \
        _ "$(cd "$WORK" && pwd)" "$(id -u)" "$(id -g)" "$SELF" "$BOARD_DIR" "$VIVADO_SETTINGS"
    ;;
*) sed -n 4,9p "$0"; exit 2 ;;
esac
