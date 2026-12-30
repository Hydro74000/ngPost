// Copyright (C) 2024-2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Structured posting history for ngPost.
//
//========================================================================

#ifndef POSTHISTORYSTORE_H
#define POSTHISTORYSTORE_H

#include "history/HistoryUpgrade.h"
#include "postinfo/PostInfoData.h"
#include "queue/ForeignQueues.h"
#include "queue/QueueTypes.h"

#include <QDateTime>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>

class QSqlDatabase;
class QSqlQuery;
class QTextStream;
struct PostingJobOptions;
struct PersistedQueueOptions;

#include <QHash>
#include <functional>
#include <optional>

namespace queue
{
struct QueueEntry;
struct QueueTransaction;
struct SwitchGuard;
struct QueueSnapshot;
struct QueueEdit;
struct QueueEditReport;
struct LeftQueuesTaken;
struct RunOutcome;
struct AttemptResult;
struct FinalizationStep;
struct QueueCommit;
struct PostNowIntent;
struct RestoreFacts;
enum class Domain;
}

class PostHistoryStore
{
public:
    struct PostRecord
    {
        QString nzbName;
        QString nzbPath;
        QString rarName;
        QString rarPass;
        QString passwordOrigin;
        QString from;
        QStringList groups;
        bool hasPassword = false;
        bool doCompress = false;
        bool doPar2 = false;
        bool obfuscateArticles = false;
        bool obfuscateFileName = false;
    };

    struct FileRecord
    {
        qint64 postId = 0;
        int ordinal = 0;
        QString originalPath;
        QString postedName;
        qint64 sizeBytes = 0;
        qint64 mtimeEpoch = 0;
        int totalArticles = 0;
        QStringList groups;
        QString status = QStringLiteral("pending");
    };

    struct ArticleRecord
    {
        qint64 fileId = 0;
        int part = 0;
        qint64 pos = 0;
        qint64 bytes = 0;     //!< slice of the SOURCE file this article carries
        qint64 bodyBytes = 0; //!< size of the posted article once yEnc encoded
        QString status = QStringLiteral("pending");
        QString msgId;
        QString error;
    };

    struct ArticleEvent
    {
        enum class Kind {
            Posting,
            Posted,
            Failed,
            Unknown
        };

        Kind kind = Kind::Posted;
        qint64 fileId = 0;
        int part = 0;
        qint64 pos = 0;
        qint64 bytes = 0;     //!< slice of the SOURCE file this article carries
        qint64 bodyBytes = 0; //!< size of the posted article once yEnc encoded
        int attemptNo = 0;
        QString msgId;
        QString error;
    };

    struct PostSummary
    {
        qint64 id = 0;
        QString nzbName;
        QString nzbPath;
        QString status;
        QString groups;
        QString createdAt;
        QString finishedAt;
        QString avgSpeed;
        qint64 sizeBytes = 0;
        int nbFiles = 0;
        int nbArticles = 0;
        int nbFailedArticles = 0;
        bool hasPassword = false;
        bool passwordStored = false;
        bool resumable = false;
        QString resumeReason;
        //! Marked by a newer ngPost (posts.min_schema): shown, never changed here.
        bool foreign = false;
    };

    struct FileSummary
    {
        qint64 id = 0;
        int ordinal = 0;
        QString originalPath;
        QString postedName;
        qint64 sizeBytes = 0;
        qint64 mtimeEpoch = 0;
        int totalArticles = 0;
        QString groups;
        QString status;
    };

    struct ArticleSummary
    {
        qint64 fileId = 0;
        int part = 0;
        //! pos/bytes describe the slice of the SOURCE file. They are what
        //! resolveArticleSizeBytes() reconstructs the configured article size
        //! from, so they must stay the decoded sizes.
        qint64 pos = 0;
        qint64 bytes = 0;
        //! Size of the article as the server stores it (yEnc encoded body).
        //! This -- not `bytes` -- is what an nzb <segment bytes> must carry.
        //! 0 on rows written before schema v4.
        qint64 bodyBytes = 0;
        QString msgId;
        QString status;
    };

    struct PostDetails
    {
        PostSummary post;
        QString nzbPath;
        QString rarName;
        QString rarPass;
        QString passwordOrigin;
        QString from;
        //! How the original post was made. A resume must replay the obfuscation
        //! (it changes the poster and the group policy), but must NOT replay
        //! doCompress/doPar2: those are orders, and the archive already exists.
        bool obfuscateArticles = false;
        bool obfuscateFileName = false;
        bool doCompress = false;
        bool doPar2 = false;
        //! par2 percentage of the original post, < 0 when it had none. Read
        //! from post_info, so it stays -1 for a post made before that table.
        int par2Pct = -1;
        //! Effective payload bytes per article of the original attempt. When
        //! an older row has no stored value, loadPostDetails() derives it only
        //! if the recorded part boundaries prove one unambiguous value.
        qint64 articleSizeBytes = -1;
        //! Distinguishes a legacy row with no value from a current row whose
        //! stored boundary exists but contradicts its file/article records.
        bool articleSizeWasStored = false;
        //! Its transfer manifest was engaged (lot C6.4)...
        bool manifestEngaged = false;
        //! ...with that many files, -1 when not known.
        int engagedFiles = -1;
        QList<FileSummary> files;
        QMap<qint64, QList<ArticleSummary>> articlesByFile;
    };

    //! Facts about a post that the aggregates of `posts` cannot express.
    //! Negative or empty means "not recorded", which is how posts made before
    //! this table existed come back.
    struct PostInfo
    {
        int par2Pct = -1;             //!< < 0: no par2 at all
        qint64 postSizeBytes = -1;    //!< archive + parity, copied .nfo excluded
        qint64 activeSeconds = -1;    //!< transfer time, cumulated over resumes
        qint64 articleSizeBytes = -1; //!< payload bytes per Usenet article
        QString sourcePath;           //!< raw input path, before folder expansion
        QString originalName;
        QString appVersion;
    };

    //! Everything needed to describe a post, without loading its files and
    //! articles: a post info file needs none of those, and a large post has
    //! hundreds of thousands of article rows.
    struct PostInfoRecord
    {
        PostSummary post;
        PostInfo info;
        QString nzbPath;
        QString rarName;
        QString rarPass;
        QString from;
        QString startedAt;        //!< ISO 8601 UTC, empty while the transfer has not begun
        int nbArticlesPosted = 0; //!< rows whose persisted status is exactly "posted"
        QMap<QString, MetaValue> meta;
        //! Posted artifacts, loaded without their article rows. They are used
        //! as overwrite guards by historical exports.
        QStringList filePaths;
        //! True when the row predates post_info: the missing facts are then
        //! rendered empty rather than guessed.
        bool partial = false;

