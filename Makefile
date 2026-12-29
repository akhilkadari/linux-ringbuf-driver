KDIR  ?= /lib/modules/$(shell uname -r)/build
BUILD := build
CC       ?= cc
CXX      ?= c++
CLANG    ?= clang
BPFTOOL  ?= bpftool
CFLAGS   := -O2 -g -Wall -Wextra
CXXFLAGS := -std=c++20 -O2 -g -Wall -Wextra -pthread
CPPFLAGS := -Idriver -Ilib
BPF_ARCH := $(shell uname -m | sed 's/x86_64/x86/;s/aarch64/arm64/')

.PHONY: all module user profiler load unload test bench profile check clean

all: module user profiler

module:
	$(MAKE) -C $(KDIR) M=$(CURDIR)/driver modules

user: $(BUILD)/ringdev_test $(BUILD)/ringdev_bench
profiler: $(BUILD)/ringprof

$(BUILD):
	mkdir -p $@

$(BUILD)/ringdev_test: tests/ringdev_test.cpp lib/ringdev.hpp driver/ringdev_uapi.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

$(BUILD)/ringdev_bench: bench/ringdev_bench.cpp lib/ringdev.hpp driver/ringdev_uapi.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< -o $@

# CO-RE: vmlinux.h describes the running kernel, and libbpf relocates field accesses
# when the program is loaded on another one.
$(BUILD)/vmlinux.h: | $(BUILD)
	$(BPFTOOL) btf dump file /sys/kernel/btf/vmlinux format c > $@.tmp && mv $@.tmp $@

$(BUILD)/ringprof.bpf.o: profiler/ringprof.bpf.c profiler/ringprof.h $(BUILD)/vmlinux.h
	$(CLANG) -g -O2 -Wall -target bpf -D__TARGET_ARCH_$(BPF_ARCH) -I$(BUILD) -Iprofiler -c $< -o $@

$(BUILD)/ringprof.skel.h: $(BUILD)/ringprof.bpf.o
	$(BPFTOOL) gen skeleton $< name ringprof_bpf > $@.tmp && mv $@.tmp $@

$(BUILD)/ringprof: profiler/ringprof.c profiler/ringprof.h $(BUILD)/ringprof.skel.h
	$(CC) $(CFLAGS) -I$(BUILD) -Iprofiler $< -o $@ -lbpf

load: module
	sudo insmod driver/ringdev.ko

unload:
	sudo rmmod ringdev

test: user
	sudo $(BUILD)/ringdev_test

bench: user
	sudo $(BUILD)/ringdev_bench

profile: user profiler
	sudo $(BUILD)/ringprof -- $(BUILD)/ringdev_bench

# Kernel coding style and static analysis. checkpatch.pl ships with the headers.
check:
	$(KDIR)/scripts/checkpatch.pl --no-tree --max-line-length=100 \
		--ignore LINUX_VERSION_CODE,CONSTANT_COMPARISON -f driver/ringdev.c driver/ringdev_uapi.h
	$(MAKE) -C $(KDIR) M=$(CURDIR)/driver C=2 modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR)/driver clean
	rm -rf $(BUILD)
