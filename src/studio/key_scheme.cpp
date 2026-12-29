#include "key_scheme.h"
#include "library.h"
#include <QtCore>
#include <windows.h>
#include <Xinput.h>

QString Library::keyMapFolder(const QString &id) const {
    const QFileInfo display(ownDisplayPath(id));
    return display.absolutePath() + "/" + display.completeBaseName() + ".keymaps";
}

QString Library::keyMapPath(const QString &id, const QString &name) const {
    // Never interpret a name from an imported file or the selection record as a path.
    static const QRegularExpression invalid("[<>:\"/\\\\|?*\\x00-\\x1f]");
    if (name.trimmed().isEmpty() || name.size() > 40 || name.contains(invalid))
        return {};
    return keyMapFolder(id) + "/map-" + name + ".json";
}

QString Library::activeKeyMap(const QString &id) const {
    const auto name = readRecord(keyMapFolder(id) + "/selection.json").value("name").toString();
    return keyMapPath(id, name).isEmpty() ? QString() : name;
}

namespace {
constexpr struct { int code; const char *name; } special[] = {
    {Qt::Key_Space, "Space"}, {Qt::Key_Return, "Enter"}, {Qt::Key_Enter, "Enter"}, {Qt::Key_Tab, "Tab"},
    {Qt::Key_Backspace, "Backspace"}, {Qt::Key_Up, "Up"}, {Qt::Key_Left, "Left"}, {Qt::Key_Down, "Down"},
    {Qt::Key_Right, "Right"}, {Qt::Key_Shift, "Shift"}, {Qt::Key_Control, "Ctrl"}, {Qt::Key_Escape, "Escape"}
};
constexpr struct { unsigned bit; const char *name; } buttons[] = {
    {XINPUT_GAMEPAD_A, "PadA"}, {XINPUT_GAMEPAD_B, "PadB"}, {XINPUT_GAMEPAD_X, "PadX"}, {XINPUT_GAMEPAD_Y, "PadY"},
    {XINPUT_GAMEPAD_LEFT_SHOULDER, "PadLB"}, {XINPUT_GAMEPAD_RIGHT_SHOULDER, "PadRB"},
    {XINPUT_GAMEPAD_DPAD_UP, "PadUp"}, {XINPUT_GAMEPAD_DPAD_LEFT, "PadLeft"},
    {XINPUT_GAMEPAD_DPAD_DOWN, "PadDown"}, {XINPUT_GAMEPAD_DPAD_RIGHT, "PadRight"},
    {XINPUT_GAMEPAD_START, "PadStart"}, {XINPUT_GAMEPAD_BACK, "PadBack"},
    {XINPUT_GAMEPAD_LEFT_THUMB, "PadLS"}, {XINPUT_GAMEPAD_RIGHT_THUMB, "PadRS"}
};

bool validKey(const QString &name) {
    if (name.size() == 1 && keyboardName(name[0].unicode()) == name)
        return true;
    for (const auto &key : special)
        if (key.name == name)
            return true;
    for (const auto &key : buttons)
        if (key.name == name)
            return true;
    return name == "PadLT" || name == "PadRT";
}

bool inPicture(QPointF p) {
    return p.x() >= 0 && p.y() >= 0 && p.x() <= 1 && p.y() <= 1;
}

void fail(const QString &message) { throw std::runtime_error(message.toStdString()); }

QJsonObject encode(const Gesture &g) {
    const auto xy = [](QPointF p) { return QJsonArray{p.x(), p.y()}; };
    if (g.kind == "stick")
        return {{"type", g.kind}, {"keys", QJsonArray::fromStringList(g.keys)}, {"center", xy(g.first)}, {"radius", g.value}};
    QJsonObject obj{{"type", g.kind}, {"key", g.keys.first()}};
    if (g.kind == "tap")
        obj["at"] = xy(g.first);
    else if (g.kind == "swipe") {
        obj["from"] = xy(g.first);
        obj["to"] = xy(g.last);
        obj["ms"] = g.value;
    } else {
        obj["min"] = xy(g.first);
        obj["max"] = xy(g.last);
        obj["sensitivity"] = g.value;
    }
    return obj;
}
} // namespace

QString keyboardName(int code) {
    if ((code >= 'A' && code <= 'Z') || (code >= '0' && code <= '9'))
        return QString(QChar(ushort(code)));
    for (const auto &key : special)
        if (key.code == code)
            return key.name;
    return {};
}

QStringList controllerKeys(unsigned bits, unsigned left, unsigned right) {
    QStringList down;
    for (const auto &key : buttons)
        if (bits & key.bit)
            down << key.name;
    if (left > XINPUT_GAMEPAD_TRIGGER_THRESHOLD)
        down << "PadLT";
    if (right > XINPUT_GAMEPAD_TRIGGER_THRESHOLD)
        down << "PadRT";
    return down;
}

