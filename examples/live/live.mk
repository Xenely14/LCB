# Native demos only. The compiler and its tests have no window dependencies.
LIVE := build/live/maze build/live/vortex build/live/sand
LIVE_CC = $(CC) $(CPPFLAGS) $(WARN) $(CFLAGS) -ffp-contract=off -fPIC $(shell pkg-config --cflags glfw3)
LIVE_OS := $(shell uname -s)

.PHONY: live
live: $(LIVE)

build/live/window.o: examples/live/window.c examples/live/scene.h
	mkdir -p $(@D)
	$(LIVE_CC) -c $< -o $@

build/live/maze: examples/maze/flood.ir
build/live/sand: examples/sand/step.ir
build/live/vortex: examples/vortex/step.ir

$(LIVE): build/live/%: examples/%/scene.c examples/live/scene.h examples/live/random.h build/live/window.o build/lcb
	$(LIVE_CC) -c $< -o $@.o
ifeq ($(LIVE_OS),Linux)
	build/lcb -O1 --link "$$($(CC) -print-file-name=crt1.o)" build/live/window.o $@.o $(filter %.ir,$^) \
		$(foreach lib,libglfw.so libGL.so libm.so.6,"$$($(CC) -print-file-name=$(lib))") \
		-L "$$(dirname "$$($(CC) -print-file-name=libc.so)")" -lc -o $@
else
	build/lcb -O1 --object $(filter %.ir,$^) -o $@.ir.o
	$(CC) $(LDFLAGS) build/live/window.o $@.o $@.ir.o $$(pkg-config --libs glfw3) \
		$(if $(filter Darwin,$(LIVE_OS)),-framework OpenGL,-lGL) -lm -o $@
endif
