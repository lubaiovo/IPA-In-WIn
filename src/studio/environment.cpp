#include "environment.h"
#include "library.h"
#include "host_path.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QStorageInfo>
#include <QUuid>
#include <QtEndian>
#include <cstdio>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <intrin.h>
#include <windows.h>
#include <winioctl.h>
#include <wrl/client.h>

namespace {
constexpr double GiB = 1 << 30;

QString systemFolder(const QString &workspace) { return workspace + "/.build/dyld-cache/iPhone16,2-21D61"; }
QString runnerFolder(const QString &workspace) { return workspace + "/.build/native/Release"; }
bool isFile(const QString &path) { return QFileInfo(path).isFile(); }

bool validCatalogue(const QFileInfo &info) {
    QFile file(info.filePath());
    return info.isFile() && info.size() == 73245 && file.open(QIODevice::ReadOnly) &&
           QCryptographicHash::hash(file.read(73246), QCryptographicHash::Sha256).toHex() ==
               "8539321ef2d8148170a1bc0e46b22c0795dd93b9095a267a735d752b3e38bb32";
}

Check checked(const char *id, const char *name) { return {id, name, Check::Unknown, "没有查出来。", {}, {}}; }
void decide(Check &check, Check::State state, const QString &text) {
    check.state = state;
    check.text = text;
}

// 共享缓存自己记着有哪些分片：dyld_cache_format.h 在 0x188 放着分片表的位置和条数，
// 每条 56 字节，后 32 字节是文件名后缀。
QStringList sharedCacheParts(const QString &main) {
    QFile file(main);
    if (!file.open(QIODevice::ReadOnly) || !file.seek(0x188))
        return {};
    const QByteArray head = file.read(8);
    if (head.size() != 8)
        return {};
    const auto offset = qFromLittleEndian<quint32>(head.constData()), count = qFromLittleEndian<quint32>(head.constData() + 4);
    if (count > 1000 || !file.seek(offset))
        return {};
    const QByteArray table = file.read(56 * qint64(count));
    QStringList suffixes;
    for (qsizetype at = 0; at + 56 <= table.size(); at += 56)
        suffixes << QString::fromLatin1(table.constData() + at + 24, qstrnlen(table.constData() + at + 24, 32));
    return suffixes;
}

struct Child {
    bool started = false, inTime = false;
    quint32 code = 0;
    QByteArray output;
    QString error;
};
Child run(const QString &program, const QStringList &arguments, int milliseconds, const std::function<bool()> &stopped) {
    Child result;
    QProcess process;
    process.setStandardInputFile(QProcess::nullDevice());
    process.setStandardErrorFile(QProcess::nullDevice());
    process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *a) { a->flags |= CREATE_NO_WINDOW; });
    process.start(program, arguments);
    result.started = process.waitForStarted(10000);
    result.error = process.errorString();
    if (!result.started)
        return result;
    QElapsedTimer clock;
    clock.start();
    while (!process.waitForFinished(50) && process.state() != QProcess::NotRunning)
        if (stopped() || clock.elapsed() > milliseconds) {
            process.kill();
            process.waitForFinished(2000);
            return result;
        }
    result.inTime = true;
    result.code = quint32(process.exitCode());
    result.output = process.readAllStandardOutput();
    return result;
}

Check systemCheck(const Surroundings &where) {
    auto check = checked("system", "系统文件");
    const auto files = inspectSystemFiles(where.workspace);
    if (files.state == SystemFiles::Absent)
        decide(check, Check::Blocked, "还没有准备系统文件。应用要靠它们才能打开，请按页面提示准备。");
    else if (files.needsCatalogue)
        decide(check, Check::Blocked, "内核查询表缺少或损坏。请在“环境检查”中点“补齐查询表”，不用重新下载完整固件。");
    else if (files.restorable)
        decide(check, Check::Blocked, "有小文件缺少或损坏。请在“环境检查”中点“补回来”，不用联网。");
    else if (files.state == SystemFiles::Incomplete)
        decide(check, Check::Blocked, QString("不完整，有 %1 个文件缺少或损坏，需要重新准备。").arg(files.missing.size()));
    else if (files.recorded)
        decide(check, Check::Good, files.prepared.date().toString("齐全，yyyy年M月d日准备。"));
    else
        decide(check, Check::Good, "文件都在。这一套没有准备记录，所以没有核对大小。");
    check.detail = QString("%1 字节，缺少：%2").arg(files.bytes).arg(files.missing.isEmpty() ? "无" : files.missing.join("、"));
    return check;
}

