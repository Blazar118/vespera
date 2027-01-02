# Vespera

A PlayStation 2 emulator written from scratch in C++17, with a native Win32 GUI.

**Download a build:** [Releases](https://github.com/Blazar118/vespera/releases) - Windows x64 binary, bring your own BIOS.

**Status: work in progress (pre-alpha).** It loads a PS2 disc image, boots the
EE/IOP cores and runs the built-in BIOS-side code, but it **cannot play games
yet** - the SIF/DMA/interrupt path between EE and IOP is still incomplete, so a
retail disc does not reach its first rendered frame. Progress is tracked in
`docs/`.

## What works

- EE (R5900) interpreter with COP0/TLB, MMI subset, VU0/VU1 scaffolding
- IOP (R3000A) interpreter, including the CCR cache-isolation behaviour that
  the BIOS uses while flushing its cache
- Bus, DMAC, INTC, timers, SIF register model, CDVD/ISO9660 reader
- GS software rasterizer (it can draw a test pattern and simple primitives)
- SPU2 mixer, pads, memory cards
- Memory-card save import/export: File -> Import memory card save... loads a
  downloaded 8 MB card image (`.ps2` / `.mc2` / `.mcd`), keeping the old card as
  `.bak`; File -> Export current memory card... writes the card out again
- Win32 GUI: window, menus, log pane, F9 minigame easter egg
- Cheat codes (.pnach): Control -> Import cheat file... reads PCSX2-style text
  patches (`patch=1,EE,ADDR,word,VALUE`), writes them into EE main RAM every
  frame, and reloads the file on the next start; toggle and clear from the same
  menu. Joker/conditional codes, IOP codes and Action Replay MAX (`.max`)
  containers are not supported
- Fast boot: parses `SYSTEM.CNF` + ELF and jumps straight to the game entry
- IOP module layer: parses the real `IOPRP300.IMG` image (16/16 modules with
  their base/size), walks every module's export table (865 usable entries, 0
  out-of-range), binds the game's imports against them, and provides 127 stubbed
  ROM kernel services (intrman, dmacman, heaplib, secrman, vblank) instead of
  silently returning 0. Thread, SIF-IOP, RTFS, fileio, CDVD and RPC-side helpers
  live in their own `src/iop_*.cpp` files

## What does not work yet

- SIF RPC completion (EE waits forever for answers that never arrive)
- IOP module boot: the module tables are parsed and bound, but the boot path
  still only executes the IOP BIOS ROM - module entry points are never entered
  yet, so the game's first SIF request dies inside the ROM loop
- Game-side file loading from disc, module loading, VSync-synced main loop
- Real GS packet rendering (no GP0/GIF traffic reaches the rasterizer yet)
- No hardware renderer yet - OpenGL/Vulkan backends are in progress

## Build

Requirements: Windows 10+, a MinGW-w64 toolchain (`w64devkit` works), `cmake`
optional.

```
> .\build.ps1 -TC C:\path\to\w64devkit\bin
```

or `cmake -B build -G "MinGW Makefiles" && cmake --build build`.

## Run

```
Vespera.exe [path\to\disc.iso]
```

or drag an ISO onto the window. On first run Vespera asks you to pick your PS2 BIOS
dump and installs it into `bios\bios.bin` (later: File -> Set PS2 BIOS file... / Open
BIOS folder). **No BIOS and no game data are included or distributed** - that is on
purpose and will stay that way.

Memory card saves live in `data\memcards\` next to the exe. To bring in a save you
found online, use **File -> Import memory card save...** and pick the 8 MB card
image (`.ps2`, `.mc2`, `.mcd`). The previous card is kept as
`VesperaCard0.mc2.bak`. Single-save containers (`.psu`, `.mcs`, `.max` cheats) are
not supported yet.

## Layout

```
src\        emulator cores, devices and the Win32 GUI
include\    public headers (vsr\...)
tools\      console probe used for cycle-accurate debugging
docs\       architecture notes, build notes, boot diagnosis log
```

## Legal

This project contains no Sony code, no BIOS image and no game data. It is not
affiliated with Sony Interactive Entertainment. PlayStation 2 is a trademark of
Sony Interactive Entertainment Inc. You are responsible for using BIOS dumps
and disc images you legally own.

## License

MIT, see `LICENSE`.