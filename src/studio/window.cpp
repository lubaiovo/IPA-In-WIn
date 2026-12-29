#include "window.h"
#include "hero.h"
#include "job_bar.h"
#include "pages.h"
#include "shelf.h"
#include <QtConcurrent>
#include <QtWidgets>
#include <cmath>
#include <utility>
#ifdef Q_OS_WIN
#include <dwmapi.h>
#include <windowsx.h>
#pragma comment(lib, "dwmapi.lib")
#endif

namespace {
constexpr int barHeight = 64, margin = 40;

QString foldedSearchText(const QString &text) {
    // Archive filenames and query input may use different Unicode compositions.
    return text.normalized(QString::NormalizationForm_C).toCaseFolded().normalized(QString::NormalizationForm_C);
}

QString visibleImportFailures(const QStringList &issues, const QStringList &inputs, const QString &workspace) {
    QString details = issues.join("\n\n");
    const auto hide = [&](const QString &path, const QString &label) {
        if (path.isEmpty() || QDir(path).isRoot())
            return;
        details.replace(QDir::toNativeSeparators(path), label, Qt::CaseInsensitive);
        details.replace(QDir::fromNativeSeparators(path), label, Qt::CaseInsensitive);
    };
    // Keep the name needed to retry, but don't copy the user's folders into the dialog.
    for (const auto &input : inputs) {
        const QFileInfo file(input);
        hide(file.absoluteFilePath(), file.fileName());
    }
    hide(workspace, "应用库目录");
    for (const auto &input : inputs)
        hide(QFileInfo(input).absolutePath(), "来源目录");
    return details;
}

void showImportFailures(QWidget *owner, const QString &title, const QStringList &issues,
                        const QStringList &inputs, const QString &workspace) {
    Dialog dialog(owner, title, 560);
    dialog.say(QString("有 %1 条安装失败信息。").arg(issues.size()));
    const QString text = visibleImportFailures(issues, inputs, workspace);
    auto *details = new QPlainTextEdit(text);
    details->setObjectName("importFailureDetails");
    details->setAccessibleName("安装失败详情");
    details->setReadOnly(true);
    const auto *screen = owner->screen();
    details->setFixedHeight(screen ? std::clamp(screen->availableGeometry().height() / 3, 120, 270) : 220);
    dialog.body->addWidget(details);
    auto *copy = dialog.addButton("复制全部", Button::Plate, -1);
    QObject::connect(copy, &QAbstractButton::clicked, &dialog, [details, copy] {
        QApplication::clipboard()->setText(details->toPlainText());
        copy->setText("已复制");
    });
    dialog.setDefault(dialog.addButton("知道了", Button::Primary, QDialog::Accepted));
    dialog.exec();
}
QString openedText(const QString &iso) {
    const auto when = QDateTime::fromString(iso, Qt::ISODate);
    if (!when.isValid())
        return {};
    const qint64 days = when.date().daysTo(QDate::currentDate());
    const QString time = when.time().toString("HH:mm");
    return days == 0   ? "今天 " + time + " 打开过"
           : days == 1 ? "昨天 " + time + " 打开过"
                       : when.date().toString(when.date().year() == QDate::currentDate().year() ? "M月d日" : "yyyy年M月d日") +
                             " 打开过";
}

QStringList searchWords(const QString &sought) {
    return foldedSearchText(sought.simplified()).split(u' ', Qt::SkipEmptyParts);
}

bool matches(const Entry &e, const QStringList &words) {
    if (words.isEmpty())
        return true;
    const auto fields = foldedSearchText(e.title + u' ' + e.id + u' ' + QFileInfo(e.path).fileName() + u' ' + QFileInfo(e.source).fileName());
    return std::all_of(words.cbegin(), words.cend(), [&](const auto &word) { return fields.contains(word); });
}
// The path of the application that was opened last and is still there.
QString lastOpened(const QVector<Entry> &entries, const QJsonObject &state) {
    for (const auto &id : state.value("recent").toArray())
        for (const auto &e : entries)
            if (e.key() == id.toString())
                return e.path;
    return {};
}

class WindowButton final : public QAbstractButton {
  public:
    enum Kind { Minimize, Maximize, Close } kind;
    explicit WindowButton(Kind k, QWidget *window) : kind(k) {
        setFixedSize(46, 34);
        setAttribute(Qt::WA_Hover);
        setFocusPolicy(Qt::NoFocus);
        setAccessibleName(k == Minimize ? "最小化" : k == Maximize ? "最大化" : "关闭");
        connect(this, &QAbstractButton::clicked, window, [window, k] {
            if (k == Minimize)
                window->showMinimized();
            else if (k == Close)
                window->close();
            else
                window->isMaximized() ? window->showNormal() : window->showMaximized();
        });
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = theme();
        QPainter p(this);
        if (underMouse())
            p.fillRect(rect(), kind == Close ? QColor(224, 54, 48) : t.plateHover);
        const QColor ink = underMouse() && kind == Close ? QColor(Qt::white) : t.ink;
        p.setPen(QPen(ink, 1));
        const QPoint c = rect().center();
        if (kind == Minimize)
            p.drawLine(c.x() - 5, c.y(), c.x() + 5, c.y());
        else if (kind == Maximize) {
            if (window()->isMaximized()) {
                p.drawRect(c.x() - 5, c.y() - 3, 8, 8);
                p.drawPolyline(QPolygon{{c.x() - 2, c.y() - 4}, {c.x() - 2, c.y() - 6}, {c.x() + 6, c.y() - 6}, {c.x() + 6, c.y() + 2}, {c.x() + 4, c.y() + 2}});
            } else
                p.drawRect(c.x() - 5, c.y() - 5, 10, 10);
        } else {
            p.setRenderHint(QPainter::Antialiasing);
            p.setPen(QPen(ink, 1.2));
            p.drawLine(QPointF(c.x() - 4.5, c.y() - 4.5), QPointF(c.x() + 5.5, c.y() + 5.5));
            p.drawLine(QPointF(c.x() + 5.5, c.y() - 4.5), QPointF(c.x() - 4.5, c.y() + 5.5));
        }
    }
};

class Veil final : public QWidget {
  public:
    using QWidget::QWidget;

  protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.fillRect(rect(), faded(t.base, .88));
        QPen pen(t.soft, 2, Qt::CustomDashLine, Qt::RoundCap);
        pen.setDashPattern({4, 5});
        p.setPen(pen);
        p.drawRoundedRect(QRectF(rect()).adjusted(24, 24, -24, -24), 26, 26);
        const QPointF c = QRectF(rect()).center();
        drawGlyph(p, "import", {c.x() - 28, c.y() - 70, 56, 56}, t.ink);
        p.setFont(type(24, 600));
        p.setPen(t.ink);
        p.drawText(QRectF(0, c.y() + 6, width(), 40), Qt::AlignCenter, "松开，安装到应用库");
    }
};
} // namespace

// The light in the room comes from the artwork of the selected application.
class Backdrop final : public QWidget {
  public:
    explicit Backdrop(QWidget *parent) : QWidget(parent) {
        setAttribute(Qt::WA_OpaquePaintEvent);
        fade = new QVariantAnimation(this);
        fade->setStartValue(0.);
        fade->setEndValue(1.);
        fade->setDuration(motion(420));
        fade->setEasingCurve(QEasingCurve::InOutQuad);
        connect(fade, &QVariantAnimation::valueChanged, this, [this] { update(); });
        connect(fade, &QVariantAnimation::finished, this, [this] { before = {}; });
        noise = QImage(128, 128, QImage::Format_ARGB32_Premultiplied);
        QRandomGenerator random(7);
        for (int y = 0; y < 128; ++y)
            for (int x = 0; x < 128; ++x) {
                const int a = random.bounded(4);
                noise.setPixel(x, y, random.bounded(2) ? qRgba(a, a, a, a) : qRgba(0, 0, 0, a));
            }
    }
    void setArtwork(std::shared_ptr<Artwork> next) {
        if (next == art)
            return;
        if (isVisible() && fade->duration() > 0)
            before = now;
        art = std::move(next);
        now = {};
        fade->stop();
        if (!before.isNull())
            fade->start();
        update();
    }
    void retheme() {
        now = before = {};
        fade->stop();
        update();
    }

    void draw(QPainter &p) {
        if (now.size() != (size() + QSize(1, 1)) / 2)
            now = compose();
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        const bool running = fade->state() == QVariantAnimation::Running && !before.isNull();
        if (running) {
            p.drawPixmap(rect(), before);
            p.setOpacity(fade->currentValue().toDouble());
        }
        p.drawPixmap(rect(), now);
        p.setOpacity(1);
        p.drawTiledPixmap(rect(), grain());
        if (!window()->isMaximized()) {
            p.setPen(theme().line);
            p.drawRect(rect().adjusted(0, 0, -1, -1));
        }
    }

  protected:
    void paintEvent(QPaintEvent *e) override {
        QPainter p(this);
        p.setClipRegion(e->region());
        draw(p);
    }

