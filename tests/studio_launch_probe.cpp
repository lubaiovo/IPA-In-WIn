// Alternate Qt Test entry point. Never installed with IPAStudio.
#include "window.h"
#include "bundle.h"
#include "widgets.h"
#include <QApplication>
#include <QDir>
#include <QClipboard>
#include <QPlainTextEdit>
#include <QScrollBar>
#include <QCryptographicHash>
#include <QDragEnterEvent>
#include <QElapsedTimer>
#include <QTimer>
#include <algorithm>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QLineEdit>
#include <QListWidget>
#include <QMimeData>
#include <QProcess>
#include <QStyleFactory>
#include <QTest>
#include <cstdio>
#include <stdexcept>

static void require(bool ok, const char *what) {
    if (!ok) throw std::runtime_error(what);
}

static QString importFeedback(Dialog *dialog) {
    auto *details = dialog->findChild<QPlainTextEdit *>("importFailureDetails");
    return dialog->text() + (details ? u'\n' + details->toPlainText() : QString());
}

#include "studio_launch_recovery.h"
#include "studio_multi_launch.h"
#include "studio_running_version.h"
#include "studio_display_settings.h"
#include "studio_launch_orientation_notice.h"
#include "studio_owned_frame_session.h"
#include "studio_settings_card_observation.h"
#include "studio_owned_save_reveal.h"
#include "studio_owned_active_import_close.h"

