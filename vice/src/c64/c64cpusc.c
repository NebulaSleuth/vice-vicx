/*
 * c64cpusc.c - Emulation of the C64 6510 processor for x64sc.
 *
 * Written by
 *  Hannu Nuotio <hannu.nuotio@tut.fi>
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
 *  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA
 *  02111-1307  USA.
 *
 */

#include "vice.h"

#include <stdio.h>

#include "alarm.h"
#include "cpmcart.h"
#include "interrupt.h"
#include "mainc64cpu.h"
#include "maincpu.h"
#include "monitor.h"
#include "types.h"
#include "u64turbo.h"
#include "vicii-cycle.h"
#include "vicii-mem.h"
#include "vicx.h"

/* ------------------------------------------------------------------------- */

/* Global clock counter.  */
CLOCK maincpu_clk = 0L;
/* if != 0, exit when this many cycles have been executed */
CLOCK maincpu_clk_limit = 0L;

#define REWIND_FETCH_OPCODE(clock) /*clock-=2*/

/* Mask: BA low */
int maincpu_ba_low_flags = 0;

/* One PHI2 cycle: the machine's clock.  A change of the turbo's speed
   (u64turbo.c) is in force from its edge. */
#define CLK_INC_PHI2()                             \
    interrupt_delay();                             \
    maincpu_clk++;                                 \
    maincpu_ba_low_flags &= ~MAINCPU_BA_LOW_VICII; \
    maincpu_ba_low_flags |= vicii_cycle();         \
    if (u64turbo_pending) {                        \
        u64turbo_edge();                           \
    }

/* ------------------------------------------------------------------------- */

/* The Ultimate's turbo (u64turbo.c).  While the engine runs the CPU makes
   u64turbo_n cycles in a PHI2 cycle.  Only the last of them moves the
   machine's clock, so the VIC-II, the CIAs, the SID and the drive keep
   their rates.

   An access is one of these kinds:
   - fast: the C64's own RAM and ROM, the turbo registers, a write to the
     VIC-II, a read of $D011 or $D012.  It takes one CPU cycle.  A write
     to a VIC-II colour register is in force from the pixel in which its
     CPU cycle ends.
   - a chip register: the other VIC-II reads (not the collision
     registers), the SID, the colour RAM.  No bus cycle, but a few CPU
     cycles more (u64turbo_io_extra).
   - a CIA register other than the interrupt register: as a chip register,
     but one in a PHI2 cycle.
   - a bus cycle, for everything else: it takes what is left of the PHI2
     cycle, or waits for the next one if the cycle is too far on.  A read
     waits for BA as the 6510's does; a write waits for BA too, as the
     Ultimate's slow accesses do (the 6510's own writes are fast ones here
     or come within three cycles of BA's fall).

   With badline timing off, BA low does not hold a fast read. */

inline static void interrupt_delay(void);

static int turbo_bus = 0;       /* the access of this CPU cycle is a bus cycle */
static int turbo_fast = 0;      /* the last access was a fast one */

inline static void turbo_phi2(void)
{
    u64turbo_slot = 0;
    CLK_INC_PHI2();
}

/* CPU cycles in this PHI2 cycle: one near a change on the IEC bus */
inline static int turbo_n(void)
{
    return (maincpu_clk < u64turbo_iec_end) ? 1 : u64turbo_n;
}

inline static void turbo_clk_inc(void)
{
    interrupt_cpu_status_t *cs = maincpu_int_status;

    vicii_color_pixel = 0;
    if (turbo_bus) {
        turbo_bus = 0;
        turbo_phi2();
        return;
    }
    if (++u64turbo_slot >= turbo_n()) {
        /* a chip register's extra cycles may run past the PHI2 edge */
        int over = u64turbo_slot - turbo_n();

        turbo_phi2();
        /* not in the IEC window, where a PHI2 cycle is one CPU cycle */
        if (over > 0 && over <= u64turbo_io_extra && over < turbo_n()) {
            u64turbo_slot = over;
        }
        return;
    }
    /* the interrupt lines reach the CPU at its own rate */
    if (cs->irq_clk <= maincpu_clk) {
        cs->irq_delay_cycles++;
    }
    if (cs->nmi_clk <= maincpu_clk) {
        cs->nmi_delay_cycles++;
    }
}

