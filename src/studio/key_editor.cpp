// Studio and the application window share saved schemes. Keep unfinished edits in Studio.
#include "key_scheme.h"
#include "pages.h"
#include "window.h"
#include <windows.h>
#include <Xinput.h>

struct KeyDraft {
    Scheme items;
    int index = -1;
    QString name;
};

namespace {
const QStringList directions{"上", "左", "下", "右"};
const QList<QPair<QString, QString>> kinds{{"tap", "点按"}, {"stick", "摇杆"}, {"swipe", "滑动"}, {"look", "视角区"}, {"drag", "拖放"}};

QSize pictureSize(const Library &lib, const Entry &app) {
    const auto screen = currentScreen(lib, app.id);
    QSize size(screen.width, screen.height);
    const bool tablet = screen.key == "ipad";
    if (tablet && app.phoneOnly) { // display_settings.cpp uses the iPhone 13 panel in this case.
        const auto profiles = readObject(lib.workspace + "/src/display_profiles.json").value("profiles").toObject();
        const auto phone = profiles.value("iphone13").toArray();
        size = QSize(phone.at(1).toInt(390), phone.at(2).toInt(844));
    }
    if ((size.width() > size.height()) != app.initialLandscape(tablet, screen.landscape))
        size.transpose();
    return size;
}

QStringList padState() {
    // Only look for button edges while the canvas has focus. Never ask for battery or motor access.
    static const auto module = LoadLibraryExW(L"xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    static const auto get = module ? reinterpret_cast<decltype(&XInputGetState)>(GetProcAddress(module, "XInputGetState")) : nullptr;
    QStringList keys;
    if (get) {
        XINPUT_STATE state{};
        for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i)
            if (get(i, &state) == ERROR_SUCCESS) {
                const auto &pad = state.Gamepad;
                keys += controllerKeys(pad.wButtons, pad.bLeftTrigger, pad.bRightTrigger);
            }
    }
    return keys;
}

class Canvas final : public QWidget {
  public:
    KeyDraft draft;
    QList<KeyDraft> history;
    std::function<void(const QString &)> changed;
    std::function<void(const QString &)> warning;
    int direction = -1;
    int lastSlot = 0;

    explicit Canvas(QSize screen) : sizePoints(screen) {
        setObjectName("keyCanvas");
        setAccessibleName("键位画布");
        setFocusPolicy(Qt::StrongFocus);
        setMinimumSize(280, 300);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        connect(&poll, &QTimer::timeout, this, [this] {
            if (!hasFocus() || !isActiveWindow() || direction < 0)
                return;
            const auto now = padState();
            const auto before = std::exchange(held, now);
            for (const auto &key : now)
                if (!before.contains(key))
                    return bind(key);
        });
    }

