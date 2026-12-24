/*
 * vicx.h - VIC-X graphics and memory extension (unlock, registers, VRAM
 *          ports, palette, VIC-II colour remap, tile and bitmap layers, sprite
 *          engine; v2: opaque colour 0, port offsets and the maths unit).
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

#ifndef VICE_VICX_H
#define VICE_VICX_H

#include "types.h"

struct snapshot_s;

/* Register layout constants (see VIC-X spec, "Register map") */
#define VICX_UNLOCK_REG     0x6f    /* offset from $D000 */
#define VICX_FIRST_REG      0x40
#define VICX_LAST_REG       0x6f

#define VICX_VERSION        0x02    /* spec 0.2 (v2): major in high nibble */

/* CAP_FEAT ($D047) and CAP_FEAT2 ($D05C, v2).  What CAP_FEAT2 and CAP_FEAT
   bits 6 and 5 read is chosen at run time (resources VICXFeat2,
   VICXKawari and VICXFrameLatch, vicx.c): v2 is the maths unit and the
   no-badlines bit, v2.1 adds the frame latch (bit 5), and the other six
   CAP_FEAT2 features and the Kawari front-end are v3. */
#define VICX_CAP_FEAT_V1    0x1f    /* tiles, bitmaps, sprites, blitter, windows */
#define VICX_CAP_FEAT_FEAT2 0x80    /* CAP_FEAT2 is valid */
#define VICX_CAP_FEAT_KAWARI 0x40   /* the Kawari front-end (v3) */
#define VICX_CAP_FEAT_FLATCH 0x20   /* v2.1: CTRL bit 6, the layer setup latched per frame */
#define VICX_FEAT2_HIRES    0x01    /* X1 hires layers */
#define VICX_FEAT2_BITMAP2  0x02    /* X2 2-bit bitmap */
#define VICX_FEAT2_TEXT     0x04    /* X3 text layer */
#define VICX_FEAT2_OPAQUE0  0x08    /* X4 opaque colour 0 */
#define VICX_FEAT2_PIXBLIT  0x10    /* X5 pixel blitter */
#define VICX_FEAT2_MATH     0x20    /* X6 maths unit */
#define VICX_FEAT2_PORTOFS  0x40    /* X7 port offsets */
#define VICX_FEAT2_NOBADL   0x80    /* X8 no-badlines bit */
#define VICX_FEAT2_V2       (VICX_FEAT2_MATH | VICX_FEAT2_NOBADL)   /* the default: VIC-X v2.0 */
#define VICX_VRAM_SIZE      0x20000 /* 128 KB */
#define VICX_REGSPACE_BASE  0x20000
#define VICX_REGSPACE_SIZE  0x0a00  /* $20000-$209FF */
#define VICX_PORT_MASK      0x3ffff /* 18-bit port addresses */

/* Layer setup (32 bytes per layer in register space, spec "Layer setup").
   Mode byte +0: bits 0-1 mode, bit 2 16x16 tiles, bit 3 double-width
   pixels.  +1: bits 0-1 map width, bits 2-3 map height (32 << code tiles). */
#define VICX_LAYER0_OFFSET      0x800   /* $20800 */
#define VICX_LAYER1_OFFSET      0x820   /* $20820 */
#define VICX_ORDER_OFFSET       0x840   /* $20840: layer order */
#define VICX_SPRSTAT_OFFSET     0x841   /* $20841: sprite engine status */
#define VICX_WIDE_OFFSET        0x842   /* $20842-$20845: wide window L, R, T, B */
#define VICX_SPRITES_OFFSET     0x400   /* $20400: sprite table */
#define VICX_COLLIST_OFFSET     0x900   /* $20900: collision list */
#define VICX_DMADESC_OFFSET     0x880   /* $20880: four DMA descriptors */
#define VICX_DMADESC_SIZE       32
#define VICX_DMALIST_OFFSET     0x85C   /* $2085C-$2085E: a DMA list's address in VRAM */
#define VICX_DMALIST_MAX        4096    /* a list ends after this many descriptors */

