#pragma once

// Real offscreen Studio selection and process notifications, two isolated
// Windows child programs with independent files; neither can execute a guest.
namespace owned_multi_launch {
struct Attempt {
    QString id, base, ready, proceed, program, kind;
    QPointer<QProcess> child;
    qint64 pid=0;
    int completions=0,code=-1;
    QProcess::ExitStatus status=QProcess::CrashExit;
};

inline QJsonObject inspect(Library lib,const QStringList &sources) {
    QApplication::setQuitOnLastWindowClosed(false);
    const QString a="dev.ipaworkbench.multilaunch.alpha", b="dev.ipaworkbench.multilaunch.beta";
    const auto testDir=lib.workspace+"/.build/owned-multi-launch";
    const auto logs=lib.appRoot()+"/logs";
    const QDir binaries(QCoreApplication::applicationDirPath());
    const auto alphaProgram=binaries.filePath("StudioOwnedRunnerStub.exe");
    const auto betaProgram=binaries.filePath("StudioOwnedRunnerStubPeer.exe");
    for (const auto &p:{alphaProgram,betaProgram}) {
        require(QFileInfo(p).isFile(),"missing expected native test child");
        requirePlainPath(p);
    }
    require(!QFileInfo::exists(lib.workspace+"/.build/native/Release/ipa-runner.exe") &&
            QDir().mkpath(testDir) && QDir().mkpath(logs),"native runner unexpectedly exists, or missing owned scratch");
    require(sources.size()==2 && lib.importFiles(sources).isEmpty(),"two inert owned packages expected");
    const auto entries=lib.scan();
    require(entries.size()==2 && std::all_of(entries.cbegin(),entries.cend(),[&](const auto &e) {
        return (e.id==a || e.id==b) && e.error.isEmpty();
    }),"invalid owned library");
    const auto title=[&](const QString &id) {
        for(const auto &e:entries) if (e.id==id) return e.title;
        return QString{};
    };
    // Retain observer state until the Studio and any Qt connections are gone.
    std::vector<std::unique_ptr<Attempt>> runs;
    QHash<QString,int> starts;
    Studio studio(lib);
    studio.show();
    studio.load(true);
    QApplication::processEvents();
    Hero *hero=nullptr;
    for(auto *w:studio.findChildren<QWidget *>())
        if(auto *h=dynamic_cast<Hero *>(w)) hero=h;
    auto *grid=studio.findChild<QListWidget *>();
    require(hero && grid && grid->count()==2,"original library UI missing");
    QString activated;
    int activations=0;
    QObject::connect(grid,&QListWidget::itemActivated,&studio,[&](QListWidgetItem *item) {
        // Only test the busy, already-started tile through this signal.
        if (item) activated=item->toolTip().section(u'\n',-1);
        ++activations;
    });
    const auto activeTile=[&](const QString& id) {
        auto *item=grid->currentItem();
        return item && item->toolTip().endsWith(id);
    };
    const auto point=[&](const QString& id) {
        for(int i=0;i<grid->count();++i) if(grid->item(i)->toolTip().endsWith(id)) {
            grid->scrollToItem(grid->item(i));
            grid->doItemsLayout();
            return grid->visualItemRect(grid->item(i)).center();
        }
        throw std::runtime_error("could not find the owned tile");
    };
    const auto select=[&](const QString& id,bool enabled) {
        const auto where=point(id);
        QTest::mouseClick(grid->viewport(),Qt::LeftButton,Qt::NoModifier,where);
        require(activeTile(id) && hero->open->isEnabled()==enabled,"busy state followed wrong app selection");
    };
    const auto dialogs=[&] {
        QList<Dialog *> found;
        for(auto *w:QApplication::topLevelWidgets())
            if(auto *d=dynamic_cast<Dialog *>(w);d && d->isVisible()) found << d;
        return found;
    };
    const auto live=[&](const Attempt& run) {
        return run.child && run.child->state()==QProcess::Running && run.completions==0;
    };
    studio.setOwnedLaunchFixture([&](QProcess &p,const Entry &e) {
        require(e.id==a || e.id==b,"refusing non-fixture launch");
        auto attempt=std::make_unique<Attempt>();
        const auto number=++starts[e.id];
        const auto stem=QString(e.id==a ? "alpha-" : "beta-")+QString::number(number);
        attempt->id=e.id;
        attempt->base=logs+"/"+stem;
        attempt->ready=testDir+"/"+stem+".ready";
        attempt->proceed=testDir+"/"+stem+".proceed";
        attempt->program=e.id==a ? alphaProgram : betaProgram;
        attempt->kind=e.id==a && number==1 ? "plain" : "success";
        attempt->child=&p;
        require(!QFileInfo::exists(attempt->ready) && !QFileInfo::exists(attempt->proceed),"already used fixture name");
        p.setProgram(attempt->program);
        p.setWorkingDirectory(lib.workspace);
        p.setArguments({attempt->kind,attempt->base+".json",attempt->ready,attempt->proceed,"--"});
        p.setStandardInputFile(QProcess::nullDevice());
        p.setStandardOutputFile(attempt->base+".out");
        p.setStandardErrorFile(attempt->base+".log");
        p.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args){args->flags |= CREATE_NO_WINDOW;});
        auto *observed=attempt.get();
        QObject::connect(&p,&QProcess::finished,&studio,[observed](int code,QProcess::ExitStatus status) {
            observed->code=code;
            observed->status=status;
            ++observed->completions;
        });
        const auto reportBase=attempt->base;
        runs.push_back(std::move(attempt));
        return reportBase;
    });
    const auto start=[&](const QString& id) -> Attempt& {
        require(activeTile(id) && hero->open->isEnabled(),"cannot start intended app through the normal button");
        const auto n=runs.size();
        QTest::mouseClick(hero->open,Qt::LeftButton);
        require(runs.size()==n+1 && runs.back()->id==id,"launch was routed to the wrong app");
        auto &run=*runs.back();
        require(QTest::qWaitFor([&]{return live(run) && QFileInfo(run.ready).isFile() && !hero->open->isEnabled();},3000),
                "owned native child or busy button did not start");
        run.pid=run.child->processId();
        require(run.pid>0 && QFileInfo(run.program)==QFileInfo(run.child->program()),"unexpected child program");
        return run;
    };
    const auto release=[&](Attempt& run,int code) {
        require(live(run),"attempt was not independently running");
        QFile gate(run.proceed);
        require(gate.open(QIODevice::WriteOnly|QIODevice::NewOnly),"could not release owned child");
        gate.close();
        require(QTest::qWaitFor([&]{return run.completions==1 && run.child.isNull();},4000),
                "owned child did not finish and release its monitor");
        require(run.status==QProcess::NormalExit && run.code==code,"unexpected owned child exit");
    };

    select(a,true);
    auto &firstA=start(a);
    select(b,true);
    auto &firstB=start(b);
    require(firstA.pid!=firstB.pid && live(firstA) && live(firstB),"expected two independent live children");
    select(a,false);
    const auto where=point(a);
    const int activationCount=activations;
    QTest::mouseDClick(grid->viewport(),Qt::LeftButton,Qt::NoModifier,where);
    QTest::mouseRelease(grid->viewport(),Qt::LeftButton,Qt::NoModifier,where);
    require(activations==activationCount+1 && activated==a && runs.size()==2 && starts[a]==1,
            "activating the busy app created a duplicate start");
    select(b,false);
    release(firstA,42); // Failure of the *other* app must not unbusy selected B.
    const auto failures=dialogs();
    require(failures.size()==1 && !failures.first()->isModal() && activeTile(b) && !hero->open->isEnabled() &&
            live(firstB),"other app's failure disturbed the active app or blocked the library");
    auto *error=failures.first();
    const auto errorText=error->text();
    const auto errorHeading=error->windowTitle();
    require(errorText.contains("Owned fixture: preview-data.bin is missing.") &&
            errorHeading.contains(title(a)) && (title(a)==title(b) || !errorHeading.contains(title(b))),
            "failure reason or app name belongs to the wrong launch");
    require(error->findChild<QPlainTextEdit *>() &&
            error->findChild<QPlainTextEdit *>()->toPlainText().contains("42"),"ordinary failure exit code was lost");

    select(a,true); // Retrying A remains possible while its old, non-modal error is visible.
    auto &secondA=start(a);
    require(live(firstB) && dialogs()==failures,"same-app retry duplicated or dismissed the error");
    release(firstB,0);
    require(activeTile(a) && !hero->open->isEnabled() && live(secondA) && dialogs()==failures,
            "B's successful exit reset A or produced an extra failure");
    select(b,true);
    auto &secondB=start(b);
    require(secondA.pid!=secondB.pid && live(secondA) && live(secondB),"expected two independent retries");
    error->reject();
    require(dialogs().isEmpty(),"error dialog could not be normally dismissed");
    release(secondA,0);
    require(activeTile(b) && !hero->open->isEnabled() && live(secondB) && dialogs().isEmpty(),
            "A's successful retry altered B or showed a spurious dialog");
    release(secondB,0);
    require(activeTile(b) && hero->open->isEnabled() && dialogs().isEmpty(),"B remained busy after successful exit");
    select(a,true);
    require(!QFileInfo::exists(lib.workspace+"/.build/native-guest") &&
            !QFileInfo::exists(lib.workspace+"/.build/dyld-cache") && !QFileInfo::exists(lib.workspace+"/launch.json"),
            "fixture unexpectedly acquired guest assets");
    const auto prefs=readObject(lib.statePath());
    require(prefs["recent"].toArray()==QJsonArray{b,a} && prefs["openedAt"].toObject().size()==2 &&
            !prefs["network"].toBool(true),"recent history did not stay app-specific or fixture went online");
    QJsonArray receipts;
    for(const auto &r:runs)
        receipts.append(QJsonObject{{"id",r->id},{"program",QFileInfo(r->program).fileName()},{"kind",r->kind},
                                    {"exit",r->code},{"completions",r->completions}});
    return {{"attempts",receipts},{"same_display_name",title(a)==title(b)},{"error_heading",errorHeading},
            {"error_text",errorText},{"error_for_alpha",errorHeading.contains(a) && !errorHeading.contains(b)},
            {"busy_activation_blocked",true},{"overlapping_runs",true},{"recents",prefs["recent"]},{"guest_started",false}};
}
} // namespace owned_multi_launch
