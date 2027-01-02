# Route A spec: boot the real IOP (IOPRP300.IMG + IRX modules)

Status: data verified against `Nexus.iso` (SLPS_204.20) on 2027-01-02.
This document is the contract for the IOP-side implementation; nothing here is guessed,
every number was parsed out of the image with `tools\vsr_iso.py` / `tools\vsr_irx_map.py`.

## 1. Where the modules live

| item | value |
|---|---|
| file in ISO | `IOPRP300.IMG` (root), LBA 1688, 275345 bytes |
| container | BIOS **romdir**: 16-byte entries `{char name[10]; u16 extinfo_size; u32 size;}` terminated by an empty entry, payloads follow 16-byte aligned |
| entries | 19: `RESET, ROMDIR, EXTINFO, SYSMEM, LOADCORE, SIFCMD, SIFMAN, THREADMAN, IOMAN, MODLOAD, FILEIO, CDVDMAN, CDVDFSV, LOADFILE, TIMEMANI, ROMDRV, EESYNC, SYSCLIB, STDIO` |
| second bundle | `IRXS.BIN` (LBA 1823, 511808 bytes) — game-owned module bundle, **not** romdir (0x34-byte header + offsets), to be reverse-engineered separately |

Extraction:

```
py tools\vsr_iso.py list
py tools\vsr_iso.py get IOPRP300.IMG build\tmp\IOPRP300.IMG
py tools\vsr_iso.py get IRXS.BIN        build\tmp\IRXS.BIN
```

## 2. The 16 module images are real ELF

`RESET` / `ROMDIR` / `EXTINFO` are raw romdir payloads. The other **16** are ELF32
little-endian MIPS (`\x7fELF` at the offsets below):

- `e_type = 0xFF80` (**ET_SCE_IRX**), `e_machine = 8` (MIPS).
- phdr[0] `p_type = 0x70000080` → the `.iopmod` module-info block (name, version, export/import tables) at `p_offset 0x74` (or `0xA0` for modules with a bigger body offset).
- phdr[1] `p_type = PT_LOAD`, **`p_vaddr = 0`, `p_offset = 0xA0/0xB0`** → the module is linked at address 0 and must be **relocated to the base the loader picks**.
- section list (SYSMEM example): `.iopmod`, `.text`, `.rel.text` (SHT_REL, 8 bytes/entry), `.rodata`, `.data`, `.rel.data`, `.bss`, `.shstrtab`, `.symtab`, `.strtab`. So relocation is plain ELF `SHT_REL` (R_MIPS_32 / R_MIPS_26 / R_MIPS_HI16 / LO16 family) applied at load time.

## 3. Module table (measured)

| module | ELF at | entry | body off | filesz | memsz |
|---|---|---|---|---|---|
| SYSMEM | 0x0003A0 | 0x00000060 | 0xB0 | 0x10C0 | 0x10E0 |
| LOADCORE | 0x001B40 | 0x00000000 | 0xA0 | 0x1F50 | 0x1FC4 |
| SIFCMD | 0x004410 | 0x000000D0 | 0xB0 | 0x1D10 | 0x3840 |
| SIFMAN | 0x006D40 | 0x00000000 | 0xA0 | 0x1100 | 0x1740 |
| THREADMAN | 0x0084A0 | 0x00000010 | 0xB0 | 0x7080 | 0x7554 |
| IOMAN | 0x011E90 | 0x00000000 | 0xA0 | 0x2050 | 0x22E0 |
| MODLOAD | 0x014FA0 | 0x00000000 | 0xB0 | 0x3750 | 0x3774 |
| FILEIO | 0x019830 | 0x00000000 | 0xA0 | 0x32F0 | 0x4280 |
| CDVDMAN | 0x01E500 | 0x00000000 | 0xA0 | 0xD820 | 0x1AC40 |
| CDVDFSV | 0x032970 | 0x00000100 | 0xA0 | 0x5390 | 0x65E0 |
| LOADFILE | 0x03A900 | 0x00000000 | 0xA0 | 0x1D10 | 0x1FAC |
| TIMEMANI | 0x03D210 | 0x00000000 | 0xA0 | 0x1040 | 0x1040 |
| ROMDRV | 0x03E9E0 | 0x00000000 | 0xA0 | 0x910 | 0x9E0 |
| EESYNC | 0x03F910 | 0x00000000 | 0xA0 | 0x2B0 | 0x2B0 |
| SYSCLIB | 0x03FF20 | 0x00000000 | 0xA0 | 0x1B70 | 0x1B70 |
| STDIO | 0x042660 | 0x00000000 | 0xA0 | 0x790 | 0x7A0 |

