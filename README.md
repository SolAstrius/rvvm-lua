# rvvm-lua-gui

**LuaJIT running bare-metal on RISC-V**, with a framebuffer text console and
keyboard — no OS underneath. A freestanding firmware for the
[RVVM](https://github.com/LekKit/RVVM) emulator that boots straight into an
interactive LuaJIT REPL rendered on the guest's display.

```
=== LuaJIT on RVVM (bare metal, framebuffer console) ===
LuaJIT 2.1...  --  riscv64, picolibc, rvvm-hal
gfx: up. keyboard: ready.

lua> return jit.status()
true   fold  cse  dce  fwd  dse  narrow  loop  abc  sink  fuse
lua> local s=0 for i=1,1000000 do s=s+i end return s
500000500000
```

The tracing **JIT works** (fixed-arg functions + loops compile and run; vararg
functions run in the interpreter — `BC_JFUNCV` is unimplemented in the PLCT
RISC-V VM). Output also mirrors to the UART, and UART input is accepted in
parallel, so the same firmware is both window-interactive and scriptable.

## How it works

- **`main.c`** — the firmware. `kmain()` brings up the framebuffer (`gfx`),
  a character-grid console (`gfx_text`, 80×25 on 640×400 with the IBM VGA
  8×16 font), and the HID keyboard, then runs a LuaJIT REPL. Lua's `print`
  is routed to the framebuffer console. It also supplies the bare-metal glue
  LuaJIT needs: an RWX mcode pool (`rvvm_mcode_alloc`, since `satp=0` makes all
  RAM executable), `fopen`/syscall stubs, and SIGPROF link stubs.
- **Fonts** — `font_8x16.h` (IBM VGA 8×16, public domain; primary),
  `font_8x16_alt.h` (Spleen 8×16, BSD), `font_8x8.h` (ZX Spectrum 8×8).
  See `FONT_NOTES.md`.

## Dependencies (sibling checkouts under `~/repos`)

- [`rvvm-hal`](https://github.com/SolAstrius/rvvm-hal) — bare-metal HAL + vendored picolibc (build `picolibc-std`).
- `luajit-riscv` — the PLCT RISC-V LuaJIT fork, cross-built into `src/libluajit.a`
  with `-DLJ_RVVM_MCODE -DLUAJIT_USE_SYSMALLOC -DLUAJIT_NO_UNWIND` and the
  `LJ_HASPROFILE=1` host/target layout fix.
- [`RVVM`](https://github.com/LekKit/RVVM) — the emulator to run it on.
- Toolchain: `zig cc -target riscv64-freestanding-none` + `llvm-objcopy`.

## Build & run

```sh
make LUAJIT=$HOME/repos/luajit-riscv/src     # link against the JIT-enabled lib
make run                                     # rvvm firmware.bin -bochs_display ...
```

`make run` opens the RVVM window; type Lua into it. For headless/scripted use,
feed stdin (UART) and read stdout.

## License

MIT-ish for this firmware glue. Vendored font data carries its own (permissive)
licenses — see `FONT_NOTES.md`.