/* before an access that is not plainly fast */
static void turbo_access(unsigned int kind, unsigned int addr, int write, uint8_t value)
{
    switch (kind) {
        case U64TURBO_PAGE_VIC:
            if (vicx_owns_reg(addr & 0xff)) {
                break;
            }
            if (u64turbo_claims((uint16_t)addr, write)) {
                turbo_fast = 1;
                return;
            }
            /* fall through */
        case U64TURBO_PAGE_VICM:
            if (write) {
                /* the pixel of the PHI2 cycle's eight in which this CPU
                   cycle ends; the last cycle's write is the 1 MHz write,
                   in force from the next PHI2 cycle */
                unsigned int pixel = (unsigned int)(u64turbo_slot + 1) * 8 / (unsigned int)turbo_n();

                vicii_color_pixel = (pixel < 8) ? (int)pixel + 1 : 0;
                turbo_fast = 1;
                return;
            }
            if ((addr & 0x3e) == 0x1e) {
                break;
            }
            if ((addr & 0x3f) != 0x11 && (addr & 0x3f) != 0x12) {
                u64turbo_slot += u64turbo_io_extra;
            }
            turbo_fast = 1;
            return;
        case U64TURBO_PAGE_IO:
            u64turbo_slot += u64turbo_io_extra;
            turbo_fast = 1;
            return;
        case U64TURBO_PAGE_CIA:
            /* one access to a CIA in a PHI2 cycle, the interrupt
               register's bus cycle among them */
            if (u64turbo_cia_clk == maincpu_clk + 1) {
                turbo_phi2();
            }
            u64turbo_cia_clk = maincpu_clk + 1;
            if ((addr & 0x0f) == 0x0d) {
                break;
            }
            u64turbo_slot += u64turbo_io_extra;
            if (write && (addr & 0xff00) == 0xdd00) {
                u64turbo_cia2_store((uint16_t)addr, value);
            }
            turbo_fast = 1;
            return;
        case U64TURBO_PAGE_FF:
            if (addr != 0xff00) {
                turbo_fast = 1;
                return;
            }
            break;
        default:
            break;
    }

    /* a bus cycle: this PHI2 cycle if the CPU comes to it in the cycle's
       first three eighths (the bus takes the address until then), else
       the next one */
    turbo_fast = 0;
    if (u64turbo_slot * 8 > turbo_n() * 3) {
        turbo_phi2();
    }
    /* a read waits for BA in check_ba(); a write waits here */
    while (write && u64turbo_engine && (maincpu_ba_low_flags & MAINCPU_BA_LOW_VICII)) {
        turbo_phi2();
    }
    if (u64turbo_engine) {
        turbo_bus = 1;
    }
}

inline static void turbo_pre_read(unsigned int addr)
{
    unsigned int kind = u64turbo_page_read[(addr >> 8) & 0xff];

    if (kind == U64TURBO_PAGE_FAST) {
        turbo_fast = 1;
    } else {
        turbo_access(kind, addr & 0xffff, 0, 0);
    }
}

inline static void turbo_pre_write(unsigned int addr, uint8_t value)
{
    unsigned int kind = u64turbo_page_write[(addr >> 8) & 0xff];

    if (kind != U64TURBO_PAGE_FAST) {
        turbo_access(kind, addr & 0xffff, 1, value);
    }
}

#define MAINCPU_PRE_READ(addr)       \
    do {                             \
        if (u64turbo_engine) {       \
            turbo_pre_read(addr);    \
        }                            \
    } while (0)

#define MAINCPU_PRE_WRITE(addr, value)                 \
    do {                                               \
        if (u64turbo_engine) {                         \
            turbo_pre_write(addr, (uint8_t)(value));   \
        }                                              \
    } while (0)

/* the REU's DMA holds every read */
#define MAINCPU_BA_IGNORED()                                 \
    (u64turbo_engine && turbo_fast && !u64turbo_bl_on        \
     && !(maincpu_ba_low_flags & ~MAINCPU_BA_LOW_VICII))

#define MAINCPU_AFTER_STEAL() u64turbo_slot = 0

#define CLK_INC()                  \
    do {                           \
        if (u64turbo_engine) {     \
            turbo_clk_inc();       \
        } else {                   \
            CLK_INC_PHI2();        \
        }                          \
    } while (0)

/* ------------------------------------------------------------------------- */


/* Skip cycle implementation */

#define SKIP_CYCLE 0

/* Opcode info updated in FETCH_OPCODE.
   Needed for CLI/SEI detection in vicii_steal_cycles. */
#define OPCODE_UPDATE_IN_FETCH


/* opcode_t etc */

#if !defined WORDS_BIGENDIAN && defined ALLOW_UNALIGNED_ACCESS

#define opcode_t uint32_t

#define p0 (opcode & 0xff)
#define p1 ((opcode >> 8) & 0xff)
#define p2 (opcode >> 8)

