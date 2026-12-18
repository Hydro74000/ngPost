// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//
// The queue's time left (plan_queue.md §4.2, lot C7b.7): an indication, so
// only its coherence is checked — its format, "--:--:--" while unknown, a
// time that goes down, held and blocked posts left out, the preparation slot
// working alongside the transfer one (review 189).

#include "QueueTestHelpers.h"
#include "queue/QueueEta.h"

#include <QtTest>

using namespace queue;

namespace
{
constexpr qint64 MB = 1000 * 1000;

QueueEntry entry(qint64 id, Lifecycle life, qint64 bytes, bool compress = false, bool par2 = false)
{
    QueueEntry e;
    e.postId = id;
    e.runId = QStringLiteral("run-%1").arg(id);
    e.lifecycle = life;
    e.sourceBytes = bytes;
    e.options = queuetest::makeOptions(QStringLiteral("p%1").arg(id), compress, par2, bytes);
    e.options.job.rarPath = QStringLiteral("/usr/bin/rar");
    e.options.job.par2Path = QStringLiteral("/usr/bin/par2");
    e.artifacts.id = QStringLiteral("set-%1").arg(id);
    return e;
}

qint64 left(QueueEta::Seconds seconds)
{
    return seconds.value_or(-1);
}

//! The session's transfers run at @p bytesPerSecond, measured on a post
//! that is not in the queue any more.
void measured(QueueEta &eta, qint64 bytesPerSecond)
{
    eta.transferProgress(999, QStringLiteral("gone"), bytesPerSecond, 0, 0);
}
} // namespace

class tst_QueueEta : public QObject
{
    Q_OBJECT

private slots:
    void formatsTheTimeLeft()
    {
        QCOMPARE(QueueEta::text({}), QStringLiteral("--:--:--"));
        QCOMPARE(QueueEta::text(0), QStringLiteral("00:00:00"));
        QCOMPARE(QueueEta::text(59), QStringLiteral("00:00:59"));
        QCOMPARE(QueueEta::text(3661), QStringLiteral("01:01:01"));
        QCOMPARE(QueueEta::text(99 * 3600 + 59 * 60 + 59), QStringLiteral("99:59:59"));
        QCOMPARE(QueueEta::text(100 * 3600), QStringLiteral("100:00:00"));
        QCOMPARE(QueueEta::text(1000 * 3600), QStringLiteral("100:00:00"));
        QCOMPARE(QueueEta::text(-5), QStringLiteral("00:00:00"));
    }

    //! Unknown until its rate is measured, then what is left at that rate,
    //! going down with it; another attempt's measure is never this one's.
    void aTransferIsUnknownUntilMeasuredThenGoesDown()
    {
        QueueEta eta;
        QueueEntry a = entry(1, Lifecycle::Posting, 100 * MB);
        QCOMPARE(left(eta.entryLeft(a, 0)), -1);
        eta.transferProgress(1, a.runId, 0, 50 * MB, 500);
        QCOMPARE(left(eta.entryLeft(a, 500)), -1);
        eta.transferProgress(1, a.runId, 1 * MB, 50 * MB, 1000);
        QCOMPARE(left(eta.entryLeft(a, 1000)), 50);
        eta.transferProgress(1, a.runId, 1 * MB, 20 * MB, 2000);
        QCOMPARE(left(eta.entryLeft(a, 2000)), 20);
        a.runId = QStringLiteral("run-1-again");
        QCOMPARE(left(eta.entryLeft(a, 2000)), -1);
    }

    //! By its tool's percentage, guessed again on a new one only: a repeated
    //! percentage never makes it grow (review 189.1); the steps after it by
    //! the session's rates; never below them.
    void aPreparationGuessesFromItsToolAndNeverGrowsOnARepeatedPercent()
    {
        QueueEta eta;
        // 400 MB, PAR2 at 10 % after: 400 MB × 10 / 2000 MB%/s = 2 s.
        const QueueEntry p = entry(2, Lifecycle::Preparing, 400 * MB, true, true);
        eta.stepProgress(2, p.runId, p.artifacts.id, PrepStep::Compress, 0, 0);
        QCOMPARE(left(eta.entryLeft(p, 5000)), -1); // no percentage yet
        eta.stepProgress(2,
                         p.runId,
                         p.artifacts.id,
                         PrepStep::Compress,
                         10,
                         10000); // ends at 100 s
        QCOMPARE(left(eta.entryLeft(p, 10000)), 92);
        eta.stepProgress(2,
                         p.runId,
                         p.artifacts.id,
                         PrepStep::Compress,
                         10,
                         20000); // the same: held
        QCOMPARE(left(eta.entryLeft(p, 20000)), 82);
        eta.stepProgress(2, p.runId, p.artifacts.id, PrepStep::Compress, 50, 30000); // ends at 60 s
        QCOMPARE(left(eta.entryLeft(p, 30000)), 32);
        QCOMPARE(left(eta.entryLeft(p, 70000)), 2); // late: the steps after it only
        // Its PAR2 step: guessed anew, from its own start.
        eta.stepProgress(2, p.runId, p.artifacts.id, PrepStep::Par2, 0, 80000);
        QCOMPARE(left(eta.entryLeft(p, 80000)), -1);
        eta.stepProgress(2, p.runId, p.artifacts.id, PrepStep::Par2, 25, 84000);
        QCOMPARE(left(eta.entryLeft(p, 84000)), 12);
        // A first percentage with no time spent yet says nothing (review 190.5).
        const QueueEntry q = entry(3, Lifecycle::Preparing, 400 * MB, true);
        eta.stepProgress(3, q.runId, q.artifacts.id, PrepStep::Compress, 30, 1000);
        QCOMPARE(left(eta.entryLeft(q, 1000)), -1);
        eta.stepProgress(3, q.runId, q.artifacts.id, PrepStep::Compress, 40, 11000);
        QVERIFY(left(eta.entryLeft(q, 11000)) > 0);
    }

