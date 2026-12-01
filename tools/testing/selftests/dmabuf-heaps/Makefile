# SPDX-License-Identifier: GPL-2.0
CFLAGS += -static -O3 -Wl,-no-as-needed -Wall $(KHDR_INCLUDES)

TEST_GEN_PROGS = dmabuf-heap dmabuf-heap-recycle
TEST_GEN_PROGS_EXTENDED = dmabuf-heap-recycle-bench

include ../lib.mk