Sum of PT_LOAD `memsz` = **0x403F8 (263160 bytes)** — fits IOP's 2 MB RAM many times over.
Machine-readable copy: `build\tmp\irx_modules.json`.

Note: the romdir `size` fields do **not** equal the ELF extents (they are the aligned
stored regions, e.g. SYSMEM claims 0x1799 while its ELF is 0x1378 bytes). Use the ELF
section/program headers, not the romdir sizes, when loading.

## 4. Loading algorithm (what to implement)

1. Parse romdir, keep the 16 modules by name (the three raw entries are kernel-internal,
   do not load them as code).
2. Pick a base for each module: contiguous, 0x10-aligned, starting at the first free
   IOP RAM address after the kernel, in the order of the table above. Record base per module.
3. Copy `PT_LOAD` (`filesz` bytes from `p_offset`) to `base + p_vaddr`.
4. Zero `base + p_vaddr + filesz .. + memsz` (covers `.bss`).
5. Apply every `SHT_REL` relocation in `.rel.text` / `.rel.data`: `r_offset` is relative to
   the module base, `r_info` gives symbol index + type, `r_addend` is taken from the
   instruction/data word (MIPS REL style). For `R_MIPS_32` the target is `sym_value + addend`
   with `sym_value` relocated by the same base when the symbol is defined in this module.
6. Register the module: name/version/export table live in `.iopmod` (`0x70000080`), which is
   what `SIFMAN`/`IOMAN` later resolve by name (`iomanX`, `fileio`, `cdvdman`…).
7. Start it: `pc = base + e_entry`, stack from the IOP thread manager.

## 5. Verification ladder (each step has an observable)

| step | observable |
|---|---|
| A1 | every one of the 16 entries executed at least once (log module name + entry pc + base) |
| A2 | `THREADMAN` + `SYSMEM` alive: thread table non-empty after the game's first `CreateThread` |
| A3 | `SIFMAN`/`SIFCMD` two-way: an EE `0x800000xx` RPC gets a real IOP answer instead of an HLE stub |
| A4 | first genuine **fileio** RPC appears (`open`/`read` on `NEXUS.BIN`) |
| A5 | EE programs GIF PATH3 DMA → GS `total_pkt > 0` |

## 6. IRXS.BIN — the game's own 17-module bundle (decoded)

`IRXS.BIN` (ISO root, LBA 1823, 511808 bytes) is **not** romdir: it starts with a
size table, then 17 more ET_SCE_IRX modules at `0x100` onward.

```
u32      header_size          0x34 (not used by the parser)
u32[17]  module_size[17]      each module's stored length; next start = align16(start + size)
                               with 0x0/0x10/0x20/0x30 slack actually observed
0x100    module[0] ELF        every module: e_type 0xFF80, PT_LOAD vaddr 0, SHT_REL
```

Verified rule: `start[i+1] - start[i] >= size[i]` with the pad listed below; the parser
(`tools\vsr_irxs.py`) therefore trusts the ELF headers, not the table.

