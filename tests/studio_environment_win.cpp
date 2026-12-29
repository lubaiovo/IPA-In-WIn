// 离屏检查 IPA Studio 的环境检查、准备系统文件、试运行、运行状态、安装进度和占用空间。
// 只用 tests/verify_studio_environment.py 建好的临时应用库，不联网，不碰用户的应用、存档和系统文件。
// 另外供 tests/verify_release.py 在真正的发布包里走一遍，那时运行器、显卡和系统文件都是真的。
//
// 这个程序扮演三种角色：测试本身；加上 --probe-graphics 时是假的显卡检查；改名为 ipa-runner.exe
// 以后是假的运行器。演哪一种情况由环境变量 IPA_TEST_GRAPHICS、IPA_TEST_RUNNER 决定。
#include "hero.h"
#include "job_bar.h"
#include "pages.h"
#include "places.h"
#include "run_feedback.h"
#include "settings_widgets.h"
#include "shelf.h"
#include "window.h"
#include <QtWidgets>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <windows.h>
#include <tlhelp32.h>

namespace {
// 假的显卡检查和假的运行器 -------------------------------------------------------
int pretendGraphics() {
    const QByteArray act = qgetenv("IPA_TEST_GRAPHICS");
    if (act.isEmpty())
        return probeGraphics();
    if (act == "hang")
        Sleep(INFINITE);
    if (act == "crash")
        TerminateProcess(GetCurrentProcess(), 0xC0000005);
    QJsonObject out{{"device", act != "none"}, {"result", act == "none" ? "0x887a0004" : "0x0"}};
    if (act != "none") {
        out["name"] = "测试显卡";
        out["driver"] = act == "newer" ? "2.0.0.0" : "1.0.0.0";
        out["model"] = 0x67;
        out["binding"] = act == "bound" ? 2 : 3;
        if (act != "unsure")
            out["half"] = !act.startsWith("weak");
        out["software"] = act == "software";
        if (act.endsWith("idle"))
            out["faster"] = "闲着的显卡";
    }
    std::puts(QJsonDocument(out).toJson(QJsonDocument::Compact).constData());
    return 0;
}

bool saves = true;
LRESULT CALLBACK frameProcedure(HWND window, UINT message, WPARAM wide, LPARAM extra) {
    if (message == WM_CLOSE) { // 和 native/src/render_window.cpp 一样：先藏起来，存完再退出
        ShowWindow(window, SW_HIDE);
        if (saves)
            PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wide, extra);
}
int pretendRunner(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const auto args = app.arguments();
    const QByteArray act = qgetenv("IPA_TEST_RUNNER");
    const auto value = [&](const QString &name) { return args.value(args.indexOf(name) + 1); };
    if (args.size() == 1) {
        if (act == "hang")
            Sleep(INFINITE);
        return act == "broken" ? 9 : 2;
    }
    if (act == "failing" || act == "odd") {
        std::fputs(act == "odd" ? "ipa-runner: something else\n" : "ipa-runner: D3D12CreateDevice failed, 0x887a0004\n", stderr);
        return 1;
    }
    if (args.contains("--hidden-window")) { // 试运行
        if (act == "hang")
            Sleep(INFINITE);
        const bool blank = act == "blank";
        QImage picture(120, 260, QImage::Format_RGB32);
        picture.fill(act == "dark" ? QColor(0, 0, 0) : QColor(255, 0, 0));
        if (!blank)
            picture.save(value("--capture-frame"), "BMP");
        saveObject(value("--report"), {{"client", QJsonObject{{"presented_frames", blank ? 0 : 2},
                                                              {"first_present_after_start_us", blank ? 0 : 2100000}}}});
        return 0;
    }
    if (act == "slow")
        Sleep(INFINITE);
    // 窗口是真的，但放在屏幕外面，也不抢焦点。
    Sleep(700);
    saves = act != "stuck";
    WNDCLASSW kind{};
    kind.lpfnWndProc = frameProcedure;
    kind.hInstance = GetModuleHandleW(nullptr);
    kind.lpszClassName = L"IPAWorkbench.NativeFrame";
    RegisterClassW(&kind);
    CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kind.lpszClassName, L"", WS_POPUP | WS_VISIBLE, -30000, -30000, 80, 80,
                    nullptr, nullptr, kind.hInstance, nullptr);
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0)
        DispatchMessageW(&message);
    Sleep(300);
    QDir().mkpath(value("--device-state"));
    saveObject(value("--device-state") + "/saved.json", {{"display", value("--display-settings")}});
    return 0;
}

// 测试用的小工具 -------------------------------------------------------------------
void require(bool ok, const QString &what) {
    if (!ok)
        throw std::runtime_error(what.toStdString());
}
template <class Condition> void until(Condition &&done, int milliseconds, const QString &what) {
    QElapsedTimer clock;
    clock.start();
    while (!done()) {
        require(clock.elapsed() < milliseconds, "等不到：" + what);
        QApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(2);
    }
}
void settle(int milliseconds) {
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < milliseconds) {
        QApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(2);
    }
}
void act(const char *part, const QByteArray &mode) { qputenv(part, mode); }
void begin(const char *name) {
    std::printf("%s\n", name);
    std::fflush(stdout);
}
// 屏幕上看得到的文字。
QString textOf(const QWidget *whole) {
    QStringList out;
    for (auto *label : whole->findChildren<QLabel *>())
        if (label->isVisibleTo(whole) && !label->text().isEmpty())
            out << label->text();
    return out.join('\n');
}
QAbstractButton *buttonOf(const QWidget *whole, const QString &text) {
    for (auto *button : whole->findChildren<QAbstractButton *>())
        if (button->text() == text && button->isVisibleTo(whole))
            return button;
    return nullptr;
}
QStringList filesIn(const QString &folder) {
    QStringList out;
    QDirIterator files(folder, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (files.hasNext())
        out << files.next();
    out.sort();
    return out;
}
void put(const QString &file, const QByteArray &bytes = "x") {
    QDir().mkpath(QFileInfo(file).absolutePath());
    QFile out(file);
    require(out.open(QIODevice::WriteOnly) && out.write(bytes) == bytes.size(), "写不了 " + file);
}
Dialog *openDialog() {
    for (auto *w : QApplication::topLevelWidgets())
        if (auto *d = dynamic_cast<Dialog *>(w); d && d->isVisible())
            return d;
    return nullptr;
}
QStringList childProcesses() { // 由这个窗口启动、还没有结束的程序；测试自己的控制台不算
    const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W one{sizeof one};
    QStringList found;
    for (BOOL more = Process32FirstW(all, &one); more; more = Process32NextW(all, &one))
        if (const auto name = QString::fromWCharArray(one.szExeFile); one.th32ParentProcessID == GetCurrentProcessId() && name != "conhost.exe")
            found << name;
    CloseHandle(all);
    return found;
}
QString absentDrive() {
    for (char letter = 'Z'; letter >= 'D'; --letter)
        if (!(GetLogicalDrives() >> (letter - 'A') & 1))
            return QString(QChar(letter)) + ":/";
    throw std::runtime_error("没有空着的盘符");
}
QString savesOf(const QString &device, const QString &id) { // 一个应用在这个位置的存档
    return device + "/volumes/" + QString::fromLatin1(QCryptographicHash::hash(id.toUtf8(), QCryptographicHash::Sha256).toHex());
}
void junction(const QString &link, const QString &target) {
    QDir().mkpath(target);
    require(!QProcess::execute("cmd", {"/d", "/c", "mklink", "/J", QDir::toNativeSeparators(link), QDir::toNativeSeparators(target)}), "建不了目录联接");
}
struct Flashes : QObject { // 数一数出现过几个别的窗口，一闪而过的也算
    int count = 0;
    Flashes() { qApp->installEventFilter(this); }
    bool eventFilter(QObject *object, QEvent *event) override {
        const auto *widget = qobject_cast<QWidget *>(object);
        count += event->type() == QEvent::Show && widget && widget->isWindow();
        return false;
    }
};
bool answer(const QString &text) { // 点弹窗里的按钮
    if (auto *box = openDialog())
        for (auto *button : box->buttons())
            if (button->text() == text) {
                button->click();
                return true;
            }
    return false;
}
} // namespace

void Studio::checkUninstall(const QString &) { throw std::logic_error("不该走到这里"); }

