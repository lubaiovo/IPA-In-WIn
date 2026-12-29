// 语言、地区和时区：这台电脑用的是哪些，有哪些可以选，中文叫什么。
// 名字取自 Windows 自带的 ICU（icu.dll），不随程序带一份。没有它时用代码本身当名字，照样能选。
#pragma once
#include <QJsonObject>
#include <QStringList>
#include <QVector>

struct Choice {
    QString id, name, detail;
};

// 这台电脑的设置，写成 iOS 的叫法。
struct ComputerPlace {
    QStringList languages;    // 例如 "zh-Hans"、"en"，最想用的在前
    QString region, timeZone; // "CN"、"Asia/Shanghai"
    bool dark = false;        // Windows 的应用颜色
};
ComputerPlace computerPlace();
QString appleLanguage(const QString &windowsName); // "zh-CN" 是 "zh-Hans"

// iOS 17.3.1 自己的界面翻译成了哪些语言；应用另外带着什么语言，要看应用。
QVector<Choice> languageChoices();
QVector<Choice> regionChoices();
QVector<Choice> zoneChoices();
QVector<Choice> cityChoices(); // id 是 "35.6812,139.7671"
QString languageName(const QString &id);
QString regionName(const QString &id);
QString zoneName(const QString &id);
QString zoneOffset(const QString &id); // 现在比协调世界时早或晚多少，"UTC+8"

// 用这份设置里的语言、地区、日历和小时制写出来的日期、时间和金额，给人看看是什么样子。
QStringList formatExamples(const QJsonObject &settings);
// 设置里的 location：{"latitude": 35.6812, "longitude": 139.7671}。文字不是经纬度时是空的。
QJsonObject placeAt(const QString &text);
QString coordinates(const QJsonObject &place); // "35.6812,139.7671"
QString cityOf(const QString &zone);           // 用这个时区的一个城市，写法同上
QString clockIn(const QJsonObject &settings); // 那个时区现在的日期和时间，用中文写
