# Build QNX 8.0 target binaries with QNX SDP 8.0:
#   source ~/qnx800/qnxsdp-env.sh && make -C qnx
# Run portable host unit & SJA1000 hardware-emulator tests (macOS/Linux):
#   make -C qnx test

ifeq ($(origin CC),default)
CC := qcc
endif

HOST_CC ?= cc
VARIANT ?= gcc_ntox86_64
CFLAGS  += -V$(VARIANT) -std=gnu11 -O2 -Wall -Wextra -Werror
HOST_CFLAGS := -std=gnu11 -O2 -Wall -Wextra -Werror

OUT  := build
BINS := $(addprefix $(OUT)/,dev-can-pci cansend candump canstat can_gateway)

CORE_SRCS := sja1000.c can_ring.c
CORE_HDRS := can_abi.h sja1000.h can_ring.h

all: $(BINS)

$(OUT)/dev-can-pci: dev_can_pci.c $(CORE_SRCS) $(CORE_HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ dev_can_pci.c $(CORE_SRCS) -lpci

$(OUT)/cansend: cansend.c can_abi.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ cansend.c

$(OUT)/candump: candump.c can_abi.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ candump.c

$(OUT)/canstat: canstat.c can_abi.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ canstat.c

$(OUT)/can_gateway: can_gateway.c can_abi.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ can_gateway.c -lsocket

$(OUT):
	mkdir -p $@

test: | $(OUT)
	$(HOST_CC) $(HOST_CFLAGS) $(CORE_SRCS) test/sja1000_emu.c test/test_pcican.c -o $(OUT)/test_pcican
	$(OUT)/test_pcican
	$(HOST_CC) $(HOST_CFLAGS) -fsyntax-only cansend.c candump.c

clean:
	rm -rf $(OUT)

.PHONY: all test clean
