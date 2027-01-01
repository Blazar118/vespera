# Vespera 商业游戏引导失败 —— 根因诊断

日期：2026-11-30
测试盘：Nexus (SLPS_204.20)，BIOS：SCPH-70000 V12 JAP

## 已确认打通
- **GS 渲染管线**：GIFtag + A+D + PACKED → 软件光栅 → framebuffer → RGBA8 → PNG。
  验证工具 `tools/render_test.cpp`，实测画出 640×480 彩色三角形、12960 像素。
  证据：`build/render_test.png`。这条链可靠，不是 stub。

## 核心根因（已用跑飞检测器定位）
游戏执行 `SetSyscall(0x5B, 0x80076000)`，把库函数入口注册到物理 RAM `0x76000`。
但 `dump_elf` 显示：`vaddr 0x76000 not in any LOAD segment`
（ELF 只覆盖 `0x100000 ~ 0x45B000`）。

=> `0x76000` 这片 RAM 在真实 PS2 上由 **BIOS 引导链填充**（库函数 / 低区 syscall 表）。
我们的 `fast_boot` 直接把 PC 设到游戏 ELF 入口、跳过 BIOS，导致这片区域全是 0。

链式后果：
1. 游戏 `syscall 0x5B` → custom handler `0x80076000`（空 RAM）
2. 执行一片 `insn=0x00000000`（NOP/SLL zero），PC 顺序滑到 `0x80082000`
3. `0x80082000: lui sp,8` / `0x80082004: jalr $ra,$v1` / `0x80082008: addiu sp,sp,0x1FC0`
4. `$v1` 此时是 -8（0xFFFFFFF8），间接调用失败 → syscall -8 无限重试
5. 某处 JR/JALR 用被破坏的寄存器跳到非对齐 PC（0x5B / 0x77）→ 跑飞

跑飞检测器（`ee.cpp` 中 run_trace_ 环形缓冲）抓到的最后 16 条指令是铁证。

## 为什么 HLE 路线走不通
之前针对具体 PC 的 hook（`0x30CFF4` / `0x320E20` / `0x10028C` / `0x1002AC`）以及
手工猜 syscall、把 handler 写进 `RAM[nr*4]`，本质上都是**用 HLE 模仿 BIOS 的碎片行为**。
而 `RAM[nr*4]` 恰恰是 BIOS 自己的 syscall 表位置 —— HLE 在污染 BIOS 数据，越修越乱。
这些 hook 只对 Nexus 这一个盘有效，换游戏全废。

## 正道（唯一通用解）
让 EE + IOP 从复位向量 `0xBFC00000` 用**正版 BIOS 完整协同引导**：
- BIOS 自己建立 RAM 低区库函数、syscall 表
- IOP 从 BIOS 加载 IRX 模块（cdvdman/sifman/loadcore）
- SIF RPC / CDVD 读盘由真实引导链建立
- 游戏运行时从光盘动态加载的代码/数据才能正确落位

`headless.exe ... nofastboot` 可关闭 fast_boot 走这条路。当前该路径 CC 跑飞到
`PC=0x04540274 / 0x0F57BD08` 等未映射地址，需要先修 CPU 核心：
- ERET 返回地址（`cp0_EPC` 未初始化/高位未屏蔽）
- 异常向量（BEV/EBASE）
- SPECIAL fn=0x0E 等缺失指令导致的解码跑飞
- JALR/JR 目标与延迟槽

## 追加诊断（22:46，收工前）
- 加了全 GPR dump 的跑飞检测器（`ee.cpp` run_trace_，PC 非对齐或落入未映射区即 dump）。
- nofastboot 路径稳定跑飞到 `0x03400008`，最近指令序列：
  - `0xDF8: LW $s1, 8($s6)` → `0xE08: JALR $ra, $s1`（insn=0x0220F809, rs=17=s1）
  - 跑飞时 `gpr[17]=s1=0x275A0C80`，但 `gpr[18]=s2=0x03400008` 正好等于跑飞地址。
- **下一步重点**：核 `exec_special` 里 JALR/JR 的 rs 位提取（`bits(insn,21,25)`），
  以及延迟槽提交顺序（`branch_pending_` 是否在 JALR 的 rd=$ra 写之前被覆盖）。
  `rd=31` 的 JALR 与 `jump_reg()` 里对 gpr[31] 的读可能相互干扰。
- 已修：复位时 `CP0_STATUS` 加 `SR_ERL`（R5900 硬件复位态，BIOS 靠 eret 从
  ErrorEPC 返回）。修复后跑飞点未变，说明 ERL 不是本次跑飞的直接原因，但该修复正确、保留。
