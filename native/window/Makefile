CC      := clang
OBJC    := clang
CFLAGS  := -O2 -Wall -Wextra -Wno-unused-parameter -fPIC -std=c11
OBJCFLAGS := -O2 -Wall -Wextra -Wno-unused-parameter -fPIC -fobjc-arc
FRAMEWORKS := -framework Cocoa -framework QuartzCore -framework IOSurface \
              -framework CoreGraphics -framework ImageIO -framework UniformTypeIdentifiers \
              -framework AVFoundation -framework CoreVideo -framework CoreMedia \
              -framework WebKit

TARGET_LIB  := libhapsim_window.dylib
TARGET_TEST := test_window

.PHONY: all test clean

all: $(TARGET_LIB)

$(TARGET_LIB): hapsim_window.m hapsim_window.h
	$(OBJC) $(OBJCFLAGS) -dynamiclib -install_name @rpath/$(TARGET_LIB) \
		-o $@ hapsim_window.m $(FRAMEWORKS)

$(TARGET_TEST): test_window.c $(TARGET_LIB) hapsim_window.h
	$(CC) $(CFLAGS) -o $@ test_window.c -L. -lhapsim_window -Wl,-rpath,@executable_path

test: $(TARGET_TEST)
	./$(TARGET_TEST)

clean:
	rm -f $(TARGET_LIB) $(TARGET_TEST) *.o
