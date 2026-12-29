// 设置里的几页：网络、显示与亮度、辅助功能、语言与地区、日期与时间、定位、照片、界面和关于本机，还有从它们点进去的选择列表。
// 文件里没有的项目跟随这台电脑（语言、地区、时区、深浅色）或地区的习惯（小时制、温度等），启动时才定下来，
// 见 Library::launchSettings。有哪些值见 native/src/display_settings.cpp 的 load_device_settings。
#include "settings_widgets.h"
#include "shelf.h"
#include "window.h"
#include <QtWidgets>
#include <array>

namespace {
// UIKit 的十二档字号，和每一档里正文的大小（点）。
constexpr std::array<std::pair<const char *, int>, 12> sizes{{{"XS", 14}, {"S", 15}, {"M", 16}, {"L", 17}, {"XL", 19}, {"XXL", 21}, {"XXXL", 23},
                                                               {"AccessibilityM", 28}, {"AccessibilityL", 33}, {"AccessibilityXL", 40},
                                                               {"AccessibilityXXL", 47}, {"AccessibilityXXXL", 53}}};
constexpr int usual = 3;
int sizeIndex(const QString &name) {
    for (int i = 0; i < int(sizes.size()); ++i)
        if (name == sizes[i].first)
            return i;
    return usual;
}
QString sizeText(int index) {
    return QString("正文 %1 点%2").arg(sizes[index].second).arg(index == usual ? "，默认" : index > 6 ? "，辅助功能的大字" : "");
}
constexpr std::array days{"星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六"};
QString languageNames(const QJsonArray &languages) {
    QStringList names;
    for (const auto &one : languages)
        names << languageName(one.toString());
    return names.join("、");
}
QJsonValue orAbsent(const QString &value) { return value.isEmpty() ? QJsonValue() : QJsonValue(value); }
} // namespace

// 重新生成打开着的这一页：等点它的那个控件把动画放完。
void Studio::renewPage(Page *page) {
    QTimer::singleShot(motion(190), page, [this] { openPage(pageName); });
}

// 几个固定的值里选一个，或者跟随地区：文件里没有这一项。
Segments *Studio::regional(Page *page, const Scope &scope, const QString &name, const QString &key, const QList<QPair<QString, QString>> &choices) {
    auto *segments = new Segments(QList<QPair<QString, QString>>{{"", "跟随地区"}} + choices, readObject(scope.path).value(key).toString());
    segments->setAccessibleName(name);
    segments->changed = [this, path = scope.path, key](const QString &v) { change(path, {{key, orAbsent(v)}}); };
    page->row(name, {}, segments);
    return segments;
}
void Studio::flag(Page *page, const Scope &scope, const QString &name, const QString &detail, const QString &key) {
    auto *toggle = new Toggle(name, readObject(scope.path).value(key).toBool());
    connect(toggle, &QAbstractButton::toggled, this, [this, path = scope.path, key](bool on) { change(path, {{key, on ? QJsonValue(true) : QJsonValue()}}); });
    page->row(name, detail, toggle);
}
Link *Studio::link(Page *page, const QString &name, const QString &value, const QString &target) {
    auto *line = new Link(name, value);
    connect(line, &QAbstractButton::clicked, this, [this, target] { openPage(target); });
    page->put(line);
    return line;
}

Page *Studio::networkPage() {
    auto owner = std::make_unique<Page>();
    auto *page = owner.get();
    auto *net = new Toggle("允许应用联网", state.value("network").toBool(true));
    connect(net, &QAbstractButton::toggled, this, [this](bool on) {
        state["network"] = on;
        if (persist())
            toast->say("已保存，下次打开应用时生效", 2200);
    });
    page->row("允许应用联网", "对所有应用生效", net);
    page->note("关掉以后，应用会以为没有网络。有些联网游戏会检查运行环境，可能拒绝登录甚至处罚账号，请不要用重要的账号。");
    page->flow->addStretch();
    return owner.release();
}

