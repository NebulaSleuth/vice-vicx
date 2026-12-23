/*
 * u64turbo.c - The turbo of the Ultimate 64 / C64 Ultimate.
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

/* The settings are the Ultimate's "Turbo Settings" (Turbo Control, CPU
   Speed, Badline Timing, SuperCPU Detect) and the registers are its
   $D030, $D031, $D07A/$D07B and $D0BC, as measured on a C64 Ultimate.

   Turbo is CPU only: PHI2, the VIC-II, the CIAs, the SID and the drive
   keep their rates.  The CPU gets N cycles in a PHI2 cycle (c64cpusc.c).
   A change of speed is in force from the next PHI2 edge. */

#include "vice.h"

#include <stdio.h>

#include "alarm.h"
#include "cmdline.h"
#include "machine.h"
#include "maincpu.h"
#include "resources.h"
#include "snapshot.h"
#include "types.h"
#include "u64turbo.h"

/* the menu */
static int turbo_control = U64TURBO_OFF;
static int cpu_speed = 1;           /* MHz, a value of speed_mhz[] */
static int badline_timing = 1;
static int scpu_detect = 0;

/* the menu's "CPU Speed" on a U64-II / C64 Ultimate */
static const int speed_mhz[16] = { 1, 2, 3, 4, 6, 8, 10, 12, 14, 16, 20, 24, 32, 40, 48, 64 };
/* CPU cycles in a PHI2 cycle: the top two are one short of their names */
static const int speed_n[16] = { 1, 2, 3, 4, 6, 8, 10, 12, 14, 16, 20, 24, 32, 40, 47, 63 };

/* what the firmware writes: the enable word (bit 0 $D031 and $D07A/B,
   bit 1 $D0BC, bit 2 $D030) and the preferred speed (bits 3-0 the index,
   bit 7 badline timing on) */
static unsigned int regs_en = 0;
static unsigned int prefer = 0x80;

/* the C64's side */
static uint8_t d031 = 0;
static int d030_b0 = 0;
static CLOCK hold_end = 0;          /* 1 MHz until then, after a reset */
static uint8_t cia2_last[2];        /* bits 5-3 of the last $DD00 and $DD02 */

#define RESET_HOLD ((CLOCK)1 << 22) /* PHI2 cycles */
#define IEC_WINDOW 100              /* PHI2 cycles */

uint8_t u64turbo_page_read[0x100];
uint8_t u64turbo_page_write[0x100];

int u64turbo_engine = 0;
int u64turbo_n = 1;
int u64turbo_bl_on = 1;
CLOCK u64turbo_iec_end = 0;
int u64turbo_io_extra = 0;
int u64turbo_slot = 0;
CLOCK u64turbo_cia_clk = 0;
int u64turbo_pending = 0;

static alarm_t *turbo_alarm = NULL;

/* ------------------------------------------------------------------------- */

/* what the menu would put in $D031: bit 7 is NOT "Badline Timing" */
static uint8_t menu_value(void)
{
    return (uint8_t)((prefer ^ 0x80) & 0xff);
}

/* the speed in force */
static void turbo_apply(void)
{
    unsigned int idx;
    int bl_on;

    if (maincpu_clk < hold_end) {
        idx = 0;
        bl_on = 1;
    } else if (!(regs_en & 1)) {            /* Off, Manual */
        idx = prefer & 0x0f;
        bl_on = (prefer & 0x80) ? 1 : 0;
    } else if ((regs_en & 4) && !d030_b0) { /* TurboEnable Bit, the bit off */
        idx = 0;
        bl_on = 1;
    } else {
        idx = d031 & 0x0f;
        bl_on = (d031 & 0x80) ? 0 : 1;
    }

    u64turbo_n = speed_n[idx];
    /* An access to a SID, CIA or VIC-II register or to the colour RAM costs
       0.065 to 0.082 PHI2 cycles at the top speed (measured): four of its
       CPU cycles.  Taken as a time, so fewer cycles at lower speeds. */
    u64turbo_io_extra = (u64turbo_n + 8) / 16 - 1;
    if (u64turbo_io_extra < 0) {
        u64turbo_io_extra = 0;
    }
    u64turbo_bl_on = bl_on;
    /* $80 is 1 MHz without the badline stalls: the engine runs for it */
    u64turbo_engine = (u64turbo_n > 1 || !bl_on) ? 1 : 0;
}

static void turbo_alarm_handler(CLOCK offset, void *data)
{
    turbo_apply();
    if (maincpu_clk < hold_end) {
        alarm_set(turbo_alarm, hold_end);
    } else {
        alarm_unset(turbo_alarm);
    }
}

/* something changed: in force at the end of this PHI2 cycle.  The CPU
   takes it there (u64turbo_edge); an alarm would come between two of its
   instructions, inside the PHI2 cycle. */
