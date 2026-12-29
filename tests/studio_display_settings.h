#pragma once
// Ordinary Qt events and authored preview pixels in this process only.
#include <QLabel>
#include <QPainter>
#include <QSpinBox>
#include <windows.h>

namespace owned_display_settings {
inline QSize previewSize(const Screen &screen) {
    QImage image(640,640,QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    {
        QPainter painter(&image);
        drawDevice(painter,QRectF(60,60,520,520),screen,nullptr);
    }
    // Find the opaque body, excluding the soft shadows of the preview.
    int left=image.width(),top=image.height(),right=-1,bottom=-1;
    for(int y=0;y<image.height();++y) {
        const auto *row=reinterpret_cast<const QRgb*>(image.constScanLine(y));
        for(int x=0;x<image.width();++x) if (qAlpha(row[x])>=250) {
            left=std::min(left,x); right=std::max(right,x);
            top=std::min(top,y); bottom=std::max(bottom,y);
        }
    }
    require(left<right && top<bottom,"device preview has no opaque body");
    return {right-left+1,bottom-top+1};
}

inline QJsonArray inspect(Library lib,const QString &source,bool reopening) {
    QApplication::setQuitOnLastWindowClosed(false);
    auto state=readObject(lib.statePath());
    require(state["network"].isBool() && !state["network"].toBool(),"display fixture must stay offline");
    if (!reopening) require(lib.importFiles({source}).isEmpty(),"inert fixture import failed");
    const auto entries=lib.scan();
    require(entries.size()==1 && entries.first().id=="dev.ipaworkbench.ownedlaunch" && entries.first().error.isEmpty(),
            "expected only the inert owned import");
    const auto entry=entries.first();
    const auto save=lib.devicePath(state);
    require(QDir(save).exists() && QFileInfo(save+"/owned-save.txt").isFile(),"original isolated save marker missing");
    const auto reader=QDir(QCoreApplication::applicationDirPath()).absoluteFilePath("DisplaySettingsFileProbe.exe");
    require(QFileInfo(reader).isFile(),"production file-only display parser fixture missing");
    requirePlainPath(reader);
    Studio studio(lib);
    studio.show();
    studio.load(true);
    QApplication::processEvents();
    bool opened=false;
    for (auto *button:studio.findChildren<QAbstractButton *>()) {
        if (!opened && button->accessibleName()==QStringLiteral("设置")) {
            QTest::mouseClick(button,Qt::LeftButton);
            opened=true;
        }
    }
    require(opened,"settings button not found");
    auto *axis=dynamic_cast<Segments*>(studio.findChild<QWidget *>("displayOrientation"));
    auto *customRow=studio.findChild<QWidget *>("customSize");
    require(axis && customRow && axis->isVisible(),"missing actual display controls");
    const auto fields=customRow->findChildren<QSpinBox *>();
    auto width=std::find_if(fields.cbegin(),fields.cend(),[](auto *f){return f->accessibleName()==QStringLiteral("宽度");});
    auto height=std::find_if(fields.cbegin(),fields.cend(),[](auto *f){return f->accessibleName()==QStringLiteral("高度");});
    require(fields.size()==2 && width!=fields.cend() && height!=fields.cend(),"missing custom dimensions");
    QAbstractButton *custom=nullptr,*ipad=nullptr;
    for (auto *b:studio.findChildren<QAbstractButton *>()) {
        if (b->property("profile")=="custom") custom=b;
        if (b->property("profile")=="ipad") ipad=b;
    }
    require(custom && ipad,"missing device cards");
    const auto setAxis=[&](bool landscape) {
        QTest::mouseClick(axis,Qt::LeftButton,Qt::NoModifier,
                          {axis->width()*(landscape?3:1)/4,axis->height()/2});
    };
    const auto parse=[&](const QString &settings,const QString &variant){
        QProcess child;
        child.setStandardInputFile(QProcess::nullDevice());
        child.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *a){ a->flags |= CREATE_NO_WINDOW; });
        child.start(reader,{settings,variant});
        require(child.waitForFinished(8000) && child.exitStatus()==QProcess::NormalExit &&
                child.exitCode()==0 && child.readAllStandardError().isEmpty(),"native display parser did not read saved settings");
        const auto parsed=QJsonDocument::fromJson(child.readAllStandardOutput()).object();
        require(parsed["width"].isDouble() && parsed["height"].isDouble(),"missing native settings receipt");
        return parsed;
    };
    QJsonArray rows;
    const auto observe=[&](const QString &phase,const QString &profile,bool landscape,int rawW,int rawH) {
        const auto cfg=readObject(lib.settingsPath());
        state=readObject(lib.statePath());
        require(cfg["profile"]==profile && cfg["orientation"]==(landscape?"landscape":"portrait") &&
                cfg["width"].toInt()==rawW && cfg["height"].toInt()==rawH,"Studio settings were not saved exactly");
        require(lib.devicePath(state)==save,"display action changed the selected device storage");
        const auto cmd=lib.nativeArguments(entry,state,lib.workspace+"/unused-report.json");
        const auto arg=[&](const QString &key){return cmd.value(cmd.indexOf(key)+1);};
        require(cmd.contains("--display-settings") && cmd.contains("--device-state") && !cmd.contains("--network") &&
                arg("--display-settings")==lib.settingsPath() && arg("--device-state")==save,
                "normal launcher passed the wrong settings or device path");
        const auto info=parse(arg("--display-settings"),"both");
        const auto screen=currentScreen(lib);
        require(screen.key==profile && screen.landscape==landscape,"Studio preview used the wrong settings");
        const auto image=previewSize(screen);
        QJsonObject row{{"phase",phase},{"settings",cfg},{"launcher",info},
                        {"native_save_stable",true},{"preview_width",image.width()},{"preview_height",image.height()}};
        if (phase=="custom-wide-landscape") row["portrait_only"]=parse(arg("--display-settings"),"portrait");
        if (phase=="ipad-landscape") row["ipad_override"]=parse(arg("--display-settings"),"ipad-left");
        rows.append(row);
    };
    if (!reopening) {
        observe("phone-portrait","iphone13",false,390,844);
        QTest::mouseClick(custom,Qt::LeftButton);
        require(custom->isChecked() && customRow->isVisible(),"custom selection did not show width and height");
        (*width)->setValue(413);
        (*height)->setValue(903);
        observe("custom-tall-portrait","custom",false,413,903);
        setAxis(true);
        observe("custom-tall-landscape","custom",true,413,903);
        (*width)->setValue(903);
        (*height)->setValue(413);
        observe("custom-wide-landscape","custom",true,903,413);
        setAxis(false);
        observe("custom-wide-portrait","custom",false,903,413);
        setAxis(true);
        QTest::mouseClick(ipad,Qt::LeftButton);
        require(ipad->isChecked() && !customRow->isVisible(),"iPad selection showed custom size inputs");
        observe("ipad-landscape","ipad",true,903,413);
        QTest::mouseClick(custom,Qt::LeftButton);
        observe("custom-return-landscape","custom",true,903,413);
        require(state["deviceState"]==save,"storage path was not retained to disk");
    } else {
        require(custom->isChecked() && (*width)->value()==903 && (*height)->value()==413,
                "reopened Studio controls disagree with the saved custom values");
        auto old=axis->changed;
        int changes=0;
        axis->changed=[&](const QString &v){ ++changes; if(old) old(v); };
        setAxis(true);
        axis->changed=old;
        require(changes==0,"reopened control had not kept the landscape selection");
        observe("reopen-landscape","custom",true,903,413);
        setAxis(false);
        observe("reopen-portrait","custom",false,903,413);
    }
    require(!QFileInfo::exists(lib.workspace+"/.build/native-guest") &&
            !QFileInfo::exists(lib.workspace+"/.build/dyld-cache") &&
            !QFileInfo::exists(lib.workspace+"/launch.json"),"read-only configuration probe tried to launch an app");
    return rows;
}
} // namespace owned_display_settings
