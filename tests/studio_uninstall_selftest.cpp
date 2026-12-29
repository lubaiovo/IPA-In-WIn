// Exercises the actual menu, confirmation, async cleanup and reinstallation in a disposable library.
#include "shelf.h"
#include "window.h"
#include <QtWidgets>
#include <stdexcept>
#include <winsqlite/winsqlite3.h>

namespace {
void require(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
void writeFixture(const QString &name) {
    require(QDir().mkpath(QFileInfo(name).absolutePath()), "cannot create fixture directory");
    QFile f(name);
    require(f.open(QIODevice::WriteOnly) && f.write("fixture") == 7, "cannot create fixture file");
}
} // namespace

void Studio::checkUninstall(const QString &source) {
    QTemporaryDir tmp;
    require(tmp.isValid(), "cannot create uninstall test directory");
    Library lib{tmp.path()};
    const auto archive = lib.appRoot() + "/apps/Fixture.ipa";
    require(QDir().mkpath(QFileInfo(archive).absolutePath()) && QFile::copy(source, archive),
            "cannot copy test IPA");
    const auto device = tmp.filePath("device");
    saveObject(lib.statePath(), {{"deviceState", device}});
    Studio studio(lib);
    studio.show();
    studio.load(true);
    QApplication::processEvents();
    require(studio.entries.size() == 1 && studio.current(), "fixture not installed");
    const Entry entry = *studio.current();
    const auto hash = QCryptographicHash::hash(entry.id.toUtf8(), QCryptographicHash::Sha256).toHex();
    const auto volume = device + "/volumes/" + hash;
    const auto previous = tmp.filePath("previous");
    lib.rememberDevice(entry.id, previous);
    writeFixture(previous + "/volumes/" + hash + "/files/save");
    writeFixture(volume + "/files/save");
    writeFixture(volume + "/volume.sqlite3");
    writeFixture(volume + "/volume-before-external-files.sqlite3");
    writeFixture(device + "/volumes/unrelated/files/save");

    sqlite3 *raw = nullptr;
    require(sqlite3_open((device + "/keychain.sqlite3").toUtf8().constData(), &raw) == SQLITE_OK,
            "open fixture keychain");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    require(sqlite3_exec(raw,
                         "CREATE TABLE items(id INTEGER PRIMARY KEY,agrp TEXT);"
                         "CREATE TABLE item_owners(item_id INTEGER PRIMARY KEY,bundle TEXT);"
                         "CREATE TABLE master(protected BLOB);INSERT INTO master VALUES(x'12');"
                         "INSERT INTO items VALUES(3,'shared'),(4,'shared'),(5,'unknown');"
                         "INSERT INTO item_owners VALUES(4,'unrelated');",
                         nullptr, nullptr, nullptr) == SQLITE_OK,
            "seed fixture keychain");
    char *seed = sqlite3_mprintf("INSERT INTO items VALUES(1,%Q),(2,'A123456789.'||%Q),(6,%Q);"
                                 "INSERT INTO item_owners VALUES(3,%Q),(6,'unrelated');",
                                 entry.id.toUtf8().constData(), entry.id.toUtf8().constData(),
                                 entry.id.toUtf8().constData(), entry.id.toUtf8().constData());
    const int seeded = sqlite3_exec(raw, seed, nullptr, nullptr, nullptr);
    sqlite3_free(seed);
    require(seeded == SQLITE_OK, "seed bundle-specific items");
    auto items = [&] {
        sqlite3_stmt *q = nullptr;
        require(sqlite3_prepare_v2(raw, "SELECT id FROM items ORDER BY id", -1, &q, nullptr) == SQLITE_OK,
                "read test rows");
        QList<int> ids;
        while (sqlite3_step(q) == SQLITE_ROW)
            ids.append(sqlite3_column_int(q, 0));
        sqlite3_finalize(q);
        return ids;
    };
    // `erase`: 1 switches on the removal of the saves, 0 leaves it off, -1 expects that it is not offered.
    auto clickUninstall = [&](bool accept, int erase) {
        bool redLast = false, promptOK = false;
        QTimer::singleShot(0, &studio, [&] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu)
                return;
            auto *last = menu->actions().last();
            if (last->text() != "卸载应用") {
                menu->close();
                return;
            }
            auto picture = menu->grab(menu->actionGeometry(last)).toImage();
            for (int y = 0; y < picture.height() && !redLast; ++y)
                for (int x = 0; x < picture.width(); ++x) {
                    QColor color = picture.pixelColor(x, y);
                    if (color.red() > 140 && color.red() > color.green() + 65 && color.red() > color.blue() + 60) {
                        redLast = true;
                        break;
                    }
                }
            QTimer::singleShot(0, &studio, [&] {
                auto *box = dynamic_cast<Dialog *>(QApplication::activeModalWidget());
                if (!box)
                    return;
                promptOK = box->text().contains(entry.title) && box->text().contains("钥匙串") &&
                           box->defaultButton() && box->defaultButton()->text() == "取消";
                Toggle *data = nullptr;
                for (auto *child : box->findChildren<QAbstractButton *>())
                    if (auto *found = dynamic_cast<Toggle *>(child))
                        data = found;
                promptOK &= (data != nullptr) == (erase >= 0) && (!data || !data->isChecked());
                if (data && erase > 0) {
                    data->click();
                    promptOK &= data->isChecked() && box->text().contains("找不回来") && box->text().contains("钥匙串");
                }
                for (auto *button : box->buttons()) {
                    if (button->text() == (accept ? "卸载" : "取消")) {
                        button->click();
                        return;
                    }
                }
                box->reject();
            });
            menu->setActiveAction(last);
            QKeyEvent key(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
            QApplication::sendEvent(menu, &key);
        });
        studio.contextMenu(studio.grid->visualItemRect(studio.grid->currentItem()).center());
        require(redLast && promptOK, "red uninstall action or confirmation failed");
    };
    // Waits for the removal, and captures unexpected errors without hanging the offscreen test on a dialog.
    auto finish = [&] {
        QString error;
        QTimer dismiss;
        QObject::connect(&dismiss, &QTimer::timeout, &studio, [&] {
            if (auto *box = dynamic_cast<Dialog *>(QApplication::activeModalWidget())) {
                error = box->text();
                box->reject();
            }
        });
        dismiss.start(50);
        QElapsedTimer elapsed;
        elapsed.start();
        while (studio.loading && elapsed.elapsed() < 12000) {
            QApplication::processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(5);
        }
        if (!error.isEmpty())
            throw std::runtime_error(error.toStdString());
        require(!studio.loading, "uninstall did not end");
    };
    const auto record = lib.removalRecord(QFileInfo(entry.path).absolutePath());
    const auto reinstall = [&](const char *message) {
        require(lib.importFiles({archive}).isEmpty() && lib.scan().size() == 1, message);
        studio.load(true);
        QApplication::processEvents();
        require(studio.current() && studio.current()->path == entry.path, message);
    };
    clickUninstall(false, 0);
    require(QFileInfo::exists(entry.path) && QFileInfo::exists(volume + "/files/save") && items().size() == 6,
            "cancel changed the installation");
    auto running = lib.appLease(entry.id, false);
    bool rejected = false;
    try {
        lib.uninstall(entry, readObject(lib.statePath()));
    } catch (const std::exception &) {
        rejected = true;
    }
    require(rejected && !QFileInfo::exists(record) && items().size() == 6, "uninstall did not protect a running game");
    running.reset();

