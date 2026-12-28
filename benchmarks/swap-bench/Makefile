ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/../..)
CC := arm-unknown-nto-qnx6.5.0eabi-gcc
STRIP := arm-unknown-nto-qnx6.5.0eabi-strip
DOCKER_IMAGE ?= qnx65-armv7-toolchain:latest

CFLAGS := -std=gnu99 -O2 -g -fno-omit-frame-pointer \
	-march=armv7-a -mtune=cortex-a15 -mfloat-abi=softfp -mfpu=neon-vfpv4 \
	-Wall -Wextra -Wshadow -Wformat=2

MESA_DIST_DIR := $(ROOT)/dist/mesa-freedreno
LDFLAGS_LOCAL := -L$(MESA_DIST_DIR) -Wl,--as-needed -lEGL -lGLESv2 -lm
LDFLAGS_DOCKER := -L/src/dist/mesa-freedreno -Wl,--as-needed -lEGL -lGLESv2 -lm

UNSTRIPPED := $(ROOT)/build/swap-bench/qnx_swap_bench
STRIPPED := $(ROOT)/dist/benchmarks/qnx_swap_bench

HAVE_QNX_CC := $(shell command -v $(CC) 2>/dev/null)

.PHONY: all clean

all: $(STRIPPED)

ifeq ($(HAVE_QNX_CC),)
$(UNSTRIPPED): qnx_swap_bench.c
	@mkdir -p $(dir $(UNSTRIPPED))
	docker run --rm --platform=linux/amd64 \
		--user "$(shell id -u):$(shell id -g)" -e HOME=/tmp \
		-v "$(ROOT):/src" -w /src $(DOCKER_IMAGE) \
		$(CC) $(CFLAGS) /src/benchmarks/swap-bench/qnx_swap_bench.c \
		-o /src/build/swap-bench/qnx_swap_bench $(LDFLAGS_DOCKER)

$(STRIPPED): $(UNSTRIPPED)
	@mkdir -p $(dir $(STRIPPED))
	cp $(UNSTRIPPED) $(STRIPPED)
	docker run --rm --platform=linux/amd64 \
		--user "$(shell id -u):$(shell id -g)" -e HOME=/tmp \
		-v "$(ROOT):/src" -w /src $(DOCKER_IMAGE) \
		$(STRIP) /src/dist/benchmarks/qnx_swap_bench
else
$(UNSTRIPPED): qnx_swap_bench.c
	@mkdir -p $(dir $(UNSTRIPPED))
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS_LOCAL)

$(STRIPPED): $(UNSTRIPPED)
	@mkdir -p $(dir $(STRIPPED))
	cp $< $@
	$(STRIP) $@
endif

clean:
	rm -f $(UNSTRIPPED) $(STRIPPED)
