#include "places.h"
#include <QCollator>
#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QLocale>
#include <QRegularExpression>
#include <QTimeZone>
#include <algorithm>
#include <array>
#include <windows.h>

namespace {
// 1903 起只有一个 icu.dll，更早的 Windows 10 分成两个。
template <class Function> Function *icu(const char *name) {
    static const std::array libraries{LoadLibraryExW(L"icu.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32),
                                      LoadLibraryExW(L"icuin.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32),
                                      LoadLibraryExW(L"icuuc.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)};
    for (const HMODULE library : libraries)
        if (const auto found = library ? GetProcAddress(library, name) : nullptr)
            return reinterpret_cast<Function *>(found);
    return nullptr;
}
constexpr const char *chinese = "zh_CN";

// icu.h 里这些函数的参数，UErrorCode 是 int，大于 0 是失败。
using Display = int(const char *, const char *, char16_t *, int, int *);
QString displayName(const char *function, const QByteArray &locale, const char *in = chinese) {
    static QHash<QByteArray, QString> known;
    auto &name = known[function + locale + in];
    if (name.isEmpty())
        if (const auto call = icu<Display>(function)) {
            char16_t text[160];
            int error = 0;
            const int size = call(locale.constData(), in, text, 160, &error);
            if (error <= 0 && size > 0 && size <= 160)
                name = QString::fromUtf16(text, size);
        }
    return name;
}
// 格式是 CLDR 的写法；zone 为空时用这台电脑的时区。
QString formatted(const QByteArray &locale, const QString &zone, const QString &pattern, int timeStyle, int dateStyle) {
    const auto open = icu<void *(int, int, const char *, const char16_t *, int, const char16_t *, int, int *)>("udat_open");
    const auto format = icu<int(const void *, double, char16_t *, int, void *, int *)>("udat_format");
    const auto close = icu<void(void *)>("udat_close");
    if (!open || !format || !close)
        return {};
    int error = 0;
    const auto *as = reinterpret_cast<const char16_t *>(pattern.utf16());
    void *formatter = open(timeStyle, dateStyle, locale.constData(), zone.isEmpty() ? nullptr : reinterpret_cast<const char16_t *>(zone.utf16()), -1,
                           pattern.isEmpty() ? nullptr : as, -1, &error);
    char16_t text[200];
    const int size = error <= 0 && formatter ? format(formatter, double(QDateTime::currentMSecsSinceEpoch()), text, 200, nullptr, &error) : 0;
    if (formatter)
        close(formatter);
    return error <= 0 && size > 0 && size <= 200 ? QString::fromUtf16(text, size) : QString();
}
constexpr int byPattern = -2, noStyle = -1, fullStyle = 0; // UDateFormatStyle
// 时间在这个地区怎么写。"j" 是地区自己的小时制，也可以指定 "h" 或 "H"；iOS 的状态栏和选择器也是这样定的。
QString timePattern(const QByteArray &locale, const QString &hours) {
    const auto open = icu<void *(const char *, int *)>("udatpg_open");
    const auto best = icu<int(void *, const char16_t *, int, char16_t *, int, int *)>("udatpg_getBestPattern");
    const auto close = icu<void(void *)>("udatpg_close");
    if (!open || !best || !close)
        return "HH:mm";
    int error = 0;
    void *patterns = open(locale.constData(), &error);
    const QString wanted = hours + "mm";
    char16_t text[40];
    const int size = error <= 0 && patterns ? best(patterns, reinterpret_cast<const char16_t *>(wanted.utf16()), int(wanted.size()), text, 40, &error) : 0;
    if (patterns)
        close(patterns);
    return error <= 0 && size > 0 && size <= 40 ? QString::fromUtf16(text, size) : QString("HH:mm");
}

QString money(const QByteArray &locale) {
    const auto open = icu<void *(int, const char16_t *, int, const char *, void *, int *)>("unum_open");
    const auto format = icu<int(const void *, double, char16_t *, int, void *, int *)>("unum_formatDouble");
    const auto close = icu<void(void *)>("unum_close");
    if (!open || !format || !close)
        return {};
    int error = 0;
    void *formatter = open(2, nullptr, 0, locale.constData(), nullptr, &error); // UNUM_CURRENCY
    char16_t text[80];
    const int size = error <= 0 && formatter ? format(formatter, 12345.67, text, 80, nullptr, &error) : 0;
    if (formatter)
        close(formatter);
    return error <= 0 && size > 0 && size <= 80 ? QString::fromUtf16(text, size) : QString();
}

// UIKitCore（21D61）里有翻译的语言。左边是它的名字，右边是这种语言自己的叫法。
constexpr std::array<std::pair<const char *, const char *>, 41> spoken{{
    {"zh-Hans", "简体中文"}, {"zh-Hant", "繁體中文（台灣）"}, {"zh-Hant-HK", "繁體中文（香港）"}, {"en", "English"},
    {"en-GB", "English (UK)"}, {"en-AU", "English (Australia)"}, {"ja", "日本語"}, {"ko", "한국어"},
    {"fr", "Français"}, {"fr-CA", "Français (Canada)"}, {"de", "Deutsch"}, {"es", "Español"},
    {"es-419", "Español (Latinoamérica)"}, {"it", "Italiano"}, {"pt-BR", "Português (Brasil)"}, {"pt-PT", "Português (Portugal)"},
    {"ru", "Русский"}, {"uk", "Українська"}, {"pl", "Polski"}, {"nl", "Nederlands"},
    {"sv", "Svenska"}, {"da", "Dansk"}, {"nb", "Norsk bokmål"}, {"fi", "Suomi"},
    {"cs", "Čeština"}, {"sk", "Slovenčina"}, {"hu", "Magyar"}, {"ro", "Română"},
    {"bg", "Български"}, {"hr", "Hrvatski"}, {"el", "Ελληνικά"}, {"tr", "Türkçe"},
    {"ca", "Català"}, {"kk", "Қазақ тілі"}, {"th", "ไทย"}, {"vi", "Tiếng Việt"},
    {"id", "Indonesia"}, {"ms", "Melayu"}, {"hi", "हिन्दी"}, {"ar", "العربية"},
    {"he", "עברית"}}};

// 比 iOS 17.3.1 的时区数据（2023d）还新的时区，应用里没有，选了就打不开。
bool tooNew(const QString &zone) { return zone == "America/Coyhaique"; }

QCollator byPinyin() { return QCollator(QLocale(QLocale::Chinese, QLocale::SimplifiedHanScript, QLocale::China)); }
void sortByName(QVector<Choice> &choices) {
    const auto order = byPinyin();
    std::stable_sort(choices.begin(), choices.end(), [&](const Choice &a, const Choice &b) { return order.compare(a.name, b.name) < 0; });
}

// 应用那边的 AppleLocale 写成 ICU 认得的样子，见 native/src/device_settings.cpp。
QByteArray localeOf(const QJsonObject &settings) {
    const auto languages = settings.value("languages").toArray();
    const QStringList parts = (languages.isEmpty() ? QString("en") : languages.first().toString()).split('-');
    QString locale = parts.first();
    if (parts.size() > 1 && parts.at(1).size() == 4)
        locale += "_" + parts.at(1);
    locale += "_" + settings.value("region").toString();
    if (const QString calendar = settings.value("calendar").toString(); !calendar.isEmpty())
        locale += "@calendar=" + calendar;
    return locale.toLatin1();
}
} // namespace

QString appleLanguage(const QString &windowsName) {
    const QStringList parts = windowsName.split('-', Qt::SkipEmptyParts);
    if (parts.isEmpty())
        return {};
    const QString language = parts.first().toLower(), region = parts.size() > 1 ? parts.last().toUpper() : QString();
    if (language == "zh") {
        const bool traditional = parts.contains("Hant", Qt::CaseInsensitive) ||
                                 (!parts.contains("Hans", Qt::CaseInsensitive) && (region == "TW" || region == "HK" || region == "MO"));
        return !traditional ? "zh-Hans" : region == "HK" || region == "MO" ? "zh-Hant-HK" : "zh-Hant";
    }
    if (language == "no" || language == "nn")
        return "nb";
    if (language == "pt")
        return region == "PT" ? "pt-PT" : "pt-BR";
    if (language == "es") // 西班牙以外都按拉丁美洲的写法
        return region.isEmpty() || region == "ES" ? "es" : "es-419";
    if ((language == "en" && (region == "GB" || region == "AU")) || (language == "fr" && region == "CA"))
        return language + "-" + region;
    return language;
}

ComputerPlace computerPlace() {
    ComputerPlace place;
    ULONG count = 0, size = 0;
    if (GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, nullptr, &size) && size) {
        std::wstring names(size, L'\0');
        if (GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, names.data(), &size))
            for (const wchar_t *name = names.c_str(); *name; name += wcslen(name) + 1)
                if (const QString one = appleLanguage(QString::fromWCharArray(name)); !one.isEmpty() && !place.languages.contains(one))
                    place.languages << one;
    }
    // 应用没有前面的语言时，英文比它随便挑一种好懂。
    if (std::none_of(place.languages.cbegin(), place.languages.cend(), [](const QString &one) { return one.startsWith("en"); }))
        place.languages << "en";

    wchar_t region[16]{};
    if (GetUserDefaultGeoName(region, 16) > 0)
        place.region = QString::fromWCharArray(region);
    static const QRegularExpression code("^[A-Z]{2}$");
    if (!code.match(place.region).hasMatch() || place.region == "XX")
        place.region = QLocale::territoryToCode(QLocale::system().territory());
    if (!code.match(place.region).hasMatch())
        place.region = "CN";

    place.timeZone = QString::fromLatin1(QTimeZone::systemTimeZoneId());
    static const QRegularExpression named("^[A-Za-z_]+(/[A-Za-z_+-]+[0-9]*)+$");
    if (!named.match(place.timeZone).hasMatch() || tooNew(place.timeZone)) { // 整点的偏移，符号和平常的写法相反
        const int hours = qRound(QDateTime::currentDateTime().offsetFromUtc() / 3600.);
        place.timeZone = hours ? QString("Etc/GMT%1%2").arg(hours > 0 ? "-" : "+").arg(std::abs(hours)) : QString("Etc/GMT");
    }

    DWORD light = 1, bytes = sizeof light;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", RRF_RT_REG_DWORD,
                 nullptr, &light, &bytes);
    place.dark = !light;
    return place;
}

QString languageName(const QString &id) {
    if (id == "zh-Hans")
        return "简体中文";
    if (id == "zh-Hant")
        return "繁体中文（台湾）";
    if (id == "zh-Hant-HK")
        return "繁体中文（香港）";
    const auto name = displayName("uloc_getDisplayName", QString(id).replace('-', '_').toLatin1());
    return name.isEmpty() ? id : name;
}
QString regionName(const QString &id) {
    const auto name = displayName("uloc_getDisplayCountry", "und_" + id.toLatin1());
    return name.isEmpty() ? id : name;
}
QString zoneName(const QString &id) {
    if (id == "Asia/Shanghai")
        return "北京、上海";
    if (id == "Asia/Urumqi") // Windows 10 的 ICU 里没有这两个的译名
        return "乌鲁木齐";
    if (id == "America/Montreal")
        return "蒙特利尔";
    if (id.startsWith("Etc/"))
        return id == "Etc/UTC" || id == "Etc/GMT" ? QString("协调世界时") : zoneOffset(id);
    static QHash<QString, QString> known;
    auto &name = known[id];
    if (name.isEmpty())
        name = formatted(chinese, id, "VVV", byPattern, byPattern); // 这个时区的代表城市
    return name.isEmpty() ? id.section('/', -1).replace('_', ' ') : name;
}
QString zoneOffset(const QString &id) {
    return formatted("en", id, "O", byPattern, byPattern).replace("GMT", "UTC"); // "GMT+9"、"GMT+5:30"
}

QVector<Choice> languageChoices() {
    QVector<Choice> choices;
    for (const auto &[id, own] : spoken)
        choices.append({id, languageName(id), QString::fromUtf8(own)});
    return choices;
}
QVector<Choice> regionChoices() {
    QVector<Choice> choices;
    if (const auto list = icu<const char *const *()>("uloc_getISOCountries"))
        for (const char *const *code = list(); code && *code; ++code)
            if (const QString id = code[0], name = regionName(id); name != id)
                choices.append({id, name, id});
    if (choices.isEmpty())
        for (const char *id : {"CN", "HK", "MO", "TW", "JP", "KR", "US", "GB", "SG", "FR", "DE", "CA", "AU"})
            choices.append({id, regionName(id), {}});
    sortByName(choices);
    return choices;
}
QVector<Choice> zoneChoices() {
    static const QVector<Choice> all = [] {
        QVector<Choice> choices;
        const auto open = icu<void *(int, const char *, const int *, int *)>("ucal_openTimeZoneIDEnumeration");
        const auto next = icu<const char *(void *, int *, int *)>("uenum_next");
        const auto close = icu<void(void *)>("uenum_close");
        if (open && next && close)
            for (const auto &region : regionChoices()) {
                int error = 0;
                void *zones = open(2, region.id.toLatin1().constData(), nullptr, &error); // UCAL_ZONE_TYPE_CANONICAL_LOCATION
                while (const char *zone = zones && error <= 0 ? next(zones, nullptr, &error) : nullptr)
                    if (const QString id = zone; !tooNew(id))
                        choices.append({id, zoneName(id), region.name});
                if (zones)
                    close(zones);
            }
        if (choices.isEmpty())
            for (const char *id : {"Asia/Shanghai", "Asia/Hong_Kong", "Asia/Tokyo", "Asia/Singapore", "Europe/London", "Europe/Paris", "America/New_York",
                                   "America/Los_Angeles"})
                choices.append({id, zoneName(id), {}});
        sortByName(choices);
        choices.prepend({"Etc/UTC", "协调世界时", {}});
        return choices;
    }();
    return all;
}

namespace {
constexpr struct City {
    const char *name, *region, *zone;
    double latitude, longitude; // 市中心，WGS84
} cities[]{{"北京", "CN", "Asia/Shanghai", 39.9042, 116.4074},
           {"上海", "CN", "Asia/Shanghai", 31.2304, 121.4737},
           {"广州", "CN", "Asia/Shanghai", 23.1291, 113.2644},
           {"深圳", "CN", "Asia/Shanghai", 22.5431, 114.0579},
           {"成都", "CN", "Asia/Shanghai", 30.5728, 104.0668},
           {"重庆", "CN", "Asia/Shanghai", 29.5630, 106.5516},
           {"杭州", "CN", "Asia/Shanghai", 30.2741, 120.1551},
           {"武汉", "CN", "Asia/Shanghai", 30.5928, 114.3055},
           {"西安", "CN", "Asia/Shanghai", 34.3416, 108.9398},
           {"南京", "CN", "Asia/Shanghai", 32.0603, 118.7969},
           {"苏州", "CN", "Asia/Shanghai", 31.2989, 120.5853},
           {"天津", "CN", "Asia/Shanghai", 39.3434, 117.3616},
           {"郑州", "CN", "Asia/Shanghai", 34.7466, 113.6254},
           {"长沙", "CN", "Asia/Shanghai", 28.2282, 112.9388},
           {"青岛", "CN", "Asia/Shanghai", 36.0671, 120.3826},
           {"济南", "CN", "Asia/Shanghai", 36.6512, 117.1201},
           {"合肥", "CN", "Asia/Shanghai", 31.8206, 117.2272},
           {"福州", "CN", "Asia/Shanghai", 26.0745, 119.2965},
           {"厦门", "CN", "Asia/Shanghai", 24.4798, 118.0894},
           {"昆明", "CN", "Asia/Shanghai", 24.8801, 102.8329},
           {"沈阳", "CN", "Asia/Shanghai", 41.8057, 123.4315},
           {"大连", "CN", "Asia/Shanghai", 38.9140, 121.6147},
           {"哈尔滨", "CN", "Asia/Shanghai", 45.8038, 126.5350},
           {"拉萨", "CN", "Asia/Shanghai", 29.6520, 91.1721},
           {"乌鲁木齐", "CN", "Asia/Urumqi", 43.8256, 87.6168},
           {"香港", "HK", "Asia/Hong_Kong", 22.3193, 114.1694},
           {"澳门", "MO", "Asia/Macau", 22.1987, 113.5439},
           {"台北", "TW", "Asia/Taipei", 25.0330, 121.5654},
           {"东京", "JP", "Asia/Tokyo", 35.6812, 139.7671},
           {"大阪", "JP", "Asia/Tokyo", 34.6937, 135.5023},
           {"京都", "JP", "Asia/Tokyo", 35.0116, 135.7681},
           {"名古屋", "JP", "Asia/Tokyo", 35.1815, 136.9066},
           {"福冈", "JP", "Asia/Tokyo", 33.5904, 130.4017},
           {"札幌", "JP", "Asia/Tokyo", 43.0618, 141.3545},
           {"首尔", "KR", "Asia/Seoul", 37.5665, 126.9780},
           {"新加坡", "SG", "Asia/Singapore", 1.3521, 103.8198},
           {"吉隆坡", "MY", "Asia/Kuala_Lumpur", 3.1390, 101.6869},
           {"曼谷", "TH", "Asia/Bangkok", 13.7563, 100.5018},
           {"河内", "VN", "Asia/Ho_Chi_Minh", 21.0278, 105.8342},
           {"马尼拉", "PH", "Asia/Manila", 14.5995, 120.9842},
           {"雅加达", "ID", "Asia/Jakarta", -6.2088, 106.8456},
           {"新德里", "IN", "Asia/Kolkata", 28.6139, 77.2090},
           {"迪拜", "AE", "Asia/Dubai", 25.2048, 55.2708},
           {"伊斯坦布尔", "TR", "Europe/Istanbul", 41.0082, 28.9784},
           {"莫斯科", "RU", "Europe/Moscow", 55.7558, 37.6173},
           {"伦敦", "GB", "Europe/London", 51.5074, -0.1278},
           {"巴黎", "FR", "Europe/Paris", 48.8566, 2.3522},
           {"柏林", "DE", "Europe/Berlin", 52.5200, 13.4050},
           {"阿姆斯特丹", "NL", "Europe/Amsterdam", 52.3676, 4.9041},
           {"罗马", "IT", "Europe/Rome", 41.9028, 12.4964},
           {"马德里", "ES", "Europe/Madrid", 40.4168, -3.7038},
           {"纽约", "US", "America/New_York", 40.7128, -74.0060},
           {"芝加哥", "US", "America/Chicago", 41.8781, -87.6298},
           {"洛杉矶", "US", "America/Los_Angeles", 34.0522, -118.2437},
           {"旧金山", "US", "America/Los_Angeles", 37.7749, -122.4194},
           {"西雅图", "US", "America/Los_Angeles", 47.6062, -122.3321},
           {"多伦多", "CA", "America/Toronto", 43.6532, -79.3832},
           {"温哥华", "CA", "America/Vancouver", 49.2827, -123.1207},
           {"墨西哥城", "MX", "America/Mexico_City", 19.4326, -99.1332},
           {"圣保罗", "BR", "America/Sao_Paulo", -23.5505, -46.6333},
           {"开罗", "EG", "Africa/Cairo", 30.0444, 31.2357},
           {"约翰内斯堡", "ZA", "Africa/Johannesburg", -26.2041, 28.0473},
           {"悉尼", "AU", "Australia/Sydney", -33.8688, 151.2093},
           {"墨尔本", "AU", "Australia/Melbourne", -37.8136, 144.9631},
           {"奥克兰", "NZ", "Pacific/Auckland", -36.8509, 174.7645}};
QString written(double latitude, double longitude) {
    return QString("%1,%2").arg(QString::number(latitude, 'g', 9), QString::number(longitude, 'g', 9));
}
} // namespace

QVector<Choice> cityChoices() {
    QVector<Choice> choices;
    for (const auto &city : cities)
        choices.append({written(city.latitude, city.longitude), city.name, regionName(city.region)});
    return choices;
}
QString cityOf(const QString &zone) {
    const auto *city = std::find_if(std::begin(cities), std::end(cities), [&](const City &one) { return zone == one.zone; });
    if (city == std::end(cities))
        city = cities;
    return written(city->latitude, city->longitude);
}
QJsonObject placeAt(const QString &text) {
    static const QRegularExpression two(R"(^\s*([+-]?\d{1,3}(?:\.\d+)?)\s*[,，\s]\s*([+-]?\d{1,3}(?:\.\d+)?)\s*$)");
    const auto found = two.match(text);
    const double latitude = found.captured(1).toDouble(), longitude = found.captured(2).toDouble();
    if (!found.hasMatch() || std::abs(latitude) > 90 || std::abs(longitude) > 180)
        return {};
    return {{"latitude", latitude}, {"longitude", longitude}};
}
QString coordinates(const QJsonObject &place) { return written(place.value("latitude").toDouble(), place.value("longitude").toDouble()); }

QStringList formatExamples(const QJsonObject &settings) {
    const auto locale = localeOf(settings);
    const QString zone = settings.value("time_zone").toString(), clock = settings.value("clock").toString();
    QStringList lines{formatted(locale, zone, {}, noStyle, fullStyle),
                      formatted(locale, zone, timePattern(locale, clock == "12" ? "h" : clock == "24" ? "H" : "j"), byPattern, byPattern), money(locale)};
    lines.removeAll({});
    return lines;
}
QString clockIn(const QJsonObject &settings) {
    return formatted(chinese, settings.value("time_zone").toString(),
                     settings.value("clock").toString() == "12" ? "yyyy年M月d日 a h:mm" : "yyyy年M月d日 HH:mm", byPattern, byPattern);
}