        //! Converts to what the template engine consumes, turning the UTC of
        //! the database into local time.
        PostInfoData toPostInfoData() const;
    };

    //! Filter struct for listPosts(). All fields are optional (empty = no filter).
    struct ListFilter
    {
        QString status;
        QString search;
        QString group;
        bool onlyWithPassword = false;
        bool onlyWithErrors = false;
        QString dateFrom; //!< ISO date "YYYY-MM-DD"
        QString dateTo;   //!< ISO date "YYYY-MM-DD"
        int limit = 0;    //!< <= 0 means unlimited
        int offset = 0;   //!< ignored when limit <= 0
    };

    //! Aggregated stats for one calendar day.
    struct DayStats
    {
        QString date; //!< "YYYY-MM-DD"
        int nbPosts = 0;
        int nbFailed = 0;     //!< articles
        int nbIncomplete = 0; //!< posts that ended without all their articles
        int nbSucceeded = 0;  //!< posts
        qint64 totalBytes = 0;
        double avgSpeedBps = 0.0;
    };

    //! Aggregated stats per newsgroup.
    struct GroupStats
    {
        QString group;
        int nbPosts = 0;
        qint64 totalBytes = 0;
    };

    explicit PostHistoryStore(const QString &dbPath = QString(), bool storePasswords = true);
    ~PostHistoryStore();

#ifdef NGPOST_TESTING
    //! Shorten lock-contention tests without changing the production timeout.
    static void setBusyTimeoutForTest(int milliseconds);
    static void resetBusyTimeoutForTest();
#endif

    void configure(const QString &dbPath, bool storePasswords);
    void closeConnection();
    //! The database file as SQLite opened it, once initialized (lot C6.2):
    //! the name the queue's locks live by. Before, as configured.
    QString dbPath() const;
    //! dbPath() once initialized on a file SQLite named; empty for a database
    //! kept in no file, or not opened yet. What a queue needs (lot C6.2).
    QString databaseFile() const;
    bool storePasswords() const;

    bool initialize(QString *error = nullptr);

    //! Compatibility/legacy insertion. No post_info row is invented: callers
    //! that cannot provide the newer facts get a deliberately partial record.
    qint64 createPost(const PostRecord &record, QString *error = nullptr);
    //! Same, plus the facts and the metadata of the post, all in one
    //! transaction so a post never exists without them.
    qint64 createPost(const PostRecord &record,
                      const PostInfo &info,
                      const QMap<QString, MetaValue> &meta,
                      QString *error = nullptr);

    //! Records when the transfer really started. Does nothing if it is already
    //! set: a resume must not rewrite the date of the original post.
    bool markPostStarted(qint64 postId, QString *error = nullptr);

    //! The nzb can be renamed to <name>_1.nzb when the first one already
    //! exists, after the history row was created. Keeps path and name in sync.
    bool updatePostNzbPath(qint64 postId, const QString &nzbPath, QString *error = nullptr);

    //! Written once, by the first attempt. A resume only handles the leftovers,
    //! so letting it write here would shrink the size of the whole post.
    bool setPostSizeIfUnset(qint64 postId, qint64 sizeBytes, QString *error = nullptr);

    //! Adds to the transfer time already recorded, so resumes accumulate.
    bool addActiveSeconds(qint64 postId, qint64 seconds, QString *error = nullptr);

    //! Terminal state of one attempt: the status and the time it took, written
    //! together so a crash in between cannot leave one without the other.
    bool finalizePost(qint64 postId,
                      const QString &status,
                      const QString &avgSpeed,
                      qint64 activeSeconds,
                      QString *error = nullptr);

    //! Upsert of the user metadata. The reserved key "password" is refused: it
    //! is a secret, handled like the archive password, not a metadata.
    bool setPostMeta(qint64 postId, const QMap<QString, MetaValue> &meta, QString *error = nullptr);

    bool loadPostInfoRecord(qint64 postId, PostInfoRecord *record, QString *error = nullptr);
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

    qint64 upsertFile(const FileRecord &record, QString *error = nullptr);
    bool updateFileStatus(qint64 fileId, const QString &status, QString *error = nullptr);
    bool upsertArticle(const ArticleRecord &record, QString *error = nullptr);
    bool updateArticlePayload(qint64 fileId,
                              int part,
                              qint64 pos,
                              qint64 bytes,
                              QString *error = nullptr);
    bool markArticlePosting(qint64 fileId,
                            int part,
                            const QString &msgId,
                            int attemptNo,
                            QString *error = nullptr);
    bool markArticlePosting(qint64 fileId,
                            int part,
                            const QString &msgId,
                            int attemptNo,
                            qint64 pos,
                            qint64 bytes,
                            QString *error = nullptr);
    bool markArticlePosted(qint64 fileId, int part, const QString &msgId, QString *error = nullptr);
    bool markArticlePosted(qint64 fileId,
                           int part,
                           const QString &msgId,
                           qint64 pos,
                           qint64 bytes,
                           QString *error = nullptr);
    bool markArticleFailed(qint64 fileId,
                           int part,
                           const QString &msgId,
                           const QString &err,
                           QString *error = nullptr);
    bool markArticleFailed(qint64 fileId,
                           int part,
                           const QString &msgId,
                           const QString &err,
                           qint64 pos,
                           qint64 bytes,
                           QString *error = nullptr);
    bool markArticleUnknown(qint64 fileId,
                            int part,
                            const QString &msgId,
                            const QString &err,
                            QString *error = nullptr);
    bool markArticleUnknown(qint64 fileId,
                            int part,
                            const QString &msgId,
                            const QString &err,
                            qint64 pos,
                            qint64 bytes,
                            QString *error = nullptr);
    bool applyArticleEvents(const QList<ArticleEvent> &events, QString *error = nullptr);
    //! Normalize what crashed runs left, sparing the posts of live owners
    //! (liveOwners()).
    bool markPostCrashedArticlesUnknown(QString *error = nullptr);
    bool cleanupInvalidResumePosts(QString *error = nullptr);
    QStringList liveOwners() const;
    //! Where the run streams its NZB before the deliverable is published:
    //! recorded before its first article, so a recovery finds it.
    //! Where @p runId streams its NZB and, once created, the file it is
    //! (@p identityJson): removed by the publication only while it is that file.
    bool setRunScratchNzb(const QString &runId,
                          const QString &path,
                          const QString &identityJson,
                          QString *error = nullptr);