void Studio::setInputOption(Page *page, const QString &key, const QJsonValue &value) {
    const auto before = state;
    state.insert(key, value);
    if (persist())
        toast->say("已保存，下次启动应用时生效", 2200);
    else {
        state = before;
        renewPage(page);
    }
}

// The microphone and the camera of this PC.
Page *Studio::sensePage(const QString &name) {
    auto owner = std::make_unique<Page>();
    auto *page = owner.get();
    page->heading("访问权限");
    const bool ask = state.value(name) == "ask";
    const QString when = name == "camera" ? "应用请求使用相机时" : "应用请求使用麦克风时";
    auto *access = new Segments({{"ask", "询问"}, {"deny", "不允许"}}, ask ? "ask" : "deny");
    access->setAccessibleName(when);
    access->changed = [this, page, name](const QString &v) {
        setInputOption(page, name, v == "ask" ? QJsonValue(v) : QJsonValue::Undefined);
    };
    page->row(when, "选“询问”，应用每次打开后第一次要用时会问你。", access);
    page->note(name == "camera" ? "相机开着时，窗口标题栏会写“相机开启”。应用看到的是这台电脑的第一个摄像头，画面 640 × 480；摄像头有 1280 × 720 的，用过一次后再打开应用就能选到。这台电脑没有摄像头时，应用会以为手机没有相机。"
                                : "录音时，窗口标题栏会写“正在录音”。边放边录可以用，实时语音通话还不稳定。");
    page->flow->addStretch();
    return owner.release();
}

Page *Studio::displayPage(const Scope &scope) {
    auto owner = std::make_unique<Page>();
    auto *page = owner.get();
    const auto cfg = readObject(scope.path);
    page->heading("外观");
    auto *stage = new QWidget;
    auto *looks = new QHBoxLayout(stage);
    looks->setContentsMargins(14, 10, 14, 6);
    const QString look = cfg.value("interface_style").toString();
    struct {
        const char *name, *value;
        LookCard::Look look;
    } const cards[]{{"浅色", "light", LookCard::Light}, {"深色", "dark", LookCard::Dark}, {"跟随这台电脑", "", LookCard::Both}};
    for (const auto &one : cards) {
        auto *card = new LookCard(one.name, one.look, look == one.value);
        looks->addWidget(card);
        connect(card, &QAbstractButton::clicked, this,
                [this, path = scope.path, value = QString(one.value)] { change(path, {{"interface_style", orAbsent(value)}}); });
    }
    page->put(stage);
    page->note("只有应用支持深色时才会变化。IPA Studio 自己的外观在“界面”里更改。");

    page->heading("文字");
    const int size = sizeIndex(cfg.value("text_size").toString());
    const auto text = page->row("文字大小", sizeText(size));
    auto *slider = new SizeSlider("文字大小", int(sizes.size()), size);
    auto *sample = words("应用里的字会有这么大", sizes[size].second);
    sample->setAlignment(Qt::AlignCenter);
    sample->setFixedHeight(72);
    sample->setWordWrap(false);
    sample->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    auto *below = static_cast<QVBoxLayout *>(text.whole->layout());
    below->addWidget(slider);
    below->addWidget(sample);
    slider->changed = [this, path = scope.path, sample, said = text.detail](int index) {
        sample->setFont(type(sizes[index].second));
        said->setText(sizeText(index));
        change(path, {{"text_size", index == usual ? QJsonValue() : QJsonValue(sizes[index].first)}});
    };
    flag(page, scope, "粗体文本", {}, "bold_text");
    page->note("有的应用自己定字号和粗细，不理会这两项。");

    page->heading("画面");
    // What this monitor can show, the usual rates below it, and whatever is set already.
    const int rate = cfg.value("refresh_hz").toInt(60);
    QList<int> rates{60, 120, qRound(screen() ? screen()->refreshRate() : 60.), rate};
    std::sort(rates.begin(), rates.end());
    rates.erase(std::unique(rates.begin(), rates.end()), rates.end());
    rates.removeIf([](int r) { return r < 24 || r > 240; });
    QList<QPair<QString, QString>> choices;
    for (int r : rates)
        choices.append({QString::number(r), QString::number(r) + " Hz"});
    auto *hz = new Segments(choices, QString::number(rate));
    hz->setAccessibleName("屏幕刷新率");
    hz->changed = [this, path = scope.path](const QString &v) { change(path, {{"refresh_hz", v.toInt()}}); };
    page->row("屏幕刷新率", "越高越流畅，也越费电。超过显示器本身的刷新率没有用。", hz);
    auto *unlock = new Toggle("解除帧率上限", cfg.value("unlock_frame_rate").toBool(false));
    connect(unlock, &QAbstractButton::toggled, this, [this, path = scope.path](bool on) { change(path, {{"unlock_frame_rate", on}}); });
    page->row("解除帧率上限", "按上面选择的刷新率输出画面。想要 120 帧，就选 120 Hz 并打开它。打开后，应用向系统要求的帧率上限不起作用；有些游戏在内部自己限制帧数，那个改不了。", unlock);
    auto *zoom = new Stepper("窗口大小", 25, 200, 5, "%", qRound(std::clamp(cfg.value("window_scale").toDouble(1.0), .25, 2.) * 100));
    zoom->changed = [this, path = scope.path](int v) { change(path, {{"window_scale", v / 100.}}); };
    page->row("窗口大小", "应用窗口打开时的大小，之后可以随意拉伸", zoom);
    page->flow->addStretch();
    return owner.release();
}

