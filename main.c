/*
 * LuaJIT bare-metal firmware for RVVM.
 *
 * One firmware, two faces: when a display is present it renders the REPL to the
 * framebuffer (Bochs Display / simple-framebuffer) via the HAL's gfx_text and
 * takes input from the HID keyboard (RVVM's i2c-HID); when headless it's a pure
 * UART REPL. Output always mirrors to the UART and UART input is accepted in
 * parallel, so the same binary is both window-interactive and scriptable.
 *
 * Run:  rvvm firmware.bin -bochs_display -nonet -nosound   (GUI)
 *       rvvm firmware.bin -nogui -nonet -nosound           (headless/UART)
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>

#include "uart.h"
#include "fdt.h"
#include "pci.h"
#include "i2c.h"
#include "gfx.h"
#include "gfx_text.h"
#include "hid.h"
#include "irq.h"
#include "rvvm.h"

#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"
#include "luajit.h"

#include "font_8x16.h"

/* picolibc heap size, handed to link.ld through its DEFINED(__heap_size)
 * override. We publish the symbol from this object rather than via
 * -Wl,--defsym because zig cc rejects that linker arg. The heap sits
 * below the stack, so this value sets the firmware's address-space
 * high-water mark and therefore the minimum RVVM `-mem`. Override from
 * the Makefile with -DRVVM_HEAP_SIZE=... */
#ifndef RVVM_HEAP_SIZE
#define RVVM_HEAP_SIZE 0x400000   /* 4 MiB (Makefile HEAP_SIZE overrides) */
#endif
#define RVVM_STR_(x) #x
#define RVVM_STR(x)  RVVM_STR_(x)
__asm__(".global __heap_size_req\n.equ __heap_size_req, " RVVM_STR(RVVM_HEAP_SIZE));

/* ---- JIT executable-memory pool (lj_mcode.c -> rvvm_mcode_alloc) ---------- */
#define MCODE_POOL_SZ (2u * 1024u * 1024u)
static uint8_t mcode_pool[MCODE_POOL_SZ] __attribute__((aligned(4096)));
static size_t  mcode_off = 0;

void *rvvm_mcode_alloc(size_t sz)
{
    sz = (sz + 4095u) & ~(size_t)4095u;
    if (mcode_off + sz > sizeof(mcode_pool)) {
        return NULL;
    }
    void *p = mcode_pool + mcode_off;
    mcode_off += sz;
    return p;
}
void rvvm_mcode_free(void *p, size_t sz)
{
    (void)p;
    (void)sz;
}
/* LuaJIT is built with LJ_HASPROFILE=1 so the target struct layout matches the
 * host buildvm (otherwise GG_State.dispatch[] shifts and function dispatch
 * traps). The SIGPROF profiler backend it then references is never started
 * here, so these two syscalls only need to exist for the link. */
int setitimer(int which, const void *new_value, void *old_value)
{
    (void)which;
    (void)new_value;
    (void)old_value;
    return -1;
}
int sigaction(int signum, const void *act, void *oldact)
{
    (void)signum;
    (void)act;
    (void)oldact;
    return -1;
}
/* picolibc fopen() backends — no filesystem, so these fail. */
int open(const char *p, int f, ...)
{
    (void)p;
    (void)f;
    return -1;
}
int close(int fd)
{
    (void)fd;
    return -1;
}
ssize_t read(int fd, void *b, size_t n)
{
    (void)fd;
    (void)b;
    (void)n;
    return -1;
}
ssize_t write(int fd, const void *b, size_t n)
{
    (void)fd;
    (void)b;
    (void)n;
    return -1;
}
off_t lseek(int fd, off_t o, int w)
{
    (void)fd;
    (void)o;
    (void)w;
    return -1;
}

/* ---- Framebuffer text console -------------------------------------------- */
/* 640x400 default Bochs mode, 8x8 font, scale 1 -> 80x50 character grid. */
#define COLS 80
#define ROWS 25
static uint8_t    grid[COLS * ROWS];
static gfx_t      g;
static gfx_text_t text = {
    .cols  = COLS,
    .rows  = ROWS,
    .cell_h = 16,
    .scale = 1,
    .font  = font_8x16_ascii,
    .chars = grid,
    .attrs = NULL,
    .fg    = 0x0033FF66u, /* phosphor-ish green */
    .bg    = 0x00000000u,
};
static hid_keyboard_t kb;
static bool           gfx_up  = false;
static bool           kb_up   = false;
static uint32_t       cur_col = 0;
static uint32_t       cur_row = 0;

