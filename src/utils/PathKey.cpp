// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The key a path is reserved under: see PathKey.h.
//
//========================================================================

#include "utils/PathKey.h"

#include "utils/NativeFileIdentity.h"

#include <QDir>
#include <QFileInfo>
#include <QStringList>

namespace pathkey
{

namespace
{

//! @p name without the dots and spaces Windows drops at its end ("." and ".."
//! are gone already, a name made only of them is kept).
QString withoutTrailingMarks(const QString &name)
{
    qsizetype end = name.size();
    while (end > 0
           && (name.at(end - 1) == QLatin1Char('.') || name.at(end - 1) == QLatin1Char(' ')))
        --end;
    return end == 0 ? name : name.left(end);
}

QString joined(const QString &folder, const QString &name)
{
    return folder.endsWith(QLatin1Char('/')) ? folder + name : folder + QLatin1Char('/') + name;
}

//! "/", "X:/" or "//server/share" at the start of absolute @p path.
std::optional<QString> rootOf(const QString &path)
{
    if (path.startsWith(QLatin1String("//"))) {
        const qsizetype server = path.indexOf(QLatin1Char('/'), 2);
        if (server <= 2)
            return std::nullopt;
        const qsizetype share = path.indexOf(QLatin1Char('/'), server + 1);
        return share < 0 ? path : path.left(share);
    }
    if (path.startsWith(QLatin1Char('/')))
        return QStringLiteral("/");
    if (path.size() >= 3 && path.at(0).isLetter() && path.at(1) == QLatin1Char(':')
        && path.at(2) == QLatin1Char('/'))
        return path.left(3);
    return std::nullopt;
}

} // namespace

std::optional<QString> of(const QString &path, QString *error, Last last)
{
    auto refuse = [&](const QString &why) -> std::optional<QString> {
        if (error)
            *error = QStringLiteral("%1: %2").arg(why, path);
        return std::nullopt;
    };
    if (path.isEmpty())
        return refuse(QStringLiteral("path_empty"));
    // Nothing cleaned before links are followed: "alias/.." is the parent of
    // where alias leads, not the folder holding alias.
    QString absolute = QDir::fromNativeSeparators(path);
    if (QDir::isRelativePath(absolute))
        absolute = QDir::currentPath() + QLatin1Char('/') + absolute;
    const auto root = rootOf(absolute);
    if (!root)
        return refuse(QStringLiteral("path_unresolved"));
    const QString top = QFileInfo(*root).canonicalFilePath();
    if (top.isEmpty())
        return refuse(QStringLiteral("path_unresolved"));
    QString resolved = top;
    QStringList missing;
    const QStringList parts = absolute.mid(root->size())
                                  .split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (qsizetype i = 0; i < parts.size(); ++i) {
        const QString &part = parts.at(i);
        if (part == QLatin1String("."))
            continue;
        if (part == QLatin1String("..")) {
            if (!missing.isEmpty())
                return refuse(QStringLiteral("path_ambiguous")); // what it will be is not known
            if (resolved != top)
                resolved = QFileInfo(resolved).absolutePath(); // resolved holds no link
            continue;
        }
        if (!missing.isEmpty()) {
            missing << part;
            continue;
        }
        const QString candidate = joined(resolved, part);
        // The name itself, when a link there is what would be replaced.
        if (last == Last::Entry && i == parts.size() - 1) {
            NativeFileIdentity entry;
            const auto presence = NativeFileIdentity::probe(candidate, &entry);
            if (presence == NativeFileIdentity::Presence::Unknown)
                return refuse(QStringLiteral("path_unresolved"));
            if (presence == NativeFileIdentity::Presence::Present && entry.link) {
                resolved = candidate;
                continue;
            }
        }
        const QString canonical = QFileInfo(candidate).canonicalFilePath();
        if (!canonical.isEmpty()) {
            resolved = canonical;
            continue;
        }
        // Not followed: absent, or a dangling link, a refused access... that
        // may lead anywhere once written through.
        if (NativeFileIdentity::probe(candidate) != NativeFileIdentity::Presence::Absent)
            return refuse(QStringLiteral("path_unresolved"));
        missing << part;
    }
    QString key = resolved;
    for (const QString &part : std::as_const(missing))
        key = joined(key, part);
    // One form for every spelling of a name.
    QStringList names = key.normalized(QString::NormalizationForm_C).split(QLatin1Char('/'));
    for (QString &name : names)
        name = withoutTrailingMarks(name).toCaseFolded();
    return names.join(QLatin1Char('/'));
}

bool covers(const QString &tree, const QString &key)
{
    if (key == tree)
        return true;
    const QString prefix = tree.endsWith(QLatin1Char('/')) ? tree : tree + QLatin1Char('/');
    return key.startsWith(prefix);
}

} // namespace pathkey