    //! Between two steps, a paused queue too, only the steps left are counted;
    //! a failed one leaves the whole preparation to guess (review 190.3).
    void betweenTwoStepsOnlyTheStepsLeftAreCounted()
    {
        QueueEta eta;
        measured(eta, 10 * MB);
        // 400 MB: compressed at the rough 40 MB/s (10 s), PAR2 at 10 % (2 s),
        // then 440 MB sent at 10 MB/s (44 s).
        const QueueEntry p = entry(50, Lifecycle::Preparing, 400 * MB, true, true);
        QCOMPARE(left(eta.queueLeft({ p }, 0).seconds), 10 + 2 + 44);
        eta.stepProgress(50, p.runId, p.artifacts.id, PrepStep::Compress, 0, 0);
        eta.stepFinished(p, p.runId, p.artifacts.id, PrepStep::Compress, true, 20000);
        // Its compression learnt at 20 MB/s, and done: never counted again.
        QCOMPARE(left(eta.queueLeft({ p }, 30000).seconds), 2 + 44);
        QCOMPARE(left(eta.entryLeft(p, 30000)), -1); // no percentage from its tool
        QueueEntry again = p;                        // another set: prepared from the start
        again.artifacts.id = QStringLiteral("set-again");
        QCOMPARE(left(eta.queueLeft({ again }, 30000).seconds), 20 + 2 + 44);
        // Its PAR2 fails: retried or blocked, nothing known of what is left.
        eta.stepProgress(50, p.runId, p.artifacts.id, PrepStep::Par2, 0, 30000);
        eta.stepFinished(p, p.runId, p.artifacts.id, PrepStep::Par2, false, 40000);
        QCOMPARE(left(eta.queueLeft({ p }, 40000).seconds), 20 + 2 + 44);
    }

    //! A measure is its set's: another set's end neither ends nor teaches it,
    //! and a new set starts from nothing (review 190.4).
    void aMeasureBelongsToTheSetItTimes()
    {
        QueueEta eta;
        QueueEntry p = entry(60, Lifecycle::Preparing, 400 * MB, true);
        eta.stepProgress(60, p.runId, p.artifacts.id, PrepStep::Compress, 0, 0);
        eta.stepProgress(60, p.runId, p.artifacts.id, PrepStep::Compress, 50, 10000);
        QCOMPARE(left(eta.entryLeft(p, 10000)), 10);
        eta.stepFinished(p, p.runId, QStringLiteral("set-old"), PrepStep::Compress, true, 20000);
        QCOMPARE(left(eta.entryLeft(p, 15000)), 5); // still timed
        measured(eta, 10 * MB);
        const QueueEntry q = entry(61, Lifecycle::Queued, 400 * MB, true);
        QCOMPARE(left(eta.queueLeft({ q }, 0).seconds), 10 + 40); // nothing learnt
        p.artifacts.id = QStringLiteral("set-new");
        QCOMPARE(left(eta.entryLeft(p, 15000)), -1);
        // Its own step, timed from its own start.
        eta.stepProgress(60, p.runId, p.artifacts.id, PrepStep::Compress, 0, 20000);
        eta.stepProgress(60, p.runId, p.artifacts.id, PrepStep::Compress, 50, 30000);
        QCOMPARE(left(eta.entryLeft(p, 30000)), 10);
    }

