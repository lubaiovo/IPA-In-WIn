# 第三方组件

项目原创部分适用根目录 [LICENSE](LICENSE)（MIT）。下列第三方的原有代码仍适用其原许可证，再次分发时请一并保留它们的版权声明和许可文本。

## 发布源码中包含的上游部分

`native/dynarmic_ext/` 中基于 dynarmic `a41c380` 的适配文件（`a64_interface.cpp` 和 `superblocks/`）包含 dynarmic 的上游代码。原始部分版权标记为 MerryMage / merryhime，许可证为 **0BSD**；全文见 [LICENSES/dynarmic-0BSD.txt](LICENSES/dynarmic-0BSD.txt)。本项目对它们的修改以及新增文件（如 `ipa_a64_ext.cpp`、`ipa_a64_atomics.inc`、`ipa_shared_code.h`、`jit_gc_rollover.cpp`、`jit_gc_stress.c`、`shared_code_patch.py`）适用根目录 LICENSE（MIT）。其中 `superblocks/ir/opcodes.inc` 的上游部分也按 0BSD 处理。为保持翻译缓存兼容，以上映射也适用于未内嵌 SPDX 的文件。`scripts/patch_dynarmic.py` 和 `shared_code_patch.py` 用于定位及替换的上游片段沿用 0BSD。

`scripts/extract_device_tree.py` 中的 LZFSE 解压部分是按 Apple lzfse 1.0 参考实现（`lzfse_decode_base.c`、`lzfse_fse.h`、`lzfse_internal.h`）改写的 Python 版本，常量表取自该实现。原实现版权为 Apple Inc. 2015-2016，许可证为 **BSD-3-Clause**；全文见 [LICENSES/lzfse-BSD-3-Clause.txt](LICENSES/lzfse-BSD-3-Clause.txt)。

`native/src/inflate.cpp` 按 RFC 1951 实现 DEFLATE 解码，长度为标准常量；`native/src/` 的内核层按 XNU `xnu-10002.81.5` 的接口布局和可观察行为实现，注释中注明依据文件。CPU 监控按时间窗口计算线程尚未抵扣的用量。系统准备脚本从用户提供的固件提取 sysctl 名称和格式，生成物不进入仓库。显示服务只用注册表查询接口名区分有值、缺失与尚未实现的请求。机型板号与芯片编号的交叉参考见 libirecovery 的设备目录，未引入其实现。

## 构建时取得的依赖

dynarmic 源码归档的提交是 `a41c380246d3d9f9874f0f792d234dc0cc17c180`。其 externals 为同一归档内的子树，表中按各自 CMake 或版本头记录，未单独推断提交。Zycore 的 CMake 写 1.4.0.0，`Zycore.h` 的 `ZYCORE_VERSION` 写 1.4.1.0，二者均来自这个归档。

