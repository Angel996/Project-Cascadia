# SPDX-License-Identifier: GPL-2.0-only
CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra -Werror -std=gnu11
APPLE := ../../patches/files/drivers/mtd/nand/apple
CORE := $(APPLE)/sftl_map.c $(APPLE)/sftl_mount.c $(APPLE)/sftl_format.c $(APPLE)/sftl_write.c $(APPLE)/sftl_lwvm.c

.PHONY: all test clean
all: vfltest lwvmgeometrytest writercowtest

vfltest: vfltest.c $(CORE) $(APPLE)/sftl.h $(APPLE)/sftl_port.h
	$(CC) $(CFLAGS) -I$(APPLE) -o $@ vfltest.c $(CORE)

lwvmgeometrytest: lwvmgeometrytest.c $(CORE) $(APPLE)/sftl.h $(APPLE)/sftl_port.h
	$(CC) $(CFLAGS) -I$(APPLE) -o $@ lwvmgeometrytest.c $(CORE)

writercowtest: writercowtest.c $(CORE) $(APPLE)/sftl.h $(APPLE)/sftl_port.h
	$(CC) $(CFLAGS) -I$(APPLE) -o $@ writercowtest.c $(CORE)

test: all
	./vfltest
	./lwvmgeometrytest
	./writercowtest

clean:
	rm -f vfltest lwvmgeometrytest writercowtest
