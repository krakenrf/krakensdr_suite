# liquid-dsp, built from source as a STATIC library without FFTW and libfec.
#
# Debian's libliquid1 is compiled against FFTW (GPL-2.0+) and libfec
# (LGPL-2.1), so every program linked to it loads FFTW. liquid-dsp itself is
# MIT; kraken_doa and the plugins only use its filters, resamplers, AGC and
# filter design (none of its FFT- or libfec-based objects), and liquid has
# its own FFT for the few places that need one. Built here, nothing GPL is
# linked into kraken_doa or a plugin.
#
# Used by kraken_doa_v2/Makefile (LIQUID_ROOT = .), plugins/Makefile (..),
# CMakeLists.txt and the Dockerfile (`make -f liquid.mk liquid`). Pinned to
# v1.7.0 = the version Debian 13 ships, so the DSP is the code the receiver
# was tested with; liquid's CMake build of that version never looks for FFTW
# or libfec. Override for testing: make LIQUID_COMMIT=<sha>.

LIQUID_REPO ?= https://github.com/jgaeddert/liquid-dsp
LIQUID_COMMIT ?= 4dda702cb81cf96155e614299aab6180ff09740e
LIQUID_ROOT ?= .
LIQUID_DIR := $(LIQUID_ROOT)/liquid-dsp
# this file's folder: it is included from kraken_doa_v2/ and from plugins/
LIQUID_MK_DIR := $(dir $(lastword $(MAKEFILE_LIST)))
LIQUID_BUILD := $(LIQUID_DIR)/build-kraken
LIQUID_A := $(LIQUID_BUILD)/libliquid.a
# <liquid/liquid.h> resolves here, ahead of a system libliquid-dev header.
# Included with -isystem (liquid.h warns about its own deprecated objects,
# which a system header doesn't) - so the dependency files don't list it and
# what includes it depends on LIQUID_H explicitly
LIQUID_INC := $(LIQUID_BUILD)/include
LIQUID_H := $(LIQUID_INC)/liquid/liquid.h
LIQUID_LOG := $(LIQUID_DIR)/build-kraken.log

# NEON / SSE dot products (liquid's CMake picks them); -march=native as the
# rest of the build. armv7 needs -mfpu=neon for liquid to find NEON
LIQUID_ARCH := $(shell uname -m)
# Windows (MSYS2 UCRT64): the exes' portable -march (WIN_MARCH, see
# kraken_doa_v2/Makefile) instead of native, unaligned AVX moves (GCC bug
# 54412), and two Linux-isms of liquid's CMakeLists patched after checkout:
# it runs scripts/version.sh directly (Windows can't execute a .sh - through
# sh then) and links its shared library with -lc (no libc.a on MinGW). The
# library itself is the same static archive of objects (*.obj there).
LIQUID_WINDOWS := $(if $(findstring mingw,$(shell $(CC) -dumpmachine 2>/dev/null)),1,)
ifeq ($(LIQUID_WINDOWS),1)
LIQUID_CFLAGS ?= $(or $(WIN_MARCH),-march=x86-64-v3 -mtune=generic) -Wa,-muse-unaligned-vector-move
# liquid picks its dot-product SIMD by RUNNING test programs on the build PC
# (cmake/FindSIMD.cmake) and ignores -march: on an AVX-512 build machine the
# archive got AVX-512 code - an illegal instruction on most other CPUs. The
# extensions above WIN_MARCH are switched off (x86-64-v3 = up to AVX2,
# x86-64-v2 = SSE4); WIN_MARCH=-march=native keeps liquid's own choice.
ifneq ($(findstring x86-64-v2,$(LIQUID_CFLAGS)),)
LIQUID_CMAKE_SIMD = -DC_AVX512_FOUND:BOOL=FALSE -DCXX_AVX512_FOUND:BOOL=FALSE -DC_AVX2_FOUND:BOOL=FALSE \
	-DCXX_AVX2_FOUND:BOOL=FALSE -DC_AVX_FOUND:BOOL=FALSE -DCXX_AVX_FOUND:BOOL=FALSE
else ifeq ($(findstring native,$(LIQUID_CFLAGS)),)
LIQUID_CMAKE_SIMD = -DC_AVX512_FOUND:BOOL=FALSE -DCXX_AVX512_FOUND:BOOL=FALSE
endif
LIQUID_PATCH = sed -i -e 's|COMMAND $${CMAKE_CURRENT_SOURCE_DIR}/scripts/version.sh|COMMAND sh $${CMAKE_CURRENT_SOURCE_DIR}/scripts/version.sh|' \
	-e 's|target_link_libraries($${LIBNAME} c m)|target_link_libraries($${LIBNAME} m)|' $(LIQUID_DIR)/CMakeLists.txt
