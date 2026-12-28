# Unified build, test, and packaging entry point for qnx65-adreno-gfx
# (QNX 6.5 ARMv7 / Adreno 320 userspace graphics drivers).
#
# First-party C/ASM components (gsl-abi, neon-mem, mesa-freedreno probes/demos,
# adreno-v127-shim, benchmarks/swap-bench) are built via CMake + Ninja inside a
# single qnx65-armv7-toolchain Docker invocation; Mesa Freedreno uses Meson +
# Ninja; Khronos dEQP uses CMake + Ninja with SHA-256-pinned zlib/libpng deps.

SHELL := /usr/bin/env bash
.SHELLFLAGS := -euo pipefail -c

ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))

QNX_TOOLCHAIN_DIR      ?= $(ROOT)/../qnx65-armv7-toolchain
QNX_DOCKER_IMAGE       ?= qnx65-armv7-toolchain:latest
QFD_MESA_BUILDER_IMAGE ?= qnx65-mesa-builder:gcc15
QFD_ANDROID_V127_DIR   ?= $(ROOT)/build/adreno-v127-blobs
QFD_MESA_ARTIFACTS     ?= $(ROOT)/dist/mesa-freedreno
QFD_MESA_SRC           ?= $(ROOT)/build/mesa-freedreno-src
QFD_SHIM_OUT           ?= $(ROOT)/dist/adreno-v127-shim
QFD_NEON_OUT           ?= $(ROOT)/dist/neon-mem
QFD_BENCH_OUT          ?= $(ROOT)/dist/benchmarks
QFD_JOBS               ?= 4
WITH_DEQP              ?= $(or $(QFD_BUILD_DEQP),0)
QNX_CHECK_SO           ?= $(QNX_TOOLCHAIN_DIR)/host-scripts/qnx-check-so
QNX_QEMU_RUN           ?= $(QNX_TOOLCHAIN_DIR)/tests/qemu-run.sh

DOCKER_UID := $(shell id -u)
DOCKER_GID := $(shell id -g)

# Map host paths into /src (or bind-mount external Android blob dir at /blobs:ro).
_TO_CONTAINER = $(if $(filter $(ROOT)/%,$(1)),/src/$(patsubst $(ROOT)/%,%,$(1)),$(1))

ifeq ($(filter $(ROOT)/%,$(abspath $(QFD_ANDROID_V127_DIR))),)
  _BLOB_MOUNT := -v "$(abspath $(QFD_ANDROID_V127_DIR)):/blobs:ro"
  _BLOB_CMAKE := /blobs
else
  _BLOB_MOUNT :=
  _BLOB_CMAKE := $(call _TO_CONTAINER,$(abspath $(QFD_ANDROID_V127_DIR)))
endif

QNX_DOCKER_RUN = docker run --rm --platform=linux/amd64 \
	--user "$(DOCKER_UID):$(DOCKER_GID)" -e HOME=/tmp \
	-v "$(ROOT):/src" $(_BLOB_MOUNT) -w /src "$(QNX_DOCKER_IMAGE)"

QNX_CMAKE_ARGS = \
	-DQFD_ANDROID_V127_DIR="$(_BLOB_CMAKE)" \
	-DQFD_MESA_ARTIFACTS="$(call _TO_CONTAINER,$(abspath $(QFD_MESA_ARTIFACTS)))" \
	-DQFD_MESA_SRC="$(call _TO_CONTAINER,$(abspath $(QFD_MESA_SRC)))" \
	-DQFD_SHIM_OUT="$(call _TO_CONTAINER,$(abspath $(QFD_SHIM_OUT)))" \
	-DQFD_NEON_OUT="$(call _TO_CONTAINER,$(abspath $(QFD_NEON_OUT)))" \
	-DQFD_BENCH_OUT="$(call _TO_CONTAINER,$(abspath $(QFD_BENCH_OUT)))"

HOST_CMAKE_ARGS = \
	-DQFD_ANDROID_V127_DIR="$(abspath $(QFD_ANDROID_V127_DIR))" \
	-DQFD_MESA_ARTIFACTS="$(abspath $(QFD_MESA_ARTIFACTS))" \
	-DQFD_MESA_SRC="$(abspath $(QFD_MESA_SRC))" \
	-DQFD_SHIM_OUT="$(abspath $(QFD_SHIM_OUT))" \
	-DQFD_NEON_OUT="$(abspath $(QFD_NEON_OUT))" \
	-DQFD_BENCH_OUT="$(abspath $(QFD_BENCH_OUT))"

