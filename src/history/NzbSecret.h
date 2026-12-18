// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The archive password of a post, read back from a file only when that file
// is provably the one this post wrote (plan_queue.md lot C5.10): the NZB it
// published, or the frozen header witness of one of its runs, each known by
// the native identity recorded for it. The path alone proves nothing: a file
// put there by anyone else, or rewritten in place, is never read for it. No
// hash of the secret is kept anywhere.
//
//========================================================================

#ifndef HISTORY_NZBSECRET_H
#define HISTORY_NZBSECRET_H

#include <QIODevice>
#include <QList>
#include <QString>
#include <QStringList>

#include <QFile>

#include <optional>

namespace nzbsecret
{

//! A file that may hold the password: where, and the native identities that
//! prove it is ours (any of them, unchanged).
struct Candidate
{
    QString path;
    QStringList identityJsons;
};

enum class Head {
    Password,   //!< a complete head declaring exactly one password
    NoPassword, //!< a complete head declaring none
    Invalid     //!< no complete head, or more than one password
};

//! Reads the head of an NZB from @p device, never past its first <file>: a
//! body cut short does not matter, a head cut short does.
Head readHead(QIODevice &device, QString *password);

//! @p path opened for reading only if it is a regular file itself: never
//! through a link, never a FIFO or a device that could keep the read waiting.
bool openRegular(QFile &file, const QString &path);

//! The password of the first of @p candidates that is a regular file, not a
//! link, whose opened identity is unchanged from one recorded for it, and whose
//! head declares exactly one. None otherwise, with what was found in @p why.
std::optional<QString> read(const QList<Candidate> &candidates, QStringList *why = nullptr);

} // namespace nzbsecret

#endif // HISTORY_NZBSECRET_H
