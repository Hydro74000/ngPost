// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "OwnerLock.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QRegularExpression>
#include <QSysInfo>
#include <QUuid>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <sys/stat.h>
#endif

namespace queue
{

qint64 OwnerLock::hardLinks(const QString &path)
{
#ifdef Q_OS_WIN
    const HANDLE handle = ::CreateFileW(reinterpret_cast<const wchar_t *>(
                                            QDir::toNativeSeparators(path).utf16()),
                                        0,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr,
                                        OPEN_EXISTING,
                                        FILE_FLAG_BACKUP_SEMANTICS,
                                        nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return 1;
    BY_HANDLE_FILE_INFORMATION info = {};
    const bool known = ::GetFileInformationByHandle(handle, &info);
    ::CloseHandle(handle);
    return known ? static_cast<qint64>(info.nNumberOfLinks) : 1;
#else
    struct stat st = {};
    return ::stat(QFile::encodeName(path).constData(), &st) == 0 ? static_cast<qint64>(st.st_nlink)
                                                                 : 1;
#endif
}

OwnerLock::OwnerLock(const QString &dbPath)
    : _dbPath(dbPath)
{
}

OwnerLock::~OwnerLock() = default;

bool OwnerLock::isValidOwnerId(const QString &ownerId)
{
    static const QRegularExpression shape(
        QStringLiteral("^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$"));
    return shape.match(ownerId).hasMatch();
}

QString OwnerLock::lockPath(const QString &lockSpace, const QString &ownerId)
{
    return QStringLiteral("%1.owner-%2.lock").arg(lockSpace, ownerId);
}

bool OwnerLock::acquire(QString *error)
{
    const QString id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    auto lock = std::make_unique<QLockFile>(lockPath(_dbPath, id));
    lock->setStaleLockTime(0); // never stale by age: only a dead process frees it
    if (!lock->tryLock(0)) {
        if (error)
            *error = QStringLiteral("cannot create the owner lock %1").arg(lockPath(_dbPath, id));
        return false;
    }
    _ownerId = id;
    _lock = std::move(lock);
    return true;
}

bool OwnerLock::isHeld() const
{
    return _lock && _lock->isLocked();
}

QStringList OwnerLock::ownersOnDisk(const QString &lockSpace)
{
    const QFileInfo base(lockSpace);
    const QString prefix = base.fileName() + QStringLiteral(".owner-");
    QStringList owners;
    const QStringList files = QDir(base.absolutePath())
                                  .entryList({ prefix + QStringLiteral("*.lock") },
                                             QDir::Files | QDir::Hidden);
    for (const QString &file : files) {
        const QString id = file.mid(prefix.size(), file.size() - prefix.size() - 5);
        if (isValidOwnerId(id))
            owners << id;
    }
    return owners;
}

OwnerLock::Vitality OwnerLock::probe(const QString &dbPath,
                                     const QString &ownerId,
                                     std::unique_ptr<QLockFile> *guard)
{
    if (!isValidOwnerId(ownerId))
        return Vitality::Unknown;
    auto lock = std::make_unique<QLockFile>(lockPath(dbPath, ownerId));
    lock->setStaleLockTime(0);
    if (lock->tryLock(0)) {
        if (guard)
            *guard = std::move(lock);
        return Vitality::Dead;
    }
    return lock->error() == QLockFile::LockFailedError ? Vitality::Alive : Vitality::Unknown;
}

namespace
{

//! Whether process @p pid of this machine is still there; a reused number
//! reads as there (a view only, review 134.1).
bool processExists(qint64 pid)
{
#ifdef Q_OS_WIN
    HANDLE process = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,
                                   FALSE,
                                   static_cast<DWORD>(pid));
    if (!process)
        return ::GetLastError() == ERROR_ACCESS_DENIED; // there, someone else's
    DWORD code = 0;
    const bool running = ::GetExitCodeProcess(process, &code) && code == STILL_ACTIVE;
    ::CloseHandle(process);
    return running;
#else
    return ::kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
#endif
}

//! The process and machine a lock file names, read without locking it.
bool readLockInfo(const QString &path, qint64 *pid, QString *host)
{
#ifdef Q_OS_WIN
    // Read with every sharing allowed: an instance removing a stale lock
    // meanwhile is never refused, as QFile's opening would (review 135.1).
    const HANDLE handle = ::CreateFileW(reinterpret_cast<const wchar_t *>(
                                            QDir::toNativeSeparators(path).utf16()),
                                        GENERIC_READ,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr,
                                        OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL,
                                        nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    char buffer[1024];
    DWORD size = 0;
    const bool read = ::ReadFile(handle, buffer, sizeof buffer, &size, nullptr);
    ::CloseHandle(handle);
    // QLockFile's own lines: its process, its name, its machine.
    const QList<QByteArray> lines = QByteArray(buffer, read ? static_cast<int>(size) : 0)
                                        .split('\n');
    if (lines.size() < 3)
        return false;
    bool number = false;
    *pid = lines.at(0).trimmed().toLongLong(&number);
    *host = QString::fromUtf8(lines.at(2).trimmed());
    return number;
#else
    // POSIX: an open reader never keeps a file from being removed.
    QString app;
    return QLockFile(path).getLockInfo(pid, host, &app);
#endif
}

//! Whether a lock file's machine is this one.
bool isThisMachine(const QString &host)
{
    if (host.isEmpty())
        return false;
#ifdef Q_OS_WIN
    // QLockFile writes COMPUTERNAME there, QSysInfo reads the DNS name: either
    // one is this machine (review 135.2).
    for (const QString &name :
         { qEnvironmentVariable("COMPUTERNAME"), QSysInfo::machineHostName() })
        if (!name.isEmpty() && host.compare(name, Qt::CaseInsensitive) == 0)
            return true;
    return false;
#else
    return host == QSysInfo::machineHostName();
#endif
}

} // namespace

OwnerLock::Vitality OwnerLock::peek(const QString &lockSpace, const QString &ownerId)
{
    if (!isValidOwnerId(ownerId))
        return Vitality::Unknown;
    const QString path = lockPath(lockSpace, ownerId);
    if (!QFileInfo::exists(path))
        return Vitality::Dead; // a running owner holds its file
    qint64 pid = 0;
    QString host;
    if (!readLockInfo(path, &pid, &host) || pid <= 0)
        return Vitality::Unknown; // unreadable or empty
    if (!isThisMachine(host))
        return Vitality::Unknown; // another machine's process cannot be told
    return processExists(pid) ? Vitality::Alive : Vitality::Dead;
}

} // namespace queue
