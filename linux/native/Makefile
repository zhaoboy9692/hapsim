# Makefile for hapsim Linux ARM64 native components:
#   - libhapsim_linux_display.so  (DisplayBackend C ABI + HFB1 SHM + EGL/GBM probe + X11)
#   - librawslot.so               (initial-exec per-thread TLS slot for OHOS ELF loader)
#   - libhapsim_ohos_l1_shim.so   (user-space memfd ashmem + BRE-AL80 params + HiLog/JitSign)
#   - libhapsim_linux_engine.so   (EngineABI v1 host integrating ELF + Display + L1/L2 + Polyfills)
#   - hapsim_linux_selftest       (Display/SHM/PNG/TLS selftest)
#   - hapsim_linux_engine_cli     (EngineABI v1 CLI selftest)
#
# Native build on Linux ARM64 (RK3588 / Ubuntu / Debian / Docker linux/arm64):
#   make -C linux/native all test
#
# Cross-compile on Apple Silicon macOS (using Zig 0.14+ / 0.17+):
#   make -C linux/native CC="zig cc -target aarch64-linux-gnu.2.36" all

CC      ?= gcc
CC_IS_GCC := $(shell $(CC) --version 2>/dev/null | grep -qi 'Free Software Foundation' && echo 1)
CFLAGS  ?= -O2 -Wall -Wextra -Werror -Wno-unused-parameter $(if $(CC_IS_GCC),-Wno-format-truncation,) -std=c11 -fPIC -D_GNU_SOURCE
LDFLAGS ?= -ldl -lpthread

BUILD_DIR    := build
DISPLAY_SO   := $(BUILD_DIR)/libhapsim_linux_display.so
RAWSLOT_SO   := $(BUILD_DIR)/librawslot.so
L1_SHIM_SO   := $(BUILD_DIR)/libhapsim_ohos_l1_shim.so
ENGINE_SO    := $(BUILD_DIR)/libhapsim_linux_engine.so
SELFTEST_BIN := $(BUILD_DIR)/hapsim_linux_selftest
ENGINE_CLI   := $(BUILD_DIR)/hapsim_linux_engine_cli

DISPLAY_SRCS := hapsim_linux_display.c egl_backend.c
DISPLAY_OBJS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(DISPLAY_SRCS))

.PHONY: all clean test

all: $(DISPLAY_SO) $(RAWSLOT_SO) $(L1_SHIM_SO) $(ENGINE_SO) $(SELFTEST_BIN) $(ENGINE_CLI)

$(BUILD_DIR):
	@mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: %.c hapsim_shm.h ../../native/window/hapsim_window.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(DISPLAY_SO): $(DISPLAY_OBJS)
	$(CC) -shared -Wl,-soname,libhapsim_linux_display.so -Wl,-z,noexecstack -o $@ $^ $(LDFLAGS)

$(RAWSLOT_SO): rawslot.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -shared -Wl,-soname,librawslot.so -Wl,-z,noexecstack -o $@ $<

$(L1_SHIM_SO): ohos_l1_shim.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -shared -Wl,-soname,libhapsim_ohos_l1_shim.so -Wl,-z,noexecstack -o $@ $< -lpthread

$(ENGINE_SO): ark_headless_host.c hapsim_shm.h ../../prototypes/previewer/engine_abi.h ../../native/window/hapsim_window.h ../../native/elf/ohos_elf.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -shared -Wl,-soname,libhapsim_linux_engine.so -Wl,-z,noexecstack -o $@ $< $(LDFLAGS)

$(SELFTEST_BIN): linux_selftest.c $(DISPLAY_SO) hapsim_shm.h ../../native/window/hapsim_window.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< $(DISPLAY_SO) -Wl,-rpath,'$$ORIGIN' -o $@ $(LDFLAGS)

$(ENGINE_CLI): linux_engine_cli.c $(ENGINE_SO) ../../prototypes/previewer/engine_abi.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< $(ENGINE_SO) -Wl,-rpath,'$$ORIGIN' -o $@ $(LDFLAGS)

ELF_TEST_BIN := $(BUILD_DIR)/rk3588_elf_so_test
$(ELF_TEST_BIN): rk3588_elf_so_test.c ../../native/elf/ohos_elf.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< ../../native/elf/build/libhapsim_elf.so -Wl,-rpath,'$$ORIGIN/../../../native/elf/build' -o $@ $(LDFLAGS) -lm

test: all
	@LD_LIBRARY_PATH=$(BUILD_DIR) ./$(SELFTEST_BIN) $(RAWSLOT_SO)
	@LD_LIBRARY_PATH=$(BUILD_DIR) ./$(ENGINE_CLI)

clean:
	@rm -rf $(BUILD_DIR)