  private:
    std::shared_ptr<Artwork> art;
    QPixmap now, before, grainCache;
    QImage noise;
    QVariantAnimation *fade;
    const QPixmap &grain() {
        if (grainCache.isNull())
            grainCache = QPixmap::fromImage(noise);
        return grainCache;
    }
    QPixmap compose() const {
        const auto &t = theme();
        QPixmap pm((size() + QSize(1, 1)) / 2);
        pm.fill(t.base);
        QPainter p(&pm);
        const QRectF all(pm.rect());
        if (art) {
            p.setRenderHint(QPainter::SmoothPixmapTransform);
            p.drawImage(all, art->ambient());
            QLinearGradient tint(0, 0, all.width() * .25, all.height());
            tint.setColorAt(0, faded(t.base, t.dark ? .52 : .62));
            tint.setColorAt(.45, faded(t.base, t.dark ? .74 : .78));
            tint.setColorAt(1, faded(t.base, t.dark ? .93 : .94));
            p.fillRect(all, tint);
        } else {
            QRadialGradient glow(all.width() * .5, all.height() * .55, all.width() * .6);
            glow.setColorAt(0, faded(QColor(58, 134, 255), t.dark ? .3 : .2));
            glow.setColorAt(1, Qt::transparent);
            p.fillRect(all, glow);
        }
        return pm;
    }
};

// One page gives way to another. Both are pictures, painted over the page that is already open and usable below, so
// nothing has to be laid out while they move.
class Curtain final : public QWidget {
  public:
    Curtain(Backdrop *room, const QRect &area, Turn how, QPixmap before, QPixmap after)
        : QWidget(room), room(room), how(how), before(std::move(before)), after(std::move(after)) {
        setAttribute(Qt::WA_TransparentForMouseEvents);
        if (!this->after.isNull())
            setAttribute(Qt::WA_OpaquePaintEvent);
        setGeometry(area);
        const bool deeper = how == Turn::Push || how == Turn::Pop;
        curve = QEasingCurve(QEasingCurve::BezierSpline); // starts fast and settles softly, like pages of iOS
        curve.addCubicBezierSegment({.3, .72}, {.1, 1}, {1, 1});
        // The animation keeps the time; the timer paints more often than its 60 times a second.
        time = new QVariantAnimation(this);
        time->setStartValue(0.);
        time->setEndValue(1.);
        time->setDuration(motion(deeper ? 420 : 300));
        connect(time, &QVariantAnimation::finished, this, [this] {
            hide();
            deleteLater();
        });
        auto *frames = new QTimer(this);
        frames->setTimerType(Qt::PreciseTimer);
        connect(frames, &QTimer::timeout, this, [this] { update(); });
        frames->start(7);
        clock.start();
        time->start();
        show();
        raise();
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        const double x = curve.valueForProgress(std::min(1., clock.elapsed() / double(std::max(1, time->duration()))));
        if (after.isNull()) { // the former look of the window, over the new one
            p.setOpacity(1 - x);
            p.drawPixmap(0, 0, before);
            return;
        }
        p.save();
        p.translate(-pos());
        room->draw(p);
        p.restore();
        const double w = width(), h = height();
        const auto draw = [&](const QPixmap &page, double dx, double dy, double opacity) {
            p.setOpacity(std::clamp(opacity, 0., 1.));
            p.drawPixmap(QPointF(dx, dy), page);
        };
        if (how == Turn::Push || how == Turn::Pop) {
            const bool push = how == Turn::Push;
            const double edge = w * (push ? 1 - x : x), out = push ? x : 1 - x; // of the upper page
            p.setClipRect(QRectF(0, 0, edge, h));
            draw(push ? before : after, -w * .28 * out, 0, 1 - out);
            p.setClipping(false);
            draw(push ? after : before, edge, 0, 1 - .5 * (1 - out));
            return;
        }
        const double away = how == Turn::Fade ? 0 : how == Turn::Left || how == Turn::Right ? 90 : 44;
        const double sign = how == Turn::Right || how == Turn::Down ? -1 : 1;
        const bool across = how == Turn::Left || how == Turn::Right;
        const double leaves = -sign * away * x, enters = sign * away * (1 - x);
        draw(before, across ? leaves : 0, across ? 0 : leaves, 1 - x * 1.7);
        draw(after, across ? enters : 0, across ? 0 : enters, x * 1.3 - .3);
    }

  private:
    Backdrop *room;
    Turn how;
    QPixmap before, after;
    QEasingCurve curve;
    QVariantAnimation *time;
    QElapsedTimer clock;
};

class EmptyView final : public QWidget {
  public:
    Button *action;
    explicit EmptyView(QWidget *parent = nullptr) : QWidget(parent) {
        action = new Button({}, Button::Primary, {}, this);
    }
    // Without a name for the button there is none.
    void say(const QString &g, const QString &h, const QString &d, const QString &button = {}, const QString &sign = {}) {
        glyph = g;
        heading = h;
        detail = d;
        setAccessibleName(heading);
        setAccessibleDescription(detail);
        action->setText(button);
        action->setGlyph(sign);
        action->adjustSize();
        action->setVisible(!button.isEmpty());
        place();
        update();
    }

  protected:
    void resizeEvent(QResizeEvent *) override { place(); }
    void paintEvent(QPaintEvent *) override {
        const auto &t = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const double cx = width() / 2., cy = height() / 2.;
        const QRectF plate(cx - 44, cy - 108, 88, 88);
        p.fillPath(squircle(plate), t.plate);
        drawGlyph(p, glyph, plate.adjusted(27, 27, -27, -27), t.soft);
        p.setFont(type(20, 600));
        p.setPen(t.ink);
        p.drawText(QRectF(0, cy - 4, width(), 30), Qt::AlignCenter,
                   QFontMetricsF(p.font()).elidedText(heading, Qt::ElideRight, width() - 40));
        p.setFont(type(14));
        p.setPen(t.soft);
        p.drawText(QRectF(0, cy + 30, width(), 24), Qt::AlignCenter, detail);
    }

  private:
    QString glyph, heading, detail;
    void place() { action->move((width() - action->width()) / 2, height() / 2 + 72); }
};

