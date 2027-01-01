# VESPERA 打包与分发教程

## 一、单文件分发（最简单）

`Vespera.exe` 是**静态链接**的（`-static`），不依赖任何 DLL，拷一个文件就能跑。

推荐目录结构：

```
Vespera\
├── Vespera.exe        ← 从 build\cmake\bin\ 拷出
├── bios\               ← 用户放 BIOS（程序自动扫描，相对 exe 目录）
│   └── scph10000.bin
├── memcards\           ← 可选：不放也行，程序会在 %APPDATA% 自动建
├── docs\               ← 可选：README / 使用说明
└── (双击任意 .iso)
```

程序第一次运行会自动在 `%APPDATA%\Vespera\` 下创建：
```
Vespera\
├── bios\
├── memcards\
│   ├── VesperaCard0.mc2   ← 8MB，自动格式化，游戏可存档
│   └── VesperaCard1.mc2
└── logs\
    └── vespera_20261115_181234.log
```

> **BIOS 不含在分发包里** —— 出于版权，用户需自行提供合法获得的 BIOS 文件。

## 二、制作安装包（可选）

### 方案 A：绿色压缩包
把上面的 `Vespera\` 目录整个打成 zip，附带一份「把 BIOS 放进 bios 文件夹」的说明即可。

### 方案 B：用 Inno Setup 做安装程序

1. 装 [Inno Setup](https://jrsoftware.org/isdl.php)（免费）。
2. 新建脚本 `VesperaSetup.iss`：

```iss
[Setup]
AppName=VESPERA
AppVersion=1.0.0
DefaultDirName={autopf}\VESPERA
DefaultGroupName=VESPERA
OutputDir=.\output
OutputBaseFilename=VesperaSetup
Compression=lzma2
SolidCompression=yes
ArchitecturesAllowed=x64
ArchitecturesInstallIn64BitMode=x64

[Files]
Source: "Vespera.exe"; DestDir: "{app}"
Source: "docs\*"; DestDir: "{app}\docs"; Flags: ignoreversion recursesubdirs

[Dirs]
Name: "{app}\bios"
Name: "{app}\memcards"

[Icons]
Name: "{group}\VESPERA"; Filename: "{app}\Vespera.exe"
Name: "{autodesktop}\VESPERA"; Filename: "{app}\Vespera.exe"

[Registry]
; 关联 .iso（HKCU，不需要管理员）
Root: HKCU; Subkey: "Software\Classes\.iso"; ValueType: string; ValueData: "Vespera.ISO"
Root: HKCU; Subkey: "Software\Classes\Vespera.ISO"; ValueType: string; ValueData: "VESPERA PS2 光盘镜像"
Root: HKCU; Subkey: "Software\Classes\Vespera.ISO\shell\open\command"; ValueType: string; ValueData: """{app}\Vespera.exe"" ""%1"""

[Run]
Filename: "{app}\Vespera.exe"; Description: "立即运行 VESPERA"; Flags: nowait postinstall skipifsilent
```

3. 编译生成 `VesperaSetup.exe`。安装后双击 ISO 即可。

> 也可以在程序里点 **文件 → 关联 .iso 文件**，效果一样（写的是 HKCU，普通权限即可）。

## 三、校验发布包

发布前跑一遍：

```bat
build\bin\selftest.exe
```
输出 `27 通过, 0 失败` 即核心逻辑正常。

再手动验证：
1. 把 BIOS 放进 `bios\`，启动 `Vespera.exe`，标题栏/菜单中文显示正常（不是「锟斤拷」）。
2. 拖一个 ISO 进窗口，状态栏从「已停止」变「运行中」，日志面板出现 `ISO 打开成功`。
3. 中文路径的 ISO（例如 `D:\游戏\最终幻想.iso`）能正常载入 —— 已用 W 版 API 保证。

## 四、文件关联原理（双击 ISO）

```
Shell 双击 foo.iso
  → 查 HKCU\Software\Classes\.iso → ProgID = Vespera.ISO
  → 查 Vespera.ISO\shell\open\command
  → 执行  "C:\...\Vespera.exe" "D:\games\foo.iso"
  → WinMain 用 CommandLineToArgvW 取宽字符参数 → 转 UTF-8
  → MainWindow::create(iso_arg) → open_iso() → mount_iso() → start()
```

全程 UTF-16 → UTF-8，中文路径不会丢字节。

## 五、版本号 / 更新

- 版本号写在 `src/gui/resource.rc` 的 `VERSIONINFO` 与 `CMakeLists.txt` 的 `project()`。
- 重新构建：双击 `scripts\build.bat`，或 `cmake --build build/cmake`。
- 记忆卡文件跨版本兼容（就是一块 8MB 的原始扇区镜像），升级不用删。