    //! A step that went well, of the run and set its post has, teaches the
    //! rate of its tool; a failed one, another run's, one under a second, or
    //! another tool's never (review 189.2).
    void stepsThatWentWellTeachTheirToolsRate()
    {
        QueueEta eta;
        measured(eta, 10 * MB);
        // 400 MB to compress at the rough 40 MB/s, then sent at 10 MB/s.
        const QueueEntry q = entry(3, Lifecycle::Queued, 400 * MB, true);
        QCOMPARE(left(eta.queueLeft({ q }, 0).seconds), 10 + 40);
        const auto step = [&eta](QueueEntry e, bool ok, qint64 ms, const QString &run) {
            eta.stepProgress(e.postId, e.runId, e.artifacts.id, PrepStep::Compress, 0, 0);
            eta.stepFinished(e, run, e.artifacts.id, PrepStep::Compress, ok, ms);
        };
        step(entry(4, Lifecycle::Preparing, 100 * MB, true),
             false,
             100000,
             QStringLiteral("run-4"));
        step(entry(5, Lifecycle::Preparing, 100 * MB, true), true, 100000, QStringLiteral("old"));
        step(entry(6, Lifecycle::Preparing, 1 * MB, true), true, 900, QStringLiteral("run-6"));
        QCOMPARE(left(eta.queueLeft({ q }, 0).seconds), 10 + 40);
        // 100 MB in 5 s: 20 MB/s from now on, for rar only.
        step(entry(7, Lifecycle::Preparing, 100 * MB, true), true, 5000, QStringLiteral("run-7"));
        QCOMPARE(left(eta.queueLeft({ q }, 0).seconds), 20 + 40);
        QueueEntry other = q;
        other.options.job.rarPath = QStringLiteral("/usr/bin/7z");
        QCOMPARE(left(eta.queueLeft({ other }, 0).seconds), 10 + 40);
    }

    //! PAR2 goes by the sources times the redundancy: learned at 10 %, twice
    //! as long at 20 %.
    void par2RatesScaleWithTheRedundancy()
    {
        QueueEta eta;
        measured(eta, 10 * MB);
        QueueEntry learnt = entry(8, Lifecycle::Preparing, 100 * MB, false, true);
        eta.stepProgress(8, learnt.runId, learnt.artifacts.id, PrepStep::Par2, 0, 0);
        eta.stepFinished(learnt, learnt.runId, learnt.artifacts.id, PrepStep::Par2, true, 5000);
        QueueEntry r = entry(9, Lifecycle::Queued, 100 * MB, false, true);
        r.options.job.par2Pct = 20;
        // 100 MB × 20 % at 100 MB × 10 % per 5 s: 10 s; sent with its 20 %: 12 s.
        QCOMPARE(left(eta.queueLeft({ r }, 0).seconds), 10 + 12);
    }

    //! Held, blocked and other lists' posts are left out; nothing left to
    //! run, no time; no transfer measured yet, unknown.
    void theQueueLeavesHeldAndBlockedPostsOut()
    {
        QueueEta eta;
        QVERIFY(!eta.queueLeft({}, 0).work);
        QVERIFY(!eta.queueLeft({}, 0).seconds);
        const QueueEntry q = entry(10, Lifecycle::Queued, 100 * MB);
        QVERIFY(eta.queueLeft({ q }, 0).work);
        QCOMPARE(left(eta.queueLeft({ q }, 0).seconds), -1); // no rate measured yet
        measured(eta, 10 * MB);
        QueueEntry held = entry(11, Lifecycle::Queued, 100 * MB);
        held.held = true;
        QueueEntry blocked = entry(12, Lifecycle::Queued, 100 * MB);
        blocked.blocked.code = QStringLiteral("vpn_unavailable");
        QueueEntry deferred = entry(13, Lifecycle::Queued, 100 * MB);
        deferred.domain = Domain::Deferred;
        QCOMPARE(left(eta.queueLeft({ q, held, blocked, deferred }, 0).seconds), 10);
        QVERIFY(!eta.queueLeft({ held, blocked }, 0).work);
        // Being finalized: work, next to no time.
        const QueueEntry ending = entry(14, Lifecycle::Finalizing, 100 * MB);
        QCOMPARE(left(eta.queueLeft({ ending }, 0).seconds), 0);
    }

    //! A transfer that stopped sending, its result not written yet, has no
    //! time left and holds nothing up; another attempt starts afresh
    //! (review 194.1).
    void aTransferThatStoppedSendingHoldsNothingUp()
    {
        QueueEta eta;
        QueueEntry a = entry(70, Lifecycle::Posting, 1000 * MB);
        const QueueEntry next = entry(71, Lifecycle::Queued, 100 * MB);
        eta.transferProgress(70, a.runId, 10 * MB, 360 * MB, 0);
        QCOMPARE(left(eta.queueLeft({ a, next }, 0).seconds), 36 + 10);
        eta.transferStopped(70, a.runId);
        QVERIFY(eta.sendingStopped(a));
        QCOMPARE(left(eta.entryLeft(a, 0)), -1);
        QVERIFY(eta.queueLeft({ a }, 0).work);
        QCOMPARE(left(eta.queueLeft({ a, next }, 0).seconds), 10);
        eta.transferProgress(70, a.runId, 10 * MB, 100 * MB, 0); // late: still stopped
        QVERIFY(eta.sendingStopped(a));
        a.runId = QStringLiteral("run-70-again");
        QVERIFY(!eta.sendingStopped(a));
    }