    //! What a queued run wrote before its first article (lot C5.10): the
    //! frozen witness of its NZB header, never written again, and the
    //! scratch the NZB streams into, each with its native identity.
    struct RunHeader
    {
        QString runId;
        QString headPath;
        QString headIdentityJson;
        QString scratchPath;
        QString scratchIdentityJson;
    };
    bool recordRunHeader(qint64 postId, const RunHeader &header, QString *error = nullptr);
    //! The headers the runs of @p postId recorded, latest first; a read cut
    //! short keeps what it read, and says so in @p error.
    QList<RunHeader> runHeaders(qint64 postId, QString *error = nullptr);
    //! Every run of @p postId whose scratch NZB is known by its identity, with
    //! or without a header witness (lot C6.5).
    QList<RunHeader> runScratches(qint64 postId, QString *error = nullptr);
    //! Every file and article of the transfer is recorded: from now on the post
    //! is resumed from this manifest, never prepared again.
    bool markTransferManifestComplete(qint64 postId, QString *error = nullptr);

    // Primary query with full filter support.
    QList<PostSummary> listPosts(const ListFilter &filter, QString *error = nullptr);
    bool hasPostsAfter(const ListFilter &filter, QString *error = nullptr);

    // Backward-compatible overload delegating to the primary.
    QList<PostSummary> listPosts(const QString &status = QString(),
                                 const QString &search = QString(),
                                 bool onlyWithPassword = false,
                                 QString *error = nullptr);

    QList<PostSummary> resumeCandidates(QString *error = nullptr);
    bool loadPostDetails(qint64 postId, PostDetails *details, QString *error = nullptr);

    // Stats queries.
    QList<DayStats> statsByDay(const QString &dateFrom = QString(),
                               const QString &dateTo = QString(),
                               const QString &group = QString(),
                               QString *error = nullptr);
    QList<GroupStats> statsByGroup(const QString &dateFrom = QString(),
                                   const QString &dateTo = QString(),
                                   QString *error = nullptr);
    QList<PostSummary> topPostsBySize(int n = 20, QString *error = nullptr);
    QStringList allGroups(QString *error = nullptr);

    bool exportCsv(QTextStream &stream, bool includePasswords, QString *error = nullptr);
    bool importLegacyCsv(const QString &path, QString *error = nullptr);

    //! Bump when the schema changes, and add the matching step in
    //! _migrateSchema(). v1: initial. v2: post_info/post_meta. v3: the frozen
    //! article-size boundary required for a byte-identical resume.
    //! Before any bump, read docs/history-schema-evolution.md: from v6 on, an
    //! older ngPost keeps working on a newer history that follows it.
    static constexpr int kSchemaVersion = 6;
    static constexpr int kQueueSchemaVersion = 6; //!< the first one with a queue
    //! The oldest ngPost, by its schema, that still opens a history this one
    //! wrote. One an older ngPost wrote is converted with the user's word only.
    static constexpr int kOldestReader = 6;

    // --- upgrade of an older history (history/HistoryUpgrade.h),
    // implemented in PostHistoryStoreUpgrade.cpp ---
    //! What converting the history at @p configured would take, read only:
    //! not a byte of it changes. Nothing, and an error, when unreadable.
    static std::optional<historyupgrade::Facts> upgradeFacts(const QString &configured,
                                                             QString *error = nullptr);
    //! Backs it up and converts it, as the user agreed to. May take a while:
    //! to be run off the GUI thread. No other connection may be open on it.
    static historyupgrade::Report upgrade(const historyupgrade::Request &request,
                                          const historyupgrade::StepFunction &onStep = {});
#ifdef NGPOST_TESTING
    //! initialize() converts without asking, as the tests of a schema need it.
    void agreeToUpgradeForTest() { _upgradeAgreed = true; }
#endif

    // --- forward compatibility, implemented in PostHistoryStoreCompat.cpp ---
    //! SQL condition on the posts row @p alias: a newer ngPost marked it as
    //! depending on what this version does not know (posts.min_schema).
    static QString foreignPostSql(const QString &alias);
    //! Whether post @p postId is such a post; nullopt on a failure.
    std::optional<bool> isForeignPost(qint64 postId, QString *error = nullptr);
    //! False, with a "foreign_post:" @p error, for such a post (or a failure).
    bool refuseForeignPost(qint64 postId, QString *error);
    //! Makes connection @p db refuse any change to such a post: TEMP triggers,
    //! this connection's own. False when they could not all be made.
    static bool installForeignGuards(QSqlDatabase &db, QString *error);
    //! Whether @p db has the column the guards read (a schema at v6 at least).
    static bool hasForeignMarker(QSqlDatabase &db);

