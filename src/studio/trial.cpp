#include "trial.h"
#include "library.h"
#include "run_feedback.h"
#include <QDir>
#include <QFileInfo>
#include <QImage>
#include <QJsonDocument>
#include <QProcess>
#include <QPointer>
#include <QTemporaryDir>
#include <QTimer>
#include <QUuid>
#include <windows.h>

namespace {
constexpr int patience = 120000; // 第一次运行要翻译一大部分系统代码
constexpr auto identifier = "dev.ipaworkbench.native.nativesceneapp";

// samples/native/scene_app.m 先把窗口涂成红色，再涂成绿色。
bool showsItsColor(const QImage &picture) {
    const QImage sample = picture.scaled(32, 32).convertToFormat(QImage::Format_RGB32);
    int right = 0;
    for (int y = 0; y < sample.height(); ++y)
        for (int x = 0; x < sample.width(); ++x) {
            const QRgb c = sample.pixel(x, y);
            right += qBlue(c) < 80 && ((qRed(c) > 180 && qGreen(c) < 80) || (qGreen(c) > 180 && qRed(c) < 80));
        }
    return right > 32 * 32 / 2;
}
} // namespace

Trial::Trial() = default;
Trial::~Trial() {
    if (process)
        process->disconnect(this);
}

void Trial::start(const QString &workspace) {
    if (running())
        return;
    last.reset();
    late = false;
    const QString build = workspace + "/.build", logs = workspace + "/app/logs";
    QString base = logs + "/trial";
    QString app = build + "/native-guest/NativeSceneApp.app"; // 发布包里的位置
    if (!QFileInfo::exists(app + "/NativeSceneApp"))
        app = build + "/native-tests/signed/NativeSceneApp.app";
    process = std::make_unique<QProcess>();
    scratch = std::make_unique<QTemporaryDir>();
    if (!scratch->isValid())
        return end(Result{false, "没有可以写入的临时文件夹，试运行没有开始。请检查磁盘空间和临时文件夹权限后再试。", scratch->errorString(), false});
    const QString display = scratch->filePath("display.json");
    if (!QFileInfo::exists(app + "/NativeSceneApp"))
        return end(Result{false, "自带的测试应用不见了，没有查出来。" + unpackAgain, "没有 NativeSceneApp.app", false});
    if (!QDir().mkpath(logs))
        return end(Result{false, "无法创建试运行日志目录。请检查文件夹权限和磁盘空间后再试。", logs, false});
    for (const auto &suffix : {".json", ".out", ".log"})
        if (QFileInfo::exists(base + suffix) && !QFile::remove(base + suffix)) {
            // A just-cancelled child may still hold the previous log handles.
            base += "-" + QUuid::createUuid().toString(QUuid::Id128);
            break;
        }
    try {
        saveObject(display, {{"profile", "iphone13"}});
    } catch (const std::exception &e) {
        return end(Result{false, "没有可以写入的临时文件夹，试运行没有开始。请检查磁盘空间和临时文件夹权限后再试。", QString::fromUtf8(e.what()), false});
    }
    process->setProgram(build + "/native/Release/ipa-runner.exe");
    process->setWorkingDirectory(workspace);
    process->setArguments({build + "/native-guest/SceneHost.app", "--client-app", app,
                           "--dyld-cache", build + "/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e", "--dyld-start",
                           "--launchd-service", "com.apple.frontboard.systemappservices",
                           "--shim", build + "/native-guest/IPAShim.dylib", "--hidden-window", "--mute-audio", "--fast-faults",
                           "--device-state", scratch->filePath("device"), "--display-settings", display,
                           "--host-cache", build + "/host-cache", "--report", base + ".json",
                           "--capture-frame", scratch->filePath("frame.bmp"), "--capture-frame-count", "4",
                           "--exec-timeout-ms", QString::number(patience), "--", identifier});
    process->setStandardInputFile(QProcess::nullDevice());
    process->setStandardOutputFile(base + ".out");
    process->setStandardErrorFile(base + ".log");
    process->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *a) { a->flags |= CREATE_NO_WINDOW; });
    connect(process.get(), &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            end(Result{false, "运行程序打不开，可能被安全软件拦住了。请在安全软件里允许 IPA Studio 文件夹里的程序。", process->errorString()});
    });
    connect(process.get(), &QProcess::finished, this, [this, base](int code, QProcess::ExitStatus status) {
        end(judge(base, code, status == QProcess::CrashExit));
    });
    QTimer::singleShot(patience + 30000, this, [this, child = QPointer<QProcess>(process.get())] {
        if (child && child.data() == process.get()) {
            late = true;
            child->kill();
        }
    });
    process->start();
}

Trial::Result Trial::judge(const QString &base, int code, bool crashed) const {
    if (code || crashed || late) {
        const auto failure = describeExit(base, code, crashed);
        const QString detail = failure.reason + "\n" + failure.detail.trimmed();
        if (late || code == 124) // 运行器自己到时退出（native/src/main.cpp）
            return {false, "测试应用在两分钟内没有打开。电脑正忙的话，可以稍后再试一次。", detail};
        return {false,
                "测试应用没有打开。" + (failure.known ? failure.summary
                                                      : "原因还不清楚。可以再试一次，还是不行的话，点上面的“复制检查结果”，"
                                                        "发给开发者，地址在“先看这里.txt”里。"),
                detail};
    }
    QFile file(base + ".json");
    const auto client = file.open(QIODevice::ReadOnly)
                            ? QJsonDocument::fromJson(file.readAll()).object().value("client").toObject()
                            : QJsonObject{};
    const double seconds = client.value("first_present_after_start_us").toDouble() / 1e6;
    bool colored = false;
    for (const auto &picture : QDir(scratch->path()).entryInfoList({"frame*.bmp"}, QDir::Files))
        colored |= showsItsColor(QImage(picture.absoluteFilePath()));
    if (client.value("presented_frames").toInt() < 1 || seconds <= 0)
        return {false, "测试应用打开了，但是没有画面。请先更新显卡驱动，再试一次。", "没有呈现任何一帧"};
    if (!colored)
        return {false, "测试应用打开了，但是画面不对。请先更新显卡驱动，再试一次。", "画面颜色和预期不同"};
    return {true, QString("测试应用正常打开，%1 秒出现画面。").arg(seconds, 0, 'f', 1), {}};
}

void Trial::stop() {
    if (!running())
        return;
    process->disconnect(this);
    process->kill();
    end({});
}

void Trial::end(std::optional<Result> result) {
    last = std::move(result);
    process->disconnect(this);
    // 现在可能正在它的信号里；测试应用的临时存档要等它放开以后再删。
    auto *gone = process.release();
    connect(gone, &QObject::destroyed, [folder = std::shared_ptr<QTemporaryDir>(std::move(scratch))] {});
    gone->deleteLater();
    if (finished)
        finished();
}