// 借用这个公开的成员函数，才能看到窗口内部的状态。
void Studio::checkDebugPlugins(const QString &argument) {
    // 在发布包里从头走一遍：检查电脑、准备系统文件、试运行、安装、打开和关闭应用。argument 写着要做哪些。
    if (QFileInfo::exists(lib.workspace + "/.studio-release-fixture")) {
        const auto plan = readObject(argument);
        QElapsedTimer clock;
        clock.start();
        const auto tell = [&](const QString &words) {
            for (const auto &line : words.split('\n'))
                std::printf("[%7.1f] %s\n", clock.elapsed() / 1000., line.toUtf8().constData());
            std::fflush(stdout);
        };
        const auto snap = [&, this](const QString &name) {
            settle(700); // 动画放完
            require(grab().save(plan.value("shots").toString() + "/" + name + ".png"), "存不了截图");
        };
        const auto said = [] { return openDialog() ? openDialog()->text() : QString("没有弹窗"); };
        const auto inspect = [&, this](const QString &when) {
            openPage("environment");
            until([&] { return !checking; }, 60000, "环境检查结束");
            tell(when + "\n" + environmentReport());
            for (const auto &check : checks)
                require(check.state != Check::Blocked || check.id == "system", check.name + "：" + check.text + check.detail);
        };
        load();
        lookAtSystemFiles();
        until([&] { return !loading; }, 60000, "读取应用库");
        state["network"] = plan.value("network").toBool(); // 就是“允许应用联网”那个开关
        persist();
        snap("打开以后");
        inspect("第一次检查");
        snap("第一次检查");

        if (const qint64 want = plan.value("downloadMegabytes").toInteger() * 1000000) { // 停下以后要接着下，不是从头来
            qint64 had = systemFiles->downloaded;
            for (int round = 1; round <= 2; ++round) {
                prepareSystemFiles({});
                until([&] { return !setup.running() || setup.progress().done >= had + want; }, 900000, "下载");
                require(setup.running(), "下载停了：" + (setup.result() ? setup.result()->text + setup.result()->detail : QString()));
                tell(QString("第 %1 次下载：从 %2 到 %3，每秒 %4").arg(round).arg(formatSize(had), formatSize(setup.progress().done),
                                                                                  formatSize(qint64(setup.progress().speed))));
                snap("正在下载");
                setup.stop();
                until([&] { return !setup.running(); }, 40000, "停下");
                require(setup.result()->kind == SetupJob::Result::Stopped && systemFiles->downloaded >= had + want, "停下以后：" + setup.result()->text);
                tell(setup.result()->text);
                had = systemFiles->downloaded;
            }
        }
        if (const QString firmware = plan.value("firmware").toString(); !firmware.isEmpty() && systemFiles->state != SystemFiles::Ready) {
            prepareSystemFiles(firmware);
            int step = 0;
            until([&] {
                if (const auto &now = setup.progress(); now.step != step) {
                    step = now.step;
                    tell(QString("第 %1 步，共 %2 步：%3").arg(step).arg(now.steps).arg(now.text));
                    if (now.total > 0)
                        snap(QString("准备-%1").arg(step));
                }
                return !setup.running();
            }, 3600000, "准备系统文件");
            const auto &result = setup.result();
            require(systemFiles->state == SystemFiles::Ready, "没有准备好：" + (result ? result->text + "\n" + result->detail : systemFiles->missing.join("、")));
            until([&] { return !checking; }, 60000, "环境检查结束");
            inspect("准备好以后");
            snap("准备好以后");
        }
        if (systemFiles->state == SystemFiles::Ready) {
            openPage("environment");
            until([&] { return !checking; }, 60000, "环境检查结束");
            for (int round = 1; round <= 2; ++round) {
                auto *button = buttonOf(this, "试运行") ? buttonOf(this, "试运行") : buttonOf(this, "再试一次");
                require(button && button->isEnabled(), "试运行点不了");
                button->click();
                until([&] { return !trial.running(); }, 200000, "试运行结束");
                tell("试运行：" + trial.result()->text + trial.result()->detail);
                require(trial.result()->passed && textOf(this).contains("已确认能打开应用"), "试运行没有通过");
            }
            snap("试运行以后");
        }
        for (const auto &package : plan.value("packages").toArray()) {
            chooseSection("library");
            importPaths({package.toString()});
            until([&] { return !loading; }, 900000, "安装");
            require(!openDialog() && current(), "没有装上：" + said());
            tell("装好了 " + current()->title + " " + current()->version + "，" + formatSize(current()->bytes));
            for (int round = 1; round <= 2; ++round) {
                QElapsedTimer wait;
                wait.start();
                hero->open->click();
                until([&] { return running.isEmpty() || running.begin()->phase == RunningVersion::Open; }, 300000, "窗口出现");
                require(!running.isEmpty(), "没有打开：" + said());
                tell(QString("第 %1 次打开，%2 秒后出现窗口").arg(round).arg(wait.elapsed() / 1000., 0, 'f', 1));
                settle(plan.value("staySeconds").toInt(5) * 1000);
                require(!running.isEmpty(), "自己退出了：" + said());
                snap("运行中");
                if (round == 1) { // 关掉库窗口，应用接着运行。再叫回来的是一个新窗口，也要有阴影，能贴边、能拉大小
                    const auto frame = [&, this] { return GetWindowLongPtrW(HWND(winId()), GWL_STYLE) & (WS_CAPTION | WS_THICKFRAME); };
                    const auto had = frame();
                    close();
                    require(!isVisible() && !running.isEmpty(), "关掉库窗口，应用要接着运行");
                    comeForward();
                    snap("叫回来以后");
                    require(isVisible() && had == (WS_CAPTION | WS_THICKFRAME) && frame() == had, "叫回来的窗口少了边框");
                }
                wait.start();
                quitApp();
                until([&] { return running.isEmpty(); }, 60000, "应用关闭");
                require(!openDialog(), "关闭时出错：" + said());
                tell(QString("关闭用了 %1 秒").arg(wait.elapsed() / 1000., 0, 'f', 1));
            }
            snap("关闭以后");
        }
        if (plan.value("packages").toArray().size() > 1) { // 两个应用同时开着，再各自关掉
            const auto turnTo = [&](int row) {
                grid->setCurrentRow(row);
                return current()->title;
            };
            for (const int row : {0, 1}) {
                const QString title = turnTo(row);
                hero->open->click();
                until([&] {
                    return running.size() <= row || std::all_of(running.begin(), running.end(), [](const auto &one) { return one.phase == RunningVersion::Open; });
                }, 300000, "窗口出现");
                require(running.size() == row + 1, title + " 没有打开：" + said());
            }
            settle(plan.value("staySeconds").toInt(5) * 1000);
            require(running.size() == 2 && !openDialog(), "同时开着的两个应用有一个退出了：" + said());
            snap("两个应用同时开着");
            for (const int row : {1, 0}) {
                turnTo(row);
                quitApp();
                until([&] { return running.size() == row; }, 60000, "应用关闭");
                require(!openDialog(), "关闭时出错：" + said());
            }
            tell("两个应用同时开着，各自正常关闭");
        }
        openPage("storage");
        settle(3000);
        snap("占用空间");
        tell(textOf(this));
        return;
    }

    const QString shots = argument;
    const QString workspace = lib.workspace, build = workspace + "/.build";
    const QString packages = QFileInfo(workspace).absolutePath() + "/packages";
    const auto page = [&]() -> QWidget * { return pages->currentIndex() ? pages->currentWidget() : nullptr; };
    const auto shows = [&](const QString &words, const QString &where) {
        require(page() && textOf(page()).contains(words), where + "：页面上没有“" + words + "”，现在是：\n" + (page() ? textOf(page()) : "主页"));
    };
    const auto hides = [&](const QString &words, const QString &where) {
        require(!page() || !textOf(page()).contains(words), where + "：不该出现“" + words + "”");
    };
    const auto press = [&](const QString &text) {
        auto *button = page() ? buttonOf(page(), text) : nullptr;
        require(button && button->isEnabled(), "页面上没有能点的“" + text + "”");
        button->click();
    };
    const auto toasted = [&] { return toast->accessibleName(); };
    const auto snap = [&](QWidget *whole, const QString &name) {
        if (shots.isEmpty())
            return;
        for (auto *a : whole->findChildren<QVariantAnimation *>())
            if (a->state() == QVariantAnimation::Running && a->loopCount() > 0)
                a->setCurrentTime(a->duration());
        QApplication::processEvents();
        require(whole->grab().save(shots + "/" + name + ".png"), "存不了截图");
    };
    // 每一处都看深浅两色和最小的窗口；tall 另存一张能放下整页的。
    const auto picture = [&](const QString &name, int tall = 0) {
        if (shots.isEmpty())
            return;
        struct View {
            QString look, mark;
            QSize size;
        };
        QList<View> all{{"light", "浅", {1180, 800}}, {"dark", "深", {1180, 800}}, {"light", "小", {880, 560}}};
        if (tall)
            all << View{"dark", "全", {1180, tall}};
        for (const auto &view : all) {
            resize(view.size);
            state["appearance"] = view.look;
            retheme();
            QApplication::processEvents();
            snap(this, name + "-" + view.mark);
        }
        state["appearance"] = "light";
        resize(1180, 800);
        retheme();
        QApplication::processEvents();
    };
    const auto inspectAgain = [&] {
        until([&] { return !checking; }, 40000, "上一次检查结束");
        checkedAt = {};
        openPage("environment");
        require(checking, "打开页签时应当自动检查");
        until([&] { return !checking; }, 40000, "环境检查结束");
    };
    // 直接给出七项结果，看总结论怎么写。
    const auto pretend = [&](const QHash<QString, Check::State> &states) {
        for (auto &check : checks)
            if (check.id != "system") {
                check.state = states.value(check.id, Check::Good);
                check.text = check.state == Check::Good ? "可以用。" : check.state == Check::Unknown ? "没有查出来。" : "这里写着原因和办法。";
            }
        renewSetup();
    };
    const QString cache = build + "/dyld-cache/iPhone16,2-21D61", runner = build + "/native/Release/ipa-runner.exe";
    act("IPA_TEST_GRAPHICS", "good");
    act("IPA_TEST_RUNNER", "good");

    begin("空的应用库");
    const auto before = filesIn(workspace);
    load(true);
    lookAtSystemFiles();
    settle(1200);
    require(filesIn(workspace) == before, "停在主页时不该写任何文件");
    require(childProcesses().isEmpty(), "停在主页时不该启动任何程序：" + childProcesses().join("、"));
    require(!QFileInfo::exists(lib.photosFolder({})), "照片文件夹要用到时才建");
    require(buttonOf(this, "去准备") && !setupBar->isVisible(), "空库、没有系统文件时要引导去准备");
    picture("空库-没有系统文件");
    openPage("storage");
    until([&] { return textOf(page()).contains("还没有安装。"); }, 20000, "空库的占用空间");
    shows("还没有。包含所有应用保存的数据和登录信息（钥匙串）。", "没有存档");
    chooseSection("library");

    begin("第一次检查");
    buttonOf(this, "去准备")->click();
    require(pageName == "environment" && checking, "引导按钮要打开环境检查并开始检查");
    shows("正在检查", "检查时的总结论");
    require(!buttonOf(page(), "重新检查")->isEnabled() && !buttonOf(page(), "复制检查结果")->isEnabled() &&
                !buttonOf(page(), "试运行")->isEnabled(),
            "检查时不能再点检查、复制和试运行");
    picture("检查中");
    until([&] { return !checking; }, 40000, "第一次检查结束");
    require(checks.size() == 7, "应当查七项");
    shows("有 1 项需要先处理", "没有系统文件");
    shows("系统文件由你自己从苹果取得", "许可说明");
    shows("过程中需要 29.61 GB 空闲空间（用已有的固件只要 21.47 GB）", "空间说明");
    shows("点“下载并准备”，会从苹果官网下载", "说明里的按钮名");
    press("复制下载地址");
    require(QApplication::clipboard()->text() == firmwareAddress, "复制的地址：" + QApplication::clipboard()->text());
    for (const auto &check : checks)
        require(check.id == "system" || check.id == "memory" || check.id == "disk" || check.state == Check::Good,
                check.name + "应当正常：" + check.text + check.detail);
    auto after = filesIn(workspace);
    after.removeAll(lib.statePath()); // 截图时换过深浅色
    require(after == before, "检查以后多了或少了文件");
    picture("没有系统文件", 1500);

    begin("准备：进度、离开页面、停止");
    act("IPA_TEST_SETUP", "progress");
    press("下载并准备");
    require(setup.running() && !buttonOf(page(), "下载并准备"), "准备时只有停止按钮");
    until([&] { return setup.progress().speed > 0; }, 15000, "准备进度");
    shows("第 2 步，共 9 步：从苹果官网下载 iOS 17.3.1 固件", "进度");
    shows("/ 8.13 GB", "进度");
    shows("剩余约", "进度");
    shows("正在准备系统文件", "总结论");
    picture("正在准备", 1500);
    chooseSection("library");
    require(setupBar->isVisible() && setupBar->action->text() == "查看" && buttonOf(this, "选择 IPA 文件"), "离开页面以后由横条显示进度");
    picture("主页-正在准备");
    setupBar->action->click();
    require(pageName == "environment" && !setupBar->isVisible(), "在这一页上不重复显示横条");
    until([&] { return !setup.progress().note.isEmpty(); }, 15000, "断网提示");
    shows("网络断了，10 秒后接着下载", "断网");
    press("停止");
    shows("正在停下，会先清理已解压到一半的文件", "停止");
    require(!buttonOf(page(), "停止")->isEnabled(), "停下时不能再点停止");
    until([&] { return !setup.running(); }, 15000, "停下");
    require(setup.result()->kind == SetupJob::Result::Stopped, "应当是用户停下的");
    shows("已停止。已经下载的部分会保留", "停下以后");

    begin("准备：没有真的做完");
    act("IPA_TEST_SETUP", "liar");
    press("下载并准备");
    until([&] { return !setup.running(); }, 15000, "假的完成");
    shows("准备程序说已经做完，但检查下来还不完整", "说做完了却没有文件");
    require(!toasted().contains("准备好了"), "没有文件就不能说准备好了");
    act("IPA_TEST_SETUP", "vanish");
    press("下载并准备");
    until([&] { return !setup.running(); }, 15000, "中途退出");
    shows("准备中途意外停下了", "没有说完就退出");
    until([&] { return !checking; }, 40000, "检查结束");
    require(environmentReport().contains("Traceback"), "报告里要有脚本的错误输出");
    act("IPA_TEST_SETUP", "error");
    press("下载并准备");
    until([&] { return !setup.running(); }, 15000, "出错");
    shows("磁盘空间不够：需要 40 GB，现在剩 27 GB，还差 13.0 GB。", "脚本给的原因");
    hides("NO_SPACE", "代码只进报告");
    until([&] { return !checking; }, 40000, "检查结束");
    picture("准备出错", 1500);
    const QString report = environmentReport();
    require(report.contains("NO_SPACE") && report.contains("IPAShim.dylib"), "报告里要有代码和程序文件");
    for (const QString &folder : {workspace, QDir::homePath()}) {
        const QString native = QDir::toNativeSeparators(folder);
        for (const QString &secret : {folder, native, QString(native).replace("\\", "\\\\")})
            require(!report.contains(secret, Qt::CaseInsensitive), "报告里漏出了 " + secret);
    }
    chooseSection("library");
    require(setupBar->isVisible() && setupBar->action->text() == "去处理", "准备出错要在主页说一声");
    openPage("environment");
    shows("磁盘空间不够", "回到这一页");
    if (freeSpace(workspace) > preparingBytes + firmwareBytes) { // 其实够用，就当作已经腾出来了
        press("重新检查");
        hides("磁盘空间不够", "腾出空间以后");
        until([&] { return !checking; }, 40000, "检查结束");
    }

    begin("准备：叫不停的要结束掉");
    act("IPA_TEST_SETUP", "deaf");
    press("下载并准备");
    QFile pid(workspace + "/setup.pid");
    until([&] { return pid.exists() && setup.progress().step > 0; }, 15000, "准备程序开始");
    settle(200);
    require(pid.open(QIODevice::ReadOnly), "读不了进程号");
    const DWORD process = pid.readAll().trimmed().toUInt();
    pid.close();
    press("停止");
    until([&] { return !setup.running(); }, 45000, "强行结束");
    shows("已停止，但临时文件没有清理完", "强行结束");
    if (const HANDLE left = OpenProcess(SYNCHRONIZE, FALSE, process)) {
        const bool ended = WaitForSingleObject(left, 5000) == WAIT_OBJECT_0;
        CloseHandle(left);
        require(ended, "准备程序还在运行");
    }

    begin("准备：下载过一部分、只缺小文件、做完");
    put(workspace + "/firmware/iPhone16,2_17.3.1_21D61_Restore.ipsw.part", QByteArray(3000000, 'x'));
    until([&] { return !checking; }, 40000, "检查结束");
    lookAtSystemFiles();
    shows("点“接着下载并准备”，会从苹果官网下载 iOS 17.3.1 固件（8.13 GB，已经下载了 3.0 MB）", "下载过一部分");
    require(buttonOf(page(), "接着下载并准备"), "要能接着下");
    { // 固件下完了，就不再说要下载
        const SystemFiles real = *systemFiles;
        systemFiles->downloaded = firmwareBytes;
        renewSetup();
        shows("固件已经下载好了，点“继续准备”，会从里面解出需要的部分。\n过程中需要 21.47 GB 空闲空间，", "固件下完了");
        require(buttonOf(page(), "继续准备") && !buttonOf(page(), "复制下载地址"), "固件下完了，不用再下载");
        systemFiles = real;
        renewSetup();
    }
    act("IPA_TEST_SETUP", "done");
    press("接着下载并准备");
    until([&] { return !setup.running(); }, 15000, "做完");
    require(systemFiles->state == SystemFiles::Ready, "做完以后应当齐全：" + systemFiles->missing.join(","));
    require(toasted() == "系统文件准备好了，现在可以打开应用", "做完要说一声，现在是：" + toasted());
    shows("齐全，", "做完");
    until([&] { return !checking; }, 40000, "做完以后重新检查");
    hides("系统文件由你自己从苹果取得", "齐全以后不再显示许可说明");
    require(QFile::remove(build + "/native/Release/DeviceTree.d84ap"), "删不了小文件");
    lookAtSystemFiles();
    require(systemFiles->restorable, "有副本的小文件可以直接补");
    hides("准备程序说已经做完", "以后再缺文件，和上次准备的结果没有关系");
    shows("少了 1 个小文件，可以直接补回来，不用联网", "只缺小文件");
    hides("过程中需要", "补小文件不写空间");
    require(buttonOf(page(), "补回来") && !buttonOf(page(), "选择已有的固件…"), "补小文件不用选固件");
    picture("只缺小文件", 1500);
    act("IPA_TEST_SETUP", "restore");
    press("补回来");
    until([&] { return !setup.running(); }, 15000, "补回来");
    require(systemFiles->state == SystemFiles::Ready, "补完应当齐全");
    until([&] { return !checking; }, 40000, "检查结束");
    require(QFile::remove(cache + "/runner/sysctl-21D61.tsv") && QFile::remove(build + "/native/Release/sysctl-21D61.tsv"),
            "无法模拟升级前的目录");
    lookAtSystemFiles();
    require(systemFiles->needsCatalogue && buttonOf(page(), "补齐查询表"), "旧目录应能单独补表");
    shows("只从苹果官网下载约 18 MB", "只补表");
    hides("过程中需要", "只补表不需要完整解包空间");
    act("IPA_TEST_SETUP", "catalogue");
    press("补齐查询表");
    until([&] { return !setup.running(); }, 15000, "补齐查询表");
    require(systemFiles->state == SystemFiles::Ready, "查询表补完应当齐全");
    until([&] { return !checking; }, 40000, "补表后检查结束");
    require(QFile::remove(cache + "/rootfs.tar"), "删不了系统文件");
    lookAtSystemFiles();
    shows("不完整，有 1 个文件缺少或损坏", "缺大文件");
    require(buttonOf(page(), "重新下载并准备") || buttonOf(page(), "接着下载并准备"), "缺大文件要重做");
    put(cache + "/rootfs.tar", "root");
    lookAtSystemFiles();
    require(systemFiles->state == SystemFiles::Ready, "放回来应当齐全");

    begin("七种总结论");
    inspectAgain();
    pretend({});
    shows("没有发现问题", "都正常");
    picture("结论-没有发现问题", 1500);
    pretend({{"graphics", Check::Advice}, {"memory", Check::Advice}});
    shows("没有发现大问题，有 2 项请留意", "有留意项");
    shows("显卡、内存。", "有留意项");
    picture("结论-请留意", 1500);
    pretend({{"graphics", Check::Unknown}});
    shows("有 1 项没有查出来", "有没查出来的");
    hides("没有发现问题", "没查出来");
    picture("结论-没有查出来", 1500);
    pretend({{"graphics", Check::Blocked}, {"processor", Check::Unknown}});
    shows("有 1 项需要先处理", "有必须处理的");
    picture("结论-需要处理", 1500);

    begin("各项检查的真假");
    const auto stateOf = [&](const QString &id) {
        for (const auto &check : checks)
            if (check.id == id)
                return check;
        throw std::runtime_error("没有这一项");
    };
    struct Case {
        const char *mode;
        Check::State state;
        QString words;
    };
    for (const auto &[mode, expected, words] : {Case{"crash", Check::Unknown, "显卡没有回应"}, Case{"none", Check::Blocked, "用不了 DirectX 12"},
                                                Case{"software", Check::Advice, "没有找到能用的显卡驱动"},
                                                Case{"weak", Check::Blocked, "请先到显卡官网更新驱动"},
                                                Case{"weak idle", Check::Blocked, "画面出不来。想用更快的 闲着的显卡，请在 Windows 设置里"},
                                                Case{"idle", Check::Advice, "应用会用 测试显卡。想用更快的 闲着的显卡，请在 Windows 设置里"},
                                                Case{"bound", Check::Advice, "可能缺少需要的功能"}, Case{"unsure", Check::Advice, "可能缺少需要的功能"},
                                                Case{"hang", Check::Unknown, "显卡没有回应"},
                                                Case{"good", Check::Good, "检测到 测试显卡"}}) {
        act("IPA_TEST_GRAPHICS", mode);
        inspectAgain();
        const auto check = stateOf("graphics");
        require(check.state == expected && check.text.contains(words), QString("显卡 ") + mode + "：" + check.text);
        require(childProcesses().isEmpty(), QString("检查完了还有程序没结束：") + mode + " " + childProcesses().join("、"));
        if (expected == Check::Unknown) {
            hides("没有发现问题", "显卡没有回应");
            hides("已确认", "显卡没有回应");
        }
    }
    { // 在 Windows 里选过显卡的，不再提醒。注册表只在这个进程里换成临时的一份，不动用户的。
        HKEY mine = nullptr, key = nullptr;
        const std::wstring hive = QDir::toNativeSeparators(QFileInfo(workspace).absolutePath() + "/registry").toStdWString();
        const std::wstring name = QDir::toNativeSeparators(runner).toStdWString(), value = L"GpuPreference=2;";
        require(!RegLoadAppKeyW(hive.c_str(), &mine, KEY_ALL_ACCESS, 0, 0) &&
                    !RegCreateKeyExW(mine, L"Software\\Microsoft\\DirectX\\UserGpuPreferences", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &key, nullptr) &&
                    !RegSetValueExW(key, name.c_str(), 0, REG_SZ, reinterpret_cast<const BYTE *>(value.c_str()), DWORD(2 * value.size() + 2)) &&
                    !RegOverridePredefKey(HKEY_CURRENT_USER, mine),
                "建不了临时的注册表");
        for (const auto &[mode, expected, words] : {Case{"idle", Check::Good, "应用用的是你在 Windows“图形设置”里选的显卡"},
                                                    Case{"weak idle", Check::Advice, "可能缺少需要的功能"}}) {
            act("IPA_TEST_GRAPHICS", mode);
            inspectAgain();
            require(stateOf("graphics").state == expected && stateOf("graphics").text.contains(words), "选过显卡：" + stateOf("graphics").text);
        }
        RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
        RegCloseKey(key);
        RegCloseKey(mine);
        act("IPA_TEST_GRAPHICS", "good");
    }
    act("IPA_TEST_RUNNER", "broken");
    inspectAgain();
    require(stateOf("program").state == Check::Blocked && stateOf("program").text.contains("一启动就出错"), "运行器出错：" + stateOf("program").text);
    act("IPA_TEST_RUNNER", "good");
    const QByteArray path = qgetenv("PATH");
    qputenv("PATH", "C:\\Windows\\System32;C:\\Windows"); // 找不到 Qt，和缺 DLL 的运行器一样
    inspectAgain();
    qputenv("PATH", path);
    require(stateOf("program").state == Check::Blocked && stateOf("program").text.contains("缺少运行需要的组件"),
            "缺 DLL：" + stateOf("program").text + stateOf("program").detail);
    const QString script = workspace + "/scripts/msl_to_hlsl.py", shim = build + "/native-guest/IPAShim.dylib";
    require(QFile::rename(script, script + ".gone"), "挪不走脚本");
    inspectAgain();
    require(stateOf("program").state == Check::Blocked && stateOf("program").text.contains("缺少 msl_to_hlsl.py，可能被安全软件删掉了"),
            "缺翻译脚本，连测试应用都打不开");
    { // 发布包的样子：脚本和 Python 都在运行器旁边
        const QString beside = build + "/native/Release/";
        QStringList files{"python/python.exe", "dxc/dxcompiler.dll"};
        for (const char *name : {"compile_metal_library.py", "compile_native_msl.py", "msl_to_hlsl.py"})
            files << QString("scripts/") + name;
        for (const auto &file : files)
            put(beside + file);
        inspectAgain();
        require(stateOf("program").state == Check::Advice && stateOf("program").text.contains("缺少 dxc.exe。多数应用还能打开"), "缺附加文件只提醒");
        for (const char *folder : {"python", "dxc", "scripts"})
            eraseTree(beside + folder);
    }
    require(QFile::rename(script + ".gone", script) && QFile::rename(shim, shim + ".gone"), "挪不走垫片");
    inspectAgain();
    require(stateOf("program").state == Check::Blocked && stateOf("program").text.contains("缺少 IPAShim.dylib"), "缺核心文件要处理");
    require(QFile::rename(shim + ".gone", shim), "放不回垫片");
    state["deviceState"] = absentDrive() + "存档";
    inspectAgain();
    require(stateOf("disk").state == Check::Blocked && stateOf("disk").text.contains("找不到存档所在的磁盘"), "存档的磁盘不在：" + stateOf("disk").text);
    state.remove("deviceState");
    lib.rememberDevice("dev.example.opened", lib.devicePath(state));
    inspectAgain();
    require(stateOf("disk").state == Check::Advice && stateOf("disk").text.contains("请在设置的“设备”里看看存档位置对不对"),
            "打开过应用，存档文件夹却不在：" + stateOf("disk").text);
    eraseTree(workspace + "/app/installed");
    inspectAgain();

    begin("试运行");
    for (const auto &[mode, words] : {std::pair{"failing", "显卡驱动没有提供需要的功能"},
                                      std::pair{"odd", "点上面的“复制检查结果”，发给开发者，地址在“先看这里.txt”里"},
                                      std::pair{"blank", "但是没有画面"}, std::pair{"dark", "但是画面不对"}}) {
        act("IPA_TEST_RUNNER", mode);
        press(buttonOf(page(), "试运行") ? "试运行" : "再试一次");
        require(trial.running() && !buttonOf(page(), "重新检查")->isEnabled(), "试运行时不能重新检查");
        until([&] { return !trial.running(); }, 20000, "试运行结束");
        shows(words, QString("试运行 ") + mode);
        hides("D3D12CreateDevice", "英文原文只进报告");
        hides("已确认", QString("试运行 ") + mode);
    }
    require(environmentReport().contains("画面颜色和预期不同"), "报告里要有试运行的细节");
    pretend({{"graphics", Check::Advice}, {"memory", Check::Unknown}});
    shows("请看下面“试运行”的说明，也看看：显卡、内存。", "试运行失败，又有留意项");
    pretend({});
    shows("试运行没有成功", "总结论");
    picture("试运行没有成功", 1500);
    act("IPA_TEST_RUNNER", "hang");
    press("再试一次");
    picture("试运行中", 1500);
    press("停止");
    until([&] { return !trial.running(); }, 10000, "停下试运行");
    hides("试运行没有成功", "停下不算失败");
    act("IPA_TEST_RUNNER", "good");
    press("试运行");
    until([&] { return !trial.running(); }, 20000, "试运行结束");
    shows("已确认能打开应用", "试运行通过");
    shows("2.1 秒出现画面", "试运行通过");
    require(state.contains("trial") && readObject(lib.statePath()).contains("trial"), "通过以后要记下来");
    picture("结论-已确认", 1500);
    const QString sample = build + "/native-guest/NativeSceneApp.app/NativeSceneApp";
    require(QFile::rename(sample, sample + ".gone"), "挪不走测试应用");
    press("再试一次");
    shows("自带的测试应用不见了", "测试应用不在");
    shows("已确认能打开应用", "没试成，不推翻上次的结论");
    require(QFile::rename(sample + ".gone", sample), "放不回测试应用");
    act("IPA_TEST_GRAPHICS", "newer");
    inspectAgain();
    hides("已确认能打开应用", "换了驱动以后");
    act("IPA_TEST_GRAPHICS", "good");
    inspectAgain();
    shows("已确认能打开应用", "驱动换回来");
    {
        QFile changed(runner);
        require(changed.open(QIODevice::Append) && changed.write("x") == 1, "改不了运行器");
    }
    inspectAgain();
    hides("已确认能打开应用", "换了运行器以后");

    begin("反复进出、换颜色、关窗口");
    QRandomGenerator dice(20261222);
    for (int i = 0; i < 20; ++i) {
        checkedAt = {};
        openPage("environment");
        settle(int(dice.bounded(60)));
        chooseSection("library");
        settle(int(dice.bounded(30)));
    }
    openPage("environment");
    for (int i = 0; i < 20; ++i) {
        state["appearance"] = i % 2 ? "light" : "dark";
        const auto scroll = [&] {
            for (auto *area : page()->findChildren<QScrollArea *>())
                return area->verticalScrollBar();
            throw std::runtime_error("页面不能滚动");
        };
        settle(20);
        scroll()->setValue(120);
        const int place = scroll()->value(); // 没有字体时页面短一些，滚不到 120
        const auto *same = page();
        retheme();
        require(page() == same, "换颜色不用重新生成页面");
        if (i % 3 == 0)
            openPage("environment"); // 别的事会让它重新生成，也要停在原处
        settle(20 + int(dice.bounded(40)));
        require(pageName == "environment", "换颜色以后不该离开这一页");
        require(place > 0 && scroll()->value() == place, QString("换颜色以后要停在 %1，现在是 %2").arg(place).arg(scroll()->value()));
    }
    // 用键盘切换分类：页面换了，焦点还在分类上，可以接着按。
    const auto tabs = [&] {
        for (auto *widget : page()->findChildren<QWidget *>())
            if (widget->accessibleName() == "设置的分类")
                return widget;
        throw std::runtime_error("没有分类");
    };
    tabs()->setFocus(Qt::TabFocusReason);
    for (const char *name : {"storage", "general", "environment"}) {
        openPage(name);
        require(focusWidget() == tabs(), QString("切到 %1 以后，焦点不在分类上").arg(name));
    }
    buttonOf(page(), "复制检查结果")->setFocus(Qt::MouseFocusReason);
    openPage("storage"); // 这一页没有那个按钮，也不能跑到最上面的按钮去
    require(page()->isAncestorOf(focusWidget()), "焦点离开了这一页");
    openPage("environment");
    for (int i = 0; i < 20; ++i) {
        Library other = lib;
        QTemporaryDir preferences;
        other.preferencesOverride = preferences.filePath("studio.json");
        Studio second(other);
        second.show();
        second.openPage("environment");
        settle(int(dice.bounded(80)));
        second.close();
    }
    until([&] { return !checking; }, 40000, "检查结束");

    const auto titled = [&](const QString &title) {
        QVector<Entry> found;
        for (const auto &entry : entries)
            if (entry.title == title)
                found << entry;
        return found;
    };
    begin("安装：进度、取消、旧版本提示");
    chooseSection("library");
    const auto package = [&](const char *name) { return packages + "/" + name; };
    importPaths({package("Alpha-1.0.ipa")});
    require(installBar->isVisible(), "安装时要有横条");
    until([&] { return !loading; }, 20000, "装好第一个");
    require(entries.size() == 1 && toasted() == "已装好 Alpha" && current() && current()->title == "Alpha", "装好第一个：" + toasted());
    importPaths({package("Alpha-2.0.ipa")});
    until([&] { return !loading; }, 20000, "装好新版本");
    require(entries.size() == 2 && toasted().contains("旧版本还在，不需要可以卸载，存档会留着"), "装好新版本：" + toasted());
    // 在设置页或正在搜索时装完，不把人拉走。
    settings();
    importPaths({package("Beta.ipa")});
    until([&] { return !loading; }, 20000, "装好另一个");
    require(entries.size() == 3 && pageName == "general" && page(), "在设置页时不该被拉回主页");
    chooseSection("library");
    search->setText("Beta");
    importPaths({package("Gamma.ipa")});
    until([&] { return !loading; }, 20000, "搜索时装好一个");
    require(search->text() == "Beta" && grid->count() == 1, "装完不该清掉搜索");
    search->clear();
    // 还带着 App Store 加密的装不上，解包之前就说清楚。解密过的（Gamma，标记是 0）照常能装。
    for (const char *name : {"Locked.ipa", "LockedFat.ipa"}) {
        QString said;
        QTimer look; // 界面要等这个弹窗关掉才往下走，所以在它开着的时候看
        connect(&look, &QTimer::timeout, this, [&] {
            if (auto *box = openDialog()) {
                const auto *details = box->findChild<QPlainTextEdit *>("importFailureDetails");
                said = box->text() + (details ? details->toPlainText() : QString());
                box->reject();
            }
        });
        look.start(20);
        importPaths({package(name)});
        until([&] { return !said.isEmpty() && !loading; }, 20000, "加密的应用要被拒绝");
        require(said.contains("还带着 App Store 的加密") && entries.size() == 4 &&
                    !QFileInfo::exists(workspace + "/app/installed/apps/" + QFileInfo(name).baseName()),
                QString(name) + "：" + said);
    }
    // 菜单开着的时候装好了别的应用，菜单还是给原来那个用的。
    const QString chosen = current()->path;
    QString then;
    importPaths({package("Delta.ipa")});
    QTimer::singleShot(0, this, [&] {
        until([&] { return !loading; }, 20000, "菜单开着时装好一个");
        then = current() ? current()->path : QString();
        QApplication::activePopupWidget()->close();
    });
    appMenu(mapToGlobal(QPoint(40, 40)));
    require(titled("Delta").size() == 1 && then == chosen, "菜单开着时选中项变成了 " + then);
    arrived = titled("Delta").first().path; // 已经装好、应用库还在重新读的时候才打开菜单，也一样
    load();
    QTimer::singleShot(0, this, [&] {
        until([&] { return !loading; }, 20000, "菜单开着时读完应用库");
        then = current() ? current()->path : QString();
        QApplication::activePopupWidget()->close();
    });
    appMenu(mapToGlobal(QPoint(40, 40)));
    require(then == chosen, "读完应用库，菜单对着的应用变成了 " + then);
    // 五个里面装到第三个时取消。
    const int had = int(entries.size());
    importPaths({package("One.ipa"), package("Two.ipa"), package("Three.ipa"), package("Four.ipa"), package("Five.ipa")});
    const auto watch = installing->watch;
    until([&] { return watch->package >= 3 && watch->done > 0; }, 30000, "装到第三个");
    installBar->action->click();
    require(!installBar->action->isEnabled(), "取消以后按钮不能再点");
    until([&] { return !loading; }, 30000, "取消结束");
    require(entries.size() == had + 2, QString("取消以后应当只多两个，现在多 %1 个").arg(entries.size() - had));
    require(toasted() == "已取消。已经装好的不受影响。" && !installBar->isVisible() && !openDialog(), "取消以后：" + toasted());
    require(QDir(workspace + "/app/installed/.staging").isEmpty(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot), "取消以后留下了解到一半的内容");
    require(!QFileInfo::exists(workspace + "/app/installed/apps/Three"), "没装完的不该留下");
    installing = Installing{std::make_shared<InstallWatch>(), {"光·遇-0.16.8", "快影-8.24.0", "微信-8.0.80", "豆包-15.7.0", "灵光-2.2.20"}};
    installing->watch->package = 2;
    installing->watch->done = 1200000000;
    installing->watch->total = 2800000000;
    renewInstall();
    act("IPA_TEST_SETUP", "progress");
    prepareSystemFiles({});
    until([&] { return setup.progress().speed > 0; }, 15000, "准备进度");
    require(installBar->isVisible() && setupBar->isVisible(), "两条横条同时显示");
    toast->say("已加入收藏", 60000);
    picture("主页-两条横条");
    resize(880, 560);
    settle(20);
    require(installBar->isVisible() && !setupBar->isVisible(), "窗口矮的时候只显示一条");
    resize(1180, 800);
    settle(20);
    require(setupBar->isVisible(), "窗口高了又显示两条");
    installing.reset();
    renewInstall();

    begin("准备时关窗口");
    act("IPA_TEST_RUNNER", "good");
    // 先答应丢掉排队的安装，后来又决定不关窗口：排队的还要接着装。
    const auto before4 = entries.size();
    importPaths({package("Three.ipa")});
    importPaths({package("Four.ipa"), package("Five.ipa")});
    require(queuedImports.size() == 2, "应当有两个在排队");
    QTimer::singleShot(0, this, [&] {
        QTimer::singleShot(0, this, [&] { answer("继续准备"); });
        answer("关闭窗口");
    });
    close();
    require(isVisible() && setup.running(), "选继续准备就不关窗口");
    until([&] { return !loading && queuedImports.isEmpty(); }, 40000, "装完排队的");
    require(entries.size() == before4 + 3, QString("应当多装三个，现在多 %1 个").arg(entries.size() - before4));
    QTimer::singleShot(0, this, [&] {
        if (openDialog())
            snap(openDialog(), "关窗询问-准备中");
        answer("继续准备");
    });
    close();
    require(isVisible() && setup.running(), "选继续准备就不关窗口");
    QTimer::singleShot(0, this, [&] { answer("停止并关闭"); });
    close();
    require(!isVisible() && setup.stopping(), "停止并关闭");
    until([&] { return !setup.running(); }, 15000, "关窗以后停下");
    comeForward();
    require(isVisible(), "再次打开时把原来的窗口叫回来");
    showMaximized();
    showMinimized();
    comeForward();
    require(isMaximized() && !isMinimized(), "叫回来的窗口还是最大化");
    showNormal();
    resize(1180, 800);
    prepareSystemFiles(workspace + "/firmware/自己的.ipsw");
    QString told;
    QTimer::singleShot(0, this, [&] {
        told = openDialog() ? openDialog()->text() : QString();
        answer("继续准备");
    });
    close();
    require(told.contains("你的固件不会动，下次要从头解压"), "用自己的固件时关窗口：" + told);
    setup.stop();
    until([&] { return !setup.running(); }, 15000, "停下");

    begin("运行状态");
    lookAtSystemFiles();
    require(systemFiles->state == SystemFiles::Ready, "系统文件应当齐全");
    grid->setCurrentRow(0);
    const QString title = current()->title, key = current()->key();
    act("IPA_TEST_RUNNER", "app");
    hero->open->click();
    require(running.size() == 1 && hero->reveal->isVisible() && !hero->reveal->isEnabled() && hero->quit->isEnabled() && !hero->open->isEnabled(),
            "刚启动时还不能切到窗口");
    require(hero->accessibleDescription().contains("正在打开，已等") && hero->accessibleDescription().contains("第一次会慢一些"),
            "刚启动：" + hero->accessibleDescription());
    until([&] { return hero->reveal->isEnabled(); }, 10000, "窗口出现");
    require(hero->accessibleDescription().contains("已打开"), "窗口出现以后");
    picture("运行-已打开");
    hero->quit->click();
    require(hero->accessibleDescription().contains("正在关闭，等它保存完") && !hero->quit->isEnabled(), "正在关闭");
    until([&] { return running.isEmpty(); }, 10000, "应用关闭");
    require(!openDialog() && QFileInfo::exists(lib.devicePath(state) + "/saved.json"), "正常关闭要存完，也不弹失败窗口");
    {
        // 没有改过设置时，也要给运行器一份设置文件，里面是照这台电脑算好的值。
        const QString file = readObject(lib.devicePath(state) + "/saved.json").value("display").toString();
        const auto given = readObject(file), kept = readObject(lib.settingsPath());
        const auto computer = computerPlace();
        require(file.startsWith(workspace + "/app/logs/studio-") && file.endsWith(".settings.json"), "启动用的设置文件：" + file);
        require(given.value("languages").toArray() == QJsonArray::fromStringList(computer.languages) && given.value("region") == computer.region &&
                    given.value("time_zone") == computer.timeZone && given.value("interface_style") == (computer.dark ? "dark" : "light"),
                "没有选过的项目要跟随电脑：" + QString::fromUtf8(QJsonDocument(given).toJson(QJsonDocument::Compact)));
        require(!kept.contains("languages") && !kept.contains("time_zone"), "算好的值不能写回用户的设置");
    }
    act("IPA_TEST_RUNNER", "slow");
    launch();
    settle(1200);
    picture("运行-正在打开");
    running[key].since = QDateTime::currentDateTime().addSecs(-75);
    lookAtRunning();
    require(hero->accessibleDescription().contains("还没有画面，已等 75 秒。可以继续等，也可以关闭它"), "等很久：" + hero->accessibleDescription());
    picture("运行-等很久");
    bool asked = false;
    QTimer::singleShot(0, this, [&] {
        if (auto *box = openDialog()) {
            asked = box->text().contains("它还没有显示画面，只能直接结束") && box->defaultButton()->text() == "继续等";
            snap(box, "关闭-没有画面");
            answer("直接结束");
        }
    });
    quitApp();
    until([&] { return running.isEmpty(); }, 10000, "直接结束");
    require(asked && !openDialog() && toasted() == "已关闭 " + title, "自己结束的不算失败：" + toasted());
    act("IPA_TEST_RUNNER", "stuck");
    launch();
    until([&] { return hero->reveal->isEnabled(); }, 10000, "窗口出现");
    quitApp();
    settle(1500);
    require(hero->quit->text() == "关闭应用" && !hero->quit->isEnabled(), "十秒以内不提强行关闭");
    until([&] { return hero->quit->text() == "强行关闭"; }, 15000, "强行关闭出现");
    require(hero->accessibleDescription().contains("还没有关掉，可能卡住了") && hero->quit->isEnabled(), "卡住了");
    picture("运行-卡住了");
    QTimer::singleShot(0, this, [&] { answer("直接结束"); });
    hero->quit->click();
    until([&] { return running.isEmpty(); }, 10000, "强行关闭");
    act("IPA_TEST_RUNNER", "failing");
    launch();
    until([&] { return running.isEmpty() && openDialog(); }, 10000, "失败弹窗");
    require(openDialog()->text().contains("显卡驱动没有提供需要的功能") &&
                openDialog()->text().split('\n').last().startsWith("程序给出的信息：ipa-runner: D3D12CreateDevice failed"),
            "失败弹窗：" + openDialog()->text());
    snap(openDialog(), "失败弹窗");
    openDialog()->close();
    settle(50);
    for (const bool closed : {false, true}) { // 弹窗出现时库窗口不在眼前，点了按钮要把它叫出来
        launch();
        closed ? void(close()) : showMinimized();
        until([&] { return running.isEmpty() && openDialog(); }, 10000, "失败弹窗");
        require(answer("环境检查") && isVisible() && !isMinimized() && pageName == "environment" && page(), "环境检查要叫出库窗口");
        until([&] { return !checking; }, 40000, "检查结束");
        chooseSection("library");
    }
    // 运行器的这几句话要能认出来（native/src/metal_library.cpp、d3d12_pipeline.cpp、bsd.cpp）。
    const QString ending = QFileInfo(workspace).absolutePath() + "/ending";
    const char *stopped = "[exec] stopped: Metal bridge: ";
    for (const auto &[start, line, words] :
         {std::tuple{stopped, R"(file_size: 系统找不到指定的文件。: "C:\x\scripts\msl_to_hlsl.py" (operation 16))", "缺少程序文件"},
          std::tuple{stopped, "MSL translator or Python runtime is missing (operation 16)", "缺少程序文件"},
          std::tuple{stopped, "CreateGraphicsPipelineState HRESULT 2147942487 (operation 16)", "应用要的画面画不出来"},
          std::tuple{"[exec] abort_with_payload namespace=13 code=0x4 payload=83 bytes: ", "Metal failed to build render pipeline",
                     "应用要的画面画不出来"},
          std::tuple{"[exec] stopped: LaunchDaemon com.apple.cfprefsd.xpc.daemon: ",
                     "iopolicysys private entitlement requires the device static trust cache", "系统文件不完整"},
          std::tuple{stopped, "something new", "把错误信息发给开发者，地址在“先看这里.txt”里"}}) {
        put(ending + ".log", QByteArray(start) + line + "\n[translations] 336 compiled\n");
        const auto failure = describeExit(ending, 134, false);
        require(failure.summary.contains(words) && failure.reason.contains(line) && failure.known == !QByteArray(line).startsWith("something"),
                QString(line) + "：" + failure.summary + failure.reason);
    }

    begin("卸载、应用详情、设置");
    for (int i = 0; i < grid->count(); ++i)
        if (entries[grid->item(i)->data(Qt::UserRole).toInt()].title == "Beta")
            grid->setCurrentRow(i);
    QTimer::singleShot(0, this, [&] {
        auto *box = openDialog();
        if (!box)
            return;
        snap(box, "卸载");
        for (auto *button : box->findChildren<QAbstractButton *>())
            if (auto *erase = dynamic_cast<Toggle *>(button))
                erase->click();
        snap(box, "卸载-连存档");
        box->reject();
    });
    confirmUninstall(*current());
    const Entry shown = *current();
    require(shown.title == "Beta", "选中的应当是 Beta");
    openPage("app");
    shows("和其他应用一样", "应用详情");
    {
        QAbstractButton *local = nullptr;
        for (auto *button : page()->findChildren<QAbstractButton *>())
            if (button->accessibleName() == "本地网络")
                local = button;
        require(local && !local->isChecked(), "本地网络应当默认关闭");
        auto online = state;
        online["network"] = true;
        const auto baseline = lib.nativeArguments(shown, online, {});
        require(!baseline.contains("--local-network"), "默认启动参数");
        local->click();
        auto granted = readObject(lib.statePath());
        granted["network"] = true;
        auto args = lib.nativeArguments(shown, granted, {});
        require(args.removeAll("--local-network") == 1 && args == baseline, "允许本地网络只多一个参数");
        require(lib.nativeArguments(shown, granted, {}).indexOf("--local-network") == baseline.indexOf("--network") + 1,
                "本地网络参数应紧跟联网参数");
        auto other = shown;
        other.id += ".other";
        require(!lib.nativeArguments(other, granted, {}).contains("--local-network"), "不能授予其他应用");
        online["network"] = false;
        granted["network"] = false;
        require(lib.nativeArguments(shown, granted, {}) == lib.nativeArguments(shown, online, {}), "离线参数不受授权影响");
        local->click();
        auto revoked = readObject(lib.statePath());
        require(!revoked.value("localNetwork").toObject().contains(shown.id), "撤销本地网络权限");
        revoked["network"] = true;
        require(lib.nativeArguments(shown, revoked, {}) == baseline, "撤销后恢复原启动参数");
    }
    settingsButton->click();
    require(pageName == "general", "在应用详情里点设置，要到设置");
    openPage("app");
    picture("应用详情", 1200);
    put(lib.ownDisplayPath(shown.id), "{坏的");
    openPage("app");
    require(!QFileInfo::exists(lib.ownDisplayPath(shown.id)) && toasted().contains("已改回和其他应用一样"), "单独的设置坏了要改回来");
    {
        Flashes flashes;
        for (const char *name : {"app", "general", "network", "display", "access", "language", "time", "location", "photos", "storage", "environment", "interface",
                                 "about", "location/city",
                                 "language/region", "language/add", "language/weekday", "time/zone"}) {
            openPage(name);
            settle(30);
            require(pageName == name && page() && !openDialog(), QString("打不开这一页：") + name);
        }
        require(!flashes.count, QString("打开这几页时闪出了 %1 个窗口").arg(flashes.count));
        until([&] { return !checking; }, 40000, "检查结束");
    }
    // 弹窗开着的时候这一页可能重新生成。关掉弹窗以后，不能再碰已经不在的控件。
    const auto locked = [&](const QString &file, const QString &name, const std::function<void()> &change) {
        require(QFileInfo(file).isFile() && QFile::setPermissions(file, QFile::ReadOwner), "改不了只读：" + file);
        openPage(name);
        bool warned = false;
        QTimer look;
        connect(&look, &QTimer::timeout, this, [&] {
            if (auto *box = openDialog()) {
                look.stop();
                warned = box->windowTitle() == "设置未保存";
                openPage(name);
                settle(30);
                box->accept();
            }
        });
        look.start(10);
        change();
        require(!warned, "弹窗要等这次点击处理完再出现：" + name);
        until([&] { return warned; }, 5000, "设置未保存的弹窗");
        settle(300);
        require(QFile::setPermissions(file, QFile::ReadOwner | QFile::WriteOwner) && pageName == name && page() && !openDialog(), "弹窗以后：" + name);
    };
    const auto devices = [&] {
        for (auto *button : page()->findChildren<QAbstractButton *>())
            if (button->property("profile").isValid() && !button->isChecked())
                return button->click();
        throw std::runtime_error("没有设备卡");
    };
    require(!QFileInfo::exists(lib.settingsPath()) && this->change(lib.settingsPath(), {}), "没有改过设置时还没有这个文件，第一次改才有");
    locked(lib.settingsPath(), "general", devices);
    saveObject(lib.ownDisplayPath(shown.id), {});
    locked(lib.ownDisplayPath(shown.id), "app", [&] {
        for (auto *widget : page()->findChildren<QWidget *>())
            if (auto *choice = dynamic_cast<Segments *>(widget); choice && choice->accessibleName() == "用哪份设置")
                return choice->changed("shared");
        throw std::runtime_error("没有选用哪份设置的开关");
    });
    require(QFile::remove(lib.ownDisplayPath(shown.id)), "删不了单独的设置");

    begin("设置的每一页");
    const auto named = [&](const QString &name) {
        for (auto *widget : page()->findChildren<QWidget *>())
            if (widget->accessibleName() == name || (qobject_cast<QAbstractButton *>(widget) && qobject_cast<QAbstractButton *>(widget)->text() == name))
                return widget;
        throw std::runtime_error(("页面上没有 " + name).toStdString());
    };
    const auto tap = [&](const QString &name) { qobject_cast<QAbstractButton *>(named(name))->click(); };
    const auto pick = [&](const QString &name, const QString &value) {
        auto *choice = dynamic_cast<Segments *>(named(name));
        require(choice && choice->changed, "不是一排选项：" + name);
        choice->choose(value);
    };
    const auto strike = [](QWidget *to, int code) {
        for (const auto type : {QEvent::KeyPress, QEvent::KeyRelease}) {
            QKeyEvent event(type, code, Qt::NoModifier);
            QApplication::sendEvent(to, &event);
        }
    };
    const auto kept = [&] { return readObject(lib.settingsPath()); };
    const auto sharedBefore = kept();
    settings();
    picture("常用", 1200);
    openPage("display");
    tap("深色");
    require(kept().value("interface_style") == "dark", "深色没有存下来");
    for (int i = 0; i < 3; ++i)
        strike(named("文字大小"), Qt::Key_Right);
    require(kept().value("text_size") == "XXXL", "字号没有存下来：" + kept().value("text_size").toString());
    shows("正文 23 点", "字号的说明");
    tap("粗体文本");
    pick("屏幕刷新率", "120");
    require(kept().value("bold_text") == true && kept().value("refresh_hz") == 120, "粗体和刷新率");
    picture("显示与亮度", 1500);
    tap("跟随这台电脑");
    tap("粗体文本");
    for (int i = 0; i < 3; ++i)
        strike(named("文字大小"), Qt::Key_Left);
    require(!kept().contains("interface_style") && !kept().contains("text_size") && !kept().contains("bold_text"), "回到默认要从文件里拿掉");
    openPage("access");
    tap("增强对比度");
    tap("减弱动态效果");
    require(kept().value("increase_contrast") == true && kept().value("reduce_motion") == true, "辅助功能");
    picture("辅助功能");
    tap("增强对比度");
    tap("减弱动态效果");

    openPage("language");
    picture("语言与地区-跟随电脑", 1100);
    tap("跟随这台电脑");
    settle(400);
    const auto computer = computerPlace();
    require(kept().value("languages").toArray() == QJsonArray::fromStringList(computer.languages) && kept().value("region") == computer.region,
            "关掉跟随以后，先从电脑现在的值开始");
    tap("添加语言");
    settle(400);
    require(pageName == "language/add" && focusWidget() && focusWidget()->objectName() == "filter", "打开以后可以直接打字搜索");
    static_cast<QLineEdit *>(focusWidget())->setText("日语");
    picture("添加语言");
    strike(focusWidget(), Qt::Key_Return);
    settle(400);
    require(pageName == "language" && kept().value("languages").toArray().first() == "ja", "新加的语言排在最前面");
    tap("往前排：" + languageName(computer.languages.first()));
    settle(400);
    require(kept().value("languages").toArray().at(1) == "ja", "往前排");
    tap("移除：日语");
    settle(400);
    require(!kept().value("languages").toArray().contains("ja"), "移除语言");
    tap("地区");
    settle(400);
    require(pageName == "language/region", "打开地区");
    static_cast<QLineEdit *>(focusWidget())->setText("没有这个地方");
    strike(focusWidget(), Qt::Key_Return);
    settle(50);
    require(pageName == "language/region", "没有搜到就不能选");
    static_cast<QLineEdit *>(focusWidget())->setText("美国");
    strike(focusWidget(), Qt::Key_Return);
    settle(400);
    require(pageName == "language" && kept().value("region") == "US", "选地区：" + kept().value("region").toString());
    shows("US$12,345.67", "金额的写法跟着地区变");
    pick("日历", "buddhist");
    pick("温度", "fahrenheit");
    pick("长度和重量", "uk");
    settle(400);
    openPage("language/weekday");
    settle(300);
    {
        auto *list = dynamic_cast<PickList *>(named("每周第一天"));
        require(list, "没有星期的列表");
        list->pick(1);
    }
    settle(400);
    require(pageName == "language" && kept().value("first_weekday") == 2 && kept().value("calendar") == "buddhist" &&
                kept().value("temperature") == "fahrenheit" && kept().value("measurement") == "uk",
            "地区的习惯：" + QString::fromUtf8(QJsonDocument(kept()).toJson(QJsonDocument::Compact)));
    require(named("每周第一天")->accessibleDescription() == "星期一", "每周第一天：" + named("每周第一天")->accessibleDescription());
    picture("语言与地区-自己选", 1500);

    openPage("time");
    pick("时间写法", "24");
    tap("时区跟随这台电脑");
    settle(400);
    require(kept().value("time_zone") == computer.timeZone, "时区先从电脑现在的值开始");
    tap("时区");
    settle(400);
    static_cast<QLineEdit *>(focusWidget())->setText("纽约");
    picture("时区");
    strike(focusWidget(), Qt::Key_Return);
    settle(400);
    require(pageName == "time" && kept().value("time_zone") == "America/New_York" && kept().value("clock") == "24", "选时区");
    require(named("时区")->accessibleDescription() == "纽约，" + zoneOffset("America/New_York"), "时区：" + named("时区")->accessibleDescription());
    picture("日期与时间");
    {
        const auto given = lib.launchSettings({});
        require(given.value("region") == "US" && given.value("time_zone") == "America/New_York" && given.value("interface_style") == (computer.dark ? "dark" : "light"),
                "启动时用自己选的值，没选的跟随电脑");
    }
    tap("时区跟随这台电脑");
    settle(400);
    require(!kept().contains("time_zone"), "再打开就又跟随电脑");

    openPage("location");
    require(!kept().contains("location") && !lib.launchSettings({}).contains("location"), "没有打开时，不给应用位置");
    tap("告诉应用一个位置");
    settle(400);
    require(coordinates(kept().value("location").toObject()) == cityOf(computer.timeZone), "先从电脑时区的城市开始");
    tap("城市");
    settle(400);
    require(pageName == "location/city", "打开城市");
    static_cast<QLineEdit *>(focusWidget())->setText("上海");
    picture("城市");
    strike(focusWidget(), Qt::Key_Return);
    settle(400);
    require(pageName == "location" && coordinates(kept().value("location").toObject()) == "31.2304,121.4737" &&
                named("城市")->accessibleDescription() == "上海",
            "选城市：" + QString::fromUtf8(QJsonDocument(kept()).toJson(QJsonDocument::Compact)));
    const auto type = [&](const QString &text) {
        auto *line = static_cast<QLineEdit *>(named("纬度和经度"));
        line->setText(text);
        strike(line, Qt::Key_Return);
        settle(400);
        return coordinates(kept().value("location").toObject());
    };
    require(type("91, 0") == "31.2304,121.4737" && type("上海") == "31.2304,121.4737", "不是经纬度的不保存");
    require(type(" -33.86， 151.2 ") == "-33.86,151.2" && named("城市")->accessibleDescription() == "自己填的位置", "自己填的经纬度");
    require(coordinates(lib.launchSettings({}).value("location").toObject()) == "-33.86,151.2", "启动时带着这个位置");
    picture("定位", 1100);
    tap("告诉应用一个位置");
    settle(400);
    require(!kept().contains("location"), "关掉以后不留位置");

    { // 照片：一个文件夹、给不给应用看、记住的回答
        const QString usual = workspace + "/app/照片", chosen = QFileInfo(workspace).absolutePath() + "/一个名字很长的照片文件夹/2026年去北海道的旅行/挑出来的照片";
        const QString answers = lib.devicePath(state) + "/photo-access.json", runnerWas = runner + ".was";
        const auto given = [&] { // 启动时交给运行器的，不真的启动
            QProcess process;
            lib.prepareLaunch(process, shown, state);
            const auto args = process.arguments();
            require(args.at(args.size() - 2) == "--" && args.last() == shown.id, "应用的标识要排在最后：" + args.join(' '));
            const auto value = [&](const QString &name) { return args.contains(name) ? args.at(args.indexOf(name) + 1) : QString("没有"); };
            return value("--photos") + "，" + value("--photo-access");
        };
        const auto saved = [&] { return readObject(lib.statePath()); };
        const auto reads = [&] { return textOf(page()).remove(QChar(0x200b)); };
        openPage("photos");
        require(!QFileInfo::exists(usual) && reads().contains(QDir::toNativeSeparators(usual)) && !textOf(page()).contains("还没有照片功能"),
                "默认的照片文件夹，还不能建：" + reads());
        require(!saved().contains("photosFolder") && !saved().contains("photoAccess") && given() == usual + "，ask" && !QFileInfo::exists(usual),
                "没有改过时：" + given());
        require(!buttonOf(page(), "恢复默认")->isEnabled() && !buttonOf(page(), "清除回答")->isEnabled(), "没有可以恢复和清掉的");
        picture("照片", 1100);
        tap("打开文件夹");
        require(QFileInfo(usual).isDir(), "点“打开文件夹”时才建");
        QDir().mkpath(chosen);
        const auto select = [&](const QString &folder) {
            bool answered = false;
            QTimer look;
            connect(&look, &QTimer::timeout, this, [&] {
                for (auto *w : QApplication::topLevelWidgets())
                    if (auto *box = qobject_cast<QFileDialog *>(w); box && box->isVisible()) {
                        look.stop();
                        answered = true;
                        box->setDirectory(QFileInfo(folder).absolutePath());
                        box->selectFile(folder);
                        // 文件名那一格已经有焦点时，selectFile 不会填名字，得到的是上一级文件夹。
                        auto *name = box->findChild<QLineEdit *>("fileNameEdit");
                        require(name, "选文件夹的窗口里没有文件名一格");
                        name->setText(QDir::toNativeSeparators(folder));
                        static_cast<QDialog *>(box)->accept();
                        return;
                    }
            });
            look.start(20);
            tap("更改…");
            require(answered && pageName == "photos", "没有选文件夹的窗口");
            settle(50);
        };
        select(chosen);
        require(saved().value("photosFolder") == chosen && given() == chosen + "，ask" && reads().contains(QDir::toNativeSeparators(chosen)),
                "换照片文件夹：" + given());
        pick("应用请求访问照片时", "allow");
        require(saved().value("photoAccess") == "allow" && given() == chosen + "，allow", "始终允许：" + given());
        saveObject(answers, {{"com.example.one", "allow"}, {"com.example.two", "deny"}});
        openPage("photos");
        shows("有 2 个应用。清除以后，应用下次请求时会重新询问。", "记住的回答");
        picture("照片-自己选的", 1100);
        tap("清除回答");
        settle(400);
        require(!QFileInfo::exists(answers) && !buttonOf(page(), "清除回答")->isEnabled(), "清掉记住的回答");
        shows("还没有。", "清掉以后");
        pick("应用请求访问照片时", "deny");
        require(given() == chosen + "，deny", "不允许：" + given());
        tap("恢复默认");
        settle(50);
        pick("应用请求访问照片时", "ask");
        require(!saved().contains("photosFolder") && !saved().contains("photoAccess") && given() == usual + "，ask" && QFileInfo(chosen).isDir(),
                "恢复默认：" + given());
        state["photosFolder"] = chosen;
        openPage("photos");
        select(usual);
        require(!saved().contains("photosFolder"), "选回默认的文件夹，就等于恢复默认：" + given());
        // 旧的运行器碰到不认识的参数会停下，所以不给它，页面上也要说明白
        require(QFile::rename(runner, runnerWas), "挪不开运行器");
        put(runner, "usage: ipa-runner [--mute-audio] [--network]\n");
        require(given() == "没有，没有", "旧的运行器不能带照片参数：" + given());
        openPage("photos");
        shows("现在的运行程序还没有照片功能", "旧的运行器");
        picture("照片-旧的运行器", 1100);
        require(QFile::remove(runner) && QFile::rename(runnerWas, runner) && QDir(usual).removeRecursively(), "放不回去");
    }
    openPage("about");
    shows("iOS 17.3.1（21D61）", "关于本机");
    picture("关于本机", 1000);

    // 一个应用自己的那一份
    openPage("app");
    pick("用哪份设置", "own");
    settle(400);
    tap("语言与地区");
    settle(400);
    require(pageName == "app/language", "打开应用自己的语言与地区");
    tap("跟随这台电脑");
    settle(400);
    require(!readObject(lib.ownDisplayPath(shown.id)).contains("region") && kept().value("region") == "US", "只改这个应用");
    require(lib.launchSettings(shown.id).value("region") == computer.region && lib.launchSettings({}).value("region") == "US", "启动时各用各的");
    picture("应用自己的语言与地区", 1100);
    for (const char *name : {"app/display", "app/access", "app/time", "app/time/zone", "app/location", "app/language/region"}) {
        openPage(name);
        settle(30);
        require(pageName == name && page() && !openDialog(), QString("打不开这一页：") + name);
    }
    strike(this, Qt::Key_Escape);
    require(pageName == "app/language", "Esc 回到上一页");
    settle(30);
    strike(this, Qt::Key_Escape);
    settle(30);
    require(pageName == "app", "Esc 再回到应用");
    settingsButton->click();
    require(pageName == "general", "在应用里点设置，要到设置");
    settle(30);
    settingsButton->click();
    require(!pages->currentIndex(), "在设置里再点一次，回到应用库");
    openPage("app/language");
    settingsButton->click();
    require(pageName == "general", "在应用的下一层点设置，也要到设置");
    require(QFile::remove(lib.ownDisplayPath(shown.id)), "删不了单独的设置");

    begin("切换页面的动画");
    if (motion(1)) {
        openPage("general");
        until([&] { return !curtain; }, 3000, "动画放完");
        const auto moves = [&](const QString &what, const std::function<void()> &go) {
            QElapsedTimer clock;
            clock.start();
            go();
            require(curtain && curtain->isVisible(), "没有动画：" + what);
            // 画面一直在动，但点得到下面的新页面
            require(curtain->testAttribute(Qt::WA_TransparentForMouseEvents) && curtain->focusPolicy() == Qt::NoFocus, "动画不能挡住操作");
            const auto early = grab().toImage();
            settle(90);
            require(!curtain || grab().toImage() != early, "画面没有动：" + what);
            until([&] { return !curtain; }, 3000, "动画放完：" + what);
            require(clock.elapsed() < 2500, "动画太久：" + what);
        };
        moves("换一项", [&] { openPage("display"); });
        moves("下一层", [&] { openPage("language/region"); });
        moves("上一层", [&] { leavePage(); });
        moves("回应用库", [&] { chooseSection("library"); });
        moves("换一栏", [&] { chooseSection("recent"); });
        chooseSection("library");
        until([&] { return !curtain; }, 3000, "动画放完");
        const QString look = state.value("appearance").toString();
        moves("换外观", [&] {
            state["appearance"] = theme().dark ? "light" : "dark";
            retheme();
        });
        // 还没放完就又换页、改窗口大小、换外观、关窗口
        for (const char *name : {"general", "time/zone", "time", "app", "language", "language/add", "about"}) {
            openPage(name);
            settle(15);
        }
        const QSize whole = size();
        resize(whole + QSize(60, 40));
        require(!curtain, "改大小时不能留着旧的画面");
        resize(whole);
        openPage("storage");
        state["appearance"] = look;
        retheme();
        settle(10);
        chooseSection("library");
        openPage("general");
        close();
        settle(600);
        comeForward();
        settle(300);
        require(isVisible() && !curtain && pageName == "general" && page(), "关窗口再叫回来");
        // 同一页重新生成时没有动画，也不回到顶上
        openPage("general");
        require(!curtain, "重新生成同一页不该有动画");
    }
    saveObject(lib.settingsPath(), sharedBefore);
    settings();
    const QString first = lib.devicePath(state), other = QFileInfo(workspace).absolutePath() + "/other-device";
    QDir().mkpath(other);
    const auto change = [&](const QString &to) {
        QTimer::singleShot(0, this, [&] {
            if (auto *box = openDialog()) {
                snap(box, "换存档位置");
                box->buttons().last()->click();
            }
        });
        chooseDevice(to);
    };
    change(other);
    require(lib.devicePath(state) == other && state.value("previousDeviceState").toString() == first, "换存档位置");
    shows("上一个存档位置", "换过以后");
    picture("常用-换过存档位置", 1300);
    change(state.value("previousDeviceState").toString());
    require(lib.devicePath(state) == first, "换回去");
    bool refused = false;
    QTimer::singleShot(0, this, [&] {
        if (auto *box = openDialog()) {
            refused = box->text().contains("这个文件夹存不了应用数据");
            box->accept();
        }
    });
    chooseDevice(absentDrive() + "存档");
    require(refused && lib.devicePath(state) == first, "写不了的位置不能换");
    // 存不下来就当作没有换过，不能这一次用新的、下次又回到旧的。
    const auto unchanged = state;
    require(QFile::setPermissions(lib.statePath(), QFile::ReadOwner), "改不了只读");
    QStringList heard;
    QTimer dismiss;
    connect(&dismiss, &QTimer::timeout, this, [&] {
        if (auto *box = openDialog()) {
            heard << box->windowTitle();
            box->buttons().last()->click();
        }
    });
    dismiss.start(20);
    chooseDevice(other);
    until([&] { return heard.size() == 2; }, 5000, "存不下来的提示");
    dismiss.stop();
    require(QFile::setPermissions(lib.statePath(), QFile::ReadOwner | QFile::WriteOwner), "改不回来");
    require(heard == QStringList({"换到这个存档文件夹？", "设置未保存"}) && lib.devicePath(state) == first &&
                state.value("previousDeviceState") == unchanged.value("previousDeviceState"),
            "存不下来的位置：" + heard.join("、"));

    begin("占用空间");
    put(build + "/host-cache/translations/a.bin", QByteArray(4000000, 'a'));
    put(build + "/host-cache/bundles/key/b.bin", QByteArray(2000000, 'b'));
    put(workspace + "/firmware/别的文件.zip", QByteArray(1000, 'c'));
    openPage("storage");
    until([&] { return buttonOf(page(), "清理…") && buttonOf(page(), "清理…")->isEnabled(); }, 20000, "算出大小");
    shows("6.0 MB。清掉以后，每个应用下次打开会像第一次那样慢一些", "缓存大小");
    shows("3.0 MB。删掉以后，再准备系统文件时要重新下载", "固件大小");
    picture("占用空间", 1100);
    until([&] { return buttonOf(page(), "清理…") && buttonOf(page(), "清理…")->isEnabled(); }, 20000, "算出大小");
    bool confirmed = false;
    const auto agree = [&](const QString &button) {
        confirmed = false;
        QTimer::singleShot(0, this, [&, button] {
            if (auto *box = openDialog()) {
                confirmed = box->defaultButton()->text() == "取消";
                snap(box, "清理-" + button);
                openPage("storage"); // 等回答的时候，这一页可能重新生成。隔一会再回答，旧的那一页这时才真的删掉
                QTimer::singleShot(30, this, [&, button] { answer(button); });
            }
        });
    };
    act("IPA_TEST_RUNNER", "slow");
    launch();
    press("清理…");
    require(!openDialog() && toasted() == "先关闭应用再试", "应用运行时不能清理：" + toasted());
    running.begin()->killed = true;
    running.begin()->process->kill();
    until([&] { return running.isEmpty(); }, 10000, "应用结束");
    act("IPA_TEST_RUNNER", "hang");
    trial.start(workspace);
    press("清理…");
    require(!openDialog() && toasted() == "请等试运行结束，或者到“环境检查”里停止它", "试运行时不能清理：" + toasted());
    trial.stop();
    act("IPA_TEST_RUNNER", "slow");
    {
        QFile busy(build + "/host-cache/bundles/key/b.bin"); // 有程序正在用的缓存整个留着
        require(busy.open(QIODevice::ReadOnly), "打不开缓存");
        agree("清理");
        press("清理…");
        until([&] { return !loading; }, 20000, "清理结束");
        require(confirmed && toasted().contains("有些文件正在使用，没有清理：bundles"), "清理结果：" + toasted());
        require(QFileInfo::exists(busy.fileName()) && !QFileInfo::exists(build + "/host-cache/translations"), "只留下正在用的");
    }
    until([&] { return buttonOf(page(), "删除…") && buttonOf(page(), "删除…")->isEnabled(); }, 20000, "算出大小");
    agree("删除");
    press("删除…");
    until([&] { return !loading; }, 20000, "删除固件");
    require(confirmed && !QFileInfo::exists(workspace + "/firmware/iPhone16,2_17.3.1_21D61_Restore.ipsw.part") &&
                QFileInfo::exists(workspace + "/firmware/别的文件.zip"),
            "只删自己下载的固件");
    // 卸载时留下的存档要能找到，也能删掉。
    const QString saved = lib.savesPath(shown.id, state) + "/files/1";
    put(saved, QByteArray(5000, 's'));
    lib.uninstall(shown, state, false);
    require(QFileInfo::exists(saved), "默认卸载不能动存档");
    load(true);
    openPage("storage");
    until([&] { return textOf(page()).contains("“Beta”的存档"); }, 20000, "列出留下的存档");
    picture("占用空间-留下的存档", 1100);
    until([&] { return textOf(page()).contains("“Beta”的存档"); }, 20000, "列出留下的存档");
    { // 这一页开着的时候又装上了，存档就不能再删
        const auto leftovers = lib.leftovers();
        require(leftovers.size() == 1, "留下的存档应当只有一份");
        importPaths({package("Beta.ipa")});
        until([&] { return !loading; }, 20000, "重新装上");
        require(pageName == "storage" && !textOf(page()).contains("“Beta”的存档"), "装上以后不再列出它的存档");
        QString why;
        try {
            lib.eraseSaves(leftovers.first());
        } catch (const std::exception &e) {
            why = QString::fromUtf8(e.what());
        }
        require(why.contains("又装上了") && QFileInfo::exists(saved), "装着的应用，存档不能当作留下的来删：" + why);
        // 应用库还没读完就来看这一页，也不能说它已经卸载。
        const auto read = std::exchange(entries, {});
        loading = true;
        openPage("storage");
        until([&] { return textOf(page()).contains("用来查问题"); }, 20000, "算出大小");
        require(!textOf(page()).contains("“Beta”的存档") && !textOf(page()).contains("还没有安装"), "应用库没读完时说错了：" + textOf(page()));
        loading = false;
        entries = read;
        stopPreparation(shown.id); // 刚装上，后台准备还占着它；界面上的卸载也是先停再卸
        lib.uninstall(shown, state, false);
        load(true);
        openPage("storage");
        until([&] { return textOf(page()).contains("“Beta”的存档"); }, 20000, "列出留下的存档");
    }
    agree("删除");
    press("删除…");
    until([&] { return !loading; }, 20000, "删除存档");
    require(confirmed && !QFileInfo::exists(saved) && lib.leftovers().isEmpty(), "删掉留下的存档");
    // 缓存和日志里的目录联接只去掉联接，不进到另一头去删。
    const QString outside = QFileInfo(workspace).absolutePath() + "/别处的文件夹";
    put(outside + "/留着.txt");
    junction(workspace + "/app/logs/联接", outside);
    openPage("storage");
    until([&] { return buttonOf(page(), "清理…") && buttonOf(page(), "清理…")->isEnabled(); }, 20000, "算出大小");
    entries.clear(); // 顺便看看：应用库是空的，还没清理完就回到主页
    refresh();
    for (auto *button : page()->findChildren<QAbstractButton *>())
        if (button->text() == "清理…" && button->isEnabled()) {
            agree("清理");
            button->click();
            break;
        }
    require(loading, "应当正在清理");
    chooseSection("library");
    until([&] { return !loading; }, 20000, "清理结束");
    require(buttonOf(this, "选择 IPA 文件"), "清理完以后，空的主页还在说正在读取");
    load(true);
    require(QFileInfo::exists(outside + "/留着.txt"), "清理进到了目录联接的另一头");

    begin("存档：两个版本、换过位置、坏记录、长路径、拔掉的磁盘");
    chooseSection("library");
    const auto alphas = titled("Alpha");
    require(alphas.size() == 2, "应当有两个 Alpha");
    const QString alpha = alphas[0].id, slot = QFileInfo(alphas[0].path).absolutePath();
    put(savesOf(first, alpha) + "/files/1");
    // 旧版软件留下的、没做完的卸载记录：没有写存档要不要留。
    saveObject(lib.removalRecord(slot), {{"id", alpha}, {"title", "Alpha"}, {"app", QFileInfo(alphas[0].path).fileName()}});
    load(true);
    QTimer::singleShot(0, this, [&] {
        told = openDialog() ? openDialog()->text() : QString();
        answer("卸载");
    });
    confirmUninstall(titled("Alpha").first().path == alphas[0].path ? titled("Alpha").first() : titled("Alpha").last());
    until([&] { return !loading; }, 20000, "卸载一个版本");
    require(told.contains("这次会接着删完") && told.contains("另一个版本还在"), "两个版本时的说法：" + told);
    require(!QFileInfo::exists(slot) && QFileInfo::exists(savesOf(first, alpha) + "/files/1") && titled("Alpha").size() == 1,
            "另一个版本还在，存档要留着");

    // 存档位置换过：别处的也要先写明，再一起删。读不懂的记录、只读的文件、很长的路径和指向同一处的
    // 另一个名字都不能挡住它。
    lib.rememberDevice(alpha, other);
    put(savesOf(other, alpha) + "/files/只读");
    require(QFile::setPermissions(savesOf(other, alpha) + "/files/只读", QFile::ReadOwner), "改不了只读");
    QString deep = savesOf(other, alpha) + "/files";
    while (deep.size() < 400)
        deep += "/一个名字很长的文件夹 0123456789";
    put(deep + "/深处的文件");
    const QString another = QFileInfo(workspace).absolutePath() + "/same-device";
    junction(another, other);
    lib.rememberDevice(alpha, another);
    const QString records = workspace + "/app/installed/";
    put(records + ".devices/" + QFileInfo(savesOf(other, alpha)).fileName() + "/坏的.json", "{");
    put(records + ".removed/坏的.json", "{");
    require(lib.savesElsewhere(alpha, state) == QStringList{realPath(other)}, "别处的存档：" + lib.savesElsewhere(alpha, state).join("、"));
    QTimer::singleShot(0, this, [&] {
        auto *box = openDialog();
        if (!box)
            return;
        for (auto *button : box->findChildren<QAbstractButton *>())
            if (auto *erase = dynamic_cast<Toggle *>(button))
                erase->click();
        told = box->text();
        snap(box, "卸载-连别处的存档");
        answer("卸载");
    });
    confirmUninstall(titled("Alpha").first());
    until([&] { return !loading; }, 20000, "卸载");
    require(told.contains(QDir::toNativeSeparators(realPath(other))), "别处的存档要写明：" + told);
    require(!openDialog() && titled("Alpha").isEmpty() && !QFileInfo::exists(savesOf(first, alpha)) && !QFileInfo::exists(savesOf(other, alpha)),
            "两处的存档都要删掉");

    // 一个应用自己的卸载记录坏了，还是能再卸载它。
    const Entry delta = titled("Delta").value(0);
    put(lib.removalRecord(QFileInfo(delta.path).absolutePath()), "{");
    load(true);
    require(titled("Delta").value(0).error.contains("请再次选择卸载应用") && titled("Delta").value(0).path == delta.path, "坏的卸载记录");
    lib.uninstall(titled("Delta").first(), state, false);
    load(true);
    require(titled("Delta").isEmpty() && !QFileInfo::exists(delta.path), "记录坏了的应用要能卸载");

    // 存档所在的磁盘不在时，不能说删掉了。只卸载应用不受影响。
    const Entry gamma = titled("Gamma").value(0);
    const auto connected = state;
    state["deviceState"] = absentDrive() + "存档";
    QString refusal;
    try {
        lib.uninstall(gamma, state, true);
    } catch (const std::exception &e) {
        refusal = QString::fromUtf8(e.what());
    }
    require(refusal.contains("找不到存档所在的磁盘") && QFileInfo::exists(gamma.path) &&
                !QFileInfo::exists(lib.removalRecord(QFileInfo(gamma.path).absolutePath())),
            "磁盘不在时要停下：" + refusal);
    lib.uninstall(gamma, state, false);
    require(!QFileInfo::exists(gamma.path), "只卸载应用");
    state = connected;
    load(true);

    begin("整个文件夹搬了家，或者设置文件坏了");
    const QString around = QFileInfo(workspace).absolutePath(), old = around + "/原来的位置", usual = "/app/sandboxes/native-devices/ipad";
    const Library moved{around + "/搬过来"};
    QDir().mkpath(moved.workspace + usual);
    const auto device = [&](const QJsonObject &noted) { return moved.settled(noted).value("deviceState").toString(); };
    require(device({{"workspace", old}, {"deviceState", old + usual}}) == moved.workspace + usual &&
                device({{"deviceState", QDir::toNativeSeparators(old + usual)}}) == moved.workspace + usual,
            "存档跟着文件夹走");
    QDir().mkpath(old + usual);
    require(device({{"workspace", old}, {"deviceState", old + usual}}) == moved.workspace + usual, "复制出来的一份用自己的存档");
    require(device({{"deviceState", old + usual}}) == old + usual, "不知道搬没搬时，用还在的那一处");
    for (const QString &place : {other, around + "/不在了", absentDrive() + "存档", absentDrive() + "x" + usual})
        require(device({{"workspace", old}, {"deviceState", place}}) == place && device({{"deviceState", place}}) == place, "用户自己选的位置不能动：" + place);
    QDir().mkpath(moved.workspace + "/我的照片");
    require(moved.settled({{"workspace", old}, {"photosFolder", old + "/我的照片"}}).value("photosFolder") == moved.workspace + "/我的照片" &&
                moved.settled({{"workspace", old}, {"photosFolder", other}}).value("photosFolder") == other,
            "放在程序里的照片文件夹也跟着走，别处的不动");
    require(moved.settled({}).isEmpty() && readObject(lib.statePath()).value("workspace").toString() == workspace, "要记下现在的位置");

    // 复制出来的一份里删存档，只删自己这份。记录里写着原来那份的位置，不能照着去删。
    const QString copied = "dev.example.copied", mine = savesOf(moved.workspace + usual, copied), theirs = savesOf(old + usual, copied);
    const QString own = savesOf(moved.workspace + "/我的存档", copied), others = savesOf(old + "/我的存档", copied);
    const QString known = moved.appRoot() + "/installed/.devices/" + QFileInfo(mine).fileName() + "/a.json";
    put(known);
    put(moved.appRoot() + "/installed/.removed/a.json");
    for (const bool noted : {true, false}) { // 旧版软件的记录里没有写当时的位置
        for (const QString &folder : {mine, theirs, own, others})
            put(folder + "/files/1");
        const auto note = [&](QJsonObject record) {
            if (noted)
                record["workspace"] = old;
            return record;
        };
        QDir().mkpath(QFileInfo(known).absolutePath()); // 删存档时一起删掉了
        saveObject(known, note({{"device", old + usual}}));
        // 卸载到一半
        Entry half;
        half.id = copied;
        half.title = "半路";
        half.path = moved.appRoot() + "/installed/apps/半路/半路.app";
        put(half.path + "/Info.plist");
        const QJsonArray places = noted ? QJsonArray{old + usual, old + "/我的存档"} : QJsonArray{old + usual};
        saveObject(moved.removalRecord(QFileInfo(half.path).absolutePath()),
                   note({{"id", copied}, {"title", "半路"}, {"app", "半路.app"}, {"devices", places}, {"keepsData", false}}));
        moved.uninstall(half, {}, false);
        require(!QFileInfo::exists(half.path) && !QFileInfo::exists(mine) && QFileInfo::exists(own) != noted &&
                    QFileInfo::exists(theirs + "/files/1") && QFileInfo::exists(others + "/files/1"),
                "复制出来的一份卸载时删错了存档");
        // 卸载过、留着存档
        put(mine + "/files/1");
        put(own + "/files/1");
        QDir().mkpath(QFileInfo(known).absolutePath());
        saveObject(known, note({{"device", old + usual}}));
        saveObject(moved.appRoot() + "/installed/.removed/a.json",
                   note({{"id", copied}, {"title", "半路"}, {"app", "半路.app"}, {"devices", places}, {"keepsData", true}}));
        const auto left = moved.leftovers();
        require(left.size() == 1 && left[0].folders.size() == places.size() && left[0].folders.contains(mine) && left[0].folders.contains(own) == noted,
                "复制出来的一份列错了留下的存档：" + (left.isEmpty() ? QString() : left[0].folders.join("、")));
        moved.eraseSaves(left[0]);
        require(!QFileInfo::exists(mine) && QFileInfo::exists(theirs + "/files/1") && QFileInfo::exists(others + "/files/1"),
                "复制出来的一份清理时删错了存档");
    }
    moved.rememberDevice(copied, moved.workspace + usual);
    require(readObject(QDir(QFileInfo(known).absolutePath()).entryInfoList({"*.json"}, QDir::Files).first().absoluteFilePath())
                    .value("workspace").toString() == moved.workspace, "记录里要写现在的位置");

    require(moved.lastUsedDevice().isEmpty(), "没有存档时不猜");
    const auto used = [&](const QString &place, int daysAgo) {
        const QString file = savesOf(place, "dev.example.used") + "/volume.sqlite3";
        put(file);
        QFile out(file);
        require(out.open(QIODevice::ReadWrite) && out.setFileTime(QDateTime::currentDateTime().addDays(-daysAgo), QFileDevice::FileModificationTime),
                "改不了时间");
    };
    used(moved.workspace + usual, 5);
    used(around + "/自己选的", 1);
    moved.rememberDevice("dev.example.used", around + "/自己选的");
    require(moved.lastUsedDevice() == around + "/自己选的", "最近用过的位置：" + moved.lastUsedDevice());
    used(moved.workspace + usual, 0);
    require(moved.lastUsedDevice() == moved.workspace + usual, "最近用过的位置：" + moved.lastUsedDevice());

    begin("主页的其他样子");
    put(workspace + "/app/apps/坏的.ipa");
    load(true);
    for (int i = 0; i < grid->count(); ++i)
        if (!entries[grid->item(i)->data(Qt::UserRole).toInt()].error.isEmpty())
            grid->setCurrentRow(i);
    const auto *problem = hero->findChild<QLabel *>("launchErrorNotice");
    require(!current()->error.isEmpty() && problem->isVisible() && problem->text() == current()->error &&
                problem->y() > hero->open->geometry().bottom() && hero->rect().contains(problem->geometry()) &&
                hero->accessibleDescription() == "不能打开：" + current()->error,
            "打不开的应用要写明原因：" + problem->text());
    picture("主页-不能打开");
    require(QFile::remove(workspace + "/app/apps/坏的.ipa"), "删不了坏的安装包");
    load(true);
    require(!problem->isVisible(), "换了应用，原因要收起来");
    chooseSection("library");
    picture("主页");
    chooseSection("favorites");
    search->setText("Alpha");
    picture("收藏里搜不到");
    search->clear();
    chooseSection("library");
    require(QDir(cache).removeRecursively(), "删不了系统文件");
    lookAtSystemFiles();
    require(setupBar->isVisible() && setupBar->action->text() == "去准备", "有应用、没有系统文件");
    picture("主页-没有系统文件");
    launch();
    until([&] { return openDialog(); }, 5000, "缺系统文件的弹窗");
    require(openDialog()->text().contains("还没有准备 iOS 系统文件，准备好以后才能打开应用") &&
                openDialog()->defaultButton()->text() == "去准备",
            "缺系统文件：" + openDialog()->text());
    snap(openDialog(), "启动-缺系统文件");
    require(answer("去准备") && pageName == "environment", "去准备要打开环境检查");
    until([&] { return !checking; }, 40000, "检查结束");
    chooseSection("library");
    act("IPA_TEST_SETUP", "progress");
    prepareSystemFiles({});
    launch();
    until([&] { return openDialog(); }, 5000, "准备时启动的弹窗");
    require(openDialog()->text().contains("正在准备 iOS 系统文件，准备好以后就能打开应用") && openDialog()->defaultButton()->text() == "看进度",
            "准备时启动：" + openDialog()->text());
    snap(openDialog(), "启动-正在准备");
    require(answer("看进度") && pageName == "environment", "看进度要打开环境检查");
    setup.stop();
    until([&] { return !setup.running() && !checking; }, 40000, "停下");
}