Studio::Studio(Library library) : lib(std::move(library)) {
    try {
        state = lib.settled(readObject(lib.statePath()));
    } catch (const std::exception &) {
        damagedState = true; // persist rechecks the file before allowing a replacement
    }
    setWindowFlag(Qt::FramelessWindowHint);
    setWindowTitle("IPA Studio");
    QPixmap mark(128, 128);
    mark.fill(Qt::transparent);
    {
        QPainter p(&mark);
        drawBrand(p, {4, 4, 120, 120});
    }
    setWindowIcon(mark);
    setMinimumSize(880, 560);
    resize(1180, 800);
    if (QGuiApplication::platformName() == "windows") { // a small notebook has less room than that
        const QRect room = screen()->availableGeometry();
        resize(size().boundedTo({room.width() * 23 / 25, room.height() * 23 / 25}).expandedTo(minimumSize()));
        move(room.center() - rect().center());
    }
    setAcceptDrops(true);
    applyTheme(state.value("appearance").toString());
    compact = state.value("listView").toBool();

    backdrop = new Backdrop(this);
    setCentralWidget(backdrop);
    auto *shell = new QVBoxLayout(backdrop);
    shell->setContentsMargins(0, 0, 0, 0);
    shell->setSpacing(0);

    bar = new QWidget;
    bar->setFixedHeight(barHeight);
    auto *top = new QHBoxLayout(bar);
    top->setContentsMargins(margin, 0, 0, 0);
    top->setSpacing(6);
    auto *logo = new QLabel;
    logo->setPixmap(mark.scaled(56, 56, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    logo->setScaledContents(true);
    logo->setFixedSize(28, 28);
    top->addWidget(logo);
    top->addSpacing(18);
    for (const auto &nav : {std::pair{"library", "应用库"}, std::pair{"favorites", "收藏"}, std::pair{"recent", "最近打开"}}) {
        auto *b = new Button(nav.second, Button::Tab);
        b->setProperty("section", nav.first);
        connect(b, &QAbstractButton::clicked, this, [this, id = QString(nav.first)] { chooseSection(id); });
        navigation << b;
        top->addWidget(b);
    }
    top->addStretch();
    search = new QLineEdit;
    search->setObjectName("search");
    search->setAccessibleName("搜索应用");
    search->setPlaceholderText("搜索");
    search->setClearButtonEnabled(true);
    search->setFixedSize(208, 38);
    search->addAction(QIcon(), QLineEdit::LeadingPosition);
    top->addWidget(search);
    top->addSpacing(4);
    importButton = new Button("导入", Button::Plate, "plus");
    importButton->setToolTip("导入 IPA 文件（Ctrl+O），也可以直接拖进窗口");
    top->addWidget(importButton);
    settingsButton = new Button({}, Button::Ghost, "settings");
    settingsButton->setToolTip("设置（Ctrl+逗号）");
    settingsButton->setAccessibleName("设置");
    top->addWidget(settingsButton);
    top->addSpacing(14);
    auto *controls = new QHBoxLayout;
    controls->setSpacing(0);
    for (auto kind : {WindowButton::Minimize, WindowButton::Maximize, WindowButton::Close})
        controls->addWidget(new WindowButton(kind, this), 0, Qt::AlignTop);
    top->addLayout(controls);
    shell->addWidget(bar);

    pages = new QStackedWidget;
    shell->addWidget(pages, 1);
    auto *home = new QWidget;
    auto *layout = new QVBoxLayout(home);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    hero = new Hero;
    hero->hide();
    hero->chooseDevice = [this] { openPage("app"); };
    layout->addWidget(hero);
    auto *line = new QHBoxLayout;
    line->setContentsMargins(margin, 10, margin, 12);
    count = new QLabel;
    count->setTextFormat(Qt::PlainText);
    line->addWidget(count);
    line->addStretch();
    views = new Segments({{"grid", "网格"}, {"list", "列表"}}, compact ? "list" : "grid", true);
    views->setToolTip("网格或列表");
    views->setAccessibleName("显示方式");
    line->addWidget(views);
    layout->addLayout(line);
    grid = new Shelf(entries, running);
    grid->artwork = [this](const Entry &e) { return artwork(e); };
    grid->setAccessibleName("应用列表");
    grid->viewport()->installEventFilter(this);
    grid->setContextMenuPolicy(Qt::CustomContextMenu);
    auto *shelf = new QHBoxLayout;
    shelf->setContentsMargins(14, 0, 14, 0);
    shelf->addWidget(grid);
    empty = new EmptyView;
    shelf->addWidget(empty);
    layout->addLayout(shelf, 1);
    preparationStatus = new QLabel;
    preparationStatus->setObjectName("preparationStatus");
    preparationStatus->setAlignment(Qt::AlignCenter);
    preparationStatus->setFont(type(13, 400));
    preparationStatus->setContentsMargins(0, 0, 0, 8);
    preparationStatus->hide();
    layout->addWidget(preparationStatus);
    pages->addWidget(home);
    installBar = new JobBar("安装应用");
    installBar->setObjectName("importBar");
    setupBar = new JobBar("系统文件");
    setupBar->setObjectName("setupBar");
    shell->addWidget(installBar);
    shell->addWidget(setupBar);

    veil = new Veil(this);
    veil->setAttribute(Qt::WA_TransparentForMouseEvents);
    veil->hide();
    toast = new Toast(this, pages);

    const auto choose = [this] {
        importPaths(QFileDialog::getOpenFileNames(this, "导入 IPA", {}, "iOS 应用 (*.ipa)"));
    };
    connect(importButton, &QAbstractButton::clicked, this, choose);
    // The empty library offers what comes first, see explainEmpty.
    connect(empty->action, &QAbstractButton::clicked, this, [this, choose] {
        systemFiles && systemFiles->state != SystemFiles::Ready && !setup.running() ? openPage("environment") : choose();
    });
    connect(settingsButton, &QAbstractButton::clicked, this,
            [this] { pages->currentIndex() && !pageName.startsWith("app") ? chooseSection(section) : settings(); });
    connect(search, &QLineEdit::textChanged, this, [this] {
        if (pages->currentIndex())
            chooseSection("library");
        else
            refresh();
    });
    connect(hero->open, &QAbstractButton::clicked, this, [this] { launch(); });
    connect(hero->favorite, &QAbstractButton::clicked, this, [this] { markFavorite(); });
    connect(hero->reveal, &QAbstractButton::clicked, this, [this] { revealApp(); });
    connect(hero->quit, &QAbstractButton::clicked, this, [this] { quitApp(); });
    connect(hero->more, &QAbstractButton::clicked, this,
            [this] { appMenu(hero->more->mapToGlobal(QPoint(0, hero->more->height() + 6))); });
    connect(installBar->action, &QAbstractButton::clicked, this, [this] {
        queuedImports.clear();
        if (installing)
            installing->watch->stop = true;
        renewInstall();
    });
    connect(setupBar->action, &QAbstractButton::clicked, this, [this] { openPage("environment"); });
    setup.changed = [this] { renewSetup(); };
    setup.finished = [this] { setupEnded(); };
    trial.finished = [this] { trialEnded(); };
    startupDelay.setInterval(4000);
    resumeDelay.setInterval(10000);
    for (auto *delay : {&startupDelay, &resumeDelay}) {
        delay->setSingleShot(true);
        delay->setTimerType(Qt::PreciseTimer);
        connect(delay, &QTimer::timeout, this, &Studio::startPreparation);
    }
    // Power notifications can be missed across sleep. Poll only while there's work.
    powerWatch.setInterval(2000);
    connect(&powerWatch, &QTimer::timeout, this, [this] {
        if (onBattery())
            pausePreparation();
        else
            startPreparation();
    });
    lookout.setInterval(500);
    connect(&lookout, &QTimer::timeout, this, [this] { lookAtRunning(); });
    installClock.setInterval(200);
    connect(&installClock, &QTimer::timeout, this, [this] { renewInstall(); });
    views->changed = [this](const QString &id) {
        const QPixmap before = picture(grid);
        compact = id == "list";
        state["listView"] = compact;
        persist();
        layoutGrid();
        grid->doItemsLayout();
        turn(Turn::Fade, before, grid);
    };
    connect(grid, &QListWidget::currentItemChanged, this, [this](QListWidgetItem *it, QListWidgetItem *) { present(it); });
    connect(grid, &QListWidget::itemActivated, this, [this] { launch(); });
    connect(grid, &QListWidget::customContextMenuRequested, this, [this](const QPoint &pt) { contextMenu(pt); });
    auto *find = new QShortcut(QKeySequence::Find, this);
    connect(find, &QShortcut::activated, search, [this] {
        search->setFocus();
        search->selectAll();
    });
    auto *open = new QShortcut(QKeySequence::Open, this);
    connect(open, &QShortcut::activated, this, choose);
    auto *again = new QShortcut(Qt::Key_F5, this);
    connect(again, &QShortcut::activated, this, [this] {
        load();
        if (systemFiles && !setup.running())
            lookAtSystemFiles();
    });
    auto *adjust = new QShortcut(QKeySequence("Ctrl+,"), this);
    connect(adjust, &QShortcut::activated, this, [this] { settings(); });
    // From the search on to its results without the mouse.
    connect(search, &QLineEdit::returnPressed, this, [this] {
        if (grid->count())
            grid->setFocus(Qt::ShortcutFocusReason);
    });
    connect(qGuiApp->styleHints(), &QStyleHints::colorSchemeChanged, this, [this] { retheme(); });
    retheme();
    chooseSection("library");
}

// Without what lies behind it.
QPixmap Studio::picture(QWidget *part) const {
    if (!isVisible() || !motion(1))
        return {};
    QPixmap image(part->size() * devicePixelRatioF());
    image.setDevicePixelRatio(devicePixelRatioF());
    image.fill(Qt::transparent);
    part->render(&image, QPoint(), QRegion(), QWidget::DrawChildren);
    return image;
}
void Studio::turn(Turn how, const QPixmap &before, QWidget *part) {
    delete curtain;
    if (how == Turn::None || before.isNull())
        return;
    QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest); // a page that was just made has its places now
    for (auto *a : part->findChildren<QVariantAnimation *>())
        if (a->state() == QVariantAnimation::Running)
            a->setCurrentTime(a->duration());
    curtain = new Curtain(backdrop, {part->mapTo(backdrop, QPoint()), part->size()}, how, before, picture(part));
}

void Studio::retheme() {
    const QPixmap before = isVisible() && motion(1) ? backdrop->grab() : QPixmap();
    applyTheme(state.value("appearance").toString());
    setStyleSheet(themeSheet());
    search->actions().first()->setIcon(glyphIcon("search", theme().soft));
    backdrop->retheme();
    present(grid->currentItem()); // the colors of its buttons
    for (auto *w : findChildren<QWidget *>())
        w->update(); // everything looks its colors up while painting, so an open page can stay as it is
    delete curtain;
    if (!before.isNull())
        curtain = new Curtain(backdrop, backdrop->rect(), Turn::Fade, before, {});
}

// --- The frame -----------------------------------------------------------------
// The window draws its own title bar and keeps the shadow, snapping, resizing and
// minimizing of an ordinary window of Windows.
void Studio::showEvent(QShowEvent *e) {
    QMainWindow::showEvent(e);
#ifdef Q_OS_WIN
    if (framed || QGuiApplication::platformName() != "windows")
        return;
    framed = true;
    const HWND window = HWND(winId());
    SetWindowLongPtrW(window, GWL_STYLE,
                      GetWindowLongPtrW(window, GWL_STYLE) | WS_CAPTION | WS_THICKFRAME | WS_MAXIMIZEBOX | WS_MINIMIZEBOX);
    const MARGINS edge{0, 0, 1, 0};
    DwmExtendFrameIntoClientArea(window, &edge);
    SetWindowPos(window, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
#endif
}
bool Studio::nativeEvent(const QByteArray &kind, void *message, qintptr *result) {
#ifdef Q_OS_WIN
    const auto *msg = static_cast<MSG *>(message);
    if (msg->message == WM_POWERBROADCAST && msg->wParam == PBT_APMPOWERSTATUSCHANGE && powerWatch.isActive())
        QTimer::singleShot(0, this, [this] { onBattery() ? pausePreparation() : startPreparation(); });
    if (framed && msg->message == WM_NCCALCSIZE && msg->wParam) {
        auto &area = reinterpret_cast<NCCALCSIZE_PARAMS *>(msg->lParam)->rgrc[0];
        if (IsZoomed(msg->hwnd)) { // Windows places the borders of a maximized window outside the screen
            const UINT dpi = GetDpiForWindow(msg->hwnd);
            const int pad = GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
            InflateRect(&area, -GetSystemMetricsForDpi(SM_CXSIZEFRAME, dpi) - pad, -GetSystemMetricsForDpi(SM_CYSIZEFRAME, dpi) - pad);
        }
        *result = 0;
        return true;
    }
    if (framed && msg->message == WM_NCHITTEST) {
        POINT at{GET_X_LPARAM(msg->lParam), GET_Y_LPARAM(msg->lParam)};
        RECT area;
        ScreenToClient(msg->hwnd, &at);
        GetClientRect(msg->hwnd, &area);
        if (!IsZoomed(msg->hwnd)) {
            const int edge = MulDiv(6, GetDpiForWindow(msg->hwnd), 96);
            const int column = at.x < edge ? 0 : at.x >= area.right - edge ? 2 : 1;
            const int row = at.y < edge ? 0 : at.y >= area.bottom - edge ? 2 : 1;
            constexpr int zones[3][3] = {{HTTOPLEFT, HTTOP, HTTOPRIGHT}, {HTLEFT, HTCLIENT, HTRIGHT}, {HTBOTTOMLEFT, HTBOTTOM, HTBOTTOMRIGHT}};
            if (zones[row][column] != HTCLIENT) {
                *result = zones[row][column];
                return true;
            }
        }
        const QPoint point = QPoint(at.x, at.y) / devicePixelRatioF();
        auto *hit = childAt(point);
        *result = point.y() < barHeight && (!hit || hit == bar || qobject_cast<QLabel *>(hit)) ? HTCAPTION : HTCLIENT;
        return true;
    }
#endif
    return QMainWindow::nativeEvent(kind, message, result);
}
void Studio::changeEvent(QEvent *e) {
    QMainWindow::changeEvent(e);
    if (e->type() == QEvent::WindowStateChange)
        backdrop->update();
}
void Studio::resizeEvent(QResizeEvent *e) {
    QMainWindow::resizeEvent(e);
    veil->setGeometry(rect());
    delete curtain;
    if ((e->oldSize().height() < roomForBars) != (height() < roomForBars))
        renewSetup();
}
void Studio::keyPressEvent(QKeyEvent *e) {
    if (e->key() == Qt::Key_Escape && pages->currentIndex())
        leavePage();
    else if (e->key() == Qt::Key_Escape && !search->text().isEmpty())
        search->clear();
    else if (e->key() == Qt::Key_Down && search->hasFocus() && grid->count())
        grid->setFocus(Qt::ShortcutFocusReason);
    else
        QMainWindow::keyPressEvent(e);
}

bool Studio::persist() {
    state["workspace"] = lib.workspace; // see Library::settled
    try {
        if (damagedState) {
            // Preserve the original until the first ordinary save, even across a read-only session.
            const auto path = lib.statePath();
            if (QFileInfo::exists(path)) {
                try {
                    readObject(path);
                    throw std::runtime_error("设置文件已在别处修复，请重新打开 IPA Studio。");
                } catch (const InvalidJson &) {
                    if (!QFile::copy(path, path + ".坏的-" + QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss-zzz")))
                        throw std::runtime_error("无法备份损坏的设置文件，未覆盖原文件。请检查文件夹权限和磁盘空间后再试。");
                }
            }
            damagedState = false;
        }
        saveObject(lib.statePath(), state);
        return true;
    } catch (const std::exception &e) {
        notifyLater("设置未保存", QString::fromUtf8(e.what()));
        return false;
    }
}
void Studio::notifyLater(const QString &title, const QString &text) {
    QTimer::singleShot(0, this, [=, this] { Dialog::notify(this, title, text); });
}
Studio::~Studio() {
    stopPreparation();
}

void Studio::queuePreparations(const InstallWatch &watch) {
    if (!isVisible()) // an accepted import can outlive the window
        return;
    if (!watch.existing.isEmpty()) {
        const auto recent = state.value("recent").toArray();
        QHash<QString, int> order;
        for (int i = 0; i < recent.size(); ++i)
            order.insert(recent[i].toString(), i);
        auto checks = watch.existing;
        std::stable_sort(checks.begin(), checks.end(), [&](const auto &a, const auto &b) {
            return order.value(a.id, recent.size()) < order.value(b.id, recent.size());
        });
        preparations.append(checks);
        startupDelay.start();
    }
    for (const auto &item : watch.installed) {
        // Keep new installations ahead of the startup sweep, even when that sweep is disabled.
        stopPreparation(item.id);
        auto at = std::find_if(preparations.begin(), preparations.end(), [](const auto &job) {
            return job.kind != Preparation::Install && job.kind != Preparation::Graphics;
        });
        preparations.insert(at, item);
    }
    if (!preparations.isEmpty())
        queueGraphics();
}

// Ahead of the applications, as the first page of each of them needs it.
void Studio::queueGraphics() {
    const auto graphics = [](const auto &job) { return job.kind == Preparation::Graphics; };
    if ((preparation && graphics(preparing)) || std::any_of(preparations.cbegin(), preparations.cend(), graphics) ||
        !lib.graphicsWanted())
        return;
    preparations.prepend({Preparation::Graphics, {}, {}, {}, [lib = lib](QProcess &process) { return lib.prepareGraphics(process); }});
}

bool Studio::onBattery() const {
#ifdef IPA_STUDIO_LAUNCH_PROBE
    if (batteryFixture)
        return batteryFixture();
#endif
#ifdef Q_OS_WIN
    SYSTEM_POWER_STATUS power{};
    return GetSystemPowerStatus(&power) && power.ACLineStatus == 0;
#else
    return false;
#endif
}

void Studio::updatePreparationStatus() {
    if (!preparation || preparing.kind == Preparation::Check)
        return preparationStatus->hide();
    const bool english = QLocale::system().language() == QLocale::English;
    if (preparing.kind == Preparation::Graphics) {
        preparationStatus->setText(english ? QStringLiteral("Preparing the interface…") : QStringLiteral("正在准备系统界面…"));
        return preparationStatus->show();
    }
    const int left = 1 + std::count_if(preparations.cbegin(), preparations.cend(), [this](const auto &job) {
        return job.kind == Preparation::Install || (job.kind == Preparation::Upgrade && prepareExisting());
    });
    preparationStatus->setText(english
                                   ? (left == 1 ? QStringLiteral("Preparing 1 app…") : QString("Preparing %1 apps…").arg(left))
                                   : QString("正在准备 %1 个应用…").arg(left));
    preparationStatus->show();
}

void Studio::startPreparation() {
    if (preparation || loading || setup.running() || !isVisible() || !running.isEmpty() || resumeDelay.isActive())
        return;
    // Installations are at the front, after nothing but the graphics.
    const bool installed = std::any_of(preparations.cbegin(), preparations.cend(),
                                       [](const auto &job) { return job.kind == Preparation::Install; });
    if (preparations.isEmpty() || (!installed && (!prepareExisting() || startupDelay.isActive())))
        return powerWatch.stop();
    if (!powerWatch.isActive())
        powerWatch.start();
    if (onBattery())
        return;

    preparing = preparations.takeFirst();
    auto process = std::make_unique<QProcess>();
    QDir().mkpath(lib.workspace + "/app/logs");
    try {
        preparationLease = preparing.configure(*process);
    } catch (const std::exception &e) {
        return finishPreparation(QString::fromUtf8(e.what()));
    }
    if (preparing.kind == Preparation::Check)
        process->setArguments(process->arguments() << "--check");
    preparation = process.release();
    preparation->setParent(this);
    connect(preparation, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            finishPreparation(preparation->errorString());
    });
    connect(preparation, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        if (preparing.kind == Preparation::Check && status == QProcess::NormalExit) {
            // All versions of a bundle share a single receipt. Keep any matching version;
            // otherwise repair at most one, after all the read-only checks have finished.
            const auto key = preparing.id.toCaseFolded();
            const auto match = [&](const auto &job) {
                return job.kind == Preparation::Upgrade && job.id.toCaseFolded() == key;
            };
            if (code == 0) {
                readyBundles.insert(key);
                preparations.removeIf(match);
            } else if (code == 1 && !readyBundles.contains(key) &&
                       std::none_of(preparations.cbegin(), preparations.cend(), match)) {
                auto repair = preparing;
                repair.kind = Preparation::Upgrade;
                preparations.append(repair);
            }
        }
        if (preparing.kind == Preparation::Graphics)
            lib.graphicsEnded(status == QProcess::NormalExit && code == 0);
        finishPreparation(QString("exit %1").arg(code));
    });
    updatePreparationStatus();
    preparation->start();
}

void Studio::finishPreparation(const QString &result) {
    QFile log(lib.workspace + "/app/logs/first-open.log");
    if (log.open(QIODevice::WriteOnly | QIODevice::Append))
        log.write(QString("[studio] %1%2: %3\n")
                      .arg(preparing.kind == Preparation::Check ? "check " : preparing.kind == Preparation::Graphics ? "graphics" : "",
                           preparing.id, result).toUtf8());
    preparationLease.reset();
    if (preparation) // none when it could not even be configured
        preparation->deleteLater();
    preparation = nullptr;
    preparing = {};
    updatePreparationStatus();
    if (preparations.isEmpty())
        powerWatch.stop();
    else
        QTimer::singleShot(0, this, &Studio::startPreparation);
}

void Studio::pausePreparation() {
    if (!preparation)
        return;
    // A new install might have arrived while an upgrade was running.
    auto at = std::find_if(preparations.begin(), preparations.end(), [this](const auto &job) {
        return preparing.kind == Preparation::Install || preparing.kind == Preparation::Graphics ||
               (job.kind != Preparation::Install && job.kind != Preparation::Graphics);
    });
    preparations.insert(at, preparing);
    terminatePreparation();
}

void Studio::stopPreparation(const QString &id) {
    preparations.removeIf([&](const auto &job) { return id.isEmpty() || job.id.compare(id, Qt::CaseInsensitive) == 0; });
    if (preparation && (id.isEmpty() || !preparing.id.compare(id, Qt::CaseInsensitive)))
        terminatePreparation();
    else
        updatePreparationStatus();
}

void Studio::terminatePreparation() {
    preparation->disconnect(this);
    preparation->kill();
    preparation->waitForFinished(-1); // release the runner's writer lock before the next operation
    finishPreparation("stopped");
}

void Studio::load(bool sync, bool cancelledImport) {
    if (loading)
        return;
    if (sync) {
        fresh = false;
        entries = lib.scan();
        art.clear();
        refresh();
        return;
    }
    loading = true;
    beginInstall({}); // of packages that were put into app/apps by hand
    installing->watch->collectExisting = fresh;
    installing->watch->stop = cancelledImport; // list installed slots without retrying the same IPA
    explainEmpty();
    auto watcher = new QFutureWatcher<QVector<Entry>>(this);
    connect(watcher, &QFutureWatcher<QVector<Entry>>::finished, this, [this, watcher, watch = installing->watch] {
        QString error;
        try {
            entries = watcher->result();
        } catch (const std::exception &e) {
            error = QString::fromUtf8(e.what());
        }
        watcher->deleteLater();
        loading = false;
        installing.reset();
        queuePreparations(*watch);
        renewInstall();
        art.clear();
        const bool first = std::exchange(fresh, false);
        if (first && arrived.isEmpty())
            arrived = lastOpened(entries, state);
        refresh();
        if (first && !pages->currentIndex() && !search->hasFocus())
            grid->setFocus(Qt::OtherFocusReason); // the arrows and Enter work at once
        renewSetup();
        if (pages->currentIndex() && pageName == "storage")
            openPage("storage"); // what it lists may be installed again
        if (watch->stop)
            toast->say("已取消。已经装好的不受影响。");
        if (!error.isEmpty())
            Dialog::notify(this, "应用库读取失败", error);
        startQueuedImports();
        startPreparation();
    });
    watcher->setFuture(QtConcurrent::run([lib = lib, watch = installing->watch] { return lib.scan(watch.get()); }));
}
const Entry *Studio::current() const {
    auto item = grid->currentItem();
    const int i = item ? item->data(Qt::UserRole).toInt() : -1;
    return i >= 0 && i < entries.size() ? &entries[i] : nullptr;
}
std::shared_ptr<Artwork> Studio::artwork(const Entry &entry) {
    auto &a = art[entry.path];
    if (!a)
        a = std::make_shared<Artwork>(entry);
    return a;
}
void Studio::present(QListWidgetItem *item) {
    const int i = item ? item->data(Qt::UserRole).toInt() : -1;
    if (i < 0 || i >= entries.size())
        return;
    const auto &e = entries[i];
    selected = e.path;
    backdrop->setArtwork(artwork(e));
    Screen screen;
    try {
        screen = currentScreen(lib, e.id);
    } catch (const std::exception &) { // the settings say what is wrong with their file
    }
    const auto live = running.constFind(e.key());
    const auto detail = openedText(state.value("openedAt").toObject().value(e.key()).toString());
    hero->setEntry(e, artwork(e), screen, item->data(Qt::UserRole + 1).toBool(), live == running.cend() ? nullptr : &live.value(), detail);
}
void Studio::refresh() {
    if (QApplication::activePopupWidget())
        arrived.clear(); // an open menu is about the application that is selected now
    const QString last = arrived.isEmpty() ? selected : arrived;
    bool reached = false;
    QHash<QString, int> versions;
    for (const auto &e : entries)
        ++versions[e.key()];
    const int scroll = grid->verticalScrollBar()->value();
    {
        const QSignalBlocker quiet(grid);
        grid->clear();
        const auto fav = state.value("favorites").toArray(), recent = state.value("recent").toArray();
        const auto words = searchWords(search->text());
        QVector<int> indices;
        for (int i = 0; i < entries.size(); ++i) {
            const auto &e = entries[i];
            if (section == "favorites" && !fav.contains(e.key()))
                continue;
            if (section == "recent" && !recent.contains(e.key()))
                continue;
            if (matches(e, words))
                indices << i;
        }
        if (section == "recent") {
            auto order = recent.toVariantList();
            std::stable_sort(indices.begin(), indices.end(), [&](int a, int b) {
                return order.indexOf(entries[a].key()) < order.indexOf(entries[b].key());
            });
        }
        int selection = 0;
        for (int i : indices) {
            const auto &e = entries[i];
            auto *item = new QListWidgetItem(e.title, grid);
            item->setData(Qt::UserRole, i);
            item->setData(Qt::UserRole + 1, fav.contains(e.key()));
            item->setData(Qt::UserRole + 2, versions[e.key()] > 1);
            item->setToolTip(e.title + "\n" + (e.error.isEmpty() ? e.id : e.error));
            if (e.path == last) {
                selection = grid->count() - 1;
                reached = !arrived.isEmpty();
            }
        }
        if (grid->count())
            grid->setCurrentRow(selection);
    }
    const bool any = grid->count() > 0, searching = !search->text().trimmed().isEmpty();
    grid->setVisible(any);
    empty->setVisible(!any);
    hero->setVisible(any);
    count->setVisible(any);
    views->setVisible(any);
    if (any)
        present(grid->currentItem());
    const QString name = searching ? "搜索结果" : section == "library" ? "全部应用" : section == "favorites" ? "收藏" : "最近打开";
    count->setFont(type(18, 600));
    count->setText(name + "  " + QString::number(grid->count()));
    explainEmpty();
    layoutGrid();
    if (reached) {
        arrived.clear();
        grid->scrollToItem(grid->currentItem());
    } else
        grid->verticalScrollBar()->setValue(scroll);
}
// What an empty shelf says, and what its button offers.
void Studio::explainEmpty() {
    const QString sought = search->text().trimmed();
    const bool missing = systemFiles && systemFiles->state != SystemFiles::Ready;
    if (loading && installing && !installing->names.isEmpty())
        empty->say("grid", "正在安装", "装好以后会出现在这里");
    else if (loading)
        empty->say("grid", "正在读取应用库", "第一次安装会解压 IPA，可能要等一会儿");
    else if (!sought.isEmpty()) {
        const auto words = searchWords(sought);
        const auto elsewhere = section == "library" || grid->count() ? 0 :
            std::count_if(entries.cbegin(), entries.cend(), [&](const Entry &e) { return matches(e, words); });
        empty->say("search", "没有找到“" + sought + "”",
                   elsewhere ? QString("应用库里有 %1 个，点上面的“应用库”就能看到").arg(elsewhere) : "可以搜应用名称、IPA 文件名或应用标识");
    } else if (section == "favorites")
        empty->say("star", "还没有收藏", "选中应用后点星形按钮，就会出现在这里");
    else if (section == "recent")
        empty->say("play", "还没有打开过应用", "打开过的应用会按时间排在这里");
    else if (missing && !setup.running() && systemFiles->state == SystemFiles::Absent)
        empty->say("folder", "先准备 iOS 系统文件", "应用要靠它们才能打开，只需要准备一次", "去准备");
    else if (missing && !setup.running())
        empty->say("folder", "系统文件不完整", QString("少了 %1 个文件，应用可能打不开").arg(systemFiles->missing.size()), "去处理");
    else
        empty->say("import", "把 IPA 拖进来", "应用会安装到这台电脑，原文件不会改动", "选择 IPA 文件", "plus");
}
void Studio::layoutGrid() {
    grid->compact = compact;
    // The width of the scroll bar stays free, so that the icons do not move when it appears.
    const int w = std::max(1, grid->width() - Shelf::indent - grid->verticalScrollBar()->sizeHint().width() - 14);
    grid->zoom = w > 1700 ? 1.35 : 1; // larger icons in a large window
    const int columns = compact ? 1 : std::max(3, int(w / (142 * grid->zoom)));
    grid->setGridSize(QSize(w / columns, compact ? 62 : int(162 * grid->zoom)));
    grid->viewport()->update();
}
bool Studio::eventFilter(QObject *obj, QEvent *event) {
    if (obj == grid->viewport() && event->type() == QEvent::Resize)
        layoutGrid();
    return QMainWindow::eventFilter(obj, event);
}
void Studio::chooseSection(const QString &id) {
    const auto place = [this](const QString &name) {
        return std::find_if(navigation.cbegin(), navigation.cend(), [&](Button *b) { return b->property("section") == name; }) - navigation.cbegin();
    };
    const Turn how = pages->currentIndex() ? Turn::Pop : id == section ? Turn::None : place(id) > place(section) ? Turn::Left : Turn::Right;
    const QPixmap before = how == Turn::None ? QPixmap() : picture(pages->currentWidget());
    const bool held = pages->currentIndex() && focusWidget() && pages->currentWidget()->isAncestorOf(focusWidget());
    section = id;
    for (auto b : navigation)
        b->setChecked(b->property("section").toString() == id);
    pages->setCurrentIndex(0);
    closePage();
    refresh();
    renewSetup();
    if (held) // else it goes to a button of the bar, as if Tab had been pressed
        grid->setFocus(Qt::OtherFocusReason);
    if (!before.isNull())
        grid->doItemsLayout();
    turn(how, before, pages->currentWidget());
}
void Studio::markFavorite() {
    auto e = current();
    if (!e)
        return;
    auto arr = state.value("favorites").toArray();
    auto id = e->key();
    if (arr.contains(id)) {
        for (int i = arr.size() - 1; i >= 0; --i)
            if (arr[i] == id)
                arr.removeAt(i);
    } else
        arr.append(id);
    state["favorites"] = arr;
    persist();
    refresh();
}
namespace {
// What the end of a successful import says. `before` is the library without the new applications.
QString installedText(const InstallWatch &watch, const QVector<Entry> &before) {
    const auto &items = watch.installed;
    if (items.size() != 1)
        return items.isEmpty() ? QStringLiteral("安装完成") : QString("已装好 %1 个应用").arg(items.size());
    const auto &item = items.first();
    const bool older = std::any_of(before.cbegin(), before.cend(), [&](const Entry &e) {
        return e.path != item.path && e.key() == item.id;
    });
    return "已装好 " + item.title + (older ? "。旧版本还在，不需要可以卸载，存档会留着" : "");
}
class AppMenu final : public QMenu {
  public:
    explicit AppMenu(QWidget *parent) : QMenu(parent) {
        setWindowFlags(Qt::Popup | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint);
        setAttribute(Qt::WA_TranslucentBackground);
        setMinimumWidth(212);
    }
    QAction *removeAction = nullptr;

  protected:
    void paintEvent(QPaintEvent *e) override {
        QMenu::paintEvent(e);
        if (!removeAction)
            return;
        // Style sheets replace the palette, so the red words are drawn over the plain ones.
        const QRect r = actionGeometry(removeAction);
        const auto &t = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        p.setBrush(t.panel);
        p.drawRect(r);
        if (activeAction() == removeAction && removeAction->isEnabled()) {
            p.setBrush(faded(t.danger, .16));
            p.drawRoundedRect(r, 7, 7);
        }
        const QColor ink = removeAction->isEnabled() ? t.danger : t.faint;
        drawGlyph(p, "trash", QRectF(r.x() + 4, r.center().y() - 8, 17, 17), ink);
        p.setPen(ink);
        p.setFont(type(14, 500));
        p.drawText(r.adjusted(32, 0, 0, 0), Qt::AlignVCenter, removeAction->text());
    }
};
} // namespace

void Studio::confirmUninstall(const Entry &entry) {
    if (loading)
        return toast->say("请等现在的操作完成");
    if (running.contains(entry.key()))
        return toast->say("先关闭“" + entry.title + "”，再卸载它");
    QJsonObject pending; // the record of an uninstall that was interrupted; it ends the way it began
    bool shared = false;
    QStringList elsewhere; // more folders with saves of this application
    try {
        const QString slot = QFileInfo(entry.path).absolutePath();
        pending = readRecord(lib.removalRecord(slot));
        shared = !entry.id.isEmpty() && lib.installedBeside(entry.id, slot);
        elsewhere = lib.savesElsewhere(entry.id, state);
    } catch (const std::exception &e) {
        return Dialog::notify(this, "没有卸载", QString::fromUtf8(e.what()));
    }
    Dialog prompt(this, "卸载“" + entry.title + "”？", 480);
    prompt.say("会删掉安装好的应用，原来的 IPA 文件不会动。");
    Toggle *erase = nullptr;
    QString everywhere = "存档和登录信息（钥匙串）会一起删掉，找不回来。";
    if (!elsewhere.isEmpty())
        everywhere += "它在别的存档位置里的存档和登录信息（钥匙串）也会一起删掉：\n" + QDir::toNativeSeparators(elsewhere.join('\n'));
    if (!pending.isEmpty())
        prompt.say("上次卸载没有完成，这次会接着删完。");
    if (shared)
        prompt.say("另一个版本还在，它和这个版本共用存档和登录信息（钥匙串），所以这些会留着。");
    else if (!pending.isEmpty())
        prompt.say(pending.value("keepsData").toBool() ? "存档和登录信息（钥匙串）会留着。" : everywhere);
    else {
        auto *fate = prompt.say({});
        const auto tell = [fate, everywhere](bool gone) {
            fate->setText(gone ? everywhere : "存档和登录信息（钥匙串）默认会留着，以后重新安装还能接着用。");
        };
        tell(false);
        auto *line = new QHBoxLayout;
        auto *words = new QLabel("同时删掉存档和登录信息（钥匙串）");
        words->setFont(type(14, 500));
        erase = new Toggle(words->text(), false);
        line->addWidget(words, 1);
        line->addWidget(erase);
        prompt.body->addSpacing(4);
        prompt.body->addLayout(line);
        connect(erase, &QAbstractButton::toggled, &prompt, [tell, &prompt](bool gone) {
            tell(gone);
            prompt.fit();
        });
    }
    auto *cancel = prompt.addButton("取消", Button::Plate, QDialog::Rejected);
    prompt.addButton("卸载", Button::Danger, QDialog::Accepted);
    prompt.setDefault(cancel);
    if (prompt.exec() != QDialog::Accepted)
        return;
    if (loading || running.contains(entry.key())) // something else began meanwhile
        return toast->say("没有卸载 " + entry.title + "，请再试一次");
    const bool withData = erase && erase->isChecked();
    stopPreparation(entry.id);
    loading = true;
    toast->say("正在卸载 " + entry.title, 60000);
    auto *watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcher<QString>::finished, this,
            [this, watcher, entry, shared, withData, resumed = !pending.isEmpty(), keepAlive = std::make_shared<QEventLoopLocker>()] {
                const QString error = watcher->result();
                watcher->deleteLater();
                loading = false;
                if (error.isEmpty()) {
                    if (!shared) {
                        for (const auto &field : {"favorites", "recent"}) {
                            auto list = state.value(field).toArray();
                            for (int i = list.size() - 1; i >= 0; --i)
                                if (list[i] == entry.key())
                                    list.removeAt(i);
                            state[field] = list;
                        }
                        auto opened = state.value("openedAt").toObject();
                        opened.remove(entry.key());
                        state["openedAt"] = opened;
                        auto grants = state.value("localNetwork").toObject();
                        grants.remove(entry.id);
                        if (!grants.isEmpty())
                            state["localNetwork"] = grants;
                        else
                            state.remove("localNetwork");
                        persist();
                    }
                    toast->say("已卸载 " + entry.title + (withData || resumed || shared ? "" : "，存档还留着"));
                } else {
                    toast->say("没有卸载 " + entry.title);
                    Dialog::notify(this, "无法完成卸载", error);
                }
                load();
            });
    watcher->setFuture(QtConcurrent::run([library = lib, entry, settings = state, withData]() -> QString {
        try {
            library.uninstall(entry, settings, withData);
            return {};
        } catch (const std::exception &e) {
            return QString::fromUtf8(e.what());
        }
    }));
}
void Studio::contextMenu(const QPoint &pt) {
    if (auto *item = grid->itemAt(pt)) {
        grid->setCurrentItem(item);
        appMenu(grid->viewport()->mapToGlobal(pt));
    }
}
// What can be done with the selected application, for the pointer and for the button beside its name.
void Studio::appMenu(const QPoint &global) {
    const auto *chosen = current();
    if (!chosen)
        return;
    const Entry entry = *chosen;
    const QColor ink = theme().soft;
    const bool saved = grid->currentItem()->data(Qt::UserRole + 1).toBool();
    const bool installed = entry.path.endsWith(".app", Qt::CaseInsensitive);
    const auto live = running.constFind(entry.key());
    AppMenu menu(this);
    if (live != running.cend() && live->path == entry.path) {
        menu.addAction(glyphIcon("play", ink), "切到窗口", this, [this] { revealApp(); })->setEnabled(live->phase == RunningVersion::Open);
        menu.addAction(glyphIcon("close", ink), live->stuck() ? "强行关闭" : "关闭应用", this, [this] { quitApp(); })
            ->setEnabled(live->phase != RunningVersion::Closing || live->stuck());
    } else
        menu.addAction(glyphIcon("play", ink), "打开", this, [this] { launch(); })->setEnabled(live == running.cend() && entry.error.isEmpty());
    menu.addAction(glyphIcon(saved ? "star-full" : "star", ink), saved ? "取消收藏" : "收藏", this, [this] { markFavorite(); });
    menu.addSeparator();
    if (installed) {
        menu.addAction(glyphIcon("folder", ink), "打开存档文件夹", this, [this, entry] { openSaves(entry); });
        menu.addAction(glyphIcon("settings", ink), "应用详情…", this, [this] { openPage("app"); });
    } else // an IPA that could not be installed is the user's own file
        menu.addAction(glyphIcon("folder", ink), "打开所在文件夹", this, [this, entry] { openInstallation(entry); });
    menu.addSeparator();
    menu.removeAction = menu.addAction(glyphIcon("trash", theme().danger), "卸载应用");
    menu.removeAction->setEnabled(!loading && installed);
    if (menu.exec(global) == menu.removeAction)
        confirmUninstall(entry);
}

void Studio::openSaves(const Entry &entry) {
    QString folder;
    try {
        folder = lib.savesPath(entry.id, state);
    } catch (const std::exception &e) {
        return notifyLater("无法读取存档位置", QString::fromUtf8(e.what()));
    }
    if (!QFileInfo(folder).isDir() || !QDesktopServices::openUrl(QUrl::fromLocalFile(folder)))
        toast->say("还没有存档，打开过一次应用后就有了");
}
void Studio::openLog(const Entry &entry) {
    const QString log = lib.lastLog(entry.id);
    if (log.isEmpty())
        return toast->say("还没有日志，打开过一次应用后就有了");
    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(log)))
        QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(log).absolutePath()));
}
void Studio::openInstallation(const Entry &entry) {
    const QFileInfo place(entry.path);
    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(place.isDir() ? entry.path : place.absolutePath())))
        toast->say("打不开这个文件夹");
}

