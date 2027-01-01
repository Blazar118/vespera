# VESPERA 使用说明

## 三步开跑

1. **放 BIOS**：把 PS2 BIOS（2MB 或 4MB 的 `.bin`/`.rom`）放进 `Vespera.exe` 同级的 `bios\` 文件夹。
   > 也能放 `%APPDATA%\Vespera\bios\`。程序自动扫描，认常见文件名，也认任意 2/4MB 的 bin/rom。
2. **双击 ISO**：第一次点一次菜单「文件 → 关联 .iso 文件」，之后双击任何 ISO 直接运行。
   > 或者把 ISO 拖进窗口 / 用「文件 → 打开 ISO」/ 命令行 `Vespera.exe game.iso`。
3. **看画面**：视频区出图，状态栏显示 FPS 与指令计数，日志面板（F2 开关）能看实时日志。

不需要任何配置：默认 NTSC 60Hz、软件渲染开、音频开、记忆卡自动创建、快速启动开。

## 界面

| 区域 | 说明 |
|------|------|
| 上方大黑区 | 游戏画面（保持 4:3 居中缩放） |
| 底部日志面板 | 最近 20 行日志，F2 显示/隐藏 |
| 最底部状态栏 | 运行状态 / FPS / 帧数 / EE·IOP 指令数 / 当前 ISO |

菜单：
- **文件**：打开 ISO、关联 .iso、退出（Ctrl+O 快捷打开）
- **控制**：暂停/继续（Space）、重置（F5）
- **视图**：日志（F2）、全屏（Alt+Enter）
- **帮助**：关于（F1）

## 按键映射（键盘 → DualShock2）

| 键盘 | 手柄 |
|------|------|
| 方向键 / W A S D | 十字键 + 左摇杆 |
| J / K / L / I | □ / × / ○ / △ |
| U / O | L1 / R1 |
| Q / E | L2 / R2 |
| Enter | Start |
| Space | Select（也是暂停快捷键） |
| Z / X | L3 / R3 |

> 注意：Space 被设为「暂停」快捷键，游戏里需要 Select 时可用 F 区的其它键或改源码映射（见 `src/pad.cpp` 的 `vk_to_button`）。

## 命令行参数

| 参数 | 作用 |
|------|------|
| `Vespera.exe game.iso` | 直接运行该 ISO |
| `Vespera.exe --assoc` | 只做 .iso 关联后退出 |
| `Vespera.exe --no-fastboot` | 交给 BIOS 正常引导（不用 ELF 快速启动，调试用） |
| `Vespera.exe --no-audio` | 关闭音频输出 |

中文路径、带空格路径都支持。

## 记忆卡

程序自动在 `%APPDATA%\Vespera\memcards\` 创建两张 8MB 卡：
- `VesperaCard0.mc2`（插槽 1）
- `VesperaCard1.mc2`（插槽 2）

首次创建会写入 MCFS 超级块并格式化，游戏里可以直接存档。别在程序运行时删这两个文件。

## 日志与排错

日志：`%APPDATA%\Vespera\logs\vespera_YYYYMMDD_HHMMSS.log`（全量，含 Trace 级）

| 现象 | 排查 |
|------|------|
| 窗口里全是「锟斤拷」 | 说明跑的是旧版 A 版 API 的 exe，换用新编的 Unicode 版 |
| 提示「缺少 BIOS」/ `未找到 BIOS` | BIOS 没放进 `bios\`，或大小不是 2MB/4MB |
| 「无法打开 ISO」 | 不是 ISO9660 镜像；或路径含特殊字符（新版已支持中文） |
| 中文路径 ISO 打不开 | 确认用的是 Unicode 版；日志里看 `ISO 打开成功` 有没有出现 |
| 画面全黑 | 先看日志 `帧输出` 行；BIOS 阶段本来就没画面，进游戏才出图 |
| 卡在 0 FPS / 不涨指令数 | 看日志心跳行 `心跳: PC=0x...`，把该 PC 发回排查 |
| 中文菜单/日志乱码 | 同上，Unicode 版已修 |
| 没声音 | 声卡被占用；或用了 `--no-audio` |

想抓指令流：在 `src/emulator.cpp` 里把 `ee_->trace_enabled = true` 打开重新编译（很慢，仅调试），日志会逐条打印 `PC: 指令码 寄存器`。

## 性能预期与优化

EE/IOP 是解释器、GS 是软件光栅器、VU 是微程序解释器，追求的是**结构完整与可读性**，不是商业级速度。
- BIOS 引导、自制程序、2D/简单 3D：流畅；
- 复杂 3D 商业游戏：较慢，属正常现象。

已内置的性能措施：
- **空转快进**：游戏等 VBlank / 等 DMA 时的自跳等待循环不再逐条执行，检测到后把剩余周期一次性补齐（含「含写内存指令的计算循环不快进」保护，避免跳掉真实运算）。基准：空转 60 帧从 2.5 秒降到 0.000 秒。
- **真实 FPS 统计**：按 0.5 秒窗口计算（旧版误用累计帧数，数字会一路虚涨到 57.9，是假象）。
- **60/50Hz 帧节流**：比实时快时 sleep，慢时不额外拖后腿，CPU 不再空烧。
- **编译优化**：`-O3 -ffast-math -funroll-loops -DNDEBUG`，Release 下 Trace/Debug 日志编译期剔除（热路径零开销）。
- **帧缓冲批量拷贝**：PSMCT32 且行宽一致时按行 memcpy，避免每帧 30 万次逐像素读取。
- **显示兜底**：BIOS 还没设置 DISPLAY1 时按 640×480 输出，不会出现 1×1 黑块。

想看真实性能：状态栏 `FPS` 每秒更新；日志里也有 `FPS=... EE周期... 指令...` 行。
想开逐指令追踪：CMake 加 `-DVSR_TRACE=ON` 重编（会非常慢，仅排错）。
跑基准：`tools/bench.cpp` 单独编译运行即可看 MIPS 与空转快进效果。

## 常见问题

**Q：需要装运行库吗？**
不用，exe 静态链接（`-static`），单文件可跑。

**Q：BIOS 从哪来？**
需自行从合法拥有的 PS2 主机提取，本工程不含任何 BIOS 内容。

**Q：能用手柄吗？**
当前版本是键盘映射；接真实手柄需要在 `src/pad.cpp` 里加 XInput/DirectInput 后端（接口已留好 `key_down/key_up`）。

**Q：想改分辨率/倍率？**
`Config::scale`、`Config::frame_skip` 在 `include/vsr/config.h`，改默认值重编即可。

**Q：怎么重新编译？**
双击 `scripts\build.bat`，详见 [BUILD.md](BUILD.md)。

## 文档索引

- [README.md](README.md) — 项目介绍与模块清单
- [ARCHITECTURE.md](ARCHITECTURE.md) — 硬件架构 / 时钟 / 中断 / 数据流
- [BUILD.md](BUILD.md) — 构建说明
- [PACKAGING.md](PACKAGING.md) — 打包分发与文件关联原理
- 本文件 — 使用说明
