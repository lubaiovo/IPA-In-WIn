// “环境检查”页：苹果的系统文件、这台电脑，和一次真正的试运行。
// 这里不会自己开始下载，也不会拦住应用启动，都要用户点了按钮才做。
#include "job_bar.h"
#include "pages.h"
#include "window.h"
#include <QtWidgets>

namespace {
constexpr std::array<std::pair<const char *, const char *>, 6> computer{{{"program", "程序文件"},
                                                                         {"windows", "Windows"},
                                                                         {"processor", "处理器"},
                                                                         {"graphics", "显卡"},
                                                                         {"memory", "内存"},
                                                                         {"disk", "磁盘"}}};

// 靠形状也能分清的标记，不只靠颜色。
class Mark final : public QWidget {
  public:
    explicit Mark(int size) { setFixedSize(size, size); }
    void set(Check::State s, bool wait) {
        state = s;
        waiting = wait;
        setAccessibleName(wait ? "正在检查" : s == Check::Good ? "正常" : s == Check::Advice ? "请留意" : s == Check::Blocked ? "需要处理" : "没有查出来");
        update();
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QRectF r = QRectF(rect()).adjusted(1, 1, -1, -1);
        const QRectF inside = r.adjusted(r.width() * .2, r.height() * .2, -r.width() * .2, -r.height() * .2);
        if (waiting || state == Check::Unknown) {
            p.setPen(QPen(t.faint, 1.5));
            p.drawEllipse(r);
            return drawGlyph(p, "more", inside, t.faint);
        }
        const QColor color = state == Check::Good ? t.good : state == Check::Advice ? t.warn : t.danger;
        p.setPen(Qt::NoPen);
        p.setBrush(faded(color, .18));
        p.drawEllipse(r);
        if (state == Check::Advice) { // 感叹号
            p.setPen(QPen(color, r.width() * .1, Qt::SolidLine, Qt::RoundCap));
            p.drawLine(QPointF(r.center().x(), r.y() + r.height() * .27), QPointF(r.center().x(), r.y() + r.height() * .55));
            p.drawPoint(QPointF(r.center().x(), r.y() + r.height() * .74));
        } else
            drawGlyph(p, state == Check::Good ? "check" : "close", inside, color);
    }

  private:
    Check::State state = Check::Unknown;
    bool waiting = false;
};

class Track final : public QWidget {
  public:
    Track() { setFixedHeight(6); }
    void set(double part) {
        share = part;
        setAccessibleDescription(part < 0 ? QString() : QString("%1%").arg(int(part * 100)));
        update();
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        p.setBrush(faded(t.ink, .14));
        p.drawRoundedRect(rect(), 3, 3);
        if (share > 0) {
            p.setBrush(t.ink);
            p.drawRoundedRect(QRectF(0, 0, std::max(6., width() * std::min(share, 1.)), 6), 3, 3);
        }
    }