// Another start of this program found that one is open already, or still accompanies an application.
void Studio::comeForward() {
    setWindowState(windowState() & ~Qt::WindowMinimized); // a maximized one stays so
    show();
    raise();
    activateWindow();
}
void Studio::closeEvent(QCloseEvent *ev) {
    if (importClosePrompt) {
        ev->ignore();
        return;
    }
    QStringList dropped;
    if (!queuedImports.isEmpty()) {
        bool confirmed = false;
        {
            // A modal dialog runs a nested event loop: the active installation or
            // its refresh can finish while the user is choosing. Hold the queue.
            const QScopedValueRollback hold(importClosePrompt, true);
            Dialog prompt(this, "还有 IPA 等待安装", 500);
            prompt.say(QString("还有 %1 个 IPA 尚未开始安装。关闭窗口会丢弃这些排队的导入，已安装的应用不会受影响。")
                           .arg(queuedImports.size()));
            auto *keep = prompt.addButton("继续等待", Button::Primary, QDialog::Rejected);
            prompt.addButton("关闭窗口", Button::Danger, QDialog::Accepted);
            prompt.setDefault(keep);
            confirmed = prompt.exec() == QDialog::Accepted;
        }
        if (!confirmed) {
            ev->ignore();
            startQueuedImports();
            return;
        }
        dropped = std::exchange(queuedImports, {});
    }
    if (setup.running() && !setup.stopping()) {
        Dialog prompt(this, "系统文件还没有准备好", 480);
        prompt.say(setup.ownFirmware() ? "关掉窗口会停止准备。你的固件不会动，下次要从头解压。"
                                       : "关掉窗口会停止准备。已经下载的部分会保留，解压要从头来。");
        auto *keep = prompt.addButton("继续准备", Button::Primary, QDialog::Rejected);
        prompt.addButton("停止并关闭", Button::Danger, QDialog::Accepted);
        prompt.setDefault(keep);
        if (prompt.exec() != QDialog::Accepted) {
            ev->ignore();
            importPaths(dropped);
            return;
        }
        setup.stop();
    }
    stopPreparation();
    trial.stop();
    framed = false; // comeForward would show a new window of Windows
    QMainWindow::closeEvent(ev);
}

