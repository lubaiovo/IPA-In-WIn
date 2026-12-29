// 只有设置里用到的控件：左边的分类、可以点开的一行、长长的选择列表、设备卡片、外观卡片和字号滑杆。
#pragma once
#include "pages.h"
#include "places.h"

// 一个动画中的数，从 0 到 1；动画关掉时直接到头。
inline QVariantAnimation *progress(QWidget *owner, int milliseconds) {
    auto *a = new QVariantAnimation(owner);
    a->setStartValue(0.);
    a->setEndValue(1.);
    a->setDuration(motion(milliseconds));
    a->setEasingCurve(QEasingCurve::OutCubic);
    QObject::connect(a, &QVariantAnimation::valueChanged, owner, [owner] { owner->update(); });
    return a;
}
inline double reached(const QVariantAnimation *a) { return a->state() == QVariantAnimation::Running ? a->currentValue().toDouble() : 1; }

// 点了会打开下一页的一行，右边写着现在的值。
class Link final : public QAbstractButton {
  public:
    Link(const QString &title, const QString &shown, const QString &sign = "next") : value(shown), glyph(sign) {
        setText(title);
        setAccessibleName(title);
        setAccessibleDescription(shown);
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
        setAttribute(Qt::WA_Hover);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    }
    QSize sizeHint() const override { return {200, 50}; }

  protected:
    void changeEvent(QEvent *e) override {
        if (e->type() == QEvent::EnabledChange)
            setCursor(isEnabled() ? Qt::PointingHandCursor : Qt::ArrowCursor);
        QAbstractButton::changeEvent(e);
    }
    void paintEvent(QPaintEvent *) override {
        const auto &t = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QRectF plate = QRectF(rect()).adjusted(4, 4, -4, -3);
        if (isEnabled() && (underMouse() || isDown())) {
            p.setPen(Qt::NoPen);
            p.setBrush(faded(t.ink, isDown() ? .1 : .05));
            p.drawRoundedRect(plate, 11, 11);
        }
        if (hasFocus()) {
            p.setPen(QPen(faded(t.ink, .35), 1.2));
            p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(plate, 11, 11);
        }
        const double right = width() - Group::inset, sign = isEnabled() ? 16 : 0;
        if (sign)
            drawGlyph(p, glyph, {right - sign, height() / 2. - 8, sign, sign}, t.faint);
        p.setFont(type(15, 500));
        p.setPen(isEnabled() ? t.ink : t.soft);
        const double name = std::min(QFontMetricsF(p.font()).horizontalAdvance(text()) + 2, width() * .6);
        p.drawText(QRectF(Group::inset, 0, name, height()), Qt::AlignVCenter | Qt::TextSingleLine, text());
        p.setFont(type(14));
        p.setPen(isEnabled() ? t.soft : t.faint);
        const QRectF room(Group::inset + name + 16, 0, right - sign - 6 - (Group::inset + name + 16), height());
        p.drawText(room, Qt::AlignRight | Qt::AlignVCenter | Qt::TextSingleLine, QFontMetricsF(p.font()).elidedText(value, Qt::ElideRight, room.width()));
    }

  private:
    QString value, glyph;
};

struct Part {
    QString id, title, glyph;
    QColor color;
    int set; // 编号相同的挨在一起
};

