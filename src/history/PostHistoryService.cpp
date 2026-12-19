// Copyright (C) 2024-2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Queued SQLite service for structured posting history.
//
//========================================================================

#include "history/PostHistoryService.h"
#include "tools/PreparationRecovery.h"

#include "queue/QueueRestore.h"
#include "queue/QueueStore.h"

#include "history/NzbHistoryRegenerator.h"
#include "history/NzbSecret.h"
#include "history/ResumePlanner.h"
#include "utils/AtomicPublish.h"
#include "utils/NativeFileIdentity.h"
#include "utils/PathKey.h"

#include <QSet>
#include <QXmlStreamReader>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QIODevice>
#include <QMetaObject>
#include <QPointer>
#include <QSaveFile>
#include <QTextStream>
#include <QTimer>
#include <QtGlobal>

#ifndef Q_OS_WIN
#include <sys/stat.h>
#endif

#include <utility>

namespace
{

constexpr int sFlushIntervalMs = 100;
constexpr int sRetryIntervalMs = 250;
constexpr int sErrorThrottleMs = 2000;
constexpr int sMinBatchSize    = 32;
constexpr int sMaxBatchSize    = 512;

//! How long one try of a flush waits for a history held elsewhere (lot C6.5).
constexpr int kTryBusyTimeoutMs = 100;

//! How long a flush waits for a busy history before it gives up.
int flushWaitMs()
{
#ifdef NGPOST_TESTING
    // Tests of a history refusing a flush need not wait the half minute.
    bool ok = false;
    const int ms = qEnvironmentVariableIntValue("NGPOST_TEST_FLUSH_WAIT_MS", &ok);
    if (ok && ms > 0)
        return ms;
#endif
    return 30000;
}

bool isBusyError(const QString &err)
{
    const QString lower = err.toLower();
    return lower.contains(QStringLiteral("database is locked"))
        || lower.contains(QStringLiteral("database table is locked"))
        || lower.contains(QStringLiteral("database is busy"))
        || lower.contains(QStringLiteral("unable to fetch row"));
}

} // namespace

class PostHistoryWorker : public QObject
{
public:
    PostHistoryWorker(const QString &dbPath, bool storePasswords, PostHistoryService *service)
        : QObject(nullptr)
        , _store(dbPath, storePasswords)
        , _service(service)
        , _flushTimer(this)
        , _retryTimer(this)
        , _lastFlushTimer()
        , _lastErrorTimer()
        , _batchSize(sMinBatchSize)
    {
        _flushTimer.setInterval(sFlushIntervalMs);
        _retryTimer.setSingleShot(true);
        // In the background, a history held elsewhere is never waited for:
        // what is not written stays to be retried, the worker stays free for
        // what the interface asks (lot C6.5).
        connect(&_flushTimer, &QTimer::timeout, this, [this]() { flushArticleEventsTry(nullptr); });
        connect(&_retryTimer, &QTimer::timeout, this, [this]() { flushArticleEventsTry(nullptr); });
    }

    //! Starts the flush machinery only — deliberately without opening or
    //! creating the database.
    //!
    //! The service is built from NgPost's constructor, before the config file
    //! is read, so at this point the path is still the default one. Creating
    //! the database here meant every single run — `--help` and `--version`
    //! included — dropped a fully schema'd, permanently empty SQLite file at
    //! that default path, even when POST_DB pointed somewhere else entirely.
    //! Harmless data-wise, but it is what left stray ngPost_history.sqlite
    //! files in every config folder ngPost ever resolved, and a plausible
    //! looking empty history is a first-class red herring when someone is
    //! trying to work out where their posts went.
    //!
    //! Nothing needs it: every PostHistoryStore entry point opens with
    //! `if (!initialize(error))`, and NgPost calls _ensureHistoryStore()
    //! before any post and any history command. The database is therefore
    //! created on first real use, against the configured path, and a path
    //! that cannot be opened is now reported against the path that is
    //! actually in use rather than against a default nobody asked for.
    void start()
    {
        _lastFlushTimer.start();
        _lastErrorTimer.invalidate();
        _flushTimer.start();
    }

    void stop()
    {
        _flushTimer.stop();
        _retryTimer.stop();
        QString err;
        if (!flushArticleEventsBlocking(&err))
            reportError(QObject::tr("History service flush failed: %1").arg(err));
        _store.closeConnection();
    }

    void configure(const QString &dbPath, bool storePasswords)
    {
        QString err;
        if (!flushArticleEventsBlocking(&err)) {
            reportError(QObject::tr("History service flush failed: %1").arg(err));
            return;
        }
        _store.configure(dbPath, storePasswords);
    }

    PostHistoryStore &store() { return _store; }

    void prepareForUse()
    {
        QString err;
        const bool ok = _store.markPostCrashedArticlesUnknown(&err)
            && _store.cleanupInvalidResumePosts(&err);
        if (!ok)
            reportError(err);
        emit _service->prepared(ok);
    }

    bool initialize(QString *error)
    {
        return _store.initialize(error);
    }

    bool markPostCrashedArticlesUnknown(QString *error)
    {
        if (!flushArticleEventsBlocking(error))
            return false;
        return _store.markPostCrashedArticlesUnknown(error);
    }

    bool cleanupInvalidResumePosts(QString *error)
    {
        if (!flushArticleEventsBlocking(error))
            return false;
        return _store.cleanupInvalidResumePosts(error);
    }

    qint64 createPost(const PostHistoryStore::PostRecord &record, QString *error)
    {
        if (!flushArticleEventsBlocking(error))
            return 0;
        return _store.createPost(record, error);
    }

    qint64 createPost(const PostHistoryStore::PostRecord &record,
                      const PostHistoryStore::PostInfo &info,
                      const QMap<QString, MetaValue> &meta,
                      QString *error)
    {
        if (!flushArticleEventsBlocking(error))
            return 0;
        return _store.createPost(record, info, meta, error);
    }

    bool markPostStarted(qint64 postId, QString *error)
    {
        return _store.markPostStarted(postId, error);
    }

    bool updatePostNzbPath(qint64 postId, const QString &nzbPath, QString *error)
    {
        return _store.updatePostNzbPath(postId, nzbPath, error);
    }

    bool setPostSizeIfUnset(qint64 postId, qint64 sizeBytes, QString *error)
    {
        return _store.setPostSizeIfUnset(postId, sizeBytes, error);
    }

    bool addActiveSeconds(qint64 postId, qint64 seconds, QString *error)
    {
        return _store.addActiveSeconds(postId, seconds, error);
    }

    bool finalizePost(qint64 postId,
                      const QString &status,
                      const QString &avgSpeed,
                      qint64 activeSeconds,
                      QString *error)
    {
        // The pending article events decide the counters this very call
        // recomputes; losing them silently would finalise a post on stale
        // numbers.
        if (!flushArticleEventsBlocking(error))
            return false;
        return _store.finalizePost(postId, status, avgSpeed, activeSeconds, error);
    }

    bool setPostMeta(qint64 postId, const QMap<QString, MetaValue> &meta, QString *error)
    {
        return _store.setPostMeta(postId, meta, error);
    }

    bool loadPostInfoRecord(qint64 postId, PostHistoryStore::PostInfoRecord *record, QString *error)
    {
        if (!flushArticleEventsBlocking(error))
            return false;
        return _store.loadPostInfoRecord(postId, record, error);
    }

    bool updatePostStatus(qint64 postId,
                          const QString &status,
                          int nbFiles,
                          int nbArticles,
                          int nbFailedArticles,
                          qint64 sizeBytes,
                          const QString &avgSpeed,
                          QString *error)
    {
        if (!flushArticleEventsBlocking(error))
            return false;
        return _store.updatePostStatus(postId,
                                       status,
                                       nbFiles,
                                       nbArticles,
                                       nbFailedArticles,
                                       sizeBytes,
                                       avgSpeed,
                                       error);
    }

    bool markPostResuming(qint64 postId, QString *error)
    {
        if (!flushArticleEventsBlocking(error) || !_store.refuseForeignPost(postId, error))
            return false;
        return _store.markPostResuming(postId, error);
    }

