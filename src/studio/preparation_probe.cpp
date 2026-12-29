// Offscreen only. The same executable stands in for a slow runner in the cancellation cases.
#include "window.h"
#include <QtTest>
#include <QtWidgets>
#include <windows.h>

namespace {
void require(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}

// Below the App, or at the lowest priority with everything else of a test run.
bool background() {
    const DWORD priority = GetPriorityClass(GetCurrentProcess());
    return priority == BELOW_NORMAL_PRIORITY_CLASS || priority == IDLE_PRIORITY_CLASS;
}

int runner(const QStringList &args) {
    const bool prepare = args.contains("--precompile-app"), graphics = args.contains("--prepare-graphics");
    HANDLE file = CreateFileW(L"writer.lock", GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return 7;
    const bool check = args.contains("--check");
    const bool peer = args.join(' ').contains("/Peer/");
    QFile events("events");
    if (!events.open(QIODevice::Append))
        return 8;
    if (graphics) {
        // It must neither show a window nor use the network or a device of the user's.
        if (!background() || GetConsoleWindow() || args.contains("--window") ||
            args.contains("--network") || QDir::fromNativeSeparators(args.value(args.indexOf("--device-state") + 1)).startsWith(QDir::currentPath() + "/app/"))
            return 9;
        events.write("graphics\n");
        if (!QFile::exists("graphics-works"))
            return 4;
        QDir().mkpath(".build/host-cache/shaders/ui-v1");
        return QFile(".build/host-cache/shaders/ui-v1/graphics-pipelines.bin").open(QIODevice::WriteOnly) ? 0 : 8;
    }
    events.write(check ? "check " : prepare ? "prepare " : "open ");
    events.write(peer ? "Peer\n" : "Sample\n");
    events.close();
    if (!prepare) {
        for (int i = 0; peer && i < 3000 && !QFile::exists("close-app"); ++i)
            Sleep(10);
        return QFile("opened").open(QIODevice::WriteOnly) ? 0 : 8;
    }
    if (!background() || GetConsoleWindow())
        return 9;
    if (check)
        return peer ? 0 : 1;
    QFile("ready").open(QIODevice::WriteOnly);
    const auto release = peer ? "release2" : "release";
    for (int i = 0; i < 3000 && !QFile::exists(release); ++i)
        Sleep(10);
    return 4;
}

void drop(Studio &studio, const QStringList &files) {
    QMimeData data;
    QList<QUrl> urls;
    for (const auto &file : files)
        urls << QUrl::fromLocalFile(QFileInfo(file).absoluteFilePath());
    data.setUrls(urls);
    const auto point = studio.rect().center();
    QDragEnterEvent enter(point, Qt::CopyAction, &data, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(&studio, &enter);
    QDropEvent event(point, Qt::CopyAction, &data, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(&studio, &event);
    require(event.isAccepted(), "drop rejected");
}

QAbstractButton *button(QWidget &window, const QString &text) {
    for (auto b : window.findChildren<QAbstractButton *>())
        if (b->isVisible() && (b->text() == text || b->accessibleName() == text))
            return b;
    throw std::runtime_error("button missing");
}

void uninstall(Studio &studio) {
    QTimer choose;
    QObject::connect(&choose, &QTimer::timeout, &studio, [&] {
        if (auto menu = qobject_cast<QMenu *>(QApplication::activePopupWidget())) {
            menu->setActiveAction(menu->actions().last());
            QTest::keyClick(menu, Qt::Key_Return);
        } else if (auto dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
            choose.stop();
            dialog->accept();
        }
    });
    choose.start(10);
    button(studio, "更多操作")->click();
}

QByteArray contents(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}

bool notice(Studio &studio) {
    auto *label = studio.findChild<QLabel *>("preparationStatus");
    return label && label->isVisible() && !label->text().isEmpty();
}

int startup(const Library &lib, const QString &mode) {
    const bool real = mode == "upgrade";
    bool battery = mode == "battery";
    if (real) {
        // Keep the original sample and its real completion receipt from the preceding test.
        require(lib.importFiles({"Peer.ipa"}).isEmpty(), "second sample missing");
    } else if (mode == "disabled") {
        require(lib.importFiles({"Sample.ipa"}).isEmpty(), "sample missing");
        Studio settings(lib);
        settings.show();
        settings.showPreparationSettings();
        auto toggle = settings.findChild<QAbstractButton *>("prepareExisting");
        require(toggle && toggle->isChecked(), "default is off");
        toggle->click();
        require(!readObject(lib.statePath()).value("prepareExisting").toBool(true), "switch was not saved");
        settings.close();
    } else {
        require(lib.importFiles({"Peer.ipa", "Sample.ipa"}).isEmpty(), "sample pair missing");
        saveObject(lib.statePath(), {{"recent", QJsonArray{"example.peer"}}});
    }
    Studio studio(lib);
    studio.batteryFixture = [&] { return battery; };
    studio.show();
    QElapsedTimer elapsed;
    elapsed.start();
    studio.load();
    auto events = [] { return contents("events"); };
    if (real) {
        require(QTest::qWaitFor([] {
            return contents("app/logs/first-open.log").contains("[studio] dev.ipaworkbench.native.nativewindowcontents: exit 0");
        }, 150000), "second sample was not prepared");
        require(!notice(studio) && elapsed.elapsed() >= 4000, "unexpected progress or delay");
        return 0;
    }
    if (mode == "disabled" || battery) {
        QTest::qWait(5300);
        require(events().isEmpty() && !notice(studio), "preparation should be paused");
        if (mode == "disabled") {
            drop(studio, {"Peer.ipa"});
            require(QTest::qWaitFor([&] { return events() == "prepare Peer\n" && notice(studio); }, 5000),
                    "switch disabled new installs");
            return 0;
        }
        battery = false;
    }
    const QByteArray expected = "check Peer\ncheck Sample\nprepare Sample\n";
    require(QTest::qWaitFor([&] { return events() == expected && notice(studio); }, 9000), "recent order or preparation missing");
    require(elapsed.elapsed() >= 4000, "no startup grace period");
    if (mode == "battery") {
        battery = true;
        require(QTest::qWaitFor([&] { return !notice(studio) && studio.findChildren<QProcess *>().isEmpty(); }, 4000),
                "continued on battery");
        battery = false;
        require(QTest::qWaitFor([&] { return events() == expected + "prepare Sample\n" && notice(studio); }, 4000),
                "did not resume on AC");
        return 0;
    }
    // The recent app is Peer. Its foreground process must take the very same exclusive file from Sample.
    button(studio, "打开")->click();
    const auto opened = expected + "open Peer\n";
    require(QTest::qWaitFor([&] { return events() == opened && !notice(studio); }, 3000), "foreground did not take priority");
    QTest::qWait(2200);
    require(events() == opened && !notice(studio), "resumed while app was running");
    elapsed.restart();
    require(QFile("close-app").open(QIODevice::WriteOnly), "could not release foreground process");
    require(QTest::qWaitFor([&] { return events() == opened + "prepare Sample\n" && notice(studio); }, 14000),
            "no resume after foreground exit");
    qInfo() << "resume after close request (ms)" << elapsed.elapsed();
    require(elapsed.elapsed() >= 10000, "resumed too early");
    return 0;
}

// Before the applications, again after a failure and once it worked no more.
int graphics(const Library &lib) {
    QByteArray expected;
    const auto session = [&](bool install, const char *events, const char *message) {
        expected += events;
        Studio studio(lib);
        studio.batteryFixture = [] { return false; };
        studio.show();
        QElapsedTimer elapsed;
        elapsed.start();
        studio.load(install);
        if (install)
            drop(studio, {"Sample.ipa"});
        require(QTest::qWaitFor([&] { return contents("events") == expected && notice(studio); }, 9000), message);
        require(install || elapsed.elapsed() >= 4000, "no startup grace period");
        studio.close();
    };
    session(true, "graphics\nprepare Sample\n", "graphics did not precede the installed application");
    require(QFile("graphics-works").open(QIODevice::WriteOnly), "could not repair the runner");
    session(false, "graphics\ncheck Sample\nprepare Sample\n", "no second attempt");
    session(false, "check Sample\nprepare Sample\n", "graphics were prepared twice");
    require(QFile::remove(".build/host-cache/shaders/ui-v1/graphics-pipelines.bin"), "missing library");
    session(false, "graphics\ncheck Sample\nprepare Sample\n", "a cleared library was not replaced");
    return 0;
}

int check(QApplication &app, const QString &mode) {
    require(app.platformName() == "offscreen" && QFile::exists(".studio-launch-fixture"), "isolated fixture required");
    Library lib{QDir::currentPath()};
    if (mode == "inputs") {
        app.setStyle(QStyleFactory::create("Fusion"));
        QFontDatabase::addApplicationFont(qEnvironmentVariable("WINDIR") + "/Fonts/msyh.ttc");
        QFont ui("Microsoft YaHei UI");
        ui.setPixelSize(14);
        app.setFont(ui);
        Studio studio(lib);
        studio.checkInputs();
        return 0;
    }
    if (mode == "upgrade" || mode == "disabled" || mode == "battery" || mode == "pause")
        return startup(lib, mode);
    if (mode == "graphics")
        return graphics(lib);
    Studio studio(lib);
    studio.batteryFixture = [] { return false; };
    studio.show();
    auto grid = studio.findChild<QListWidget *>();
    require(grid, "missing shelf");
    if (mode == "scan") {
        studio.load();
    } else {
        studio.load(true);
        drop(studio, mode == "queue" ? QStringList{"Sample.ipa", "Peer.ipa"} : QStringList{"Sample.ipa"});
    }
    auto active = [&]() -> QProcess * {
        QProcess *found = nullptr;
        for (auto child : studio.findChildren<QProcess *>())
            if (child->state() == QProcess::Running && child->arguments().contains("--precompile-app")) {
                require(!found, "concurrent preparations");
                found = child;
            }
        return found;
    };
    const bool real = mode == "real";
    require(QTest::qWaitFor([&] { return active() && (real || QFile::exists("ready")); }, 15000), "missing preparation");
    auto child = active();
    const auto args = child->arguments();
    const auto build = lib.workspace + "/.build";
    const auto client = args.value(args.indexOf("--client-app") + 1);
    const auto entry = inspectPackage(client, false);
    require(entry.error.isEmpty() && client.startsWith(lib.appRoot() + "/installed/apps/Sample/"), "wrong installed slot");
    QStringList expected{build + "/native-guest/SceneHost.app", "--precompile-app", "--mute-audio", "--client-app", client,
                         "--dyld-cache", build + "/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
                         "--shim", build + "/native-guest/IPAShim.dylib", "--fast-faults", "--host-cache", build + "/host-cache"};
    if (!real)
        expected << "--insert-dylib" << "PlugIns/IPAStudioDebug/A.dylib" << "--insert-dylib" << "PlugIns/IPAStudioDebug/Z.dylib";
    require(args == expected && !QFile::exists("app/sandboxes") && lib.lastLog(entry.id).isEmpty(), "wrong arguments or data");
    qInfo() << mode << child->processId() << args;
    require(notice(studio), "missing notice");
    if (real) {
        require(child->waitForFinished(150000) && child->exitCode() == 0, "preparation failed");
        require(!notice(studio) && !QFile::exists("app/sandboxes"), "stale notice or device");
        return 0;
    }

    const auto handle = OpenProcess(SYNCHRONIZE, FALSE, DWORD(child->processId()));
    require(handle && WaitForSingleObject(handle, 0) == WAIT_TIMEOUT, "child not alive");
    auto stopped = [&] { return WaitForSingleObject(handle, 0) == WAIT_OBJECT_0; };
    if (mode == "open") {
        bool ordered = false;
        studio.setOwnedLaunchFixture([&](QProcess &process, const Entry &item) {
            ordered = stopped();
            return lib.prepareLaunch(process, item, {});
        });
        button(studio, "打开")->click();
        require(ordered && QTest::qWaitFor([&] { return QFile::exists("opened") && studio.findChildren<QProcess *>().isEmpty(); }, 5000),
                "launch did not follow exit");
    } else if (mode == "uninstall") {
        uninstall(studio);
        require(stopped() && QTest::qWaitFor([&] { return grid->count() == 0 && !QFile::exists(client); }, 5000),
                "uninstall did not stop preparation");
    } else if (mode == "queue" || mode == "update") {
        if (mode == "queue")
            require(QFile("release").open(QIODevice::WriteOnly), "could not release runner");
        else
            drop(studio, {"Update.ipa"});
        require(QTest::qWaitFor([&] { return stopped() && grid->count() == 2 && active() && active()->arguments() != args; }, 5000),
                "next preparation missing");
        if (mode == "queue") {
            require(QFile("release2").open(QIODevice::WriteOnly), "could not release second runner");
            require(QTest::qWaitFor([&] { return !active() && !notice(studio); }, 5000), "failure did not clear notice");
        }
    } else {
        studio.close();
        require(stopped(), "closing left a child");
    }
    CloseHandle(handle);
    return 0;
}
} // namespace

int main(int argc, char **argv) {
    try {
        if (argc > 2) {
            QCoreApplication app(argc, argv);
            return runner(app.arguments());
        }
        QApplication app(argc, argv);
        return check(app, app.arguments().at(1));
    } catch (const std::exception &e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