    bool landscape() const { return sizePoints.width() > sizePoints.height(); }
    QRectF picture() const {
        const QSizeF fit = QSizeF(sizePoints).scaled(width() - 36, height() - 36, Qt::KeepAspectRatio);
        QRectF r(QPointF(), fit);
        r.moveCenter(QRectF(rect()).center());
        return r;
    }
    QPointF at(QPointF fraction) const {
        const auto r = picture();
        return r.topLeft() + QPointF(fraction.x() * r.width(), fraction.y() * r.height());
    }
    void remember() {
        if (history.size() >= 100)
            history.removeFirst();
        history.append(draft);
    }
    void undo() {
        if (history.isEmpty())
            return;
        draft = history.takeLast();
        select(draft.index, -1);
    }
    void remove() {
        if (draft.index < 0)
            return;
        remember();
        draft.items.removeAt(draft.index);
        select(std::min(draft.index, int(draft.items.size()) - 1), -1);
    }
    void add(const QString &kind) {
        if (kind == "look" && std::any_of(draft.items.cbegin(), draft.items.cend(), [](const Gesture &g) { return g.kind == "look"; }))
            return warning("只能放一个视角区。");
        Gesture g{kind};
        const QString preferred = kind == "stick" ? "WASD" : kind == "swipe" ? "E" : kind == "look" ? "Q" : kind == "drag" ? "R" : "JKL";
        const int count = kind == "stick" ? 4 : 1;
        g.keys = freeKeys(draft.items, preferred, kind == "tap").mid(0, count);
        if (g.keys.size() != count)
            return warning("没有足够的空闲按键，请先删除不用的手势。");
        if (kind == "stick") {
            g.first = {.22, .74};
            g.value = .15;
        } else if (kind == "swipe") {
            g.first = {.42, .65};
            g.last = {.42, .35};
            g.value = 150;
        } else if (kind == "look") {
            g.first = {.55, .16};
            g.last = {.91, .52};
            g.value = 1;
        } else {
            if (kind == "drag")
                g.value = 1;
            // Keep newly added circles clear of each other when there is room.
            g.first = {.78, .77};
            for (int i = 0; i < 24; ++i) {
                if (std::none_of(draft.items.cbegin(), draft.items.cend(), [&](const Gesture &one) {
                        return QLineF(at(one.first), at(g.first)).length() < 34;
                    }))
                    break;
                g.first = {.8 - .2 * (i % 4), .85 - .14 * (i / 4)};
            }
        }
        remember();
        draft.items.append(g);
        select(int(draft.items.size()) - 1, 0);
    }
    void select(int index, int slot) {
        if (index != draft.index || slot >= 0 || index < 0 || lastSlot >= draft.items.at(index).keys.size())
            lastSlot = std::max(slot, 0);
        draft.index = index;
        direction = slot;
        if (slot >= 0) {
            setFocus(Qt::MouseFocusReason);
            held = padState();
            poll.start(32);
        } else
            poll.stop();
        refresh();
    }
    void refresh(const QString &message = {}) {
        update();
        changed(message);
        if (draft.index >= 0) {
            const auto &g = draft.items.at(draft.index);
            if (g.kind == "stick" && !picture().contains(ring(g)) && message.isEmpty())
                warning("摇杆范围超出画面，触点会停在边缘。");
        }
    }

    void bind(const QString &key) {
        if (direction < 0 || draft.index < 0 || original.index >= 0)
            return;
        auto edited = draft.items;
        auto &g = edited[draft.index];
        g.keys[direction] = key;
        if (const auto why = problem(edited); !why.isEmpty())
            return warning(why);
        if (edited != draft.items) {
            remember();
            draft.items = edited;
        }
        direction = direction + 1 < g.keys.size() ? direction + 1 : -1;
        if (direction < 0)
            poll.stop();
        else
            lastSlot = direction;
        refresh();
    }