    // --- queue manager (plan_queue.md §5), implemented in PostHistoryStoreQueue.cpp ---
    //! Identity of the process that owns what it admits (posts.owner_id).
    void setOwnerId(const QString &ownerId) { _ownerId = ownerId; }
    QString ownerId() const { return _ownerId; }
    //! Applies a whole queue transaction in one SQL transaction, or nothing.
    queue::QueueCommit commitQueueTransaction(const queue::QueueTransaction &transaction);
    //! See queue::QueueStore::loadSnapshot() (lot C6.1).
    std::optional<queue::QueueSnapshot> loadQueueSnapshot(const QString &queueId,
                                                          QString *error = nullptr);
    //! Start-up normalization of interrupted posts, limited to posts no live
    //! owner holds (legacy rows have none). A post still in a queue is never
    //! declared cancelled: its recovery decides from the facts.
    bool normalizeInterruptedPosts(const QStringList &liveOwners, QString *error = nullptr);
    //! The resume clean-up of start-up, with the same ownership limits.
    bool cleanupInvalidResumePosts(const QStringList &liveOwners, QString *error);
    //! Start-up normalization of the queue engine (lot C6.6b): only posts out
    //! of any queue, nobody's (legacy rows, posts let go of) and, with
    //! @p ownToo, this session's (taken over from owners gone); their owner is
    //! read again in the same transaction. Articles and attempts caught on
    //! their way become unknown, a post cut while posting resumable (files) or
    //! cancelled (none), invalid resumes cleaned. A queued post is left to its
    //! restoration, which interrupts its run once.
    bool normalizeAcquiredPosts(bool ownToo, QString *error = nullptr);
    //! Moves the entries of a dead owner's queue to @p toQueueId, this store's
    //! session, after its entries and in their own order: deferred ones stay
    //! deferred, the others go to @p sessionDomain; hands their posts, and only
    //! theirs, to @p toOwnerId. Refused whole (claim_conflict) unless every
    //! entry is still @p fromOwnerId's (lot C6.2). Its "post now" intent is
    //! abandoned. Returns the count, -1 on failure. The caller holds the dead
    //! owner's lock (OwnerLock::probe) until it returns.
    int claimQueue(const QString &fromQueueId,
                   const QString &fromOwnerId,
                   const QString &toQueueId,
                   const QString &toOwnerId,
                   queue::Domain sessionDomain,
                   QString *error = nullptr,
                   int *abandonedIntents = nullptr);
    //! What a dead owner left out of any queue (lot C6.2): a post with
    //! something still to recover (needsRecovery()) becomes @p toOwnerId's;
    //! its other posts become nobody's, their places let go with them.
    //! Returns how many were taken, or -1.
    int claimOrphanPosts(const QString &fromOwnerId,
                         const QString &toOwnerId,
                         QString *error = nullptr);
    //! Posts out of any queue that no session holds but that have something
    //! still to recover: this session's (lot C6.2). Returns the count, or -1.
    int claimOwnerlessPosts(const QString &toOwnerId, QString *error = nullptr);
    //! Runs @p work with SQLite's busy timeout set to @p ms on this store's
    //! connection, then sets it back (lot C6.5).
    void withBusyTimeout(int ms, const std::function<void()> &work);
    //! Whether the transfer manifest of @p postId is all there, as a resume
    //! from the history needs it (lot C6.4): its files numbered from 1 with no
    //! gap, each part within its file, and as many files as engaged or as its
    //! post ended with, when known.
    std::optional<bool> manifestIntact(qint64 postId, QString *error = nullptr);
    //! A run of @p postId went through F3 (lot C6.5): its NZB was published
    //! and its post actions handed over; never finalized again.
    std::optional<bool> hasFinalizedRun(qint64 postId, QString *error = nullptr);
    //! What a finalization repaired from the history checks before its F2
    //! (lot C6.5): whether a transfer manifest was ever engaged, whether it is
    //! still whole (manifestIntact(), and every posted article named by its
    //! Message-ID), whether any article of it is posted.
    struct DeliverableFacts
    {
        bool engaged = false;
        bool intact = false;
        bool posted = false;
        bool complete = false; //!< every article of every file posted
        QString result;        //!< what F1 recorded for the run finalized
    };
    std::optional<DeliverableFacts> deliverableFacts(qint64 postId,
                                                     const QString &runId,
                                                     QString *error = nullptr);
    //! What the history holds of this session's queued @p postId, read at once,
    //! to restore it on (lot C6.4); nothing when it cannot be read.
    std::optional<queue::RestoreFacts> restoreFacts(qint64 postId, QString *error = nullptr);
    //! This session's posts with something to recover, or still queued (lot C6.3).
    std::optional<QList<qint64>> postsToRecover(QString *error = nullptr);
    //! The sets of this session's @p postId that recovery may clean now (lot
    //! C6.3): tool proven stopped, kept by nobody (keepRar known), not the
    //! current set of a queued entry, none of the post's sources still away,
    //! and never finished or needed by no resume.
    std::optional<QStringList> cleanableSets(qint64 postId, QString *error = nullptr);
    //! Sets of @p postId no entry stands on whose keepRar choice an earlier
    //! build left unknown: never cleaned, their archives stay (lot C6.3).
    std::optional<int> setsOfUnknownRetention(qint64 postId, QString *error = nullptr);
    //! The same, for every post nobody holds or this session holds.
    std::optional<int> unknownRetentionSets(QString *error = nullptr);
    //! @p postId out of any queue with nothing left to recover: nobody's again,
    //! its places let go (@p released tells if it was).
    bool releaseIfRecovered(qint64 postId, bool *released, QString *error = nullptr);
    //! Owners the history names, ours included; nothing when it cannot be read.
    std::optional<QStringList> historyOwners(QString *error = nullptr);
    //! Queues holding posts of @p ownerId.
    std::optional<QStringList> queuesOwnedBy(const QString &ownerId, QString *error = nullptr);
    //! A set kept on disk, as the history records it (lot C6.7).
    struct HeldArtifactSet
    {
        QString setId;
        qint64 postId = 0;
        QString ownerId; //!< empty: nobody's
        QString root;
        QString state;
        //! Measured when the set was verified whole; unknown for any other
        //! (a partial set kept after a failure, review 66b.7): to measure on disk.
        std::optional<qint64> bytes;
    };
    //! Every set not discarded, of any post and owner: what the temporary
    //! space holds (plan_queue.md §5.5). The whole list, or nothing and an error.
    std::optional<QList<HeldArtifactSet>> heldArtifactSets(QString *error = nullptr);
    //! When the first entry of queue @p queueId was enqueued (lot C6.6b): the
    //! order lots found together are imported in (plan_queue.md §5.1).
    std::optional<QString> queueFirstEnqueued(const QString &queueId, QString *error = nullptr);
    //! Queue ids present in the database, with their entry count.
    QHash<QString, int> queueIds(QString *error = nullptr);
    //! The lists of the other instances sharing this database, as one read
    //! transaction found them (lot C7b.4): neither this session's queue
    //! (@p localQueueId) nor a post of this session's owner. Display columns
    //! only, each list with what its owner's lock tells. Nothing and an error
    //! when it cannot be read; never writes.
    std::optional<QList<queue::ForeignQueue>> foreignQueues(const QString &localQueueId,
                                                            QString *error = nullptr);
    //! Every list of the history at @p configured, whoever holds it, read
    //! through a read-only connection of its own (lot C8b): nothing created,
    //! migrated, normalized or claimed. No list when there is no history yet,
    //! or one older than the queue (v5); nothing and an error when it cannot
    //! be read, or when only a newer ngPost may.
    static std::optional<queue::QueueListing> readAllQueues(const QString &configured,
                                                            QString *error = nullptr);

