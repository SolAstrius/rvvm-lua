# Console font upgrade: 8×8 → 8×16

## What changed

The framebuffer console previously used `font_8x8.h` (`font_8x8_ascii`), a ZX
Spectrum–derived 8×8 charset that looks crude at 80×50. This adds proper 8×16
console fonts that fit `gfx_text`'s required format (flat `uint8_t[256*cell_h]`,
8 pixels wide, MSB = leftmost pixel, `cell_h` rows per glyph).

## Recommended font: IBM VGA 8×16 (`font_8x16.h`)

- **Symbol:** `static const uint8_t font_8x16_ascii[256 * 16]`
- **Font:** IBM VGA 8×16 ROM character set (a.k.a. `VGA-ROM.F16`) — the classic
  PC text-mode font. The same bitmaps QEMU, Bochs, SeaBIOS, and the Linux
  kernel ship as their built-in VGA console font.
- **License:** Public domain. The raw IBM PC ROM glyph data carries no
  copyright notice and has been redistributed as PD by QEMU/Bochs/SeaBIOS for
  decades.
- **Provenance:** `spacerace/romfont`,
  `font-headers/IBM_VGA_8x16.h` (<https://github.com/spacerace/romfont>),
  originally `fntcol16.zip` (SimTel) extracted from a VGA BIOS ROM. The C array
  was re-emitted verbatim (same bytes) under the symbol `font_8x16_ascii` with
  a fresh header comment. Byte order unchanged.
- **Coverage:** all 256 CP437 code points populated (0x00–0xFF). ASCII
  0x20–0x7E are the standard Latin glyphs; 0x80–0xFF are CP437 box-drawing /
  accented / symbol glyphs (the firmware only emits 0x20–0x7E, but the extras
  are harmless and free).
- **Byte-count verified:** array is exactly `256*16 = 4096` bytes; compiles
  clean under `cc -std=c11 -Wall -Wextra`; glyph orientation spot-checked
  ('A', 'a', 'g' descender, blank space).

**Pick this one.** It is the safest, crispest, most authentic console look and
has the cleanest provenance.

## Alternative: Spleen 8×16 (`font_8x16_alt.h`)

- Same `font_8x16_ascii` symbol (drop-in swap — include only ONE header).
- **Font:** Spleen 8×16 by Frederic Cambus — a modern, clean monospace bitmap
  font. Slightly more contemporary/rounded than the retro IBM VGA look.
- **License:** BSD-2-Clause, Copyright (c) 2018–2026 Frederic Cambus (notice
  retained in the header).
- **Provenance:** `spleen-8x16.bdf` from <https://github.com/fcambus/spleen>,
  converted to the flat array by parsing the BDF directly (no external tool):
  each glyph's `BBX` is placed into an 8×16 cell, MSB-left, top row first.
- **Coverage:** full ASCII 0x20–0x7E (all 94 visible glyphs non-blank) plus the
  Latin-1 overlap of the BDF's first 256 code points; 192 of 256 cells
  populated, the rest blank. Verified 4096 bytes, compiles clean.

I'd go with **IBM VGA 8×16** for an authentic terminal feel; pick Spleen if you
want a slightly softer/more modern face. Both are equally easy to drop in.

## Exact integration changes for `main.c`

Three edits. (`main.c` was NOT modified by this task — apply these yourself.)

### 1. Swap the include (line 32)

```c
-#include "font_8x8.h"
+#include "font_8x16.h"        /* or "font_8x16_alt.h" for Spleen */
```

### 2. Update the grid constants (lines 96–97)

640×400 ÷ (8×16) = **80 columns × 25 rows** (was 80×50 with the 8×8 font).
ROWS must change from 50 to 25:

```c
 #define COLS 80
-#define ROWS 50
+#define ROWS 25
```

### 3. Update the `gfx_text_t` initializer (lines 104–105)

```c
-    .cell_h = 8,
+    .cell_h = 16,
     .scale = 1,
-    .font  = font_8x8_ascii,
+    .font  = font_8x16_ascii,
```

That's all. `COLS`/`ROWS` flow through `grid[COLS*ROWS]`, `con_newline`,
`con_putc`, and `gfx_text_scroll_up` automatically — no other constants to
touch. The comment on line 95 ("8x8 font ... 80x50") can be updated to
"8x16 font ... 80x25" for accuracy but isn't load-bearing.

The display stays 640×400 (`gfx_init_fdt(&g, &fdt, 640, 400)` unchanged) and
`scale` stays 1 (8×16 cells already fill the screen at 80×25).

## Optional: higher resolution (not the primary recommendation)

If you later want more text on screen with the same crisp 8×16 cells, bump the
RVVM/Bochs mode and the grid proportionally — the font is unchanged:

- **1280×720** → `gfx_init_fdt(&g, &fdt, 1280, 720)`, `COLS 160`, `ROWS 45`
  (160×45 = 7200 cells; `grid[]` grows accordingly). Run with
  `rvvm firmware.bin -bochs_display -res 1280x720 -nonet -nosound`.
- **1280×800** → `COLS 160`, `ROWS 50`.

Keep the simple **640×400 / 8×16 / 80×25** as the default; the above is only if
you want a denser console.