  protected:
    void focusOutEvent(QFocusEvent *e) override {
        modifier = 0;
        if (direction >= 0)
            select(draft.index, -1);
        QWidget::focusOutEvent(e);
    }
    bool event(QEvent *e) override {
        if (direction >= 0 && e->type() == QEvent::ShortcutOverride) {
            e->accept(); // F5 belongs to the binding, not the library refresh shortcut.
            return true;
        }
        if (e->type() == QEvent::KeyPress && direction >= 0 && static_cast<QKeyEvent *>(e)->key() == Qt::Key_Tab) {
            bind("Tab");
            return true;
        }
        return QWidget::event(e);
    }
    void keyReleaseEvent(QKeyEvent *e) override {
        if (!e->isAutoRepeat() && e->key() == modifier) {
            modifier = 0;
            bind(keyboardName(e->key()));
        }
    }
    void keyPressEvent(QKeyEvent *e) override {
        if (e->isAutoRepeat() || original.index >= 0)
            return;
        modifier = 0;
        if (e->matches(QKeySequence::Undo))
            return undo();
        if (direction < 0 && e->key() == Qt::Key_Delete)
            return remove();
        if (direction < 0)
            return QWidget::keyPressEvent(e);
        if (e->key() == Qt::Key_Control || e->key() == Qt::Key_Shift || e->key() == Qt::Key_Alt) {
            modifier = e->key(); // Distinguish Ctrl alone from Ctrl+Z.
            return;
        }
        if (e->key() == Qt::Key_F1 || e->key() == Qt::Key_F2)
            return warning("F1 和 F2 留给应用窗口使用，请换一个键。");
        const auto key = keyboardName(e->key(), e->nativeVirtualKey(), e->modifiers().testFlag(Qt::KeypadModifier));
        if (key.isEmpty())
            return warning("不支持这个键，请换一个键。");
        bind(key);
    }
    void wheelEvent(QWheelEvent *e) override {
        if (direction < 0 || !e->angleDelta().y())
            return QWidget::wheelEvent(e);
        e->accept();
        bind(e->angleDelta().y() > 0 ? "WheelUp" : "WheelDown");
    }
    void mousePressEvent(QMouseEvent *e) override {
        if (e->button() != Qt::LeftButton) {
            if (e->button() == Qt::RightButton)
                bind("MouseRight");
            else if (e->button() == Qt::MiddleButton)
                bind("MouseMiddle");
            else if (e->button() == Qt::BackButton)
                bind("MouseX1");
            else if (e->button() == Qt::ForwardButton)
                bind("MouseX2");
            return;
        }
        original = {};
        const auto here = e->position();
        int best = -1;
        double distance = 22;
        handle = Move;
        for (int i = int(draft.items.size()) - 1; i >= 0; --i) {
            const auto &g = draft.items.at(i);
            const auto test = [&](QPointF target, Handle which) {
                const double d = QLineF(here, target).length();
                if (d < distance) {
                    distance = d;
                    best = i;
                    handle = which;
                }
            };
            if (g.kind == "swipe" || g.kind == "look") {
                test(at((g.first + g.last) / 2), Move);
                test(at(g.first), Start);
                test(at(g.last), End);
                if (g.kind == "look" && best < 0 && QRectF(at(g.first), at(g.last)).contains(here))
                    best = i;
            } else {
                test(at(g.first), Move);
                if (g.kind == "stick" && best < 0 && ring(g).contains(here))
                    best = i;
            }
        }
        select(best, best < 0 ? -1 : 0);
        if (best >= 0) {
            anchor = here;
            original = draft;
        }
    }
    void mouseMoveEvent(QMouseEvent *e) override {
        if (original.index < 0 || original.index != draft.index || !(e->buttons() & Qt::LeftButton))
            return;
        const auto diff = e->position() - anchor;
        const QPointF delta(diff.x() / picture().width(), diff.y() / picture().height());
        auto next = original.items;
        auto &g = next[original.index];
        if (handle != End)
            g.first += delta;
        if (handle != Start && (g.kind == "swipe" || g.kind == "look"))
            g.last += delta;
        if (const auto why = problem(next); !why.isEmpty())
            return warning(why);
        draft.items = next;
        refresh();
    }
    void mouseReleaseEvent(QMouseEvent *e) override {
        if (e->button() != Qt::LeftButton || original.index < 0)
            return;
        if (draft.index == original.index && draft.items != original.items) {
            const auto moved = draft;
            draft = original;
            remember();
            draft = moved;
        }
        original = {};
    }
    void paintEvent(QPaintEvent *) override {
        const auto &t = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto r = picture();
        p.setPen(QPen(t.line, 1));
        p.setBrush(mixed(t.plate, t.ink, .035));
        p.drawRoundedRect(r, 10, 10);
        p.setPen(QPen(faded(t.ink, .10), 1));
        for (int i = 1; i < 10; ++i) {
            p.drawLine(at({i / 10., 0}), at({i / 10., 1}));
            p.drawLine(at({0, i / 10.}), at({1, i / 10.}));
        }
        if (draft.items.isEmpty()) {
            p.setFont(type(13, 500));
            p.setPen(t.soft);
            p.drawText(r, Qt::AlignCenter, QString("%1 × %2").arg(sizePoints.width()).arg(sizePoints.height()));
        }
        for (int pass = 0; pass < 2; ++pass)
            for (int i = 0; i < draft.items.size(); ++i) {
                const bool selected = i == draft.index;
                if (selected != bool(pass))
                    continue;
                const auto &g = draft.items.at(i);
                const auto a = at(g.first), b = at(g.last);
                const QColor accent = t.dark ? QColor(104, 180, 255) : QColor(10, 93, 197);
                const auto ink = selected ? accent : t.ink;
                p.setPen(QPen(ink, selected ? 2 : 1.5));
                p.setBrush(faded(ink, .09));
                QPointF pos = a;
                QString key = g.keys.first();
                if (g.kind == "stick") {
                    const auto circle = ring(g);
                    p.drawEllipse(circle);
                    key = g.keys.join("");
                    if (key.size() > 5)
                        key = "摇杆";
                } else if (g.kind == "swipe" || g.kind == "look") {
                    pos = (a + b) / 2;
                    if (g.kind == "look")
                        p.drawRoundedRect(QRectF(a, b), 6, 6);
                    else
                        p.drawLine(a, b);
                    p.setBrush(t.plate);
                    p.drawEllipse(a, 5, 5);
                    if (g.kind == "look")
                        p.drawEllipse(b, 5, 5);
                    else {
                        QLineF arrow(b, a);
                        arrow.setLength(12);
                        arrow.setAngle(arrow.angle() + 28);
                        const auto wing = arrow.p2();
                        arrow.setAngle(arrow.angle() - 56);
                        p.setBrush(ink);
                        p.drawPolygon(QPolygonF{wing, b, arrow.p2()});
                    }
                }
                const bool compact = r.width() < 270;
                if (compact && key == "Space")
                    key = "空格";
                if (compact && g.kind == "stick")
                    key = "+";
                p.setFont(type(compact ? 11 : 12, 600));
                const int diameter = compact ? 20 : 30;
                const auto w = std::max(diameter, p.fontMetrics().horizontalAdvance(key) + (compact ? 6 : 14));
                QRectF badge(0, 0, w, diameter);
                badge.moveCenter(pos);
                badge.moveLeft(std::clamp(badge.left(), 1., width() - w - 1.));
                p.setBrush(selected ? accent : mixed(t.base, t.ink, .05));
                p.drawRoundedRect(badge, diameter / 2, diameter / 2);
                p.setPen(selected ? t.base : t.ink);
                p.drawText(badge, Qt::AlignCenter, key);
            }
    }

