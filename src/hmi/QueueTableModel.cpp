// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "QueueTableModel.h"

#include <QDateTime>
#include <QDir>
#include <QLocale>
#include <QMimeData>
#include <QSet>
#include <QTimer>
#include <QUrl>

#include <iterator>

using namespace queue;

namespace
{

const QString kIdsMime = QStringLiteral("application/x-ngpost-queue-ids");

QString stepName(PrepStep step)
{
    switch (step) {
    case PrepStep::Compress: return QStringLiteral("RAR");
    case PrepStep::Par2: return QStringLiteral("PAR2");
    case PrepStep::Collect: return QueueTableModel::tr("Checking");
    }
    return {};
}

} // namespace

QueueTableModel::QueueTableModel(PostQueue *queue, QueueExecutor *executor, QObject *parent)
    : QAbstractTableModel(parent)
    , _queue(queue)
    , _executor(executor)
{
    connect(_queue, &PostQueue::changed, this, &QueueTableModel::scheduleRefresh);
    connect(_queue, &PostQueue::intentChanged, this, &QueueTableModel::scheduleRefresh);
    if (executor)
        connectExecutor(executor);
    _rows = _queue->snapshot(_domain);
    _view = _queue->view(_domain);
    takeQueueState();
    _clock.start();
}

void QueueTableModel::connectExecutor(QueueExecutor *executor)
{
    connect(executor, &QueueExecutor::progress, this, &QueueTableModel::onProgress);
    connect(executor, &QueueExecutor::stepProgress, this, &QueueTableModel::onStepProgress);
    // Sent after its transfer manifest is engaged (PostingJob::postingStarted).
    connect(executor, &QueueExecutor::transferStarted, this, [this](qint64, const QString &runId) {
        _startedRuns.insert(runId);
    });
    // A step over: the next one starts from nothing, never from the last
    // step's 100 %. The scheduler starts it later (reevaluate, queued): its
    // end is told to the estimate before its next step's 0 %.
    connect(
        executor,
        &QueueExecutor::stepFinished,
        this,
        [this](qint64 postId, const QString &runId, const QString &setId, PrepStep step, bool ok) {
        if (const QueueEntry *entry = _queue->find(postId))
            _eta.stepFinished(*entry, runId, setId, step, ok, _clock.elapsed());
        if (const auto live = _live.find(postId); live != _live.end()) {
            live->percent = -1;
            updateRow(postId);
        }
        emit measured();
    });
    // Sending no more: ended, set aside, or holding what it confirmed until
    // the history takes it, its post still "posting" (review 194.1).
    const auto stopped = [this](qint64 postId, const QString &runId) {
        onTransferStopped(postId, runId);
    };
    connect(executor, &QueueExecutor::transferFinished, this, stopped);
    connect(executor, &QueueExecutor::historyRefused, this, stopped);
    connect(executor, &QueueExecutor::quiesced, this, stopped);
}

void QueueTableModel::onTransferStopped(qint64 postId, const QString &runId)
{
    // A transfer's only, being sent or set aside: a preparation's measure
    // stays its own (review 195.1).
    const QueueEntry *entry = _queue->find(postId);
    if (!entry || entry->runId != runId
        || (entry->lifecycle != Lifecycle::Posting && entry->lifecycle != Lifecycle::Quiescing))
        return;
    // Told once: a history refusing it again every second changes nothing
    // and works nothing out again (review 195.2).
    if (_eta.sendingStopped(*entry))
        return;
    _eta.transferStopped(postId, runId);
    updateRow(postId);
    emit measured();
}

void QueueTableModel::retranslate()
{
    emit headerDataChanged(Qt::Horizontal, 0, ColumnCount - 1);
    if (rowCount() > 0)
        emit dataChanged(index(0, 0), index(rowCount() - 1, ColumnCount - 1));
}

void QueueTableModel::setDomain(Domain domain)
{
    if (domain == _domain)
        return;
    // Another list altogether, asked for by the user: a reset is what it is.
    beginResetModel();
    _domain = domain;
    _rows = _queue->snapshot(_domain);
    rowsReshaped();
    _view = _queue->view(_domain);
    takeQueueState();
    endResetModel();
}

