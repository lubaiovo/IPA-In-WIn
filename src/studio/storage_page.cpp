// “存储空间”页：各部分有多大，哪些可以清理。
// 能清理的只有缓存、日志、没用完的固件，和用户卸载应用时留下的存档；每次都先问，写明大小。
#include "pages.h"
#include "window.h"
#include <QtConcurrent>
#include <QtWidgets>
#include <stdexcept>

namespace {
using Stop = std::shared_ptr<std::atomic<bool>>;

struct Sizes {
    qint64 applications = 0, saves = 0, caches = 0, logs = 0, firmware = 0;
    QList<std::pair<Leftover, qint64>> leftovers;
};

qint64 sizeOf(const QString &path, const Stop &stop) {
    qint64 total = QFileInfo(path).isFile() ? QFileInfo(path).size() : 0;
    QDirIterator files(path, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (files.hasNext() && !*stop)
        total += files.nextFileInfo().size();
    return total;
}

QStringList itemsIn(const QString &folder) {
    QStringList found;
    for (const auto &child : QDir(folder).entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot))
        found << child.absoluteFilePath();
    return found;
}
// 应用运行时生成的缓存：开发目录都在前一处，发布包的着色器缓存在运行器旁边。
QStringList caches(const QString &workspace) {
    return itemsIn(workspace + "/.build/host-cache") + itemsIn(workspace + "/.build/native/Release/host-cache");
}
// 只算 scripts/setup_ios.py 自己下载的，用户放在这里的别的文件不碰。
QStringList firmware(const QString &workspace) {
    const QString name = "iPhone16,2_17.3.1_21D61_Restore.ipsw";
    QStringList files;
    const QDir folder(workspace + "/firmware");
    for (const auto &file : folder.entryInfoList({name, name + ".part"}, QDir::Files | QDir::NoSymLinks))
        files << file.absoluteFilePath();
    return files;
}

// 先改名再删。改名会因为有文件正在使用而失败，这时什么都没有动；中途断掉也不会留下只剩一半、
// 却被当成完整的缓存，剩下的会在下次清理时删掉。返回没做成的原因，都删掉了就是空的。
QString erase(const QStringList &paths, bool downloaded = false) {
    QStringList failed;
    for (const QString &path : paths) {
        const QFileInfo item(path);
        const QString gone = downloaded || item.fileName().startsWith("deleting-")
                                 ? path
                                 : item.absolutePath() + "/deleting-" + QUuid::createUuid().toString(QUuid::WithoutBraces);
        try {
            requirePlainPath(item.absolutePath());
            if (downloaded) {
                // A firmware download is a single file. Never recurse or leave an ambiguous temporary name.
                requirePlainPath(path);
                if (!QFile::remove(path))
                    failed << item.fileName();
                continue;
            }
            if (gone != path && !(item.isDir() ? QDir().rename(path, gone) : QFile::rename(path, gone)))
                throw std::runtime_error("in use");
            eraseTree(gone);
        } catch (const std::exception &) {
            failed << item.fileName();
        }
    }
    return failed.isEmpty() ? QString() : "有些文件正在使用，没有清理：" + failed.join("、") + "。请关闭正在使用这些文件的应用后再试一次。";
}
} // namespace

