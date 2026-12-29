// The settings: a list of parts beside the page of one part, whose lines may open further pages. The same pages
// serve all applications and, below "app", a single one. Every change is saved at once and applies to the next launch.
#include "settings_widgets.h"
#include "shelf.h"
#include "window.h"
#include <QtWidgets>
#include <optional>

namespace {
const QList<Part> &parts() {
    static const QList<Part> list{{"general", "设备", "device", QColor(142, 142, 147), 0},
                                  {"network", "网络", "wifi", QColor(48, 190, 92), 1},
                                  {"display", "显示与亮度", "sun", QColor(10, 122, 255), 1},
                                  {"access", "辅助功能", "person", QColor(94, 92, 230), 1},
                                  {"language", "语言与地区", "globe", QColor(38, 160, 218), 2},
                                  {"time", "日期与时间", "clock", QColor(247, 144, 10), 2},
                                  {"location", "定位", "pin", QColor(48, 120, 246), 2},
                                  {"photos", "照片", "photo", QColor(236, 84, 140), 2},
                                  {"microphone", "麦克风", "mic", QColor(240, 72, 68), 2},
                                  {"camera", "相机", "camera", QColor(99, 99, 102), 2},
                                  {"storage", "存储空间", "disk", QColor(142, 142, 147), 3},
                                  {"environment", "环境检查", "pulse", QColor(240, 66, 58), 3},
                                  {"interface", "界面", "window", QColor(168, 82, 218), 4},
                                  {"about", "关于本机", "info", QColor(142, 142, 147), 4}};
    return list;
}
int partIndex(const QString &name) {
    for (int i = 0; i < parts().size(); ++i)
        if (parts()[i].id == name.section('/', 0, 0))
            return i;
    return -1;
}
// Pages are named like folders: "language/region" is opened from "language", "app/language" from "app".
bool ofApp(const QString &name) { return name == "app" || name.startsWith("app/"); }
QString above(const QString &name) { return name.contains('/') ? name.left(name.lastIndexOf('/')) : QString(); }
QString titleOf(const QString &name) {
    const QString last = name.section('/', -1);
    return last == "add"       ? "添加语言"
           : last == "region"  ? "地区"
           : last == "weekday" ? "每周第一天"
           : last == "zone"    ? "时区"
           : last == "city"    ? "城市"
           : last == "keys"    ? "键位映射"
                               : parts()[std::max(0, partIndex(last))].title;
}

// A column with its title. The button beside that is only there with something to do.
struct Column {
    QWidget *whole = new QWidget;
    QVBoxLayout *flow = new QVBoxLayout(whole);
    Column(const QString &title, int size, const QString &back = {}, const QString &tip = {}, const std::function<void()> &action = {}) {
        flow->setContentsMargins(0, 0, 0, 0);
        flow->setSpacing(14);
        auto *line = new QHBoxLayout;
        line->setSpacing(10);
        if (action) {
            auto *button = new Button({}, Button::Plate, "back");
            button->setAccessibleName(back);
            button->setToolTip(tip);
            QObject::connect(button, &QAbstractButton::clicked, whole, action);
            line->addWidget(button);
        }
        auto *heading = words(title, size, 600);
        heading->setWordWrap(true);
        heading->setMinimumHeight(38);
        heading->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        line->addWidget(heading, 1);
        flow->addLayout(line);
    }
};
} // namespace

void Studio::closePage() {
    renewEnvironment = nullptr;
    detail = nullptr;
    while (pages->count() > 1) {
        auto *old = pages->widget(1);
        pages->removeWidget(old);
        old->deleteLater();
    }
}

void Studio::settings() { openPage("general"); }

// One step back: to the page that opened this one, or to the library.
void Studio::leavePage() {
    const QString up = above(pageName);
    if (up.isEmpty())
        chooseSection(section);
    else
        openPage(up);
}

