#include "run_feedback.h"
#include "hero.h"
#include "shelf.h"
#include "window.h"
#include <QApplication>
#include <QClipboard>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QEventLoopLocker>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPlainTextEdit>
#include <QProcess>
#include <QSaveFile>
#include <QUrl>
#include <algorithm>
#include <memory>
#include <windows.h>

namespace {
class GameProcess final : public QProcess {
  public:
    using QProcess::QProcess;
    std::shared_ptr<void> appLease;

  private:
    // Closing the library window must let the game finish and deliver its result.
    QEventLoopLocker keepApplicationAlive;
};

// The messages of the runner that name their cause beyond doubt. Everything else stays unexplained, empty here:
// a guess would send the user the wrong way.
QString explained(const QString &reason, quint32 code) {
    const auto says = [&](const char *words) { return reason.contains(QLatin1String(words)); };
    if (says("exec requires an unencrypted MH_EXECUTE")) // native/src/exec.cpp; also said of other kinds of files
        return "这个应用的主程序打不开，多半还带着 App Store 的加密。需要换成已经解密的 IPA。";
    if (says("D3D12 device removed"))
        return "与显卡的连接已中断，应用无法继续运行。请重新打开应用。";
    if (says("D3D12CreateDevice") || says("requires D3D12 shader model")) // native/src/d3d12_surface.cpp, d3d12_metal.cpp
        return "显卡驱动没有提供需要的功能。请先到显卡官网更新驱动，再试一次。";
    // d3d12_pipeline.cpp; for most reasons it only tells the application that there is no pipeline, which then gives up
    if (says("CreateGraphicsPipelineState") || says("Metal failed to build render pipeline"))
        return "应用要的画面画不出来，多半是显卡或驱动缺少需要的功能。请到“环境检查”看看“显卡”一项，更新显卡驱动后再试。";
    // dxil_assembler.cpp, metal_library.cpp; "file_size" is said of a script that cannot be read
    if (says("dxcompiler.dll is missing") || says("MSL translator or Python runtime is missing") || (says("file_size: ") && says(".py")))
        return "缺少程序文件，可能被安全软件删掉了。" + unpackAgain;
    if (says("requires the device static trust cache")) // bsd.cpp; one of the small files beside the runner, which has a copy
        return "iPhone 的系统文件不完整，应用打不开。请到“环境检查”，按“系统文件”一项的提示补好。";
    if (code == 0xC0000135) // STATUS_DLL_NOT_FOUND
        return "Windows 缺少运行需要的组件。请到“环境检查”看看缺什么。";
    return {};
}
} // namespace

Failure describeExit(const QString &base, int code, bool crashed) {
    const QString number = code < 0 || crashed ? "0x" + QString::number(quint32(code), 16).toUpper() : QString::number(code);
    Failure failure{"意外退出", {}, {}, "运行器退出码 " + number};
    QFile report(base + ".json");
    QJsonObject root;
    if (report.open(QIODevice::ReadOnly))
        root = QJsonDocument::fromJson(report.readAll()).object();
    const auto result = root.value("result").toObject();
    failure.reason = result.value("error").toString();
    if (!failure.reason.isEmpty())
        failure.heading = "没有启动";
    for (const QString &side : {QString("client"), QString("server"), QString("result")}) {
        const auto task = root.value(side).toObject();
        const auto fault = task.value("fault").toString();
        if (fault.isEmpty())
            continue;
        if (failure.reason.isEmpty())
            failure.reason = fault;
        const QString label = side == "server" ? "系统场景进程" : "应用进程";
        failure.detail += "\n\n" + label + "  " + fault;
        const auto pc = task.value("pc").toString();
        if (!pc.isEmpty())
            failure.detail += "\nPC  " + pc;
        const auto trace = task.value("backtrace").toString();
        if (!trace.isEmpty())
            failure.detail += "\n" + trace.left(8000);
    }
    QFile log(base + ".log");
    QStringList lines;
    if (log.open(QIODevice::ReadOnly)) {
        log.seek(std::max<qint64>(0, log.size() - 262144));
        lines = QString::fromUtf8(log.readAll()).split('\n');
    }
    // KeyMap::load can fail during argument parsing, before there is a report.
    for (const auto &line : lines)
        if (line.startsWith("ipa-runner: --key-map:") || line.startsWith("--key-map:")) {
            failure.reason = line.trimmed();
            break;
        }
    if (failure.reason.startsWith("ipa-runner: --key-map:") || failure.reason.startsWith("--key-map:")) {
        failure.heading = "没有启动";
        failure.summary = "请在这个应用的“键位映射”里修改方案，或先停用它。";
        return failure;
    }
    if (failure.reason.isEmpty()) {
        // Early initialization can fail before the runner writes its JSON report. Plain output is
        // useful even without a prefix that is known, but it is not a confirmed cause.
        QString lastOutput;
        for (auto i = lines.crbegin(); i != lines.crend(); ++i) {
            const auto line = i->trimmed();
            if (lastOutput.isEmpty() && !line.isEmpty())
                lastOutput = line.left(1200);
            if (line.startsWith("[exec] stopped:") || line.startsWith("[exec] abort_with_payload ") || // the application's own words
                line.startsWith("*** Terminating app due to ") ||
                line.startsWith("client exec:") || line.startsWith("exec:") ||
                line.startsWith("ipa-runner:") || line.startsWith("shared cache:") || line.startsWith("cannot read shim")) {
                failure.reason = line;
                break;
            }
        }
        if (failure.reason.isEmpty() && !lastOutput.isEmpty())
            failure.reason = "退出前的最后一条错误输出：" + lastOutput;
    }
    failure.summary = explained(failure.reason, quint32(code));
    failure.known = !failure.summary.isEmpty();
    if (!failure.known)
        failure.summary = "原因还不清楚。可以再打开一次试试，还是不行的话，把错误信息发给开发者，地址在“先看这里.txt”里。";
    const auto memory = std::find_if(lines.cbegin(), lines.cend(), [](const QString &line) {
        return line.startsWith("[memory] Windows has "); // native/src/guest_memory.cpp
    });
    if (memory != lines.cend()) {
        failure.known = true;
        failure.heading = "电脑内存不足";
        failure.summary = "Windows 已经没有可用内存分给应用。请关闭占用内存多的程序，或者重启电脑后再试。";
        failure.detail += "\n\n" + memory->trimmed();
    }
    if (failure.reason.size() > 600)
        failure.detail += "\n\n" + failure.reason;
    return failure;
}