    bool setPostAbandoned(qint64 postId, QString *error)
    {
        if (!flushArticleEventsBlocking(error) || !_store.refuseForeignPost(postId, error))
            return false;
        return _store.setPostAbandoned(postId, error);
    }

    bool purgeResumeData(qint64 postId, QString *error)
    {
        if (!flushArticleEventsBlocking(error) || !_store.refuseForeignPost(postId, error))
            return false;
        return _store.purgeResumeData(postId, error);
    }

    bool purgePassword(qint64 postId, QString *error)
    {
        if (!flushArticleEventsBlocking(error) || !_store.refuseForeignPost(postId, error))
            return false;
        return _store.purgePassword(postId, error);
    }

    bool deletePost(qint64 postId, QString *error)
    {
        if (!flushArticleEventsBlocking(error) || !_store.refuseForeignPost(postId, error))
            return false;
        return _store.deletePost(postId, error);
    }

    qint64 upsertFile(const PostHistoryStore::FileRecord &record, QString *error)
    {
        if (!flushArticleEventsBlocking(error))
            return 0;
        return _store.upsertFile(record, error);
    }

    void enqueueUpdateFileStatus(qint64 fileId, const QString &status)
    {
        QString err;
        if (!flushArticleEventsBlocking(&err)) {
            reportError(QObject::tr("History service flush failed: %1").arg(err));
            return;
        }
        if (!_store.updateFileStatus(fileId, status, &err))
            reportError(QObject::tr("History file status update failed: %1").arg(err));
    }

    void enqueueArticleEvent(const PostHistoryStore::ArticleEvent &event)
    {
        if (!event.fileId || event.part <= 0)
            return;
        _articleEvents << event;
        if (_articleEvents.size() >= _batchSize && !_retryTimer.isActive())
            flushArticleEventsTry(nullptr);
    }

    //! One try, nothing waited for (lot C6.5): the history held elsewhere, it
    //! gives up at once rather than holding the worker the queue's commands
    //! wait for.
    bool flushArticleEventsTry(QString *error)
    {
        bool ok = false;
        _store.withBusyTimeout(kTryBusyTimeoutMs, [&] { ok = flushArticleEventsOnce(error); });
        return ok;
    }

    bool flushArticleEventsBlocking(QString *error)
    {
        QElapsedTimer waitTimer;
        waitTimer.start();
        while (!_articleEvents.isEmpty()) {
            QString err;
            if (flushArticleEventsOnce(&err))
                continue;
            if (error)
                *error = err;
            if (!isBusyError(err))
                return false;
            if (waitTimer.elapsed() > flushWaitMs())
                return false;
            QThread::msleep(sRetryIntervalMs);
        }
        return true;
    }

    bool loadPostDetails(qint64 postId, PostHistoryStore::PostDetails *details, QString *error)
    {
        if (!flushArticleEventsBlocking(error))
            return false;
        return _store.loadPostDetails(postId, details, error);
    }

    QList<PostHistoryStore::PostSummary> listPosts(const PostHistoryStore::ListFilter &filter,
                                                   QString *error)
    {
        if (!flushArticleEventsBlocking(error))
            return {};
        if (error)
            error->clear();
        return _store.listPosts(filter, error);
    }

    QList<PostHistoryStore::PostSummary> resumeCandidates(QString *error)
    {
        if (!flushArticleEventsBlocking(error))
            return {};
        if (error)
            error->clear();
        return _store.resumeCandidates(error);
    }

    bool exportCsv(QTextStream &stream, bool includePasswords, QString *error)
    {
        if (!flushArticleEventsBlocking(error))
            return false;
        if (error)
            error->clear();
        return _store.exportCsv(stream, includePasswords, error);
    }

    bool importLegacyCsv(const QString &path, QString *error)
    {
        if (!flushArticleEventsBlocking(error))
            return false;
        if (error)
            error->clear();
        return _store.importLegacyCsv(path, error);
    }

    bool regenerateNzb(qint64 postId,
                       QTextStream &stream,
                       bool includePassword,
                       QStringList *warnings,
                       QString *error)
    {
        if (!flushArticleEventsBlocking(error) || !_store.refuseForeignPost(postId, error))
            return false;
        NzbHistoryRegenerator regenerator(&_store);
        return regenerator.writeNzb(postId, stream, includePassword, warnings, error);
    }

    //! See PostHistoryService::publishNzb().
    bool publishNzb(qint64 postId,
                    const QString &outPath,
                    PostHistoryService::NzbReplace replace,
                    bool reservedOnly,
                    QStringList *warnings,
                    QString *error,
                    const QString &passwordOverride,
                    bool *published,
                    bool *storeFailed,
                    bool flushFirst)
    {
        *published = false;
        *storeFailed = false;
        if (flushFirst && !flushArticleEventsBlocking(error)) {
            *storeFailed = true;
            return false;
        }
        if (reservedOnly && !holdsPlace(postId, QStringLiteral("nzb"), outPath, error, storeFailed))
            return false;
        QString err;
        const auto recorded = settledPublication(postId, outPath, &err);
        if (!err.isEmpty()) {
            *storeFailed = true;
            if (error)
                *error = err;
            return false;
        }
        bool replacing = replace == PostHistoryService::NzbReplace::Always
            || (replace == PostHistoryService::NzbReplace::Own && recorded
                && isOwnNzb(*recorded, outPath))
            || (replace == PostHistoryService::NzbReplace::OwnWhereRecorded
                && (!recorded || !attests(recorded) || isOwnNzb(*recorded, outPath)));
        const QString staged = atomicpublish::stagingPath(outPath);
        // Known again by what it is, whatever happens once it takes its name:
        // the identity of the very file written (lot C6.5).
        std::optional<NativeFileIdentity> identity;
        if (!writeStagedNzb(postId,
                            staged,
                            outPath,
                            warnings,
                            error,
                            passwordOverride,
                            storeFailed,
                            &identity))
            return false;
        if (!identity) {
            recordStaged(postId, outPath, staged, reservedOnly, identity, error, storeFailed);
            return false; // never recorded without it
        }
        if (!recordStaged(postId, outPath, staged, reservedOnly, identity, error, storeFailed)) {
            withdrawStaged(postId, outPath, *identity, storeFailed);
            return false;
        }
        occupyBeforePublishForTest(outPath, staged);
        if (!readyToPublish({ postId, outPath, staged, *identity, recorded, replace, reservedOnly },
                            &replacing,
                            error,
                            storeFailed)) {
            withdrawStaged(postId, outPath, *identity, storeFailed);
            return false;
        }
        const atomicpublish::Result result = atomicpublish::publish(staged, outPath, replacing);
        *published = result.published();
        if (!*published)
            withdrawStaged(postId, outPath, *identity, storeFailed);
        if (result.stagedLeft && warnings)
            *warnings << QObject::tr("A temporary file was left next to the NZB: %1").arg(staged);
        if (!publicationEnded(result, outPath, error))
            return false;
        // Unconfirmed, it is still known as ours by its pending identity.
        if (!_store.confirmNzbPublication(postId, outPath, identity->toJson(), &err)) {
            *storeFailed = true;
            if (error)
                *error = QObject::tr("The NZB was published to %1, but the history could not "
                                     "record it: retry to confirm it (%2)")
                             .arg(outPath, err);
            return false;
        }
        return true;
    }

    //! An attempt known to have renamed nothing: its staged identity is no
    //! longer one its NZB may have (lot C6.5), the earlier ones stay. The
    //! history refusing it is a store failure: the queue waits and retries.
    void withdrawStaged(qint64 postId,
                        const QString &outPath,
                        const NativeFileIdentity &identity,
                        bool *storeFailed)
    {
        QString err;
        if (!_store.withdrawNzbStaging(postId, outPath, identity.toJson(), &err))
            *storeFailed = true;
    }

