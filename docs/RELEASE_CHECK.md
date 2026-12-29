# 发布验证

更新日期：2026-12-29（第 647 阶段）。这一页写发布前查什么、怎么查，以及最近一次有记录的结果。

## 源码仓库

开发在另一个目录里进行，再同步到公开仓库：

1. `scripts/sync_open_source.py` 先列出要新增、更新、删除的文件，默认只预览，加 `--apply` 才写入；`--release-dir PATH` 指定公开仓库目录（默认 `开源文件夹`）。
2. 同步范围由脚本清单决定；`OWNED_FILES` 里的说明文件（包括 `README.md`、`AGENTS.md`、`CHANGELOG.md`、`CONTRIBUTING.md`、`FILE_INDEX.md`、`native/README.md`、`docs/`）、`SOURCE_MANIFEST.json` 和公开仓库单独维护的脚本不会被覆盖。
3. 加 `--apply` 后会自动生成 `SOURCE_MANIFEST.json`（只记相对路径和 SHA-256），并运行 `scripts/check_release.py --verify-manifest`。检查器只看 git 会提交的文件，遇到本地数据或二进制、符号链接、非 UTF-8、访问令牌或带用户名的路径、和清单不符就报错；只报文件和行号，不打印内容。

推送前再查一遍：

```powershell
python scripts/check_release.py --verify-manifest
```

> `scripts/check_release.py`、`scripts/prepare_source_deps.py`、`scripts/build_zbitmap.ps1` 在公开仓库里单独维护；在公开仓库根目录运行上面的检查。

## 发布包

给不想编译的人用的文件夹，解压就能打开。

**生成：`scripts/build_release.py`**

```powershell
.\.venv\Scripts\python.exe scripts\build_release.py 新目录 --runner 运行器.exe --shim IPAShim.dylib --zip
```

- 参数：`output`（必须还不存在）；`--runner`、`--shim`（必需）；`--scene`（默认 `.build/native-guest/SceneHost.app`）；`--studio`（默认 `app/IPAStudio`）；`--zip`（另压成同名 zip 并打印大小和 SHA-256）。
- 包内按固定清单复制：运行器、D3D12/WARP/VC++ 运行库、DXC、Python 运行时和四个着色器翻译脚本；`IPAShim.dylib`、`SceneHost.app`、`NativeSceneApp.app`、`GraphicsPrimer.app`；Qt 界面和 `app/apps/说明.txt`、`src/display_profiles.json`；`setup_ios.py` 等准备脚本；`tools/7-Zip`、`tools/libzbitmap`、`打开 IPA Studio.cmd`、`先看这里.txt`（取自 `docs/RELEASE_README.txt`）和 `licenses/` 里的各许可证。
- 生成前的依赖：`zbitmap.dll`（找 `.build/compatibility/restore-21D61/libzbitmap` 或 `.build/tools/libzbitmap`）；`GraphicsPrimer.app`（`Info.plist`、`GraphicsPrimer`、`clip.mp4`，缺了提示先运行 `scripts/dev/graphics_prep.py` 再拷过去）；`NativeSceneApp.app`（缺了用 `build_native_dyld_sample.build_system_sample` 从 `samples/native/scene_app.m` 现编）；本机 7-Zip、VC++ 运行库、Windows SDK 的 DXC、Git for Windows 的许可证文本、当前 Python 的基础安装目录。
- 复制完自查：禁止文件名含 `sysctl-21d61.tsv`、`dyld_shared_cache`、`rootfs`、`trustcache`、`img4`、`im4p`、`d84ap`、`.ipa`、`.ipsw`、`.dmg`、`.ttc`、`pingfang`、`settings.json`、`studio.json`、`.pdb`、`.sqlite`、`.csstore`；文件里不能出现本机用户目录（UTF-8、UTF-16、本地编码都查）；程序导入的 DLL 必须随包或是 `api-ms-*`/Windows 自带。

包内没有苹果文件、`sysctl-21D61.tsv` 或准备好的系统文件；系统文件由使用者从苹果官网取得。

**验证：`tests/verify_release.py`**

```powershell
.\.venv\Scripts\python.exe tests\verify_release.py 发布包目录 --probe StudioEnvironmentProbe.exe --out 新目录 --firmware 固件.ipsw --package 应用1.ipa --package 应用2.ipa
```

- 参数：`release`；`--probe`（必需，同一批界面源码编出的 `StudioEnvironmentProbe.exe`，CMake 目标在 `src/studio/CMakeLists.txt`，是 `EXCLUDE_FROM_ALL`，要单独编译）；`--out`（必需，尚不存在的新目录，放日志、`plan.json` 和 `shots/`）；`--firmware`；`--interrupt`；`--download-megabytes N`（默认 0）；`--package IPA`（可重复）；`--stay-seconds N`（默认 5）；`--network`（默认断网）。
- 运行前检查：发布包必须有 `先看这里.txt`，不能有 `.venv` 或 `app/IPAStudio/settings.json`；`--probe` 不能比 `src/studio/*.cpp`、`*.h`、`tests/studio_environment_win.cpp` 旧；必须带 `scripts/firmware_sysctls.py` 和 `licenses/` 下的 xbyak、qtbase、qt LGPL/GPL、7-Zip LGPL、boost、lzfse、dynarmic 声明；空白包不能带 `sysctl-21D61.tsv`；`--interrupt` 必须同时给 `--firmware` 且发布包没有 `.build/dyld-cache`。
- 探针是界面代码编出的测试程序，不是包里的 `IPAStudio.exe`；窗口开在不可见桌面上，环境变量只留 Windows 自带的，应用默认断网。
- 步骤：
  1. 加 `--interrupt` 时，用包里的 Python 和 `scripts/setup_ios.py --json --cancel-on-stdin-eof` 在准备途中取消两次（步骤 4、5）、强行结束两次（步骤 4、7），每次等 3 秒再操作。取消后退出码要为 3、最后事件是 `cancelled`、`.build/dyld-cache` 不留文件；强行结束后 7-Zip 要在 10 秒内松开。
  2. 启动探针，打开“环境检查”，按 `--network` 设置联网开关并记录每项结论（除“系统文件”外不能阻塞）。
  3. 给了 `--download-megabytes N` 时，从苹果官网下载至少 N MB 后停下，做两轮，第二轮接着第一轮继续下。
  4. 给了 `--firmware` 且系统文件未就绪时，用该固件走完准备（通常 9 步：检查和 7 个解包步骤加文件类型登记），再检查一次环境。
  5. 系统文件就绪后，“试运行”两次，要求通过且页面出现“已确认能打开应用”。
  6. 每个 `--package` 导入安装，打开、关闭各两次；第一次打开后关掉应用库窗口再叫回来，检查应用仍在运行且窗口恢复；每次停留 `--stay-seconds` 秒。
  7. 两个以上 `--package` 时，再同时打开两个应用，停留后分别关闭。
  8. 打开“存储空间”，记录各项占用。
