#pragma once
#include "shelf.h"

// Test-only: actual Studio selection and offscreen painting, plus two native
// no-guest subprocesses which cannot load an app.
namespace owned_running_version {
inline bool runningDot(Shelf *shelf,QListWidgetItem *item) {
    QImage tile(240,162,QImage::Format_ARGB32_Premultiplied);
    tile.fill(Qt::transparent);
    QStyleOptionViewItem opt;
    opt.rect=tile.rect();
    opt.widget=shelf;
    {
        QPainter painter(&tile);
        shelf->itemDelegate()->paint(&painter,opt,shelf->model()->index(shelf->row(item),0));
    }
    // The list starts in grid mode. Check the drawn green status dot,
    // not a test-only property standing in for what the user sees.
    const int x=int(117+40*shelf->zoom-3),y=int(2+100*shelf->zoom-3);
    require(x>=4 && y>=4 && x+4<tile.width() && y+4<tile.height(),"owned tile state probe bounds");
    const auto green=theme().good.rgb();
    for(int j=y-4;j<=y+4;++j) for(int i=x-4;i<=x+4;++i) if(tile.pixel(i,j)==green) return true;
    return false;
}

inline QJsonObject inspect(Library lib,const QStringList &packages) {
    QApplication::setQuitOnLastWindowClosed(false);
    const QString bundle="dev.ipaworkbench.runningversion";
    const auto labels={QString("1.0"),QString("2.0")};
    const auto fixture=lib.workspace+"/.build/owned-version-test";
    const auto logs=lib.appRoot()+"/logs";
    const QDir programs(QCoreApplication::applicationDirPath());
    const auto first=programs.filePath("StudioOwnedRunnerStub.exe"),second=programs.filePath("StudioOwnedRunnerStubPeer.exe");
    const auto original=lib.devicePath(readObject(lib.statePath()));
    require(QFileInfo(original+"/owned-save.txt").isFile() && QFileInfo(first).isFile() && QFileInfo(second).isFile()
            && !QFileInfo::exists(lib.workspace+"/.build/native/Release/ipa-runner.exe")
            && QDir().mkpath(fixture) && QDir().mkpath(logs),"missing owned version fixture or unexpected native runner");
    requirePlainPath(first); requirePlainPath(second);
    require(packages.size()==2 && lib.importFiles(packages).isEmpty(),"normal same-app versions did not coexist");
    const auto entries=lib.scan();
    require(entries.size()==2 && entries[0].path!=entries[1].path &&
            std::all_of(entries.cbegin(),entries.cend(),[&](const auto &e){return e.id==bundle && e.error.isEmpty();}),
            "expected two distinct folders for one owned application");

    QPointer<QProcess> process;
    QString ready,proceed,startedVersion;
    int launches=0, exits=0, lastCode=-1;
    QProcess::ExitStatus lastStatus=QProcess::CrashExit;
    QJsonArray launchesObserved;
    Studio studio(lib);
    studio.show();
    studio.load(true);
    QApplication::processEvents();
    Hero *hero=nullptr;
    Shelf *shelf=nullptr;
    for(auto *w:studio.findChildren<QWidget *>()) {
        if(auto *h=dynamic_cast<Hero *>(w)) hero=h;
        if(auto *list=dynamic_cast<Shelf *>(w)) shelf=list;
    }
    require(hero && shelf && shelf->count()==2 && !shelf->compact,"missing version fixture library");
    const auto get=[&](const QString &v) -> QListWidgetItem * {
        for(int i=0;i<shelf->count();++i) {
            auto *item=shelf->item(i);
            if(shelf->apps.at(item->data(Qt::UserRole).toInt()).version==v) return item;
        }
        throw std::runtime_error("version tile not found");
    };
    const auto select=[&](const QString &v) {
        auto *item=get(v);
        shelf->scrollToItem(item);
        shelf->doItemsLayout();
        QTest::mouseClick(shelf->viewport(),Qt::LeftButton,Qt::NoModifier,shelf->visualItemRect(item).center());
        require(shelf->currentItem()==item,"did not select intended installed version");
    };
    const auto dialogs=[&] {
        QList<Dialog *> out;
        for(auto *w:QApplication::topLevelWidgets())
            if(auto *d=dynamic_cast<Dialog *>(w);d && d->isVisible()) out << d;
        return out;
    };
    studio.setOwnedLaunchFixture([&](QProcess &p,const Entry &e) {
        require(e.id==bundle && (e.version=="1.0" || e.version=="2.0"),"attempted a non-fixture launch");
        const auto launchArgs=lib.nativeArguments(e,readObject(lib.statePath()),lib.workspace+"/unused-report.json");
        const auto arg=[&](const QString &key){return launchArgs.value(launchArgs.indexOf(key)+1);};
        require(!launchArgs.contains("--network") && arg("--device-state")==original &&
                arg("--client-app")==e.path,"launch requested a different save or installed version");
        const bool initial=e.version=="1.0";
        const auto stem=initial ? QString("v1") : QString("v2");
        const auto base=logs+"/"+stem;
        ready=fixture+"/"+stem+".ready";
        proceed=fixture+"/"+stem+".proceed";
        require(!process && !QFileInfo::exists(ready) && !QFileInfo::exists(proceed),
                "shared bundle launched a second child or reused a control file");
        ++launches;
        startedVersion=e.version;
        process=&p;
        p.setProgram(initial?first:second);
        p.setWorkingDirectory(lib.workspace);
        p.setArguments({initial?QString("plain"):QString("success"),base+".json",ready,proceed,"--"});
        p.setStandardInputFile(QProcess::nullDevice());
        p.setStandardOutputFile(base+".out");
        p.setStandardErrorFile(base+".log");
        p.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args){args->flags |= CREATE_NO_WINDOW;});
        QObject::connect(&p,&QProcess::finished,&studio,[&](int code,QProcess::ExitStatus status) {
            lastCode=code;
            lastStatus=status;
            ++exits;
        });
        launchesObserved.append(QJsonObject{{"version",e.version},{"restored_device",true},
                                           {"program",QFileInfo(p.program()).fileName()}});
        return base;
    });
    const auto start=[&](const QString &v,int n) {
        select(v);
        require(hero->open->isEnabled(),"available version cannot start");
        QTest::mouseClick(hero->open,Qt::LeftButton);
        require(QTest::qWaitFor([&] {return process && process->state()==QProcess::Running &&
            QFileInfo(ready).isFile() && !hero->open->isEnabled();},3500),"owned version did not become busy");
        require(launches==n && startedVersion==v,"wrong installed version became active");
    };
    const auto observe=[&](const QString& v,const QString& running) {
        select(v);
        const auto *label=hero->findChild<QLabel *>("runningVersionNotice");
        const bool present=label && label->isVisibleTo(hero);
        if(present) require(label->isVisible() && hero->rect().contains(label->geometry()) &&
                           label->geometry().top()>=hero->open->geometry().bottom(),"version note is not visible below Launch");
        return QJsonObject{{"selected",v},{"running",running},{"enabled",hero->open->isEnabled()},
                           {"button",hero->open->text()},{"tip",hero->open->toolTip()},
                           {"note",present?label->text():QString{}},{"dot_v1",runningDot(shelf,get("1.0"))},
                           {"dot_v2",runningDot(shelf,get("2.0"))}};
    };
    const auto guard=[&](const QString &other,int n) {
        const auto pos=shelf->visualItemRect(get(other)).center();
        int activations=0;
        const auto wire=QObject::connect(shelf,&QListWidget::itemActivated,&studio,[&](auto*){++activations;});
        QTest::mouseDClick(shelf->viewport(),Qt::LeftButton,Qt::NoModifier,pos);
        QTest::mouseRelease(shelf->viewport(),Qt::LeftButton,Qt::NoModifier,pos);
        QObject::disconnect(wire);
        require(activations==1 && launches==n && process && process->state()==QProcess::Running,
                "same application could start a second copy while one version was running");
    };
    const auto finish=[&](int n,int code) {
        QFile gate(proceed);
        require(gate.open(QIODevice::WriteOnly|QIODevice::NewOnly),"could not release owned child");
        gate.close();
        require(QTest::qWaitFor([&]{return exits==n && process.isNull() && hero->open->isEnabled();},4500)
                && lastCode==code && lastStatus==QProcess::NormalExit,"original exit did not release its group");
    };

    QJsonArray observed;
    start("1.0",1);
    observed.append(observe("1.0","1.0"));
    observed.append(observe("2.0","1.0"));
    guard("2.0",1);
    finish(1,42);
    const auto dialog=dialogs();
    require(dialog.size()==1 && !dialog.first()->isModal() &&
            dialog.first()->text().contains("Owned fixture: preview-data.bin is missing."),"missing ordinary failure details");
    const auto error=dialog.first()->windowTitle();
    const auto reason=dialog.first()->text().section(u'\n',-1);
    observed.append(observe("2.0",{}));
    start("2.0",2);
    observed.append(observe("2.0","2.0"));
    observed.append(observe("1.0","2.0"));
    guard("1.0",2);
    dialog.first()->reject();
    finish(2,0);
    observed.append(observe("1.0",{}));
    for(const auto &v:labels) require(get(v),"lost existing installed version");
    const auto state=readObject(lib.statePath());
    require(state["recent"].toArray()==QJsonArray{bundle} && lib.devicePath(state)==original &&
            !state["network"].toBool(true) && dialogs().isEmpty() &&
            !QFileInfo::exists(lib.workspace+"/.build/native-guest") && !QFileInfo::exists(lib.workspace+"/launch.json"),
            "original device, recents or no-guest boundary failed");
    return {{"observations",observed},{"launches",launchesObserved},{"exit_codes",QJsonArray{42,0}},
            {"error_heading",error},{"reason",reason},{"blocked_activations",2},{"guest_started",false}};
}
} // namespace owned_running_version