/* DMA descriptor */
#define VICX_DMA_OP_COPY        0
#define VICX_DMA_OP_FILL        1
#define VICX_DMA_OP_MASKED      2
#define VICX_DMA_OP_EXPAND      3       /* optional (CAP_BLIT bit 0) */
#define VICX_DMA_OP_EXPAND_MASKED 4
#define VICX_DMA_OP_REMAP       5       /* optional (CAP_BLIT bit 1) */
#define VICX_DMA_OP_SCALED      6       /* optional (CAP_BLIT bit 2) */
#define VICX_DMA_OP_PIXCOPY     7       /* v2 pixel blitter (X5, CAP_BLIT bit 5) */
#define VICX_DMA_OP_PIXFILL     8
#define VICX_DMA_PIX_SKIP       0x10    /* +28 bit 4: PIXCOPY skips transparent pixels */
#define VICX_DMA_SPACE_C64      0       /* +1 bits 0-1 source, 2-3 destination */
#define VICX_DMA_SPACE_VRAM     1       /* the port address space */
#define VICX_DMA_SPACE_XRAM     2
#define VICX_DMA_2D             0x10
#define VICX_DMA_IRQ            0x20
#define VICX_DMA_MIRROR         0x40    /* optional (CAP_BLIT bit 3) */
#define VICX_DMA_BACKWARD       0x80
#define VICX_DMA_CMD_LIST       0x04    /* DMA_CMD: run a list (CAP_BLIT bit 4) */
#define VICX_DMA_CMD_PROTECT    0x08    /* with LIST: the list writes space 1 only (CAP_BLIT bit 7) */

/* CAP_BLIT ($D05B): the optional blitter operations this model has */
#define VICX_CAP_BLIT_EXPAND    0x01
#define VICX_CAP_BLIT_REMAP     0x02
#define VICX_CAP_BLIT_SCALED    0x04
#define VICX_CAP_BLIT_DIRECTION 0x08
#define VICX_CAP_BLIT_LIST      0x10
#define VICX_CAP_BLIT_PIXEL     0x20    /* v3 (X5): PIXCOPY and PIXFILL; follows CAP_FEAT2 bit 4 */
#define VICX_CAP_BLIT_FRACTION  0x40    /* scaled copy start fractions (+28 Y, +29 X) */
#define VICX_CAP_BLIT_FAULT     0x80    /* the DMA fault bit (IRQ_STAT bit 3) and protected lists */
/* without bit 5, the pixel blitter, which vicx.c adds when X5 is switched on */
#define VICX_CAP_BLIT_FIXED     (VICX_CAP_BLIT_EXPAND | VICX_CAP_BLIT_REMAP | VICX_CAP_BLIT_SCALED | VICX_CAP_BLIT_DIRECTION | VICX_CAP_BLIT_LIST | VICX_CAP_BLIT_FRACTION | VICX_CAP_BLIT_FAULT)
#define VICX_DMA_BYTES_PER_CYCLE 8      /* background speed, about 8 MB/s */

/* CPU windows */
#define VICX_WINDOW_SIZE        0x2000
#define VICX_SLOT_ENABLE        0x80

/* Sprite engine (spec "Sprite engine"; VICE uses the target limits) */
#define VICX_SPR_COUNT          128
#define VICX_SPR_ENTRY_SIZE     8
#define VICX_SPR_PER_LINE       32
#define VICX_SPR_PIXELS_PER_LINE 640
#define VICX_SPR_COLL_MAX       127     /* pairs in the collision list */
#define VICX_SPRSTAT_OVERFLOW   0x01    /* a line dropped sprites */
#define VICX_SPRSTAT_COLLFULL   0x02    /* more pairs than the list holds */

/* IRQ_EN / IRQ_STAT bits */
#define VICX_IRQ_SPRCOL         0x01
#define VICX_IRQ_DMA            0x02
#define VICX_IRQ_FRAME          0x04
#define VICX_IRQ_FAULT          0x08    /* DMA fault (CAP_BLIT bit 7) */
#define VICX_LAYER_SETUP_SIZE   32
#define VICX_LMODE_MASK         0x03
#define VICX_LMODE_TILE4        0x00
#define VICX_LMODE_TILE8        0x01
#define VICX_LMODE_BITMAP4      0x02
#define VICX_LMODE_BITMAP8      0x03
#define VICX_LMODE_TILE16       0x04
#define VICX_LMODE_DOUBLEWIDTH  0x08
#define VICX_LMODE_OPAQUE0      0x10    /* v2 (X4): colour 0 is opaque */
#define VICX_LMODE_EXTMASK      0x60    /* v2: extended mode (X2 2-bit, X3 text, 1-bit) */
#define VICX_LMODE_EXT_BITMAP2  0x20    /* v2 (X2): 2-bit bitmap, four pixels a byte */
#define VICX_LMODE_EXT_TEXT     0x40    /* v2 (X3): text layer */
#define VICX_LMODE_TEXT_SWAP    0x01    /* v2 (X3) text: the two character sets swapped */
#define VICX_LMODE_EXT_BITMAP1  0x60    /* v2 (X3): 1-bit bitmap, eight pixels a byte */
#define VICX_LMODE_HIRES        0x80    /* v2 (X1): 640 across; 4-bit bitmaps, 4-bit 16x16 tiles, the extended modes */
#define VICX_FONT_SIZE          4096    /* v2 (X3): a text layer's two character sets */
#define VICX_STRIDE_MASK        0x7ff
#define VICX_SCROLL_MASK        0xfff
/* tile map entries */
#define VICX_TILE_NUMBER        0x03ff
#define VICX_TILE_FLIPX         0x0400
#define VICX_TILE_FLIPY         0x0800

