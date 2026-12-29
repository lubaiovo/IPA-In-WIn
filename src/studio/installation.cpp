#include "library.h"
#include "bundle.h"
#include "environment.h"
#include "inflate.h"
#include "host_path.h"
#include "miniz.h"
#include <QDir>
#include <QFile>
#include <QHash>
#include <QRegularExpression>
#include <QSet>
#include <QTemporaryDir>
#include <QUuid>
#include <QtEndian>
#include <algorithm>
#include <atomic>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
void invalid(const QString &why) { throw std::runtime_error(why.toStdString()); }
struct Stopped {}; // by the user, which is not an error

bool validComponent(const QString &s) {
    static const QRegularExpression illegal(R"([<>:"/\\|?*\x00-\x1f])");
    static const QRegularExpression device(R"(^(CON|PRN|AUX|NUL|CONIN\$|CONOUT\$|(?:COM|LPT)[1-9¹²³])(?:\.|$))",
                                           QRegularExpression::CaseInsensitiveOption);
    return !s.isEmpty() && !s.endsWith('.') && !s.endsWith(' ') && !s.contains(illegal) && !s.contains(device);
}

QString decode(const QByteArray &raw) {
    const QString name = QString::fromUtf8(raw);
    if (name.toUtf8() != raw || name.contains(QChar::Null))
        invalid("IPA 路径编码无效，请重新打包后再导入");
    return name;
}

// Preserve iOS resource components which have no ordinary Windows spelling.
// Numbered names also represent a literal occurrence of the reserved prefix.
// Guest path resolution, including link targets, stays in the original names.
class InstalledNames {
    QHash<QString, QString> names;
    QByteArray table;
  public:
    QString host(const QString &part) {
        if (validComponent(part) && !part.startsWith(ipa::bundle_alias_prefix, Qt::CaseInsensitive))
            return part;
        if (part.isEmpty() || part=="." || part==".." || part.contains('\\') || part.contains(':') ||
            part.contains('/') || part.contains(QRegularExpression(R"([\x00-\x1f])")) || part.toUtf8().size()>255)
            invalid("无效的包内名称：" + part);
        const auto prior = names.constFind(part);
        if (prior != names.cend()) return *prior;
        const QString alias = QString::fromLatin1(ipa::bundle_alias_prefix) + QString::number(names.size()+1);
        names.insert(part, alias);
        table.append(part.toUtf8()).append('\n');
        return alias;
    }
    void save(const QTemporaryDir &stage) const {
        if (table.isEmpty()) return;
        QFile file(stage.filePath(ipa::bundle_names_file));
        const auto header = QByteArray(ipa::bundle_names_magic) + '\n';
        if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly) || file.write(header)!=header.size() ||
            file.write(table)!=table.size() || !file.flush())
            invalid("无法保存包内资源名称");
    }
};

struct Archive {
    QFile file;
    mz_zip_archive zip{};
    const uchar *data = nullptr;
    std::mutex fallback;
    explicit Archive(const QString &path) : file(path) {
        if (!file.open(QIODevice::ReadOnly))
            invalid(file.errorString());
        const qint64 size = file.size();
        data = size > 0 ? file.map(0, size) : nullptr;
        // miniz allocates its central directory and index arrays via realloc, before we see any names.
        zip.m_pRealloc = [](void *opaque, void *p, size_t count, size_t width) -> void * {
            if (width && count > (128u << 20) / width)
                return nullptr;
            return miniz_def_realloc_func(opaque, p, count, width);
        };
        if (!data || !mz_zip_reader_init_mem(&zip, data, size_t(size), MZ_ZIP_FLAG_DO_NOT_SORT_CENTRAL_DIRECTORY))
            invalid("无法读取 IPA 压缩包或目录过大");
    }
    ~Archive() { mz_zip_reader_end(&zip); }
    Archive(const Archive &) = delete;
};

