// Copyright (C) 2024-2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Queued SQLite service for structured posting history.
//
//========================================================================

#ifndef POSTHISTORYSERVICE_H
#define POSTHISTORYSERVICE_H

#include "history/PostHistoryStore.h"
#include "tools/SourceMoves.h"

#include <QList>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QThread>
#include <functional>
#include <optional>

class QTextStream;

class PostHistoryWorker;

class PostHistoryService : public QObject
{
    Q_OBJECT

public:
    struct ResumeRow {
        qint64 postId = 0;
        QString name;
        QString status;
        QString state;
        int postedArticles = 0;
        int pendingArticles = 0;
        int failedArticles = 0;
        int unknownArticles = 0;
        QString reason;
    };

    struct HistorySnapshot {
        QList<PostHistoryStore::PostSummary> posts;
        QList<ResumeRow> resumeRows;
        QString error;
        int pageOffset = 0;
        int pageLimit = 0;
        bool hasPreviousPage = false;
        bool hasNextPage = false;
    };

    struct StatsSnapshot {
        QStringList groups;
        QList<PostHistoryStore::DayStats> days;
        QList<PostHistoryStore::GroupStats> groupStats;
        QList<PostHistoryStore::PostSummary> topPosts;
        QString error;
    };

    using HistorySnapshotCallback = std::function<void(const HistorySnapshot &)>;
    using StatsSnapshotCallback = std::function<void(const StatsSnapshot &)>;
    //! The other instances' lists, or nothing and why (lot C7b.4).
    using ForeignQueuesCallback =
        std::function<void(const std::optional<QList<queue::ForeignQueue>> &, const QString &)>;
    using DetailsCallback =
        std::function<void(bool, const PostHistoryStore::PostDetails &, const QString &)>;

    explicit PostHistoryService(const QString &dbPath = QString(),
                                bool storePasswords = true,
                                QObject *parent = nullptr);
    ~PostHistoryService() override;

    void configure(const QString &dbPath, bool storePasswords);
    //! See PostHistoryStore::databaseFile() (lot C6.2).
    QString databaseFile();
    //! Queue startup crash/resume cleanup on the history worker. Subsequent
    //! queued snapshots run after it, without blocking the GUI thread.
    void prepareForUse();
    bool initialize(QString *error = nullptr);
    bool markPostCrashedArticlesUnknown(QString *error = nullptr);
    bool cleanupInvalidResumePosts(QString *error = nullptr);

