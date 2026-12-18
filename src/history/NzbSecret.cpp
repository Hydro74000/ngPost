// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The archive password of a post, read back from a provably own file: see
// NzbSecret.h.
//
//========================================================================

#include "history/NzbSecret.h"

#include "utils/NativeFileIdentity.h"

#include <QFile>
#include <QXmlStreamReader>

#if defined(Q_OS_WIN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <QDir>
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nzbsecret
{

namespace
{


//! In tests, the file is written again in place once its identity was checked
//! and before its head is read (NGPOST_TEST_REWRITE_DURING_READ).
void rewriteForTest(const QString &path)
{
#ifdef NGPOST_TESTING
    if (!qEnvironmentVariableIsSet("NGPOST_TEST_REWRITE_DURING_READ"))
        return;
    QFile same(path);
    if (same.open(QIODevice::ReadWrite)) {
        const QByteArray body = same.readAll();
        same.seek(0);
        same.write(body);
        same.write("\n<!-- again -->\n");
    }
#else
    Q_UNUSED(path)
#endif
}

} // namespace

//! @p path opened for reading only if it is a regular file itself: never
//! through a link, never a FIFO or a device that could keep the read waiting.
bool openRegular(QFile &file, const QString &path)
{
#if defined(Q_OS_WIN)
    // The entry itself (FILE_FLAG_OPEN_REPARSE_POINT): a link or a junction is
    // opened as such and refused, never followed to its target.
    const HANDLE handle = ::CreateFileW(reinterpret_cast<const wchar_t *>(
                                            QDir::toNativeSeparators(path).utf16()),
                                        GENERIC_READ,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr,
                                        OPEN_EXISTING,
                                        FILE_FLAG_OPEN_REPARSE_POINT,
                                        nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    BY_HANDLE_FILE_INFORMATION info = {};
    if (::GetFileType(handle) != FILE_TYPE_DISK || !::GetFileInformationByHandle(handle, &info)
        || (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
        ::CloseHandle(handle);
        return false;
    }
    const int fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_RDONLY);
    if (fd < 0) {
        ::CloseHandle(handle);
        return false;
    }
    if (!file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
        ::_close(fd);
        return false;
    }
    return true;
#else
    const int fd = ::open(QFile::encodeName(path).constData(),
                          O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return false;
    struct stat st = {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return false;
    }
    return file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle);
#endif
}

Head readHead(QIODevice &device, QString *password)
{
    QXmlStreamReader xml(&device);
    QStringList found;
    int depth = 0;
    bool inHead = false;
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.hasError())
            return Head::Invalid; // whatever came before, the head is not whole
        if (xml.isStartElement()) {
            ++depth;
            if (xml.name() == QLatin1String("file") && !inHead)
                break; // the body: never read
            if (xml.name() == QLatin1String("head")) {
                if (inHead || depth != 2)
                    return Head::Invalid; // only the one under <nzb>, never nested
                inHead = true;
            } else if (inHead && xml.name() == QLatin1String("meta")
                       && xml.attributes().value(QLatin1String("type"))
                           == QLatin1String("password")) {
                if (depth != 3)
                    return Head::Invalid; // a password hidden deeper is not its own
                found << xml.readElementText();
                --depth; // readElementText() consumed its end
                if (xml.hasError())
                    return Head::Invalid;
            }
        } else if (xml.isEndElement()) {
            if (inHead && depth == 2 && xml.name() == QLatin1String("head")) {
                if (found.size() > 1)
                    return Head::Invalid; // two secrets: none is believed
                if (found.isEmpty())
                    return Head::NoPassword;
                *password = found.first();
                return Head::Password;
            }
            --depth;
        }
    }
    // A head opened and never closed is cut short.
    return inHead ? Head::Invalid : Head::NoPassword;
}

std::optional<QString> read(const QList<Candidate> &candidates, QStringList *why)
{
    auto said = [why](const QString &path, const QString &reason) {
        if (why)
            *why << QStringLiteral("%1: %2").arg(path, reason);
    };
    for (const Candidate &candidate : candidates) {
        QFile file;
        if (!openRegular(file, candidate.path)) {
            said(candidate.path, QStringLiteral("not a regular file of its own"));
            continue;
        }
        // The file actually opened, as it was recorded: not another one put
        // at its path, not this one written again.
        auto recordedAs = [&candidate](const std::optional<NativeFileIdentity> &opened) {
            for (const QString &json : candidate.identityJsons) {
                const auto recorded = NativeFileIdentity::fromJson(json);
                if (opened && recorded && recorded->unchanged(*opened))
                    return true;
            }
            return false;
        };
        if (!recordedAs(NativeFileIdentity::ofOpen(file))) {
            said(candidate.path, QStringLiteral("not the file recorded"));
            continue;
        }
        rewriteForTest(candidate.path);
        QString password;
        const Head head = readHead(file, &password);
        // Still unchanged once read: nothing was written while it was.
        if (!recordedAs(NativeFileIdentity::ofOpen(file))) {
            said(candidate.path, QStringLiteral("written while it was read"));
            continue;
        }
        switch (head) {
        case Head::Password: return password;
        case Head::NoPassword: said(candidate.path, QStringLiteral("declares no password")); break;
        case Head::Invalid:
            said(candidate.path, QStringLiteral("no whole head with one password"));
            break;
        }
    }
    return std::nullopt;
}

} // namespace nzbsecret