void Studio::openPage(const QString &name) {
    const bool open = pages->currentIndex();
    const QString left = open ? pageName : QString();
    // A page that is built again, because something was cleaned up for example, stays where it was.
    const auto *before = name == left ? pages->widget(1)->findChild<QScrollArea *>() : nullptr;
    const int scroll = before ? before->verticalScrollBar()->value() : 0;
    // So does the keyboard: it goes to the control of the same name, the list of the parts for example. Without this
    // Qt would hand it to a button at the top, as if Tab had been pressed.
    const auto nameOf = [](const QWidget *w) {
        const auto *button = qobject_cast<const QAbstractButton *>(w);
        return button && w->accessibleName().isEmpty() ? button->text() : w->accessibleName();
    };
    const auto *held = open ? focusWidget() : nullptr;
    const bool within = held && pages->widget(1)->isAncestorOf(held);
    const QString wanted = within ? nameOf(held) : QString();

    const bool beside = open && ofApp(name) == ofApp(left); // the list of the settings stays, only the page changes
    const Turn how = name == left                                        ? Turn::None
                     : !beside || name.startsWith(left + "/")            ? Turn::Push
                     : left.startsWith(name + "/")                       ? Turn::Pop
                     : ofApp(name) || partIndex(name) == partIndex(left) ? Turn::Fade
                     : partIndex(name) > partIndex(left)                 ? Turn::Up
                                                                         : Turn::Down;
    const QPixmap leaving = how == Turn::None ? QPixmap() : picture(beside ? detail.data() : pages->currentWidget());
    const auto *app = current();
    const QString title = name == "app" ? (app ? app->title : QString()) : titleOf(name) + (ofApp(name) && app ? "（" + app->title + "）" : QString());
    closePage();

    auto *whole = new QWidget;
    auto *centered = new QHBoxLayout(whole);
    centered->setContentsMargins(40, 4, 26, 0); // the scroll bar lies outside of the cards
    auto *middle = new QWidget;
    middle->setMaximumWidth(ofApp(name) ? 800 : 1100);
    centered->addStretch(1);
    centered->addWidget(middle, 100);
    centered->addStretch(1);
    auto *across = new QHBoxLayout(middle);
    across->setContentsMargins(0, 0, 0, 0);
    across->setSpacing(34);
    const auto home = [this] { chooseSection(section); };
    const QString homeTip = "返回应用库（Esc）", up = above(name);
    if (!ofApp(name)) {
        Screen device;
        try {
            device = currentScreen(lib);
        } catch (const std::exception &) { // the page of the device says what is wrong with the file
        }
        const Column list("设置", 24, "返回", homeTip, home);
        auto visible = parts();
        for (const QString sense : {"microphone", "camera"})
            if (!lib.runnerKnows(("--" + sense).toUtf8().constData()))
                visible.removeIf([&](const Part &part) { return part.id == sense; });
        auto *sidebar = new Sidebar(visible, device, name.section('/', 0, 0), left.section('/', 0, 0));
        sidebar->setObjectName("settingsParts");
        // The page goes away with this list, so let its own event end first.
        sidebar->changed = [this, whole](const QString &id) { QTimer::singleShot(0, whole, [this, id] { openPage(id); }); };
        list.flow->addWidget(sidebar, 1);
        list.flow->setContentsMargins(0, 0, 0, 14);
        across->addWidget(list.whole);
    }
    const Column body = !up.isEmpty()  ? Column(title, 22, "上一页", "回到上一页（Esc）", [this] { leavePage(); })
                        : ofApp(name) ? Column(title, 24, "返回", homeTip, home)
                                      : Column(title, 22);
    across->addWidget(body.whole, 1);

    Page *page;
    try {
        page = makePage(name);
    } catch (const std::exception &e) {
        delete whole;
        chooseSection(section);
        Dialog::notify(this, "设置读取失败", QString::fromUtf8(e.what()));
        return;
    }
    body.flow->addWidget(page, 1);
    detail = body.whole;
    pageName = name;
    pages->addWidget(whole);
    pages->setCurrentIndex(1);
    for (auto *b : navigation)
        b->setChecked(false);
    if (scroll)
        QTimer::singleShot(0, page, [page, scroll] { page->verticalScrollBar()->setValue(scroll); });
    if (auto *filter = page->findChild<QLineEdit *>("filter"))
        filter->setFocus(Qt::OtherFocusReason);
    else if (within) {
        QWidget *next = page;
        for (auto *w : whole->findChildren<QWidget *>())
            if (!wanted.isEmpty() && nameOf(w) == wanted && w->isEnabled() && w->focusPolicy() != Qt::NoFocus) {
                next = w;
                break;
            }
        next->setFocus(Qt::OtherFocusReason);
    }
    if (name == "environment" && (!checkedAt.isValid() || std::abs(checkedAt.secsTo(QDateTime::currentDateTime())) > 300))
        inspectEnvironment();
    renewSetup();
    turn(how, leaving, beside ? body.whole : whole);
}

