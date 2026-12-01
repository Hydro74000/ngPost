// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The temporary space a preparation needs, and whether it is there
// (plan_queue.md §3.4, lot C6.7, arbitrage 58).
//
//   - estimate(): what a preparation of an entry writes, from the size of its
//     sources (the higher of the one recorded at its admission and the one
//     measured now: a source that grows takes the higher), its archives and
//     its PAR2 percentage, plus a fixed margin per file; every sum saturates.
//     Sources neither measured nor recorded give an unknown estimate: nothing
//     is started on it.
//   - occupied(): the bytes every set not discarded holds, of any session,
//     on a storage. Said, never taken off the free space: that space already
//     reflects them.
//   - upcoming(): what preparations of this session still under way are yet
//     to write there: their estimate less what they wrote. Taken off.
//   - fits(): free space of the storage, less what is upcoming there, against
//     the estimate plus the margin kept free (QUEUE_TMP_MARGIN). A free space
//     that cannot be told fits nothing.
//
// Roots on one file system (aliases, links: the roots are canonical) are one
// storage. Pure: the storage of a root and its free space are given.
//
//========================================================================

#ifndef QUEUE_QUEUERESOURCEGUARD_H
#define QUEUE_QUEUERESOURCEGUARD_H

#include <QByteArray>
#include <QList>
#include <QString>
#include <QtGlobal>

#include <functional>

namespace queue
{

struct QueueEntry;

//! A set a preparation wrote, or is writing, and that is kept on disk.
struct HeldSet
{
    QString setId;
    qint64 postId = 0;
    QString root;
    qint64 bytes = 0;       //!< written so far (being prepared), or verified
    bool preparing = false; //!< a preparation of this session still writes it
    qint64 expected = -1;   //!< what that preparation writes in all, -1 unknown
};

class QueueResourceGuard
{
public:
    //! Key of the file system holding @p root (its device and its mount).
    using StorageOf = std::function<QString(const QString &root)>;
    //! Free bytes there, as a new file could take them; -1 cannot be told.
    using FreeBytes = std::function<qint64(const QString &root)>;

    //! Bytes per file a tool writes beside its data (archive headers, PAR2
    //! packets): kept apart from the margin, which is free space to keep.
    static constexpr qint64 kPerFileOverhead = qint64(64) * 1024;

    QueueResourceGuard(StorageOf storageOf, FreeBytes freeBytes, qint64 marginBytes);

    //! What a preparation of @p entry writes; @p measuredSourceBytes, when
    //! known (>= 0), its sources measured now. -1 when it cannot be told.
    static qint64 estimate(const QueueEntry &entry, qint64 measuredSourceBytes = -1);
    //! @p a + @p b, never beyond the largest qint64 (both >= 0).
    static qint64 saturatedAdd(qint64 a, qint64 b);
    //! @p bytes * @p percent / 100, saturated (both >= 0).
    static qint64 saturatedPercent(qint64 bytes, qint64 percent);

    //! One cgroup v2 level: its memory.max ("max" when uncapped) and its
    //! memory.current, as the files hold them.
    struct CgroupMemory
    {
        QByteArray max;
        QByteArray current;
    };
    //! What a file system in memory (tmpfs) may still take, the memory being
    //! RAM no process has any more (review 66b.4): MemAvailable of
    //! /proc/meminfo, no more than what each capped cgroup level leaves; -1
    //! when that cannot be told.
    static qint64 memoryLeft(const QByteArray &meminfo, const QList<CgroupMemory> &cgroupLevels);

    void setHeldSets(QList<HeldSet> sets) { _held = std::move(sets); }
    const QList<HeldSet> &heldSets() const { return _held; }

    QString storageOf(const QString &root) const;
    qint64 occupied(const QString &root) const;
    qint64 upcoming(const QString &root) const;

    struct Fit
    {
        bool fits = false;
        qint64 required = -1; //!< the estimate, the margin added
        qint64 free = -1;     //!< free space of the storage, -1 unknown
        qint64 upcoming = 0;  //!< taken off it for preparations under way
        QString storage;
    };
    //! Whether a preparation estimated at @p estimate fits under @p root.
    Fit fits(qint64 estimate, const QString &root) const;

private:
    StorageOf _storageOf;
    FreeBytes _freeBytes;
    qint64 _margin;
    QList<HeldSet> _held;
};

} // namespace queue

#endif // QUEUE_QUEUERESOURCEGUARD_H
