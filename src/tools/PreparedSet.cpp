// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "tools/PreparedSet.h"

#include "tools/PreparationWorkspace.h"
#include "utils/NativeFileIdentity.h"

namespace preparedset
{

QString refusal(const PostHistoryStore::ArtifactSetRecord &set,
                qint64 postId,
                const std::function<bool(const QString &path)> &needed)
{
    if (set.state != QLatin1String("verified") || set.plan.postId != postId)
        return QStringLiteral("not a verified set of this post");
    const auto workspace = PreparationWorkspace::plan(set.plan.root, postId, set.plan.generation);
    if (!workspace || set.markerIdentityJson.isEmpty()
        || workspace->archiveDir != set.plan.archiveDir
        || workspace->verify(set.plan.setId, set.markerIdentityJson)
            != PreparationWorkspace::Status::Ours)
        return QStringLiteral("its folder is no longer provably its own");
    for (const PostHistoryStore::ArtifactRecord &artifact : set.artifacts) {
        if (!artifact.publish || (needed && !needed(artifact.path)))
            continue;
        NativeFileIdentity now;
        const auto recorded = NativeFileIdentity::fromJson(artifact.identityJson);
        if (!recorded
            || NativeFileIdentity::probe(artifact.path, &now)
                != NativeFileIdentity::Presence::Present
            || now.directory || now.link || !now.unchanged(*recorded))
            return artifact.path;
    }
    return {};
}

} // namespace preparedset
