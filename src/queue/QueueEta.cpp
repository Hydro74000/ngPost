// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "queue/QueueEta.h"

#include <QFileInfo>

#include <algorithm>

namespace queue
{

namespace
{
qint64 secondsOf(qint64 ms)
{
    return (std::max<qint64>(0, ms) + 999) / 1000;
}

//! Held, blocked or another list's: never counted (plan §4.2).
bool counted(const QueueEntry &entry)
{
    return entry.domain == Domain::Session && !entry.held && !entry.blocked.isBlocked();
}
} // namespace

QString QueueEta::text(Seconds seconds)
{
    if (!seconds)
        return QStringLiteral("--:--:--");
    const qint64 s = std::max<qint64>(0, *seconds);
    if (s >= qint64{ 100 } * 3600)
        return QStringLiteral("100:00:00");
    return QStringLiteral("%1:%2:%3")
        .arg(s / 3600, 2, 10, QLatin1Char('0'))
        .arg(s / 60 % 60, 2, 10, QLatin1Char('0'))
        .arg(s % 60, 2, 10, QLatin1Char('0'));
}

void QueueEta::transferProgress(qint64 postId,
                                const QString &runId,
                                qint64 bytesPerSecond,
                                qint64 remainingBytes,
                                qint64 nowMs)
{
    Q_UNUSED(nowMs)
    Live &l = _live[postId];
    if (!l.transfer || l.runId != runId)
        l = Live{};
    l.runId = runId;
    l.transfer = true;
    l.bytesPerSecond = bytesPerSecond;
    l.remainingBytes = remainingBytes;
    if (bytesPerSecond > 0)
        _sessionRate = bytesPerSecond; // the next transfers' too
}

void QueueEta::transferStopped(qint64 postId, const QString &runId)
{
    Live &l = _live[postId];
    if (!l.transfer || l.runId != runId) {
        l = Live{};
        l.runId = runId;
        l.transfer = true;
    }
    l.stopped = true;
}

bool QueueEta::sendingStopped(const QueueEntry &entry) const
{
    const auto it = _live.constFind(entry.postId);
    return it != _live.constEnd() && it->transfer && it->stopped && it->runId == entry.runId;
}

void QueueEta::stepProgress(qint64 postId,
                            const QString &runId,
                            const QString &setId,
                            PrepStep step,
                            int percent,
                            qint64 nowMs)
{
    Live &l = _live[postId];
    if (l.transfer || l.runId != runId || l.setId != setId || l.step != step || l.stepStartMs < 0) {
        l = Live{};
        l.runId = runId;
        l.setId = setId;
        l.step = step;
        l.stepStartMs = nowMs;
    }
    // Guessed again on a new percentage only: one the tool repeats would make
    // the guess grow with the time spent on it (review 189.1). Not on a first
    // one with no time spent: it would say the step is over (review 190.5).
    if (percent >= 1 && percent != l.percent && nowMs > l.stepStartMs)
        l.stepEndMs = nowMs + (nowMs - l.stepStartMs) * (100 - std::min(percent, 100)) / percent;
    if (percent >= 0)
        l.percent = percent;
}

void QueueEta::stepFinished(const QueueEntry &entry,
                            const QString &runId,
                            const QString &setId,
                            PrepStep step,
                            bool ok,
                            qint64 nowMs)
{
    // Another set's or step's end says nothing of this measure (review 190.4).
    const auto it = _live.find(entry.postId);
    if (it == _live.end() || it->transfer || it->runId != runId || it->setId != setId
        || it->step != step || it->stepStartMs < 0)
        return;
    const qint64 ms = nowMs - it->stepStartMs;
    // A step that went well, of the run and set the entry has: what it says
    // of its tool holds (review 189.2); under a second, mostly noise.
    if (ok && ms >= 1000 && entry.runId == runId && entry.artifacts.id == setId
        && entry.sourceBytes > 0) {
        if (step == PrepStep::Compress) {
            Rate &r = _rates[compressKey(entry)];
            r.units += static_cast<double>(entry.sourceBytes);
            r.seconds += ms / 1000.0;
        } else if (step == PrepStep::Par2) {
            Rate &r = _rates[par2Key(entry)];
            r.units += static_cast<double>(entry.sourceBytes) * par2Percent(entry);
            r.seconds += ms / 1000.0;
        }
    }
    if (!ok) {
        _live.erase(it); // retried or blocked: nothing known of what follows
        return;
    }
    // Waiting for the next step, a paused queue too: only the steps left are
    // counted, never the one that went well (review 190.3).
    it->step = step == PrepStep::Compress ? PrepStep::Par2 : PrepStep::Collect;
    it->stepPending = true;
    it->stepStartMs = -1; // the next step says so itself
    it->stepEndMs = -1;
    it->percent = -1;
}

QString QueueEta::compressKey(const QueueEntry &entry)
{
    return QStringLiteral("compress:")
        + QFileInfo(entry.options.job.rarPath).completeBaseName().toLower();
}

QString QueueEta::par2Key(const QueueEntry &entry)
{
    return QStringLiteral("par2:")
        + QFileInfo(entry.options.job.par2Path).completeBaseName().toLower();
}

double QueueEta::par2Percent(const QueueEntry &entry)
{
    return std::max(1.0, static_cast<double>(entry.options.job.par2Pct));
}

double QueueEta::rate(const QString &key, double guess) const
{
    const Rate r = _rates.value(key);
    return r.seconds > 0 && r.units > 0 ? r.units / r.seconds : guess;
}

qint64 QueueEta::preparationMs(const QueueEntry &entry, PrepStep from) const
{
    const auto bytes = static_cast<double>(entry.sourceBytes);
    double seconds = 0;
    if (entry.options.job.doCompress && from == PrepStep::Compress)
        seconds += bytes / rate(compressKey(entry), kCompressBytesPerSecond);
    if (entry.options.job.doPar2 && from != PrepStep::Collect)
        seconds += bytes * par2Percent(entry) / rate(par2Key(entry), kPar2BytesPercentPerSecond);
    return static_cast<qint64>(seconds * 1000);
}

QueueEta::Seconds QueueEta::entryLeft(const QueueEntry &entry, qint64 nowMs) const
{
    const auto it = _live.constFind(entry.postId);
    if (it == _live.constEnd() || it->runId != entry.runId)
        return {};
    if (entry.lifecycle == Lifecycle::Posting) {
        if (!it->transfer || it->stopped || it->bytesPerSecond <= 0 || it->remainingBytes < 0)
            return {}; // starting, nothing measured yet; or sending no more
        return secondsOf(it->remainingBytes * 1000 / it->bytesPerSecond);
    }
    if (entry.lifecycle != Lifecycle::Preparing || it->transfer || it->setId != entry.artifacts.id
        || it->stepEndMs < 0)
        return {}; // no percentage from its tool yet
    // The step under way by its tool, those after it by the session's rates.
    const qint64 after = it->step == PrepStep::Compress ? preparationMs(entry, PrepStep::Par2) : 0;
    return secondsOf(std::max<qint64>(0, it->stepEndMs - nowMs) + after);
}

qint64 QueueEta::preparingLeftMs(const QueueEntry &entry, qint64 nowMs) const
{
    if (const Seconds left = entryLeft(entry, nowMs))
        return *left * 1000;
    const auto it = _live.constFind(entry.postId);
    const bool known = it != _live.constEnd() && !it->transfer && it->runId == entry.runId
        && it->setId == entry.artifacts.id && (it->stepStartMs >= 0 || it->stepPending);
    return preparationMs(entry, known ? it->step : PrepStep::Compress);
}

std::optional<qint64> QueueEta::transferMs(const QueueEntry &entry) const
{
    if (_sessionRate <= 0)
        return std::nullopt;
    // Prepared, or a resume: its set as it is, plus the originals a PAR2 alone
    // posts, which are not part of it (lot C5.8, review 190.2); raw, its
    // sources and their PAR2.
    const bool set = (entry.lifecycle == Lifecycle::Prepared || entry.transferManifestEngaged)
        && entry.artifacts.bytes > 0;
    const auto sources = static_cast<double>(entry.sourceBytes);
    double bytes = sources * (1.0 + (entry.options.job.doPar2 ? par2Percent(entry) / 100.0 : 0.0));
    if (set)
        bytes = static_cast<double>(entry.artifacts.bytes)
            + (entry.options.job.doCompress ? 0.0 : sources);
    return static_cast<qint64>(bytes * 1000 / static_cast<double>(_sessionRate));
}

QueueEta::Total QueueEta::queueLeft(const QList<QueueEntry> &session, qint64 nowMs) const
{
    Total total;
    qint64 preparedBy = nowMs; // the preparation slot, free from then on
    qint64 sentBy = nowMs;     // the transfer slot
    QHash<qint64, qint64> preparing;
    for (const QueueEntry &e : session) { // what runs now
        if (!counted(e))
            continue;
        if (e.lifecycle == Lifecycle::Posting) {
            total.work = true;
            if (sendingStopped(e))
                continue; // nothing left to send: its result is written next
            const Seconds left = entryLeft(e, nowMs);
            if (!left)
                return total; // its transfer not measured yet: unknown
            sentBy = std::max(sentBy, nowMs + *left * 1000);
        } else if (e.lifecycle == Lifecycle::Preparing) {
            const qint64 end = nowMs + preparingLeftMs(e, nowMs);
            preparing.insert(e.postId, end);
            preparedBy = std::max(preparedBy, end);
        }
    }
    // Then in the queue's order: each transfer once its preparation ended
    // and the one before it was sent, the longer of both paths (review 189).
    for (const QueueEntry &e : session) {
        if (!counted(e) || e.lifecycle == Lifecycle::Posting)
            continue;
        total.work = true;
        const bool waits = e.lifecycle == Lifecycle::Queued || e.lifecycle == Lifecycle::Prepared
            || e.lifecycle == Lifecycle::Preparing;
        if (!waits)
            continue; // being stopped or finalized: next to nothing left
        qint64 ready = nowMs;
        if (e.lifecycle == Lifecycle::Preparing) {
            ready = preparing.value(e.postId, nowMs);
        } else if (e.lifecycle == Lifecycle::Queued && e.needsPreparation()) {
            preparedBy += preparationMs(e, PrepStep::Compress);
            ready = preparedBy;
        }
        const std::optional<qint64> send = transferMs(e);
        if (!send)
            return total; // no transfer measured in the session yet
        sentBy = std::max(sentBy, ready) + *send;
    }
    if (total.work)
        total.seconds = secondsOf(sentBy - nowMs);
    return total;
}

} // namespace queue
