// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// NgPost and the queue engine (plan_queue.md lot C3), used only while
// queueEngineEnabled(). The chain is built once, in this order, and torn down
// the other way round:
//
//   owner lock -> history service -> queue store -> PostQueue
//              -> PostingJobExecutor -> QueueScheduler
//
// Every post enters through admitPost() or admitResume(): the admission is
// durable before any runtime exists, and the scheduler alone starts work.
// _activeJob stays a view on the transferring runtime, never its owner.
//
//========================================================================

#include "NgPost.h"

#include "PostCmdRunner.h"
#include "PostingJob.h"
#include "PostingJobExecutor.h"
#include "PostingJobOptionsCodec.h"
#include "history/HistoryQueueStore.h"
#include "history/OrphanClaims.h"
#include "history/PostHistoryService.h"
#include "history/QueueReconstruction.h"
#include "history/ResumePlanner.h"
#include "queue/OwnerLock.h"
#include "queue/PostQueue.h"
#include "queue/QueueResourceGuard.h"
#include "queue/QueueRestore.h"
#include "queue/QueueScheduler.h"
#include "tools/ExternalToolProcess.h"
#include "tools/ExternalToolResolver.h"
#include "utils/NativeFileIdentity.h"
#include "vpn/VpnManager.h"
#ifdef __USE_HMI__
#include "hmi/AutoPostWidget.h"
#include "hmi/MainWindow.h"
#include "hmi/PostingWidget.h"
#include "hmi/QueueTableModel.h"
#endif

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QScopedValueRollback>
#include <QStorageInfo>
#include <QUuid>

#include <limits>
#include <memory>
#include <utility>

using namespace queue;