    //! A stop told before any measure goes with its attempt, like the rest
    //! of what was measured (review 196.2).
    void aStopWithNoMeasureIsForgottenWithItsAttempt()
    {
        QueueEta eta;
        const QueueEntry a = entry(80, Lifecycle::Posting, 10 * MB);
        const QueueEntry b = entry(81, Lifecycle::Posting, 10 * MB);
        eta.transferStopped(80, a.runId);
        eta.transferStopped(81, b.runId);
        QVERIFY(eta.sendingStopped(a));
        // Only b's attempt is current: a's post is gone.
        eta.forgetEndedRuns(
            [&b](qint64 postId, const QString &runId) { return postId == 81 && runId == b.runId; });
        QVERIFY(!eta.sendingStopped(a));
        QVERIFY(eta.sendingStopped(b));
    }

    //! A preparation runs alongside the transfer under way: the longer of
    //! both paths, then its own transfer (review 189).
    void aPreparationRunsAlongsideTheTransfer()
    {
        QueueEta eta;
        QueueEntry a = entry(20, Lifecycle::Posting, 1000 * MB);
        eta.transferProgress(20, a.runId, 10 * MB, 1000 * MB, 0); // 100 s left
        // Prepared in 10 s while it sends, then sent in 40 s.
        const QueueEntry quick = entry(21, Lifecycle::Queued, 400 * MB, true);
        QCOMPARE(left(eta.queueLeft({ a, quick }, 0).seconds), 100 + 40);
        // Prepared in 200 s: longer than what is being sent.
        const QueueEntry slow = entry(22, Lifecycle::Queued, 8000 * MB, true);
        QCOMPARE(left(eta.queueLeft({ a, slow }, 0).seconds), 200 + 800);
        // Its transfer not measured yet: unknown.
        a.runId = QStringLiteral("run-20-again");
        QVERIFY(eta.queueLeft({ a, quick }, 0).work);
        QCOMPARE(left(eta.queueLeft({ a, quick }, 0).seconds), -1);
    }

    //! The post being prepared is sent once prepared, at its place, never
    //! prepared twice (review 189.1); without a percentage from its tool, by
    //! the session's rates.
    void thePostBeingPreparedIsSentAfterItsPreparation()
    {
        QueueEta eta;
        measured(eta, 10 * MB);
        const QueueEntry p = entry(30, Lifecycle::Preparing, 400 * MB, true);
        const QueueEntry next = entry(31, Lifecycle::Queued, 100 * MB);
        QCOMPARE(left(eta.queueLeft({ p, next }, 0).seconds), 10 + 40 + 10);
        eta.stepProgress(30, p.runId, p.artifacts.id, PrepStep::Compress, 0, 0);
        eta.stepProgress(30, p.runId, p.artifacts.id, PrepStep::Compress, 50, 30000); // 30 s left
        QCOMPARE(left(eta.queueLeft({ p, next }, 30000).seconds), 30 + 40 + 10);
        QCOMPARE(left(eta.queueLeft({ p, next }, 40000).seconds), 20 + 40 + 10);
    }

    //! A prepared post is sent as its set is, a resume too, never prepared
    //! again.
    void aPreparedPostIsSentAsItsSet()
    {
        QueueEta eta;
        measured(eta, 10 * MB);
        QueueEntry prepared = entry(40, Lifecycle::Prepared, 100 * MB, true, true);
        prepared.artifacts.bytes = 200 * MB;
        QCOMPARE(left(eta.queueLeft({ prepared }, 0).seconds), 20);
        QueueEntry resume = entry(41, Lifecycle::Queued, 100 * MB, true, true);
        resume.transferManifestEngaged = true;
        resume.artifacts.bytes = 50 * MB;
        QCOMPARE(left(eta.queueLeft({ resume }, 0).seconds), 5);
        // A PAR2 alone sends its originals too, which its set does not hold
        // (review 190.2).
        QueueEntry par2Alone = entry(42, Lifecycle::Prepared, 100 * MB, false, true);
        par2Alone.artifacts.bytes = 10 * MB;
        QCOMPARE(left(eta.queueLeft({ par2Alone }, 0).seconds), 11);
    }
};

QTEST_GUILESS_MAIN(tst_QueueEta)
#include "tst_QueueEta.moc"