- 已确认 BIOS 二进制头正常（首指令 0x401A7800 = COP0 合法复位代码），不是 BIOS 损坏。
- `mmu_translate()` 已定义但从未被调用；Bus 只折叠 KSEG0/1，kuseg 直连物理 RAM。
  真 BIOS 在 kuseg 0xDD0 执行，需确认这是 TLB 映射缺失还是 BIOS 刻意为之。

## 🔬 决定性隔离实验（12-01 22:23，`bios_only.exe`）
- 新建 `tools/bios_only.cpp`：只加载 BIOS、**不挂 ISO、不 fast_boot**，让 EE/IOP 纯跑 BIOS。
- 结果：**EE 和 IOP 都跑飞**，且 EE 跑飞点与挂游戏时完全相同 `0x03400008`。
  - EE_pc 每帧线性增长 (0x03CFEE58→0x09ABEE58→0x0F87EE58)，一路扫过 insn=0 的空 RAM
  - IOP_pc 同样线性扫空 RAM (0x035F6E8C→0x04D66E8C→0x064D6E8C)
  - `EE_exc=0 illegal=0` —— 没有任何异常/非法指令，就是顺序滑行
- **结论**：问题与游戏、ISO、CDVD、SIF、模块加载全部无关！是两个 CPU 共用的
  CPU 核心级 bug（延迟槽状态机 / JALR-JR / PC 提交）。之前的 ISO 方向全走偏了。
- 这是最干净的复现环境：调试 CPU 核心不该再挂 ISO。
- 下一步：用 bios_only 单步追踪 BIOS 从复位到 0xE08 jalr 的寄存器变化，
  精确定位 s1=0x03400008 是何时、被哪条指令写进去的。
- 已抓到写入者：`RAM[8] <= 0x03400008` 是 EE 自己在 `PC=0x00000EF0` 写的。
  而 `0x03400008` 恰好是 BIOS ROM `0x1FC040B4` 的**指令字本身的立即数部分**
  （`0x1FC040AC: lui s6,0` / `0x1FC040B0: addiu s6,s6,0xC80` / `0x1FC040B4: 0x03400008`）。
  => EE 把 BIOS 的**数据常量当代码/值**在执行，说明 PC 早已偏离正确代码流、
  滑进了数据区。根因在更靠前的**延迟槽/JALR 提交错误**，不是这个写入点本身。

## 重要纠正（12-01，避免重蹈覆辙）
- 之前判断"RAM 0xDF0/0xE00 的 beq 空指针检查被写坏"是**错的**。
- 写 0 的是 BIOS 在 `0xBFC4D30C~0xBFC4D328` 的 **正常 RAM 清零循环**：
  `addiu t1,zero,0xF80; sw zero,0(t0); ...; bne t0,t1; addiu t0,t0,0x80`
  即把 EE RAM 0x0~0xF80 每 0x80 清 8 个 word。这是标准初始化。
- 所以 RAM 0xDD0 的代码是"清零前残留/清零后由 SIF 重填"的半成品，
  把它当完整 BIOS 函数逐条分析是死胡同。EE 顺序执行到 0xE08 的 jalr 才跑飞，
  是因为那片 RAM 状态不完整，**不是 CPU 解码 bug、也不是 beq 丢失**。
- 教训：遇到"指令被写 0"先确认是不是 BIOS 的 memset/清 BSS，别急着当 bug 修。

## 🔥🔥 决定性突破（12-01 23:03）：真 BIOS 引导链已大幅推进
两个 agent + 实测联合定位，修了 4 个 CPU 级硬 bug：

1. **SLTI 实现成 AND（P0-0，最关键）**：`case 0x0A` 是 `gpr[rs]&simm` 而非 `<`。
   BIOS 复位向量 `slti at,k0,89`（PRID=0x59）算成 at=0x59，bne 走错分支、跳过整段 TLB 初始化。
   修复后 at=0，复位正确走 0xBFC00800，TLBWI @0xBFC0086C 首次执行，`TLB 写入 #1 vpn2=0x70000000` 成功。
   同时修了 SLTIU 的无符号比较。
2. **TLBWI/TLBWR fn 写反**：fn=0x02(TLBWI) 原调 random，fn=0x06(TLBWR) 原调 indexed。已对调。
3. **DSRA32 缺失**：SPECIAL fn=0x3F 未实现，BIOS 0x9FC42F88 用它 → illegal 跳异常向量空转。
   补齐后发现 DSLL/DSRL/DSRA/DSLL32/DSRL32 全按 128 位拼接 hi/lo 算，R5900 实际是 64 位（值在 lo），已全部改正。
   修复后 illegal=0，BIOS 推进到 0x9FC41048。
4. fast_boot 路：custom syscall handler 跳转前校验目标在已载入 ELF 段内，否则 HLE 返回并清 v1。
   修后 `syscall -8` 无限重试消失，Nexus 前进到 0x30CFxx。