    // --- queues left behind, changed (lot C8c), PostHistoryStoreQueueEdits.cpp ---
    //! From now on, initialize() only opens a history already there and of this
    //! schema or a later one: nothing created, nothing migrated. Its path is
    //! one readAllQueues() gave, refused if it leads elsewhere since.
    void openExistingOnly() { _existingOnly = true; }
    //! The owners of the queues holding @p posts (empty: of every queue).
    std::optional<QStringList> queueOwners(const QList<qint64> &posts, QString *error = nullptr);
    //! Does @p edit whole, or changes nothing: a queue is touched only when
    //! all its posts are nobody's or of owners @p gone, whose locks the caller
    //! holds; @p alive are those still running. Each queue touched becomes
    //! this session's, its id, its lists and their order kept. False with
    //! @p report's refusal, or with @p error alone.
    bool editLeftQueues(const queue::QueueEdit &edit,
                        const QStringList &gone,
                        const QStringList &alive,
                        queue::QueueEditReport *report,
                        QString *error = nullptr);
    //! Takes over, for this session, every queue that may be (as above), what
    //! was set aside too, at the end of its list @p toQueueId: each list in its
    //! own order, the one whose first post was enqueued first before the
    //! others (plan_queue.md §5.1). All of them, or none.
    bool takeLeftQueues(const QStringList &gone,
                        const QStringList &alive,
                        const QString &toQueueId,
                        queue::LeftQueuesTaken *taken,
                        QString *error = nullptr);
    //! posts.status of each of @p posts the history holds.
    std::optional<QHash<qint64, QString>> postStatuses(const QList<qint64> &posts,
                                                       QString *error = nullptr);

