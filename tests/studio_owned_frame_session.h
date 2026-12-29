#pragma once
#include "hero.h"
#include <QPointer>
#include <QSpinBox>
#include <windows.h>

// Production Studio launch monitoring and BMP readers, on the Qt offscreen
// backend only. The runner is this project's independent file-only child.
namespace owned_frame_session {
inline QJsonObject inspect(Library lib,const QString &source,bool live) {
    QApplication::setQuitOnLastWindowClosed(false);
    const QDir tools(QCoreApplication::applicationDirPath());
    const auto stub=tools.filePath("StudioOwnedFrameStub.exe");
    const auto work=lib.workspace+"/.build/owned-frame-session";
    const auto logs=lib.appRoot()+"/logs";
    const auto settings=lib.appRoot()+"/settings.json";
    const auto save=lib.workspace+"/isolated-state";
    const auto forbidden=[&]{
        return QFileInfo::exists(lib.workspace+"/.build/native/Release/ipa-runner.exe") ||
               QFileInfo::exists(lib.workspace+"/.build/native-guest") || QFileInfo::exists(lib.workspace+"/.build/dyld-cache");
    };
    require(!forbidden() && QFileInfo(stub).isFile() && QDir().mkpath(work) && QDir().mkpath(logs),"missing owned child or unsafe workspace");
    requirePlainPath(stub);
    auto state=readObject(lib.statePath());
    require(state["network"].isBool() && !state["network"].toBool(),"network must be disabled");
    state["deviceState"]=save;
    saveObject(lib.statePath(),state);
    saveObject(settings, {{"profile","custom"},{"orientation","portrait"},{"width",257},{"height",341}});
    if (live) {
        require(QDir().mkpath(save),"could not prepare owned save directory");
        QFile owned(save+"/owned-save.txt");
        require(owned.open(QIODevice::WriteOnly|QIODevice::NewOnly) && owned.write("owned save marker\n")==18,
                "could not prepare owned save marker");
    }
    require(lib.importFiles({source}).isEmpty(),"owned frame fixture did not import");
    const auto entries=lib.scan();
    require(entries.size()==1 && entries.first().id=="dev.ipaworkbench.ownedlaunch" && entries.first().error.isEmpty(),
            "unexpected frame fixture app metadata");
    const auto entry=entries.first();

    const auto dialogs=[&] {
        QList<Dialog *> list;
        for(auto *w:QApplication::topLevelWidgets())
            if(auto *box=dynamic_cast<Dialog *>(w);box && box->isVisible() && box->windowTitle().contains(entry.title))
                list.append(box);
        return list;
    };
    const auto editSize=[&](Studio &studio,bool returnToLibrary) {
        QAbstractButton *settingsButton=nullptr;
        for (auto *b:studio.findChildren<QAbstractButton *>())
            if (b->accessibleName()==QStringLiteral("\u8bbe\u7f6e")) settingsButton=b;
        require(settingsButton,"missing real Studio settings button");
        QTest::mouseClick(settingsButton,Qt::LeftButton);
        auto *axis=dynamic_cast<Segments *>(studio.findChild<QWidget *>("displayOrientation"));
        auto *custom=studio.findChild<QWidget *>("customSize");
        require(axis && custom && custom->isVisible(),"missing custom size editing controls");
        QSpinBox *width=nullptr,*height=nullptr;
        for (auto *f:custom->findChildren<QSpinBox *>()) {
            if (f->value()==257) width=f;
            if (f->value()==341) height=f;
        }
        require(width && height,"placeholder-safe width and height controls did not match");
        width->setValue(273);height->setValue(389);
        QTest::mouseClick(axis,Qt::LeftButton,Qt::NoModifier,{axis->width()*3/4,axis->height()/2});
        const auto saved=readObject(settings);
        require(saved["width"].toInt()==273 && saved["height"].toInt()==389 && saved["orientation"]=="landscape" &&
                lib.devicePath(readObject(lib.statePath()))==save,"real Studio resize did not persist");
        if (returnToLibrary) {
            QAbstractButton *library=nullptr;
            for (auto *b:studio.findChildren<QAbstractButton *>())
                if (b->property("section")=="library") library=b;
            require(library,"missing normal library navigation");
            QTest::mouseClick(library,Qt::LeftButton);
            QApplication::processEvents();
        }
    };
    const auto run=[&](Studio &studio,const QString &phase,int w,int h,int seed) {
        const auto dir=work+"/"+phase;
        const auto base=logs+"/owned-frame-"+phase;
        const bool ok=phase!="ordinary-error";
        require(!QFileInfo::exists(dir) && QDir().mkpath(dir),"fixture output must be empty");
        studio.setOwnedLaunchFixture([&,dir,base,phase](QProcess &p,const Entry &selected) {
            require(selected.path==entry.path && !forbidden(),"unexpected launch target");
            const auto args=lib.nativeArguments(selected,readObject(lib.statePath()),base+".json");
            auto value=[&](const QString &arg){const auto i=args.indexOf(arg);return i<0?QString():args.value(i+1);};
            require(value("--display-settings")==settings && value("--device-state")==save && !args.contains("--network"),
                    "ordinary launcher settings or storage differed");
            p.setProgram(stub);
            p.setWorkingDirectory(lib.workspace);
            p.setArguments({"--owned-frame-session",phase,value("--display-settings"),dir,base+".json","--"});
            p.setStandardInputFile(QProcess::nullDevice());
            p.setStandardOutputFile(base+".out");
            p.setStandardErrorFile(base+".log");
            p.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *a){a->flags|=CREATE_NO_WINDOW;});
            return base;
        });
        Hero *hero=nullptr;
        for(auto *widget:studio.findChildren<QWidget *>())
            if(auto *h=dynamic_cast<Hero *>(widget)) hero=h;
        require(hero && hero->open->isEnabled() && dialogs().isEmpty(),"owned launch was not available");
        QTest::mouseClick(hero->open,Qt::LeftButton);
        QJsonObject row{{"phase",phase},{"frames",0}};
        if (ok) {
            require(QTest::qWaitFor([&]{
                const auto p=studio.findChildren<QProcess *>();
                return QFileInfo::exists(dir+"/ready") && p.size()==1 && p.first()->state()==QProcess::Running && !hero->open->isEnabled();
            },5500),"first synthetic frame did not arrive while the real child was running");
            QPointer<QProcess> child=studio.findChild<QProcess *>();
            require(child && child->program()==stub && !QFileInfo::exists(dir+"/last.bmp") && !QFileInfo::exists(base+".json"),
                    "frame session finalized before the orderly stop");
            int finished=0,code=-1; auto status=QProcess::CrashExit;
            QObject::connect(child,&QProcess::finished,&studio,[&](int exit,QProcess::ExitStatus why){++finished;code=exit;status=why;});
            const auto checkFrame=[&](const QString &name,int tone) {
                const QImage image(dir+"/"+name);
                require(image.size()==QSize(w,h) && image.pixelColor(0,0)==QColor(tone%251,(tone*2)%251,(tone*3)%251),
                        "first/tail frame dimensions or session color differed");
            };
            checkFrame("first.bmp",seed);
            if (phase=="live-first") {
                const auto prior=readObject(lib.statePath());
                const auto command=child->arguments();
                editSize(studio,true);
                require(child && child->state()==QProcess::Running && child->arguments()==command &&
                        !hero->open->isEnabled() && readObject(lib.statePath())==prior,
                        "in-flight display edit changed the existing child or application state");
                QFile changed(dir+"/size-saved");
                require(changed.open(QIODevice::WriteOnly|QIODevice::NewOnly),"could not mark the owned size change");
                changed.close();
                require(QTest::qWaitFor([&]{return QFileInfo::exists(dir+"/during-ready");},5500) &&
                        child && child->state()==QProcess::Running && !QFileInfo::exists(dir+"/last.bmp"),
                        "old child did not supply a fresh sample after the edit");
                checkFrame("during.bmp",seed+5);
                row["same_child_during_resize"]=true;
                row["state_unchanged_during_resize"]=true;
            }
            QFile stop(dir+"/stop");
            require(stop.open(QIODevice::WriteOnly|QIODevice::NewOnly),"could not send orderly stop");
            stop.close();
            require(QTest::qWaitFor([&]{return finished==1 && child.isNull() && hero->open->isEnabled();},5500),
                    "orderly frame close left the real Studio busy");
            require(status==QProcess::NormalExit && code==0 && dialogs().isEmpty(),"normal frame close was reported as failure");
            checkFrame("last.bmp",seed+11);
            const auto report=readObject(base+".json");
            require(report["finalized"].toBool() && report["width"].toInt()==w && report["height"].toInt()==h,
                    "missing child finalization receipt");
            row["width"]=w;row["height"]=h;row["frames"]=phase=="live-first"?3:2;row["normal_close"]=true;row["exit_signals"]=finished;
        } else {
            require(QTest::qWaitFor([&]{return dialogs().size()==1 && studio.findChildren<QProcess *>().isEmpty() &&
                                                hero->open->isEnabled();},5500),"ordinary launch failure wedged Studio");
            auto *error=dialogs().first();
            require(error->text().contains("preview manifest file could not be opened") &&
                    QDir(dir).entryList(QDir::AllEntries|QDir::NoDotAndDotDot).isEmpty() &&
                    !QFileInfo::exists(base+".json"),"ordinary error lost its reason or inherited a frame");
            row["ordinary_error"]=true;error->reject();
        }
        require(!forbidden() && readObject(lib.statePath())["recent"].toArray()==QJsonArray{entry.id},
                "an unrelated app or guest appeared in the fixture");
        return row;
    };

    QJsonArray rows;
    {
        Studio studio(lib);studio.show();studio.load(true);QApplication::processEvents();
        rows.append(run(studio,live?"live-first":"first",514,682,17));
        rows.append(run(studio,"ordinary-error",0,0,0));
        if (live) {
            rows.append(run(studio,"resized",778,546,91)); // No Studio reconstruction between children.
            QFile owned(save+"/owned-save.txt");
            require(owned.open(QIODevice::ReadOnly) && owned.readAll()=="owned save marker\n" &&
                    QDir(save).entryList(QDir::AllEntries|QDir::NoDotAndDotDot)==QStringList{"owned-save.txt"} &&
                    lib.devicePath(readObject(lib.statePath()))==save,"running resize modified the owned save");
        } else editSize(studio,false);
        require(studio.close(),"the library window would not close after the child was finished");
    }
    require(dialogs().isEmpty(),"old process left an error in the next Studio session");
    if (!live) {
        Studio reopened(lib);reopened.show();reopened.load(true);QApplication::processEvents();
        rows.append(run(reopened,"resized",778,546,91));
        require(reopened.close(),"reopened library did not close");
    }
    QJsonObject receipt{{"rows",rows},{"platform","offscreen"},{"guest_started",false},{"physical_present",false}};
    if (live) {
        receipt["same_studio_for_next_launch"]=true;
        receipt["save_marker_unchanged"]=true;
    }
    return receipt;
}
}