Page *Studio::accessPage(const Scope &scope) {
    auto owner = std::make_unique<Page>();
    auto *page = owner.get();
    page->heading("视觉");
    link(page, "文字大小和粗体文本", sizeText(sizeIndex(readObject(scope.path).value("text_size").toString())), scope.prefix + "display");
    flag(page, scope, "增强对比度", "让文字和按钮的颜色更深", "increase_contrast");
    page->heading("动作");
    flag(page, scope, "减弱动态效果", "应用里少一些滑动和缩放的动画", "reduce_motion");
    page->note("应用自己支持，才看得出变化。");
    page->flow->addStretch();
    return owner.release();
}

Page *Studio::languagePage(const Scope &scope) {
    auto owner = std::make_unique<Page>();
    auto *page = owner.get();
    const auto cfg = readObject(scope.path), used = lib.launchSettings(scope.id);
    const auto languages = used.value("languages").toArray();
    const QString region = regionName(used.value("region").toString());
    const bool follows = !cfg.contains("languages") && !cfg.contains("region");
    auto *follow = new Toggle("跟随这台电脑", follows);
    connect(follow, &QAbstractButton::toggled, page, [this, page, used, path = scope.path](bool on) {
        change(path, on ? QJsonObject{{"languages", QJsonValue()}, {"region", QJsonValue()}}
                        : QJsonObject{{"languages", used.value("languages")}, {"region", used.value("region")}});
        renewPage(page);
    });
    page->row("跟随这台电脑", follows ? "用 Windows 的显示语言和国家或地区。关掉就可以自己选。" : "打开后，用 Windows 的显示语言和国家或地区。", follow);
    if (follows) {
        link(page, "语言", languageNames(languages), {})->setEnabled(false);
        link(page, "地区", region, {})->setEnabled(false);
    } else {
        page->heading("首选语言");
        for (int i = 0; i < languages.size(); ++i) {
            const QString name = languageName(languages[i].toString());
            auto *controls = new QWidget;
            auto *line = new QHBoxLayout(controls);
            line->setContentsMargins(0, 0, 0, 0);
            line->setSpacing(4);
            const auto button = [&](const char *glyph, const QString &tip, bool useful, const QJsonArray &order) {
                auto *b = new Button({}, Button::Ghost, glyph);
                b->setToolTip(tip);
                b->setAccessibleName(tip + "：" + name);
                b->setEnabled(useful);
                connect(b, &QAbstractButton::clicked, page, [this, page, order, path = scope.path] {
                    change(path, {{"languages", order}});
                    renewPage(page);
                });
                line->addWidget(b);
            };
            auto raised = languages, without = languages;
            if (i)
                raised.insert(i - 1, raised.takeAt(i));
            without.removeAt(i);
            button("up", "往前排", i > 0, raised);
            button("close", "移除", languages.size() > 1, without);
            page->row(name, i ? QString() : "应用会优先使用这种语言", controls);
        }
        auto *more = new Link("添加语言", {}, "plus");
        connect(more, &QAbstractButton::clicked, this, [this, target = scope.prefix + "language/add"] { openPage(target); });
        page->put(more);
        page->note("应用会按列表从上到下的顺序，使用它支持的第一种语言。");
        link(page, "地区", region, scope.prefix + "language/region");
    }

    page->heading("习惯");
    auto *calendar = regional(page, scope, "日历", "calendar", {{"gregorian", "公历"}, {"japanese", "日本历"}, {"buddhist", "佛历"}});
    calendar->changed = [this, page, save = calendar->changed](const QString &v) {
        save(v);
        renewPage(page); // 下面的示例也要变
    };
    regional(page, scope, "温度", "temperature", {{"celsius", "°C"}, {"fahrenheit", "°F"}});
    regional(page, scope, "长度和重量", "measurement", {{"metric", "公制"}, {"us", "美制"}, {"uk", "英制"}});
    const int first = cfg.value("first_weekday").toInt();
    link(page, "每周第一天", first >= 1 && first <= 7 ? days[first - 1] : "跟随地区", scope.prefix + "language/weekday");
    if (const auto lines = formatExamples(used); lines.size() == 3) {
        page->heading("应用里会这样写");
        page->fact("日期", lines[0]);
        page->fact("时间", lines[1]);
        page->fact("金额", lines[2]);
    }
    page->flow->addStretch();
    return owner.release();
}