  private:
    double share = -1;
};

QString day(const QDateTime &when) { return when.date().toString("yyyy年M月d日"); }

// 最多三行：第几步，做了多少，网络怎么样。
QString describe(const SetupJob &job) {
    const auto &now = job.progress();
    if (job.stopping())
        return "正在停下，会先清理已解压到一半的文件。";
    QStringList numbers;
    if (now.done > 0 || now.total > 0)
        numbers << formatSize(now.done) + (now.total > 0 ? " / " + formatSize(now.total) : QString());
    if (now.speed > 0)
        numbers << formatSize(qint64(now.speed)) + "/秒";
    if (now.total > 0)
        numbers << remainingTime(now.total - now.done, now.speed);
    numbers.removeAll({});
    QStringList lines{now.steps ? QString("第 %1 步，共 %2 步：%3").arg(now.step).arg(now.steps).arg(now.text) : now.text};
    if (!numbers.isEmpty())
        lines << numbers.join("，");
    if (!now.note.isEmpty())
        lines << now.note;
    return lines.join('\n');
}
double share(const SetupJob &job) {
    return job.progress().total > 0 ? double(job.progress().done) / job.progress().total : -1;
}

qint64 spaceNeeded(const SystemFiles &files) { return preparingBytes + firmwareBytes - std::min(files.downloaded, firmwareBytes); }

// 开始准备的按钮叫什么。下面的说明里提到它时，也用这个名字。
QString startText(const SystemFiles &files) {
    return files.needsCatalogue                     ? "补齐查询表"
           : files.restorable                         ? "补回来"
           : files.downloaded >= firmwareBytes       ? "继续准备"
           : files.downloaded > 0                    ? "接着下载并准备"
           : files.state == SystemFiles::Incomplete ? "重新下载并准备"
                                                     : "下载并准备";
}

// 系统文件没准备好时，说明少什么、会做什么、要多少空间。
QString explain(const SystemFiles &files, const std::optional<SetupJob::Result> &last, const QString &workspace) {
    QString text;
    if (files.needsCatalogue)
        text = "内核查询表缺失或损坏。点“补齐查询表”，有本地固件就用它，否则只从苹果官网下载约 18 MB。"
               "不用重新下载完整固件，也不会重建系统目录。";
    else if (files.restorable)
        text = QString("少了 %1 个小文件，可以直接补回来，不用联网。").arg(files.missing.size());
    else {
        const qint64 need = spaceNeeded(files), room = freeSpace(workspace);
        const bool downloaded = need == preparingBytes;
        text = files.state == SystemFiles::Absent
                   ? QString("应用要靠它们才能打开，只需要准备一次。")
                   : QString("不完整，有 %1 个文件缺少或损坏，需要重新准备。新的一套准备好以后，才会删掉现在这一套。").arg(files.missing.size());
        text += "\n" + (downloaded ? "固件已经下载好了，点“" + startText(files) + "”，会从里面解出需要的部分。"
                                   : "点“" + startText(files) + "”，会从苹果官网下载 iOS 17.3.1 固件（" + formatSize(firmwareBytes) +
                                         (files.downloaded > 0 ? "，已经下载了 " + formatSize(files.downloaded) : QString()) +
                                         "），再解出需要的部分。可以随时停下，下次接着下。");
        text += "\n过程中需要 " + formatSize(need) + " 空闲空间" +
                (downloaded ? QString() : "（用已有的固件只要 " + formatSize(preparingBytes) + "）");
        if (room >= 0)
            text += "，" + driveName(workspace) + "现在还剩 " + formatSize(room);
        if (room >= 0 && room < need)
            text += "，还差 " + formatSize(need - room) + "。请先腾出空间，或者把整个文件夹移到空间更大的磁盘里";
        text += "。准备好以后约占 15 GB。";
    }
    if (last && last->kind == SetupJob::Result::Done)
        return "准备程序说已经做完，但检查下来还不完整。\n\n" + text;
    return last ? last->text + "\n\n" + text : text;
}
} // namespace

// 打开窗口的时候，或者用户要求重新看的时候。
void Studio::lookAtSystemFiles() {
    readSystemFiles();
    // 上次是因为空间不够才停下的。现在腾出来了，就不必再提。
    if (const auto &last = setup.result();
        last && (last->code == "NO_SPACE" || last->code == "DISK_FULL") &&
        freeSpace(lib.workspace) >= (setup.ownFirmware() ? preparingBytes : spaceNeeded(*systemFiles)))
        setup.forget();
    renewSetup();
}
void Studio::readSystemFiles() {
    systemFiles = inspectSystemFiles(lib.workspace);
    if (systemFiles->state == SystemFiles::Ready && !setup.running())
        setup.forget(); // 以后再缺文件，和这一次准备的结果没有关系
}

void Studio::setupEnded() {
    if (!entries.isEmpty())
        queueGraphics();
    startPreparation();
    const bool done = setup.result()->kind == SetupJob::Result::Done;
    readSystemFiles();
    if (done && systemFiles->state == SystemFiles::Ready) // 脚本说做完了还不算，要自己再看一遍
        toast->say("系统文件准备好了，现在可以打开应用");
    checkedAt = {};
    checksChanged = checking;
    if (renewEnvironment)
        inspectEnvironment();
    renewSetup();
}

