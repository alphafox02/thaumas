# Contributing

Contributions are welcome: bug reports, fixes, new boards, documentation.

- **Licence.** The source in this repository is licensed under the GNU General Public License,
  version 3 or (at your option) any later version ([COPYING](COPYING)). By contributing you agree that
  your contribution is licensed the same way.
- **Sign-off.** Add a `Signed-off-by: Your Name <email>` line to each commit (`git commit -s`). It
  certifies the [Developer Certificate of Origin](https://developercertificate.org/): that you wrote
  the change or otherwise have the right to submit it under this licence.
- **The FPGA.** The FPGA source is not public, so changes to the bitstream cannot be accepted as pull
  requests. Report FPGA problems as issues, with the board, the bitstream version and what you saw.
- **New boards:** see [docs/ADDING_A_BOARD.md](docs/ADDING_A_BOARD.md).
- **Tests.** Describe how you tested, and on which board, in the pull request.
- **Code style.** C is C11, formatted with clang-format ([.clang-format](.clang-format)) and free of
  compiler, `gcc -fanalyzer` and clang-tidy ([.clang-tidy](.clang-tidy)) warnings. Shell scripts are POSIX
  `sh` (they run under BusyBox on the board) and pass ShellCheck. Python passes ruff. Where a check is
  wrong about a line, silence it on that line and say why.
- **Checks.** [tools/check.sh](tools/check.sh) runs all of the above. It needs libacars 2.2.3 where
  `pkg-config` finds it (see "Building and testing"); `SKIP_DECODER=1` checks everything else. The
  tools install without root, at the versions CI uses:

  ```
  python3 -m venv ~/.venvs/thaumas
  ~/.venvs/thaumas/bin/pip install clang-format==23.1.5 clang-tidy==23.1.6 shellcheck-py==0.11.0.1 ruff==0.17.6
  PATH=~/.venvs/thaumas/bin:$PATH tools/check.sh
  ```

## Building and testing

Known to work on Ubuntu 24.04 (GCC 13.3). The same steps run in CI
([.github/workflows/checks.yml](.github/workflows/checks.yml)) on every push and pull request.

```
sudo apt-get install cmake pkg-config gcc-arm-linux-gnueabihf libc6-dev-armhf-cross
curl -fsSL -o libacars-v2.2.3.tar.gz https://codeload.github.com/szpajder/libacars/tar.gz/refs/tags/v2.2.3
decoder/tools/build-libacars-host.sh libacars-v2.2.3.tar.gz ~/libacars-2.2.3   # checks the SHA-256
export PKG_CONFIG_PATH=~/libacars-2.2.3/lib/pkgconfig

make -C decoder check       # the decoder and its tests
make -C decoder sanitize    # the same tests under AddressSanitizer and UndefinedBehaviorSanitizer
make -C common/host         # iri_ring and iri_sntp for the board (static ARM)
```

The board's decoder binary is built with `decoder/tools/build-armhf.sh`, which also runs the tests
under `qemu-arm`: see [decoder/README.md](decoder/README.md). Changes to decoding must give the same
frames and messages as before on the test recordings; say in the pull request how you checked.

## Security

Report security problems privately: see [SECURITY.md](SECURITY.md).