static void turbo_changed(void)
{
    if (turbo_alarm == NULL) {
        turbo_apply();
        return;
    }
    if (maincpu_clk >= hold_end) {
        u64turbo_pending = 1;
    }
}

/* the PHI2 edge after a change (c64cpusc.c) */
void u64turbo_edge(void)
{
    u64turbo_pending = 0;
    u64turbo_slot = 0;
    turbo_apply();
}

/* the firmware's SPEED_UPDATE: every change in the menu */
static void turbo_update(void)
{
    unsigned int idx;

    for (idx = 0; idx < 15 && speed_mhz[idx] != cpu_speed; idx++) {
    }

    /* only x64sc has the turbo's CPU: elsewhere the settings do nothing
       and the registers are not there */
    if (turbo_control == U64TURBO_OFF || machine_class != VICE_MACHINE_C64SC) {
        regs_en = 0;
        prefer = 0x80;
    } else {
        regs_en = (turbo_control == U64TURBO_REGISTERS) ? 1
                  : (turbo_control == U64TURBO_ENABLE_BIT) ? 5 : 0;
        if (scpu_detect) {
            regs_en |= 2;
        }
        prefer = idx | (badline_timing ? 0x80 : 0);
    }
    d031 = menu_value();
    d030_b0 = 1;
    turbo_changed();
}

/* ------------------------------------------------------------------------- */

void u64turbo_init(void)
{
    turbo_alarm = alarm_new(maincpu_alarm_context, "U64Turbo", turbo_alarm_handler, NULL);
}

/* a C64 reset: the registers clear, the menu's settings stay, and the
   machine runs at 1 MHz for 2^22 PHI2 cycles whatever is set */
void u64turbo_reset(void)
{
    d031 = 0;
    d030_b0 = 0;
    cia2_last[0] = 0;
    cia2_last[1] = 0;
    u64turbo_iec_end = 0;
    u64turbo_slot = 0;
    u64turbo_cia_clk = 0;
    u64turbo_pending = 0;
    hold_end = maincpu_clk + RESET_HOLD;
    turbo_apply();
    if (turbo_alarm != NULL) {
        alarm_set(turbo_alarm, hold_end);
    }
}

/* ------------------------------------------------------------------------- */

int u64turbo_claims(uint16_t addr, int write)
{
    unsigned int ofs = addr & 0xff;

    if (regs_en == 0) {
        return 0;
    }
    switch (ofs & 0x3f) {
        case 0x30:
            return (regs_en & 4) ? 1 : 0;
        case 0x31:
            return (regs_en & 1) ? 1 : 0;
        case 0x3a:
        case 0x3b:
            /* $D07A, $D07B and their mirror at $D0FA; reads are the VIC-II's $FF */
            return (write && (ofs & 0x40) && (regs_en & 5)) ? 1 : 0;
        case 0x3c:
            return (!write && (regs_en & 2)) ? 1 : 0;
        default:
            break;
    }
    return 0;
}

uint8_t u64turbo_read(uint16_t addr)
{
    switch (addr & 0x3f) {
        case 0x30:
            return (uint8_t)(0xfe | d030_b0);
        case 0x31:
            return d031;
        case 0x3c:
            return 0x01;        /* the SuperCPU detection's answer */
        default:
            break;
    }
    return 0xff;
}

void u64turbo_store(uint16_t addr, uint8_t value)
{
    switch (addr & 0x3f) {
        case 0x30:
            if (value & 1) {
                if (!d030_b0) {
                    d030_b0 = 1;
                    d031 = menu_value();
                }
            } else {
                d030_b0 = 0;
                d031 = 0;
            }
            break;
        case 0x31:
            d031 = value;
            break;
        case 0x3a:              /* SuperCPU "normal" speed */
            d031 = 0;
            break;
        case 0x3b:              /* SuperCPU "turbo" speed */
            d031 = menu_value();
            break;
        default:
            return;
    }
    turbo_changed();
}

/* The drive samples the bus at 1 MHz.  After a change of ATN, CLK or DATA
   out the CPU gets one cycle per PHI2 cycle for a while, so the gaps
   between its bus writes are those of a 1 MHz C64. */
void u64turbo_cia2_store(uint16_t addr, uint8_t value)
{
    unsigned int reg = addr & 0x0f;

    if (reg != 0 && reg != 2) {
        return;
    }
    reg >>= 1;
    if ((value & 0x38) != cia2_last[reg]) {
        cia2_last[reg] = value & 0x38;
        u64turbo_iec_end = maincpu_clk + IEC_WINDOW;
    }
}

/* ------------------------------------------------------------------------- */