    //! The NZB staged at @p staged, known by @p identity, recorded as about
    //! to take @p outPath; a reserved place knows it too, before it is there:
    //! a watcher seeing it late, in any instance, knows it is a post's own
    //! (lot C5.11). On failure, @p storeFailed tells the history refused,
    //! rather than the file could not be read or its place was lost.
    bool recordStaged(qint64 postId,
                      const QString &outPath,
                      const QString &staged,
                      bool reservedOnly,
                      const std::optional<NativeFileIdentity> &identity,
                      QString *error,
                      bool *storeFailed)
    {
        QString err;
        bool recorded = identity
            && _store.stageNzbPublication(postId, outPath, identity->toJson(), &err);
        *storeFailed = identity && !recorded;
        if (recorded && reservedOnly
            && !_store.recordOutputIdentity(postId,
                                            QStringLiteral("nzb"),
                                            outPath,
                                            identity->toJson(),
                                            &err)) {
            recorded = false;
            // Its place lost meanwhile is the post's failure; still held, or
            // not told, the history refused.
            QString placeError;
            bool placeUnread = false;
            *storeFailed = holdsPlace(postId,
                                      QStringLiteral("nzb"),
                                      outPath,
                                      &placeError,
                                      &placeUnread)
                || placeUnread;
        }
        if (!recorded) {
            QFile::remove(staged);
            if (error)
                *error = QObject::tr("Could not record the NZB about to be published: %1")
                             .arg(err.isEmpty() ? staged : err);
        }
        return recorded;
    }

    //! The place @p path names now is still the one reserved for this post
    //! under @p role: no link nor folder changed under it since. @p storeFailed
    //! tells the history could not say.
    bool holdsPlace(qint64 postId,
                    const QString &role,
                    const QString &path,
                    QString *error,
                    bool *storeFailed = nullptr)
    {
        QString err;
        const auto key = pathkey::of(path, &err, pathkey::Last::Entry);
        if (key) {
            const auto refs = _store.livePathRefs(postId, &err);
            if (storeFailed)
                *storeFailed = !err.isEmpty();
            for (const PostHistoryStore::PathRef &ref : refs)
                if (ref.role == role && ref.key == *key)
                    return true;
        }
        if (error)
            *error = QObject::tr("%1 is no longer the place reserved for this post: nothing was "
                                 "written there (%2)")
                         .arg(path, err.isEmpty() ? QStringLiteral("path_not_reserved") : err);
        return false;
    }

    //! @p path, as the entry a rename replaces, reserved for @p postId's run
    //! @p runId under @p role, for writing.
    bool reservePlace(qint64 postId,
                      const QString &runId,
                      const QString &role,
                      const QString &path,
                      QString *error)
    {
        const auto key = pathkey::of(path, error, pathkey::Last::Entry);
        if (!key)
            return false;
        PostHistoryStore::PathRef ref;
        ref.role = role;
        ref.key = *key;
        ref.scope = QStringLiteral("exact");
        ref.access = QStringLiteral("write");
        return _store.reservePaths(postId, runId, { ref }, error);
    }

    //! What the history knows of this post's NZB, a pending one found published
    //! at its place (by an attempt that could not confirm it) confirmed first:
    //! a new attempt never makes it unknown.
    std::optional<PostHistoryStore::NzbPublication> settledPublication(qint64 postId,
                                                                       const QString &outPath,
                                                                       QString *error)
    {
        auto recorded = _store.nzbPublication(postId, error);
        if (!recorded || recorded->path != outPath)
            return recorded;
        // The latest attempt's first, then earlier ones' (lot C6.5).
        for (const QString &json : QStringList{ recorded->pendingJson } + recorded->earlierJsons) {
            if (json.isEmpty())
                continue;
            PostHistoryStore::NzbPublication settled;
            settled.path = outPath;
            settled.identityJson = json;
            if (!isOwnNzb(settled, outPath))
                continue;
            if (!_store.confirmNzbPublication(postId, outPath, json, error))
                return std::nullopt;
            return settled;
        }
        return recorded;
    }

    //! The Message-IDs the segments of the NZB in @p file list; nothing when
    //! it cannot be read whole.
    static std::optional<QSet<QString>> nzbSegments(QFile &file)
    {
        if (!file.isOpen() && !file.open(QIODevice::ReadOnly))
            return std::nullopt;
        QSet<QString> ids;
        QXmlStreamReader xml(&file);
        while (!xml.atEnd())
            if (xml.readNext() == QXmlStreamReader::StartElement
                && xml.name() == QLatin1String("segment"))
                ids.insert(xml.readElementText().trimmed());
        if (xml.hasError())
            return std::nullopt;
        return ids;
    }

    //! What publishNzb() is about to rename, and over what.
    struct Publication
    {
        qint64 postId = 0;
        QString outPath;
        QString staged;
        NativeFileIdentity written; //!< the staged file, as it was written
        std::optional<PostHistoryStore::NzbPublication> recorded;
        PostHistoryService::NzbReplace replace = PostHistoryService::NzbReplace::Own;
        bool reservedOnly = false;
    };

    //! What comparing the NZB in place with the one rebuilt found.
    struct Comparison
    {
        bool lost = false;                     //!< its own lists a segment the rebuilt lacks
        std::optional<NativeFileIdentity> own; //!< its own, compared and nothing lost
    };

    //! The NZB at @p outPath compared with @p staged, if it is the one
    //! @p recorded knows: the very files opened (regular ones, never waited
    //! for), the rebuilt one still the file @p written (lot C6.5). Its own
    //! that cannot be read is presumed to lose segments.
    static Comparison compareWithOwn(const PostHistoryStore::NzbPublication &recorded,
                                     const QString &outPath,
                                     const QString &staged,
                                     const NativeFileIdentity &written)
    {
        Comparison result;
        QFile published;
        if (!nzbsecret::openRegular(published, outPath)) {
            result.lost = isOwnNzb(recorded, outPath);
            return result;
        }
        const auto read = NativeFileIdentity::ofOpen(published);
        bool own = false;
        for (const QString &json : recorded.ownIdentities()) {
            const auto mine = NativeFileIdentity::fromJson(json);
            own = own || (mine && read && mine->unchanged(*read));
        }
        if (!own)
            return result;
        QFile rebuiltFile;
        const bool stagedOpen = nzbsecret::openRegular(rebuiltFile, staged);
        const auto opened = stagedOpen ? NativeFileIdentity::ofOpen(rebuiltFile) : std::nullopt;
        const auto there = nzbSegments(published);
        const auto rebuilt = opened && written.unchanged(*opened) ? nzbSegments(rebuiltFile)
                                                                  : std::nullopt;
        QSet<QString> missing = there.value_or(QSet<QString>());
        if (rebuilt)
            missing.subtract(*rebuilt);
        result.lost = !there || !rebuilt || !missing.isEmpty();
        if (!result.lost)
            result.own = read;
        return result;
    }

    //! @p path names the file @p identity knows, unchanged, itself.
    static bool stillFile(const std::optional<NativeFileIdentity> &identity, const QString &path)
    {
        NativeFileIdentity there;
        return identity
            && NativeFileIdentity::probe(path, &there) == NativeFileIdentity::Presence::Present
            && !there.link && !there.directory && identity->unchanged(there);
    }

    //! All that lets @p p.staged take its name checked again, as close to the
    //! rename as can be (lot C6.5): its own NZB in place read first, then the
    //! place still reserved, the file there still its own (@p replacing
    //! narrowed to it under Own) and still the very file compared, and the
    //! staged one still the file written. Never anything overwritten that was
    //! not, nor a reconstruction lacking segments of its own published.
    bool readyToPublish(const Publication &p, bool *replacing, QString *error, bool *storeFailed)
    {
        const Comparison compared = *replacing && p.recorded
            ? compareWithOwn(*p.recorded, p.outPath, p.staged, p.written)
            : Comparison{};
        replaceAfterReadForTest(p.outPath);
        if (p.reservedOnly
            && !holdsPlace(p.postId, QStringLiteral("nzb"), p.outPath, error, storeFailed)) {
            QFile::remove(p.staged);
            return false;
        }
        const bool ownThere = p.recorded && isOwnNzb(*p.recorded, p.outPath);
        if (*replacing
            && (p.replace == PostHistoryService::NzbReplace::Own
                || (p.replace == PostHistoryService::NzbReplace::OwnWhereRecorded
                    && attests(p.recorded))))
            *replacing = ownThere;
        QString why;
        if (compared.lost)
            why = QObject::tr("The NZB rebuilt from the history lacks segments of the one "
                              "published at %1, which is left as it is")
                      .arg(p.outPath);
        else if (*replacing && ownThere && !stillFile(compared.own, p.outPath))
            why = QObject::tr("The NZB at %1 changed while it was compared with the one rebuilt "
                              "from the history; it is left as it is")
                      .arg(p.outPath);
        else if (!stillFile(p.written, p.staged))
            why = QObject::tr("The NZB about to be published to %1 changed before it took its "
                              "name; nothing was published")
                      .arg(p.outPath);
        if (why.isEmpty())
            return true;
        QFile::remove(p.staged);
        if (error)
            *error = why;
        return false;
    }