define qnx_cmake_build
	$(QNX_DOCKER_RUN) bash -euo pipefail -c \
		'cmake --preset qnx-armv7 $(QNX_CMAKE_ARGS) && cmake --build --preset qnx-armv7 --parallel $(QFD_JOBS) --target $(1)'
endef

.PHONY: all help toolchain-image mesa-image mesa gsl-abi neon-mem probes \
        adreno-shim swap-bench mesa-demos fetch-blobs fetch-deqp deqp test \
        test-host test-mesa-elf test-qemu package clean distclean

all: mesa
	@targets="neon-mem probes swap-bench mesa-demos"; \
	if [[ -f "$(QFD_ANDROID_V127_DIR)/libGLESv2_adreno.so" ]]; then \
		targets="$$targets adreno-shim"; \
	else \
		echo ">> skipping adreno-shim (run 'make fetch-blobs' or set QFD_ANDROID_V127_DIR)"; \
	fi; \
	$(QNX_DOCKER_RUN) bash -euo pipefail -c \
		"cmake --preset qnx-armv7 $(QNX_CMAKE_ARGS) && cmake --build --preset qnx-armv7 --parallel $(QFD_JOBS) --target $$targets"
ifeq ($(WITH_DEQP),1)
	@$(MAKE) deqp
else
	@echo ">> skipping dEQP (opt-in: run 'make deqp' or 'make all WITH_DEQP=1')"
endif

help:
	@echo "qnx65-adreno-gfx build targets:"
	@echo "  make [all]           Build Mesa + all first-party QNX components (+ adreno-shim if blobs present)"
	@echo "  make mesa            Build Mesa Freedreno A3xx (libEGL.so.1, libGLESv2.so.1, probes)"
	@echo "  make toolchain-image Build $(QNX_DOCKER_IMAGE) from QNX_TOOLCHAIN_DIR if missing"
	@echo "  make mesa-image      Build $(QFD_MESA_BUILDER_IMAGE) Docker image if missing"
	@echo "  make fetch-blobs     Download & SHA-256 verify Android V@127.0 blobs (use FETCH_BLOBS_FLAGS=--accept-license)"
	@echo "  make adreno-shim     Build Android V@127.0 shim (requires fetched blobs or QFD_ANDROID_V127_DIR)"
	@echo "  make neon-mem        Build standalone libqnx_neon_mem.so + test_neon_mem"
	@echo "  make gsl-abi         Build GSL ABI probe (build/gsl-abi/qnx_gsl_probe)"
	@echo "  make probes          Build GSL ABI probe + QFD winsys transport probes + test_tile4x4"
	@echo "  make swap-bench      Build qnx_swap_bench (depends on Mesa)"
	@echo "  make mesa-demos      Build qfd_egl_selftest + qfd_mesa_demo (depends on Mesa)"
	@echo "  make fetch-deqp      Fetch & verify VK-GL-CTS 3.2.14.0 source"
	@echo "  make deqp            Opt-in: cross-build pinned zlib/libpng + dEQP-GLES2/3 & package tarball"
	@echo "  make test            Run CTest host suites (mock-GSL, tile4x4, ASan/UBSan shim, ABI, Unicorn) + Mesa ELF checks"
	@echo "  make test-qemu       Run MHI2Q QEMU boot IFS validation (mesa-freedreno/run-qemu.sh)"
	@echo "  make package         Create dist/qnx65-adreno-gfx-mesa-<rev>.tar.gz consumer tarball"
	@echo "  make clean           Remove CMake/first-party build artifacts (preserves Mesa/dEQP builds & fetched deps)"
	@echo "  make distclean       Remove all build outputs and dist/ (preserves downloaded sources & blobs)"
	@echo ""
	@echo "Key environment overrides:"
	@echo "  QNX_TOOLCHAIN_DIR    Path to luka-dev/qnx65-armv7-toolchain clone (default: ../qnx65-armv7-toolchain)"
	@echo "  QNX_DOCKER_IMAGE     Toolchain Docker image tag (default: qnx65-armv7-toolchain:latest)"
	@echo "  QFD_ANDROID_V127_DIR Directory with Android V@127.0 .so blobs (default: build/adreno-v127-blobs)"
	@echo "  QFD_JOBS             Parallel build jobs (default: 4)"
	@echo "  WITH_DEQP=1          Include opt-in dEQP build in 'make all'"