namespace {
struct Help { // a button that leads to what helps
    QString text;
    std::function<void()> action;
    bool sure = false; // the cause is known, and this is the way out
};
// Not modal: the library stays usable, and the message outlives its window.
void showFailure(QWidget *library, const QString &name, const Failure &failure, const QString &base, const Help &help) {
    auto *box = new Dialog(library->isVisible() && !library->isMinimized() ? library : nullptr,
                           name + "：" + failure.heading, 540);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setAttribute(Qt::WA_QuitOnClose);
    box->say(failure.summary, false);
    if (!failure.reason.isEmpty())
        box->say("程序给出的信息：" + failure.reason.left(600) + (failure.reason.size() > 600 ? QStringLiteral("…") : QString()));
    else if (!failure.detail.isEmpty())
        box->say("程序没有留下说明。");
    if (!failure.detail.isEmpty()) {
        auto *detail = new QPlainTextEdit(failure.detail.trimmed());
        detail->setReadOnly(true);
        detail->setFont(type(12));
        detail->setAccessibleName("详细信息");
        detail->setFixedHeight(failure.detail.trimmed().contains('\n') ? 170 : 44);
        box->body->addWidget(detail);
    }
    if (!help.sure) {
        auto *copy = box->addButton("复制错误信息", Button::Ghost, -1);
        QObject::connect(copy, &QAbstractButton::clicked, box, [name, failure, copy] {
            QStringList parts{name + "：" + failure.heading, failure.summary, failure.reason, failure.detail};
            parts.removeAll({});
            QApplication::clipboard()->setText(parts.join('\n'));
            copy->setText("已复制");
        });
    }
    if (!base.isEmpty() && QFileInfo::exists(base + ".log")) {
        auto *open = box->addButton("打开日志", Button::Plate, -1);
        QObject::connect(open, &QAbstractButton::clicked, box, [base] {
            const auto log = base + ".log";
            if (!QDesktopServices::openUrl(QUrl::fromLocalFile(log)))
                QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(log).absolutePath()));
        });
    }
    const auto addLead = [&] {
        auto *lead = box->addButton(help.text, help.sure ? Button::Primary : Button::Plate, QDialog::Accepted);
        QObject::connect(lead, &QAbstractButton::clicked, library, help.action);
        return lead;
    };
    if (help.sure) {
        box->addButton("关闭", Button::Plate, QDialog::Accepted);
        box->setDefault(addLead());
    } else {
        addLead();
        box->setDefault(box->addButton("关闭", Button::Primary, QDialog::Accepted));
    }
    box->show();
}
// The window of the application carries its icon and the light of its artwork.
void dressWindow(QProcess &process, const Library &lib, const Entry &entry, const Artwork &art) {
    QStringList look{"--window-color", art.barColor().name().mid(1)};
    // The identifier comes from Info.plist and must never be interpreted as a host path.
    const auto key = QCryptographicHash::hash(entry.id.toUtf8(), QCryptographicHash::Sha256).toHex();
    const QString folder = lib.workspace + "/.build/icons", file = folder + "/" + QString::fromLatin1(key) + ".ico";
    QSaveFile out(file);
    if (!entry.id.isEmpty() && QDir().mkpath(folder) && out.open(QIODevice::WriteOnly) &&
        out.write(art.windowsIcon()) > 0 && out.commit())
        look << "--window-icon" << file;
    auto args = process.arguments();
    const auto end = args.indexOf("--");
    for (int i = 0; i < look.size(); ++i)
        args.insert(end + i, look[i]);
    process.setArguments(args);
}
// The window of a running application. native/src/render_window.cpp hides it as soon as it should
// close, and the process ends after the application has saved.
HWND windowOf(const RunningVersion &live) {
    struct Search {
        DWORD process;
        HWND found;
    } search{live.process ? DWORD(live.process->processId()) : 0, nullptr};
    if (search.process)
        EnumWindows(
            [](HWND window, LPARAM context) -> BOOL {
                auto &search = *reinterpret_cast<Search *>(context);
                DWORD owner = 0;
                wchar_t name[40];
                GetWindowThreadProcessId(window, &owner);
                if (owner != search.process || !IsWindowVisible(window) || !GetClassNameW(window, name, 40) ||
                    wcscmp(name, L"IPAWorkbench.NativeFrame"))
                    return TRUE;
                search.found = window;
                return FALSE;
            },
            LPARAM(&search));
    return search.found;
}
} // namespace