| 组件与固定版本 | 用途 | 上游许可与来源 | 随包许可文件 |
| --- | --- | --- | --- |
| dynarmic `a41c380` | ARM64 JIT | [0BSD](https://github.com/lioncash/dynarmic/tree/a41c380) | `licenses/dynarmic.txt` |
| fmt 10.1.0（FMT_VERSION 100100） | 格式化 | MIT，含可选的目标码嵌入例外，见 `LICENSE.rst` | `licenses/fmt.rst` |
| mcl 0.1.12 | 断言与基础工具 | MIT，`LICENSE` | `licenses/mcl.txt` |
| robin-map 0.6.2 | 哈希表 | MIT，`LICENSE` | `licenses/robin-map.txt` |
| xbyak 7.05 | x86-64 JIT 汇编器 | **BSD-3-Clause**，`COPYRIGHT` | `licenses/xbyak.txt` |
| Zydis 4.0.0.0 / Zycore（版本差异见上） | x86 反汇编 | MIT，各目录 `LICENSE` | `licenses/zydis.txt`、`licenses/zycore.txt` |
| oaknut 2.0.2（arm64 或上游测试） | arm64 宿主 JIT 汇编器 | **MIT**，`LICENSE` | x64 运行器不链接；若条件编译或再分发需附全文 |
| biscuit 0.14.0（RISC-V） | RISC-V 汇编器 | MIT，`LICENSE.md` | 不链接 |
| Catch2 3.5.0（上游测试） | 测试框架 | BSL-1.0，`LICENSE.txt` | 不链接 |
| Boost 1.86.0 | C++ 头文件 | [Boost Software License 1.0](https://www.boost.org/LICENSE_1_0.txt)，机器码分发适用其许可例外 | `licenses/boost-1.0.txt` |
| miniz 3.1.2（发布包及 ChangeLog，MZ_VERSION 为 11.3.2） | ZIP / IPA 读取 | MIT，`LICENSE` | `licenses/miniz.txt` |
| PowerVR Native SDK `63f0098` | PVRTC 解码 | [MIT](https://github.com/powervr-graphics/Native_SDK/tree/63f0098acdc11ec9a072c30000d2fa670a955bee) | `licenses/powervr.md` |
| detex `cab1158` | ETC2 / EAC 解码 | [ISC](https://github.com/hglm/detex/tree/cab11584d9be140602a66fd9a88ef0b99f08a97a) | `licenses/detex.txt` |
| astc-encoder 5.3.0 | ASTC 解码 | [Apache-2.0](https://github.com/ARM-software/astc-encoder/tree/5.3.0)，归档内 `LICENSE.txt`，未见独立 `NOTICE` | `licenses/astc-encoder.txt` |
| libzbitmap `2fcb0809f5879697c6f97df8058e9f7b1df96e0d` | 从固件准备系统时的 APFS 解压工具 | [MIT / Corellium](https://github.com/eafer/libzbitmap) | `tools/libzbitmap/LICENSE` |
| Direct3D 12 Agility SDK 1.614.1 | 图形运行库 | [Microsoft DirectX 条款，另有 MIT 代码许可](https://www.nuget.org/packages/Microsoft.Direct3D.D3D12/1.614.1) | `D3D12/LICENSE.txt`、`D3D12/LICENSE-CODE.txt` |
| WARP 1.0.23 | 软件图形运行库 | [Microsoft 包内许可](https://www.nuget.org/packages/Microsoft.Direct3D.WARP/1.0.23) | `WARP/LICENSE.TXT` |
| Qt Base 6.8.3（`c07c2d5a527a644d36e7853d55132ae38921682f`） | Qt Core / Gui / Widgets / Concurrent 动态库与 qwindows 插件 | [LGPL-3.0-only / GPL-2.0-only / GPL-3.0-only / 商业授权](https://doc.qt.io/qt-6/licensing.html) | `licenses/qt-说明.txt`、LGPLv3 / GPLv3 全文、[模块依赖与版权](LICENSES/qtbase-6.8.3.txt) |
| Dear ImGui 1.91.9b | 开发样例 | MIT，仅开发样例使用，主线原生运行器和 Qt 界面均不链接 | 开发目录存在时打包为 `licenses/imgui.txt` |
| DXC / DXIL（Windows SDK Redist，本次核对 1.9.2602.17） | AIR/DXIL 编译与验证工具 | Microsoft Windows SDK 许可。[可再分发清单](https://learn.microsoft.com/en-us/legal/windows-sdk/redist)列有 `Redist\D3D\x64` 下的 dxcompiler.dll、dxil.dll（2026-12-29 核对），须原样、随 Windows 桌面程序分发 | 发布包 `dxc/`；`licenses/microsoft-windows-sdk.rtf`、`licenses/微软组件说明.txt` |
| Visual C++ 运行库（本次核对 VC145，Redist 14.52.37025） | 运行库 DLL | Microsoft Visual Studio 许可的可分发代码。[Visual Studio 2022 清单](https://learn.microsoft.com/en-us/visualstudio/releases/2022/redistribution)允许原样分发 `VC\redist` 及子目录（`debug_nonredist` 除外），2026-12-29 核对；VC145 对应的新版清单没有单独核对 | 发布包运行器与界面目录；`licenses/微软组件说明.txt` |
| CPython（随构建机，本次 3.14.10） | 内嵌脚本解释器 | PSF License Version 2 及发行版所列其他条款 | `licenses/python.txt` |
| 7-Zip（随构建机，本次 26.06） | 固件解包工具 | LGPL-2.1-or-later，7z.dll 部分代码另含 BSD-2/3-Clause 及 unRAR 限制（见 7-Zip `License.txt`） | `tools/7-Zip/License.txt`；另附 LGPL 2.1 和源码取得说明 |
| OpenSSL / SQLite（原生非 Windows 构建） | 非 Windows 条件依赖 | 各按所用版本原许可证；Windows 运行器使用系统 `winsqlite3` | 嵌入的 Python 可能另带其自身的依赖 |

随上述许可一并保留源码中另列的署名。miniz.c 的 ZIP 部分还标有 “Copyright 2016 Martin Raiber”，同段按 MIT 许可，其他部分有公有领域声明。fmt 的头文件另列 “Copyright (c) 2018 - present, Remotion (Igor Schulz)” 和 “Copyright Paul Dreik 2019”。astcenc_vecmathlib.h 同列 “Copyright 2019-2025 Arm Limited” 和 “Copyright 2008 Jose Fonseca”，适用 Apache-2.0。

Studio 对 Qt Core、Gui、Widgets、Concurrent、qwindows 采用 LGPL-3.0-only。Qt Base 6.8.3 的模块关系、版权、许可表达式及五份内嵌许可文本来自本地归档的 `sbom/qtbase-6.8.3.spdx`（数据许可 CC0-1.0），可用 `python scripts/qt_attributions.py` 重建。清单按 DEPENDS_ON 展开，含构建依赖，不代表每项都独立分发。随 Qt 归档提供的清单没有收齐所有标准许可正文。分发二进制前应从对应版本源码核对并补齐未内嵌的原文和 notices，尤其是字体、图像、Unicode 及散列组件。更换 Qt SDK 或使用自建库时应重新核对。

再次分发时应随包提供所用 Qt 版本的许可文本、对应源码的取得方式，并保留用户替换 LGPL 动态库的能力。Microsoft 运行库和 SDK 组件按其包内再分发条款处理。这里的依赖归档和运行库不包含在本次源码发布中。

`scripts/build_release.py` 的 `LICENSES` 表负责从 `.build/native-deps/` 复制上表所列许可文件；xbyak 的声明必须随二进制分发保留。

## 开发工具与早期实现

[TheosMake](https://github.com/lubaiovo/TheosMake) 提供 Windows 上的 iOS 编译环境；本机 Theos 固定在 8167f59de02fd32cf45b16bfcb1330dfa5c9974c。工具的 GPL、AGPL、LLVM 等条款和源码对应情况见安装目录 licenses/NOTICE.md 及 dependencies.lock.json，Apple SDK 由用户另行准备。Visual Studio、Windows SDK、7-Zip 和 Python 由使用者独立安装。

早期 Python 栈的版本来自发布树的 `requirements-legacy.txt`。Capstone 5.0.9 为 BSD-3-Clause，pefile 2024.8.26 为 MIT，PySide6-Essentials 6.12.0 的开放许可选项为 LGPL-3.0-only、GPL-2.0-only 或 GPL-3.0-only。PyInstaller 6.22.3 为 GPL-2.0-or-later，含构建分发例外，具体范围见其 COPYING.txt。Unicorn 2.1.4 的 Python 包元数据写 BSD，项目说明写 GPLv2，公开头文件另标 LGPL2。分发旧执行器前须核对引擎和绑定各自的完整授权。这些依赖没有随源码或当前 C++ 主程序打包。