    qint64 createPost(const PostHistoryStore::PostRecord &record, QString *error = nullptr);
    qint64 createPost(const PostHistoryStore::PostRecord &record,
                      const PostHistoryStore::PostInfo &info,
                      const QMap<QString, MetaValue> &meta,
                      QString *error = nullptr);
    bool markPostStarted(qint64 postId, QString *error = nullptr);
    bool setRunScratchNzb(const QString &runId,
                          const QString &path,
                          const QString &identityJson,
                          QString *error = nullptr);
    //! Runs @p work on the history store, on its worker, and waits for it (lot
    //! C6.6b): what claims, normalizes and restores a queue at start-up. False
    //! when there is no worker.
    bool runOnStore(const std::function<void(PostHistoryStore &)> &work);
    //! preparationrecovery::recover() of @p postId on the worker (lot C6.5):
    //! @p released tells it is nobody's again. False when the history failed.
    bool recoverPost(qint64 postId, bool *released, QString *error = nullptr);
    //! See PostHistoryStore::refuseForeignPost(): false for a post a newer
    //! ngPost left, or when the history failed.
    bool refuseForeignPost(qint64 postId, QString *error = nullptr);
    //! See PostHistoryStore::placeHeldByNewer().
    std::optional<qint64> placeHeldByNewer(const QString &path,
                                           bool tree,
                                           bool destructive,
                                           QString *error = nullptr);
    //! See PostHistoryStore::manifestIntact() (lot C6.4).
    std::optional<bool> manifestIntact(qint64 postId, QString *error = nullptr);
    //! See PostHistoryStore::restoreFacts() (lot C6.4), read on the worker.
    std::optional<queue::RestoreFacts> restoreFacts(qint64 postId, QString *error = nullptr);
    //! See PostHistoryStore::deliverableFacts() (lot C6.5).
    std::optional<PostHistoryStore::DeliverableFacts> deliverableFacts(qint64 postId,
                                                                       const QString &runId,
                                                                       QString *error = nullptr);
    //! See PostHistoryStore::sourceInventory() and sourcesInUse() (lot C5.11).
    QList<PostHistoryStore::InventoryEntry> sourceInventory(qint64 postId,
                                                            QString *error = nullptr);
    bool sourcesInUse(qint64 postId,
                      const QString &postedSet,
                      bool *inUse,
                      QString *error = nullptr);
    //! See PostHistoryStore::recordOutputIdentity() (lot C5.11).
    bool recordOutputIdentity(qint64 postId,
                              const QString &role,
                              const QString &path,
                              const QString &identityJson,
                              QString *error = nullptr);
    //! See PostHistoryStore::recordRunHeader() and runHeaders() (lot C5.10).
    bool recordRunHeader(qint64 postId,
                         const PostHistoryStore::RunHeader &header,
                         QString *error = nullptr);
    QList<PostHistoryStore::RunHeader> runHeaders(qint64 postId, QString *error = nullptr);
    //! See PostHistoryStore::runScratches() (lot C6.5).
    QList<PostHistoryStore::RunHeader> runScratches(qint64 postId, QString *error = nullptr);
    //! What the history already holds of @p postId, without waiting for the
    //! confirmations other transfers still have on their way (lot C6.5).
    bool loadRecordedPostInfo(qint64 postId,
                              PostHistoryStore::PostInfoRecord *record,
                              QString *error = nullptr);
    std::optional<PostHistoryStore::NzbPublication> nzbPublication(qint64 postId,
                                                                   QString *error = nullptr);
    bool markTransferManifestComplete(qint64 postId, QString *error = nullptr);
    //! The complete list of what a set prepared: the set becomes verified (lot C5.8).
    bool recordPreparedArtifacts(qint64 postId,
                                 const QString &runId,
                                 const QString &setId,
                                 const QList<PostHistoryStore::ArtifactRecord> &artifacts,
                                 QString *error = nullptr);
    //! The places of an artifact set, then its marker (lot C5.8, see PostHistoryStore).
    bool createArtifactSet(const PostHistoryStore::ArtifactSetPlan &plan, QString *error = nullptr);
    //! See PostHistoryStore::discardArtifactSet().
    bool discardArtifactSet(qint64 postId, const QString &setId, QString *error = nullptr);
    bool recordArtifactMarker(qint64 postId,
                              const QString &runId,
                              const QString &setId,
                              const QString &markerIdentityJson,
                              QString *error = nullptr);
    //! The supervision of a preparation tool (lot C5.6): written before the tool
    //! may run, then each step of its stop (PostHistoryStore::recordToolSupervision).
    bool recordToolSupervision(qint64 postId,
                               const QString &runId,
                               const QString &setId,
                               const QString &capability,
                               const QString &toolState,
                               const QString &toolIdentityJson,
                               QString *error = nullptr);
    //! The journaled moves of an obfuscation (lot C5.7, tools/SourceMoves),
    //! run on the history worker: the journal before and after each rename.
    sourcemoves::Result moveSourceOut(const sourcemoves::Run &run,
                                      int sequence,
                                      const QString &source,
                                      const QString &target);
    sourcemoves::Result moveSourceBack(qint64 postId, const QString &runId, int sequence);
    //! What the history holds of an artifact set (PostHistoryStore::artifactSet).
    std::optional<PostHistoryStore::ArtifactSetRecord> artifactSet(const QString &setId,
                                                                   QString *error = nullptr);
    bool updatePostNzbPath(qint64 postId, const QString &nzbPath, QString *error = nullptr);
    bool setPostSizeIfUnset(qint64 postId, qint64 sizeBytes, QString *error = nullptr);
    bool addActiveSeconds(qint64 postId, qint64 seconds, QString *error = nullptr);
    bool finalizePost(qint64 postId,
                      const QString &status,
                      const QString &avgSpeed,
                      qint64 activeSeconds,
                      QString *error = nullptr);
    bool setPostMeta(qint64 postId,
                     const QMap<QString, MetaValue> &meta,
                     QString *error = nullptr);
    bool loadPostInfoRecord(qint64 postId,
                            PostHistoryStore::PostInfoRecord *record,
                            QString *error = nullptr);
    bool updatePostStatus(qint64 postId,
                          const QString &status,
                          int nbFiles,
                          int nbArticles,
                          int nbFailedArticles,
                          qint64 sizeBytes,
                          const QString &avgSpeed,
                          QString *error = nullptr);
    bool markPostResuming(qint64 postId, QString *error = nullptr);
    bool setPostAbandoned(qint64 postId, QString *error = nullptr);
    bool purgeResumeData(qint64 postId, QString *error = nullptr);
    bool purgePassword(qint64 postId, QString *error = nullptr);
    bool deletePost(qint64 postId, QString *error = nullptr);