static void con_render(void)
{
    if (gfx_up) {
        gfx_text_render(&text, &g, 0, 0);
        gfx_present_all(&g);
    }
}

static void con_newline(void)
{
    cur_col = 0;
    if (++cur_row >= ROWS) {
        gfx_text_scroll_up(&text, 1, 0);
        cur_row = ROWS - 1;
    }
}

#define TAB_WIDTH 8
static void con_putc(char c)
{
    if (c == '\n') {
        uart_putc('\n');
        con_newline();
        return;
    }
    if (c == '\t') {
        /* Expand to the next tab stop with spaces so alignment is visible. */
        uint32_t n = TAB_WIDTH - (cur_col % TAB_WIDTH);
        while (n--) {
            con_putc(' ');
        }
        return;
    }
    if (c == '\b') {
        uart_putc('\b');
        if (cur_col > 0) {
            cur_col--;
            grid[cur_row * COLS + cur_col] = ' ';
        }
        return;
    }
    if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7e) {
        return;
    }
    uart_putc(c); /* mirror printable chars to UART */
    grid[cur_row * COLS + cur_col] = (uint8_t)c;
    if (++cur_col >= COLS) {
        con_newline();
    }
}

static void con_puts(const char *s)
{
    while (*s) {
        con_putc(*s++);
    }
}

/* ---- USB HID usage -> ASCII ---------------------------------------------- */
static char usage_to_ascii(uint8_t u, bool shift)
{
    if (u >= 0x04 && u <= 0x1d) {
        return (char)((shift ? 'A' : 'a') + (u - 0x04)); /* letters */
    }
    if (u >= 0x1e && u <= 0x26) { /* 1-9 */
        static const char sym[] = "!@#$%^&*(";
        return shift ? sym[u - 0x1e] : (char)('1' + (u - 0x1e));
    }
    switch (u) {
        case 0x27: return shift ? ')' : '0';
        case 0x28: return '\n'; /* Enter */
        case 0x2a: return '\b'; /* Backspace */
        case 0x2b: return '\t';
        case 0x2c: return ' ';
        case 0x2d: return shift ? '_' : '-';
        case 0x2e: return shift ? '+' : '=';
        case 0x2f: return shift ? '{' : '[';
        case 0x30: return shift ? '}' : ']';
        case 0x31: return shift ? '|' : '\\';
        case 0x33: return shift ? ':' : ';';
        case 0x34: return shift ? '"' : '\'';
        case 0x35: return shift ? '~' : '`';
        case 0x36: return shift ? '<' : ',';
        case 0x37: return shift ? '>' : '.';
        case 0x38: return shift ? '?' : '/';
        default: return 0;
    }
}

/* ---- interrupt-fed input ring -------------------------------------------- */
/* Both input sources — the i2c-HID keyboard and the UART — are wired
 * through the PLIC (see kmain). Their handlers run in interrupt context
 * and must stay short, so they do the bare minimum: translate to ASCII
 * and push one byte into this ring. The REPL (main context) drains the
 * ring, doing the echo / line-editing / framebuffer work. That keeps the
 * console state single-writer and lets the hart sleep in wfi between
 * keystrokes instead of spinning.
 *
 * Single-producer (whichever ISR fired) / single-consumer (the REPL)
 * lockless ring: 32-bit aligned head/tail are written by exactly one
 * side each, so on a single hart no lock is needed. */
#define IN_RING_SZ 256u                 /* power of two */
static volatile uint8_t  in_ring[IN_RING_SZ];
static volatile uint32_t in_head;       /* consumer advances */
static volatile uint32_t in_tail;       /* producer (ISR) advances */

/* Set once kmain has wired at least one PLIC input source. When false
 * (PLIC/UART interrupt unavailable) the REPL polls instead of sleeping,
 * so it can never wfi with nothing able to wake it. */
static bool input_irq_driven = false;

static void in_push(uint8_t c)          /* ISR context */
{
    uint32_t tail = in_tail;
    uint32_t next = (tail + 1u) & (IN_RING_SZ - 1u);
    if (next == in_head) {
        return;                         /* full — drop (REPL can't keep up) */
    }
    in_ring[tail] = c;
    in_tail = next;
}

static int in_pop(void)                 /* main context */
{
    if (in_head == in_tail) {
        return -1;
    }
    uint8_t c = in_ring[in_head];
    in_head = (in_head + 1u) & (IN_RING_SZ - 1u);
    return (int)c;
}

static bool in_empty(void)
{
    return in_head == in_tail;
}

/* ---- line editing (main context) ----------------------------------------- */
static char line_buf[512];
static int  line_len   = 0;
static bool line_ready = false;
static bool shift_down = false;