Page *Studio::timePage(const Scope &scope) {
    auto owner = std::make_unique<Page>();
    auto *page = owner.get();
    const auto cfg = readObject(scope.path), used = lib.launchSettings(scope.id);
    auto *hours = regional(page, scope, "时间写法", "clock", {{"12", "12 小时"}, {"24", "24 小时"}});
    page->split();
    const bool follows = !cfg.contains("time_zone");
    const QString zone = used.value("time_zone").toString();
    auto *follow = new Toggle("时区跟随这台电脑", follows);
    connect(follow, &QAbstractButton::toggled, page, [this, page, zone, path = scope.path](bool on) {
        change(path, {{"time_zone", on ? QJsonValue() : QJsonValue(zone)}});
        renewPage(page);
    });
    page->row("时区跟随这台电脑", follows ? "关掉就可以自己选" : QString(), follow);
    link(page, "时区", zoneName(zone) + "，" + zoneOffset(zone), scope.prefix + "time/zone")->setEnabled(!follows);
    auto *now = page->note({});
    const auto tell = [this, now, id = scope.id] {
        try {
            now->setText("应用里现在是 " + clockIn(lib.launchSettings(id)) + "。时间总是跟着电脑走，这里换的只是时区。");
        } catch (const std::exception &) {
            now->setText("暂时读不到时间设置，稍后会自动重试。");
        }
    };
    tell();
    hours->changed = [save = hours->changed, tell](const QString &v) {
        save(v);
        tell();
    };
    auto *clock = new QTimer(now);
    connect(clock, &QTimer::timeout, now, tell);
    clock->start(5000);
    page->flow->addStretch();
    return owner.release();
}

