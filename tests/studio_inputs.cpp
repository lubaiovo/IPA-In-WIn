// Runs only in StudioPreparationProbe, inside the offscreen fixture.
#include "key_scheme.h"
#include "run_feedback.h"
#include "settings_widgets.h"
#include "window.h"
#include <QtTest>

namespace {
void require(bool ok, const QString &why) {
    if (!ok)
        throw std::runtime_error(why.toStdString());
}
void put(const QString &path, const QByteArray &bytes) {
    QFile file(path);
    require(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(), path);
}
} // namespace

void Studio::checkInputs() {
    Entry entry;
    entry.id = "example.input";
    entry.title = "触屏练习";
    const QString slot = lib.appRoot() + "/installed/apps/test";
    entry.path = slot + "/Input.app";
    require(QDir().mkpath(entry.path), "slot");
    saveObject(slot + "/install.json", {{"app", "Input.app"}});
    entries.append(entry);
    refresh();
    if (devicePixelRatioF() > 1.3)
        resize(minimumSize());
    show();
    const auto shot = [&](const QString &name) {
        QTest::qWait(400);
        require(grab().save(name + ".png"), name);
        const auto *scroll = detail->findChild<QScrollArea *>();
        require(scroll && scroll->horizontalScrollBar()->maximum() == 0,
                "page overflow " + name + " " + QString::number(scroll ? scroll->horizontalScrollBar()->maximum() : -1));
    };
    const auto button = [&](const QString &text, bool needed = true) -> QAbstractButton * {
        for (auto *b : detail->findChildren<QAbstractButton *>())
            if (b->isVisible() && (b->text() == text || b->accessibleName() == text))
                return b;
        require(!needed, "missing " + text);
        return nullptr;
    };
    const auto menu = [&](const QString &source, const QString &text, const QString &file = {}) {
        bool found = false;
        QTimer::singleShot(20, this, [&] {
            auto *popup = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!popup)
                return;
            popup->close();
            for (auto *a : popup->actions())
                if (a->text() == text) {
                    found = true;
                    if (!file.isEmpty())
                        QTimer::singleShot(100, this, [file] {
                            if (auto *dialog = qobject_cast<QFileDialog *>(QApplication::activeModalWidget())) {
                                dialog->setDirectory(QDir::currentPath());
                                const auto path = QDir::current().absoluteFilePath(file);
                                dialog->selectFile(path);
                                if (auto *edit = dialog->findChild<QLineEdit *>("fileNameEdit"))
                                    edit->setText(QDir::toNativeSeparators(path));
                                static_cast<QDialog *>(dialog)->accept();
                            }
                        });
                    a->trigger();
                    return;
                }
        });
        button(source)->click();
        require(found, "menu " + text);
    };
    const QString runner = ".build/native/Release/ipa-runner.exe";
    if (QFileInfo::exists("preview.json")) {
        put(runner, "--key-map");
        const auto folder = lib.keyMapFolder(entry.id);
        require(QDir().mkpath(folder), "preview folder");
        const auto path = lib.keyMapPath(entry.id, "动作游戏");
        require(QFile::copy("preview.json", path), "preview copy");
        saveObject(folder + "/selection.json", {{"name", "动作游戏"}});
        openPage("app/keys");
        shot("reopened");
        button("下一个手势")->click();
        shot("binding");
        button("上一个手势")->click();
        shot("directions");
        return;
    }
    put(runner, "legacy");
    openPage("general");
    require(!button("拖文件进应用", false), "old runner: drop");
    openPage("app");
    require(!button("用键盘和手柄玩触屏游戏", false), "old runner: map");
    const auto args = [&] { return lib.nativeArguments(entry, state, "report.json"); };
    auto expected = lib.runnerArguments(entry, state, "report.json", "--hidden-window");
    const auto logs = lib.appRoot() + "/logs/";
    expected << "--mute-audio" << "--capture-frame" << logs + "frame.bmp" << "--frame-timings" << logs + "timing.csv"
             << "--capture-frame-count" << "32" << "--exec-timeout-ms" << "30000" << "--" << entry.id;
    require(args() == expected, "default args");
    put(runner, "--key-map --drag-drop --microphone --camera");
    require(args() == expected, "supported but disabled");
    openPage("general");
    auto *drop = button("拖文件进应用");
    require(!drop->isChecked(), "drop default");
    QTest::qWait(350);
    detail->findChild<QScrollArea *>()->ensureWidgetVisible(drop);
    shot("drop");
    drop->click();
    for (const QString sense : {"microphone", "camera"}) {
        openPage(sense);
        Segments *access = nullptr;
        for (auto *w : detail->findChildren<QWidget *>())
            if (auto *s = dynamic_cast<Segments *>(w))
                access = s;
        require(access && access->value() == "deny", sense + " default");
        QTest::qWait(2100);
        shot(sense);
        access->choose("ask");
        require(readObject(lib.statePath()).value(sense) == "ask", "save " + sense);
    }
    require(readObject(lib.statePath()).value("dragDrop").toBool(), "save");
    openPage("app");
    QTest::qWait(2100);
    shot("app");
    button("用键盘和手柄玩触屏游戏")->click();
    shot("blank");
    auto *canvas = detail->findChild<QWidget *>("keyCanvas");
    require(canvas, "canvas");
    button("摇杆")->click();
    for (auto key : {Qt::Key_Up, Qt::Key_Left, Qt::Key_Down, Qt::Key_Right})
        QTest::keyClick(canvas, key);
    button("点按")->click();
    QTest::keyClick(canvas, Qt::Key_Left);
    auto hint = [&]() -> QString {
        for (auto *l : detail->findChildren<QLabel *>())
            if (l->accessibleName() == "编辑提示")
                return l->text();
        return {};
    };
    require(hint().contains("已绑定"), "duplicate binding " + hint());
    QTest::keyClick(canvas, Qt::Key_Space);
    button("滑动")->click();
    QTest::keyClick(canvas, Qt::Key_E);
    button("视角区")->click();
    QTest::keyClick(canvas, Qt::Key_Q);
    button("视角区")->click();
    require(hint().contains("只能放一个"), "duplicate look");
    button("删除")->click();
    button("撤销")->click();
    button("保存并启用")->click();
    const auto saved = lib.keyMapPath(entry.id, "我的方案");
    auto items = readScheme(saved);
    require(items.size() == 4 && items[0].keys == QStringList{"Up", "Left", "Down", "Right"} &&
            items[1].keys.first() == "Space" && items[2].kind == "swipe" && items[3].kind == "look", "created scheme");
    const auto display = currentScreen(lib, entry.id);
    QSizeF points(display.width, display.height);
    if ((points.width() > points.height()) != display.landscape)
        points.transpose();
    const auto fit = points.scaled(canvas->width() - 36, canvas->height() - 36, Qt::KeepAspectRatio);
    const auto xy = [&](QPointF fraction) {
        return (QRectF(canvas->rect()).center() + QPointF((fraction.x() - .5) * fit.width(), (fraction.y() - .5) * fit.height())).toPoint();
    };
    const auto drag = [&](QPointF from, QPointF to) {
        QTest::mousePress(canvas, Qt::LeftButton, {}, xy(from));
        const QPointF target = xy(to);
        QMouseEvent move(QEvent::MouseMove, target, canvas->mapToGlobal(target), Qt::NoButton, Qt::LeftButton, {});
        QApplication::sendEvent(canvas, &move);
        QTest::mouseRelease(canvas, Qt::LeftButton, {}, xy(to));
    };
    drag(items[1].first, {1.2, .7});
    require(hint().contains("超出画面"), "outside drag " + hint());
    drag(items[1].first, {.68, .68});
    button("保存并启用")->click();
    require(QLineF(readScheme(saved)[1].first, {.68, .68}).length() < .015, "tap drag");
    button("撤销")->click();
    drag(items[2].last, {.32, .32});
    button("保存并启用")->click();
    require(QLineF(readScheme(saved)[2].last, {.32, .32}).length() < .015, "swipe endpoint");
    button("撤销")->click();
    button("保存并启用")->click();
    require(readScheme(saved) == items, "drag undo");
    require(lib.activeKeyMap("example.peer").isEmpty() && lib.keyMapPath(entry.id, "../bad").isEmpty(), "per-app storage");
    require(controllerKeys(0x1000 | 8, 30, 31) == QStringList{"PadA", "PadRight", "PadRT"}, "XInput threshold");
    auto expanded = expected;
    for (const auto &part : QStringList{"--drag-drop", "--microphone", "--camera", "--key-map", saved})
        expanded.insert(expanded.indexOf("--mute-audio"), part);
    require(args() == expanded, "enabled args");
    put(runner, "legacy");
    require(args() == expected, "downgrade");
    put(runner, "--key-map --drag-drop --microphone --camera");
    menu("打开示例", "休闲游戏");
    shot("casual");
    menu("打开示例", "动作游戏");
    shot("action");
    button("点按")->click();
    QTest::keyClick(canvas, Qt::Key_Tab);
    button("撤销")->click();
    button("撤销")->click();
    button("保存并启用")->click();
    require(readScheme(lib.keyMapPath(entry.id, "动作游戏")) == readScheme(":/keys/action.json"), "example");
    menu("方案", "导入 JSON…", "touch.json");
    require(button("绑定J"), "first key");
    button("绑定J")->click();
    QTest::keyClick(canvas, Qt::Key_Z);
    button("撤销")->click();
    button("保存并启用")->click();
    require(lib.activeKeyMap(entry.id) == "touch" && readScheme(lib.keyMapPath(entry.id, "touch")) == readScheme("touch.json"), "import");
    menu("方案", "导出 JSON…", "export.json");
    require(readScheme("export.json") == readScheme("touch.json"), "export");
    button("停用")->click();
    require(!args().contains("--key-map") && readScheme(saved) == items, "stop");
    for (const char *sense : {"microphone", "camera"}) {
        openPage(sense);
        for (auto *w : detail->findChildren<QWidget *>())
            if (auto *s = dynamic_cast<Segments *>(w))
                s->choose("deny");
    }
    openPage("general");
    button("拖文件进应用")->click();
    require(args() == expected, "all off");
    const QByteArray reason = "ipa-runner: --key-map: binding 3: key bound twice";
    put("bad.log", reason + "\r\nother output\n");
    const auto failure = describeExit("bad", 2, false);
    require(failure.known && failure.reason == reason, "runner diagnostic");

    for (const auto &invalid : QList<QByteArray>{
             "[]", QByteArray(65537, ' '), R"([{"type":"tap","key":"J","at":[3,0]}])",
             R"([{"type":"tap","key":"J","at":[0,0],"extra":1}])", R"([{"type":"tap","key":"F1","at":[0,0]}])",
             R"([{"type":"stick","keys":["a","A","S","D"],"center":[0,0],"radius":0.2}])",
             R"([{"type":"look","key":"Q","min":[0,0],"max":[0.001,0.1]}])",
             R"([{"type":"swipe","key":"E","from":[1,1],"to":[1,1]}])",
             R"([{"type":"swipe","key":"E","from":[1,1],"to":[1,0],"ms":null}])"}) {
        put("invalid.json", invalid);
        try {
            readScheme("invalid.json");
        } catch (const std::exception &) {
            continue;
        }
        require(false, "bad map accepted");
    }
}