Page *Studio::makePage(const QString &name) {
    const auto *app = current();
    if (ofApp(name) && !app)
        throw std::runtime_error("没有选中应用");
    if (name == "app")
        return appPage();
    if (name == "app/keys" && !app->id.isEmpty() && lib.runnerKnows("--key-map"))
        return keyMapPage(*app);
    if ((name == "microphone" || name == "camera") && lib.runnerKnows(("--" + name).toUtf8().constData()))
        return sensePage(name);
    const Scope scope = ofApp(name) ? Scope{lib.ownDisplayPath(app->id), app->id, "app/"} : Scope{lib.settingsPath(), {}, {}};
    const QString own = name.mid(scope.prefix.size());
    return own.contains('/')      ? choicePage(scope, own.section('/', 1))
           : own == "network"     ? networkPage()
           : own == "display"     ? displayPage(scope)
           : own == "access"      ? accessPage(scope)
           : own == "language"    ? languagePage(scope)
           : own == "time"        ? timePage(scope)
           : own == "location"    ? locationPage(scope)
           : own == "photos"      ? photosPage()
           : own == "storage"     ? storagePage()
           : own == "environment" ? environmentPage()
           : own == "interface"   ? interfacePage()
           : own == "about"       ? aboutPage()
                                  : generalPage();
}

// Null takes a value out of the file, which leaves it to this computer or to the region.
std::optional<QJsonObject> Studio::change(const QString &path, const QJsonObject &values) {
    try {
        // Without a chosen device the storage follows the display profile: keep it when that changes.
        if (state.value("deviceState").toString().isEmpty()) {
            state["deviceState"] = lib.devicePath(state);
            if (!persist()) {
                state.remove("deviceState");
                return std::nullopt;
            }
        }
        auto now = readObject(path);
        for (auto it = values.begin(); it != values.end(); ++it)
            if (it.value().isNull())
                now.remove(it.key());
            else
                now[it.key()] = it.value();
        QDir().mkpath(QFileInfo(path).absolutePath());
        saveObject(path, now);
        present(grid->currentItem());
        if (auto *sidebar = findChild<QWidget *>("settingsParts"))
            static_cast<Sidebar *>(sidebar)->setDevice(currentScreen(lib));
        toast->say("已保存，下次打开应用时生效", 2200);
        return now;
    } catch (const std::exception &e) {
        notifyLater("设置未保存", QString::fromUtf8(e.what()));
    }
    return std::nullopt;
}

