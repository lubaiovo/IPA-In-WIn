// 打开应用之前，这个文件夹和这台电脑需要具备什么。
// 这里的检查都不弹窗口、不联网，也不改动原有的文件。
#pragma once
#include <QDateTime>
#include <QString>
#include <QStringList>
#include <functional>

struct Check {
    enum State { Good, Advice, Blocked, Unknown };
    QString id, name;
    State state = Unknown;
    QString text;   // 一两句话：哪里不对，怎么办
    QString detail; // 具体的数字和名称，只写进复制的结果
    QString stamp;  // 试运行的结论只对当时的它有效，换了就要重新试；多数项目没有
};

// scripts/setup_ios.py 从苹果固件里取出的文件。
struct SystemFiles {
    enum State { Ready, Absent, Incomplete };
    State state = Absent;
    QStringList missing;     // 也包括大小不对的
    bool restorable = false; // 只缺运行器旁边的小文件，而且留有副本，不用重新下载
    bool needsCatalogue = false; // No valid local copy, only the kernel is needed.
    bool recorded = false;   // prepared.json 记着每个文件的大小
    QDateTime prepared;
    qint64 bytes = 0;
    qint64 downloaded = 0; // 固件已经下载了多少
};
SystemFiles inspectSystemFiles(const QString &workspace);

// 和 scripts/setup_ios.py 里的 SIZE、WORKING_SPACE、URL 相同，由 tests/verify_setup_ios.py 核对。
inline constexpr qint64 firmwareBytes = 8134184261;
inline constexpr qint64 preparingBytes = 20LL << 30;
inline constexpr char firmwareAddress[] = "https://updates.cdn-apple.com/2024WinterFCS/fullrestores/052-41172/"
                                          "862B5126-5F46-49BB-9437-28B5BEE781D5/iPhone16,2_17.3.1_21D61_Restore.ipsw";

// 缺少的程序文件，写成工作区里的相对路径。
struct ProgramFiles {
    QStringList core;  // 缺了，什么应用都打不开
    QStringList extra; // 只有少数应用用得到
};
ProgramFiles missingProgramFiles(const QString &workspace);

struct Surroundings {
    QString workspace;
    QString device;  // 应用保存数据的地方
    QString program; // 本程序，它也负责查显卡
};
// 每查完一项就调用一次 found。要用几秒，不能放在界面线程里。
void inspectComputer(const Surroundings &where, const std::function<void(const Check &)> &found,
                     const std::function<bool()> &stopped);

// 显卡驱动可能崩溃或者一直不返回，所以放在单独的进程里。打印一行 JSON。
int probeGraphics();

// 能不能在这个文件夹里放应用的存档。会建一个临时文件，马上删掉。
bool holdsSaves(const QString &folder);
// path 所在磁盘的剩余空间（查不到时是 -1），和这个磁盘平时的叫法。
qint64 freeSpace(const QString &path);
QString driveName(const QString &path);