**当前状态**：bios_only.exe 跑 BIOS 已到 `0x9FC41048~0x9FC4105C` 的 SIF 握手轮询循环
（`lw v0,0(s7)` / `beq v1,v0,loop`，s7=0xB0000000 即物理 0x10000000）。
BIOS 往 `0xB0000010` 写 0x83（SIF MSCOM），等 `0xB0000000` 回应。
**下一步卡点**：EE↔IOP SIF 握手——0xB0000000 区域 MMIO 未实现（现有 SIF 挂在 0x1000F200，
但 BIOS 用 0x10000000/0x10000010）。需在 Bus::mmio_read/write 支持 0x10000000 段的 SIF 别名。

**注意**：ee.cpp 里有一批诊断日志（BOOT[xx] 头80条、PRID 门控、RAM[8] 写监视、
每 16 字节首字清零监视、跳转追踪），稳定后可清理。编译用 -O1（C 盘空间紧）。

## 🎉 重大突破（12-02 22:42）：真 BIOS 引导链完整跑通到主循环
经过大量 CPU 级修复，`bios_only`（甚至带 ISO 的 nofastboot）现在能：
- 从复位向量 0xBFC00000 一路执行 BIOS，**无异常、无跑飞、无非法指令**（EE_exc=0, illegal=0）
- 最终停在 `0xBFC00950`（`0xBFC0094C: J 自身` 的延迟槽）——这是 BIOS 的**正常主空闲循环**，
  说明 BIOS 初始化已全部完成，进入等待中断状态。

本轮新增的关键修复（都在 src/ee.cpp / src/bus.cpp）：
1. **ScratchPad S 位**：EntryLo0.bit31=1 表示整条 TLB 映射 16KB SRAM（0x70000000~0x70003FFF）。
   BIOS 栈 sp=0x70003FF0 在此。TLBEntry 加 scratch 字段，mmu_translate 直接映射。
2. **kuseg 主 RAM 直连**：0x00000000~0x01FFFFFF 映射到自身（PCSX2 vtlb_VMap 语义）。
3. **BIOS 异常上下文区**：0x0BC1F000 临时映射到主 RAM 尾部，消除异常 handler 内的递归 TLB miss。
4. **异常向量分类**：TLB refill(cause 2/3)→base+0，中断→base+0x200，其余→base+0x180。
5. **延迟槽 EPC**：异常在延迟槽时 EPC=epc-4，Cause.bit31(BD) 置位，避免 ERET 重执行 break 死循环。
6. **TLB miss 自动写 EntryHi/Context**（PCSX2 cpuTlbMiss 语义）。
7. **RDRAM 断言 hook**：0x9FC4152C beql s6,0 处强制 s6=1（必须在 exec 之前改），
   跳过 BIOS 的 RDRAM 检测 BREAK 死循环。

## IOP BSS 清零冲掉模块代码（12-02 23:18，重要实验）
- 找到第二个跑飞根因：BIOS 的 IOP BSS 清零循环 `0xBFC4D30C` 清 RAM `0x0~0xF80`，
  把**已加载到 RAM 0xD00~0xDB8 的模块加载代码冲掉**（BEQ 空指针检查变 NOP → jalr 0x03400008 跑飞）。
- 实验修正：`iop.cpp` 在 `PC=0xBFC4D30C && t0(r10)>=0xD00` 时提前退出清零（保护模块代码）。
- 效果：**IOP 不再跑飞到 0x03400008**。但暴露第二个清零者 `PC=0xEC8`（IOP RAM 内代码的
  拷贝/重定位循环 `LW t3,0(s6); SW t3,-4(v0); BNE s6,s7`，源 0xEFC→0xF0C），
  它仍在清 RAM 0xD5C~0xDC8，且 IOP 最终停在 0xEC4（循环未退出）。
- 下一步：查 IOP RAM 0xEB8~0xECC 的拷贝循环为何不退出（s6 从 0xEFC 到 0xF0C 应只拷 4 次），
  可能是分支/延迟槽或寄存器初值问题。

## IOP 跑飞精确定位（12-02 22:55）
给 IOP 加了 run_trace（类似 EE），抓到 IOP 跑飞到 `0x03400008`，指令序列与 EE 之前完全一致：
```
0xDC8: lui ...      0xDCC: addiu ...
0xDD4: lw s1,8(s6)  ; s6=0 → 读 RAM[8]=0x03400008（垃圾）
0xDF8: lw s1,8(s6)  0xE08: jalr $ra,$s1  ; 跳到 0x03400008 跑飞
```
这正是 README_DEMO.md 记录的 **IOP BIOS 递归模块加载函数**（ROM 0x1FC03F78 被拷到 IOP RAM 0xDxx），
依赖 `RAM[0x100]` 的模块链表头（当前为 0 → 结构指针丢失）。
EE 与 IOP 现在跑飞在**同一个根因**：IOP 模块加载链未建立。这是下一个大工程，
而非 CPU 核心 bug（EE BIOS 已完整跑通证明 CPU 核心基本正确）。