// 设置左边的分类。第一项是模拟的设备，画成一张卡片，其余每项一个彩色图标。
class Sidebar final : public QWidget {
  public:
    std::function<void(const QString &)> changed;
    // before 是刚离开的那一类，选中的底色从那里滑过来。
    Sidebar(const QList<Part> &list, const Screen &device, const QString &now, const QString &before) : parts(list), screen(device) {
        setAccessibleName("设置的分类");
        setFocusPolicy(Qt::TabFocus);
        setMouseTracking(true);
        setCursor(Qt::PointingHandCursor);
        setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
        setFixedWidth(224);
        current = std::max(0, find(now));
        previous = find(before);
        setAccessibleDescription(parts[current].title);
        glide = progress(this, 260);
        if (previous >= 0 && previous != current)
            glide->start();
    }
    void setDevice(const Screen &device) {
        screen = device;
        update();
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        if (under >= 0 && under != current) {
            p.setBrush(faded(t.plate, .7));
            p.drawRoundedRect(place(under), 11, 11);
        }
        QRectF chosen = place(current);
        if (const double x = reached(glide); x < 1) {
            const QRectF from = place(previous);
            const auto between = [x](double a, double b) { return a + (b - a) * x; };
            chosen = {chosen.x(), between(from.y(), chosen.y()), chosen.width(), between(from.height(), chosen.height())};
        }
        p.setBrush(t.plateHover);
        p.drawRoundedRect(chosen, 11, 11);
        if (hasFocus()) {
            p.setPen(QPen(faded(t.ink, .35), 1.2));
            p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(chosen.adjusted(1, 1, -1, -1), 11, 11);
        }
        for (int i = 0; i < parts.size(); ++i) {
            const QRectF r = place(i);
            if (!i) {
                drawDevice(p, {r.x() + 12, r.y() + 9, 38, r.height() - 18}, screen, nullptr);
                p.setFont(type(15, 600));
                p.setPen(t.ink);
                const double wide = r.width() - 72;
                p.drawText(QRectF(r.x() + 62, r.y() + 13, wide, 22), Qt::AlignVCenter, QFontMetricsF(p.font()).elidedText(screen.name, Qt::ElideRight, wide));
                p.setFont(type(12));
                p.setPen(t.soft);
                p.drawText(QRectF(r.x() + 62, r.y() + 35, wide, 20), Qt::AlignVCenter, "模拟的设备，iOS 17.3.1");
                continue;
            }
            const QRectF icon(r.x() + 10, r.center().y() - 12, 24, 24);
            p.fillPath(squircle(icon), parts[i].color);
            drawGlyph(p, parts[i].glyph, icon.adjusted(4, 4, -4, -4), Qt::white);
            p.setFont(type(14, i == current ? 600 : 500));
            p.setPen(t.ink);
            p.drawText(QRectF(r.x() + 45, r.y(), r.width() - 50, r.height()), Qt::AlignVCenter, parts[i].title);
        }
    }
    void mouseMoveEvent(QMouseEvent *e) override { hover(at(e->position())); }
    void leaveEvent(QEvent *) override { hover(-1); }
    void mousePressEvent(QMouseEvent *e) override {
        if (const int i = at(e->position()); i >= 0 && e->button() == Qt::LeftButton)
            choose(i);
    }
    void keyPressEvent(QKeyEvent *e) override {
        const int step = e->key() == Qt::Key_Up ? -1 : e->key() == Qt::Key_Down ? 1 : 0;
        if (!step)
            return QWidget::keyPressEvent(e);
        choose(std::clamp(current + step, 0, int(parts.size()) - 1));
    }

  private:
    static constexpr double card = 68;
    QList<Part> parts;
    Screen screen;
    int current = 0, previous = -1, under = -1;
    QVariantAnimation *glide;
    int find(const QString &id) const {
        for (int i = 0; i < parts.size(); ++i)
            if (parts[i].id == id)
                return i;
        return -1;
    }
    QRectF place(int index) const {
        const int sets = parts.last().set - parts.first().set; // 窗口矮的时候行也矮一些，全都看得见
        // Keep the bottom category reachable at the minimum window height.
        const double apart = std::clamp((height() - card - (parts.size() - 1) * 27. - 2) / std::max(1, sets), 2., 14.);
        const double row = std::clamp((height() - card - sets * apart - 2) / std::max(1., parts.size() - 1.), 27., 40.);
        double y = 0;
        for (int i = 0; i < index; ++i)
            y += (i ? row : card) + (parts[i + 1].set != parts[i].set ? apart : 0);
        return {0, y, double(width()), (index ? row : card) - 2};
    }
    int at(const QPointF &point) const {
        for (int i = 0; i < parts.size(); ++i)
            if (place(i).contains(point))
                return i;
        return -1;
    }
    void hover(int index) {
        if (std::exchange(under, index) != index)
            update();
        setCursor(index < 0 ? Qt::ArrowCursor : Qt::PointingHandCursor);
    }
    void choose(int index) {
        if (changed)
            changed(parts[index].id); // 点已经选中的也算，从下一层回来
    }
};