    // --- recoverable preparation (plan_queue.md §5.5, lot C5), PostHistoryStorePreparation.cpp ---
    //! Where a set of archives is prepared: recorded before anything is created
    //! on disk, so that a recovery knows what may be ours.
    struct ArtifactSetPlan
    {
        QString setId;
        qint64 postId = 0;
        QString runId;
        int generation = 0;
        quint64 recipeRevision = 0;
        QString root;       //!< effective TMP_DIR or TMP_RAM
        QString archiveDir; //!< archives of this generation only
        QString stagingDir; //!< sources moved aside, never mixed with the archives
    };
    //! One file of a verified set (post_run_artifacts).
    struct ArtifactRecord
    {
        int sequence = 0;
        QString path;
        qint64 size = 0;
        QString mtime;
        QString identityJson; //!< native identity: (device, inode) or (volume, file index)
        QString role;         //!< archive, par2, nfo, staged_source, source (an original posted)
        bool publish = false; //!< part of the explicit list of files to post
        QString groups;
        bool operator==(const ArtifactRecord &o) const
        {
            return sequence == o.sequence && path == o.path && size == o.size && mtime == o.mtime
                && identityJson == o.identityJson && role == o.role && publish == o.publish
                && groups == o.groups;
        }
    };
    struct ArtifactSetRecord
    {
        ArtifactSetPlan plan;
        QString state;
        bool retained = false;
        QString markerIdentityJson;
        QString supervision; //!< how the tools of the set are proven stopped
        QString toolState;   //!< idle, starting, running, quiescing, stopped_verified, unproven
        QString toolIdentityJson;
        qint64 bytes = 0;
        QList<ArtifactRecord> artifacts;
    };
    //! A source moved aside by an obfuscation, journaled before the rename.
    struct SourceMove
    {
        int sequence = 0;
        QString sourcePath;
        QString stagedPath;
        QString identityJson;
        QString state; //!< planned, moved, restored, blocked
        QString runId;
        QString setId;
    };
    //! The places of a new set (or of the one the queue just opened for the run),
    //! its folder reserved with it (lot C5.9e).
    bool createArtifactSet(const ArtifactSetPlan &plan, QString *error = nullptr);
    //! A set whose folder is proven gone: discarded, and its folder's
    //! reservation let go with it, atomically; its post's sources too once
    //! nothing needs them (lot C5.9e).
    bool discardArtifactSet(qint64 postId, const QString &setId, QString *error = nullptr);
    //! The marker that proves a folder is the set's, once created.
    bool recordArtifactMarker(qint64 postId,
                              const QString &runId,
                              const QString &setId,
                              const QString &markerIdentityJson,
                              QString *error = nullptr);
    //! The tool of a set and its supervision: a tool starts only once how it is
    //! stopped is recorded, and its files are touched only once it is proven stopped.
    bool recordToolSupervision(qint64 postId,
                               const QString &runId,
                               const QString &setId,
                               const QString &capability,
                               const QString &toolState,
                               const QString &toolIdentityJson,
                               QString *error = nullptr);
    //! Intents to move sources: written before any rename, all or none.
    bool planSourceMoves(qint64 postId,
                         const QString &runId,
                         const QString &setId,
                         const QList<SourceMove> &moves,
                         QString *error = nullptr);
    //! What became of planned moves: moved, restored or blocked. Allowed after
    //! the post left the queue: the journal outlives the entry.
    bool resolveSourceMoves(qint64 postId,
                            const QString &runId,
                            const QList<int> &sequences,
                            const QString &state,
                            QString *error = nullptr);
    //! Moves not settled yet (planned, moved or blocked), oldest first.
    QList<SourceMove> unsettledSourceMoves(qint64 postId, QString *error = nullptr);
    //! Move @p sequence of @p runId, any state, once this store's session is
    //! checked to own its post (lot C5.7): what a rollback checks before it
    //! touches the disk.
    std::optional<SourceMove> ownedSourceMove(qint64 postId,
                                              const QString &runId,
                                              int sequence,
                                              QString *error = nullptr);
    //! The complete list of what a set prepared: the set becomes verified and
    //! the entry's current one. A partial list is refused.
    bool recordPreparedArtifacts(qint64 postId,
                                 const QString &runId,
                                 const QString &setId,
                                 const QList<ArtifactRecord> &artifacts,
                                 QString *error = nullptr);
    std::optional<ArtifactSetRecord> artifactSet(const QString &setId, QString *error = nullptr);
    //! The sets of @p postId not discarded, oldest generation first.
    QStringList artifactSetIds(qint64 postId, QString *error = nullptr);
    //! A stop its supervisor proved after its controller went (lot C5.12):
    //! recorded only for the supervision @p identityJson the set holds, a tool
    //! not proven stopped yet (or already so: idempotent), a set not discarded
    //! and a post no other session owns. Never "exited": nothing proves it.
    bool recordToolProof(qint64 postId,
                         const QString &setId,
                         const QString &identityJson,
                         QString *error = nullptr);
    //! A destination, or a resource, a post uses (lot C5.9, post_path_refs).
    struct PathRef
    {
        QString role;         //!< nzb, metadata, source, workspace
        QString key;          //!< utils/PathKey: one key per place
        QString scope;        //!< exact, or tree (the folder and all it holds)
        QString access;       //!< read, write, destructive
        QString identityJson; //!< NativeFileIdentity of what is there, when known
        QString artifactSetId; //!< a workspace: the prepared set it is the folder of
        //! The same reference, whatever identity it carries.
        bool operator==(const PathRef &o) const
        {
            return role == o.role && key == o.key && scope == o.scope && access == o.access;
        }
    };
    //! All or none, in one write transaction: refused when one of @p refs
    //! overlaps another live reference (or another of @p refs) and they are
    //! not both reads, this post's own references included. The same ones
    //! again change nothing, but for an identity now given where none was
    //! recorded; another identity than the recorded one is refused
    //! (path_identity_changed). Tried again, whole, while another process
    //! holds the database, a bounded number of times.
    bool reservePaths(qint64 postId,
                      const QString &runId,
                      const QList<PathRef> &refs,
                      QString *error = nullptr);
    //! Every live reference of @p postId released, once its work is over.
    bool releasePaths(qint64 postId, QString *error = nullptr);
    QList<PathRef> livePathRefs(qint64 postId, QString *error = nullptr);
    //! The post a newer ngPost left (foreignPostSql) whose live place @p path
    //! would overlap, written (or, @p destructive, deleted; a folder when
    //! @p tree): 0 if none, nullopt on a failure.
    std::optional<qint64> placeHeldByNewer(const QString &path,
                                           bool tree,
                                           bool destructive,
                                           QString *error = nullptr);
    //! Whether two references cannot be live together.
    static bool pathRefsConflict(const PathRef &a, const PathRef &b);
    //! What a post published at @p path under @p role (nzb, metadata,
    //! postinfo): known by its identity, to be told apart from any file put
    //! there later, even once its place is let go (lot C5.11).
    bool recordOutputIdentity(qint64 postId,
                              const QString &role,
                              const QString &path,
                              const QString &identityJson,
                              QString *error = nullptr);
    //! The NZB a post wrote for publication (lot C5.9c): where, the native
    //! identity of the one published and confirmed there, and that of the one
    //! about to take that name, recorded before it does.
    struct NzbPublication
    {
        QString path;
        QString identityJson; //!< confirmed
        QString pendingJson;  //!< staged, maybe published, not confirmed
        //! Earlier pending ones, maybe published by attempts that could not
        //! confirm them: kept until a publication is confirmed (lot C6.5),
        //! latest first, the oldest let go past kMaxEarlier.
        QStringList earlierJsons;
        static constexpr int kMaxEarlier = 8;
        //! Every identity a file there may have and still be its own.
        QStringList ownIdentities() const
        {
            QStringList all;
            for (const QString &json : { identityJson, pendingJson })
                if (!json.isEmpty())
                    all << json;
            return all + earlierJsons;
        }
    };
    //! An attempt that renamed nothing: @p identityJson, staged for @p path,
    //! is no longer pending (lot C6.5).
    bool withdrawNzbStaging(qint64 postId,
                            const QString &path,
                            const QString &identityJson,
                            QString *error = nullptr);
    //! Before a publication: @p identityJson is the one about to come at @p path
    //! (the confirmed one stays, for the same path).
    bool stageNzbPublication(qint64 postId,
                             const QString &path,
                             const QString &identityJson,
                             QString *error = nullptr);
    //! After it: the one at @p path is @p identityJson.
    bool confirmNzbPublication(qint64 postId,
                               const QString &path,
                               const QString &identityJson,
                               QString *error = nullptr);
    std::optional<NzbPublication> nzbPublication(qint64 postId, QString *error = nullptr);
    //! What a post deleting its sources may delete (lot C5.11): each entry
    //! of its sources, folders' contents included, with its native identity
    //! when it was queued; links and anything not a file or folder left out.
    struct InventoryEntry
    {
        int sequence = 0;
        int parent = -1; //!< the folder holding it, -1 for a source itself
        QString path;
        bool isDir = false;
        QString identityJson;
    };
    //! The inventory a post's sources were queued with (lot C5.11), in order.
    QList<InventoryEntry> sourceInventory(qint64 postId, QString *error = nullptr);
    //! Whether something may still use @p postId's sources once @p postedSet
    //! is posted whole: a set whose tool is not proven stopped, another set
    //! still kept that posts them (a PAR2 alone), a move not settled.
    bool sourcesInUse(qint64 postId,
                      const QString &postedSet,
                      bool *inUse,
                      QString *error = nullptr);
    //! What may be renamed back or deleted for a set: only what its tool is
    //! proven not to touch any more (no tool ran, or its stop is proven). A tool
    //! that only "exited" (capability unavailable) never qualifies.
    static bool toolStopProven(const ArtifactSetRecord &set)
    {
        return set.toolState == QStringLiteral("idle")
            || set.toolState == QStringLiteral("stopped_verified");
    }

private:
    QString _dbPath;          //!< the file SQLite opened, once initialized
    QString _configuredPath;  //!< as given (POST_DB)
    bool _fileBacked = false; //!< SQLite named a file for it
    bool _storePasswords;
    bool _initialized;
    QString _initializedDbPath;

    bool _execSchema(QString *error);
    bool _migrateSchema(QSqlDatabase &db, QString *error);
    qint64 _createPost(const PostRecord &record,
                       const PostInfo *info,
                       const QMap<QString, MetaValue> &meta,
                       QString *error);
    //! Write helpers reused by createPost() inside its own transaction.
    bool _writePostInfo(QSqlDatabase &db, qint64 postId, const PostInfo &info, QString *error);
    bool _writePostMeta(QSqlDatabase &db,
                        qint64 postId,
                        const QMap<QString, MetaValue> &meta,
                        QString *error);
    bool _exec(const QString &sql, QString *error);
    QString _connectionName() const;

