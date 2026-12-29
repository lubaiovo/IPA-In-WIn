# 从 Apple 固件准备 iOS 系统资源

当前版本对应 **iPhone16,2（iPhone 15 Pro Max）、iOS 17.3.1、21D61**。系统文件只从苹果官网的固件里提取，保存在自己的 `.build/` 目录。本项目不提供或转发苹果的系统文件，也不链接苹果以外的下载来源。

## 需要什么

- 苹果官方固件 `iPhone16,2_17.3.1_21D61_Restore.ipsw`，大小 **8,134,184,261 字节**，SHA-256：

  ```text
  696bb586dfe81b91b8690062826c8e8b2626074de1fb182e6e883550a2eb9fea
  ```

  脚本先核对它是 iOS 17.3.1（21D61）、支持 iPhone16,2、大小正好；准备时再核对整个 IPSW 和各镜像的摘要，不符就停下并清掉没做完的结果。

- Windows 10 / 11 64 位，以及 [编译教程](BUILD_WINDOWS.md) 里的 Python、7-Zip（要能读 APFS，`7z i` 输出含 `APFS`）。
- 源码目录先运行一次 `.\scripts\build_zbitmap.ps1`，生成 `.build/tools/libzbitmap/zbitmap.dll`；发布包已带 `tools/libzbitmap/zbitmap.dll`。缺少时会提示“缺少解压组件 zbitmap.dll”。
- 磁盘空间：全新下载固件时约 29.61 GB（20 GiB 工作空间加未下完的固件），已有完好的固件时约 21.47 GB（实测解包最多同时占 17.4 GB）；准备完约占 15 GB。不要放在 FAT32 磁盘上。

## 从苹果下载

在 IPA Studio 的“设置 → 环境检查”里点“复制下载地址”，或直接用苹果地址：

```text
https://updates.cdn-apple.com/2024WinterFCS/fullrestores/052-41172/862B5126-5F46-49BB-9437-28B5BEE781D5/iPhone16,2_17.3.1_21D61_Restore.ipsw
```

用浏览器下载好后，在环境检查里点“选择已有的固件…”选中它，原文件不会被改动或删除。也可以点“下载并准备”让程序从同一地址下载、核对；自己下载的固件在准备成功后会被删除，自己选的保留。下载可以随时停，下次接着下。

## 最省事的做法

在“设置 → 环境检查”里点“下载并准备”即可，界面和命令行用的是同一套脚本。命令行的等价入口：

```powershell
# 自动从苹果下载并准备（可中断，下次接着下）
.\.venv\Scripts\python.exe scripts\setup_ios.py

# 使用已下载的固件（不改动或删除它）
.\.venv\Scripts\python.exe scripts\setup_ios.py 'D:\下载\iPhone16,2_17.3.1_21D61_Restore.ipsw'

# 只补旧系统目录缺少的内核查询表
.\.venv\Scripts\python.exe scripts\setup_ios.py --repair-catalogue
.\.venv\Scripts\python.exe scripts\setup_ios.py --repair-catalogue 'D:\下载\iPhone16,2_17.3.1_21D61_Restore.ipsw'
```

其他参数：`--restore-local` 只用本地副本补回运行器旁的小文件，不联网；`--replace-incomplete` 已有系统文件不完整时重新准备（默认停下）；`--sevenzip PATH`、`--zbitmap PATH` 指定工具位置；`--json`、`--cancel-on-stdin-eof` 给界面调用用。`--repair-catalogue`、`--restore-local`、`--replace-incomplete` 互斥；位置参数 `ipsw` 可以和 `--repair-catalogue` 一起用。退出码 0 成功、3 取消、1 失败。

`setup_ios.py` 比手动脚本多做这些事：下载和续传；在 `.build\dyld-cache\preparing` 准备好后整目录换名；把四个小文件复制到运行器旁；成功后删除自己下载的固件；约 15 秒的文件类型登记；同一时间只允许一个准备任务。

## 手动准备全部系统文件

先装好 7-Zip，留出约 20 GB 以上可用空间，在项目根目录执行：

```powershell
.\scripts\build_zbitmap.ps1
.\.venv\Scripts\python.exe scripts\prepare_system_files.py '.build\firmware\iPhone16,2_17.3.1_21D61_Restore.ipsw' '.build\dyld-cache\iPhone16,2-21D61' --zbitmap .build\tools\libzbitmap\zbitmap.dll
Move-Item '.build\dyld-cache\iPhone16,2-21D61\runner\*' '.build\native\Release\'
```