// 几十到几百项里选一个，自己画，所以搜索和滚动都不卡。
class PickList final : public QWidget {
  public:
    std::function<void(const QString &)> chosen;
    std::function<QString(const Choice &)> describe; // 要现算的说明，画到的时候才算
    // 现在选着的那个排在最前面，不用去找。
    PickList(const QString &name, QVector<Choice> all, const QString &now) : choices(std::move(all)), picked(now) {
        const auto at = std::find_if(choices.begin(), choices.end(), [&](const Choice &one) { return one.id == now; });
        if (choices.size() > 12 && at != choices.end())
            std::rotate(choices.begin(), at, at + 1);
        setAccessibleName(name);
        setFocusPolicy(Qt::StrongFocus);
        setMouseTracking(true);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        filter({});
        for (int i = 0; i < shown.size(); ++i)
            if (choices[shown[i]].id == picked)
                mark = i;
    }
    void filter(const QString &sought) {
        shown.clear();
        for (int i = 0; i < choices.size(); ++i) {
            const auto &one = choices[i];
            if (sought.isEmpty() || (one.name + ' ' + one.detail + ' ' + one.id + ' ' + QString(one.id).replace('_', ' ')).contains(sought, Qt::CaseInsensitive))
                shown << i;
        }
        mark = sought.isEmpty() ? -1 : 0;
        under = -1;
        setFixedHeight(std::max(1, int(shown.size())) * row);
        update();
    }
    int count() const { return int(shown.size()); }
    void pick(int index) {
        if (index >= 0 && index < shown.size() && chosen)
            chosen(choices[shown[index]].id);
    }
    QRect chosenPlace() const { return {0, std::max(0, mark) * row, width(), row}; }

  protected:
    void paintEvent(QPaintEvent *e) override {
        const auto &t = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        if (shown.isEmpty()) {
            p.setFont(type(14));
            p.setPen(t.soft);
            p.drawText(rect(), Qt::AlignCenter, "没有找到");
            return;
        }
        for (int i = e->rect().top() / row; i <= std::min(int(shown.size()) - 1, e->rect().bottom() / row); ++i) {
            const auto &one = choices[shown[i]];
            const QRectF r(0, i * row, width(), row);
            if (i)
                p.fillRect(QRectF(Group::inset, r.y(), width() - Group::inset, 1), t.line);
            if (i == under || (i == mark && hasFocus())) {
                p.setPen(Qt::NoPen);
                p.setBrush(faded(t.ink, .06));
                p.drawRoundedRect(r.adjusted(4, 4, -4, -3), 11, 11);
            }
            const double right = width() - Group::inset - 26;
            if (one.id == picked)
                drawGlyph(p, "check", {right + 8, r.center().y() - 9, 18, 18}, t.good);
            p.setFont(type(15, one.id == picked ? 600 : 500));
            p.setPen(t.ink);
            const double name = std::min(QFontMetricsF(p.font()).horizontalAdvance(one.name) + 2, right * .62);
            p.drawText(QRectF(Group::inset, r.y(), name, row), Qt::AlignVCenter | Qt::TextSingleLine,
                       QFontMetricsF(p.font()).elidedText(one.name, Qt::ElideRight, name));
            p.setFont(type(13));
            p.setPen(t.soft);
            const QRectF room(Group::inset + name + 14, r.y(), right - (Group::inset + name + 14), row);
            p.drawText(room, Qt::AlignRight | Qt::AlignVCenter | Qt::TextSingleLine,
                       QFontMetricsF(p.font()).elidedText(describe ? describe(one) : one.detail, Qt::ElideRight, room.width()));
        }
    }
    void mouseMoveEvent(QMouseEvent *e) override { hover(int(e->position().y()) / row); }
    void leaveEvent(QEvent *) override { hover(-1); }
    void mouseReleaseEvent(QMouseEvent *e) override {
        if (e->button() == Qt::LeftButton && rect().contains(e->position().toPoint()))
            pick(int(e->position().y()) / row);
    }
    void keyPressEvent(QKeyEvent *e) override {
        if (e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter || e->key() == Qt::Key_Space)
            return pick(mark);
        const int page = 8, step = e->key() == Qt::Key_Up ? -1 : e->key() == Qt::Key_Down ? 1 : e->key() == Qt::Key_PageUp ? -page : e->key() == Qt::Key_PageDown ? page : 0;
        if (!step || shown.isEmpty())
            return QWidget::keyPressEvent(e);
        mark = std::clamp(mark + step, 0, int(shown.size()) - 1);
        for (auto *w = parentWidget(); w; w = w->parentWidget())
            if (auto *area = qobject_cast<QScrollArea *>(w)) {
                const QPoint middle = mapTo(area->widget(), chosenPlace().center());
                area->ensureVisible(middle.x(), middle.y(), 0, row);
                break;
            }
        update();
    }
    void focusInEvent(QFocusEvent *e) override {
        mark = std::max(mark, 0);
        QWidget::focusInEvent(e);
    }

