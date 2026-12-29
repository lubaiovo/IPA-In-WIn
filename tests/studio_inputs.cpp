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
    const auto folder = lib.keyMapFolder(entry.id);
    const auto selection = folder + "/selection.json";
    put(runner, "--key-map --key-map-folder --drag-drop --microphone --camera");
    expected.insert(expected.indexOf("--mute-audio"), "--key-map-folder");
    expected.insert(expected.indexOf("--mute-audio"), folder);
    require(args() == expected && !QFileInfo::exists(folder), "folder before first save");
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
    auto *hints = button("游戏里显示键名");
    require(hints->isChecked() && canvas->toolTip().contains("F2"), "hints default and window help");
    hints->click();
    require(!readObject(selection).value("hints").toBool(true), "hints without map");
    saveObject(selection, {{"hints", false}, {"future", QJsonArray{1, 2}}});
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
    require(readObject(selection).value("future") == QJsonArray{1, 2} && !readObject(selection).value("hints").toBool(true),
            "save preserves selection");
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
        expanded.insert(expanded.indexOf("--key-map-folder"), part);
    require(args() == expanded, "enabled args");
    put(runner, "legacy");
    auto legacy = expected;
    legacy.removeAll("--key-map-folder");
    legacy.removeAll(folder);
    require(args() == legacy, "downgrade");
    put(runner, "--key-map --key-map-folder --drag-drop --microphone --camera");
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
    require(!readObject(selection).value("hints").toBool(true) && readObject(selection).value("future") == QJsonArray{1, 2},
            "stop preserves selection");
    menu("方案", "新建方案");
    button("视角区")->click();
    QTest::keyClick(canvas, Qt::Key_F2);
    require(hint().contains("F2"), "reserved key");
    QTest::keyClick(canvas, Qt::Key_F5);
    Segments *mode = nullptr;
    for (auto *w : detail->findChildren<QWidget *>())
        if (w->accessibleName() == "视角控制")
            mode = dynamic_cast<Segments *>(w);
    require(mode && mode->isVisible() && mode->value() == "hold", "hold default");
    mode->choose("toggle");
    shot("toggle");
    const auto wheel = [&](int delta) {
        QWheelEvent event({}, {}, {}, QPoint(0, delta), {}, {}, Qt::NoScrollPhase, false);
        QApplication::sendEvent(canvas, &event);
    };
    button("拖放")->click();
    wheel(120);
    require(hint().contains("只能绑定点按"), "wheel drag");
    QTest::keyClick(canvas, Qt::Key_Delete);
    for (auto *field : detail->findChildren<QLineEdit *>()) {
        if (field->accessibleName() == "灵敏度") {
            field->setText("1.75");
            field->setModified(true);
            field->editingFinished();
        }
        if (field->accessibleName() == "方案名称") {
            field->setText("扩展");
            field->textEdited(field->text());
        }
    }
    shot("drag");
    button("拖放")->click();
    menu("鼠标键", "MouseLeft");
    for (auto key : {Qt::RightButton, Qt::MiddleButton, Qt::BackButton, Qt::ForwardButton}) {
        button("点按")->click();
        QTest::mouseClick(canvas, key);
    }
    for (int delta : {120, -120}) {
        button("点按")->click();
        wheel(delta);
    }
    button("保存并启用")->click();
    const auto extraPath = lib.keyMapPath(entry.id, "扩展");
    auto extra = readScheme(extraPath);
    button("保存并启用")->click();
    require(extra == readScheme(extraPath), "repeat save");
    QStringList names;
    for (const auto &g : extra)
        names += g.keys;
    require(names == QStringList{"F5", "Delete", "MouseLeft", "MouseRight", "MouseMiddle", "MouseX1", "MouseX2", "WheelUp", "WheelDown"} &&
            extra[0].toggle && extra[1].kind == "drag" && extra[1].value == 1.75 && extra[2].value == 1, "extended bindings");
    extra[0].keys = {"Home"};
    writeScheme(extraPath, extra);
    QEvent activate(QEvent::WindowActivate);
    QApplication::sendEvent(this, &activate);
    require(button("绑定Home") && mode->value() == "toggle", "window edit");
    button("绑定Home")->click();
    QTest::keyClick(canvas, Qt::Key_End);
    extra[0].keys = {"PageUp"};
    writeScheme(extraPath, extra);
    bool confirmed = false;
    QTimer::singleShot(30, this, [&confirmed] {
        if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
            confirmed = true;
            dialog->reject();
        }
    });
    button("保存并启用")->click();
    require(confirmed && readScheme(extraPath) == extra && button("绑定End"), "cancel stale save");
    saveObject(selection, {{"name", "我的方案"}, {"hints", true}, {"future", 9}});
    QApplication::sendEvent(this, &activate);
    require(button("绑定End") && hints->isChecked(), "keep local edits");
    openPage("app");
    openPage("app/keys");
    require(button("绑定End"), "keep edits across navigation");
    button("游戏里显示键名")->click();
    require(lib.activeKeyMap(entry.id) == "我的方案" && readObject(selection).value("future") == 9, "hints preserves selection");
    button("停用")->click();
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

    const auto old = R"([{"type":"swipe","key":"z","from":[0,0],"to":[1,1]},{"type":"look","key":"Q","min":[0,0],"max":[1,1]}])";
    put("old.json", old);
    writeScheme("copy.json", readScheme("old.json"));
    QFile copy("copy.json");
    require(copy.open(QIODevice::ReadOnly) && QJsonDocument::fromJson(copy.readAll()) == QJsonDocument::fromJson(old), "legacy defaults");
    require(keyboardName('X', 0xba) == "Semicolon" && keyboardName('-', 0x6d) == "NumSubtract" &&
            keyboardName('5', 0x65) == "Num5" && keyboardName(Qt::Key_Alt) == "Alt", "native keys");
    const QString added = "Alt F3 F4 F5 F6 F7 F8 F9 F10 F11 F12 Insert Delete Home End PageUp PageDown "
                          "Minus Equal BracketLeft BracketRight Backslash Semicolon Quote Comma Period Slash Backquote "
                          "Num0 Num1 Num2 Num3 Num4 Num5 Num6 Num7 Num8 Num9 NumAdd NumSubtract NumMultiply NumDivide NumDecimal";
    Scheme keyboard;
    for (const auto &key : added.split(' '))
        keyboard.append(Gesture{"tap", {key}, {.2, .2}});
    writeScheme("keyboard.json", keyboard);
    require(readScheme("keyboard.json") == keyboard, "keyboard names");
    for (const auto &invalid : QList<QByteArray>{
             R"([{"type":"tap","key":"F2","at":[0,0]}])", R"([{"type":"tap","key":"F13","at":[0,0]}])",
             R"([{"type":"drag","key":"WheelDown","at":[0,0]}])", R"([{"type":"drag","key":"R","at":[0,0],"toggle":true}])",
             R"([{"type":"drag","key":"R","at":[0,0],"sensitivity":20.1}])",
             R"([{"type":"look","key":"Q","min":[0,0],"max":[1,1],"toggle":1}])",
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
