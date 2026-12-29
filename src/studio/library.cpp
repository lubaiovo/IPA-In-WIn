#include "library.h"
#include "bundle.h"
#include "places.h"
#include "scene_orientation.h"
#include <QCollator>
#include <QCryptographicHash>
#include <QUuid>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTemporaryDir>
#include <algorithm>
#include <filesystem>
#include <stdexcept>
#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace {
// Runs are named after their application, so that the last log can be found again.
QString logName(QString id) {
    return "studio-" + id.left(80).replace(QRegularExpression("[^A-Za-z0-9._-]"), "_") + "-";
}
QString runPrefix(const QString &id) {
    const auto key = QCryptographicHash::hash(id.toUtf8(), QCryptographicHash::Sha256).toHex().left(24);
    return logName(id) + QString::fromLatin1(key) + "-";
}
void fail(const QString &text) { throw std::runtime_error(text.toStdString()); }
QString prefer(const std::map<std::string, std::string> &info, std::initializer_list<const char *> keys) {
    for (auto key : keys) {
        auto it = info.find(key);
        if (it != info.end() && !it->second.empty())
            return QString::fromStdString(it->second);
    }
    return {};
}
} // namespace

QString Library::appRoot() const { return workspace + "/app"; }
QString Library::settingsPath() const {
    const QString shared = appRoot() + "/settings.json";
    return QFileInfo::exists(shared) ? shared : appRoot() + "/IPAStudio/settings.json";
}
QString Library::displayPath(const QString &id) const {
    const QString own = ownDisplayPath(id);
    return !id.isEmpty() && QFileInfo::exists(own) ? own : settingsPath();
}
QJsonObject Library::launchSettings(const QString &id) const {
    auto settings = readObject(displayPath(id));
    const auto computer = computerPlace();
    const auto fill = [&](const QString &key, const QJsonValue &value) {
        if (!settings.contains(key))
            settings[key] = value;
    };
    fill("languages", QJsonArray::fromStringList(computer.languages));
    fill("region", computer.region);
    fill("time_zone", computer.timeZone);
    fill("interface_style", computer.dark ? "dark" : "light");
    return settings;
}
QString Library::statePath() const {
    return preferencesOverride.isEmpty() ? appRoot() + "/studio.json" : preferencesOverride;
}

QJsonObject readObject(const QString &path) {
    QFile in(path);
    if (!in.exists())
        return {};
    if (!in.open(QIODevice::ReadOnly))
        fail(in.errorString());
    if (in.size() > (64LL << 20))
        fail("设置或记录文件过大：" + path);
    QJsonParseError error;
    const auto data = in.readAll();
    if (in.error() != QFileDevice::NoError || data.size() != in.size())
        fail("无法完整读取设置：" + path);
    const auto doc = QJsonDocument::fromJson(data, &error);
    if (error.error || !doc.isObject())
        throw InvalidJson(("无法读取设置：" + path).toStdString());
    return doc.object();
}
QJsonObject readRecord(const QString &path) {
    try {
        return readObject(path);
    } catch (const std::exception &) {
        return {};
    }
}
void saveObject(const QString &path, const QJsonObject &object) {
    QSaveFile file(path);
    const auto bytes = QJsonDocument(object).toJson();
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
        fail("无法保存，请检查磁盘空间和文件夹权限：" + file.errorString());
}
QString realPath(const QString &path) {
    std::error_code missing; // QFileInfo::canonicalFilePath leaves junctions as they are
    const auto real = std::filesystem::canonical(path.toStdWString(), missing);
    const QString found = missing ? QString() : QDir::fromNativeSeparators(QString::fromStdWString(real.wstring()));
    return found.isEmpty() || found.startsWith("//") ? path : found; // a drive letter of a network share keeps it
}
QString nearestFolder(QString path) {
    while (!QFileInfo(path).isDir() && QFileInfo(path).absolutePath() != path)
        path = QFileInfo(path).absolutePath();
    return QFileInfo(path).isDir() ? path : QString();
}
QString formatSize(qint64 bytes) {
    if (bytes >= 1000000000)
        return QString::number(bytes / 1e9, 'f', 2) + " GB";
    if (bytes >= 1000000)
        return QString::number(bytes / 1e6, 'f', 1) + " MB";
    return QString::number(std::max<qint64>(1, bytes / 1000)) + " KB";
}

