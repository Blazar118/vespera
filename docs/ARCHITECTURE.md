# VESPERA 硬件架构文档

## 1. 总体框图

```
        ┌──────────────────────────────────────────────────────────────┐
        │                    Emulator (主控编排器)                     │
        │   NTSC 60Hz 帧循环：EE : IOP = 8 : 1，GS 半频，SPU2 48kHz   │
        └───────┬──────────────────────────────────────────────────────┘
                │ 统一物理地址空间（Bus 译码）
   ┌────────────┼───────────────┬──────────────┬──────────────┐
   │            │               │              │              │
┌──▼───┐   ┌────▼────┐   ┌──────▼─────┐  ┌────▼────┐  ┌─────▼─────┐
│  EE  │   │ VU0/VU1 │   │     GS     │  │   IOP   │  │   SPU2    │
│R5900 │◄─►│ 矢量单元 │──►│ 图形合成器  │  │ R3000A  │◄─┤  音频单元  │
└──┬───┘   └─────────┘   └──────┬──────┘  └────┬────┘  └───────────┘
   │  DMAC(10ch) / VIF / GIF        │             │ SIO2 / CDVD / SIF
   │                                ▼             ▼
   │                          ┌──────────┐  ┌──────────────────────┐
   │                          │ 4MB VRAM │  │ 手柄 / 记忆卡 / 光驱   │
   │                          │ → CRT    │  │ ISO9660 / 8MB MCFS    │
   │                          └──────────┘  └──────────────────────┘
   └──────────────► 32MB EE RDRAM  ◄──────── 2MB IOP RAM
                   BIOS ROM 4MB (只读)
```

## 2. 时钟域

| 域 | 频率 | 与 EE 比 | 推进方式 |
|----|------|---------|---------|
| EE | 294.912 MHz | 1 | `EE::run(frame_cycles)` |
| IOP | 36.864 MHz | 1/8 | `IOP::run(frame_cycles/8)` |
| GS | 147.456 MHz | 1/2 | `GS::tick()` 内部除以 2 |
| VU | 与 EE 同域 | 1 | 微程序运行时按配额 `run()` |
| SPU2 | 48kHz 采样 | 帧生成 800 样本 | `SPU2::generate(800)` |
| CDVD | IOP 域 | 1/8 | `CDVD::tick(iop_cycles)` |

一帧 NTSC = `EE_CLOCK/60 = 4,915,200` EE 周期；
一帧 PAL = `EE_CLOCK/50 = 5,898,240` EE 周期。

## 3. 内存地址映射（详见 memmap.h）

### EE 视角（物理地址）
| 范围 | 大小 | 内容 |
|------|------|------|
| `0x00000000–0x01FFFFFF` | 32MB | EE RDRAM |
| `0x10000000–0x1000FFFF` | 64KB | EE 内部寄存器（Timer/INTC/DMAC/GIF） |
| `0x1000E000` | — | DMAC |
| `0x1000F000` | — | INTC (I_STAT / I_MASK) |
| `0x11000000–0x1100FFFF` | — | VU0 |
| `0x12000000–0x12000FFF` | — | GS 特权寄存器（CSR/IMR/DISPFB/DISPLAY） |
| `0x13000000` | — | VU1 相关窗口 |
| `0x1C000000–0x1C1FFFFF` | 2MB | IOP RAM 窗口 |
| `0x1F800000–0x1FAFFFFF` | — | IOP 外设（CDVD/SIO2/SPU2/SIF） |
| `0x1F900000` | — | SPU2 寄存器 |
| `0x1FC00000–0x1FFFFFFF` | 4MB | BIOS ROM（2MB BIOS 镜像两次） |

