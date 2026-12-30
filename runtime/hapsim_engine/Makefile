# Makefile for standalone single-process OpenHarmony engine host (runtime/hapsim_engine)

RUNTIME_DIR ?= $(if $(HAPSIM_RUNTIME_DIR),$(HAPSIM_RUNTIME_DIR),$(abspath ../../work/runtime/darwin-arm64))
BUILD_DIR := build
ENGINE_DYLIB := $(BUILD_DIR)/libhapsim_engine.dylib
TEST_BIN := $(BUILD_DIR)/test_engine_abi

CC := clang
CXX := clang++
CFLAGS := -O2 -Wall -Wextra -Werror -arch arm64
CXXFLAGS := -std=c++17 -O2 -Wall -Wextra -Werror -fPIC -arch arm64

ENGINE_LDFLAGS := -dynamiclib -arch arm64 \
	-Wl,-rpath,@loader_path \
	-Wl,-rpath,$(RUNTIME_DIR) \
	-Wl,-install_name,@rpath/libhapsim_engine.dylib

.PHONY: all test clean

all: $(ENGINE_DYLIB) $(TEST_BIN)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(ENGINE_DYLIB): hapsim_engine.cpp ../../prototypes/previewer/engine_abi.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -o $@ hapsim_engine.cpp $(ENGINE_LDFLAGS)
	codesign --force --sign - $@

$(TEST_BIN): test_engine_abi.c $(ENGINE_DYLIB) ../../prototypes/previewer/engine_abi.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ test_engine_abi.c -L$(BUILD_DIR) -lhapsim_engine \
		-Wl,-rpath,@executable_path -Wl,-rpath,$(RUNTIME_DIR)
	codesign --force --sign - $@

test: $(TEST_BIN)
	HAPSIM_RUNTIME_DIR="$(RUNTIME_DIR)" ./$(TEST_BIN)

clean:
	rm -rf $(BUILD_DIR)