    qint64 upsertFile(const PostHistoryStore::FileRecord &record, QString *error = nullptr);
    void enqueueUpdateFileStatus(qint64 fileId, const QString &status);

    //! \a bytes is the slice of the source file the article carries;
    //! \a bodyBytes its size once yEnc encoded, i.e. what the nzb advertises.
    void enqueueArticlePosting(qint64 fileId,
                               int part,
                               const QString &msgId,
                               int attemptNo,
                               qint64 pos,
                               qint64 bytes,
                               qint64 bodyBytes = 0);
    void enqueueArticlePosted(qint64 fileId,
                              int part,
                              const QString &msgId,
                              qint64 pos,
                              qint64 bytes,
                              qint64 bodyBytes = 0);
    void enqueueArticleFailed(qint64 fileId,
                              int part,
                              const QString &msgId,
                              const QString &reason,
                              qint64 pos,
                              qint64 bytes,
                              qint64 bodyBytes = 0);
    void enqueueArticleUnknown(qint64 fileId,
                               int part,
                               const QString &msgId,
                               const QString &reason,
                               qint64 pos,
                               qint64 bytes,
                               qint64 bodyBytes = 0);
    //! One try of the same, without waiting (lot C6.5): @p done is called on
    //! this service's thread once the worker tried; never if @p context is gone.
    void flushLater(QObject *context,
                    const std::function<void(bool ok, const QString &error)> &done);
    bool flush(QString *error = nullptr);

    // Queue manager (plan_queue.md §5.5): run on the worker, waited for.
    void setOwnerId(const QString &ownerId);
    queue::QueueCommit commitQueueTransaction(const queue::QueueTransaction &transaction);
    std::optional<queue::QueueSnapshot> loadQueueSnapshot(const QString &queueId,
                                                          QString *error = nullptr);
    QHash<QString, int> queueIds(QString *error = nullptr);

    bool loadPostDetails(qint64 postId,
                         PostHistoryStore::PostDetails *details,
                         QString *error = nullptr);
    bool checkResume(qint64 postId, ResumeRow *row, QString *error = nullptr);

    QList<PostHistoryStore::PostSummary> listPosts(const PostHistoryStore::ListFilter &filter,
                                                   QString *error = nullptr);
    QList<PostHistoryStore::PostSummary> resumeCandidates(QString *error = nullptr);

    bool exportCsv(QTextStream &stream, bool includePasswords, QString *error = nullptr);
    bool importLegacyCsv(const QString &path, QString *error = nullptr);

    bool regenerateNzb(qint64 postId,
                       QTextStream &stream,
                       bool includePassword,
                       QStringList *warnings,
                       QString *error = nullptr);
    bool regenerateNzbToFile(qint64 postId,
                             const QString &outPath,
                             bool includePassword,
                             QStringList *warnings,
                             QString *error = nullptr,
                             const QString &passwordOverride = QString());

