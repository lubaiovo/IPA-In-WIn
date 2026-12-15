# IPA-In-WIn

在 Windows 上直接跑 iPhone 的 IPA。把 IPA 拖进应用库，双击，它就在自己的窗口里启动，不需要 Mac，也不用一直连着手机。

还远没做完。下面写的都是我在自己电脑上实际跑出来的结果，没试过的就不写。

## 怎么做的

最早我也试过照着文档把 UIKit、Foundation 一个个重写，后来放弃了：量太大，细节也永远对不上。现在换了个方向，让 iOS 自己的系统库直接跑：

- 应用和原版系统库（dyld、libobjc、Foundation、UIKit……）都是 ARM64 机器码，用 dynarmic 实时翻译成 x86-64 来执行，翻译结果会缓存到磁盘，第二次启动就快了。
- 系统库往下发的系统调用和 Mach 消息，由我按 XNU 源码写的内核层来接。
- 图形是把 Metal 转成 Direct3D 12，着色器转成 DXIL；声音走 WASAPI；鼠标当触摸用。

所以界面布局、文字排版这些，都是苹果原版代码自己算出来的。我要补的主要是内核、图形，再加上一部分系统服务。

有几条规矩我一直守着：不给某个应用开小灶；不改 IPA，也不改系统库；遇到没实现的接口就直接停下，报出它的名字，不拿假数据糊弄过去。最后这条让不少应用暂时打不开，但打不开的时候，日志会告诉你到底卡在哪。

## 现在到哪一步了

用的系统是 iOS 17.3.1（21D61），虚拟设备是 iPhone 15 Pro Max。我的测试机是 Windows 10、Intel CPU、RTX 4060 笔记本显卡。

| 应用 | 能走到哪 |
| --- | --- |
| 弓箭手大作战 3.0.0（Unity） | 能正常玩，对战时大约 129 fps |
| PUBG Mobile（Unreal） | 联网能到登录页，游客登录后大约 120 fps |
| 快影 8.24.0 | 能进首页，在线模板能加载 |
| 光遇 0.16.8 | 到用户协议页。这个包太旧，同意协议后服务器会要求更新 |
| QQ 9.3.90、快手极速版 14.10.40 | 到用户协议弹窗 |
| 微信 8.0.80、豆包 15.7.0、灵光 2.2.20、网易云音乐 9.6.32 | 到登录页 |
| 123云盘 3.3.6 | 到隐私弹窗 |
| 千问 7.8.5 | 断网能到协议弹窗；联网会停在一个 TCP 套接字的状态查询上，还没解决 |
| DeepSeek 2.10.1 | 过了隐私页就崩，卡在相机预览用的一种私有 GPU 采样方式上 |

“到登录页”“到协议弹窗”就是字面意思。我没有替这些应用点同意，也没有登录账号，后面的功能都还没验证过。

另外有一些系统功能是用单独的小程序验证过的：WKWebView 网页、OpenGL ES、SpriteKit 和 SceneKit、AVPlayer 视频、系统地图、音频播放、应用设置和钥匙串跨启动保存、联网（DNS、TCP、TLS）。

说实话，离“装上就能用”还差得很远。游戏这类主要吃 GPU 的，帧率还过得去；普通 App 的界面合成目前有一部分还在 CPU 上做，界面一动就会明显卡，这是接下来要重点解决的。

## 用之前要知道

- IPA 得是解密过的。App Store 直接下的包带 FairPlay 加密，跑不了。
- 只支持 arm64 和 arm64e 的应用。
- 苹果的系统文件不能放进仓库，需要你自己下载官方固件 `iPhone16,2_17.3.1_21D61_Restore.ipsw`，再用仓库里的脚本提取出来。

## 跑起来

1. [编译](docs/BUILD_WINDOWS.md)：需要 Visual Studio 2022、Python 3.12 以上和 [TheosMake](https://github.com/lubaiovo/TheosMake)。
2. [准备 iOS 系统文件](docs/IOS_RESOURCES.md)：下载固件，用脚本提取 dyld 共享缓存和系统卷。
3. [使用](docs/USAGE.md)：打开 `app/IPAStudio/IPAStudio.exe`，拖入 IPA，双击运行。

每个应用第一次启动都会慢一些，因为要现场翻译代码和着色器。

## 代码在哪

| 目录 | 内容 |
| --- | --- |
| `native/src/` | 运行核心：Mach-O 装载、内核层、D3D12 图形、音频、网络 |
| `native/guest/` | 跑在 iOS 那一侧的桥接库（IPAShim）和场景宿主（SceneHost） |
| `native/dynarmic_ext/` | 给 dynarmic 加的东西：PAC、LSE 原子指令、FP16、FJCVTZS、线程间共享翻译 |
| `src/studio/` | 应用库界面 IPA Studio（Qt C++） |
| `samples/` | 一堆很小的 iOS 测试程序，每个只测一种系统行为 |
| `tests/` | 回归测试 |
| `scripts/` | 构建、依赖准备、固件提取 |
| `src/runtime/` | 最早的 Python 原型，留着当参考 |

想看细节，可以从 [FILE_INDEX.md](FILE_INDEX.md) 和 [native/README.md](native/README.md) 开始。每次更新改了什么，写在 [CHANGELOG.md](CHANGELOG.md) 里。

## 反馈

应用打不开的话欢迎提 issue。附上应用名、版本，再加上日志里 `stopped:` 那一行（一般是某个 “... is not implemented”），我基本就能知道它卡在哪。

想自己动手改的话，我的习惯是：先写一个最小的样例把问题复现出来，再对照 [XNU 源码](https://github.com/apple-oss-distributions/xnu/tree/xnu-10002.81.5) 实现，最后把回归跑一遍。更具体的写在 [CONTRIBUTING.md](CONTRIBUTING.md)。

## 许可

非商业用途可以随便用；改了之后要发布的话，请同样公开源码。想商用的话先跟我说一声。全文见 [LICENSE](LICENSE)。

这个项目用了不少别人的开源成果，列在 [THIRD_PARTY.md](THIRD_PARTY.md) 里。它和 Apple 没有任何关系，说明见 [NOTICE.md](NOTICE.md)。