void Studio::launch() {
    const auto *entry = current();
    if (!entry)
        return;
    if (running.contains(entry->key()))
        return revealApp();
    if (cleaning)
        return toast->say("请等清理完成再打开应用");
    const QString name = entry->title, id = entry->key();
    // No background reader or writer should compete with any foreground application.
    pausePreparation();
    // Snapshot the version at launch; later selection must not relabel it.
    auto launched = snapshotRunningVersion(*entry);
    launched.since = QDateTime::currentDateTime();
    launched.first = !state.value("openedAt").toObject().contains(id);
    bool sameName = false, anotherVersion = false, sameVersionName = false;
    for (const auto &other : entries) {
        if (other.path == entry->path || !other.error.isEmpty())
            continue;
        if (other.key() == id) {
            anotherVersion = true;
            sameVersionName |= other.version == entry->version;
        } else if (!entry->id.isEmpty() && other.title == name) {
            sameName = true;
        }
    }
    QString errorName = sameName ? name + QStringLiteral(" （") + entry->id + QStringLiteral("）") : name;
    if (anotherVersion)
        errorName += QStringLiteral(" · ") + launched.label(sameVersionName);
    const Help inspect{"环境检查", [this] {
        comeForward(); // the message may outlive the window
        openPage("environment");
    }};
    auto owned = std::make_unique<GameProcess>(this);
    auto *process = owned.get();
    const auto ended = [this, process, id] {
        running.remove(id);
        if (running.isEmpty())
            resumeDelay.start();
        process->deleteLater();
        refresh();
    };
    try {
        if (!entry->id.isEmpty())
            process->appLease = lib.appLease(entry->id, false);
#ifdef IPA_STUDIO_LAUNCH_PROBE
        const QString base = ownedLaunchFixture ? ownedLaunchFixture(*process, *entry)
                                                : lib.prepareLaunch(*process, *entry, state);
#else
        const QString base = lib.prepareLaunch(*process, *entry, state);
#endif
        dressWindow(*process, lib, *entry, *artwork(*entry));
        connect(process, &QProcess::started, this, [this, name, id] {
            auto recent = state.value("recent").toArray();
            for (int i = recent.size() - 1; i >= 0; --i)
                if (recent[i] == id)
                    recent.removeAt(i);
            recent.prepend(id);
            state["recent"] = recent;
            auto opened = state.value("openedAt").toObject();
            opened[id] = QDateTime::currentDateTime().toString(Qt::ISODate);
            state["openedAt"] = opened;
            persist();
            refresh();
            toast->say("正在打开 " + name);
        });
        connect(process, &QProcess::errorOccurred, this,
                [this, process, errorName, base, ended, inspect](QProcess::ProcessError error) {
                    // Crashed also emits finished; that path owns the single exit notification.
                    if (error != QProcess::FailedToStart)
                        return;
                    showFailure(this, errorName,
                                {"没有启动", "运行程序打不开，可能被安全软件拦住了。请在安全软件里允许 IPA Studio 文件夹里的程序。",
                                 process->errorString(), {}},
                                base, inspect);
                    ended();
                });
        connect(process, &QProcess::finished, this,
                [this, name, id, errorName, base, ended, inspect](int code, QProcess::ExitStatus status) {
                    if (running.value(id).killed)
                        toast->say("已关闭 " + name);
                    else if (code != 0 || status == QProcess::CrashExit)
                        showFailure(this, errorName, describeExit(base, code, status == QProcess::CrashExit), base, inspect);
                    ended();
                });
        owned.release(); // QObject parent owns the monitor until the exit signals arrive.
        launched.process = process;
        running.insert(id,launched);
        lookout.start();
        hero->launched();
        process->start();
    } catch (const std::exception &e) {
        if (running.isEmpty())
            resumeDelay.start();
        // The runner is there, so what is missing comes from Apple.
        const auto files = missingProgramFiles(lib.workspace).core.isEmpty() ? inspectSystemFiles(lib.workspace)
                                                                             : SystemFiles{SystemFiles::Ready};
        const bool missing = files.state != SystemFiles::Ready, coming = missing && setup.running();
        showFailure(this, errorName,
                    {"没有启动", coming ? "正在准备 iOS 系统文件，准备好以后就能打开应用。" : QString::fromUtf8(e.what()), {}, {}}, {},
                    !missing ? inspect
                             : Help{coming ? "看进度" : files.state == SystemFiles::Absent ? "去准备" : "去处理", inspect.action, true});
    }
}

