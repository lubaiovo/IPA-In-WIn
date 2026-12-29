// 设置里各页的积木：一列可以滚动的内容，由小标题、圆角的分组和组里一行行的项目组成。
#pragma once
#include "widgets.h"
#include <QtWidgets>
#include <utility>

inline QLabel *words(const QString &text, int px, int weight = 400, const char *tone = "plain") {
    auto *label = new QLabel(text);
    label->setTextFormat(Qt::PlainText);
    label->setFont(type(px, weight));
    label->setObjectName(tone); // "plain"、"soft" 或 "faint"，颜色见 themeSheet
    label->setWordWrap(true);
    return label;
}

// 放在一起的几行。行与行之间的线由它来画，隐藏的行不留线。
class Group final : public QWidget {
  public:
    static constexpr int inset = 18; // 文字离边缘多远
    Group() {
        setProperty("plate", true); // 里面的按钮要用别的底色，见 widgets.cpp 的 onPlate
        rows = new QVBoxLayout(this);
        rows->setContentsMargins(0, 0, 0, 0);
        rows->setSpacing(0);
    }
    void add(QWidget *row) { rows->addWidget(row); }

  protected:
    bool event(QEvent *e) override {
        if (e->type() == QEvent::LayoutRequest)
            update();
        return QWidget::event(e);
    }
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        p.setBrush(theme().plate);
        p.drawRoundedRect(rect(), 14, 14);
        bool first = true;
        for (int i = 0; i < rows->count(); ++i) {
            const auto *row = rows->itemAt(i)->widget();
            if (!row || row->isHidden())
                continue;
            if (!std::exchange(first, false))
                p.fillRect(inset, row->y(), width() - inset, 1, theme().line);
        }
    }

  private:
    QVBoxLayout *rows;
};

class Page final : public QScrollArea {
  public:
    QVBoxLayout *flow;
    Page() {
        setWidgetResizable(true);
        setFrameShape(QFrame::NoFrame);
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        auto *page = new QWidget;
        flow = new QVBoxLayout(page);
        flow->setSpacing(0);
        setWidget(page);
        // 右边总是空出一样宽，有没有滚动条都对齐。
        connect(verticalScrollBar(), &QScrollBar::rangeChanged, this, [this](int, int most) {
            flow->setContentsMargins(0, 0, most > 0 ? gap : gap + verticalScrollBar()->sizeHint().width(), 48);
        });
        flow->setContentsMargins(0, 0, gap + verticalScrollBar()->sizeHint().width(), 48);
    }
    // 接下来的几行另成一组。
    void split(int gap = 22) {
        if (open)
            flow->addSpacing(gap);
        open = nullptr;
    }
    void heading(const QString &text) {
        split(26);
        auto *label = words(text, 13, 600, "soft");
        label->setContentsMargins(Group::inset, 0, Group::inset, 0);
        flow->addWidget(label);
        flow->addSpacing(8);
    }
    // 写在一组下面的说明。
    QLabel *note(const QString &text) {
        flow->addSpacing(open ? 8 : 0);
        auto *label = words(text, 12, 400, "soft");
        label->setContentsMargins(Group::inset, 0, Group::inset, 0);
        flow->addWidget(label);
        flow->addSpacing(20);
        open = nullptr;
        return label;
    }
    Group *group() {
        if (!open)
            flow->addWidget(open = new Group);
        return open;
    }
    // 不是一行字加一个控件的内容，比如几张卡片。
    void put(QWidget *content) { group()->add(content); }

    struct Row {
        QWidget *whole;
        QLabel *name, *detail;
        QHBoxLayout *line;
    };
    static Row make(const QString &name, const QString &detail, QWidget *control = nullptr) {
        Row row{new QWidget, words(name, 15, 500), words(detail, 13, 400, "soft"), new QHBoxLayout};
        auto *outer = new QVBoxLayout(row.whole);
        outer->setContentsMargins(0, 0, 0, 0);
        outer->setSpacing(0);
        row.line->setContentsMargins(Group::inset, 11, Group::inset, 11);
        row.line->setSpacing(24);
        auto *texts = new QVBoxLayout;
        texts->setSpacing(3);
        texts->addWidget(row.name);
        texts->addWidget(row.detail);
        if (detail.isEmpty()) // showing it here, before the page holds it, would open a window of its own
            row.detail->hide();
        row.line->addLayout(texts, 1);
        if (control)
            row.line->addWidget(control, 0, Qt::AlignVCenter);
        outer->addLayout(row.line);
        row.whole->setMinimumHeight(50);
        return row;
    }
    Row row(const QString &name, const QString &detail, QWidget *control = nullptr) {
        const Row made = make(name, detail, control);
        put(made.whole);
        return made;
    }
    // 右边是一个值，不能改。
    void fact(const QString &name, const QString &value) {
        auto *label = words(value, 14, 400, "soft");
        label->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        const Row made = row(name, {});
        made.line->addWidget(label, 2);
    }

  private:
    static constexpr int gap = 14;
    Group *open = nullptr;
};
