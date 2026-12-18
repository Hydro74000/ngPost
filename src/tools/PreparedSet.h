// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Whether a prepared set can be posted from as its history recorded it
// (lot C6.4, from the activation check of lot C5.8): verified, of its post,
// its folder provably its own, and every published file it lists still the
// very one recorded. A queue taken up again asks before calling an entry
// Prepared; an activation asks again before anything is sent. A resume asks
// only for the files it still posts from.
//
//========================================================================

#ifndef TOOLS_PREPAREDSET_H
#define TOOLS_PREPAREDSET_H

#include "history/PostHistoryStore.h"

#include <QString>

#include <functional>

namespace preparedset
{

//! Why @p set cannot be posted from for @p postId, or empty when it can.
//! @p needed, when given, says which published files must be checked.
QString refusal(const PostHistoryStore::ArtifactSetRecord &set,
                qint64 postId,
                const std::function<bool(const QString &path)> &needed = {});

} // namespace preparedset

#endif // TOOLS_PREPAREDSET_H
