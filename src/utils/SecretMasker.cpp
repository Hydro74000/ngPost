//========================================================================
//
// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
// This file is a part of ngPost : https://github.com/Hydro74000/ngPost
//
// GNU General Public License v3.
//
//========================================================================

#include "SecretMasker.h"

#include <QRegularExpression>

#include <algorithm>

namespace
{
//! Switches whose value is glued to the switch itself, so the whole argv entry
//! is a secret. Longest prefix first: "-hp" must be recognised before "-p"
//! would ever be tried against it.
constexpr char const *kGluedSecretSwitches[] = {
    "-hp", //!< rar: password + encrypted headers -- what ngPost passes
    "-p",  //!< 7z: password; also rar's password-without-header-encryption
};

//! The switch \a arg glues a secret to, as written, empty when it carries
//! none. In any case: rar and 7z read -P and -HP as -p and -hp.
QString secretSwitch(QString const &arg)
{
    for (char const *sw : kGluedSecretSwitches) {
        QString const prefix = QString::fromLatin1(sw);
        // A bare switch carries no secret: rar and 7z then prompt for the
        // password on their own, and blanking it would hide which mode ran.
        if (arg.size() > prefix.size() && arg.startsWith(prefix, Qt::CaseInsensitive))
            return arg.left(prefix.size());
    }
    return {};
}
} // namespace

namespace SecretMasker
{
QString mask()
{
    return QStringLiteral("********");
}

QString maskedArg(QString const &arg)
{
    QString const sw = secretSwitch(arg);
    return sw.isEmpty() ? arg : sw + mask();
}

QString maskedArgs(QStringList const &args)
{
    QStringList masked;
    masked.reserve(args.size());
    for (QString const &arg : args)
        masked << maskedArg(arg);
    return masked.join(QLatin1Char(' '));
}

QString maskedText(QString text, QStringList const &args)
{
    QStringList secrets;
    for (QString const &arg : args) {
        QString const sw = secretSwitch(arg);
        if (sw.isEmpty())
            continue;
        // whole, and line by line: a tool prints a line break as one
        QString const secret = arg.mid(sw.size());
        secrets << secret;
        static QRegularExpression const lineEnd(QStringLiteral("[\\r\\n]"));
        if (secret.contains(lineEnd))
            secrets << secret.split(lineEnd, Qt::SkipEmptyParts);
    }
    // the longest first: a secret inside another never leaves a piece of it
    std::sort(secrets.begin(), secrets.end(), [](QString const &a, QString const &b) {
        return a.size() > b.size();
    });
    for (QString const &secret : std::as_const(secrets))
        text.replace(secret, mask());
    return text;
}
}
