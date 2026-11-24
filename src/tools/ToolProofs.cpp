// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "tools/ToolProofs.h"

#include "history/PostHistoryStore.h"
#include "tools/ExternalToolProcess.h"

namespace toolproofs
{

Settlement settle(PostHistoryStore &store, qint64 postId, QString *error)
{
    Settlement settlement;
    QString err;
    const QStringList sets = store.artifactSetIds(postId, &err);
    for (const QString &setId : sets) {
        const auto set = store.artifactSet(setId, &err);
        if (!set || set->toolIdentityJson.isEmpty() || PostHistoryStore::toolStopProven(*set)
            || set->toolState == QLatin1String("exited"))
            continue;
        switch (ExternalToolProcess::proofState(set->toolIdentityJson)) {
        case ExternalToolProcess::State::StoppedVerified:
            if (store.recordToolProof(postId, setId, set->toolIdentityJson, &err))
                ++settlement.proven;
            else
                ++settlement.unrecorded;
            break;
        case ExternalToolProcess::State::Running: ++settlement.running; break;
        default: ++settlement.unproven; break;
        }
    }
    if (error)
        *error = err;
    return settlement;
}

} // namespace toolproofs