void QueueTableModel::scheduleRefresh()
{
    if (_refreshScheduled)
        return;
    _refreshScheduled = true;
    QTimer::singleShot(0, this, &QueueTableModel::refresh);
}

void QueueTableModel::refresh()
{
    _refreshScheduled = false;
    QList<QueueEntry> next = _queue->snapshot(_domain);
    QList<qint64> oldIds, newIds;
    QHash<qint64, QString> runs;
    for (const QueueEntry &e : _rows)
        oldIds << e.postId;
    for (const QueueEntry &e : next) {
        newIds << e.postId;
        runs.insert(e.postId, e.runId);
    }
    _view = _queue->view(_domain);
    takeQueueState();
    forgetEndedRuns();
    if (_domain == Domain::Session) {
        const QList<QString> current = runs.values();
        _startedRuns.intersect(QSet<QString>(current.cbegin(), current.cend()));
    }

    // Rows removed, moved and inserted as such, never a reset: the view keeps
    // its selection, current row and scroll by post id (lot C7b.1).
    if (oldIds != newIds) {
        emit rowsAboutToShift();
        removeRowsGone(QSet<qint64>(newIds.cbegin(), newIds.cend()));
        reorderRowsKept(next);
        insertRowsNew(next);
        emit rowsShifted();
    }
    _rows = next; // their states, fresh
    if (!_rows.isEmpty())
        emit dataChanged(index(0, 0), index(static_cast<int>(_rows.size()) - 1, ColumnCount - 1));
}

void QueueTableModel::forgetEndedRuns()
{
    // Gone, or on another attempt: its figures were the last one's (158).
    // Asked of the whole queue, whichever list is shown: another list's
    // refresh never loses what runs in the session (review 192).
    const auto current = [this](qint64 postId, const QString &runId) {
        const QueueEntry *entry = _queue->find(postId);
        return entry && entry->runId == runId;
    };
    for (auto it = _live.begin(); it != _live.end();)
        it = current(it.key(), it->runId) ? std::next(it) : _live.erase(it);
    _eta.forgetEndedRuns(current); // its own list: a stop with no measure too (196.2)
}

void QueueTableModel::takeQueueState()
{
    _intent = _domain == Domain::Session ? _queue->intent() : PostNowIntent{};
    _paused = _queue->isPaused();
}

void QueueTableModel::removeRowsGone(const QSet<qint64> &kept)
{
    // From the bottom, one contiguous run at a time.
    for (int last = static_cast<int>(_rows.size()) - 1; last >= 0;) {
        if (kept.contains(_rows.at(last).postId)) {
            --last;
            continue;
        }
        int first = last;
        while (first > 0 && !kept.contains(_rows.at(first - 1).postId))
            --first;
        beginRemoveRows({}, first, last);
        _rows.remove(first, last - first + 1);
        rowsReshaped();
        endRemoveRows();
        last = first - 1;
    }
}

void QueueTableModel::reorderRowsKept(const QList<QueueEntry> &next)
{
    QSet<qint64> present;
    for (const QueueEntry &e : std::as_const(_rows))
        present.insert(e.postId);
    QList<QueueEntry> ordered;
    for (const QueueEntry &e : next)
        if (present.contains(e.postId))
            ordered << e;
    bool same = true;
    for (int i = 0; same && i < ordered.size(); ++i)
        same = ordered.at(i).postId == _rows.at(i).postId;
    if (same)
        return;
    // Same entries, new order: persistent indexes follow their post ids.
    emit layoutAboutToBeChanged();
    const QModelIndexList from = persistentIndexList();
    QHash<qint64, int> rowOfId;
    for (int i = 0; i < ordered.size(); ++i)
        rowOfId.insert(ordered.at(i).postId, i);
    QModelIndexList to;
    for (const QModelIndex &idx : from)
        to << index(rowOfId.value(_rows.at(idx.row()).postId), idx.column());
    _rows = ordered;
    rowsReshaped();
    changePersistentIndexList(from, to);
    emit layoutChanged();
}