    // The saves stay unless the user asks otherwise, and a new installation finds them again.
    const auto kept = [&] {
        return QFileInfo::exists(volume + "/files/save") && QFileInfo::exists(volume + "/volume.sqlite3") &&
               QFileInfo::exists(previous + "/volumes/" + hash + "/files/save") && items().size() == 6;
    };
    clickUninstall(true, 0);
    finish();
    require(studio.entries.isEmpty() && lib.scan().isEmpty() && !QFileInfo::exists(entry.path), "removed IPA reinstalled itself");
    require(kept() && lib.leftovers().size() == 1 && lib.leftovers().first().folders.size() == 2, "uninstall lost the saves");
    reinstall("explicit reinstall failed");
    require(kept() && lib.leftovers().isEmpty(), "reinstall did not find its saves");

    // Another version shares the saves, so removing one of them does not offer to erase them.
    const auto second = tmp.filePath("Fixture-2.ipa");
    require(QFile::copy(source, second) && lib.importFiles({second}).isEmpty(), "cannot install the second version");
    studio.load(true);
    QApplication::processEvents();
    require(studio.entries.size() == 2, "the second version is missing");
    clickUninstall(true, -1);
    finish();
    require(studio.entries.size() == 1 && kept(), "removing one version touched the shared saves");
    studio.load(true);
    if (studio.current()->path != entry.path) {
        lib.uninstall(*studio.current(), readObject(lib.statePath()), false);
        reinstall("cannot go back to the first version");
    }

    // An uninstall from before saves could stay had begun to erase them: it ends that way.
    saveObject(record, {{"id", entry.id}, {"title", entry.title}, {"app", QFileInfo(entry.path).fileName()},
                        {"devices", QJsonArray{device, previous}}});
    require(QFile::remove(previous + "/volumes/" + hash + "/files/save"), "cannot prepare a half erased save");
    studio.load(true);
    QApplication::processEvents();
    require(studio.current() && !studio.current()->error.isEmpty(), "an unfinished uninstall is not shown");
    clickUninstall(true, -1);
    finish();
    require(!QFileInfo::exists(volume + "/files") && items() == QList<int>({4, 5, 6}), "an old uninstall left half a save");
    reinstall("reinstall after an old uninstall failed");

    lib.rememberDevice(entry.id, previous); // as a launch does; the uninstall above forgot it with the saves
    writeFixture(previous + "/volumes/" + hash + "/files/save");
    writeFixture(volume + "/files/save");
    writeFixture(volume + "/volume.sqlite3");
    clickUninstall(true, 1);
    finish();
    require(studio.entries.isEmpty() && lib.scan().isEmpty(), "erased IPA reinstalled itself");
    require(lib.leftovers().isEmpty(), "the uninstall of another version still promises the erased saves");
    require(!QFileInfo::exists(entry.path) && !QFileInfo::exists(volume + "/files") &&
                !QFileInfo::exists(volume + "/volume.sqlite3") &&
                !QFileInfo::exists(previous + "/volumes/" + hash) &&
                QFileInfo::exists(volume + "/volume-before-external-files.sqlite3") &&
                QFileInfo::exists(device + "/volumes/unrelated/files/save") && QFileInfo::exists(archive),
            "volume cleanup failed");
    require(items() == QList<int>({4, 5, 6}), "keychain cleanup did not respect ownership");
    require(lib.importFiles({archive}).isEmpty() && lib.scan().size() == 1, "explicit reinstall failed");
}