// 真机上由用户允许应用读位置；这里没有定位芯片，位置由用户自己选。
Page *Studio::locationPage(const Scope &scope) {
    auto owner = std::make_unique<Page>();
    auto *page = owner.get();
    const auto place = readObject(scope.path).value("location").toObject();
    auto *give = new Toggle("告诉应用一个位置", !place.isEmpty());
    connect(give, &QAbstractButton::toggled, page, [this, page, path = scope.path](bool on) {
        change(path, {{"location", on ? QJsonValue(placeAt(cityOf(computerPlace().timeZone))) : QJsonValue()}});
        renewPage(page);
    });
    page->row("告诉应用一个位置", place.isEmpty() ? "未开启：应用请求位置时，会收到“不允许”。" : "应用请求位置时，会得到下面设置的位置。", give);
    if (!place.isEmpty()) {
        const QString now = coordinates(place);
        const auto known = cityChoices();
        const auto city = std::find_if(known.begin(), known.end(), [&](const Choice &one) { return one.id == now; });
        link(page, "城市", city == known.end() ? "自己填的位置" : city->name, scope.prefix + "location/city");
        auto *edit = new QLineEdit(now);
        edit->setObjectName("value");
        edit->setAccessibleName("纬度和经度");
        edit->setFixedSize(230, 38);
        edit->setCursorPosition(0);
        connect(edit, &QLineEdit::editingFinished, page, [this, page, edit, now, path = scope.path] {
            const auto typed = placeAt(edit->text());
            if (typed.isEmpty()) {
                toast->say("先写纬度，再写经度，用逗号隔开，例如 35.6812,139.7671");
                edit->setText(now);
            } else if (coordinates(typed) != now) {
                change(path, {{"location", typed}});
                renewPage(page);
            }
        });
        page->row("纬度和经度", "可以从网页地图复制坐标后粘贴到这里。", edit);
    }
    page->note("这不是这台电脑真正的位置，IPA Studio 不会去查它。位置带着“由软件模拟”的标记，打卡一类的应用看得出来。");
    page->flow->addStretch();
    return owner.release();
}

// 应用的相册是这台电脑上的一个文件夹。对所有应用都一样，所以和联网一样记在 studio.json 里，不分应用。
Page *Studio::photosPage() {
    auto owner = std::make_unique<Page>();
    auto *page = owner.get();
    if (!lib.runnerKnows("--photo-access"))
        page->note("现在的运行程序还没有照片功能，更新运行程序以后，这里的设置才会生效。");
    const auto button = [&](const QString &text, bool useful, const std::function<void()> &action) {
        auto *b = new Button(text, Button::Plate);
        b->setEnabled(useful);
        connect(b, &QAbstractButton::clicked, page, action);
        return b;
    };
    const auto use = [this](const QString &path) { // 空的就是默认的文件夹
        const auto before = state;
        if (path.isEmpty())
            state.remove("photosFolder");
        else
            state["photosFolder"] = path;
        if (!persist()) {
            state = before;
            return;
        }
        openPage(pageName);
        toast->say("已更换，下次打开应用时生效");
    };
    const QString folder = lib.photosFolder(state), usual = lib.photosFolder({});
    const bool own = QDir(folder) != QDir(usual);

    page->heading("应用能看到的照片");
    QString shown = QDir::toNativeSeparators(folder);
    page->row("照片文件夹", shown.replace("\\", QString("\\") + QChar(0x200b)), // 长的路径可以在这里换行
              button("打开文件夹", true, [this, folder] {
                  if (!QDir().mkpath(folder) || !QDesktopServices::openUrl(QUrl::fromLocalFile(folder)))
                      toast->say("打不开这个文件夹。它所在的磁盘可能没有接上，请连接后再试");
              }));
    auto *choices = new QWidget;
    auto *line = new QHBoxLayout(choices);
    line->setContentsMargins(0, 0, 0, 0);
    line->addWidget(button("恢复默认", own, [use] { use({}); }));
    line->addWidget(button("更改…", true, [this, use, folder, usual] {
        const auto path = QFileDialog::getExistingDirectory(this, "选择照片文件夹", nearestFolder(folder));
        if (!path.isEmpty() && QDir(path) != QDir(folder))
            use(QDir(path) == QDir(usual) ? QString() : path);
    }));
    page->row("换一个文件夹", own ? "现在是你自己选的。" : "现在是默认的。", choices);
    page->note("应用只能看到这个文件夹里的图片和视频，看不到电脑上的其他文件。文件较多时，每个应用只放入最新的 500 个。"
               "每个应用各存一份，会多占一些硬盘空间。应用保存的图片也会放进这个文件夹。"
               "在应用里删除照片，不会删除这个文件夹里的文件。");

    page->heading("访问权限");
    auto *access = new Segments({{"ask", "询问"}, {"allow", "始终允许"}, {"deny", "不允许"}}, lib.photoAccess(state));
    access->setAccessibleName("应用请求访问照片时");
    access->changed = [this](const QString &v) {
        if (v == "ask")
            state.remove("photoAccess");
        else
            state["photoAccess"] = v;
        if (persist())
            toast->say("已保存，下次打开应用时生效", 2200);
    };
    page->row("应用请求访问照片时", "选“询问”后，应用首次请求访问照片时会询问你，并记住你的选择。", access);
    const QString answers = lib.photoAnswers(state);
    const bool asked = QFileInfo(answers).isFile();
    const auto count = readRecord(answers).size();
    page->row("记住的回答", !asked ? QString("还没有。") : count ? QString("有 %1 个应用。清除以后，应用下次请求时会重新询问。").arg(count) : QString("清除以后，应用下次请求时会重新询问。"),
              button("清除回答", asked, [this, page, answers] {
                  if (!QFile::remove(answers) && QFileInfo::exists(answers))
                      return toast->say("没有清除回答，请先关闭应用再试");
                  toast->say(lib.photoAccess(state) == "ask" ? "已清除。应用下次请求照片时会重新询问" : "已清除。上面选择“询问”时，应用才会询问");
                  renewPage(page);
              }));
    page->flow->addStretch();
    return owner.release();
}

