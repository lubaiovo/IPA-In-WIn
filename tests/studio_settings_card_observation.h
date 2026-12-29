#pragma once
#include "hero.h"
#include <QSpinBox>

// Observe only the authored settings widget's preview silhouette in Qt
// offscreen mode. No screenshot of the desktop or any user window.
namespace owned_settings_card {
inline QJsonObject inspect(Library lib,const QString &source) {
    QApplication::setQuitOnLastWindowClosed(false);
    require(!QFileInfo::exists(lib.workspace+"/.build/native-guest") &&
            !QFileInfo::exists(lib.workspace+"/.build/native/Release/ipa-runner.exe"),
            "card observation requires a no-guest test workspace");
    require(lib.importFiles({source}).isEmpty(),"inert settings fixture import");
    const auto path=lib.appRoot()+"/settings.json";
    saveObject(path,{{"profile","custom"},{"orientation","portrait"},{"width",257},{"height",341}});
    Studio studio(lib);
    studio.show();studio.load(true);QApplication::processEvents();
    const auto showSettings=[&] {
        QAbstractButton *settings=nullptr;
        for(auto *b:studio.findChildren<QAbstractButton *>())
            if(b->accessibleName()==QStringLiteral("\u8bbe\u7f6e")) settings=b;
        require(settings,"normal settings control missing");
        QTest::mouseClick(settings,Qt::LeftButton);
        QApplication::processEvents();
    };
    const auto findCard=[&] {
        QAbstractButton *card=nullptr;
        for (auto *b:studio.findChildren<QAbstractButton *>())
            if (b->isVisible() && b->property("profile")=="custom") card=b;
        require(card && card->isChecked(),"normal selected custom card missing");
        return card;
    };
    const auto label=[&](QAbstractButton *card) {
        require(card->width()>40 && card->height()>=218,"owned card label outside normal layout");
        card->setAttribute(Qt::WA_UnderMouse,false); // keep transient hover out of the comparison
        QImage canvas(card->size(),QImage::Format_ARGB32);
        canvas.fill(Qt::transparent);
        card->render(&canvas);
        return canvas.copy(14,20,card->width()-28,150);
    };
    showSettings();
    auto *card=findCard();
    const auto initial=label(card);
    auto *size=studio.findChild<QWidget *>("customSize");
    QSpinBox *w=nullptr,*h=nullptr;
    require(size && size->isVisible(),"custom inputs missing");
    for (auto *field:size->findChildren<QSpinBox *>()) {
        if (field->value()==257) w=field;
        if (field->value()==341) h=field;
    }
    require(w && h,"could not associate ordinary width and height");
    w->setValue(273);h->setValue(389);
    QApplication::processEvents();
    const auto edited=readObject(path);
    require(edited["width"].toInt()==273 && edited["height"].toInt()==389 &&
            w->value()==273 && h->value()==389,"normal edits did not persist");
    const auto immediate=label(card);
    QAbstractButton *back=nullptr;
    for (auto *b:studio.findChildren<QAbstractButton *>())
        if (b->property("section")=="library") back=b;
    require(back,"normal library navigation missing");
    QTest::mouseClick(back,Qt::LeftButton);
    showSettings();
    const auto reopened=label(findCard());
    require(initial.size()==immediate.size() && initial.size()==reopened.size(),"label geometry changed");
    auto differences=[&](const QImage &a,const QImage &b) {
        int n=0;
        for(int y=0;y<a.height();++y) for(int x=0;x<a.width();++x) n+=a.pixel(x,y)!=b.pixel(x,y);
        return n;
    };
    const int edit_diff=differences(initial,immediate),reopen_diff=differences(initial,reopened);
    std::printf("owned-card-preview: after_edit=%d after_reopen=%d between_edit_and_reopen=%d size=%d,%d\n",
                edit_diff,reopen_diff,differences(immediate,reopened),initial.width(),initial.height());
    std::fflush(stdout);
    require(initial.save(lib.workspace+"/owned-initial-preview.png") &&
            immediate.save(lib.workspace+"/owned-immediate-preview.png") &&
            reopened.save(lib.workspace+"/owned-reopened-preview.png"),"could not write three generated labels");
    // Check the shared device-card scale as the custom panel passes the
    // largest fixed profile, and the actual setting page orientation control.
    const auto visibleChild=[&](const QString &name) -> QWidget * {
        for(auto *w:studio.findChildren<QWidget *>(name))
            if (w->isVisible()) return w;
        return nullptr;
    };
    auto *axis=dynamic_cast<Segments *>(visibleChild("displayOrientation"));
    require(axis,"orientation selector missing");
    QTest::mouseClick(axis,Qt::LeftButton,Qt::NoModifier,{axis->width()*3/4,axis->height()/2});
    QApplication::processEvents();
    const auto turned=label(findCard());
    require(readObject(path)["orientation"]=="landscape","real reopened orientation control did not save");
    require(differences(reopened,turned)>0,
            "saved direction did not update the custom card");
    auto phone=[&] {
        for(auto *b:studio.findChildren<QAbstractButton *>())
            if (b->isVisible() && b->property("profile")=="iphone13") return label(b);
        throw std::runtime_error("normal comparison device card missing");
    };
    const auto phoneBefore=phone();
    auto *again=visibleChild("customSize");
    require(again && again->isVisible(),"reopened custom inputs missing");
    QSpinBox *largerW=nullptr,*largerH=nullptr;
    for(auto *field:again->findChildren<QSpinBox *>()) {
        if(field->value()==273) largerW=field;
        if(field->value()==389) largerH=field;
    }
    require(largerW && largerH,"reopened values did not reach the real inputs");
    largerW->setValue(1503); largerH->setValue(1797);
    QApplication::processEvents();
    const auto sharedImmediate=phone();
    const auto largeImmediate=label(findCard());
    QTest::mouseClick(back,Qt::LeftButton);
    showSettings();
    const auto scaled=readObject(path);
    const bool commonScale=scaled["width"].toInt()==1503 && scaled["height"].toInt()==1797 &&
        differences(phoneBefore,sharedImmediate)>0 && differences(sharedImmediate,phone())==0 &&
        differences(largeImmediate,label(findCard()))==0;
    require(commonScale,"cards no longer match their common scale when the custom panel is largest");
    return {{"known_baseline_reproduced",!edit_diff && reopen_diff>0},{"saved_width",edited["width"]},{"saved_height",edited["height"]},
            {"orientation_repainted",true},{"shared_scale_matches_reopen",commonScale},
            {"changed_pixels_immediately",edit_diff},{"changed_pixels_after_reopening_settings",reopen_diff},
            {"immediate_matches_reopened",differences(immediate,reopened)==0},
            {"guest_started",false},{"platform","offscreen"}};
}
}