// A regular member, checked in archive order, written after all of them.
struct Member {
    mz_uint index;
    QString dest, relative;
    quint64 size, offset, compressed;
    unsigned method, crc;
};

// Empty when `member` is written and matches its CRC.
QString writeMember(Archive &archive, const Member &member) {
    QFile out(member.dest);
    if (!out.open(QIODevice::ReadWrite | QIODevice::NewOnly))
        return "无法创建：" + member.relative;
    const QString failed = "文件解压或校验失败：" + member.relative;
    if (member.size && !out.resize(qint64(member.size)))
        return failed;
    // Empty files still have a local header and may contain a deflate stream.
    uchar empty = 0;
    uchar *target = member.size ? out.map(0, qint64(member.size)) : &empty;
    if (!target)
        return failed;
    bool ok = ipa::unzip_member(archive.data, archive.zip.m_archive_size, member.offset, member.compressed,
                                member.method, member.crc, target, member.size);
    if (!ok && member.compressed) {
        // Only the fallback modifies miniz state. All workers use the same validated directory.
        std::lock_guard lock(archive.fallback);
        ok = mz_zip_reader_extract_to_mem(&archive.zip, member.index, target, size_t(member.size), 0);
    }
    return (!member.size || out.unmap(target)) && ok && out.size() == qint64(member.size) ? QString() : failed;
}

// The App Store encrypts the program for one phone; without that phone it cannot run. This is known
// from the first kilobytes, before gigabytes are unpacked. Whatever looks unusual here counts as not
// encrypted, because the runner reads the whole file and decides.
bool encrypted(mz_zip_archive &zip, mz_uint program) {
    const std::unique_ptr<mz_zip_reader_extract_iter_state, decltype(&mz_zip_reader_extract_iter_free)> stream(
        mz_zip_reader_extract_iter_new(&zip, program, 0), mz_zip_reader_extract_iter_free);
    QByteArray head;
    const auto reach = [&](qsizetype size) {
        while (stream && head.size() < size) {
            const auto had = head.size();
            head.resize(std::max<qsizetype>(size, had + 32768));
            const auto got = mz_zip_reader_extract_iter_read(stream.get(), head.data() + had, size_t(head.size() - had));
            head.resize(had + qsizetype(got));
            if (!got)
                break;
        }
        return head.size() >= size;
    };
    const auto little = [&](qsizetype at) { return qFromLittleEndian<quint32>(head.constData() + at); };
    const auto big = [&](qsizetype at) { return qFromBigEndian<quint32>(head.constData() + at); };
    qsizetype slice = 0;
    if (reach(8) && big(0) == 0xcafebabe) { // mach-o/fat.h: programs for several processors in one file
        const auto count = std::min<quint32>(big(4), 16);
        if (!reach(8 + 20 * qsizetype(count)))
            return false;
        for (quint32 i = 0; i < count; ++i)
            if (big(8 + 20 * i) == 0x0100000c) // CPU_TYPE_ARM64
                slice = big(16 + 20 * i);
    }
    // This is only an early diagnostic. A fat header can point almost 4 GiB away.
    if (slice > 4 * 1024 * 1024 || !reach(slice + 32) || little(slice) != 0xfeedfacf) // mach-o/loader.h: mach_header_64
        return false;
    const auto commands = little(slice + 16), size = little(slice + 20);
    if (size > (1 << 20) || !reach(slice + 32 + size))
        return false;
    for (qsizetype i = 0, at = slice + 32, end = at + size; i < commands && at + 8 <= end; ++i) {
        if (little(at) == 0x2c && at + 20 <= end) // LC_ENCRYPTION_INFO_64
            return little(at + 16) != 0;
        at += std::max<quint32>(8, little(at + 4));
    }
    return false;
}

constexpr qint64 reserve = 300000000; // for the first saves and logs

