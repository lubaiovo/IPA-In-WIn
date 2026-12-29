#pragma once
#include "window.h"
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFutureWatcher>
#include <QSemaphore>
#include <QThreadPool>
#include <QtConcurrent>

namespace owned_active_import_close {

// Saturate the test process's only worker until the window has accepted a
// normal package and closed. This schedules a genuine import, not a fake
// success or a defective archive.
struct WorkerGate {
    QThreadPool *pool=QThreadPool::globalInstance();
    int limit=pool->maxThreadCount();
    QSemaphore ready,release;
    QFuture<void> worker;
    bool released=false;
    WorkerGate() {
        pool->setMaxThreadCount(1);
        worker=QtConcurrent::run([this]{ready.release();release.acquire();});
        if (!ready.tryAcquire(1,4000)) {
            resume(); worker.waitForFinished(); pool->setMaxThreadCount(limit);
            throw std::runtime_error("the isolated worker gate did not start");
        }
    }
    void resume() {
        if (!released) {released=true;release.release();}
    }
    ~WorkerGate() {
        resume();
        worker.waitForFinished();
        pool->setMaxThreadCount(limit);
    }
};

inline QJsonObject inspect(Library lib,const QString &source,bool reopen) {
    require(QGuiApplication::platformName()=="offscreen" &&
            !QFileInfo::exists(lib.workspace+"/.build/native-guest") &&
            !QFileInfo::exists(lib.workspace+"/.build/native/Release/ipa-runner.exe"),
            "the installation closure fixture may not start a guest");
    Studio studio(lib);
    studio.show();studio.load(true);QApplication::processEvents();
    const auto installed=[&] {
        const auto rows=lib.scan();
        return rows.size()==1 && rows.first().id=="dev.ipaworkbench.ownedlaunch" && rows.first().error.isEmpty();
    };
    if (reopen) {
        auto *grid=studio.findChild<QListWidget *>();
        require(installed() && grid && grid->count()==1,"reopened Studio did not find the accepted installation");
        return {{"reopened_single_install",true},{"guest_started",false}};
    }

    require(lib.scan().isEmpty(),"fresh app library must not be preinstalled");
    WorkerGate blocker;
    QMimeData mime;
    mime.setUrls({QUrl::fromLocalFile(source)});
    const QPoint at(30,40);
    QDragEnterEvent enter(at,Qt::CopyAction,&mime,Qt::LeftButton,Qt::NoModifier);
    QApplication::sendEvent(&studio,&enter);
    require(enter.isAccepted(),"ordinary drag did not activate import");
    QDropEvent drop(at,Qt::CopyAction,&mime,Qt::LeftButton,Qt::NoModifier);
    QApplication::sendEvent(&studio,&drop);
    auto *watcher=studio.findChild<QFutureWatcherBase *>();
    require(watcher && lib.scan().isEmpty(),"expected a real accepted installation blocked on a process-owned gate");

    QApplication::setQuitOnLastWindowClosed(true); // ordinary main entry semantics
    int delivered=0;
    bool acceptedClose=false,passedClosedGate=false,watchdog=false;
    QObject scope;
    QObject::connect(watcher,&QFutureWatcherBase::finished,&scope,[&]{++delivered;});
    QTimer safety;
    safety.setSingleShot(true);
    QObject::connect(&safety,&QTimer::timeout,&scope,[&]{
        watchdog=true;blocker.resume();QCoreApplication::exit(97);
    });
    safety.start(8000);
    QTimer::singleShot(0,&scope,[&] {
        acceptedClose=studio.close();
        QTimer::singleShot(75,&scope,[&]{
            passedClosedGate=!studio.isVisible();
            blocker.resume();
        });
    });

    const auto code=QApplication::exec();
    safety.stop();
    const int deliveredAtExit=delivered;
    const bool windowClosed=!studio.isVisible(),installedAtExit=installed();
    // Let an early-return baseline finish its accepted worker, without
    // pumping the closed UI's posted notification or faking a failed write.
    blocker.resume();
    require(blocker.pool->waitForDone(5000),"isolated post-close installation did not settle");
    require(!watchdog && code==0 && acceptedClose && windowClosed && installed(),
            "installation failed even after its normal work was allowed to finish");
    return {{"loop_remained_for_active_install",passedClosedGate},{"completion_seen_before_exit",deliveredAtExit},
            {"installed_at_exit",installedAtExit},{"installed_after_settled",true},{"guest_started",false}};
}
}
