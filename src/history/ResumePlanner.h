// Copyright (C) 2024-2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Resume candidate classification.
//
//========================================================================

#ifndef RESUMEPLANNER_H
#define RESUMEPLANNER_H

#include "PostingJobOptions.h"
#include "history/NzbSecret.h"
#include "history/PostHistoryStore.h"

#include <QCoreApplication>
#include <QFileInfoList>

#include <string>

class ResumePlanner
{
    Q_DECLARE_TR_FUNCTIONS(ResumePlanner)

public:
    enum class ResumeState {
        NotResumable,
        PartiallyResumable,
        Resumable,
        //! Everything posted, never finalized: only its NZB is left to publish
        //! (lot C6.5), by the queue engine alone.
        FinalizationOnly
    };

    struct Decision {
        qint64 postId = 0;
        ResumeState state = ResumeState::NotResumable;
        QString reason;
        int postedArticles = 0;
        int pendingArticles = 0;
        int failedArticles = 0;
        int unknownArticles = 0;
    };

    //! What is left to re-post, and what can no longer be re-posted.
    struct JobPlan {
        QFileInfoList files;
        QMap<QString, PostingJobResumeFileState> statesByPath;
        QStringList unavailableSources; //!< sources gone, resized or touched since
        //! Files an earlier run posted whole: path, number of articles.
        QMap<QString, uint> completedFiles;
    };

    explicit ResumePlanner(PostHistoryStore *store);

    Decision check(qint64 postId, QString *error = nullptr);

    //! Files with at least one article left to post, skipping the sources that
    //! no longer match what was posted.
    static JobPlan buildJobPlan(const PostHistoryStore::PostDetails &details);

    //! Options of a resumed post. Two kinds of settings must not be confused:
    //!  - ORDERS (doCompress, doPar2) stay false: the archive and the par2
    //!    volumes already exist on disk, replaying them would rebuild them out
    //!    of the leftovers;
    //!  - SETTINGS of the original post (obfuscation, poster, groups) are
    //!    replayed from the history, because the current globals may well have
    //!    changed since that post was made.
    //! What the original post did is carried separately, as plain facts, for
    //! whoever needs to describe the post rather than redo it.
    //! The historical engine's: an unstored password is read from whatever NZB
    //! sits at @p nzbPath.
    static PostingJobOptions jobOptions(PostingJobOptions base,
                                        const PostHistoryStore::PostDetails &details,
                                        const QString &nzbPath,
                                        const QList<QString> &groups,
                                        const JobPlan &plan,
                                        const std::string &fallbackFrom);
    //! A queued post's (lot C5.10): an unstored password is read back only from
    //! @p secretFiles, files provably its own (nzbsecret::read), never from the
    //! NZB path alone; none of them fit, the resume is left without it.
    static PostingJobOptions queuedJobOptions(PostingJobOptions base,
                                              const PostHistoryStore::PostDetails &details,
                                              const QString &nzbPath,
                                              const QList<QString> &groups,
                                              const JobPlan &plan,
                                              const std::string &fallbackFrom,
                                              const QList<nzbsecret::Candidate> &secretFiles);

private:
    static PostingJobOptions _jobOptions(PostingJobOptions base,
                                         const PostHistoryStore::PostDetails &details,
                                         const QString &nzbPath,
                                         const QList<QString> &groups,
                                         const JobPlan &plan,
                                         const std::string &fallbackFrom,
                                         const QList<nzbsecret::Candidate> *secretFiles);
    //! Everything posted: finalization only, or why not (lot C6.5).
    void _decideFinalizationOnly(const PostHistoryStore::PostDetails &details,
                                 Decision *decision,
                                 QString *error);

    PostHistoryStore *_store;
};

#endif // RESUMEPLANNER_H
