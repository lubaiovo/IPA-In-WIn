#include "library.h"
#include "host_path.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QSet>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>
#include <windows.h>
#include <winsqlite/winsqlite3.h>

namespace {
void fail(const QString &why) { throw std::runtime_error(why.toStdString()); }
QString digest(const QString &name) {
    return QString::fromLatin1(QCryptographicHash::hash(name.toUtf8(), QCryptographicHash::Sha256).toHex());
}
bool holdsAnything(const QString &folder) {
    return !QDir(folder).isEmpty(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
}

// Players from before this library do not hold its lease. Their SQLite handles deny this exclusive
// read; the handles returned here keep such a player away until the saves are gone.
using Handles = std::vector<std::shared_ptr<void>>;
Handles holdSaves(const QStringList &devices, const QString &id) {
    Handles held;
    for (const auto &device : devices) {
        requirePlainPath(device);
        const QString volumes = device + "/volumes";
        const QString volume = volumes + "/" + digest(id);
        requirePlainPath(volumes);
        requirePlainPath(volume);
        const QString db = volume + "/volume.sqlite3";
        if (QFileInfo::exists(db)) {
            requirePlainPath(db);
            HANDLE h = CreateFileW(ipa::host_tree_root(db.toStdWString()).c_str(), GENERIC_READ, FILE_SHARE_DELETE, nullptr,
                                   OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE)
                fail("应用存档仍在使用，请关闭该应用后重试。");
            held.emplace_back(h, [](void *p) { CloseHandle(p); });
        }
    }
    return held;
}

// The backup of a migrated volume belongs to the user and stays.
const QString migrated = "volume-before-external-files.sqlite3";

struct Database {
    sqlite3 *db = nullptr;
    explicit Database(const QString &path) {
        requirePlainPath(path);
        if (sqlite3_open_v2(path.toUtf8().constData(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
            sqlite3_close(db);
            fail("无法打开钥匙串数据库：" + path);
        }
        sqlite3_busy_timeout(db, 1500);
    }
    ~Database() { sqlite3_close(db); }
    void exec(const char *sql) {
        if (sqlite3_exec(db, sql, nullptr, nullptr, nullptr) != SQLITE_OK)
            fail("钥匙串清理失败：" + QString::fromUtf8(sqlite3_errmsg(db)));
    }
};

void clearKeychain(const QString &path, const QString &id) {
    if (!QFileInfo::exists(path))
        return;
    Database store(path);
    store.exec("PRAGMA secure_delete=ON; BEGIN IMMEDIATE;"
               "CREATE TABLE IF NOT EXISTS item_owners(item_id INTEGER PRIMARY KEY,bundle TEXT NOT NULL);"
               "CREATE TRIGGER IF NOT EXISTS drop_item_owner AFTER DELETE ON items BEGIN "
               "DELETE FROM item_owners WHERE item_id=OLD.id; END;");
    sqlite3_stmt *raw = nullptr;
    // Older databases tracked access groups only. Match a private bundle group or its
    // ten-character signing prefix. Other creators and unattributed shared groups survive.
    const char *sql = "DELETE FROM items WHERE id IN (SELECT item_id FROM item_owners WHERE bundle=?1) "
                      "OR (NOT EXISTS(SELECT 1 FROM item_owners WHERE item_id=items.id) AND "
                      "(agrp=?1 OR (substr(agrp,11)='.'||?1 AND substr(agrp,1,10) NOT GLOB '*[^A-Z0-9]*')))";
    if (sqlite3_prepare_v2(store.db, sql, -1, &raw, nullptr) != SQLITE_OK)
        fail("无法读取钥匙串项目：" + QString::fromUtf8(sqlite3_errmsg(store.db)));
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(raw, sqlite3_finalize);
    const auto bytes = id.toUtf8();
    if (sqlite3_bind_text(raw, 1, bytes.constData(), bytes.size(), SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_step(raw) != SQLITE_DONE)
        fail("无法清理应用钥匙串：" + QString::fromUtf8(sqlite3_errmsg(store.db)));
    store.exec("COMMIT");
}
// Erases the saves in all of the devices. No other version leaves any behind either, whatever its record says.
void eraseData(const Library &lib, const QString &id, const QStringList &devices, Handles held) {
    for (const auto &device : devices) {
        clearKeychain(device + "/keychain.sqlite3", id);
        const QDir volume(device + "/volumes/" + digest(id));
        for (const auto &file :
             volume.entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot))
            if (file.fileName() != migrated)
                eraseTree(file.absoluteFilePath());
    }
    held.clear();
    for (const auto &device : devices) {
        const QDir volume(device + "/volumes/" + digest(id));
        if (volume.exists() && !QFileInfo::exists(volume.filePath(migrated)))
            eraseTree(volume.absolutePath());
    }
    eraseTree(lib.appRoot() + "/installed/.devices/" + digest(id));
    eraseTree(lib.ownDisplayPath(id));
    eraseTree(lib.keyMapFolder(id));
    for (const auto &file : QDir(lib.appRoot() + "/installed/.removed").entryInfoList({"*.json"}, QDir::Files)) {
        auto record = readRecord(file.absoluteFilePath());
        if (record.value("id").toString() != id || !record.value("keepsData").toBool())
            continue;
        record["keepsData"] = false;
        saveObject(file.absoluteFilePath(), record);
    }
}
} // namespace

void requirePlainPath(const QString &path) {
    const auto wide = ipa::host_tree_root(path.toStdWString());
    const DWORD attr = GetFileAttributesW(wide.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        const auto code = GetLastError();
        if (code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND && code != ERROR_INVALID_DRIVE)
            fail("无法核对目录或文件位置：" + path);
    } else if (attr & FILE_ATTRIBUTE_REPARSE_POINT)
        fail("目录或数据库是链接，请先核对实际位置：" + path);
}

void eraseTree(const QString &path) {
    // Written in full, a path may be longer than the 260 characters that Windows takes otherwise.
    const QString native = QDir::toNativeSeparators(QDir::cleanPath(path));
    const auto wide = (native.startsWith("\\\\") ? "\\\\?\\UNC" + native.mid(1) : "\\\\?\\" + native).toStdWString();
    DWORD attr = GetFileAttributesW(wide.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        auto code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
            return;
        fail("无法访问：" + path);
    }
    const bool directory = attr & FILE_ATTRIBUTE_DIRECTORY;
    if (directory && !(attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
        const QDir folder(path);
        for (const auto &child :
             folder.entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot))
            eraseTree(child.absoluteFilePath());
    }
    if (attr & FILE_ATTRIBUTE_READONLY)
        SetFileAttributesW(wide.c_str(), attr & ~FILE_ATTRIBUTE_READONLY);
    if (!(directory ? RemoveDirectoryW(wide.c_str()) : DeleteFileW(wide.c_str())))
        fail("无法删除文件，请关闭占用它的程序，再试一次：" + path);
}

QString Library::removalRecord(const QString &slot) const {
    return appRoot() + "/installed/.removed/" + digest(QDir::cleanPath(slot).toCaseFolded()) + ".json";
}

std::shared_ptr<void> Library::appLease(const QString &id, bool exclusive) const {
    const QString locks = appRoot() + "/installed/.locks";
    if (!QDir().mkpath(locks))
        fail("无法创建应用锁目录");
    const auto file = ipa::host_tree_root((locks + "/" + digest(id)).toStdWString());
    HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, exclusive ? 0 : FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        fail("应用正在运行或正在卸载，请关闭这个应用后再试一次。");
    return std::shared_ptr<void>(handle, [](void *p) { CloseHandle(p); });
}

QString Library::ownDisplayPath(const QString &id) const { return appRoot() + "/installed/.display/" + digest(id) + ".json"; }

void Library::rememberDevice(const QString &id, const QString &device) const {
    const auto folder = appRoot() + "/installed/.devices/" + digest(id);
    if (!QDir().mkpath(folder))
        fail("无法记录应用使用的设备目录");
    const auto file = folder + "/" + digest(device.toCaseFolded()) + ".json";
    if (!QFileInfo::exists(file))
        saveObject(file, {{"device", device}, {"workspace", workspace}});
}

QString Library::checkedSlot(const Entry &entry) const {
    const QFileInfo app(entry.path);
    const QString slot = app.absolutePath();
    const QString group = QFileInfo(slot).absolutePath();
    const QString installed = appRoot() + "/installed";
    if (group != installed + "/apps" && group != installed + "/games")
        fail("无法卸载：这个应用的安装信息不完整，请刷新应用库后重试。");
    requirePlainPath(installed);
    requirePlainPath(group);
    requirePlainPath(slot);
    requirePlainPath(entry.path);
    return slot;
}

// Every device that may hold data of the application, each once.
QStringList Library::devicesOf(const QString &id, const QStringList &known) const {
    const QString installed = appRoot() + "/installed", history = installed + "/.devices/" + digest(id);
    requirePlainPath(installed + "/.devices");
    requirePlainPath(history);
    QStringList devices = known;
    for (const auto &file : QDir(history).entryInfoList({"*.json"}, QDir::Files)) {
        requirePlainPath(file.absoluteFilePath());
        const auto record = readRecord(file.absoluteFilePath());
        if (const QString device = record.value("device").toString(); !device.isEmpty())
            devices.append(recordedDevice(device, record));
    }
    const QString defaults = appRoot() + "/sandboxes/native-devices";
    requirePlainPath(defaults);
    for (const auto &device : QDir(defaults).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks))
        devices.append(device.absoluteFilePath());
    QSet<QString> distinct;
    QStringList resolved;
    for (const auto &device : devices) {
        if (device.isEmpty() || !QDir::isAbsolutePath(device)) // from a damaged record
            continue;
        const auto path = realPath(QDir::cleanPath(QDir::fromNativeSeparators(device)));
        if (!distinct.contains(path.toCaseFolded())) {
            distinct.insert(path.toCaseFolded());
            resolved.append(path);
        }
    }
    return resolved;
}

// The identifiers of everything that is installed, except in `slot`.
static QSet<QString> installedIds(const Library &lib, const QString &slot = {}) {
    QSet<QString> ids;
    for (const QString group : {"/installed/apps", "/installed/games"})
        for (const auto &other : QDir(lib.appRoot() + group).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            const QString path = other.absoluteFilePath();
            if (path == slot)
                continue;
            const auto removing = readRecord(lib.removalRecord(path));
            ids << readRecord(path + "/install.json").value("bundleId").toString();
            if (!removing.value("reinstalling").toBool())
                ids << removing.value("id").toString();
        }
    return ids;
}
bool Library::installedBeside(const QString &id, const QString &slot) const { return installedIds(*this, slot).contains(id); }

void Library::uninstall(const Entry &entry, const QJsonObject &state, bool withData) const {
    const QFileInfo app(entry.path);
    const QString slot = checkedSlot(entry);
    const auto record = removalRecord(slot);
    requirePlainPath(QFileInfo(record).absolutePath());
    const auto pending = readRecord(record);
    if (pending.value("reinstalling").toBool())
        fail("重新安装尚未完成，请返回应用库后重试。");
    const auto metadata = pending.isEmpty() ? readObject(slot + "/install.json") : QJsonObject{};
    const auto id = metadata.value("bundleId").toString(pending.value("id").toString(entry.id));
    if (id.isEmpty() || (!entry.id.isEmpty() && entry.id != id) ||
        metadata.value("app").toString(pending.value("app").toString()) != app.fileName())
        fail("无法确认这个应用的安装信息，没有卸载。请刷新应用库后重试。");
    // Records from before saves could stay do not name them: those removed the saves too.
    if (!pending.isEmpty())
        withData = !pending.value("keepsData").toBool();
    auto lease = appLease(id, true);
    withData &= !installedBeside(id, slot);
    QStringList known{devicePath(state)};
    if (withData && nearestFolder(known.first()).isEmpty())
        fail("找不到存档所在的磁盘，所以没有卸载。请接上它再试" +
             QString(pending.isEmpty() ? "。只卸载应用、留着存档的话，现在就可以。" : "。"));
    for (const auto &v : pending.value("devices").toArray())
        known.append(recordedDevice(v.toString(), pending));
    const auto devices = devicesOf(id, known);
    auto held = holdSaves(devices, id);
    if (!QDir().mkpath(QFileInfo(record).absolutePath()))
        fail("无法保存卸载记录，请检查磁盘空间和文件夹权限后再试。");
    saveObject(record, {{"id", id},
                        {"title", entry.title},
                        {"app", app.fileName()},
                        {"devices", QJsonArray::fromStringList(devices)},
                        {"workspace", workspace},
                        {"keepsData", !withData}});
    if (withData)
        eraseData(*this, id, devices, std::move(held));
    // Keep the receipt available for a retry if a resource is still held by an editor.
    eraseTree(app.absoluteFilePath());
    eraseTree(slot);
}

QString Library::savesPath(const QString &id, const QJsonObject &state) const {
    return devicePath(state) + "/volumes/" + digest(id);
}

QStringList Library::savesElsewhere(const QString &id, const QJsonObject &state) const {
    auto devices = devicesOf(id, {devicePath(state)}); // the chosen one is the first
    if (!devices.isEmpty())
        devices.removeFirst();
    devices.removeIf([volume = "/volumes/" + digest(id)](const QString &device) { return !holdsAnything(device + volume); });
    return devices;
}

QString Library::lastUsedDevice() const {
    QStringList devices;
    for (const auto &app : QDir(appRoot() + "/installed/.devices").entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot))
        for (const auto &file : QDir(app.absoluteFilePath()).entryInfoList({"*.json"}, QDir::Files))
            if (const auto record = readRecord(file.absoluteFilePath()); !record.isEmpty())
                devices << recordedDevice(record.value("device").toString(), record);
    for (const auto &device : QDir(appRoot() + "/sandboxes/native-devices").entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot))
        devices << device.absoluteFilePath();
    devices.removeAll({});
    devices.removeDuplicates();
    QString last;
    QDateTime latest;
    for (const auto &device : devices)
        for (const auto &volume : QDir(device + "/volumes").entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot))
            for (const char *name : {"/volume.sqlite3", "/volume.sqlite3-wal"})
                if (const QFileInfo save(volume.absoluteFilePath() + name); save.exists() && (last.isEmpty() || save.lastModified() > latest)) {
                    last = device;
                    latest = save.lastModified();
                }
    return last;
}