// Refuses what cannot work before anything is written.
void checkMembers(Archive &archive, const std::vector<Member> &members, const QString &app, qint64 bytes, const QString &parent) {
    const auto find = [&](const QString &name) {
        return std::find_if(members.cbegin(), members.cend(), [&](const Member &m) { return m.relative == app + "/" + name; });
    };
    if (const auto plist = find("Info.plist"); plist != members.cend() && plist->size <= 4 * 1024 * 1024) {
        std::vector<uint8_t> data(plist->size);
        if (mz_zip_reader_extract_to_mem(&archive.zip, plist->index, data.data(), data.size(), 0)) {
            const auto info = ipa::read_info_plist(data);
            const auto name = info.find("CFBundleExecutable");
            const auto program = name == info.end() ? members.cend() : find(QString::fromStdString(name->second));
            if (program != members.cend() && encrypted(archive.zip, program->index))
                invalid("这个 IPA 还带着 App Store 的加密，装上也打不开。请换用已经解密的 IPA。");
        }
    }
    const qint64 room = freeSpace(parent);
    if (room >= 0 && room < bytes + reserve)
        invalid("磁盘空间不够：解压后需要 " + formatSize(bytes) + "，" + driveName(parent) + "现在只剩 " + formatSize(room) + "。请腾出空间后再导入。");
}

// Several threads write the members, largest first: a game engine framework
// of several hundred MB alone takes as long as all the others together.
void writeMembers(Archive &archive, std::vector<Member> &members, InstallWatch *watch) {
    if (members.empty())
        return;
    std::sort(members.begin(), members.end(), [](const Member &a, const Member &b) { return a.size > b.size; });
    std::atomic<size_t> next{0};
    std::mutex mutex;
    QString failure;
    std::exception_ptr exception;
    const auto run = [&] {
        try {
            for (size_t i; (i = next.fetch_add(1)) < members.size();) {
                {
                    std::lock_guard lock(mutex);
                    if (exception || !failure.isEmpty())
                        break;
                }
                if (watch && watch->stop)
                    break;
                const QString error = writeMember(archive, members[i]);
                if (!error.isEmpty()) {
                    std::lock_guard lock(mutex);
                    if (failure.isEmpty())
                        failure = error;
                    break;
                }
                if (watch)
                    watch->done += qint64(members[i].size);
            }
        } catch (...) {
            std::lock_guard lock(mutex);
            exception = std::current_exception();
        }
    };
    {
        // Join even if the OS refuses to create another thread.
        std::vector<std::jthread> threads;
        const unsigned count = std::clamp(std::thread::hardware_concurrency(), 1u, 16u);
        for (unsigned i = 1; i < count && i < members.size(); ++i)
            threads.emplace_back(run);
        run();
    }
    if (exception)
        std::rethrow_exception(exception);
    if (!failure.isEmpty())
        invalid(failure);
    if (watch && watch->stop)
        throw Stopped{};
}

Entry readInstallation(const QString &slot) {
    requirePlainPath(slot);
    requirePlainPath(slot + "/install.json");
    const auto metadata = readObject(slot + "/install.json");
    const auto app = metadata.value("app").toString();
    if (!validComponent(app) || !app.endsWith(".app"))
        invalid("无效的安装记录，请刷新应用库后重试：" + slot);
    requirePlainPath(slot + "/" + app);
    Entry entry = inspectPackage(slot + "/" + app);
    entry.bytes = metadata.value("bytes").toInteger();
    entry.source = metadata.value("source").toString();
    if (entry.id.isEmpty())
        entry.id = metadata.value("bundleId").toString();
    if (!metadata.contains("bundleId") && !entry.id.isEmpty()) {
        auto migrated = metadata;
        migrated["bundleId"] = entry.id;
        saveObject(slot + "/install.json", migrated);
    }
    return entry;
}

// Diagnostics only: a collision remains a refusal. Never use this metadata to
// authorize installation, choose a target path, or change installed content.
struct ImportIdentity {
    QString id, version, build;
};