### IOP 视角
| 范围 | 内容 |
|------|------|
| `0x00000000–0x001FFFFF` | 2MB IOP RAM |
| `0x1F801070/74` | I_STAT / I_MASK |
| `0x1F801100–0x1F801140` | 定时器 |
| `0x1F801800` | CDVD / SIF 命令 |
| `0x1F801840` | 记忆卡 SIO2 |
| `0x1F808200` | 手柄 SIO2 |
| `0x1FC00000` | BIOS |
| KSEG0/KSEG1 (`0x8…/0xA…`) | 折叠为低 2MB RAM |

## 4. 中断系统

- **EE INTC**：`I_STAT & I_MASK` 电平触发，位定义见 `memmap.h` 的 `EEInterrupt`。
  关键位：`INT_GS`(VBlank)、`INT_VB_ON/OFF`、`INT_VIF0/1`、`INT_VU0/1`、
  `INT_DMAC`、`INT_SIF0/1`、`INT_TIMER0..3`。
- **IOP IRQ**：VBlank / CDVD / DMA / SIO / SPU2 / SIF，共 11 线。
- **GS VSYNC**：CRT 行计数到 480 行触发 `INT_VB_ON`，到 525 行触发 `INT_VB_OFF`，
  游戏靠它做帧同步。
- **DMA 完成**：每个通道结束置 `D_STAT` 对应位并触发 `INT_DMAC`。
- **VU 结束**：微程序 E-bit 置位后触发 `INT_VU0/1`。

## 5. 数据流（一帧内）

1. EE 解释执行 MIPS 指令，写 EE RAM 中的绘图命令包；
2. EE 配置 DMAC CH1/CH2，STR=1 启动；
3. DMAC 解析 VIFcode → VU1 微程序/数据；CH2 把 GIF 包送 `GS::gif_write()`；
4. GS 解析 GIFtag → A+D 寄存器 → 顶点装配 → 软件光栅写 VRAM；
5. VU1 用 GIF 的 XGKICK 把几何数据送 GS（本工程由 VIF DIRECT 直接转发）；
6. `GS::tick()` 累计 CRT 行，VBlank 时把 DISPFB1 矩形拷成 RGBA8；
7. `Emulator::dispatch_frame()` 把像素交给 GUI 贴到窗口；
8. SPU2 混合 48 个语音成 800 个立体声样本，GUI 的 waveOut 回调取走播放；
9. IOP 在 8 分频节奏里处理 CDVD 读盘、手柄轮询、记忆卡、SIF 消息。

## 6. 时序仿真的取舍

真实 PS2 是逐周期、多流水级、多总线仲裁的硬件。本工程采用**结构级时序模型**：
- 解释执行按「指令 = 2 个周期」计价，乘除法按真实延迟追加 stall；
- 分支按「预测不跳转」加 penalty，load-use 记流水停顿；
- DMA 一次性搬完，但累加 `QWC×3` 等效周期；
- CDVD 用 IOP 周期倒计时模拟寻道延迟。

这样得到的 EE:IOP:GS:音频比例误差约 5~15%，足以让游戏计时器、
音频节拍、VSYNC 同步正确工作，同时能在普通 PC 上跑出可用帧率。

## 7. 各模块「时序 / 指令 / 渲染 / IO 中断」职责划分

| 关注点 | 负责文件 |
|--------|---------|
| 仿真时序 | `emulator.cpp`(帧循环)、`ee.cpp`(timers_tick)、`iop.cpp`(timers_tick)、`gs.cpp`(tick)、`cdvd.cpp`(tick) |
| 指令执行 | `ee.cpp`(MIPS+MMI+COP0/1)、`iop.cpp`(R3000A)、`vu.cpp`(VLIW 微程序) |
| 图形渲染 | `gs.cpp`(GIF/光栅/纹理/CRT)、`dmac.cpp`(VIF/GIF 通道) |
| IO 中断逻辑 | `ee.cpp`(check_interrupts/INTC)、`iop.cpp`(IRQ/HLE)、`spu2.cpp`、`cdvd.cpp`、`pad.cpp`、`memcard.cpp` |
