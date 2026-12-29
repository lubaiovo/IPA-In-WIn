// The editor works in fractions of the picture, just like native/src/key_map.cpp.
#pragma once
#include <QPointF>
#include <QStringList>

struct Gesture {
    QString kind;
    QStringList keys;
    QPointF first, last;
    double value = 0; // radius, milliseconds or sensitivity
    bool operator==(const Gesture &) const = default;
};
using Scheme = QList<Gesture>;

QString keyboardName(int key);
QStringList freeKeys(const Scheme &scheme, const QString &preferred);
QStringList controllerKeys(unsigned buttons, unsigned left, unsigned right);
QString problem(const Scheme &scheme);
Scheme readScheme(const QString &path);
void writeScheme(const QString &path, const Scheme &scheme);
