// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The very first start of the window, on a computer where ngPost was never
// used: its configuration starts from what this computer can do rather than
// from the defaults of the code, which every existing file keeps meaning.
//
//========================================================================

#ifndef FIRSTCONFIG_H
#define FIRSTCONFIG_H

#include <QString>
#include <QStringList>

namespace firstconfig
{
//! No configuration, no history, nothing an older ngPost left either.
bool isFirstStart();

//! What the first configuration depends on.
struct Computer
{
    QString archiver;   //!< "rar" or "7zip", as RAR_TOOL; empty without any
    bool par2 = false;  //!< some PAR2 tool is there
    QString nzbFolder;  //!< empty when it could not be made
    QString tempFolder; //!< empty when no folder at all can be written
    QString language;   //!< as "lang"
};
//! This one, its folders made. @p languages: those ngPost speaks.
Computer lookAround(const QStringList &languages);

//! The lines of that configuration.
QString text(const Computer &computer);

//! @p text written whole at @p path, for this account only. Never over a file
//! that would be there by then: false, nothing touched.
bool write(const QString &path, const QString &text);
} // namespace firstconfig

#endif // FIRSTCONFIG_H