int main(int argc, char **argv) {
    if (QByteArray(argv[0]).toLower().endsWith("ipa-runner.exe"))
        return pretendRunner(argc, argv);
    if (argc == 2 && !std::strcmp(argv[1], "--probe-graphics"))
        return pretendGraphics();
    SetErrorMode(SetErrorMode(0) | SEM_FAILCRITICALERRORS); // 和 src/studio/main.cpp 一样
    QApplication app(argc, argv);
    app.setStyle(QStyleFactory::create("Fusion"));
    QFont ui("Microsoft YaHei UI");
    ui.setPixelSize(14);
    app.setFont(ui);
    const auto args = app.arguments();
    try {
        if (args.size() == 3 && args[1] == "--system-files") { // 和准备脚本的判断逐一比较
            const auto files = inspectSystemFiles(args[2]);
            std::puts(QJsonDocument(QJsonObject{{"state", int(files.state)},
                                                {"missing", QJsonArray::fromStringList(files.missing)},
                                                {"restorable", files.restorable},
                                                {"needsCatalogue", files.needsCatalogue},
                                                {"recorded", files.recorded},
                                                {"bytes", files.bytes},
                                                {"downloaded", files.downloaded}})
                          .toJson(QJsonDocument::Compact)
                          .constData());
            return 0;
        }
        const bool release = args.size() == 3 && QFileInfo::exists(args[1] + "/.studio-release-fixture");
        require(release || ((args.size() == 2 || args.size() == 3) && app.platformName() == "offscreen" &&
                            QFileInfo::exists(args[1] + "/.studio-environment-fixture")),
                "只能用测试建好的临时应用库或发布包");
        Studio window(Library{QDir(args[1]).absolutePath()});
        window.show();
        window.checkDebugPlugins(args.value(2));
        std::puts("全部通过");
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "没有通过：%s\n", error.what());
        return 1;
    }
}