  private:
    QSize sizePoints;
    QTimer poll;
    QStringList held;
    int modifier = 0;
    enum Handle { Move, Start, End } handle = Move;
    KeyDraft original;
    QPointF anchor;
    QRectF ring(const Gesture &g) const {
        const double radius = g.value * std::min(picture().width(), picture().height());
        const auto center = at(g.first);
        return {center.x() - radius, center.y() - radius, 2 * radius, 2 * radius};
    }
};

class Editor final : public QWidget {
  public:
    bool landscape() const { return canvas->landscape(); }

    Editor(const Library &library, const Entry &app, std::shared_ptr<KeyDraft> pending)
        : lib(library), id(app.id), canvas(new Canvas(pictureSize(lib, app))), pending(std::move(pending)) {
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(16, 14, 16, 14);
        layout->setSpacing(10);
        auto *top = new QHBoxLayout;
        layout->addLayout(top);
        auto *open = new Button("方案", Button::Plate, "folder");
        top->addWidget(open);
        name->setObjectName("value");
        name->setMaxLength(40);
        name->setAccessibleName("方案名称");
        name->setPlaceholderText("方案名称");
        name->setFixedHeight(38);
        top->addWidget(name, 1);
        auto *example = new Button("打开示例");
        top->addWidget(example);
        top->addWidget(stop);
        top->addWidget(save);
        connect(open, &Button::clicked, this, [this, open] { menu(open, false); });
        connect(example, &Button::clicked, this, [this, example] { menu(example, true); });
        connect(save, &Button::clicked, this, [this] { activate(true); });
        connect(stop, &Button::clicked, this, [this] { activate(false); });
        connect(name, &QLineEdit::textEdited, this, [this](const QString &s) {
            canvas->draft.name = s;
            keepDraft();
        });

        auto *line = new QHBoxLayout;
        line->setSpacing(16);
        layout->addLayout(line, 1);
        line->addWidget(canvas, 1);
        auto *tools = new QVBoxLayout;
        tools->setSpacing(8);
        line->addLayout(tools);
        auto *actions = new QGridLayout;
        actions->setSpacing(8);
        tools->addLayout(actions);
        for (int i = 0; i < kinds.size(); ++i) {
            const auto &kind = kinds[i];
            auto *add = new Button(kind.second, Button::Plate, "plus");
            add->setFixedWidth(112);
            actions->addWidget(add, i / 2, i % 2);
            connect(add, &Button::clicked, this, [this, key = kind.first] { canvas->add(key); });
        }
        undo->setFixedWidth(112);
        remove->setFixedWidth(112);
        mouseKeys->setFixedWidth(112);
        actions->addWidget(mouseKeys, 2, 1);
        connect(mouseKeys, &Button::clicked, this, [this] {
            QMenu menu(this);
            for (const QString key : {"MouseLeft", "MouseRight", "MouseMiddle", "MouseX1", "MouseX2"})
                menu.addAction(key, this, [this, key] {
                    canvas->select(canvas->draft.index, canvas->lastSlot);
                    canvas->bind(key);
                });
            menu.exec(mouseKeys->mapToGlobal(QPoint(0, mouseKeys->height())));
        });
        mouseKeys->setToolTip("鼠标左键只在锁定视角时生效");
        actions->addWidget(undo, 3, 0);
        actions->addWidget(remove, 3, 1);
        connect(undo, &Button::clicked, canvas, &Canvas::undo);
        connect(remove, &Button::clicked, canvas, &Canvas::remove);
        tools->addSpacing(4);
        auto *which = new QHBoxLayout;
        tools->addLayout(which);
        for (int step : {-1, 1}) {
            auto *arrow = new Button({}, Button::Ghost, step < 0 ? "back" : "next");
            arrow->setAccessibleName(step < 0 ? "上一个手势" : "下一个手势");
            connect(arrow, &Button::clicked, this, [this, step] {
                const int n = int(canvas->draft.items.size());
                if (n)
                    canvas->select((canvas->draft.index + step + n) % n, 0);
            });
            which->addWidget(arrow);
            arrows << arrow;
            if (step < 0) {
                selected->setAlignment(Qt::AlignCenter);
                which->addWidget(selected, 1);
            }
        }
        auto *grid = new QGridLayout;
        grid->setSpacing(8);
        tools->addLayout(grid);
        for (int i = 0; i < 4; ++i) {
            auto *button = new Button({}, Button::Plate);
            button->setFixedWidth(112);
            connect(button, &Button::clicked, this, [this, i] { canvas->select(canvas->draft.index, i); });
            keys << button;
            grid->addWidget(button, i / 2, i % 2);
        }
        mode->setAccessibleName("视角控制");
        mode->setFixedWidth(112);
        grid->addWidget(mode, 0, 1);
        mode->changed = [this](const QString &value) {
            canvas->remember();
            auto &g = canvas->draft.items[canvas->draft.index];
            g.toggle = value == "toggle";
            g.explicitToggle = true;
            canvas->refresh();
        };
        auto *adjust = new QHBoxLayout;
        tools->addLayout(adjust);
        adjust->addWidget(unit, 1);
        number->setObjectName("value");
        number->setFixedSize(94, 36);
        number->setAlignment(Qt::AlignRight);
        adjust->addWidget(number);
        connect(number, &QLineEdit::editingFinished, this, [this] {
            const auto index = canvas->draft.index;
            if (index < 0 || !number->isModified())
                return;
            number->setModified(false);
            auto next = canvas->draft.items;
            auto &g = next[index];
            g.value = number->text().toDouble() / (g.kind == "stick" ? 100 : 1);
            if (g.kind != "stick")
                g.explicitValue = true;
            if (const auto why = problem(next); !why.isEmpty()) {
                canvas->refresh();
                return warn(why);
            }
            canvas->remember();
            canvas->draft.items = next;
            canvas->refresh();
        });
        tools->addStretch();
        layout->insertWidget(1, hint);
        hint->setAccessibleName("编辑提示");
        canvas->changed = [this](const QString &message) {
            keepDraft();
            updateTools(message);
        };
        canvas->warning = [this](const QString &message) { warn(message); };
        auto *footer = new QHBoxLayout;
        layout->addLayout(footer);
        if (lib.runnerKnows("--key-map-folder")) {
            auto *help = words("画面内编辑", 13, 400, "soft");
            help->setToolTip("打开应用后按 F2，直接在画面上摆放按键。");
            help->setAccessibleDescription(help->toolTip());
            canvas->setToolTip(help->toolTip());
            footer->addWidget(help);
        }
        footer->addStretch();
        footer->addWidget(words(hints->accessibleName(), 13));
        footer->addWidget(hints);
        connect(hints, &Toggle::clicked, this, [this](bool on) {
            try {
                setSelection("hints", on);
            } catch (const std::exception &e) {
                hints->setChecked(!on);
                warn(QString::fromUtf8(e.what()));
            }
        });
        reload(true);
    }