// 从很多项里选一个，选好就回到上一页。
Page *Studio::choicePage(const Scope &scope, const QString &what) {
    auto owner = std::make_unique<Page>();
    auto *page = owner.get();
    const auto used = lib.launchSettings(scope.id);
    const QString key = what == "zone" ? "time_zone" : what == "weekday" ? "first_weekday" : what == "add" ? "languages" : what == "city" ? "location" : "region";
    QVector<Choice> choices;
    QString name = "地区", now = used.value(key).toString();
    if (what == "zone") {
        name = "时区";
        choices = zoneChoices();
    } else if (what == "region")
        choices = regionChoices();
    else if (what == "city") {
        name = "城市";
        now = coordinates(used.value(key).toObject());
        choices = cityChoices();
    } else if (what == "weekday") {
        name = "每周第一天";
        now = QString::number(used.value(key).toInt());
        choices.append({"0", "跟随地区", {}});
        for (const int day : {2, 3, 4, 5, 6, 7, 1})
            choices.append({QString::number(day), days[day - 1], {}});
    } else {
        name = "语言";
        choices = languageChoices();
        choices.removeIf([known = used.value(key).toArray()](const Choice &one) { return known.contains(one.id); });
    }
    auto *list = new PickList(name, choices, now);
    if (what == "zone")
        list->describe = [](const Choice &one) {
            static QHash<QString, QString> offsets;
            auto &offset = offsets[one.id];
            if (offset.isEmpty())
                offset = zoneOffset(one.id);
            return one.detail.isEmpty() ? offset : one.detail + "，" + offset;
        };
    list->chosen = [this, page, what, key, path = scope.path, known = used.value(key).toArray()](const QString &id) {
        QJsonValue value = id;
        if (what == "weekday")
            value = id == "0" ? QJsonValue() : QJsonValue(id.toInt());
        else if (what == "city")
            value = placeAt(id);
        else if (what == "add") { // 刚加的排在最前面，马上就用它
            auto languages = known;
            languages.prepend(id);
            value = languages;
        }
        if (change(path, {{key, value}}))
            QTimer::singleShot(0, page, [this] { leavePage(); });
    };
    if (choices.size() > 12) {
        auto *filter = new QLineEdit;
        filter->setObjectName("filter");
        filter->setAccessibleName("在列表里搜索");
        filter->setPlaceholderText(what == "zone" ? "搜索城市、国家或地区" : "搜索");
        filter->setClearButtonEnabled(true);
        filter->setFixedHeight(38);
        page->flow->addWidget(filter);
        page->flow->addSpacing(14);
        connect(filter, &QLineEdit::textChanged, list, [list, page](const QString &text) {
            list->filter(text.trimmed());
            page->verticalScrollBar()->setValue(0);
        });
        connect(filter, &QLineEdit::returnPressed, list, [list, filter] {
            if (!filter->text().trimmed().isEmpty())
                list->pick(0);
        });
    }
    page->put(list);
    page->flow->addStretch();
    return owner.release();
}

