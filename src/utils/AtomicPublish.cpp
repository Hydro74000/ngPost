// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Publishing a file we wrote: see AtomicPublish.h.
//
//========================================================================

#include "utils/AtomicPublish.h"

#include "utils/NoReplaceRename.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QUuid>

#if defined(Q_OS_WIN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#else
#include <cerrno>
#include <cstdio>
#include <unistd.h>
#endif

namespace atomicpublish
{

namespace
{

bool testHook(const char *name)
{
#ifdef NGPOST_TESTING
    return qEnvironmentVariableIsSet(name);
#else
    Q_UNUSED(name)
    return false;
#endif
}

//! Not published: the temporary name goes.
Result dropped(const QString &staged, Outcome outcome, int error)
{
    Result result;
    result.outcome = outcome;
    result.error = error;
    result.stagedLeft = QFileInfo::exists(staged) && !QFile::remove(staged);
    return result;
}

//! Published: its folder made durable, which says how published it is.
Result landed(const QString &destination, bool stagedLeft)
{
    Result result;
    result.outcome = noreplace::syncDirectory(folderOf(destination)) ? Outcome::Published
                                                                     : Outcome::PublishedUnsynced;
    result.stagedLeft = stagedLeft;
    return result;
}

Result replaceWith(const QString &staged, const QString &destination)
{
#if defined(Q_OS_WIN)
    if (!::MoveFileExW(reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(staged).utf16()),
                       reinterpret_cast<const wchar_t *>(
                           QDir::toNativeSeparators(destination).utf16()),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return dropped(staged, Outcome::Failed, static_cast<int>(::GetLastError()));
#else
    if (::rename(QFile::encodeName(staged).constData(), QFile::encodeName(destination).constData())
        != 0)
        return dropped(staged, Outcome::Failed, errno);
#endif
    return landed(destination, false);
}

//! Where no atomic no-replace rename exists: a second name that cannot take
//! one already there, then ours dropped. Both names are ours for a moment.
Result linkInstead(const QString &staged, const QString &destination)
{
#if defined(Q_OS_WIN)
    Q_UNUSED(destination)
    return dropped(staged, Outcome::Unsupported, 0); // MoveFileExW never replaces
#else
    if (testHook("NGPOST_TEST_NO_HARD_LINK"))
        return dropped(staged, Outcome::Unsupported, EPERM);
    if (::link(QFile::encodeName(staged).constData(), QFile::encodeName(destination).constData())
        != 0) {
        const int code = errno;
        if (code == EEXIST)
            return dropped(staged, Outcome::Exists, code);
        if (code == EPERM || code == ENOTSUP || code == EOPNOTSUPP || code == ENOSYS
            || code == EXDEV || code == EMLINK)
            return dropped(staged, Outcome::Unsupported, code);
        return dropped(staged, Outcome::Failed, code);
    }
    const bool unlinked = !testHook("NGPOST_TEST_KEEP_STAGED")
        && ::unlink(QFile::encodeName(staged).constData()) == 0;
    return landed(destination, !unlinked);
#endif
}

} // namespace

QString folderOf(const QString &destination)
{
    QString path = QDir::fromNativeSeparators(destination);
    if (QDir::isRelativePath(path))
        path = QDir::currentPath() + QLatin1Char('/') + path;
    const qsizetype slash = path.lastIndexOf(QLatin1Char('/'));
    return slash <= 0 ? QStringLiteral("/") : path.left(slash);
}

QString stagingPath(const QString &destination)
{
    // Short whatever the destination's name: one that fits fits its temporary.
    return folderOf(destination)
        + QStringLiteral("/.ngpost-%1.tmp")
              .arg(QUuid::createUuid().toString(QUuid::Id128).left(12));
}

bool syncFile(QFile &file)
{
    if (!file.isOpen() || !file.flush())
        return false;
#if defined(Q_OS_WIN)
    const auto handle = reinterpret_cast<HANDLE>(::_get_osfhandle(file.handle()));
    return handle != INVALID_HANDLE_VALUE && ::FlushFileBuffers(handle);
#else
    return ::fsync(file.handle()) == 0;
#endif
}

Result publish(const QString &staged, const QString &destination, bool replace)
{
    if (testHook("NGPOST_TEST_FAIL_PUBLISH"))
        return dropped(staged, Outcome::Failed, 5); // EIO
    if (replace)
        return replaceWith(staged, destination);
    int code = 0;
    switch (noreplace::rename(staged, destination, &code)) {
    case noreplace::Result::Renamed: return landed(destination, false);
    case noreplace::Result::Exists: return dropped(staged, Outcome::Exists, code);
    case noreplace::Result::Unsupported: return linkInstead(staged, destination);
    case noreplace::Result::Failed: break;
    }
    return dropped(staged, Outcome::Failed, code);
}

} // namespace atomicpublish