Check programCheck(const Surroundings &where, const std::function<bool()> &stopped) {
    auto check = checked("program", "程序文件");
    const auto missing = missingProgramFiles(where.workspace);
    const auto named = [](const QStringList &files) {
        const QString first = QFileInfo(files.first()).fileName();
        return files.size() == 1 ? "缺少 " + first : QString("缺少 %1 等 %2 个文件").arg(first).arg(files.size());
    };
    if (!missing.core.isEmpty()) {
        decide(check, Check::Blocked, named(missing.core) + "，可能被安全软件删掉了。" + unpackAgain);
        check.detail = "缺少：" + (missing.core + missing.extra).join("、");
        return check;
    }
    // 运行器在启动时就要装入 Windows 的媒体组件，精简版系统可能没有。
    if (!isFile(QString::fromWCharArray(_wgetenv(L"SystemRoot")) + "/System32/mfplat.dll")) {
        decide(check, Check::Blocked, "Windows 缺少媒体功能。请在 Windows 设置的“可选功能”里添加“媒体功能包”，再重启电脑。");
        check.detail = "没有 System32/mfplat.dll";
        return check;
    }
    // 不带参数时，运行器打印用法并返回 2（native/src/main.cpp）。走到这一步，说明 Windows 备齐了
    // 它要的动态库，也没有别的东西拦着它。
    const auto child = run(runnerFolder(where.workspace) + "/ipa-runner.exe", {}, 15000, stopped);
    check.detail = !child.started  ? "没有启动：" + child.error
                   : !child.inTime ? QString("没有及时结束")
                                   : "退出码 0x" + QString::number(child.code, 16).toUpper();
    if (!child.started)
        decide(check, Check::Blocked, "运行程序打不开，可能被安全软件拦住了。请在安全软件里允许 IPA Studio 文件夹里的程序。");
    else if (!child.inTime)
        check.text = "运行程序没有及时回应，没有查出来。可以用“试运行”确认。";
    else if (child.code == 2 && missing.extra.isEmpty())
        decide(check, Check::Good, "齐全，运行程序能够启动。");
    else if (child.code == 2) {
        decide(check, Check::Advice, named(missing.extra) + "。多数应用还能打开，少数会画面不对或打不开。" + unpackAgain);
        check.detail += "，缺少：" + missing.extra.join("、");
    } else if (child.code == 0xC0000135) // STATUS_DLL_NOT_FOUND
        decide(check, Check::Blocked, "缺少运行需要的组件。" + unpackAgain + "还是不行的话，请更新 Windows。");
    else
        decide(check, Check::Blocked, "运行程序一启动就出错。" + unpackAgain);
    return check;
}

Check windowsCheck() {
    auto check = checked("windows", "Windows");
    RTL_OSVERSIONINFOW version{sizeof version};
    const auto query = reinterpret_cast<LONG(WINAPI *)(RTL_OSVERSIONINFOW *)>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
    USHORT process = 0, machine = 0;
    if (!query || query(&version) || !IsWow64Process2(GetCurrentProcess(), &process, &machine))
        return check;
    const auto build = version.dwBuildNumber;
    const QString name = build >= 22000 ? "Windows 11" : "Windows 10";
    check.detail = QString("内部版本 %1，处理器类型 0x%2").arg(build).arg(machine, 0, 16);
    if (build < 17134) // 没有 VirtualAlloc2，应用的内存建不起来（native/src/guest_memory.cpp）
        decide(check, Check::Blocked, "版本太旧，打不开应用。请更新到 Windows 10 2004 或更新的版本。");
    else if (build < 19041)
        decide(check, Check::Advice, "版本比较旧，我们没有测试过，可能打不开应用。建议更新。");
    else if (machine == IMAGE_FILE_MACHINE_ARM64)
        decide(check, Check::Advice, "这台电脑用的是 ARM 处理器，我们没有测试过，可能打不开或者很慢。可以先点“试运行”确认。");
    else
        decide(check, Check::Good, name + "，可以用。");
    return check;
}

