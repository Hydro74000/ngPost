// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "OwnerLock.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QRegularExpression>
#include <QSysInfo>
#include <QUuid>

#include <optional>
#include <string>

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
        QStringLiteral("^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}\\z"));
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
    // Held, as far as QLockFile tells: it says so of another machine's process
    // too, which it cannot look for (review 227.2).
    return lock->error() == QLockFile::LockFailedError && peek(dbPath, ownerId) != Vitality::Unknown
        ? Vitality::Alive
        : Vitality::Unknown;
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

//! What a lock file names, as QLockFile writes it: its process, its name, its
//! machine, that machine's unique id, its boot's unique id (the last two
//! absent from older files).
struct LockInfo
{
    qint64 pid = 0;
    QString host;
    QByteArray machineId;
    QByteArray bootId;
};

#ifdef Q_OS_WIN
//! @p path as Win32 takes it whatever its length, as Qt's own file engine
//! passes it (review 136.2).
std::wstring extendedPath(const QString &path)
{
    QString native = QDir::toNativeSeparators(QDir::cleanPath(QFileInfo(path).absoluteFilePath()));
    if (!native.startsWith(QLatin1String("\\\\?\\"))) {
        native = native.startsWith(QLatin1String("\\\\"))
            ? QLatin1String("\\\\?\\UNC\\") + native.mid(2)
            : QLatin1String("\\\\?\\") + native;
    }
    return native.toStdWString();
}
#endif

//! A lock file read once without locking it, nor keeping it open past the read.
std::optional<LockInfo> readLockInfo(const QString &path)
{
    QByteArray contents;
#ifdef Q_OS_WIN
    // Every sharing allowed: an instance removing a stale lock meanwhile is
    // never refused, as QFile's opening would (review 135.1).
    const HANDLE handle = ::CreateFileW(extendedPath(path).c_str(),
                                        GENERIC_READ,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr,
                                        OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL,
                                        nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return std::nullopt;
    char buffer[1024];
    DWORD size = 0;
    const bool read = ::ReadFile(handle, buffer, sizeof buffer, &size, nullptr);
    ::CloseHandle(handle);
    if (!read)
        return std::nullopt;
    contents = QByteArray(buffer, static_cast<int>(size));
#else
    // POSIX: an open reader never keeps a file from being removed.
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return std::nullopt;
    contents = file.read(1024);
#endif
    const QList<QByteArray> lines = contents.split('\n');
    if (lines.size() < 3)
        return std::nullopt;
    LockInfo info;
    bool number = false;
    info.pid = lines.at(0).trimmed().toLongLong(&number);
    if (!number || info.pid <= 0)
        return std::nullopt;
    info.host = QString::fromUtf8(lines.at(2).trimmed());
    if (lines.size() > 3)
        info.machineId = lines.at(3).trimmed();
    if (lines.size() > 4)
        info.bootId = lines.at(4).trimmed();
    return info;
}

//! Whether a lock file was written on this machine, as QLockFile tells it: by
//! the machine's unique id when both have one, by its name otherwise.
bool isThisMachine(const LockInfo &info)
{
    const QByteArray here = QSysInfo::machineUniqueId();
    if (!info.machineId.isEmpty() && !here.isEmpty())
        return info.machineId == here; // review 136.3
    if (info.host.isEmpty())
        return false;
#ifdef Q_OS_WIN
    // QLockFile writes COMPUTERNAME there, QSysInfo reads the DNS name: either
    // one is this machine (review 135.2).
    for (const QString &name :
         { qEnvironmentVariable("COMPUTERNAME"), QSysInfo::machineHostName() })
        if (!name.isEmpty() && info.host.compare(name, Qt::CaseInsensitive) == 0)
            return true;
    return false;
#else
    return info.host == QSysInfo::machineHostName();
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
    const std::optional<LockInfo> info = readLockInfo(path);
    if (!info)
        return Vitality::Unknown; // unreadable or empty
    if (!isThisMachine(*info))
        return Vitality::Unknown; // another machine's process cannot be told
    // Written before this machine last started: its process is gone, as
    // QLockFile judges it too.
    const QByteArray boot = QSysInfo::bootUniqueId();
    if (!info->bootId.isEmpty() && !boot.isEmpty() && info->bootId != boot)
        return Vitality::Dead;
    return processExists(info->pid) ? Vitality::Alive : Vitality::Dead;
}

} // namespace queue
