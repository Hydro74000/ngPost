// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The test binary stands for rar and par2 (lot C5.6), on every platform: run
// with NGPOST_FAKE_TOOLS set, it does what NGPOST_FAKE_RAR (or NGPOST_FAKE_PAR2,
// when given a .par2 file) says, as ';'-separated actions run in order:
//   touch=<path>   pid=<path>   late=<path> (a descendant creates it 1 s later)
//   linger=<path> (a descendant writes its pid there, then lives on 2 min)
//   args=<path> (its arguments, one per line)   extra=<name> (a file next to its output)
//   ignoreterm (POSIX)   sleep=<ms>   write=<bytes> (into its archive or .par2)
//   out=<text>   err=<text> (a line on its output or its error output, \n a new
//   line, \r a carriage return, \b a backspace)   part=<text>   errpart=<text> (the same, no line end:
//   what a read may cut)
//   exit=<code>
// Shared by the queue tests (lot C5.12): use NGPOST_TEST_MAIN_WITH(Test,
// faketools::main).
//
//========================================================================

#ifndef TESTS_COMMON_FAKETOOLS_H
#define TESTS_COMMON_FAKETOOLS_H

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QString>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#endif

namespace faketools
{

constexpr const char *kLateSwitch = "--fake-late";
constexpr const char *kLingerSwitch = "--fake-linger";

inline void createFile(const QString &path, const QByteArray &content = {})
{
    QFile f(path);
    if (f.open(QIODevice::WriteOnly)) {
        f.write(content);
        f.close();
    }
}

//! A descendant of the fake tool, running this binary with @p sw @p path:
//! it outlives the tool unless the tool's whole tree is stopped.
inline void spawnDescendant(const char *sw, const QString &path)
{
#ifdef Q_OS_WIN
    wchar_t self[MAX_PATH] = {};
    ::GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring command = L"\"" + std::wstring(self) + L"\" "
        + QString::fromLatin1(sw).toStdWString() + L" \"" + path.toStdWString() + L"\"";
    STARTUPINFOW startup = {};
    startup.cb = sizeof startup;
    PROCESS_INFORMATION info = {};
    if (::CreateProcessW(nullptr,
                         command.data(),
                         nullptr,
                         nullptr,
                         FALSE,
                         CREATE_NO_WINDOW,
                         nullptr,
                         nullptr,
                         &startup,
                         &info)) {
        ::CloseHandle(info.hThread);
        ::CloseHandle(info.hProcess);
    }
#else
    const QByteArray target = QFile::encodeName(path);
    const bool linger = std::strcmp(sw, kLingerSwitch) == 0;
    if (::fork() == 0) {
        if (linger) {
            const QByteArray pid = QByteArray::number(static_cast<qint64>(::getpid()));
            const int fd = ::open(target.constData(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
            if (fd >= 0) {
                [[maybe_unused]] const auto written = ::write(fd, pid.constData(), pid.size());
                ::close(fd);
            }
            ::sleep(120);
            ::_exit(0);
        }
        ::sleep(1);
        const int fd = ::open(target.constData(), O_CREAT | O_WRONLY, 0644);
        if (fd >= 0)
            ::close(fd);
        ::_exit(0);
    }
#endif
}

//! One action of a fake tool's script on @p target, its output; false
//! when that output cannot be written.
inline bool runAction(const QString &name,
                      const QString &value,
                      const QString &target,
                      int argc,
                      char *argv[])
{
    if (name == QLatin1String("touch")) {
        createFile(value);
    } else if (name == QLatin1String("pid")) {
        createFile(value, QByteArray::number(QCoreApplication::applicationPid()));
    } else if (name == QLatin1String("extra")) {
        createFile(QFileInfo(target).absolutePath() + QLatin1Char('/')
                   + value); // an output nobody asked for
    } else if (name == QLatin1String("args")) {
        QFile f(value);
        if (f.open(QIODevice::WriteOnly | QIODevice::Text))
            for (int i = 1; i < argc; ++i)
                f.write(QByteArray(argv[i]) + '\n');
    } else if (name == QLatin1String("late")) {
        spawnDescendant(kLateSwitch, value);
    } else if (name == QLatin1String("linger")) {
        spawnDescendant(kLingerSwitch, value);
    } else if (name == QLatin1String("ignoreterm")) {
#ifndef Q_OS_WIN
        ::signal(SIGTERM, SIG_IGN);
#endif
    } else if (name == QLatin1String("out") || name == QLatin1String("err")
               || name == QLatin1String("part") || name == QLatin1String("errpart")) {
        FILE *stream = name.startsWith(QLatin1String("err")) ? stderr : stdout;
        QByteArray line = QString(value)
                              .replace(QLatin1String("\\n"), QLatin1String("\n"))
                              .replace(QLatin1String("\\r"), QLatin1String("\r"))
                              .replace(QLatin1String("\\b"), QLatin1String("\b"))
                              .toLocal8Bit();
        if (!name.endsWith(QLatin1String("part")))
            line += '\n';
        std::fwrite(line.constData(), 1, static_cast<size_t>(line.size()), stream);
        std::fflush(stream);
    } else if (name == QLatin1String("sleep")) {
        std::this_thread::sleep_for(std::chrono::milliseconds(value.toInt()));
    } else if (name == QLatin1String("write")) {
        QFile f(target);
        if (!f.open(QIODevice::WriteOnly))
            return false;
        f.write(QByteArray(value.toInt(), '\0'));
    }
    return true;
}

inline int fakeTool(int argc, char *argv[])
{
    QString rarTarget;
    QString par2Target;
    for (int i = 1; i < argc; ++i) {
        const QString arg = QString::fromLocal8Bit(argv[i]);
        if (par2Target.isEmpty() && arg.endsWith(QLatin1String(".par2")))
            par2Target = arg;
        else if (rarTarget.isEmpty()
                 && (arg.endsWith(QLatin1String(".rar")) || arg.endsWith(QLatin1String(".7z"))))
            rarTarget = arg;
    }
    const bool par2 = !par2Target.isEmpty();
    const QString script = par2
        ? qEnvironmentVariable("NGPOST_FAKE_PAR2", QStringLiteral("write=4000"))
        : qEnvironmentVariable("NGPOST_FAKE_RAR", QStringLiteral("write=40000"));
    for (const QString &action : script.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
        const QString name = action.section(QLatin1Char('='), 0, 0);
        const QString value = action.section(QLatin1Char('='), 1);
        if (name == QLatin1String("exit"))
            return value.toInt();
        if (!runAction(name, value, par2 ? par2Target : rarTarget, argc, argv))
            return 2;
    }
    return 0;
}

//! Before the test application: the fake tools and their descendants, or -1.
inline int main(int argc, char *argv[])
{
    if (argc == 3 && std::strcmp(argv[1], kLateSwitch) == 0) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        createFile(QString::fromLocal8Bit(argv[2]));
        return 0;
    }
    if (argc == 3 && std::strcmp(argv[1], kLingerSwitch) == 0) {
        createFile(QString::fromLocal8Bit(argv[2]),
                   QByteArray::number(QCoreApplication::applicationPid()));
        std::this_thread::sleep_for(std::chrono::minutes(2));
        return 0;
    }
    if (qEnvironmentVariableIsSet("NGPOST_FAKE_TOOLS"))
        return fakeTool(argc, argv);
    return -1;
}

} // namespace faketools

#endif // TESTS_COMMON_FAKETOOLS_H
