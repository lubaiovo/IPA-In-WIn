#include "setup_job.h"
#include "library.h"
#include <QDir>
#include <QEventLoopLocker>
#include <QFileInfo>
#include <QJsonDocument>
#include <QProcess>
#include <QTimer>
#include <cmath>
#include <windows.h>

SetupJob::SetupJob() = default;
SetupJob::~SetupJob() {
    if (process)
        process->disconnect(this); // 析构会结束脚本，不必再报告
}

void SetupJob::start(const QString &workspace, const QString &firmware, Mode mode) {
    if (running())
        return;
    last.reset();
    now = {};
    now.text = "正在开始";
    asked = false;
    own = !firmware.isEmpty();
    samples.clear();
    clock.start();
    // 发布包的 Python 在运行器旁边，开发目录用虚拟环境里的。
    QString python = workspace + "/.build/native/Release/python/python.exe";
    if (!QFileInfo::exists(python))
        python = workspace + "/.venv/Scripts/python.exe";
    process = std::make_unique<QProcess>();
    keepAlive = std::make_unique<QEventLoopLocker>(); // 窗口关掉以后，脚本还要清理解到一半的文件
    QStringList arguments{"-E", "-s", "-B", workspace + "/scripts/setup_ios.py", "--json", "--cancel-on-stdin-eof"};
    if (mode == Mode::RepairCatalogue)
        arguments << "--repair-catalogue";
    else if (mode == Mode::RestoreLocal)
        arguments << "--restore-local";
    else if (mode == Mode::Replace)
        arguments << "--replace-incomplete";
    if (!firmware.isEmpty())
        arguments << QDir::toNativeSeparators(firmware);
    process->setProgram(python);
    process->setArguments(arguments);
    process->setWorkingDirectory(workspace);
    const QString logs = workspace + "/app/logs";
    QDir().mkpath(logs);
    log = logs + "/setup.log";
    process->setStandardErrorFile(log);
    process->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *a) { a->flags |= CREATE_NO_WINDOW; });
    connect(process.get(), &QProcess::readyReadStandardOutput, this, [this] { read(); });
    connect(process.get(), &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            end({Result::Failed, "TOOL_MISSING", "准备程序打不开，可能被安全软件拦住或删掉了。请在安全软件里允许 IPA Studio 文件夹里的程序。还是不行的话，" + unpackAgain,
                 process->program() + "：" + process->errorString()});
    });
    connect(process.get(), &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        read();
        // A final "done" line still requires the successful return of setup_ios.py.
        if (last && last->kind == Result::Done && (code || status != QProcess::NormalExit))
            last.reset();
        QFile errors(log);
        QString tail;
        if (errors.open(QIODevice::ReadOnly)) {
            errors.seek(std::max<qint64>(0, errors.size() - 4000));
            tail = QString::fromLocal8Bit(errors.readAll()).trimmed();
        }
        // 脚本没有说出最后一句话，就不算做完，不管退出码是什么。
        end(asked ? Result{Result::Stopped, {}, "已停止，但临时文件没有清理完。下次准备时会先清掉它们。", {}}
                  : Result{Result::Failed, "INTERNAL", "准备中途意外停下了，原因还不清楚。已下载的部分会保留，请再试一次。",
                           "退出码 0x" + QString::number(quint32(code), 16).toUpper() + "\n" + tail});
    });
    process->start();
    if (changed)
        changed();
}

void SetupJob::stop() {
    if (!running() || asked)
        return;
    asked = true;
    now.note.clear();
    process->closeWriteChannel(); // 脚本看到标准输入关闭，就停下来并清理
    QTimer::singleShot(30000, process.get(), [child = process.get()] { child->kill(); });
    if (changed)
        changed();
}

void SetupJob::read() {
    while (process->canReadLine())
        hear(process->readLine());
}

void SetupJob::hear(const QByteArray &line) {
    const auto message = QJsonDocument::fromJson(line).object();
    const QString event = message.value("event").toString(), text = message.value("text").toString();
    if (event == "done" || event == "cancelled" || event == "error") {
        last = {event == "done" ? Result::Done : event == "cancelled" ? Result::Stopped : Result::Failed,
                message.value("code").toString(), text, message.value("detail").toString()};
        return; // 等进程退出、文件都关上以后再报告
    }
    if (event == "step") {
        now = {message.value("step").toInt(), message.value("steps").toInt(), text, {}, 0, 0, 0};
        samples.clear();
    } else if (event == "note")
        now.note = text;
    else if (event != "progress")
        return;
    if (event != "note") {
        const qint64 done = message.value("done").toInteger();
        if (done > now.done)
            now.note.clear();
        now.done = done;
        now.total = message.value("total").toInteger();
        const qint64 at = clock.elapsed();
        samples.append({at, done});
        while (samples.size() > 2 && at - samples.first().first > 8000)
            samples.removeFirst();
        const qint64 spent = at - samples.first().first;
        now.speed = spent >= 1000 ? (done - samples.first().second) * 1000. / spent : 0;
    }
    if (changed)
        changed();
}

void SetupJob::end(const Result &fallback) {
    if (!last)
        last = fallback;
    process->disconnect(this);
    process.release()->deleteLater(); // 现在可能正在它的信号里
    asked = false;
    const auto alive = std::move(keepAlive);
    if (finished)
        finished();
}

QString remainingTime(qint64 bytes, double speed) {
    if (speed <= 0 || bytes < 0)
        return {};
    const double seconds = bytes / speed;
    if (seconds < 60)
        return "剩余不到 1 分钟";
    const int minutes = int(std::ceil(seconds / 60));
    return minutes < 90 ? QString("剩余约 %1 分钟").arg(minutes) : QString("剩余约 %1 小时").arg(minutes / 60., 0, 'f', 1);
}