RunningVersion snapshotRunningVersion(const Entry &entry) {
    auto archive = QFileInfo(entry.source).fileName();
    if (archive.isEmpty())
        archive = QFileInfo(QFileInfo(entry.path).absolutePath()).fileName();
    return {entry.path,entry.version,archive};
}

QString RunningVersion::label(bool includeArchive) const {
    if (version.isEmpty())
        return archive.isEmpty() ? QStringLiteral("另一安装副本") : QStringLiteral("安装包 ") + archive;
    auto text = QStringLiteral("版本 ") + version;
    if (includeArchive && !archive.isEmpty())
        text += QStringLiteral("（") + archive + QStringLiteral("）");
    return text;
}

Entry inspectPackage(const QString &path, bool artwork) {
    const QFileInfo file(path);
    Entry app;
    app.path = file.absoluteFilePath();
    app.title = file.completeBaseName();
    app.bytes = file.size();
    try {
        const QDir bundle(path);
        QFile plist(bundle.filePath("Info.plist"));
        if (!plist.open(QIODevice::ReadOnly))
            fail("无法读取 Info.plist，请确认文件完整后重新导入：" + plist.errorString());
        constexpr qint64 limit = 4 * 1024 * 1024;
        const auto data = plist.read(limit + 1);
        if (data.size() != plist.size() || data.size() > limit)
            fail("无法完整读取 Info.plist 或文件过大，请重新导入");
        ipa::PlistStringArrays orientations;
        const auto info = ipa::read_info_plist(std::vector<uint8_t>(data.begin(),data.end()),
                                              artwork ? &orientations : nullptr,ipa::scene_orientation_keys);
        app.id = prefer(info, {"CFBundleIdentifier"});
        app.debugPlugins = prefer(info, {"IPAStudioDebugPlugins"}) == "1";
        const auto exe = prefer(info, {"CFBundleExecutable"});
        if (app.id.isEmpty() || app.id.contains(QChar::Null) || exe.isEmpty() || exe.contains('/') ||
            exe.contains('\\') || exe.contains(':') || exe.contains(QChar::Null) ||
            !QFileInfo(bundle.filePath(exe)).isFile())
            fail("IPA 缺少有效的应用标识或主程序，请换一个 IPA 文件");
        const auto title = prefer(info, {"CFBundleDisplayName", "CFBundleName", "CFBundleExecutable"});
        if (!title.isEmpty())
            app.title = title;
        app.version = prefer(info, {"CFBundleShortVersionString", "CFBundleVersion"});
        if (!artwork)
            return app;
        app.phoneOrientation = {ipa::choose_scene_orientation(orientations,false,false),
                                ipa::choose_scene_orientation(orientations,false,true)};
        app.phoneOnly = ipa::phone_only(orientations);
        app.tabletOrientation = {ipa::choose_scene_orientation(orientations,!app.phoneOnly,false),
                                 ipa::choose_scene_orientation(orientations,!app.phoneOnly,true)};
        app.art = readBundleArtwork(bundle, data);
    } catch (const std::exception &e) {
        app.error = QString::fromUtf8(e.what());
    }
    return app;
}

QVector<Entry> Library::scan(InstallWatch *watch) const {
    auto entries = installedEntries(watch);
    QCollator compare;
    compare.setNumericMode(true);
    std::stable_sort(entries.begin(), entries.end(), [&](const Entry &a, const Entry &b) {
        if (a.art.isNull() != b.art.isNull())
            return !a.art.isNull();
        if (!a.art.isNull() && a.bytes != b.bytes)
            return a.bytes > b.bytes;
        return compare.compare(a.title, b.title) < 0;
    });
    return entries;
}

QString Library::devicePath(const QJsonObject &state) const {
    const QString chosen = state.value("deviceState").toString();
    if (!chosen.isEmpty())
        return QFileInfo(chosen).absoluteFilePath();
    return appRoot() + "/sandboxes/native-devices/" +
           readObject(settingsPath()).value("profile").toString("iphone13");
}
QString Library::photosFolder(const QJsonObject &state) const {
    const QString chosen = state.value("photosFolder").toString();
    return chosen.isEmpty() ? appRoot() + "/照片" : QFileInfo(chosen).absoluteFilePath();
}
QString Library::photoAccess(const QJsonObject &state) const {
    const QString chosen = state.value("photoAccess").toString();
    return chosen == "allow" || chosen == "deny" ? chosen : "ask";
}
QString Library::photoAnswers(const QJsonObject &state) const { return devicePath(state) + "/photo-access.json"; }
bool Library::runnerKnows(const char *option) const {
    QFile file(workspace + "/.build/native/Release/ipa-runner.exe");
    const uchar *bytes = file.open(QIODevice::ReadOnly) ? file.map(0, file.size()) : nullptr;
    return bytes && QByteArrayView(bytes, file.size()).contains(option);
}

