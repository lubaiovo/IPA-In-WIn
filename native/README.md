# 原生核心

这里是真正运行应用的部分：C++20 写的运行器 `ipa-runner.exe`，加上两个跑在 iOS 那一侧的组件。应用和 iOS 17.3.1（21D61）的原版系统库都是 ARM64 机器码，用 dynarmic 翻译成 x86-64 执行；它们往下发的系统调用、Mach 消息、图形和声音，由这里的代码接住。

只想用的话，打开应用库 IPA Studio 就行，见[使用教程](../docs/USAGE.md)。这一页写给想直接用运行器、或者想改代码的人，内容对应 2026-12-29 的第六百四十阶段。

## 能做什么

- **启动。** 从原版 dyld 开始走完整的启动过程，打开一个解密过的 arm64 或 arm64e 应用包。IPA 和系统库都不改。
- **内核层。** 内存、线程、Mach 消息、文件、信号、套接字等，按 [xnu-10002.81.5](https://github.com/apple-oss-distributions/xnu/tree/xnu-10002.81.5) 的源码实现。遇到没实现的接口就停下，报出名字，不返回假数据。
- **图形。** Metal 转成 Direct3D 12，编译好的着色器（AIR）转成 DXIL。应用自带的 1257 个着色器库里有 3376 个函数，能翻 3367 个；237 个内置 Core Image 滤镜，227 个画得出来，10 个跳过。OpenGL ES 和 WebGL 由系统自己的库转成 Metal，再走同一条路。
- **网页、视频和声音。** WKWebView、网页里的 WebGL 和视频、AVPlayer、音频播放、H.264 编码都用小程序验证过。
- **输入和电脑的功能。** 鼠标当触摸，滚轮当滑动，电脑键盘和中文输入法直接打字，文字和图片可以和 Windows 互相复制。在游戏窗口里按 F2 可以摆键位（`src/key_overlay.cpp`）。拖放、麦克风、相机、局域网监听默认都关，在设置或应用详情里打开。语言、地区、时区、电量、定位由电脑或设置给出。

真实应用各能走到哪、帧率多少，见[首页的表格](../README.md)。

## 组成

| 位置 | 内容 |
| --- | --- |
| `src/macho.cpp`、`loader.cpp`、`exec.cpp` | 读 Mach-O，装载，启动 dyld |
| `src/cpu.cpp`、`translations.cpp`、`dynarmic_ext/` | ARM64 翻译、翻译缓存，和给 dynarmic 加的指令 |
| `src/guest_memory.cpp`、`kernel.cpp`、`mig.cpp`、`bsd.cpp` | 内存、Mach 对象、Darwin 系统调用 |
| `src/kernel_files.cpp`、`root_volume.cpp` | 应用的数据文件夹，只读的系统卷 |
| `src/d3d12_*.cpp`、`air_*.cpp`、`metallib.cpp` | Metal 的资源、命令和着色器 |
| `src/audio_output.cpp`、`audio_input.cpp`、`microphone.cpp` | 声音输出和录音 |
| `src/media_decoder.cpp`、`media_encoder.cpp`、`vt_encode.cpp` | 音视频解码，视频编码 |
| `src/camera*.cpp`、`guest/capture/` | 电脑摄像头，和系统相机服务认得的采集插件 |
| `src/key_map.cpp`、`window_drop.cpp`、`mdns.cpp` | 键位映射，拖放，局域网服务发现 |
| `guest/shim/` | IPAShim：装进应用进程的桥接库，接 Metal、声音等 |
| `guest/scenehost/` | SceneHost：代替 SpringBoard 的窗口宿主，也答一部分系统服务 |

运行器、IPAShim 和 SceneHost 之间有桥接版本号，三个要一起编译、一起换。

## 编译

要先装 Visual Studio 2022、Python 3.12 以上、7-Zip 和 [TheosMake](https://github.com/lubaiovo/TheosMake)（带 iPhoneOS 16.5 SDK）。怎么装、怎么设环境变量，见[编译教程](../docs/BUILD_WINDOWS.md)。在仓库根目录打开 PowerShell：

```powershell
Set-ExecutionPolicy -Scope Process Bypass
py -3 -m venv .venv
.\.venv\Scripts\python.exe scripts\prepare_source_deps.py
.\scripts\build_native.ps1
.\.venv\Scripts\python.exe scripts\build_guest_shim.py --formal
.\.venv\Scripts\python.exe scripts\build_scene_host.py
```

做完会有 `.build/native/Release/ipa-runner.exe`、`.build/native-guest/IPAShim.dylib` 和 `.build/native-guest/SceneHost.app/`。`--formal` 的意思是写到正式位置，不加它脚本会拒绝执行。

## 跑一个样例

先[准备好 iOS 系统文件](../docs/IOS_RESOURCES.md)。下面这个样例是一个很小的 C 程序（[dyld_probe.c](../samples/native/dyld_probe.c)），用来确认 dyld 和系统库能不能启动：

```powershell
.\.venv\Scripts\python.exe scripts\build_native_dyld_sample.py
.\.build\native\Release\ipa-runner.exe .build\native-tests\signed\NativeDyld.app --dyld-cache .build\dyld-cache\iPhone16,2-21D61\dyld_shared_cache_arm64e --dyld-start --report .build\reports\example.json
$LASTEXITCODE
```

正常时会打印下面两行，退出码是 7（样例自己定的，不是出错）：

```text
real-dyld: initializer
real-dyld: main
```

带界面的应用要经过 SceneHost 打开，命令见[使用教程的“命令行”一节](../docs/USAGE.md#命令行)。

## 跑回归

| 命令 | 查什么 | 需要系统文件 |
| --- | --- | --- |
| `scripts\build_native_samples.py`，再 `tests\verify_native.py` | 装载、线程、原子指令、出错时能不能停对地方、D3D12 基本绘制，共 29 项 | 不需要 |
| `tests\verify_translator.py --seeds 6` | 随机生成 ARM64 函数，用两种翻译方式各跑一遍，结果要相同 | 不需要 |
| `tests\verify_native_dyld.py --shim .build\native-guest\IPAShim.dylib` | 完整回归：先跑上面的 29 项，再用几百个小程序查内核、图形、声音、界面、网页 | 需要 |

都用 `.\.venv\Scripts\python.exe` 执行。完整回归前先设 `$env:IPA_D3D12_WARP = '1'`，改用软件渲染，结果不受显卡影响。我这台电脑（Intel CPU）跑一遍完整回归大约 28 分钟。没装 PowerShell 7 时有一项 CMS 签名检查会标成 `SKIP`，但仍算在总数里。

完整回归里有几项要用这个仓库里没有的资料（手机上取的设备树、固件里原样的信任缓存），没有就跳过，总数会少一些。完整回归到现在都是在开发目录里跑的，还没有在这个仓库的新副本里从头跑过一遍。

各项检查最近一次的结果写在[发布验证](../docs/RELEASE_CHECK.md)。

## 已知限制

- 只能打开解密过的 arm64、arm64e 应用。系统版本固定在 17.3.1（21D61），换别的版本不行。
- 图形上还不支持：SwiftUI 的自定义着色器效果、人像分割滤镜（要神经网络引擎）。
- 应用问“装没装微信”这类问题，一律答没装。通知权限一律答“不允许”。`app-settings:` 链接打不开。
- 中文软键盘打不出汉字，要用电脑的输入法。
- 每个应用第一次启动要现场翻译代码和着色器，会慢一些。
- 应用用当前 Windows 用户的权限运行，不是安全沙箱。
- 没有验证过的：应用登录以后的功能；真人连续使用 20 分钟；真摄像头、真麦克风和实体手柄；AMD 和 Intel 显卡；ARM 版 Windows。
- 样例通过，只说明那条路径是对的，不等于用到它的应用就能用。

## 怎么往前推进

1. 看应用停在哪。日志里 `stopped:` 那一行会写出缺的接口。
2. 写一个最小的样例，只复现这一件事，放进 `samples/native/`。
3. 查对应版本的源码，弄清编号、参数、结构、错误码和引用什么时候释放。常用的入口：系统调用看 `bsd/kern/syscalls.master`，Mach trap 看 `osfmk/kern/syscall_sw.c`，MIG 消息看 `osfmk/mach/*.defs`，处理器特性看 `osfmk/arm/cpu_capabilities.h`。
4. 按通用行为实现，在注释里写明依据。不给某个应用开小灶。
5. 把样例接进回归，再把回归跑一遍。改了翻译器，另外跑随机对照。

提交前的要求见 [CONTRIBUTING.md](../CONTRIBUTING.md)，每一阶段改了什么见 [CHANGELOG.md](../CHANGELOG.md)。