    //! What the history says this post wrote there: a file it knows by an
    //! identity. A row an attempt left without one (it renamed nothing)
    //! attests nothing (review 85.3).
    static bool attests(const std::optional<PostHistoryStore::NzbPublication> &recorded)
    {
        return recorded && !recorded->ownIdentities().isEmpty();
    }

    //! The NZB this post wrote at @p outPath, still as it was: a file there,
    //! not a link, with the identity of the one confirmed or of one about to
    //! come or that came (published, unconfirmed). Anything uncertain is not ours.
    static bool isOwnNzb(const PostHistoryStore::NzbPublication &recorded, const QString &outPath)
    {
        if (recorded.path != outPath)
            return false;
        NativeFileIdentity there;
        if (NativeFileIdentity::probe(outPath, &there) != NativeFileIdentity::Presence::Present
            || there.link || there.directory)
            return false;
        for (const QString &json : recorded.ownIdentities()) {
            const auto mine = NativeFileIdentity::fromJson(json);
            if (mine && mine->unchanged(there))
                return true;
        }
        return false;
    }

    bool writeStagedNzb(qint64 postId,
                        const QString &staged,
                        const QString &outPath,
                        QStringList *warnings,
                        QString *error,
                        const QString &passwordOverride,
                        bool *storeFailed,
                        std::optional<NativeFileIdentity> *written)
    {
        QFile file(staged);
        if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly | QIODevice::Text)) {
            if (error)
                *error = QObject::tr("Could not open file for writing: %1 (%2)")
                             .arg(staged, file.errorString());
            return false;
        }
        QTextStream stream(&file);
        NzbHistoryRegenerator regenerator(&_store);
        const bool wrote = regenerator.writeNzb(postId,
                                                stream,
                                                true,
                                                warnings,
                                                error,
                                                passwordOverride,
                                                storeFailed);
        stream.flush();
        if (!wrote || stream.status() != QTextStream::Ok || !atomicpublish::syncFile(file)) {
            if (wrote && error)
                *error = QObject::tr("Could not finish writing %1: %2")
                             .arg(outPath, file.errorString());
            file.close();
            file.remove();
            return false;
        }
        // The file it wrote, known from its own descriptor, then by what it is
        // once closed (Windows settles its times only then), still that file
        // (lot C6.5).
        const auto opened = NativeFileIdentity::ofOpen(file);
        file.close();
        const auto closed = NativeFileIdentity::of(staged);
        // ...and as long as it was written.
        if (opened && closed && opened->sameFile(*closed) && opened->size == closed->size)
            *written = closed;
        return true;
    }

    static bool publicationEnded(const atomicpublish::Result &published,
                                 const QString &outPath,
                                 QString *error)
    {
        QString message;
        switch (published.outcome) {
        case atomicpublish::Outcome::Published: return true;
        case atomicpublish::Outcome::PublishedUnsynced:
            message = QObject::tr("The NZB was published to %1, but its folder could not be made "
                                  "durable: retry to confirm it")
                          .arg(outPath);
            break;
        case atomicpublish::Outcome::Exists:
            message = QObject::tr("The NZB destination %1 is taken by a file this post did not "
                                  "write: move it away or allow overwriting, then retry")
                          .arg(outPath);
            break;
        case atomicpublish::Outcome::Unsupported:
            message = QObject::tr("The NZB cannot be published to %1 without risking to replace "
                                  "a file there: allow overwriting or choose another folder")
                          .arg(outPath);
            break;
        case atomicpublish::Outcome::Failed:
            message = QObject::tr("Could not publish the NZB to %1: %2")
                          .arg(outPath, qt_error_string(published.error));
            break;
        }
        if (error)
            *error = message;
        return false;
    }

    //! In tests, someone else's file takes the place of the NZB once it was
    //! read (NGPOST_TEST_REPLACE_AFTER_READ).
    static void replaceAfterReadForTest(const QString &outPath)
    {
#ifdef NGPOST_TESTING
        // ...or its own NZB, moved away before the read, comes back
        // (NGPOST_TEST_MOVE_DURING_READ).
        if (qEnvironmentVariableIsSet("NGPOST_TEST_MOVE_DURING_READ")) {
            QFile::rename(outPath + QStringLiteral(".away"), outPath);
            return;
        }
        if (!qEnvironmentVariableIsSet("NGPOST_TEST_REPLACE_AFTER_READ"))
            return;
        QFile::remove(outPath);
        QFile theirs(outPath);
        if (theirs.open(QIODevice::WriteOnly | QIODevice::NewOnly))
            theirs.write("theirs");
#else
        Q_UNUSED(outPath)
#endif
    }

    //! In tests, a file of someone else's comes at the destination right
    //! before the publication (NGPOST_TEST_OCCUPY_BEFORE_PUBLISH).
    static void occupyBeforePublishForTest(const QString &outPath, const QString &staged)
    {
#ifdef NGPOST_TESTING
        // ...or replaces the one there (NGPOST_TEST_REPLACE_BEFORE_PUBLISH).
        if (qEnvironmentVariableIsSet("NGPOST_TEST_REPLACE_BEFORE_PUBLISH"))
            QFile::remove(outPath);
        // ...or moves its own away while it is read (NGPOST_TEST_MOVE_DURING_READ).
        if (qEnvironmentVariableIsSet("NGPOST_TEST_MOVE_DURING_READ")) {
            QFile::rename(outPath, outPath + QStringLiteral(".away"));
            return;
        }
#ifndef Q_OS_WIN
        // ...or puts a FIFO there, that no read may wait on
        // (NGPOST_TEST_FIFO_BEFORE_PUBLISH).
        if (qEnvironmentVariableIsSet("NGPOST_TEST_FIFO_BEFORE_PUBLISH")) {
            QFile::remove(outPath);
            ::mkfifo(QFile::encodeName(outPath).constData(), 0600);
            return;
        }
        // ...or in place of the NZB it rebuilt (NGPOST_TEST_FIFO_FOR_STAGED).
        if (qEnvironmentVariableIsSet("NGPOST_TEST_FIFO_FOR_STAGED")) {
            QFile::remove(staged);
            ::mkfifo(QFile::encodeName(staged).constData(), 0600);
            return;
        }
#else
        Q_UNUSED(staged)
#endif
        if (!qEnvironmentVariableIsSet("NGPOST_TEST_OCCUPY_BEFORE_PUBLISH")
            && !qEnvironmentVariableIsSet("NGPOST_TEST_REPLACE_BEFORE_PUBLISH"))
            return;
        QFile theirs(outPath);
        if (theirs.open(QIODevice::WriteOnly | QIODevice::NewOnly))
            theirs.write("theirs");
#else
        Q_UNUSED(outPath)
        Q_UNUSED(staged)
#endif
    }

    bool regenerateNzbToFile(qint64 postId,
                             const QString &outPath,
                             bool includePassword,
                             QStringList *warnings,
                             QString *error,
                             const QString &passwordOverride)
    {
        if (!flushArticleEventsBlocking(error) || !_store.refuseForeignPost(postId, error))
            return false;
        QSaveFile file(outPath);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
            if (error)
                *error = QObject::tr("Could not open file for writing: %1 (%2)")
                             .arg(outPath, file.errorString());
            return false;
        }
        QTextStream stream(&file);
        NzbHistoryRegenerator regenerator(&_store);
        if (!regenerator.writeNzb(postId,
                                  stream,
                                  includePassword,
                                  warnings,
                                  error,
                                  passwordOverride)) {
            file.cancelWriting();
            return false;
        }
        stream.flush();
        if (stream.status() != QTextStream::Ok || !file.commit()) {
            if (error)
                *error = QObject::tr("Could not finish writing %1: %2")
                             .arg(outPath, file.errorString());
            return false;
        }
        return true;
    }

    bool checkResume(qint64 postId, PostHistoryService::ResumeRow *row, QString *error)
    {
        if (!row)
            return false;
        *row = PostHistoryService::ResumeRow();
        row->postId = postId;
        if (!flushArticleEventsBlocking(error)) {
            row->state = QStringLiteral("not_resumable");
            if (error)
                row->reason = *error;
            return false;
        }
        ResumePlanner planner(&_store);
        const ResumePlanner::Decision dec = planner.check(postId, error);
        row->state = dec.state == ResumePlanner::ResumeState::Resumable
            ? QStringLiteral("resumable")
            : dec.state == ResumePlanner::ResumeState::PartiallyResumable
            ? QStringLiteral("partial_resumable")
            : dec.state == ResumePlanner::ResumeState::FinalizationOnly
            ? QStringLiteral("finalization_only")
            : QStringLiteral("not_resumable");
        row->postedArticles = dec.postedArticles;
        row->pendingArticles = dec.pendingArticles;
        row->failedArticles = dec.failedArticles;
        row->unknownArticles = dec.unknownArticles;
        row->reason = dec.reason;
        return dec.state != ResumePlanner::ResumeState::NotResumable;
    }

    PostHistoryService::HistorySnapshot historySnapshot(const PostHistoryStore::ListFilter &filter,
                                                        const QSet<qint64> &ignoredResumeIds)
    {
        PostHistoryService::HistorySnapshot snapshot;
        snapshot.pageOffset = filter.offset > 0 ? filter.offset : 0;
        snapshot.pageLimit = filter.limit > 0 ? filter.limit : 0;
        snapshot.hasPreviousPage = snapshot.pageLimit > 0 && snapshot.pageOffset > 0;

        QString err;
        if (!flushArticleEventsBlocking(&err)) {
            snapshot.error = err;
            return snapshot;
        }
        err.clear();
        snapshot.posts = _store.listPosts(filter, &err);
        if (!err.isEmpty())
            snapshot.error = err;

        if (snapshot.error.isEmpty() && snapshot.pageLimit > 0) {
            err.clear();
            snapshot.hasNextPage = _store.hasPostsAfter(filter, &err);
            if (!err.isEmpty())
                snapshot.error = err;
        }

        err.clear();
        const QList<PostHistoryStore::PostSummary> candidates = _store.resumeCandidates(&err);
        if (!err.isEmpty() && snapshot.error.isEmpty())
            snapshot.error = err;

        ResumePlanner planner(&_store);
        for (const PostHistoryStore::PostSummary &post : candidates) {
            if (ignoredResumeIds.contains(post.id))
                continue;
            QString checkErr;
            const ResumePlanner::Decision dec = planner.check(post.id, &checkErr);
            if (!checkErr.isEmpty()) {
                snapshot.error = checkErr;
                snapshot.resumeRows.clear();
                return snapshot;
            }
            if (dec.state == ResumePlanner::ResumeState::NotResumable)
                continue;
            PostHistoryService::ResumeRow row;
            row.postId = post.id;
            row.name = post.nzbName;
            row.status = post.status;
            // Said as what it is: the queue engine alone finalizes it (C6.5d).
            row.state = dec.state == ResumePlanner::ResumeState::Resumable
                ? QStringLiteral("resumable")
                : dec.state == ResumePlanner::ResumeState::FinalizationOnly
                ? QStringLiteral("finalization_only")
                : QStringLiteral("partial_resumable");
            row.postedArticles = dec.postedArticles;
            row.pendingArticles = dec.pendingArticles;
            row.failedArticles = dec.failedArticles;
            row.unknownArticles = dec.unknownArticles;
            row.reason = dec.reason;
            snapshot.resumeRows << row;
        }
        return snapshot;
    }

    PostHistoryService::StatsSnapshot statsSnapshot(const QString &dateFrom,
                                                    const QString &dateTo,
                                                    const QString &groupFilter)
    {
        PostHistoryService::StatsSnapshot snapshot;
        QString err;
        if (!flushArticleEventsBlocking(&err)) {
            snapshot.error = err;
            return snapshot;
        }

        err.clear();
        snapshot.groups = _store.allGroups(&err);
        if (!err.isEmpty() && snapshot.error.isEmpty())
            snapshot.error = err;

        err.clear();
        snapshot.days = _store.statsByDay(dateFrom, dateTo, groupFilter, &err);
        if (!err.isEmpty() && snapshot.error.isEmpty())
            snapshot.error = err;

        err.clear();
        snapshot.groupStats = _store.statsByGroup(dateFrom, dateTo, &err);
        if (!err.isEmpty() && snapshot.error.isEmpty())
            snapshot.error = err;

        err.clear();
        snapshot.topPosts = _store.topPostsBySize(20, &err);
        if (!err.isEmpty() && snapshot.error.isEmpty())
            snapshot.error = err;

        return snapshot;
    }