QString Library::cameAlong(const QString &path, const QString &before) const {
    if (!before.isEmpty())
        return path.startsWith(before + "/", Qt::CaseInsensitive) ? workspace + path.mid(before.size()) : QString();
    // Written before the place was noted. The folders that the program makes itself can still be told.
    const auto inside = path.lastIndexOf("/app/sandboxes/native-devices/", -1, Qt::CaseInsensitive);
    return inside > 0 ? workspace + path.mid(inside) : QString();
}
static bool absoluteFolder(const QString &path) {
    return !path.isEmpty() && !path.contains(QChar::Null) && std::filesystem::path(path.toStdWString()).is_absolute();
}

QJsonObject Library::settled(QJsonObject state) const {
    const QString before = state.value("workspace").toString();
    for (const QString key : {"deviceState", "previousDeviceState", "photosFolder"}) {
        const QString path = QDir::fromNativeSeparators(state.value(key).toString());
        if (!path.isEmpty() && !absoluteFolder(path)) {
            state.remove(key);
            continue;
        }
        const auto here = cameAlong(path, before);
        if (here.isEmpty() || (QFileInfo(path).isDir() && (before.isEmpty() || !QFileInfo(here).isDir())))
            continue;
        if (!before.isEmpty() || !nearestFolder(path).isEmpty()) // else its disk may come back
            state[key] = here;
    }
    return state;
}
// Without a doubt left, unlike the settings: what these name may be erased.
QString Library::recordedDevice(const QString &path, const QJsonObject &record) const {
    // Reject a relative record before canonical() can resolve it against the current directory.
    if (!absoluteFolder(path))
        return {};
    const QString device = realPath(QDir::cleanPath(QDir::fromNativeSeparators(path)));
    const QString here = cameAlong(device, record.value("workspace").toString());
    return here.isEmpty() ? device : here;
}

QString Library::lastLog(const QString &id) const {
    const QDir folder(appRoot() + "/logs");
    auto logs = folder.entryInfoList({runPrefix(id) + "????????-??????-????????????????????????????????.log"}, QDir::Files, QDir::Time);
    if (logs.isEmpty()) // logs from earlier releases
        logs = folder.entryInfoList({logName(id) + "????????-??????.log"}, QDir::Files, QDir::Time);
    return logs.isEmpty() ? QString() : logs.first().absoluteFilePath();
}

// Also for an application of ours, which is installed nowhere and has no libraries of the user.
QStringList Library::runnerArguments(const Entry &entry, const QJsonObject &state, const QString &report, const QString &view) const {
    const QString build = workspace + "/.build";
    const QString device = devicePath(state);
    QStringList args{build + "/native-guest/SceneHost.app",
                     "--client-app",
                     entry.path,
                     "--dyld-cache",
                     build + "/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
                     "--dyld-start",
                     "--launchd-service",
                     "com.apple.frontboard.systemappservices",
                     "--shim",
                     build + "/native-guest/IPAShim.dylib",
                     view,
                     "--frame-summary",
                     "--device-state",
                     device,
                     "--report",
                     report,
                     "--fast-faults",
                     "--host-cache",
                     build + "/host-cache"};
    if (const QString display = displayPath(entry.id); QFileInfo::exists(display))
        args << "--display-settings" << display;
    if (state.value("network").toBool(true)) {
        args << "--network";
        if (!entry.id.isEmpty() && state.value("localNetwork").toObject().value(entry.id).toBool())
            args << "--local-network";
    }
    return args;
}