Check processorCheck() {
    auto check = checked("processor", "处理器");
    int leaf[4], basic[4], extended[4]{}, name[12]{};
    __cpuid(leaf, 0);
    const int highest = leaf[0];
    __cpuid(basic, 1);
    if (highest >= 7)
        __cpuidex(extended, 7, 0);
    __cpuid(leaf, int(0x80000000));
    if (unsigned(leaf[0]) >= 0x80000004u)
        for (int i = 0; i < 3; ++i)
            __cpuid(name + 4 * i, int(0x80000002) + i);
    const QString brand = QString::fromLatin1(reinterpret_cast<const char *>(name), qstrnlen(reinterpret_cast<const char *>(name), sizeof name)).simplified();
    const auto bit = [](int word, int index) { return word >> index & 1; };
    const bool needed = bit(basic[2], 19) && bit(basic[2], 20) && bit(basic[2], 23); // SSE4.1, SSE4.2, POPCNT
    const bool saved = bit(basic[2], 27) && bit(basic[2], 28) && (_xgetbv(0) & 6) == 6; // Windows keeps the wide registers
    const bool fast = saved && bit(basic[2], 12) && bit(basic[2], 29) && bit(extended[1], 5) && bit(extended[1], 8); // FMA, F16C, AVX2, BMI2
    check.detail = QString("%1，必需指令 %2，加速指令 %3").arg(brand, needed ? "有" : "缺", fast ? "有" : "缺");
    if (!needed)
        decide(check, Check::Blocked, "处理器太旧，不能运行。如果这是虚拟机，请在虚拟机设置里开放全部处理器功能；否则请换一台较新的电脑。");
    else if (!fast)
        decide(check, Check::Advice, "可以用，但是比较旧，大型应用会慢一些。");
    else
        decide(check, Check::Good, brand.isEmpty() ? "可以用。" : brand + "，可以用。");
    return check;
}

Check memoryCheck() {
    auto check = checked("memory", "内存");
    MEMORYSTATUSEX memory{sizeof memory};
    if (!GlobalMemoryStatusEx(&memory))
        return check;
    const double installed = memory.ullTotalPhys / GiB, usable = memory.ullAvailPageFile / GiB;
    check.detail = QString("共 %1 GB，还能用 %2 GB").arg(installed, 0, 'f', 1).arg(usable, 0, 'f', 1);
    if (usable < 2.5)
        decide(check, Check::Advice, QString("现在只剩 %1 GB 可以用，应用可能打不开。请关掉不用的程序，再重新检查。").arg(usable, 0, 'f', 1));
    else if (installed < 15)
        decide(check, Check::Advice, QString("共 %1 GB。小应用可以用，大型游戏可能打不开，建议 16 GB 以上。").arg(qRound(installed)));
    else if (usable < 11)
        decide(check, Check::Advice, QString("现在还能用 %1 GB。大型游戏可能要 10 GB 以上，打不开时请先关掉别的程序。").arg(int(usable)));
    else
        decide(check, Check::Good, QString("共 %1 GB，够用。").arg(qRound(installed)));
    return check;
}

// 最近的一层已经存在的文件夹。目录联接可能通向另一个磁盘，所以先解析到真实位置。
QString realFolder(const QString &path) { return realPath(nearestFolder(path)); }