/* where a VIC-II line-buffer pixel came from (vicii.xbgbuf) */
#define VICX_SRC_FG             0       /* graphics foreground, sprites */
#define VICX_SRC_BG             1       /* drawn from $D021 */
#define VICX_SRC_BORDER         2       /* drawn from $D020 */

/* The display window the layers fill: the VIC-II's 320x200 text area. */
#define VICX_WINDOW_FIRST_LINE  51
#define VICX_WINDOW_WIDTH       320
#define VICX_WINDOW_HEIGHT      200
/* index of window pixel x = 0 in the x64sc VIC-II line buffer (vicii.dbuf) */
#define VICX_DBUF_WINDOW_X      (17 * 8)
/* the widest wide window: the whole line buffer (65 * 8 pixels) */
#define VICX_WINDOW_MAX_WIDTH   (65 * 8)

/* CTRL ($D048) bits */
#define VICX_CTRL_L0        0x01
#define VICX_CTRL_L1        0x02
#define VICX_CTRL_SPR       0x04
#define VICX_CTRL_PALMAP    0x08
#define VICX_CTRL_BGTRANS   0x10
#define VICX_CTRL_NOBADL    0x20    /* v2 (X8): hide the VIC-II graphics, no badlines */
#define VICX_CTRL_FLATCH    0x40    /* v2.1: the layer setup latched per frame, not per line */

int vicx_resources_init(void);
void vicx_resources_shutdown(void);
int vicx_cmdline_options_init(void);

/* Machine hooks.  `steal' halts the CPU for one cycle (and longer while
   the VIC-II holds the bus); NULL where the machine has none. */
void vicx_irq_init(void (*steal)(void));
void vicx_set_mem_hook(void (*update)(void));
int vicx_windows_active(void);
int vicx_window_for_page(unsigned int page);
uint8_t vicx_window_read(uint16_t addr);
void vicx_window_store(uint16_t addr, uint8_t value);
void vicx_reset(void);
void vicx_basic_reset(void);
void vicx_start_of_frame(void);
void vicx_end_of_frame(void);
void vicx_start_of_line(void);
/* v2 (X8): CTRL bit 5 as latched for this raster line; the VIC-II skips its
   badlines and draws its graphics as background while it is set */
extern int vicx_nobadlines;
extern int vicx_hidegfx;        /* VIC-II graphics hidden (X8, Kawari hires) */
int vicx_kawari_active(void);
void vicx_mix_line(uint8_t *dbuf, const uint8_t *src, uint8_t *wbuf, int *wbuf_valid,
                   unsigned int line);

/* VIC-II I/O hooks.  `addr' is the offset from $D000 ($00-$FF).  The
   d000 functions replace vicii_store/read/peek for $D000-$D0FF, the
   mirror store replaces vicii_store for $D100-$D3FF. */
void vicx_d000_store(uint16_t addr, uint8_t value);
uint8_t vicx_d000_read(uint16_t addr);
uint8_t vicx_d000_peek(uint16_t addr);
void vicx_mirror_store(uint16_t addr, uint8_t value);
int vicx_dump(void);

/* Snapshot */
int vicx_snapshot_write_module(struct snapshot_s *s);
int vicx_snapshot_read_module(struct snapshot_s *s);

/* Monitor/test helpers */
int vicx_is_enabled(void);
/* canvas pixels per C64 pixel: 2 while VIC-X is enabled with hires layers
   (X1) switched on, else 1 */
unsigned int vicx_xscale(void);

/* in viciisc: vicx_xscale() changed, so the canvas width changes */
void vicii_vicx_resize(void);
/* in viciisc: double size as 1x2 (canvas at 2x) or 2x2 */
void vicii_set_double_mode(unsigned int xscale);
int vicx_is_unlocked(void);
/* a register at $D000 + ofs is VIC-X's or Kawari's now, not the VIC-II's */
int vicx_owns_reg(unsigned int ofs);

#endif
