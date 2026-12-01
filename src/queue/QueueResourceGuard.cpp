// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "queue/QueueResourceGuard.h"

#include "queue/QueueEntry.h"

#include <limits>

namespace queue
{

namespace
{
constexpr qint64 kMax = std::numeric_limits<qint64>::max();
} // namespace

QueueResourceGuard::QueueResourceGuard(StorageOf storageOf, FreeBytes freeBytes, qint64 marginBytes)
    : _storageOf(std::move(storageOf))
    , _freeBytes(std::move(freeBytes))
    , _margin(marginBytes < 0 ? 0 : marginBytes)
{
}

qint64 QueueResourceGuard::saturatedAdd(qint64 a, qint64 b)
{
    if (a < 0 || b < 0)
        return -1;
    return a > kMax - b ? kMax : a + b;
}

qint64 QueueResourceGuard::saturatedPercent(qint64 bytes, qint64 percent)
{
    if (bytes < 0 || percent < 0)
        return -1;
    // bytes * percent / 100, split so that no product overflows on its way:
    // (100 w + r) p / 100 = w p + r (p / 100) + r (p % 100) / 100, r < 100.
    const qint64 whole = bytes / 100;
    const qint64 rest = bytes % 100;
    if (percent != 0 && whole > kMax / percent)
        return kMax;
    return saturatedAdd(saturatedAdd(whole * percent, rest * (percent / 100)),
                        rest * (percent % 100) / 100);
}

qint64 QueueResourceGuard::memoryLeft(const QByteArray &meminfo,
                                      const QList<CgroupMemory> &cgroupLevels)
{
    qint64 left = -1;
    for (const QByteArray &line : meminfo.split('\n')) {
        if (!line.startsWith("MemAvailable:"))
            continue;
        const QList<QByteArray> fields = line.simplified().split(' ');
        bool ok = false;
        const qint64 kib = fields.size() >= 2 ? fields.at(1).toLongLong(&ok) : -1;
        if (ok && kib >= 0)
            left = kib > kMax / 1024 ? kMax : kib * 1024;
        break;
    }
    if (left < 0)
        return -1;
    for (const CgroupMemory &level : cgroupLevels) {
        const QByteArray max = level.max.trimmed();
        if (max.isEmpty() || max == "max")
            continue; // uncapped
        bool maxOk = false, currentOk = false;
        const qint64 cap = max.toLongLong(&maxOk);
        const qint64 used = level.current.trimmed().toLongLong(&currentOk);
        if (!maxOk || !currentOk)
            return -1; // capped, but by how much is left cannot be told
        left = qMin(left, qMax<qint64>(0, cap - used));
    }
    return left;
}

qint64 QueueResourceGuard::estimate(const QueueEntry &entry, qint64 measuredSourceBytes)
{
    const bool compress = entry.options.job.doCompress;
    const bool par2 = entry.options.job.doPar2;
    if (!compress && !par2)
        return 0; // nothing written beside the sources
    // A source that grows since its admission takes the higher size. Neither
    // measured nor recorded, it cannot be told.
    if (measuredSourceBytes < 0 && entry.sourceBytes <= 0)
        return -1;
    const qint64 sources = qMax<qint64>(0, qMax(entry.sourceBytes, measuredSourceBytes));
    // Archives about the size of what they hold; PAR2 a percentage of what it
    // protects (the archives, or the sources themselves).
    qint64 total = compress ? sources : 0;
    if (par2)
        total = saturatedAdd(total,
                             saturatedPercent(sources,
                                              static_cast<qint64>(entry.options.job.par2Pct)));
    const qint64 files = qMax<qint64>(1, entry.options.sources.size());
    const qint64 overhead = files > kMax / kPerFileOverhead ? kMax : files * kPerFileOverhead;
    return saturatedAdd(total, overhead);
}

QString QueueResourceGuard::storageOf(const QString &root) const
{
    const QString key = _storageOf ? _storageOf(root) : QString();
    return key.isEmpty() ? root : key;
}

qint64 QueueResourceGuard::occupied(const QString &root) const
{
    const QString storage = storageOf(root);
    qint64 bytes = 0;
    for (const HeldSet &set : _held)
        if (storageOf(set.root) == storage)
            bytes = saturatedAdd(bytes, qMax<qint64>(0, set.bytes));
    return bytes;
}

qint64 QueueResourceGuard::upcoming(const QString &root) const
{
    const QString storage = storageOf(root);
    qint64 bytes = 0;
    for (const HeldSet &set : _held) {
        if (!set.preparing || storageOf(set.root) != storage)
            continue;
        // What it wrote is in the free space already; only what is to come
        // is taken off. An estimate unknown takes all there is.
        if (set.expected < 0)
            return kMax;
        bytes = saturatedAdd(bytes, qMax<qint64>(0, set.expected - qMax<qint64>(0, set.bytes)));
    }
    return bytes;
}

QueueResourceGuard::Fit QueueResourceGuard::fits(qint64 estimate, const QString &root) const
{
    Fit fit;
    fit.storage = storageOf(root);
    fit.required = estimate < 0 ? -1 : saturatedAdd(estimate, _margin);
    fit.free = _freeBytes ? _freeBytes(root) : -1;
    fit.upcoming = upcoming(root);
    // Nothing is started whose size, or whose room, cannot be told.
    if (fit.required < 0 || fit.free < 0)
        return fit;
    fit.fits = fit.upcoming < kMax && fit.free - fit.upcoming >= fit.required;
    return fit;
}

} // namespace queue