void QueueTableModel::insertRowsNew(const QList<QueueEntry> &next)
{
    QSet<qint64> present;
    for (const QueueEntry &e : std::as_const(_rows))
        present.insert(e.postId);
    // In ascending order, one contiguous run at a time: each lands where it
    // stays, the rows before it being in their final places already.
    for (int first = 0; first < next.size();) {
        if (present.contains(next.at(first).postId)) {
            ++first;
            continue;
        }
        int last = first;
        while (last + 1 < next.size() && !present.contains(next.at(last + 1).postId))
            ++last;
        beginInsertRows({}, first, last);
        for (int i = first; i <= last; ++i)
            _rows.insert(i, next.at(i));
        rowsReshaped();
        endInsertRows();
        first = last + 1;
    }
}

void QueueTableModel::onProgress(qint64 postId,
                                 int percent,
                                 qint64 bytesPerSecond,
                                 qint64 remainingBytes)
{
    Live &l = _live[postId];
    l.percent = percent;
    l.bytesPerSecond = bytesPerSecond;
    l.transfer = true;
    // Said as it is measured: the attempt running now (review 158).
    const QueueEntry *entry = _queue->find(postId);
    l.runId = entry ? entry->runId : QString();
    if (entry)
        _eta.transferProgress(postId,
                              entry->runId,
                              bytesPerSecond,
                              remainingBytes,
                              _clock.elapsed());
    updateRow(postId);
    emit measured();
}

void QueueTableModel::onStepProgress(qint64 postId, PrepStep step, int percent)
{
    Live &l = _live[postId];
    l.percent = percent;
    l.step = step;
    l.transfer = false;
    const QueueEntry *entry = _queue->find(postId);
    l.runId = entry ? entry->runId : QString();
    // Its 0 % too: the time the step started (review 192).
    if (entry)
        _eta.stepProgress(postId,
                          entry->runId,
                          entry->artifacts.id,
                          step,
                          percent,
                          _clock.elapsed());
    updateRow(postId);
    emit measured();
}

int QueueTableModel::transferPercent(const QueueEntry &entry) const
{
    const Live l = _live.value(entry.postId);
    return l.transfer && !l.runId.isEmpty() && l.runId == entry.runId ? l.percent : -1;
}

void QueueTableModel::updateRow(qint64 postId)
{
    const int row = rowOf(postId);
    if (row >= 0)
        emit dataChanged(index(row, StateColumn), index(row, ProgressColumn), liveRoles());
}

// --- access --------------------------------------------------------------------------

const QueueEntry *QueueTableModel::entryAt(int row) const
{
    return row >= 0 && row < _rows.size() ? &_rows.at(row) : nullptr;
}

qint64 QueueTableModel::postIdAt(int row) const
{
    const QueueEntry *e = entryAt(row);
    return e ? e->postId : 0;
}

int QueueTableModel::rowOf(qint64 postId) const
{
    // Each tick asks it: read once per change of the rows (lot C7b.7c).
    if (!_rowIndexValid) {
        _rowIndex.clear();
        _rowIndex.reserve(_rows.size());
        for (int i = 0; i < _rows.size(); ++i)
            _rowIndex.insert(_rows.at(i).postId, i);
        _rowIndexValid = true;
    }
    return _rowIndex.value(postId, -1);
}

int QueueTableModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(_rows.size());
}

int QueueTableModel::columnCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : ColumnCount;
}

// --- texts ---------------------------------------------------------------------------

QString QueueTableModel::sizeText(qint64 bytes)
{
    return QLocale().formattedDataSize(bytes, 1, QLocale::DataSizeTraditionalFormat);
}

QString QueueTableModel::originText(const QueueEntry &entry)
{
    switch (entry.origin) {
    case Origin::Quick:
        return entry.tabNumber > 0 ? tr("Post #%1").arg(entry.tabNumber) : tr("Quick");
    case Origin::Auto: return tr("Auto");
    case Origin::Cli: return tr("CLI");
    case Origin::Resume: return tr("Resume");
    case Origin::Drop: return tr("Drop");
    }
    return {};
}

QString QueueTableModel::stateText(const QueueEntry &entry)
{
    if (entry.blocked.isBlocked())
        return tr("Blocked");
    switch (entry.lifecycle) {
    case Lifecycle::Posting: return tr("Posting");
    case Lifecycle::Preparing: return tr("Preparing");
    case Lifecycle::Prepared: return entry.held ? tr("Held · ready") : tr("Ready");
    case Lifecycle::Quiescing: return tr("Stopping");
    case Lifecycle::Finalizing: return tr("Finalizing");
    case Lifecycle::Recovering: return tr("Recovering");
    case Lifecycle::Queued: return entry.held ? tr("Held") : tr("Queued");
    }
    return {};
}

