#pragma once
#include "environment.h"
#include "setup_job.h"
#include "theme.h"
#include "trial.h"
#include <QMainWindow>
#include <QPointer>
#include <QTimer>
#include <QSet>
#include <functional>
#include <memory>
#include <optional>
#include <thread>
#ifdef IPA_STUDIO_LAUNCH_PROBE
#include <utility>
#endif
class Backdrop;
class Button;
class EmptyView;
class Hero;
class JobBar;
struct KeyDraft;
class Link;
class Page;
class QLabel;
class QLineEdit;
class QListWidget;
class QListWidgetItem;
class QStackedWidget;
class Segments;
class Shelf;
class Toast;

// How one page gives way to another. Named after the way that the new one moves, except for the first two: deeper
// into something, and back.
enum class Turn { None, Push, Pop, Left, Right, Up, Down, Fade };

class Studio final : public QMainWindow {
  public:
    explicit Studio(Library library);
    ~Studio() override;
    void load(bool synchronous = false, bool cancelledImport = false);
    void recoverSettings(bool damagedDisplay);
    void lookAtSystemFiles();
    void readSystemFiles();
    void comeForward(); // another start of this program asked for the window
    bool checkInterface(const QString &screenshot);
    void checkDebugPlugins(const QString &fixtures);
#ifdef IPA_STUDIO_LAUNCH_PROBE
    std::function<bool()> batteryFixture;
    void checkInputs();
    void showPreparationSettings() { openPage("interface"); }
    using OwnedLaunchFixture = std::function<QString(QProcess &,const Entry &)>;
    void setOwnedLaunchFixture(OwnedLaunchFixture launch) { ownedLaunchFixture = std::move(launch); }
#endif

  protected:
    void dragEnterEvent(QDragEnterEvent *) override;
    void dragLeaveEvent(QDragLeaveEvent *) override;
    void dropEvent(QDropEvent *) override;
    void closeEvent(QCloseEvent *) override;
    void resizeEvent(QResizeEvent *) override;
    void showEvent(QShowEvent *) override;
    void changeEvent(QEvent *) override;
    void keyPressEvent(QKeyEvent *) override;
    bool eventFilter(QObject *, QEvent *) override;
    bool nativeEvent(const QByteArray &, void *, qintptr *) override;

  private:
#ifdef IPA_STUDIO_LAUNCH_PROBE
    OwnedLaunchFixture ownedLaunchFixture;
#endif
    static constexpr int roomForBars = 640; // a lower window shows only one bar under the pages
    Library lib;
    QVector<Entry> entries;
    QHash<QString, std::shared_ptr<Artwork>> art; // by path
    QJsonObject state;
    QHash<QString, std::shared_ptr<KeyDraft>> keyDrafts;
    bool damagedState = false;
    QString section = "library", selected;
    QString arrived; // the path of the application to select and to scroll to as soon as the shelf has it
    RunningVersions running;
    QList<Preparation> preparations;
    Preparation preparing{};
    QTimer startupDelay, resumeDelay, powerWatch;
    QLabel *preparationStatus;
    QSet<QString> readyBundles;
    QProcess *preparation = nullptr;
    std::shared_ptr<void> preparationLease;
    QTimer lookout; // ticks while an application opens or closes
    QStringList queuedImports;
    struct Installing {
        std::shared_ptr<InstallWatch> watch;
        QStringList names; // empty while only the library is read
    };
    std::optional<Installing> installing;
    QTimer installClock;
    bool compact = false, loading = false, framed = false, importClosePrompt = false;
    bool cleaning = false; // caches, logs or firmware may be renamed while the page is closed
    bool fresh = true; // nothing was read yet
    Backdrop *backdrop;
    QWidget *bar, *veil;
    QStackedWidget *pages;
    QString pageName; // of the page above the library, see openPage
    QPointer<QWidget> detail;  // the part of it that changes, beside the list of the settings
    QPointer<QWidget> curtain; // while one page gives way to another
    QLabel *count;
    QLineEdit *search;
    Shelf *grid;
    Hero *hero;
    EmptyView *empty;
    Button *importButton, *settingsButton;
    Segments *views;
    JobBar *installBar, *setupBar;
    Toast *toast;
    QList<Button *> navigation;

