# Makefile for native/bridge/libhapsim_bridge.dylib, libhapsim_img.dylib, Previewer_adhoc & patched libark_jsruntime.dylib
# Uses standalone open-source runtime bundle (HAPSIM_RUNTIME_DIR or ../../work/runtime/darwin-arm64).

RUNTIME_DIR ?= $(if $(HAPSIM_RUNTIME_DIR),$(HAPSIM_RUNTIME_DIR),$(abspath ../../work/runtime/darwin-arm64))
BUILD_DIR := build
BRIDGE_DYLIB := $(BUILD_DIR)/libhapsim_bridge.dylib
BRIDGE_SYMLINK := libhapsim_bridge.dylib
IMG_DYLIB := $(BUILD_DIR)/libhapsim_img.dylib
PREVIEWER_ADHOC := $(BUILD_DIR)/Previewer_adhoc
ARK_JSRUNTIME_DYLIB := $(BUILD_DIR)/libark_jsruntime.dylib

CC := clang
CXX := clang++
CFLAGS := -O2 -Wall -Wextra -Werror -fPIC -arch arm64
CXXFLAGS := -std=c++17 -O2 -Wall -Wextra -Werror -fPIC -arch arm64
OBJCXXFLAGS := -std=c++17 -ObjC++ -fobjc-arc -O2 -Wall -Wextra -Werror -fPIC -arch arm64

BRIDGE_LDFLAGS := -dynamiclib -arch arm64 \
	-L$(RUNTIME_DIR) -lpreviewer_window -lace_compatible -lark_jsruntime -lrender_service_base -lrender_service_client -l2d_graphics -luv -lide_extension -lhmicuuc -lglobal_resmgr_mac -lcrypto_openssl -lcurl_shared -lz \
	-framework Foundation -framework Network -framework Security -framework Cocoa -framework WebKit -framework ImageIO -framework CoreGraphics -framework JavaScriptCore \
	-Wl,-rpath,@loader_path \
	-Wl,-rpath,$(RUNTIME_DIR) \
	-Wl,-install_name,@rpath/libhapsim_bridge.dylib

IMG_LDFLAGS := -dynamiclib -arch arm64 \
	-Wl,-install_name,@rpath/libhapsim_img.dylib \
	-framework ImageIO -framework CoreGraphics -framework CoreFoundation

.PHONY: all clean check

all: $(BRIDGE_DYLIB) $(BRIDGE_SYMLINK) $(IMG_DYLIB) $(PREVIEWER_ADHOC) $(ARK_JSRUNTIME_DYLIB)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/hapsim_net.o: hapsim_net.mm ../elf/ohos_elf.h | $(BUILD_DIR)
	$(CXX) $(OBJCXXFLAGS) -c -o $@ hapsim_net.mm

$(BUILD_DIR)/hapsim_nav_route.o: hapsim_nav_route.mm | $(BUILD_DIR)
	$(CXX) $(OBJCXXFLAGS) -c -o $@ hapsim_nav_route.mm

$(BUILD_DIR)/hapsim_video.o: hapsim_video.mm ../elf/ohos_elf.h | $(BUILD_DIR)
	$(CXX) $(OBJCXXFLAGS) -c -o $@ hapsim_video.mm

$(BUILD_DIR)/hapsim_webview.o: hapsim_webview.mm ../elf/ohos_elf.h | $(BUILD_DIR)
	$(CXX) $(OBJCXXFLAGS) -c -o $@ hapsim_webview.mm

$(BUILD_DIR)/hapsim_media_crypto.o: hapsim_media_crypto.mm ../elf/ohos_elf.h | $(BUILD_DIR)
	$(CXX) $(OBJCXXFLAGS) -c -o $@ hapsim_media_crypto.mm

$(BUILD_DIR)/hapsim_shm_export.o: hapsim_shm_export.cpp hapsim_shm.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -c -o $@ hapsim_shm_export.cpp

$(BUILD_DIR)/hapsim_concurrency.o: hapsim_concurrency.cpp ../elf/ohos_elf.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -c -o $@ hapsim_concurrency.cpp

$(BRIDGE_DYLIB): hapsim_bridge.cpp $(BUILD_DIR)/hapsim_net.o $(BUILD_DIR)/hapsim_nav_route.o $(BUILD_DIR)/hapsim_video.o $(BUILD_DIR)/hapsim_webview.o $(BUILD_DIR)/hapsim_media_crypto.o $(BUILD_DIR)/hapsim_shm_export.o $(BUILD_DIR)/hapsim_concurrency.o ../elf/ohos_elf.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -o $@ hapsim_bridge.cpp $(BUILD_DIR)/hapsim_net.o $(BUILD_DIR)/hapsim_nav_route.o $(BUILD_DIR)/hapsim_video.o $(BUILD_DIR)/hapsim_webview.o $(BUILD_DIR)/hapsim_media_crypto.o $(BUILD_DIR)/hapsim_shm_export.o $(BUILD_DIR)/hapsim_concurrency.o $(BRIDGE_LDFLAGS)
	codesign --force --sign - $@

$(BRIDGE_SYMLINK): $(BRIDGE_DYLIB)
	ln -sfn $(BRIDGE_DYLIB) $@

$(IMG_DYLIB): hapsim_img.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ hapsim_img.c $(IMG_LDFLAGS)
	codesign --force --sign - $@

$(PREVIEWER_ADHOC): $(RUNTIME_DIR)/Previewer | $(BUILD_DIR)
	@test -f "$(RUNTIME_DIR)/Previewer" || { echo "ERROR: standalone runtime missing at $(RUNTIME_DIR). Run: bash ../../runtime/build-openharmony-runtime.sh" >&2; exit 1; }
	cp -f "$(RUNTIME_DIR)/Previewer" $@
	chmod +w $@
	install_name_tool -add_rpath "$(RUNTIME_DIR)" $@ 2>/dev/null || true
	codesign --force --sign - $@

$(ARK_JSRUNTIME_DYLIB): $(RUNTIME_DIR)/libark_jsruntime.dylib patch_ark_jsruntime.py | $(BUILD_DIR)
	python3 patch_ark_jsruntime.py --src "$(RUNTIME_DIR)/libark_jsruntime.dylib" --dst $@

check: all
	otool -L $(BRIDGE_DYLIB)
	otool -L $(IMG_DYLIB)
	codesign -dv $(BRIDGE_DYLIB) 2>&1 | grep -E "Identifier|Signature|flags" || true
	codesign -dv $(PREVIEWER_ADHOC) 2>&1 | grep -E "Identifier|Signature|flags" || true
	python3 patch_ark_jsruntime.py --src "$(RUNTIME_DIR)/libark_jsruntime.dylib" --dst $(ARK_JSRUNTIME_DYLIB) --verify

clean:
	rm -rf $(BUILD_DIR) $(BRIDGE_SYMLINK)