// 试运行通过时用的是哪些东西。其中任何一样换了，就不能再说“已确认”。
QString Studio::trialStamp() const {
    QStringList parts;
    for (const QString name : {"native/Release/ipa-runner.exe", "native-guest/IPAShim.dylib"}) {
        const QFileInfo file(lib.workspace + "/.build/" + name);
        parts << QString("%1-%2").arg(file.size()).arg(file.lastModified().toSecsSinceEpoch());
    }
    if (systemFiles)
        parts << QString("%1-%2").arg(systemFiles->bytes).arg(systemFiles->prepared.isValid() ? systemFiles->prepared.toSecsSinceEpoch() : 0);
    for (const auto &check : checks)
        if (!check.stamp.isEmpty())
            parts << check.stamp;
    return parts.join('|');
}

void Studio::trialEnded() {
    if (const auto &outcome = trial.result(); outcome && outcome->decided) {
        if (outcome->passed)
            state["trial"] = QJsonObject{{"when", QDateTime::currentDateTime().toString(Qt::ISODate)},
                                         {"text", outcome->text},
                                         {"stamp", trialStamp()}};
        else
            state.remove("trial");
        persist();
    }
    renewSetup();
}

void Studio::inspectEnvironment() {
    if (checking || trial.running())
        return;
    checking = true;
    checksChanged = false;
    checks.clear();
    checkedAt = {};
    readSystemFiles();
    const auto report = [this](const Check &check) {
        QMetaObject::invokeMethod(this, [this, check] {
            if (!checksChanged) {
                checks << check;
                renewSetup();
            }
        });
    };
    try {
        const Surroundings where{lib.workspace, lib.devicePath(state), QCoreApplication::applicationFilePath()};
        checker = std::jthread([this, where, report](std::stop_token stop) {
            bool complete = true;
            try {
                inspectComputer(where, report, [stop] { return stop.stop_requested(); });
            } catch (const std::exception &) {
                complete = false;
            }
            QMetaObject::invokeMethod(this, [this, complete] {
                checking = false;
                // A different device or a completed setup invalidates even a check still in flight.
                if (checksChanged) {
                    checks.clear();
                    if (renewEnvironment)
                        return inspectEnvironment();
                } else if (complete)
                    checkedAt = QDateTime::currentDateTime();
                renewSetup();
            });
        });
    } catch (const std::exception &e) {
        checking = false;
        toast->say("无法开始环境检查。请再试一次；还是不行的话，把详细信息发给开发者：" + QString::fromUtf8(e.what()));
    }
    renewSetup();
}

void Studio::prepareSystemFiles(const QString &firmware) {
    if (cleaning)
        return toast->say("请等清理完成再准备系统文件");
    using Mode = SetupJob::Mode;
    auto mode = Mode::Prepare;
    if (systemFiles && systemFiles->state == SystemFiles::Incomplete)
        mode = systemFiles->needsCatalogue ? Mode::RepairCatalogue : systemFiles->restorable ? Mode::RestoreLocal : Mode::Replace;
    stopPreparation();
    setup.start(lib.workspace, firmware, mode);
}

// 系统文件和检查结果有变化时，把正在显示它们的地方都更新一遍。
void Studio::renewSetup() {
    const bool missing = systemFiles && systemFiles->state != SystemFiles::Ready;
    if (renewEnvironment) {
        renewEnvironment();
        setupBar->hide(); // 这一页上写得更详细
    } else if (height() < roomForBars && !installBar->isHidden())
        setupBar->hide(); // 两条都显示的话，应用库就看不见了
    else if (setup.running())
        setupBar->say(JobBar::Working, "正在准备系统文件", describe(setup).replace('\n', "，"), share(setup), "查看");
    else if (missing && setup.result() && setup.result()->kind == SetupJob::Result::Failed)
        setupBar->say(JobBar::Asking, "系统文件没有准备好", setup.result()->text, -1, "去处理");
    else if (missing && !entries.isEmpty() && systemFiles->state == SystemFiles::Absent)
        setupBar->say(JobBar::Asking, "还没有准备 iOS 系统文件，应用打不开", "它们要从苹果官网下载，只需要准备一次", -1, "去准备");
    else if (missing && !entries.isEmpty())
        setupBar->say(JobBar::Asking, "系统文件不完整，应用可能打不开", QString("少了 %1 个文件").arg(systemFiles->missing.size()), -1, "去处理");
    else
        setupBar->hide();
    explainEmpty();
}

