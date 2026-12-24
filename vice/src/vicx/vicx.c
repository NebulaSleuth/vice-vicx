/*
 * vicx.c - VIC-X graphics and memory extension (v1, v2, and the v3 features).
 *
 * Implements, per the VIC-X spec:
 *   - v2 (spec 0.2): VERSION $02, CAP_FEAT bit 7 and CAP_FEAT2 $D05C,
 *     STATUS2 $D06A, the maths unit $D061-$D069 (X6), and CTRL bit 5, no
 *     badlines (X8: vicii-cycle.c skips the badline check and
 *     vicii-draw-cycle.c draws the graphics as background while
 *     vicx_nobadlines is set)
 *   - the v3 features, each switched on by its CAP_FEAT2 bit (resource
 *     VICXFeat2, default $A0: v2 only): port offsets $D05D-$D060 (X7),
 *     opaque colour 0 (X4: layer mode bit 4), hires layers, 2-bit bitmaps
 *     and text layers (X1-X3) and the pixel blitter (X5); and the Kawari
 *     front-end (resource VICXKawari, default off)
 *   - the $D06F unlock ($56 $58 $21 written consecutively, $00 relocks,
 *     every reset locks); while locked $D040-$D06F are stock VIC-II mirrors
 *   - ID, VERSION and capability registers $D040-$D047, CTRL $D048,
 *     IRQ_EN/IRQ_STAT/FRAME $D049-$D04B
 *   - VRAM ports 0 and 1 ($D04C-$D053) with step codes, reaching 128 KB of
 *     VRAM ($00000-$1FFFF) and register space $20000-$209FF
 *   - the 256 x 4 byte palette at $20000; entries 0-15 reset to the
 *     emulator's current C64 palette
 *   - CTRL bit 3: VIC-II colours shown through palette entries 0-15
 *   - step 2: layer 0 as an 8-bit 320x200 bitmap from VRAM (CTRL bit 0),
 *     behind the VIC-II, showing through VIC-II pixels drawn in the $D021
 *     background colour when CTRL bit 4 is set; layer setup and CTRL are
 *     latched at the start of each raster line (v2.1: with CTRL bit 6 the
 *     layer setup is a copy made at the start of the frame instead)
 *
 * Colour path: VICE's VIC-II writes one 8-bit colour index per pixel into a
 * line buffer.  Layer pixels are written into that buffer as their VIC-X
 * palette index, and while the remap or a layer is on the canvas palette is
 * replaced by a 256-entry one built from the VIC-X palette (entries 0-15 are
 * the stock colours unless the remap is on).  Limitations:
 *   - the canvas palette is rebuilt once per frame, so palette writes in the
 *     middle of a frame show from the next frame;
 *   - with the remap off, layer pixels using entries 0-15 show the stock
 *     VIC-II colours rather than VIC-X entries 0-15 (they are the same after
 *     a reset).
 *
 * This file is part of VICE, the Versatile Commodore Emulator.
 * See README for copyright notice.
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA
 *  02111-1307  USA.
 *
 */

#include "vice.h"

#include <stdio.h>
#include <string.h>

#include "alarm.h"
#include "cmdline.h"
#include "interrupt.h"
#include "log.h"
#include "maincpu.h"
#include "mem.h"
#include "c64/cart/reu.h"
#include "monitor.h"
#include "palette.h"
#include "resources.h"
#include "snapshot.h"
#include "types.h"
#include "util.h"
#include "lib.h"
#include "vicii.h"
#include "viciitypes.h"
#include "vicii-mem.h"
#include "vicii-irq.h"
#include "video.h"
#include "videoarch.h"
#include "vicx.h"

/* ------------------------------------------------------------------------- */
/* state */

#define VICX_PAL_LOG_MAX    2048    /* palette writes logged per line */
#define VICX_SLOT_HASH      1024    /* RGB -> slot table, power of 2 */

typedef struct vicx_port_s {
    uint32_t addr;      /* 18-bit address */
    uint8_t step;       /* step code: bits 3-6 index, bit 7 backwards */
    uint8_t ofs;        /* v2 (X7): offset for Px_ODATA */
} vicx_port_t;

typedef struct vicx_s {
    int unlocked;
    int seq;                    /* unlock bytes matched so far (0-2) */
    uint8_t ctrl;
    uint8_t irq_en;
    uint8_t irq_stat;
    uint8_t frame;
    uint8_t win[6];             /* W0_PAGE lo/hi, W0_SLOT, W1_... */
    vicx_port_t port[2];
    uint16_t math_a, math_b;    /* v2 (X6): operands */
    uint32_t math_r;            /* product, or quotient (low) and remainder (high) */
    uint8_t math_flags;         /* MATH_OP read: bit 0 divide by zero */
    uint8_t status2;            /* v2: STATUS2 */
    uint8_t regspace[VICX_REGSPACE_SIZE];
    uint8_t vram[VICX_VRAM_SIZE];

    /* values latched at the start of the current raster line */
    uint8_t line_ctrl;
    uint8_t line_layer[2][VICX_LAYER_SETUP_SIZE];
    uint8_t line_order;
    /* v2.1: the layer setup as it was at the start of the frame, or when
       CTRL bit 6 was set; the lines use it while the bit is set */
    uint8_t frame_layer[2][VICX_LAYER_SETUP_SIZE];
    unsigned int line_left, line_right;     /* wide window, latched per line */
    unsigned int frame_top, frame_bottom;   /* wide window, latched per frame */

    /* sprite engine: table latched at the start of the frame, and what
       the current frame has found so far (published at the next frame) */
    uint8_t spr_table[VICX_SPR_COUNT * VICX_SPR_ENTRY_SIZE];
    uint8_t spr_status;
    unsigned int coll_count;

    /* v2 (X3) text layers: the character sets (4 KB each, read at the
       start of a frame) and the blink: +22 as last seen, frames counted,
       phase (1 = shown) */
    uint8_t font[2][VICX_FONT_SIZE];
    uint8_t blink_p[2], blink_cnt[2], blink_on[2];
    uint8_t coll_pairs[VICX_SPR_COLL_MAX][2];
    uint8_t coll_seen[VICX_SPR_COUNT * VICX_SPR_COUNT / 8];

    unsigned int int_num;       /* CPU interrupt source */

    /* DMA engine */
    int dma_busy;
    int dma_irq_pending;        /* when the chain or list ends: 1 raise IRQ_STAT bit 1 (done), 2 bit 3 (fault) */
    CLOCK dma_done_clk;
    int int_valid;              /* int_num has been registered */

    /* emulator-side bookkeeping, not machine state */
    int stock_palette_pending;  /* entries 0-15 still to be filled from the C64 palette */
    uint8_t stock_rgb[16][3];   /* the stock canvas colours, for entries 0-15 */
    int stock_rgb_valid;

    /* Colour path.  Once a program turns on remapping, a layer or the
       sprite engine, every line is translated to RGB as it is drawn: VIC-II
       pixels take the stock colour (or palette entry n with remapping),
       layer and sprite pixels their palette entry, with the palette as it
       stood at that pixel.  Each RGB gets a slot of a 256-entry canvas
       palette, rebuilt at the end of every frame. */
    int colour_active;          /* lines go through the slot palette */
    int remap_active;           /* the canvas shows the slot palette */
    uint8_t line_pal[256][3];   /* palette at the start of the line being drawn */
    int line_stale_offset;      /* dbuf_offset when the line began, before the draw reset */
    unsigned int log_count;     /* palette writes during the line */
    int log_overflow_x;         /* first pixel of writes the log had no room for, or -1 */
    struct {
        uint16_t x;             /* first pixel the write shows on */
        uint16_t addr;          /* register-space offset, below $400 */
        uint8_t value;
    } pal_log[VICX_PAL_LOG_MAX];
    uint32_t slot_rgb[256];
    uint8_t slot_live[256];     /* the slot holds a colour */
    uint8_t slot_used[256];     /* a line of this frame uses it */
    int slots_changed;          /* the canvas palette needs rebuilding */
    int slots_full_logged;
    uint32_t hash_key[VICX_SLOT_HASH];  /* RGB + 1, 0 = empty */
    uint8_t hash_slot[VICX_SLOT_HASH];
} vicx_t;

static vicx_t vicx;

static int vicx_enabled = 0;    /* resource "VICXEnable" */

/* The feature set, chosen at run time.  The default is VIC-X v2.1: the
   maths unit (X6), the no-badlines bit (X8) and the frame latch.  The v3 features are here
   too and switched off: a feature that is off behaves as in a build without
   it (its registers read $FF and ignore writes, its mode and CTRL bits do
   nothing, hdl/vicx.vhd's HAS_* generics).  The Kawari front-end needs port
   offsets (X7), as the HDL does. */
static int vicx_feat2 = VICX_FEAT2_V2;  /* resource "VICXFeat2": what CAP_FEAT2 reads */
static int vicx_kawari = 0;             /* resource "VICXKawari": the Kawari front-end asked for */
static int vicx_flatch = 1;             /* resource "VICXFrameLatch": v2.1's CTRL bit 6 (0: as v2.0) */
#define VICX_CAP_FEAT2  ((unsigned int)vicx_feat2)
#define VICX_HAS_KAWARI (vicx_kawari && (vicx_feat2 & VICX_FEAT2_PORTOFS))
#define VICX_CAP_FEAT   (VICX_CAP_FEAT_V1 | VICX_CAP_FEAT_FEAT2 | (VICX_HAS_KAWARI ? VICX_CAP_FEAT_KAWARI : 0) \
                         | (vicx_flatch ? VICX_CAP_FEAT_FLATCH : 0))
#define VICX_CAP_BLIT   (VICX_CAP_BLIT_FIXED | ((vicx_feat2 & VICX_FEAT2_PIXBLIT) ? VICX_CAP_BLIT_PIXEL : 0))
int vicx_nobadlines = 0;        /* v2 (X8), latched per line */
static log_t vicx_log = LOG_DEFAULT;

static const uint8_t unlock_key[3] = { 0x56, 0x58, 0x21 };

static const uint16_t step_table[16] = {
    0, 1, 2, 4, 8, 16, 32, 40, 64, 80, 128, 160, 256, 320, 512, 640
};

/* Fallback C64 colours (the VICE "pepto-pal" palette), used if the canvas
   has no palette yet when VIC-X needs one. */
static const uint8_t fallback_palette[16][3] = {
    { 0x00, 0x00, 0x00 }, { 0xff, 0xff, 0xff }, { 0x68, 0x37, 0x2b }, { 0x70, 0xa4, 0xb2 },
    { 0x6f, 0x3d, 0x86 }, { 0x58, 0x8d, 0x43 }, { 0x35, 0x28, 0x79 }, { 0xb8, 0xc7, 0x6f },
    { 0x6f, 0x4f, 0x25 }, { 0x43, 0x39, 0x00 }, { 0x9a, 0x67, 0x59 }, { 0x44, 0x44, 0x44 },
    { 0x6c, 0x6c, 0x6c }, { 0x9a, 0xd2, 0x84 }, { 0x6c, 0x5e, 0xb5 }, { 0x95, 0x95, 0x95 }
};

/* ------------------------------------------------------------------------- */
/* palette */

/* Remember the colours the canvas shows while no VIC-X palette is active. */
static void capture_stock_rgb(void)
{
    struct video_canvas_s *canvas = vicii_get_canvas();
    int i;

    if (vicx.remap_active || canvas == NULL || canvas->palette == NULL
        || canvas->palette->num_entries < 16) {
        return;
    }
    for (i = 0; i < 16; i++) {
        vicx.stock_rgb[i][0] = canvas->palette->entries[i].red;
        vicx.stock_rgb[i][1] = canvas->palette->entries[i].green;
        vicx.stock_rgb[i][2] = canvas->palette->entries[i].blue;
    }
    vicx.stock_rgb_valid = 1;
}

static const uint8_t *stock_colour(unsigned int i)
{
    return vicx.stock_rgb_valid ? vicx.stock_rgb[i] : fallback_palette[i];
}

static uint32_t rgb_key(const uint8_t *c)
{
    return ((uint32_t)c[0] << 16) | ((uint32_t)c[1] << 8) | c[2];
}

/* Show the slot palette on the canvas. */
static void canvas_install(void)
{
    struct video_canvas_s *canvas = vicii_get_canvas();
    palette_t *p;
    unsigned int i;

    if (canvas == NULL) {
        return;
    }
    p = palette_create(256, NULL);
    if (p == NULL) {
        return;
    }
    for (i = 0; i < 256; i++) {
        p->entries[i].red = (uint8_t)(vicx.slot_rgb[i] >> 16);
        p->entries[i].green = (uint8_t)(vicx.slot_rgb[i] >> 8);
        p->entries[i].blue = (uint8_t)vicx.slot_rgb[i];
    }
    video_color_set_palette_override(canvas, p);
    palette_free(p);
    vicx.remap_active = 1;
    vicx.slots_changed = 0;
}

/* Back to the configured palette and untranslated lines. */
static void colour_off(void)
{
    struct video_canvas_s *canvas = vicii_get_canvas();

    if (vicx.remap_active && canvas != NULL) {
        video_color_set_palette_override(canvas, NULL);
    }
    vicx.remap_active = 0;
    vicx.colour_active = 0;
}

static void hash_rebuild(void)
{
    unsigned int s, h;

    memset(vicx.hash_key, 0, sizeof(vicx.hash_key));
    for (s = 0; s < 256; s++) {
        if (vicx.slot_live[s]) {
            h = (vicx.slot_rgb[s] * 2654435761u) >> 22;
            while (vicx.hash_key[h] != 0) {
                h = (h + 1) & (VICX_SLOT_HASH - 1);
            }
            vicx.hash_key[h] = vicx.slot_rgb[s] + 1;
            vicx.hash_slot[h] = (uint8_t)s;
        }
    }
}

/* The slot showing `rgb' in this frame; a new one if there is room (a free
   slot, or one this frame has not used), else the nearest colour in use. */
static uint8_t slot_for(uint32_t rgb)
{
    unsigned int h = (rgb * 2654435761u) >> 22;
    unsigned int s, best = 0;
    long best_d = -1;

    while (vicx.hash_key[h] != 0) {
        if (vicx.hash_key[h] == rgb + 1) {
            s = vicx.hash_slot[h];
            vicx.slot_used[s] = 1;
            return (uint8_t)s;
        }
        h = (h + 1) & (VICX_SLOT_HASH - 1);
    }
    for (s = 0; s < 256; s++) {
        if (!vicx.slot_live[s]) {
            vicx.slot_live[s] = 1;
            vicx.slot_used[s] = 1;
            vicx.slot_rgb[s] = rgb;
            vicx.hash_key[h] = rgb + 1;
            vicx.hash_slot[h] = (uint8_t)s;
            vicx.slots_changed = 1;
            return (uint8_t)s;
        }
    }
    /* No free slot: take one that only the previous frame used.  The canvas
       palette is installed at the end of the frame, so no line of this
       frame refers to it.  (Without this a palette fade, which needs a new
       set of colours every frame, falls back to the nearest of the last
       frame's colours and flickers.) */
    for (s = 0; s < 256; s++) {
        if (!vicx.slot_used[s]) {
            vicx.slot_live[s] = 1;
            vicx.slot_used[s] = 1;
            vicx.slot_rgb[s] = rgb;
            vicx.slots_changed = 1;
            hash_rebuild();
            return (uint8_t)s;
        }
    }
    /* more than 256 colours in one frame */
    if (!vicx.slots_full_logged) {
        log_warning(vicx_log, "more than 256 colours in one frame; showing the nearest");
        vicx.slots_full_logged = 1;
    }
    for (s = 0; s < 256; s++) {
        long dr = (long)((rgb >> 16) & 0xff) - (long)((vicx.slot_rgb[s] >> 16) & 0xff);
        long dg = (long)((rgb >> 8) & 0xff) - (long)((vicx.slot_rgb[s] >> 8) & 0xff);
        long db = (long)(rgb & 0xff) - (long)(vicx.slot_rgb[s] & 0xff);
        long d = dr * dr + dg * dg + db * db;
        if (best_d < 0 || d < best_d) {
            best_d = d;
            best = s;
        }
    }
    vicx.slot_used[best] = 1;
    return (uint8_t)best;
}

/* Start translating lines: slots 0-15 hold the stock colours, so lines
   drawn earlier in this frame still show right. */
