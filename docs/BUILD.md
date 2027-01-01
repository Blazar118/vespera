# VESPERA 构建说明

## 环境要求

- Windows 7 / 8 / 10 / 11（x64）
- C++17 编译器：MinGW-w64 (GCC ≥ 9) 或 MSVC (VS2019+)
- CMake ≥ 3.16

工程已经**自带便携工具链**，位于 `third_party/`：
- `third_party/tc/w64devkit/` —— MinGW-w64 GCC 16.2（g++ / windres / mingw32-make）
- `third_party/cmake-full/` —— CMake 3.31.6

所以**不装任何东西也能构建**，直接双击 `scripts/build.bat`。

## 方式一：一键脚本（推荐）

```
双击 scripts\build.bat
```

脚本会：
1. 优先用工程内便携工具链；
2. 把临时目录指到工程内（避免系统 Temp 权限问题）；
3. 配置 CMake → 编译 → 产出 `build\bin\Vespera.exe`。

没有便携 CMake 时，脚本会退化成直接 `g++` 全量编译，产物一样。

## 方式二：手动 CMake（便携工具链）

```bat
cd vespera
set TC=%CD%\third_party\tc\w64devkit\bin
set CM=%CD%\third_party\cmake-full\bin\cmake.exe
set PATH=%TC%;%PATH%
set TMP=%CD%\build\tmp
set TEMP=%TMP%

%CM% -S . -B build/cmake -G "MinGW Makefiles" ^
  -DCMAKE_CXX_COMPILER=%TC%/g++.exe ^
  -DCMAKE_MAKE_PROGRAM=%TC%/mingw32-make.exe ^
  -DCMAKE_RC_COMPILER=%TC%/windres.exe

%CM% --build build/cmake -j 4
```

> 注意：传给 CMake 的编译器路径用**正斜杠**，否则 `\U` 会被当成转义字符报错。

## 方式三：系统已装 CMake + MinGW

```bat
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build -j
```

## 方式四：MSVC

```bat
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

## 可选开关

| 开关 | 作用 |
|------|------|
| `-DVSR_CONSOLE=ON` | 额外编一个无窗口的 `VesperaConsole.exe`（自检用） |
| `-DVSR_TRACE=ON` | 打开全局 Trace 日志（很慢，仅排错） |

## 目录里哪些是构建产物

- `build/cmake/` —— CMake 中间文件，可删
- `build/bin/Vespera.exe` —— 最终程序（**静态链接，单文件可分发**）
- `build/bin/selftest.exe` —— 核心自检（手动编译，见下）

## 手动编译并运行自检

```bat
set TMP=%CD%\build\tmp & set TEMP=%TMP%
g++ -std=c++17 -O2 -Iinclude ^
  src/logger.cpp src/bus.cpp src/ee.cpp src/vu.cpp src/gs.cpp src/iop.cpp ^
  src/spu2.cpp src/cdvd.cpp src/isofs.cpp src/pad.cpp src/memcard.cpp ^
  src/dmac.cpp src/config.cpp src/bios.cpp src/emulator.cpp ^
  tools/selftest.cpp -o build/bin/selftest.exe
build\bin\selftest.exe
```

自检覆盖：寄存器布局、地址折叠、EE/IOP 复位、RAM 读写、MIPS 指令执行、
分支延迟槽、GS 光栅、SPU2 采样、手柄、ISO9660 解析、VU 微程序启停。
全部通过时输出 `27 通过, 0 失败`。

## 常见构建问题

| 现象 | 原因 / 解决 |
|------|------------|
| `Cannot create temporary file ... Permission denied` | 系统 Temp 被限权，把 `TMP`/`TEMP` 指到工程内（脚本已处理） |
| `Invalid character escape '\U'` | CMake 路径用了反斜杠，改正斜杠 |
| `VSR_CONSOLE` 下重复 main | 控制台目标单独编译，不要和 GUI 目标混编 |
| `windres` 找不到 manifest.xml | `--include-dir=src/gui` 必须带 |
