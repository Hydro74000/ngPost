// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// QueueStore kept in memory: atomic by construction, with failure injection
// so tests can prove nothing is published when a commit fails. Also the
// store of the internal J0 milestone, which must not touch any database.
//
//========================================================================

#ifndef QUEUE_INMEMORYQUEUESTORE_H
#define QUEUE_INMEMORYQUEUESTORE_H

#include "queue/QueueStore.h"

#include <QHash>
#include <QSet>

#include <functional>

namespace queue
{

class InMemoryQueueStore : public QueueStore
{
public:
    QueueCommit commit(const QueueTransaction &transaction) override;

    std::optional<QueueSnapshot> loadSnapshot(const QString &queueId,
                                              QString *error) const override;
    //! The next load fails with @p error and reads nothing.
    void failNextLoad(const QString &error = QStringLiteral("injected_failure"))
    {
        _loadFailure = error;
    }

    //! The next @p count commits fail with @p error and change nothing.
    void failNextCommits(int count, const QString &error = QStringLiteral("injected_failure"));
    //! Every commit @p refuse returns true for fails and changes nothing,
    //! until the rule is replaced (an empty function lifts it).
    void failCommitsWhere(std::function<bool(const QueueTransaction &)> refuse)
    {
        _refuse = std::move(refuse);
    }

    int commitCount() const { return _commits; }
    //! Entries the last commit wrote again (tests: a reorder writes none).
    int lastUpserts() const { return _lastUpserts; }
    //! Results ever recorded for a run: an interrupted run must appear once.
    int interruptionsRecorded(const QString &runId) const { return _interruptions.value(runId); }
    //! The outcome a removal recorded for @p postId, if any.
    RunOutcome outcomeOf(qint64 postId) const { return _outcomes.value(postId); }
    bool hasEntry(qint64 postId) const { return _entries.contains(postId); }
    //! F1 recorded for a run, if any.
    std::optional<AttemptResult> resultOf(const QString &runId) const
    {
        const auto it = _results.constFind(runId);
        return it == _results.cend() ? std::nullopt : std::optional<AttemptResult>(*it);
    }
    //! How the finalization of a run ended, if it did.
    std::optional<FinalizationStep::Kind> finalizationOf(const QString &runId) const
    {
        const auto it = _finalizations.constFind(runId);
        return it == _finalizations.cend() ? std::nullopt
                                           : std::optional<FinalizationStep::Kind>(*it);
    }
    qint64 keptActiveMs(const QString &runId) const { return _keptActiveMs.value(runId); }
    bool isReleased(qint64 postId) const { return _released.contains(postId); }

private:
    QString validateRuns(const QueueTransaction &transaction) const;
    //! As the history checks a switch (lot C6.11): an error when its intent is
    //! gone; @p reorder, whether its target still holds.
    QString checkSwitch(const SwitchGuard &guard,
                        bool *reorder,
                        QueueCommit *commit = nullptr) const;

    static QString orderKey(const QString &queueId, Domain domain);
    QString validate(const QueueTransaction &transaction) const;

    QHash<qint64, QueueEntry> _entries;
    QHash<QString, QList<qint64>> _orders;
    QHash<QString, quint64> _orderRevisions;
    mutable QString _loadFailure;
    QHash<QString, PostNowIntent> _intents; //!< queue id -> intent
    QHash<qint64, RunOutcome> _outcomes;
    QHash<QString, AttemptResult> _results;                //!< run id -> F1
    QHash<QString, FinalizationStep::Kind> _finalizations; //!< run id -> F3 or abandon
    QHash<QString, qint64> _keptActiveMs;                  //!< run id -> time of a kept run
    QSet<qint64> _released;
    QHash<QString, int> _interruptions;
    QHash<qint64, int> _runNumbers; //!< post id -> last run number
    qint64 _nextPostId = 1;
    int _failures = 0;
    std::function<bool(const QueueTransaction &)> _refuse;
    QString _failureError;
    int _commits = 0;
    int _lastUpserts = 0;
};

} // namespace queue

#endif // QUEUE_INMEMORYQUEUESTORE_H
