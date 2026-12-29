// 运行 scripts/setup_ios.py，由它从苹果官网取得并准备系统文件。
// 下载、核对和清理都在脚本里，这个类只负责启动它、听它说话、叫它停下。
#pragma once
#include <QElapsedTimer>
#include <QList>
#include <QObject>
#include <QString>
#include <functional>
#include <memory>
#include <optional>

class QEventLoopLocker;
class QProcess;

class SetupJob final : public QObject {
  public:
    struct Progress {
        int step = 0, steps = 0;
        QString text, note;
        qint64 done = 0, total = 0; // 只算当前这一步；总量是 0 表示还不知道
        double speed = 0;           // 每秒字节数，0 表示还算不出来
    };
    struct Result {
        enum Kind { Done, Stopped, Failed } kind = Failed;
        QString code, text, detail;
    };
    std::function<void()> changed;  // 进度变了
    std::function<void()> finished; // 已经有 result()

    SetupJob();
    ~SetupJob() override;
    // Only Replace allows a full rebuild of an incomplete installation.
    enum class Mode { Prepare, Replace, RestoreLocal, RepairCatalogue };
    void start(const QString &workspace, const QString &firmware, Mode mode);
    void stop();
    bool running() const { return process != nullptr; }
    bool stopping() const { return asked; }
    bool ownFirmware() const { return own; } // 这一次或上一次用的是用户自己的固件，没有下载
    const Progress &progress() const { return now; }
    const std::optional<Result> &result() const { return last; }
    void forget() { last.reset(); }

  private:
    std::unique_ptr<QProcess> process; // 不挂在窗口下面
    std::unique_ptr<QEventLoopLocker> keepAlive;
    std::optional<Result> last;
    Progress now;
    QString log;
    bool asked = false, own = false;
    QElapsedTimer clock;
    QList<std::pair<qint64, qint64>> samples; // 最近几秒的毫秒数和字节数
    void read();
    void hear(const QByteArray &line);
    void end(const Result &fallback);
};

// “剩余约 3 分钟”，算不出来时为空。
QString remainingTime(qint64 bytes, double speed);