| # | module | ELF at | entry | filesz | memsz |
|---|---|---|---|---|---|
| 0 | sio2man (3000) | 0x0100 | 0x634 | 0xFC0 | 0xFF0 |
| 1 | padman (3020) | 0x1B00 | 0x3448 | 0x8320 | 0x9F00 |
| 2 | libsd (3020) | 0xCE80 | 0xB0 | 0x5680 | 0x5CE0 |
| 3 | sdrdrv (3000) | 0x14440 | 0x3A0 | 0x14F0 | 0x1CC8 |
| 4 | modhsyn (3010) | 0x16840 | 0x0 | 0xC4A0 | 0x10532 |
| 5 | modmidi (3000) | 0x25E80 | 0x0 | 0x3ED0 | 0x3ED4 |
| 6 | sksound (3010) | 0x2B440 | 0x34C | 0x1750 | 0x1808 |
| 7 | skhsynth (3010) | 0x2DA40 | 0x188 | 0x1760 | 0x1854 |
| 8 | skmidi (3010) | 0x30000 | 0x20C | 0x1EA0 | 0x1EF4 |
| 9 | mcman (3020) | 0x332C0 | 0x178 | 0x12020 | 0x27364 |
| 10 | mcserv (3020) | 0x4AA80 | 0x40 | 0x12A0 | 0x3740 |
| 11 | cdvdstm (3000) | 0x4C780 | 0x15DC | 0x4770 | 0x4C00 |
| 12 | multi_streamer | 0x54A80 | 0x0 | 0x7E00 | 0x9990 |
| 13 | **rtfsiop** | 0x62400 | 0x2CC | 0x41E0 | 0xF890 |
| 14 | usbd (3010) | 0x689C0 | 0x4CC4 | 0x6600 | 0x6610 |
| 15 | SCE_USB_KEYBOARD_SAMPLE | 0x71280 | 0x0 | 0x22F0 | 0x2340 |
| 16 | SCE_USB_MOUSE_SAMPLE | 0x75980 | 0x3F0 | 0x1140 | 0x1250 |

Sum of memsz = **0x7E052 (516178 bytes)**; together with IOPRP300's 263 KB that is still
only ~0.75 MB of the IOP's 2 MB.

`rtfsiop` is the important one: its import strings are `sysmem, intrman, ioman, loadcore,
sifcmd, sifman, sysclib, thbase, thevent, thesemap, cdvdman`, and its data holds
`hdd0:`, `host:`, `RWASSERT`, `Please Setup the HDD using the EE RtSkyIOPFSystemInitializeHDD
function` — i.e. it is **RenderWare's IOP file system** (`RtSkyIOPFSystem*`). A RenderWare
title therefore does its file I/O over *its own* RPC service, not plain `fileio`. Any EE-side
chain that blocks on a file open is most likely waiting on `rtfsiop`, and `rtfsiop` in turn
waits on `cdvdman`/`cdvdstm`.

Names come from the module's `PsII<name> <ver>` export signature; `multi_streamer` and
`rtfsiop` carry theirs only as plain text in the code, and the two USB entries are the
Sony sample modules (safe to skip loading).

## 7. Loading order that follows from the above

1. `IOPRP300.IMG` first (16 modules) — this is the kernel-side set the BIOS/`SifIopReset` path expects.
2. then the game's `IRXS.BIN` set; skip `SCE_USB_*_SAMPLE`.
3. `rtfsiop` needs `ioman`/`cdvdman` exported **before** it starts, otherwise its init
   cannot register the `rtfs` device and every later open fails.

## 8. Open questions (do not assume, measure)

- Does the game load `IRXS.BIN` modules *instead of* / *in addition to* IOPRP300? Check what
  the EE passes to `SifIopReset` / `LoadModule` first.
- Base assignment used by the real `MODLOAD` (whether it honours the `.iopmod` `memtop` or just
  packs upward) — compare with a known-good layout before trusting the order above.
- Whether `CDVDMAN` needs a real `cdvd` register handshake (we already log `CDVD` events in
  `src\cdvd.cpp`) before it will accept `NEXUS.BIN` reads.

## 9. Import/export roster — what must really be stubbed (measured)

Independent re-parse of both bundles (`tools\vsr_import_roster.py`, magic words
`0x41C00000` export / `0x41E00000` import, same record layout as
`include\vsr\iop_mod.h`):

| bundle | modules | export symbols | import stubs |
|---|---|---|---|
| IOPRP300.IMG | 16 | 149 | 404 |
| IRXS.BIN | 17 | 204 | 588 |
| **total** | 33 | 353 | **992** |

Cross-referencing every import lib against every export lib:

| outcome | stubs |
|---|---|
| a provider module exists in the two bundles, fptr non-null | **855** |
| provider exists but that ordinal's fptr is 0 (deliberate hole) | 10 |
| **no provider at all — must be host-side stubbed** | **127** |

The 127 are only five libraries, all of them IOP ROM kernel services that are **not**
inside `IOPRP300.IMG` or `IRXS.BIN`:

| lib | stubs | imported by |
|---|---|---|
| `intrman` | 101 | 27 modules (every non-trivial one) |
| `dmacman` | 16 | CDVDMAN, CDVDFSV, sio2man |
| `heaplib` | 5 | THREADMAN |
| `secrman` | 3 | mcman |
| `vblank` | 2 | padman |