// Follows the windows of the applications while any of them runs.
void Studio::lookAtRunning() {
    if (running.isEmpty())
        return lookout.stop();
    const auto *entry = current();
    const QString selectedId = entry ? entry->key() : QString();
    bool changed = false;
    for (auto it = running.begin(); it != running.end(); ++it) {
        auto &live = it.value();
        const bool window = windowOf(live);
        const auto next = live.phase == RunningVersion::Opening && window ? RunningVersion::Open
                          : live.phase == RunningVersion::Open && !window ? RunningVersion::Closing
                                                                          : live.phase;
        if (next != live.phase) {
            if (next == RunningVersion::Closing)
                live.beginClosing();
            else {
                live.phase = next;
                live.since = QDateTime::currentDateTime();
            }
            changed |= it.key() == selectedId;
        }
    }
    // Only the selected running copy has a phase or a countdown to repaint.
    const auto selectedRun = running.constFind(selectedId);
    if (entry && selectedRun != running.cend() && selectedRun->path == entry->path &&
        (changed || selectedRun->phase != RunningVersion::Open))
        present(grid->currentItem());
}

void Studio::revealApp() {
    const auto *entry = current();
    const HWND window = entry ? windowOf(running.value(entry->key())) : nullptr;
    if (!window)
        return;
    if (IsIconic(window))
        ShowWindowAsync(window, SW_RESTORE);
    SetForegroundWindow(window);
}

// Asks the application to close, so that it saves. Only what does not answer is ended from outside.
void Studio::quitApp() {
    const auto *entry = current();
    if (!entry || !running.contains(entry->key()))
        return;
    const QString name = entry->title, id = entry->key();
    const bool stuck = running[id].stuck();
    const auto graceful = [](RunningVersion &live) {
        if (live.phase == RunningVersion::Closing)
            return true;
        const HWND window = windowOf(live);
        if (!window && live.phase == RunningVersion::Opening)
            return false;
        // A window that disappeared since the last poll may already be saving.
        if (window)
            PostMessageW(window, WM_CLOSE, 0, 0);
        live.beginClosing();
        return true;
    };
    if (!stuck && graceful(running[id]))
        return present(grid->currentItem());
    const QPointer<QProcess> original = running[id].process;
    Dialog ask(this, (stuck ? "强行关闭“" : "关闭“") + name + "”？", 480);
    ask.say((stuck ? QString("它还没有关掉，可能卡住了。") : QString("它还没有显示画面，")) +
            "只能直接结束。已经存好的内容还在，正在写的那一点可能会丢。");
    auto *wait = ask.addButton("继续等", Button::Plate, QDialog::Rejected);
    ask.addButton("直接结束", Button::Danger, QDialog::Accepted);
    ask.setDefault(wait);
    if (ask.exec() != QDialog::Accepted)
        return;
    const auto live = running.find(id);
    if (!original || live == running.end() || live->process != original.data())
        return;
    // Opening may have succeeded while the confirmation was on screen.
    if (!stuck && graceful(*live))
        return present(grid->currentItem());
    live->killed = true;
    live->process->kill();
}