static void feed_char(char c)
{
    if (c == '\r' || c == '\n') {
        con_putc('\n');
        line_ready = true;
    } else if (c == '\b' || c == 0x7f) {
        if (line_len > 0) {
            line_len--;
            con_putc('\b');
        }
    } else if (line_len < (int)sizeof(line_buf) - 1) {
        line_buf[line_len++] = c;
        con_putc(c);
    }
}

/* ---- interrupt handlers (push only; no console/render work here) ---------- */
static void key_cb(uint8_t usage, bool pressed, void *ctx)
{
    (void)ctx;
    if (usage == 0xe1 || usage == 0xe5) { /* L/R shift */
        shift_down = pressed;
        return;
    }
    if (!pressed) {
        return;
    }
    char c = usage_to_ascii(usage, shift_down);
    if (c) {
        in_push((uint8_t)c);
    }
}

/* UART RX-data interrupt: drain the FIFO so LSR.DR (and the PLIC source)
 * de-asserts, queuing every byte for the REPL. */
static void uart_rx_irq(uint32_t source, void *ctx)
{
    (void)source;
    (void)ctx;
    int uc;
    while ((uc = uart_getc_nb()) >= 0) {
        in_push((uint8_t)uc);
    }
}

/* Block until a full line is entered, sleeping in wfi between events.
 * Input arrives via interrupts (keyboard + UART) into in_ring; we drain
 * it here, then idle. The disable/check/wfi/enable dance closes the
 * lost-wakeup window: with interrupts masked, a byte that arrives after
 * the emptiness check still leaves its PLIC source pending, so wfi
 * returns immediately rather than sleeping through it. */
static const char *get_line(void)
{
    line_len   = 0;
    line_ready = false;
    for (;;) {
        int c;
        /* Stop at the newline: feed_char sets line_ready, and any bytes
         * already queued past it must stay in the ring for the next
         * get_line() rather than being appended to this line. */
        while (!line_ready && (c = in_pop()) >= 0) {
            feed_char((char)c);
        }
        if (line_ready) {
            break;
        }
        con_render();

        if (input_irq_driven) {
            irq_global_disable();
            if (in_empty() && !line_ready) {
                __asm__ volatile ("wfi");
            }
            irq_global_enable();
        } else {
            /* No interrupt source wired — poll the devices into the ring
             * (key_cb / in_push run in this context just fine). */
            if (kb_up) {
                hid_kb_poll(&kb, key_cb, NULL);
            }
            int uc;
            while ((uc = uart_getc_nb()) >= 0) {
                in_push((uint8_t)uc);
            }
        }
    }
    line_buf[line_len] = '\0';
    return line_buf;
}

/* ---- Lua glue ------------------------------------------------------------ */
static void open_lib(lua_State *L, const char *name, lua_CFunction f)
{
    lua_pushcfunction(L, f);
    lua_pushstring(L, name);
    lua_call(L, 1, 0);
}

/* Replacement for the base-library print: route to the framebuffer console. */
static int gui_print(lua_State *L)
{
    int n = lua_gettop(L);
    for (int i = 1; i <= n; i++) {
        if (i > 1) {
            con_putc('\t');
        }
        lua_getglobal(L, "tostring");
        lua_pushvalue(L, i);
        lua_call(L, 1, 1);
        const char *s = lua_tostring(L, -1);
        con_puts(s ? s : "?");
        lua_pop(L, 1);
    }
    con_putc('\n');
    return 0;
}

static void print_value(lua_State *L, int idx)
{
    lua_getglobal(L, "tostring");
    lua_pushvalue(L, idx);
    lua_call(L, 1, 1);
    const char *s = lua_tostring(L, -1);
    con_puts(s ? s : "?");
    lua_pop(L, 1);
}

static void repl(lua_State *L)
{
    for (;;) {
        con_puts("lua> ");
        con_render();
        const char *line = get_line();
        if (line[0] == '\0') {
            continue;
        }
        int  status;
        char chunk[540];
        snprintf(chunk, sizeof(chunk), "return %s", line);
        status = luaL_loadstring(L, chunk);
        if (status != 0) {
            lua_pop(L, 1);
            status = luaL_loadstring(L, line);
        }
        if (status == 0) {
            status = lua_pcall(L, 0, LUA_MULTRET, 0);
        }
        if (status != 0) {
            con_puts("error: ");
            con_puts(lua_tostring(L, -1) ? lua_tostring(L, -1) : "?");
            con_putc('\n');
            lua_pop(L, 1);
        } else {
            int n = lua_gettop(L);
            for (int i = 1; i <= n; i++) {
                if (i > 1) {
                    con_putc('\t');
                }
                print_value(L, i);
            }
            if (n > 0) {
                con_putc('\n');
            }
            lua_settop(L, 0);
        }
        con_render();
    }
}