constexpr qsizetype infoLimit = 4 * 1024 * 1024;

ImportIdentity importIdentity(const std::vector<uint8_t> &bytes) {
    const auto info = ipa::read_info_plist(bytes);
    const auto field = [&](const char *name) {
        const auto it = info.find(name);
        return it == info.end() ? QString() : QString::fromStdString(it->second);
    };
    static const QRegularExpression identifier(R"(\A[A-Za-z0-9][A-Za-z0-9.-]{0,254}\z)");
    static const QRegularExpression version(R"(\A[A-Za-z0-9][A-Za-z0-9.+_-]{0,63}\z)");
    const auto id = field("CFBundleIdentifier");
    if (!identifier.match(id).hasMatch())
        return {};
    const auto shortVersion = field("CFBundleShortVersionString");
    const auto build = field("CFBundleVersion");
    return {id, version.match(shortVersion).hasMatch() ? shortVersion : QString(),
                version.match(build).hasMatch() ? build : QString()};
}

ImportIdentity archivedIdentity(const QFileInfo &source) {
    if (!source.isFile())
        return {};
    std::string reason;
    auto bundle = ipa::Bundle::open(source.absoluteFilePath().toStdString(), reason);
    if (!bundle)
        return {};
    const auto size = bundle->size("Info.plist");
    if (!size || !*size || *size > uint64_t(infoLimit))
        return {};
    const auto data = bundle->read("Info.plist");
    return data && data->size() == *size ? importIdentity(*data) : ImportIdentity{};
}

ImportIdentity installedIdentity(const QString &slot) {
    const auto app = readObject(slot + "/install.json").value("app").toString();
    if (!validComponent(app) || !app.endsWith(".app"))
        return {};
    QFile plist(slot + u'/' + app + "/Info.plist");
    if (!plist.open(QIODevice::ReadOnly) || plist.size() <= 0 || plist.size() > infoLimit)
        return {};
    const auto data = plist.read(infoLimit + 1);
    if (data.size() != plist.size() || data.size() > infoLimit)
        return {};
    return importIdentity(std::vector<uint8_t>(data.begin(), data.end()));
}

QString identityText(const ImportIdentity &id) {
    QStringList fields{id.id};
    if (!id.version.isEmpty())
        fields << "版本 " + id.version;
    if (!id.build.isEmpty())
        fields << "构建 " + id.build;
    return fields.join("，");
}

QString importCollision(const QFileInfo &incoming, const QString &existingSlot, const QFileInfo &existingArchive = {}) {
    const bool installed = !existingSlot.isEmpty();
    const QString fallback = installed ? "已有同名安装，已保留现有内容。请改个名字再导入。" : "库中已有同名 IPA。请改个名字再导入。";
    try {
        const auto current = installed ? installedIdentity(existingSlot) : archivedIdentity(existingArchive);
        const auto next = archivedIdentity(incoming);
        if (current.id.isEmpty() || next.id.isEmpty())
            return fallback;
        const auto distinct = [](const QString &a, const QString &b) {
            return !a.isEmpty() && !b.isEmpty() && a != b;
        };
        QString heading, help;
        if (current.id != next.id) {
            heading = "文件名相同，但不是同一个应用";
            help = "把新文件改个名字再导入，就能装上。";
        } else if (distinct(current.version, next.version) || distinct(current.build, next.build)) {
            heading = "文件名相同，但属于同一应用的不同版本";
            help = "要换成新版本：先卸载旧的（存档默认会留着），再导入这个文件。";
        } else if (current.version == next.version && current.build == next.build &&
                 (!current.version.isEmpty() || !current.build.isEmpty())) {
            heading = installed ? "同一应用的同一版本已安装" : "库中已有同一应用同一版本的 IPA";
            help = installed ? "不需要重复安装；如需重装，请先卸载已有版本（存档默认会留着）。"
                             : "应用库里已经有这个文件，不需要再导入。";
        } else
            heading = "文件名相同，应用标识相同，但无法对照版本";
        return heading + "。现有：" + identityText(current) + "；新包：" + identityText(next) +
               "。未覆盖现有内容。" + help;
    } catch (const std::exception &) {
        return fallback;
    }
}

