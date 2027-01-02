# SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
# Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

CC ?= cc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror -Wpedantic
CPPFLAGS := -I..

TARGET := test_npu40_core
SRCS := test_npu40_core.c ../npu40_core.c

.PHONY: all test clean

all: $(TARGET)

$(TARGET): $(SRCS) ../npu40_core.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(SRCS)

test: $(TARGET)
	./$(TARGET)

clean:
	rm -f $(TARGET)
