#pragma once
// Only included by StudioLaunchProbe. Normal Qt UI, isolated library, and a
// purpose-built Windows child which cannot load or execute any guest content.
#include "hero.h"

#include <QPointer>
#include <windows.h>

namespace owned_launch_recovery {
inline QJsonObject inspect(Library lib, const QString &source) {
    QApplication::setQuitOnLastWindowClosed(false);
    const auto stub=QDir(QCoreApplication::applicationDirPath()).absoluteFilePath("StudioOwnedRunnerStub.exe");
    const auto fixture=lib.workspace+"/.build/owned-launch-test";
    const auto logs=lib.appRoot()+"/logs";
    require(QFileInfo(stub).isFile() && !QFileInfo::exists(lib.workspace+"/.build/native/Release/ipa-runner.exe"),
            "expected only the owned test child, no guest runner");
    requirePlainPath(stub);
    const auto issues=lib.importFiles({source});
    require(issues.isEmpty(),"owned inert package import failed");
    const auto entries=lib.scan();
    require(entries.size()==1 && entries.first().id=="dev.ipaworkbench.ownedlaunch" &&
            entries.first().error.isEmpty(),"expected the owned launch fixture");
    Studio studio(lib);
    studio.show();
    studio.load(true);
    QApplication::processEvents();
    Hero *hero=nullptr;
    for (auto *w : studio.findChildren<QWidget *>())
        if (auto *h=dynamic_cast<Hero *>(w)) hero=h;
    auto *grid=studio.findChild<QListWidget *>();
    auto *search=studio.findChild<QLineEdit *>("search");
    require(hero && grid && search && grid->count()==1 && hero->open->isEnabled(),"fixture has no available launch button");
    const auto click=[&] {
        require(hero->open->isEnabled(),"cannot retry using the normal launch button");
        QTest::mouseClick(hero->open,Qt::LeftButton);
    };
    const auto dialogs=[&] {
        QList<Dialog *> result;
        for (auto *w:QApplication::topLevelWidgets())
            if (auto *d=dynamic_cast<Dialog *>(w); d && d->isVisible() && d->windowTitle().contains(entries.first().title))
                result.append(d);
        return result;
    };
    const auto singleDialog=[&] {
        require(QTest::qWaitFor([&]{return !dialogs().isEmpty();},3000),"expected launch error dialog");
        const auto errors=dialogs();
        require(errors.size()==1 && !errors.first()->isModal(),"more than one or a blocking launch error dialog");
        return errors.first();
    };
    const auto recoverLibrary=[&] {
        require(QTest::qWaitFor([&]{return studio.findChildren<QProcess *>().isEmpty() && hero->open->isEnabled();},3000),
                "finished launch kept the app busy");
        search->setText("no matching app");
        require(grid->count()==0,"normal search is blocked during error feedback");
        search->clear();
        require(grid->count()==1 && hero->open->isEnabled(),"normal library action did not recover");
    };
    QJsonObject observations;
    click(); // Genuine prepareLaunch, intentionally missing an ordinary runner.
    auto *missing=singleDialog();
    require(missing->text().contains("ipa-runner.exe") && !QFileInfo::exists(logs),
            "missing local runtime prerequisite was not reported");
    require(readObject(lib.statePath())["recent"].toArray().isEmpty(),"preflight failure changed recent apps");
    recoverLibrary();
    observations["missing_runtime"]="named the missing runner; no process or log";
    missing->reject();
    require(dialogs().isEmpty() && QDir().mkpath(fixture) && QDir().mkpath(logs),"could not prepare isolated stub dispatch");

    QString scenario, base, ready, proceed;
    studio.setOwnedLaunchFixture([&](QProcess &p,const Entry &e) {
        require(e.id==entries.first().id && !scenario.isEmpty(),"not the owned app");
        base=logs+"/owned-"+scenario;
        ready=fixture+"/"+scenario+".ready";
        proceed=fixture+"/"+scenario+".proceed";
        require(!QFileInfo::exists(ready) && !QFileInfo::exists(proceed),"test control file already exists");
        p.setProgram(scenario=="not-started" ? fixture+"/MissingOwnedChild.exe" : stub);
        p.setWorkingDirectory(lib.workspace);
        p.setArguments({scenario,base+".json",ready,proceed,"--"});
        p.setStandardInputFile(QProcess::nullDevice());
        p.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *a){ a->flags |= CREATE_NO_WINDOW; });
        p.setStandardOutputFile(base+".out");
        p.setStandardErrorFile(base+".log");
        return base;
    });

    scenario="not-started";
    click();
    auto *notStarted=singleDialog();
    require(!QFileInfo::exists(ready) && !notStarted->text().contains("42") &&
            readObject(lib.statePath())["recent"].toArray().isEmpty(),
            "failed-to-start path incorrectly recorded a running child");
    recoverLibrary();
    observations["failed_to_start"]=notStarted->text();
    notStarted->reject();

    const auto startAndWait=[&](const QString &kind,bool succeeding) {
        scenario=kind;
        click();
        require(QTest::qWaitFor([&] {
            const auto procs=studio.findChildren<QProcess *>();
            return QFileInfo(ready).isFile() && procs.size()==1 && procs.first()->state()==QProcess::Running &&
                   !hero->open->isEnabled();
        },4000),"launch never presented its genuine child/busy state");
        QPointer<QProcess> observed=studio.findChildren<QProcess *>().first();
        require(observed && QFileInfo(observed->program())==QFileInfo(stub),"not the isolated native stub");
        int code=-1,completions=0;
        QProcess::ExitStatus exitStatus=QProcess::CrashExit;
        QObject::connect(observed,&QProcess::finished,&studio,[&](int result,QProcess::ExitStatus status) {
            exitStatus=status;
            code=result;
            ++completions;
        });
        QFile release(proceed);
        require(release.open(QIODevice::WriteOnly | QIODevice::NewOnly),"could not release child");
        release.close();
        require(QTest::qWaitFor([&]{return completions==1 && observed.isNull() && hero->open->isEnabled();},5000),
                "child exit was not delivered, or launch stayed busy");
        require(exitStatus==QProcess::NormalExit && code==(succeeding ? 0 : 42),"owned child exit differed from fixture");
        require(readObject(lib.statePath())["recent"].toArray()==QJsonArray{entries.first().id},
                "actual running child did not update one recent entry");
        QJsonObject row{{"busy_seen",true},{"retry_available",hero->open->isEnabled()},
                        {"exit",code},{"signals",completions},{"dialogs",int(dialogs().size())}};
        if (!succeeding) {
            auto *error=singleDialog();
            recoverLibrary();
            row["message"]=error->text();
            auto *detail=error->findChild<QPlainTextEdit *>();
            require(detail && detail->toPlainText().contains("42"),"process exit code lost");
            row["displayed_exit_code"]=42;
            error->reject();
        } else {
            require(dialogs().isEmpty() && readObject(base+".json")["fixture"].toString()=="no guest",
                    "a normal retry produced an error or no success receipt");
            recoverLibrary();
        }
        return row;
    };

    for (const auto &kind:{QString("structured"),QString("recognized"),QString("plain"),QString("silent"),QString("success")})
        observations[kind]=startAndWait(kind,kind=="success");
    require(!QFileInfo::exists(lib.workspace+"/.build/native/Release/ipa-runner.exe") &&
            !QFileInfo::exists(lib.workspace+"/.build/native-guest") &&
            !QFileInfo::exists(lib.workspace+"/.build/dyld-cache"),
            "unexpected guest execution dependencies present");
    observations["guest_started"]=false;
    return observations;
}
} // namespace owned_launch_recovery
