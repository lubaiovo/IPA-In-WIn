#pragma once
// Test-only observer of the selected app's actual offscreen pre-launch UI.
namespace owned_orientation_notice {
inline QJsonObject inspect(Library lib,const QStringList &packages) {
    QApplication::setQuitOnLastWindowClosed(false);
    require(packages.size()==7 && lib.importFiles(packages).isEmpty(),"seven owned inert fixtures did not install");
    const auto entries=lib.scan();
    require(entries.size()==packages.size(),"wrong fixture library size");
    const auto settings=readObject(lib.settingsPath());
    const auto state=readObject(lib.statePath());
    const auto save=lib.devicePath(state);
    require(!state["network"].toBool(true) && QFileInfo(save+"/owned-save.txt").isFile(),"offline save fixture missing");
    const auto reader=QDir(QCoreApplication::applicationDirPath()).absoluteFilePath("DisplaySettingsFileProbe.exe");
    require(QFileInfo(reader).isFile(),"missing configuration-only native observer");
    requirePlainPath(reader);
    Studio studio(lib);
    studio.show();
    studio.load(true);
    QApplication::processEvents();
    Hero *hero=nullptr;
    for (auto *w : studio.findChildren<QWidget *>())
        if (auto *h=dynamic_cast<Hero *>(w)) hero=h;
    auto *grid=studio.findChild<QListWidget *>();
    auto *search=studio.findChild<QLineEdit *>("search");
    require(hero && grid && search && grid->count()==packages.size(),"missing visible owned fixtures");
    QJsonArray values;
    for(const auto &entry:entries) {
        require(entry.id.startsWith("dev.ipaworkbench.orientation.") && entry.error.isEmpty(),"not an owned fixture");
        search->setText(entry.id);
        require(grid->count()==1 && grid->currentItem()->toolTip().contains(entry.id) && hero->open->isEnabled(),
                "normal selection or launch availability was changed");
        auto *notice=hero->findChild<QLabel *>("launchOrientationNotice");
        const auto visible=notice && notice->isVisibleTo(hero);
        if (visible) {
            require(notice->isVisible() && notice->geometry().isValid() &&
                    notice->geometry().top()>=hero->open->geometry().bottom() &&
                    hero->rect().contains(notice->geometry()),"notice is not visible below the launch button");
        }
        const auto cmd=lib.nativeArguments(entry,state,lib.workspace+"/unused.json");
        const auto arg=[&](const QString &key){return cmd.value(cmd.indexOf(key)+1);};
        require(cmd.contains("--display-settings") && cmd.contains("--device-state") && !cmd.contains("--network") &&
                arg("--display-settings")==lib.settingsPath() && arg("--device-state")==save,
                "normal launch options were altered");
        QProcess child;
        child.setStandardInputFile(QProcess::nullDevice());
        child.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *a){a->flags |= CREATE_NO_WINDOW;});
        child.start(reader,{arg("--display-settings"),"plist",QDir(entry.path).filePath("Info.plist")});
        require(child.waitForFinished(8000) && child.exitStatus()==QProcess::NormalExit && child.exitCode()==0 &&
                child.readAllStandardError().isEmpty(),"native display metadata observer failed");
        const auto native=QJsonDocument::fromJson(child.readAllStandardOutput()).object();
        require(native["orientation"].isDouble() && native["width"].isDouble(),"missing native display evidence");
        values.append(QJsonObject{{"id",entry.id},{"native",native},{"visible",visible},
                                  {"label",visible?notice->text():QString{}},{"button_tip",hero->open->toolTip()},
                                  {"enabled",hero->open->isEnabled()}});
    }
    // Prove selection makes a notice go away, even if a different app
    // previously needed it. The selected fixed case is flexible in all profiles.
    search->setText("dev.ipaworkbench.orientation.flexible");
    auto *note=hero->findChild<QLabel *>("launchOrientationNotice");
    require(grid->count()==1 && (!note || !note->isVisibleTo(hero)) && hero->open->toolTip().isEmpty(),
            "an earlier app leaked its warning into the flexible app");
    require(readObject(lib.settingsPath())==settings && readObject(lib.statePath())==state &&
            !QFileInfo::exists(lib.workspace+"/launch.json"),"pre-launch note changed settings, state or ran an app");
    return {{"results",values},{"guest_started",false}};
}
} // namespace owned_orientation_notice
