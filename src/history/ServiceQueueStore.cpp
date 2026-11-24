// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
// ServiceQueueStore: see HistoryQueueStore.h. Kept apart so that tests of the
// SQL side link without the history worker.

#include "history/HistoryQueueStore.h"

#include "history/PostHistoryService.h"

using namespace queue;

QueueCommit ServiceQueueStore::commit(const QueueTransaction &transaction)
{
    return _service->commitQueueTransaction(transaction);
}

std::optional<QueueSnapshot> ServiceQueueStore::loadSnapshot(const QString &queueId,
                                                             QString *error) const
{
    return _service->loadQueueSnapshot(queueId, error);
}
