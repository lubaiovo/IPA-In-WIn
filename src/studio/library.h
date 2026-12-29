#pragma once
#include <QDateTime>
#include <QElapsedTimer>
#include <QHash>
#include <QImage>
#include <QJsonObject>
#include <QStringList>
#include <QVector>
#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <stdexcept>

class QDir;
class QProcess;

struct Entry {
    QString path, source, title, id, version, error;
    qint64 bytes = 0;
    bool debugPlugins = false;
    QImage art;
    std::array<int,2> phoneOrientation{1,3}, tabletOrientation{1,3};
    bool phoneOnly = false; // an iPad shows it as an iPhone does
    bool initialLandscape(bool tablet,bool preferredLandscape) const {
        return (tablet ? tabletOrientation : phoneOrientation)[preferredLandscape ? 1 : 0]>=3;
    }
    QString key() const { return id.isEmpty() ? path : id; }
};

// Process identity is still keyed by the application identifier. Keep a
// snapshot of its own installed version for feedback while another copy is selected.
struct RunningVersion {
    QString path, version, archive;
    // The window of an application appears just before its first picture, and goes when it closes.
    enum Phase { Opening, Open, Closing } phase = Opening;
    QDateTime since; // when this phase began
    QProcess *process = nullptr;
    bool first = false;  // never opened before
    bool killed = false; // because the user asked for it
    qint64 waited() const { return since.secsTo(QDateTime::currentDateTime()); }
    QElapsedTimer closing; // changing the system clock must not shorten the grace period
    void beginClosing() {
        phase = Closing;
        since = QDateTime::currentDateTime();
        closing.start();
    }
    bool stuck() const { return phase == Closing && closing.isValid() && closing.elapsed() >= 10000; }
    QString label(bool includeArchive = false) const;
};
using RunningVersions = QHash<QString,RunningVersion>;
RunningVersion snapshotRunningVersion(const Entry &entry);

// Resolve plug-ins and take the lease only when a committed install reaches the front.
struct Preparation {
    // Graphics: the pipelines that the system's own interface draws with, for every application.
    enum Kind { Install, Check, Upgrade, Graphics } kind;
    QString id, path, title;
    std::function<std::shared_ptr<void>(QProcess &)> configure;
};

// Shared by the window and the thread that installs.
struct InstallWatch {
    std::atomic<qint64> done = 0, total = 0; // unpacked bytes of the package at work
    std::atomic<int> package = 0;            // its place in the batch, from 1
    std::atomic<bool> stop = false;
    std::function<void(const QString &)> beforeCommit;
    bool collectExisting = false; // only on the initial scan
    QList<Preparation> installed, existing; // read after the worker returns
};

// Saves that an application left behind when it was removed.
struct Leftover {
    QString id, title;
    QStringList devices, folders;
};