    // Queue manager (PostHistoryStoreQueue.cpp).
    QString _ownerId;
    //! Why the transaction in progress refused, as its parts found it (lot C5.11).
    queue::CommitRefusal _refused = queue::CommitRefusal::Other;
    void _widenToolStates(QSqlDatabase &db);
    void _widenArtifactRoles(QSqlDatabase &db);
    void _widenPathRoles(QSqlDatabase &db);
    void _widenCheck(QSqlDatabase &db,
                     const QString &table,
                     const QString &anchor,
                     const QString &added);
    // Recoverable preparation (PostHistoryStorePreparation.cpp).
    //! Runs @p work in one SQL transaction, or changes nothing.
    //! @p work in a BEGIN IMMEDIATE transaction, the whole of it tried again a
    //! few times while another process holds the database (lot C5.9).
    //! @p work tells, in its third argument, whether its failure met another
    //! connection's lock. _immediateWrite() also wants an owned session.
    bool _immediateTransaction(const std::function<bool(QSqlDatabase &, QString *, bool *)> &work,
                               QString *error,
                               bool *busy = nullptr);
    bool _immediateWrite(const std::function<bool(QSqlDatabase &, QString *, bool *)> &work,
                         QString *error);
    //! What a post writes next to its NZB, reserved together: the NZB, and
    //! its NFO when copyNfoWithNzb is on. None for a post without an NZB path.
    static bool _destinationRefs(const PostingJobOptions &job,
                                 QList<PathRef> *refs,
                                 QString *error);
    //! The destination of a new or edited post: the NZB path asked, or the
    //! first <name>_N.nzb whose places no live reference holds and, unless
    //! overwriting is allowed, nothing occupies on disk (NFO included). Sets
    //! the path in @p job, the references to reserve in @p refs.
    bool _chooseDestination(QSqlDatabase &db,
                            PostingJobOptions &job,
                            const QList<PathRef> &ownSources,
                            QList<PathRef> *refs,
                            QString *error);
    //! Each source still leads where its admission saw it lead (review 75.1),
    //! read once the history is held: otherwise refused, `SourceChanged`.
    bool _sourcesAsAdmitted(const PersistedQueueOptions &options, QString *error);
    //! What a post reads, and deletes or renames when it says so (lot C5.9e):
    //! one reference per source, a folder whole, where it leads.
    static bool _sourceRefs(const PersistedQueueOptions &options,
                            QList<PathRef> *refs,
                            QString *error);
    //! An Auto admission's reported source already stood for (lot C5.11):
    //! a live reference to the same resource (its place, a folder holding
    //! it, or another name of it), unless another file or folder was put at
    //! that name since; or an output a post published and let go, while it
    //! is that very file. @p byPost says which post.
    bool _representedBy(QSqlDatabase &db,
                        const PersistedQueueOptions &options,
                        qint64 *byPost,
                        QString *error);
    bool _captureSourceInventory(QSqlDatabase &db,
                                 qint64 postId,
                                 const PersistedQueueOptions &options,
                                 QString *error);
    //! Whether a post deletes or renames its sources (destructive references).
    static bool sourcesMutated(const PersistedQueueOptions &options);
    //! SQL condition: something still needs a post's sources (lot C5.9e).
    static QString sourcesNeeded();
    //! Before an upsert: a post not transferred yet whose destination (path,
    //! or NFO asked) differs from what it holds lets its places go and has
    //! another chosen; @p chosen says so.
    bool _settleDestination(QSqlDatabase &db,
                            queue::QueueEntry &entry,
                            QList<PathRef> *refs,
                            bool *chosen,
                            QString *error);
    //! The NZB and NFO places of @p postId released, once it is out of the
    //! queue and belongs to no session (its local work is over).
    bool _releaseDestination(QSqlDatabase &db, qint64 postId, QString *error);
    bool _releaseSources(QSqlDatabase &db, qint64 postId, QString *error);
    bool _reserveWorkspace(QSqlDatabase &db, const ArtifactSetPlan &plan, QString *error);
    bool _reserveMoveTarget(QSqlDatabase &db,
                            qint64 postId,
                            const QString &runId,
                            const QString &setId,
                            const QString &target,
                            QString *error);
    bool _reserveOwnDestination(QSqlDatabase &db,
                                const queue::QueueEntry &entry,
                                QString *error,
                                bool destinationOnly = false);
    bool _writeNzbPublication(qint64 postId, const NzbPublication &publication, QString *error);
    //! reservePaths() inside a write transaction the caller holds, such as
    //! an admission's.
    bool _reservePathsIn(QSqlDatabase &db,
                         qint64 postId,
                         const QString &runId,
                         const QList<PathRef> &refs,
                         QString *error,
                         bool *contention = nullptr);
    bool _preparationWrite(const std::function<bool(QSqlDatabase &, QString *)> &work,
                           QString *error);
    //! The set is the post's, opened by @p runId; its states are returned.
    bool _checkOwnSet(QSqlDatabase &db,
                      qint64 postId,
                      const QString &runId,
                      const QString &setId,
                      QString *state,
                      QString *toolState,
                      QString *error);
    QSqlDatabase _database(QString *error);
    static QString _now();
    static void _setQueryError(QString *error, const QSqlQuery &q);
    //! readAllQueues() of the resolved @p file; @p unshared: as a file nobody
    //! writes, which leaves no "-wal" or "-shm" behind.
    static std::optional<queue::QueueListing> _readListing(const QString &file,
                                                           bool unshared,
                                                           QString *error);
    //! The file initialize() opens for @p configured, under the same checks,
    //! but never created, nor its folder.
    static std::optional<QString> _existingDatabaseFile(const QString &configured, QString *error);
    bool _migrateToV6(QSqlDatabase &db, QString *error);

    // Queues left behind (PostHistoryStoreQueueEdits.cpp).
    bool _existingOnly = false;
    bool _upgradeAgreed = false; //!< converts what an older ngPost wrote
    struct LeftEntry;
    struct LeftQueue;
    static bool _readLeftQueues(QSqlDatabase &db,
                                const QStringList &gone,
                                const QStringList &alive,
                                QMap<QString, LeftQueue> *queues,
                                QString *error);
    bool _takeLeftQueue(QSqlDatabase &db,
                        const QString &queueId,
                        const LeftQueue &queue,
                        QString *error);
    bool _moveLeftEntry(QSqlDatabase &db,
                        const queue::QueueEdit &edit,
                        const QString &queueId,
                        const LeftQueue &queue,
                        queue::QueueEditReport *report,
                        QString *error);
    static bool _renumberLeftList(QSqlDatabase &db,
                                  const QString &queueId,
                                  bool deferred,
                                  const QList<qint64> &order,
                                  QString *error);
    bool _dropLeftEntries(QSqlDatabase &db,
                          const queue::QueueEdit &edit,
                          const QString &queueId,
                          const LeftQueue &queue,
                          queue::QueueEditReport *report,
                          QString *error);
    bool _dropLeftEntry(QSqlDatabase &db,
                        const LeftEntry &entry,
                        queue::QueueEditReport *report,
                        QString *error);
    //! SQL condition on the posts row p: the history can resume it.
    static QString resumableSql();

