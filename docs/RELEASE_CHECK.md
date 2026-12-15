# 发布验证

验证日期：2026-12-09（第三十六阶段）。

## 本次结果

| 项目 | 结果 |
| --- | --- |
| C++ 原生运行器（Release，Ninja/MSVC） | 编译通过 |
| JIT 随机指令对照（`tests/verify_translator.py`） | 通过 |
| 基础回归（`tests/verify_native.py`） | **26/26 通过** |
| 完整系统回归（`tests/verify_native_dyld.py`） | **345/345 通过** |
| 发布目录检查（`scripts/check_release.py`） | 通过 |

新增的回归项：

- FJCVTZS 的 42 个语义用例，在精确和快速故障模式下各跑一次；
- 超出文件末尾的共享文件映射，覆盖 SIGBUS、增长、别名、缩短和再增长。

`coreimage-gaussian` 偶尔会在完整回归中超时：主线程停在 CoreImage 的 `dispatch_sync`。单独运行时稳定通过，这个问题仍在排查。

## 实测环境

| 项目 | 测试环境 |
| --- | --- |
| 操作系统 | Windows 10 64 位 |
| 处理器 | Intel x86-64 CPU |
| 显卡 | 回归使用 Direct3D 12 WARP（`IPA_D3D12_WARP=1`），应用实测使用 NVIDIA 显卡 |
| 构建工具 | MSVC、Python 3.14、Qt 6.8.3、TheosMake |

## 验证范围

- 本次回归在开发目录中运行，源码随后用 `scripts/sync_open_source.py` 同步到发布目录。
- 没有在一份全新的发布副本上从头准备依赖再构建，上次这样做是在 2026-12-06 的首个版本。
- 应用实测结果见 [README](../README.md) 的兼容性表。

发布前可运行：

```powershell
python scripts/check_release.py --verify-manifest
```

`SOURCE_MANIFEST.json` 记录发布文件的 SHA-256；它只记录相对路径，不记录本机用户目录。