static int set_turbo_control(int val, void *param)
{
    if (val < U64TURBO_OFF || val > U64TURBO_ENABLE_BIT) {
        return -1;
    }
    turbo_control = val;
    turbo_update();
    return 0;
}

static int set_cpu_speed(int val, void *param)
{
    unsigned int idx;

    for (idx = 0; idx < 16; idx++) {
        if (speed_mhz[idx] == val) {
            cpu_speed = val;
            turbo_update();
            return 0;
        }
    }
    return -1;
}

static int set_badline_timing(int val, void *param)
{
    badline_timing = val ? 1 : 0;
    turbo_update();
    return 0;
}

static int set_scpu_detect(int val, void *param)
{
    scpu_detect = val ? 1 : 0;
    turbo_update();
    return 0;
}

static const resource_int_t resources_int[] = {
    { "U64TurboControl", U64TURBO_OFF, RES_EVENT_SAME, NULL,
      &turbo_control, set_turbo_control, NULL },
    { "U64CPUSpeed", 1, RES_EVENT_SAME, NULL,
      &cpu_speed, set_cpu_speed, NULL },
    { "U64BadlineTiming", 1, RES_EVENT_SAME, NULL,
      &badline_timing, set_badline_timing, NULL },
    { "U64SCPUDetect", 0, RES_EVENT_SAME, NULL,
      &scpu_detect, set_scpu_detect, NULL },
    RESOURCE_INT_LIST_END
};

int u64turbo_resources_init(void)
{
    return resources_register_int(resources_int);
}

static const cmdline_option_t cmdline_options[] =
{
    { "-u64turbo", SET_RESOURCE, CMDLINE_ATTRIB_NEED_ARGS,
      NULL, NULL, "U64TurboControl", NULL,
      "<Mode>", "Ultimate turbo control (0 = off, 1 = manual, 2 = U64 turbo registers, 3 = TurboEnable bit)" },
    { "-u64speed", SET_RESOURCE, CMDLINE_ATTRIB_NEED_ARGS,
      NULL, NULL, "U64CPUSpeed", NULL,
      "<MHz>", "Ultimate turbo CPU speed (1, 2, 3, 4, 6, 8, 10, 12, 14, 16, 20, 24, 32, 40, 48, 64)" },
    { "-u64badlines", SET_RESOURCE, CMDLINE_ATTRIB_NONE,
      NULL, NULL, "U64BadlineTiming", (resource_value_t)1,
      NULL, "Ultimate turbo: the CPU waits on badlines" },
    { "+u64badlines", SET_RESOURCE, CMDLINE_ATTRIB_NONE,
      NULL, NULL, "U64BadlineTiming", (resource_value_t)0,
      NULL, "Ultimate turbo: the CPU does not wait on badlines" },
    { "-u64scpu", SET_RESOURCE, CMDLINE_ATTRIB_NONE,
      NULL, NULL, "U64SCPUDetect", (resource_value_t)1,
      NULL, "Ultimate turbo: answer the SuperCPU detection at $D0BC" },
    { "+u64scpu", SET_RESOURCE, CMDLINE_ATTRIB_NONE,
      NULL, NULL, "U64SCPUDetect", (resource_value_t)0,
      NULL, "Ultimate turbo: no SuperCPU detection" },
    CMDLINE_LIST_END
};

int u64turbo_cmdline_options_init(void)
{
    return cmdline_register_options(cmdline_options);
}

/* ------------------------------------------------------------------------- */

/* U64TURBO snapshot module format:

   type  | name      | description
   -------------------------------
   BYTE  | control   | Turbo Control
   BYTE  | speed     | CPU Speed in MHz
   BYTE  | badlines  | Badline Timing
   BYTE  | scpu      | SuperCPU Detect
   BYTE  | regs_en   | the enable word
   BYTE  | prefer    | the preferred speed
   BYTE  | d031      | $D031
   BYTE  | d030      | $D030 bit 0
   BYTE  | dd00      | bits 5-3 of the last $DD00 write in turbo
   BYTE  | dd02      | bits 5-3 of the last $DD02 write in turbo
   BYTE  | slot      | CPU cycles made in the PHI2 cycle
   BYTE  | cia       | a CIA register was accessed in the PHI2 cycle
   CLOCK | hold      | PHI2 cycles left of the hold after a reset
   CLOCK | iec       | PHI2 cycles left of the IEC window
 */

static const char snap_module_name[] = "U64TURBO";
#define SNAP_MAJOR 1
#define SNAP_MINOR 0

