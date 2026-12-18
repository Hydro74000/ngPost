// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Time left, approximately (plan_queue.md §4.2, lot C7b.7): an indication
// for the eye, never a measure nor a decision.
//
//========================================================================

#ifndef QUEUE_QUEUEETA_H
#define QUEUE_QUEUEETA_H

#include "queue/QueueEntry.h"

#include <QHash>
#include <QList>
#include <QString>

#include <iterator>
#include <optional>

namespace queue
{

//! Fed with the executor's live progress and with the preparations the
//! session saw end (its rates, kept in memory only), it tells the time left
//! of an entry running and of the whole session queue, the preparation slot
//! working alongside the transfer one (review 189).
class QueueEta
{
public:
    using Seconds = std::optional<qint64>;

    //! The whole queue: whether it still has work, and its time left if known.
    struct Total
    {
        bool work = false;
        Seconds seconds;
    };

    //! Rough rates before a preparation of the kind ended in the session.
    static constexpr double kCompressBytesPerSecond = 40e6;
    //! PAR2: bytes of sources times the redundancy percentage, per second.
    static constexpr double kPar2BytesPercentPerSecond = 2000e6;

    //! "HH:MM:ss", hours on two digits at least and "100:00:00" from 100 h on;
    //! "--:--:--" when unknown.
    static QString text(Seconds seconds);

    void transferProgress(qint64 postId,
                          const QString &runId,
                          qint64 bytesPerSecond,
                          qint64 remainingBytes,
                          qint64 nowMs);
    //! A preparation step's progress; 0 as it starts. @p setId: the set the
    //! entry prepares, which the measure belongs to (review 190.4).
    void stepProgress(qint64 postId,
                      const QString &runId,
                      const QString &setId,
                      PrepStep step,
                      int percent,
                      qint64 nowMs);
    //! A step ended: one that went well, of the run and set @p entry has now,
    //! teaches the session how fast its tool is.
    void stepFinished(const QueueEntry &entry,
                      const QString &runId,
                      const QString &setId,
                      PrepStep step,
                      bool ok,
                      qint64 nowMs);
    //! The transfer of @p runId stopped sending: ended, set aside, or holding
    //! what it confirmed until the history takes it. Nothing is left to send
    //! (review 194.1).
    void transferStopped(qint64 postId, const QString &runId);
    //! Whether @p entry's attempt stopped sending; its time left is no more.
    bool sendingStopped(const QueueEntry &entry) const;
    //! Forgets what was measured or told of the attempts @p isCurrent no
    //! longer names (post gone, or on another attempt), seen by a view or
    //! not: a stop told before any measure too (review 196.2).
    template <typename IsCurrent>
    void forgetEndedRuns(IsCurrent isCurrent)
    {
        for (auto it = _live.begin(); it != _live.end();)
            it = isCurrent(it.key(), it->runId) ? std::next(it) : _live.erase(it);
    }

    //! What an entry running has left: its transfer, or its preparation.
    Seconds entryLeft(const QueueEntry &entry, qint64 nowMs) const;
    //! The session queue in its order, held and blocked entries left out.
    Total queueLeft(const QList<QueueEntry> &session, qint64 nowMs) const;

private:
    struct Live
    {
        QString runId;
        QString setId; //!< a preparation's
        bool transfer = false;
        bool stopped = false; //!< a transfer's: it sends no more
        qint64 bytesPerSecond = 0;
        qint64 remainingBytes = -1;
        PrepStep step = PrepStep::Compress;
        //! @p step is the next one, those before it went well (review 190.3).
        bool stepPending = false;
        qint64 stepStartMs = -1; //!< as the step's first progress came
        int percent = -1;
        qint64 stepEndMs = -1; //!< its end, guessed at the last new percentage
    };
    struct Rate
    {
        double units = 0;
        double seconds = 0;
    };

    static QString compressKey(const QueueEntry &entry);
    static QString par2Key(const QueueEntry &entry);
    static double par2Percent(const QueueEntry &entry);
    double rate(const QString &key, double guess) const;
    //! Preparation steps from @p from on, by the session's rates.
    qint64 preparationMs(const QueueEntry &entry, PrepStep from) const;
    //! An entry preparing: its time left, by its tool or by the rates.
    qint64 preparingLeftMs(const QueueEntry &entry, qint64 nowMs) const;
    std::optional<qint64> transferMs(const QueueEntry &entry) const;

    QHash<qint64, Live> _live;
    QHash<QString, Rate> _rates;
    qint64 _sessionRate = 0; //!< bytes per second of the last transfer measured
};

} // namespace queue

#endif // QUEUE_QUEUEETA_H
