# Build Vespera with a MinGW-w64 / w64devkit toolchain.
# Usage:  .\build.ps1            (uses g++ from PATH or %VSR_MINGW%)
#         .\build.ps1 -TC "C:\path\to\w64devkit\bin"
param([string]$TC = $env:VSR_MINGW)
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot

if (-not $TC) {
    $g = Get-Command g++ -ErrorAction Ignore
    if ($g) { $TC = Split-Path -Parent $g.Source }
}
if (-not $TC -or -not (Test-Path -LiteralPath (Join-Path $TC 'g++.exe'))) {
    Write-Error 'g++ not found. Put w64devkit/mingw64 bin on PATH or pass -TC <dir>.'
    exit 1
}
$GXX     = Join-Path $TC 'g++.exe'
$WINDRES = Join-Path $TC 'windres.exe'

$obj = Join-Path $PSScriptRoot 'build\obj'
$bin = Join-Path $PSScriptRoot 'build\bin'
if (Test-Path -LiteralPath $obj) { Remove-Item -LiteralPath $obj -Recurse -Force }
New-Item -ItemType Directory -Path $obj -Force | Out-Null
New-Item -ItemType Directory -Path $bin -Force | Out-Null

$cflags = @('-std=c++17','-O3','-DNDEBUG','-fno-strict-aliasing','-Iinclude','-c')
$objs = @()
$units = @(Get-ChildItem -LiteralPath (Join-Path $PSScriptRoot 'src') -Filter *.cpp -File) +
         @(Get-ChildItem -LiteralPath (Join-Path $PSScriptRoot 'src\gui') -Filter *.cpp -File)
foreach ($u in $units) {
    $out = Join-Path $obj ($u.BaseName + '.o')
    & $GXX @cflags $u.FullName -o $out; if ($LASTEXITCODE -ne 0) { exit 1 }
    $objs += $out
}
$res = Join-Path $obj 'resource.o'
& $WINDRES (Join-Path $PSScriptRoot 'src\gui\resource.rc') -I $PSScriptRoot -O coff -o $res
if ($LASTEXITCODE -ne 0) { exit 1 }
$objs += $res

$exe = Join-Path $bin 'Vespera.exe'
& $GXX @objs '-mwindows' '-s' '-luser32' '-lgdi32' '-lshell32' '-lwinmm' '-lcomdlg32' '-lole32' -o $exe
if ($LASTEXITCODE -ne 0) { exit 1 }
Write-Host ("OK  " + $exe)