Page *Studio::environmentPage() {
    auto *page = new Page;

    auto *top = new QWidget;
    auto *summary = new QHBoxLayout(top);
    summary->setContentsMargins(Group::inset, 16, Group::inset, 16);
    summary->setSpacing(16);
    auto *sign = new Mark(40);
    auto *verdict = words({}, 20, 600), *reason = words({}, 14, 400, "soft");
    auto *texts = new QVBoxLayout;
    texts->setSpacing(3);
    texts->addWidget(verdict);
    texts->addWidget(reason);
    auto *copy = new Button("复制检查结果", Button::Ghost);
    auto *again = new Button("重新检查", Button::Plate);
    summary->addWidget(sign, 0, Qt::AlignTop);
    summary->addLayout(texts, 1);
    summary->addWidget(copy, 0, Qt::AlignTop);
    summary->addWidget(again, 0, Qt::AlignTop);
    page->put(top);

    const auto marked = [page](const QString &name, QWidget *control = nullptr) {
        const auto row = page->row(name, " ", control);
        auto *mark = new Mark(24);
        row.line->insertWidget(0, mark, 0, Qt::AlignTop);
        row.line->setSpacing(16);
        return std::pair{row, mark};
    };
    page->heading("系统文件");
    const auto [system, systemMark] = marked("iOS 17.3.1 系统文件");
    auto *track = new Track;
    auto *download = new Button({}, Button::Primary), *choose = new Button("选择已有的固件…", Button::Plate),
         *address = new Button("复制下载地址", Button::Ghost), *halt = new Button("停止", Button::Plate);
    choose->setToolTip("iPhone 15 Pro Max 的 iOS 17.3.1 固件，文件名是\niPhone16,2_17.3.1_21D61_Restore.ipsw");
    auto *terms = words("系统文件由你自己从苹果取得，使用时要遵守苹果的软件许可协议，该协议对在非苹果设备上使用有限制。"
                        "请不要把准备好的文件转发给别人。本项目与苹果公司无关。", 12, 400, "soft");
    auto *below = new QVBoxLayout; // 和上面的文字对齐
    below->setContentsMargins(Group::inset + 40, 0, Group::inset, 14);
    below->setSpacing(12);
    auto *line = new QHBoxLayout;
    line->setSpacing(10);
    line->addWidget(download);
    line->addWidget(choose);
    line->addWidget(address);
    line->addWidget(halt);
    line->addStretch();
    below->addWidget(track);
    below->addLayout(line);
    below->addWidget(terms);
    static_cast<QVBoxLayout *>(system.whole->layout())->addLayout(below);

    page->heading("这台电脑");
    QList<std::pair<QString, std::pair<Page::Row, Mark *>>> rows;
    for (const auto &[id, name] : computer)
        rows.append({QString(id), marked(name)});

    page->heading("试运行");
    auto *attempt = new Button({}, Button::Plate);
    const auto [run, runMark] = marked("打开测试应用", attempt);
    page->flow->addStretch();

    connect(again, &QAbstractButton::clicked, this, [this] {
        lookAtSystemFiles();
        inspectEnvironment();
    });
    connect(copy, &QAbstractButton::clicked, this, [this] {
        QApplication::clipboard()->setText(environmentReport());
        toast->say("已复制，可以直接粘贴给别人看");
    });
    connect(download, &QAbstractButton::clicked, this, [this] { prepareSystemFiles({}); });
    connect(choose, &QAbstractButton::clicked, this, [this] {
        const auto file = QFileDialog::getOpenFileName(this, "选择 iPhone 15 Pro Max 的 iOS 17.3.1 固件",
                                                       QStandardPaths::writableLocation(QStandardPaths::DownloadLocation), "iOS 固件 (*.ipsw)");
        if (!file.isEmpty())
            prepareSystemFiles(file);
    });
    connect(address, &QAbstractButton::clicked, this, [this] {
        QApplication::clipboard()->setText(firmwareAddress);
        toast->say("已复制。用浏览器下载好以后，点“选择已有的固件…”", 6000);
    });
    connect(halt, &QAbstractButton::clicked, this, [this] { setup.stop(); });
    connect(attempt, &QAbstractButton::clicked, this, [this] {
        if (cleaning)
            return toast->say("请等清理完成再试运行");
        trial.running() ? trial.stop() : trial.start(lib.workspace);
        renewSetup();
    });

    renewEnvironment = [=, this] {
        const auto files = systemFiles.value_or(SystemFiles{});
        const bool ready = files.state == SystemFiles::Ready, busy = setup.running();

        // 系统文件
        system.detail->setText(busy ? describe(setup)
                               : !ready ? explain(files, setup.result(), lib.workspace)
                               : files.recorded ? "齐全，" + day(files.prepared) + "准备，占用 " + formatSize(files.bytes) + "。"
                                                : "文件都在，占用 " + formatSize(files.bytes) + "。这一套没有准备记录，所以没有核对大小。");
        systemMark->set(ready ? Check::Good : Check::Blocked, busy);
        track->setVisible(busy);
        track->set(share(setup));
        download->setVisible(!busy && !ready);
        download->setText(startText(files));
        choose->setVisible(!busy && !ready && !files.restorable);
        address->setVisible(!busy && !ready && !files.restorable && !files.needsCatalogue && files.downloaded < firmwareBytes);
        halt->setVisible(busy);
        halt->setEnabled(!setup.stopping());
        terms->setVisible(!ready && !files.restorable);

        // 这台电脑
        QStringList blocked, noted, unknown;
        if (!ready)
            blocked << "系统文件";
        for (const auto &[id, row] : rows) {
            const auto it = std::find_if(checks.cbegin(), checks.cend(), [&, id = id](const Check &c) { return c.id == id; });
            const bool known = it != checks.cend();
            row.second->set(known ? it->state : Check::Unknown, !known && checking);
            row.first.detail->setText(known ? it->text : checking ? "正在检查" : "还没有检查");
            const QString name = row.first.name->text();
            if (!known || it->state == Check::Unknown)
                unknown << name;
            else if (it->state != Check::Good)
                (it->state == Check::Blocked ? blocked : noted) << name;
        }

        // 试运行。上次通过的结论，只在运行器、系统文件和显卡都没换过时才算数。
        const auto kept = state.value("trial").toObject();
        const auto when = QDateTime::fromString(kept.value("when").toString(), Qt::ISODate);
        const auto &outcome = trial.result();
        const bool failed = outcome && outcome->decided && !outcome->passed, comparing = checking && when.isValid();
        const bool passed = !failed && !checking && when.isValid() && kept.value("stamp").toString() == trialStamp();
        runMark->set(failed ? Check::Blocked : passed ? Check::Good : Check::Unknown, trial.running() || comparing);
        run.detail->setText(trial.running()                   ? "正在打开，一般要十几秒，第一次会久一些。"
                            : outcome && !outcome->passed     ? outcome->text
                            : comparing                       ? "正在核对上次的结果"
                            : passed                          ? day(when) + "试运行过。" + kept.value("text").toString()
                            : ready                           ? "打开自带的测试应用，确认从打开到出现画面都正常。不弹窗口，不出声，也不联网。"
                                                              : "准备好系统文件以后，可以在这里确认应用能不能打开。");
        attempt->setText(trial.running() ? "停止" : outcome || passed ? "再试一次" : "试运行");
        attempt->setEnabled(trial.running() || (ready && !busy && !checking));

        // 总的结论，取第一条符合的。没有查出来的不能说成没问题。
        again->setEnabled(!checking && !trial.running());
        copy->setEnabled(!checking);
        const auto say = [&](Check::State mark, bool waiting, const QString &heading, const QString &detail) {
            sign->set(mark, waiting);
            verdict->setText(heading);
            reason->setText(detail);
        };
        const auto listed = [](const QStringList &names) { return names.join("、") + "。"; };
        if (checking)
            say(Check::Unknown, true, "正在检查", "大约需要几秒。不联网，也不改动你的文件。");
        else if (busy)
            say(Check::Unknown, true, "正在准备系统文件", "可以去做别的，离开这一页也会继续。");
        else if (!blocked.isEmpty())
            say(Check::Blocked, false, QString("有 %1 项需要先处理").arg(blocked.size()), listed(blocked) + "原因和办法写在下面。");
        else if (failed) {
            const auto rest = noted + unknown;
            say(Check::Blocked, false, "试运行没有成功",
                rest.isEmpty() ? QString("没有查出别的问题，请看下面“试运行”的说明。") : "请看下面“试运行”的说明，也看看：" + listed(rest));
        }
        else if (passed) {
            const auto rest = noted + unknown;
            say(Check::Good, false, "已确认能打开应用",
                when.date().toString("M月d日") + "试运行过，测试应用正常显示了画面。" +
                    (rest.isEmpty() ? QString() : QString("另有 %1 项请留意：").arg(rest.size()) + listed(rest)));
        } else if (!unknown.isEmpty())
            say(Check::Unknown, false, QString("有 %1 项没有查出来").arg(unknown.size()), listed(unknown) + "可以点下面的“试运行”确认。");
        else if (!noted.isEmpty())
            say(Check::Advice, false, QString("没有发现大问题，有 %1 项请留意").arg(noted.size()),
                listed(noted) + "想确认能不能用，可以点下面的“试运行”。");
        else
            say(Check::Good, false, "没有发现问题", "想再确认一下，可以点下面的“试运行”。");
    };
    return page;
}