// Which device is simulated; `path` names the file that these lines read and write.
void Studio::deviceRows(Page *page, const QString &path) {
    const auto cfg = readObject(path);
    const auto catalog = readObject(lib.workspace + "/src/display_profiles.json").value("profiles").toObject();
    const auto save = [this, path](const QString &key, const QJsonValue &value) { return change(path, {{key, value}}); };

    page->heading("模拟的设备");
    auto *stage = new QWidget;
    auto *shelf = new QHBoxLayout(stage);
    shelf->setContentsMargins(10, 10, 10, 10);
    shelf->setSpacing(4);
    auto *group = new QButtonGroup(page);
    const QString chosen = cfg.value("profile").toString("iphone13");
    QList<Screen> screens;
    const auto *app = current();
    const auto orientations = app ? app->phoneOrientation : std::array<int, 2>{1, 3};
    const auto customLandscape = [orientations](const QJsonObject &settings) {
        return orientations[settings.value("orientation").toString() == "landscape" ? 1 : 0] >= 3;
    };
    for (auto it = catalog.begin(); it != catalog.end(); ++it) {
        const auto a = it.value().toArray();
        if (a.size() < 3)
            continue;
        Screen s{it.key(), a.at(0).toString().section(" · ", 0, 0), a.at(1).toInt(), a.at(2).toInt(), false};
        if (s.key == "custom") {
            s.width = cfg.value("width").toInt(s.width);
            s.height = cfg.value("height").toInt(s.height);
            s.landscape = customLandscape(cfg);
        }
        s.width = std::clamp(s.width, 240, 2048);
        s.height = std::clamp(s.height, 240, 2048);
        screens << s;
    }
    std::stable_sort(screens.begin(), screens.end(), [](const Screen &a, const Screen &b) {
        return std::pair(a.key == "custom", a.width * a.height) < std::pair(b.key == "custom", b.width * b.height);
    });
    int tallest = 1;
    for (const auto &s : screens)
        tallest = std::max(tallest, std::max(s.width, s.height));
    QList<DeviceCard *> cards;
    DeviceCard *customCard = nullptr;
    for (const auto &s : screens) {
        auto *card = new DeviceCard(s, 140. / tallest, app ? artwork(*app) : nullptr);
        cards.append(card);
        if (s.key == "custom")
            customCard = card;
        card->setChecked(s.key == chosen);
        group->addButton(card);
        shelf->addWidget(card);
        connect(card, &QAbstractButton::clicked, this, [save, key = s.key, page] {
            save("profile", key);
            page->findChild<QWidget *>("customSize")->setVisible(key == "custom");
        });
    }
    const auto refreshPreview = [cards, customCard, customLandscape](const QJsonObject &settings) {
        if (!customCard)
            return;
        customCard->setPanel(std::clamp(settings.value("width").toInt(390), 240, 2048),
                             std::clamp(settings.value("height").toInt(844), 240, 2048), customLandscape(settings));
        // A newly larger custom panel changes the scale shared by every card.
        int longest = 1;
        for (const auto *card : cards)
            longest = std::max(longest, card->longestSide());
        for (auto *card : cards)
            card->setPreviewScale(140. / longest);
    };
    page->put(stage);
    auto *size = new QWidget;
    auto *pair = new QHBoxLayout(size);
    pair->setContentsMargins(0, 0, 0, 0);
    pair->setSpacing(10);
    for (const bool wide : {true, false}) {
        auto *s = new Stepper(wide ? "宽度" : "高度", 240, 2048, 10, "", cfg.value(wide ? "width" : "height").toInt(wide ? 390 : 844));
        s->changed = [save, refreshPreview, wide](int v) {
            if (const auto updated = save(wide ? "width" : "height", v))
                refreshPreview(*updated);
        };
        if (!wide)
            pair->addWidget(words("×", 15, 500, "soft"));
        pair->addWidget(s);
    }
    auto *customRow = page->row("自定义尺寸", "宽和高，单位是 iOS 的点", size).whole;
    customRow->setObjectName("customSize");
    customRow->setVisible(chosen == "custom");
    auto *axis = new Segments({{"portrait", "竖屏"}, {"landscape", "横屏"}},
                              cfg.value("orientation").toString() == "landscape" ? "landscape" : "portrait");
    axis->setObjectName("displayOrientation");
    axis->setAccessibleName("屏幕方向");
    axis->changed = [save, refreshPreview](const QString &v) {
        if (const auto updated = save("orientation", v))
            refreshPreview(*updated);
    };
    page->row("屏幕方向", "应用支持的话，打开时就用这个方向", axis);
}

