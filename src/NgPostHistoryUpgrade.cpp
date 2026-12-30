// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// A history an older ngPost wrote is upgraded with the user's word only
// (history/HistoryUpgrade.h): asked by a dialog, or on the terminal; given
// beforehand by --upgrade_history where nobody can answer. Before anything
// opens the history, and before anything is posted.
//
//========================================================================

#include "NgPost.h"
#include "history/HistoryUpgrade.h"
#include "history/PostHistoryStore.h"
#ifdef __USE_HMI__
#include "hmi/HistoryUpgradeDialog.h"

#include <QApplication>
#endif

#include <QCommandLineParser>
#include <QEventLoop>
#include <QFileInfo>
#include <QLocale>
#include <QTimer>

#include <atomic>
#include <cstdio>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#ifdef Q_OS_WIN
#include <io.h>
#else
#include <unistd.h>
#endif

using historyupgrade::Facts;
using historyupgrade::Outcome;
using historyupgrade::Report;
using historyupgrade::Request;
using historyupgrade::Room;
using historyupgrade::Step;

namespace
{

QString told(qint64 bytes)
{
    return bytes < 0 ? QStringLiteral("?")
                     : QLocale().formattedDataSize(bytes, 1, QLocale::DataSizeTraditionalFormat);
}

[[maybe_unused]] bool isTerminal() // the tests answer without one
{
#ifdef Q_OS_WIN
    return ::_isatty(::_fileno(stdin)) != 0 && ::_isatty(::_fileno(stderr)) != 0;
#else
    return ::isatty(STDIN_FILENO) != 0 && ::isatty(STDERR_FILENO) != 0;
#endif
}

//! A line typed on the terminal. Read aside, so that a stop signal is still
//! heard: the application then quits and the line is not waited for.
[[maybe_unused]] QString typedLine()
{
    struct Typed
    {
        std::string line;
        std::atomic_bool done = false;
    };
    const auto typed = std::make_shared<Typed>();
    std::thread([typed] {
        std::getline(std::cin, typed->line);
        typed->done = true;
    }).detach();
    QEventLoop loop;
    QTimer poll;
    QObject::connect(&poll, &QTimer::timeout, &loop, [&loop, &typed] {
        if (typed->done)
            loop.quit();
    });
    poll.start(50);
    loop.exec();
    return typed->done ? QString::fromLocal8Bit(typed->line.c_str()).trimmed() : QString();
}

} // namespace

QString NgPost::historyUpgradeFailure(const Report &report)
{
    switch (report.outcome) {
    case Outcome::InUse:
        return tr("Another ngPost, or another program, is using this history. Close it, then try "
                  "again. Nothing was changed.");
    case Outcome::NoRoom:
        return tr("There is not enough room on the disk any more. Nothing was changed.");
    case Outcome::BackupFailed:
        return tr("The backup could not be made, so the history was not changed: %1")
            .arg(report.error);
    case Outcome::ConversionFailed:
        return tr("The upgrade failed, the history is as it was: %1").arg(report.error);
    case Outcome::Changed:
        return tr("The history changed in the meantime: ngPost did not upgrade it.");
    case Outcome::Done: break;
    }
    return {};
}

void NgPost::_tellHistoryUpgraded(const Report &report)
{
    _log(tr("The history was upgraded."));
    if (!report.backup.isEmpty())
        _log(tr("Its backup is %1. To go back to ngPost 5.7: close ngPost, put it back in place of "
                "%2 and remove the -wal and -shm files next to it. Delete it once you are sure to "
                "stay with this version.")
                 .arg(QDir::toNativeSeparators(report.backup),
                      QDir::toNativeSeparators(_postDbFile)));
}

bool NgPost::_parseUpgradeOption(const QCommandLineParser &parser)
{
    if (!parser.isSet(sOptionNames[Opt::UPGRADE_HISTORY]))
        return true;
    const QString value = parser.value(sOptionNames[Opt::UPGRADE_HISTORY]).toLower();
    if (value == QLatin1String("backup") || value == QLatin1String("no_backup"))
        return true;
    _error(tr("--upgrade_history must be backup or no_backup."), ERROR_CODE::ERR_WRONG_ARG);
    return false;
}

