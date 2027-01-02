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
- Win32 GUI: window, menus, log pane, F9 minigame easter egg
- Fast boot: parses `SYSTEM.CNF` + ELF and jumps straight to the game entry

## What does not work yet

- SIF RPC completion (EE waits forever for answers that never arrive)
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