private:
    bool flushArticleEventsOnce(QString *error = nullptr)
    {
        if (_articleEvents.isEmpty())
            return true;

        QString initErr;
        if (!_store.initialize(&initErr)) {
            if (error)
                *error = initErr;
            reportError(QObject::tr("History service initialization failed: %1").arg(initErr));
            return false;
        }

        const QList<PostHistoryStore::ArticleEvent> batch = _articleEvents;
        _articleEvents.clear();
        const qint64 elapsed = _lastFlushTimer.isValid() ? _lastFlushTimer.restart() : 0;

        QString err;
        if (!_store.applyArticleEvents(batch, &err)) {
            QList<PostHistoryStore::ArticleEvent> pending = batch;
            pending.append(_articleEvents);
            _articleEvents = pending;
            if (error)
                *error = err;
            if (isBusyError(err)) {
                if (!_retryTimer.isActive())
                    _retryTimer.start(sRetryIntervalMs);
                reportErrorThrottled(QObject::tr("History service busy, retrying: %1").arg(err));
            } else {
                reportErrorThrottled(QObject::tr("History service flush failed: %1").arg(err));
            }
            return false;
        }

        adaptBatchSize(batch.size(), elapsed);
        return true;
    }

    void adaptBatchSize(int flushedCount, qint64 elapsedMs)
    {
        if (elapsedMs <= 0)
            return;
        const double rate = flushedCount / static_cast<double>(elapsedMs);
        const int projected = static_cast<int>(rate * sFlushIntervalMs);
        _batchSize = qBound(sMinBatchSize, projected, sMaxBatchSize);
    }

    void reportErrorThrottled(const QString &msg)
    {
        if (_lastErrorTimer.isValid() && _lastErrorTimer.elapsed() < sErrorThrottleMs)
            return;
        _lastErrorTimer.restart();
        reportError(msg);
    }

    void reportError(const QString &msg)
    {
        QPointer<PostHistoryService> service(_service);
        QMetaObject::invokeMethod(_service, [service, msg]() {
            if (service)
                emit service->error(msg);
        }, Qt::QueuedConnection);
    }

    PostHistoryStore _store;
    PostHistoryService *_service;
    QList<PostHistoryStore::ArticleEvent> _articleEvents;
    QTimer _flushTimer;
    QTimer _retryTimer;
    QElapsedTimer _lastFlushTimer;
    QElapsedTimer _lastErrorTimer;
    int _batchSize;
};

template<typename Func>
void PostHistoryService::_invokeQueued(Func func)
{
    if (!_worker)
        return;
    QMetaObject::invokeMethod(_worker, [worker = _worker, func = std::move(func)]() {
        func(worker);
    }, Qt::QueuedConnection);
}

template <typename Func>
bool PostHistoryService::_invokeBlocking(const Func &func)
{
    if (!_worker)
        return false;
    if (QThread::currentThread() == _worker->thread()) {
        func(_worker);
        return true;
    }
    return QMetaObject::invokeMethod(_worker,
                                     [worker = _worker, func]() { func(worker); },
                                     Qt::BlockingQueuedConnection);
}

PostHistoryService::PostHistoryService(const QString &dbPath,
                                       bool storePasswords,
                                       QObject *parent)
    : QObject(parent)
    , _worker(new PostHistoryWorker(dbPath, storePasswords, this))
    , _thread()
{
    _thread.setObjectName(QStringLiteral("PostHistoryService"));
    _worker->moveToThread(&_thread);
    connect(&_thread, &QThread::finished, _worker, &QObject::deleteLater);
    _thread.start();
    _invokeQueued([](PostHistoryWorker *worker) { worker->start(); });
}

