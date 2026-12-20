/*
 * u64turbo.h - The turbo of the Ultimate 64 / C64 Ultimate.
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

#ifndef VICE_U64TURBO_H
#define VICE_U64TURBO_H

#include "types.h"

/* "Turbo Control" */
#define U64TURBO_OFF        0
#define U64TURBO_MANUAL     1
#define U64TURBO_REGISTERS  2   /* U64 Turbo Registers ($D031) */
#define U64TURBO_ENABLE_BIT 3   /* TurboEnable Bit ($D030, $D031) */

/* How the turbo CPU reaches a page (c64memsc.c fills the two tables) */
#define U64TURBO_PAGE_FAST  0   /* RAM, ROM: one CPU cycle */
#define U64TURBO_PAGE_BUS   1   /* a C64 bus cycle */
#define U64TURBO_PAGE_VIC   2   /* $D0xx: the turbo registers, VIC-X, the VIC-II */
#define U64TURBO_PAGE_VICM  3   /* $D1xx-$D3xx: the VIC-II's mirrors */
#define U64TURBO_PAGE_CIA   4   /* $DCxx, $DDxx */
#define U64TURBO_PAGE_FF    5   /* RAM writes to $FFxx: $FF00 is a bus cycle */
#define U64TURBO_PAGE_IO    6   /* SID, colour RAM: no bus cycle, a few CPU cycles */

extern uint8_t u64turbo_page_read[0x100];
extern uint8_t u64turbo_page_write[0x100];

/* State in force, taken by the CPU.  It changes only at a PHI2 edge. */
extern int u64turbo_engine;     /* the turbo engine runs */
extern int u64turbo_n;          /* CPU cycles in a PHI2 cycle */
extern int u64turbo_bl_on;      /* BA low holds the CPU's reads */
extern CLOCK u64turbo_iec_end;  /* one CPU cycle per PHI2 cycle before this */
extern int u64turbo_io_extra;   /* CPU cycles more for a chip register */

/* The CPU's place in the PHI2 cycle (c64cpusc.c) */
extern int u64turbo_slot;       /* CPU cycles made in this PHI2 cycle */
extern CLOCK u64turbo_cia_clk;  /* the PHI2 cycle of the last CIA access, + 1 */

/* A change waits for the PHI2 edge: the CPU calls u64turbo_edge() there */
extern int u64turbo_pending;
void u64turbo_edge(void);

int u64turbo_resources_init(void);
int u64turbo_cmdline_options_init(void);
void u64turbo_init(void);
void u64turbo_reset(void);

/* $D0xx: 1 if the turbo registers take the access */
int u64turbo_claims(uint16_t addr, int write);
uint8_t u64turbo_read(uint16_t addr);
void u64turbo_store(uint16_t addr, uint8_t value);

/* a CIA 2 write by the turbo CPU: a change on the IEC lines slows it down */
void u64turbo_cia2_store(uint16_t addr, uint8_t value);

struct snapshot_s;
int u64turbo_snapshot_write_module(struct snapshot_s *s);
int u64turbo_snapshot_read_module(struct snapshot_s *s);

#endif