toolchain-image:
	@if ! docker image inspect "$(QNX_DOCKER_IMAGE)" >/dev/null 2>&1; then \
		if [[ -x "$(QNX_TOOLCHAIN_DIR)/host-scripts/qnx-run.sh" ]]; then \
			img="$(QNX_DOCKER_IMAGE)"; \
			tag="$${img##*:}"; \
			[[ "$$tag" == "latest" || "$$tag" == "$$img" ]] && tag=""; \
			echo ">> building Docker image $$img from $(QNX_TOOLCHAIN_DIR)..."; \
			"$(QNX_TOOLCHAIN_DIR)/host-scripts/qnx-run.sh" build $$tag; \
		else \
			echo "error: Docker image '$(QNX_DOCKER_IMAGE)' not found and QNX_TOOLCHAIN_DIR='$(QNX_TOOLCHAIN_DIR)' has no host-scripts/qnx-run.sh" >&2; \
			echo "       Clone https://github.com/luka-dev/qnx65-armv7-toolchain, build the image, or set QNX_TOOLCHAIN_DIR." >&2; \
			exit 1; \
		fi; \
	fi

mesa-image: toolchain-image
	@if ! docker image inspect "$(QFD_MESA_BUILDER_IMAGE)" >/dev/null 2>&1; then \
		echo ">> building Docker image $(QFD_MESA_BUILDER_IMAGE)..."; \
		docker build \
			--platform=linux/amd64 \
			--build-arg BASE_IMAGE="$(QNX_DOCKER_IMAGE)" \
			-t "$(QFD_MESA_BUILDER_IMAGE)" \
			-f "$(ROOT)/mesa-freedreno/mesa-builder.Dockerfile" \
			"$(ROOT)/mesa-freedreno"; \
	fi

mesa: mesa-image
	QFD_MESA_BUILDER_IMAGE="$(QFD_MESA_BUILDER_IMAGE)" \
	QFD_MESA_SRC="$(QFD_MESA_SRC)" \
	QFD_MESA_ARTIFACTS="$(QFD_MESA_ARTIFACTS)" \
	QFD_JOBS="$(QFD_JOBS)" \
	bash "$(ROOT)/mesa-freedreno/build-mesa-qnx.sh"

$(QFD_MESA_ARTIFACTS)/libEGL.so.1:
	@$(MAKE) mesa

gsl-abi:
	$(call qnx_cmake_build,gsl-abi)

neon-mem:
	$(call qnx_cmake_build,neon-mem)

probes:
	$(call qnx_cmake_build,probes)

adreno-shim:
	@[[ -f "$(QFD_ANDROID_V127_DIR)/libGLESv2_adreno.so" ]] || { \
		echo "error: Android V@127.0 blobs not found in '$(QFD_ANDROID_V127_DIR)'" >&2; \
		echo "       Run 'make fetch-blobs' or pass QFD_ANDROID_V127_DIR=/path/to/blobs" >&2; \
		exit 1; \
	}
	$(call qnx_cmake_build,adreno-shim)

swap-bench: $(QFD_MESA_ARTIFACTS)/libEGL.so.1
	$(call qnx_cmake_build,swap-bench)

mesa-demos: $(QFD_MESA_ARTIFACTS)/libEGL.so.1
	$(call qnx_cmake_build,mesa-demos)

fetch-blobs:
	bash "$(ROOT)/adreno-v127-shim/fetch-blobs.sh" $(FETCH_BLOBS_FLAGS)

fetch-deqp:
	bash "$(ROOT)/deqp/fetch-cts.sh"

deqp: $(QFD_MESA_ARTIFACTS)/libEGL.so.1
	QNX_DOCKER_IMAGE="$(QNX_DOCKER_IMAGE)" \
	QFD_MESA_SRC="$(QFD_MESA_SRC)" \
	QFD_MESA_ARTIFACTS="$(QFD_MESA_ARTIFACTS)" \
	bash "$(ROOT)/deqp/build-deqp-qnx.sh"

test-host:
	cmake --preset host-test $(HOST_CMAKE_ARGS)
	cmake --build --preset host-test --parallel $(QFD_JOBS)
	ctest --preset host-test --output-on-failure