bool NgPost::_askHistoryUpgradeOnTerminal(const Facts &facts, const Room &room)
{
#ifdef NGPOST_TESTING
    const bool asked = _upgradeAnswerForTest.has_value();
#else
    const bool asked = isTerminal();
#endif
    if (asked) {
        const QString yes = tr("yes");
        _cerr << tr("Back it up (about %1) and upgrade it now? [%2/%3] ")
                     .arg(told(facts.usedBytes), yes, tr("no"))
              << MB_FLUSH;
#ifdef NGPOST_TESTING
        const QString answer = *_upgradeAnswerForTest;
#else
        const QString answer = typedLine().toLower();
#endif
        if (answer == yes.toLower() || answer == yes.left(1).toLower()
            || answer == QLatin1String("y") || answer == QLatin1String("yes"))
            return true;
        _error(tr("The history was not changed, and nothing was posted."), ERROR_CODE::ERR_HISTORY);
        return false;
    }
    _error(tr("Nobody can be asked here: the history was not changed, and nothing was posted. Add "
              "--upgrade_history backup to back it up (%1 needed, %2 free) and upgrade it, or "
              "--upgrade_history no_backup to upgrade it without a backup.")
               .arg(told(room.neededWithBackup()), told(room.backupFree)),
           ERROR_CODE::ERR_HISTORY);
    return false;
}

bool NgPost::_settleHistoryUpgrade(const QCommandLineParser &parser)
{
    QString why;
    const std::optional<Facts> facts = PostHistoryStore::upgradeFacts(_historyDbPath(), &why);
    if (!facts && parser.isSet(sOptionNames[Opt::UPGRADE_HISTORY])) {
        _error(tr("The history %1 cannot be read: %2")
                   .arg(QDir::toNativeSeparators(_historyDbPath()), why),
               ERROR_CODE::ERR_HISTORY);
        return false;
    }
    // Unreadable: its opening says why, as for any other history.
    if (!facts || !facts->needed) {
        if (parser.isSet(sOptionNames[Opt::UPGRADE_HISTORY]))
            _log(tr("Nothing to upgrade: the history %1 is up to date, or does not exist yet.")
                     .arg(QDir::toNativeSeparators(_historyDbPath())));
        return true;
    }

    const Room room = historyupgrade::room(*facts, QFileInfo(facts->file).absolutePath());
    const QString file = QDir::toNativeSeparators(facts->file);
    const QString given = parser.value(sOptionNames[Opt::UPGRADE_HISTORY]).toLower();
    const bool backup = given != QLatin1String("no_backup");
    _error(tr("The history %1 (%2 posts) was written by an older ngPost and has to be upgraded. "
              "Your posts, their passwords and what can be resumed are kept, but ngPost 5.7 and "
              "older versions will not be able to open it any more.")
               .arg(file, QLocale().toString(facts->posts)));
    if (facts->orphans > 0)
        _error(tr("Article records that belong to no file any more (%1) are not kept: nothing can "
                  "read them.")
                   .arg(QLocale().toString(facts->orphans)));

    const bool enough = backup ? room.enoughForBackup() : room.enoughToConvert();
    if (!enough) {
        _error(tr("Not enough room: %1 are needed and %2 are free. Nothing was changed.")
                   .arg(told(backup ? room.neededWithBackup() : room.conversionNeeded),
                        told(room.conversionFree)),
               ERROR_CODE::ERR_HISTORY);
        if (backup && room.enoughToConvert())
            _error(tr("Free some room, or add --upgrade_history no_backup to upgrade it without a "
                      "backup."));
        return false;
    }
    if (given.isEmpty() && !_askHistoryUpgradeOnTerminal(*facts, room))
        return false;
    const Report report = PostHistoryStore::upgrade({ *facts,
                                                      backup ? QFileInfo(facts->file).absolutePath()
                                                             : QString() },
                                                    [this](Step step, const QString &) {
        if (step == Step::BackingUp)
            _log(tr("Backup in progress..."));
        else if (step == Step::Converting)
            _log(tr("Upgrading the history..."));
    });
    if (report.outcome != Outcome::Done) {
        _error(historyUpgradeFailure(report), ERROR_CODE::ERR_HISTORY);
        return false;
    }
    _tellHistoryUpgraded(report);
    return true;
}

#ifdef __USE_HMI__
bool NgPost::_askHistoryUpgrade()
{
    // Closing this dialog, the only window yet, is no end of the application.
    const bool quits = QApplication::quitOnLastWindowClosed();
    QApplication::setQuitOnLastWindowClosed(false);
    bool goOn = true;
    while (goOn) {
        const std::optional<Facts> facts = PostHistoryStore::upgradeFacts(_historyDbPath());
        // Unreadable: its opening says why, as for any other history.
        if (!facts || !facts->needed)
            break;
        HistoryUpgradeDialog dialog(*facts);
        goOn = dialog.exec() == QDialog::Accepted || dialog.askAgain();
        if (dialog.report().outcome == Outcome::Done && !dialog.askAgain()) {
            _tellHistoryUpgraded(dialog.report());
            break;
        }
    }
    QApplication::setQuitOnLastWindowClosed(quits);
    return goOn;
}
#endif