namespace
{

QList<PersistedSource> capturedSources(const QFileInfoList &files)
{
    QList<PersistedSource> sources;
    for (const QFileInfo &file : files) {
        PersistedSource source;
        source.path = file.absoluteFilePath();
        source.isDir = file.isDir();
        source.sizeBytes = file.isDir() ? NgPost::recursiveSize(file) : file.size();
        source.mtimeEpoch = file.lastModified().toSecsSinceEpoch();
        sources << source;
    }
    return sources;
}

QByteArray readAll(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

//! The memory limits of this process's cgroup v2 and of each one above it.
QList<QueueResourceGuard::CgroupMemory> cgroupMemoryLevels()
{
    QList<QueueResourceGuard::CgroupMemory> levels;
#ifdef Q_OS_LINUX
    QString path;
    for (const QByteArray &line : readAll(QStringLiteral("/proc/self/cgroup")).split('\n'))
        if (line.startsWith("0::"))
            path = QString::fromUtf8(line.mid(3)).trimmed();
    if (path.isEmpty())
        return levels;
    for (QString dir = path;; dir = QFileInfo(dir).path()) {
        const QString base = QStringLiteral("/sys/fs/cgroup")
            + (dir == QLatin1String("/") ? QString() : dir);
        const QByteArray max = readAll(base + QStringLiteral("/memory.max"));
        if (!max.isEmpty())
            levels << QueueResourceGuard::CgroupMemory{
                max,
                readAll(base + QStringLiteral("/memory.current"))
            };
        if (dir == QLatin1String("/") || dir.isEmpty())
            break;
    }
#endif
    return levels;
}

//! Free bytes of the file system holding @p root, as a new file could take
//! them; -1 when that cannot be told (lot C6.8). One in memory (tmpfs) takes
//! them out of the RAM too: no more than the memory left (review 66b.4).
qint64 storageFreeBytes(const QString &root, double ramRatio)
{
    const QStorageInfo storage(root);
    if (!storage.isValid() || !storage.isReady())
        return -1;
    const qint64 free = storage.bytesAvailable();
    const QByteArray type = storage.fileSystemType();
    if (type != "tmpfs" && type != "ramfs")
        return free;
    qint64 memory = QueueResourceGuard::memoryLeft(readAll(QStringLiteral("/proc/meminfo")),
                                                   cgroupMemoryLevels());
    if (memory < 0)
        return -1;
    // What a file takes in memory, TMP_RAM_RATIO times its size (review 68.7).
    if (ramRatio > 1.0)
        memory = static_cast<qint64>(static_cast<double>(memory) / ramRatio);
    return type == "ramfs" ? memory : qMin(free, memory); // a ramfs has no size of its own
}


//! Its device and mount point: two roots on one file system are one storage.
QString storageKey(const QString &root)
{
    const QStorageInfo storage(root);
    if (!storage.isValid())
        return {};
    return QString::fromLocal8Bit(storage.device()) + QLatin1Char('\n') + storage.rootPath();
}

} // namespace

bool NgPost::_ensureQueueEngine()
{
    if (_restoreIncomplete && !_postQueue) {
        // A restoration that could not even load at start: done first, what
        // it took over rebuilt, the queue held as its restoration holds it;
        // never run on part of the history (review 66a.1).
        if (!_openQueue())
            return false;
        if (_queueRestorePaused)
            _postQueue->setPaused(true);
        _startQueue();
        if (!_completeRestoration())
            _error(tr("The queue stays paused: what an earlier session left could not all be "
                      "restored yet."),
                   ERROR_CODE::ERR_HISTORY);
        else if (_queueRestorePaused && !_postQueue->order(Domain::Session).isEmpty()) {
            // The lot it brought back, with the banner a start would show (68.5).
            _restoredLot = _postQueue->order(Domain::Session);
            _restoreBanner = _restoreAsks;
            _log(tr("Posts left by an earlier session are back in the queue (%1), paused: resume "
                    "the queue to send them.")
                     .arg(_restoredLot.size()));
        }
        emit postingStateChanged();
        return true;
    }
    return _openQueue() && _startQueue();
}

bool NgPost::_openQueue(std::optional<Domain> claimInto, orphanclaims::Result *claimed)
{
    if (_postQueue)
        return true;
#ifdef NGPOST_TESTING
    if (_queueEngineUnavailableForTest)
        return false;
#endif
    QString error;
    if (!_ensureHistoryStore())
        return false;
    // The database file as SQLite opened it, by its one name (the history is
    // never opened by another, lot C6.2): the locks live by it, and, once
    // the queue runs, the history keeps it for the whole session. No file,
    // no locks: a queue needs a history that outlives its process.
    if (!_ownerLock) {
        const QString lockSpace = _historyService->databaseFile();
        if (lockSpace.isEmpty()) {
            _error(tr("History database error: %1")
                       .arg(QStringLiteral("the history database is kept in no file: set POST_DB "
                                           "to a file to queue posts")),
                   ERROR_CODE::ERR_HISTORY);
            return false;
        }
        auto lock = std::make_unique<OwnerLock>(lockSpace);
        if (!lock->acquire(&error)) {
            _error(tr("History database error: %1").arg(error), ERROR_CODE::ERR_HISTORY);
            return false;
        }
        _historyService->setOwnerId(lock->ownerId());
        // Kept from now on, whatever follows: lots this session claims belong
        // to this owner and this queue, and a retry finds them there (C6.6b).
        _ownerLock = lock.release();
        _queueLockSpace = lockSpace;
        _sessionQueueId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        if (claimInto && claimed)
            _claimAtStart(*claimInto, claimed);
    }
    _queueStore = new ServiceQueueStore(_historyService);
    _postQueue = new PostQueue(_queueStore, _sessionQueueId, this);
    bool loaded = true;
#ifdef NGPOST_TESTING
    if (std::exchange(_failQueueLoadForTest, false)) {
        loaded = false;
        error = QStringLiteral("injected");
    }
#endif
    if (!loaded || !_postQueue->load(&error)) {
        _error(tr("History database error: %1").arg(error), ERROR_CODE::ERR_HISTORY);
        delete _postQueue;
        _postQueue = nullptr;
        delete _queueStore;
        _queueStore = nullptr;
        return false;
    }
    // Where no stop of a tool can be proven ("unavailable"), a compression renaming its
    // sources aside could never give them back: refused before anything is
    // written (lot C5.12).
    _postQueue->setRecipeGuard([](const PersistedQueueOptions &options) {
        return options.job.doCompress && options.job.obfuscateFileName
                && !ExternalToolProcess::provesStops()
            ? QStringLiteral("source_moves_unprovable")
            : QString();
    });
    // A generated password lost before any transfer is drawn again, as its
    // admission drew it (C6.4, wired at C6.6b).
    _postQueue->setRerollFunction([this](PersistedQueueOptions &options) {
        if (options.passwordOrigin != PasswordOrigin::Generated)
            return;
        options.job.rarPass = randomPass(
            options.passwordLength > 0 ? static_cast<uint>(options.passwordLength) : _lengthPass);
        options.job.passwordGenerated = true;
    });
    // "Try again" asks what blocked it, now (review 66d.7): the room, the
    // tools; any other block is lifted for a new attempt.
    _postQueue->setRevalidateFunction([this](const QueueEntry &entry) -> BlockReason {
        if (entry.blocked.code == QLatin1String(queue::kResourcesBlock) && _queueScheduler)
            return _queueScheduler->spaceBlock(entry);
        if (entry.blocked.code == QLatin1String(queue::kStepToolMissing) && _toolsMissing(entry))
            return entry.blocked;
        return {};
    });
    // Revalidating an entry its restoration blocked replays that restoration.
    _postQueue->setRestoreFunction([this](qint64 postId) {
        const queuerestore::EntryReport report = queuerestore::restore(*_postQueue,
                                                                       _storeAccess(),
                                                                       postId,
                                                                       _restoreHooks());
        return report.error.isEmpty();
    });
    return true;
}

int NgPost::_preparedAhead() const
{
    // PREPARE_PACKING allows anticipation, QUEUE_PREPARED_MAX says how far:
    // 2 posts ahead unless set (arbitrage 43, point 14).
    if (!_preparePacking)
        return 0;
    return _queuePreparedMax >= 0 ? _queuePreparedMax : 2;
}

void NgPost::_updateQueueRoom()
{
    if (_queueScheduler)
        _queueScheduler->setRoom(_preparedAhead(), _queueTmpMarginMb * 1024 * 1024);
}

QString NgPost::temporaryRoot() const
{
#ifdef __USE_TMP_RAM__
    if (useTmpRam())
        return _ramPath;
#endif
    return _tmpPath.isEmpty() ? QDir::tempPath() : _tmpPath;
}

qint64 NgPost::temporaryFreeBytes() const
{
#ifdef __USE_TMP_RAM__
    return storageFreeBytes(temporaryRoot(), ramRatio());
#else
    return storageFreeBytes(temporaryRoot(), 1.0);
#endif
}

bool NgPost::_startQueue()
{
    if (_queueScheduler)
        return true;
    if (!_postQueue)
        return false;
    _queueExecutor = new PostingJobExecutor(_postQueue,
                                            [this](const QueueEntry &entry,
                                                   const JobExecutionContext &context) {
        return _createQueueRuntime(entry, context);
    },
                                            _ownerLock->ownerId(),
                                            this);
    _queueExecutor->setRepairFactory(
        [this](const QueueEntry &entry, const JobExecutionContext &context, QString *why) {
        return _createRepairRuntime(entry, context, why);
    });
    _connectQueueExecutor();

    // The temporary space (lot C6.8): a preparation starts only where it fits
    // with the margin kept free; the head waits for room, never fails for it.
    QueueScheduler::Budget budget;
    budget.preparedMax = _preparedAhead();
    budget.marginBytes = _queueTmpMarginMb * 1024 * 1024;
#ifdef __USE_TMP_RAM__
    const double ratio = ramRatio();
#else
    const double ratio = 1.0;
#endif
    // A RAM folder, TMP_DIR as well as TMP_RAM, with TMP_RAM_RATIO (68.7).
    budget.freeBytes = [ratio](const QString &root) { return storageFreeBytes(root, ratio); };
    budget.storageOf = storageKey;
    // Where a preparation writes, chosen before its set records it (lot C5.8).
    budget.rootFor = [this](const QueueEntry &entry, qint64 estimate) {
        return preparationRoot(entry, estimate);
    };
    budget.measureSources = &NgPost::_measureSources;
    _queueScheduler = new QueueScheduler(_postQueue, _queueExecutor, budget, this);
    _queueScheduler->setNothingLeftCheck(
        [this](const QueueEntry &entry) { return _finalizeIfNothingLeft(entry); });
    // With a window, a failed preparation stays in the queue, blocked, its tab
    // and its Auto line saying so, for "Resolve…" (lot F5, reviews 66b.3,
    // 66d.7); a command line run ends it as failed, as it always did, but for
    // --queue_restore, that finds it there the next time (lot C8d).
    const bool kept = useHMI() || _queueCommand.kind == QueueCommand::Kind::Restore;
    _queueScheduler->setPreparationFailurePolicy(kept ? QueueScheduler::PreparationFailure::Block
                                                      : QueueScheduler::PreparationFailure::Retire);
    _connectQueueVpn();
    _connectQueueEvents();
    emit queueStarted();
    return true;
}

queue::QueueExecutor *NgPost::queueExecutor() const
{
    return _queueExecutor;
}

PostingWidget *NgPost::queueViewOf(qint64 postId) const
{
#ifdef __USE_HMI__
    return _queueViews.value(postId);
#else
    Q_UNUSED(postId)
    return nullptr;
#endif
}

void NgPost::followQueuedPost(qint64 postId, PostingWidget *view)
{
#ifdef __USE_HMI__
    if (!view)
        return;
    _queueViews.insert(postId, view);
    PostingJob *job = _queueExecutor ? _queueExecutor->runtime(postId) : nullptr;
    if (!job)
        return;
    job->attachWidget(view);
    // Sending or finishing its NZB: followed to its end, as its own tab is,
    // so a post sent never comes back as a draft.
    const QueueEntry *entry = _postQueue ? _postQueue->find(postId) : nullptr;
    if (entry
        && (entry->lifecycle == Lifecycle::Posting || entry->lifecycle == Lifecycle::Finalizing))
        view->bindQueueRuntime(job); // its progress from now on
#else
    Q_UNUSED(postId)
    Q_UNUSED(view)
#endif
}

//! The VPN of the queue: the admission of a transfer, and the side-effect free
//! check a "post now" switch makes before interrupting the post being sent.
NgPost::PostNowVpn NgPost::postNowVpn() const
{
    PostNowVpn vpn;
    if (!_vpnManager)
        return vpn;
    bool startsTunnel = false;
    const bool needsVpn = _vpnManager->jobNeedsVpn(_nntpServers);
    switch (_vpnManager->preflightJob(needsVpn, &startsTunnel, &vpn.why)) {
    case VpnManager::Admission::Proceed:
        // Ready is said too: it may be lost before the switch (review 175.1).
        // Switched on for every post but unusable, it is not required now,
        // yet may be again once usable (177.1).
        vpn.effect = startsTunnel        ? PostNowVpn::Effect::StartsTunnel
            : needsVpn                   ? PostNowVpn::Effect::Ready
            : _vpnManager->autoConnect() ? PostNowVpn::Effect::NotRequired
                                         : PostNowVpn::Effect::None;
        break;
    case VpnManager::Admission::Wait: vpn.effect = PostNowVpn::Effect::Waits; break;
    case VpnManager::Admission::Blocked: vpn.effect = PostNowVpn::Effect::Blocked; break;
    }
    return vpn;
}

void NgPost::_connectQueueVpn()
{
    // A tunnel healthy again, with no change of state: a "post now" that
    // waited for it is looked at again (review 68.6).
    if (_vpnManager)
        connect(_vpnManager,
                &VpnManager::healthChanged,
                this,
                [this](VpnManager::VpnHealth health) {
            if (health == VpnManager::VpnHealth::Healthy && _queueScheduler
                && !_postQueue->intent().isNull())
                QMetaObject::invokeMethod(_queueScheduler,
                                          &QueueScheduler::reevaluate,
                                          Qt::QueuedConnection);
        });
    // "Post now": the target's VPN asked before the post being sent is
    // interrupted, with no effect on the tunnel (lot C6.10); the admission
    // after the switch stays the one that starts it.
    _queueScheduler->setSwitchPreflight([this](const QueueEntry &target, const QueueEntry &) {
        const PostNowVpn vpn = postNowVpn();
        switch (vpn.effect) {
        case PostNowVpn::Effect::None:
        case PostNowVpn::Effect::NotRequired:
        case PostNowVpn::Effect::Ready: return QueueScheduler::Admission::Proceed;
        case PostNowVpn::Effect::StartsTunnel:
            _log(tr("The post being sent is interrupted for %1, then the VPN it needs is "
                    "started.")
                     .arg(target.name));
            return QueueScheduler::Admission::Proceed;
        case PostNowVpn::Effect::Waits: return QueueScheduler::Admission::Wait;
        case PostNowVpn::Effect::Blocked: break;
        }
        _error(tr("%1 is not posted now, the post being sent keeps its place: %2")
                   .arg(target.name, vpn.why));
        return QueueScheduler::Admission::Blocked;
    });
    _queueScheduler->setAdmission([this](const QueueEntry &) {
        if (!_vpnManager)
            return QueueScheduler::Admission::Proceed;
        switch (_vpnManager->admitJob(_nntpServers, _vpnManager->jobNeedsVpn(_nntpServers))) {
        case VpnManager::Admission::Proceed: return QueueScheduler::Admission::Proceed;
        case VpnManager::Admission::Wait: return QueueScheduler::Admission::Wait;
        case VpnManager::Admission::Blocked: break;
        }
        return QueueScheduler::Admission::Blocked;
    });
}

// --- restoration at start-up (plan_queue.md §6.3, lot C6.6b) ------------------------------------

queuerestore::StoreAccess NgPost::_storeAccess() const
{
    PostHistoryService *history = _historyService;
    return [history](const std::function<void(PostHistoryStore &)> &work) {
        if (history)
            history->runOnStore(work);
    };
}

queuerestore::Hooks NgPost::_restoreHooks() const
{
    queuerestore::Hooks hooks;
    // The entry's own secret first; then, the transfer begun, what its NZB
    // files prove; a history that cannot say where they are tells nothing.
    hooks.secret = [this](const QueueEntry &entry,
                          bool resume) -> std::optional<RestoreChecks::Secret> {
        const RestoreChecks::Secret own = queuerestore::entrySecret(entry);
        if (own != RestoreChecks::Secret::Missing || !resume)
            return own;
        QString why;
        if (!_provenSecretOf(entry.postId, &why).isEmpty())
            return RestoreChecks::Secret::Available;
        if (queue::stepErrorIs(why, queue::kStepStoreFailed))
            return std::nullopt;
        return RestoreChecks::Secret::Missing;
    };
    return hooks;
}

void NgPost::_claimAtStart(Domain into, orphanclaims::Result *claimed)
{
    // On the worker, in one go: what owners gone left, then only what this
    // session now holds, and nobody's, normalized (C6.6b).
    const QString lockSpace = _queueLockSpace;
    const QString queueId = _sessionQueueId;
    const bool ran = _historyService->runOnStore([&](PostHistoryStore &store) {
        *claimed = _queueCommand.kind == QueueCommand::Kind::Restore
            ? orphanclaims::claimEverything(store, lockSpace, queueId)
            : orphanclaims::claim(store, lockSpace, queueId, into);
        QString err;
        if (!store.normalizeAcquiredPosts(true, &err) && claimed->error.isEmpty())
            claimed->error = err;
    });
    if (!ran && claimed->error.isEmpty())
        claimed->error = QStringLiteral("history store is not available");
    if (claimed->abandonedIntents > 0) {
        _restoreIntentDropped = true;
        _log(tr("A \"post now\" asked before ngPost stopped is not replayed: the posts "
                "it concerned keep their place."));
    }
}

NgPost::QueueRestore NgPost::_effectiveQueueRestore(bool gui)
{
    if (gui)
        return _queueRestore == QueueRestore::Default ? QueueRestore::Ask : _queueRestore;
    // Without a window, nobody could take a paused queue up again (§7).
    if (_queueRestore == QueueRestore::Ask || _queueRestore == QueueRestore::Paused) {
        _log(tr("QUEUE_RESTORE = %1 needs a window: without it, the posts an earlier session "
                "left queued are kept apart, not run.")
                 .arg(_queueRestore == QueueRestore::Ask ? QStringLiteral("ask")
                                                         : QStringLiteral("paused")));
        return QueueRestore::Never;
    }
    return _queueRestore == QueueRestore::Default ? QueueRestore::Never : _queueRestore;
}

void NgPost::_restorePersistedQueue(bool gui)
{
    if (!_queueEngine || _postQueue)
        return; // once, before anything else of the queue
    const QueueRestore policy = _effectiveQueueRestore(gui);
    _restoreAsks = policy == QueueRestore::Ask; // its banner, even restored later (68.5)
    const Domain claimInto = policy == QueueRestore::Never ? Domain::Deferred : Domain::Session;
    orphanclaims::Result claimed;
    if (!_openQueue(claimInto, &claimed)) {
        // Nothing loaded, perhaps something already taken over: claimed again
        // and rebuilt before anything runs. Taken into this session's queue,
        // it waits for the user, as a restoration not complete does (66a.1).
        _restoreIncomplete = true;
        _retryClaimInto = claimInto;
        if (claimInto == Domain::Session) {
            _queueRestorePaused = true;
            _queuePaused = true;
        }
        emit postingStateChanged();
        return;
    }
    for (const QString &owner : std::as_const(claimed.uncertain))
        _log(tr("The queue of another ngPost session (%1) is left as it is: whether that "
                "session still runs cannot be told.")
                 .arg(owner));
    bool complete = claimed.error.isEmpty();
    if (!complete) {
        // Asked again, with the same owner and queue, when the user resumes.
        _retryClaimInto = policy == QueueRestore::Never ? Domain::Deferred : Domain::Session;
        _error(tr("The posts an earlier session left could not all be taken over: %1")
                   .arg(claimed.error),
               ERROR_CODE::ERR_HISTORY);
    }
    complete = _rebuildRestoredQueue() && complete;
    _startQueue();
    _restoreIncomplete = !complete;
    // Nothing runs before the user says so, and never beside a restoration
    // not complete; a lot kept apart (never) runs nothing anyway.
    const bool restored = !_postQueue->order(Domain::Session).isEmpty();
    if (!complete
        || (restored && (policy == QueueRestore::Ask || policy == QueueRestore::Paused))) {
        _queueRestorePaused = true;
        _queuePaused = true;
        _postQueue->setPaused(true);
        _restoredLot = _postQueue->order(Domain::Session);
        _restoreBanner = restored && policy == QueueRestore::Ask;
        if (restored)
            _log(tr("Posts left by an earlier session are back in the queue (%1), paused: resume "
                    "the queue to send them.")
                     .arg(_postQueue->order(Domain::Session).size()));
    }
    QMetaObject::invokeMethod(_queueScheduler, &QueueScheduler::reevaluate, Qt::QueuedConnection);
    emit postingStateChanged(); // a window shows what waits for its answer (lot C7a.3)
}

QList<qint64> NgPost::restoredLot() const
{
    QList<qint64> lot;
    if (!_postQueue)
        return lot;
    for (qint64 id : _restoredLot)
        if (const QueueEntry *entry = _postQueue->find(id);
            entry && entry->domain == Domain::Session)
            lot << id;
    return lot;
}

bool NgPost::restoreBannerWanted() const
{
    return _restoreBanner && _queueRestorePaused && !restoredLot().isEmpty();
}

void NgPost::dismissRestoreBanner()
{
    // The queue stays paused: the bottom bar's Resume takes it up.
    _restoreBanner = false;
    _restoreIntentDropped = false;
    emit postingStateChanged();
}

bool NgPost::deferRestoredLot(QString *why)
{
    // A post whose settings cannot be read cannot be written again either:
    // the lot is set aside whole or not at all, never part of it unsaid
    // (review 66d.6); such a post is taken out first.
    const QList<qint64> lot = restoredLot();
    int unreadable = 0;
    for (qint64 id : lot)
        if (const QueueEntry *entry = _postQueue->find(id);
            entry && entry->blocked.code == QLatin1String(queue::kOptionsUnreadable))
            ++unreadable;
    if (unreadable > 0) {
        if (why)
            *why = tr("%1 of them have settings that cannot be read: clear them first")
                       .arg(unreadable);
        return false;
    }
    if (!lot.isEmpty()) {
        const QueueCommandResult result = _postQueue->deferEntries(lot);
        if (!result.ok()) {
            if (why)
                *why = result.message.isEmpty()
                    ? result.errorCode
                    : result.errorCode + QStringLiteral(": ") + result.message;
            return false;
        }
        _log(tr("The %1 restored posts are set aside: kept, they run only once taken up again.")
                 .arg(lot.size()));
    }
    _restoreBanner = false;
    resume(); // the restoration pause ends
    return true;
}

bool NgPost::clearRestoredLot(bool discardArchives, QString *why)
{
    const QList<qint64> lot = restoredLot();
    if (!lot.isEmpty()) {
        const QueueCommandResult result = _postQueue->remove(
            lot,
            discardArchives ? RemovePolicy::DiscardPreparedArchives : RemovePolicy::Default,
            _postQueue->view());
        if (!result.ok()) {
            if (why)
                *why = result.message.isEmpty()
                    ? result.errorCode
                    : result.errorCode + QStringLiteral(": ") + result.message;
            return false;
        }
    }
    _restoreBanner = false;
    resume();
    return true;
}

bool NgPost::_rebuildRestoredQueue()
{
    // What this session took over out of any queue: recovered first (C6.3).
    QList<qint64> toRecover;
    QString err;
    _historyService->runOnStore([&](PostHistoryStore &store) {
        toRecover = store.postsToRecover(&err).value_or(QList<qint64>());
    });
    bool complete = err.isEmpty();
    for (qint64 postId : std::as_const(toRecover)) {
        if (_postQueue->find(postId))
            continue; // its restoration recovers it first
        bool released = false;
        QString why;
        if (!_historyService->recoverPost(postId, &released, &why)) {
            complete = false;
            _error(tr("History database error: %1").arg(why), ERROR_CODE::ERR_HISTORY);
        }
    }
    // Then the queue, entry by entry, as the history holds it (C6.4).
    const QList<queuerestore::EntryReport> reports = queuerestore::reconstruct(*_postQueue,
                                                                               _storeAccess(),
                                                                               _restoreHooks());
    for (const queuerestore::EntryReport &report : reports) {
        if (!report.error.isEmpty()) {
            complete = false;
            _error(tr("Post %1 could not be restored: %2").arg(report.postId).arg(report.error),
                   ERROR_CODE::ERR_HISTORY);
        } else if (!report.recovery.isEmpty())
            _log(tr("Post %1 waits for its recovery (%2).")
                     .arg(report.postId)
                     .arg(report.recovery.join(QStringLiteral(", "))));
    }
    return complete;
}

bool NgPost::_completeRestoration()
{
    if (!_restoreIncomplete)
        return true;
    if (!_postQueue) {
        // Not even loaded: built again now, nothing claimed this time.
        if (!_openQueue())
            return false;
        _startQueue();
    }
    if (_retryClaimInto) {
        // What the first try could not take over, taken now, then read again.
        orphanclaims::Result claimed;
        _claimAtStart(*_retryClaimInto, &claimed);
        QString err = claimed.error;
        if (err.isEmpty() && !_postQueue->load(&err) && err.isEmpty())
            err = QStringLiteral("store_failed");
        if (!err.isEmpty()) {
            _error(tr("The posts an earlier session left could not all be taken over: %1").arg(err),
                   ERROR_CODE::ERR_HISTORY);
            return false;
        }
        _retryClaimInto.reset();
    }
    _restoreIncomplete = !_rebuildRestoredQueue();
    return !_restoreIncomplete;
}

void NgPost::_normalizeLegacyPosts()
{
    // A command line post or resume of the queue engine: only what nobody
    // holds, out of any queue, as earlier builds left it (C6.6b).
    if (!_queueEngine || _legacyNormalized || !_ensureHistoryStore())
        return;
    _legacyNormalized = true;
    QString err;
    _historyService->runOnStore(
        [&err](PostHistoryStore &store) { store.normalizeAcquiredPosts(false, &err); });
    if (!err.isEmpty())
        _error(tr("History cleanup failed: %1").arg(err), ERROR_CODE::ERR_HISTORY);
}

void NgPost::_connectQueueExecutor()
{
    connect(_queueExecutor,
            &PostingJobExecutor::runtimeActivated,
            this,
            &NgPost::_onQueueRuntimeActivated);
    connect(_queueExecutor,
            &PostingJobExecutor::transferEnded,
            this,
            &NgPost::_onQueueTransferEnded);
    connect(_queueExecutor, &PostingJobExecutor::runtimeEnded, this, &NgPost::_onQueueRuntimeEnded);
    connect(_queueExecutor, &PostingJobExecutor::runtimeKept, this, &NgPost::_onQueueRuntimeKept);
    connect(_queueExecutor,
            &PostingJobExecutor::localWorkQueued,
            this,
            [this](qint64 postId, const QString &, bool postActionsQueued) {
        _onQueueLocalWorkQueued(postId, postActionsQueued);
    });
    // Queued: a task may report its end while it is being handed over, before
    // its post is known to wait for it.
    if (_postCmdRunner)
        connect(_postCmdRunner,
                &PostCmdRunner::taskFinished,
                this,
                [this](qint64 postId, const QString &, quint64, bool) {
            if (_ownersAwaitingTasks.remove(postId))
                _releaseQueuedPost(postId);
        },
                Qt::QueuedConnection);
}

void NgPost::_connectQueueEvents()
{
    connect(_queueScheduler,
            &QueueScheduler::technicalPauseChanged,
            this,
            [this](bool paused, const QString &reason) {
        if (_leftRun)
            _limitLeftRunWait(paused);
        if (paused) {
            // An unproven stop is no database error: the queue waits for a restart.
            if (reason == QLatin1String("quiesce_failed")
                || reason == QLatin1String(queue::kStepToolUnproven))
                _error(tr("The queue waits: ngPost could not make sure that a post stopped "
                          "(%1). Its files are left as they are until ngPost restarts.")
                           .arg(reason),
                       ERROR_CODE::ERR_HISTORY); // the exit code it always had
            else if (reason == QLatin1String("sources_pending_recovery"))
                _error(tr("The queue waits: some source files are still under their obfuscated "
                          "name. They are left as they are until ngPost restarts."),
                       ERROR_CODE::ERR_HISTORY);
            // Said, but no failure: the post goes on once the history holds
            // what it sent; a close that cannot wait says it failed (C6.5).
            else if (reason == QLatin1String(queue::kHistoryFlushPending))
                _error(tr("The queue waits: the history cannot record what was just sent yet. "
                          "ngPost tries again."));
            else
                _error(tr("History database error: %1").arg(reason), ERROR_CODE::ERR_HISTORY);
            // A stop that could not be written: Cancel and Resume must stay
            // available to ask again.
            _cancelingAll = false;
            if (_queueClosing)
                QMetaObject::invokeMethod(this, &NgPost::_checkQueueClosed, Qt::QueuedConnection);
        }
        emit postingStateChanged();
        maybeFinishApplication();
    });
    // A global cancel takes out too what a stop under way brings back to the
    // queue (a hold or a switch kept it): nothing stays behind (review 66d.3).
    connect(_postQueue, &PostQueue::entryChanged, this, [this](qint64 postId) {
        const QueueEntry *entry = _postQueue->find(postId);
        if (!_cancelingAll || !entry || entry->domain != Domain::Session
            || entry->slot != Slot::None)
            return;
        // A finalization brought in meanwhile (a lot restored) waits for a
        // queue the cancel paused: abandoned as those it found (review 130.2).
        if (entry->lifecycle == Lifecycle::Finalizing) {
            QMetaObject::invokeMethod(this,
                                      &NgPost::_abandonFinalizationsForCancel,
                                      Qt::QueuedConnection);
            return;
        }
        if (!_postQueue->capabilityOf(Action::Remove, postId).allowed)
            return;
        QMetaObject::invokeMethod(this, [this] {
            if (!_cancelingAll || !_postQueue || _removeQueuedPosts(false))
                return;
            _cancelingAll = false; // not all taken out: Cancel and Resume stay asked
            _queuePaused = true;
            emit postingStateChanged();
        }, Qt::QueuedConnection);
    });
    // A post kept blocked says so in its tab and its Auto line (lot F5).
    connect(_postQueue, &PostQueue::entryChanged, this, &NgPost::_showBlockState);
    // Taken out before any runtime of its went on: what it prepared and no
    // resume needs is cleaned now, proven ours, and the post let go; its
    // history keeps it to the next start otherwise (review 66d.5).
    connect(_postQueue, &PostQueue::retired, this, [this](const QList<qint64> &postIds) {
        for (qint64 postId : postIds)
            _recoverRepairedPost(postId);
    });
    // The end of the last entry is what lets the application finish.
    connect(_postQueue, &PostQueue::entryRemoved, this, [this](qint64 postId) {
        _resourcesSaid.remove(postId);
        _blockShown.remove(postId);
#ifdef __USE_HMI__
        // Still followed by a tab: it left the queue without transferring.
        if (PostingWidget *view = _queueViews.take(postId))
            view->onQueuedPostRemoved();
        // An Auto post that ended before any transfer closes its line too.
        const QString autoRow = _autoRows.take(postId);
        if (!autoRow.isEmpty() && _hmi)
            _hmi->autoWidget()->updateFinishedJob(autoRow, 0, 0, 0, postId);
#else
        Q_UNUSED(postId)
#endif
        if (!hasPostingJobs() && !_queueClosing) {
            _queuePaused = false;
            _queueRestorePaused = false;
            _cancelingAll = false;
            if (_postQueue->isPaused())
                _postQueue->setPaused(false); // paused by a global cancel
        }
        emit postingStateChanged();
        QMetaObject::invokeMethod(this, &NgPost::maybeFinishApplication, Qt::QueuedConnection);
    });
    connect(_postQueue, &PostQueue::changed, this, [this] {
        if (_queueClosing)
            QMetaObject::invokeMethod(this, &NgPost::_checkQueueClosed, Qt::QueuedConnection);
    });
    connect(_postQueue, &PostQueue::entryChanged, this, [this](qint64 postId) {
        const QueueEntry *entry = _postQueue->find(postId);
        if (!entry || !entry->blocked.isBlocked()) {
            _resourcesSaid.remove(postId); // said again if it waits again
            return;
        }
        if (entry->blocked.code == QLatin1String(kResourcesBlock))
            _sayResourcesBlock(*entry);
        // Cancel all asked while its F2 was under way: that F2 failed, it is
        // abandoned too, so the cancel ends (lot C6.5).
        if (_cancelingAll && entry->lifecycle == Lifecycle::Finalizing)
            QMetaObject::invokeMethod(this,
                                      &NgPost::_abandonFinalizationsForCancel,
                                      Qt::QueuedConnection);
        QMetaObject::invokeMethod(this, &NgPost::maybeFinishApplication, Qt::QueuedConnection);
    });
}

NothingLeft NgPost::_finalizeIfNothingLeft(const QueueEntry &entry)
{
    QString err;
    const auto facts = _historyService ? _historyService->restoreFacts(entry.postId, &err)
                                       : std::nullopt;
    // Unreadable, or another run than the one the queue holds: nothing is
    // decided on it, and nothing starts (C6.5d).
    if (!facts || facts->runId != entry.runId)
        return NothingLeft::StoreFailed;
    // The decision its restoration would take, written under the same guards
    // (owner, run, facts unchanged). Only something left to send goes on to a
    // transfer; anything else is applied and never activated: F1 then
    // Finalizing, its recovery first, its retirement, a block.
    const RestoreDecision decision = decideRestore(entry, *facts, RestoreChecks{});
    switch (decision.step) {
    case RestoreStep::Resume: return NothingLeft::SomethingLeft;
    case RestoreStep::Finalize:
    case RestoreStep::Recover:
    case RestoreStep::Retire:
    case RestoreStep::Block: break;
    case RestoreStep::Keep:
    case RestoreStep::Prepared:
    case RestoreStep::Requeue:
        // Not for an engaged manifest (decideRestore): left to its activation's
        // own guards, never remembered.
        return NothingLeft::Blocked;
    }
    if (!_postQueue->engineRestore(entry.postId, decision, *facts))
        return NothingLeft::StoreFailed;
    return decision.step == RestoreStep::Finalize ? NothingLeft::Finalizing : NothingLeft::Blocked;
}

void NgPost::_abandonFinalizationsForCancel()
{
    if (!_cancelingAll || !_queueScheduler)
        return;
    if (!_queueScheduler->abandonWaitingFinalizations()) {
        // Not written: as a cancel that could not be written, asked again.
        _cancelingAll = false;
        emit postingStateChanged();
    }
}

void NgPost::_stopQueueRuntimes()
{
    // Decisions first, then the runtimes, whose jobs still write history.
    delete _queueScheduler;
    _queueScheduler = nullptr;
    delete _queueExecutor;
    _queueExecutor = nullptr;
    _activeJob = nullptr; // it was the executor's
    delete _postQueue;
    _postQueue = nullptr;
    delete _queueStore;
    _queueStore = nullptr;
}

void NgPost::_releaseQueueOwner()
{
    // Once the history is flushed and closed: then only may another session
    // claim what this one held.
    delete _ownerLock;
    _ownerLock = nullptr;
}

PersistedQueueOptions NgPost::_queueRecipe(const PostingJobOptions &options) const
{
    PersistedQueueOptions recipe;
    recipe.job = options;
    // Its tools as configured now: what a fix of the configuration reaches.
    recipe.job.rarPathConfigured = options.rarPath == _rarPath;
    recipe.job.par2PathConfigured = options.par2Path == _par2Path;
    _settleRecipePassword(recipe);
    _settleRecipeTools(recipe);
    recipe.sources = capturedSources(options.files);
    _freezePostInfo(recipe.job);
    return recipe;
}

void NgPost::_settleRecipePassword(PersistedQueueOptions &recipe) const
{
    const PostingJobOptions &options = recipe.job;
    // A resume whose password its history announces but cannot give back
    // still announces one (lot C6.5): never published without it.
    if (options.rarPass.isEmpty())
        recipe.passwordOrigin = options.declaredPassword.isEmpty()
                && !options.resumePasswordUnavailable
            ? PasswordOrigin::Absent
            : PasswordOrigin::Declared;
    else if (options.rarPass == _rarPassFixed)
        recipe.passwordOrigin = PasswordOrigin::Fixed;
    else if (options.passwordGenerated)
        recipe.passwordOrigin = PasswordOrigin::Generated;
    else
        recipe.passwordOrigin = PasswordOrigin::Provided;
    recipe.passwordLength = static_cast<int>(options.rarPass.size());
}

void NgPost::_settleRecipeTools(PersistedQueueOptions &recipe) const
{
    const PostingJobOptions &options = recipe.job;
    recipe.archiverFamily.clear();
    recipe.par2Family.clear();
    if (options.doCompress)
        recipe.archiverFamily = (options.rarTool == QLatin1String("7zip")
                                 || (options.rarTool.isEmpty()
                                     && externaltool::archiverForFile(options.rarPath)
                                         == QLatin1String("7zip")))
            ? QStringLiteral("7zip")
            : QStringLiteral("rar");
    if (options.doPar2) {
        const par2::Tool tool = options.par2Tool != par2::Tool::Auto ? options.par2Tool
            : useParPar()                                            ? par2::Tool::ParPar
            : useMultiPar()                                          ? par2::Tool::MultiPar
                                                                     : par2::Tool::Par2cmdline;
        recipe.par2Family = par2::toolName(tool);
    }
}

std::optional<PersistedQueueOptions> NgPost::queueEditRecipe(qint64 postId,
                                                             const PostingJobOptions &fromTab,
                                                             bool *redoesItsSet,
                                                             QString *error) const
{
    const QueueEntry *entry = _postQueue ? _postQueue->find(postId) : nullptr;
    if (!entry) {
        if (error)
            *error = tr("This post is no longer in the queue.");
        return std::nullopt;
    }
    // What it was admitted with, the tab's own fields only taken from it: the
    // rest (servers, groups, tools, frozen post info) stays as it was.
    PersistedQueueOptions recipe = entry->options;
    PostingJobOptions &job = recipe.job;
    const PostingJobOptions stored = entry->options.job;
    job.nzbFilePath = fromTab.nzbFilePath;
    // Another NZB: replaced only as the tab asked (review 80.1).
    if (job.nzbFilePath != stored.nzbFilePath)
        job.overwriteNzb = fromTab.overwriteNzb;
    // The same files: kept as admitted (an Auto post's .nfo, its input paths).
    const auto pathsOf = [](const QFileInfoList &files) {
        QStringList paths;
        for (const QFileInfo &file : files)
            paths << file.absoluteFilePath();
        return paths;
    };
    const bool otherSources = pathsOf(fromTab.files) != pathsOf(stored.files);
    if (otherSources) {
        job.files = fromTab.files;
        job.inputPaths = fromTab.inputPaths;
        recipe.sources = capturedSources(job.files);
    }
    job.doCompress = fromTab.doCompress;
    job.doPar2 = fromTab.doPar2;
    job.rarName = fromTab.rarName;
    job.rarPass = fromTab.rarPass;
    job.passwordGenerated = fromTab.passwordGenerated;
    job.nameGenerated = fromTab.nameGenerated;
    job.obfuscateArticles = fromTab.obfuscateArticles;
    job.obfuscateFileName = fromTab.obfuscateFileName;
    job.lengthName = fromTab.lengthName;
    // Without PAR2 before or after, its redundancy means nothing: kept.
    job.par2Pct = fromTab.doPar2 || stored.doPar2 ? fromTab.par2Pct : stored.par2Pct;
    job.keepRar = fromTab.keepRar;
    job.writePostInfoFile = fromTab.writePostInfoFile;
    job.meta = fromTab.meta;
    job.postInfoTemplate = fromTab.postInfoTemplate;
    job.postInfoOutput = fromTab.postInfoOutput;
    if (job.rarPass != stored.rarPass || job.passwordGenerated != stored.passwordGenerated)
        _settleRecipePassword(recipe);
    if (job.doCompress != stored.doCompress || job.doPar2 != stored.doPar2) {
        // Only the step switched on or off: the other keeps its frozen family.
        const QString archiver = recipe.archiverFamily;
        const QString par2 = recipe.par2Family;
        _settleRecipeTools(recipe);
        if (job.doCompress == stored.doCompress)
            recipe.archiverFamily = archiver;
        if (job.doPar2 == stored.doPar2)
            recipe.par2Family = par2;
    }
    if (job.writePostInfoFile != stored.writePostInfoFile || job.meta != stored.meta
        || job.postInfoTemplate != stored.postInfoTemplate
        || job.postInfoOutput != stored.postInfoOutput) {
        job.postInfoFrozen = false; // settled again, from what the tab says now
        _freezePostInfo(job);
    }
    // Other sources: as the tab names them now, checked again once the history
    // is held; a file replaced meanwhile is refused (lot C7a.7a, review 75.1).
    for (const QFileInfo &file : otherSources ? job.files : QFileInfoList{}) {
        const PathIdentity identity = PathIdentity::of(file.absoluteFilePath());
        if (!identity.target) { // gone since the tab read it: never left out (81.4)
            if (error)
                *error = tr("%1 is no longer there: the changes are not saved")
                             .arg(file.absoluteFilePath());
            return std::nullopt;
        }
        recipe.admittedSources.insert(file.absoluteFilePath(), identity);
    }
    if (redoesItsSet)
        *redoesItsSet = !entry->artifacts.isNull()
            && optionscodec::changedClasses(entry->options, recipe)
                   .contains(FieldClass::ArtifactRecipe);
    return recipe;
}

//! The post info choices of a queued post, settled when it is admitted: what
//! it writes, from which model, where and when, whatever the configuration
//! says by the time it ends (lot C5.9d).
void NgPost::_freezePostInfo(PostingJobOptions &job) const
{
    if (job.postInfoFrozen)
        return;
    if (job.postInfoTemplate.isEmpty())
        job.postInfoTemplate = postInfoTemplatePath();
    if (job.postInfoOutput.isEmpty())
        job.postInfoOutput = _postInfoOutput;
    job.postInfoOutputBaseDir = postInfoOutputBaseDir();
    job.postInfoOnlySuccess = _postInfoOnlySuccess;
    job.postInfoFrozen = true;
}

NgPost::QueueAdmission NgPost::admitPost(const PostingJobOptions &options,
                                         Origin origin,
                                         int tabNumber,
                                         PostingWidget *view,
                                         quint64 autoArrival,
                                         const QHash<QString, PathIdentity> *arrived)
{
    // A confirmation may run a nested event loop: no shutdown in that gap.
    const auto hold = holdShutdown();
    QueueAdmission admission;
    // What it posts, as it was before any question: a file replaced while it
    // was asked, even by one of the same size and time or behind the same
    // link, is another post, never this one (reviews 73.1, 74.1).
    QList<QPair<QString, PathIdentity>> seen;
    for (const QFileInfo &file : options.files) {
        const QString path = file.absoluteFilePath();
        // A monitored file: what it was when reported, not what is there now.
        seen.append(
            { path,
              arrived && arrived->contains(path) ? arrived->value(path) : PathIdentity::of(path) });
    }
    if (!_queueAdmissionConfirmed(&admission))
        return admission;
    for (const auto &[path, before] : std::as_const(seen)) {
        if (!PathIdentity::of(path).unchanged(before)) {
            admission.outcome = QueueAdmission::Outcome::Refused;
            admission.error = tr("%1 changed while ngPost was asking: it is not queued").arg(path);
            if (origin == Origin::Cli) // the run's exit code says it (review 74.4)
                _error(admission.error, ERROR_CODE::ERR_INPUT_READ);
            else
                _error(admission.error);
            return admission;
        }
    }
    PersistedQueueOptions recipe = _queueRecipe(options);
    // Checked again once the history is held: another process may replace a
    // file while this one waits for it (review 75.1).
    for (const auto &[path, before] : std::as_const(seen))
        if (before.target)
            recipe.admittedSources.insert(path, before); // the entry and where it leads (77.1)
#ifdef NGPOST_TESTING
    if (_beforeQueueCommitForTest)
        _beforeQueueCommitForTest(); // what another process may do meanwhile
#endif
    const QueueCommandResult result = _postQueue->submit(recipe, origin, tabNumber);
    admission = _queueAdmitted(result, view);
#ifdef __USE_HMI__
    // The Auto Posting tab lists a monitored file by its path: the line to
    // close if the post leaves without a transfer.
    if (admission.accepted && origin == Origin::Auto && !options.files.isEmpty()) {
        _autoRows.insert(admission.postId, options.files.first().absoluteFilePath());
        // Its line knows its post from now on: the line of this very arrival
        // when it is known, whatever came at that path meanwhile (70.4, 72.1).
        if (_hmi && autoArrival)
            _hmi->autoWidget()->tagArrival(autoArrival, admission.postId);
        else if (_hmi)
            _hmi->autoWidget()->tagRow(options.files.first().absoluteFilePath(), admission.postId);
    }
#else
    Q_UNUSED(autoArrival)
#endif
    return admission;
}

NgPost::QueueAdmission NgPost::admitResume(qint64 postId,
                                           const PostingJobOptions &options,
                                           Origin origin,
                                           PostingWidget *view,
                                           const QList<PersistedSource> &recorded,
                                           bool finalizationOnly)
{
    const auto hold = holdShutdown();
    QueueAdmission admission;
    if (!_queueAdmissionConfirmed(&admission))
        return admission;
    // Never from a manifest the history no longer holds whole (lot C6.4).
    QString error;
    const auto intact = _historyService ? _historyService->manifestIntact(postId, &error)
                                        : std::optional<bool>();
    if (!intact || !*intact) {
        admission.outcome = intact ? QueueAdmission::Outcome::Refused
                                   : QueueAdmission::Outcome::RetryableFailure;
        admission.error = intact
            ? tr("the history no longer holds every file of post %1").arg(postId)
            : error;
        _error(tr("Post %1 cannot be resumed: %2").arg(postId).arg(admission.error),
               ERROR_CODE::ERR_HISTORY);
        return admission;
    }
    PersistedQueueOptions recipe = _queueRecipe(options);
    // Nothing left to read again: the sources its history recorded (lot C6.5).
    if (recipe.sources.isEmpty())
        recipe.sources = recorded;
    const QueueCommandResult result = _postQueue->enqueueExisting(postId,
                                                                  recipe,
                                                                  origin,
                                                                  0,
                                                                  finalizationOnly);
    return _queueAdmitted(result, view);
}

NgPost::QueueAdmission NgPost::admitFinalizationOnly(qint64 postId,
                                                     const PostHistoryStore::PostDetails &details,
                                                     const QString &nzbPath,
                                                     const QList<QString> &groups,
                                                     PostingWidget *view)
{
    QueueAdmission admission;
    // Its destination free, or the NZB it published itself: never anything
    // else's replaced, nor its own unless it is its own (lot C6.5).
    if (QFileInfo::exists(nzbPath) && !_publishedThere(postId, nzbPath)) {
        admission.outcome = QueueAdmission::Outcome::Refused;
        admission.error = tr("%1 is already there: post %2 is not finalized over it")
                              .arg(nzbPath, QString::number(postId)); // a "%2" in the path stays
        _error(tr("Post %1 cannot be resumed: %2").arg(postId).arg(admission.error),
               ERROR_CODE::ERR_HISTORY);
        return admission;
    }
    // Its eligibility is read again, and an earlier engine's manifest engaged
    // from the file count its history attests, in the admission's own commit,
    // once it is confirmed (C6.5d).
    PostingJobOptions options = ResumePlanner::queuedJobOptions(_baseJobOptions(),
                                                                details,
                                                                nzbPath,
                                                                groups,
                                                                {},
                                                                from(),
                                                                _secretFiles(postId));
    options.overwriteNzb = false; // its own only: no leave to replace was given
    QList<PersistedSource> recorded;
    for (const PostHistoryStore::FileSummary &file : details.files) {
        PersistedSource source;
        source.path = file.originalPath.isEmpty() ? file.postedName : file.originalPath;
        source.sizeBytes = file.sizeBytes;
        source.mtimeEpoch = file.mtimeEpoch;
        recorded << source;
    }
    return admitResume(postId, options, Origin::Resume, view, recorded, true);
}

bool NgPost::_publishedThere(qint64 postId, const QString &nzbPath) const
{
    const auto published = _historyService ? _historyService->nzbPublication(postId) : std::nullopt;
    NativeFileIdentity there;
    if (!published || published->path != nzbPath
        || NativeFileIdentity::probe(nzbPath, &there) != NativeFileIdentity::Presence::Present
        || there.link || there.directory)
        return false;
    for (const QString &json : published->ownIdentities()) {
        const auto mine = NativeFileIdentity::fromJson(json);
        if (mine && mine->unchanged(there))
            return true;
    }
    return false;
}

void NgPost::startQueuedWork()
{
    if (!_queueScheduler)
        return;
    // The user is on the tab that just started: no tab switch, as before.
    const QScopedValueRollback<bool> clicked(_startingFromView, true);
    _queueScheduler->reevaluate();
}

bool NgPost::_queueAdmissionConfirmed(QueueAdmission *admission)
{
    _lastPostingStartCanceled = false;
    if (_queueClosing || _queueClosed) {
        admission->error = tr("ngPost is closing: nothing new is posted.");
        return false;
    }
    if (!_ensureQueueEngine()) {
        admission->error = tr("history store is not available");
        admission->outcome = QueueAdmission::Outcome::RetryableFailure; // it may come back
        return false;
    }
    // Before anything is written: a refusal leaves no trace to clean up.
    if (!_confirmPostingAdmission()) {
        _lastPostingStartCanceled = true;
        admission->error = tr("Posting canceled by user.");
        return false;
    }
#ifdef NGPOST_TESTING
    if (_duringAdmissionQuestionForTest)
        _duringAdmissionQuestionForTest(); // what a dialog's event loop may let happen
#endif
    return true;
}

NgPost::QueueAdmission NgPost::_queueAdmitted(const QueueCommandResult &result, PostingWidget *view)
{
    QueueAdmission admission;
    if (!result.ok()) {
        admission.error = result.message.isEmpty() ? result.errorCode : result.message;
        const QString &code = result.errorCode;
        if (code == QLatin1String("already_represented")) {
            admission.outcome = QueueAdmission::Outcome::AlreadyRepresented;
            return admission; // nothing new, nothing to say
        }
        if (code == QLatin1String("not_finalizable")) {
            admission.outcome = QueueAdmission::Outcome::Refused;
            _error(tr("This post can no longer be finalized on its own: it was finalized, or "
                      "something is left to send, since it was checked."),
                   ERROR_CODE::ERR_HISTORY);
            return admission;
        }
        if (code == QLatin1String("source_changed")) {
            admission.outcome = QueueAdmission::Outcome::Refused;
            const QString path = result.message.mid(code.size() + 2); // "source_changed: <path>"
            admission.error = tr("%1 changed while ngPost was queuing it: it is not queued")
                                  .arg(path);
            _error(admission.error);
            return admission;
        }
        if (code == QLatin1String("source_moves_unprovable")) {
            admission.outcome = QueueAdmission::Outcome::Refused;
            admission.error = PostingJob::sourceMovesRefusal();
            _error(admission.error);
            return admission;
        }
        // The history, not the post: worth asking again.
        admission.outcome = code == QLatin1String("store_busy")
                || code == QLatin1String("path_reserved") || code == QLatin1String("store_failed")
            ? QueueAdmission::Outcome::RetryableFailure
            : QueueAdmission::Outcome::Refused;
        _error(tr("History database error: %1").arg(admission.error), ERROR_CODE::ERR_HISTORY);
        return admission;
    }
    admission.outcome = QueueAdmission::Outcome::Accepted;
    admission.accepted = true;
    admission.postId = result.postIds.value(0);
#ifdef __USE_HMI__
    if (view)
        _queueViews.insert(admission.postId, view);
#else
    Q_UNUSED(view)
#endif
    emit postingStateChanged();
    return admission;
}

PostingJob *NgPost::_createRepairRuntime(const QueueEntry &entry,
                                         const JobExecutionContext &context,
                                         QString *error)
{
    Q_UNUSED(error)
    const PostingJobOptions &options = entry.options.job;
#ifdef __USE_HMI__
    // A tab opened on it meanwhile follows it to its end (review 68.3).
    PostingWidget *view = _queueViews.value(entry.postId);
#else
    PostingWidget *view = nullptr;
#endif
    auto *job = new PostingJob(this, options, context, view);
    connect(this, &NgPost::sourcesKept, job, [job] { job->setDelFilesAfterPosted(false); });
    // Its NZB announces its own password, or none: one this session does not
    // know is read, at each F2 that publishes, from what it proves its own.
    job->enterFinalizationRepair(entry.options.passwordOrigin != PasswordOrigin::Absent
                                 && options.rarPass.isEmpty()
                                 && options.declaredPassword.isEmpty());
    job->setReportsToAutoTab(entry.origin == Origin::Auto);
#ifdef __USE_HMI__
    if (view)
        view->bindQueueRuntime(job);
#endif
    _repairedPosts.insert(entry.postId);
    return job;
}

void NgPost::_onQueueLocalWorkQueued(qint64 postId, bool postActionsQueued)
{
    const bool repaired = _repairedPosts.remove(postId);
    // Still queued, under a run renewed since: only an old runtime went, its
    // post neither recovered nor let go (lot C6.5).
    if (!_postQueue || !_postQueue->find(postId)) {
        if (repaired)
            _recoverRepairedPost(postId);
        else if (postActionsQueued)
            _ownersAwaitingTasks.insert(postId);
        else
            _releaseQueuedPost(postId);
    }
    // A close may have waited for this local work alone: checked once the
    // scheduler has let it go too (lot C6.5).
    QMetaObject::invokeMethod(this, &NgPost::_checkQueueClosed, Qt::QueuedConnection);
}

QString NgPost::_provenSecretOf(qint64 postId, QString *why) const
{
    // Never one it cannot prove its own (lot C5.10).
    bool unread = false;
    const auto secret = nzbsecret::read(_secretFiles(postId, &unread));
    if (secret && !secret->isEmpty())
        return *secret;
    *why = tr("the password of post %1 cannot be found: its NZB is left as it is").arg(postId);
    // Not found because the history could not say where to look: the queue
    // waits for it and asks again (lot C6.5).
    if (unread)
        *why = queue::stepError(queue::kStepStoreFailed, *why);
    return {};
}

void NgPost::_recoverRepairedPost(qint64 postId)
{
    bool released = false;
    QString err;
    if (!_historyService || !_historyService->recoverPost(postId, &released, &err))
        _error(tr("History database error: %1").arg(err), ERROR_CODE::ERR_HISTORY);
    // Not released: something of it is left to recover, at the next start.
    QMetaObject::invokeMethod(this, &NgPost::maybeFinishApplication, Qt::QueuedConnection);
}

PostingJob *NgPost::_createQueueRuntime(const QueueEntry &entry, const JobExecutionContext &context)
{
#ifdef __USE_HMI__
    PostingWidget *view = _queueViews.value(entry.postId);
#else
    PostingWidget *view = nullptr;
#endif
    // The frozen options of the admission: no new name, password or poster.
    PostingJobOptions options = entry.options.job;
    _runtimeTools(entry.options, options);
    if (entry.transferManifestEngaged) {
        // Its transfer manifest is engaged: what is left of it is resumed from
        // the history, never prepared nor sent again.
        QString error;
        bool storeFailed = false;
        if (!_queuedResumeOptions(entry.postId,
                                  entry.options.job,
                                  &options,
                                  &error,
                                  &storeFailed)) {
            _error(tr("Post %1 cannot be resumed: %2").arg(entry.postId).arg(error),
                   ERROR_CODE::ERR_HISTORY);
            if (!storeFailed)
                return nullptr;
            // The history unreadable: the attempt is kept for later, never
            // ended for it (lot C6.4).
            auto *job = new PostingJob(this, entry.options.job, context, view);
            job->refuseActivation(error);
            job->setReportsToAutoTab(entry.origin == Origin::Auto);
            return job;
        }
    }
    auto *job = new PostingJob(this, options, context, view);
    connect(this, &NgPost::sourcesKept, job, [job] { job->setDelFilesAfterPosted(false); });
    // The Auto Posting tab follows its own posts, opened in a tab or not.
    job->setReportsToAutoTab(entry.origin == Origin::Auto);
    return job;
}

//! In tests, a session that knows no secret of its posts, as after a restart
//! (NGPOST_TEST_FORGET_SESSION_SECRETS).
static bool forgetsSessionSecretsForTest()
{
#ifdef NGPOST_TESTING
    return qEnvironmentVariableIsSet("NGPOST_TEST_FORGET_SESSION_SECRETS");
#else
    return false;
#endif
}

bool NgPost::_queuedResumeOptions(qint64 postId,
                                  const PostingJobOptions &original,
                                  PostingJobOptions *options,
                                  QString *error,
                                  bool *storeFailed)
{
    PostHistoryStore::PostDetails details;
    QString err;
    if (!_historyService || !_historyService->loadPostDetails(postId, &details, &err)) {
        *error = err.isEmpty() ? tr("history store is not available") : err;
        if (storeFailed)
            *storeFailed = true;
        return false;
    }
    const ResumePlanner::JobPlan plan = ResumePlanner::buildJobPlan(details);
    if (!plan.unavailableSources.isEmpty()) {
        *error = tr("source files are missing or changed");
        return false;
    }
    if (plan.files.isEmpty()) {
        *error = tr("no source file remains available to resume");
        return false;
    }
    QString nzbPath = details.nzbPath;
    if (nzbPath.isEmpty()) {
        nzbPath = _nzbPath + QDir::separator() + details.post.nzbName;
        if (!nzbPath.endsWith(QStringLiteral(".nzb")))
            nzbPath += QStringLiteral(".nzb");
    }
    QList<QString> groups = details.post.groups.split(',', Qt::SkipEmptyParts);
    if (groups.isEmpty())
        groups = getPostingGroups();
    // Its unstored secret only from what provably is its own (lot C5.10).
    *options = ResumePlanner::queuedJobOptions(_baseJobOptions(),
                                               details,
                                               nzbPath,
                                               groups,
                                               plan,
                                               from(),
                                               _secretFiles(postId));
    // What the post froze at its admission stays its own, not today's
    // configuration (lot C5.8).
    options->removeRarRootFolder = original.removeRarRootFolder;
    options->keepNfoExtension = original.keepNfoExtension;
    options->copyNfoWithNzb = original.copyNfoWithNzb;
    options->groupPolicyPerFile = original.groupPolicyPerFile;
    options->writePostInfoFile = original.writePostInfoFile;
    options->postInfoTemplate = original.postInfoTemplate;
    options->postInfoOutput = original.postInfoOutput;
    options->postInfoFrozen = original.postInfoFrozen;
    options->postInfoOutputBaseDir = original.postInfoOutputBaseDir;
    options->postInfoOnlySuccess = original.postInfoOnlySuccess;
    // Over what is at its destination only as its admission allowed: never
    // because it is a resume (lot C5.10).
    options->overwriteNzb = original.overwriteNzb;
    // A password the history does not keep is still known to this session.
    if (options->rarPass.isEmpty() && !forgetsSessionSecretsForTest()) {
        const QString known = original.rarPass.isEmpty() ? original.declaredPassword
                                                         : original.rarPass;
        if (!known.isEmpty()) {
            options->rarPass = known;
            options->resumePasswordUnavailable = false;
        }
    }
    return true;
}

//! The files a queued post wrote that may give its unstored password back:
//! the NZB it published and the frozen header witnesses of its runs, each
//! with the identities recorded for it (lot C5.10).
QList<nzbsecret::Candidate> NgPost::_secretFiles(qint64 postId, bool *unread) const
{
    QList<nzbsecret::Candidate> files;
    if (!_historyService) {
        if (unread)
            *unread = true;
        return files;
    }
    QString err;
    if (const auto published = _historyService->nzbPublication(postId, &err); published) {
        const QStringList identities = published->ownIdentities();
        if (!identities.isEmpty())
            files << nzbsecret::Candidate{ published->path, identities };
    }
    QString headersError;
    const QList<PostHistoryStore::RunHeader> headers = _historyService->runHeaders(postId,
                                                                                   &headersError);
    for (const PostHistoryStore::RunHeader &header : headers)
        files << nzbsecret::Candidate{ header.headPath, { header.headIdentityJson } };
    if (unread && (!err.isEmpty() || !headersError.isEmpty()))
        *unread = true;
    return files;
}

void NgPost::_onQueueRuntimeActivated(qint64 postId, PostingJob *job)
{
#ifndef __USE_HMI__
    Q_UNUSED(postId)
#endif
    _applyNextNbRetry();
    _applyNextMsgIdSuffix();
    _activeJob = job; // a view on the transfer: the executor owns it
    job->_vpnRequired = _vpnManager && _vpnManager->jobNeedsVpn(_nntpServers);
    _retainVpnForJob(job);
#ifdef __USE_HMI__
    if (_hmi) {
        connect(job,
                &PostingJob::articlesNumber,
                _hmi,
                &MainWindow::onSetProgressBarRange,
                Qt::QueuedConnection);
        if (job->reportsToAutoTab())
            connect(job,
                    &PostingJob::postingStarted,
                    _hmi->autoWidget(),
                    &AutoPostWidget::onMonitorJobStart);
        if (job->widget())
            job->widget()->bindQueueRuntime(job);
        _hmi->showQueueTransfer(postId, job); // its time left beside its counters
        if (!_startingFromView)
            _hmi->setTab(job->widget()); // the queue moved on to this post
    }
#endif
    connect(job,
            &PostingJob::postingStarted,
            this,
            &NgPost::onPostingJobStarted,
            Qt::QueuedConnection);
    for (auto ended : { &PostingJob::postingFinished, &PostingJob::noMoreConnection })
        connect(job, ended, this, [this, job] { _onPostingJobEnded(job); }, Qt::DirectConnection);
    emit postingStateChanged();
}

void NgPost::_onQueueTransferEnded(qint64 postId, PostingJob *job)
{
    Q_UNUSED(postId)
    // The transfer is over: the next post may become the active one while this
    // one finishes its NZB and what follows.
    if (_activeJob == job)
        _activeJob = nullptr;
    _releaseVpnForJob(job);
    emit postingStateChanged();
}

void NgPost::_onQueueRuntimeKept(qint64 postId, PostingJob *job)
{
    Q_UNUSED(postId)
    if (_activeJob == job)
        _activeJob = nullptr;
    _releaseVpnForJob(job);
#ifdef __USE_HMI__
    // Its post is waiting again: its tab says so, and still follows it.
    if (PostingWidget *view = job->widget(); view && view->followsRuntime(job))
        view->onQueueRuntimeKept();
#endif
    emit postingStateChanged();
}

void NgPost::_releaseQueuedPost(qint64 postId, int attempt)
{
    if (!_postQueue || _postQueue->engineReleaseOwnership(postId)) {
        _pendingReleases.remove(postId);
        QMetaObject::invokeMethod(this, &NgPost::maybeFinishApplication, Qt::QueuedConnection);
        return;
    }
    // Not written: the post keeps its owner until it is, and the end waits.
    _pendingReleases.insert(postId);
    if (attempt >= kMaxReleaseAttempts) {
        _pendingReleases.remove(postId); // the lock goes at exit: an orphan, recovered later
        _error(tr("History database error: %1").arg(QStringLiteral("owner_release")),
               ERROR_CODE::ERR_HISTORY);
        QMetaObject::invokeMethod(this, &NgPost::maybeFinishApplication, Qt::QueuedConnection);
        return;
    }
    QTimer::singleShot(500 << attempt, this, [this, postId, attempt] {
        if (_pendingReleases.contains(postId))
            _releaseQueuedPost(postId, attempt + 1);
    });
}

void NgPost::_onQueueRuntimeEnded(qint64 postId, PostingJob *job)
{
#ifdef __USE_HMI__
    // Its tab is over only now, and only if it still follows this post.
    if (PostingWidget *view = job->widget(); view && view->followsRuntime(job))
        view->onPostingJobDone();
#endif
    _recordFinishedJob(job);
    if (_activeJob == job)
        _activeJob = nullptr;
    _releaseVpnForJob(job);
#ifdef __USE_HMI__
    _queueViews.remove(postId);
    _autoRows.remove(postId); // _recordFinishedJob() closed its line
#else
    Q_UNUSED(postId)
#endif
    emit postingStateChanged();
}

void NgPost::_retryMonitoredAdmission(const QFileInfo &fileInfo,
                                      const QString &monitorFolder,
                                      quint64 arrival,
                                      const PathIdentity &arrived,
                                      bool delFiles)
{
    const QString path = fileInfo.absoluteFilePath();
    const int attempt = ++_admissionRetries[arrival];
    if (attempt > kMaxAdmissionRetries) {
        _admissionRetries.remove(arrival);
        _error(tr("%1 could not be queued after %2 attempts: drop it again to post it")
                   .arg(path)
                   .arg(kMaxAdmissionRetries));
        QMetaObject::invokeMethod(this, &NgPost::maybeFinishApplication, Qt::QueuedConnection);
        return;
    }
    const int delayMs = std::min(_admissionRetryBaseMs << (attempt - 1), 30000);
    const quint64 generation = _monitorGeneration;
    QTimer::singleShot(delayMs,
                       this,
                       [this,
                        fileInfo,
                        monitorFolder,
                        generation,
                        arrival,
                        arrived,
                        delFiles,
                        withdrawals = _delWithdrawals] {
        if (generation != _monitorGeneration || !QFileInfo::exists(fileInfo.absoluteFilePath())) {
            // Monitoring stopped, or the file left: only this arrival's
            // attempts end, not another's at the same path (review 74.3).
            _admissionRetries.remove(arrival);
            maybeFinishApplication();
            return;
        }
        // Checked again against what arrived, not what is there now (74.2).
        // Deleted once posted only if asked then, and never taken back since.
        _post(fileInfo,
              monitorFolder,
              arrival,
              arrived,
              delFiles && withdrawals == _delWithdrawals);
    });
}

bool NgPost::_removeQueuedPosts(bool monitoredOnly)
{
    QList<qint64> ids;
    bool leftBehind = false;
    for (const QueueEntry &entry : _postQueue->snapshot(Domain::Session)) {
        if (monitoredOnly && entry.origin != Origin::Auto)
            continue;
        // An entry already stopping or finalizing ends on its own; any other
        // that cannot be taken out (a recovery under way, a switch being
        // written) stays: the cancel is not complete (review 66d.3).
        if (_postQueue->capabilityOf(Action::Remove, entry.postId).allowed)
            ids << entry.postId;
        else if (entry.lifecycle != Lifecycle::Quiescing
                 && entry.lifecycle != Lifecycle::Finalizing)
            leftBehind = true;
    }
    if (ids.isEmpty())
        return !leftBehind;
    const QueueCommandResult removed = _postQueue->remove(ids,
                                                          RemovePolicy::Default,
                                                          _postQueue->view());
    if (!removed.ok())
        _error(tr("History database error: %1")
                   .arg(removed.message.isEmpty() ? removed.errorCode : removed.message),
               ERROR_CODE::ERR_HISTORY);
    // A running entry is only asked to stop once its Quiescing is written:
    // a technical pause here means that request did not leave.
    return removed.ok() && !leftBehind
        && !(_queueScheduler && _queueScheduler->isTechnicallyPaused());
}

void NgPost::closeQueueKeeping(bool letTransferFinish)
{
    if (!_postQueue) {
        QMetaObject::invokeMethod(this, [this] { emit queueClosed(true); }, Qt::QueuedConnection);
        return;
    }
    // Nothing is admitted any more. The folder monitor goes on: what it finds
    // is refused and tried again later, so a close that fails loses no file.
    _queueClosing = true;
    // A close asked again after a failed one first writes what was left; if
    // that still fails, nothing is stopped on a state not known.
    if (_queueScheduler->isTechnicallyPaused())
        _queueScheduler->retryAfterTechnicalPause();
    _queueScheduler->keepRunningForClose(letTransferFinish);
    // Jobs of the historical coordinator stop as they always did.
    _resetShutdownCompletion();
    qDeleteAll(_pendingJobs);
    _pendingJobs.clear();
    if (_activeJob && !_activeJob->isQueueRuntime())
        _activeJob->onStopPosting();
    QMetaObject::invokeMethod(this, &NgPost::_checkQueueClosed, Qt::QueuedConnection);
}

void NgPost::requestGracefulExit()
{
    if (isExiting())
        return; // already leaving: only a second signal forces it, natively
    // Before quit(): a GUI closes its windows on it, and must not ask.
    _stopRequested = true;
    if (!_postQueue) {
        QCoreApplication::quit();
        return;
    }
    // Asked for by the configuration, but never of posts other sessions left:
    // a restoration interrupted leaves them queued (lot C8e).
    if (_queueKeepOnClose == QLatin1String("clear") && !_leftRun && queueHasEntries())
        _clearQueueThenExit();
    else
        _requestExit(ERROR_CODE::NONE, false);
}

void NgPost::_clearQueueThenExit()
{
    // What "Clear the queue and quit" does, with nobody to ask: what a post
    // sent stays resumable from the history.
    _log(tr("QUEUE_KEEP_ON_CLOSE = clear: the queue is cleared before exiting."));
    if (!useHMI() && _err == ERROR_CODE::NONE)
        _err = ERROR_CODE::COMPLETED_WITH_ERRORS; // the posts asked for were not sent
    auto watch = std::make_shared<QMetaObject::Connection>();
    auto settled = std::make_shared<bool>(false);
    const auto check = [this, watch, settled] {
        // Clearing until the cancel says it is over, done or refused.
        if (*settled || (_cancelingAll && !queueTechnicallyPaused()))
            return;
        *settled = true;
        disconnect(*watch);
        if (queueHasEntries())
            _error(tr("The queue could not be cleared: what is left of it is kept."));
        _requestExit(ERROR_CODE::NONE, false);
    };
    *watch = connect(this, &NgPost::postingStateChanged, this, check);
    _postQueue->refuseRestores();
    cancelAllPostingJobs();
    check();
}

void NgPost::_checkQueueClosed()
{
    if (!_queueClosing)
        return;
    const bool failed = _queueScheduler && _queueScheduler->isTechnicallyPaused();
    if (!failed && _queueHasRuntimes())
        return; // a stop or a finalization still runs
    _queueClosing = false;
    _queueClosed = !failed;
    if (failed) {
        // Nothing starts again on its own, the transfer is held: Resume
        // retries the writes.
        _queueScheduler->cancelClose();
        _queuePaused = true;
        _postQueue->setPaused(true);
        emit postingStateChanged();
    }
    emit queueClosed(!failed);
    if (_pendingExitCode >= 0) {
        // The exit goes on: what still runs is stopped, producers joined and
        // confirmed articles flushed, when the runtimes are torn down.
        if (failed) {
            // Never a success for an exit that could not save its queue; an
            // error already set stays (lot C6.5).
            if (_err == ERROR_CODE::NONE)
                _err = ERROR_CODE::ERR_HISTORY;
            _error(tr("Exiting without the queue saved: the interrupted posts can be resumed "
                      "from the history."));
        } else if (!useHMI() && queueHasEntries() && !_queueLeftBlocked && !_leftRun) {
            // A command line run that leaves posts behind did not complete.
            _queueLeftBlocked = true;
            if (_err == ERROR_CODE::NONE)
                _err = ERROR_CODE::COMPLETED_WITH_ERRORS;
            _error(tr("Some posts could not be sent and remain in the queue."));
        }
        QMetaObject::invokeMethod(this, &NgPost::maybeFinishApplication, Qt::QueuedConnection);
    }
}

bool NgPost::queueTechnicallyPaused() const
{
    return _queueScheduler && _queueScheduler->isTechnicallyPaused();
}

bool NgPost::queueHasEntries() const
{
    return _postQueue && !_postQueue->snapshot(Domain::Session).isEmpty();
}

QString NgPost::preparationRoot(const QueueEntry &entry, qint64 estimate) const
{
    const PostingJobOptions &job = entry.options.job;
    // A post restored from an earlier session records no TMP_DIR (C6.6c).
    QString root = !job.tmpPath.isEmpty() ? job.tmpPath
        : !_tmpPath.isEmpty()             ? _tmpPath
                                          : QDir::tempPath();
#ifdef __USE_TMP_RAM__
    // TMP_RAM when the post fits in it, its ratio applied and the margin kept
    // free there too, by the same rule as a start (lot C6.8).
    if (useTmpRam() && (job.doCompress || job.doPar2) && estimate >= 0) {
        // The ratio applied to what it needs here, not to the room (68.7).
        const QueueResourceGuard ram(storageKey, [](const QString &where) {
            return storageFreeBytes(where, 1.0);
        }, _queueTmpMarginMb * 1024 * 1024);
        const double scaled = ramRatio() * static_cast<double>(estimate);
        const qint64 needed = scaled >= 9.0e18 ? std::numeric_limits<qint64>::max()
                                               : static_cast<qint64>(scaled);
        if (ram.fits(needed, _ramPath).fits)
            root = _ramPath;
    }
#else
    Q_UNUSED(estimate)
#endif
    // The set records it once: canonical, so that it never names two places.
    const QString canonical = QFileInfo(root).canonicalFilePath();
    return canonical.isEmpty() ? QDir(root).absolutePath() : canonical;
}

QString NgPost::preparationRoot(const QueueEntry &entry) const
{
    return preparationRoot(entry, QueueResourceGuard::estimate(entry, _measureSources(entry)));
}

void NgPost::_localizeTools(const PersistedQueueOptions &recipe, PostingJobOptions &job) const
{
    if (job.tmpPath.isEmpty())
        job.tmpPath = _tmpPath;
    // Its own archiver: the configured path when it is the configured family,
    // found as that family otherwise; missing, its preparation says so.
    if (job.doCompress && job.rarPath.isEmpty()) {
        const QString family = recipe.archiverFamily.isEmpty() ? _rarTool : recipe.archiverFamily;
        job.rarTool = family;
        job.rarPath = family == _rarTool ? _rarPath : externaltool::resolve(family).path;
    }
    // Its own PAR2 engine (decoded, or its family) and its frozen arguments,
    // never today's defaults.
    if (job.doPar2 && job.par2Path.isEmpty()) {
        par2::Tool tool = job.par2Tool;
        if (tool == par2::Tool::Auto && !par2::parseTool(recipe.par2Family, tool))
            tool = par2::Tool::Auto;
        if (tool != par2::Tool::Auto) {
            job.par2Tool = tool;
            // The configured path only when it is that engine: a custom path
            // of another family never runs a frozen recipe (review 66b.3).
            const std::optional<par2::Tool> named = par2::identifyTool(_par2Path);
            job.par2Path = tool == par2ToolInUse() && (!named || *named == tool)
                ? _par2Path
                : externaltool::resolve(par2::toolName(tool)).path;
        }
    }
}

void NgPost::_showBlockState(qint64 postId)
{
    const QueueEntry *entry = _postQueue ? _postQueue->find(postId) : nullptr;
    const QString code = entry && entry->blocked.isBlocked() ? entry->blocked.code : QString();
    if (_blockShown.value(postId) == code)
        return;
    if (code.isEmpty())
        _blockShown.remove(postId);
    else
        _blockShown.insert(postId, code);
#ifdef __USE_HMI__
    if (!_hmi)
        return;
    const QString why = entry && !code.isEmpty() ? QueueTableModel::blockText(entry->blocked)
                                                 : QString();
    if (PostingWidget *view = _queueViews.value(postId))
        view->showQueuedBlock(why);
    if (const QString row = _autoRows.value(postId); !row.isEmpty())
        _hmi->autoWidget()->updateBlockedJob(row, why, postId);
#endif
}

void NgPost::_runtimeTools(const PersistedQueueOptions &recipe, PostingJobOptions &job) const
{
    // Where the configuration still names its frozen family, the path
    // configured now: one fixed since its admission is what "Try again" runs
    // (lot F5). Another family configured since never replaces the path it
    // was admitted with; with none, its family is found here (lot C6.6c).
    PostingJobOptions here = job;
    here.rarPath.clear();
    here.par2Path.clear();
    _localizeTools(recipe, here);
    if (job.doCompress && !here.rarPath.isEmpty()
        && (job.rarPath.isEmpty() || (job.rarPathConfigured && here.rarPath == _rarPath))) {
        job.rarPath = here.rarPath;
        job.rarTool = here.rarTool;
    }
    if (job.doPar2 && !here.par2Path.isEmpty()
        && (job.par2Path.isEmpty() || (job.par2PathConfigured && here.par2Path == _par2Path))) {
        job.par2Path = here.par2Path;
        job.par2Tool = here.par2Tool;
    }
    // The engine it runs is the one its frozen family names, whichever path
    // it was admitted with (review 69.4): found here, or none.
    // A name that says nothing (a wrapper) is taken at its word (70.2).
    const auto otherEngine = [&job](const QString &path) {
        const std::optional<par2::Tool> named = par2::identifyTool(path);
        return named && *named != job.par2Tool;
    };
    if (job.doPar2 && job.par2Tool != par2::Tool::Auto && !job.par2Path.isEmpty()
        && otherEngine(job.par2Path))
        job.par2Path = here.par2Path.isEmpty() || otherEngine(here.par2Path)
            ? externaltool::resolve(par2::toolName(job.par2Tool)).path
            : here.par2Path;
}

bool NgPost::_toolsMissing(const QueueEntry &entry) const
{
    PostingJobOptions job = entry.options.job;
    _runtimeTools(entry.options, job);
    const auto runnable = [](const QString &path) {
        const QFileInfo tool(path);
        return !path.isEmpty() && tool.isFile() && tool.isExecutable();
    };
    return (job.doCompress && !runnable(job.rarPath)) || (job.doPar2 && !runnable(job.par2Path));
}

qint64 NgPost::_measureSources(const QueueEntry &entry)
{
    qint64 bytes = 0;
    const auto add = [&bytes](const QString &path) {
        const QFileInfo file(path); // read now, never a cached size
        if (file.exists())
            bytes = QueueResourceGuard::saturatedAdd(bytes,
                                                     file.isDir() ? recursiveSize(file)
                                                                  : file.size());
    };
    if (!entry.options.sources.isEmpty()) {
        for (const PersistedSource &source : entry.options.sources)
            add(source.path);
    } else {
        for (const QFileInfo &file : entry.options.job.files)
            add(file.absoluteFilePath());
    }
    return bytes;
}

void NgPost::_sayResourcesBlock(const QueueEntry &entry)
{
    if (_resourcesSaid.contains(entry.postId))
        return;
    _resourcesSaid.insert(entry.postId);
    const QVariantMap &params = entry.blocked.params;
    const QString root = QDir::toNativeSeparators(params.value(QStringLiteral("root")).toString());
    const qint64 required = params.value(QStringLiteral("required")).toLongLong();
    const qint64 free = params.value(QStringLiteral("free"), -1).toLongLong();
    if (required < 0 || free < 0)
        _error(tr("%1 waits: the free space of %2 cannot be read. It goes on by itself once it "
                  "can.")
                   .arg(entry.name, root));
    else
        _error(tr("%1 waits for room in %2: %3 needed with the margin of QUEUE_TMP_MARGIN, %4 "
                  "free. It goes on by itself once there is room.")
                   .arg(entry.name,
                        root,
                        PostingJob::humanSize(static_cast<double>(required)),
                        PostingJob::humanSize(static_cast<double>(free))));
}

bool NgPost::_queueHasRuntimes() const
{
    if (!_postQueue)
        return false;
    // A finalization repaired locally holds no slot, and is waited for too.
    if (_queueScheduler && _queueScheduler->hasLocalFinalization())
        return true;
    for (const QueueEntry &entry : _postQueue->snapshot(Domain::Session))
        if (entry.hasRuntime())
            return true;
    return false;
}

bool NgPost::_queueHasWork() const
{
    return _postQueue && !_postQueue->order(Domain::Session).isEmpty();
}

bool NgPost::_queueCanProgress() const
{
    // Paused by a restoration: only the user takes it up (lot C6.6b).
    if (!_postQueue || _queueRestorePaused
        || (_queueScheduler && _queueScheduler->isTechnicallyPaused()))
        return false;
    // A recovery that waits for a tool's stop to be proven goes nowhere on
    // its own: a one-shot --auto ends rather than waits for it (66a.3).
    for (const QueueEntry &entry : _postQueue->snapshot(Domain::Session))
        if (entry.hasRuntime()
            || (!entry.blocked.isBlocked() && !entry.held
                && entry.lifecycle != Lifecycle::Recovering))
            return true;
    return false;
}
