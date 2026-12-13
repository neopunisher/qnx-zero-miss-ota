# Cross-build the on-target programs for QNX 8.0 with the SDP's qcc.
#   source ~/qnx800/qnxsdp-env.sh && make -C target            (x86_64, QEMU)
#   make -C target ARCH=aarch64le                               (e.g. Raspberry Pi)
ARCH ?= x86_64
ifeq ($(ARCH),aarch64le)
QCC_TARGET = gcc_ntoaarch64le
else
QCC_TARGET = gcc_ntox86_64
endif
CC = qcc -V$(QCC_TARGET)
CFLAGS = -O2 -Wall -Wextra -std=gnu11
OUT = build/$(ARCH)
PROGS = $(OUT)/actuator $(OUT)/accd-v1 $(OUT)/accd-v2 $(OUT)/accd-v3bad $(OUT)/swapd $(OUT)/loadgen
HDRS = ota_proto.h accd_law.h dlog.h

all: $(PROGS)

$(OUT)/actuator: actuator.c $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< -lslog2 -lm
$(OUT)/accd-v1: accd.c $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -DACCD_VERSION=1 -o $@ $< -lslog2 -lm
$(OUT)/accd-v2: accd.c $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -DACCD_VERSION=2 -o $@ $< -lslog2 -lm
$(OUT)/accd-v3bad: accd.c $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -DACCD_VERSION=3 -DACCD_BUGGY -o $@ $< -lslog2 -lm
$(OUT)/swapd: swapd.c $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< -lslog2
$(OUT)/loadgen: loadgen.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $<

$(OUT):
	mkdir -p $@

clean:
	rm -rf build
.PHONY: all clean