static void colour_on(void)
{
    unsigned int i;

    capture_stock_rgb();
    memset(vicx.slot_live, 0, sizeof(vicx.slot_live));
    memset(vicx.slot_used, 0, sizeof(vicx.slot_used));
    memset(vicx.slot_rgb, 0, sizeof(vicx.slot_rgb));
    for (i = 0; i < 16; i++) {
        vicx.slot_rgb[i] = rgb_key(stock_colour(i));
        vicx.slot_live[i] = 1;
        vicx.slot_used[i] = 1;
    }
    hash_rebuild();
    vicx.slots_changed = 1;
    vicx.colour_active = 1;
}

/* Fill palette entries 0-15 from the C64 palette the emulator currently
   shows (the VICE counterpart of "the palette chosen in the Ultimate menu"). */
static void palette_load_stock(void)
{
    struct video_canvas_s *canvas = vicii_get_canvas();
    int i;

    vicx.stock_palette_pending = 0;
    capture_stock_rgb();

    if (vicx.stock_rgb_valid) {
        for (i = 0; i < 16; i++) {
            vicx.regspace[i * 4 + 0] = vicx.stock_rgb[i][0];
            vicx.regspace[i * 4 + 1] = vicx.stock_rgb[i][1];
            vicx.regspace[i * 4 + 2] = vicx.stock_rgb[i][2];
            vicx.regspace[i * 4 + 3] = 0;
        }
    } else if (canvas != NULL && canvas->palette != NULL
        && canvas->palette->num_entries >= 16 && !vicx.remap_active) {
        for (i = 0; i < 16; i++) {
            vicx.regspace[i * 4 + 0] = canvas->palette->entries[i].red;
            vicx.regspace[i * 4 + 1] = canvas->palette->entries[i].green;
            vicx.regspace[i * 4 + 2] = canvas->palette->entries[i].blue;
            vicx.regspace[i * 4 + 3] = 0;
        }
    } else {
        for (i = 0; i < 16; i++) {
            vicx.regspace[i * 4 + 0] = fallback_palette[i][0];
            vicx.regspace[i * 4 + 1] = fallback_palette[i][1];
            vicx.regspace[i * 4 + 2] = fallback_palette[i][2];
            vicx.regspace[i * 4 + 3] = 0;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* ports */

static uint8_t port_mem_read(uint32_t addr)
{
    if (addr < VICX_VRAM_SIZE) {
        return vicx.vram[addr];
    }
    addr -= VICX_REGSPACE_BASE;
    if (addr < VICX_REGSPACE_SIZE) {
        if (addr < 0x40 && vicx.stock_palette_pending) {
            palette_load_stock();
        }
        return vicx.regspace[addr];
    }
    return 0xff;        /* unmapped */
}

static void port_mem_write(uint32_t addr, uint8_t value)
{
    if (addr < VICX_VRAM_SIZE) {
        vicx.vram[addr] = value;
        return;
    }
    addr -= VICX_REGSPACE_BASE;
    if (addr < VICX_REGSPACE_SIZE) {
        if (addr < 0x40 && vicx.stock_palette_pending) {
            palette_load_stock();
        }
        if (vicx.colour_active && addr < 0x400 && (addr & 3) != 3) {
            /* the write shows from the next pixel the VIC-II draws; at the
               start of a line the draw position has not wrapped yet */
            int x = (vicii.dbuf_offset == vicx.line_stale_offset) ? 0 : vicii.dbuf_offset;
            if (vicx.log_count < VICX_PAL_LOG_MAX) {
                vicx.pal_log[vicx.log_count].x = (uint16_t)x;
                vicx.pal_log[vicx.log_count].addr = (uint16_t)addr;
                vicx.pal_log[vicx.log_count].value = value;
                vicx.log_count++;
            } else if (vicx.log_overflow_x < 0) {
                vicx.log_overflow_x = x;
            }
        }
        vicx.regspace[addr] = value;
    }
    /* writes to unmapped port space are ignored */
}

static void port_step(vicx_port_t *p)
{
    uint32_t step = step_table[(p->step >> 3) & 0x0f];

    if (p->step & 0x80) {
        p->addr = (p->addr - step) & VICX_PORT_MASK;
    } else {
        p->addr = (p->addr + step) & VICX_PORT_MASK;
    }
}

static uint8_t port_addr_read(const vicx_port_t *p, int byte)
{
    switch (byte) {
        case 0:
            return (uint8_t)(p->addr & 0xff);
        case 1:
            return (uint8_t)((p->addr >> 8) & 0xff);
        default:
            return (uint8_t)(((p->addr >> 16) & 0x03) | (p->step & 0xf8));
    }
}

static void port_addr_write(vicx_port_t *p, int byte, uint8_t value)
{
    switch (byte) {
        case 0:
            p->addr = (p->addr & 0x3ff00) | value;
            break;
        case 1:
            p->addr = (p->addr & 0x300ff) | ((uint32_t)value << 8);
            break;
        default:
            p->addr = (p->addr & 0x0ffff) | ((uint32_t)(value & 0x03) << 16);
            p->step = value & 0xf8;
            break;
    }
}

/* ------------------------------------------------------------------------- */
/* registers (unlocked) */

/* The VIC-X IRQ shares the CPU's IRQ line with the VIC-II. */
static void irq_update(void)
{
    if (vicx.int_valid) {
        maincpu_set_irq(vicx.int_num, (vicx_enabled && (vicx.irq_stat & vicx.irq_en)) ? 1 : 0);
    }
}

/* ------------------------------------------------------------------------- */
/* XRAM: the REU's memory */

static uint8_t xram_cap(void)
{
    unsigned int size;

    reu_get_ram(&size);
    return (uint8_t)(size >> 20);
}

static uint8_t xram_read(uint32_t addr)
{
    unsigned int size;
    uint8_t *ram = reu_get_ram(&size);

    return ram ? ram[(addr & 0xffffff) % size] : 0xff;
}

static void xram_write(uint32_t addr, uint8_t value)
{
    unsigned int size;
    uint8_t *ram = reu_get_ram(&size);

    if (ram) {
        ram[(addr & 0xffffff) % size] = value;
    }
}

/* ------------------------------------------------------------------------- */
/* CPU windows */

static void (*mem_hook)(void) = NULL;
static const uint16_t slot_base[8] = { 0x2000, 0x4000, 0x6000, 0x8000, 0xa000, 0xe000, 0, 0 };

void vicx_set_mem_hook(void (*update)(void))
{
    mem_hook = update;
}

static void windows_changed(void)
{
    if (mem_hook) {
        mem_hook();
    }
}

/* Is any window switched on in an allowed slot? */
int vicx_windows_active(void)
{
    int w;

    if (!vicx_enabled) {
        return 0;
    }
    for (w = 0; w < 2; w++) {
        uint8_t slot = vicx.win[w * 3 + 2];
        if ((slot & VICX_SLOT_ENABLE) && slot_base[slot & 7]) {
            return 1;
        }
    }
    return 0;
}

/* Which window (0 or 1) covers CPU page `page', or -1.  W0 wins if both sit
   in the same slot.  Slots 6 and 7 are not allowed: such a window is off. */
int vicx_window_for_page(unsigned int page)
{
    int w;

    if (!vicx_enabled) {
        return -1;
    }
    for (w = 0; w < 2; w++) {
        uint8_t slot = vicx.win[w * 3 + 2];
        uint16_t base = slot_base[slot & 7];
        if ((slot & VICX_SLOT_ENABLE) && base && (page >> 5) == (unsigned int)(base >> 13)) {
            return w;
        }
    }
    return -1;
}

static uint32_t window_addr(int w, uint16_t addr)
{
    uint32_t page = vicx.win[w * 3] | ((vicx.win[w * 3 + 1] & 7) << 8);

    return page * VICX_WINDOW_SIZE + (addr & (VICX_WINDOW_SIZE - 1));
}

uint8_t vicx_window_read(uint16_t addr)
{
    int w = vicx_window_for_page(addr >> 8);

    return (w < 0) ? 0xff : xram_read(window_addr(w, addr));
}

void vicx_window_store(uint16_t addr, uint8_t value)
{
    int w = vicx_window_for_page(addr >> 8);

    if (w >= 0) {
        xram_write(window_addr(w, addr), value);
    }
}

/* ------------------------------------------------------------------------- */
/* DMA engine */

static void (*steal_hook)(void) = NULL;
static alarm_t *dma_alarm = NULL;

static uint8_t port_mem_read(uint32_t addr);
static void port_mem_write(uint32_t addr, uint8_t value);

static uint8_t dma_read(int space, uint32_t addr)
{
    switch (space) {
        case VICX_DMA_SPACE_C64:  return mem_ram[addr & 0xffff];
        case VICX_DMA_SPACE_VRAM: return port_mem_read(addr & VICX_PORT_MASK);
        case VICX_DMA_SPACE_XRAM: return xram_read(addr);
        default:                  return 0xff;
    }
}

static void dma_write(int space, uint32_t addr, uint8_t value)
{
    switch (space) {
        case VICX_DMA_SPACE_C64:  mem_ram[addr & 0xffff] = value; break;
        case VICX_DMA_SPACE_VRAM: port_mem_write(addr & VICX_PORT_MASK, value); break;
        case VICX_DMA_SPACE_XRAM: xram_write(addr, value); break;
        default:                  break;
    }
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static unsigned int le16(const uint8_t *p)
{
    return (unsigned int)(p[0] | (p[1] << 8));
}

/* PIXCOPY and PIXFILL (v2, X5): a pixel at a time, in VRAM only.  Depth
   +28 bits 0-1 (1, 2, 4, 8 bits a pixel, the leftmost pixel in a byte's
   most significant bits), raster operation bits 2-3 (copy, OR, AND, XOR),
   bit 4 PIXCOPY skips source pixels equal to the transparent value; the
   first pixel inside the first byte at +29 (source) and +30 (destination).
   Each pixel's source is read just before its write.  Returns the pixels
   done (busy time: a byte each). */
static unsigned long dma_pixel(const uint8_t *d)
{
    int op = d[0];
    int sspace = d[1] & 3, dspace = (d[1] >> 2) & 3;
    int twod = (d[1] & VICX_DMA_2D) != 0;
    int mirror = (d[1] & VICX_DMA_MIRROR) != 0, backward = (d[1] & VICX_DMA_BACKWARD) != 0;
    uint32_t src = le32(&d[2]), dst = le32(&d[6]);
    unsigned int width = le16(&d[10]);
    unsigned int height = twod ? le16(&d[12]) : 1;
    int32_t sstride = (int16_t)le16(&d[14]), dstride = (int16_t)le16(&d[16]);
    int depth = d[28] & 3, rop = (d[28] >> 2) & 3;
    int skip = (op == VICX_DMA_OP_PIXCOPY) && (d[28] & VICX_DMA_PIX_SKIP);
    unsigned int bits = 1u << depth;                    /* bits a pixel */
    unsigned int shift = 3 - depth;                     /* log2 pixels a byte */
    unsigned int pmask = (1u << shift) - 1;             /* pixel inside a byte */
    unsigned int vmask = (1u << bits) - 1;              /* a pixel's value */
    unsigned int sp0 = d[29] & pmask, dp0 = d[30] & pmask;
    unsigned int fill = d[18] & vmask, trans = d[19] & vmask;
    unsigned int rr, ii, row, i, sp, dp, pos, v, dv;
    uint32_t s, t, sa, da;
    uint8_t b;

    if (dspace != VICX_DMA_SPACE_VRAM || (op == VICX_DMA_OP_PIXCOPY && sspace != VICX_DMA_SPACE_VRAM)) {
        return 0;
    }
    for (rr = 0; rr < height; rr++) {
        row = backward ? height - 1 - rr : rr;
        s = src + (uint32_t)((int32_t)row * sstride);
        t = dst + (uint32_t)((int32_t)row * dstride);
        for (ii = 0; ii < width; ii++) {
            i = backward ? width - 1 - ii : ii;
            if (op == VICX_DMA_OP_PIXCOPY) {
                sp = sp0 + i;
                sa = (s + (sp >> shift)) & (VICX_VRAM_SIZE - 1);
                pos = (pmask - (sp & pmask)) * bits;    /* bit position from the right */
                v = (vicx.vram[sa] >> pos) & vmask;
                if (skip && v == trans) {
                    continue;
                }
            } else {
                v = fill;
            }
            dp = dp0 + (mirror ? width - 1 - i : i);
            da = (t + (dp >> shift)) & (VICX_VRAM_SIZE - 1);
            pos = (pmask - (dp & pmask)) * bits;
            b = vicx.vram[da];
            dv = (b >> pos) & vmask;
            switch (rop) {
                case 1:  v |= dv; break;
                case 2:  v &= dv; break;
                case 3:  v ^= dv; break;
                default: break;
            }
            vicx.vram[da] = (uint8_t)((b & ~(vmask << pos)) | (v << pos));
        }
    }
    return (unsigned long)width * height;
}

/* Run one descriptor.  Returns the number of bytes moved in the background
   (no C64 RAM involved); bytes that touch C64 RAM halt the CPU instead. */
static unsigned long dma_run(const uint8_t *d)
{
    int op = d[0];
    int sspace = d[1] & 3, dspace = (d[1] >> 2) & 3;
    int twod = (d[1] & VICX_DMA_2D) != 0;
    uint32_t src = le32(&d[2]), dst = le32(&d[6]);
    unsigned int width = le16(&d[10]);
    unsigned int height = twod ? le16(&d[12]) : 1;
    int32_t sstride = (int16_t)le16(&d[14]), dstride = (int16_t)le16(&d[16]);   /* signed */
    int mirror = (d[1] & VICX_DMA_MIRROR) != 0, backward = (d[1] & VICX_DMA_BACKWARD) != 0;
    int scaled = (op == VICX_DMA_OP_SCALED);
    uint32_t xstep = le16(&d[24]), ystep = le16(&d[26]);     /* 8.8 */
    /* start fractions (CAP_BLIT bit 6), 256ths of a source byte and row */
    uint32_t xfrac = (VICX_CAP_BLIT & VICX_CAP_BLIT_FRACTION) ? d[29] : 0;
    uint32_t yfrac = (VICX_CAP_BLIT & VICX_CAP_BLIT_FRACTION) ? d[28] : 0;
    uint8_t fill = d[18], trans = d[19];
    int c64 = (dspace == VICX_DMA_SPACE_C64) || (op != VICX_DMA_OP_FILL && sspace == VICX_DMA_SPACE_C64);
    unsigned long bytes = 0;
    unsigned int rr, ii, row, i, di;

    int expand = (op == VICX_DMA_OP_EXPAND || op == VICX_DMA_OP_EXPAND_MASKED);
    uint8_t bits = 0;
    uint8_t table[256];

    if ((op == VICX_DMA_OP_PIXCOPY || op == VICX_DMA_OP_PIXFILL) && (VICX_CAP_BLIT & VICX_CAP_BLIT_PIXEL)) {
        if ((d[1] & (VICX_DMA_MIRROR | VICX_DMA_BACKWARD)) && !(VICX_CAP_BLIT & VICX_CAP_BLIT_DIRECTION)) {
            return 0;
        }
        return dma_pixel(d);
    }
    /* reserved, and optional operations this model lacks: do nothing */
    if (op > VICX_DMA_OP_SCALED || dspace == 3 || (op != VICX_DMA_OP_FILL && sspace == 3)
        || (expand && !(VICX_CAP_BLIT & VICX_CAP_BLIT_EXPAND))
        || (op == VICX_DMA_OP_REMAP && !(VICX_CAP_BLIT & VICX_CAP_BLIT_REMAP))
        || (scaled && !(VICX_CAP_BLIT & VICX_CAP_BLIT_SCALED))
        || ((d[1] & (VICX_DMA_MIRROR | VICX_DMA_BACKWARD)) && !(VICX_CAP_BLIT & VICX_CAP_BLIT_DIRECTION))) {
        return 0;
    }
    if (op == VICX_DMA_OP_REMAP) {
        /* the table, 256 bytes in VRAM at +21-+23, read as the descriptor
           starts (so the transfer may overwrite it) */
        uint32_t tbl = d[21] | (d[22] << 8) | ((uint32_t)d[23] << 16);
        for (i = 0; i < 256; i++) {
            table[i] = vicx.vram[(tbl + i) & (VICX_VRAM_SIZE - 1)];
        }
        bytes += 256;
    }
    /* backwards: the last row first, each row from its last byte; mirror:
       byte i of a row goes to width - 1 - i.  The order matters only when
       source and destination overlap: each byte is read just before its
       write, as the hardware does */
    for (rr = 0; rr < height; rr++) {
        row = backward ? height - 1 - rr : rr;
        /* scaled: destination row r shows source row (Y fraction + r * Y
           step) >> 8; r counts from the first row as written, whichever
           order the rows run in */
        unsigned int srow = scaled ? (unsigned int)((yfrac + row * ystep) >> 8) : row;
        uint32_t s = twod ? src + (uint32_t)((int32_t)srow * sstride) : src;
        uint32_t t = twod ? dst + (uint32_t)((int32_t)row * dstride) : dst;
        for (ii = 0; ii < width; ii++) {
            i = backward ? width - 1 - ii : ii;
            di = mirror ? width - 1 - i : i;
            if (op == VICX_DMA_OP_FILL) {
                dma_write(dspace, t + di, fill);
            } else if (expand) {
                /* 1 bit per pixel, most significant first; each row starts
                   on a byte.  1 = fill value; 0 = transparent value, or
                   nothing for masked expand */
                bits = dma_read(sspace, s + (i >> 3));
                if (bits & (0x80 >> (i & 7))) {
                    dma_write(dspace, t + di, fill);
                } else if (op == VICX_DMA_OP_EXPAND) {
                    dma_write(dspace, t + di, trans);
                }
            } else {
                /* scaled: byte i shows source byte (X fraction + i * X
                   step) >> 8; i is the byte before mirror moves it */
                uint8_t v = dma_read(sspace, s + (scaled ? (uint32_t)((xfrac + i * xstep) >> 8) : i));
                if (op == VICX_DMA_OP_COPY || v != trans) {
                    dma_write(dspace, t + di, op == VICX_DMA_OP_REMAP ? table[v] : v);
                }
            }
            if (c64 && steal_hook) {
                steal_hook();                   /* one cycle, like the REU */
            }
        }
        bytes += width;
    }
    return c64 ? 0 : bytes;
}

static void kw_dma_finished(void);

static void dma_finish(void)
{
    vicx.dma_busy = 0;
    kw_dma_finished();
    if (vicx.dma_irq_pending) {
        if (vicx.dma_irq_pending & 1) {
            vicx.irq_stat |= VICX_IRQ_DMA;
        }
        if (vicx.dma_irq_pending & 2) {
            vicx.irq_stat |= VICX_IRQ_FAULT;
        }
        vicx.dma_irq_pending = 0;
        irq_update();
    }
}

static void dma_alarm_handler(CLOCK offset, void *data)
{
    alarm_unset(dma_alarm);
    dma_finish();
}

/* DMA_CMD write: run descriptor n and the chain behind it.  Each descriptor
   runs at most once per start; a link back to one already run ends the
   chain.  The VICE model moves the data at once; background transfers keep
   DMA_CMD busy for the time they would take.
   With CAP_BLIT bit 7: a start while busy sets the fault bit at once; a list
   sets it at its end when 4096 entries ran, or when it was started protected
   (bit 3) and met an entry whose destination space is not 1, which ends it
   with that entry not run. */
static void dma_start(uint8_t cmd)
{
    unsigned long background = 0;
    int ran = 0;
    int n = cmd & 3;

    if (vicx.dma_busy) {
        if (VICX_CAP_BLIT & VICX_CAP_BLIT_FAULT) {
            vicx.irq_stat |= VICX_IRQ_FAULT;
            irq_update();
        }
        return;                                 /* ignored while busy */
    }
    vicx.dma_irq_pending = 0;
    if (cmd & VICX_DMA_CMD_LIST) {
        /* a list in VRAM: 32-byte descriptors one after another from the
           address at $2085C-$2085E, each read when its turn comes, until
           one whose operation is $FF (or 4096 of them) */
        uint32_t la = vicx.regspace[VICX_DMALIST_OFFSET]
                      | (vicx.regspace[VICX_DMALIST_OFFSET + 1] << 8)
                      | ((uint32_t)vicx.regspace[VICX_DMALIST_OFFSET + 2] << 16);
        uint8_t d[VICX_DMADESC_SIZE];
        int k, j;
        int fault = (VICX_CAP_BLIT & VICX_CAP_BLIT_FAULT) != 0;
        int prot = fault && (cmd & VICX_DMA_CMD_PROTECT);

        for (k = 0; k < VICX_DMALIST_MAX; k++) {
            for (j = 0; j < VICX_DMADESC_SIZE; j++) {
                d[j] = vicx.vram[(la + j) & (VICX_VRAM_SIZE - 1)];
            }
            background += VICX_DMADESC_SIZE;
            if (d[0] == 0xff) {
                fault = 0;
                break;
            }
            if (prot && ((d[1] >> 2) & 3) != VICX_DMA_SPACE_VRAM) {
                break;                          /* it may not run: the list ends, a fault */
            }
            if (d[1] & VICX_DMA_IRQ) {
                vicx.dma_irq_pending |= 1;
            }
            background += dma_run(d);
            la += VICX_DMADESC_SIZE;
        }
        if (fault) {
            vicx.dma_irq_pending |= 2;          /* no entry ended it, or one was refused */
        }
        n = -1;
    }
    while (n >= 0 && n < 4 && !(ran & (1 << n))) {
        const uint8_t *d = &vicx.regspace[VICX_DMADESC_OFFSET + n * VICX_DMADESC_SIZE];
        uint8_t next = d[20];

        ran |= 1 << n;
        if (d[1] & VICX_DMA_IRQ) {
            vicx.dma_irq_pending |= 1;
        }
        background += dma_run(d);
        n = (next == 0xff) ? -1 : next;
    }
    vicx.dma_busy = 1;
    if (background > 0 && dma_alarm) {
        vicx.dma_done_clk = maincpu_clk
            + (background + VICX_DMA_BYTES_PER_CYCLE - 1) / VICX_DMA_BYTES_PER_CYCLE;
        alarm_set(dma_alarm, vicx.dma_done_clk);
    } else {
        dma_finish();
    }
}

/* v2 (X6): the maths unit.  Every operation finishes at once here; real
   hardware may hold MATH_OP bit 7 (busy) for a few cycles during a divide.
   Divide by zero: quotient $FFFF, remainder A, and MATH_OP bit 0 set.
   Signed divide truncates toward zero and the remainder takes A's sign;
   $8000 / $FFFF gives quotient $8000, remainder 0.  Codes 4-255 are
   reserved and do nothing. */
static int32_t sext16(uint16_t v)
{
    return (int32_t)v - ((v & 0x8000) ? 0x10000 : 0);
}

static void math_start(uint8_t op)
{
    uint16_t a = vicx.math_a, b = vicx.math_b;
    uint16_t q, r;

    switch (op) {
        case 0:
            vicx.math_r = (uint32_t)a * b;
            vicx.math_flags = 0;
            return;
        case 1:
            vicx.math_r = (uint32_t)(sext16(a) * sext16(b));
            vicx.math_flags = 0;
            return;
        case 2:
        case 3:
            if (b == 0) {
                q = 0xffff;
                r = a;
                vicx.math_flags = 0x01;
            } else if (op == 2) {
                q = (uint16_t)(a / b);
                r = (uint16_t)(a % b);
                vicx.math_flags = 0;
            } else {
                int32_t sa = sext16(a), sb = sext16(b);
                q = (uint16_t)(sa / sb);    /* -32768 / -1 = 32768, wraps to $8000 */
                r = (uint16_t)(sa % sb);
                vicx.math_flags = 0;
            }
            vicx.math_r = q | ((uint32_t)r << 16);
            return;
        default:
            return;
    }
}

static uint8_t math_read(uint16_t reg);

static uint8_t reg_read(uint16_t reg, int side_effects)
{
    uint8_t v;

    switch (reg) {
        case 0x40: return 0x56;                 /* ID */
        case 0x41: return 0x58;
        case 0x42: return VICX_VERSION;
        case 0x43: return VICX_VRAM_SIZE / 0x2000; /* CAP_VRAM, 8 KB units */
        case 0x44: return xram_cap();           /* CAP_XRAM, MB */
        case 0x45: return VICX_SPR_COUNT;       /* CAP_SPR */
        case 0x46: return VICX_SPR_PER_LINE;    /* CAP_SPRLINE */
        case 0x47: return VICX_CAP_FEAT;        /* CAP_FEAT; bit 7: CAP_FEAT2 valid */
        case 0x48: return vicx.ctrl;
        case 0x49: return vicx.irq_en;
        case 0x4a: return vicx.irq_stat;
        case 0x4b: return vicx.frame;
        case 0x4c: case 0x4d: case 0x4e:
            return port_addr_read(&vicx.port[0], reg - 0x4c);
        case 0x4f:
            v = port_mem_read(vicx.port[0].addr);
            if (side_effects) {
                port_step(&vicx.port[0]);
            }
            return v;
        case 0x50: case 0x51: case 0x52:
            return port_addr_read(&vicx.port[1], reg - 0x50);
        case 0x53:
            v = port_mem_read(vicx.port[1].addr);
            if (side_effects) {
                port_step(&vicx.port[1]);
            }
            return v;
        case 0x54: case 0x55: case 0x56:
        case 0x57: case 0x58: case 0x59:
            return vicx.win[reg - 0x54];
        case 0x5a:
            return vicx.dma_busy ? 0x80 : 0x00; /* DMA_CMD: bit 7 busy */
        case 0x5b:
            return VICX_CAP_BLIT;               /* CAP_BLIT */
        /* v2 and v3; a feature that is switched off reads $FF */
        case 0x5c:
            return VICX_CAP_FEAT2;
        case 0x5d: case 0x5e: case 0x5f: case 0x60:
            if (!(VICX_CAP_FEAT2 & VICX_FEAT2_PORTOFS)) {
                return 0xff;
            }
            if (reg == 0x5d) {
                return vicx.port[0].ofs;
            }
            if (reg == 0x5f) {
                return vicx.port[1].ofs;
            }
            return port_mem_read((vicx.port[reg == 0x60].addr + vicx.port[reg == 0x60].ofs) & VICX_PORT_MASK);
        case 0x61: case 0x62: case 0x63: case 0x64: case 0x65:
        case 0x66: case 0x67: case 0x68: case 0x69:
            if (!(VICX_CAP_FEAT2 & VICX_FEAT2_MATH)) {
                return 0xff;
            }
            return math_read(reg);
        case 0x6a:
            return vicx.status2;
        default:
            return 0xff;                        /* reserved, and $D06F */
    }
}

static uint8_t math_read(uint16_t reg)
{
    switch (reg) {
        case 0x61: return (uint8_t)vicx.math_a;
        case 0x62: return (uint8_t)(vicx.math_a >> 8);
        case 0x63: return (uint8_t)vicx.math_b;
        case 0x64: return (uint8_t)(vicx.math_b >> 8);
        case 0x65: return vicx.math_flags;      /* bit 7 busy (never here), bit 0 divide by zero */
        default:
            return (uint8_t)(vicx.math_r >> ((reg - 0x66) * 8));
    }
}

static void ofs_write(uint16_t reg, uint8_t value);
static void math_write(uint16_t reg, uint8_t value);

/* v2.1: take both layers' setup for the frame */
static void frame_latch(void)
{
    memcpy(vicx.frame_layer[0], &vicx.regspace[VICX_LAYER0_OFFSET], VICX_LAYER_SETUP_SIZE);
    memcpy(vicx.frame_layer[1], &vicx.regspace[VICX_LAYER1_OFFSET], VICX_LAYER_SETUP_SIZE);
}

static void reg_write(uint16_t reg, uint8_t value)
{
    switch (reg) {
        case 0x48:
            if ((value & ~vicx.ctrl & VICX_CTRL_FLATCH) && vicx_flatch) {
                frame_latch();          /* set now: the setup as it is now */
            }
            vicx.ctrl = value & (0x1f | ((VICX_CAP_FEAT2 & VICX_FEAT2_NOBADL) ? VICX_CTRL_NOBADL : 0)
                                 | (vicx_flatch ? VICX_CTRL_FLATCH : 0));
            break;
        case 0x49:
            vicx.irq_en = value & (0x07 | ((VICX_CAP_BLIT & VICX_CAP_BLIT_FAULT) ? VICX_IRQ_FAULT : 0));
            irq_update();
            break;
        case 0x4a:
            vicx.irq_stat &= (uint8_t)~value;
            irq_update();
            break;
        case 0x4c: case 0x4d: case 0x4e:
            port_addr_write(&vicx.port[0], reg - 0x4c, value);
            break;
        case 0x4f:
            port_mem_write(vicx.port[0].addr, value);
            port_step(&vicx.port[0]);
            break;
        case 0x50: case 0x51: case 0x52:
            port_addr_write(&vicx.port[1], reg - 0x50, value);
            break;
        case 0x53:
            port_mem_write(vicx.port[1].addr, value);
            port_step(&vicx.port[1]);
            break;
        case 0x54: case 0x57:                   /* page low */
            vicx.win[reg - 0x54] = value;
            break;
        case 0x55: case 0x58:                   /* page high (3 bits) */
            vicx.win[reg - 0x54] = value & 0x07;
            break;
        case 0x56: case 0x59:                   /* slot + enable */
            vicx.win[reg - 0x54] = value & 0x87;
            windows_changed();
            break;
        case 0x5a:
            /* bit 2: a list in VRAM, which this model does not run yet */
            if (!(value & VICX_DMA_CMD_LIST) || (VICX_CAP_BLIT & VICX_CAP_BLIT_LIST)) {
                dma_start(value);
            }
            break;
        /* v2 and v3; a feature that is switched off ignores writes */
        case 0x5d: case 0x5e: case 0x5f: case 0x60:
            if (VICX_CAP_FEAT2 & VICX_FEAT2_PORTOFS) {
                ofs_write(reg, value);
            }
            break;
        case 0x61: case 0x62: case 0x63: case 0x64: case 0x65:
            if (VICX_CAP_FEAT2 & VICX_FEAT2_MATH) {
                math_write(reg, value);
            }
            break;
        default:
            break;                              /* read-only and reserved */
    }
}

static void ofs_write(uint16_t reg, uint8_t value)
{
    switch (reg) {
        case 0x5d:
            vicx.port[0].ofs = value;
            break;
        case 0x5e:
            port_mem_write((vicx.port[0].addr + vicx.port[0].ofs) & VICX_PORT_MASK, value);
            break;
        case 0x5f:
            vicx.port[1].ofs = value;
            break;
        default:
            port_mem_write((vicx.port[1].addr + vicx.port[1].ofs) & VICX_PORT_MASK, value);
            break;
    }
}

static void math_write(uint16_t reg, uint8_t value)
{
    switch (reg) {
        case 0x61: vicx.math_a = (uint16_t)((vicx.math_a & 0xff00) | value); break;
        case 0x62: vicx.math_a = (uint16_t)((vicx.math_a & 0x00ff) | (value << 8)); break;
        case 0x63: vicx.math_b = (uint16_t)((vicx.math_b & 0xff00) | value); break;
        case 0x64: vicx.math_b = (uint16_t)((vicx.math_b & 0x00ff) | (value << 8)); break;
        default:
            math_start(value);
            break;
    }
}

/* ------------------------------------------------------------------------- */
/* unlock sequence */

/* A write to $D06F.  Returns nothing; updates lock state. */
static void unlock_write(uint8_t value)
{
    if (value == 0x00) {
        vicx.unlocked = 0;
        vicx.seq = 0;
        return;
    }
    if (value == unlock_key[vicx.seq]) {
        vicx.seq++;
        if (vicx.seq == 3) {
            vicx.unlocked = 1;
            vicx.seq = 0;
        }
    } else {
        vicx.seq = (value == unlock_key[0]) ? 1 : 0;
    }
}

/* ------------------------------------------------------------------------- */
/* v2: the Kawari front-end (v2-plan.md section 8)

   Written from VIC-II Kawari's doc/REGISTERS.md and from how its own
   software uses the registers, not from its HDL.  It owns no pixels:
   ports A/B are VIC-X ports 0/1, IDX their offsets (X7), the maths unit is
   X6, the palette is entries 0-15, a hires mode is drawn by layer 0 with a
   setup made here at the start of each line, and DMA and the blitter run
   as one descriptor through the DMA engine. */

#define KW_FIRST_REG    0x2f
#define KW_LAST_REG     0x3f
#define KW_FLAGS_REG    0x3f
#define KW_IRQ_DMA      0x10    /* $D019/$D01A bit 4 */
#define KW_VERSION_MAJ  1
#define KW_VERSION_MIN  16      /* overlay DMA and the DMA IRQ */
#define KW_CAP_LO       0x8a    /* DVI, configurable RGB palette, hires modes */
#define KW_SPI_STATUS   0x20    /* flash locked, extensions allowed, saves locked */

typedef struct kawari_s {
    int unlocked;
    int seq;                    /* "VIC2" bytes matched so far (0-3) */
    int active;                 /* unlocked once since reset: display and palette */
    uint8_t ops[4];             /* $D02F-$D032 as written */
    uint8_t mode1, mode2;       /* VIDEO_MODE1/2 */
    uint8_t flags;              /* VIDEO_MEM_FLAGS, bits 0-3, 5, 6 */
    uint8_t overlay[256];
    uint8_t blit[8];            /* op 32: width, height, pointer, x (2 each)... */
    uint8_t blit_y, blit_stride;
    int pending;                /* 0, or the operation the engine is running */
    int queued;                 /* 0, or an operation waiting for the engine */
    uint8_t queue[VICX_DMADESC_SIZE];
    int idx_written;            /* bits 0-1: IDX A/B written since the last start */
    /* latched at the start of the line */
    int line_on;                /* hires on this line */
    uint8_t line_layer[VICX_LAYER_SETUP_SIZE];
} kawari_t;

static kawari_t kw;

int vicx_hidegfx = 0;           /* VIC-II graphics hidden on this line (X8, Kawari hires) */

static const uint8_t kw_key[4] = { 86, 73, 67, 50 };   /* "VIC2" */

static void kw_reset(void)
{
    memset(&kw, 0, sizeof(kw));
    kw.overlay[0] = 86;
    kw.overlay[1] = 73;
    kw.overlay[2] = 67;
    kw.overlay[3] = 50;
    /* five letters: Kawari's tools take any four-letter variant as rev 3T */
    memcpy(&kw.overlay[0x90], "VICX2", 5);
}

/* Kawari's chip model numbers: 0 6567R8, 1 6569R3, 2 6567R56A */
static uint8_t kw_chip(void)
{
    switch (vicii.cycles_per_line) {
        case 65: return 0;
        case 64: return 2;
        default: return 1;
    }
}

static uint8_t kw_overlay_read(unsigned int a)
{
    a &= 0xff;
    if (a >= 0x40 && a < 0x80 && (a & 3) != 3) {
        if (vicx.stock_palette_pending) {
            palette_load_stock();
        }
        return (uint8_t)(vicx.regspace[a - 0x40] >> 2);
    }
    switch (a) {
        case 0x1f: return kw_chip();
        case 0x83: return KW_VERSION_MAJ;
        case 0x84: return KW_VERSION_MIN;
        case 0x87: return KW_CAP_LO;
        case 0x88: return 0;
        default:   return kw.overlay[a];
    }
}

static void kw_overlay_write(unsigned int a, uint8_t v)
{
    a &= 0xff;
    if (a >= 0x40 && a < 0x80 && (a & 3) != 3) {
        v &= 0x3f;
        port_mem_write(VICX_REGSPACE_BASE + a - 0x40, (uint8_t)((v << 2) | (v >> 4)));
        return;
    }
    if (a == 0x1f || a == 0x83 || a == 0x84 || a == 0x87 || a == 0x88 || (a >= 0x90 && a < 0xa0)) {
        return;                                 /* read-only here */
    }
    kw.overlay[a] = v;
}

static int kw_func(int p)
{
    return (kw.flags >> (2 * p)) & 3;
}

static uint16_t kw_addr(int p)
{
    return (uint16_t)(vicx.port[p].addr & 0xffff);
}

/* With VIDEO_MEM_FLAGS bit 5 a port's data reaches overlay byte (address
   & $FF): Kawari's demos write the palette with the high byte left at $80
   after a 32 KB copy. */
static int kw_in_overlay(int p)
{
    return (kw.flags & 0x20) != 0;
}

static void kw_step(int p)
{
    switch (kw_func(p)) {
        case 1: vicx.port[p].addr = (kw_addr(p) + 1) & 0xffff; break;
        case 2: vicx.port[p].addr = (kw_addr(p) - 1) & 0xffff; break;
        default: break;
    }
}

static uint8_t kw_data_read(int p, int side_effects)
{
    uint8_t v;

    if (kw_in_overlay(p)) {
        v = kw_overlay_read(kw_addr(p));
    } else {
        v = port_mem_read((uint32_t)((kw_addr(p) + vicx.port[p].ofs) & 0xffff));
    }
    if (side_effects) {
        kw_step(p);
    }
    return v;
}

static void kw_data_write(int p, uint8_t v)
{
    if (kw_in_overlay(p)) {
        kw_overlay_write(kw_addr(p), v);
    } else {
        port_mem_write((uint32_t)((kw_addr(p) + vicx.port[p].ofs) & 0xffff), v);
    }
    kw_step(p);
}

/* The end of a Kawari operation: the IDX registers (a blit: port B's
   address high byte) read 0, and $D019 bit 4 is set. */
static void kw_done(void)
{
    if (kw.pending == 64) {
        vicx.port[1].addr &= 0x00ff;
    } else {
        /* not a byte the CPU wrote while it ran (the 80-column driver sets
           the next fill's length before a Kawari would have finished) */
        if (!(kw.idx_written & 1)) {
            vicx.port[0].ofs = 0;
        }
        if (!(kw.idx_written & 2)) {
            vicx.port[1].ofs = 0;
        }
    }
    kw.pending = 0;
    vicii.irq_status |= KW_IRQ_DMA;
    vicii_irq_set_line();
}

/* Run one descriptor for the front-end, as dma_start does for DMA_CMD.
   Busy time at Kawari's rates where it is faster: fills 32 bytes a cycle
   (copies are 8 a cycle on both). */
static void kw_run(const uint8_t *d, int op)
{
    unsigned long background;

    kw.pending = op;
    background = d ? dma_run(d) : 0;
    if (op == 4) {
        background = (background + 3) / 4;
    }
    vicx.dma_busy = 1;
    if (background > 0 && dma_alarm) {
        vicx.dma_done_clk = maincpu_clk
            + (background + VICX_DMA_BYTES_PER_CYCLE - 1) / VICX_DMA_BYTES_PER_CYCLE;
        alarm_set(dma_alarm, vicx.dma_done_clk);
    } else {
        dma_finish();
    }
}

static void put_le(uint8_t *p, uint32_t v, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

/* A write to $D03B with both ports in function 3 (DMA). */
static void kw_dma(uint8_t op)
{
    uint8_t d[VICX_DMADESC_SIZE];
    unsigned int len = vicx.port[0].ofs | (vicx.port[1].ofs << 8);
    uint32_t a = kw_addr(0), b = kw_addr(1);
    uint32_t bank = (uint32_t)vicii.vbank_phi1 & 0xc000;
    unsigned int i;

    kw.idx_written = 0;
    memset(d, 0, sizeof(d));
    switch (op) {
        case 1:
        case 2:
            if (kw.flags & 0x20) {
                /* into the overlay: the palette part (krps); a byte at a time */
                for (i = 0; i < len; i++) {
                    unsigned int k = (op == 2) ? len - 1 - i : i;
                    unsigned int t = (a + k) & 0xff;
                    if (t >= 0x40 && t < 0x80) {
                        kw_overlay_write(t, vicx.vram[(b + k) & 0xffff]);
                    }
                }
                if (!vicx.dma_busy) {
                    kw_run(NULL, op);       /* done at once */
                }
                return;
            }
            d[0] = VICX_DMA_OP_COPY;
            d[1] = VICX_DMA_SPACE_VRAM | (VICX_DMA_SPACE_VRAM << 2) | (op == 2 ? VICX_DMA_BACKWARD : 0);
            put_le(&d[2], b, 4);
            put_le(&d[6], a, 4);
            put_le(&d[10], len, 2);
            break;
        case 4:
            d[0] = VICX_DMA_OP_FILL;
            d[1] = VICX_DMA_SPACE_VRAM << 2;
            put_le(&d[6], a, 4);
            put_le(&d[10], len, 2);
            d[18] = (uint8_t)b;
            break;
        case 8:
            d[0] = VICX_DMA_OP_COPY;
            d[1] = VICX_DMA_SPACE_C64 | (VICX_DMA_SPACE_VRAM << 2);
            put_le(&d[2], bank | (b & 0x3fff), 4);
            put_le(&d[6], a, 4);
            put_le(&d[10], len, 2);
            break;
        case 16:
            d[0] = VICX_DMA_OP_COPY;
            d[1] = VICX_DMA_SPACE_VRAM | (VICX_DMA_SPACE_C64 << 2);
            put_le(&d[2], b, 4);
            put_le(&d[6], bank | (a & 0x3fff), 4);
            put_le(&d[10], len, 2);
            break;
        case 32:
            /* the blit source: width, height, pointer, x, y, stride */
            kw.blit[0] = kw.ops[0];
            kw.blit[1] = kw.ops[1];
            kw.blit[2] = kw.ops[2];
            kw.blit[3] = kw.ops[3];
            kw.blit[4] = vicx.port[0].ofs;
            kw.blit[5] = vicx.port[1].ofs;
            kw.blit[6] = (uint8_t)a;
            kw.blit[7] = (uint8_t)(a >> 8);
            kw.blit_y = (uint8_t)b;
            kw.blit_stride = (uint8_t)(b >> 8);
            return;
        case 64: {
            unsigned int m = (kw.mode1 >> 5) & 7;
            unsigned int depth, shift, pmask;
            unsigned int w = ((kw.blit[0] & 3) << 8) | kw.blit[1];
            unsigned int h = ((kw.blit[2] & 3) << 8) | kw.blit[3];
            unsigned int sx = kw.blit[6] | (kw.blit[7] << 8);
            uint32_t sp = (uint32_t)((kw.blit[4] << 8) | kw.blit[5]);
            uint32_t dp = (uint32_t)((vicx.port[0].ofs << 8) | vicx.port[1].ofs);
            unsigned int dx = a, dy = b & 0xff, ds = (b >> 8) & 0xff;
            uint8_t fl = kw.ops[0];

            if (m == 2 || m == 4) {
                depth = 2;              /* 4-bit */
            } else if (m == 3) {
                depth = 1;              /* 2-bit */
            } else {
                if (!vicx.dma_busy) {
                    kw_run(NULL, op);       /* other modes: undefined, nothing */
                }
                return;
            }
            shift = 3 - depth;
            pmask = (1u << shift) - 1;
            d[0] = VICX_DMA_OP_PIXCOPY;
            d[1] = VICX_DMA_SPACE_VRAM | (VICX_DMA_SPACE_VRAM << 2) | VICX_DMA_2D;
            put_le(&d[2], (sp + kw.blit_y * kw.blit_stride + (sx >> shift)) & 0xffff, 4);
            put_le(&d[6], (dp + dy * ds + (dx >> shift)) & 0xffff, 4);
            put_le(&d[10], w, 2);
            put_le(&d[12], h, 2);
            put_le(&d[14], kw.blit_stride, 2);
            put_le(&d[16], ds, 2);
            if (fl & 0x08) {
                d[28] = (uint8_t)(depth | VICX_DMA_PIX_SKIP);
                d[19] = (uint8_t)(fl >> 4);
            } else {
                d[28] = (uint8_t)(depth | ((fl & 3) << 2));
            }
            d[29] = (uint8_t)(sx & pmask);
            d[30] = (uint8_t)(dx & pmask);
            break;
        }
        default:
            return;
    }
    if (vicx.dma_busy && kw.queued && dma_alarm) {
        /* one waits already: the MiSTer core holds the CPU until that one
           starts; here (the data has moved already) the running one ends
           now, which starts the waiting one */
        alarm_unset(dma_alarm);
        dma_finish();
    }
    if (vicx.dma_busy) {
        /* the engine is still on the last one (a Kawari fills 80 bytes in
           3 cycles; the 80-column driver starts the next fill at once):
           this one waits its turn, with the registers as they are now */
        memcpy(kw.queue, d, sizeof(d));
        kw.queued = op;
        return;
    }
    kw_run(d, op);
}

static uint8_t kw_reg_read(uint16_t reg, int side_effects)
{
    switch (reg) {
        case 0x2f: case 0x30: case 0x31: case 0x32:
            return (uint8_t)(vicx.math_r >> (8 * (0x32 - reg)));
        case 0x33: return vicx.math_flags & 0x01;
        case 0x34: return KW_SPI_STATUS;
        case 0x35: return vicx.port[0].ofs;
        case 0x36: return vicx.port[1].ofs;
        case 0x37: return kw.mode1;
        case 0x38: return kw.mode2;
        case 0x39: return (uint8_t)kw_addr(0);
        case 0x3a: return (uint8_t)(kw_addr(0) >> 8);
        case 0x3b: return kw_data_read(0, side_effects && kw_func(0) != 3);
        case 0x3c: return (uint8_t)kw_addr(1);
        case 0x3d: return (uint8_t)(kw_addr(1) >> 8);
        case 0x3e: return kw_data_read(1, side_effects && kw_func(1) != 3);
        default:   return kw.flags;             /* $D03F */
    }
}

static void kw_relock(void)
{
    kw.unlocked = 0;
    kw.seq = 0;
    vicii.regs[0x1a] &= (uint8_t)~KW_IRQ_DMA;
    vicii.irq_status &= (uint8_t)~KW_IRQ_DMA;
    vicii_irq_set_line();
}

static void kw_reg_write(uint16_t reg, uint8_t value)
{
    static const uint8_t math_code[4] = { 0, 2, 1, 3 };

    switch (reg) {
        case 0x2f: case 0x30: case 0x31: case 0x32:
            kw.ops[reg - 0x2f] = value;
            break;
        case 0x33:
            if (value < 4) {
                vicx.math_a = (uint16_t)((kw.ops[0] << 8) | kw.ops[1]);
                vicx.math_b = (uint16_t)((kw.ops[2] << 8) | kw.ops[3]);
                if (VICX_CAP_FEAT2 & VICX_FEAT2_MATH) {     /* the maths unit as far as it is there */
                    math_start(math_code[value]);
                }
            }
            break;
        case 0x34:
            break;                              /* SPI: nothing */
        case 0x35: vicx.port[0].ofs = value; kw.idx_written |= 1; break;
        case 0x36: vicx.port[1].ofs = value; kw.idx_written |= 2; break;
        case 0x37: kw.mode1 = value; break;
        case 0x38: kw.mode2 = value; break;
        case 0x39: vicx.port[0].addr = (kw_addr(0) & 0xff00) | value; break;
        case 0x3a: vicx.port[0].addr = (kw_addr(0) & 0x00ff) | (value << 8); break;
        case 0x3b:
            if ((kw.flags & 0x0f) == 0x0f) {
                kw_dma(value);
            } else {
                kw_data_write(0, value);
            }
            break;
        case 0x3c: vicx.port[1].addr = (kw_addr(1) & 0xff00) | value; break;
        case 0x3d: vicx.port[1].addr = (kw_addr(1) & 0x00ff) | (value << 8); break;
        case 0x3e:
            if (kw_func(1) != 3) {
                kw_data_write(1, value);
            }
            break;
        default:                                /* $D03F */
            if (value & 0x80) {
                kw_relock();
            } else {
                kw.flags = value & 0x6f;
            }
            break;
    }
}

/* A write to $D03F while locked: the "VIC2" sequence.  Refused while VIC-X
   is unlocked. */
static void kw_key_write(uint8_t value)
{
    if (vicx.unlocked) {
        kw.seq = 0;
        return;
    }
    if (value == kw_key[kw.seq]) {
        if (++kw.seq == 4) {
            kw.seq = 0;
            kw.unlocked = 1;
            kw.active = 1;
        }
    } else {
        kw.seq = (value == kw_key[0]) ? 1 : 0;
    }
}

/* VIC-X unlocked after a relock: Kawari mode ends. */
static void kw_end(void)
{
    kw.active = 0;
    kw.mode1 = 0;
}

/* The line's layer 0 setup for a hires mode, or 0 for no layer. */
static int kw_make_layer(uint8_t *l)
{
    unsigned int m = (kw.mode1 >> 5) & 7;

    memset(l, 0, VICX_LAYER_SETUP_SIZE);
    switch (m) {
        case 0: {
            uint32_t mat = (uint32_t)(kw.mode2 & 0x0f) * 0x800;
            uint32_t att = (uint32_t)(kw.mode2 >> 4) * 0x800;
            uint32_t chr = (uint32_t)(kw.mode1 & 7) * 0x1000;
            unsigned int cur = ((kw.overlay[0x85] | (kw.overlay[0x86] << 8)) - mat) & 0xffff;
            l[0] = VICX_LMODE_EXT_TEXT | VICX_LMODE_HIRES | VICX_LMODE_OPAQUE0
                   | ((vicii.regs[0x18] & 0x02) ? VICX_LMODE_TEXT_SWAP : 0);
            put_le(&l[2], mat, 3);
            put_le(&l[5], chr, 3);
            l[12] = 80;
            l[15] = vicii.regs[0x21] & 0x0f;
            put_le(&l[16], att, 3);
            if (cur < 2000) {
                l[19] = (uint8_t)(cur % 80);
                l[20] = (uint8_t)(cur / 80);
            } else {
                l[20] = 0xff;
            }
            l[21] = (7 << 3) | 0x40;            /* lines 0-7, blinking */
            l[22] = 16;
            return 1;
        }
        case 2:
            l[0] = VICX_LMODE_BITMAP4 | VICX_LMODE_OPAQUE0;
            put_le(&l[2], (uint32_t)(kw.mode2 & 1) * 0x8000, 3);
            l[12] = 160;
            return 1;
        case 3:
            l[0] = VICX_LMODE_EXT_BITMAP2 | VICX_LMODE_HIRES | VICX_LMODE_OPAQUE0;
            put_le(&l[2], (uint32_t)(kw.mode2 & 1) * 0x8000, 3);
            l[12] = 160;
            l[14] = (uint8_t)(((kw.mode2 >> 4) & 3) << 4);
            return 1;
        case 4:
            l[0] = VICX_LMODE_BITMAP4 | VICX_LMODE_DOUBLEWIDTH | VICX_LMODE_OPAQUE0;
            put_le(&l[2], (uint32_t)(kw.mode2 & 3) * 0x4000, 3);
            l[12] = 80;
            return 1;
        default:
            return 0;
    }
}

int vicx_kawari_active(void)
{
    return vicx_enabled && kw.active;
}

static void kw_dma_finished(void)
{
    if (kw.queued) {
        int op = kw.queued;
        kw.queued = 0;
        kw.pending = 0;
        vicii.irq_status |= KW_IRQ_DMA;     /* the one that ended */
        vicii_irq_set_line();
        kw_run(kw.queue, op);
    } else if (kw.pending) {
        kw_done();
    }
}

/* ------------------------------------------------------------------------- */
/* I/O hooks */

void vicx_d000_store(uint16_t addr, uint8_t value)
{
    addr &= 0xff;

    if (!vicx_enabled) {
        vicii_store(addr, value);
        return;
    }

    if (addr == VICX_UNLOCK_REG) {
        int was_unlocked = vicx.unlocked;
        if (kw.unlocked) {
            vicii_store(addr, value);   /* refused while Kawari is unlocked */
            return;
        }
        unlock_write(value);
        if (!was_unlocked && vicx.unlocked && kw.active) {
            kw_end();
        }
        if (!was_unlocked) {
            vicii_store(addr, value);   /* stock: $D02F mirror, no effect */
        }
        return;
    }

    /* any other write to the VIC-II cancels a partial unlock */
    vicx.seq = 0;

    /* v2: the Kawari front-end, $D02F-$D03F while unlocked; $D03F's
       "VIC2" sequence while locked; $D019/$D01A bit 4 */
    if (kw.unlocked) {
        if (addr >= KW_FIRST_REG && addr <= KW_LAST_REG) {
            kw_reg_write(addr, value);
            return;
        }
        if (addr == 0x19) {
            if (value & KW_IRQ_DMA) {
                vicii.irq_status &= (uint8_t)~KW_IRQ_DMA;
            }
            vicii_store(addr, value);
            return;
        }
        if (addr == 0x1a) {
            vicii_store(addr, value);
            vicii.regs[0x1a] |= value & KW_IRQ_DMA;
            vicii_irq_set_line();
            return;
        }
    } else if (addr == KW_FLAGS_REG && VICX_HAS_KAWARI) {
        kw_key_write(value);
    }

    if (vicx.unlocked && addr >= VICX_FIRST_REG && addr <= VICX_LAST_REG) {
        reg_write(addr, value);
        return;
    }
    vicii_store(addr, value);
}

void vicx_mirror_store(uint16_t addr, uint8_t value)
{
    if (vicx_enabled) {
        vicx.seq = 0;
    }
    vicii_store(addr, value);
}

uint8_t vicx_d000_read(uint16_t addr)
{
    addr &= 0xff;
    if (vicx_enabled && vicx.unlocked && addr >= VICX_FIRST_REG && addr <= VICX_LAST_REG) {
        return reg_read(addr, 1);
    }
    if (vicx_enabled && kw.unlocked) {
        if (addr >= KW_FIRST_REG && addr <= KW_LAST_REG) {
            return kw_reg_read(addr, 1);
        }
        if (addr == 0x19) {
            return (uint8_t)((vicii_read(addr) & ~KW_IRQ_DMA) | (vicii.irq_status & KW_IRQ_DMA));
        }
        if (addr == 0x1a) {
            return (uint8_t)((vicii_read(addr) & ~KW_IRQ_DMA) | (vicii.regs[0x1a] & KW_IRQ_DMA));
        }
    }
    return vicii_read(addr);
}

uint8_t vicx_d000_peek(uint16_t addr)
{
    addr &= 0xff;
    if (vicx_enabled && vicx.unlocked && addr >= VICX_FIRST_REG && addr <= VICX_LAST_REG) {
        return reg_read(addr, 0);
    }
    if (vicx_enabled && kw.unlocked) {
        if (addr >= KW_FIRST_REG && addr <= KW_LAST_REG) {
            return kw_reg_read(addr, 0);
        }
        if (addr == 0x19) {
            return (uint8_t)((vicii_peek(addr) & ~KW_IRQ_DMA) | (vicii.irq_status & KW_IRQ_DMA));
        }
        if (addr == 0x1a) {
            return (uint8_t)((vicii_peek(addr) & ~KW_IRQ_DMA) | (vicii.regs[0x1a] & KW_IRQ_DMA));
        }
    }
    return vicii_peek(addr);
}

int vicx_dump(void)
{
    if (!vicx_enabled) {
        return vicii_dump();
    }
    vicii_dump();
    mon_out("\nVIC-X: %s (unlock progress %d/3)\n",
            vicx.unlocked ? "unlocked" : "locked", vicx.seq);
    mon_out("CTRL: $%02X  IRQ_EN: $%02X  IRQ_STAT: $%02X  FRAME: $%02X\n",
            vicx.ctrl, vicx.irq_en, vicx.irq_stat, vicx.frame);
    mon_out("P0: $%05X step $%02X ofs $%02X   P1: $%05X step $%02X ofs $%02X\n",
            (unsigned int)vicx.port[0].addr, vicx.port[0].step, vicx.port[0].ofs,
            (unsigned int)vicx.port[1].addr, vicx.port[1].step, vicx.port[1].ofs);
    mon_out("MATH: A $%04X  B $%04X  R $%08X  flags $%02X\n",
            vicx.math_a, vicx.math_b, (unsigned int)vicx.math_r, vicx.math_flags);
    mon_out("VERSION: $%02X  CAP_FEAT2: $%02X  STATUS2: $%02X\n",
            (unsigned int)VICX_VERSION, (unsigned int)VICX_CAP_FEAT2, vicx.status2);
    if (VICX_HAS_KAWARI) {
        mon_out("Kawari: %s%s  MODE1 $%02X  MODE2 $%02X  FLAGS $%02X\n",
                kw.unlocked ? "unlocked" : "locked", kw.active ? ", active" : "",
                kw.mode1, kw.mode2, kw.flags);
    } else {
        mon_out("Kawari: switched off\n");
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* machine hooks */

void vicx_reset(void)
{
    colour_off();
    vicx.unlocked = 0;
    vicx.seq = 0;
    vicx.ctrl = 0;
    vicx.irq_en = 0;
    vicx.irq_stat = 0;
    vicx.frame = 0;
    memset(vicx.win, 0, sizeof(vicx.win));
    if (dma_alarm) {
        alarm_unset(dma_alarm);
    }
    vicx.dma_busy = 0;
    vicx.dma_irq_pending = 0;
    memset(vicx.port, 0, sizeof(vicx.port));
    vicx.math_a = vicx.math_b = 0;
    vicx.math_r = 0;
    vicx.math_flags = 0;
    vicx.status2 = 0;
    kw_reset();
    vicx_hidegfx = 0;
    /* hide layers and sprites, clear DMA descriptors, reset the palette;
       VRAM keeps its contents across a reset, like C64 RAM */
    memset(vicx.regspace, 0, sizeof(vicx.regspace));
    vicx.line_ctrl = 0;
    vicx_nobadlines = 0;
    memset(vicx.line_layer, 0, sizeof(vicx.line_layer));
    memset(vicx.frame_layer, 0, sizeof(vicx.frame_layer));
    vicx.line_order = 0;
    vicx.line_left = vicx.line_right = 0;
    vicx.frame_top = vicx.frame_bottom = 0;
    memset(vicx.spr_table, 0, sizeof(vicx.spr_table));
    vicx.spr_status = 0;
    vicx.coll_count = 0;
    memset(vicx.font, 0, sizeof(vicx.font));
    memset(vicx.blink_p, 0, sizeof(vicx.blink_p));
    memset(vicx.blink_cnt, 0, sizeof(vicx.blink_cnt));
    vicx.blink_on[0] = vicx.blink_on[1] = 1;
    memset(vicx.coll_seen, 0, sizeof(vicx.coll_seen));
    irq_update();
    windows_changed();
    vicx.stock_palette_pending = 1;
    vicx.log_count = 0;
    vicx.log_overflow_x = -1;
}

/* Wide window edges are clamped at the edge of what the emulator shows
   (VICE's border mode).  On NTSC, VICE shows the first lines of the next
   frame below the bottom border; the window stops at the last raster line. */
static unsigned int clamp_edge(uint8_t v, int limit)
{
    if (limit < 0) {
        limit = 0;
    }
    return (v > (unsigned int)limit) ? (unsigned int)limit : v;
}

/* v2 (X3), at the start of a frame: a layer in text mode reads its
   character sets (4 KB from the tile base, 8-byte aligned), and every
   layer's blink moves on: when +22 changes to a non-zero P the phase
   restarts as shown, then it flips every P frames; 0 holds it. */
static void text_frame(int n, const uint8_t *l)
{
    uint8_t p = l[22];

    if ((l[0] & VICX_LMODE_EXTMASK) == VICX_LMODE_EXT_TEXT) {
        uint32_t tb = (uint32_t)(l[5] | (l[6] << 8) | (l[7] << 16)) & ~7u;
        unsigned int i;
        for (i = 0; i < VICX_FONT_SIZE; i++) {
            vicx.font[n][i] = vicx.vram[(tb + i) & (VICX_VRAM_SIZE - 1)];
        }
    }
    if (p != vicx.blink_p[n] && p != 0) {
        vicx.blink_cnt[n] = 0;
        vicx.blink_on[n] = 1;
    } else if (p != 0) {
        if (++vicx.blink_cnt[n] >= p) {
            vicx.blink_cnt[n] = 0;
            vicx.blink_on[n] ^= 1;
        }
    }
    vicx.blink_p[n] = p;
}

void vicx_start_of_frame(void)
{
    if (!vicx_enabled) {
        return;
    }
    vicx.frame++;

    frame_latch();
    memcpy(vicx.spr_table, &vicx.regspace[VICX_SPRITES_OFFSET], sizeof(vicx.spr_table));
    if (VICX_CAP_FEAT2 & VICX_FEAT2_TEXT) {
        if (kw.active && (kw.mode1 & 0x10)) {
            uint8_t l[VICX_LAYER_SETUP_SIZE];
            kw_make_layer(l);
            text_frame(0, l);           /* the Kawari front-end's layer */
        } else {
            text_frame(0, &vicx.regspace[VICX_LAYER0_OFFSET]);
        }
        text_frame(1, &vicx.regspace[VICX_LAYER1_OFFSET]);
    }
    {
        int last = vicii.last_displayed_line;
        if (last > (int)vicii.screen_height - 1) {
            last = (int)vicii.screen_height - 1;
        }
        vicx.frame_top = clamp_edge(vicx.regspace[VICX_WIDE_OFFSET + 2],
                                    VICX_WINDOW_FIRST_LINE - vicii.first_displayed_line);
        vicx.frame_bottom = clamp_edge(vicx.regspace[VICX_WIDE_OFFSET + 3],
                                       last - (VICX_WINDOW_FIRST_LINE + VICX_WINDOW_HEIGHT - 1));
        if (kw.active) {
            vicx.frame_top = vicx.frame_bottom = 0;
        }
    }
    vicx.irq_stat |= VICX_IRQ_FRAME;
    irq_update();
}

/* ------------------------------------------------------------------------- */
/* VIC-X BASIC installed by the host (v2-plan.md section 1.4)

   The image (resource "VICXBasicImage") is basic/build/vxbasic.bin: a load
   address, then the wedge as it sits in RAM.  After every reset, once
   BASIC's cold start has set its vectors, it is written to RAM (under the
   ROMs too) and the 12 bytes at $C000, the wedge's vector block, are
   copied to $0300-$030B.  The wedge lowers BASIC's top of memory
   itself, before the next typed line runs. */

#define BASIC_IMAGE_MAX 0x10000
static char *basic_image_name = NULL;
static uint8_t *basic_image = NULL;     /* load address, then the bytes */
static int basic_image_len = 0;
static int basic_pending = 0;

static int load_basic_image(const char *name)
{
    FILE *f;
    uint8_t *buf;
    size_t n;

    lib_free(basic_image);
    basic_image = NULL;
    basic_image_len = 0;
    if (name == NULL || *name == '\0') {
        return 0;
    }
    f = fopen(name, "rb");
    if (f == NULL) {
        log_error(vicx_log, "VIC-X BASIC image '%s' not found.", name);
        return -1;
    }
    buf = lib_malloc(BASIC_IMAGE_MAX + 3);
    n = fread(buf, 1, BASIC_IMAGE_MAX + 3, f);
    fclose(f);
    if (n < 3 + 12 || n > BASIC_IMAGE_MAX + 2
        || (buf[0] | (buf[1] << 8)) + (n - 2) > 0x10000
        || (buf[0] | (buf[1] << 8)) > 0xC000
        || (buf[0] | (buf[1] << 8)) + (n - 2) < 0xC00C) {
        log_error(vicx_log, "'%s' is not a VIC-X BASIC image (it must cover $C000-$C00B).", name);
        lib_free(buf);
        return -1;
    }
    basic_image = buf;
    basic_image_len = (int)n;
    return 0;
}

/* Called by the VIC-II reset: install once the cold start has set the vectors. */
void vicx_basic_reset(void)
{
    basic_pending = (basic_image != NULL);
}

/* BASIC's cold start has copied its vectors to $0300-$030B (after the
   KERNAL's RAM test, and before READY.; nothing later in the cold start
   touches $0300 or the image's RAM).  All 12 bytes, so the copy loop is
   finished. */
static int basic_ready(void)
{
    static const uint8_t stock[12] = {
        0x8b, 0xe3, 0x83, 0xa4, 0x7c, 0xa5, 0x1a, 0xa7, 0xe4, 0xa7, 0x86, 0xae
    };
    int i;

    for (i = 0; i < 12; i++) {
        if (mem_read_screen((uint16_t)(0x0300 + i)) != stock[i]) {
            return 0;
        }
    }
    return 1;
}

static void basic_install_check(void)
{
    unsigned int load, i;

    if (!basic_pending || !basic_ready()) {
        return;
    }
    basic_pending = 0;
    load = basic_image[0] | (basic_image[1] << 8);
    for (i = 0; i < (unsigned int)basic_image_len - 2; i++) {
        mem_inject(load + i, basic_image[2 + i]);
    }
    for (i = 0; i < 12; i++) {
        mem_inject(0x0300 + i, basic_image[2 + 0xC000 - load + i]);
    }
    log_message(vicx_log, "VIC-X BASIC installed ($%04X-$%04X).", load,
                load + (unsigned int)basic_image_len - 3);
}

/* The frame is finished and about to be shown: free the slots no line used,
   and give the canvas the palette this frame needs. */
void vicx_end_of_frame(void)
{
    unsigned int s;
    int freed = 0;

    basic_install_check();
    if (!vicx_enabled || !vicx.colour_active) {
        return;
    }
    if (vicx.slots_changed || !vicx.remap_active) {
        canvas_install();
    }
    for (s = 0; s < 256; s++) {
        if (vicx.slot_live[s] && !vicx.slot_used[s]) {
            vicx.slot_live[s] = 0;
            freed = 1;
        }
    }
    if (freed) {
        hash_rebuild();
    }
    memset(vicx.slot_used, 0, sizeof(vicx.slot_used));
}

void vicx_start_of_line(void)
{
    if (!vicx_enabled) {
        vicx_nobadlines = 0;
        return;
    }
    vicx.line_ctrl = vicx.ctrl;
    vicx_nobadlines = (vicx.line_ctrl & VICX_CTRL_NOBADL) != 0;
    vicx_hidegfx = vicx_nobadlines;
    kw.line_on = 0;
    if (kw.active) {
        /* Kawari: its palette colours the VIC-II; a hires line is layer 0
           with the front-end's setup, VIC-II graphics hidden and its
           border and sprites in front */
        vicx.line_ctrl |= VICX_CTRL_PALMAP;
        if (kw.mode1 & 0x10) {
            int on = kw_make_layer(kw.line_layer);
            kw.line_on = 1;
            vicx.line_ctrl = (uint8_t)((vicx.line_ctrl & ~(VICX_CTRL_L0 | VICX_CTRL_L1 | VICX_CTRL_SPR))
                                       | (on ? VICX_CTRL_L0 : 0) | VICX_CTRL_BGTRANS);
            vicx_hidegfx = 1;
            vicx_nobadlines = !(kw.mode1 & 0x08);
        }
    }
    if (!vicx.colour_active
        && (vicx.line_ctrl & (VICX_CTRL_PALMAP | VICX_CTRL_L0 | VICX_CTRL_L1 | VICX_CTRL_SPR))) {
        colour_on();
    }
    if (vicx.colour_active) {
        unsigned int i;
        for (i = 0; i < 256; i++) {
            const uint8_t *c = (i < 16 && vicx.stock_palette_pending)
                               ? stock_colour(i) : &vicx.regspace[i * 4];
            vicx.line_pal[i][0] = c[0];
            vicx.line_pal[i][1] = c[1];
            vicx.line_pal[i][2] = c[2];
        }
        vicx.line_stale_offset = vicii.dbuf_offset;
        vicx.log_count = 0;
        vicx.log_overflow_x = -1;
    }
    /* the frame's first line takes the live setup, as the hardware does:
       here the copy for the new frame is not made yet (cycle 2) */
    if ((vicx.line_ctrl & VICX_CTRL_FLATCH) && !vicii.start_of_frame) {
        memcpy(vicx.line_layer, vicx.frame_layer, sizeof(vicx.line_layer));
    } else {
        memcpy(vicx.line_layer[0], &vicx.regspace[VICX_LAYER0_OFFSET], VICX_LAYER_SETUP_SIZE);
        memcpy(vicx.line_layer[1], &vicx.regspace[VICX_LAYER1_OFFSET], VICX_LAYER_SETUP_SIZE);
    }
    vicx.line_order = vicx.regspace[VICX_ORDER_OFFSET];
    vicx.line_left = clamp_edge(vicx.regspace[VICX_WIDE_OFFSET + 0], vicii.screen_leftborderwidth);
    vicx.line_right = clamp_edge(vicx.regspace[VICX_WIDE_OFFSET + 1], vicii.screen_rightborderwidth);
    if (vicx.line_left > VICX_DBUF_WINDOW_X) {
        vicx.line_left = VICX_DBUF_WINDOW_X;
    }
    if (VICX_DBUF_WINDOW_X + VICX_WINDOW_WIDTH + vicx.line_right > VICX_WINDOW_MAX_WIDTH) {
        vicx.line_right = VICX_WINDOW_MAX_WIDTH - VICX_DBUF_WINDOW_X - VICX_WINDOW_WIDTH;
    }
    if (kw.line_on) {
        memcpy(vicx.line_layer[0], kw.line_layer, VICX_LAYER_SETUP_SIZE);
        vicx.line_order = 0;            /* VIC-II, then layer 0 */
        vicx.line_left = vicx.line_right = 0;
    }
}

/* v2 (X4): the layer draws colour 0 instead of leaving it transparent */
static inline int layer_opaque0(const uint8_t *l)
{
    return (VICX_CAP_FEAT2 & VICX_FEAT2_OPAQUE0) && (l[0] & VICX_LMODE_OPAQUE0);
}

static inline uint8_t vram_at(uint32_t addr)
{
    return vicx.vram[addr & (VICX_VRAM_SIZE - 1)];
}

/* v2 (X1): the layer has two pixels per C64 pixel.  Only 4-bit bitmaps,
   4-bit 16x16 tiles and the extended modes (2- and 1-bit bitmaps, text); hires with an 8-bit mode or 8x8 tiles is reserved and
   draws nothing (8x8 tiles would need a VRAM block per tile, more than the
   hardware fetches in time). */
static inline int layer_hires(const uint8_t *l)
{
    return (VICX_CAP_FEAT2 & VICX_FEAT2_HIRES) && (l[0] & VICX_LMODE_HIRES);
}

static inline int layer_hires_reserved(const uint8_t *l)
{
    unsigned int m = l[0] & VICX_LMODE_MASK;

    if (l[0] & VICX_LMODE_EXTMASK) {
        return 0;               /* the extended modes all allow hires */
    }
    return m == VICX_LMODE_BITMAP8 || m == VICX_LMODE_TILE8
           || (m == VICX_LMODE_TILE4 && !(l[0] & VICX_LMODE_TILE16));
}

/* v2: the layer's extended mode (bits 5-6) is built; a layer in one that
   is not draws nothing: 01 the 2-bit bitmap (X2), 10 text and 11 the
   1-bit bitmap (X3). */
static inline int layer_ext_built(const uint8_t *l)
{
    switch (l[0] & VICX_LMODE_EXTMASK) {
        case 0:
            return 1;
        case VICX_LMODE_EXT_BITMAP2:
            return (VICX_CAP_FEAT2 & VICX_FEAT2_BITMAP2) != 0;
        default:
            return (VICX_CAP_FEAT2 & VICX_FEAT2_TEXT) != 0;     /* text, 1-bit */
    }
}

/* Draw one line of a layer into out[0..width-1] as palette indices; 0
   means transparent, unless the layer has opaque colour 0 (v2, X4: mode
   bit 4), where every pixel is opaque and a 4-bit colour 0 is its bank's
   entry 0.  `l' is the layer setup latched for this line, `y' the
   display-window line, `width' the window width in the layer's pixels:
   320 unless widened, twice that for a hires layer (v2, X1), where each
   x is half a C64 pixel.  `li' is the layer (for its character set and
   blink). */
static void layer_line(int li, const uint8_t *l, unsigned int y, uint8_t *out, unsigned int width)
{
    unsigned int mode = l[0] & VICX_LMODE_MASK;
    int dw = (l[0] & VICX_LMODE_DOUBLEWIDTH) ? 1 : 0;
    int opq = layer_opaque0(l);
    uint32_t base = (uint32_t)(l[2] | (l[3] << 8) | (l[4] << 16));
    unsigned int x;

    if ((l[0] & VICX_LMODE_EXTMASK) == VICX_LMODE_EXT_TEXT) {
        /* v2 (X3): 8x8 cells from the screen matrix at the base, an
           attribute byte per cell, the character set read at the start of
           the frame; scroll in the layer's pixels */
        unsigned int stride = (unsigned int)(l[12] | (l[13] << 8)) & VICX_STRIDE_MASK;
        unsigned int sx = (unsigned int)(l[8] | (l[9] << 8)) & VICX_SCROLL_MASK;
        unsigned int sy = (unsigned int)(l[10] | (l[11] << 8)) & VICX_SCROLL_MASK;
        uint32_t abase = (uint32_t)(l[16] | (l[17] << 8) | (l[18] << 16));
        unsigned int ly = y + sy, row = ly >> 3, py = ly & 7;
        uint8_t bank = (uint8_t)((l[14] & 0x0f) << 4), bg = l[15];
        int shown = vicx.blink_on[li];
        unsigned int swap = (l[0] & VICX_LMODE_TEXT_SWAP) ? 2048 : 0;   /* v2: the sets swapped */
        int cur = (l[20] != 0xff && l[20] == row && (l[21] & 7) <= py && py <= ((l[21] >> 3) & 7)
                   && (shown || !(l[21] & 0x40)));
        unsigned int lastc = 0xffffffffu;
        uint8_t g = 0, fg = 0;

        for (x = 0; x < width; x++) {
            unsigned int lx = (x >> dw) + sx, c = lx >> 3;
            int on;
            if (c != lastc) {
                uint32_t o = row * stride + c;
                uint8_t ch = vram_at(base + o), a = vram_at(abase + o);
                lastc = c;
                g = vicx.font[li][(((a & 0x80) ? 2048 : 0) ^ swap) + ch * 8 + py];
                if ((a & 0x20) && py == 7) {
                    g = 0xff;                           /* underline */
                }
                if ((a & 0x10) && !shown) {
                    g = 0;                              /* blink, hidden */
                }
                if (a & 0x40) {
                    g ^= 0xff;                          /* reverse */
                }
                if (cur && c == l[19]) {
                    g ^= 0xff;                          /* cursor */
                }
                fg = (uint8_t)(bank | (a & 0x0f));
            }
            on = (g >> (7 - (lx & 7))) & 1;
            out[x] = on ? ((fg || opq) ? fg : 0) : ((bg || opq) ? bg : 0);
        }
    } else if ((l[0] & VICX_LMODE_EXTMASK) == VICX_LMODE_EXT_BITMAP1) {
        /* v2 (X3): eight pixels a byte, the left one in bit 7; set pixels
           entry +14, clear ones +15 */
        unsigned int stride = (unsigned int)(l[12] | (l[13] << 8)) & VICX_STRIDE_MASK;
        uint32_t row = base + y * stride;
        uint8_t fg = (l[14] || opq) ? l[14] : 0, bg = (l[15] || opq) ? l[15] : 0;
        for (x = 0; x < width; x++) {
            unsigned int lx = x >> dw;
            out[x] = ((vram_at(row + (lx >> 3)) >> (7 - (lx & 7))) & 1) ? fg : bg;
        }
    } else if ((l[0] & VICX_LMODE_EXTMASK) == VICX_LMODE_EXT_BITMAP2) {
        /* v2 (X2): four pixels a byte, the left one in bits 7-6; pixel p
           is entry bank * 16 + group * 4 + p.  Like the other bitmaps it
           ignores scroll X/Y and the mode's bits 0-2. */
        unsigned int stride = (unsigned int)(l[12] | (l[13] << 8)) & VICX_STRIDE_MASK;
        uint32_t row = base + y * stride;
        uint8_t grp = (uint8_t)(((l[14] & 0x0f) << 4) | (((l[14] >> 4) & 3) << 2));
        for (x = 0; x < width; x++) {
            unsigned int lx = x >> dw;
            uint8_t b = vram_at(row + (lx >> 2));
            uint8_t p = (uint8_t)((b >> (6 - 2 * (lx & 3))) & 3);
            out[x] = (p || opq) ? (uint8_t)(grp | p) : 0;
        }
    } else if (mode == VICX_LMODE_BITMAP8 || mode == VICX_LMODE_BITMAP4) {
        /* bitmaps ignore scroll X/Y; they scroll by moving the base */
        unsigned int stride = (unsigned int)(l[12] | (l[13] << 8)) & VICX_STRIDE_MASK;
        uint32_t row = base + y * stride;

        if (mode == VICX_LMODE_BITMAP8) {
            for (x = 0; x < width; x++) {
                out[x] = vram_at(row + (x >> dw));
            }
        } else {
            uint8_t bank = (uint8_t)((l[14] & 0x0f) << 4);
            for (x = 0; x < width; x++) {
                unsigned int lx = x >> dw;
                uint8_t b = vram_at(row + (lx >> 1));
                uint8_t n = (lx & 1) ? (b & 0x0f) : (b >> 4);   /* high nibble = left pixel */
                out[x] = (n || opq) ? (uint8_t)(bank | n) : 0;
            }
        }
    } else {
        int big = (l[0] & VICX_LMODE_TILE16) ? 1 : 0;
        unsigned int tsize = big ? 16 : 8;
        unsigned int tshift = big ? 4 : 3;
        int bpp8 = (mode == VICX_LMODE_TILE8);
        unsigned int tbytes = (tsize * tsize) >> (bpp8 ? 0 : 1);
        unsigned int mapw = 32u << (l[1] & 3);          /* in tiles */
        unsigned int maph = 32u << ((l[1] >> 2) & 3);
        uint32_t tilebase = (uint32_t)(l[5] | (l[6] << 8) | (l[7] << 16));
        unsigned int sx = (unsigned int)(l[8] | (l[9] << 8)) & VICX_SCROLL_MASK;
        unsigned int sy = (unsigned int)(l[10] | (l[11] << 8)) & VICX_SCROLL_MASK;
        unsigned int ly = (y + sy) & ((maph << tshift) - 1);
        unsigned int py = ly & (tsize - 1);
        uint32_t maprow = base + (uint32_t)(ly >> tshift) * mapw * 2;
        unsigned int lastt = 0xffffffffu;
        unsigned int entry = 0;
        uint32_t trow = 0;
        uint8_t bank = 0;

        for (x = 0; x < width; x++) {
            unsigned int lx = ((x >> dw) + sx) & ((mapw << tshift) - 1);
            unsigned int tx = lx >> tshift;
            unsigned int px = lx & (tsize - 1);

            if (tx != lastt) {
                unsigned int row;
                lastt = tx;
                entry = (unsigned int)(vram_at(maprow + tx * 2) | (vram_at(maprow + tx * 2 + 1) << 8));
                row = (entry & VICX_TILE_FLIPY) ? (tsize - 1 - py) : py;
                trow = tilebase + (uint32_t)(entry & VICX_TILE_NUMBER) * tbytes
                       + ((row * tsize) >> (bpp8 ? 0 : 1));
                bank = (uint8_t)((entry >> 12) << 4);
            }
            if (entry & VICX_TILE_FLIPX) {
                px = tsize - 1 - px;
            }
            if (bpp8) {
                out[x] = vram_at(trow + px);
            } else {
                uint8_t b = vram_at(trow + (px >> 1));
                uint8_t n = (px & 1) ? (b & 0x0f) : (b >> 4);
                out[x] = (n || opq) ? (uint8_t)(bank | n) : 0;
            }
        }
    }
}

static void coll_add(unsigned int e1, unsigned int e2)
{
    unsigned int bit = e1 * VICX_SPR_COUNT + e2;

    if (vicx.coll_seen[bit >> 3] & (1u << (bit & 7))) {
        return;
    }
    vicx.coll_seen[bit >> 3] |= (uint8_t)(1u << (bit & 7));
    if (vicx.coll_count >= VICX_SPR_COLL_MAX) {
        vicx.spr_status |= VICX_SPRSTAT_COLLFULL;
        return;
    }
    vicx.coll_pairs[vicx.coll_count][0] = (uint8_t)e1;
    vicx.coll_pairs[vicx.coll_count][1] = (uint8_t)e2;
    vicx.coll_count++;
}

/* Draw the sprites that cover display-window line `y' into front[] and
   behind[] (palette indices, 0 = transparent; a lower entry is in front of
   a higher one), apply the per-line limits and record collisions. */
static void sprite_line(unsigned int y, uint8_t *front, uint8_t *behind, unsigned int width)
{
    static uint32_t occ[VICX_WINDOW_MAX_WIDTH];     /* bit k: k-th sprite drawn here */
    uint8_t sel_entry[VICX_SPR_PER_LINE];
    uint8_t sel_member[VICX_SPR_PER_LINE];   /* groups the sprite belongs to */
    uint8_t sel_hits[VICX_SPR_PER_LINE];     /* groups it collides with */
    unsigned int nsel = 0, pixels = 0, e, x;
    uint32_t any = 0;

    memset(front, 0, width);
    memset(behind, 0, width);
    memset(occ, 0, width * sizeof(occ[0]));

    for (e = 0; e < VICX_SPR_COUNT; e++) {
        const uint8_t *s = &vicx.spr_table[e * VICX_SPR_ENTRY_SIZE];
        unsigned int w, h, sw, row, rowbytes, i, sx0;
        int dw, bpp8;
        uint32_t rowaddr;
        uint8_t bank, *dst;

        if (!(s[3] & 0x04)) {
            continue;                           /* off */
        }
        h = 8u << ((s[1] >> 4) & 3);
        row = (y - (unsigned int)(s[2] | ((s[3] & 3) << 8))) & 0x3ff;
        if (row >= h) {
            continue;                           /* not on this line */
        }
        w = 8u << ((s[1] >> 2) & 3);
        dw = (s[6] & 0x20) ? 1 : 0;
        sw = w << dw;
        if (nsel >= VICX_SPR_PER_LINE || pixels + sw > VICX_SPR_PIXELS_PER_LINE) {
            vicx.spr_status |= VICX_SPRSTAT_OVERFLOW;
            break;                              /* this and every higher entry drop out */
        }
        pixels += sw;

        if (s[1] & 0x80) {
            row = h - 1 - row;                  /* flip Y */
        }
        bpp8 = (s[6] & 0x10) ? 1 : 0;
        rowbytes = bpp8 ? w : w / 2;
        rowaddr = (uint32_t)(s[4] | (s[5] << 8)) * 32 + row * rowbytes;
        bank = (uint8_t)((s[6] & 0x0f) << 4);
        dst = (s[3] & 0x08) ? behind : front;
        sx0 = (unsigned int)(s[0] | ((s[1] & 3) << 8));

        for (i = 0; i < sw; i++) {
            unsigned int sx = (sx0 + i) & 0x3ff;
            unsigned int px;
            uint8_t c;

            if (sx >= width) {
                continue;
            }
            px = i >> dw;
            if (s[1] & 0x40) {
                px = w - 1 - px;                /* flip X */
            }
            if (bpp8) {
                c = vram_at(rowaddr + px);
            } else {
                uint8_t b = vram_at(rowaddr + (px >> 1));
                uint8_t n = (px & 1) ? (b & 0x0f) : (b >> 4);
                c = n ? (uint8_t)(bank | n) : 0;
            }
            if (c == 0) {
                continue;
            }
            if (dst[sx] == 0) {
                dst[sx] = c;
            }
            if (any & occ[sx]) {
                any |= 0x80000000u;             /* this line has an overlap */
            }
            occ[sx] |= 1u << nsel;
            any |= 1u << nsel;
        }
        sel_entry[nsel] = (uint8_t)e;
        sel_member[nsel] = (uint8_t)(s[3] >> 4);
        sel_hits[nsel] = (s[7] & 0x0f) ? (uint8_t)(s[7] & 0x0f) : sel_member[nsel];
        nsel++;
    }

    if (!(any & 0x80000000u)) {
        return;
    }
    for (x = 0; x < width; x++) {
        uint32_t o = occ[x];
        unsigned int i, j;

        if ((o & (o - 1)) == 0) {
            continue;                           /* fewer than two sprites here */
        }
        for (i = 0; i < nsel; i++) {
            if (!(o & (1u << i))) {
                continue;
            }
            for (j = i + 1; j < nsel; j++) {
                if ((o & (1u << j))
                    && ((sel_member[i] & sel_hits[j]) || (sel_member[j] & sel_hits[i]))) {
                    coll_add(sel_entry[i], sel_entry[j]);
                }
            }
        }
    }
}

/* Mix the layers and the sprite engine into one finished VIC-II line.
   `dbuf' is the VIC-II's line of colour indices, `src' says where each
   VIC-II pixel came from (VICX_SRC_*); both are indexed like vicii.dbuf,
   where display-window pixel x is at VICX_DBUF_WINDOW_X + x.

   Sources are tried front to back by their priority in the order register
   (higher in front); equal priorities fall back to the fixed order sprite
   engine, VIC-II, layer 0, layer 1.  Sprites marked "behind" are drawn one
   step back, right behind the source that follows the sprite engine.  The
   border is always on top.  Where every source is transparent, the
   VIC-II's $D021 pixel stays. */
enum { SRC_L0, SRC_L1, SRC_VIC, SRC_SPR, SRC_SPR_BEHIND };

/* Palette entry for each pixel of the line, or -1 for a VIC-II pixel;
   with a hires layer on the line (v2, X1), lpx2 has two per C64 pixel
   instead and the line goes to the wide buffer. */
static int16_t lpx[VICII_DRAW_BUFFER_SIZE];
static int16_t lpx2[2 * VICII_DRAW_BUFFER_SIZE];
static int line_hires;

/* Turn the finished line into slots of the canvas palette: lpx into
   dbuf, or with a hires layer on the line lpx2 into wbuf, two per dbuf
   pixel (the VIC-II pixel of each pair is dbuf's). */
static void translate_line(uint8_t *dbuf, uint8_t *wbuf)
{
    static uint8_t work[256][3];
    static int16_t cache[16 + 256];     /* VIC-II colour 0-15, then palette 0-255 */
    int palmap = (vicx.line_ctrl & VICX_CTRL_PALMAP) != 0;
    unsigned int li = 0, x, k, h, n;
    int overflow_done = 0;

    memcpy(work, vicx.line_pal, sizeof(work));
    for (k = 0; k < 16 + 256; k++) {
        cache[k] = -1;
    }
    n = wbuf ? 2 * VICII_DRAW_BUFFER_SIZE : VICII_DRAW_BUFFER_SIZE;
    for (h = 0; h < n; h++) {
        int16_t e = wbuf ? lpx2[h] : lpx[h];
        x = wbuf ? h >> 1 : h;
        while (li < vicx.log_count && vicx.pal_log[li].x <= x) {
            unsigned int a = vicx.pal_log[li].addr;
            work[a >> 2][a & 3] = vicx.pal_log[li].value;
            cache[16 + (a >> 2)] = -1;
            li++;
        }
        if (vicx.log_overflow_x >= 0 && !overflow_done && (int)x >= vicx.log_overflow_x) {
            for (k = 0; k < 256; k++) {
                const uint8_t *c = (k < 16 && vicx.stock_palette_pending)
                                   ? stock_colour(k) : &vicx.regspace[k * 4];
                work[k][0] = c[0];
                work[k][1] = c[1];
                work[k][2] = c[2];
                cache[16 + k] = -1;
            }
            overflow_done = 1;
        }
        if (e < 0) {
            k = dbuf[x] & 0x0f;
            if (palmap) {
                k += 16;
            }
        } else {
            k = 16 + (unsigned int)e;
        }
        if (cache[k] < 0) {
            const uint8_t *c = (k < 16) ? stock_colour(k) : work[k - 16];
            cache[k] = slot_for(rgb_key(c));
        }
        if (wbuf) {
            wbuf[h] = (uint8_t)cache[k];
        } else {
            dbuf[x] = (uint8_t)cache[k];
        }
    }
}

static void mix_line(uint8_t *dbuf, const uint8_t *src, unsigned int line)
{
    static uint8_t buf[5][2 * VICX_WINDOW_MAX_WIDTH];   /* indexed by SRC_*; VIC unused */
    uint8_t ctrl = vicx.line_ctrl;
    int on[5];
    int opq[5] = { 0, 0, 0, 0, 0 };    /* every pixel of the source is opaque */
    int hr[5] = { 0, 0, 0, 0, 0 };     /* v2 (X1): a hires layer, two per x */
    unsigned int hx, nh;
    int order[4];
    int seq[5];
    int pri[4];
    int nseq = 0, pending = 0;
    int bgtrans;
    unsigned int x, y, width, left, first;
    int core_line;
    int i, j;

    if (!(ctrl & (VICX_CTRL_L0 | VICX_CTRL_L1 | VICX_CTRL_SPR))) {
        return;
    }
    first = VICX_WINDOW_FIRST_LINE - vicx.frame_top;
    if (line < first || line >= VICX_WINDOW_FIRST_LINE + VICX_WINDOW_HEIGHT + vicx.frame_bottom) {
        return;
    }
    y = line - first;
    left = vicx.line_left;
    width = VICX_WINDOW_WIDTH + left + vicx.line_right;
    core_line = (line >= VICX_WINDOW_FIRST_LINE && line < VICX_WINDOW_FIRST_LINE + VICX_WINDOW_HEIGHT);
    on[SRC_L0] = (ctrl & VICX_CTRL_L0) != 0;
    on[SRC_L1] = (ctrl & VICX_CTRL_L1) != 0;
    on[SRC_VIC] = 1;
    on[SRC_SPR] = on[SRC_SPR_BEHIND] = (ctrl & VICX_CTRL_SPR) != 0;
    bgtrans = (ctrl & VICX_CTRL_BGTRANS) != 0;

    pri[SRC_L0] = vicx.line_order & 3;
    pri[SRC_L1] = (vicx.line_order >> 2) & 3;
    pri[SRC_VIC] = (vicx.line_order >> 4) & 3;
    pri[SRC_SPR] = (vicx.line_order >> 6) & 3;
    order[0] = SRC_SPR;
    order[1] = SRC_VIC;
    order[2] = SRC_L0;
    order[3] = SRC_L1;
    for (i = 1; i < 4; i++) {       /* stable insertion sort, high priority first */
        int s = order[i];
        for (j = i; j > 0 && pri[order[j - 1]] < pri[s]; j--) {
            order[j] = order[j - 1];
        }
        order[j] = s;
    }
    for (i = 0; i < 4; i++) {
        seq[nseq++] = order[i];
        if (order[i] == SRC_SPR) {
            pending = 1;
        } else if (pending) {
            seq[nseq++] = SRC_SPR_BEHIND;
            pending = 0;
        }
    }
    if (pending) {
        seq[nseq++] = SRC_SPR_BEHIND;
    }

    for (i = 0; i < 2; i++) {
        if (on[i]) {
            const uint8_t *l = vicx.line_layer[i];
            if (!layer_ext_built(l)) {
                on[i] = 0;              /* v2 extended mode not built: nothing */
                continue;
            }
            if (layer_hires(l)) {
                if (layer_hires_reserved(l)) {
                    on[i] = 0;          /* reserved: draws nothing */
                    continue;
                }
                hr[i] = 1;
            }
            layer_line(i, l, y, buf[i], width << hr[i]);
            opq[i] = layer_opaque0(l);
        }
    }
    line_hires = hr[SRC_L0] || hr[SRC_L1];
    if (on[SRC_SPR]) {
        sprite_line(y, buf[SRC_SPR], buf[SRC_SPR_BEHIND], width);
    }

    src += VICX_DBUF_WINDOW_X - left;
    nh = line_hires ? 2 : 1;
    for (hx = 0; hx < width * nh; hx++) {
        int vic_bg;
        x = hx / nh;
        vic_bg = (src[x] == VICX_SRC_BG);
        if (src[x] == VICX_SRC_BORDER) {
            if (core_line && x >= left && x < left + VICX_WINDOW_WIDTH) {
                continue;   /* the border over the 320x200 area stays on top */
            }
            vic_bg = 1;     /* in the widened part, border pixels act as background */
        }
        for (i = 0; i < nseq; i++) {
            int s = seq[i];
            if (s == SRC_VIC) {
                if (!(bgtrans && vic_bg)) {
                    break;          /* opaque VIC-II pixel: keep it */
                }
            } else if (on[s]) {
                /* a hires layer has its own pixel for each half */
                uint8_t v = hr[s] ? buf[s][hx] : buf[s][x];
                if (v != 0 || opq[s]) {
                    if (line_hires) {
                        lpx2[2 * (VICX_DBUF_WINDOW_X - left) + hx] = v;
                    } else {
                        lpx[VICX_DBUF_WINDOW_X - left + x] = v;
                    }
                    break;
                }
            }
        }
    }
}

/* After the window's last line nothing more is drawn: publish the frame's
   sprite engine status and collision list, at the start of the vertical
   blank. */
static void sprite_frame_done(void)
{
    vicx.regspace[VICX_SPRSTAT_OFFSET] = vicx.spr_status;
    vicx.regspace[VICX_COLLIST_OFFSET] = (uint8_t)vicx.coll_count;
    memcpy(&vicx.regspace[VICX_COLLIST_OFFSET + 1], vicx.coll_pairs, vicx.coll_count * 2);
    if (vicx.coll_count > 0) {
        vicx.irq_stat |= VICX_IRQ_SPRCOL;
        irq_update();
    }
    vicx.spr_status = 0;
    vicx.coll_count = 0;
    memset(vicx.coll_seen, 0, sizeof(vicx.coll_seen));
}

/* `wbuf' is the VIC-II's wide line (two pixels per dbuf pixel), NULL if
   the canvas has none; *wbuf_valid says whether this line used it. */
void vicx_mix_line(uint8_t *dbuf, const uint8_t *src, uint8_t *wbuf, int *wbuf_valid,
                   unsigned int line)
{
    unsigned int x;

    *wbuf_valid = 0;
    if (!vicx_enabled) {
        return;
    }
    line_hires = 0;
    if (vicx.colour_active) {
        for (x = 0; x < VICII_DRAW_BUFFER_SIZE; x++) {
            lpx[x] = -1;
            lpx2[2 * x] = lpx2[2 * x + 1] = -1;
        }
    }
    mix_line(dbuf, src, line);
    if (vicx.colour_active) {
        if (line_hires && wbuf) {
            translate_line(dbuf, wbuf);
            *wbuf_valid = 1;
        } else {
            translate_line(dbuf, NULL);
        }
    }
    if (line == VICX_WINDOW_FIRST_LINE + VICX_WINDOW_HEIGHT - 1 + vicx.frame_bottom) {
        sprite_frame_done();
    }
}

void vicx_irq_init(void (*steal)(void))
{
    steal_hook = steal;
    dma_alarm = alarm_new(maincpu_alarm_context, "VICXDMA", dma_alarm_handler, NULL);
    vicx.int_num = interrupt_cpu_status_int_new(maincpu_int_status, "VICX");
    vicx.int_valid = 1;
}

int vicx_is_enabled(void)
{
    return vicx_enabled;
}

int vicx_is_unlocked(void)
{
    return vicx_enabled && vicx.unlocked;
}

unsigned int vicx_xscale(void)
{
    return (vicx_enabled && (vicx_feat2 & VICX_FEAT2_HIRES)) ? 2 : 1;
}

int vicx_owns_reg(unsigned int ofs)
{
    if (!vicx_enabled) {
        return 0;
    }
    if (vicx.unlocked && ofs >= VICX_FIRST_REG && ofs <= VICX_LAST_REG) {
        return 1;
    }
    return kw.unlocked && ofs >= KW_FIRST_REG && ofs <= KW_LAST_REG;
}

/* ------------------------------------------------------------------------- */
/* resources and command line */

static int set_vicx_enabled(int value, void *param)
{
    int val = value ? 1 : 0;
    unsigned int was;

    if (val == vicx_enabled) {
        return 0;
    }
    if (!val) {
        colour_off();
    }
    was = vicx_xscale();
    vicx_enabled = val;
    vicx_reset();
    if (vicx_xscale() != was) {
        vicii_vicx_resize();    /* two canvas pixels per C64 pixel while on with hires layers */
    }
    return 0;
}

/* What a feature that is switched off leaves behind goes with it, so that
   it reads and acts as it does in a build without it. */
static void features_changed(int old_feat2)
{
    if (!(vicx_feat2 & VICX_FEAT2_NOBADL)) {
        vicx.ctrl &= (uint8_t)~VICX_CTRL_NOBADL;
    }
    if (!vicx_flatch) {
        vicx.ctrl &= (uint8_t)~VICX_CTRL_FLATCH;
    }
    if (!(vicx_feat2 & VICX_FEAT2_PORTOFS)) {
        vicx.port[0].ofs = vicx.port[1].ofs = 0;
    }
    if (!(vicx_feat2 & VICX_FEAT2_MATH)) {
        vicx.math_a = vicx.math_b = 0;
        vicx.math_r = 0;
        vicx.math_flags = 0;
    }
    if (!VICX_HAS_KAWARI && (kw.unlocked || kw.active || kw.seq)) {
        kw_reset();
    }
    if (vicx_enabled && ((old_feat2 ^ vicx_feat2) & VICX_FEAT2_HIRES)) {
        vicii_vicx_resize();
    }
}

static int set_vicx_feat2(int value, void *param)
{
    int old = vicx_feat2;

    if (value < 0 || value > 0xff) {
        return -1;
    }
    vicx_feat2 = value;
    if (value != old) {
        features_changed(old);
    }
    return 0;
}

static int set_vicx_flatch(int value, void *param)
{
    vicx_flatch = value ? 1 : 0;
    features_changed(vicx_feat2);
    return 0;
}

static int set_vicx_kawari(int value, void *param)
{
    vicx_kawari = value ? 1 : 0;
    features_changed(vicx_feat2);
    return 0;
}

static int set_basic_image_name(const char *name, void *param)
{
    if (load_basic_image(name) < 0) {
        return -1;
    }
    util_string_set(&basic_image_name, name);
    basic_pending = (basic_image != NULL);  /* install now, too */
    return 0;
}

static const resource_string_t resources_string[] = {
    { "VICXBasicImage", "", RES_EVENT_NO, NULL,
      &basic_image_name, set_basic_image_name, NULL },
    RESOURCE_STRING_LIST_END
};

static const resource_int_t resources_int[] = {
    { "VICXEnable", 0, RES_EVENT_STRICT, (resource_value_t)0,
      &vicx_enabled, set_vicx_enabled, NULL },
    { "VICXFeat2", VICX_FEAT2_V2, RES_EVENT_STRICT, (resource_value_t)VICX_FEAT2_V2,
      &vicx_feat2, set_vicx_feat2, NULL },
    { "VICXKawari", 0, RES_EVENT_STRICT, (resource_value_t)0,
      &vicx_kawari, set_vicx_kawari, NULL },
    { "VICXFrameLatch", 1, RES_EVENT_STRICT, (resource_value_t)1,
      &vicx_flatch, set_vicx_flatch, NULL },
    RESOURCE_INT_LIST_END
};

int vicx_resources_init(void)
{
    if (vicx_log == LOG_DEFAULT) {
        vicx_log = log_open("VIC-X");
    }
    memset(&vicx, 0, sizeof(vicx));
    vicx_reset();
    if (resources_register_string(resources_string) < 0) {
        return -1;
    }
    return resources_register_int(resources_int);
}

void vicx_resources_shutdown(void)
{
    lib_free(basic_image_name);
    basic_image_name = NULL;
    lib_free(basic_image);
    basic_image = NULL;
}

static const cmdline_option_t cmdline_options[] =
{
    { "-vicx", SET_RESOURCE, CMDLINE_ATTRIB_NONE,
      NULL, NULL, "VICXEnable", (resource_value_t)1,
      NULL, "Enable the VIC-X graphics extension (locked until unlocked at $D06F)" },
    { "+vicx", SET_RESOURCE, CMDLINE_ATTRIB_NONE,
      NULL, NULL, "VICXEnable", (resource_value_t)0,
      NULL, "Disable the VIC-X graphics extension (stock VIC-II)" },
    { "-vicxbasic", SET_RESOURCE, CMDLINE_ATTRIB_NEED_ARGS,
      NULL, NULL, "VICXBasicImage", NULL,
      "<Name>", "Install VIC-X BASIC from this image (vxbasic.bin) after every reset" },
    { "-vicxfeat2", SET_RESOURCE, CMDLINE_ATTRIB_NEED_ARGS,
      NULL, NULL, "VICXFeat2", NULL,
      "<value>", "The VIC-X features CAP_FEAT2 reports, 0-255 (default 160: v2, the maths unit and no badlines; 255 adds the v3 features)" },
    { "-vicxkawari", SET_RESOURCE, CMDLINE_ATTRIB_NONE,
      NULL, NULL, "VICXKawari", (resource_value_t)1,
      NULL, "Enable VIC-X's Kawari front-end (v3; needs port offsets, -vicxfeat2 bit 6)" },
    { "+vicxkawari", SET_RESOURCE, CMDLINE_ATTRIB_NONE,
      NULL, NULL, "VICXKawari", (resource_value_t)0,
      NULL, "Disable VIC-X's Kawari front-end" },
    { "-vicxframelatch", SET_RESOURCE, CMDLINE_ATTRIB_NONE,
      NULL, NULL, "VICXFrameLatch", (resource_value_t)1,
      NULL, "Enable VIC-X v2.1's frame latch (CTRL bit 6: the layer setup latched per frame)" },
    { "+vicxframelatch", SET_RESOURCE, CMDLINE_ATTRIB_NONE,
      NULL, NULL, "VICXFrameLatch", (resource_value_t)0,
      NULL, "Disable the frame latch, as in VIC-X v2.0" },
    CMDLINE_LIST_END
};

int vicx_cmdline_options_init(void)
{
    return cmdline_register_options(cmdline_options);
}

/* ------------------------------------------------------------------------- */
/* snapshot */

#define SNAP_MAJOR 0
#define SNAP_MINOR 7
static const char snap_module_name[] = "VICX";

int vicx_snapshot_write_module(snapshot_t *s)
{
    snapshot_module_t *m;
    int i;

    if (!vicx_enabled) {
        return 0;       /* stock snapshots stay byte-identical */
    }
    if (vicx.stock_palette_pending) {
        palette_load_stock();
    }

    m = snapshot_module_create(s, snap_module_name, SNAP_MAJOR, SNAP_MINOR);
    if (m == NULL) {
        return -1;
    }
    if (SMW_B(m, (uint8_t)vicx.unlocked) < 0
        || SMW_B(m, (uint8_t)vicx.seq) < 0
        || SMW_B(m, vicx.ctrl) < 0
        || SMW_B(m, vicx.irq_en) < 0
        || SMW_B(m, vicx.irq_stat) < 0
        || SMW_B(m, vicx.frame) < 0
        || SMW_BA(m, vicx.win, sizeof(vicx.win)) < 0) {
        goto fail;
    }
    for (i = 0; i < 2; i++) {
        if (SMW_DW(m, vicx.port[i].addr) < 0
            || SMW_B(m, vicx.port[i].step) < 0) {
            goto fail;
        }
    }
    if (SMW_BA(m, vicx.regspace, sizeof(vicx.regspace)) < 0
        || SMW_BA(m, vicx.vram, sizeof(vicx.vram)) < 0) {
        goto fail;
    }
    /* 0.2: DMA engine */
    if (SMW_B(m, (uint8_t)vicx.dma_busy) < 0
        || SMW_B(m, (uint8_t)vicx.dma_irq_pending) < 0
        || SMW_DW(m, (uint32_t)(vicx.dma_busy && vicx.dma_done_clk > maincpu_clk
                                ? vicx.dma_done_clk - maincpu_clk : 0)) < 0) {
        goto fail;
    }
    /* 0.3: v2 port offsets, maths unit, STATUS2 */
    if (SMW_B(m, vicx.port[0].ofs) < 0
        || SMW_B(m, vicx.port[1].ofs) < 0
        || SMW_W(m, vicx.math_a) < 0
        || SMW_W(m, vicx.math_b) < 0
        || SMW_DW(m, vicx.math_r) < 0
        || SMW_B(m, vicx.math_flags) < 0
        || SMW_B(m, vicx.status2) < 0) {
        goto fail;
    }
    /* 0.4: v2 text layers: character sets and blink */
    if (SMW_BA(m, &vicx.font[0][0], sizeof(vicx.font)) < 0
        || SMW_BA(m, vicx.blink_p, 2) < 0
        || SMW_BA(m, vicx.blink_cnt, 2) < 0
        || SMW_BA(m, vicx.blink_on, 2) < 0) {
        goto fail;
    }
    /* 0.5: the Kawari front-end */
    if (SMW_B(m, (uint8_t)kw.unlocked) < 0
        || SMW_B(m, (uint8_t)kw.seq) < 0
        || SMW_B(m, (uint8_t)kw.active) < 0
        || SMW_BA(m, kw.ops, sizeof(kw.ops)) < 0
        || SMW_B(m, kw.mode1) < 0
        || SMW_B(m, kw.mode2) < 0
        || SMW_B(m, kw.flags) < 0
        || SMW_BA(m, kw.overlay, sizeof(kw.overlay)) < 0
        || SMW_BA(m, kw.blit, sizeof(kw.blit)) < 0
        || SMW_B(m, kw.blit_y) < 0
        || SMW_B(m, kw.blit_stride) < 0
        || SMW_B(m, (uint8_t)kw.pending) < 0) {
        goto fail;
    }
    /* 0.6: the feature set */
    if (SMW_B(m, (uint8_t)vicx_feat2) < 0
        || SMW_B(m, (uint8_t)vicx_kawari) < 0) {
        goto fail;
    }
    /* 0.7: v2.1's frame latch */
    if (SMW_B(m, (uint8_t)vicx_flatch) < 0
        || SMW_BA(m, &vicx.frame_layer[0][0], sizeof(vicx.frame_layer)) < 0) {
        goto fail;
    }
    return snapshot_module_close(m);

fail:
    snapshot_module_close(m);
    return -1;
}

int vicx_snapshot_read_module(snapshot_t *s)
{
    snapshot_module_t *m;
    uint8_t major, minor, b;
    uint32_t dw;
    int i;

    m = snapshot_module_open(s, snap_module_name, &major, &minor);
    if (m == NULL) {
        /* snapshot taken without VIC-X: come up locked and reset */
        vicx_reset();
        return 0;
    }
    if (snapshot_version_is_bigger(major, minor, SNAP_MAJOR, SNAP_MINOR)) {
        snapshot_set_error(SNAPSHOT_MODULE_HIGHER_VERSION);
        goto fail;
    }
    if (!vicx_enabled) {
        resources_set_int("VICXEnable", 1);
    }
    colour_off();

    if (SMR_B(m, &b) < 0) {
        goto fail;
    }
    vicx.unlocked = b ? 1 : 0;
    if (SMR_B(m, &b) < 0) {
        goto fail;
    }
    vicx.seq = b % 3;
    if (SMR_B(m, &vicx.ctrl) < 0
        || SMR_B(m, &vicx.irq_en) < 0
        || SMR_B(m, &vicx.irq_stat) < 0
        || SMR_B(m, &vicx.frame) < 0
        || SMR_BA(m, vicx.win, sizeof(vicx.win)) < 0) {
        goto fail;
    }
    for (i = 0; i < 2; i++) {
        if (SMR_DW(m, &dw) < 0 || SMR_B(m, &vicx.port[i].step) < 0) {
            goto fail;
        }
        vicx.port[i].addr = dw & VICX_PORT_MASK;
        vicx.port[i].step &= 0xf8;
    }
    if (SMR_BA(m, vicx.regspace, sizeof(vicx.regspace)) < 0
        || SMR_BA(m, vicx.vram, sizeof(vicx.vram)) < 0) {
        goto fail;
    }
    vicx.dma_busy = 0;
    vicx.dma_irq_pending = 0;
    if (dma_alarm) {
        alarm_unset(dma_alarm);
    }
    if (!snapshot_version_is_smaller(major, minor, 0, 2)) {
        uint8_t busy, pend;
        uint32_t left;
        if (SMR_B(m, &busy) < 0 || SMR_B(m, &pend) < 0 || SMR_DW(m, &left) < 0) {
            goto fail;
        }
        vicx.dma_irq_pending = pend & 3;
        if (busy) {
            vicx.dma_busy = 1;
            vicx.dma_done_clk = maincpu_clk + left;
            if (dma_alarm) {
                alarm_set(dma_alarm, vicx.dma_done_clk);
            }
        }
    }
    vicx.port[0].ofs = vicx.port[1].ofs = 0;
    vicx.math_a = vicx.math_b = 0;
    vicx.math_r = 0;
    vicx.math_flags = 0;
    vicx.status2 = 0;
    if (!snapshot_version_is_smaller(major, minor, 0, 3)) {
        if (SMR_B(m, &vicx.port[0].ofs) < 0
            || SMR_B(m, &vicx.port[1].ofs) < 0
            || SMR_W(m, &vicx.math_a) < 0
            || SMR_W(m, &vicx.math_b) < 0
            || SMR_DW(m, &vicx.math_r) < 0
            || SMR_B(m, &vicx.math_flags) < 0
            || SMR_B(m, &vicx.status2) < 0) {
            goto fail;
        }
        vicx.math_flags &= 0x01;
        vicx.status2 &= 0x01;
    }
    memset(vicx.font, 0, sizeof(vicx.font));
    memset(vicx.blink_p, 0, sizeof(vicx.blink_p));
    memset(vicx.blink_cnt, 0, sizeof(vicx.blink_cnt));
    vicx.blink_on[0] = vicx.blink_on[1] = 1;
    if (!snapshot_version_is_smaller(major, minor, 0, 4)) {
        if (SMR_BA(m, &vicx.font[0][0], sizeof(vicx.font)) < 0
            || SMR_BA(m, vicx.blink_p, 2) < 0
            || SMR_BA(m, vicx.blink_cnt, 2) < 0
            || SMR_BA(m, vicx.blink_on, 2) < 0) {
            goto fail;
        }
        vicx.blink_on[0] &= 1;
        vicx.blink_on[1] &= 1;
    }
    kw_reset();
    if (!snapshot_version_is_smaller(major, minor, 0, 5)) {
        uint8_t u, sq, ac, pe;
        if (SMR_B(m, &u) < 0
            || SMR_B(m, &sq) < 0
            || SMR_B(m, &ac) < 0
            || SMR_BA(m, kw.ops, sizeof(kw.ops)) < 0
            || SMR_B(m, &kw.mode1) < 0
            || SMR_B(m, &kw.mode2) < 0
            || SMR_B(m, &kw.flags) < 0
            || SMR_BA(m, kw.overlay, sizeof(kw.overlay)) < 0
            || SMR_BA(m, kw.blit, sizeof(kw.blit)) < 0
            || SMR_B(m, &kw.blit_y) < 0
            || SMR_B(m, &kw.blit_stride) < 0
            || SMR_B(m, &pe) < 0) {
            goto fail;
        }
        kw.unlocked = u ? 1 : 0;
        kw.seq = sq & 3;
        kw.active = ac ? 1 : 0;
        kw.flags &= 0x6f;
        kw.pending = vicx.dma_busy ? pe : 0;
    }
    /* The feature set the snapshot was taken with.  From 0.3 to 0.5 (the v2
       line before the switches) it was every feature and the Kawari
       front-end.  A snapshot from before 0.3 is v1's and holds nothing of
       these features: the set stays as it is. */
    /* 0.7: v2.1's frame latch.  An older snapshot is from a build without
       it (v2.0 or v1), so it is off, as it was there.  Every switch is
       read before features_changed() clears what a switched-off feature
       leaves, so the CTRL bits the snapshot holds stay. */
    {
        int old = vicx_feat2;
        int sets = !snapshot_version_is_smaller(major, minor, 0, 3);
        uint8_t f2 = 0xff, kwon = 1, fl = 0;
        if (!snapshot_version_is_smaller(major, minor, 0, 6)) {
            if (SMR_B(m, &f2) < 0 || SMR_B(m, &kwon) < 0) {
                goto fail;
            }
        }
        if (!snapshot_version_is_smaller(major, minor, 0, 7)) {
            if (SMR_B(m, &fl) < 0
                || SMR_BA(m, &vicx.frame_layer[0][0], sizeof(vicx.frame_layer)) < 0) {
                goto fail;
            }
        } else {
            frame_latch();
        }
        if (sets) {
            vicx_feat2 = f2;
            vicx_kawari = kwon ? 1 : 0;
        }
        vicx_flatch = fl ? 1 : 0;
        features_changed(old);
    }
    windows_changed();
    vicx.line_ctrl = vicx.ctrl;         /* the rest of this line as if latched */
    vicx_nobadlines = vicx_enabled && (vicx.ctrl & VICX_CTRL_NOBADL);
    vicx.stock_palette_pending = 0;    /* the next line turns the colour path on if CTRL needs it */
    memcpy(vicx.spr_table, &vicx.regspace[VICX_SPRITES_OFFSET], sizeof(vicx.spr_table));
    if (vicx.int_valid && (vicx.irq_stat & vicx.irq_en)) {
        interrupt_restore_irq(maincpu_int_status, vicx.int_num, 1);
    }
    return snapshot_module_close(m);

fail:
    snapshot_module_close(m);
    return -1;
}
