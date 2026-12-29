# SPDX-License-Identifier: Apache-2.0
BUILD_DIR ?= build
PREFIX ?= /usr/local
TARGET = $(BUILD_DIR)/mojito-pty
CFLAGS ?= -O2
CFLAGS += -std=c11 -Wall -Wextra -Werror -Wformat -Wformat-security -fPIE \
          -D_FORTIFY_SOURCE=3 -fstack-protector-strong
LDFLAGS += -Wl,-z,relro,-z,now -pie

.PHONY: all install clean check
all: $(TARGET)

$(TARGET): mojito-pty.c Makefile
	mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -s $< -o $@ -lutil

install: all
	install -D -m 0755 $(TARGET) $(DESTDIR)$(PREFIX)/bin/mojito-pty
	install -d -m 0755 $(DESTDIR)$(PREFIX)/lib/mojito-pty
	ln -sfn ../../bin/mojito-pty $(DESTDIR)$(PREFIX)/lib/mojito-pty/bash

check: all
	python3 -I ../../tools/test-gpu-terminal.py $(TARGET)

clean:
	rm -f $(TARGET)