QVector<Leftover> Library::leftovers() const {
    QVector<Leftover> found;
    auto known = installedIds(*this);
    for (const auto &file : QDir(appRoot() + "/installed/.removed").entryInfoList({"*.json"}, QDir::Files, QDir::Time)) {
        const auto record = readRecord(file.absoluteFilePath());
        Leftover saves{record.value("id").toString(), record.value("title").toString(), {}, {}};
        if (!record.value("keepsData").toBool() || saves.id.isEmpty() || known.contains(saves.id))
            continue;
        known.insert(saves.id);
        QStringList devices;
        for (const auto &device : record.value("devices").toArray())
            devices << recordedDevice(device.toString(), record);
        saves.devices = devicesOf(saves.id, devices);
        for (const auto &device : saves.devices)
            if (const QString volume = device + "/volumes/" + digest(saves.id); holdsAnything(volume))
                saves.folders << volume;
        if (!saves.folders.isEmpty())
            found << saves;
    }
    return found;
}

void Library::eraseSaves(const Leftover &saves) const {
    // A copy installed again may hold the lease (it runs, or is being prepared after installation).
    // Say that first; the check below still decides under the lease.
    if (installedBeside(saves.id, {}))
        fail("这个应用又装上了，它的存档没有删。要删除存档，请先卸载这个应用，并选择同时删除存档和登录信息。");
    const auto lease = appLease(saves.id, true);
    if (installedBeside(saves.id, {}))
        fail("这个应用又装上了，它的存档没有删。要删除存档，请先卸载这个应用，并选择同时删除存档和登录信息。");
    eraseData(*this, saves.id, saves.devices, holdSaves(saves.devices, saves.id));
}
