// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Who owns what in a shared history database (plan_queue.md invariant 7,
// §5.2). Every process holds a lock file <POST_DB>.owner-<id>.lock for as
// long as it may write; another process is proven gone only when its lock
// can actually be taken. A missing answer is "unknown", never "dead".
//
//========================================================================

#ifndef QUEUE_OWNERLOCK_H
#define QUEUE_OWNERLOCK_H

#include <QString>
#include <QStringList>

#include <memory>

class QLockFile;

namespace queue
{

class OwnerLock
{
public:
    enum class Vitality {
        Alive,
        Dead,
        Unknown
    };

    //! Locks under @p lockSpace: the database file as SQLite opened it
    //! (PostHistoryStore::dbPath() once initialized), taken as it is, never
    //! resolved again, so that every instance meets the same lock files.
    explicit OwnerLock(const QString &lockSpace);
    ~OwnerLock();

    //! Draws a new owner id and takes its lock; false leaves no owner.
    bool acquire(QString *error = nullptr);
    QString ownerId() const { return _ownerId; }
    bool isHeld() const;

    //! How many names the file at @p path has (hard links); 1 when it cannot
    //! be told. A history database with several is never opened (lot C6.2).
    static qint64 hardLinks(const QString &path);
    //! Lock files of every owner registered next to the database.
    static QStringList ownersOnDisk(const QString &lockSpace);
    //! Tries to take another owner's lock. Dead: @p guard keeps it held, so the
    //! owner cannot come back until the caller has committed its claim.
    static Vitality probe(const QString &lockSpace,
                          const QString &ownerId,
                          std::unique_ptr<QLockFile> *guard = nullptr);
    //! What another owner's lock file tells, without ever taking it, for a
    //! view (lot C7b.4, review 134.1): no file, nobody holds it (Dead); a file
    //! written on this machine by a process still there (Alive) or gone
    //! (Dead); anything else, unreadable, empty or from another machine,
    //! Unknown. Claims never rely on it: they probe().
    static Vitality peek(const QString &lockSpace, const QString &ownerId);
    //! An owner id read from the database is used in a file name only when it
    //! has the exact shape this class generates.
    static bool isValidOwnerId(const QString &ownerId);
    static QString lockPath(const QString &lockSpace, const QString &ownerId);

private:
    QString _dbPath;
    QString _ownerId;
    std::unique_ptr<QLockFile> _lock;
};

} // namespace queue

#endif // QUEUE_OWNERLOCK_H
