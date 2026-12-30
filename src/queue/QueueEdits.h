// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// What the command line changes in the queues other ngPost left in a history
// (plan_queue.md §7, lot C8c): posts removed, or one moved within its list.
//
//========================================================================

#ifndef QUEUE_QUEUEEDITS_H
#define QUEUE_QUEUEEDITS_H

#include <QList>
#include <QString>

namespace queue
{

struct QueueEdit
{
    bool move = false; //!< the one post of ids goes to position; else ids go
    bool all = false;  //!< to remove: every post of every queue left behind
    QList<qint64> ids;
    int position = 0; //!< from 1, in the post's own list
};

struct QueueEditReport
{
    //! Why nothing at all was changed.
    enum class Refusal {
        None,
        UnknownPost, //!< post is in no queue
        NoSuchPlace, //!< its list only goes to listSize
        QueueLeft,   //!< its queue may not be changed: left says why
        History      //!< error: the history could not be read or written
    };
    //! Why a queue is left as it is.
    enum class Reason {
        Alive,   //!< its ngPost runs
        Unknown, //!< whether it runs cannot be told
        Newer    //!< a newer ngPost left it
    };
    struct Left
    {
        QString queueId;
        Reason reason = Reason::Unknown;
    };

    Refusal refusal = Refusal::None;
    QString error;
    qint64 post = 0;
    int listSize = 0;
    QList<Left> left;

    int from = 0; //!< where the moved post was; its new place: already there
    QList<qint64> removed;
    QList<qint64> resumable;  //!< of them, those the history can resume
    QList<qint64> recovering; //!< files to put back or clean, by the next start
    QList<qint64> withoutNzb; //!< posted, their NZB maybe never written
};

//! Every queue left behind that could be taken over, taken at once (lot C8d).
struct LeftQueuesTaken
{
    int queues = 0;
    int abandonedIntents = 0; //!< "Post now" requests they held, never replayed
    QList<qint64> posts;      //!< in the order they are sent
    QList<QueueEditReport::Left> left;
};

} // namespace queue

#endif // QUEUE_QUEUEEDITS_H