void Studio::dragEnterEvent(QDragEnterEvent *ev) {
    if (importClosePrompt)
        return;
    for (auto url : ev->mimeData()->urls())
        if (url.isLocalFile() && url.toLocalFile().endsWith(".ipa", Qt::CaseInsensitive)) {
            ev->acceptProposedAction();
            veil->show();
            veil->raise();
            break;
        }
}
void Studio::dragLeaveEvent(QDragLeaveEvent *) { veil->hide(); }
void Studio::dropEvent(QDropEvent *ev) {
    veil->hide();
    if (importClosePrompt) {
        ev->ignore();
        return;
    }
    QStringList paths;
    for (auto url : ev->mimeData()->urls())
        if (url.isLocalFile())
            paths << url.toLocalFile();
    if (!paths.isEmpty()) {
        ev->acceptProposedAction();
        importPaths(paths);
    }
}
void Studio::startQueuedImports() {
    // Installations and library refreshes already serialize changes on this window.
    if (loading || importClosePrompt || queuedImports.isEmpty())
        return;
    importPaths(std::exchange(queuedImports, QStringList{}));
}

void Studio::importPaths(QStringList paths) {
    if (paths.isEmpty())
        return;
    if (loading || importClosePrompt) {
        queuedImports.append(paths);
        toast->say(QString("已排队 %1 个 IPA，当前操作完成后开始安装").arg(queuedImports.size()));
        return;
    }
    loading = true;
    QStringList names;
    for (const auto &path : paths)
        names << QFileInfo(path).completeBaseName();
    beginInstall(names);
    explainEmpty();
    auto watcher = new QFutureWatcher<QStringList>(this);
    // Closing the last library window must not skip an accepted install's
    // completion callback. Jobs still waiting in the UI queue keep their
    // existing close confirmation; this lock covers only the active batch.
    connect(watcher, &QFutureWatcher<QStringList>::finished, this,
            [this, watcher, total = paths.size(), paths, watch = installing->watch, keepAlive = std::make_shared<QEventLoopLocker>()] {
        QStringList issues;
        try {
            issues = watcher->result();
        } catch (const std::exception &e) {
            issues << QString::fromUtf8(e.what());
        }
        watcher->deleteLater();
        loading = false;
        installing.reset();
        queuePreparations(*watch);
        const QString news = watch->stop        ? "已取消。已经装好的不受影响。"
                             : issues.isEmpty() ? installedText(*watch, entries)
                             : issues.size() < total ? "装好了一部分"
                                                     : "没有安装";
        // Whoever reads a page or searches meanwhile stays there.
        if (!pages->currentIndex() && section == "library" && search->text().isEmpty() &&
            !QApplication::activePopupWidget() && !watch->installed.isEmpty())
            arrived = watch->installed.last().path;
        load(false, watch->stop);
        toast->say(news, 6000);
        if (!issues.isEmpty())
            showImportFailures(this, issues.size() < total ? "有应用没装上" : "没有装上",
                               issues, paths, lib.workspace);
    });
    watcher->setFuture(QtConcurrent::run([lib = lib, paths, watch = installing->watch] { return lib.importFiles(paths, watch.get()); }));
}
// Follows an installation with the bar under the pages; without names only the library is read.
void Studio::beginInstall(const QStringList &names) {
    installing = Installing{std::make_shared<InstallWatch>(), names};
#ifdef Q_OS_WIN
    // Dispatch is paused while loading. Give the worker a handle to just this child, never
    // a QObject or a PID to look up later. A new version can be identified only after unpacking.
    if (preparation) {
        const auto id = preparing.id;
        const auto handle = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, DWORD(preparation->processId()));
        if (handle) {
            installing->watch->beforeCommit = [id, child = std::shared_ptr<void>(handle, CloseHandle)](const QString &next) {
                if (!id.compare(next, Qt::CaseInsensitive) && WaitForSingleObject(child.get(), 0) == WAIT_TIMEOUT) {
                    TerminateProcess(child.get(), 1);
                    WaitForSingleObject(child.get(), INFINITE);
                }
            };
        } else {
            stopPreparation(id);
        }
    }
