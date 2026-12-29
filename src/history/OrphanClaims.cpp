// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "history/OrphanClaims.h"

#include "history/PostHistoryStore.h"
#include "queue/OwnerLock.h"

#include <QLockFile>

#include <algorithm>
#include <memory>
#include <optional>
#include <vector>

namespace orphanclaims
{

namespace
{

//! A queue a gone owner left, and when its first entry was enqueued.
struct Lot
{
    QString queueId;
    QString owner;
    QString first;
};

//! Every owner the history names, ours aside, probed: the ones proven gone
//! in @p gone, their locks held in @p guards until the end of the claim.
void probeOwners(const QStringList &owners,
                 const QString &self,
                 const QString &lockSpace,
                 Result &result,
                 std::vector<std::unique_ptr<QLockFile>> &guards,
                 QStringList &gone)
{
    for (const QString &owner : owners) {
        if (owner == self)
            continue;
        if (!queue::OwnerLock::isValidOwnerId(owner)) {
            result.uncertain << owner; // never a file name built from it
            continue;
        }
        std::unique_ptr<QLockFile> guard;
        switch (queue::OwnerLock::probe(lockSpace, owner, &guard)) {
        case queue::OwnerLock::Vitality::Alive: result.alive << owner; continue;
        case queue::OwnerLock::Vitality::Unknown: result.uncertain << owner; continue;
        case queue::OwnerLock::Vitality::Dead: break;
        }
        guards.push_back(std::move(guard));
        gone << owner;
    }
}

//! The lots of owners @p gone, found together, imported together, the oldest
//! first (plan_queue.md §5.1), each in its own order; false on a failure.
bool claimLots(PostHistoryStore &store,
               const QStringList &gone,
               const QString &toQueueId,
               queue::Domain sessionDomain,
               Result &result)
{
    QString error;
    QList<Lot> lots;
    for (const QString &owner : gone) {
        const auto queues = store.queuesOwnedBy(owner, &error);
        if (!queues) {
            result.error = error;
            return false;
        }
        for (const QString &queueId : *queues) {
            const auto first = store.queueFirstEnqueued(queueId, &error);
            if (!first) {
                result.error = error;
                return false;
            }
            lots << Lot{ queueId, owner, *first };
        }
    }
    std::sort(lots.begin(), lots.end(), [](const Lot &a, const Lot &b) {
        return a.first != b.first ? a.first < b.first : a.queueId < b.queueId;
    });
    for (const Lot &lot : std::as_const(lots)) {
        int intents = 0;
        const int entries = store.claimQueue(lot.queueId,
                                             lot.owner,
                                             toQueueId,
                                             store.ownerId(),
                                             sessionDomain,
                                             &error,
                                             &intents);
        if (entries < 0) {
            result.error = error;
            return false;
        }
        ++result.queues;
        result.entries += entries;
        result.abandonedIntents += intents;
    }
    return true;
}

//! Every queue left behind, those set aside too, as one lot.
bool takeEverything(PostHistoryStore &store,
                    const QStringList &gone,
                    const QString &toQueueId,
                    Result &result)
{
    queue::LeftQueuesTaken taken;
    if (!store.takeLeftQueues(gone, result.alive, toQueueId, &taken, &result.error))
        return false;
    result.queues = taken.queues;
    result.entries = static_cast<int>(taken.posts.size());
    result.abandonedIntents = taken.abandonedIntents;
    result.posts = taken.posts;
    result.left = taken.left;
    return true;
}

//! claim(), or claimEverything() without a @p sessionDomain.
Result claimLeft(PostHistoryStore &store,
                 const QString &lockSpace,
                 const QString &toQueueId,
                 std::optional<queue::Domain> sessionDomain)
{
    Result result;
    const QString self = store.ownerId();
    // One path for SQLite and for the locks: a database read under one name,
    // its owners probed under another, could take a live owner for gone. The
    // store opened first: until then, its name is only the one configured.
    QString error;
    if (!store.initialize(&error)) {
        result.error = error;
        return result;
    }
    if (store.dbPath() != lockSpace) {
        result.error = QStringLiteral("lock_space_mismatch: %1 is opened, %2 is locked")
                           .arg(store.dbPath(), lockSpace);
        return result;
    }
    const auto owners = store.historyOwners(&error);
    if (!owners) {
        result.error = error;
        return result;
    }
    // Every owner proven gone first, its lock held until the end.
    std::vector<std::unique_ptr<QLockFile>> guards;
    QStringList gone;
    probeOwners(*owners, self, lockSpace, result, guards, gone);
    if (!(sessionDomain ? claimLots(store, gone, toQueueId, *sessionDomain, result)
                        : takeEverything(store, gone, toQueueId, result)))
        return result;
    for (const QString &owner : std::as_const(gone)) {
        const int journals = store.claimOrphanPosts(owner, self, &error);
        if (journals < 0) {
            result.error = error;
            return result;
        }
        result.journals += journals;
    }
    const int ownerless = store.claimOwnerlessPosts(self, &error);
    if (ownerless < 0) {
        result.error = error;
        return result;
    }
    result.ownerless = ownerless;
    result.journals += ownerless;
    // Never claimed for that, nor cleaned: only said (lot C6.3).
    const auto unknown = store.unknownRetentionSets(&error);
    if (!unknown) {
        result.error = error;
        return result;
    }
    result.retentionUnknown = *unknown;
    return result;
}

} // namespace

Result claim(PostHistoryStore &store,
             const QString &lockSpace,
             const QString &toQueueId,
             queue::Domain sessionDomain)
{
    return claimLeft(store, lockSpace, toQueueId, sessionDomain);
}

Result claimEverything(PostHistoryStore &store, const QString &lockSpace, const QString &toQueueId)
{
    return claimLeft(store, lockSpace, toQueueId, std::nullopt);
}

queue::QueueEditReport edit(const QString &database, const queue::QueueEdit &edit)
{
    using Report = queue::QueueEditReport;
    QString error;
    const auto failed = [&error] {
        Report report;
        report.refusal = Report::Refusal::History;
        report.error = error;
        return report;
    };
    PostHistoryStore store(database);
    store.openExistingOnly();
    if (!store.initialize(&error))
        return failed();
    queue::OwnerLock self(store.dbPath());
    if (!self.acquire(&error))
        return failed();
    store.setOwnerId(self.ownerId());
    const auto owners = store.queueOwners(edit.all ? QList<qint64>() : edit.ids, &error);
    if (!owners)
        return failed();
    // Held until what is changed is committed: no ngPost starting meanwhile
    // takes those queues up.
    std::vector<std::unique_ptr<QLockFile>> guards;
    QStringList gone;
    Result probed;
    probeOwners(*owners, self.ownerId(), store.dbPath(), probed, guards, gone);
    Report report;
    if (!store.editLeftQueues(edit, gone, probed.alive, &report, &error)
        && report.refusal == Report::Refusal::None)
        return failed();
    return report;
}

} // namespace orphanclaims
