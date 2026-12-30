CFLAGS ?= -O2
ARM64_CC ?= $(CC)
RISCV64_CC ?= $(CC)
ATOMIC_CC ?= $(CC)
RISCV64_GLIBC_DIR ?= $(dir $(shell $(RISCV64_CC) -print-file-name=crt1.o))
RISCV64_GCC_DIR ?= $(dir $(shell $(RISCV64_CC) -print-file-name=crtbeginT.o))
WARN = -std=c11 -Wall -Wextra -Wpedantic -Wshadow
SOURCE_FLAGS = -Isrc $(WARN)
SAN = -g -fsanitize=address,undefined -fno-sanitize-recover=all
LIB = $(filter-out src/main.c,$(wildcard src/*.c src/*/*.c src/*/*/*.c))
OBJDIR = build/obj
OBJECTS = $(patsubst src/%.c,$(OBJDIR)/%.o,$(LIB))
COMPILE = $(CC) $(CPPFLAGS) $(SOURCE_FLAGS) $(CFLAGS)
PROGRAMS = $(wildcard tests/run/*.ir examples/*.ir)
CASES = $(wildcard tests/valid/*.ir) $(PROGRAMS)

all: build/lcb

ifneq ($(filter live stills build/live/%,$(MAKECMDGOALS)),)
include examples/live/live.mk
endif

build:
	mkdir -p build/run

# Reuse backend objects across the driver and all test runners. A change of
# compiler or flags invalidates the objects even if no source file changed.
$(OBJDIR)/flags: FORCE
	@mkdir -p $(@D)
	@printf '%s\n' '$(COMPILE)' > $@.tmp
	@cmp -s $@.tmp $@ || cp $@.tmp $@

$(OBJDIR)/%.o: src/%.c $(OBJDIR)/flags
	@mkdir -p $(@D)
	$(COMPILE) -MMD -MP -c $< -o $@

-include $(OBJECTS:.o=.d) $(OBJDIR)/main.d

build/lcb: $(OBJECTS) $(OBJDIR)/main.o
	$(CC) $(CFLAGS) $^ -o $@

build/frontend: $(OBJECTS) examples/embedding/frontend.c
	$(COMPILE) $^ -o $@

test: check
	if [ "$$(uname -s)-$$(uname -m)" = Linux-aarch64 ] && [ -z "$(TEST_RUNNER)" ]; then $(MAKE) test-arm64-link; fi

check: $(OBJECTS)
	mkdir -p build/run
	$(COMPILE) $(OBJECTS) tests/test.c -o build/test$(SUFFIX)
	build/test$(SUFFIX) $(CASES)
	$(COMPILE) $(OBJECTS) tests/run.c -o build/run_programs$(SUFFIX)
	build/run_programs$(SUFFIX) $(PROGRAMS)
	$(COMPILE) $(OBJECTS) tests/archive_test.c -o build/archive_test$(SUFFIX)
	build/archive_test$(SUFFIX)
	$(COMPILE) $(OBJECTS) tests/shared_test.c -o build/shared_test$(SUFFIX) -ldl
	build/shared_test$(SUFFIX)
	$(COMPILE) $(OBJECTS) tests/dynlink_test.c -o build/dynlink_test$(SUFFIX)
	build/dynlink_test$(SUFFIX)

test-macos-link: build/lcb
	sh tests/abi/macos_runtime.sh

test-macos-arm64-link: build/lcb
	sh tests/abi/macos_arm64_runtime.sh
	TEST_TARGET=aarch64-macos sh tests/abi/macos_runtime.sh

test-freebsd-link: build/lcb
	CC="$(CC)" sh tests/elf_link/freebsd_runtime.sh

test-bsd-link: build/lcb
	CC="$(CC)" sh tests/elf_link/bsd_runtime.sh

test-atomics: build/lcb
	set -e; for opt in 0 1; do \
		build/lcb $(if $(TEST_TARGET),--target $(TEST_TARGET)) --object -O$$opt tests/abi/atomics.ir -o build/atomics.o; \
		$(ATOMIC_CC) $(WARN) $(CFLAGS) -pthread tests/abi/atomics.c build/atomics.o -o build/atomics; \
		$(TEST_RUNNER) build/atomics; \
	done

test-cross: build/lcb
	sh tests/cross.sh $(TEST_TARGET)
	python3 tests/cross_headers.py
	python3 tests/pe_gnu.py

test-elf-archive: build/lcb
	mkdir -p build/elf-archive
	set -e; dir=build/elf-archive; for variant in FIRST GROUP DEBUG_ONLY REAL; do \
		$(CC) -D$$variant -c tests/elf_link/archive.S -o $$dir/$$variant.o; \
	done; \
	build/lcb --target x86_64-linux --archive $$dir/GROUP.o $$dir/DEBUG_ONLY.o $$dir/REAL.o -o $$dir/lib.a; \
	build/lcb --target x86_64-linux --link --standalone $$dir/FIRST.o $$dir/lib.a -o $$dir/check; \
	code=0; $(TEST_RUNNER) $$dir/check || code=$$?; test $$code = 42

test-elf-library-search: build/lcb
	set -e; library=$$(dirname "$$($(CC) -print-file-name=libc.so)"); for opt in 0 1; do \
		build/lcb --link -O$$opt "$$($(CC) -print-file-name=crt1.o)" \
			"$$($(CC) -print-file-name=crti.o)" examples/hello.ir \
			"$$($(CC) -print-file-name=crtn.o)" -L "$$library" -lc -o build/check-library-search; \
		output=$$(build/check-library-search); test "$$output" = "hello, world"; \
		needed=$$(readelf -d build/check-library-search | awk '/\(NEEDED\)/ { print $$NF }'); \
		test "$$needed" = '[libc.so.6]'; \
	done

test-elf-large-model: build/lcb
	mkdir -p build/elf-large
	$(CC) $(WARN) $(CFLAGS) -fPIC -mcmodel=large -ffunction-sections -fdata-sections -c tests/elf_link/large_model.c -o build/elf-large/client.o
	$(CC) $(WARN) $(CFLAGS) -fPIC -mcmodel=large -fcommon -c tests/elf_link/support.c -o build/elf-large/support.o
	build/lcb --target x86_64-linux --link --shared build/elf-large/support.o -o build/elf-large/liblargehost.so
	set -e; library=$$(dirname "$$($(CC) -print-file-name=libc.so)"); for opt in 0 1; do \
		for host in support.o liblargehost.so; do \
			build/lcb --target x86_64-linux --link -O$$opt "$$($(CC) -print-file-name=crt1.o)" \
				build/elf-large/client.o tests/elf_link/check.ir "build/elf-large/$$host" \
				-L "$$library" -lc -o build/elf-large/check; \
			LD_LIBRARY_PATH=$(abspath build/elf-large) $(TEST_RUNNER) build/elf-large/check; \
		done; \
	done
	$(CC) -c tests/elf_link/far_relative.s -o build/elf-large/far.o
	! build/lcb --target x86_64-linux --link --entry _start build/elf-large/far.o -o build/elf-large/far 2>build/elf-large/far.log
	grep -F 'x86-64 PC-relative displacement exceeds signed 32 bits' build/elf-large/far.log

test-arm64-link: build/lcb
	mkdir -p build/arm64-link
	$(ARM64_CC) -c tests/arm64_link/start.s -o build/arm64-link/start.o
	$(ARM64_CC) -std=c11 -O2 -ffreestanding -fPIC -fcommon -c tests/elf_link/support.c -o build/arm64-link/support.o
	build/lcb --target aarch64-linux --archive build/arm64-link/support.o -o build/arm64-link/libsupport.a
	build/lcb --target aarch64-linux --link build/arm64-link/start.o tests/elf_link/check.ir -L build/arm64-link -lsupport -o build/arm64-link/check
	$(TEST_RUNNER) build/arm64-link/check
	$(ARM64_CC) -std=c11 -O2 -ffreestanding -fPIC -ftls-model=initial-exec -c tests/elf_link/tls_support.c -o build/arm64-link/tls_support.o
	build/lcb --target aarch64-linux --link build/arm64-link/start.o tests/elf_link/tls.ir build/arm64-link/tls_support.o -o build/arm64-link/check-tls
	$(TEST_RUNNER) build/arm64-link/check-tls

test-arm64-glibc: build/lcb
	mkdir -p build/arm64-link
	build/lcb --target aarch64-linux --link \
		$(foreach file,crt1.o crti.o crtbeginT.o,$(shell $(ARM64_CC) -print-file-name=$(file))) \
		tests/elf_link/glibc.ir \
		$(foreach file,libc.a libgcc.a libgcc_eh.a crtend.o crtn.o,$(shell $(ARM64_CC) -print-file-name=$(file))) \
		-o build/arm64-link/check-glibc
	output=$$($(TEST_RUNNER) build/arm64-link/check-glibc) && test "$$output" = "glibc 43"

test-arm64-abi: build/lcb
	TEST_TARGET=aarch64-linux CC="$(ARM64_CC)" TEST_RUNNER="$(TEST_RUNNER)" LCB_OBJECT=1 python3 tests/abitest.py

test-arm64-dynamic: build/lcb
	mkdir -p build/arm64-link/gnu build/arm64-link/own
	$(ARM64_CC) -std=c11 -O2 -fPIC -c tests/elf_link/dynamic_support.c -o build/arm64-link/dynamic_support.o
	$(ARM64_CC) -shared -Wl,-soname,libarm64check.so build/arm64-link/dynamic_support.o -o build/arm64-link/gnu/libarm64check.so
	build/lcb --target aarch64-linux --link --shared build/arm64-link/dynamic_support.o -o build/arm64-link/own/libarm64check.so
	$(ARM64_CC) -c tests/arm64_link/read_copy.s -o build/arm64-link/read_copy.o
	set -e; for opt in 0 1; do \
		build/lcb --target aarch64-linux --object -O$$opt tests/elf_link/dynamic.ir -o build/arm64-link/dynamic.o; \
		for library in build/arm64-link/gnu build/arm64-link/own; do \
			build/lcb --target aarch64-linux --link \
				$(foreach file,crt1.o crti.o crtbegin.o,$(shell $(ARM64_CC) -print-file-name=$(file))) \
				build/arm64-link/dynamic.o build/arm64-link/read_copy.o $$library/libarm64check.so \
				$(foreach file,libc.so.6 crtend.o crtn.o,$(shell $(ARM64_CC) -print-file-name=$(file))) \
				-o build/arm64-link/check-dynamic; \
			output=$$(LD_LIBRARY_PATH=$$PWD/$$library $(TEST_RUNNER) build/arm64-link/check-dynamic); \
			test "$$output" = "dynamic glibc ok"; \
		done; \
	done
	$(ARM64_CC) -std=c11 -O2 -Wl,--export-dynamic tests/elf_link/dlopen.c -pthread -ldl -o build/arm64-link/check-dlopen
	$(TEST_RUNNER) build/arm64-link/check-dlopen build/arm64-link/gnu/libarm64check.so
	$(TEST_RUNNER) build/arm64-link/check-dlopen build/arm64-link/own/libarm64check.so
	$(ARM64_CC) -std=c11 -O2 -fPIC tests/elf_link/shared_client.c -Lbuild/arm64-link/own -larm64check -o build/arm64-link/check-gnu-link
	LD_LIBRARY_PATH=$(abspath build/arm64-link/own) $(TEST_RUNNER) build/arm64-link/check-gnu-link
	set -e; for opt in 0 1; do \
		build/lcb --target aarch64-linux --link --shared -O$$opt tests/elf_link/shared.ir \
			build/arm64-link/own/libarm64check.so -o build/arm64-link/own/libarm64ir.so; \
		LD_LIBRARY_PATH=$(abspath build/arm64-link/own) $(TEST_RUNNER) build/arm64-link/check-dlopen build/arm64-link/own/libarm64ir.so; \
	done

test-riscv64-link: build/lcb
	mkdir -p build/riscv64-link
	$(RISCV64_CC) -c tests/riscv64_link/absolute.S -o build/riscv64-link/absolute.o
	! build/lcb --target riscv64-linux --link --shared build/riscv64-link/absolute.o \
		-o build/riscv64-link/absolute.so 2>build/riscv64-link/absolute.log
	grep -F 'a RISC-V absolute relocation requires a fixed address' build/riscv64-link/absolute.log
	$(RISCV64_CC) -mrelax -c tests/riscv64_link/alignment.s -o build/riscv64-link/alignment.o
	build/lcb --target riscv64-linux --link build/riscv64-link/alignment.o -o build/riscv64-link/check-alignment
	$(TEST_RUNNER) build/riscv64-link/check-alignment
	$(RISCV64_CC) -mno-relax -c tests/riscv64_link/start.s -o build/riscv64-link/start.o
	$(RISCV64_CC) -mno-relax -std=c11 -O2 -ffreestanding -fPIC -fcommon -c tests/elf_link/support.c -o build/riscv64-link/support.o
	$(RISCV64_CC) -mno-relax -std=c11 -O2 -ffreestanding -fPIC -ftls-model=initial-exec -c tests/elf_link/tls_support.c -o build/riscv64-link/tls_support.o
	build/lcb --target riscv64-linux --archive build/riscv64-link/support.o -o build/riscv64-link/support.a
	set -e; for opt in 0 1; do \
		build/lcb --target riscv64-linux --link -O$$opt build/riscv64-link/start.o tests/elf_link/check.ir build/riscv64-link/support.a -o build/riscv64-link/check; \
		$(TEST_RUNNER) build/riscv64-link/check; \
		build/lcb --target riscv64-linux --link -O$$opt build/riscv64-link/start.o tests/elf_link/tls.ir build/riscv64-link/tls_support.o -o build/riscv64-link/check-tls; \
		$(TEST_RUNNER) build/riscv64-link/check-tls; \
	done

test-riscv64-glibc: build/lcb
	mkdir -p build/riscv64-link
	$(RISCV64_CC) -std=c11 -O0 -fno-sanitize=all -fPIC -funwind-tables \
		-c tests/riscv64_link/unwind.c -o build/riscv64-link/unwind.o
	set -e; library="$(RISCV64_GLIBC_DIR)"; gcc="$(RISCV64_GCC_DIR)"; \
	for opt in 0 1; do \
		build/lcb --target riscv64-linux --link -O$$opt "$$library/crt1.o" "$$library/crti.o" \
			"$$gcc/crtbeginT.o" tests/elf_link/glibc.ir "$$library/libc.a" "$$gcc/libgcc.a" \
			"$$gcc/libgcc_eh.a" "$$gcc/crtend.o" "$$library/crtn.o" -o build/riscv64-link/check-static-glibc; \
		output=$$($(TEST_RUNNER) build/riscv64-link/check-static-glibc); \
		test "$$output" = "glibc 43"; \
	done; \
	build/lcb --target riscv64-linux --link "$$library/crt1.o" "$$library/crti.o" \
		"$$gcc/crtbeginT.o" build/riscv64-link/unwind.o "$$library/libc.a" "$$gcc/libgcc.a" \
		"$$gcc/libgcc_eh.a" "$$gcc/crtend.o" "$$library/crtn.o" -o build/riscv64-link/check-unwind
	$(TEST_RUNNER) build/riscv64-link/check-unwind

test-riscv64-dynamic: build/lcb
	mkdir -p build/riscv64-link/toolchain build/riscv64-link/own
	$(RISCV64_CC) -std=c11 -O0 -fno-sanitize=all -fPIC -ftls-model=global-dynamic \
		-c tests/elf_link/dynamic_support.c -o build/riscv64-link/dynamic_support.o
	$(RISCV64_CC) -nostdlib -shared -Wl,-soname,libriscv64check.so build/riscv64-link/dynamic_support.o \
		-o build/riscv64-link/toolchain/libriscv64check.so
	build/lcb --target riscv64-linux --link --shared build/riscv64-link/dynamic_support.o \
		"$(RISCV64_GLIBC_DIR)/ld-linux-riscv64-lp64d.so.1" -o build/riscv64-link/own/libriscv64check.so
	$(RISCV64_CC) -c tests/riscv64_link/read_copy.s -o build/riscv64-link/read_copy.o
	$(RISCV64_CC) -std=c11 -O2 -Wl,--export-dynamic tests/elf_link/dlopen.c -pthread -ldl -o build/riscv64-link/check-dlopen
	$(TEST_RUNNER) build/riscv64-link/check-dlopen build/riscv64-link/toolchain/libriscv64check.so
	$(TEST_RUNNER) build/riscv64-link/check-dlopen build/riscv64-link/own/libriscv64check.so
	set -e; library="$(RISCV64_GLIBC_DIR)"; for opt in 0 1; do \
		for directory in build/riscv64-link/toolchain build/riscv64-link/own; do \
			build/lcb --target riscv64-linux --link -O$$opt "$$library/crt1.o" "$$library/crti.o" \
				tests/elf_link/dynamic.ir build/riscv64-link/read_copy.o $$directory/libriscv64check.so \
				"$$library/libc.so.6" "$$library/crtn.o" -o build/riscv64-link/check-dynamic; \
			output=$$(LD_LIBRARY_PATH=$$PWD/$$directory $(TEST_RUNNER) build/riscv64-link/check-dynamic); \
			test "$$output" = "dynamic glibc ok"; \
		done; \
		build/lcb --target riscv64-linux --link -O$$opt "$$library/crt1.o" "$$library/crti.o" \
			tests/elf_link/glibc.ir "$$library/libc.so.6" "$$library/crtn.o" -o build/riscv64-link/check-glibc; \
		output=$$($(TEST_RUNNER) build/riscv64-link/check-glibc); \
		test "$$output" = "glibc 43"; \
		build/lcb --target riscv64-linux --link --shared -O$$opt tests/elf_link/shared.ir \
			build/riscv64-link/own/libriscv64check.so "$$library/ld-linux-riscv64-lp64d.so.1" \
			-o build/riscv64-link/own/libriscv64ir.so; \
		LD_LIBRARY_PATH=$(abspath build/riscv64-link/own) $(TEST_RUNNER) \
			build/riscv64-link/check-dlopen build/riscv64-link/own/libriscv64ir.so; \
	done

asan:
	$(MAKE) check OBJDIR=build/asan SUFFIX=_asan CFLAGS="$(SAN)"

# needs clang with libFuzzer
fuzz: | build
	clang $(CPPFLAGS) $(SOURCE_FLAGS) $(SAN) -fsanitize=fuzzer $(LIB) tests/fuzz.c -o build/fuzz
	mkdir -p build/corpus && cp $(CASES) build/corpus/
	build/fuzz -max_total_time=60 -max_len=8192 build/corpus

clean:
	rm -rf build

.PHONY: FORCE all check test test-cross test-macos-link test-macos-arm64-link test-freebsd-link test-bsd-link test-atomics test-elf-library-search test-elf-archive test-elf-large-model test-arm64-link test-arm64-glibc test-arm64-abi test-arm64-dynamic test-riscv64-link test-riscv64-glibc test-riscv64-dynamic asan fuzz clean