#define SET_OPCODE(o) (opcode) = o;

#else /* WORDS_BIGENDIAN || !ALLOW_UNALIGNED_ACCESS */

#define opcode_t         \
    struct {             \
        uint8_t ins;        \
        union {          \
            uint8_t op8[2]; \
            uint16_t op16;   \
        } op;            \
    }

#define p0 (opcode.ins)
#define p2 (opcode.op.op16)

#ifdef WORDS_BIGENDIAN

#define p1 (opcode.op.op8[1])

#define SET_OPCODE(o)                          \
    do {                                       \
        opcode.ins = (o) & 0xff;               \
        opcode.op.op8[1] = ((o) >> 8) & 0xff;  \
        opcode.op.op8[0] = ((o) >> 16) & 0xff; \
    } while (0)

#else /* !WORDS_BIGENDIAN */

#define p1 (opcode.op.op8[0])

#define SET_OPCODE(o)                          \
    do {                                       \
        opcode.ins = (o) & 0xff;               \
        opcode.op.op8[0] = ((o) >> 8) & 0xff;  \
        opcode.op.op8[1] = ((o) >> 16) & 0xff; \
    } while (0)

#endif

#endif /* WORDS_BIGENDIAN || !ALLOW_UNALIGNED_ACCESS */

/* HACK: memmap updates for the reg_pc < bank_limit case */
#ifdef FEATURE_CPUMEMHISTORY
#define MEMMAP_UPDATE(addr) memmap_mem_update(addr, 0, 0) /* FIXME: is this a dummy access or not? */
#else
#define MEMMAP_UPDATE(addr)
#endif

/* FETCH_OPCODE implementation(s) */
#if !defined WORDS_BIGENDIAN && defined ALLOW_UNALIGNED_ACCESS
#define FETCH_OPCODE(o)                                        \
    do {                                                       \
        if (((int)reg_pc) < bank_limit && !u64turbo_engine) {                      \
            check_ba();                                        \
            o = (*((uint32_t *)(bank_base + reg_pc)) & 0xffffff); \
            MEMMAP_UPDATE(reg_pc);                             \
            SET_LAST_OPCODE(p0);                               \
            CLK_INC();                                         \
            check_ba();                                        \
            CLK_INC();                                         \
            if (fetch_tab[o & 0xff]) {                         \
                check_ba();                                    \
                CLK_INC();                                     \
            }                                                  \
        } else {                                               \
            o = LOAD(reg_pc);                                  \
            SET_LAST_OPCODE(p0);                               \
            CLK_INC();                                         \
            o |= LOAD(reg_pc + 1) << 8;                        \
            CLK_INC();                                         \
            if (fetch_tab[o & 0xff]) {                         \
                o |= (LOAD(reg_pc + 2) << 16);                 \
                CLK_INC();                                     \
            }                                                  \
        }                                                      \
    } while (0)

#else /* WORDS_BIGENDIAN || !ALLOW_UNALIGNED_ACCESS */
#define FETCH_OPCODE(o)                                          \
    do {                                                         \
        if (((int)reg_pc) < bank_limit && !u64turbo_engine) {                        \
            check_ba();                                          \
            (o).ins = *(bank_base + reg_pc);                     \
            MEMMAP_UPDATE(reg_pc);                               \
            SET_LAST_OPCODE(p0);                                 \
            CLK_INC();                                           \
            check_ba();                                          \
            (o).op.op16 = *(bank_base + reg_pc + 1);             \
            CLK_INC();                                           \
            if (fetch_tab[(o).ins]) {                            \
                check_ba();                                      \
                (o).op.op16 |= (*(bank_base + reg_pc + 2) << 8); \
                CLK_INC();                                       \
            }                                                    \
        } else {                                                 \
            (o).ins = LOAD(reg_pc);                              \
            SET_LAST_OPCODE(p0);                                 \
            CLK_INC();                                           \
            (o).op.op16 = LOAD(reg_pc + 1);                      \
            CLK_INC();                                           \
            if (fetch_tab[(o).ins]) {                            \
                (o).op.op16 |= (LOAD(reg_pc + 2) << 8);          \
                CLK_INC();                                       \
            }                                                    \
        }                                                        \
    } while (0)

#endif /* WORDS_BIGENDIAN || !ALLOW_UNALIGNED_ACCESS */

static void check_and_run_alternate_cpu(void)
{
    cpmcart_check_and_run_z80();
}

#define CHECK_AND_RUN_ALTERNATE_CPU check_and_run_alternate_cpu();

#define HAVE_Z80_REGS

#include "../mainc64cpu.c"
