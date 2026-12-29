// The editor works in fractions of the picture, just like native/src/key_map.cpp.
#pragma once
#include <QPointF>
#include <QStringList>

struct Gesture {
    QString kind;
    QStringList keys;
    QPointF first, last;
    double value = 0; // radius, milliseconds or sensitivity
    bool toggle = false;
    // Preserve omitted defaults and explicit false on import/export.
    bool explicitValue = false, explicitToggle = false;
    bool operator==(const Gesture &) const = default;
};
using Scheme = QList<Gesture>;

QString keyboardName(int key, unsigned vk = 0, bool keypad = false);
QStringList freeKeys(const Scheme &scheme, const QString &preferred, bool tap = false);
QStringList controllerKeys(unsigned buttons, unsigned left, unsigned right);
QString problem(const Scheme &scheme);
Scheme readScheme(const QString &path);
void writeScheme(const QString &path, const Scheme &scheme);
