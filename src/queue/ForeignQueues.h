// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The lists of the other ngPost instances sharing a history database, as a
// read-only view shows them (plan_queue.md §4.3, lot C7b.4). Display columns
// only: never a post's options, archives or secrets, which stay for the
// reconstruction of a queue its own instance runs.
//
//========================================================================

#ifndef QUEUE_FOREIGNQUEUES_H
#define QUEUE_FOREIGNQUEUES_H

#include "QueueTypes.h"

#include <QDateTime>
#include <QList>
#include <QString>

namespace queue
{

//! A post of another instance's list, as its history records it.
struct ForeignRow
{
    qint64 postId = 0;
    int rank = 0;   //!< 1-based, in its own list
    QString name;   //!< posts.nzb_name
    QString stage;  //!< as recorded: queued, preparing, prepared, posting...
    QString origin; //!< quick, auto, cli, resume, drop
    bool held = false;
    bool blocked = false;
    BlockReason block; //!< why, as recorded
    qint64 sourceBytes = 0;
    QDateTime enqueuedAt; //!< UTC
};

//! One list of another instance: its queue, or a lot it set aside.
struct ForeignQueue
{
    //! Whether the instance holding it still runs, as its lock file tells
    //! (OwnerLock::peek(), never taking it).
    enum class Owner {
        Alive,   //!< its process is still there
        Ended,   //!< no lock file, or its process is gone: the next start takes it up
        Unknown, //!< its lock file cannot be told, or several owners share the list
        Nobody   //!< no owner recorded: no instance runs it, none takes it up
    };
    QString queueId;
    bool deferred = false; //!< a lot that instance did not restore
    Owner owner = Owner::Unknown;
    QString ownerId; //!< of all its posts; empty when nobody's or several
    QList<ForeignRow> rows;
};

//! Every list of a history, and the file it is in (empty: there is none).
struct QueueListing
{
    QString database;
    QList<ForeignQueue> lists;
};

} // namespace queue

#endif // QUEUE_FOREIGNQUEUES_H