输出目录必须还不存在。`prepare_system_files.py` 会核对 IPSW 和两个系统镜像的摘要，任何一步不符都会停下并清掉结果，不会删除你的固件；固态硬盘上约需几分钟。手动方式不会自动登记文件类型，可按 [使用教程](USAGE.md)的命令行一节运行一次 `--build-launch-services`。

## 准备了什么

脚本按 `BuildManifest.plist` 找这些内容：

| 固件条目 | 得到的文件 | 用途 |
| --- | --- | --- |
| `OS` | `rootfs.tar`、`dyld` | 基础系统卷（只保留系统目录，保留权限、时间、符号链接和硬链接） |
| `Cryptex1,SystemOS` | `dyld_shared_cache_arm64e*`、`root/`、`cryptex-modes.tsv`、`cryptex-symlinks.tsv` | 系统库共享缓存、WebKit 等框架资源和 `usr/lib` 下的独立库 |
| `Cryptex1,SystemTrustCache` | `runner/cryptex.trustcache` | Cryptex 信任缓存 |
| `StaticTrustCache` | `runner/StaticTrustCache.img4` | 系统卷静态信任缓存；套了 `IMG4` 外壳，不带设备专属签名清单 |
| `DeviceTree.d84ap.im4p` | `runner/DeviceTree.d84ap` | 21D61 的 D84AP 设备树（固定 SHA-256 校验） |
| `Manifest.KernelCache` | `runner/sysctl-21D61.tsv` | 从 21D61 内核生成的 sysctl 查询表（73,245 字节，固定 SHA-256）；只来自固件，不要发布或转发 |
| 全部文件的大小 | `prepared.json` | 用来判断系统文件是否完整 |

`runner/` 里的四个小文件（`cryptex.trustcache`、`StaticTrustCache.img4`、`DeviceTree.d84ap`、`sysctl-21D61.tsv`）要放在 `ipa-runner.exe` 旁边；系统目录里也留了一份，误删后可点“补回来”离线补回。

设备树只在屏幕配置匹配 D84AP（iPhone Pro Max，430 × 932，3 倍）时作为设备树生效；换别的屏幕时不会作为设备树加载，只在参数核对后用来提供音频设备信息。`StaticTrustCache.img4` 和设备树都来自苹果发布文件，不含个人设备数据；不要用自己手机里的文件或以准备文件转发给别人。

## 内核查询表缺了怎么补

旧版本准备好的系统目录可能缺少 `sysctl-21D61.tsv` 或文件损坏，不用重新下载整包：

- 界面：在“设置 → 环境检查”里点“补齐查询表”；如果系统目录里还有效副本，只是运行器旁少了，按钮是“补回来”。
- 命令行：`scripts\setup_ios.py --repair-catalogue`，或带本地固件 `--repair-catalogue "固件.ipsw"`。
- 有本地固件时优先用它；没有时只从苹果读取 ZIP 目录、内核条目及其头部（约 18 MB）生成，网络不支持分段下载就停下并提示换网络或选择已有固件，不会自动下整包。

## 最终目录

```text
.build/
  native/Release/
    ipa-runner.exe
    cryptex.trustcache
    StaticTrustCache.img4
    DeviceTree.d84ap
    sysctl-21D61.tsv
  native-guest/
    IPAShim.dylib
    SceneHost.app/
  dyld-cache/iPhone16,2-21D61/
    prepared.json
    rootfs.tar
    dyld
    dyld_shared_cache_arm64e
    dyld_shared_cache_arm64e.01
    ...其余子缓存...
    root/private/preboot/Cryptexes/OS/...
    cryptex-modes.tsv
    cryptex-symlinks.tsv
    runner/
      cryptex.trustcache
      StaticTrustCache.img4
      DeviceTree.d84ap
      sysctl-21D61.tsv
    launch-services/    （文件类型登记，约 15 秒；没有也能打开，运行器后补）
    rootfs.index        （运行器生成）
```

核对共享缓存：

```powershell
.\.build\native\Release\dyld-cache-tool.exe info .build\dyld-cache\iPhone16,2-21D61\dyld_shared_cache_arm64e
```

再运行编译教程中的基础和完整回归。分享本项目时保留源码及上述取得步骤，系统资源保存在自己的本地工作区。