    //! @p path, as the entry a rename replaces, reserved for writing under
    //! @p role by @p postId's run @p runId, still queued (lot C5.9d).
    bool reservePlace(qint64 postId,
                      const QString &runId,
                      const QString &role,
                      const QString &path,
                      QString *error = nullptr);
    //! Whether @p path still names the place @p postId holds under @p role.
    bool holdsPlace(qint64 postId,
                    const QString &role,
                    const QString &path,
                    QString *error = nullptr);

    //! What a publication may replace at its destination (lot C5.9c).
    enum class NzbReplace {
        Never, //!< nothing: a file there fails the publication
        Own,   //!< only the NZB this post last wrote there, unchanged since
        //! Overwriting allowed for a file there before this post: as Own where
        //! the history knows one it published there; none known (its first
        //! publication, or an NZB written without provenance by the historical
        //! engine or an earlier version), anything (reviews 84.1, 85.1; a proof
        //! by content is plan_queue.md H1).
        OwnWhereRecorded,
        Always //!< anything (overwriting allowed)
    };
    //! The NZB of a queued post, rebuilt from the history and published: written
    //! whole under a temporary name of its folder, made durable, its native
    //! identity recorded with its path, then given its name, replacing only
    //! what @p replace allows. What is there and may not be replaced stays
    //! intact, the publication fails and can be tried again. @p reservedOnly:
    //! only to the place the post holds a live NZB reservation for, checked
    //! right before writing (a queued post).
    bool publishNzb(qint64 postId,
                    const QString &outPath,
                    NzbReplace replace,
                    bool reservedOnly,
                    QStringList *warnings,
                    QString *error = nullptr,
                    const QString &passwordOverride = QString(),
                    bool *published = nullptr,   //!< our file took its name, confirmed or not
                    bool *storeFailed = nullptr, //!< the history, not the file, failed
                    bool flushFirst = true);     //!< pending confirmations written first

    // The request*() reads run on the worker and answer through this service:
    // @p receiver must live in this service's thread (the GUI's, review 135.4),
    // and @p callback runs there, never once @p receiver is gone. A receiver
    // of another thread is refused: nothing is read, nothing is called.
    void requestHistorySnapshot(const PostHistoryStore::ListFilter &filter,
                                const QSet<qint64> &ignoredResumeIds,
                                QObject *receiver,
                                const HistorySnapshotCallback &callback);
    void requestStatsSnapshot(const QString &dateFrom,
                              const QString &dateTo,
                              const QString &groupFilter,
                              QObject *receiver,
                              const StatsSnapshotCallback &callback);
    void requestPostDetails(qint64 postId, QObject *receiver, const DetailsCallback &callback);
    //! PostHistoryStore::foreignQueues on the worker, answered as above.
    void requestForeignQueues(const QString &localQueueId,
                              QObject *receiver,
                              const ForeignQueuesCallback &callback);

signals:
    void error(QString msg);
    //! Emitted after the queued startup cleanup; true means a later posting
    //! action does not need to repeat it synchronously.
    void prepared(bool ok);

private:
    using ArticleKind = PostHistoryStore::ArticleEvent::Kind;

    //! @p receiver can be answered: it lives in this service's thread.
    bool receivable(const QObject *receiver) const;
    template<typename Func>
    void _invokeQueued(Func func);
    //! Queues the outcome of one article: the three enqueueArticle*() differ
    //! only in \a kind (and a posted article carries no \a reason).
    void _enqueueArticleEvent(ArticleKind kind,
                              qint64 fileId,
                              int part,
                              const QString &msgId,
                              const QString &reason,
                              qint64 pos,
                              qint64 bytes,
                              qint64 bodyBytes);

    template <typename Func>
    bool _invokeBlocking(const Func &func);

    PostHistoryWorker *_worker;
    QThread _thread;
};

#endif // POSTHISTORYSERVICE_H
