#pragma once
#include "widgets.h"
#include "window.h"
#include <QApplication>
#include <QDir>
#include <QFileInfo>
#include <QTest>
#include <stdexcept>
#include <QDesktopServices>
#include <QFile>
#include <QScrollArea>
#include <QUrl>

class OwnedSaveRevealObserver final : public QObject {
    Q_OBJECT
public:
    QList<QUrl> urls;
public slots:
    void record(const QUrl &url) { urls.append(url); }
};

namespace owned_save_reveal {
inline void ensure(bool check,const char *context) {
    if (!check) throw std::runtime_error(context);
}
inline QJsonObject inspect(Library lib,const QString &source) {
    ensure(QGuiApplication::platformName()=="offscreen" &&
            !QFileInfo::exists(lib.workspace+"/.build/native-guest") &&
            !QFileInfo::exists(lib.workspace+"/.build/native/Release/ipa-runner.exe"),
            "save reveal must stay in the file-only fixture");
    QApplication::setQuitOnLastWindowClosed(false);
    ensure(lib.importFiles({source}).isEmpty(),"inert package fixture import");
    const auto root=lib.workspace+"/owned-save-reveal";
    const auto missing=root+"/missing", folder=root+"/existing", file=root+"/regular.txt";
    ensure(QDir().mkpath(folder) && !QFileInfo::exists(missing),"could not make owned path fixtures");
    {
        QFile out(file);
        ensure(out.open(QIODevice::WriteOnly|QIODevice::NewOnly) && out.write("owned storage marker\n")==21,
                "could not make ordinary owned file");
    }
    OwnedSaveRevealObserver observer;
    struct Handler {
        explicit Handler(OwnedSaveRevealObserver *observer) {
            QDesktopServices::setUrlHandler("file",observer,"record");
        }
        ~Handler() { QDesktopServices::unsetUrlHandler("file"); }
    } handler(&observer);

    QJsonObject report;
    for(const auto &[name,path]: QList<QPair<QString,QString>>{
            {"missing_directory",missing},{"regular_file",file},{"existing_directory",folder}}) {
        auto state=readObject(lib.statePath());state["deviceState"]=path;
        saveObject(lib.statePath(),state);
        Studio studio(lib);studio.show();studio.load(true);QApplication::processEvents();
        QAbstractButton *settings=nullptr;
        for(auto *b:studio.findChildren<QAbstractButton *>())
            if(b->accessibleName()==QStringLiteral("\u8bbe\u7f6e")) settings=b;
        ensure(settings,"normal settings control missing");
        QTest::mouseClick(settings,Qt::LeftButton);
        QAbstractButton *reveal=nullptr;
        for(auto *b:studio.findChildren<QAbstractButton *>())
            if(b->isVisible() && b->text()==QStringLiteral("\u6253\u5f00\u6587\u4ef6\u5939")) reveal=b;
        ensure(reveal,"ordinary open save directory button missing");
        QScrollArea *scroll=nullptr;
        for(auto *parent=reveal->parentWidget();parent && !scroll;parent=parent->parentWidget())
            scroll=qobject_cast<QScrollArea *>(parent);
        ensure(scroll,"settings scroll area missing");
        scroll->ensureWidgetVisible(reveal);
        QApplication::processEvents();
        const auto before=readObject(lib.statePath());
        observer.urls.clear();
        QTest::mouseClick(reveal,Qt::LeftButton);
        QApplication::processEvents();
        ensure(observer.urls.size()<=1 && readObject(lib.statePath())==before,"duplicate dispatch or changed preferences");
        for(const auto &url:observer.urls)
            ensure(url.isLocalFile() && QFileInfo(url.toLocalFile()).absoluteFilePath()==QFileInfo(path).absoluteFilePath(),
                    "unexpected path dispatched instead of the owned fixture");
        report[name]=int(observer.urls.size());
        ensure(studio.close(),"owned settings did not close");
    }
    QFile still(file);
    ensure(!QFileInfo::exists(missing) && QDir(folder).isEmpty() && still.open(QIODevice::ReadOnly) &&
            still.readAll()=="owned storage marker\n","a reveal call modified the owned paths");
    report["no_real_shell_or_guest"]=true;
    return report;
}
}
