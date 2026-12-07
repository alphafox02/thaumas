# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
CC ?= cc
CFLAGS ?= -O2 -std=c11 -Wall -Wextra -Wpedantic
PYTHON ?= python3
PKG_CONFIG ?= pkg-config
ACARS_CFLAGS ?= $(shell $(PKG_CONFIG) --cflags libacars-2)
ACARS_LIBS ?= $(shell $(PKG_CONFIG) --libs libacars-2)
BUILD_DIR ?= .
TEST_RUNNER ?=
DECODER = $(BUILD_DIR)/thaumas-decoder
MOCK_TEST = $(BUILD_DIR)/test-live-ring
PPS_TEST = $(BUILD_DIR)/test-pps-clock
IRA_FEED_TEST = $(BUILD_DIR)/test-ira-feed
OBJECTS = $(addprefix $(BUILD_DIR)/,fpga_ring.o replay.o offline_decode.o live_ring.o live_device.o decode_worker.o feeder.o status.o pps_clock.o ira_feed.o)

.PHONY: all check clean lint sanitize

# Coding standard (lint): clang-format, gcc -fanalyzer, clang-tidy, shellcheck and ruff, configured by
# .clang-format, .clang-tidy and ruff.toml. The tools come from pip (clang-format clang-tidy
# shellcheck-py ruff); point these at them if they are not on PATH.
CLANG_FORMAT ?= clang-format
CLANG_TIDY ?= clang-tidy
SHELLCHECK ?= shellcheck
RUFF ?= ruff
LINT_CFLAGS = -std=c11 -O2 -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wconversion -Wstrict-prototypes \
	-Wmissing-prototypes -Wundef -Werror
# libacars' headers are checked as system headers (they declare functions without prototypes).
LINT_ACARS_CFLAGS = $(patsubst -I%,-isystem %,$(ACARS_CFLAGS))
C_SOURCES = $(wildcard *.c)
# Analysed with the decoder: the tests and tools, except the board-only tools/pluto-*.c (cross-compiled; some
# need arm_neon.h).
LINT_SOURCES = $(C_SOURCES) $(wildcard tests/*.c) $(filter-out tools/pluto-%,$(wildcard tools/*.c))
ALL_C = $(wildcard *.c *.h tests/*.c tools/*.c)
SANITIZE_FLAGS = -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all

all: $(DECODER)

$(DECODER): $(OBJECTS)
	$(CC) $(LDFLAGS) -o "$@" $^ $(ACARS_LIBS) -lm -lrt -pthread $(LDLIBS)

# Header dependencies come from the compiler (-MMD -MP: one .d file next to each output).
DEPFLAGS = -MMD -MP

$(BUILD_DIR)/%.o: %.c
	mkdir -p "$(BUILD_DIR)"
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DEPFLAGS) -c -o "$@" "$<"

$(BUILD_DIR)/offline_decode.o: override CPPFLAGS += $(ACARS_CFLAGS)

$(MOCK_TEST): tests/test_live_ring.c $(BUILD_DIR)/fpga_ring.o $(BUILD_DIR)/live_ring.o $(BUILD_DIR)/offline_decode.o $(BUILD_DIR)/decode_worker.o $(BUILD_DIR)/feeder.o $(BUILD_DIR)/status.o $(BUILD_DIR)/pps_clock.o
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DEPFLAGS) -MF "$@.d" -MT "$@" $(LDFLAGS) -I. -o "$@" $(filter %.c %.o,$^) $(ACARS_LIBS) -lm -lrt -pthread $(LDLIBS)

$(PPS_TEST): tests/test_pps_clock.c $(BUILD_DIR)/pps_clock.o
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DEPFLAGS) -MF "$@.d" -MT "$@" $(LDFLAGS) -I. -o "$@" $(filter %.c %.o,$^) -lm $(LDLIBS)

$(IRA_FEED_TEST): tests/test_ira_feed.c $(BUILD_DIR)/ira_feed.o $(BUILD_DIR)/feeder.o
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DEPFLAGS) -MF "$@.d" -MT "$@" $(LDFLAGS) -I. -o "$@" $(filter %.c %.o,$^) -lm -pthread $(LDLIBS)

-include $(OBJECTS:.o=.d) $(MOCK_TEST).d $(PPS_TEST).d $(IRA_FEED_TEST).d

check: $(DECODER) $(MOCK_TEST) $(PPS_TEST) $(IRA_FEED_TEST)
	$(TEST_RUNNER) "$(abspath $(MOCK_TEST))"
	$(TEST_RUNNER) "$(abspath $(PPS_TEST))"
	$(TEST_RUNNER) "$(abspath $(IRA_FEED_TEST))"
	THAUMAS_TEST_DECODER="$(abspath $(DECODER))" THAUMAS_TEST_RUNNER="$(TEST_RUNNER)" $(PYTHON) -B -m unittest discover -s tests

lint:
	$(CLANG_FORMAT) --dry-run -Werror $(ALL_C)
	for f in $(LINT_SOURCES); do $(CC) $(LINT_CFLAGS) -fanalyzer $(LINT_ACARS_CFLAGS) -I. -c "$$f" -o /dev/null || exit 1; done
	$(CLANG_TIDY) --quiet --warnings-as-errors='*' $(LINT_SOURCES) -- -std=c11 $(ACARS_CFLAGS) -I.
	$(SHELLCHECK) -x $$(grep -lE '^#!.*[/ ](ba)?sh$$' $$(find . -path ./build -prune -o -type f -name '*.sh' -print))
	$(RUFF) check .

# The tests under AddressSanitizer and UndefinedBehaviorSanitizer (leaks included), in their own build directory.
sanitize:
	$(MAKE) check BUILD_DIR=build/sanitize CFLAGS='-O1 -g -std=c11 $(SANITIZE_FLAGS)' LDFLAGS='$(SANITIZE_FLAGS)'

clean:
	$(RM) $(DECODER) $(MOCK_TEST) $(PPS_TEST) $(IRA_FEED_TEST) $(OBJECTS) $(OBJECTS:.o=.d) $(MOCK_TEST).d $(PPS_TEST).d \
		$(IRA_FEED_TEST).d
