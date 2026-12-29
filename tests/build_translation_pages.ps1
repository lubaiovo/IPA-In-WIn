# Run from the project root after build_native.ps1 for the same revision.
param([switch]$Baseline, [switch]$Review)
$ErrorActionPreference = 'Stop'
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
cmd /c "`"$vcvars`" >nul 2>nul && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
}
$lib = '.build/native/Release/dynarmic'
$flags = @()
$stage = 's849'
$extra = @()
if ($Review) {
    $flags += '/DHISTORY_REVIEW'
    $stage = 's1468'
    $src = '.build/native/Release/CMakeFiles/ipa-runner.dir/src'
    $extra = @("$src/guest_memory.cpp.obj", "$src/file_page.cpp.obj", "psapi.lib")
}
if ($Baseline) { $flags += '/DPAGES_BASELINE'; $stage = 's847' }
$out = ".build/pages-$stage"
New-Item -ItemType Directory -Force $out | Out-Null
$obj = ".build/native/Release/CMakeFiles/ipa-runner.dir/src"
cl /nologo /std:c++20 /O2 /Gy /MD /EHsc /utf-8 /DNOMINMAX /Inative/src /I.build/native/Release /I.build/native-deps/dynarmic-a41c380/src @flags "/Fo$out/" "/Fe$out/pages.exe" tests/bench_translation_pages.cpp @extra "$obj/translations.cpp.obj" "$obj/code_signature.cpp.obj" "$obj/entitlements.cpp.obj" "$obj/cf_plist.cpp.obj" "$obj/cms_agility.cpp.obj" "$obj/macho.cpp.obj" "$lib/src/dynarmic/dynarmic.lib" "$lib/externals/zydis/Zydis.lib" "$lib/externals/zydis/zycore/Zycore.lib" "$lib/externals/mcl/src/mcl.lib" "$lib/externals/fmt/fmt.lib" onecore.lib bcrypt.lib crypt32.lib /link /opt:ref
if ($LASTEXITCODE) { throw 'page benchmark build failed' }