QStringList freeKeys(const Scheme &scheme, const QString &preferred) {
    QStringList choices;
    for (const auto c : preferred + "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789")
        choices << QString(c);
    for (const auto &key : special)
        choices << key.name;
    choices += controllerKeys(0xffff, 255, 255);
    choices.removeDuplicates();
    for (const auto &g : scheme)
        for (const auto &key : g.keys)
            choices.removeAll(key);
    return choices;
}

QString problem(const Scheme &scheme) {
    if (scheme.isEmpty())
        return "先添加一个手势。";
    QSet<QString> used;
    bool look = false;
    for (int i = 0; i < scheme.size(); ++i) {
        const auto &g = scheme[i];
        const QString where = QString("第 %1 项，").arg(i + 1);
        if (g.keys.size() != (g.kind == "stick" ? 4 : 1))
            return where + "摇杆需要上、左、下、右四个按键。";
        for (const auto &key : g.keys) {
            if (key.isEmpty())
                return where + "请先绑定按键。";
            if (!validKey(key))
                return where + "不支持这个按键。";
            if (used.contains(key))
                return where + key + " 已绑定，请换一个键。";
            used.insert(key);
        }
        if (!inPicture(g.first) || !inPicture(g.last))
            return where + "位置超出画面，请往里移。";
        if (g.kind == "stick") {
            if (!(g.value >= .001 && g.value <= .5))
                return where + "摇杆半径应为短边的 0.1% 到 50%。";
        } else if (g.kind == "swipe") {
            if (g.first.x() == g.last.x() && g.first.y() == g.last.y())
                return where + "滑动的起点和终点不能重合。";
            if (!(g.value >= 30 && g.value <= 2000))
                return where + "滑动时间应为 30 到 2000 毫秒。";
        } else if (g.kind == "look") {
            if (std::exchange(look, true))
                return "只能放一个视角区。";
            if (g.last.x() - g.first.x() < .01 || g.last.y() - g.first.y() < .01)
                return where + "视角区的宽和高都要占画面的 1% 以上。";
            if (!(g.value >= .01 && g.value <= 20))
                return where + "灵敏度应在 0.01 到 20 之间。";
        } else if (g.kind != "tap")
            return where + "不支持这个手势。";
    }
    return {};
}

Scheme readScheme(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        fail(file.errorString());
    const auto bytes = file.read(65537);
    if (file.error() || bytes.isEmpty() || bytes.size() > 65536)
        fail("请使用不超过 64 KB 的非空方案文件。");
    const auto doc = QJsonDocument::fromJson(bytes);
    if (!doc.isArray())
        fail("请打开 JSON 格式的键位方案。");
    Scheme scheme;
    for (const auto &item : doc.array()) {
        auto obj = item.toObject();
        Gesture g;
        g.kind = obj.take("type").toString();
        const auto point = [&](const char *key) {
            const auto a = obj.take(key).toArray();
            if (a.size() != 2)
                return QPointF(-1, -1);
            return QPointF(a[0].toDouble(-1), a[1].toDouble(-1));
        };
        const auto keyName = [](const QJsonValue &v) {
            const QString s = v.toString();
            return s.size() == 1 && s[0] >= 'a' && s[0] <= 'z' ? s.toUpper() : s;
        };
        if (g.kind == "stick") {
            for (const auto &v : obj.take("keys").toArray())
                g.keys << keyName(v);
            g.first = point("center");
            g.value = obj.take("radius").toDouble();
        } else {
            g.keys << keyName(obj.take("key"));
            if (g.kind == "tap")
                g.first = point("at");
            else if (g.kind == "swipe") {
                g.first = point("from");
                g.last = point("to");
                g.value = obj.contains("ms") ? obj.take("ms").toDouble() : 150;
            } else if (g.kind == "look") {
                g.first = point("min");
                g.last = point("max");
                g.value = obj.contains("sensitivity") ? obj.take("sensitivity").toDouble() : 1;
            }
        }
        if (!obj.isEmpty())
            fail(QString("第 %1 项有无法识别的内容。").arg(scheme.size() + 1));
        scheme << g;
    }
    if (const QString why = problem(scheme); !why.isEmpty())
        fail(why);
    return scheme;
}

void writeScheme(const QString &path, const Scheme &scheme) {
    if (const QString why = problem(scheme); !why.isEmpty())
        fail(why);
    QJsonArray bindings;
    for (const auto &g : scheme)
        bindings.append(encode(g));
    const auto bytes = QJsonDocument(bindings).toJson();
    QSaveFile out(path);
    if (bytes.size() > 65536 || !out.open(QIODevice::WriteOnly) || out.write(bytes) != bytes.size() || !out.commit())
        fail("方案未保存，请检查文件位置和可用空间。");
}
