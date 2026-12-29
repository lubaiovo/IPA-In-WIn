// 把本项目自带的测试应用打开一次，不弹窗口、不出声、不联网。
// 从运行器、系统文件一直到出画面，只有这样才算真的走通过。
#pragma once
#include <QObject>
#include <QString>
#include <functional>
#include <memory>
#include <optional>

class QProcess;
class QTemporaryDir;

class Trial final : public QObject {
  public:
    struct Result {
        bool passed = false;
        QString text, detail; // detail 只写进复制的结果
        bool decided = true;  // false 表示根本没试成，说明不了电脑有没有问题
    };
    std::function<void()> finished;

    Trial();
    ~Trial() override;
    void start(const QString &workspace);
    void stop();
    bool running() const { return process != nullptr; }
    const std::optional<Result> &result() const { return last; } // stop() 以后为空

  private:
    std::unique_ptr<QProcess> process; // 不挂在窗口下面
    std::unique_ptr<QTemporaryDir> scratch;
    std::optional<Result> last;
    bool late = false;
    void end(std::optional<Result> result);
    Result judge(const QString &base, int code, bool crashed) const;
};
