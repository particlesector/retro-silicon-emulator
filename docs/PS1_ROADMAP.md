# PlayStation roadmap

The first release goal is smooth native PlayStation gameplay on Windows x64 with
accurate graphics, clean stereo and persistent memory cards. The three initial
acceptance titles are the North American CHDs of Spyro the Dragon, Oddworld:
Abe's Oddysee (Rev 2) and Resident Evil: Director's Cut. Enhanced rendering
follows native gameplay. Linux validation is deferred. GBA Level 2 remains on
hold with M27–M30 reserved for that work.

Keep the CPU, geometry engine (GTE), GPU, sound processor (SPU) and other device
models reusable. The PS1 machine owns the memory map, clocks, DMA arbitration
and interrupt routing. Use the existing session boundary for headless stepping,
frame capture, timed input and PCM. Keep host file access and SDL/Vulkan outside
the chip models. Start with a CPU interpreter and native software renderer.
Profile representative scenes before deciding whether to build a recompiler.
[Architecture](ARCHITECTURE.md) · [PS1 hardware reference](https://psx-spx.consoledev.net/)

## Windows acceptance

- Configure, build and run affected CTest suites in Windows x64 Debug and
  Release. Run a desktop-disabled build for headless gates. Exercise the
  extracted Windows Release package for desktop gates and run existing NES and
  GBA regressions.
- Record the build, Windows version, CPU, GPU and driver, audio device, controller
  and reproduction steps. Record media revisions and hashes with private test
  results. Keep retail discs, BIOS files and personal saves outside the repo and
  CI. Use authored fixtures and suitable published tests for automated checks.
- Freeze the checkpoints and expected observations before each acceptance run.
  Compare repeat runs of the same build for determinism. Use documented hardware
  behavior and an established emulator for independent comparison. Investigate
  discrepancies in timing, frames or audio before closing a gate.

## PS1-1 · CPU and headless machine

- [x] Pass MIPS instruction and exception tests covering load and branch delay
  slots, unaligned access, COP0 and interrupt delivery.
- [x] Run an authored program on the PS1 memory map. Verify reset entry,
  RAM and scratchpad access, timer interrupts, and DMA completion and ordering
  against expected traces. Match the traces under different step sizes.

Start with small authored programs and explicit expected observations. Run the
CPU cases on a test bus and the reset, interrupt and DMA cases through the
headless machine. The reset fixture uses a project-authored ROM image.

| Fixture | Expected observation |
| --- | --- |
| Load delay | Initialize a register to one value and load a different word into it. The instruction immediately after the load reads the old value, and the following instruction reads the loaded word. |
| Taken branch | The delay-slot instruction writes its marker, the sequential instruction after the slot is skipped, and the target writes its marker. |
| Exception in a branch delay slot | A misaligned word load records the faulting address in BadVAddr, reports a load address error, sets Cause.BD, and records the branch address in EPC. The load does not update its destination. |
| Unaligned word load | An LWL/LWR pair loads bytes `11 22 33 44` starting at an unaligned address and produces `0x44332211` on the little-endian CPU after the load delay. |
| Bus and reset | The first fetch is at `0xBFC00000`. The reset program stores distinct markers in main RAM and scratchpad, then reads the RAM marker back through a second mapped address. |
| Timer interrupt | A configured timer reaches its target while masked, then the pending event is delivered when the interrupt masks permit it. The fixture acknowledges the source and returns to the interrupted program. |
| DMA ordering | Ordering-table clear writes descending RAM links ending in `0x00FFFFFF`. Verify write order, channel completion and interrupt delivery with a single tick budget and with the same budget split across calls. |

The headless entry point is `rse::ps1::Machine`. It takes a 512 KiB reset ROM
image and exposes bounded stepping, CPU state, RAM and scratchpad. The authored
ROM fixtures run without user media and are exercised by `r3000a-pipeline` and
`ps1-headless-machine` in CTest.

Windows x64 headless Debug and Release each passed 35/35 tests with MSVC
19.44.35228 and Windows SDK 10.0.26100.0, including the NES and GBA regressions.
Both PS1 fixtures also passed a Release build with `/W4 /WX`. The machine fixtures
verified timer acknowledgement and exception return, DMA delivery to COP0,
ordered OTC writes, and DMA error handling, retry and reset.

PS1-1 clocks one CPU step or OTC word per board tick, with the system-clock timers
advancing during DMA. The tests establish ordering at those boundaries.
CPU wait states, cache behavior, debug breakpoints and overlapping CPU/DMA
access remain outside this timing model. GPU-derived timer inputs and DMA
channels for external devices depend on those device models. Retail BIOS boot
first enters acceptance in PS1-2. [PS1 CPU](https://psx-spx.consoledev.net/dev/ps1/cpu/cpuspecifications/) ·
[Memory map](https://psx-spx.consoledev.net/memorymap/) ·
[Timers](https://psx-spx.consoledev.net/timers/) ·
[DMA](https://psx-spx.consoledev.net/dmachannels/)

## PS1-2 · Native GPU, BIOS and digital pad

- [x] Verify GTE arithmetic and flags, GPU command and DMA ordering, VRAM
  transfers and readback, texture lookup, blending, dithering and display
  timing with headless fixtures and reference results.
- [x] Cold boot a verified external BIOS to its menu with no disc. Navigate
  with a digital pad and reproduce the captured frames and interrupt order
  across repeated runs. Modern display output is covered by PS1-5.

Windows x64 headless Debug and Release passed 36/36 CTest tests with MSVC
19.44.35228 and Windows SDK 10.0.26100.0. The three PS1 test targets also passed
in a Release build compiled with `/W4 /WX`. Fixtures check GTE projection,
saturation and FIFO behavior, raster coverage and texture rules, timed NTSC
and PAL blanking, and GPU DMA packet order and readback. The board fixtures
also exercise instruction cache invalidation and retain the PS1-1 regressions.
[GTE reference](https://psx-spx.consoledev.net/geometrytransformationenginegte/) ·
[GPU reference](https://psx-spx.consoledev.net/graphicsprocessingunitgpu/) ·
[Controller protocol](https://psx-spx.consoledev.net/controllersandmemorycards/)

The external BIOS was the North American SCPH-7001 v4.1 (`ps-41a`), SHA-1
`14df4f6c1e367ce097c11deae21566b4fe5647a9`. Each checkpoint was reproduced
from cold reset twice. The runs produced byte-identical 640×478 PPM captures
and identical interrupt-transition counts and digests. The interrupt digest
covers each change to the interrupt status register with its board tick.
[BIOS hash reference](https://github.com/libretro/libretro-database/blob/master/dat/System.dat)

| Checkpoint | Capture tick | Digital pad pulse | Interrupt transitions | Interrupt digest | RGB digest |
| --- | ---: | --- | ---: | --- | --- |
| Main Menu, Memory Card selected | 220,000,000 | None | 2,430 | `d773bab9beac3ef8` | `63a7877ffdcf860a` |
| Main Menu, CD Player selected | 232,000,000 | Down | 2,640 | `7e05d3281e5578b7` | `c7a91fcd8d4a8661` |
| Memory Card screen with both slots empty | 385,000,000 | Cross | 5,284 | `c6aaf924ae7b1852` | `6d4c9c64ed6e9e4d` |

For the input checkpoints, press at tick 220,000,000 and release at tick
223,000,000. Run the Windows Release test executable with an external BIOS
path and a private PPM output path. Omit the three pulse arguments for the
no-input checkpoint. The mask is hexadecimal (`40` for Down, `4000` for Cross).

```powershell
& $runner --bios $firmware 385000000 $capture 220000000 223000000 4000
```

The renderer executes complete packets in order and snapshots visible VRAM.
Cycle-level GPU FIFO and raster timing, GTE execution latency, and exact
interlaced presentation remain outside the verified model. The empty drive
and SPU register and RAM interfaces support BIOS initialization. Disc
streaming, audio synthesis, memory card persistence and SDL/Vulkan
presentation have their own later acceptance gates.

## PS1-3 · Disc boot and movie decoding

- [x] Read a synthetic disc fixture through the disc interface and exercise CHD
  track and sector handling, CD-ROM command responses, seek/read timing, DMA
  and interrupts. Verify MDEC output from authored inputs.
- [x] Cold boot each target CHD through a region-matched retail BIOS to a
  recorded title or menu checkpoint with the expected picture. Verify BIOS
  and disc identity first. The verified North American SCPH-7001 v4.1 dump is
  available for these runs. Audio and sustained gameplay close in later gates.

For direct CHD support, configure Windows with `-DRSE_BUILD_PS1_CHD=ON` and
build the Release target `rse-ps1`. This optional build fetches the pinned
libchdr source, or can use a checkout of that revision through
`FETCHCONTENT_SOURCE_DIR_LIBCHDR`. The runner reports the disc region, track
indices, and boot executable from the disc's `SYSTEM.CNF`. Firmware and game
media are supplied as external paths.
[libchdr](https://github.com/rtissera/libchdr/tree/72db197125ab29f1ef3bec4066884ec0e10851c8)

```powershell
& $runner --inspect $chd
& $runner --bios $firmware --disc $chd --ticks 1750000000 --capture 1750000000 $capture --trace
```

The authored CHD fixture covers padded tracks, a stored pregap, a virtual
postgap, and leadout. Its reset ROM checks the CD read interrupt, DMA3 byte
order, and DMA completion. Separate fixtures check CD seek and sequential
sector timing, MDEC monochrome and RGB24 reference outputs, and DMA0/DMA1
through the board. [CD drive reference](https://psx-spx.consoledev.net/cdromdrive/) ·
[MDEC reference](https://psx-spx.consoledev.net/macroblockdecodermdec/)

Clean Windows x64 headless Debug and Release builds with CHD support enabled
each passed 37/37 CTest tests with MSVC 19.44.35228 and Windows SDK
10.0.26100.0. The build with CHD support disabled passed 36/36 in Release.
All four PS1 fixtures passed a Release build with `/W4 /WX`. The PS1-2
no-disc Memory Card capture and interrupt digest still match.

The North American region stamp and boot executable were verified from each
CHD. Each run used the SCPH-7001 v4.1 BIOS recorded in PS1-2. The Windows
Release runs reproduced the intro and title captures byte for byte on two
independent cold boots.

| Disc | Boot ID | Inspected intro checkpoint | Title checkpoint | Title RGB digest |
| --- | --- | --- | --- | --- |
| Spyro the Dragon | SCUS-94228 | Insomniac sequence at tick 900,000,000 | Press Start at tick 1,750,000,000 | `22f037cd30d31f0b` |
| Oddworld: Abe's Oddysee (Rev 2) | SLUS-00190 | Oddworld Inhabitants movie at tick 900,000,000 | Abe's Oddysee title artwork at tick 1,750,000,000 | `8bb34a174fdf05bb` |
| Resident Evil: Director's Cut | SLUS-00551 | Hallway movie at tick 700,000,000 | Press Any Button at tick 1,150,000,000 | `758f86dd9bc2e21b` |

Oddworld also reproduced its GameSpeak / Begin / Load / Options menu at tick
1,940,000,000 with RGB digest `813cfb0f0390c6c3`. Use
`--pulse 1820000000 1830000000 8` to press Start before this capture.

The SHA-256 values identify the exact CHD containers used in the runs.

| Boot ID | CHD SHA-256 |
| --- | --- |
| SCUS-94228 | `8fe0a6e735ee399a8251f2173cf61c6e20fa565611b934fa3d90788beab9d6cb` |
| SLUS-00190 | `bf4195572021b74383c51954c16490cc925c8ea07596675f84c992677421ec1f` |
| SLUS-00551 | `2998367cc614db21caa3387e51213d4da5c930f106692a6caa697a8dc24e1b59` |

The drive models deterministic seek delays and the 75/150 sectors-per-second
delivery cadence. MDEC uses the supplied quantization and scale tables and
bounded input and output buffers. Exact seek mechanics, FIFO overrun timing,
and bit-exact MDEC color rounding remain outside the verified model. The
retail result covers the visible boot and intro sequence. Audio synthesis,
cutscene audio sync and sustained play have later acceptance gates.

## PS1-4 · Stereo, analog controls and memory cards

- [x] Verify deterministic 44.1 kHz stereo PCM for SPU voices, pitch,
  envelopes, interpolation, reverb and DMA interrupts. Exercise XA and CD-DA
  playback and verify video/audio alignment with a timed movie fixture.
- [x] Verify digital and DualShock analog input through the emulated serial
  interface. Exercise memory-card reads, writes and checksums. Reopen a card
  written by a previous process and verify its data. Confirm a failed host
  write preserves the last valid card.

The Windows headless CLI writes stereo PCM with `--wav PATH` and attaches a
128 KiB raw card in port 1 with `--card PATH`. A new card is formatted in
memory and saved after a successful guest write. `--analog` attaches a
DualShock with centered axes. The board API accepts axis values and emits PCM
with the corresponding machine tick.

Authored fixtures cover SPU playback, stereo gain, pitch, interpolation,
envelopes, reverb and DMA interrupts. CD fixtures check XA and CD-DA sample
delivery against the sector clock. The movie fixture checks MDEC output DMA
and audible PCM on the same board timeline across split runs. Separate CTest
processes write and reopen the serial card image. A Windows file lock forces
replacement to fail, then the test verifies the prior image and retries.

Windows x64 Debug and Release each passed all 39 headless tests with CHD
support enabled. All six CPU and PS1 tests passed a Release build with
`/W4 /WX`. In digital pad mode, Resident Evil reproduced the PS1-3 hallway
frame at tick 700,000,000 with RGB digest `e58c400303de2eee`.

SPU volume sweeps, noise, exact reverb resampling, exact key-on timing and
hardware-accurate 18.9 kHz XA resampling remain outside the verified model.
The DualShock models input and serial configuration. Physical rumble and
live audio-device validation are outside the headless run.
[SPU reference](https://psx-spx.consoledev.net/soundprocessingunitspu/) ·
[XA reference](https://psx-spx.consoledev.net/cdromformat/) ·
[Serial peripherals reference](https://psx-spx.consoledev.net/controllersandmemorycards/)

## PS1-5 · Packaged native gameplay

- [ ] In Spyro, use analog movement, complete the first level and return to the
  hub. Check textured 3D, controller response and music. In Oddworld, play from
  the opening movie through a documented RuptureFarms checkpoint. Check 2D
  drawing, dialogue, effects and movie sync. In Resident Evil, play from the
  intro through the first save and reload it in a fresh process. Check the
  backgrounds, characters, room transitions and audio. For Spyro and Oddworld,
  also document an in-game save checkpoint and verify its reload.
- [ ] Verify Windows Vulkan presentation across video-mode changes, including
  correct 4:3 framing for the target routes and interlaced output with a fixture.
  Capture native frames and PCM at named checkpoints. Listen through a real
  audio device and check for audible dropouts, clicks and sync drift.
- [ ] Run each route for at least 15 minutes on the recorded Windows reference
  PC, extending play as needed. Verify full emulated speed and zero audio
  underruns after startup during uninterrupted play. Log frame presentation
  intervals and uncapped throughput in representative scenes. Check for
  recurring host-induced stutter separately from each game's original cadence.

## PS1-6 · Enhanced Windows presentation

- [ ] Add selectable Vulkan rendering at higher internal resolution. Verify
  that Spyro's polygons resolve additional detail in matched native and enhanced
  captures. Compare textures, HUD, blending, VRAM readbacks and video-mode
  changes across all three routes. Preserve the selectable native renderer.
- [ ] Evaluate optional PGXP-style geometry and perspective correction against
  matched Spyro motion captures. Ship the setting if it visibly reduces wobble
  and texture warping without regressions on the target routes. Record any
  title-specific limits and keep the feature optional.
- [ ] Repeat the native gameplay performance, sound and memory-card gates
  with the supported enhancement settings. Publish the tested internal
  resolution, display resolution and hardware alongside the captures.
  [Rendering feature reference](https://github.com/stenzek/duckstation#features)

Broader region and game compatibility, save states, and Linux packaging and
playback can be scheduled after Windows native gameplay acceptance.
