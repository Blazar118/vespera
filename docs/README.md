# VESPERA —— 从零自研的 PlayStation 2 模拟器

> 一个完全独立编写、不基于任何现有模拟器内核的 PS2 模拟器工程。
> 目标：**双击 ISO 就能玩**，不需要复杂配置。

---

## 一、这是什么

VESPERA 是一套用 C++17 从零实现的 PlayStation 2 硬件仿真工程，覆盖：

| 模块 | 对应真实硬件 | 本工程实现 |
|------|-------------|-----------|
| EE   | Emotion Engine (MIPS R5900, 294.912MHz) | 完整 MIPS III 译码、MMI 多媒体指令、COP0/TLB、COP1 单精度、6 级结构级流水线时序、4 个定时器、INTC 中断 |
| VU0/VU1 | 矢量单元 | 64bit VLIW 微程序（upper FMAC + lower 整数）、4 级 FMAC 流水延迟、分支延迟槽、VF/VI/ACC、CLIP/MAC 标志 |
| GS   | Graphics Synthesizer (147.456MHz) | 4MB 显存、GIFtag 解析、A+D 寄存器、软件光栅器（点/线/三角/精灵、透视校正纹理、Alpha 混合、Z 测试、Scissor）、PSMCT32/24/16/8/4、CRT 行/场时序、VSYNC 中断 |
| IOP  | I/O Processor (MIPS R3000A, 36.864MHz) | 完整 MIPS I 译码、COP0/RFE、中断控制器、定时器、BIOS 服务 HLE、EE↔IOP 8:1 时钟同步 |
| CDVD | 光驱 | ISO9660 解析（2048/2352/2336/2324 扇区自适应）、N 命令状态机、机械延迟、扇区缓冲、盘片类型判定 |
| SPU2 | 音频 | 2 核 × 24 语音、PSX ADPCM 解码、ADSR 包络、循环/结束标志、48kHz 立体声混合、waveOut 双缓冲输出 |
| 记忆卡 | Memory Card | MCFS 超级块、自动创建 8MB 卡文件、扇区读写、SIO2 命令 |
| 手柄 | DualShock2 | SIO2 命令-响应协议、数字/模拟模式、键盘映射 |
| SIF / DMAC | 子系统接口 / DMA | 双向 FIFO、10 个 DMA 通道、VIFcode 解析、GIF 通道送 GS |
| BIOS | 4MB ROM | 自动搜索、ROMVER 识别、ELF 快速启动 |

**开箱即用流程**：双击 `.iso`（或拖进窗口）→ 自动找 BIOS → 自动挂载 ISO → 解析 `SYSTEM.CNF` → 载入 ELF → 开跑。

---

## 二、目录结构

```
vespera/
├── CMakeLists.txt          # 构建脚本
├── include/vsr/            # 所有头文件（含内存地址映射 memmap.h）
│   ├── common.h            # 基础类型 / 128bit 寄存器 / 位操作 / 时钟常量
│   ├── memmap.h            # ★ 物理内存地址映射表
│   ├── logger.h            # 分级日志
│   ├── bus.h               # 统一内存总线 / MMIO 分派
│   ├── ee.h / vu.h / gs.h / iop.h / spu2.h / cdvd.h
│   ├── isofs.h / pad.h / memcard.h / dmac.h / sif.h
│   ├── config.h / bios.h / emulator.h
├── src/
│   ├── *.cpp               # 各模块实现（纯 C++17，无 Windows API）
│   └── gui/                # Win32 窗口 / 拖拽 / 音频后端 / 入口
├── docs/                   # 本文档、架构、地址表、打包、说明
├── scripts/                # 一键构建 / 打包脚本
└── third_party/            # 工具链（可选，便携构建用）
```

---

## 三、快速开始

### 1. 准备 BIOS（唯一需要用户做的事）
把 PS2 的 BIOS 文件（2MB 或 4MB，例如 `scph10000.bin`）放到：
```
Vespera.exe 所在目录\bios\
```
或
```
%APPDATA%\Vespera\bios\
```
程序启动时会自动扫描这两个目录，识别常见文件名及任意 2MB/4MB 的 `.bin`/`.rom`。

### 2. 运行
- **双击 ISO**：菜单「文件 → 关联 .iso 文件」点一次（HKCU 注册表，不需要管理员），之后双击任意 ISO 直接运行。
- **拖放**：把 `.iso` 拖进窗口。
- **菜单**：文件 → 打开 ISO。
- **命令行**：`Vespera.exe D:\games\foo.iso`

### 3. 按键
| 键盘 | PS2 手柄 |
|------|----------|
| 方向键 / WASD | 十字键 + 左摇杆 |
| J / K / L / I | □ / × / ○ / △ |
| U / O | L1 / R1 |
| Q / E | L2 / R2 |
| Enter | Start |
| Space | Select（也是暂停快捷键） |
| Z / X | L3 / R3 |
| F2 | 显示/隐藏日志 |
| F5 | 重置 |
| Alt+Enter | 全屏 |

---

## 四、中文与路径说明

GUI 全程使用 Win32 **Unicode(W) API**，界面文字、菜单、日志、窗口标题均为宽字符，
不会在中文 Windows 上出现「锟斤拷」。所有跨系统边界的路径（ISO / BIOS / 记忆卡 / 日志）
都经 `vsr/platform.h` 的 `fopen_utf8` 转成 UTF-16 再调 W 版 API，**中文路径、带空格路径均可正常打开**。
拖放用 `DragQueryFileW`，文件对话框用 `GetOpenFileNameW`，.iso 关联写 HKCU 的宽字符注册表。

## 五、构建

见 [docs/BUILD.md](BUILD.md)。最简：

```bat
cd vespera
scripts\build.bat
```
产物：`build\bin\Vespera.exe`

---

## 六、关于「能跑到什么程度」

这是一个**结构完整、可编译、可运行 BIOS 引导与自制程序**的教学/工程骨架：

- 所有硬件模块都实现了真实的寄存器级接口、地址译码、时序推进与数据通路；
- EE/IOP 是解释器（不是重编译器），GS 是软件光栅器，因此**复杂 3D 商业游戏速度较慢**，且指令集覆盖以「BIOS + 常见运行时」为目标，并非逐条 100% 精确复刻全部 MMI/VU 微码编码；
- 目标是给出一份**从零独立开发**的完整、连贯、无外部依赖、语法合法、模块齐全的模拟器工程：包含设计文档、内存映射、全部源码、CMake、GUI、ISO 拖拽/双击、BIOS 流程、日志、打包与使用说明。

日志位置：`%APPDATA%\Vespera\logs\vespera_YYYYMMDD_HHMMSS.log`

---

## 七、文档索引

- [ARCHITECTURE.md](ARCHITECTURE.md) — 硬件架构 / 内存映射 / 时钟 / 中断 / 数据流
- [BUILD.md](BUILD.md) — 构建说明
- [USAGE.md](USAGE.md) — 使用说明 / 按键 / 排错
- [PACKAGING.md](PACKAGING.md) — 打包分发 / .iso 关联原理

## 八、许可与声明

- 本工程未复用任何现有模拟器内核源码，全部为独立实现。
- **不含任何 PlayStation BIOS 内容**，用户需自行提供合法获得的 BIOS 文件。
- 项目名 VESPERA（拉丁语「黄昏/暮星」）为本工程自定名称。