int u64turbo_snapshot_write_module(snapshot_t *s)
{
    snapshot_module_t *m;
    CLOCK hold = (maincpu_clk < hold_end) ? hold_end - maincpu_clk : 0;
    CLOCK iec = (maincpu_clk < u64turbo_iec_end) ? u64turbo_iec_end - maincpu_clk : 0;

    m = snapshot_module_create(s, snap_module_name, SNAP_MAJOR, SNAP_MINOR);
    if (m == NULL) {
        return -1;
    }

    if (SMW_B(m, (uint8_t)turbo_control) < 0
        || SMW_B(m, (uint8_t)cpu_speed) < 0
        || SMW_B(m, (uint8_t)badline_timing) < 0
        || SMW_B(m, (uint8_t)scpu_detect) < 0
        || SMW_B(m, (uint8_t)regs_en) < 0
        || SMW_B(m, (uint8_t)prefer) < 0
        || SMW_B(m, d031) < 0
        || SMW_B(m, (uint8_t)d030_b0) < 0
        || SMW_B(m, cia2_last[0]) < 0
        || SMW_B(m, cia2_last[1]) < 0
        || SMW_B(m, (uint8_t)u64turbo_slot) < 0
        || SMW_B(m, (uint8_t)(u64turbo_cia_clk == maincpu_clk + 1)) < 0
        || SMW_CLOCK(m, hold) < 0
        || SMW_CLOCK(m, iec) < 0) {
        snapshot_module_close(m);
        return -1;
    }
    return snapshot_module_close(m);
}

int u64turbo_snapshot_read_module(snapshot_t *s)
{
    uint8_t major_version, minor_version;
    snapshot_module_t *m;
    int en, pref, cia;
    unsigned int en_idx;
    CLOCK hold, iec;

    m = snapshot_module_open(s, snap_module_name, &major_version, &minor_version);
    if (m == NULL) {
        /* a snapshot from before the turbo: the settings stay.  The clocks
           kept here are this session's, and the CPU's clock is the
           snapshot's now, so what hangs on them starts again: no hold, no
           IEC window, and the registers as a reset leaves them, since the
           snapshot's program never wrote them. */
        hold_end = 0;
        u64turbo_iec_end = 0;
        u64turbo_cia_clk = 0;
        u64turbo_slot = 0;
        u64turbo_pending = 0;
        cia2_last[0] = 0;
        cia2_last[1] = 0;
        d031 = 0;
        d030_b0 = 0;
        turbo_apply();
        if (turbo_alarm != NULL) {
            alarm_unset(turbo_alarm);
        }
        return 0;
    }

    if (snapshot_version_is_bigger(major_version, minor_version, SNAP_MAJOR, SNAP_MINOR)) {
        snapshot_set_error(SNAPSHOT_MODULE_HIGHER_VERSION);
        goto fail;
    }

    if (SMR_B_INT(m, &turbo_control) < 0
        || SMR_B_INT(m, &cpu_speed) < 0
        || SMR_B_INT(m, &badline_timing) < 0
        || SMR_B_INT(m, &scpu_detect) < 0
        || SMR_B_INT(m, &en) < 0
        || SMR_B_INT(m, &pref) < 0
        || SMR_B(m, &d031) < 0
        || SMR_B_INT(m, &d030_b0) < 0
        || SMR_B(m, &cia2_last[0]) < 0
        || SMR_B(m, &cia2_last[1]) < 0
        || SMR_B_INT(m, &u64turbo_slot) < 0
        || SMR_B_INT(m, &cia) < 0
        || SMR_CLOCK(m, &hold) < 0
        || SMR_CLOCK(m, &iec) < 0) {
        goto fail;
    }
    snapshot_module_close(m);

    /* a file can hold anything: keep the settings in their ranges */
    if (turbo_control < U64TURBO_OFF || turbo_control > U64TURBO_ENABLE_BIT) {
        turbo_control = U64TURBO_OFF;
    }
    for (en_idx = 0; en_idx < 16 && speed_mhz[en_idx] != cpu_speed; en_idx++) {
    }
    if (en_idx == 16) {
        cpu_speed = 1;
    }
    badline_timing = badline_timing ? 1 : 0;
    scpu_detect = scpu_detect ? 1 : 0;
    d030_b0 = d030_b0 ? 1 : 0;
    u64turbo_pending = 0;

    regs_en = (unsigned int)en & 7;
    prefer = (unsigned int)pref & 0x8f;
    hold_end = maincpu_clk + hold;
    u64turbo_iec_end = maincpu_clk + iec;
    u64turbo_cia_clk = cia ? maincpu_clk + 1 : 0;

    turbo_apply();
    if (u64turbo_slot >= u64turbo_n) {
        u64turbo_slot = 0;
    }
    if (turbo_alarm != NULL) {
        if (hold) {
            alarm_set(turbo_alarm, hold_end);
        } else {
            alarm_unset(turbo_alarm);
        }
    }
    return 0;

fail:
    snapshot_module_close(m);
    return -1;
}
