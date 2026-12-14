# Classic TTS engine harness: Linux test build.
#
# Links the system Unicorn if pkg-config finds it; otherwise falls back
# to the pip `unicorn` package (headers + libunicorn) from the spike
# venvs, which is what the Python reference harnesses use -- same
# Unicorn version on both sides makes sample-exact comparison fair.
# Override with: make UNICORN_DIR=/path/to/unicorn-package
# (a directory containing include/unicorn/unicorn.h and lib/libunicorn.*)
# or UNICORN_CFLAGS / UNICORN_LIBS directly. No Unicorn binaries are
# vendored into this tree; this is a local test build only.
#
# Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
# SPDX-License-Identifier: GPL-2.0-or-later

CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=c11
ENGINE   = ../Engine

UNICORN_DIR ?= $(firstword $(wildcard \
	../../classic-tts-spike/work/venv/lib/python*/site-packages/unicorn \
	../../classic-tts-spike/work/venv-sv/lib/python*/site-packages/unicorn))

ifeq ($(strip $(UNICORN_CFLAGS)$(UNICORN_LIBS)),)
ifneq ($(UNICORN_DIR),)
UNICORN_CFLAGS = -I$(UNICORN_DIR)/include
# pip ships libunicorn.so.2 with no .so symlink; link it by exact name
# and rpath so the test binary runs without LD_LIBRARY_PATH.
UNICORN_LIBS   = -L$(UNICORN_DIR)/lib -l:libunicorn.so.2 \
                 -Wl,-rpath,$(abspath $(UNICORN_DIR)/lib)
else
UNICORN_CFLAGS = $(shell pkg-config --cflags unicorn 2>/dev/null)
UNICORN_LIBS   = $(shell pkg-config --libs unicorn 2>/dev/null || echo -lunicorn)
endif
endif

ENGINE_SRC = $(ENGINE)/classic_engine.c $(ENGINE)/softvoice.c \
             $(ENGINE)/smoothtalker.c
HEADERS    = $(ENGINE)/include/classic_engine.h $(ENGINE)/classic_internal.h

all: engine_test

engine_test: engine_test.c $(ENGINE_SRC) $(HEADERS)
	$(CC) $(CFLAGS) -I$(ENGINE)/include $(UNICORN_CFLAGS) \
	    engine_test.c $(ENGINE_SRC) -o $@ $(UNICORN_LIBS) -lm -lpthread

# Syntax/warning check of the engine sources alone (no linking).
check:
	$(CC) $(CFLAGS) -I$(ENGINE)/include $(UNICORN_CFLAGS) \
	    -fsyntax-only $(ENGINE_SRC)

clean:
	rm -f engine_test

.PHONY: all check clean