// 建一个临时文件写一个字节，关闭时由 Windows 删除。应用的数据文件是稀疏文件，存档目录要连这一步也试。
DWORD tryWriting(const QString &folder, bool sparse) {
    const QString place = realFolder(folder);
    if (place.isEmpty()) // 整个磁盘都不在。接着写会写到当前磁盘的根目录去
        return ERROR_PATH_NOT_FOUND;
    const QString name = place + "/.ipastudio-" + QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto wide = ipa::host_tree_root(name.toStdWString());
    const HANDLE file = CreateFileW(wide.c_str(), GENERIC_WRITE | DELETE, 0, nullptr,
                                    CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return GetLastError();
    DWORD done = 0;
    DWORD error = WriteFile(file, "0", 1, &done, nullptr) ? 0 : GetLastError();
    if (!error && sparse && !DeviceIoControl(file, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &done, nullptr))
        error = ERROR_INVALID_FUNCTION;
    CloseHandle(file);
    return error;
}
Check diskCheck(const Surroundings &where) {
    auto check = checked("disk", "磁盘");
    const DWORD own = tryWriting(where.workspace + "/app", false), work = tryWriting(where.workspace + "/.build", false);
    const DWORD saves = tryWriting(where.device, true);
    const qint64 room = freeSpace(where.workspace), saveRoom = freeSpace(where.device);
    check.detail = QString("%1还剩 %2 字节，存档在 %3，还剩 %4 字节，写入结果 %5、%6、%7，格式 %8")
                       .arg(driveName(where.workspace)).arg(room).arg(driveName(where.device)).arg(saveRoom).arg(own).arg(work).arg(saves)
                       .arg(QString::fromLatin1(QStorageInfo(realFolder(where.device)).fileSystemType()));
    if (own || work)
        decide(check, Check::Blocked, "无法写入程序所在的文件夹。请把整个程序文件夹移到其他位置（比如 D 盘），不要放在系统文件夹或受保护的位置。");
    else if (saves == ERROR_PATH_NOT_FOUND)
        decide(check, Check::Blocked, "找不到存档所在的磁盘。请接上它，或者在设置的“设备”里更换存档位置。");
    else if (saves == ERROR_INVALID_FUNCTION)
        decide(check, Check::Blocked, "这个磁盘的格式不能保存应用数据。请把存档换到 NTFS 格式的磁盘，电脑自带的硬盘一般都是 NTFS 格式。");
    else if (saves)
        decide(check, Check::Blocked, "存档文件夹不能写入，应用打不开。请在设置的“设备”里更换存档位置。");
    else if (!QFileInfo(where.device).isDir() &&
             !QDir(where.workspace + "/app/installed/.devices").isEmpty(QDir::Dirs | QDir::NoDotAndDotDot)) // 打开过应用
        decide(check, Check::Advice, "存档文件夹还没有建立，打开应用时会新建一个空的。以前存过进度的话，请在设置的“设备”里看看存档位置对不对。");
    else if (room < 0 || saveRoom < 0)
        return check;
    else if (const qint64 least = std::min(room, saveRoom); least < 10000000000)
        decide(check, Check::Advice,
               driveName(room <= saveRoom ? where.workspace : where.device) + "只剩 " + formatSize(least) +
                    (least < 2000000000 ? "，应用可能存不下数据。请先腾出空间。" : "，安装大型应用可能不够，请先腾出空间。"));
    else
        decide(check, Check::Good, QString("%1还剩 %2，可以正常读写。").arg(driveName(where.workspace), formatSize(room)));
    return check;
}

// 用户在 Windows 的“图形设置”里给运行器选过显卡的话，应用用的就不一定是默认的那一块。
bool graphicsChosen(const QString &workspace) {
    const auto program = QDir::toNativeSeparators(runnerFolder(workspace) + "/ipa-runner.exe").toStdWString();
    wchar_t value[256]{};
    DWORD size = sizeof value;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\DirectX\\UserGpuPreferences", program.c_str(), RRF_RT_REG_SZ, nullptr, value, &size))
        return false;
    const auto choice = QString::fromWCharArray(value);
    return choice.contains("GpuPreference=") && !choice.contains("GpuPreference=0;");
}

// 翻译出来的画面程序至少要 6.2 版的着色器（native/src/d3d12_metal.cpp），不少还要 16 位运算（air_to_dxil.cpp）。
// 查不到的不算缺。
bool lacking(const QJsonObject &gpu) { return gpu.value("model").toInt(0x62) < 0x62 || !gpu.value("half").toBool(true); }

Check graphicsCheck(const Surroundings &where, const std::function<bool()> &stopped) {
    auto check = checked("graphics", "显卡");
    const auto child = run(where.program, {"--probe-graphics"}, 15000, stopped);
    const auto found = QJsonDocument::fromJson(child.output).object();
    const QString name = found.value("name").toString(), faster = found.value("faster").toString();
    const bool chosen = graphicsChosen(where.workspace);
    const QString other = "想用更快的 " + faster + "，请在 Windows 设置里搜索“图形设置”，添加 .build\\native\\Release 里的 ipa-runner.exe，再选“高性能”。";
    check.detail = found.isEmpty() ? QString("启动 %1，按时 %2，退出码 0x%3").arg(child.started).arg(child.inTime).arg(child.code, 0, 16)
                                   : QString::fromUtf8(QJsonDocument(found).toJson(QJsonDocument::Compact));
    if (!name.isEmpty())
        check.stamp = name + " " + found.value("driver").toString();
    if (found.isEmpty())
        check.text = "显卡没有回应，没有查出来。可以用“试运行”确认。";
    else if (!found.value("device").toBool())
        decide(check, Check::Blocked, "显卡或驱动用不了 DirectX 12，应用显示不出画面。请先到显卡官网更新驱动。");
    else if (found.value("software").toBool())
        decide(check, Check::Advice, "没有找到能用的显卡驱动，画面会非常慢。请先到显卡官网安装驱动。");
    else if (lacking(found) && !chosen)
        decide(check, Check::Blocked, name + " 没有应用需要的功能（16 位着色器运算），画面出不来。" +
                                          (faster.isEmpty() ? QString("请先到显卡官网更新驱动。更新以后还是这样，就是显卡太旧，不能用。") : other));
    else if (lacking(found) || found.value("binding").toInt() < 3 || !found.contains("model") || !found.contains("half"))
        decide(check, Check::Advice, name + "，可能缺少需要的功能。可以用“试运行”确认。");
    else if (!faster.isEmpty() && !chosen)
        decide(check, Check::Advice, "应用会用 " + name + "。" + other);
    else
        decide(check, Check::Good, "检测到 " + name + "。" + (chosen ? "应用用的是你在 Windows“图形设置”里选的显卡。" : ""));
    return check;
}
} // namespace

