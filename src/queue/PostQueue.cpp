// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// See PostQueue.h. Pattern of every mutation: check the view and the
// capabilities, build one QueueTransaction, commit it, and only then update
// memory and emit (apply()).
//
//========================================================================

#include "PostQueue.h"

#include <QJsonDocument>
#include <QJsonObject>

#include <QDir>
#include <QFileInfo>
#include <QSet>
#include <QUuid>

#include <algorithm>
#include <utility>

namespace queue
{

namespace
{

QString codeStale()
{
    return QStringLiteral("stale_view");
}

//! @p ids in the order they have in @p order (relative order of a selection).
QList<qint64> inOrder(const QList<qint64> &order, const QList<qint64> &ids)
{
    QList<qint64> sorted;
    for (qint64 id : order)
        if (ids.contains(id))
            sorted << id;
    return sorted;
}

} // namespace

PostQueue::PostQueue(QueueStore *store, const QString &sessionQueueId, QObject *parent)
    : QObject(parent)
    , _store(store)
    , _sessionQueueId(sessionQueueId)
{
}

void PostQueue::setRerollFunction(std::function<void(PersistedQueueOptions &)> reroll)
{
    _reroll = std::move(reroll);
}

void PostQueue::setRecipeGuard(std::function<QString(const PersistedQueueOptions &)> guard)
{
    _recipeGuard = std::move(guard);
}

QString PostQueue::refusedRecipe(const PersistedQueueOptions &options) const
{
    return _recipeGuard ? _recipeGuard(options) : QString();
}

void PostQueue::setRevalidateFunction(std::function<BlockReason(const QueueEntry &)> revalidate)
{
    _revalidate = std::move(revalidate);
}

void PostQueue::setRestoreFunction(std::function<bool(qint64 postId)> restore)
{
    _restore = std::move(restore);
}

bool PostQueue::load(QString *error)
{
    QString err;
    const std::optional<QueueSnapshot> snapshot = _store->loadSnapshot(_sessionQueueId, &err);
    if (!snapshot) {
        // A read that failed never leaves a queue emptied or cut short: the
        // model stays as it was (lot C6.1).
        if (error)
            *error = err.isEmpty() ? QStringLiteral("queue_unreadable") : err;
        return false;
    }
    // A password the history does not keep lives in this session only: an
    // entry read back as it was keeps it (review 66a.5).
    const QHash<qint64, QueueEntry> before = std::exchange(_entries, {});
    _orders.clear();
    _orderRevisions.clear();
    for (QueueEntry entry : snapshot->entries) {
        const auto known = before.constFind(entry.postId);
        // A deletion taken back that the history could not write (keepSources()).
        if (known != before.cend() && !known->options.job.delFilesAfterPost)
            entry.options.job.delFilesAfterPost = false;
        if (known != before.cend() && known->runId == entry.runId
            && known->recipeRevision == entry.recipeRevision) {
            if (entry.options.job.rarPass.isEmpty())
                entry.options.job.rarPass = known->options.job.rarPass;
            if (entry.options.job.declaredPassword.isEmpty())
                entry.options.job.declaredPassword = known->options.job.declaredPassword;
        }
        _entries.insert(entry.postId, entry);
    }
    for (auto it = snapshot->orders.cbegin(); it != snapshot->orders.cend(); ++it)
        if (!it.value().isEmpty())
            _orders.insert(orderKey(_sessionQueueId, it.key()), it.value());
    for (auto it = snapshot->orderRevisions.cbegin(); it != snapshot->orderRevisions.cend(); ++it)
        _orderRevisions.insert(orderKey(_sessionQueueId, it.key()), it.value());
    _intent = snapshot->intent.value_or(PostNowIntent{});
    emit changed();
    return true;
}

// --- reading ------------------------------------------------------------------------

QString PostQueue::orderKey(const QString &queueId, Domain domain)
{
    return queueId + QLatin1Char('|') + QString::number(static_cast<int>(domain));
}

PostQueue::OrderRef PostQueue::resolve(Domain domain, const QString &queueId) const
{
    return { queueId.isEmpty() ? _sessionQueueId : queueId, domain };
}

QList<qint64> PostQueue::order(Domain domain, const QString &queueId) const
{
    const OrderRef ref = resolve(domain, queueId);
    return _orders.value(orderKey(ref.queueId, ref.domain));
}

QList<QueueEntry> PostQueue::snapshot(Domain domain, const QString &queueId) const
{
    QList<QueueEntry> entries;
    for (qint64 id : order(domain, queueId))
        entries << _entries.value(id);
    return entries;
}

const QueueEntry *PostQueue::find(qint64 postId) const
{
    auto it = _entries.constFind(postId);
    return it == _entries.cend() ? nullptr : &it.value();
}

QueueView PostQueue::view(Domain domain, const QString &queueId) const
{
    const OrderRef ref = resolve(domain, queueId);
    QueueView v;
    v.queueId = ref.queueId;
    v.domain = ref.domain;
    v.orderRevision = _orderRevisions.value(orderKey(ref.queueId, ref.domain));
    for (qint64 id : order(domain, queueId))
        v.recipeRevisions.insert(id, _entries.value(id).recipeRevision);
    return v;
}

const QueueEntry *PostQueue::entryInSlot(Slot slot) const
{
    for (const QueueEntry &entry : _entries)
        if (entry.slot == slot)
            return &entry;
    return nullptr;
}

const QueueEntry *PostQueue::activeEntry() const
{
    return entryInSlot(Slot::Transfer);
}

const QueueEntry *PostQueue::headEntry() const
{
    // Strict order: the head is the first entry that may transfer next, even
    // while it is still preparing. A ready entry behind it waits.
    for (qint64 id : order(Domain::Session)) {
        const QueueEntry *entry = find(id);
        // Only the session's own: one the history holds aside never runs (69.2).
        if (!entry || entry->domain != Domain::Session || entry->held || entry->blocked.isBlocked()
            || entry->slot == Slot::Transfer)
            continue;
        if (entry->lifecycle == Lifecycle::Queued || entry->lifecycle == Lifecycle::Preparing
            || entry->lifecycle == Lifecycle::Prepared)
            return entry;
    }
    return nullptr;
}

QueueFacts PostQueue::factsFor(const QueueEntry &entry) const
{
    QueueFacts facts;
    facts.ownedLocally = entry.domain != Domain::Foreign;
    facts.intentSwitching = !_intent.isNull() && _intent.state == PostNowIntent::State::Switching
        && _intent.targetPostId == entry.postId;
    return facts;
}

Capability PostQueue::capabilityOf(Action action, qint64 postId) const
{
    const QueueEntry *entry = find(postId);
    if (!entry)
        return Capability::no(QStringLiteral("unknown_post"));
    return capability(action, *entry, factsFor(*entry));
}

bool PostQueue::intentTargetValid() const
{
    if (_intent.isNull())
        return false;
    const QueueEntry *target = find(_intent.targetPostId);
    // Preparing is the normal state of a target while the active keeps posting.
    return target && target->domain == Domain::Session && !target->held
        && !target->blocked.isBlocked() && target->recipeRevision == _intent.targetRecipeRevision
        && (target->lifecycle == Lifecycle::Queued || target->lifecycle == Lifecycle::Preparing
            || target->lifecycle == Lifecycle::Prepared);
}

// --- checks ---------------------------------------------------------------------------

QString PostQueue::checkView(const QList<qint64> &ids, const QueueView &seen, bool checkOrder) const
{
    if (ids.isEmpty())
        return QStringLiteral("empty_selection");
    const OrderRef ref = resolve(seen.domain, seen.queueId);
    for (qint64 id : ids) {
        const QueueEntry *entry = find(id);
        if (!entry)
            return QStringLiteral("unknown_post");
        if (entry->queueId != ref.queueId || entry->domain != ref.domain)
            return QStringLiteral("other_domain");
        if (seen.recipeRevisions.value(id, ~quint64(0)) != entry->recipeRevision)
            return codeStale();
    }
    if (checkOrder
        && seen.orderRevision != _orderRevisions.value(orderKey(ref.queueId, ref.domain)))
        return codeStale();
    return {};
}

QString PostQueue::checkAction(Action action, const QList<qint64> &ids) const
{
    for (qint64 id : ids) {
        const Capability cap = capabilityOf(action, id);
        if (!cap.allowed)
            return cap.reason;
    }
    return {};
}

bool PostQueue::intentTouches(const QList<qint64> &ids) const
{
    // Only a pending intent is invalidated. Once switching, the old active is
    // being interrupted and must stay recoverable: the commit checks the target.
    return !_intent.isNull() && _intent.state == PostNowIntent::State::Pending
        && ids.contains(_intent.targetPostId);
}

int PostQueue::firstFreeIndex(const QList<qint64> &rest, const QList<qint64> &moving) const
{
    int index = 0;
    const QueueEntry *active = activeEntry();
    if (active && !rest.isEmpty() && rest.first() == active->postId)
        index = 1;
    if (!_intent.isNull() && !moving.contains(_intent.targetPostId)) {
        const int target = static_cast<int>(rest.indexOf(_intent.targetPostId));
        if (target >= 0)
            index = std::max(index, target + 1);
    }
    return index;
}

// --- commit -----------------------------------------------------------------------------

QueueTransaction::Order PostQueue::orderUpdate(const OrderRef &ref, const QList<qint64> &ids) const
{
    return { ref.queueId,
             ref.domain,
             ids,
             _orderRevisions.value(orderKey(ref.queueId, ref.domain)) + 1 };
}

bool PostQueue::apply(const QueueTransaction &transaction, QueueCommit *result)
{
    const QueueCommit commit = _store->commit(transaction);
    if (result)
        *result = commit;
    if (!commit.ok())
        return false;

    QList<qint64> changedIds;
    for (QueueEntry entry : transaction.upserts) {
        if (entry.postId <= 0)
            entry.postId = commit.assignedIds.value(entry.postId);
        // What its admission checked is for that admission only: a duplicate
        // or any later write is checked as itself (review 76.3).
        entry.options.admittedSources.clear();
        _entries.insert(entry.postId, entry);
        changedIds << entry.postId;
    }
    for (const QueueEntry &entry : transaction.existingAdmissions) {
        _entries.insert(entry.postId, entry);
        changedIds << entry.postId;
    }
    for (auto it = commit.runs.cbegin(); it != commit.runs.cend(); ++it) {
        QueueEntry &entry = _entries[it.key()];
        entry.runId = it.value().runId;
        entry.runNo = it.value().runNo;
        if (!changedIds.contains(it.key()))
            changedIds << it.key();
    }
    // Where the history placed its NZB: what the post writes from now on.
    for (auto it = commit.destinations.cbegin(); it != commit.destinations.cend(); ++it) {
        const auto entry = _entries.find(it.key());
        if (entry == _entries.end())
            continue;
        // Another name than asked: replacing was agreed for that one only, as
        // the history recorded it (review 82.1).
        if (QFileInfo(entry->options.job.nzbFilePath).fileName()
            != QFileInfo(it.value()).fileName())
            entry->options.job.overwriteNzb = false;
        entry->options.job.nzbFilePath = it.value();
        entry->name = QFileInfo(it.value()).completeBaseName();
        if (!changedIds.contains(it.key()))
            changedIds << it.key();
    }
    QList<qint64> removedIds = transaction.removals;
    removedIds << transaction.restoreRetirals;
    for (const FinalizationStep &step : transaction.finalizations)
        removedIds << step.postId;
    for (qint64 id : removedIds)
        _entries.remove(id);
    // A switch's order only where the store found its target still holding.
    const bool ordersWritten = !transaction.switchGuard || commit.switchReordered;
    for (const QueueTransaction::Order &o : transaction.orders) {
        if (!ordersWritten)
            break;
        QList<qint64> ids;
        for (qint64 id : o.ids) {
            ids << commit.assignedIds.value(id, id);
            // An order places its entries, as the history writes it; one taken
            // into another list is said changed, as an upsert said it: a
            // global cancel takes out a lot restored meanwhile (review 129.1).
            const auto entry = _entries.find(ids.last());
            if (entry == _entries.end()
                || (entry->domain == o.domain && entry->queueId == o.queueId))
                continue;
            entry->domain = o.domain;
            entry->queueId = o.queueId;
            if (!changedIds.contains(entry.key()))
                changedIds << entry.key();
        }
        _orders.insert(orderKey(o.queueId, o.domain), ids);
        _orderRevisions.insert(orderKey(o.queueId, o.domain), o.revision);
    }
    const bool intentChanges = !transaction.dropIntentId.isEmpty() || transaction.setIntent;
    if (!transaction.dropIntentId.isEmpty() && _intent.intentId == transaction.dropIntentId)
        _intent = {};
    if (transaction.setIntent)
        _intent = *transaction.setIntent;

    for (qint64 id : changedIds)
        emit entryChanged(id);
    for (qint64 id : removedIds)
        emit entryRemoved(id);
    for (const QueueTransaction::Order &o : transaction.orders)
        if (ordersWritten)
            emit orderChanged(o.queueId, o.domain);
    if (intentChanges)
        emit intentChanged();
    emit changed();
    return true;
}

QueueCommandResult PostQueue::commitOrder(const OrderRef &ref,
                                          const QList<qint64> &ids,
                                          bool dropsIntent)
{
    QueueTransaction tx;
    tx.orders << orderUpdate(ref, ids);
    const qint64 target = _intent.targetPostId;
    if (dropsIntent)
        tx.dropIntentId = _intent.intentId;
    QueueCommit commit;
    if (!apply(tx, &commit))
        return QueueCommandResult::rejected(QStringLiteral("store_failed"), commit.error);
    if (dropsIntent)
        emit intentDropped(target, QStringLiteral("target_moved"));
    return QueueCommandResult::done(ids);
}

void PostQueue::releaseArtifacts(QueueEntry &entry, bool keepCurrent) const
{
    if (entry.artifacts.isNull())
        return;
    if (keepCurrent)
        entry.retainedSets << entry.artifacts;
    entry.artifacts = {};
}

// --- admission ---------------------------------------------------------------------------

QueueEntry PostQueue::newEntry(const PersistedQueueOptions &options,
                               Origin origin,
                               int tabNumber) const
{
    QueueEntry entry;
    entry.queueId = _sessionQueueId;
    entry.domain = Domain::Session;
    entry.origin = origin;
    entry.tabNumber = tabNumber;
    entry.options = options;
    entry.name = QFileInfo(options.job.nzbFilePath).completeBaseName();
    entry.enqueuedAt = QDateTime::currentDateTimeUtc();
    for (const PersistedSource &source : options.sources)
        entry.sourceBytes += source.sizeBytes;
    return entry;
}

//! The stable code of an admission the history refused (lot C5.11).
static QString refusalCode(CommitRefusal refusal)
{
    switch (refusal) {
    case CommitRefusal::Represented: return QStringLiteral("already_represented");
    case CommitRefusal::Busy: return QStringLiteral("store_busy");
    case CommitRefusal::Conflict: return QStringLiteral("path_reserved");
    case CommitRefusal::Ineligible: return QStringLiteral("not_finalizable");
    case CommitRefusal::SourceChanged: return QStringLiteral("source_changed");
    case CommitRefusal::Other: break;
    }
    return QStringLiteral("store_failed");
}

QueueCommandResult PostQueue::admitEntry(QueueEntry entry)
{
    entry.postId = _nextPlaceholder--;
    const OrderRef ref = resolve(Domain::Session, {});
    QList<qint64> newOrder = order(Domain::Session);
    newOrder << entry.postId;
    QueueTransaction tx;
    tx.upserts << entry;
    tx.orders << orderUpdate(ref, newOrder);
    QueueCommit commit;
    if (!apply(tx, &commit))
        return QueueCommandResult::rejected(refusalCode(commit.refusal), commit.error);
    return QueueCommandResult::done({ commit.assignedIds.value(entry.postId) });
}

QueueCommandResult PostQueue::submit(const PersistedQueueOptions &options,
                                     Origin origin,
                                     int tabNumber)
{
    if (options.sources.isEmpty())
        return QueueCommandResult::rejected(QStringLiteral("no_source"));
    if (const QString refused = refusedRecipe(options); !refused.isEmpty())
        return QueueCommandResult::rejected(refused);
    return admitEntry(newEntry(options, origin, tabNumber));
}

QueueCommandResult PostQueue::enqueueExisting(qint64 postId,
                                              const PersistedQueueOptions &options,
                                              Origin origin,
                                              int tabNumber,
                                              bool finalizationOnly)
{
    if (postId <= 0)
        return QueueCommandResult::rejected(QStringLiteral("unknown_post"));
    if (_entries.contains(postId))
        return QueueCommandResult::rejected(QStringLiteral("already_queued"));
    QueueEntry entry = newEntry(options, origin, tabNumber);
    entry.postId = postId;
    // What is left to send was decided by the transfer manifest: no packing.
    entry.transferManifestEngaged = true;
    QList<qint64> newOrder = order(Domain::Session);
    newOrder << postId;
    QueueTransaction tx;
    tx.existingAdmissions << entry;
    if (finalizationOnly)
        tx.finalizationOnly << postId;
    tx.orders << orderUpdate(resolve(Domain::Session, {}), newOrder);
    QueueCommit commit;
    if (!apply(tx, &commit))
        return QueueCommandResult::rejected(refusalCode(commit.refusal), commit.error);
    return QueueCommandResult::done({ postId });
}

QString PostQueue::duplicateNzbPath(const QString &path) const
{
    const QFileInfo info(path);
    QSet<QString> used;
    for (const QueueEntry &entry : _entries)
        used.insert(entry.options.job.nzbFilePath);
    for (int n = 2;; ++n) {
        const QString candidate = info.dir().filePath(
            QStringLiteral("%1 (%2).%3").arg(info.completeBaseName()).arg(n).arg(info.suffix()));
        if (!used.contains(candidate) && !QFileInfo::exists(candidate))
            return candidate;
    }
}

QueueCommandResult PostQueue::duplicate(qint64 postId, const QueueView &seen)
{
    QString error = checkView({ postId }, seen, false);
    if (error.isEmpty())
        error = checkAction(Action::Duplicate, { postId });
    if (!error.isEmpty())
        return QueueCommandResult::rejected(error);
    const QueueEntry &source = _entries[postId];
    PersistedQueueOptions options = source.options;
    if (const QString refused = refusedRecipe(options); !refused.isEmpty())
        return QueueCommandResult::rejected(refused);
    options.job.nzbFilePath = duplicateNzbPath(options.job.nzbFilePath);
    if (_reroll)
        _reroll(options);
    QueueEntry copy = newEntry(options, source.origin, 0);
    if (source.unsettledSourceJournal)
        copy.blocked = { QStringLiteral("sources_pending_recovery"), {} };
    return admitEntry(copy);
}

// --- ordering ----------------------------------------------------------------------------

PostQueue::MovePlan PostQueue::planMove(const QList<qint64> &ids,
                                        int targetIndex,
                                        const QueueView &seen) const
{
    MovePlan plan;
    plan.error = checkView(ids, seen, true);
    if (plan.error.isEmpty())
        plan.error = checkAction(Action::Move, ids);
    if (!plan.error.isEmpty())
        return plan;

    const OrderRef ref = resolve(seen.domain, seen.queueId);
    const QList<qint64> current = order(ref.domain, ref.queueId);
    plan.moving = inOrder(current, ids);
    QList<qint64> result = current;
    for (qint64 id : std::as_const(plan.moving))
        result.removeOne(id);
    if (ref.domain == Domain::Session) {
        // The post being sent first, then the place kept for a "post now":
        // above the post being sent, that is what is said, whatever place is
        // kept after it (design 158). Moving the post waiting to be posted
        // now frees its place (firstFreeIndex).
        const QueueEntry *active = activeEntry();
        const int afterActive = active && !result.isEmpty() && result.first() == active->postId ? 1
                                                                                                : 0;
        if (targetIndex < afterActive) {
            plan.error = QStringLiteral("before_active");
            return plan;
        }
        if (targetIndex < firstFreeIndex(result, plan.moving)) {
            plan.error = QStringLiteral("intent_pending");
            return plan;
        }
    }
    plan.index = std::clamp(targetIndex, 0, static_cast<int>(result.size()));
    for (int i = 0; i < plan.moving.size(); ++i)
        result.insert(plan.index + i, plan.moving.at(i));
    plan.order = result;
    plan.changes = result != current;
    return plan;
}

QueueCommandResult PostQueue::move(const QList<qint64> &ids, int targetIndex, const QueueView &seen)
{
    const MovePlan plan = planMove(ids, targetIndex, seen);
    if (!plan.error.isEmpty())
        return QueueCommandResult::rejected(plan.error);
    if (!plan.changes)
        return QueueCommandResult::done(plan.moving);
    return commitOrder(resolve(seen.domain, seen.queueId), plan.order, intentTouches(plan.moving));
}

QueueCommandResult PostQueue::moveToEdge(const QList<qint64> &ids, Edge edge, const QueueView &seen)
{
    const OrderRef ref = resolve(seen.domain, seen.queueId);
    QList<qint64> rest = order(ref.domain, ref.queueId);
    const QList<qint64> m = inOrder(rest, ids);
    for (qint64 id : m)
        rest.removeOne(id);
    const int index = edge == Edge::Bottom ? static_cast<int>(rest.size())
        : ref.domain == Domain::Session    ? firstFreeIndex(rest, m)
                                           : 0;
    return move(ids, index, seen);
}

QueueCommandResult PostQueue::postNext(const QList<qint64> &ids, const QueueView &seen)
{
    if (seen.domain != Domain::Session)
        return QueueCommandResult::rejected(QStringLiteral("other_domain"));
    QString error = checkAction(Action::PostNext, ids);
    if (!error.isEmpty())
        return QueueCommandResult::rejected(error);
    return moveToEdge(ids, Edge::Top, seen);
}

QueueCommandResult PostQueue::postNow(qint64 postId, const QueueView &seen, bool replaceExisting)
{
    QString error = checkView({ postId }, seen, true);
    if (error.isEmpty())
        error = checkAction(Action::PostNow, { postId });
    if (error.isEmpty() && seen.domain != Domain::Session)
        error = QStringLiteral("other_domain");
    if (!error.isEmpty())
        return QueueCommandResult::rejected(error);

    const QueueEntry *active = activeEntry();
    if (!active || active->lifecycle == Lifecycle::Finalizing)
        return postNext({ postId }, seen); // nothing to preempt
    if (!_intent.isNull()) {
        if (_intent.targetPostId == postId)
            return QueueCommandResult::inProgress({ postId });
        if (_intent.state == PostNowIntent::State::Switching)
            return QueueCommandResult::rejected(QStringLiteral("intent_switching"));
        if (!replaceExisting)
            return QueueCommandResult::rejected(QStringLiteral("intent_exists"));
    }

    const OrderRef ref = resolve(Domain::Session, {});
    QList<qint64> newOrder = order(Domain::Session);
    newOrder.removeOne(postId);
    newOrder.insert(std::min(1, static_cast<int>(newOrder.size())), postId);
    PostNowIntent intent;
    intent.intentId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    intent.queueId = ref.queueId;
    intent.targetPostId = postId;
    intent.targetRecipeRevision = _entries.value(postId).recipeRevision;
    intent.activeRunId = active->runId;

    QueueTransaction tx;
    tx.orders << orderUpdate(ref, newOrder);
    tx.setIntent = intent;
    tx.dropIntentId = _intent.intentId;
    QueueCommit commit;
    if (!apply(tx, &commit))
        return QueueCommandResult::rejected(QStringLiteral("store_failed"), commit.error);
    return QueueCommandResult::inProgress({ postId });
}

QueueCommandResult PostQueue::cancelPostNow(const QString &intentId)
{
    if (_intent.isNull() || _intent.intentId != intentId)
        return QueueCommandResult::rejected(codeStale());
    if (_intent.state == PostNowIntent::State::Switching)
        return QueueCommandResult::rejected(QStringLiteral("intent_switching"));
    const qint64 target = _intent.targetPostId;
    QueueTransaction tx;
    tx.dropIntentId = intentId;
    QueueCommit commit;
    if (!apply(tx, &commit))
        return QueueCommandResult::rejected(QStringLiteral("store_failed"), commit.error);
    emit intentDropped(target, QStringLiteral("cancelled"));
    return QueueCommandResult::done({ target });
}

// --- hold, edit, remove --------------------------------------------------------------------

QueueCommandResult PostQueue::holdOrRelease(const QList<qint64> &ids, bool held)
{
    QueueTransaction tx;
    QList<qint64> runtime;
    for (qint64 id : ids) {
        QueueEntry entry = _entries.value(id);
        if (held && entry.hasRuntime()) {
            runtime << id;
            continue;
        }
        entry.held = held;
        ++entry.recipeRevision;
        tx.upserts << entry;
    }
    const bool dropsIntent = held && intentTouches(ids);
    const qint64 target = _intent.targetPostId;
    if (dropsIntent)
        tx.dropIntentId = _intent.intentId;
    QueueCommit commit;
    if (!tx.isEmpty() && !apply(tx, &commit))
        return QueueCommandResult::rejected(QStringLiteral("store_failed"), commit.error);
    if (dropsIntent && !runtime.contains(target))
        emit intentDropped(target, QStringLiteral("target_held"));
    for (qint64 id : runtime)
        emit runtimeActionRequested(id, RuntimeRequest::HoldInterrupt);
    return runtime.isEmpty() ? QueueCommandResult::done(ids) : QueueCommandResult::inProgress(ids);
}

QueueCommandResult PostQueue::setHeld(const QList<qint64> &ids, bool held, const QueueView &seen)
{
    QString error = checkView(ids, seen, false);
    if (error.isEmpty())
        error = checkAction(held ? Action::Hold : Action::Release, ids);
    if (!error.isEmpty())
        return QueueCommandResult::rejected(error);
    return holdOrRelease(ids, held);
}

bool PostQueue::keepSources(QString *error)
{
    // Not a new recipe: what a post under way prepared or sent stays valid.
    // Said here first: refused by the history, it holds for this session.
    QueueTransaction tx;
    for (QueueEntry &entry : _entries) {
        if (!entry.options.job.delFilesAfterPost)
            continue;
        entry.options.job.delFilesAfterPost = false;
        tx.upserts << entry;
    }
    QueueCommit commit;
    if (tx.isEmpty() || apply(tx, &commit))
        return true;
    if (error)
        *error = commit.error;
    return false;
}

QueueCommandResult PostQueue::edit(qint64 postId,
                                   const PersistedQueueOptions &options,
                                   const QueueView &seen)
{
    QString error = checkView({ postId }, seen, false);
    if (error.isEmpty())
        error = checkAction(Action::Edit, { postId });
    if (!error.isEmpty())
        return QueueCommandResult::rejected(error);

    QueueEntry entry = _entries.value(postId);
    const QSet<FieldClass> changedClass = optionscodec::changedClasses(entry.options, options);
    if (changedClass.isEmpty())
        return QueueCommandResult::done({ postId });
    if (const QString refused = refusedRecipe(options); !refused.isEmpty())
        return QueueCommandResult::rejected(refused);
    if (entry.transferManifestEngaged) {
        // Only keepRar: ResumePlanner forces the other operation options.
        if (changedClass != QSet<FieldClass>{ FieldClass::Operation }
            || entry.options.job.delFilesAfterPost != options.job.delFilesAfterPost
            || entry.options.job.overwriteNzb != options.job.overwriteNzb)
            return QueueCommandResult::rejected(QStringLiteral("manifest_engaged"));
    }
    // Deleting its sources from now on: what may be deleted is recorded with
    // this edit (lot C5.11), so a set prepared before from them is prepared
    // again; a file added since would go without ever being posted.
    const bool deletesFromNow = !entry.options.job.delFilesAfterPost
        && options.job.delFilesAfterPost;
    // Its recipe changed: whatever holds its set, prepared or blocked since a
    // restoration (lot C6.4), the set is no longer what it would make.
    if (!entry.artifacts.isNull()
        && (changedClass.contains(FieldClass::ArtifactRecipe) || deletesFromNow)) {
        releaseArtifacts(entry, entry.options.job.keepRar);
        if (entry.lifecycle == Lifecycle::Prepared)
            entry.lifecycle = Lifecycle::Queued;
    }
    // Its secret changed: the history says so with the edit (lot C6.4).
    const bool secret = entry.options.job.rarPass != options.job.rarPass
        || entry.options.job.declaredPassword != options.job.declaredPassword
        || entry.options.passwordOrigin != options.passwordOrigin;
    entry.options = options;
    entry.name = QFileInfo(options.job.nzbFilePath).completeBaseName();
    ++entry.recipeRevision;

    QueueTransaction tx;
    tx.upserts << entry;
    if (secret)
        tx.secretEdits << postId;
    // A set kept while its groups change: the groups drawn for its files go,
    // the transfer draws them from the new ones (lot C5.8).
    if (!entry.artifacts.isNull() && changedClass.contains(FieldClass::TransferGeometry))
        tx.regroupSets << entry.artifacts.id;
    const bool dropsIntent = intentTouches({ postId });
    if (dropsIntent)
        tx.dropIntentId = _intent.intentId;
    QueueCommit commit;
    if (!apply(tx, &commit)) // why the history refused it, as for an admission
        return QueueCommandResult::rejected(refusalCode(commit.refusal), commit.error);
    if (dropsIntent)
        emit intentDropped(postId, QStringLiteral("target_edited"));
    return QueueCommandResult::done({ postId });
}

QueueCommandResult PostQueue::removeData(const QList<qint64> &ids,
                                         RemovePolicy policy,
                                         const QHash<qint64, RunOutcome> &outcomes)
{
    QueueTransaction tx;
    tx.removals = ids;
    tx.outcomes = outcomes;
    // Its archives are cleaned once it is out (NgPost, on retired()): kept by
    // keepRar unless asked otherwise (review 66d.5).
    if (policy == RemovePolicy::DiscardPreparedArchives)
        tx.discardRetained = QSet<qint64>(ids.cbegin(), ids.cend());
    const bool dropsIntent = addLeaving(tx, ids);
    const qint64 target = _intent.targetPostId;
    QueueCommit commit;
    if (!apply(tx, &commit))
        return QueueCommandResult::rejected(QStringLiteral("store_failed"), commit.error);
    if (dropsIntent)
        emit intentDropped(target, QStringLiteral("target_removed"));
    emit retired(ids);
    return QueueCommandResult::done(ids);
}

bool PostQueue::addLeaving(QueueTransaction &tx, const QList<qint64> &ids) const
{
    QHash<QString, OrderRef> touched;
    for (qint64 id : ids) {
        const QueueEntry &entry = _entries[id];
        touched.insert(orderKey(entry.queueId, entry.domain), { entry.queueId, entry.domain });
    }
    for (const OrderRef &ref : touched) {
        QList<qint64> rest = order(ref.domain, ref.queueId);
        for (qint64 id : ids)
            rest.removeOne(id);
        tx.orders << orderUpdate(ref, rest);
    }
    const bool dropsIntent = intentTouches(ids);
    if (dropsIntent)
        tx.dropIntentId = _intent.intentId;
    return dropsIntent;
}

QueueCommandResult PostQueue::remove(const QList<qint64> &ids,
                                     RemovePolicy policy,
                                     const QueueView &seen)
{
    QString error = checkView(ids, seen, false);
    if (error.isEmpty())
        error = checkAction(Action::Remove, ids);
    if (!error.isEmpty())
        return QueueCommandResult::rejected(error);

    QList<qint64> data;
    QList<QPair<qint64, RuntimeRequest>> runtime;
    for (qint64 id : ids) {
        const QueueEntry &entry = _entries[id];
        if (entry.lifecycle == Lifecycle::Posting)
            runtime.append({ id, RuntimeRequest::StopTransfer });
        else if (entry.lifecycle == Lifecycle::Preparing)
            runtime.append({ id, RuntimeRequest::CancelPreparation });
        else
            data << id;
    }
    if (!data.isEmpty()) {
        const QueueCommandResult removed = removeData(data, policy);
        if (!removed.ok())
            return removed;
    }
    for (const auto &request : runtime)
        emit runtimeActionRequested(request.first, request.second);
    return runtime.isEmpty() ? QueueCommandResult::done(ids) : QueueCommandResult::inProgress(ids);
}

QueueCommandResult PostQueue::revalidate(qint64 postId, const QueueView &seen)
{
    QString error = checkView({ postId }, seen, false);
    if (error.isEmpty())
        error = checkAction(Action::Revalidate, { postId });
    if (!error.isEmpty())
        return QueueCommandResult::rejected(error);
    QueueEntry entry = _entries.value(postId);
    // A restoration's block, or its recovery, is lifted only by the
    // restoration replayed.
    if (isRestoreBlock(entry.blocked.code) || entry.lifecycle == Lifecycle::Recovering) {
        if (!_restore || !_restore(postId))
            return QueueCommandResult::rejected(QStringLiteral("still_blocked"),
                                                entry.blocked.code);
        const QueueEntry *now = find(postId);
        if (now && now->blocked.isBlocked())
            return QueueCommandResult::rejected(QStringLiteral("still_blocked"), now->blocked.code);
        // Its sources or tools to settle again first: not runnable yet.
        if (now && now->lifecycle == Lifecycle::Recovering)
            return QueueCommandResult::rejected(QStringLiteral("recovering"));
        return QueueCommandResult::done({ postId });
    }
    entry.blocked = _revalidate ? _revalidate(entry) : BlockReason{};
    ++entry.recipeRevision;
    QueueTransaction tx;
    tx.upserts << entry;
    QueueCommit commit;
    if (!apply(tx, &commit))
        return QueueCommandResult::rejected(QStringLiteral("store_failed"), commit.error);
    if (entry.blocked.isBlocked())
        return QueueCommandResult::rejected(QStringLiteral("still_blocked"), entry.blocked.code);
    return QueueCommandResult::done({ postId });
}

QueueCommandResult PostQueue::deferEntries(const QList<qint64> &ids)
{
    if (ids.isEmpty())
        return QueueCommandResult::rejected(QStringLiteral("empty_selection"));
    QList<qint64> session = order(Domain::Session);
    QList<qint64> deferred = order(Domain::Deferred);
    QueueTransaction tx;
    for (qint64 id : ids) {
        const QueueEntry *entry = find(id);
        if (!entry || entry->domain != Domain::Session)
            return QueueCommandResult::rejected(QStringLiteral("not_in_session"));
        if (entry->hasRuntime())
            return QueueCommandResult::rejected(QStringLiteral("running"));
        QueueEntry moved = *entry;
        moved.domain = Domain::Deferred;
        tx.upserts << moved;
        session.removeOne(id);
        deferred << id;
    }
    tx.orders << orderUpdate(resolve(Domain::Session, {}), session)
              << orderUpdate(resolve(Domain::Deferred, {}), deferred);
    const bool dropsIntent = intentTouches(ids);
    const qint64 target = _intent.targetPostId;
    if (dropsIntent)
        tx.dropIntentId = _intent.intentId;
    QueueCommit commit;
    if (!apply(tx, &commit))
        return QueueCommandResult::rejected(QStringLiteral("store_failed"), commit.error);
    if (dropsIntent)
        emit intentDropped(target, QStringLiteral("target_deferred"));
    return QueueCommandResult::done(ids);
}

QueueCommandResult PostQueue::restoreDeferred(const QList<qint64> &ids, const QueueView &seen)
{
    if (_refusesRestores)
        return QueueCommandResult::rejected(QStringLiteral("closing"));
    if (seen.domain != Domain::Deferred)
        return QueueCommandResult::rejected(QStringLiteral("other_domain"));
    QString error = checkView(ids, seen, true); // the lot as it was shown
    if (!error.isEmpty())
        return QueueCommandResult::rejected(error);
    const OrderRef from = resolve(Domain::Deferred, seen.queueId);
    QList<qint64> deferred = order(Domain::Deferred, seen.queueId);
    QList<qint64> session = order(Domain::Session);
    QueueTransaction tx;
    // In the lot's own order, whatever order they were picked in. The orders
    // alone place them: nothing of the entries is written again, so neither
    // an unreadable recipe nor a recovery's run state is touched (128.2).
    for (qint64 id : order(Domain::Deferred, seen.queueId)) {
        if (!ids.contains(id))
            continue;
        if (find(id)->hasRuntime())
            return QueueCommandResult::rejected(QStringLiteral("running"));
        deferred.removeOne(id);
        session << id;
    }
    tx.orders << orderUpdate(from, deferred) << orderUpdate(resolve(Domain::Session, {}), session);
    QueueCommit commit;
    if (!apply(tx, &commit))
        return QueueCommandResult::rejected(QStringLiteral("store_failed"), commit.error);
    return QueueCommandResult::done(ids);
}

Action PostQueue::tryAgainAction(qint64 postId) const
{
    return capabilityOf(Action::RetryFinalization, postId).allowed ? Action::RetryFinalization
                                                                   : Action::Revalidate;
}

QueueCommandResult PostQueue::tryAgain(qint64 postId, const QueueView &seen)
{
    return tryAgainAction(postId) == Action::RetryFinalization ? retryFinalization(postId, seen)
                                                               : revalidate(postId, seen);
}

QueueCommandResult PostQueue::retryFinalization(qint64 postId, const QueueView &seen)
{
    QString error = checkView({ postId }, seen, false);
    if (error.isEmpty())
        error = checkAction(Action::RetryFinalization, { postId });
    if (!error.isEmpty())
        return QueueCommandResult::rejected(error);
    emit runtimeActionRequested(postId, RuntimeRequest::RetryFinalization);
    return QueueCommandResult::inProgress({ postId });
}

QueueCommandResult PostQueue::abandonPlanning(qint64 postId, const QueueView &seen)
{
    QString error = checkView({ postId }, seen, false);
    if (error.isEmpty())
        error = checkAction(Action::AbandonPlanning, { postId });
    if (!error.isEmpty())
        return QueueCommandResult::rejected(error);
    emit runtimeActionRequested(postId, RuntimeRequest::AbandonPlanning);
    return QueueCommandResult::inProgress({ postId });
}

void PostQueue::setPaused(bool paused)
{
    if (_paused == paused)
        return;
    _paused = paused;
    emit pausedChanged(paused);
    emit changed();
}

// --- engine side ------------------------------------------------------------------------------

bool PostQueue::engineBeginPreparation(qint64 postId, const ArtifactSetRef &set)
{
    if (!_entries.contains(postId))
        return false;
    QueueEntry entry = _entries.value(postId);
    entry.lifecycle = Lifecycle::Preparing;
    entry.slot = Slot::Preparation;
    entry.artifacts = set;
    entry.lastGeneration = std::max(entry.lastGeneration, set.generation);
    QueueTransaction tx;
    tx.upserts << entry;
    return apply(tx);
}

bool PostQueue::engineRecordPrepared(qint64 postId, const ArtifactSetRef &set)
{
    if (!_entries.contains(postId))
        return false;
    QueueEntry entry = _entries.value(postId);
    entry.lifecycle = Lifecycle::Prepared;
    entry.slot = Slot::None;
    entry.artifacts = set;
    QueueTransaction tx;
    tx.upserts << entry;
    return apply(tx);
}

bool PostQueue::engineActivate(qint64 postId)
{
    if (!_entries.contains(postId))
        return false;
    QueueEntry entry = _entries.value(postId);
    entry.lifecycle = Lifecycle::Posting;
    entry.slot = Slot::Transfer;
    const OrderRef ref = resolve(Domain::Session, {});
    QList<qint64> newOrder = order(Domain::Session);
    newOrder.removeOne(postId);
    newOrder.prepend(postId); // the active entry is always first
    QueueTransaction tx;
    tx.upserts << entry;
    tx.orders << orderUpdate(ref, newOrder);
    return apply(tx);
}

bool PostQueue::engineSetLifecycle(qint64 postId, Lifecycle lifecycle, Slot slot)
{
    if (!_entries.contains(postId))
        return false;
    QueueEntry entry = _entries.value(postId);
    entry.lifecycle = lifecycle;
    entry.slot = slot;
    QueueTransaction tx;
    tx.upserts << entry;
    return apply(tx);
}

bool PostQueue::engineBlock(qint64 postId, const BlockReason &reason, Lifecycle lifecycle)
{
    if (!_entries.contains(postId))
        return false;
    QueueEntry entry = _entries.value(postId);
    entry.blocked = reason;
    entry.slot = Slot::None;
    if (lifecycle == Lifecycle::Queued && entry.lifecycle != Lifecycle::Prepared)
        releaseArtifacts(entry, entry.options.job.keepRar);
    entry.lifecycle = lifecycle;
    ++entry.recipeRevision;
    QueueTransaction tx;
    tx.upserts << entry;
    const bool dropsIntent = intentTouches({ postId });
    if (dropsIntent)
        tx.dropIntentId = _intent.intentId;
    if (!apply(tx))
        return false;
    if (dropsIntent)
        emit intentDropped(postId, QStringLiteral("target_blocked"));
    return true;
}

bool PostQueue::engineUnblock(qint64 postId, const QString &code)
{
    if (!_entries.contains(postId))
        return true;
    QueueEntry entry = _entries.value(postId);
    if (entry.blocked.code != code)
        return true;
    entry.blocked = {};
    ++entry.recipeRevision;
    QueueTransaction tx;
    tx.upserts << entry;
    return apply(tx);
}

bool PostQueue::engineMarkStuck(qint64 postId, const BlockReason &reason)
{
    if (!_entries.contains(postId))
        return false;
    QueueEntry entry = _entries.value(postId);
    entry.blocked = reason; // lifecycle and slot stay: the runtime still holds them
    ++entry.recipeRevision;
    QueueTransaction tx;
    tx.upserts << entry;
    return apply(tx);
}

namespace
{
//! An interruption acknowledged at last proves the stop that was not.
void clearUnprovenStop(QueueEntry &entry)
{
    if (entry.blocked.code == QLatin1String("quiesce_failed")
        || entry.blocked.code == QLatin1String(kStepToolUnproven)
        || entry.blocked.code == QLatin1String("sources_pending_recovery"))
        entry.blocked = {};
}
} // namespace

bool PostQueue::engineInterrupt(qint64 postId, bool manifestEngaged, bool hold, bool keepArtifacts)
{
    if (!_entries.contains(postId))
        return false;
    QueueEntry entry = _entries.value(postId);
    clearUnprovenStop(entry);
    entry.lifecycle = Lifecycle::Queued;
    entry.slot = Slot::None;
    entry.transferManifestEngaged = entry.transferManifestEngaged || manifestEngaged;
    if (hold && !entry.held) {
        entry.held = true;
        ++entry.recipeRevision;
    }
    if (!keepArtifacts)
        releaseArtifacts(entry, entry.options.job.keepRar);
    QueueTransaction tx;
    tx.expectedRuns.insert(postId, entry.runId);
    tx.expectedRevisions.insert(postId, _entries.value(postId).recipeRevision);
    tx.upserts << entry;
    tx.renewRuns << postId;
    const bool dropsIntent = hold && intentTouches({ postId });
    if (dropsIntent)
        tx.dropIntentId = _intent.intentId;
    if (!apply(tx))
        return false;
    if (dropsIntent)
        emit intentDropped(postId, QStringLiteral("target_held"));
    return true;
}

bool PostQueue::engineSetIntentSwitching()
{
    if (_intent.isNull())
        return false;
    PostNowIntent switching = _intent;
    switching.state = PostNowIntent::State::Switching;
    QueueTransaction tx;
    tx.setIntent = switching;
    return apply(tx);
}

bool PostQueue::engineCommitSwitch(bool manifestEngaged, qint64 activeMs)
{
    const QueueEntry *active = activeEntry();
    if (_intent.isNull() || !active)
        return false;
    QueueEntry old = *active;
    clearUnprovenStop(old);
    old.lifecycle = Lifecycle::Queued;
    old.slot = Slot::None;
    old.transferManifestEngaged = old.transferManifestEngaged || manifestEngaged;

    // Interruption, its time, the next run, the order and the end of the
    // intent in one transaction, which checks the intent and the target again
    // as the history holds them (lot C6.11).
    QueueTransaction tx;
    tx.expectedRuns.insert(old.postId, old.runId);
    tx.expectedRevisions.insert(old.postId, old.recipeRevision);
    tx.upserts << old;
    tx.renewRuns << old.postId;
    tx.interruptedActiveMs.insert(old.postId, qMax<qint64>(0, activeMs));
    tx.dropIntentId = _intent.intentId;
    SwitchGuard guard;
    guard.intentId = _intent.intentId;
    guard.queueId = _sessionQueueId;
    guard.activeRunId = old.runId;
    const QueueEntry *target = find(_intent.targetPostId);
    if (intentTargetValid() && target->isReady()) {
        QList<qint64> newOrder = order(Domain::Session);
        newOrder.removeOne(_intent.targetPostId);
        newOrder.removeOne(old.postId);
        newOrder.prepend(old.postId);
        newOrder.prepend(_intent.targetPostId);
        tx.orders << orderUpdate(resolve(Domain::Session, {}), newOrder);
        guard.targetPostId = target->postId;
        guard.targetRevision = _intent.targetRecipeRevision;
        guard.targetLifecycle = target->lifecycle;
    }
    tx.switchGuard = guard;
    QueueCommit commit;
    if (!apply(tx, &commit))
        return false;
    // The target as the history holds it, read in this same transaction:
    // held, blocked, set aside or gone there, so in memory too, never sent
    // nor written back from a stale copy (reviews 66c.3, 68.1).
    if (!commit.switchReordered && commit.switchTarget)
        takeSwitchTarget(guard.targetPostId, *commit.switchTarget);
    return true;
}

void PostQueue::takeSwitchTarget(qint64 postId, const QueueCommit::SwitchTarget &held)
{
    if (!_entries.contains(postId))
        return;
    if (!held.present) {
        _entries.remove(postId);
        for (QList<qint64> &ids : _orders)
            ids.removeOne(postId);
        emit entryRemoved(postId);
        emit changed();
        return;
    }
    QueueEntry &entry = _entries[postId];
    const bool blockedThere = !held.blockedCode.isEmpty();
    if (entry.held == held.held && entry.domain == held.domain
        && entry.blocked.isBlocked() == blockedThere)
        return;
    entry.held = held.held;
    if (entry.domain != held.domain) {
        // In the order of the domain the history holds it in (review 69.2).
        for (QList<qint64> &ids : _orders)
            ids.removeOne(postId);
        _orders[orderKey(entry.queueId, held.domain)] << postId;
        entry.domain = held.domain;
    }
    if (blockedThere && entry.blocked.code != held.blockedCode)
        entry.blocked = { held.blockedCode, {} };
    else if (!blockedThere)
        entry.blocked = {};
    emit entryChanged(postId);
    emit changed();
}

bool PostQueue::engineDropIntent(const QString &reason)
{
    if (_intent.isNull())
        return false;
    const qint64 target = _intent.targetPostId;
    QueueTransaction tx;
    tx.dropIntentId = _intent.intentId;
    if (!apply(tx))
        return false;
    emit intentDropped(target, reason);
    return true;
}

bool PostQueue::engineSetSourceJournal(qint64 postId, bool unsettled)
{
    if (!_entries.contains(postId))
        return false;
    QueueEntry entry = _entries.value(postId);
    entry.unsettledSourceJournal = unsettled;
    QueueTransaction tx;
    tx.upserts << entry;
    return apply(tx);
}

bool PostQueue::engineRetire(qint64 postId)
{
    if (!_entries.contains(postId))
        return false;
    return removeData({ postId }, RemovePolicy::Default).ok();
}

bool PostQueue::engineRecordResult(const AttemptResult &attempt)
{
    if (!_entries.contains(attempt.postId))
        return false;
    QueueEntry entry = _entries.value(attempt.postId);
    entry.lifecycle = Lifecycle::Finalizing; // F1 and the move to finalization together
    entry.slot = Slot::Transfer;
    QueueTransaction tx;
    tx.expectedRuns.insert(attempt.postId, attempt.runId);
    tx.expectedRevisions.insert(attempt.postId, entry.recipeRevision);
    tx.upserts << entry;
    tx.results << attempt;
    return apply(tx);
}

bool PostQueue::engineFinishFinalization(qint64 postId,
                                         const QString &runId,
                                         FinalizationStep::Kind kind)
{
    if (!_entries.contains(postId))
        return false;
    QueueTransaction tx;
    tx.expectedRuns.insert(postId, runId);
    tx.expectedRevisions.insert(postId, _entries.value(postId).recipeRevision);
    tx.finalizations << FinalizationStep{ postId, runId, kind };
    const bool dropsIntent = addLeaving(tx, { postId });
    if (!apply(tx))
        return false;
    if (dropsIntent)
        emit intentDropped(postId, QStringLiteral("target_removed"));
    return true;
}

bool PostQueue::engineKeepForRestart(qint64 postId,
                                     const QString &runId,
                                     qint64 activeMs,
                                     bool manifestEngaged,
                                     bool hold,
                                     bool keepArtifacts)
{
    if (!_entries.contains(postId))
        return false;
    QueueEntry entry = _entries.value(postId);
    QueueTransaction tx;
    tx.expectedRuns.insert(postId, runId);
    tx.expectedRevisions.insert(postId, entry.recipeRevision);
    clearUnprovenStop(entry);
    entry.lifecycle = Lifecycle::Queued;
    entry.slot = Slot::None;
    entry.transferManifestEngaged = entry.transferManifestEngaged || manifestEngaged;
    if (hold && !entry.held) {
        entry.held = true;
        ++entry.recipeRevision;
    }
    if (!keepArtifacts)
        releaseArtifacts(entry, entry.options.job.keepRar);
    tx.upserts << entry;
    tx.renewRuns << postId;
    tx.interruptedActiveMs.insert(postId, activeMs);
    const bool dropsIntent = hold && intentTouches({ postId });
    if (dropsIntent)
        tx.dropIntentId = _intent.intentId;
    if (!apply(tx))
        return false;
    if (dropsIntent)
        emit intentDropped(postId, QStringLiteral("target_held"));
    return true;
}

bool PostQueue::engineReturnToPrepared(qint64 postId, const QString &runId)
{
    if (!_entries.contains(postId))
        return false;
    QueueEntry entry = _entries.value(postId);
    if (entry.artifacts.isNull() || entry.transferManifestEngaged)
        return false; // nothing prepared to come back to, or a resume: not this way
    QueueTransaction tx;
    tx.expectedRuns.insert(postId, runId);
    tx.expectedRevisions.insert(postId, entry.recipeRevision);
    clearUnprovenStop(entry);
    entry.lifecycle = Lifecycle::Prepared;
    entry.slot = Slot::None;
    tx.upserts << entry;
    tx.renewRuns << postId;
    tx.interruptedActiveMs.insert(postId, 0);
    return apply(tx);
}

bool PostQueue::engineReleaseOwnership(qint64 postId)
{
    if (_entries.contains(postId))
        return false; // still queued: its owner is still needed
    QueueTransaction tx;
    tx.releases << postId;
    return apply(tx);
}

bool PostQueue::engineFailPreparation(qint64 postId, PrepStep step, const QString &error)
{
    if (!_entries.contains(postId))
        return false;
    RunOutcome outcome;
    outcome.result = QStringLiteral("failed");
    outcome.endCause = QStringLiteral("technical");
    outcome.diagnosticJson = QString::fromUtf8(
        QJsonDocument(
            QJsonObject{ { QStringLiteral("preparation_failed"),
                           QJsonObject{ { QStringLiteral("step"), static_cast<int>(step) },
                                        { QStringLiteral("error"), error } } } })
            .toJson(QJsonDocument::Compact));
    return removeData({ postId }, RemovePolicy::Default, { { postId, outcome } }).ok();
}

namespace
{
//! The result a restoration writes for @p runId, everything posted and none
//! recorded yet (lot C6.5): no time is proven, none is added.
AttemptResult allPostedResult(qint64 postId, const QString &runId)
{
    AttemptResult attempt;
    attempt.postId = postId;
    attempt.runId = runId;
    attempt.result = QStringLiteral("success");
    attempt.endCause = QStringLiteral("normal");
    attempt.transferred = true;
    attempt.activeMs = 0;
    return attempt;
}

//! The lifecycle a restoration leaves @p entry in, and what goes with it.
void restoredEntry(QueueEntry &entry, const RestoreDecision &decision, QueueTransaction &tx)
{
    switch (decision.step) {
    case RestoreStep::Recover: entry.lifecycle = Lifecycle::Recovering; break;
    case RestoreStep::Finalize: entry.lifecycle = Lifecycle::Finalizing; break;
    case RestoreStep::Resume:
        entry.lifecycle = Lifecycle::Queued;
        entry.transferManifestEngaged = true;
        break;
    case RestoreStep::Prepared: entry.lifecycle = Lifecycle::Prepared; break;
    case RestoreStep::Block:
        entry.lifecycle = Lifecycle::Queued;
        entry.blocked = decision.reason;
        break;
    default: entry.lifecycle = Lifecycle::Queued; break;
    }
    // The attempt ended: what it had on its way is unknown, and it is over once.
    if (decision.interruptRun || decision.step == RestoreStep::Resume)
        tx.normalizeArticles << entry.postId;
    if (decision.interruptRun) {
        tx.renewRuns << entry.postId;
        tx.technicalRenewals << entry.postId;
        tx.interruptedActiveMs.insert(entry.postId, 0);
    }
}
} // namespace

bool PostQueue::engineRestore(qint64 postId,
                              const RestoreDecision &decision,
                              const RestoreFacts &facts,
                              RestoreDecision *applied)
{
    if (applied)
        *applied = decision;
    // Only the entry the decision was taken on, as the history held it.
    const auto found = _entries.constFind(postId);
    if (found == _entries.cend() || found->runId != facts.runId
        || found->recipeRevision != facts.recipeRevision)
        return false;
    if (decision.step == RestoreStep::Keep)
        return true;
    QueueEntry entry = *found;
    QueueTransaction tx;
    tx.expectedRuns.insert(postId, facts.runId);
    tx.expectedRevisions.insert(postId, facts.recipeRevision);
    tx.restoreGuards.insert(postId, facts);
    if (decision.step == RestoreStep::Retire) {
        // Its run and result as they are; its owner kept for what is left.
        tx.restoreRetirals << postId;
        const bool dropsIntent = addLeaving(tx, { postId });
        if (!apply(tx))
            return false;
        if (dropsIntent)
            emit intentDropped(postId, QStringLiteral("target_removed"));
        return true;
    }
    const QString before = entry.blocked.code;
    clearUnprovenStop(entry);
    if (isRestoreBlock(entry.blocked.code))
        entry.blocked = {};
    entry.slot = Slot::None;
    RestoreDecision written = decision;
    if (decision.reroll) {
        // Drawn first: without a new secret, its set and its secret stay.
        PersistedQueueOptions drawn = entry.options;
        drawn.job.rarPass.clear();
        if (_reroll)
            _reroll(drawn);
        if (drawn.job.rarPass.isEmpty()) {
            written.step = RestoreStep::Block;
            written.reason = { QStringLiteral("password_required"), {} };
            written.reroll = false;
        } else {
            entry.options = drawn;
            tx.drawnSecrets.insert(postId, drawn.job.rarPass);
        }
    }
    // A set let go of and kept by nobody is settled before the entry may run.
    const bool settleFirst = written.step == RestoreStep::Requeue && !entry.artifacts.isNull()
        && !entry.options.job.keepRar;
    if (written.step == RestoreStep::Requeue)
        releaseArtifacts(entry, entry.options.job.keepRar);
    if (applied)
        *applied = written;
    restoredEntry(entry, written, tx);
    if (settleFirst)
        entry.lifecycle = Lifecycle::Recovering;
    // Everything posted, and no result yet: written now, on the facts read
    // (lot C6.5); its finalization follows without any transfer.
    if (written.step == RestoreStep::Finalize && !facts.resultRecorded)
        tx.results << allPostedResult(postId, facts.runId);
    if (entry.blocked.code != before || written.reroll)
        ++entry.recipeRevision;
    tx.keepRunStates << postId;
    tx.upserts << entry;
    return apply(tx);
}

} // namespace queue