else ifeq ($(LIQUID_ARCH),armv7l)
LIQUID_CFLAGS ?= -march=native -mfpu=neon
else ifeq ($(LIQUID_ARCH),arm64)
# macOS on Apple Silicon: Apple clang's default target (the M1; older Apple
# clang rejects -march=native on arm64) - MAC_CPU as in the Makefiles
LIQUID_CFLAGS ?= $(MAC_CPU)
else ifneq ($(filter aarch64 x86_64,$(LIQUID_ARCH)),)
# (.kraken_cpu: PORTABLE_CPU in the Makefiles)
LIQUID_PORTABLE_CPU := $(if $(filter aarch64,$(LIQUID_ARCH)),$(strip $(shell cat $(LIQUID_MK_DIR)../.kraken_cpu 2>/dev/null)))
LIQUID_CFLAGS ?= $(if $(LIQUID_PORTABLE_CPU),-mcpu=$(LIQUID_PORTABLE_CPU),-march=native)
endif
LIQUID_PATCH ?= true
# what the archive was built from: the commit, plus (Windows) the CPU target,
# plus (-march=native elsewhere) the CPU native stood for - an archive built
# on a Pi 5 is an illegal instruction on a Pi 4 (see FLAGS_TEXT in the Makefile) -
# or the CPU .kraken_cpu names. scripts/autobuild.sh reads this stamp too
LIQUID_HOST_CPU :=
ifeq ($(LIQUID_WINDOWS),)
ifneq ($(findstring native,$(LIQUID_CFLAGS)),)
LIQUID_HOST_CPU := $(shell sed -n -E 's/^(CPU part|model name)[[:space:]]*:[[:space:]]*//p' /proc/cpuinfo 2>/dev/null | LC_ALL=C sort -u | LC_ALL=C tr -c 'A-Za-z0-9._\n-' '_' | paste -sd+ -)
endif
endif
LIQUID_STAMP = $(strip $(LIQUID_COMMIT)$(if $(LIQUID_WINDOWS), $(strip $(LIQUID_CFLAGS) $(LIQUID_CMAKE_SIMD)),)$(if $(LIQUID_HOST_CPU), cpu $(LIQUID_HOST_CPU))$(if $(LIQUID_PORTABLE_CPU), target $(LIQUID_PORTABLE_CPU)))

# A library built from another commit (an older pin) is rebuilt: the build
# (archive + header) removed here, before any rule runs, so everything that
# includes the header is compiled again too
ifneq ($(wildcard $(LIQUID_A)),)
ifneq ($(shell cat $(LIQUID_BUILD)/commit 2>/dev/null),$(LIQUID_STAMP))
$(info liquid-dsp was built from another commit or for another CPU - rebuilding $(LIQUID_COMMIT))
LIQUID_SWITCH := $(shell rm -rf $(LIQUID_BUILD))
endif
endif

.PHONY: liquid
liquid: $(LIQUID_A)

# Made by the archive's recipe. Order-only: a rebuilt archive doesn't make
# the header - and every object - out of date; the header's own time (the
# checkout's, kept by cp -p) decides
$(LIQUID_H): | $(LIQUID_A) ;

# The archive is written last (renamed into place): it existing = a complete
# build. `+`: liquid's own make joins this make's jobserver (-j3 stays -j3)
$(LIQUID_A):
	@echo "liquid-dsp: building $(LIQUID_COMMIT) (static, without FFTW / libfec; log: $(LIQUID_LOG))"
	@if ! git -C $(LIQUID_DIR) cat-file -e $(LIQUID_COMMIT)^{commit} 2>/dev/null; then \
		{ [ -d $(LIQUID_DIR)/.git ] || { rm -rf $(LIQUID_DIR) && git init -q $(LIQUID_DIR) && \
		  git -C $(LIQUID_DIR) remote add origin $(LIQUID_REPO); }; } && \
		git -C $(LIQUID_DIR) fetch -q --depth 1 origin $(LIQUID_COMMIT) || \
		{ echo "could not fetch liquid-dsp $(LIQUID_COMMIT) - delete $(LIQUID_DIR) and run make again"; exit 1; }; \
	fi
	@git -C $(LIQUID_DIR) -c advice.detachedHead=false -c core.autocrlf=false checkout -q --force $(LIQUID_COMMIT)
	@$(LIQUID_PATCH)
	@rm -rf $(LIQUID_BUILD)
	@cmake -S $(LIQUID_DIR) -B $(LIQUID_BUILD) -DCMAKE_BUILD_TYPE=Release \
		-DBUILD_EXAMPLES=OFF -DBUILD_AUTOTESTS=OFF -DBUILD_BENCHMARKS=OFF \
		-DCMAKE_C_FLAGS="$(LIQUID_CFLAGS)" $(LIQUID_CMAKE_SIMD) > $(LIQUID_LOG) 2>&1 || \
		{ tail -20 $(LIQUID_LOG); exit 1; }
	+@cmake --build $(LIQUID_BUILD) --target liquid >> $(LIQUID_LOG) 2>&1 || \
		{ grep -E 'error|Error' $(LIQUID_LOG) | head -20; tail -5 $(LIQUID_LOG); exit 1; }
	@find $(LIQUID_BUILD)/CMakeFiles -path '*.dir/*' \( -name '*.o' -o -name '*.obj' \) | LC_ALL=C sort > $(LIQUID_BUILD)/objects
	@rm -f $@.tmp && ar rcs $@.tmp $$(cat $(LIQUID_BUILD)/objects)
	@mkdir -p $(LIQUID_INC)/liquid && cp -p $(LIQUID_DIR)/include/liquid.h $(LIQUID_INC)/liquid/
	@echo '$(LIQUID_STAMP)' > $(LIQUID_BUILD)/commit
	@mv -f $@.tmp $@
	@echo "liquid-dsp: $@ ($$(wc -l < $(LIQUID_BUILD)/objects) objects)"