QString QueueTableModel::blockText(const BlockReason &reason)
{
    static const QHash<QString, const char *> texts{
        { QStringLiteral("resources"), QT_TR_NOOP("Not enough temporary space") },
        { QStringLiteral("preparation_failed"), QT_TR_NOOP("Archive or PAR2 creation failed") },
        { QStringLiteral("tool_missing"), QT_TR_NOOP("Its archiver or PAR2 engine is missing") },
        { QStringLiteral("vpn_unavailable"), QT_TR_NOOP("The VPN is unavailable") },
        { QStringLiteral("finalization_failed"), QT_TR_NOOP("The NZB could not be written") },
        { QStringLiteral("quiesce_failed"), QT_TR_NOOP("The stop could not be confirmed") },
        { QStringLiteral("tool_unproven"),
          QT_TR_NOOP("Its archive or PAR2 tool could not be confirmed stopped") },
        { QStringLiteral("password_required"), QT_TR_NOOP("Password to enter again") },
        { QStringLiteral("sources_pending_recovery"),
          QT_TR_NOOP("Waiting for its sources to be restored") },
        { QStringLiteral("sources_missing"), QT_TR_NOOP("A source file is missing or changed") },
        { QStringLiteral("sources_changed"), QT_TR_NOOP("A source file is missing or changed") },
        { QStringLiteral("source_blocked"), QT_TR_NOOP("A source file cannot be read") },
        { QStringLiteral("password_confirm"), QT_TR_NOOP("Its password is to be confirmed") },
        { QStringLiteral("manifest_incomplete"),
          QT_TR_NOOP("The history no longer holds every file of this post") },
        { QStringLiteral("workspace_ambiguous"),
          QT_TR_NOOP("Its temporary folder cannot be told apart") },
        { QStringLiteral("options_unreadable"), QT_TR_NOOP("Its settings cannot be read") },
        { QStringLiteral("options_reentry"),
          QT_TR_NOOP("Its archiver arguments are to be entered again") },
    };
    const char *text = texts.value(reason.code, nullptr);
    return text ? tr(text) : reason.code;
}

QString QueueTableModel::blockDetail(const BlockReason &reason)
{
    const QVariantMap &p = reason.params;
    if (reason.code == QLatin1String("preparation_failed"))
        return p.value(QStringLiteral("error")).toString();
    if (reason.code == QLatin1String("resources")) {
        const qint64 free = p.value(QStringLiteral("free"), -1).toLongLong();
        const QString root = QDir::toNativeSeparators(p.value(QStringLiteral("root")).toString());
        if (free < 0)
            return tr("The free space of %1 cannot be read.").arg(root);
        return tr("%1 needed with the margin of QUEUE_TMP_MARGIN, %2 free in %3.")
            .arg(sizeText(p.value(QStringLiteral("required")).toLongLong()), sizeText(free), root);
    }
    return {};
}

QString QueueTableModel::detailText(const QueueEntry &entry) const
{
    const Live l = _live.value(entry.postId);
    const bool postNowFor = !_intent.isNull() && _intent.targetPostId == entry.postId;
    if (entry.blocked.isBlocked())
        return blockText(entry.blocked);
    const QString sep = QStringLiteral(" · ");
    // What it has left, "--:--:--" until measured, nothing once it sends no
    // more (lot C7b.7, review 194.1).
    const QString left = _eta.sendingStopped(entry)
        ? QString()
        : sep + leftText(QueueEta::text(entryLeft(entry)));
    switch (entry.lifecycle) {
    case Lifecycle::Posting:
        return (l.percent < 0 ? tr("Starting…")
                              : tr("%1 % · %2/s").arg(l.percent).arg(sizeText(l.bytesPerSecond)))
            + left;
    case Lifecycle::Preparing: {
        const QString step = tr("%1 %2 %").arg(stepName(l.step)).arg(std::max(0, l.percent)) + left;
        // What it waits for, never when it starts: steps may remain, and the
        // VPN may delay or refuse the switch (review 164.3).
        return postNowFor ? step + QStringLiteral(" · ") + postNowText(entry) : step;
    }
    case Lifecycle::Prepared:
        if (postNowFor && !entry.held)
            return postNowText(entry);
        return tr("Archives ready · %1 in temp").arg(sizeText(entry.artifacts.bytes));
    case Lifecycle::Quiescing: return tr("Stopping…");
    case Lifecycle::Finalizing: return tr("Writing the NZB…");
    case Lifecycle::Recovering: return tr("Recovering sources and archives…");
    case Lifecycle::Queued: break;
    }
    if (entry.held)
        return entry.transferManifestEngaged ? tr("Resume · held by you") : tr("Held by you");
    if (postNowFor)
        return postNowText(entry);
    if (entry.transferManifestEngaged)
        return tr("Resume: confirmed articles are not posted again");
    return {};
}