SystemFiles inspectSystemFiles(const QString &workspace) {
    const QString folder = systemFolder(workspace), main = "dyld_shared_cache_arm64e";
    const QString firmware = workspace + "/firmware/iPhone16,2_17.3.1_21D61_Restore.ipsw";
    SystemFiles found;
    // setup_ios.download reuses only a complete final file or an in-range partial one.
    const QFileInfo complete(firmware), partial(firmware + ".part");
    if (complete.isFile() && complete.size() == firmwareBytes)
        found.downloaded = firmwareBytes;
    else if (partial.isFile() && partial.size() <= firmwareBytes)
        found.downloaded = partial.size();
    if (!QFileInfo(folder).isDir())
        return found;
    QHash<QString, qint64> wanted; // 不知道大小的是 -1
    const QStringList required{"dyld", "rootfs.tar", main, "cryptex-modes.tsv", "cryptex-symlinks.tsv"};
    QFile record(folder + "/prepared.json");
    if (record.exists()) {
        found.recorded = true;
        found.prepared = QFileInfo(record).lastModified();
        const auto files = readRecord(record.fileName()).value("files").toObject();
        bool valid = true;
        for (auto it = files.begin(); it != files.end(); ++it) {
            const auto name = it.key();
            const auto bytes = it.value().toInteger(-1);
            if (bytes < 0 || name.isEmpty() || name.contains(QChar::Null) || name.contains(':') ||
                name.contains('\\') || name.startsWith('/') || name == ".." || name.startsWith("../") ||
                QDir::cleanPath(name) != name) {
                valid = false;
                break;
            }
            wanted[name] = bytes;
        }
        for (const auto &name : required)
            valid &= wanted.contains(name);
        if (!valid) {
            wanted.clear();
            found.missing << "prepared.json";
        }
    } else {
        for (const QString &name : required)
            wanted[name] = -1;
        for (const auto &suffix : sharedCacheParts(folder + "/" + main))
            wanted[main + suffix] = -1;
    }
    const QString catalogue = "sysctl-21D61.tsv", backup = "runner/" + catalogue;
    for (auto it = wanted.cbegin(); it != wanted.cend(); ++it) {
        if (it.key() == backup)
            continue; // Check the two copies together, including pre-upgrade installs.
        const QFileInfo file(folder + "/" + it.key());
        if (!file.isFile() || (it.value() >= 0 && it.value() != file.size()))
            found.missing << it.key();
        else
            found.bytes += file.size();
    }
    found.restorable = found.missing.isEmpty();
    for (const QString name : {"cryptex.trustcache", "StaticTrustCache.img4", "DeviceTree.d84ap"}) {
        const QFileInfo target(runnerFolder(workspace) + "/" + name), source(folder + "/runner/" + name);
        if (!target.isFile() || (source.isFile() && target.size() != source.size())) {
            found.missing << name;
            found.restorable &= source.isFile();
        }
    }
    const QFileInfo target(runnerFolder(workspace) + "/" + catalogue), source(folder + "/" + backup);
    const bool installed = validCatalogue(target), saved = validCatalogue(source);
    if (saved && wanted.contains(backup))
        found.bytes += source.size();
    if (!installed)
        found.missing << catalogue;
    if (!saved && wanted.contains(backup))
        found.missing << backup;
    found.needsCatalogue = found.restorable && !installed && !saved;
    found.restorable &= !found.missing.isEmpty() && !found.needsCatalogue;
    found.missing.sort();
    found.state = found.missing.isEmpty() ? SystemFiles::Ready : SystemFiles::Incomplete;
    return found;
}

