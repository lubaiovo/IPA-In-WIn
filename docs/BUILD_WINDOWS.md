# Windows 编译教程

## 1. 安装工具

- Windows 10 / 11 x64，支持 Direct3D 12 的显卡，或使用 WARP 软件渲染。
- [Visual Studio 2022 / Build Tools](https://visualstudio.microsoft.com/downloads/)：勾选“使用 C++ 的桌面开发”，安装 MSVC x64/x86、Windows SDK、CMake 和 Ninja。构建脚本用 `vswhere` 找 `Microsoft.VisualStudio.Component.VC.Tools.x86.x64`，CMake 和 Ninja 用 VS 自带的。编译和测试着色器找 `Windows Kits\10\bin\<版本>\x64\dxc.exe`，打发布包取 `Windows Kits\10\Redist\D3D\x64`。
- [Python](https://www.python.org/downloads/windows/) 3.12 或更新版本，加入 PATH。
- [7-Zip](https://www.7-zip.org/)，默认安装到 `C:\Program Files\7-Zip`。要能读 APFS（`7z i` 输出里有 `APFS`），`build_studio.ps1` 也用它解压 Qt。
- [TheosMake](https://github.com/lubaiovo/TheosMake)：打开管理器安装环境，运行 `theosmake doctor` 检查。编客体样例、`IPAShim.dylib` 和 `SceneHost.app` 时用它的 iOS clang、`ldid` 和 iPhoneOS SDK。
- 打发布包还要装 64 位 [Git for Windows](https://git-scm.com/download/win)：从它的 `ucrt64\share\licenses` 取 Qt 和 7-Zip 的许可证文本。

源码放在较短目录，例如 `C:\src\IPAStudio`，不要放在用户目录（`C:\Users\用户名`）里编译和打包，发布包自查会拒绝个人路径。准备系统文件全新下载时约需 30 GB 空闲空间，准备完约占 15 GB；再留出编译输出和应用的空间。

## 2. Python 与源码依赖

在项目根目录打开 PowerShell：

```powershell
Set-ExecutionPolicy -Scope Process Bypass
py -3 -m venv .venv
.\.venv\Scripts\python.exe scripts\prepare_source_deps.py
```

脚本下载并校验三份归档：`dynarmic-a41c380.tar.gz`、`boost_1_86_0.tar.gz`（只解出头文件和许可证）、`miniz-3.1.2.zip`。解到 `.build/native-deps/` 下的 `dynarmic-a41c380`、`boost_1_86_0`、`miniz`，运行 `scripts/patch_dynarmic.py` 应用修改。已有归档时加 `--archives C:\downloads\ipa-deps`，校验相同。脚本只接管自己建的依赖目录，已有同名目录但没有标记会报 `Unmanaged dependency exists`。

其余依赖由构建脚本自动下载和校验：

- `build_native.ps1` 先运行 `prepare_d3d12_sdk.py` 取 Direct3D 12 Agility SDK 1.614.1 和 WARP 1.0.23，再下载 PowerVR 解码文件、detex、astc-encoder 5.3.0。它要求 `.build/native-deps/dynarmic-a41c380`、`boost_1_86_0\boost`、`miniz\miniz.c` 已就位。
- `build_studio.ps1` 找不到 Qt 时下载 Qt Base 6.8.3（SHA-1 校验）到 `.build/native-deps/dl/qtbase-6.8.3-msvc.7z`，用 7-Zip 解到 `.build/native-deps/qt`；也可用 `-QtRoot` 指定已有 Qt 6 MSVC SDK。
- `build_zbitmap.ps1` 下载固定版本的 libzbitmap 源码并编译成 `.build/tools/libzbitmap/zbitmap.dll`。

构建、回归和打包只用 Python 标准库，单独的 `tests/verify_scroll.py` 还要 numpy。`requirements-legacy.txt` 只用于早期 Python 实现。

**源码目录第一次点“下载并准备”之前，要先运行 `.\scripts\build_zbitmap.ps1`。** 找不到 `zbitmap.dll` 会停在“缺少解压组件 zbitmap.dll”，不会开始下载。发布包已带 `tools/libzbitmap/zbitmap.dll`。

## 3. 配置 TheosMake

编译客体程序时，脚本按 `THEOS_HOME`、`THEOSMAKE_HOME`、`THEOS` 找环境；都没有时在 `%LOCALAPPDATA%` 下找最新带 `toolchain\windows\iphone\bin` 的 `TheosMake*`，最后回退 `%LOCALAPPDATA%\TheosMake`。在 TheosMake 管理器里查看安装路径，例如：

```powershell
$env:THEOS_HOME = 'C:\tools\TheosMake'
$env:IPHONEOS_SDK = "$env:THEOS_HOME\theos\sdks\iPhoneOS16.5.sdk"
Test-Path "$env:THEOS_HOME\toolchain\windows\iphone\bin\clang.exe"
Test-Path "$env:THEOS_HOME\bin\ldid.exe"
Test-Path $env:IPHONEOS_SDK
```

三项都应输出 `True`。不设 `IPHONEOS_SDK` 时默认用 `<THEOS_HOME>\theos\sdks\iPhoneOS16.5.sdk`；只设置 `THEOS` 时让它指向 `theos` 目录，脚本会用它的上一级。客体组件用 iPhoneOS 16.5 SDK 编译，运行系统是 17.3.1，运行时文件按 [系统资源教程](IOS_RESOURCES.md) 准备。

## 4. 编译

在项目根目录执行：

```powershell
.\scripts\build_zbitmap.ps1
.\scripts\build_native.ps1
.\.venv\Scripts\python.exe scripts\build_guest_shim.py --formal
.\.venv\Scripts\python.exe scripts\build_scene_host.py
.\scripts\build_studio.ps1
```

`build_zbitmap.ps1` 没有参数，输出 `.build/tools/libzbitmap/zbitmap.dll`。`build_guest_shim.py` 只接受 `--formal`，输出 `.build/native-guest/IPAShim.dylib`；不带 `--formal` 只打印用法，想编一份不覆盖正式版的用 `scripts/dev/shim_staged.py`，得到 `IPAShim-staged.dylib`。`build_scene_host.py` 没有参数，输出 `.build/native-guest/SceneHost.app/`（含 `SceneHost`、`PhotoFolder`、`Info.plist`）。

### 构建脚本参数

`scripts/build_native.ps1`：

- `-Config Release|RelWithDebInfo|Debug`（默认 `Release`）；`-Clean` 先删 `.build/native/<Config>`。
- `-StageRunner` 输出 `ipa-runner-staged.exe`；再加 `-StageName s123a`（`s` + 数字 + 可选小写字母）输出 `ipa-runner-<StageName>.exe`。`-StageName` 必须配合 `-StageRunner`。
- `-RunnerOnly` 只编运行器和运行器目标；`-StageSurfaceProbe`、`-StageAirTool`、`-StageCacheProbe` 另编对应候选探针，都要求 `-RunnerOnly -StageName`。
- `-StageSymbolDirectory PATH` 把带编号构建的 PDB 放到已有目录，要求 `-RunnerOnly -StageName`。
- `-Jobs N` 并行编译数（1–32，默认 8）。

`scripts/build_studio.ps1`：

- `-QtRoot PATH` 指定已有 Qt 6 MSVC SDK，默认 `.build/native-deps/qt`。
- `-LaunchProbe` 输出离屏启动探针 `.build/studio-launch-probe/StudioLaunchProbe.exe`，不部署。
- `-StageName s123a` 输出到 `.build/studio-candidates/<StageName>`，不覆盖 `app/IPAStudio`；不能和 `-LaunchProbe`、`-InitialDevice`、`-InitialDisplay` 同用。
- `-InitialDevice PATH` 首次构建时写 `app/studio.json`（含设备状态和 `network: true`）；`-InitialDisplay PATH` 首次构建时复制成 `settings.json`。

普通构建目录是 `.build/studio`，部署到 `app\IPAStudio`：复制 `IPAStudio.exe`、`Qt6Core/Gui/Widgets/Concurrent` 四个 DLL 和 `platforms\qwindows.dll`、`platforms\qoffscreen.dll`，没有 `-StageName` 时创建 `app\apps`。两个构建脚本都经 `build_cpu.py` 运行，为桌面保留至少 10% 逻辑处理器（至少要有 2 个逻辑处理器）。

| 输出 | 位置 |
| --- | --- |
| 原生运行器 | `.build/native/Release/ipa-runner.exe` |
| 缓存检查工具 | `.build/native/Release/dyld-cache-tool.exe` |
| 客体桥接库 | `.build/native-guest/IPAShim.dylib` |
| 场景宿主 | `.build/native-guest/SceneHost.app/` |
| 解压组件 | `.build/tools/libzbitmap/zbitmap.dll` |
| Windows 应用库 | `app/IPAStudio/IPAStudio.exe` |

## 5. 准备系统文件

源码目录不带苹果系统文件。界面里的做法：确认 `build_zbitmap.ps1` 已运行、`.venv` 存在，双击 `app\IPAStudio\IPAStudio.exe`，在“环境检查”点“下载并准备”或“选择已有的固件…”。系统文件放在 `.build\dyld-cache\iPhone16,2-21D61\`，运行器旁的小文件放在 `.build\native\Release\`。

命令行入口是 `scripts/setup_ios.py`：

- `setup_ios.py`：从苹果官网下载 iOS 17.3.1 固件，可中断，下次接着下。
- `setup_ios.py 固件.ipsw`：使用已有固件，不改动或删除它。
- `--repair-catalogue [固件.ipsw]`：只补内核查询表，不下载完整固件、不重建系统目录。
- `--restore-local`：只用本地副本补回运行器旁的小文件，不联网。
- `--replace-incomplete`：已有系统文件不完整时重新准备；默认不完整就停下。
- `--sevenzip PATH`、`--zbitmap PATH`：指定 7-Zip 或 `zbitmap.dll`；默认找 `tools/7-Zip/7z.exe`、`C:\Program Files\7-Zip\7z.exe` 和 `tools/libzbitmap`、`.build/tools/libzbitmap`、`.build/compatibility/restore-21D61/libzbitmap`。
- `--json`、`--cancel-on-stdin-eof`：给 IPA Studio 用的进度和取消协议。

`--repair-catalogue`、`--restore-local`、`--replace-incomplete` 三个模式互斥；位置参数 `ipsw` 可和 `--repair-catalogue` 一起用。退出码：成功 0，用户取消 3，失败 1。

**内核查询表 `sysctl-21D61.tsv`**：首次准备时从固件的 21D61 内核生成（73,245 字节，固定 SHA-256），放到系统目录和运行器旁。它只来自固件，不来自手机，不要发布或转发。缺了时在“环境检查”点“补齐查询表”，或运行 `setup_ios.py --repair-catalogue`；有本地固件优先用它，否则只从苹果读取 ZIP 目录和内核条目及其头部（约 18 MB）。网络不支持分段下载时会停下并提示换网络或选择已有固件，不会自动下整包。只缺运行器旁的小文件时用“补回来”或 `--restore-local`。

## 6. 验证

基础样例无需系统卷：

```powershell
.\.venv\Scripts\python.exe scripts\build_native_samples.py
.\.venv\Scripts\python.exe tests\verify_native.py
```

完整系统回归需要先准备系统资源，时间较长；WARP 使用 CPU：

```powershell
$env:IPA_D3D12_WARP = '1'
.\.venv\Scripts\python.exe tests\verify_native_dyld.py --shim .build\native-guest\IPAShim.dylib
Remove-Item Env:IPA_D3D12_WARP
```

`verify_native_dyld.py` 还接受 `--runner`、`--jobs 1..4`（默认 4）、`--only`、`--surface-probe`、`--vm-stage`、`--cache`、`--device-tree`；有些检查要本机资料（设备树、信任缓存）或 PowerShell 7，没有就跳过。随机指令对照：

```powershell
.\.venv\Scripts\python.exe tests\verify_translator.py --seeds 6
```

界面里的“试运行”需要 `NativeSceneApp.app`，可在根目录单独生成：

```powershell
.\.venv\Scripts\python.exe -c "import sys; sys.path.insert(0, 'scripts'); from build_release import test_app; print(test_app())"
```

它生成 `.build\native-tests\signed\NativeSceneApp.app`。应用库后台自检：

```powershell
$env:QT_QPA_PLATFORM = 'offscreen'
$studio = Start-Process .\app\IPAStudio\IPAStudio.exe -ArgumentList '--self-test --screenshot .build\reports\studio.png' -Wait -PassThru
Remove-Item Env:QT_QPA_PLATFORM
$studio.ExitCode
```

退出码 0 通过，2 有检查没过，1 没能启动。`IPAStudio.exe` 还接受 `--workspace PATH` 和自检用的 `--test-plugin-directory PATH`。报告在 `.build/reports/`，发布包检查见 [RELEASE_CHECK.md](RELEASE_CHECK.md)。

## 7. 打发布包

先做完第 4 节，并确认 `zbitmap.dll` 已编好：

```powershell
.\.venv\Scripts\python.exe scripts\build_release.py C:\out\IPAStudio --runner .build\native\Release\ipa-runner.exe --shim .build\native-guest\IPAShim.dylib --zip
```

参数：`output`（必须还不存在）；`--runner`、`--shim`（必需）；`--scene`（默认 `.build/native-guest/SceneHost.app`）；`--studio`（默认 `app/IPAStudio`）；`--zip` 另压成同名 zip 并打印大小和 SHA-256。

打包还需要：

- `.build\native-guest\GraphicsPrimer.app`（含 `Info.plist`、`GraphicsPrimer`、`clip.mp4`）；开发树用 `scripts/dev/graphics_prep.py` 生成，缺了 `build_release.py` 会报错。`NativeSceneApp.app` 缺了会自动用 Theos 工具链编 `samples/native/scene_app.m`。
- 本机 MSVC x64 的 VC++ 运行库、Windows SDK `Redist\D3D\x64` 的 DXC、`C:\Program Files\7-Zip`、64 位 Git for Windows 的许可证文本、当前 Python 的基础安装目录（用 `.venv` 运行时取系统 Python 运行时和许可证）。

脚本按固定清单复制，不扫描工作目录；包内含 `打开 IPA Studio.cmd`、`先看这里.txt`（内容来自 `docs/RELEASE_README.txt`）、运行器与运行库、Qt 界面、四个着色器脚本、准备脚本、7-Zip、libzbitmap 和各许可证。复制后自查：不能出现 `sysctl-21D61.tsv`、`dyld_shared_cache`、`rootfs`、`trustcache`、`img4`、`im4p`、`d84ap`、`.ipa`、`.ipsw`、`.dmg`、`.ttc`/`pingfang`、`settings.json`、`studio.json`、`.pdb`、`.sqlite`、`.csstore` 这类文件名；文件里不能出现本机用户目录；程序导入的 DLL 必须随包或是 `api-ms-*`/Windows 自带。失败会直接报错，输出目录已存在也会报错。

包内没有苹果文件、系统文件或查询表。包里有什么、怎么验证见 [RELEASE_CHECK.md](RELEASE_CHECK.md)。

## 常见问题

| 提示 | 处理 |
| --- | --- |
| 缺少 dynarmic / Boost / miniz 或 `Unmanaged dependency exists` | 运行 `prepare_source_deps.py`；已有未标记目录时换干净的依赖目录或源码副本 |
| 缺少 clang / SDK | 核对 TheosMake 路径与环境变量 `THEOS_HOME`、`THEOSMAKE_HOME`、`THEOS`、`IPHONEOS_SDK` |
| 找不到 MSVC / CMake | 安装 Visual Studio“使用 C++ 的桌面开发”组件 |
| 缺少 DXC | 安装含 `dxc.exe` 的 Windows SDK |
| Qt SDK 校验失败 / Qt 解压失败 | 删掉 `.build\native-deps\dl\qtbase-6.8.3-msvc.7z` 重试；或把 7-Zip 装到默认路径，或用 `-QtRoot` 指定已有 SDK |
| 基础回归缺少样例 | 先运行 `build_native_samples.py` |
| 没有 `zbitmap.dll` / 界面提示缺少解压组件 | 运行 `.\scripts\build_zbitmap.ps1`；发布包检查 `tools\libzbitmap` 是否被删 |
| 没有 `GraphicsPrimer.app` | 准备 `.build\native-guest\GraphicsPrimer.app`（`Info.plist`、`GraphicsPrimer`、`clip.mp4`） |
| `缺少解包工具 7-Zip` 或不能读苹果磁盘格式 | 安装新版 7-Zip 到 `C:\Program Files\7-Zip` |
| 缺少系统资源 | 按 [系统资源教程](IOS_RESOURCES.md) 准备 |
| 旧系统文件缺 `sysctl-21D61.tsv` | 在“环境检查”点“补齐查询表”，或运行 `setup_ios.py --repair-catalogue` |