  private:
    Library lib;
    QString id;
    Canvas *canvas;
    QLineEdit *name = new QLineEdit, *number = new QLineEdit;
    QLabel *selected = words({}, 14, 600), *unit = words({}, 13, 400, "soft"), *hint = words({}, 13, 400, "soft");
    Button *save = new Button("保存并启用", Button::Primary), *stop = new Button("停用");
    Button *undo = new Button("撤销"), *remove = new Button("删除", Button::Danger, "trash");
    QList<Button *> arrows, keys;
    Button *mouseKeys = new Button("鼠标键");
    Segments *mode = new Segments({{"hold", "按住"}, {"toggle", "切换"}}, "hold");
    Toggle *hints = new Toggle("游戏里显示键名", true);
    std::shared_ptr<KeyDraft> pending;
    KeyDraft baseline;
    QString loaded;
    Scheme source;

    void keepDraft() {
        const auto &draft = canvas->draft;
        *pending = draft.name == baseline.name && draft.items == baseline.items ? KeyDraft{} : draft;
    }
    bool event(QEvent *event) override {
        if (event->type() == QEvent::WindowActivate && isVisible() && !QApplication::activeModalWidget())
            reload(false);
        return QWidget::event(event);
    }
    void reload(bool initial) {
        const auto folder = lib.keyMapFolder(id);
        const auto record = readRecord(folder + "/selection.json");
        hints->setChecked(record.value("hints").toBool(true));
        const QString title = record.value("name").toString();
        const auto path = lib.keyMapPath(id, title);
        stop->setEnabled(!path.isEmpty());
        KeyDraft disk{{}, -1, path.isEmpty() ? QString("我的方案") : title};
        QString error;
        if (!path.isEmpty()) {
            try {
                disk.items = readScheme(path);
                disk.index = 0;
            } catch (const std::exception &e) {
                error = "打不开方案。" + QString::fromUtf8(e.what());
            }
        }
        if (!initial && disk.name == baseline.name && disk.items == baseline.items && error.isEmpty())
            return;
        const bool edited = !pending->name.isNull() || !pending->items.isEmpty() || number->isModified();
        if (initial || !edited) {
            baseline = disk;
            loaded = edited || !error.isEmpty() ? QString() : path;
            source = disk.items;
            canvas->history.clear();
            canvas->draft = edited ? *pending : disk;
            canvas->select(canvas->draft.index, -1);
        }
        if (!error.isEmpty())
            warn(error);
        else if (edited)
            warn("已保留未保存的改动。可从“方案”打开磁盘上的版本。");
    }
    void setSelection(const QString &field, const QJsonValue &value) {
        const auto folder = lib.keyMapFolder(id);
        const auto path = folder + "/selection.json";
        requirePlainPath(QFileInfo(folder).absolutePath());
        requirePlainPath(folder);
        requirePlainPath(path);
        if (!QDir().mkpath(folder))
            throw std::runtime_error("无法创建方案文件夹。");
        auto record = readObject(path);
        record[field] = value;
        saveObject(path, record);
        hints->setChecked(record.value("hints").toBool(true));
        stop->setEnabled(!lib.keyMapPath(id, record.value("name").toString()).isEmpty());
    }

