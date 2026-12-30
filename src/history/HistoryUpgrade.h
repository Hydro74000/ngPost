// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Bringing a history an older ngPost wrote to this version's schema, when that
// older ngPost could not open it any more: never without the user's word, and
// told beforehand what it takes (docs/history-schema-evolution.md).
//
// PostHistoryStore::initialize() refuses such a history (kUpgradeRequired);
// PostHistoryStore::upgradeFacts() tells about it without changing it, and
// PostHistoryStore::upgrade() backs it up and converts it.
//
//========================================================================

#ifndef HISTORY_HISTORYUPGRADE_H
#define HISTORY_HISTORYUPGRADE_H

#include "utils/NativeFileIdentity.h"

#include <QString>
#include <QtGlobal>

#include <functional>
#include <optional>

namespace historyupgrade
{

//! How the error of a history waiting for the user's word begins.
inline constexpr char kUpgradeRequired[] = "history_upgrade_required";

//! What a history to be converted holds.
struct Facts
{
    //! False for no history, an empty one, or one older versions still open
    //! once this one wrote it: nothing to ask.
    bool needed = false;
    QString file;                               //!< by its one name
    std::optional<NativeFileIdentity> identity; //!< the file told about, no other
    int schema = 0;                             //!< as an older ngPost left it
    qint64 posts = 0;                           //!< how many
    qint64 orphans = 0;   //!< articles of no file, the conversion leaves behind
    qint64 usedBytes = 0; //!< what its pages in use take: the backup's size
};

//! What a backup in some folder and the conversion take, and what is free.
//! -1: the volume does not tell.
struct Room
{
    qint64 backupNeeded = 0;
    qint64 backupFree = -1;
    qint64 conversionNeeded = 0;
    qint64 conversionFree = -1;
    bool oneVolume = true; //!< both on the history's volume: needs add up

    bool enoughToConvert() const
    {
        return conversionFree < 0 || conversionFree >= conversionNeeded;
    }
    //! What the backup's volume must have free.
    qint64 neededWithBackup() const { return backupNeeded + (oneVolume ? conversionNeeded : 0); }
    bool enoughForBackup() const
    {
        return enoughToConvert() && (backupFree < 0 || backupFree >= neededWithBackup());
    }
};

Room room(const Facts &facts, const QString &backupFolder);

enum class Step {
    Reserving,
    BackingUp,
    Checking,
    Converting
};

//! Told on the thread of upgrade(): @p file is the one being written while
//! backing up, whose size tells how far it is.
using StepFunction = std::function<void(Step step, const QString &file)>;

struct Request
{
    Facts facts;          //!< what the user was told
    QString backupFolder; //!< empty: no backup, as the user chose
};

enum class Outcome {
    Done,
    InUse,           //!< another program has it open: nothing changed
    Changed,         //!< not what the user was told any more: to be asked again
    NoRoom,          //!< not enough room any more: nothing changed
    BackupFailed,    //!< nothing converted, nothing left of the backup
    ConversionFailed //!< undone whole; the backup stays
};

struct Report
{
    Outcome outcome = Outcome::ConversionFailed;
    QString error;
    QString backup; //!< the backup written, if any
};

#ifdef NGPOST_TESTING
//! What a folder's volume is said to have free; nullptr: the real one.
void setFreeBytesForTest(std::function<qint64(const QString &folder)> freeBytes);
#endif

//! Whether @p file is the history @p history, a file kept next to it, a backup
//! made of it, or a folder that holds it: none is ever posted, as they hold the passwords.
bool belongsTo(const QString &file, const QString &history);

} // namespace historyupgrade

#endif // HISTORY_HISTORYUPGRADE_H