struct Library {
    QString workspace;
    QString preferencesOverride;
    QString appRoot() const;
    QString settingsPath() const;
    QString statePath() const;
    // The display of one application: its own settings, or those shared by all.
    QString ownDisplayPath(const QString &id) const;
    QString keyMapFolder(const QString &id) const;
    QString activeKeyMap(const QString &id) const;
    QString keyMapPath(const QString &id, const QString &name) const;
    QString displayPath(const QString &id) const;
    // The same settings for the runner, which only knows fixed values: what they leave to this computer (the languages,
    // the region, the time zone, light or dark) is filled in as it is now.
    QJsonObject launchSettings(const QString &id) const;
    QString devicePath(const QJsonObject &state) const;
    // What applications find in their photo library: one folder of this computer, made by whoever needs it first.
    // Whether they get it is "ask", "allow" or "deny"; the runner notes the answers in a file beside the saves.
    QString photosFolder(const QJsonObject &state) const;
    QString photoAccess(const QJsonObject &state) const;
    QString photoAnswers(const QJsonObject &state) const;
    // An older runner stops at an option that it does not know. Its usage names those it does, so the file tells.
    bool runnerKnows(const char *option) const;
    // Settings and records name the folders of saves in full. After the whole folder of the program was moved or
    // copied, those inside it mean the ones that came along: the old ones may be gone, or belong to the copy that
    // stayed behind. Each notes under `workspace` where the program lay when it was written.
    QString cameAlong(const QString &path, const QString &before) const; // empty for a folder outside of the program
    QJsonObject settled(QJsonObject state) const;
    QString recordedDevice(const QString &path, const QJsonObject &record) const;
    QString lastUsedDevice() const;               // empty when there are no saves
    QStringList devicesOf(const QString &id, const QStringList &known) const;
    QString savesPath(const QString &id, const QJsonObject &state) const;
    QStringList savesElsewhere(const QString &id, const QJsonObject &state) const; // devices besides the chosen one
    QString lastLog(const QString &id) const; // empty before the first launch
    void rememberDevice(const QString &id, const QString &device) const;
    QString removalRecord(const QString &slot) const;
    std::shared_ptr<void> appLease(const QString &id, bool exclusive) const;
    QString checkedSlot(const Entry &entry) const;
    QStringList debugLibraries(const Entry &entry) const;
    void addDebugLibrary(const Entry &entry, const QString &file) const;
    void removeDebugLibrary(const Entry &entry, const QString &name) const;
    // Whether the application is installed in another folder than `slot`: all versions share their saves.
    bool installedBeside(const QString &id, const QString &slot) const;
    // The saves stay unless `withData`. An uninstall that was interrupted ends the way it began, but no uninstall
    // erases what another version still uses.
    void uninstall(const Entry &entry, const QJsonObject &state, bool withData = true) const;
    QVector<Leftover> leftovers() const;
    void eraseSaves(const Leftover &saves) const;
    QVector<Entry> scan(InstallWatch *watch = nullptr) const;
    QVector<Entry> installedEntries(InstallWatch *watch = nullptr) const;
    QStringList importFiles(const QStringList &paths, InstallWatch *watch = nullptr) const;
    std::shared_ptr<void> prepareFirstOpen(QProcess &process, const Entry &entry) const;
    // Runs a sample of our own, unseen, once for each version of the runner. See graphicsWanted.
    bool graphicsWanted() const;
    std::shared_ptr<void> prepareGraphics(QProcess &process) const;
    void graphicsEnded(bool prepared) const;
    QString prepareLaunch(QProcess &process, const Entry &entry, const QJsonObject &state) const;
    QStringList nativeArguments(const Entry &entry, const QJsonObject &state, const QString &report) const;
    QStringList runnerArguments(const Entry &entry, const QJsonObject &state, const QString &report, const QString &view) const;
};
Entry inspectPackage(const QString &path, bool artwork = true);
// Only malformed JSON may be quarantined. A temporary I/O error must leave settings alone.
struct InvalidJson : std::runtime_error {
    using std::runtime_error::runtime_error;
};
QJsonObject readObject(const QString &path);
void saveObject(const QString &path, const QJsonObject &object);
QString formatSize(qint64 bytes);
QImage readIconImage(const QByteArray &bytes);
QImage readBundleArtwork(const QDir &bundle, const QByteArray &plist);

// Empty as well when the file cannot be read. Such a record says nothing about its application, and must not stand
// in the way of the others.
QJsonObject readRecord(const QString &path);
void requirePlainPath(const QString &path);
// The real place of a folder, which a junction can give a second name. Unchanged when it does not exist.
QString realPath(const QString &path);
// The closest folder that exists, `path` itself or above it. Empty when the whole disk is missing.
QString nearestFolder(QString path);
// Removes a file or a whole folder. Of a link only the link itself goes.
void eraseTree(const QString &path);

// How to get lost files of the program back. What the user has lies in the same folder, so the place matters.
inline const QString unpackAgain =
    QStringLiteral("请先关掉 IPA Studio，把压缩包解压到别处，打开解压后的文件夹，把里面的内容全部复制到现在的程序文件夹，替换同名文件。应用、存档和系统文件都会留着。");
