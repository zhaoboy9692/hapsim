UNAME_S ?= $(shell uname -s)
CC      ?= clang
AR      ?= ar
ZIG     ?= zig
CFLAGS  := -O2 -g -Wall -Wextra -Werror -Wno-unused-parameter -std=c11 -fPIC

BUILD_DIR ?= build
CORE_SRCS := elf_loader.c raw_rewrite.c napi_bridge.c ohos_media_gl.c ohos_vdec_vt.c ohos_ndk_stubs.c

ifeq ($(UNAME_S),Darwin)
  CFLAGS  += -D_DARWIN_C_SOURCE
  SRCS    := $(CORE_SRCS) shim_darwin.c musl_events.c musl_net.c
  LDFLAGS := -lpthread
  SHARED_LIB := $(BUILD_DIR)/libhapsim_elf.dylib
  SHARED_FLAGS := -dynamiclib -install_name @rpath/libhapsim_elf.dylib
else
  CFLAGS  += -D_GNU_SOURCE
  ifneq ($(findstring gcc,$(CC)),)
    CFLAGS += -Wno-format-truncation
  endif
  SRCS    := $(CORE_SRCS) shim_linux.c
  LDFLAGS := -Wl,--no-as-needed -lpthread -ldl -lm -Wl,--as-needed
  SHARED_LIB := $(BUILD_DIR)/libhapsim_elf.so
  SHARED_FLAGS := -shared -Wl,-soname,libhapsim_elf.so
endif

OHOS_COMPAT_INC := tests/ohos_compat_headers
OBJS            := $(patsubst %.c,$(BUILD_DIR)/%.o,$(SRCS))
STATIC_LIB      := $(BUILD_DIR)/libhapsim_elf.a
TEST_BIN        := $(BUILD_DIR)/test_runner
FIXTURE_SO      := $(BUILD_DIR)/libfixture_napi.so

.PHONY: all lib static test clean

all: lib

lib: $(STATIC_LIB) $(SHARED_LIB)

static: $(STATIC_LIB)

$(BUILD_DIR):
	@mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: %.c ohos_elf.h ohos_internal.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(STATIC_LIB): $(OBJS)
	$(AR) rcs $@ $^

$(SHARED_LIB): $(OBJS)
	$(CC) $(SHARED_FLAGS) -o $@ $^ $(LDFLAGS)

# 纯开源交叉编译 AArch64 musl C++ NAPI 测试夹具（零 SDK 依赖，支持 macOS & Linux ARM64）
$(FIXTURE_SO): tests/fixture_napi.cpp $(wildcard $(OHOS_COMPAT_INC)/*.h $(OHOS_COMPAT_INC)/*/*.h $(OHOS_COMPAT_INC)/*/*/*.h) | $(BUILD_DIR)
	@if command -v "$(ZIG)" >/dev/null 2>&1; then \
		$(ZIG) c++ -target aarch64-linux-musl -shared -fPIC -O2 -std=c++17 \
			-fno-emulated-tls -I$(OHOS_COMPAT_INC) \
			-Wl,-soname,libfixture_napi.so -Wl,--allow-shlib-undefined \
			$< -o $@; \
	else \
		echo "[warn] zig not found in PATH, skipping fixture cross-compile"; \
	fi

$(TEST_BIN): tests/test_runner.c $(STATIC_LIB) ohos_elf.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< $(STATIC_LIB) -o $@ $(LDFLAGS)

test: lib $(TEST_BIN) $(FIXTURE_SO)
	@./$(TEST_BIN) $(BUILD_DIR)

clean:
	@rm -rf $(BUILD_DIR)