test-mesa-elf:
	@if [[ -f "$(QFD_MESA_ARTIFACTS)/libGLESv2.so.1" ]]; then \
		echo "=== Mesa Freedreno ELF & NEON-wrap verification ==="; \
		gles="$(QFD_MESA_ARTIFACTS)/libGLESv2.so.1"; \
		egl="$(QFD_MESA_ARTIFACTS)/libEGL.so.1"; \
		if readelf --dyn-syms -W "$$gles" | grep -Eq '\bUND\b.*\b(memcpy|memset|memmove)(@|$$)'; then \
			echo "FAIL: $$gles has dynamic UND memcpy/memset/memmove import!" >&2; \
			exit 1; \
		fi; \
		echo "PASS: zero dynamic memcpy/memset/memmove imports in libGLESv2.so.1"; \
		if [[ -x "$(QNX_CHECK_SO)" ]]; then \
			cd "$(ROOT)"; \
			"$(QNX_CHECK_SO)" "$${gles#$(ROOT)/}" "$${egl#$(ROOT)/}"; \
		else \
			readelf -d "$$gles" | grep -E 'NEEDED|SONAME'; \
		fi; \
	else \
		echo ">> skipping Mesa ELF checks ($(QFD_MESA_ARTIFACTS)/libGLESv2.so.1 not built yet)"; \
	fi

test: test-host test-mesa-elf

test-qemu:
	bash "$(ROOT)/mesa-freedreno/run-qemu.sh"

package: $(QFD_MESA_ARTIFACTS)/libEGL.so.1
	@mesa_dist="$(QFD_MESA_ARTIFACTS)"; \
	mesa_inc="$(QFD_MESA_SRC)/include"; \
	rev="$$(git -C "$(ROOT)" rev-parse --short HEAD 2>/dev/null || echo unknown)"; \
	out_tar="$(ROOT)/dist/qnx65-adreno-gfx-mesa-$${rev}.tar.gz"; \
	stage="$$(mktemp -d)"; \
	trap 'rm -rf "'"$$stage"'"' EXIT; \
	pkg="$$stage/qnx65-adreno-gfx-mesa-$${rev}"; \
	mkdir -p "$$pkg/lib" "$$pkg/symbols" "$$pkg/bin"; \
	cp "$$mesa_dist/libEGL.so.1" "$$mesa_dist/libGLESv2.so.1" "$$pkg/lib/"; \
	ln -sf libEGL.so.1 "$$pkg/lib/libEGL.so"; \
	ln -sf libGLESv2.so.1 "$$pkg/lib/libGLESv2.so"; \
	cp "$$mesa_dist/libEGL.so.1.debug" "$$mesa_dist/libGLESv2.so.1.debug" "$$pkg/symbols/"; \
	[[ -f "$$mesa_dist/qnx-freedreno-gles2-bench" ]] && cp "$$mesa_dist/qnx-freedreno-gles2-bench" "$$pkg/bin/"; \
	if [[ -d "$$mesa_inc/EGL" ]]; then \
		mkdir -p "$$pkg/include"; \
		for d in EGL GLES2 GLES3 KHR; do \
			[[ -d "$$mesa_inc/$$d" ]] && cp -R "$$mesa_inc/$$d" "$$pkg/include/"; \
		done; \
	fi; \
	cp "$$mesa_dist/MESA_COMMIT" "$$mesa_dist/SHA256SUMS" "$$pkg/"; \
	tar -C "$$stage" -czf "$$out_tar" "qnx65-adreno-gfx-mesa-$${rev}"; \
	echo ">> packaged $$out_tar ($$(du -h "$$out_tar" | awk '{print $$1}'))"

clean:
	rm -rf "$(ROOT)/build/cmake-qnx" \
	       "$(ROOT)/build/cmake-host" \
	       "$(ROOT)/build/gsl-abi" \
	       "$(ROOT)/build/mesa-freedreno" \
	       "$(ROOT)/build/mesa-freedreno-host" \
	       "$(ROOT)/build/swap-bench" \
	       "$(ROOT)/build/adreno-v127-shim"

distclean: clean
	rm -rf "$(ROOT)/build/mesa-qnx-a3xx" \
	       "$(ROOT)/build/deqp-qnx/build" \
	       "$(ROOT)/build/deqp-qnx/deps-build" \
	       "$(ROOT)/build/deqp-qnx/stage" \
	       "$(ROOT)/dist"