PostHistoryService::~PostHistoryService()
{
    if (_thread.isRunning()) {
        _invokeBlocking([](PostHistoryWorker *worker) { worker->stop(); });
        _thread.quit();
        _thread.wait();
    }
    _worker = nullptr;
}

void PostHistoryService::configure(const QString &dbPath, bool storePasswords)
{
    _invokeBlocking([&](PostHistoryWorker *worker) { worker->configure(dbPath, storePasswords); });
}

void PostHistoryService::prepareForUse()
{
    _invokeQueued([](PostHistoryWorker *worker) { worker->prepareForUse(); });
}

bool PostHistoryService::initialize(QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) { ok = worker->initialize(&err); });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::markPostCrashedArticlesUnknown(QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        ok = worker->markPostCrashedArticlesUnknown(&err);
    });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::cleanupInvalidResumePosts(QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        ok = worker->cleanupInvalidResumePosts(&err);
    });
    if (error)
        *error = err;
    return ok;
}

qint64 PostHistoryService::createPost(const PostHistoryStore::PostRecord &record, QString *error)
{
    QString err;
    qint64 id = 0;
    _invokeBlocking([&](PostHistoryWorker *worker) { id = worker->createPost(record, &err); });
    if (error)
        *error = err;
    return id;
}

bool PostHistoryService::updatePostStatus(qint64 postId,
                                          const QString &status,
                                          int nbFiles,
                                          int nbArticles,
                                          int nbFailedArticles,
                                          qint64 sizeBytes,
                                          const QString &avgSpeed,
                                          QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        ok = worker->updatePostStatus(postId,
                                      status,
                                      nbFiles,
                                      nbArticles,
                                      nbFailedArticles,
                                      sizeBytes,
                                      avgSpeed,
                                      &err);
    });
    if (error)
        *error = err;
    return ok;
}

qint64 PostHistoryService::createPost(const PostHistoryStore::PostRecord &record,
                                     const PostHistoryStore::PostInfo &info,
                                     const QMap<QString, MetaValue> &meta,
                                     QString *error)
{
    QString err;
    qint64 id = 0;
    _invokeBlocking(
        [&](PostHistoryWorker *worker) { id = worker->createPost(record, info, meta, &err); });
    if (error)
        *error = err;
    return id;
}

bool PostHistoryService::markPostStarted(qint64 postId, QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) { ok = worker->markPostStarted(postId, &err); });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::setRunScratchNzb(const QString &runId,
                                          const QString &path,
                                          const QString &identityJson,
                                          QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        ok = worker->store().setRunScratchNzb(runId, path, identityJson, &err);
    });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::markTransferManifestComplete(qint64 postId, QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        ok = worker->flushArticleEventsBlocking(&err)
            && worker->store().markTransferManifestComplete(postId, &err);
    });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::recordPreparedArtifacts(
    qint64 postId,
    const QString &runId,
    const QString &setId,
    const QList<PostHistoryStore::ArtifactRecord> &artifacts,
    QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        ok = worker->store().recordPreparedArtifacts(postId, runId, setId, artifacts, &err);
    });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::createArtifactSet(const PostHistoryStore::ArtifactSetPlan &plan,
                                           QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking(
        [&](PostHistoryWorker *worker) { ok = worker->store().createArtifactSet(plan, &err); });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::recordArtifactMarker(qint64 postId,
                                              const QString &runId,
                                              const QString &setId,
                                              const QString &markerIdentityJson,
                                              QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        ok = worker->store().recordArtifactMarker(postId, runId, setId, markerIdentityJson, &err);
    });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::runOnStore(const std::function<void(PostHistoryStore &)> &work)
{
    return _invokeBlocking([&work](PostHistoryWorker *worker) { work(worker->store()); });
}

bool PostHistoryService::refuseForeignPost(qint64 postId, QString *error)
{
    QString err = QStringLiteral("history store is not available");
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        err.clear();
        ok = worker->store().refuseForeignPost(postId, &err);
    });
    if (error)
        *error = err;
    return ok;
}

std::optional<qint64> PostHistoryService::placeHeldByNewer(const QString &path,
                                                           bool tree,
                                                           bool destructive,
                                                           QString *error)
{
    QString err = QStringLiteral("history store is not available");
    std::optional<qint64> held;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        err.clear();
        held = worker->store().placeHeldByNewer(path, tree, destructive, &err);
    });
    if (error)
        *error = err;
    return held;
}

bool PostHistoryService::recoverPost(qint64 postId, bool *released, QString *error)
{
    QString err;
    *released = false;
    const bool invoked = _invokeBlocking([&](PostHistoryWorker *worker) {
        // Nothing of a post a newer ngPost left is moved back or cleaned here.
        if (!worker->store().refuseForeignPost(postId, &err))
            return;
        const preparationrecovery::Outcome out = preparationrecovery::recover(worker->store(),
                                                                              postId);
        *released = out.released;
        err = out.error;
    });
    if (!invoked && err.isEmpty())
        err = QStringLiteral("history store is not available");
    if (error)
        *error = err;
    return err.isEmpty();
}

std::optional<bool> PostHistoryService::manifestIntact(qint64 postId, QString *error)
{
    QString err;
    std::optional<bool> intact;
    _invokeBlocking(
        [&](PostHistoryWorker *worker) { intact = worker->store().manifestIntact(postId, &err); });
    if (error)
        *error = err;
    return intact;
}

std::optional<queue::RestoreFacts> PostHistoryService::restoreFacts(qint64 postId, QString *error)
{
    QString err = QStringLiteral("history store is not available");
    std::optional<queue::RestoreFacts> facts;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        err.clear();
        facts = worker->store().restoreFacts(postId, &err);
    });
    if (error)
        *error = err;
    return facts;
}

std::optional<PostHistoryStore::DeliverableFacts>
PostHistoryService::deliverableFacts(qint64 postId, const QString &runId, QString *error)
{
    QString err = QStringLiteral("history store is not available");
    std::optional<PostHistoryStore::DeliverableFacts> facts;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        err.clear();
        facts = worker->store().deliverableFacts(postId, runId, &err);
    });
    if (error)
        *error = err;
    return facts;
}

QList<PostHistoryStore::InventoryEntry> PostHistoryService::sourceInventory(qint64 postId,
                                                                            QString *error)
{
    QString err;
    QList<PostHistoryStore::InventoryEntry> entries;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        entries = worker->store().sourceInventory(postId, &err);
    });
    if (error)
        *error = err;
    return entries;
}

bool PostHistoryService::sourcesInUse(qint64 postId,
                                      const QString &postedSet,
                                      bool *inUse,
                                      QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        ok = worker->store().sourcesInUse(postId, postedSet, inUse, &err);
    });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::recordOutputIdentity(qint64 postId,
                                              const QString &role,
                                              const QString &path,
                                              const QString &identityJson,
                                              QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        ok = worker->store().recordOutputIdentity(postId, role, path, identityJson, &err);
    });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::recordRunHeader(qint64 postId,
                                         const PostHistoryStore::RunHeader &header,
                                         QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        ok = worker->store().recordRunHeader(postId, header, &err);
    });
    if (error)
        *error = err;
    return ok;
}

QList<PostHistoryStore::RunHeader> PostHistoryService::runScratches(qint64 postId, QString *error)
{
    QString err = QStringLiteral("history store is not available");
    QList<PostHistoryStore::RunHeader> scratches;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        err.clear();
        scratches = worker->store().runScratches(postId, &err);
    });
    if (error)
        *error = err;
    return scratches;
}

bool PostHistoryService::loadRecordedPostInfo(qint64 postId,
                                              PostHistoryStore::PostInfoRecord *record,
                                              QString *error)
{
    QString err = QStringLiteral("history store is not available");
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        err.clear();
        ok = worker->store().loadPostInfoRecord(postId, record, &err);
    });
    if (error)
        *error = err;
    return ok;
}