So "311 unresolved imports" is **not** the stub target; **127 stubs in 5 libs** is.

### The trap that makes binders undercount

An export table's fptr array is **not 0-terminated**. Proof from THREADMAN `thbase`:

```
0x67B0: 41C00000 00000000 00000102 "thba"     <- record header
0x67C0: "se\0\0"  00000010 00006A24 00006A24
0x67D0: 00000000 00000C90 00000E44 00001074  <- a 0 sits INSIDE the array
```
Both the Python and the C++ parser stop at that `0`, which is why `ioman`, `sysclib`,
`loadcore`, `cdvdman`, `sifman`, `sifcmd` all report "0 exported symbols" and why 243
imports that *are* locally satisfiable stay unresolved.

`ioman`'s record also starts with a 0, so a naive "stop at first zero" gives it zero
symbols while its real table has ~38 entries.

**Still open (needs one runtime confirmation):** where an export array truly ends.
Candidates: (a) the next `0x41C0/0x41E0` magic word, (b) a count field still unfound
(`+0x14` reads 0x10 for thbase but the array is longer, so it is not a plain count).
Confirm by checking that `fptr[n]` lands inside the provider's own body and that the
function it points at ends in `jr ra`.

## 10. The `0x2819E0` allocator family and its 14 descriptors (for the dirty-pointer hunt)

`0x2819E0` is not one allocator — it is a **shared bump/free-list allocator** used by
14 subsystems, each with its own static descriptor in `.data`. Every call site loads a0
with `lui a0,0x0037` + `addiu a0,a0,imm`, so the descriptor address is a compile-time
constant:

| call site | descriptor | +0x00 (used) | +0x08 (cap) |
|---|---|---|---|
| 0x265118 | 0x368DA8 | 0x70 | 0 |
| 0x265160 | 0x368DC0 | 0x70 | 0 |
| 0x267E90 | 0x368DD8 | – | 0 |
| 0x268940 | 0x368DF0 | – | 0 |
| 0x269540 | 0x368E08 | 0x1C | 0 |
| 0x273BF0 | 0x368E48 | – | 0 |
| 0x2755C8 | 0x368E60 | – | 0 |
| 0x286378 | 0x3690A8 | – | 0 |
| 0x287098 | 0x3690C0 | – | 0 |
| 0x288290 | 0x3691D8 | – | 0 |
| 0x28AA88 | 0x3691F0 | – | 0 |
| 0x28B980 | 0x369208 | – | 0 |
| 0x28EDC8 | 0x369220 | – | 0 |
| 0x28EE10 | 0x369238 | – | 0 |

Descriptor layout (from the function body):

```
+0x00  u32  bump offset (used)
+0x08  u32  capacity (0 = never checked)
+0x10  u32  free-list head      <-- `lw s0,0x10(s1)` at 0x281BDC / 0x281BDC
```

Node layout: `+0x00` block offset, `+0x08` block size (compared with the request),
`+0x0C` flags (cleared on carve), `+0x30` next.

**Practical consequence for the crash:** `s0 = 0x24000000` can only come from
`descriptor+0x10` or from a node's `+0x30`, i.e. from memory, never from an instruction
immediate — the whole image contains **no `lui 0x2400`** at all (0 hits over 3.3 MB).
So the hunt is a 14-address watch list:

```
0x368DB8 0x368DD0 0x368DE8 0x368E00 0x368E18 0x368E58 0x368E70
0x3690B8 0x3690D0 0x3691E8 0x369200 0x369218 0x369230 0x369248
```

(每个 descriptor 的 `+0x10`) — watch every write to these, log `pc / width / value`;
the first write of `0x24000000` is the culprit. Also log a0 at `0x2819E0` entry: the
address itself tells which subsystem asked.

## 11. 探针实测：当前真正的墙不是脏指针，是 IOP 从来没离开 BIOS ROM

工具：`tools\vsr_probe_pool.cpp` → `build_pool_probe.ps1` → `build\bin\vsr_probe_pool.exe`