int main(int argc, char **argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    qputenv("IPA_D3D12_WARP", "1");
    QApplication app(argc,argv);
    app.setStyle(QStyleFactory::create("Fusion"));
    try {
        const auto args = app.arguments();
        const bool reopen = args.size()==4 && args.at(3)=="--reopen";
        const bool inspect = args.size()==4 && args.at(3)=="--inspect-import";
        const bool launchRecovery = args.size()==4 && args.at(3)=="--inspect-launch-recovery";
        const bool card = args.size()==4 && args.at(3)=="--observe-owned-settings-card";
        const bool reveal = args.size()==4 && args.at(3)=="--inspect-owned-save-reveal";
        const bool activeClose = args.size()==4 && args.at(3)=="--inspect-owned-active-import-close";
        const bool activeReopen = args.size()==4 && args.at(3)=="--inspect-owned-active-import-reopen";
        const bool liveFrames = args.size()==4 && args.at(3)=="--inspect-owned-frame-running-size";
        const bool frames = liveFrames || (args.size()==4 && args.at(3)=="--inspect-owned-frame-lifecycle");
        const bool multiLaunch = args.size()==5 && args.at(3)=="--inspect-multi-launch";
        const bool runningVersion = args.size()==5 && args.at(3)=="--inspect-running-version";
        const bool displayEdit = args.size()==4 && args.at(3)=="--display-settings-edit";
        const bool orientationNotice = args.size()==10 && args.at(3)=="--inspect-launch-orientation";
        const bool displayReopen = args.size()==4 && args.at(3)=="--display-settings-reopen";
        const bool searchCheck = args.size()==5 && args.at(3)=="--inspect-library-search";
        const bool queueCheck = args.size()==5 && args.at(3)=="--inspect-import-queue";
        const bool queueFailure = args.size()==5 && args.at(3)=="--inspect-import-queue-failure";
        const bool closeKeep = args.size()==5 && args.at(3)=="--inspect-import-close-keep";
        const bool closeDiscard = args.size()==5 && args.at(3)=="--inspect-import-close-discard";
        const bool collisionCheck = args.size()==8 && args.at(3)=="--inspect-import-conflicts";
        const bool failureList = args.size()==5 && args.at(3)=="--inspect-import-failure-list";
        const bool libraryFixture = searchCheck || queueCheck || queueFailure || closeKeep || closeDiscard ||
                                    collisionCheck || failureList;
        require((args.size()==3 || reopen || inspect || launchRecovery || multiLaunch || runningVersion || displayEdit || displayReopen || orientationNotice || frames || card || reveal || activeClose || activeReopen || libraryFixture) && app.platformName()=="offscreen",
                "expected an offscreen fixture and IPA");
        Library lib{QDir(args.at(1)).absolutePath()};
        const auto file = QFileInfo(args.at(2)).absoluteFilePath();
        require(QFileInfo(lib.workspace+"/.studio-launch-fixture").isFile() && QFileInfo(file).isFile() &&
                !QFileInfo::exists(lib.workspace+"/launch.json") && !QFileInfo::exists(lib.appRoot()+"/logs"),
                "expected a test workspace without previous logs");
        if (orientationNotice) {
            QStringList files{file};
            for (qsizetype i=4; i<args.size(); ++i) files.append(QFileInfo(args.at(i)).absoluteFilePath());
            saveObject(lib.workspace+"/owned-launch-orientation.json",owned_orientation_notice::inspect(lib,files));
            std::puts("PASS owned app orientation metadata and pre-launch UI");
            return 0;
        }
        if (runningVersion) {
            saveObject(lib.workspace+"/owned-running-version.json",
                       owned_running_version::inspect(lib,{file,QFileInfo(args.at(4)).absoluteFilePath()}));
            std::puts("PASS owned running version and mutual exclusion");
            return 0;
        }
        if (displayEdit || displayReopen) {
            const auto mode = displayEdit ? QString("edit") : QString("reopen");
            saveObject(lib.workspace+"/owned-display-"+mode+".json",
                       {{"rows",owned_display_settings::inspect(lib,file,displayReopen)}});
            std::puts("PASS actual Studio display settings and native file parser");
            return 0;
        }
        if (activeReopen) {
            saveObject(lib.workspace+"/owned-active-import-reopen.json",owned_active_import_close::inspect(lib,file,true));
            std::puts("PASS separately reopened Studio found the accepted inert installation");
            return 0;
        }
        if (reopen) {
            const auto prior = readObject(lib.statePath());
            require(prior["network"].isBool() && !prior["network"].toBool() && !prior.contains("deviceState") &&
                    !prior["recent"].toArray().isEmpty(), "missing offline launch history");
        } else {
            require(!QFileInfo::exists(lib.statePath()) && !QFileInfo::exists(lib.appRoot()+"/installed"),
                    "expected a fresh test workspace");
            saveObject(lib.statePath(), {{"network",false}});
        }
        if (multiLaunch) {
            saveObject(lib.workspace+"/owned-multi-launch.json",
                       owned_multi_launch::inspect(lib,{file,QFileInfo(args.at(4)).absoluteFilePath()}));
            std::puts("PASS owned multi-launch isolation, no guest");
            return 0;
        }
        if (activeClose) {
            saveObject(lib.workspace+"/owned-active-import-close.json",owned_active_import_close::inspect(lib,file,false));
            std::puts("OBSERVED real application loop as the active inert installation finishes");
            return 0;
        }
        if (reveal) {
            saveObject(lib.workspace+"/owned-save-reveal.json",owned_save_reveal::inspect(lib,file));
            std::puts("OBSERVED file URL dispatch for three owned save paths");
            return 0;
        }
        if (card) {
            saveObject(lib.workspace+"/owned-settings-card.json",owned_settings_card::inspect(lib,file));
            std::puts("OBSERVED ordinary custom card caption across edit and reopen");
            return 0;
        }
        if (frames) {
            saveObject(lib.workspace+"/owned-frame-lifecycle.json",owned_frame_session::inspect(lib,file,liveFrames));
            std::puts("PASS C++ Studio host frame lifecycle, no guest");
            return 0;
        }
        if (launchRecovery) {
            saveObject(lib.workspace+"/owned-launch-recovery.json",owned_launch_recovery::inspect(lib,file));
            std::puts("PASS owned launch recovery, no guest");
            return 0;
        }
        if (libraryFixture) {
            app.setQuitOnLastWindowClosed(false);
            const auto second = QFileInfo(args.at(4)).absoluteFilePath();
            require(QFileInfo(second).isFile(), "second owned IPA missing");
            Studio studio(lib);
            studio.show();
            studio.load(true);
            QApplication::processEvents();
            auto *grid = studio.findChild<QListWidget *>();
            auto *search = studio.findChild<QLineEdit *>("search");
            require(grid && search && grid->count() == 0, "expected empty searchable library");
            const auto sendDrop = [&](const QList<QUrl> &urls) {
                QMimeData mime;
                mime.setUrls(urls);
                const auto where = studio.rect().center();
                QDragEnterEvent enter(where, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
                QApplication::sendEvent(&studio, &enter);
                require(enter.isAccepted(), "owned IPA drag was rejected");
                QDropEvent drop(where, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
                QApplication::sendEvent(&studio, &drop);
                require(drop.isAccepted(), "owned IPA drop was rejected");
            };
            const auto firstUrl = QUrl::fromLocalFile(file);
            const auto secondUrl = QUrl::fromLocalFile(second);
            if (collisionCheck) {
                const auto version = QFileInfo(args.at(5)).absoluteFilePath();
                const auto peerAlias = QFileInfo(args.at(6)).absoluteFilePath();
                const auto versionAlias = QFileInfo(args.at(7)).absoluteFilePath();
                require(QFileInfo(version).isFile() && QFileInfo(peerAlias).isFile() && QFileInfo(versionAlias).isFile(),
                        "owned import collision fixtures missing");
                sendDrop({firstUrl});
                require(QTest::qWaitFor([&] { return grid->count() == 1; }, 20000),
                        "baseline owned package did not install");
                const auto before = lib.scan();
                require(before.size() == 1 && before.first().id == "dev.ipaworkbench.importfixture" &&
                        before.first().version == "1.0", "wrong installed baseline");
                QFile retention(QFileInfo(before.first().path).absolutePath() + "/fixture-retention.txt");
                require(retention.open(QIODevice::WriteOnly | QIODevice::NewOnly) &&
                            retention.write("keep installed slot\n") == 20, "retention fixture could not be written");
                retention.close();

                QString feedback;
                QTimer acknowledge;
                QObject::connect(&acknowledge, &QTimer::timeout, &studio, [&] {
                    auto *dialog = dynamic_cast<Dialog *>(QApplication::activeModalWidget());
                    if (!dialog || dialog->windowTitle() != QStringLiteral("有应用没装上"))
                        return;
                    feedback = importFeedback(dialog);
                    dialog->accept();
                });
                acknowledge.start(15);
                // Three conflicts, two valid aliases, in one batch.
                sendDrop({firstUrl, secondUrl, QUrl::fromLocalFile(version), QUrl::fromLocalFile(peerAlias),
                          QUrl::fromLocalFile(versionAlias)});
                require(QTest::qWaitFor([&] { return !feedback.isEmpty() && grid->count() == 3; }, 20000),
                        "mixed batch lost a non-conflicting import or its feedback");
                std::fputs(feedback.toUtf8().constData(), stdout);
                std::putchar('\n');
                require(feedback.contains(QStringLiteral("同一应用的同一版本已安装")) &&
                            feedback.contains(QStringLiteral("不是同一个应用")) &&
                            feedback.contains(QStringLiteral("同一应用的不同版本")) &&
                            feedback.contains("dev.ipaworkbench.importfixture.peer") &&
                            feedback.contains("1.0") && feedback.contains("2.0"),
                        "batch feedback did not distinguish identity and version");
                require(retention.open(QIODevice::ReadOnly) && retention.readAll() == "keep installed slot\n",
                        "existing installation content did not survive collisions");
                const auto after = lib.scan();
                require(after.size() == 3 && std::all_of(after.cbegin(), after.cend(), [](const auto &entry) {
                            return entry.error.isEmpty() && entry.title == QStringLiteral("同名示例");
                        }) && studio.findChildren<QProcess *>().isEmpty(),
                        "expected three separate installations with the same display name and no guest process");
                // A pre-existing archive that was never expanded is a different state from an installation.
                const Library legacy{lib.workspace + "/archived-only"};
                const QString legacyArchiveDirectory = legacy.appRoot() + "/apps";
                require(QDir().mkpath(legacyArchiveDirectory) &&
                            QFile::copy(file, legacyArchiveDirectory + "/Shared.ipa"), "archive-only fixture setup");
                const auto archiveErrors = legacy.importFiles({file, second});
                require(archiveErrors.size() == 2 &&
                            archiveErrors.first().contains(QStringLiteral("库中已有同一应用同一版本的 IPA")) &&
                            archiveErrors.last().contains(QStringLiteral("不是同一个应用")) &&
                            !QFileInfo::exists(legacy.appRoot() + "/installed"),
                        "unexpanded archives must not be reported as installed or overwritten");
                std::puts("PASS Studio identifies mixed import conflicts without replacing an existing installation");
                return 0;
            }
            if (failureList) {
                QList<QUrl> urls;
                QStringList expected;
                for (int i = 1; i <= 40; ++i) {
                    const QString name = QString("missing-import-%1.ipa").arg(i, 2, 10, QChar(u'0'));
                    const QString path = lib.workspace + u'/' + name;
                    require(!QFileInfo::exists(path), "failure list fixture path unexpectedly exists");
                    urls << QUrl::fromLocalFile(path);
                    expected << name;
                }
                urls << firstUrl << secondUrl;
                bool checked = false, truth = false, scroll = false, copied = false, noPath = false;
                QTimer inspector;
                QObject::connect(&inspector, &QTimer::timeout, &studio, [&] {
                    auto *dialog = dynamic_cast<Dialog *>(QApplication::activeModalWidget());
                    if (!dialog || dialog->windowTitle() != QStringLiteral("有应用没装上"))
                        return;
                    auto *details = dialog->findChild<QPlainTextEdit *>("importFailureDetails");
                    checked = true;
                    if (details) {
                        const QString visible = details->toPlainText();
                        truth = details->isReadOnly() &&
                            std::all_of(expected.cbegin(), expected.cend(),
                                        [&](const auto &name) { return visible.count(name) == 1; });
                        noPath = !visible.contains(lib.workspace, Qt::CaseInsensitive) &&
                            !visible.contains(QDir::toNativeSeparators(lib.workspace), Qt::CaseInsensitive);
                        auto *bar = details->verticalScrollBar();
                        bar->setValue(bar->maximum());
                        scroll = bar->maximum() > 0 && bar->value() == bar->maximum();
                        for (auto *button : dialog->buttons())
                            if (button->text() == QStringLiteral("复制全部")) {
                                button->click();
                                copied = dialog->isVisible() && QApplication::clipboard()->text() == visible;
                                break;
                            }
                    }
                    dialog->accept();
                });
                inspector.start(15);
                sendDrop(urls);
                require(QTest::qWaitFor([&] { return checked && grid->count() == 2; }, 20000),
                        "expected mixed import results and both owned successful packages");
                require(truth && scroll && copied && noPath, "complete failure list must be scrollable, copyable and path-minimized");
                require(studio.findChildren<QProcess *>().isEmpty(), "a guest was unexpectedly launched");
                std::puts("PASS Studio scrolls and copies all 40 import failures without full paths or blocking successful installs");
                return 0;
            }
            if (queueFailure) {
                // A file can disappear after the selection but before the worker looks it up.
                // It was never created here; no malformed archives or deletion are needed.
                const QString missingName = "moved-before-install.ipa";
                const QString missing = lib.workspace + u'/' + missingName;
                require(!QFileInfo::exists(missing), "missing file fixture unexpectedly exists");
                bool sawError = false;
                QTimer acknowledge;
                QObject::connect(&acknowledge, &QTimer::timeout, &studio, [&] {
                    auto *dialog = dynamic_cast<Dialog *>(QApplication::activeModalWidget());
                    if (!dialog || dialog->windowTitle() != QStringLiteral("没有装上"))
                        return;
                    sawError = importFeedback(dialog).contains(missingName);
                    dialog->accept();
                });
                acknowledge.start(15);
                sendDrop({QUrl::fromLocalFile(missing)});
                sendDrop({firstUrl});
                sendDrop({secondUrl});
                require(QTest::qWaitFor([&] { return sawError && grid->count() == 2; }, 20000),
                        "missing file error swallowed one or both later drops");
                const auto installed = lib.scan();
                require(installed.size() == 2 && std::all_of(installed.cbegin(), installed.cend(),
                            [](const auto &entry) { return entry.error.isEmpty(); }) &&
                            studio.findChildren<QProcess *>().isEmpty(),
                        "unexpected library state after a failed import followed by two owned drops");
                std::puts("PASS Studio reports a missing IPA and installs both later queued drops");
                return 0;
            }
            if (closeKeep || closeDiscard) {
                sendDrop({firstUrl});
                sendDrop({secondUrl});
                bool sawPrompt = false, correctDefault = false, heldOnceIdle = false;
                QElapsedTimer limit;
                limit.start();
                QTimer steer;
                QObject::connect(&steer, &QTimer::timeout, &studio, [&] {
                    auto *dialog = dynamic_cast<Dialog *>(QApplication::activeModalWidget());
                    if (!dialog || dialog->windowTitle() != QStringLiteral("还有 IPA 等待安装"))
                        return;
                    sawPrompt = dialog->text().contains(QStringLiteral("1 个 IPA"));
                    correctDefault = dialog->defaultButton() &&
                                     dialog->defaultButton()->text() == QStringLiteral("继续等待");
                    if (closeKeep) {
                        // Use Enter so the test exercises the safe default rather than selecting it explicitly.
                        QTest::keyClick(dialog, Qt::Key_Return);
                        return;
                    }
                    if (grid->count() == 1) {
                        const auto installed = lib.scan();
                        heldOnceIdle = installed.size() == 1 && installed.first().source == file;
                        for (auto *button : dialog->buttons())
                            if (button->text() == QStringLiteral("关闭窗口")) {
                                button->click();
                                return;
                            }
                    }
                    if (limit.elapsed() > 15000 || grid->count() > 1)
                        dialog->reject();
                });
                steer.start(15);
                const bool closed = studio.close();
                steer.stop();
                require(sawPrompt && correctDefault, "close failed to warn or keep waiting as the default");
                if (closeKeep) {
                    require(!closed && studio.isVisible() &&
                                QTest::qWaitFor([&] { return grid->count() == 2; }, 20000),
                            "default close response did not keep queued import");
                    require(studio.close() && !studio.isVisible(), "idle close should not ask again");
                    std::puts("PASS Studio defaults to keeping imports and resumes the queue");
                } else {
                    require(closed && !studio.isVisible() && heldOnceIdle && lib.scan().size() == 1,
                            "confirmed close installed the held batch or interrupted the completed one");
                    std::puts("PASS Studio pauses queued imports during close decision and discards only after confirmation");
                }
                require(studio.findChildren<QProcess *>().isEmpty(), "a guest was unexpectedly launched");
                return 0;
            }
            if (queueCheck) {
                // Send both drops before the UI thread can handle the first worker's completion.
                sendDrop({firstUrl});
                sendDrop({secondUrl});
                require(QTest::qWaitFor([&] { return grid->count() == 2 && grid->isVisible(); }, 20000),
                        "queued drop did not appear after first installation");
                require(lib.scan().size() == 2 && studio.findChildren<QProcess *>().isEmpty(),
                        "expected two installed packages and no launched process");
                std::puts("PASS Studio queues two sequential drops and installs both without launching");
                return 0;
            }
            sendDrop({firstUrl, secondUrl});
            require(QTest::qWaitFor([&] { return grid->count() == 2 && grid->isVisible(); }, 20000),
                    "owned search IPA import did not finish");
            const auto findOne = [&](const QString &query, const QString &bundle, const char *failure) {
                search->setText(query);
                require(grid->count() == 1 && grid->item(0)->toolTip().contains(bundle), failure);
            };
            findOne("probecolors", "local.ipaworkbench.probecolors", "existing bundle search");
            findOne(QStringLiteral("cafe\u0301 LaB"), "local.ipaworkbench.probecolors", "canonical original filename search");
            findOne(QStringLiteral("LaB.ipa \t  PROBECOLORS"), "local.ipaworkbench.probecolors", "combined search in reversed order");
            findOne(QStringLiteral("UIKIT 渲染"), "local.ipaworkbench.probeuikit", "Unicode display title search");
            search->setText(QStringLiteral("CAFÉ 渲染"));
            require(grid->count() == 0, "search terms matched across two different entries");
            search->clear();
            require(grid->count() == 2 && studio.findChildren<QProcess *>().isEmpty(),
                    "clear did not restore both tiles, or search unexpectedly launched a process");
            std::puts("PASS Studio drop/search: canonical original filename, combined terms, isolated matches and clear");
            return 0;
        }
        if (inspect) {
            const auto issues = lib.importFiles({file});
            if (!issues.isEmpty()) {
                saveObject(lib.workspace+"/inspection.json", {{"errors",QJsonArray::fromStringList(issues)}});
                return 2;
            }
            const auto entries = lib.scan();
            require(entries.size()==1 && entries.first().error.isEmpty(), "installed entry missing");
            const auto entry = entries.first();
            std::string error;
            auto app = ipa::Bundle::open(entry.path.toStdString(),error);
            require(bool(app),error.c_str());
            QJsonObject files;
            QJsonArray dirs;
            for (const auto &name : app->list(true)) {
                const auto key = QString::fromStdString(name);
                if (name.ends_with('/')) {
                    require(app->has_directory(name.substr(0,name.size()-1)), "listed directory missing");
                    dirs.append(key);
                    continue;
                }
                const auto length = app->size(name);
                require(length && app->exists(name) && !files.contains(key), "inconsistent installed name");
                const auto data = *length ? app->view(name) : std::optional<std::span<const uint8_t>>(std::in_place);
                require(data && data->size()==*length, "cannot map installed file");
                if (*length <= 65536) {
                    const auto copy = app->read(name);
                    require(copy && std::equal(copy->begin(),copy->end(),data->begin(),data->end()), "read differs from view");
                }
                const QByteArrayView bytes(reinterpret_cast<const char *>(data->data()),qsizetype(data->size()));
                files[key] = QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
            }
            QJsonObject artwork;
            if (!entry.art.isNull()) {
                artwork = {{"width",entry.art.width()},{"height",entry.art.height()},
                           {"center",entry.art.pixelColor(entry.art.width()/2,entry.art.height()/2).name()}};
            }
            saveObject(lib.workspace+"/inspection.json", {{"files",files},{"directories",dirs},{"id",entry.id},
                       {"version",entry.version},{"title",entry.title},{"app",QString::fromStdString(app->app_name)},
                       {"artwork",artwork}});
            return 0;
        }
        Studio studio(lib);
        studio.show();
        studio.load(true);
        QApplication::processEvents();
        auto *grid = studio.findChild<QListWidget *>();
        require(grid && grid->count()==int(reopen), "unexpected initial library");
        QElapsedTimer timer;
        timer.start();
        if (!reopen) {
            QMimeData mime;
            mime.setUrls({QUrl::fromLocalFile(file)});
            const auto where = studio.rect().center();
            QDragEnterEvent enter(where,Qt::CopyAction,&mime,Qt::LeftButton,Qt::NoModifier);
            QApplication::sendEvent(&studio,&enter);
            require(enter.isAccepted(), "IPA drag was rejected");
            QDropEvent drop(where,Qt::CopyAction,&mime,Qt::LeftButton,Qt::NoModifier);
            QApplication::sendEvent(&studio,&drop);
            require(drop.isAccepted(), "IPA drop was rejected");
        }
        require(QTest::qWaitFor([&] { return grid->count()==1 && grid->isVisible(); },90000), "import timed out");
        const auto importMs = timer.elapsed();
        const auto entries = lib.scan();
        require(entries.size()==1 && entries.first().error.isEmpty() && !entries.first().id.isEmpty(),
                "invalid imported application");
        const auto entry = entries.first();
        require(QFileInfo(entry.source)==QFileInfo(file), "wrong import source");
        if (reopen)
            require(readObject(lib.statePath())["recent"].toArray().first()==entry.key(), "wrong previous application");
        grid->doItemsLayout();
        const auto point = grid->visualItemRect(grid->item(0)).center();
        require(grid->itemAt(point)==grid->item(0), "tile not visible");
        int activations = 0;
        QObject::connect(grid,&QListWidget::itemActivated,&studio,[&](auto *) { ++activations; });
        auto *view = grid->viewport();
        QTest::mouseClick(view,Qt::LeftButton,Qt::NoModifier,point);
        require(!activations && studio.findChildren<QProcess *>().isEmpty(), "single click launched a process");
        timer.restart();
        QTest::mouseDClick(view,Qt::LeftButton,Qt::NoModifier,point);
        QTest::mouseRelease(view,Qt::LeftButton,Qt::NoModifier,point);
        require(activations==1, "double click did not activate exactly once");
        const auto children = studio.findChildren<QProcess *>();
        require(children.size()==1, "expected one runner");
        auto *child = children.first();
        const auto cmd = child->arguments();
        const auto value = [&](QString key) {return cmd.contains(key) ? cmd.value(cmd.indexOf(key)+1) : QString();};
        require(value("--client-app")==entry.path && cmd.last()==entry.id && cmd.contains("--hidden-window") &&
                !cmd.contains("--window") && !cmd.contains("--network") && cmd.contains("--mute-audio") &&
                value("--device-state")==lib.devicePath({}), "wrong client, device or test options");
        const auto metadata = lib.workspace+"/launch.json";
        require(child->state()==QProcess::Running || child->waitForStarted(5000), "runner did not start");
        QJsonObject evidence{{"source",entry.source},{"installed",entry.path},{"id",entry.id},
                             {"pid",child->processId()},{"reopen",reopen},{"version",entry.version},
                             {"import_ms",reopen ? 0 : importMs},{"spawn_ms",timer.elapsed()},
                             {"program",child->program()},{"arguments",QJsonArray::fromStringList(cmd)},
                             {"activations",activations}};
        saveObject(metadata,evidence);
        bool done=false;
        int exitCode=-1;
        QObject::connect(child,&QProcess::finished,&studio,[&](int code,QProcess::ExitStatus status) {
            exitCode=status==QProcess::NormalExit ? code : -1;
            done=true;
        });
        require(QTest::qWaitFor([&] { return done; },80000), "runner did not finish");
        const auto state = readObject(lib.statePath());
        require(state["recent"].toArray().first()==entry.key() &&
                !state["openedAt"].toObject()[entry.key()].toString().isEmpty(), "recent entry was not recorded");
        evidence["exit"] = exitCode;
        saveObject(metadata,evidence);
        require(exitCode==0 && QFileInfo(value("--report")).isFile(), "runner failed, see app/logs");
        std::puts(reopen ? "PASS reopen, double click, history and exit" :
                           "PASS drop, import, double click, child process, history and exit");
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr,"Studio launch probe: %s\n",error.what());
        return 1;
    }
}