- 结束且退出码为 0、给了 `--firmware` 时，再核对发布包运行器旁和系统目录 `runner/` 里的 `sysctl-21D61.tsv` 都存在且 SHA-256 正确。退出码就是探针的退出码。

**做成安装程序：`scripts/build_installer.py`、`tests/verify_installer.py`**

```powershell
.\.venv\Scripts\python.exe scripts\build_installer.py 发布包目录 IPA-Studio-0.647-Setup.exe
.\.venv\Scripts\python.exe tests\verify_installer.py IPA-Studio-0.647-Setup.exe 发布包目录 --out 新目录
```

- 程序是 `src/installer/installer.cpp`，静态链接，只用 Windows 自带的库；发布包压成 zip 接在后面，安装前先核对 SHA-256。
- 先全部解到安装文件夹里的临时文件夹，再逐个换进去；有一个换不了就全部换回来。不写注册表，除了桌面和开始菜单的快捷方式，不动安装文件夹以外的东西。
- 检查包括：全新安装逐字节对照、更新保留用户数据、文件被占用、程序开着、文件夹里有别的东西、不能装的位置、安装程序不完整或被改过、窗口操作和中途取消。
- 版本号写在 `scripts/studio_resources.py`，“关于本机”和 exe 的属性都用它。

## 有记录的结果

**当前版本（2026-12-29，第 647 阶段记录；来源为开发目录的实测日志）：**

- 发布的 0.647 是 s647（界面 s647u）。
- 完整回归 988 项，4 项没过（扬声器音调、呈现计时、输入法、应用忙时的动画；当时机器以最低优先级同时在跑别的），单独重跑全过。
- 启动崩溃：同一个样例连开 1500 次没有出现；修之前 1500 次里约 4 次。
- 键位映射 9 组、录音放音、拖放、识图、视频编码、界面 10 项、安装后准备 15 项都通过。键位映射用隐藏窗口和投递的消息检查，没有用真实的鼠标和手柄。
- 16 个真实应用断网，iPhone 13 和 iPad 横屏 240 Hz 两种设置共 32 次，31 次有画面；差的一次是 QQ 90 秒没有退出，之后连开 4 次都正常。
- 登山赛车、水果忍者、愤怒的小鸟联网各开 4 分钟没有停。
- 相机、联网连用 40 分钟、240 Hz 跑分这次没有重跑，下面是 0.640 的结果：相机 11 项通过；哔哩哔哩联网反复进出视频和直播间 40 分钟，96 轮没有故障；一个 Unity 小游戏的对战画面平均每秒 233 帧。点进视频仍要约 1 秒。

**发布包从头走一遍（2026-12-29，0.640，用安装程序装出来的那份）：** 全部通过。准备途中取消两次、强行结束两次都收拾干净；从苹果官网下载两段，第二段接着第一段；用现成的固件准备系统文件约 3 分半，途中最多占 17.7 GB（不含固件本身），准备好以后 14.1 GB；试运行两次、装两个应用、各开关两次、两个一起开都正常。没有用程序自己把 8.13 GB 从头下到尾。

## 实测环境

| 项目 | 测试环境 |
| --- | --- |
| 操作系统 | Windows 10 64 位（19045） |
| 处理器、显卡 | Intel x86-64；回归用 Direct3D 12 WARP，应用实测用 NVIDIA RTX 4060 笔记本显卡 |
| 构建工具 | MSVC、Python 3.14.10（当前 `.venv`）、Qt 6.8.3、TheosMake |

## 没有验证的

- 没有在一份全新的仓库副本上从准备依赖开始编译；上面的回归结果来自开发目录和试用版记录，不是在发布包里重新跑出来的。
- 安装程序和发布包只在一台电脑上走过，没有在没装过开发工具的真机、Windows 11、AMD 或 Intel 显卡上试过。
- 程序没有数字签名，Windows 第一次打开会提示。
- 打开“本地网络”后让另一台设备连进来、点对点语音、iPad 240 Hz、IPv6 回环载荷没有测；局域网服务发现只在 Windows 回环验证过，没在真实局域网测过。
- 实体手柄、真实麦克风、真实摄像头、从资源管理器拖文件没有测；键位映射、拖放、录音和相机只用自己写的样例验证过。
- 应用登录以后的功能没有验证；各应用能走到哪见 [README](../README.md) 的表格。
