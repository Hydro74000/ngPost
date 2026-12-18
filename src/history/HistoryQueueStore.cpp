// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "history/HistoryQueueStore.h"

#include "history/PostHistoryStore.h"

using namespace queue;

QueueCommit HistoryQueueStore::commit(const QueueTransaction &transaction)
{
    return _store->commitQueueTransaction(transaction);
}

std::optional<QueueSnapshot> HistoryQueueStore::loadSnapshot(const QString &queueId,
                                                             QString *error) const
{
    return _store->loadQueueSnapshot(queueId, error);
}