    // Forward compatibility (PostHistoryStoreCompat.cpp).
    //! schema_meta as found: the version that wrote the history last, and the
    //! oldest one still allowed to write it (compat; absent, the version).
    struct SchemaStamp
    {
        bool hasVersion = false;
        int version = 0;
        int compat = 0;
    };
    static bool _readSchemaStamp(QSqlDatabase &db, SchemaStamp *stamp, QString *error);
    //! False, with the "newer ngPost" @p error, when this version may not write it.
    static bool _refuseFutureSchema(const SchemaStamp &stamp, QString *error);
    //! A newer history this version may write: every table, column and index
    //! a v6 history has must be there, nothing is created or changed.
    bool _checkCurrentShape(QSqlDatabase &db, QString *error);
    //! Whether the user has to agree before this history is converted; an
    //! empty one is converted, nothing asked. Nothing and an error on failure.
    static std::optional<bool> _upgradeAsks(QSqlDatabase &db,
                                            const SchemaStamp &stamp,
                                            QString *error);
    static bool _readUpgradeFacts(QSqlDatabase &db, historyupgrade::Facts *facts, QString *error);
    //! The backup, checked and named, or empty with @p error and nothing left.
    QString _backUp(QSqlDatabase &db,
                    const historyupgrade::Request &request,
                    const historyupgrade::StepFunction &onStep,
                    QString *error);
    static const QStringList &_baseStatements();
    bool _createAndMigrate(QSqlDatabase &db, QString *error);

    bool _applyQueueTransaction(QSqlDatabase &db,
                                const queue::QueueTransaction &transaction,
                                queue::QueueCommit &result);
    bool _appendToQueue(QSqlDatabase &db,
                        const QString &queueId,
                        queue::Domain domain,
                        const QList<qint64> &ids,
                        QString *error);
    std::optional<QStringList> _strings(const QString &sql,
                                        const QVariantList &values,
                                        QString *error);
    std::optional<QStringList> _stringsIn(QSqlDatabase &db,
                                          const QString &sql,
                                          const QVariantList &values,
                                          QString *error);
    //! SQL condition: something of a post is still to recover (lot C6.2).
    static QString needsRecovery();
    //! SQL condition on a set s of a post p whose files may go (lot C6.3).
    static QString cleanableSet();
    std::optional<queue::QueueSnapshot> _readQueueSnapshot(QSqlDatabase &db,
                                                           const QString &queueId,
                                                           QString *error);
    bool _admitQueueEntry(QSqlDatabase &db, queue::QueueEntry &entry, QString *error);
    bool _admitExistingQueueEntry(QSqlDatabase &db,
                                  queue::QueueEntry &entry,
                                  QString *error,
                                  bool finalizationOnly = false);
    bool _engageFinalizationOnly(QSqlDatabase &db, qint64 postId, QString *error);
    bool _checkPreconditions(QSqlDatabase &db,
                             const queue::QueueTransaction &transaction,
                             QString *error);
    //! The orders of @p transaction, admissions' placeholders resolved.
    bool _writeQueueOrders(QSqlDatabase &db,
                           const queue::QueueTransaction &transaction,
                           queue::QueueCommit &result);
    //! A "post now" switch (lot C6.11): its intent still there, switching,
    //! or false; @p reorder, whether its target still is what it saw.
    bool _checkSwitch(QSqlDatabase &db,
                      const queue::SwitchGuard &guard,
                      bool *reorder,
                      QString *error,
                      queue::QueueCommit *commit = nullptr);
    bool _checkQueuedRun(QSqlDatabase &db, qint64 postId, const QString &runId, QString *error);
    bool _recordAttemptResult(QSqlDatabase &db,
                              const queue::AttemptResult &attempt,
                              QString *error);
    bool _finishQueuedRun(QSqlDatabase &db, const queue::FinalizationStep &step, QString *error);
    bool _releaseQueuedPost(QSqlDatabase &db, qint64 postId, QString *error);
    bool _recordRunOutcome(QSqlDatabase &db,
                           qint64 postId,
                           const queue::RunOutcome &outcome,
                           QString *error);
    //! @p runFollows false: the entry's run keeps its state (a restoration).
    bool _writeQueueEntry(QSqlDatabase &db,
                          const queue::QueueEntry &entry,
                          bool insert,
                          QString *error,
                          bool runFollows = true);
    bool _writeArtifactSets(QSqlDatabase &db, const queue::QueueEntry &entry, QString *error);
    bool _mirrorQueuedPost(QSqlDatabase &db, const queue::QueueEntry &entry, QString *error);
    bool _mirrorPassword(QSqlDatabase &db, const queue::QueueEntry &entry, QString *error);
    //! @p technical: the run was cut on its way, not kept for a restart.
    bool _renewQueueRun(QSqlDatabase &db,
                        qint64 postId,
                        qint64 activeMs,
                        QString *runId,
                        int *runNo,
                        QString *error,
                        bool technical = false);
    //! The current run of a post leaving the queue ended, and the post's own
    //! state with it: cancelled when it never started, resumable otherwise.
    static bool _closeRetiredRun(QSqlDatabase &db, qint64 postId, QString *error);
    bool _retireQueueEntry(QSqlDatabase &db,
                           qint64 postId,
                           QString *error,
                           bool discardRetained = false);
    bool _readRestoreFacts(QSqlDatabase &db,
                           qint64 postId,
                           queue::RestoreFacts *facts,
                           QString *error);
    bool _checkRestoreGuards(QSqlDatabase &db,
                             const queue::QueueTransaction &transaction,
                             QString *error);
    bool _retireRestoredEntry(QSqlDatabase &db, qint64 postId, QString *error);
    bool _normalizeCaughtArticles(QSqlDatabase &db, qint64 postId, QString *error);
    bool _recordDrawnSecret(QSqlDatabase &db, qint64 postId, const QString &secret, QString *error);
    bool _writeQueueOrder(QSqlDatabase &db,
                          const QString &queueId,
                          queue::Domain domain,
                          const QList<qint64> &ids,
                          quint64 revision,
                          QString *error);
    bool _writeQueueIntent(QSqlDatabase &db,
                           const queue::QueueTransaction &transaction,
                           QString *error);
};

#endif // POSTHISTORYSTORE_H
