# PlutoSky 7020 R1: base firmware and its source

The release zip includes the board's Linux, U-Boot and root file system, built from public
sources with [tools/build-base-firmware.sh](../../tools/build-base-firmware.sh):

- ADI plutosdr-fw `v0.38` (`0359a0b9a474567ab658619f3edf53ac65594f5a`), with these submodule commits:
  - `analogdevicesinc/linux` `e14e351533f934047ba0473e836e561682ec67fe`
  - `analogdevicesinc/u-boot-xlnx` `90401ce9ce029e5563f4dface63914d42badf5bc`
  - `analogdevicesinc/buildroot` `f70f4aff40bcc16e3d9a920984d034ad108f4993`
  - `analogdevicesinc/hdl` `1978df2985ce230f3a50b717accd7066609866ec`
- OpenSourceSDRLab's board patch `firmware/source/plutosky-7020-plutosdr-fw-v0.38.patch` from
  [OpenSourceSDRLab/PlutoSky-R1](https://github.com/OpenSourceSDRLab/PlutoSky-R1) at commit `de2625e`,
  applied unchanged.

Each release also publishes `thaumas-plutosky-7020-r1-<version>-base-source.tar.xz`. It holds every
repository above at the commit that was built, the patch, the source of every root-file-system package
and the build script.

The vendor's own SD-card release ([PlutoSky-R1 v1.0](https://github.com/OpenSourceSDRLab/PlutoSky-R1/releases/tag/v1.0),
`PlutoSky-7020_SD-card-firmware_v0.38.zip`) is built from the same sources, and the Thaumas build
matches it: the root file systems hold the same files, and the device tree differs only in the
board's model string.

The Thaumas bitstream for this board is built on the same ADI hdl commit with the vendor's pin and clock
changes, with Vivado 2022.2.
