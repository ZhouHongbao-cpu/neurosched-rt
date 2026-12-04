# SPDX-License-Identifier: GPL-2.0
# NeuroSched-RT Linux 6.12+ / openEuler sched_ext (SCX) 内核态与控制面标准构建脚本
#
# 依赖工具 (Linux 6.12+ / openEuler 真机):
#   clang >= 17, llvm, bpftool >= 7.4, libbpf-dev, pkg-config, gcc
#
# 宿主机静态审计测试 (Windows MinGW-W64 / Linux 均支持):
#   make host-audit

CLANG       ?= clang
CC          ?= gcc
BPFTOOL     ?= bpftool
PKG_CONFIG  ?= pkg-config

ARCH        := $(shell uname -m | sed 's/x86_64/x86/' | sed 's/aarch64/arm64/' | sed 's/riscv64/riscv/')
BTF_VMLINUX ?= /sys/kernel/btf/vmlinux

BUILD_DIR   := build
VMLINUX_H   := $(BUILD_DIR)/vmlinux.h
BPF_OBJ     := $(BUILD_DIR)/scx_neurosched.bpf.o
BPF_SKEL    := $(BUILD_DIR)/scx_neurosched.skel.h
USER_BIN    := $(BUILD_DIR)/scx_neurosched
AUDIT_BIN   := $(BUILD_DIR)/bpf_host_audit

BPF_CFLAGS  := -O2 -g -target bpf -mcpu=v3 -D__TARGET_ARCH_$(ARCH) \
               -I$(BUILD_DIR) -Iinclude \
               -Wall -Wextra -Werror \
               -Wno-unused-value -Wno-pointer-sign -Wno-compare-distinct-pointer-types

USER_CFLAGS := -O2 -g -std=c11 -Wall -Wextra -Werror \
               -I$(BUILD_DIR) -Iinclude \
               $(shell $(PKG_CONFIG) --cflags libbpf 2>/dev/null)
USER_LIBS   := $(shell $(PKG_CONFIG) --libs libbpf 2>/dev/null || echo "-lbpf -lelf -lz")

AUDIT_CFLAGS := -O2 -std=c11 -Wall -Wextra -Werror -Iinclude

.PHONY: all bpf user host-audit clean

all: $(USER_BIN)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

# 1. 从当前运行的 Linux 6.12+ 内核 BTF 导出 CO-RE vmlinux.h
$(VMLINUX_H): | $(BUILD_DIR)
	@if [ ! -f "$(BTF_VMLINUX)" ]; then \
		echo "ERROR: $(BTF_VMLINUX) not found. Ensure CONFIG_DEBUG_INFO_BTF=y and CONFIG_SCHED_EXT=y."; \
		exit 1; \
	fi
	$(BPFTOOL) btf dump file $(BTF_VMLINUX) format c > $@

# 2. 编译 eBPF sched_ext 内核态调度器字节码
$(BPF_OBJ): scx_neurosched.bpf.c include/neuro_abi.h include/scx_compat.bpf.h $(VMLINUX_H)
	$(CLANG) $(BPF_CFLAGS) -c scx_neurosched.bpf.c -o $@
	llvm-strip -g $@ 2>/dev/null || true

# 3. 生成 libbpf BPF Skeleton 头文件
$(BPF_SKEL): $(BPF_OBJ)
	$(BPFTOOL) gen skeleton $< > $@

bpf: $(BPF_SKEL)

# 4. 编译 libbpf 用户态加载器与控制面
$(USER_BIN): scx_neurosched_user.c include/neuro_abi.h $(BPF_SKEL)
	$(CC) $(USER_CFLAGS) scx_neurosched_user.c -o $@ $(USER_LIBS) -lpthread

user: $(USER_BIN)

# 5. 宿主机 C11 静态 ABI 与逻辑桩测试（无需 Linux 内核源码树，Windows/Linux 均可一键验证）
host-audit: tests/bpf_host_audit.c include/neuro_abi.h | $(BUILD_DIR)
	$(CC) $(AUDIT_CFLAGS) tests/bpf_host_audit.c -o $(AUDIT_BIN)
	./$(AUDIT_BIN)

clean:
	rm -rf $(BUILD_DIR)