Page *Studio::storagePage() {
    auto owner = std::make_unique<Page>();
    auto *page = owner.get();
    struct Lines {
        Page::Row system, applications, saves, caches, logs, firmware;
        Button *clearCaches, *clearLogs, *dropFirmware;
        Group *leftovers;
    } lines;
    const auto button = [](const QString &text) {
        auto *b = new Button(text, Button::Plate);
        b->setEnabled(false); // 大小算出来以后才能点
        return b;
    };
    lines.clearCaches = button("清理…");
    lines.clearLogs = button("清理…");
    lines.dropFirmware = button("删除…");
    page->heading("正在使用");
    lines.system = page->row("系统文件", "正在计算");
    lines.applications = page->row("应用", "正在计算");
    lines.saves = page->row("存档", "正在计算");
    page->heading("可以清理");
    lines.caches = page->row("缓存", "正在计算", lines.clearCaches);
    lines.logs = page->row("日志", "正在计算", lines.clearLogs);
    lines.firmware = page->row("已下载的固件", "正在计算", lines.dropFirmware);
    lines.firmware.whole->hide();
    page->split(10);
    lines.leftovers = page->group(); // 没有的时候不占地方
    page->flow->addStretch();

    // 清理会动到应用正在用的文件，所以要等它们都关掉。
    const auto clean = [this, page = QPointer(page)](const QString &title, const QString &text, const QString &action,
                                                     const std::function<QString()> &work) {
        if (!running.isEmpty() || trial.running() || setup.running() || loading)
            return toast->say(setup.running()     ? "请等系统文件准备完"
                              : loading           ? "请等现在的操作完成"
                              : trial.running() ? "请等试运行结束，或者到“环境检查”里停止它"
                                                : "先关闭应用再试");
        Dialog ask(this, title, 480);
        ask.say(text);
        auto *cancel = ask.addButton("取消", Button::Plate, QDialog::Rejected);
        ask.addButton(action, Button::Danger, QDialog::Accepted);
        ask.setDefault(cancel);
        if (ask.exec() != QDialog::Accepted)
            return;
        if (!running.isEmpty() || trial.running() || setup.running() || loading) // 等回答的时候又开始了别的事
            return toast->say("没有清理，请再试一次");
        stopPreparation();
        cleaning = loading = true; // 删完之前不能启动、安装或卸载
        if (page) // 等回答的时候，这一页可能已经重新生成过
            page->setEnabled(false);
        toast->say("正在清理", 600000);
        auto *watcher = new QFutureWatcher<QString>(this);
        connect(watcher, &QFutureWatcher<QString>::finished, this, [this, watcher, keepAlive = std::make_shared<QEventLoopLocker>()] {
            const QString trouble = watcher->result();
            watcher->deleteLater();
            cleaning = loading = false;
            toast->say(trouble.isEmpty() ? QString("清理好了") : trouble, 6000);
            if (systemFiles)
                systemFiles = inspectSystemFiles(lib.workspace);
            renewSetup(); // 空的应用库也要知道，已经不在忙了
            if (pages->currentIndex() && pageName == "storage")
                openPage("storage");
            startQueuedImports();
        });
        watcher->setFuture(QtConcurrent::run(work));
    };

    const Stop stop = std::make_shared<std::atomic<bool>>(false);
    connect(page, &QObject::destroyed, [stop] { *stop = true; });
    auto *watcher = new QFutureWatcher<Sizes>(page);
    connect(watcher, &QFutureWatcher<Sizes>::finished, page, [=, this] {
        const Sizes sizes = watcher->result();
        const auto files = systemFiles.value_or(SystemFiles{});
        lines.system.detail->setText(files.bytes ? formatSize(files.bytes) + "。没有它们，应用打不开。" : "还没有准备。");
        if (!loading || !entries.isEmpty()) // 应用库读完以后，这一页会重新生成
            lines.applications.detail->setText(
                entries.isEmpty() ? QString("还没有安装。")
                                  : QString("%1 个，%2。要腾出空间，可以卸载不用的应用。").arg(entries.size()).arg(formatSize(sizes.applications)));
        lines.saves.detail->setText((sizes.saves ? formatSize(sizes.saves) : QString("还没有")) + "。包含所有应用保存的数据和登录信息（钥匙串）。");
        const auto offer = [&](const Page::Row &row, Button *action, qint64 bytes, const QString &words) {
            row.detail->setText((bytes ? formatSize(bytes) : QString("没有")) + "。" + words);
            action->setEnabled(bytes > 0);
        };
        offer(lines.caches, lines.clearCaches, sizes.caches, "清掉以后，每个应用下次打开会像第一次那样慢一些。");
        offer(lines.logs, lines.clearLogs, sizes.logs, "用来查问题，清掉不影响使用。");
        offer(lines.firmware, lines.dropFirmware, sizes.firmware, "删掉以后，再准备系统文件时要重新下载。");
        lines.firmware.whole->setVisible(sizes.firmware > 0);
        connect(lines.clearCaches, &QAbstractButton::clicked, page, [=, this] {
            clean("清理缓存？", "会删掉 " + formatSize(sizes.caches) + " 的缓存。应用和存档不受影响，每个应用下次打开会像第一次那样慢一些。", "清理",
                  [workspace = lib.workspace] { return erase(caches(workspace)); });
        });
        connect(lines.clearLogs, &QAbstractButton::clicked, page, [=, this] {
            clean("清理日志？", "会删掉 " + formatSize(sizes.logs) + " 的日志。如果正在找人查问题，请先留一份。", "清理",
                  [logs = lib.appRoot() + "/logs"] { return erase(itemsIn(logs)); });
        });
        connect(lines.dropFirmware, &QAbstractButton::clicked, page, [=, this] {
            clean("删除固件？", "会删除已经下载的固件（" + formatSize(sizes.firmware) + "）。以后再准备系统文件时，要重新下载。", "删除",
                  [workspace = lib.workspace] { return erase(firmware(workspace), true); });
        });
        for (const auto &[saves, bytes] : sizes.leftovers) {
            auto *drop = new Button("删除…", Button::Plate);
            const QString title = saves.title.isEmpty() ? saves.id : saves.title;
            lines.leftovers->add(Page::make("“" + title + "”的存档", formatSize(bytes) + "。应用已经卸载，重新安装还能接着用。", drop).whole);
            connect(drop, &QAbstractButton::clicked, page, [=, this] {
                clean("删除“" + title + "”的存档？", "会删掉 " + formatSize(bytes) + " 的存档和登录信息（钥匙串），找不回来。", "删除",
                      [lib = lib, saves]() -> QString {
                          try {
                              lib.eraseSaves(saves);
                              return {};
                          } catch (const std::exception &e) {
                              return QString::fromUtf8(e.what());
                          }
                      });
            });
        }
    });
    watcher->setFuture(QtConcurrent::run([lib = lib, entries = entries, device = lib.devicePath(state), stop] {
        Sizes sizes;
        for (const auto &entry : entries)
            sizes.applications += entry.path.endsWith(".app", Qt::CaseInsensitive) ? entry.bytes : 0;
        sizes.saves = sizeOf(device, stop);
        for (const auto &path : caches(lib.workspace))
            sizes.caches += sizeOf(path, stop);
        sizes.logs = sizeOf(lib.appRoot() + "/logs", stop);
        for (const auto &path : firmware(lib.workspace))
            sizes.firmware += sizeOf(path, stop);
        try {
            for (const auto &saves : lib.leftovers()) {
                qint64 bytes = 0;
                for (const auto &folder : saves.folders)
                    bytes += sizeOf(folder, stop);
                sizes.leftovers.append({saves, bytes});
            }
        } catch (const std::exception &) { // 读不懂的卸载记录不妨碍看别的
        }
        return sizes;
    }));
    return owner.release();
}
