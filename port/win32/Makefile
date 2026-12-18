# Enclave Win32 compatibility runtime -- convenience wrapper.
#
# The real driver is src/maketest.py (Python is always available in this
# workspace; GNU make is not).  These targets just document the commands.
#
#   make            # host unit test (x86-64 Windows, freestanding)
#   make android    # + compile every shim source for aarch64-linux-android
#   make inventory  # regenerate inventory.md / imports.json
#   make check      # fail if the inventory is stale
#   make clean

PYTHON  ?= python
NDK_DIR  = ../toolchain/sdk/ndk/28.2.13676358/android-ndk-r28c
CLANG    = $(NDK_DIR)/toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe
INC      = -Iinclude -I../srec/runtime
SRC      = src/kernel32.c src/user32.c src/os_port.c

.PHONY: all test android inventory check clean distclean

all: test

test:
	$(PYTHON) src/maketest.py

android:
	$(PYTHON) src/maketest.py --android

inventory:
	$(PYTHON) src/gen_imports.py

check:
	$(PYTHON) src/gen_imports.py --check

# compile-only sanity check of one translation unit for the APK target
one:
	$(CLANG) --target=aarch64-linux-android24 \
	  --sysroot=$(NDK_DIR)/toolchains/llvm/prebuilt/windows-x86_64/sysroot \
	  -std=c99 -O2 -ffreestanding -fPIC -Wall -Wextra -Wno-unused-parameter \
	  $(INC) -c src/kernel32.c -o build/kernel32.aarch64.o

clean:
	-rm -rf build/win32_test.exe build/*.host.obj build/*.aarch64.o \
	       win32_registry.ini win32test