QList<PostHistoryStore::RunHeader> PostHistoryService::runHeaders(qint64 postId, QString *error)
{
    QString err;
    QList<PostHistoryStore::RunHeader> headers;
    _invokeBlocking(
        [&](PostHistoryWorker *worker) { headers = worker->store().runHeaders(postId, &err); });
    if (error)
        *error = err;
    return headers;
}

std::optional<PostHistoryStore::NzbPublication> PostHistoryService::nzbPublication(qint64 postId,
                                                                                   QString *error)
{
    QString err;
    std::optional<PostHistoryStore::NzbPublication> publication;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        publication = worker->store().nzbPublication(postId, &err);
    });
    if (error)
        *error = err;
    return publication;
}

bool PostHistoryService::discardArtifactSet(qint64 postId, const QString &setId, QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        ok = worker->store().discardArtifactSet(postId, setId, &err);
    });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::recordToolSupervision(qint64 postId,
                                               const QString &runId,
                                               const QString &setId,
                                               const QString &capability,
                                               const QString &toolState,
                                               const QString &toolIdentityJson,
                                               QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        ok = worker->store().recordToolSupervision(postId,
                                                   runId,
                                                   setId,
                                                   capability,
                                                   toolState,
                                                   toolIdentityJson,
                                                   &err);
    });
    if (error)
        *error = err;
    return ok;
}

sourcemoves::Result PostHistoryService::moveSourceOut(const sourcemoves::Run &run,
                                                      int sequence,
                                                      const QString &source,
                                                      const QString &target)
{
    sourcemoves::Result result;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        result = sourcemoves::moveOut(worker->store(), run, sequence, source, target);
    });
    return result;
}

sourcemoves::Result PostHistoryService::moveSourceBack(qint64 postId,
                                                       const QString &runId,
                                                       int sequence)
{
    sourcemoves::Result result;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        result = sourcemoves::moveBack(worker->store(), postId, runId, sequence);
    });
    return result;
}

std::optional<PostHistoryStore::ArtifactSetRecord> PostHistoryService::artifactSet(
    const QString &setId,
    QString *error)
{
    QString err;
    std::optional<PostHistoryStore::ArtifactSetRecord> set;
    _invokeBlocking(
        [&](PostHistoryWorker *worker) { set = worker->store().artifactSet(setId, &err); });
    if (error)
        *error = err;
    return set;
}

bool PostHistoryService::updatePostNzbPath(qint64 postId, const QString &nzbPath, QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking(
        [&](PostHistoryWorker *worker) { ok = worker->updatePostNzbPath(postId, nzbPath, &err); });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::setPostSizeIfUnset(qint64 postId, qint64 sizeBytes, QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking(
        [&](PostHistoryWorker *worker) { ok = worker->setPostSizeIfUnset(postId, sizeBytes, &err); });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::addActiveSeconds(qint64 postId, qint64 seconds, QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking(
        [&](PostHistoryWorker *worker) { ok = worker->addActiveSeconds(postId, seconds, &err); });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::setPostMeta(qint64 postId,
                                     const QMap<QString, MetaValue> &meta,
                                     QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) { ok = worker->setPostMeta(postId, meta, &err); });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::loadPostInfoRecord(qint64 postId,
                                            PostHistoryStore::PostInfoRecord *record,
                                            QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking(
        [&](PostHistoryWorker *worker) { ok = worker->loadPostInfoRecord(postId, record, &err); });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::finalizePost(qint64 postId,
                                      const QString &status,
                                      const QString &avgSpeed,
                                      qint64 activeSeconds,
                                      QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        ok = worker->finalizePost(postId, status, avgSpeed, activeSeconds, &err);
    });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::markPostResuming(qint64 postId, QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) { ok = worker->markPostResuming(postId, &err); });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::setPostAbandoned(qint64 postId, QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) { ok = worker->setPostAbandoned(postId, &err); });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::purgeResumeData(qint64 postId, QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) { ok = worker->purgeResumeData(postId, &err); });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::purgePassword(qint64 postId, QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) { ok = worker->purgePassword(postId, &err); });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::deletePost(qint64 postId, QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) { ok = worker->deletePost(postId, &err); });
    if (error)
        *error = err;
    return ok;
}

qint64 PostHistoryService::upsertFile(const PostHistoryStore::FileRecord &record, QString *error)
{
    QString err;
    qint64 id = 0;
    _invokeBlocking([&](PostHistoryWorker *worker) { id = worker->upsertFile(record, &err); });
    if (error)
        *error = err;
    return id;
}

void PostHistoryService::enqueueUpdateFileStatus(qint64 fileId, const QString &status)
{
    _invokeQueued([=](PostHistoryWorker *worker) { worker->enqueueUpdateFileStatus(fileId, status); });
}

void PostHistoryService::enqueueArticlePosting(qint64 fileId,
                                               int part,
                                               const QString &msgId,
                                               int attemptNo,
                                               qint64 pos,
                                               qint64 bytes,
                                               qint64 bodyBytes)
{
    PostHistoryStore::ArticleEvent event;
    event.kind = PostHistoryStore::ArticleEvent::Kind::Posting;
    event.fileId = fileId;
    event.part = part;
    event.msgId = msgId;
    event.attemptNo = attemptNo;
    event.pos = pos;
    event.bytes = bytes;
    event.bodyBytes = bodyBytes;
    _invokeQueued([event](PostHistoryWorker *worker) { worker->enqueueArticleEvent(event); });
}

void PostHistoryService::_enqueueArticleEvent(ArticleKind kind,
                                              qint64 fileId,
                                              int part,
                                              const QString &msgId,
                                              const QString &reason,
                                              qint64 pos,
                                              qint64 bytes,
                                              qint64 bodyBytes)
{
    PostHistoryStore::ArticleEvent event;
    event.kind = kind;
    event.fileId = fileId;
    event.part = part;
    event.msgId = msgId;
    event.error = reason;
    event.pos = pos;
    event.bytes = bytes;
    event.bodyBytes = bodyBytes;
    _invokeQueued([event](PostHistoryWorker *worker) { worker->enqueueArticleEvent(event); });
}

void PostHistoryService::enqueueArticlePosted(qint64 fileId,
                                              int part,
                                              const QString &msgId,
                                              qint64 pos,
                                              qint64 bytes,
                                              qint64 bodyBytes)
{
    _enqueueArticleEvent(ArticleKind::Posted, fileId, part, msgId, {}, pos, bytes, bodyBytes);
}

void PostHistoryService::enqueueArticleFailed(qint64 fileId,
                                              int part,
                                              const QString &msgId,
                                              const QString &reason,
                                              qint64 pos,
                                              qint64 bytes,
                                              qint64 bodyBytes)
{
    _enqueueArticleEvent(ArticleKind::Failed, fileId, part, msgId, reason, pos, bytes, bodyBytes);
}

void PostHistoryService::enqueueArticleUnknown(qint64 fileId,
                                               int part,
                                               const QString &msgId,
                                               const QString &reason,
                                               qint64 pos,
                                               qint64 bytes,
                                               qint64 bodyBytes)
{
    _enqueueArticleEvent(ArticleKind::Unknown, fileId, part, msgId, reason, pos, bytes, bodyBytes);
}

void PostHistoryService::flushLater(QObject *context,
                                    const std::function<void(bool ok, const QString &error)> &done)
{
    // Checked on this service's thread, which outlives every job: never a call
    // into one that is gone.
    const QPointer<QObject> receiver(context);
    if (!_worker) {
        QMetaObject::invokeMethod(this, [receiver, done] {
            if (receiver)
                done(false, QStringLiteral("history store is not available"));
        }, Qt::QueuedConnection);
        return;
    }
    // One try, the worker free again at once: the caller tries again later.
    _invokeQueued(
        [service = QPointer<PostHistoryService>(this), receiver, done](PostHistoryWorker *worker) {
        QString err;
        const bool ok = worker->flushArticleEventsTry(&err);
        if (service)
            QMetaObject::invokeMethod(service.data(), [receiver, done, ok, err] {
                if (receiver)
                    done(ok, err);
            }, Qt::QueuedConnection);
    });
}

bool PostHistoryService::flush(QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) { ok = worker->flushArticleEventsBlocking(&err); });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::loadPostDetails(qint64 postId,
                                         PostHistoryStore::PostDetails *details,
                                         QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        ok = worker->loadPostDetails(postId, details, &err);
    });
    if (error)
        *error = err;
    return ok;
}