Page *Studio::interfacePage() {
    auto owner = std::make_unique<Page>();
    auto *page = owner.get();
    QString look = state.value("appearance").toString();
    if (look != "light" && look != "dark")
        look = "system";
    auto *appearance = new Segments({{"system", "跟随这台电脑"}, {"light", "浅色"}, {"dark", "深色"}}, look);
    appearance->setAccessibleName("外观");
    appearance->changed = [this](const QString &v) {
        state["appearance"] = v;
        persist();
        QTimer::singleShot(motion(200), this, [this] { retheme(); }); // also when the user has left the page
    };
    page->row("IPA Studio 的外观", "只更改 IPA Studio 的外观。应用的外观在“显示与亮度”里更改。", appearance);
    const QString name = "在后台为已安装的应用做好打开前的准备";
    auto *prepare = new Toggle(name, prepareExisting());
    prepare->setObjectName("prepareExisting");
    page->row(name, "关闭后，仍会在新应用安装完成后准备一次。", prepare);
    connect(prepare, &QAbstractButton::toggled, this, [this, prepare](bool on) {
        state["prepareExisting"] = on;
        if (!persist()) {
            state["prepareExisting"] = !on;
            const QSignalBlocker quiet(prepare);
            prepare->setChecked(!on);
            return;
        }
        if (!on && preparation && preparing.kind != Preparation::Install)
            pausePreparation();
        startPreparation();
        updatePreparationStatus();
    });
    page->note(motion(1) ? "如果 Windows 关掉了“显示动画”，这里翻页也不会有动画。" : "Windows 关掉了“显示动画”，所以这里翻页没有动画。");
    page->flow->addStretch();
    return owner.release();
}

Page *Studio::aboutPage() {
    auto owner = std::make_unique<Page>();
    auto *page = owner.get();
    const auto device = currentScreen(lib);
    const int scale = readObject(lib.workspace + "/src/display_profiles.json").value("profiles").toObject().value(device.key).toArray().at(3).toInt(1);
    page->heading("支持这个项目");
    auto *star = new Button("去点 Star", Button::Primary);
    connect(star, &QAbstractButton::clicked, this, [this] {
        if (!QDesktopServices::openUrl(QUrl("https://github.com/lubaiovo/IPA-In-WIn")))
            toast->say("打不开浏览器，请自己在浏览器里打开 github.com/lubaiovo/IPA-In-WIn");
    });
    page->row("如果本项目对您有帮助，请麻烦给本项目一个 Star，这将是我们更新的动力。", "在 GitHub 页面右上角点 Star（星标），需要有 GitHub 账号。",
              star);
    page->heading("模拟的设备");
    page->fact("名称", device.name);
    page->fact("应用读到的型号", device.key == "ipad" ? "iPad14,3" : "iPhone16,2"); // native/src/display_settings.cpp
    page->fact("系统", "iOS 17.3.1（21D61）");
    page->fact("屏幕", QString("%1 × %2 点，每点 %3 像素").arg(device.width).arg(device.height).arg(scale));
    page->heading("这个程序");
    page->fact("版本", IPA_STUDIO_VERSION);
    page->fact("已安装的应用", QString("%1 个").arg(entries.size()));
    const auto day = [](const QString &file) {
        const QFileInfo info(file);
        return info.isFile() ? info.lastModified().toString("yyyy年M月d日") : QString("找不到文件");
    };
    page->fact("IPA Studio（修改日期）", day(QCoreApplication::applicationFilePath()));
    page->fact("运行程序（修改日期）", day(lib.workspace + "/.build/native/Release/ipa-runner.exe"));
    page->note("系统固定是 iOS 17.3.1，不能升级。IPA Studio 与苹果公司无关。");
    page->flow->addStretch();
    return owner.release();
}