```
vsr_probe_pool <exe目录> <iso> s:<步数>     # 纯 EE 单步
vsr_probe_pool <exe目录> <iso> m:<帧数>     # 复刻 run_frame（8 chunk + INTC bit2
                                          # + IOP 等比例 + sif_process_rpc），
                                          # 但 EE/IOP 都逐指令推进
```
它每条 EE 指令比较 14 个描述符 `+0x10`，任何变化就打印**上一条指令的 PC**（写入者），
所以不需要改 `bus.cpp` 的写入路径；同时盯 `0x2819E0` 的 a0（哪个池）、`0x281C24` 的
s0（野指针）、`0x80000000` 异常向量，以及 IOP 第一次掉到 `pc < 0x10000`。

实测（2027-01-02 16:03）：

| 指标 | 结果 |
|---|---|
| `m:4` / `m:8` / `m:25` 帧 | EE 122,880,000 条指令 |
| `alloc_traces` | **0** —— 分配器一次都没被调用 |
| `head_changes` | **0** —— 14 个链表头全程是静态 0 |
| `WILD`（0x24000000） | **未复现** |
| EE 位置 | 第 3 帧起永久停在 `0x2C7A88..0x2C7AA0`（SIF Bind 的 4.3M 次延时循环） |
| IOP 位置 | 帧 1 在 `0xBFC529E4..0xBFC58758`（**IOP BIOS ROM**），中途跳到 `0x00000500` 起执行 `3C080000`（`lui t0,0`），之后一直在 `0x80..0xD68` 这片低地址里绕 |
| `0x1C000000+addr` | 可读 IOP RAM（返回 `3C080000` 等真实指令），可作为 IOP 侧取指证据 |

结论三条：

1. **`0x24000000` 脏指针在当前构建里到不了**。G8 的崩链是在更早（STDIO 漏装修好之前）
   的构建里抓到的；现在游戏连 RW 初始化都没进（分配器 0 次调用），所以补 MMI、撒网
   查写入源，都不在关键路径上。
2. **IOP 从来没进过我们装载的模块**。`grep set_pc|spawn_entry|register_module|bind_imports`
   在 `src\` 里只命中 `iop_mod.cpp`/`iop_thread.cpp` 自己的定义，**没有任何一处调用**。
   `iop->reset()` 把 PC 设到 `0xBFC00000`，之后没人把它改到模块入口（SYSMEM 0x100060 /
   SIFCMD 0x103180 / THREADMAN 0x108040），于是 IOP 全程在 BIOS ROM 里跑，EE 就永远
   等不到 SIF 应答，卡在 `0x2C7A88` 延时循环。
3. **接线的第一根线不是线程表，是 `set_pc`**。顺序应是：IOPRP16 映射 → 逐模块
   `register_module` → `bind_imports(iop_ram)` → `iop->set_pc(模块入口)`（先 SYSMEM）
   → 再谈线程表与 SIF。

IOP 掉到低地址这件事本身要分开看：`0x500` 起是 IOP 低端保留区（BIOS 会往那里放
boot/异常辅助代码），所以 `pc < 0x10000` **不等于**异常。真正的异常判据是
`pc == 0x80000080`（R3000 异常向量）或 `cp0 Cause` 非零 —— 探针目前只按 `pc < 0x10000`
报，需要后续补 `Cause` 判定。

## 12. 把 IOP 强行跳到模块入口会立刻死：绑定链是断的

探针加了两个开关：

- `iopentry=<hex>` —— `emo.iop()->set_pc(x)`，把 IOP 从 BIOS ROM 直接丢进模块入口；
- `bind` —— 读回 2MB IOP RAM → 用 G2 的 `IopModRegistry` 逐模块
  `register_module(名, base, ram+base, size)` → `bind_imports(ram, 2MB)` → 写回 RAM。

**实测 A：只跳入口，不绑定**（`m:2 iopentry=100060`）

```
IOP entry forced: pc=00100060   (was 0xBFC00000 BIOS ROM)
IOP insn at entry = 27BDFFE8    ← 真的是 SYSMEM 的 addiu sp,sp,-24 序言
*** IOP LOW PC=00000000 k=27    ← 第 27 条指令就跳到地址 0
*** IOP LOW PC=00000004 k=28
*** IOP LOW PC=00000008 k=29
```
histogram 里 0x60~0x98 每个地址都占 963 次采样，指令字是 `00000101`、`80000001`、
`00000010` 这类——那就是 **R3000 异常向量表**。结论：SYSMEM 序言跑完后第一条跨模块
调用就跳到 0（导入桩还是 `jr ra` 占位/0 目标），随即进入异常循环。

**实测 B：先注册 + 绑定再跳**（`m:1 bind iopentry=100060`）

```
BIND exports=0 imports=404 bound=0 hole=0 noprovider=68
     noprovider dmacman 11 / heaplib 5 / intrman 52
