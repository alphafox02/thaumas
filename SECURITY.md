# Security

Please report security problems privately, not in a public issue: use **Report a vulnerability** on
this repository's **Security** tab. Include the board, the release version and how to reproduce the
problem. I'll answer as soon as I can, and a fix goes out in a new release, with credit if you want it.

In scope: the decoder, the board tools and scripts, the status page and the release packaging in this
repository. Problems in the base firmware (Linux, U-Boot, the root file system) belong to their
upstream projects, but tell me as well if a Thaumas release ships an affected version.

The board is meant for a trusted local network. Its status page is plain HTTP, so by default it accepts
changes only over USB; see "Before you deploy" in the [README](README.md).