  private:
    static constexpr int row = 46;
    QVector<Choice> choices;
    QVector<int> shown;
    QString picked;
    int mark = -1, under = -1;
    void hover(int index) {
        index = index < shown.size() ? index : -1;
        if (std::exchange(under, index) != index)
            update();
        setCursor(index < 0 ? Qt::ArrowCursor : Qt::PointingHandCursor);
    }
};

class DeviceCard final : public QAbstractButton {
  public:
    DeviceCard(const Screen &s, double k, std::shared_ptr<Artwork> a) : screen(s), scale(k), art(std::move(a)) {
        setCheckable(true);
        setAutoExclusive(true);
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover);
        setFixedHeight(228);
        setMinimumWidth(92);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        setProperty("profile", s.key);
        setAccessibleName(s.name);
    }
    int longestSide() const { return std::max(screen.width, screen.height); }
    void setPanel(int width, int height, bool landscape) {
        screen.width = width;
        screen.height = height;
        screen.landscape = landscape;
    }
    void setPreviewScale(double value) {
        scale = value;
        update();
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QRectF r(rect());
        p.setPen(Qt::NoPen);
        p.setBrush(faded(t.ink, isChecked() ? .1 : underMouse() ? .05 : 0));
        p.drawRoundedRect(r, 12, 12);
        if (hasFocus()) {
            p.setPen(QPen(faded(t.ink, .4), 1.4));
            p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(r.adjusted(1, 1, -1, -1), 12, 12);
        }
        // All devices share one scale, so they compare like on a table.
        const auto [shorter, longer] = std::minmax(screen.width, screen.height);
        double w = (screen.landscape ? longer : shorter) * scale, h = (screen.landscape ? shorter : longer) * scale;
        const double fit = std::min(1., (r.width() - 16) / w); // unless a card of a narrow window is narrower than that
        w *= fit;
        h *= fit;
        drawDevice(p, {r.center().x() - w / 2, 160 - h, w, h}, screen, isChecked() ? art.get() : nullptr);
        p.setFont(type(13, 600));
        p.setPen(isChecked() ? t.ink : t.soft);
        p.drawText(QRectF(4, 176, r.width() - 8, 20), Qt::AlignCenter,
                   QFontMetricsF(p.font()).elidedText(screen.name, Qt::ElideRight, r.width() - 8));
        p.setFont(type(12));
        p.setPen(t.soft);
        p.drawText(QRectF(4, 196, r.width() - 8, 18), Qt::AlignCenter,
                   screen.key == "custom" ? "自己定尺寸" : QString("%1 × %2").arg(screen.width).arg(screen.height));
    }

  private:
    Screen screen;
    double scale;
    std::shared_ptr<Artwork> art;
};