## 当前卡点（明确）
- BIOS 初始化完成后停在 0xBFC00950 主循环，**带 ISO 与不带 ISO 表现完全相同**——
  说明 BIOS 没有发现/加载光盘上的游戏 ELF。
- 根本原因：IOP 侧跑飞（IOP PC 在 0x035F6E8C 等 KUSEG 空 RAM 区线性滑行）。
  IOBOT trace 显示 IOP 走 0xBFC00000→0xBFC00024（PRID=1<89 分支，正确）→0xBFC02000，
  在 0xBFC0207C 的硬件寄存器初始化表遍历后跑飞。
- BIOS 要加载游戏需走 EELOAD → SIF RPC → IOP cdvdman 读 SYSTEM.CNF/ELF，IOP 必须先活。
- 下一步：用 IOP 跑飞检测（类似 EE 的 run_trace）定位 IOP PC 何时跳进 KUSEG 空 RAM。
  重点查 IOP 的 JAL/JR 目标、延迟槽、SLTI（IOP 的实现与 EE 不同，未见同样 bug）。

## agent 存档：BIOS 字节序与 MCH 精确语义（12-02）
- **BIOS .BIN 是 32-bit 小端**：逐字按 4 字节反转才得到正确指令（大端反汇编全是乱指令）。
- s6（RDRAM 检测断言）真实来源是 TLB 探针函数链 0x9FC43150 的返回值，
  不是 MCH。s6 是 RDRAM 时序参数（0x9FC41534 用它做 DIVU 算延时），hook 强制 1 是合理绕法。
- 0x9FC42A38 是 MCH 写函数（非读状态），bus.cpp 的 MCH_RICM 恒 0 已让轮询正确退出。
- PCSX2 精确 MCH 语义（若要去掉 hook）：MCH_RICM 读恒 0；MCH_DRD 按 RICM 的 SOP 码
  (0x21 INIT / 0x23 CNFGA=0x0D0D / 0x24 CNFGB=0x0090 / 0x40 DEVID) 返回；
  但这不解决 s6=0（来自 TLB 探针链），故保留 exec hook。

## 追加进展（12-02 21:11）
- 修了 5 个 CPU 级硬 bug，BIOS 引导大幅推进：
  1. SLTI 实现成 AND（复位走错分支、跳过 TLB 初始化）→ 已修
  2. TLBWI/TLBWR fn 写反 → 已修
  3. DSRA32(fn=0x3F) 缺失 + DSLL/DSRL/DSRA 系列按 128 位拼接算（实际 64 位）→ 已修
  4. EE Timer 地址映射错（挂在 0x10000800，实际 0x10000000 起 0x800 stride）→ 已修
  5. Timer COUNT 在 COMP=0 时每加 1 就清零（BIOS 延时死循环）→ 已修
- 修完这 5 个，BIOS 从复位跑到 0x9FC433xx 的 SBUS 轮询，不再跑飞。
- **当前卡点**：TLB 翻译接入 load/store 后，BIOS 进入 TLB refill 异常风暴（EE_exc 每秒数百万）。
  根因：BIOS 引导只写了 1 条 TLB（vpn2=0x70000000 → pfn0=0），但栈 sp=0x70003F90
  需要 0x70003xxx 页；TLB miss 触发异常，但 refill handler 没再写 TLB（无 tlbwr 日志），
  直接 ERET → 又 miss → 死循环。
- 需要精确的 R5900 TLB 语义：VPN2 对齐（13位）、mask 位含义、pfn 编码、TLB miss 异常向量。
  当前 tlb_probe/tlb_write_random 的 mask/VPN2 处理可能仍有偏差。

## 待办顺序
1. 修 CPU 核心（ERET/异常向量/解码），让 nofastboot 路径不再跑飞
2. EE/IOP 从复位向量完整跑通 BIOS 引导
3. IOP IRX 模块加载 + SIF RPC 真实响应 + CDVD
4. 商业游戏从 BIOS 引导到 GIF 出画面
5. 性能与 GUI

## 关键工具
- `headless.exe <dir> <iso> [frames] [nofastboot]` —— 无 GUI 跑帧
- `dump_elf.exe <iso> <vaddr_hex>` —— dump ELF/验证地址是否在 LOAD 段
- `render_test.exe [out.ppm]` —— 渲染管线验证（已通过）
- 跑飞检测：PC 非 4 对齐时自动 dump 最近 16 条指令