QList<PostHistoryStore::PostSummary> PostHistoryService::listPosts(
    const PostHistoryStore::ListFilter &filter, QString *error)
{
    QString err;
    QList<PostHistoryStore::PostSummary> posts;
    _invokeBlocking([&](PostHistoryWorker *worker) { posts = worker->listPosts(filter, &err); });
    if (error)
        *error = err;
    return posts;
}

QList<PostHistoryStore::PostSummary> PostHistoryService::resumeCandidates(QString *error)
{
    QString err;
    QList<PostHistoryStore::PostSummary> posts;
    _invokeBlocking([&](PostHistoryWorker *worker) { posts = worker->resumeCandidates(&err); });
    if (error)
        *error = err;
    return posts;
}

bool PostHistoryService::exportCsv(QTextStream &stream, bool includePasswords, QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        ok = worker->exportCsv(stream, includePasswords, &err);
    });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::importLegacyCsv(const QString &path, QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        ok = worker->importLegacyCsv(path, &err);
    });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::regenerateNzb(qint64 postId,
                                       QTextStream &stream,
                                       bool includePassword,
                                       QStringList *warnings,
                                       QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        ok = worker->regenerateNzb(postId, stream, includePassword, warnings, &err);
    });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::regenerateNzbToFile(qint64 postId,
                                             const QString &outPath,
                                             bool includePassword,
                                             QStringList *warnings,
                                             QString *error,
                                             const QString &passwordOverride)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        ok = worker->regenerateNzbToFile(postId,
                                         outPath,
                                         includePassword,
                                         warnings,
                                         &err,
                                         passwordOverride);
    });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::publishNzb(qint64 postId,
                                    const QString &outPath,
                                    NzbReplace replace,
                                    bool reservedOnly,
                                    QStringList *warnings,
                                    QString *error,
                                    const QString &passwordOverride,
                                    bool *published,
                                    bool *storeFailed,
                                    bool flushFirst)
{
    QString err = QStringLiteral("history store is not available");
    bool ok = false;
    bool wasPublished = false;
    bool historyFailed = true;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        err.clear();
        ok = worker->publishNzb(postId,
                                outPath,
                                replace,
                                reservedOnly,
                                warnings,
                                &err,
                                passwordOverride,
                                &wasPublished,
                                &historyFailed,
                                flushFirst);
    });
    if (error)
        *error = err;
    if (published)
        *published = wasPublished;
    if (storeFailed)
        *storeFailed = !ok && historyFailed;
    return ok;
}

bool PostHistoryService::reservePlace(qint64 postId,
                                      const QString &runId,
                                      const QString &role,
                                      const QString &path,
                                      QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) {
        ok = worker->reservePlace(postId, runId, role, path, &err);
    });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::holdsPlace(qint64 postId,
                                    const QString &role,
                                    const QString &path,
                                    QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking(
        [&](PostHistoryWorker *worker) { ok = worker->holdsPlace(postId, role, path, &err); });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::checkResume(qint64 postId, ResumeRow *row, QString *error)
{
    QString err;
    bool ok = false;
    _invokeBlocking([&](PostHistoryWorker *worker) { ok = worker->checkResume(postId, row, &err); });
    if (error)
        *error = err;
    return ok;
}

bool PostHistoryService::receivable(const QObject *receiver) const
{
    // Answered on this service's thread: a receiver living elsewhere could go
    // between the check and the call (review 135.4).
    if (receiver && receiver->thread() != thread()) {
        qWarning("PostHistoryService: a request's receiver must live in the service's thread");
        return false;
    }
    return receiver != nullptr;
}

void PostHistoryService::requestHistorySnapshot(const PostHistoryStore::ListFilter &filter,
                                                const QSet<qint64> &ignoredResumeIds,
                                                QObject *receiver,
                                                const HistorySnapshotCallback &callback)
{
    if (!receivable(receiver) || !callback)
        return;
    QPointer<QObject> guard(receiver);
    _invokeQueued([=, service = this](PostHistoryWorker *worker) {
        const HistorySnapshot snapshot = worker->historySnapshot(filter, ignoredResumeIds);
        // Through this service, on the thread the receiver lives in: the worker
        // never reads the receiver itself (review 134.2).
        QMetaObject::invokeMethod(service, [guard, callback, snapshot]() {
            if (guard)
                callback(snapshot);
        }, Qt::QueuedConnection);
    });
}

void PostHistoryService::requestStatsSnapshot(const QString &dateFrom,
                                              const QString &dateTo,
                                              const QString &groupFilter,
                                              QObject *receiver,
                                              const StatsSnapshotCallback &callback)
{
    if (!receivable(receiver) || !callback)
        return;
    QPointer<QObject> guard(receiver);
    _invokeQueued([=, service = this](PostHistoryWorker *worker) {
        const StatsSnapshot snapshot = worker->statsSnapshot(dateFrom, dateTo, groupFilter);
        // Through this service, on the thread the receiver lives in: the worker
        // never reads the receiver itself (review 134.2).
        QMetaObject::invokeMethod(service, [guard, callback, snapshot]() {
            if (guard)
                callback(snapshot);
        }, Qt::QueuedConnection);
    });
}

void PostHistoryService::requestForeignQueues(const QString &localQueueId,
                                              QObject *receiver,
                                              const ForeignQueuesCallback &callback)
{
    if (!receivable(receiver) || !callback)
        return;
    QPointer<QObject> guard(receiver);
    _invokeQueued([=, service = this](PostHistoryWorker *worker) {
        QString error;
        const auto queues = worker->store().foreignQueues(localQueueId, &error);
        // Through this service, on the thread the receiver lives in: the worker
        // never reads the receiver itself (review 134.2).
        QMetaObject::invokeMethod(service, [guard, callback, queues, error]() {
            if (guard)
                callback(queues, error);
        }, Qt::QueuedConnection);
    });
}

void PostHistoryService::requestPostDetails(qint64 postId,
                                            QObject *receiver,
                                            const DetailsCallback &callback)
{
    if (!receivable(receiver) || !callback)
        return;
    QPointer<QObject> guard(receiver);
    _invokeQueued([=, service = this](PostHistoryWorker *worker) {
        PostHistoryStore::PostDetails details;
        QString err;
        const bool ok = worker->loadPostDetails(postId, &details, &err);
        // Through this service, on the thread the receiver lives in: the worker
        // never reads the receiver itself (review 134.2).
        QMetaObject::invokeMethod(service, [guard, callback, ok, details, err]() {
            if (guard)
                callback(ok, details, err);
        }, Qt::QueuedConnection);
    });
}

// --- queue manager -------------------------------------------------------------------------

void PostHistoryService::setOwnerId(const QString &ownerId)
{
    _invokeBlocking([ownerId](PostHistoryWorker *worker) { worker->store().setOwnerId(ownerId); });
}

queue::QueueCommit PostHistoryService::commitQueueTransaction(
    const queue::QueueTransaction &transaction)
{
    queue::QueueCommit result;
    if (!_invokeBlocking([&](PostHistoryWorker *worker) {
        result = worker->store().commitQueueTransaction(transaction);
    }))
        result.error = QStringLiteral("history service unavailable");
    return result;
}

QString PostHistoryService::databaseFile()
{
    QString file;
    _invokeBlocking([&](PostHistoryWorker *worker) { file = worker->store().databaseFile(); });
    return file;
}

std::optional<queue::QueueSnapshot> PostHistoryService::loadQueueSnapshot(const QString &queueId,
                                                                          QString *error)
{
    std::optional<queue::QueueSnapshot> snapshot;
    QString err = QStringLiteral("history service unavailable");
    _invokeBlocking([&](PostHistoryWorker *worker) {
        err.clear();
        snapshot = worker->store().loadQueueSnapshot(queueId, &err);
    });
    if (error)
        *error = err;
    return snapshot;
}

QHash<QString, int> PostHistoryService::queueIds(QString *error)
{
    QHash<QString, int> ids;
    _invokeBlocking([&](PostHistoryWorker *worker) { ids = worker->store().queueIds(error); });
    return ids;
}
