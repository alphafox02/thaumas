# PlutoSky R2: base firmware and its source

The release zip includes the board's Linux, U-Boot and root file system, built from public
sources with [tools/build-base-firmware.sh](../../tools/build-base-firmware.sh):

- ADI plutosdr-fw `v0.38` (`0359a0b9a474567ab658619f3edf53ac65594f5a`), with these submodule commits:
  - `analogdevicesinc/linux` `e14e351533f934047ba0473e836e561682ec67fe`
  - `analogdevicesinc/u-boot-xlnx` `90401ce9ce029e5563f4dface63914d42badf5bc`
  - `analogdevicesinc/buildroot` `f70f4aff40bcc16e3d9a920984d034ad108f4993`
  - `analogdevicesinc/hdl` `1978df2985ce230f3a50b717accd7066609866ec`
- OpenSourceSDRLab's board patch `firmware/source/plutosky-r2-plutosdr-fw-v0.38.patch` from
  [OpenSourceSDRLab/PlutoSky-R2](https://github.com/OpenSourceSDRLab/PlutoSky-R2) at commit `4b747f1`,
  applied unchanged.
- Our corrections in [patches/](patches/), applied after the vendor's patch: the Ethernet PHY's ID and
  its transmit clock delay in the Linux device tree (the patch file explains both).

Each release also publishes `thaumas-plutosky-7020-r2-<version>-base-source.tar.xz`. It holds every
repository above at the commit that was built, the vendor's patch, our patches, the source of every
root-file-system package and the build script.

Compared with the vendor's SD-card release ([PlutoSky-R2 v1.1](https://github.com/OpenSourceSDRLab/PlutoSky-R2/releases/tag/v1.1),
`PlutoSky-R2_SD-card-firmware_v0.38.zip`), the build has the same `uEnv.txt`, the same
root-file-system file list, and the same device tree apart from the two corrections. The compiled files
are not byte-identical: the build is not reproducible.

The Thaumas bitstream for this board is built on the same ADI hdl commit with the vendor's pin, clock and
Ethernet changes, with Vivado 2022.2.