void kmain(uint64_t hartid, uint64_t fdt_addr)
{
    (void)hartid;
    uart_init(0);

    fdt_t fdt;
    uint32_t uart_off = UINT32_MAX, plic_off = UINT32_MAX;
    uint64_t plic_at  = 0;
    bool  have_fdt = fdt_init(&fdt, (const void *)(uintptr_t)fdt_addr);
    if (have_fdt) {
        uint64_t at = 0;
        uart_off = fdt_find_compatible(&fdt, "ns16550a");
        if (uart_off != UINT32_MAX && fdt_node_reg64(&fdt, uart_off, 0, &at, NULL)) {
            uart_init((uintptr_t)at);
        }
        uint32_t off = fdt_find_compatible(&fdt, "pci-host-ecam-generic");
        if (off != UINT32_MAX && fdt_node_reg64(&fdt, off, 0, &at, NULL)) {
            pci_init((uintptr_t)at);
        }
        off = fdt_find_compatible(&fdt, "opencores,i2c-ocores");
        if (off != UINT32_MAX && fdt_node_reg64(&fdt, off, 0, &at, NULL)) {
            i2c_init((uintptr_t)at);
        }
        plic_off = fdt_find_compatible(&fdt, "sifive,plic-1.0.0");
        if (plic_off != UINT32_MAX) {
            fdt_node_reg64(&fdt, plic_off, 0, &plic_at, NULL);
        }
    }

    if (have_fdt && gfx_init_fdt(&g, &fdt, 640, 400)) {
        gfx_fill(&g, 0x00000000u);
        gfx_text_clear(&text, 0);
        gfx_up = true;
        kb_up  = hid_kb_init_fdt(&kb, &fdt);
    }

    /* Interrupt-driven input: both the keyboard and the UART deliver
     * bytes through the PLIC, so the REPL can sleep in wfi instead of
     * polling. Source numbers come from the device tree / PCI config —
     * never hardcoded. irq_init() claims the trap vector and arms the
     * external-interrupt CSR bit; irq_global_enable() (last) flips on
     * mstatus.MIE once every source is wired. */
    uint32_t uart_src = 0, kbd_src = 0;
    if (have_fdt && plic_off != UINT32_MAX) {
        irq_init((uintptr_t)plic_at);

        uart_src = fdt_node_interrupt(&fdt, uart_off);
        if (uart_src) {
            irq_register(uart_src, uart_rx_irq, NULL);
            irq_set_priority(uart_src, 3);
            irq_enable(uart_src);
            uart_irq_rx_enable(true);   /* arm the NS16550A RX-data IRQ */
        }

        if (kb_up) {
            kbd_src = hid_kb_irq_attach(&kb, &fdt, key_cb, NULL);
        }

        irq_global_enable();
        input_irq_driven = (uart_src != 0) || (kbd_src != 0);
    }

    con_puts("=== LuaJIT on RVVM (bare metal, framebuffer console) ===\n");
    con_puts(LUAJIT_VERSION "  --  riscv64, picolibc, rvvm-hal\n");
    con_puts(gfx_up ? "gfx: up. " : "gfx: HEADLESS. ");
    con_puts(kb_up ? "keyboard: ready. " : "keyboard: none (use UART). ");
    con_puts(input_irq_driven ? "input: irq-driven (wfi idle).\n\n"
                              : "input: polled.\n\n");

    lua_State *L = luaL_newstate();
    if (!L) {
        con_puts("luaL_newstate() failed\n");
        con_render();
        for (;;) {
            __asm__ volatile("wfi");
        }
    }
    open_lib(L, "", luaopen_base);
    open_lib(L, LUA_TABLIBNAME, luaopen_table);
    open_lib(L, LUA_STRLIBNAME, luaopen_string);
    open_lib(L, LUA_MATHLIBNAME, luaopen_math);
    open_lib(L, LUA_BITLIBNAME, luaopen_bit);
    open_lib(L, LUA_JITLIBNAME, luaopen_jit);

    /* Route Lua's print() to the framebuffer console. */
    lua_pushcfunction(L, gui_print);
    lua_setglobal(L, "print");

    con_puts("type Lua.  e.g.   for i=1,5 do print(string.rep('*', i)) end\n\n");
    repl(L);
}