QStringList Library::nativeArguments(const Entry &entry, const QJsonObject &state, const QString &report) const {
    auto args = runnerArguments(entry, state, report, "--window");
    if (state.value("dragDrop").toBool() && runnerKnows("--drag-drop"))
        args << "--drag-drop";
    if (state.value("microphone") == "ask" && runnerKnows("--microphone"))
        args << "--microphone";
    if (state.value("camera") == "ask" && runnerKnows("--camera"))
        args << "--camera";
    if (!entry.id.isEmpty()) {
        const QString name = activeKeyMap(entry.id);
        if (!name.isEmpty() && runnerKnows("--key-map"))
            args << "--key-map" << keyMapPath(entry.id, name);
        if (runnerKnows("--key-map-folder"))
            args << "--key-map-folder" << keyMapFolder(entry.id);
    }
#ifdef IPA_STUDIO_LAUNCH_PROBE
    // Only the isolated Qt Test executable includes this instrumentation.
    args[args.indexOf("--window")] = "--hidden-window";
    args << "--mute-audio" << "--capture-frame" << appRoot() + "/logs/frame.bmp"
         << "--frame-timings" << appRoot() + "/logs/timing.csv"
         << "--capture-frame-count" << "32" << "--exec-timeout-ms" << "30000";
#endif
    for (const auto &name : debugLibraries(entry))
        args << "--insert-dylib" << "PlugIns/IPAStudioDebug/" + name;
    args << "--" << entry.id;
    return args;
}

std::shared_ptr<void> Library::prepareFirstOpen(QProcess &process, const Entry &entry) const {
    if (!runnerKnows("--precompile-app"))
        fail("Runner does not support --precompile-app");
    auto lease = appLease(entry.id, false);
    const auto installed = inspectPackage(entry.path, false);
    if (!installed.error.isEmpty() || installed.id != entry.id)
        fail("Installation changed before first open");

    // Supply a placeholder for the discarded device argument so even a damaged settings file is irrelevant.
    const auto launch = nativeArguments(installed, {{"deviceState", workspace}}, {});
    QStringList args{launch.first(), "--precompile-app", "--mute-audio"};
    for (qsizetype i = 1; i < launch.size() && launch[i] != "--"; ++i) {
        const auto &key = launch[i];
        if (key == "--fast-faults")
            args << key;
        else if (key == "--client-app" || key == "--dyld-cache" || key == "--shim" ||
                 key == "--host-cache" || key == "--insert-dylib")
            args << key << launch.at(++i);
    }
    process.setProgram(workspace + "/.build/native/Release/ipa-runner.exe");
    process.setWorkingDirectory(workspace);
    process.setArguments(args);
    process.setStandardInputFile(QProcess::nullDevice());
    process.setStandardOutputFile(QProcess::nullDevice());
    process.setStandardErrorFile(appRoot() + "/logs/first-open.log", QIODevice::Append);
#ifdef Q_OS_WIN
    process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *a) {
        a->flags |= CREATE_NO_WINDOW | (GetPriorityClass(GetCurrentProcess()) == IDLE_PRIORITY_CLASS ? IDLE_PRIORITY_CLASS : BELOW_NORMAL_PRIORITY_CLASS);
    });
#endif
    return lease;
}

static QString graphicsSample(const QString &workspace) {
    return workspace + "/.build/native-guest/GraphicsPrimer.app";
}
static QString graphicsRecord(const QString &workspace) {
    return workspace + "/.build/graphics-prepared.json";
}
// The runner translates the shaders, the shim chooses them and the sample shows them.
static QString graphicsVersion(const QString &workspace) {
    QStringList parts;
    for (const QString &path : {workspace + "/.build/native/Release/ipa-runner.exe", workspace + "/.build/native-guest/IPAShim.dylib",
                                graphicsSample(workspace) + "/GraphicsPrimer"}) {
        const QFileInfo file(path);
        parts << QString("%1-%2").arg(file.size()).arg(file.lastModified().toMSecsSinceEpoch());
    }
    return parts.join(' ');
}
bool Library::graphicsWanted() const {
    if (!QFileInfo(graphicsSample(workspace) + "/GraphicsPrimer").isFile() || !runnerKnows("--prepare-graphics") ||
        !QFileInfo(workspace + "/.build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e").isFile())
        return false;
    QJsonObject record;
    try {
        record = readObject(graphicsRecord(workspace));
    } catch (const std::exception &) {
    }
    if (record.value("version").toString() != graphicsVersion(workspace))
        return true;
    if (!record.value("prepared").toBool())
        return record.value("failures").toInt() < 3;
    // The storage page can have cleared it. A development tree and a package keep it in different places.
    return !QFileInfo::exists(workspace + "/.build/host-cache/shaders/ui-v1/graphics-pipelines.bin") &&
           !QFileInfo::exists(workspace + "/.build/native/Release/host-cache/shaders/ui-v1/graphics-pipelines.bin");
}
std::shared_ptr<void> Library::prepareGraphics(QProcess &process) const {
    auto device = std::make_shared<QTemporaryDir>(); // never one of the user's
    if (!device->isValid())
        fail(device->errorString());
    Entry sample;
    sample.id = "dev.ipaworkbench.native.graphicsprimer";
    sample.path = graphicsSample(workspace);
    // Without a window or a sound.
    auto args = runnerArguments(sample, {{"deviceState", device->filePath("device")}, {"network", false}},
                                device->filePath("report.json"), "--prepare-graphics");
    args << "--" << sample.id;
    process.setProgram(workspace + "/.build/native/Release/ipa-runner.exe");
    process.setWorkingDirectory(workspace);
    process.setArguments(args);
    process.setStandardInputFile(QProcess::nullDevice());
    process.setStandardOutputFile(QProcess::nullDevice());
    process.setStandardErrorFile(appRoot() + "/logs/graphics.log");
#ifdef Q_OS_WIN
    process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *a) {
        a->flags |= CREATE_NO_WINDOW | (GetPriorityClass(GetCurrentProcess()) == IDLE_PRIORITY_CLASS ? IDLE_PRIORITY_CLASS : BELOW_NORMAL_PRIORITY_CLASS);
    });