```
**`exports=0`** —— 也就是说 G2 的注册器从 **RAM 镜像**里一个导出表都没认出来，绑定自然是
`bound=0`，SYSMEM 照旧在 k=27 跳 0。但同一个 RAM 里的导出记录明明是好的（直接把
`0x41C00000` 扫出来看）：

```
EXPRAM 100000: +4=00000000 +8=00000102 name=sysmem  fptr0=00100060 fptr1=001000E4
EXPRAM 102F20: +4=00000000 +8=00000103 name=loadcore fptr0=001010E0
EXPRAM 104B20: +4=00000000 +8=00000101 name=sifcmd  fptr0=00103180
EXPRAM 107810: +4=00000000 +8=00000101 name=sifman  fptr0=001068F0
EXPRAM 10E7E0: +4=00000000 +8=00000102 name=thbase  fptr0=00108040
```
（`+0x14` 就是第一个 fptr，而且 SYSMEM 那一条正好等于模块入口 0x100060 —— 说明记录布局
和 §9 的结论一致，`+0x14` 起是 fptr 数组。）

所以问题不在数据，在 `parse_export_record` 的入口校验或 `register_module` 的扫描起点：
`+4` 是 0、名字是可打印 ASCII，两个校验都该过，却统计成 0 张表。**这是接线链上必须先修
的一环**——就算把 `register_module`/`bind_imports` 接进 `iop.cpp`，只要 `exports=0`，
绑定结果就永远是 `bound=0`，IOP 一进模块就跳 0。

对照基线：G2 的**离线探针读文件镜像**得到 IOPRP 149 / IRXS 204 张表的导出符号，说明
解析器本身能工作；差异只在「喂给它的镜像是 RAM 副本、记录位于 image 偏移 0」。

## 13. 已修：导出表 fptr 在 RMA 侧是绝对地址，被当成「越界」整表丢弃

根因（已定位并修掉）：`parse_export_record` 用

```cpp
if (w >= size) break;         // 旧：把「不小于模块大小」的字当成下一条记录
tab.fptrs.push_back(w);
```

这个判据只在**文件镜像**里成立——那时 fptr 还是模块相对偏移（小数值）。一旦模块被重定位
进 IOP RAM，fptr 数组里存的是**绝对地址**（SYSMEM 的第一个 fptr 就是 `0x00100060`），
`0x100060 >= size(0x10E0)` 立刻 `break`，于是**每张导出表的 fptrs 都是空的**：
`export_tables += 1` 但 `export_symbols += 0`，`resolve_export()` 全部返回 `OutOfRange`，
`bind_imports` 的 `bound` 恒为 0。

修法（`src\iop_mod.cpp`）：

```cpp
if (w >= size && (w < base || w >= base + size)) break;   // 真越界才算下一条记录
tab.fptrs.push_back(w >= size ? (w - base) : w);          // 已重定位的地址归一化回相对偏移
```

修后实测（`vsr_probe_pool ... m:1 bind iopentry=100060`）：

| | 修前 | 修后 |
|---|---|---|
| exports | **0** | **601** |
| imports | 404 | 404 |
| bound | **0** | **336** |
| hole | 0 | 0 |
| noprovider | 68 | 68 |
| → oorange（404−bound−hole−noprovider） | 336 | **0** |

336 + 68 = 404 完全对上，和 §9 的「855 本可包内绑定、127 只能靠宿主桩」不冲突：
IOPRP 这一份 404 条里 336 能在包内解析，剩 68 条正是 IOP ROM 内核服务
（intrman 52 / dmacman 11 / heaplib 5）。

修完仍然会在 `k=27` 跳 0：SYSMEM 序言之后第一个跨模块调用就落在剩下 68 条未绑定的
内核服务里（或被 `jr ra` 占位桩返回后继续跑到 0 指针上），所以下一步必须补 G6 的具名桩。





