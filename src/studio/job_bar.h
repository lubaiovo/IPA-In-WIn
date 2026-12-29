// 页面下面的横条：有事情在后台进行，应用库照常能用。
#pragma once
#include "widgets.h"
#include <QtWidgets>

class JobBar final : public QWidget {
  public:
    enum Look { Working, Asking };
    Button *action;
    explicit JobBar(const QString &name, QWidget *parent = nullptr) : QWidget(parent) {
        setFixedHeight(62);
        setAccessibleName(name);
        action = new Button({}, Button::Plate, {}, this);
        slide = new QVariantAnimation(this);
        slide->setStartValue(-.3);
        slide->setEndValue(1.);
        slide->setDuration(1500);
        slide->setLoopCount(-1);
        connect(slide, &QVariantAnimation::valueChanged, this, [this] { update(0, 0, width(), 4); });
        hide();
    }
    // part 从 0 到 1；还不知道总量时是负数。
    void say(Look l, const QString &heading, const QString &words, double part, const QString &button) {
        look = l;
        title = heading;
        detail = words;
        share = part;
        setToolTip(title + (detail.isEmpty() ? QString() : "\n" + detail));
        setAccessibleDescription(title + "，" + detail);
        if (action->text() != button) {
            action->setText(button);
            action->adjustSize();
        }
        place();
        const bool wander = look == Working && share < 0 && motion(1);
        if (wander != (slide->state() == QVariantAnimation::Running))
            wander ? slide->start() : slide->stop();
        show();
        update();
    }

  protected:
    void resizeEvent(QResizeEvent *) override { place(); }
    void hideEvent(QHideEvent *) override { slide->stop(); }
    void paintEvent(QPaintEvent *) override {
        const auto &t = theme();
        QPainter p(this);
        p.fillRect(rect(), faded(t.panel, t.dark ? .72 : .8));
        p.fillRect(QRectF(0, 0, width(), 1), t.line);
        if (look == Working) {
            const double from = share >= 0 ? 0 : slide->state() == QVariantAnimation::Running ? slide->currentValue().toDouble() : 0;
            const double length = share >= 0 ? std::min(share, 1.) : slide->state() == QVariantAnimation::Running ? .3 : 1;
            p.fillRect(QRectF(from * width(), 0, length * width(), 3), faded(t.ink, share >= 0 || length < 1 ? .85 : .3));
        }
        double x = 40;
        if (look == Asking) {
            drawGlyph(p, "warn", {x, 20, 22, 22}, t.warn);
            x += 34;
        }
        const double room = action->x() - 24 - x;
        const auto line = [&](double y, const QFont &font, const QColor &ink, const QString &text) {
            p.setFont(font);
            p.setPen(ink);
            p.drawText(QRectF(x, y, room, 20), Qt::AlignVCenter | Qt::TextSingleLine,
                       QFontMetricsF(font).elidedText(text, Qt::ElideRight, room));
        };
        line(detail.isEmpty() ? 21 : 12, type(14, 600), t.ink, title);
        line(32, type(13), t.soft, detail);
    }

  private:
    Look look = Working;
    QString title, detail;
    double share = -1;
    QVariantAnimation *slide;
    void place() { action->move(width() - 40 - action->width(), (height() - action->height()) / 2 + 1); }
};