#endif
    return device;
}
void Library::graphicsEnded(bool prepared) const {
    const auto version = graphicsVersion(workspace);
    int failures = 0;
    if (!prepared) {
        try {
            const auto old = readObject(graphicsRecord(workspace));
            if (old.value("version").toString() == version)
                failures = old.value("failures").toInt();
        } catch (const std::exception &) {
        }
        ++failures;
    }
    try {
        saveObject(graphicsRecord(workspace), {{"version", version}, {"prepared", prepared}, {"failures", failures}});
    } catch (const std::exception &) { // then the next start tries again
    }
}

QString Library::prepareLaunch(QProcess &process, const Entry &entry, const QJsonObject &state) const {
    if (!entry.error.isEmpty())
        fail(entry.error);
    const QString build = workspace + "/.build";
    if (!QFileInfo(entry.path).isDir())
        fail("找不到安装目录，请刷新应用库后重试：" + entry.path);
    if (QFileInfo::exists(removalRecord(QFileInfo(entry.path).absolutePath())))
        fail("上次卸载尚未完成，请再次选择卸载应用。");
    const QString exe = build + "/native/Release/ipa-runner.exe";
    for (const auto &p : {exe, build + "/native-guest/SceneHost.app/SceneHost", build + "/native-guest/IPAShim.dylib"})
        if (!QFileInfo(p).isFile())
        fail("缺少 " + QFileInfo(p).fileName() + "，可能被安全软件删掉了。" + unpackAgain);
    if (!QFileInfo(build + "/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e").isFile())
        fail("还没有准备 iOS 系统文件，准备好以后才能打开应用。");
    const QString dir = appRoot() + "/logs";
    if (!QDir().mkpath(dir))
        fail("无法创建日志目录，请检查文件夹权限和磁盘空间");
    const auto log = dir + "/" + runPrefix(entry.id) + QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss-") +
                     QUuid::createUuid().toString(QUuid::Id128);
    process.setProgram(exe);
    process.setWorkingDirectory(workspace);
    const auto installed = inspectPackage(entry.path, false);
    if (!installed.error.isEmpty())
        fail(installed.error);
    if (installed.id != entry.id)
        fail("安装目录的应用标识已改变，请刷新应用库。");
    rememberDevice(installed.id, devicePath(state));
    // Every launch has a file of its own beside the log, also when nothing was ever set.
    const QString settings = log + ".settings.json";
    saveObject(settings, launchSettings(installed.id));
    auto args = nativeArguments(installed, state, log + ".json");
    if (const auto at = args.indexOf("--display-settings"); at >= 0)
        args[at + 1] = settings;
    else
        for (const QString &part : {QString("--display-settings"), settings})
            args.insert(args.indexOf("--"), part);
    if (runnerKnows("--photo-access"))
        for (const QString &part : {QString("--photos"), photosFolder(state), QString("--photo-access"), photoAccess(state)})
            args.insert(args.indexOf("--"), part);
    process.setArguments(args);
    process.setStandardInputFile(QProcess::nullDevice());
    process.setStandardOutputFile(log + ".out");
    process.setStandardErrorFile(log + ".log");
#ifdef Q_OS_WIN
    process.setCreateProcessArgumentsModifier(
        [](QProcess::CreateProcessArguments *a) { a->flags |= CREATE_NO_WINDOW; });
#endif
    return log;
}