// A previous uninstall still suppresses automatic imports until the new slot exists.
// Once published, it must never look like a request to uninstall the new application.
void finishReinstall(const QString &record, const QJsonObject &old, const QString &id) {
    const bool keep = old.value("keepsData").toBool() && old.value("id").toString() != id;
    const auto receipt = QFileInfo(record).absolutePath() + "/kept-" + QUuid::createUuid().toString(QUuid::Id128) + ".json";
    if (!(keep ? QFile::rename(record, receipt) : QFile::remove(record)))
        invalid("应用已经安装，无法清除旧卸载记录，请刷新应用库重试");
}

Preparation preparationFor(const Library &lib, const Entry &entry, Preparation::Kind kind) {
    // Don't keep a copy of the shelf artwork for every pending check.
    Entry app;
    app.path = entry.path;
    app.id = entry.id;
    return {kind, app.id, app.path, entry.title, [lib, app](QProcess &process) {
        return lib.prepareFirstOpen(process, app);
    }};
}

Entry install(const Library &lib, const QFileInfo &source, const QString &parent, bool reuse, InstallWatch *watch) {
    const auto checkStop = [watch] {
        if (watch && watch->stop)
            throw Stopped{};
    };
    const auto key = source.completeBaseName();
    if (!validComponent(key))
        invalid("无法使用此 IPA 文件名创建安装目录，请把文件改成普通名字后再导入");
    requirePlainPath(QFileInfo(parent).absolutePath());
    requirePlainPath(parent);
    const QString slot = parent + "/" + key;
    if (QFileInfo::exists(slot)) {
        if (reuse)
            return readInstallation(slot);
        invalid(importCollision(source, slot));
    }
    if (!QDir().mkpath(parent))
        invalid("无法创建安装目录，请检查文件夹权限和磁盘空间");
    // Stage next to the destination, so publishing the directory is a single rename.
    const auto staging = QFileInfo(parent).absolutePath() + "/.staging";
    requirePlainPath(staging);
    if (!QDir().mkpath(staging))
        invalid("无法创建解压工作目录，请检查文件夹权限和磁盘空间");
    QTemporaryDir stage(staging + "/unpack-XXXXXX");
    if (!stage.isValid())
        invalid("无法创建临时解压目录，请检查文件夹权限和磁盘空间");
    Archive archive(source.absoluteFilePath());
    QString app;
    QHash<QString, QString> spellings;
    InstalledNames names;
    QHash<QString, QString> destinations;
    QSet<QString> files;
    QHash<QString, QString> links;
    std::vector<Member> members;
    qint64 bytes = 0;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&archive.zip); ++i) {
        checkStop();
        const auto length = mz_zip_reader_get_filename(&archive.zip, i, nullptr, 0);
        if (!length)
            invalid("无法读取 IPA 条目名");
        QByteArray raw(length, Qt::Uninitialized);
        mz_zip_reader_get_filename(&archive.zip, i, raw.data(), length);
        raw.chop(1);
        if (!raw.startsWith("Payload/"))
            continue;
        const bool dir = raw.endsWith('/');
        if (dir)
            raw.chop(1);
        const auto path = decode(raw);
        const auto parts = path.split('/');
        if (parts.size() < 2 || !parts[1].endsWith(".app"))
            continue;
        // Prefixes are retained for case checks, and cleanup descends recursively.
        if (parts.size() > 256)
            invalid("IPA 目录层级过深，无法安装，请换一个 IPA 文件");
        if (app.isEmpty())
            app = parts[1];
        if (app != parts[1])
            invalid("Payload 中有多个顶层 .app，无法安装，请换一个 IPA 文件");
        QString relative, local;
        for (int j = 1; j < parts.size(); ++j) {
            if (j==1 && !validComponent(parts[j]))
                invalid("无法安装这个路径，请换一个 IPA 文件：" + path);
            if (!relative.isEmpty()) {
                relative += '/';
                local += '/';
            }
            relative += parts[j];
            local += j==1 ? parts[j] : names.host(parts[j]);
            const auto folded = local.toCaseFolded();
            auto prior = spellings.constFind(folded);
            if (prior != spellings.cend() && *prior != relative)
                invalid("Windows 文件名大小写冲突，请修改文件名后重新打包：" + relative);
            if (prior == spellings.cend())
                spellings.insert(folded, relative);
        }
        const QString dest = stage.filePath(local);
        if (!QDir().mkpath(dir ? dest : QFileInfo(dest).absolutePath()))
            invalid("无法创建目录：" + relative);
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(&archive.zip, i, &stat))
            invalid("无法读取条目信息：" + relative);
        const unsigned type = (stat.m_external_attr >> 16) & 0170000;
        if (dir) {
            if (stat.m_uncomp_size || (type && type != 0040000))
                invalid("不支持的目录类型：" + relative);
            continue;
        }
        // miniz treats directory entries and zero compressed lengths as successful empty extracts.
        if (!stat.m_is_supported || stat.m_is_directory || (!stat.m_comp_size && stat.m_uncomp_size) ||
            (!stat.m_uncomp_size && stat.m_crc32) || (!stat.m_method && stat.m_comp_size != stat.m_uncomp_size) ||
            stat.m_local_header_ofs > archive.zip.m_archive_size ||
            stat.m_comp_size > archive.zip.m_archive_size - stat.m_local_header_ofs)
            invalid("无效或不支持的 IPA 条目：" + relative);
        if (files.contains(relative) || links.contains(relative))
            invalid("重复的 IPA 条目：" + relative);
        destinations.insert(relative, dest);
        if (type == 0120000) {
            if (!stat.m_uncomp_size || stat.m_uncomp_size > 4096)
                invalid("无效的包内链接：" + relative);
            QByteArray target(qsizetype(stat.m_uncomp_size), Qt::Uninitialized);
            if (!mz_zip_reader_extract_to_mem(&archive.zip, i, target.data(), target.size(), 0))
                invalid("无法读取包内链接：" + relative);
            const QString to = decode(target);
            if (to.startsWith('/') || to.contains('\\') || to.contains(':'))
                invalid("无效的链接目标：" + relative);
            links.insert(relative, QDir::cleanPath(relative.section('/', 0, -2) + "/" + to));
            continue;
        }
        if (type && type != 0100000)
            invalid("不支持的包内文件类型：" + relative);
        if (stat.m_uncomp_size > quint64(std::numeric_limits<qint64>::max() - reserve - bytes))
            invalid("IPA 解压后大小超出支持范围，无法安装这个 IPA");
        members.push_back({i, dest, relative, stat.m_uncomp_size, stat.m_local_header_ofs, stat.m_comp_size,
                           stat.m_method, stat.m_crc32});
        bytes += qint64(stat.m_uncomp_size);
        files.insert(relative);
    }
    if (app.isEmpty())
        invalid("IPA 缺少应用文件（Payload/*.app），不是有效的 iOS 应用安装包");
    checkStop();
    checkMembers(archive, members, app, bytes, parent);
    if (watch) {
        watch->done = 0;
        watch->total = bytes;
    }
    writeMembers(archive, members, watch);
    // File links are aliases to verified members of this staging directory.
    for (auto i = links.cbegin(); i != links.cend(); ++i) {
        checkStop();
        QString target = i.value();
        QSet<QString> seen;
        while (links.contains(target) && !seen.contains(target)) {
            checkStop();
            seen.insert(target);
            target = links.value(target);
        }
        if (!files.contains(target))
            invalid("链接没有指向包内普通文件：" + i.key());
        std::error_code ec;
        std::filesystem::create_hard_link(ipa::host_tree_root(destinations.value(target).toStdWString()),
                                          ipa::host_tree_root(destinations.value(i.key()).toStdWString()), ec);
        if (ec)
            invalid("无法创建包内文件链接：" + i.key());
    }
    names.save(stage);
    auto entry = inspectPackage(stage.filePath(app), false);
    if (!entry.error.isEmpty())
        invalid(entry.error);
    saveObject(stage.filePath("install.json"),
               {{"app", app}, {"bytes", bytes}, {"source", source.absoluteFilePath()}, {"bundleId", entry.id}});
    if (watch && watch->beforeCommit)
        watch->beforeCommit(entry.id);
    const auto lease = lib.appLease(entry.id, false);
    const auto record = lib.removalRecord(slot);
    QJsonObject old;
    if (QFileInfo::exists(record)) {
        if (reuse || QFileInfo::exists(slot))
            invalid("安装记录已改变，请刷新应用库");
        requirePlainPath(QFileInfo(record).absolutePath());
        requirePlainPath(record);
        try {
            old = readObject(record);
        } catch (const InvalidJson &) {
            if (!QFile::copy(record, record + ".坏的-" + QUuid::createUuid().toString(QUuid::Id128)))
                throw;
        }
        old["reinstalling"] = true;
        saveObject(record, old);
    }
    checkStop(); // the rename commits the installation
    if (!QDir().rename(stage.path(), slot)) {
        if (reuse && QFileInfo::exists(slot))
            return readInstallation(slot);
        invalid("安装目录已存在或无法写入，请刷新应用库后重试：" + slot);
    }
    stage.setAutoRemove(false);
    if (!old.isEmpty())
        finishReinstall(record, old, entry.id);
    entry.path = slot + "/" + app;
    if (watch)
        watch->installed.append(preparationFor(lib, entry, Preparation::Install));
    return reuse ? readInstallation(slot) : entry;
}

