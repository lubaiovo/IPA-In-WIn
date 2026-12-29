#include "library.h"
#include "bundle.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QSet>
#include <QXmlStreamReader>
#include <array>
#include <stdexcept>
#include <tuple>
#include <QtEndian>
#include <algorithm>
#include <cmath>
#include <miniz.h>

QImage readIconImage(const QByteArray &data) {
    if (data.mid(12, 4) != "CgBI")
        return QImage::fromData(data);
    // Apple's optimized PNG stores filtered, premultiplied BGR(A) scanlines
    // in a raw DEFLATE stream. Keep the IPA bytes untouched.
    int w = 0, h = 0, channels = 0;
    QByteArray compressed;
    for (qsizetype pos = 8; pos + 12 <= data.size();) {
        const quint32 len = qFromBigEndian<quint32>(data.constData() + pos);
        if (len > data.size() - pos - 12)
            return {};
        const auto tag = data.mid(pos + 4, 4);
        const auto *chunk = reinterpret_cast<const uchar *>(data.constData() + pos + 8);
        if (tag == "IHDR") {
            if (len != 13 || chunk[8] != 8 || chunk[10] || chunk[11] || chunk[12])
                return {};
            const auto width = qFromBigEndian<quint32>(chunk), height = qFromBigEndian<quint32>(chunk + 4);
            if (!width || width > 2048 || !height || height > 2048)
                return {};
            w = int(width);
            h = int(height);
            channels = chunk[9] == 6 ? 4 : chunk[9] == 2 ? 3 : 0;
        } else if (tag == "IDAT")
            compressed.append(reinterpret_cast<const char *>(chunk), len);
        pos += len + 12;
    }
    if (!w || !h || !channels || compressed.isEmpty())
        return {};
    const int stride = w * channels + 1;
    QByteArray raw(stride * h, Qt::Uninitialized);
    if (tinfl_decompress_mem_to_mem(raw.data(), raw.size(), compressed.constData(), compressed.size(), 0) !=
        size_t(raw.size()))
        return {};
    QImage image(w, h, QImage::Format_ARGB32_Premultiplied);
    if (image.isNull())
        return {};
    for (int y = 0; y < h; ++y) {
        auto *row = reinterpret_cast<uchar *>(raw.data()) + y * stride + 1;
        const int filter = row[-1];
        if (filter > 4)
            return {};
        for (int x = 0; x < w * channels; ++x) {
            const int a = x >= channels ? row[x - channels] : 0;
            const int b = y ? row[x - stride] : 0;
            const int c = y && x >= channels ? row[x - stride - channels] : 0;
            const int p = a + b - c, da = std::abs(p - a), db = std::abs(p - b), dc = std::abs(p - c);
            const int paeth = da <= db && da <= dc ? a : db <= dc ? b : c;
            const int prediction[] = {0, a, b, (a + b) / 2, paeth};
            row[x] += uchar(prediction[filter]);
        }
        auto *out = reinterpret_cast<QRgb *>(image.scanLine(y));
        for (int x = 0; x < w; ++x) {
            auto *pixel = row + x * channels;
            out[x] = qRgba(pixel[2], pixel[1], pixel[0], channels == 4 ? pixel[3] : 255);
        }
    }
    return image;
}

