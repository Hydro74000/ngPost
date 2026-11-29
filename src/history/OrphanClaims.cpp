// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "history/OrphanClaims.h"

#include "history/PostHistoryStore.h"
#include "queue/OwnerLock.h"

#include <QLockFile>

#include <memory>

namespace orphanclaims
{

Result claim(PostHistoryStore &store,
             const QString &lockSpace,
             const QString &toQueueId,
             queue::Domain sessionDomain)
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
    for (const QString &owner : *owners) {
        if (owner == self)
            continue;
        if (!queue::OwnerLock::isValidOwnerId(owner)) {
            result.uncertain << owner; // never a file name built from it
            continue;
        }
        std::unique_ptr<QLockFile> guard; // held until this owner is claimed
        switch (queue::OwnerLock::probe(lockSpace, owner, &guard)) {
        case queue::OwnerLock::Vitality::Alive: result.alive << owner; continue;
        case queue::OwnerLock::Vitality::Unknown: result.uncertain << owner; continue;
        case queue::OwnerLock::Vitality::Dead: break;
        }
        const auto queues = store.queuesOwnedBy(owner, &error);
        if (!queues) {
            result.error = error;
            return result;
        }
        for (const QString &queueId : *queues) {
            const int entries = store.claimQueue(queueId,
                                                 owner,
                                                 toQueueId,
                                                 self,
                                                 sessionDomain,
                                                 &error);
            if (entries < 0) {
                result.error = error;
                return result;
            }
            ++result.queues;
            result.entries += entries;
        }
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

} // namespace orphanclaims