ProgramFiles missingProgramFiles(const QString &workspace) {
    const QString runner = ".build/native/Release/";
    ProgramFiles files{{runner + "ipa-runner.exe", ".build/native-guest/IPAShim.dylib", ".build/native-guest/SceneHost.app/SceneHost",
                        ".build/native-guest/SceneHost.app/Info.plist", runner + "D3D12/D3D12Core.dll"},
                       {}};
    // 发布包的着色器工具都在运行器旁边；开发目录用项目里的脚本和 Windows SDK。
    // native/src/metal_library.cpp 和 dxil_assembler.cpp 按同样的办法找。连自带的测试应用都要用到脚本。
    const bool development = !isFile(workspace + "/" + runner + "python/python.exe") && isFile(workspace + "/.venv/Scripts/python.exe");
    for (const auto &name : {"compile_metal_library.py", "compile_native_msl.py", "msl_to_hlsl.py"})
        files.core << (development ? QString("scripts/") : runner + "scripts/") + name;
    if (!development) {
        files.core << runner + "dxc/dxcompiler.dll" << runner + "python/python.exe";
        files.extra << runner + ".build/native-deps/dxc/bin/x64/dxc.exe";
    }
    for (auto *names : {&files.core, &files.extra})
        names->removeIf([&](const QString &name) { return isFile(workspace + "/" + name); });
    return files;
}

void inspectComputer(const Surroundings &where, const std::function<void(const Check &)> &found,
                     const std::function<bool()> &stopped) {
    const QList<std::function<Check()>> checks{[&] { return systemCheck(where); },
                                               [&] { return programCheck(where, stopped); },
                                               windowsCheck,
                                               processorCheck,
                                               memoryCheck,
                                               [&] { return diskCheck(where); },
                                               [&] { return graphicsCheck(where, stopped); }};
    for (const auto &check : checks) {
        if (stopped())
            return;
        found(check());
    }
}