QString QueueTableModel::resolveLinkText(const BlockReason &reason)
{
    static const QSet<QString> lost{ QStringLiteral("sources_missing"),
                                     QStringLiteral("sources_changed"),
                                     QStringLiteral("source_blocked") };
    return lost.contains(reason.code) ? tr("Locate…") : tr("Resolve…");
}

bool QueueTableModel::isSending() const
{
    return !_rows.isEmpty() && _rows.first().slot == Slot::Transfer
        && _rows.first().lifecycle == Lifecycle::Posting;
}

QString QueueTableModel::cancelLinkTip()
{
    // Its place, not its sending: a paused queue holds it (review 167.4).
    return tr("Cancel “Post now”: the post being sent keeps its place");
}

QString QueueTableModel::postNowText(const QueueEntry &entry) const
{
    // As far as the queue knows: what the VPN does is said by the question
    // (review 158 Q5).
    if (_intent.state == PostNowIntent::State::Switching)
        return tr("Post now: the post being sent is set aside…");
    if (_paused)
        return tr("Post now: waits for the queue to resume");
    if (!entry.isReady())
        return tr("Post now: waiting for its preparation");
    // The VPN may still have to come up: waiting, never a promise (163.6).
    return tr("Post now: waiting to take over from the post being sent");
}

// --- QAbstractItemModel ---------------------------------------------------------------------

QVariant QueueTableModel::data(const QModelIndex &index, int role) const
{
    const QueueEntry *e = entryAt(index.row());
    if (!e || !index.isValid())
        return {};
    if (role == PostIdRole)
        return e->postId;
    if (role == PercentRole)
        return _live.value(e->postId).percent;
    if (role == Qt::ToolTipRole && index.column() == PostColumn)
        return e->options.job.nzbFilePath;
    if (role == Qt::ToolTipRole && e->blocked.isBlocked()
        && (index.column() == StateColumn || index.column() == ProgressColumn)) {
        const QString detail = blockDetail(e->blocked);
        return detail.isEmpty() ? blockText(e->blocked)
                                : blockText(e->blocked) + QLatin1Char('\n') + detail;
    }
    // Whole, however narrow its column leaves it (review 171.3).
    if (role == Qt::ToolTipRole && index.column() == ProgressColumn)
        return data(index, Qt::DisplayRole);
    if (role == Qt::AccessibleTextRole)
        return tr("Position %1: %2, %3, %4, %5")
            .arg(index.row() + 1)
            .arg(e->name, originText(*e), stateText(*e), sizeText(e->sourceBytes));
    if (role != Qt::DisplayRole)
        return {};
    switch (index.column()) {
    case RankColumn: return index.row() + 1;
    case PostColumn: return e->name;
    case OriginColumn: return originText(*e);
    case StateColumn: return stateText(*e);
    case ProgressColumn: return detailText(*e);
    case SizeColumn: return sizeText(e->sourceBytes);
    case AddedColumn: {
        const QDateTime local = e->enqueuedAt.toLocalTime();
        return local.date() == QDate::currentDate()
            ? QLocale().toString(local.time(), QLocale::ShortFormat)
            : QLocale().toString(local, QLocale::ShortFormat);
    }
    default: return {};
    }
}

QVariant QueueTableModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole)
        return {};
    switch (section) {
    case RankColumn: return QStringLiteral("#");
    case PostColumn: return tr("Post");
    case OriginColumn: return tr("Origin");
    case StateColumn: return tr("State");
    case ProgressColumn: return tr("Progress");
    case SizeColumn: return tr("Size");
    case AddedColumn: return tr("Added");
    default: return {};
    }
}