    void warn(const QString &message) {
        hint->setStyleSheet("color:" + theme().danger.name());
        hint->setText(message);
    }
    void updateTools(QString message) {
        const auto &draft = canvas->draft;
        const bool has = draft.index >= 0;
        if (name->text() != draft.name)
            name->setText(draft.name);
        undo->setEnabled(!canvas->history.isEmpty());
        remove->setEnabled(has);
        mouseKeys->setEnabled(has);
        save->setEnabled(!draft.items.isEmpty());
        for (auto *b : arrows)
            b->setEnabled(draft.items.size() > 1 || (!has && !draft.items.isEmpty()));
        const auto g = has ? draft.items.at(draft.index) : Gesture{};
        QString title;
        for (const auto &kind : kinds)
            if (g.kind == kind.first)
                title = kind.second;
        selected->setText(has ? QString("%1  %2 / %3").arg(title).arg(draft.index + 1).arg(draft.items.size()) : "选择手势");
        const bool stick = g.kind == "stick";
        mode->setVisible(g.kind == "look");
        mode->choose(g.toggle ? "toggle" : "hold", false);
        for (int i = 0; i < keys.size(); ++i) {
            auto *button = keys[i];
            button->setVisible(i < g.keys.size());
            const auto prefix = stick ? directions[i] + "  " : QString();
            button->setText(prefix + g.keys.value(i));
            const bool shortKey = QFontMetrics(type(14, 600)).horizontalAdvance(button->text()) < button->width() - 30;
            button->setGlyph(canvas->direction == i && shortKey ? "check" : QString());
            button->setAccessibleName("绑定" + prefix + g.keys.value(i));
            button->setToolTip("点按后，按键盘、鼠标或手柄键");
        }
        const bool parameter = has && g.kind != "tap";
        unit->setVisible(parameter);
        number->setVisible(parameter);
        if (parameter) {
            unit->setText(stick ? "半径（%）" : g.kind == "swipe" ? "时长（毫秒）" : "灵敏度");
            number->setAccessibleName(unit->text());
            number->setText(QString::number(g.value * (stick ? 100 : 1), 'g', 10));
        }
        if (message.isEmpty()) {
            if (canvas->direction >= 0)
                message = (stick ? "向" + directions[canvas->direction] + "移动，" : QString()) + "请按键盘、手柄或画布上的鼠标键。";
            else if (!has)
                message = draft.items.isEmpty() ? "在右边添加手势，或打开示例试一试。" : "点选画面上的手势，再按键盘、鼠标或手柄键。";
            else
                message = "点选画面上的手势或右边的按键，就能重新绑定。";
            if (g.kind == "swipe")
                message += "拖动两端改变滑动方向，拖中间移动整条线。";
            else if (g.kind == "look")
                message += g.toggle ? "按一下锁住视角，再按一下放开。" : "按住绑定键，移动鼠标转视角。";
            else if (g.kind == "drag")
                message += "按住并移动鼠标，松开时抬指。";
            else if (g.kind == "tap" && canvas->direction >= 0)
                message += "也可以滚动一格。";
            else if (has)
                message += "拖动圆点调整位置。";
        }
        hint->setStyleSheet({});
        hint->setText(message);
    }
    void load(const QString &path, const QString &title) {
        try {
            const auto scheme = readScheme(path);
            canvas->remember();
            loaded = path;
            source = scheme;
            canvas->draft = {scheme, 0, title.left(40)};
            canvas->select(0, -1);
        } catch (const std::exception &e) {
            warn("打不开方案。" + QString::fromUtf8(e.what()));
        }
    }
    void menu(Button *source, bool examples) {
        QMenu menu(this);
        if (examples) {
            menu.addAction("动作游戏", this, [this] { load(":/keys/action.json", "动作游戏"); });
            menu.addAction("休闲游戏", this, [this] { load(":/keys/casual.json", "休闲游戏"); });
        } else {
            menu.addAction("新建方案", this, [this] {
                canvas->remember();
                canvas->draft = {{}, -1, "我的方案"};
                loaded.clear();
                canvas->select(-1, -1);
            });
            menu.addAction("导入 JSON…", this, [this] {
                const auto path = QFileDialog::getOpenFileName(this, "导入键位方案", {}, "键位方案 (*.json)");
                if (!path.isEmpty())
                    load(path, QFileInfo(path).completeBaseName());
            });
            menu.addAction("导出 JSON…", this, [this] {
                const auto path = QFileDialog::getSaveFileName(this, "导出键位方案", "键位方案.json", "键位方案 (*.json)");
                if (!path.isEmpty()) {
                    try {
                        writeScheme(path, canvas->draft.items);
                        canvas->refresh("已导出方案。");
                    } catch (const std::exception &e) {
                        warn(QString::fromUtf8(e.what()));
                    }
                }
            })->setEnabled(!canvas->draft.items.isEmpty());
            menu.addSeparator();
            const auto active = lib.activeKeyMap(id);
            const QDir folder(lib.keyMapFolder(id));
            for (const auto &file : folder.entryInfoList({"map-*.json"}, QDir::Files | QDir::NoSymLinks)) {
                const auto title = file.completeBaseName().mid(4);
                auto *action = menu.addAction(QString(title).replace("&", "&&"), this,
                                              [this, file, title] { load(file.absoluteFilePath(), title); });
                if (title == active)
                    action->setIcon(glyphIcon("check", theme().good));
            }
        }
        menu.exec(source->mapToGlobal(QPoint(0, source->height())));
    }
    void activate(bool enable) {
        const auto title = enable ? name->text().trimmed() : QString();
        const auto path = lib.keyMapPath(id, title);
        const auto folder = lib.keyMapFolder(id);
        try {
            requirePlainPath(QFileInfo(folder).absolutePath());
            requirePlainPath(folder);
            if (enable) {
                if (path.isEmpty())
                    return warn("请填写方案名称，不要使用文件名里不能用的符号。");
                if (!QDir().mkpath(folder))
                    return warn("无法创建方案文件夹。");
                requirePlainPath(path);
                bool replace = QFileInfo::exists(path);
                if (replace && loaded == path) {
                    try {
                        replace = readScheme(path) != source;
                    } catch (const std::exception &) {
                        // A damaged or unreadable replacement also needs confirmation.
                    }
                }
                if (replace) {
                    Dialog ask(this, "替换同名方案？");
                    ask.say("保存后会替换“" + title + "”。想保留原来的方案，请换一个名称。");
                    ask.setDefault(ask.addButton("取消", Button::Plate, QDialog::Rejected));
                    ask.addButton("替换", Button::Danger, QDialog::Accepted);
                    if (ask.exec() != QDialog::Accepted)
                        return;
                }
                writeScheme(path, canvas->draft.items);
                loaded = path;
                source = canvas->draft.items;
                canvas->draft.name = title;
            }
            setSelection("name", title);
            if (enable)
                baseline = canvas->draft;
            canvas->select(canvas->draft.index, -1);
            canvas->refresh(enable ? "已保存并启用，下次打开应用时生效。" : "已停用，保存的方案还在。");
        } catch (const std::exception &e) {
            warn(QString::fromUtf8(e.what()));
        }
    }
};
} // namespace

Page *Studio::keyMapPage(const Entry &entry) {
    auto page = std::make_unique<Page>();
    auto &pending = keyDrafts[entry.id];
    if (!pending)
        pending = std::make_shared<KeyDraft>();
    auto *editor = new Editor(lib, entry, pending);
    page->put(editor);
    if (editor->landscape())
        page->group()->setFixedHeight(490);
    page->note("仅限当前应用。未保存的改动会保留到退出 Studio。");
    if (editor->landscape())
        page->flow->addStretch();
    else
        page->flow->setStretch(0, 1);
    return page.release();
}
