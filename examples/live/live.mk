# All application code is LCB IR. Only the three interactive programs need OpenGL.
INTERACTIVE := build/live/maze build/live/vortex build/live/sand
STILLS := build/live/raytrace build/live/mandelbrot
LIVE_OS := $(shell uname -s)

.PHONY: live stills
live: $(INTERACTIVE) $(STILLS)
stills: $(STILLS)

ifdef SOURCE_DIR
$(INTERACTIVE) $(STILLS): build/live/%: $(SOURCE_DIR)/%.ir
else
$(INTERACTIVE) $(STILLS): build/live/%: examples/%/main.ir
build/live/maze: examples/maze/flood.ir examples/live/random.ir
build/live/vortex: examples/vortex/step.ir examples/live/random.ir
build/live/sand: examples/sand/step.ir
$(INTERACTIVE): examples/live/window.ir
$(STILLS): build/live/%: examples/%/render.ir examples/live/png.ir
endif

# Switching between a source directory and the original modules must relink
# even when the previous build is newer than the selected input files.
build/live/inputs: FORCE
	@mkdir -p $(@D)
	@printf '%s\n' '$(SOURCE_DIR)' > $@.tmp
	@cmp -s $@.tmp $@ || cp $@.tmp $@

$(INTERACTIVE) $(STILLS): build/lcb build/live/inputs
ifeq ($(LIVE_OS),Linux)
	build/lcb -O1 --link "$$($(CC) -print-file-name=crt1.o)" $(filter %.ir,$^) \
		$(if $(filter $(INTERACTIVE),$@),$(foreach lib,libglfw.so libGL.so libm.so.6,"$$($(CC) -print-file-name=$(lib))")) \
		-L "$$(dirname "$$($(CC) -print-file-name=libc.so)")" -lc -o $@
else
	@set -e; for src in $(filter %.ir,$^); do \
		build/lcb -O1 --object "$$src" -o "$@.$$(basename "$$src").o"; \
	done
	$(CC) $(LDFLAGS) $(foreach src,$(filter %.ir,$^),$@.$(notdir $(src)).o) \
		$(if $(filter $(INTERACTIVE),$@),$$(pkg-config --libs glfw3) $(if $(filter Darwin,$(LIVE_OS)),-framework OpenGL,-lGL) -lm) -o $@
endif