Qt::ItemFlags QueueTableModel::flags(const QModelIndex &index) const
{
    // Between rows: rows moved, or files dropped; canDropMimeData() tells
    // which may be (review 139.3).
    if (!index.isValid())
        return (_reorderEnabled || _fileDropsEnabled) ? Qt::ItemIsDropEnabled : Qt::NoItemFlags;
    Qt::ItemFlags f = Qt::ItemIsEnabled | Qt::ItemIsSelectable;
    const QueueEntry *e = entryAt(index.row());
    if (_reorderEnabled && e && _queue->capabilityOf(Action::Move, e->postId).allowed)
        f |= Qt::ItemIsDragEnabled;
    return f;
}

// --- drag and drop ----------------------------------------------------------------------------

Qt::DropActions QueueTableModel::supportedDropActions() const
{
    return Qt::MoveAction | Qt::CopyAction;
}

QStringList QueueTableModel::mimeTypes() const
{
    return { kIdsMime, QStringLiteral("text/uri-list") };
}

QMimeData *QueueTableModel::mimeData(const QModelIndexList &indexes) const
{
    QSet<int> rows;
    for (const QModelIndex &idx : indexes)
        rows.insert(idx.row());
    QList<int> sorted(rows.cbegin(), rows.cend());
    std::sort(sorted.begin(), sorted.end());
    QStringList ids;
    for (int row : sorted)
        ids << QString::number(postIdAt(row));
    // Each drag carries the queue as it was shown when it began: checked at
    // its own drop, whatever other drag came meanwhile (review 101.4).
    auto *mime = new RowsMimeData(_view);
    mime->setData(kIdsMime, ids.join(QLatin1Char(',')).toLatin1());
    return mime;
}

bool QueueTableModel::canDropMimeData(const QMimeData *data,
                                      Qt::DropAction action,
                                      int row,
                                      int column,
                                      const QModelIndex &parent) const
{
    Q_UNUSED(column)
    if (data->hasFormat(kIdsMime)) {
        if (!_reorderEnabled || action != Qt::MoveAction)
            return false;
        // Where Qt drops them, by the rule their move goes by: refused, the
        // forbidden cursor, while hovering as when dropped (lot C7b.6c).
        const auto *rows = dynamic_cast<const RowsMimeData *>(data);
        return !rows || !_dropCheck
            || _dropCheck(draggedIds(data), dropRow(row, parent), rows->seen);
    }
    // Files are read, never taken: a move would let their source delete them
    // once dropped, whatever ngPost does with them (review 90.1).
    return _fileDropsEnabled && data->hasUrls() && action == Qt::CopyAction;
}

//! The row rows dropped at (@p row, @p parent) go to: below the rows, the end.
int QueueTableModel::dropRow(int row, const QModelIndex &parent) const
{
    return row >= 0 ? row : parent.isValid() ? parent.row() : rowCount();
}

QList<qint64> QueueTableModel::draggedIds(const QMimeData *data)
{
    QList<qint64> ids;
    if (!data || !data->hasFormat(kIdsMime))
        return ids;
    for (const QByteArray &part : data->data(kIdsMime).split(','))
        ids << part.toLongLong();
    return ids;
}

bool QueueTableModel::dropMimeData(const QMimeData *data,
                                   Qt::DropAction action,
                                   int row,
                                   int column,
                                   const QModelIndex &parent)
{
    if (!canDropMimeData(data, action, row, column, parent))
        return false;
    if (data->hasFormat(kIdsMime)) {
        const QList<qint64> ids = draggedIds(data);
        const auto *rows = dynamic_cast<const RowsMimeData *>(data);
        if (!rows)
            return false; // rows of no drag of this view: never moved as it is now
        emit moveRequested(ids, dropRow(row, parent), rows->seen);
        return false; // the queue reorders itself; the view must not remove rows
    }
    QStringList paths;
    for (const QUrl &url : data->urls())
        if (url.isLocalFile())
            paths << url.toLocalFile();
    if (!paths.isEmpty())
        emit filesDropped(paths);
    return !paths.isEmpty();
}
