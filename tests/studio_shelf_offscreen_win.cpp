// The real Studio window/shelf/theme/widgets, with no package/runner backend
// linked. All entries and files are created by this test.
#include "window.h"
#include "shelf.h"
#include "widgets.h"
#include <QtTest>
#include <QAccessible>
#include <QApplication>
#include <QDir>
#include <QEventLoopLocker>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QSaveFile>
#include <QTemporaryDir>
#include <cstdio>
#include <stdexcept>

namespace {
[[noreturn]] void forbidden(const char *name) {
    qFatal("unused backend unexpectedly invoked: %s",name);
}
void need(bool good,const char* name) {
    if(!good) throw std::runtime_error(name);
}
Entry fixture(const QString &slot,const QString &title,const QString &id,const QString &version,Qt::GlobalColor color) {
    Entry entry;
    entry.path="/fixture/"+slot;
    entry.source="/fixture-archive/"+slot+" Source";
    entry.title=title;
    entry.id=id;
    entry.version=version;
    entry.bytes=4096;
    entry.art=QImage(16,16,QImage::Format_RGB32);
    entry.art.fill(color);
    return entry;
}
Button* button(Studio& view,const std::function<bool(const Button&)> &test) {
    for(auto* widget:view.findChildren<QAbstractButton*>())
        if(auto *b=dynamic_cast<Button*>(widget); b && test(*b)) return b;
    throw std::runtime_error("user control not found");
}
void clickTab(Studio& view,const QString& section) {
    QTest::mouseClick(button(view,[&](const Button& b) {return b.property("section")==section;}),Qt::LeftButton);
    QApplication::processEvents();
}
QStringList titles(const Shelf& shelf) {
    QStringList result;
    for(int i=0;i<shelf.count();++i) result<<shelf.item(i)->text();
    return result;
}
QString a11y(Segments* control) {
    auto *iface=QAccessible::queryAccessibleInterface(control);
    need(iface && iface->text(QAccessible::Name)==QStringLiteral("显示方式"),"view mode missing accessible name");
    return iface->text(QAccessible::Description);
}
struct Ui {
    Shelf* shelf=nullptr;
    Segments* modes=nullptr;
    QLineEdit* search=nullptr;
    explicit Ui(Studio& view) {
        for(auto* w:view.findChildren<QWidget*>()) {
            if(auto *s=dynamic_cast<Shelf*>(w)) shelf=s;
            if(auto *s=dynamic_cast<Segments*>(w); s && s->accessibleName()==QStringLiteral("显示方式")) modes=s;
        }
        search=view.findChild<QLineEdit*>("search");
        if(!shelf || !modes || !search) {
            for (auto *w:view.findChildren<QWidget*>())
                if(dynamic_cast<Segments*>(w) || dynamic_cast<QLineEdit*>(w) || dynamic_cast<QListWidget*>(w))
                    std::fprintf(stderr,"widget class=%s object=%s access_utf8_hex=%s\n",
                                 w->metaObject()->className(),w->objectName().toUtf8().constData(),
                                 w->accessibleName().toUtf8().toHex().constData());
            std::fprintf(stderr,"fixture controls shelf=%d modes=%d search=%d\n",int(bool(shelf)),int(bool(modes)),int(bool(search)));
        }
        need(shelf&&modes&&search,"expected shelf, search and view controls");
    }
};
}