    SetupJob setup;
    Trial trial;
    std::optional<SystemFiles> systemFiles;
    QVector<Check> checks;
    QDateTime checkedAt;
    bool checking = false, checksChanged = false;
    std::function<void()> renewEnvironment; // of the page that is open
    std::jthread checker;                   // last, so that it ends before what it reports to

    // The library.
    void refresh();
    void explainEmpty();
    void layoutGrid();
    void retheme();
    void present(QListWidgetItem *item);
    const Entry *current() const;
    std::shared_ptr<Artwork> artwork(const Entry &entry);
    void chooseSection(const QString &);
    void markFavorite();
    bool persist(); // tells the user when it fails
    // Says it after the current event: the page may be made anew while the dialog is open, and then the control that
    // failed is gone together with its handler.
    void notifyLater(const QString &title, const QString &text);
    void contextMenu(const QPoint &);
    void appMenu(const QPoint &global);

    // Applications: running, installing and removing.
    void launch();
    void revealApp();
    void quitApp();
    void lookAtRunning();
    void importPaths(QStringList);
    void startQueuedImports();
    void beginInstall(const QStringList &names);
    void renewInstall();
    void queuePreparations(const InstallWatch &watch);
    void queueGraphics();
    bool prepareExisting() const { return state.value("prepareExisting").toBool(true); }
    bool onBattery() const;
    void pausePreparation();
    void terminatePreparation();
    void updatePreparationStatus();
    void startPreparation();
    void finishPreparation(const QString &result);
    void stopPreparation(const QString &id = {});
    void confirmUninstall(const Entry &entry);
    static void checkUninstall(const QString &source);
    void debugSettings(const Entry &entry);
    void openSaves(const Entry &entry);
    void openLog(const Entry &entry);
    void openInstallation(const Entry &entry);

    // The pages above the library.
    void settings();
    void openPage(const QString &name);
    void closePage();
    void leavePage();
    void renewPage(Page *page);
    QPixmap picture(QWidget *part) const;
    // `part` is what stands in the place of what `before` shows, already in its final state.
    void turn(Turn how, const QPixmap &before, QWidget *part);
    // Whose settings a page is about: the file, the identifier of the application (empty for all of them), and what
    // the names of its pages begin with.
    struct Scope {
        QString path, id, prefix;
    };
    Page *makePage(const QString &name);
    Page *generalPage();
    Page *appPage();
    Page *networkPage();
    Page *displayPage(const Scope &scope);
    Page *accessPage(const Scope &scope);
    Page *languagePage(const Scope &scope);
    Page *timePage(const Scope &scope);
    Page *locationPage(const Scope &scope);
    Page *photosPage();
    Page *sensePage(const QString &name);
    Page *keyMapPage(const Entry &entry);
    void setInputOption(Page *page, const QString &key, const QJsonValue &value);
    Page *choicePage(const Scope &scope, const QString &what);
    Page *environmentPage();
    Page *storagePage();
    Page *interfacePage();
    Page *aboutPage();
    std::optional<QJsonObject> change(const QString &path, const QJsonObject &values);
    void deviceRows(Page *page, const QString &path);
    Segments *regional(Page *page, const Scope &scope, const QString &name, const QString &key, const QList<QPair<QString, QString>> &choices);
    void flag(Page *page, const Scope &scope, const QString &name, const QString &detail, const QString &key);
    Link *link(Page *page, const QString &name, const QString &value, const QString &target);
    void chooseDevice(const QString &path);

    // What an application needs before it can open.
    void setupEnded();
    void trialEnded();
    void inspectEnvironment();
    void prepareSystemFiles(const QString &firmware);
    void renewSetup();
    QString trialStamp() const;
    QString environmentReport() const;
};
