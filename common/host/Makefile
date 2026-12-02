# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
# Board tools: static ARMv7 hard-float binaries that run on any Pluto-class firmware.
# Needs the Debian/Ubuntu cross compiler (gcc-arm-linux-gnueabihf).
CC = arm-linux-gnueabihf-gcc
CFLAGS = -O2 -static -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard

all: iri_ring iri_sntp
iri_ring: iri_ring.c
	$(CC) $(CFLAGS) -o $@ $< -lm
iri_sntp: iri_sntp.c
	$(CC) $(CFLAGS) -o $@ $<
clean:
	rm -f iri_ring iri_sntp
