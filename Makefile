# LuaJIT bare-metal firmware for RVVM.
# One firmware: renders to the framebuffer (gfx_text) with HID keyboard when a
# display is present, and falls back to a pure UART REPL when headless.
# Links our main.o + rvvm-hal + cross-built LuaJIT + picolibc-std.
HAL      := $(HOME)/repos/rvvm-hal
LUAJIT   := $(HOME)/repos/luajit-riscv/src
PICOLIBC := $(HAL)/vendor/picolibc-build/std/install

TARGET   := riscv64-freestanding-none
CC       := zig cc -target $(TARGET)
OBJCOPY  := llvm-objcopy
RVVM     ?= $(HOME)/repos/RVVM/release.darwin.arm64/rvvm_arm64

LJ_DEFS  := -DLUAJIT_SECURITY_PRNG=0 -DLJ_RVVM_MCODE=1 -DLUAJIT_USE_SYSMALLOC=1

# Small-RAM tuning. The firmware's address-space high-water (and thus the
# minimum `-mem` RVVM needs) = code + bss + heap + stack. Defaults here
# target ~8 MiB total:
#   HEAP_SIZE       picolibc sbrk heap; sits below the stack so it sets the
#                   floor. 2 MiB is ample for an interactive REPL.
#   GFX_VRAM_BYTES  virtio-gpu buffer baked into libhal's BSS. This firmware
#                   uses RVVM's Bochs display (renders to device VRAM), so the
#                   virtio-gpu buffer is allocated-but-unused — shrink it to
#                   1 MiB (still covers 640x400). The JIT mcode pool is set in
#                   main.c (MCODE_POOL_SZ).
HEAP_SIZE      ?= 0x400000
GFX_VRAM_BYTES ?= 0x100000

CFLAGS   := -Os -ffreestanding -fno-stack-protector -fno-pie \
            -mcmodel=medany -nostdlib \
            -Wall -Wextra -Wno-unused-parameter \
            -DHAL_PICOLIBC $(LJ_DEFS) -DRVVM_HEAP_SIZE=$(HEAP_SIZE) \
            -isystem $(PICOLIBC)/include \
            -I$(HAL)/include -I$(LUAJIT) -I.

LDFLAGS  := -nostdlib -static -Wl,-T,$(HAL)/link.ld -Wl,--gc-sections

OBJS := build/main.o

all: firmware.bin

build/%.o: %.c
	@mkdir -p build
	$(CC) $(CFLAGS) -c -o $@ $<

# Compile-check only (no link) — used while the JIT is being rebuilt elsewhere.
.PHONY: obj
obj: build/main.o

$(HAL)/libhal.a:
	$(MAKE) -C $(HAL) HAL_PICOLIBC=min \
	    HAL_EXTRA_CFLAGS="-DVIRTIO_GPU_VRAM_BYTES=$(GFX_VRAM_BYTES)"

firmware.elf: $(OBJS) $(HAL)/libhal.a $(LUAJIT)/libluajit.a $(PICOLIBC)/lib/libc.a
	$(CC) $(LDFLAGS) -o $@ $(OBJS) \
	    $(HAL)/libhal.a $(LUAJIT)/libluajit.a $(PICOLIBC)/lib/libc.a

firmware.bin: firmware.elf
	$(OBJCOPY) -O binary $< $@
	@printf '\nBuilt %s (%s bytes)\n' "$@" "$$(stat -f%z $@ 2>/dev/null || stat -c%s $@)"

# GUI window: Bochs framebuffer console + HID keyboard.
run: firmware.bin
	$(RVVM) firmware.bin -bochs_display -nonet -nosound

# Headless: same firmware, UART-only REPL (no window).
run-headless: firmware.bin
	$(RVVM) firmware.bin -nogui -nonet -nosound

clean:
	rm -rf build firmware.elf firmware.bin

.PHONY: all run run-headless clean
