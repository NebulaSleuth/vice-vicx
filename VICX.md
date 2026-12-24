# VICE fork for VIC-X

Branch `vicx`, started from the VICE `3.10.0` tag of
https://github.com/VICE-Team/svn-mirror. It is the reference model for the
VIC-X graphics and memory extension; the spec, the ca65 include and the
conformance tests live in the VIC-X repository, whose tests expect this
fork checked out next to it as `vice-vicx` (or `VICX_X64SC` set to the
headless `x64sc.exe`).

All VIC-X work is on the `vicx` branch; `main` follows upstream unchanged.

## Building

MSYS2 UCRT64 with VICE's usual build dependencies. From an MSYS2 UCRT64
shell in the checkout:

    ./vicx-build.sh headless
    ./vicx-build.sh gtk

or from cmd.exe, with the checkout's path in MSYS2 form (`D:\src\vice-vicx`
is `/d/src/vice-vicx`):

    set MSYSTEM=UCRT64
    set CHERE_INVOKING=1
    C:\msys64\usr\bin\bash.exe -lc "/path/to/vice-vicx/vicx-build.sh headless"
    C:\msys64\usr\bin\bash.exe -lc "/path/to/vice-vicx/vicx-build.sh gtk"

Outputs: `vice/build-headless/src/x64sc.exe` (used by the tests) and
`vice/build-ucrt64/src/x64sc.exe` (GTK3). Pass `configure` as the second
argument after changing a `Makefile.am`. Only x64sc is built. `makeinfo`
(texinfo) is stubbed if it is not installed, since the docs are not built.

## Using VIC-X

`-vicx` enables VIC-X (resource `VICXEnable`); it is off by default, and
`+vicx` turns it off. Off means stock behaviour: every access goes straight
to the VIC-II. Enabled, VIC-X still starts locked and only answers at
`$D040-$D06F` after the unlock sequence.

`-vicxbasic <file>` (resource `VICXBasicImage`) installs VIC-X BASIC from
its host image, `basic/build/vxbasic.bin` in the VIC-X repository, after
every machine reset (not after `SYS 64738`, which is software). The image
is a load address, `$9800`, then 14,080 bytes up to `$CEFF`. Once BASIC's
cold start has copied its vectors to `$0300-$030B`, VICE writes the image to
RAM (under the ROMs too) and copies the 12 bytes at `$C000`, the wedge's own
vector block, to `$0300`. The wedge lowers BASIC's top of memory to `$9800`
itself, before the first typed line runs. Setting the option while running
installs at once, if BASIC's vectors are still the stock ones.

### The feature set: v2.1 by default, v3 by switch

The model is VIC-X v2.1 as it starts: VERSION `$02`, of the CAP_FEAT2
features the maths unit (X6) and the no-badlines bit (X8), and the frame
latch (CAP_FEAT bit 5, CTRL bit 6), so CAP_FEAT reads `$BF`, CAP_FEAT2
`$A0` and CAP_BLIT `$DF`, the same as the MiSTer and Commodore 64 Ultimate
cores of v2.1. The v3 features are in the model too, experimental and
switched off:

- `+vicxframelatch` (resource `VICXFrameLatch`, default on;
  `-vicxframelatch` turns it on) takes the frame latch away, for VIC-X
  v2.0 as on its cores: CAP_FEAT reads `$9F` and CTRL bit 6 reads 0 and
  does nothing. With the bit set the layers use a copy of both layer
  setups made at the start of the frame and when the bit is set
  (VIC-X's `notes/v2.md`, "v2.1: the frame latch").

- `-vicxfeat2 <value>` (resource `VICXFeat2`, 0-255, default 160 = `$A0`)
  sets what CAP_FEAT2 reports and with it what the model has: bit 0 hires
  layers (X1), 1 2-bit bitmaps (X2), 2 text layers (X3), 3 opaque colour 0
  (X4), 4 the pixel blitter (X5, and CAP_BLIT bit 5 with it), 5 the maths
  unit (X6), 6 port offsets (X7), 7 no badlines (X8). `-vicxfeat2 255`
  switches everything on. A feature that is off behaves as in a build
  without it: its registers read `$FF` and ignore writes, and its layer
  mode and CTRL bits do nothing.
- `-vicxkawari` (resource `VICXKawari`, default off; `+vicxkawari` turns it
  off) adds the Kawari front-end, CAP_FEAT bit 6 (VIC-X's
  `notes/v3-plan.md` section 8): "VIC2" at `$D03F` unlocks VIC-II Kawari's
  registers at `$D02F-$D03F`, and its ports, maths, overlay, palette, modes,
  DMA and blitter run on the VIC-X engine. It is never unlocked together
  with VIC-X. It needs port offsets (feature bit 6) and stays off without
  them. Kawari's own tests, 80-column driver and demos run through
  `tests/run-kawari.py` in the VIC-X repository.

With hires layers (bit 0) switched on the canvas has two pixels per C64
pixel while VIC-X is enabled, so screenshots are twice as wide; without
them it is the stock canvas. The width is best chosen before x64sc starts (the
command line or vice.ini): the GTK3 build crashes when the canvas changes
width while it runs, which happens when `VICXFeat2`'s bit 0 or `VICXEnable`
is changed from the monitor with hires layers on, or when a snapshot taken
with hires layers is loaded into an x64sc started without them (start it
with `-vicxfeat2 255` first). The headless build has no such limit. A
snapshot keeps the feature set it was taken
with and sets it when it is loaded. A snapshot of the v2 line from before
the switches loads with every feature on, as that line then had them; one
of v1 leaves the set as it is. A snapshot from before v2.1 (module 0.7),
v1's included, loads with the frame latch off, as its build had it; the
setting then stays off until changed.

## The Ultimate's turbo and REU preload

x64sc also has the turbo of the Ultimate 64 / C64 Ultimate and its "REU
Preload", with or without VIC-X. The behaviour is the one measured on a C64
Ultimate (TRX64-Ultimate `docs/specs/T29-turbo.md`, section 12).

| Option | Resource | The Ultimate's menu |
|--------|----------|---------------------|
| `-u64turbo <0-3>` | `U64TurboControl` | Turbo Control: off, manual, U64 turbo registers, TurboEnable bit |
| `-u64speed <MHz>` | `U64CPUSpeed` | CPU Speed: 1, 2, 3, 4, 6, 8, 10, 12, 14, 16, 20, 24, 32, 40, 48, 64 |
| `-u64badlines`, `+u64badlines` | `U64BadlineTiming` | Badline Timing on (default), off |
| `-u64scpu`, `+u64scpu` | `U64SCPUDetect` | SuperCPU Detect (D0BC) on, off (default) |
| `-reupreload <file>` | `REUPreload` | REU Preload Image: a file of any length, loaded when the REU is installed and at power-on, not written back |
| `-reupreloadoffset <KiB>` | `REUPreloadOffset` | REU Preload Offset |

In the GTK3 build the turbo settings are under Machine, "Ultimate turbo".

- **Registers:** `$D031` (speed index, bit 7 = no badline stalls), `$D030`
  bit 0 (TurboEnable), `$D07A`/`$D07B` (SuperCPU normal/turbo) and `$D0BC`
  (SuperCPU detection), with their mirrors in `$D0xx`. Each is there only
  in the modes that enable it. While Kawari is unlocked, `$D030`-`$D03F`
  are Kawari's.
- **Reset:** the registers clear and the machine runs at 1 MHz for 2^22
  PHI2 cycles (4.26 s PAL), whatever is set.
- **Speed:** the CPU makes N cycles in a PHI2 cycle (47 and 63 for the
  menu's 48 and 64 MHz). PHI2, the VIC-II, the CIAs, the SID and the drive
  keep their rates. A change is in force from the next PHI2 edge.
- **One CPU cycle:** RAM, ROM, `$00/$01`, the turbo registers, VIC-II
  writes, reads of `$D011`/`$D012`. A write to a VIC-II colour register is
  in force from the pixel in which its CPU cycle ends, so a program can
  change a colour several times in eight pixels.
- **No bus cycle, a few CPU cycles:** the other VIC-II reads, the SID, the
  colour RAM and the CIAs cost four CPU cycles at the top speed (0.065 PHI2
  cycles, measured), fewer below. A CIA takes one access per PHI2 cycle.
- **A bus cycle:** I/O 1 and 2 (REU and UCI registers), cartridge ROM,
  the CIAs' interrupt registers, `$D01E`/`$D01F`, a write to `$FF00`,
  VIC-X's and Kawari's registers and the XRAM windows. It takes the rest
  of the PHI2 cycle if the CPU comes to it in the cycle's first three
  eighths, else the next cycle, and waits for BA.
- **Badline timing off:** BA low does not hold the CPU's fast reads.
  `$D031 = $80` is 1 MHz without the stalls.
- **REU DMA:** the REU owns the bus, one byte per PHI2 cycle.
- **Disk:** after a change of ATN, CLK or DATA out at `$DD00` the CPU gets
  one cycle per PHI2 cycle for 100 cycles, so the KERNAL's serial code
  works with true drive emulation at every speed.

Not as on the board:

- The cost of a chip register access is measured at the top speed only;
  the lower speeds scale it as a time.
- The XRAM windows work in turbo, as bus cycles. On the TRX64U port today
  an access to a window in turbo goes to the C64's RAM under it.
- The IEC slow-down is this model's own; the board's mechanism is known
  only by its result (`LOAD` works at every speed).
- The CIA ports' reads do not wait for PHI2's rising edge.
- The monitor counts PHI2 cycles; it does not show the CPU's cycles.

Limits:

- With the +60K or +256K memory hacks the turbo registers are not there
  (those hacks take `$D000` themselves, as they do for VIC-X); the manual
  mode works.
- The turbo is x64sc's. In x64 the settings do nothing and the registers
  are not there.
- A snapshot keeps the colour register writes of the PHI2 cycle it is
  taken in, but not their pixels: after a load they are in force from that
  cycle's first pixel. A snapshot from before the turbo loads with the
  registers as a reset leaves them and without the hold.
- With an REU image that is written back (`-reuimagerw`), the image is
  saved as the REU's memory is, a preloaded file's bytes among it. The
  preload file itself is never written.

## Where the code is

| File | Change |
|------|--------|
| `src/vicx/vicx.c`, `vicx.h` | the VIC-X block: unlock, registers, ports, VRAM, register space, palette, layers, sprite engine, IRQ, snapshot module `VICX` |
| `src/c64/c64.c` | `$D000-$D0FF` I/O device passes the full offset to VIC-X (mask `$ff`); `$D100-$D3FF` mirror writes cancel a partial unlock |
| `src/c64/c64-snapshot.c` | writes/reads the `VICX` module (only written while VIC-X is enabled) |
| `src/viciisc/vicii.c` | `vicii_reset()` resets and locks VIC-X, and arms the VIC-X BASIC install |
| `src/viciisc/vicii-irq.c` | registers VIC-X as its own source on the CPU's IRQ line, and hands it `vicii_steal_cycles` for DMA |
| `src/c64/c64memsc.c` | XRAM windows: patched copies of the memory tables while a window is on; `mem_mmu_translate` keeps cached opcode ranges out of windows |
| `src/c64/cart/reu.c`, `reu.h` | `reu_get_ram()`: XRAM is the REU's memory |
| `src/viciisc/vicii-cycle.c` | start of frame: FRAME counter and canvas palette update; start of line: VIC-X latches CTRL and the layer setup |
| `src/viciisc/vicii-draw-cycle.c` (`vicx_hidegfx`) | VIC-II graphics drawn as `$D021` background on lines where X8 or a Kawari hires mode hides them |
| `src/viciisc/vicii-draw-cycle.c`, `viciitypes.h` | `vicii.xbgbuf[]`: where each line-buffer pixel came from (foreground, `$D021`, border) |
| `src/viciisc/vicii.c` (`vicii_raster_draw_handler`) | mixes the layers into the finished line before it is drawn |
| `src/viciisc/vicii-resources.c`, `vicii-cmdline-options.c` | register the resource and options |
| `src/video/video-color.c`, `src/video.h` | `video_color_set_palette_override()`: show exact RGB values (16 or 256 entries) instead of the configured palette; chroma is scaled down where the CRT renderer would overflow |
| `src/c64/u64turbo.c`, `u64turbo.h` | the Ultimate's turbo: settings, registers, the speed in force, snapshot module `U64TURBO` |
| `src/c64/c64cpusc.c`, `src/mainc64cpu.c` | the turbo CPU: N cycles in a PHI2 cycle, fast accesses and bus cycles, BA with badline timing off (hooks before every CPU access) |
| `src/c64/c64memsc.c` (`mem_u64turbo_pages`) | how the turbo CPU reaches each page in the current memory configuration |
| `src/viciisc/vicii-mem.c`, `vicii-draw-cycle.c` | colour register writes with a pixel position inside the cycle |
| `src/c64/cart/reu.c` (`reu_preload`) | REU Preload with an offset |
| `src/arch/gtk3/widgets/settings_u64turbo.c` | the settings page |
| build files | `src/vicx/Makefile.am`, `configure.ac`, `src/Makefile.am` (linked into x64sc, xscpu64, x64) |

## Colour path

The VIC-II writes one 8-bit colour index per pixel into a line buffer
(`vicii.dbuf`, display-window pixel 0 at index 136). The draw code also records
where each pixel came from (`vicii.xbgbuf`: foreground, `$D021` background or
`$D020` border). At the end of each line VIC-X draws the enabled layers and
mixes them into that buffer as VIC-X palette indices, front to back by the
order register; a VIC-II pixel is transparent only where it came from `$D021`
and CTRL bit 4 is set, the border always wins, and where every source is
transparent the `$D021` pixel stays. While the remap or a layer is on, the canvas palette is a VIC-X one: 16
entries for the remap alone, 256 with a layer; entries 0-15 are the stock
colours unless the remap is on.

## Limitations

- Kawari front-end: DMA that touches C64 RAM holds the CPU, as VIC-X DMA
  does, where a Kawari uses idle VIC-II cycles, so cycle-timed Kawari code
  (krps) sees different timing. `$D011/$D016` scroll in hires modes, hires
  pixels in sprite-background collisions and the undocumented mode 001 are
  not modelled. A Kawari operation waiting behind another is not kept in
  snapshots.
- Kawari front-end, a third start: a `$D03B` start while one operation
  already waits ends the running one at once (`kw_dma`: `alarm_unset`,
  `dma_finish`), so the waiting one runs and the new one waits. The
  hardware holds the CPU instead until the engine takes the waiting one.
  Neither loses an operation, but here the running one is completed at
  once instead of over its normal time. The end of an operation leaves the
  IDX bytes the CPU wrote while it ran (`kw.idx_written`), as the hardware
  does.

- The canvas palette is rebuilt once per frame, so a palette change in the
  middle of a frame shows from the next frame. A true per-pixel 24-bit path
  would need changes in every VICE renderer.
- With the remap off, layer pixels that use palette entries 0-15 show the
  stock VIC-II colours instead of VIC-X entries 0-15 (they are equal after a
  reset). The 8-bit line buffer has no room for both sets.
- VRAM is read when the line is mixed, at its end, so VRAM writes during a
  line show on the whole line rather than from the pixel being drawn.
- With the CRT emulation renderer, very saturated colours are desaturated a
  little to keep its tables in range; screenshots show exact RGB.
- The sprite engine is evaluated when the line is mixed, at its end, like
  the layers. The sprite table is latched at the start of each frame, but a
  snapshot does not keep the latched copy: after loading, the engine shows
  the current table until the next frame. Collisions found in a partly
  emulated frame before a snapshot are lost.
- The wide window's edges stop at what VICE shows in its current border
  mode (normal: 32 pixels left and right; PAL 35 lines top and 37 bottom).
  On NTSC, VICE shows the first lines of the next frame below the bottom
  border; the window stops at the last raster line instead.
- DMA moves its data at once. A background transfer then keeps DMA_CMD busy
  for one cycle per 8 bytes; a transfer touching C64 RAM halts the CPU one
  cycle per byte (and while the VIC-II holds the bus), like the REU.
- Of the optional blitter operations, CAP_BLIT ($D05B) reports what this
  model has all of them ($DF, and $FF with the v3 pixel blitter, bit 5): expand and masked expand, remap, scaled
  copy, the direction bits, lists in VRAM and the scaled copy's start
  fractions (bit 6: +28 Y, +29 X in 256ths; source row (Y fraction + r *
  Y step) >> 8 and byte (X fraction + x * X step) >> 8, r and x counted
  before mirror or backwards), and with bit 7 the DMA fault bit (IRQ_STAT
  and IRQ_EN bit 3: a start while busy, a list of 4096 entries without an
  end) and protected lists (DMA_CMD bit 3 with bit 2: an entry whose
  destination space is not 1 ends the list, with the fault bit). Strides are signed. A list
  counts 32 bytes more per descriptor for the busy time.
  An expand counts its destination bytes for the busy time.
  A remap reads its table as it starts and counts 256 bytes more.
- With monitor watchpoints on, the windows still work, but accesses through
  them are not watched.
- Only x64sc gets the windows and the DMA cycle stealing; x64 and xscpu64
  link the VIC-X code but do not hook it into their memory map.