// 浅色、深色，或者跟着电脑。画一个小屏幕，看图就知道选的是什么。
class LookCard final : public QAbstractButton {
  public:
    enum Look { Light, Dark, Both };
    LookCard(const QString &name, Look l, bool on) : look(l) {
        setText(name);
        setAccessibleName(name);
        setCheckable(true);
        setAutoExclusive(true);
        setChecked(on);
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover);
        setFixedHeight(204);
        setMinimumWidth(110);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QRectF r(rect()), screen(r.center().x() - 34, 14, 68, 122);
        if (underMouse() || hasFocus()) {
            p.setPen(hasFocus() ? QPen(faded(t.ink, .4), 1.4) : QPen(Qt::NoPen));
            p.setBrush(faded(t.ink, underMouse() ? .05 : 0));
            p.drawRoundedRect(r.adjusted(1, 1, -1, -1), 12, 12);
        }
        const auto draw = [&](bool dark) {
            QPainterPath glass;
            glass.addRoundedRect(screen, 12, 12);
            p.fillPath(glass, dark ? QColor(22, 23, 28) : QColor(242, 243, 247));
            const QColor plate = dark ? QColor(48, 50, 57) : QColor(Qt::white), ink = dark ? QColor(236, 238, 242) : QColor(38, 42, 50);
            p.setPen(Qt::NoPen);
            p.setBrush(ink);
            p.drawRoundedRect(QRectF(screen.x() + 9, screen.y() + 16, 26, 5), 2.5, 2.5);
            const QColor marks[]{QColor(52, 132, 246), QColor(52, 199, 89), QColor(255, 149, 0)};
            for (int i = 0; i < 3; ++i) {
                const QRectF line(screen.x() + 7, screen.y() + 29 + i * 26, screen.width() - 14, 21);
                p.setBrush(plate);
                p.drawRoundedRect(line, 5, 5);
                p.setBrush(marks[i]);
                p.drawRoundedRect(QRectF(line.x() + 5, line.y() + 6, 9, 9), 2.5, 2.5);
                p.setBrush(faded(ink, .55));
                p.drawRoundedRect(QRectF(line.x() + 18, line.y() + 9, 22 - 4 * i, 3), 1.5, 1.5);
            }
        };
        draw(look == Dark);
        if (look == Both) { // 右下一半是深色
            p.save();
            p.setClipPath([&] {
                QPainterPath half;
                half.addPolygon(QPolygonF{{screen.right() + 1, screen.y() - 1}, {screen.right() + 1, screen.bottom() + 1}, {screen.x() - 1, screen.bottom() + 1}});
                half.closeSubpath();
                return half;
            }());
            draw(true);
            p.restore();
        }
        p.setPen(QPen(faded(t.ink, .25), 1));
        p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(screen.adjusted(-.5, -.5, .5, .5), 12, 12);
        p.setFont(type(13, isChecked() ? 600 : 500));
        p.setPen(isChecked() ? t.ink : t.soft);
        p.drawText(QRectF(0, 143, r.width(), 20), Qt::AlignCenter, text());
        const QRectF dot(r.center().x() - 10, 169, 20, 20);
        if (isChecked()) {
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(10, 122, 255));
            p.drawEllipse(dot);
            drawGlyph(p, "check", dot.adjusted(3.5, 3.5, -3.5, -3.5), Qt::white);
        } else {
            p.setPen(QPen(t.faint, 1.4));
            p.drawEllipse(dot.adjusted(1, 1, -1, -1));
        }
    }

  private:
    Look look;
};

// 一格一格的滑杆，两头是小的 A 和大的 A。
class SizeSlider final : public QWidget {
  public:
    std::function<void(int)> changed;
    SizeSlider(const QString &name, int count, int now) : steps(count), value(now) {
        setAccessibleName(name);
        setFocusPolicy(Qt::StrongFocus);
        setCursor(Qt::PointingHandCursor);
        setFixedHeight(52);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    }
    void choose(int next) {
        next = std::clamp(next, 0, steps - 1);
        if (std::exchange(value, next) == next)
            return;
        update();
        if (changed)
            changed(value);
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(t.soft);
        p.setFont(type(13, 600));
        p.drawText(QRectF(Group::inset, 0, 24, height()), Qt::AlignLeft | Qt::AlignVCenter, "A");
        p.setFont(type(23, 600));
        p.drawText(QRectF(width() - Group::inset - 30, 0, 30, height()), Qt::AlignRight | Qt::AlignVCenter, "A");
        const double y = height() / 2.;
        p.setPen(QPen(faded(t.ink, .3), 1.6, Qt::SolidLine, Qt::RoundCap));
        p.drawLine(QPointF(at(0), y), QPointF(at(steps - 1), y));
        for (int i = 0; i < steps; ++i)
            p.drawLine(QPointF(at(i), y - 4), QPointF(at(i), y + 4));
        const QPointF knob(at(value), y);
        p.setPen(Qt::NoPen);
        for (int i = 4; i > 0; --i) {
            p.setBrush(QColor(0, 0, 0, 14));
            p.drawEllipse(knob + QPointF(0, 1.5), 12. + i, 12. + i);
        }
        p.setBrush(Qt::white);
        p.drawEllipse(knob, 12, 12);
        if (hasFocus()) {
            p.setPen(QPen(QColor(24, 104, 214), 2));
            p.setBrush(Qt::NoBrush);
            p.drawEllipse(knob, 13, 13);
        }
    }
    void mousePressEvent(QMouseEvent *e) override { choose(nearest(e->position().x())); }
    void mouseMoveEvent(QMouseEvent *e) override {
        if (e->buttons() & Qt::LeftButton)
            choose(nearest(e->position().x()));
    }
    void keyPressEvent(QKeyEvent *e) override {
        const int step = e->key() == Qt::Key_Left ? -1 : e->key() == Qt::Key_Right ? 1 : 0;
        if (!step)
            return QWidget::keyPressEvent(e);
        choose(value + step);
    }

  private:
    int steps, value;
    double at(int index) const { return 58 + (width() - 122.) * index / (steps - 1); }
    int nearest(double x) const { return qRound((x - at(0)) / (at(1) - at(0))); }
};
