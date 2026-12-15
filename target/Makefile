# SentinelRT target build (QNX SDP 8.0).
#
#   source ~/qnx800/qnxsdp-env.sh          # puts qcc on PATH, sets QNX_TARGET
#   make                                    # aarch64le: QEMU on Apple Silicon or Pi 5 (default)
#   make ARCH=x86_64                        # QEMU x86_64 on an Intel/AMD host
#   make deploy TARGET_HOST=192.168.122.10  # scp binaries + scripts to target
#
ARCH        ?= aarch64le
CC          := qcc -Vgcc_nto$(ARCH)
CFLAGS      ?= -O2 -g -Wall -Wextra -std=gnu11
LDLIBS      := -lm
OUT         := build/$(ARCH)
TARGET_HOST ?= qnx-target
TARGET_DIR  ?= /tmp/sentinel

COMMON_SRC  := common/sentinel.c common/sha256.c
COMMON_HDR  := common/sentinel.h common/protocol.h common/world.h common/sha256.h
BINS        := sentinel-supervisor control_loop perception cpu_hog sentinel-http safety_gate worldctl

all: $(addprefix $(OUT)/,$(BINS))

$(OUT):
	mkdir -p $@

SUP_SRC     := supervisor/supervisor.c supervisor/rollout.c supervisor/devctl.c supervisor/forecast.c
$(OUT)/sentinel-supervisor: $(SUP_SRC) supervisor/supervisor.h $(COMMON_SRC) $(COMMON_HDR) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(SUP_SRC) $(COMMON_SRC) $(LDLIBS)

# QNX: socket functions live in libsocket
$(OUT)/sentinel-http: tools/sentinel_http.c common/world.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< -lsocket

$(OUT)/worldctl: tools/worldctl.c common/world.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ $<

$(OUT)/%: workloads/%.c $(COMMON_SRC) $(COMMON_HDR) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< $(COMMON_SRC) $(LDLIBS)

deploy: all
	ssh root@$(TARGET_HOST) "mkdir -p $(TARGET_DIR)/bin"
	scp $(addprefix $(OUT)/,$(BINS)) root@$(TARGET_HOST):$(TARGET_DIR)/bin/
	scp scripts/*.sh ../build/sentinel.conf root@$(TARGET_HOST):$(TARGET_DIR)/

clean:
	rm -rf build

.PHONY: all deploy clean
