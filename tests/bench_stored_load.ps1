# Builds bench_stored_load.cpp and stored_blocks.cpp against one Dynarmic. ASCII only: Windows PowerShell reads it.
# -Source DIR (the tree with src and externals) -Library DIR (dynarmic.lib and the others below it) -Out DIR [-Index] [-Only NAME]
param([Parameter(Mandatory)][string]$Source, [Parameter(Mandatory)][string]$Library, [Parameter(Mandatory)][string]$Out,
      [switch]$Index, [string[]]$Only = @('bench_stored_load', 'stored_blocks'))
$ErrorActionPreference = 'Stop'
(Get-Process -Id $PID).PriorityClass = 'Idle'
$root = Split-Path $PSScriptRoot -Parent
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul 2>nul && set" | ForEach-Object { if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] } }
$null = New-Item -ItemType Directory -Force $Out
$Out = (Resolve-Path $Out).Path
$externals = Join-Path $root '.build/native-deps/dynarmic-a41c380/externals'
$libs = foreach ($name in 'dynarmic.lib', 'mcl.lib', 'fmt.lib', 'Zydis.lib', 'Zycore.lib') {
    (Get-ChildItem $Library -Recurse -Filter $name | Select-Object -First 1).FullName
}
Set-Location $Out
foreach ($n in $Only) {
    $defines = @(); if ($Index) { $defines += '/DSTORED_INDEX' }
    & cl /nologo /std:c++20 /O2 /EHsc /MD /utf-8 /Zc:__cplusplus @defines "/Fe$n.exe" "$PSScriptRoot/$n.cpp" "/I$Source/src" "/I$externals/mcl/include" "/I$externals/fmt/include" @libs advapi32.lib user32.lib mincore.lib psapi.lib
    if ($LASTEXITCODE) { exit 1 }
}