namespace {
constexpr qsizetype maxIconNames = 128;
constexpr qint64 maxIconBytes = 6 * 1024 * 1024;

template<class Visit>
void visitDict(QXmlStreamReader &xml, Visit visit) {
    if (xml.name() != u"dict") {
        xml.skipCurrentElement();
        return;
    }
    while (xml.readNextStartElement()) {
        if (xml.name() != u"key") { xml.skipCurrentElement(); continue; }
        const auto key = xml.readElementText();
        if (!xml.readNextStartElement()) break;
        visit(key);
    }
}

QString readIconName(QXmlStreamReader &xml) {
    if (xml.name() != u"string") { xml.skipCurrentElement(); return {}; }
    auto value = xml.readElementText();
    return value.size() <= 255 ? value : QString{};
}

QStringList readIconNames(QXmlStreamReader &xml) {
    if (xml.name() != u"array") { xml.skipCurrentElement(); return {}; }
    QStringList names;
    while (xml.readNextStartElement()) {
        if (names.size() >= maxIconNames) { xml.skipCurrentElement(); continue; }
        if (auto name = readIconName(xml); !name.isEmpty()) names.push_back(std::move(name));
    }
    return names;
}

std::array<QStringList,3> iconDeclarations(const QByteArray &plist) {
    std::array<QStringList,3> groups;
    if (plist.startsWith("bplist00")) {
        const auto names = ipa::read_binary_info_icon_names(
            {reinterpret_cast<const uint8_t*>(plist.constData()),size_t(plist.size())});
        for (const auto &s : names.primary) groups[0].push_back(QString::fromStdString(s));
        for (const auto &s : names.legacy) groups[1].push_back(QString::fromStdString(s));
        if (!names.legacy_file.empty()) groups[2].push_back(QString::fromStdString(names.legacy_file));
        return groups;
    }
    QXmlStreamReader xml(plist);
    if (!xml.readNextStartElement() || xml.name() != u"plist" || !xml.readNextStartElement())
        return {};
    visitDict(xml, [&](const QString &key) {
        if (key == u"CFBundleIcons") {
            visitDict(xml, [&](const QString &iconKey) {
                if (iconKey == u"CFBundlePrimaryIcon") {
                    visitDict(xml, [&](const QString &primaryKey) {
                        if (primaryKey == u"CFBundleIconFiles") groups[0] = readIconNames(xml);
                        else xml.skipCurrentElement();
                    });
                } else xml.skipCurrentElement();
            });
        } else if (key == u"CFBundleIconFiles") {
            groups[1] = readIconNames(xml);
        } else if (key == u"CFBundleIconFile") {
            if (auto s = readIconName(xml); !s.isEmpty()) groups[2] = {s};
        } else xml.skipCurrentElement();
    });
    return xml.hasError() ? std::array<QStringList,3>{} : groups;
}

QByteArray loadIconBytes(const QFileInfo &file) {
    if (file.size() <= 0 || file.size() > maxIconBytes) return {};
    // Use the existing plain-path check just before opening an enumerated file.
    try { requirePlainPath(file.absoluteFilePath()); }
    catch (const std::runtime_error &) { return {}; }
    QFile input(file.absoluteFilePath());
    if (!input.open(QIODevice::ReadOnly)) return {};
    auto content = input.read(maxIconBytes + 1);
    return content.size() == file.size() ? content : QByteArray{};
}

QImage declaredPng(const QFileInfo &file) {
    const auto bytes = loadIconBytes(file);
    if (!bytes.startsWith(QByteArrayView("\x89PNG\r\n\x1a\n",8))) return {};
    // The Apple-optimized PNG reader already bounds dimensions. Keep the
    // same ceiling for ordinary declared PNGs before asking Qt to decode.
    if (bytes.mid(12,4) != "CgBI") {
        if (bytes.size() < 24 || bytes.mid(12,4) != "IHDR") return {};
        const auto w = qFromBigEndian<quint32>(bytes.constData()+16);
        const auto h = qFromBigEndian<quint32>(bytes.constData()+20);
        if (!w || w > 2048 || !h || h > 2048) return {};
    }
    return readIconImage(bytes);
}

QImage selectDeclared(const QStringList &names, const QHash<QString,QFileInfo> &pngFiles) {
    QImage best;
    std::tuple<bool,int,bool> bestScore{};
    QSet<QString> seen;
    const auto tryName = [&](const QString &name) {
        if (seen.contains(name)) return;
        seen.insert(name);
        const auto found = pngFiles.constFind(name);
        if (found == pngFiles.cend()) return;
        auto image = declaredPng(*found);
        if (image.isNull()) return;
        // Largest usable square wins for Studio artwork, not compressed
        // byte size. At the same size prefer the phone-specific variant.
        const auto score = std::tuple{image.width()==image.height(),
                                      std::min(image.width(),image.height()),
                                      name.endsWith(u"~iphone.png")};
        if (best.isNull() || score > bestScore) {
            bestScore = score;
            best = std::move(image);
        }
    };
    for (const auto &name : names) {
        if (name.isEmpty()) continue;
        // Explicit .png names are exact. For a stem, look up only the standard
        // iPhone resource suffixes. No name from the plist becomes a path.
        if (name.endsWith(u".png",Qt::CaseInsensitive)) tryName(name);
        else for (const auto suffix : {u"@3x~iphone.png",u"@3x.png",u"@2x~iphone.png",u"@2x.png",u"~iphone.png",u".png"}) {
            auto variant = name;
            variant.append(QStringView(suffix));
            tryName(variant);
        }
    }
    return best;
}
} // namespace

QImage readBundleArtwork(const QDir &bundle, const QByteArray &plist) {
    const auto files = bundle.entryInfoList(QDir::Files | QDir::NoSymLinks);
    const auto groups = iconDeclarations(plist);
    if (std::any_of(groups.cbegin(),groups.cend(),[](const auto &g){ return !g.isEmpty(); })) {
        QHash<QString,QFileInfo> pngFiles;
        for (const auto &file : files)
            if (file.suffix().compare(u"png",Qt::CaseInsensitive)==0 && file.size() > 0 && file.size() <= maxIconBytes)
                pngFiles.insert(file.fileName(),file);
        for (const auto &group : groups)
            if (auto art = selectDeclared(group,pngFiles); !art.isNull())
                return art.scaled(720,720,Qt::KeepAspectRatio,Qt::SmoothTransformation);
    }

    // Preserve the original heuristic for older packages without usable icon
    // declarations, including their existing CgBI and artwork decoding.
    struct Candidate { int priority; QFileInfo file; };
    std::vector<Candidate> fallback;
    for (const auto &file : files) {
        const auto lower = file.fileName().toLower();
        const bool appIcon = lower.startsWith("appicon"), icon = appIcon || lower.startsWith("icon");
        if (((icon && lower.endsWith(".png")) || lower == "itunesartwork" || lower == "itunesartwork@2x") &&
            file.size() > 0 && file.size() <= maxIconBytes)
            fallback.push_back({appIcon ? 2 : 1,file});
    }
    std::sort(fallback.begin(),fallback.end(),[](const auto &a,const auto &b) {
        return std::pair(a.priority,a.file.size()) > std::pair(b.priority,b.file.size());
    });
    for (const auto &candidate : fallback)
        if (auto art = readIconImage(loadIconBytes(candidate.file)); !art.isNull())
            return art.scaled(720,720,Qt::KeepAspectRatio,Qt::SmoothTransformation);
    return {};
}