Page *Studio::generalPage() {
    auto owner = std::make_unique<Page>();
    auto *page = owner.get();
    page->note("对所有应用生效，单独设置过的除外。改动会自动保存，下次打开应用时生效。");
    deviceRows(page, lib.settingsPath());

    if (lib.runnerKnows("--drag-drop")) {
        page->heading("拖放");
        auto *drop = new Toggle("拖文件进应用", state.value("dragDrop").toBool());
        connect(drop, &QAbstractButton::toggled, page, [this, page](bool on) {
            setInputOption(page, "dragDrop", on ? QJsonValue(true) : QJsonValue::Undefined);
        });
        page->row("拖文件进应用", "从电脑上把文件、图片或文字拖到应用窗口里。应用只会得到你拖进去的那些，拿到的是副本。", drop);
    }

    page->heading("存档");
    const QString path = lib.devicePath(state);
    auto *storage = new QWidget;
    auto *pickers = new QHBoxLayout(storage);
    pickers->setContentsMargins(0, 0, 0, 0);
    auto *reveal = new Button("打开文件夹", Button::Plate);
    auto *pick = new Button("更换…", Button::Plate);
    pickers->addWidget(reveal);
    pickers->addWidget(pick);
    const QString device = QDir::toNativeSeparators(path);
    // Long Windows paths must not push the switches beyond the right edge.
    const auto wrapped = [](QString path) { return path.replace("\\", QString("\\") + QChar(0x200b)); };
    page->row("存档位置", wrapped(device), storage);
    connect(reveal, &QAbstractButton::clicked, this, [this, device] {
        if (!QFileInfo(device).isDir() || !QDesktopServices::openUrl(QUrl::fromLocalFile(device)))
            toast->say("这个文件夹还没有创建，打开一次应用后就会创建");
    });
    connect(pick, &QAbstractButton::clicked, this, [this, now = path] {
        const auto path = QFileDialog::getExistingDirectory(this, "选择存档文件夹", now);
        if (!path.isEmpty())
            chooseDevice(path);
    });
    const QString previous = state.value("previousDeviceState").toString();
    if (!previous.isEmpty() && QDir(previous) != QDir(device)) {
        auto *revert = new Button("换回去", Button::Plate);
        connect(revert, &QAbstractButton::clicked, this, [this, previous] { chooseDevice(previous); });
        page->row("上一个存档位置", wrapped(QDir::toNativeSeparators(previous)), revert);
    }
    page->flow->addStretch();
    return owner.release();
}

// Another folder means other saves, which looks like losing them. Say so before, and offer the way back.
void Studio::chooseDevice(const QString &path) {
    QString now;
    try {
        now = lib.devicePath(state);
    } catch (const std::exception &e) {
        return notifyLater("没有更换存档位置", QString::fromUtf8(e.what()));
    }
    if (QDir(path) == QDir(now))
        return;
    if (!holdsSaves(path))
        return Dialog::notify(this, "没有更换存档位置", "这个文件夹存不了应用数据。请选电脑自带硬盘上的文件夹。");
    Dialog ask(this, "换到这个存档文件夹？", 520);
    ask.say("应用会改用新文件夹里的存档；新文件夹里没有存档的应用会从头开始。原来的存档不会移动，也不会删除，换回来就能接着用。");
    ask.say("原文件夹：" + QDir::toNativeSeparators(now) + "\n新文件夹：" + QDir::toNativeSeparators(path));
    auto *cancel = ask.addButton("取消", Button::Plate, QDialog::Rejected);
    ask.addButton("更换", Button::Primary, QDialog::Accepted);
    ask.setDefault(cancel);
    if (ask.exec() != QDialog::Accepted)
        return;
    const auto before = state;
    state["deviceState"] = path;
    state["previousDeviceState"] = now;
    if (!persist()) {
        state = before;
        return;
    }
    checkedAt = {}; // the disk may be another one
    checksChanged = checking;
    openPage(pageName);
    toast->say("已更换，下次打开应用时生效");
}

