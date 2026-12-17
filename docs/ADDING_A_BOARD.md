# Adding a board

Thaumas can run on other Pluto-class boards: a Zynq-7020-class FPGA or larger, an AD9361/AD9363/AD9364 and an SD-card boot.

A board needs:

1. **A bitstream for that board.** The FPGA source is not public, so bitstreams are built by the
   Thaumas maintainers. To ask for a board, open an issue with: the board's name and revision, the
   FPGA part, the vendor's firmware source (patch or repository, with commits), its pin constraints
   and clocking, and whether you can test on hardware.
2. **A folder `boards/<board>/`** like `boards/plutosky-7020-r1/`: `board.conf`, `README.md` (with the
   sections the getting-started guide points to: Ports, Boot from SD, Power, Antenna and any firmware
   variants),
   `SOURCES.md` (the base firmware's sources and pins) and `uEnv-iri.txt` (the U-Boot lines
   that load the bitstream and the Thaumas RAM disk). If the vendor's firmware needs fixing, put the
   fixes in `patches/` as `patch -p1` files: the build applies them after the vendor's patch, and the
   release's source archive includes them (see `boards/plutosky-7020-r2/patches/`).
3. **A hardware test:** boot, capture for an hour, decode traffic, check the **Status** and **Network**
   sections of the page, and report the results in the pull request.

The host software (`common/`, `decoder/`) is shared by all boards. `board.conf` holds the build and
release settings. The board scripts and tools currently assume the PlutoSky's addresses (registers at
`0x43C10000`, the ring at `0x3C000000`, 32 MiB, `eth0`, `mmcblk0p1`); a board that differs there needs
those made configurable first. Please do that rather than copying the scripts.