Entry failed(const QString &path, const std::exception &error) {
    Entry entry;
    entry.path = path;
    entry.title = QFileInfo(path).completeBaseName();
    entry.error = QString::fromUtf8(error.what());
    return entry;
}
} // namespace

QVector<Entry> Library::installedEntries(InstallWatch *watch) const {
    // What an installation left behind that was cut off, for example by a power failure.
    for (const auto &old : QDir(appRoot() + "/installed/.staging").entryInfoList({"unpack-*"}, QDir::Dirs | QDir::NoSymLinks))
        if (old.lastModified().daysTo(QDateTime::currentDateTime()) >= 2)
            try {
                requirePlainPath(appRoot() + "/installed");
                requirePlainPath(appRoot() + "/installed/.staging");
                eraseTree(old.absoluteFilePath());
            } catch (const std::exception &) { // something still reads it; there will be another time
            }
    QVector<Entry> entries;
    const QString unfinished = "上次卸载尚未完成，请再次选择卸载应用。";
    for (const QString &group : {QString("apps"), QString("games")}) {
        const QString parent = appRoot() + "/installed/" + group;
        const QDir archives(group == "apps" ? appRoot() + "/apps" : workspace + "/.build/games");
        QSet<QString> seen;
        for (const auto &slot : QDir(parent).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            seen.insert(slot.fileName().toCaseFolded());
            try {
                requirePlainPath(appRoot() + "/installed");
                requirePlainPath(parent);
                const QString record = removalRecord(slot.absoluteFilePath());
                const auto pending = readRecord(record);
                if (pending.value("reinstalling").toBool()) {
                    const auto entry = readInstallation(slot.absoluteFilePath());
                    if (!entry.error.isEmpty())
                        invalid(entry.error);
                    requirePlainPath(QFileInfo(record).absolutePath());
                    requirePlainPath(record);
                    const auto lease = appLease(entry.id, false);
                    if (readRecord(record) == pending)
                        finishReinstall(record, pending, entry.id);
                    else if (QFileInfo::exists(record))
                        invalid("安装记录已改变，请刷新应用库");
                    entries.append(entry);
                } else if (pending.isEmpty()) {
                    entries.append(readInstallation(slot.absoluteFilePath()));
                    if (QFileInfo::exists(record)) // a damaged one
                        entries.last().error = unfinished;
                } else {
                    const auto leaf = pending.value("app").toString();
                    if (!validComponent(leaf) || !leaf.endsWith(".app"))
                        invalid("无效的卸载记录，请刷新应用库后重试");
                    Entry entry;
                    entry.path = slot.absoluteFilePath() + "/" + leaf;
                    entry.title = pending.value("title").toString(slot.fileName());
                    entry.id = pending.value("id").toString();
                    entry.error = unfinished;
                    entries.append(entry);
                }
            } catch (const std::exception &e) {
                entries.append(failed(slot.absoluteFilePath(), e));
            }
        }
        for (const auto &ipa : archives.entryInfoList({"*.ipa"}, QDir::Files)) {
            if (seen.contains(ipa.completeBaseName().toCaseFolded()) ||
                QFileInfo::exists(removalRecord(parent + "/" + ipa.completeBaseName())))
                continue;
            if (watch && watch->stop)
                break; // the rest waits for the next look at the library
            try {
                entries.append(install(*this, ipa, parent, true, watch));
            } catch (const Stopped &) {
            } catch (const std::exception &e) {
                entries.append(failed(ipa.absoluteFilePath(), e));
            }
        }
    }
    if (watch && watch->collectExisting && !entries.isEmpty() && runnerKnows("--check")) {
        QSet<QString> newIds;
        for (const auto &job : watch->installed)
            newIds.insert(job.id.toCaseFolded());
        for (const auto &entry : entries)
            if (entry.error.isEmpty() && !newIds.contains(entry.id.toCaseFolded()))
                watch->existing.append(preparationFor(*this, entry, Preparation::Check));
    }
    return entries;
}