// Everything about one application in one place; the menu keeps the few things needed often.
Page *Studio::appPage() {
    const Entry entry = *current();
    auto owner = std::make_unique<Page>();
    auto *page = owner.get();
    const QString own = lib.ownDisplayPath(entry.id);
    bool separate = QFileInfo::exists(own);
    try {
        readObject(own);
    } catch (const InvalidJson &) {
        if (!QFile::rename(own, own + ".坏的-" + QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss-zzz")))
            throw;
        separate = false;
        toast->say("单独的设置已损坏，已改名保留，并已改回和其他应用一样");
    }
    page->heading("这个应用的设置");
    auto *mode = new Segments({{"shared", "和其他应用一样"}, {"own", "单独设置"}}, separate ? "own" : "shared");
    mode->setAccessibleName("用哪份设置");
    mode->setEnabled(!entry.id.isEmpty());
    mode->changed = [this, own, page](const QString &v) {
        try {
            if (v == "own") {
                if (!QDir().mkpath(QFileInfo(own).absolutePath()))
                    throw std::runtime_error("无法创建设置文件夹");
                saveObject(own, readObject(lib.settingsPath()));
            } else if (!QFile::remove(own))
                throw std::runtime_error("无法删除单独的设置");
        } catch (const std::exception &e) {
            notifyLater("设置未保存", QString::fromUtf8(e.what()));
        }
        present(grid->currentItem());
        renewPage(page);
    };
    const auto shown = currentScreen(lib, entry.id);
    page->row("用哪份设置",
              separate ? "下面这些设置只影响这个应用，存档不变。以后改其他应用共用的设置，也不会影响它。"
                       : "和其他应用一样：" + shown.name + (shown.landscape ? "，横屏。" : "，竖屏。") + "也可以改为单独设置。",
              mode);
    if (separate) {
        for (const char *id : {"display", "access", "language", "time", "location"})
            link(page, titleOf(id), {}, QString("app/") + id);
        deviceRows(page, own);
    }

    if (!entry.id.isEmpty() && lib.runnerKnows("--key-map")) {
        page->heading("键位映射");
        const QString active = lib.activeKeyMap(entry.id);
        link(page, "用键盘和手柄玩触屏游戏", active.isEmpty() ? "未启用" : active, "app/keys");
    }

    page->heading("隐私");
    auto *local = new Toggle("本地网络", state.value("localNetwork").toObject().value(entry.id).toBool());
    local->setEnabled(!entry.id.isEmpty());
    connect(local, &QAbstractButton::toggled, local, [this, id = entry.id, page](bool on) {
        const auto before = state.value("localNetwork");
        auto grants = before.toObject();
        if (on)
            grants.insert(id, true);
        else
            grants.remove(id);
        state["localNetwork"] = grants;
        if (persist()) {
            toast->say("已保存，下次打开应用时生效", 2200);
        } else {
            state.insert("localNetwork", before);
            renewPage(page);
        }
    });
    page->row("本地网络", "允许这个应用接收本地网络上其他设备的连接。关闭后，这个应用仍可主动连接其他设备。", local);

    page->heading("文件");
    const auto button = [&](const QString &text, const std::function<void()> &action) {
        auto *b = new Button(text, Button::Plate);
        connect(b, &QAbstractButton::clicked, this, action);
        return b;
    };
    page->row("存档文件夹", "这里只有这个应用保存的数据，不含登录信息（钥匙串）。先关闭应用，再把整个文件夹复制走，就是备份。",
              button("打开文件夹", [this, entry] { openSaves(entry); }));
    page->row("上次的日志", "应用出问题时，请把日志发给开发者，联系方式见“先看这里.txt”。", button("查看", [this, entry] { openLog(entry); }));
    page->row("安装文件夹", formatSize(entry.bytes), button("打开文件夹", [this, entry] { openInstallation(entry); }));

    page->heading("高级");
    page->row("注入动态库", "给自己的应用加上调试用的动态库", button("设置…", [this, entry] { debugSettings(entry); }));
    page->flow->addStretch();
    return owner.release();
}