int probeGraphics() {
    using Microsoft::WRL::ComPtr;
    const auto load = [](const wchar_t *library, const char *function) {
        const HMODULE module = LoadLibraryExW(library, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return module ? GetProcAddress(module, function) : nullptr;
    };
    const auto create = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(load(L"d3d12.dll", "D3D12CreateDevice"));
    const auto factoryOf = reinterpret_cast<HRESULT(WINAPI *)(UINT, REFIID, void **)>(load(L"dxgi.dll", "CreateDXGIFactory2"));
    const auto abilities = [](ID3D12Device *device) {
        QJsonObject found;
        for (int model = 0x68; model >= 0x60; --model) { // 旧版组件不认识新的编号，会直接报错
            D3D12_FEATURE_DATA_SHADER_MODEL query{D3D_SHADER_MODEL(model)};
            if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &query, sizeof query))) {
                found["model"] = int(query.HighestShaderModel);
                break;
            }
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof options)))
            found["binding"] = int(options.ResourceBindingTier);
        D3D12_FEATURE_DATA_D3D12_OPTIONS4 more{};
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS4, &more, sizeof more)))
            found["half"] = bool(more.Native16BitShaderOpsSupported);
        return found;
    };
    ComPtr<ID3D12Device> device;
    // 和 native/src/d3d12_surface.cpp 一样用默认显卡。
    const HRESULT made = create ? create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)) : E_NOTIMPL;
    QJsonObject out = SUCCEEDED(made) ? abilities(device.Get()) : QJsonObject{};
    out["device"] = SUCCEEDED(made);
    out["result"] = "0x" + QString::number(quint32(made), 16);
    if (SUCCEEDED(made)) {
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter1> adapter;
        DXGI_ADAPTER_DESC1 description{};
        if (factoryOf && SUCCEEDED(factoryOf(0, IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) &&
            SUCCEEDED(adapter->GetDesc1(&description))) {
            out["name"] = QString::fromWCharArray(description.Description).simplified();
            out["software"] = bool(description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE);
            out["memory"] = qint64(description.DedicatedVideoMemory);
            LARGE_INTEGER driver{};
            if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &driver)))
                out["driver"] = QString("%1.%2.%3.%4").arg(HIWORD(driver.HighPart)).arg(LOWORD(driver.HighPart))
                                    .arg(HIWORD(driver.LowPart)).arg(LOWORD(driver.LowPart));
            // 笔记本电脑默认常用处理器自带的显卡，独立显卡闲着。独立显卡也要够用，才值得换过去。
            qint64 most = qint64(description.DedicatedVideoMemory);
            for (UINT i = 0; factory->EnumAdapters1(i, adapter.ReleaseAndGetAddressOf()) == S_OK; ++i) {
                ComPtr<ID3D12Device> other;
                if (SUCCEEDED(adapter->GetDesc1(&description)) && !(description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
                    qint64(description.DedicatedVideoMemory) > most &&
                    SUCCEEDED(create(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&other))) && !lacking(abilities(other.Get()))) {
                    most = qint64(description.DedicatedVideoMemory);
                    out["faster"] = QString::fromWCharArray(description.Description).simplified();
                }
            }
        }
    }
    const QByteArray line = QJsonDocument(out).toJson(QJsonDocument::Compact) + '\n';
    return std::fwrite(line.constData(), 1, size_t(line.size()), stdout) == size_t(line.size()) && !std::fflush(stdout) ? 0 : 1;
}

bool holdsSaves(const QString &folder) { return !tryWriting(folder, true); }
qint64 freeSpace(const QString &path) {
    const QStorageInfo disk(realFolder(path));
    return disk.isValid() && disk.isReady() ? disk.bytesAvailable() : -1;
}
QString driveName(const QString &path) { return QStorageInfo(realFolder(path)).rootPath().left(1) + " 盘"; }