// Only the state and a deterministic in-memory list are modeled. All other
// backend paths hard-stop (no package parser, runner, guest or settings linked).
QString Library::statePath() const {return workspace+"/shelf-state.json";}
QString Library::settingsPath() const {return workspace+"/absent-settings.json";}
QString Library::displayPath(const QString&) const {return settingsPath();}
QString Library::devicePath(const QJsonObject&) const { forbidden("device path"); }
QVector<Entry> Library::scan(InstallWatch*) const {
    return {fixture("Tools Café","Orchid","example.tools","1",Qt::red),
            fixture("Media Port","Saffron","example.media","2",Qt::green),
            fixture("Tools Beta","Garden","example.tools","3",Qt::blue)};
}
QStringList Library::importFiles(const QStringList&,InstallWatch*) const {forbidden("import");}
void Library::uninstall(const Entry&,const QJsonObject&,bool) const {forbidden("uninstall");}
QString Library::removalRecord(const QString&) const {forbidden("removal record");}
QJsonObject Library::settled(QJsonObject state) const {return state;}
bool Library::installedBeside(const QString&,const QString&) const {forbidden("other versions");}
QStringList Library::savesElsewhere(const QString&,const QJsonObject&) const {forbidden("other saves");}
QString Library::savesPath(const QString&,const QJsonObject&) const {forbidden("saves");}
QString Library::lastLog(const QString&) const {forbidden("last log");}
Entry inspectPackage(const QString&,bool) {forbidden("package");}
QStringList Library::nativeArguments(const Entry&,const QJsonObject&,const QString&) const {forbidden("native arguments");}
bool Library::graphicsWanted() const {return false;}
std::shared_ptr<void> Library::prepareGraphics(QProcess&) const {forbidden("graphics");}
void Library::graphicsEnded(bool) const {forbidden("graphics");}
QJsonObject readRecord(const QString&) {forbidden("records");}
QJsonObject readObject(const QString& path) {
    QFile f(path);
    if(!f.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}
void saveObject(const QString& path,const QJsonObject& document) {
    QSaveFile f(path);
    const QByteArray bytes=QJsonDocument(document).toJson();
    need(f.open(QIODevice::WriteOnly) && f.write(bytes)==bytes.size() && f.commit(),"fixture state write");
}
QString formatSize(qint64 bytes) {return QString::number(bytes)+" B";}
RunningVersion snapshotRunningVersion(const Entry&) {forbidden("running version");}
QString RunningVersion::label(bool) const {forbidden("running version label");}
void Studio::launch() {forbidden("launch");}
void Studio::revealApp() {forbidden("reveal");}
void Studio::quitApp() {forbidden("quit");}
void Studio::lookAtRunning() {forbidden("running applications");}
void Studio::settings() {forbidden("settings page");}
void Studio::openPage(const QString&) {forbidden("page");}
void Studio::closePage() {} // no page is open
void Studio::leavePage() {forbidden("page");}
void Studio::lookAtSystemFiles() {forbidden("system files");}
void Studio::renewSetup() {} // the system files are not known
void Studio::setupEnded() {forbidden("setup");}
void Studio::trialEnded() {forbidden("trial");}
SetupJob::SetupJob()=default;
SetupJob::~SetupJob()=default;
void SetupJob::stop() {forbidden("setup stop");}
Trial::Trial()=default;
Trial::~Trial()=default;
void Trial::stop() {} // closing the window ends a trial, there is none
void Studio::debugSettings(const Entry&) {forbidden("debug page");}
void Studio::checkUninstall(const QString&) {forbidden("uninstall check");}

int main(int argc,char** argv) {
    try {
        need(argc==2 && qgetenv("QT_QPA_PLATFORM")=="offscreen","force isolated Qt offscreen platform");
        QApplication app(argc,argv);
        app.setQuitOnLastWindowClosed(false);
        need(QGuiApplication::platformName()=="offscreen","offscreen platform selected");
        const QString root=app.arguments().at(1);
        need(QDir(root).exists() && QDir(root).isEmpty(),"empty test state directory");
        Library lib{root};
        saveObject(lib.statePath(),{{"listView",true},{"recent",QJsonArray{"example.media","example.tools"}}});
        QString initial, reopened, initialGrid;
        {
            Studio window(lib);
            window.load(true);
            window.show();
            QApplication::processEvents();
            const Ui ui(window);
            need(titles(*ui.shelf)==QStringList{"Orchid","Saffron","Garden"},"library keeps scan order");
            need(ui.modes->value()=="list" && ui.shelf->gridSize().height()==62,
                 "saved list mode loaded into actual shelf");
            initial=a11y(ui.modes);

            clickTab(window,"recent");
            need(titles(*ui.shelf)==QStringList{"Saffron","Orchid","Garden"},
                 "recent uses saved order and stable order among versions");
            clickTab(window,"library");
            QTest::mouseClick(ui.shelf->viewport(),Qt::LeftButton,Qt::NoModifier,
                              ui.shelf->visualItemRect(ui.shelf->item(2)).center());
            need(ui.shelf->currentItem()->text()=="Garden","user can select the third library item");
            ui.search->setFocus();
            QTest::keyClicks(ui.search,"example.tools");
            need(titles(*ui.shelf)==QStringList{"Orchid","Garden"} && ui.shelf->currentItem()->text()=="Garden",
                 "filter keeps a visible selection");
            ui.search->setText(QStringLiteral("CAFE\u0301 example.tools"));
            need(titles(*ui.shelf)==QStringList{"Orchid"},"query matches normalized folder and id across fields");
            QTest::keyClick(ui.search,Qt::Key_Escape);
            need(ui.search->text().isEmpty() && ui.shelf->count()==3,"Escape clears active user search");
            QTest::keyClicks(ui.search,"test no matches");
            need(!ui.shelf->isVisible() && ui.shelf->count()==0,"empty search hides stale shelf");
            QTest::keyClick(ui.search,Qt::Key_Escape);

            QTest::mouseClick(button(window,[](const Button& b) {
                return b.accessibleName()==QStringLiteral("收藏应用");
            }),Qt::LeftButton);
            clickTab(window,"favorites");
            need(titles(*ui.shelf)==QStringList{"Orchid","Garden"},"favorite is shared by versions of one id");

            ui.modes->setFocus(Qt::TabFocusReason);
            QTest::keyClick(ui.modes,Qt::Key_Left);
            QApplication::processEvents();
            need(ui.modes->value()=="grid" && ui.shelf->gridSize().height()==162 &&
                 a11y(ui.modes)==QStringLiteral("网格") && !readObject(lib.statePath()).value("listView").toBool(),
                 "arrow switches to grid, updates accessibility and writes state");
            need(window.close(),"independent window closes");
        }
        {
            Studio window(lib);
            window.load(true);
            window.show();
            QApplication::processEvents();
            const Ui ui(window);
            need(ui.modes->value()=="grid" && ui.shelf->gridSize().height()==162,"grid selection survives reopen");
            initialGrid=a11y(ui.modes);
            clickTab(window,"favorites");
            need(titles(*ui.shelf)==QStringList{"Orchid","Garden"},"favorites survive reopening");
            QTest::mouseClick(button(window,[](const Button& b) {
                return b.accessibleName()==QStringLiteral("取消收藏");
            }),Qt::LeftButton);
            need(!ui.shelf->isVisible() && ui.shelf->count()==0 &&
                 readObject(lib.statePath()).value("favorites").toArray().isEmpty(),"unfavorite refreshes and persists");
            clickTab(window,"library");
            ui.modes->setFocus(Qt::TabFocusReason);
            QTest::keyClick(ui.modes,Qt::Key_Right);
            QApplication::processEvents();
            need(ui.modes->value()=="list" && a11y(ui.modes)==QStringLiteral("列表") &&
                 readObject(lib.statePath()).value("listView").toBool(),"arrow switches back to list");
            need(window.close(),"second window closes");
        }
        {
            Studio window(lib);
            window.load(true);
            window.show();
            QApplication::processEvents();
            const Ui ui(window);
            reopened=a11y(ui.modes);
            need(ui.modes->value()=="list" && ui.shelf->gridSize().height()==62 &&
                 ui.shelf->count()==3,"list survives second reopen with all entries");
        }
        const bool accessible=initial==QStringLiteral("列表") && initialGrid==QStringLiteral("网格") &&
                              reopened==QStringLiteral("列表");
        std::printf("studio-shelf-offscreen: windows=3 search=4 sorting=2 favorite=3 mode_interactive=2 mode_persistence=2 initial_list=%d reopened_grid=%d reopened_list=%d backend=0\n",
                   int(initial==QStringLiteral("列表")),int(initialGrid==QStringLiteral("网格")),int(reopened==QStringLiteral("列表")));
        return accessible?0:3;
    } catch(const std::exception& e) {
        std::fprintf(stderr,"studio-shelf-offscreen: %s\n",e.what());
        return 1;
    }
}