QString Studio::environmentReport() const {
    QStringList lines{"IPA Studio 环境检查，" + checkedAt.toString("yyyy-MM-dd HH:mm")};
    const auto add = [&](const QString &name, Check::State state, const QString &text, const QString &detail) {
        const QString mark = state == Check::Good ? "正常" : state == Check::Advice ? "请留意" : state == Check::Blocked ? "需要处理" : "没有查出来";
        lines << "[" + mark + "] " + name + "：" + text;
        if (!detail.isEmpty())
            lines << "    " + QString(detail).replace('\n', "\n    ");
    };
    for (const auto &check : checks)
        add(check.name, check.state, check.text, check.detail);
    if (const auto &last = setup.result(); last && last->kind == SetupJob::Result::Failed)
        add("准备系统文件", Check::Blocked, last->text, last->code + " " + last->detail);
    if (const auto &outcome = trial.result())
        add("试运行", outcome->passed ? Check::Good : outcome->decided ? Check::Blocked : Check::Unknown, outcome->text, outcome->detail);
    for (const QString name : {"native/Release/ipa-runner.exe", "native-guest/IPAShim.dylib"}) {
        const QFileInfo file(lib.workspace + "/.build/" + name);
        lines << file.fileName() + "：" + QString::number(file.size()) + " 字节，" + file.lastModified().toString("yyyy-MM-dd HH:mm");
    }
    // 结果会发给别人看，不带上用户名和文件夹位置。报错里的路径常写成双反斜杠，也要换掉。
    QString text = lines.join('\n');
    for (const auto &[path, label] : {std::pair{lib.workspace, QString("应用库")}, std::pair{QDir::homePath(), QString("用户目录")}}) {
        const QString native = QDir::toNativeSeparators(path);
        for (const auto &spelling : {QString(native).replace('\\', "\\\\"), native, QDir::fromNativeSeparators(path)})
            text.replace(spelling, label, Qt::CaseInsensitive);
    }
    return text;
}
