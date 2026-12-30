CC := clang
CFLAGS := -arch arm64 -O2 -Wall -Wextra -fPIC
RUNTIME_DIR ?= $(if $(HAPSIM_RUNTIME_DIR),$(HAPSIM_RUNTIME_DIR),$(abspath ../../../work/runtime/darwin-arm64))
TARGET := libhapsim_napi_hook.dylib
ADHOC_BIN := Previewer_adhoc

all: $(TARGET) $(ADHOC_BIN)

$(TARGET): napi_hook.c
	$(CC) $(CFLAGS) -dynamiclib -Wl,-undefined,dynamic_lookup -o $@ $<

# Local ad-hoc re-signed copy of standalone OpenHarmony runtime host
# Drops Hardened Runtime so DYLD_INSERT_LIBRARIES + __DATA,__interpose work cleanly.
$(ADHOC_BIN): $(RUNTIME_DIR)/Previewer
	cp "$(RUNTIME_DIR)/Previewer" $@
	chmod u+w $@
	install_name_tool -add_rpath "$(RUNTIME_DIR)" $@ 2>/dev/null || true
	codesign --force --sign - $@

clean:
	rm -f $(TARGET) $(ADHOC_BIN)

.PHONY: all clean