#endif
    installClock.start();
    renewInstall();
}
void Studio::renewInstall() {
    if (!installing) {
        installClock.stop();
        return installBar->hide();
    }
    const auto &[watch, names] = *installing;
    const qint64 done = watch->done, total = watch->total;
    if (!total && names.isEmpty())
        return;
    const int at = std::clamp<int>(watch->package, 1, std::max(1, int(names.size())));
    QStringList state;
    if (names.size() > 1)
        state << QString("第 %1 个，共 %2 个").arg(at).arg(names.size());
        state << (watch->stop ? "正在停下" : total ? formatSize(std::min(done, total)) + " / " + formatSize(total) : "正在读取 IPA");
    if (!queuedImports.isEmpty())
        state << QString("后面还有 %1 个").arg(queuedImports.size());
    const bool appears = installBar->isHidden();
    installBar->say(JobBar::Working, names.isEmpty() ? "正在安装新放进来的 IPA" : "正在安装 " + names[at - 1],
                    state.join("，") + (watch->stop || !queuedImports.isEmpty() ? "" : "。关掉窗口也会装完"),
                    total ? double(done) / double(total) : -1, "取消");
    installBar->action->setEnabled(!watch->stop);
    if (appears)
        renewSetup(); // the other bar may have to make room
}

bool Studio::checkInterface(const QString &screenshot) {
    const auto require = [](bool value, const char *what) {
        if (!value)
            throw std::runtime_error(std::string("GUI self-test failed (") + what + ")");
    };
    require(!entries.isEmpty() && current(), "empty library");
    QTemporaryDir scratch;
    require(scratch.isValid(), "temporary directory");
    Library isolated{scratch.path()};
    {
        QDir().mkpath(scratch.filePath("src"));
        require(QFile::copy(lib.workspace + "/src/display_profiles.json", scratch.filePath("src/display_profiles.json")),
                "display catalog fixture");
        QDir().mkpath(QFileInfo(isolated.settingsPath()).absolutePath());
        saveObject(isolated.settingsPath(), {{"profile", "iphone13"}});
        const QString originalDevice = isolated.devicePath({});
        Studio fixture(isolated);
        fixture.settings();
        QAbstractButton *tablet = nullptr;
        for (auto *button : fixture.findChildren<QAbstractButton *>())
            if (button->property("profile").toString() == "ipad")
                tablet = button;
        require(tablet, "iPad in the settings");
        tablet->click();
        require(readObject(isolated.settingsPath()).value("profile").toString() == "ipad" &&
                    isolated.devicePath(readObject(isolated.statePath())) == originalDevice,
                "iPad profile must keep the existing device storage");
        fixture.chooseSection("library");
        if (!screenshot.isEmpty()) {
            fixture.resize(fixture.minimumSize());
            QString path = screenshot;
            require(fixture.grab().save(path.insert(path.lastIndexOf('.'), "-empty")), "screenshot of an empty library");
        }
        require(fixture.empty->isVisibleTo(&fixture) && fixture.empty->action->isVisibleTo(&fixture), "empty library offers import");
    }
    const Entry *sample = nullptr;
    for (const auto &entry : entries) {
        if (entry.error.isEmpty() && QFileInfo(entry.source).isFile() && (!sample || entry.bytes < sample->bytes))
            sample = &entry;
    }
    Entry runnable = *current();
    if (sample) {
        auto errors = isolated.importFiles({sample->source});
        if (!errors.isEmpty())
            throw std::runtime_error(errors.join("\n").toStdString());
        auto imported = isolated.scan();
        require(imported.size() == 1 && imported.first().error.isEmpty() && QFileInfo(imported.first().path).isDir(),
                "installed directory");
        require(!isolated.importFiles({sample->source}).isEmpty(), "collision");
        runnable = imported.first();
        {
            // A workspace without a runner: the failure has to reach the user.
            Studio fixture(isolated);
            fixture.load(true);
            fixture.QWidget::show();
            QApplication::processEvents();
            fixture.launch();
            Dialog *failure = nullptr;
            for (auto *w : QApplication::topLevelWidgets())
                if (auto *d = dynamic_cast<Dialog *>(w); d && d->isVisible())
                    failure = d;
            require(failure && failure->text().contains(runnable.title) && fixture.running.isEmpty(),
                    "a failed launch is reported");
            QString path = screenshot;
            require(screenshot.isEmpty() || failure->grab().save(path.insert(path.lastIndexOf('.'), "-failure")),
                    "screenshot of a failure");
            failure->reject();
        }
        checkUninstall(sample->source);
    }
    QFile bad(scratch.filePath("broken.ipa"));
    require(bad.open(QIODevice::WriteOnly) && bad.write("invalid") == 7, "temporary IPA");
    bad.close();
    require(!isolated.importFiles({bad.fileName()}).isEmpty() && isolated.scan().size() == (sample ? 1 : 0), "invalid IPA");
    const auto args =
        (sample ? isolated : lib).nativeArguments(runnable, {{"deviceState", scratch.path()}, {"network", false}}, "report");
    require(args.value(args.indexOf("--client-app") + 1) == runnable.path && args.last() == runnable.id &&
                !args.contains("--network") && args.value(args.indexOf("--device-state") + 1) == scratch.path(),
            "launch arguments");
    const int full = grid->count();
    search->setText("nonexistent-c8a04948");
    require(!grid->count() && empty->isVisible(), "search filter");
    search->clear();
    require(grid->count() == full, "clear search");
    const auto picture = [&](const QString &suffix) {
        if (screenshot.isEmpty())
            return true;
        for (auto *a : findChildren<QVariantAnimation *>())
            a->setCurrentTime(a->duration());
        QApplication::processEvents();
        layoutGrid();
        grid->doItemsLayout();
        QApplication::processEvents();
        QString path = screenshot;
        return grab().save(path.insert(path.lastIndexOf('.'), suffix));
    };
    views->choose("list");
    require(compact, "list mode");
    require(picture("-list"), "screenshot of the list");
    views->choose("grid");
    require(!compact, "grid mode");
    const auto saved = state.value("favorites"), appearance = state.value("appearance");
    markFavorite();
    chooseSection("favorites");
    const bool favOk = grid->count() == state.value("favorites").toArray().size();
    state["favorites"] = saved;
    persist();
    chooseSection("recent");
    for (const QString look : {"light", "dark"}) {
        state["appearance"] = look;
        chooseSection("library");
        grid->setCurrentRow(0);
        retheme();
        require(picture("-" + look), "screenshot");
        if (screenshot.isEmpty())
            continue;
        grid->setCurrentRow(std::min(2, grid->count() - 1));
        require(picture("-" + look + "-other"), "screenshot");
        const QSize usual = size();
        resize(usual.width(), 1180);
        settings();
        require(picture("-" + look + "-settings"), "screenshot of the settings");
        resize(usual);
        chooseSection("library");
        QTimer::singleShot(0, this, [&] {
            if (auto *menu = QApplication::activePopupWidget()) {
                QString path = screenshot;
                menu->grab().save(path.insert(path.lastIndexOf('.'), "-" + look + "-menu"));
                menu->close();
            }
        });
        contextMenu(grid->visualItemRect(grid->currentItem()).center());
        // An application that runs cannot be started again.
        running.insert(current()->key(),snapshotRunningVersion(*current()));
        refresh();
        toast->say("正在打开 " + current()->title);
        require(!hero->open->isEnabled() && picture("-" + look + "-running"), "a running application");
        running.clear();
        refresh();
        require(hero->open->isEnabled(), "an application that ended");
        Dialog ask(this, "卸载“示例”？", 480);
        ask.say("会永久删除：安装目录，以及这个应用的存档、缓存和钥匙串数据。");
        ask.addButton("取消", Button::Plate, 0);
        ask.addButton("卸载", Button::Danger, 1);
        ask.open();
        QApplication::processEvents();
        QString path = screenshot;
        require(ask.grab().save(path.insert(path.lastIndexOf('.'), "-" + look + "-dialog")), "screenshot of a dialog");
        ask.reject();
    }
    state["appearance"] = appearance;
    persist();
    chooseSection("library");
    grid->setCurrentRow(0);
    QApplication::processEvents();
    if (!screenshot.isEmpty()) {
        QString path = screenshot;
        QFile icon(path.replace(".png", ".ico"));
        require(icon.open(QIODevice::WriteOnly) && icon.write(artwork(*current())->windowsIcon()) > 0, "icon of an application");
    }
    return favOk && hero->open->isVisibleTo(this) && hero->favorite->isVisibleTo(this) &&
           hero->isAncestorOf(hero->open) && (screenshot.isEmpty() || grab().save(screenshot));
}