QStringList Library::importFiles(const QStringList &paths, InstallWatch *watch) const {
    QStringList errors;
    for (const auto &path : paths) {
        const QFileInfo source(path);
        if (watch) {
            if (watch->stop)
                break;
            watch->total = 0; // not known before the package is read
            watch->done = 0;
            ++watch->package;
        }
        try {
            if (!source.isFile() || source.suffix().compare("ipa", Qt::CaseInsensitive))
                invalid("请选择 IPA 文件");
            const bool games =
                source.canonicalPath() == QFileInfo(workspace + "/.build/games").canonicalFilePath();
            const auto parent = appRoot() + (games ? "/installed/games" : "/installed/apps");
            const auto slot = parent + "/" + source.completeBaseName();
            const auto record = removalRecord(slot);
            const bool removed = QFileInfo::exists(record), installed = QFileInfo::exists(slot);
            const QFileInfo archive(appRoot() + "/apps/" + source.fileName());
            if (!games && !removed && archive.exists() &&
                source.canonicalPath() != QFileInfo(appRoot() + "/apps").canonicalFilePath())
                invalid(importCollision(source, installed ? slot : QString(), archive));
            if (removed && installed) {
                if (readRecord(record).value("reinstalling").toBool())
                    invalid("重新安装尚未完成，请先刷新应用库。");
                invalid("上次卸载还没有做完。请先在应用库里再卸载它一次，然后重新导入。");
            }
            install(*this, source, parent, false, watch);
        } catch (const Stopped &) {
        } catch (const std::exception &e) {
            errors << source.fileName() + "：" + QString::fromUtf8(e.what());
        }
    }
    return errors;
}
