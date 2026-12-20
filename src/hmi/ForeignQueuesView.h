// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The lists of the other ngPost instances sharing the history database, in
// the queue tab (plan_queue.md §4.3, lot C7b.4): a snapshot read on request,
// shown read only. Nothing in it is a command: no row is moved, opened or
// acted upon from here, and no list is ever claimed.
//
//========================================================================

#ifndef HMI_FOREIGNQUEUESVIEW_H
#define HMI_FOREIGNQUEUESVIEW_H

#include "queue/ForeignQueues.h"

#include <QDateTime>
#include <QFrame>

class QLabel;
class QPushButton;
class QTreeWidget;

class ForeignQueuesView : public QFrame
{
    Q_OBJECT

public:
    explicit ForeignQueuesView(QWidget *parent = nullptr);

    //! A read answered: its lists, as read at @p readAt.
    void showRead(const QList<queue::ForeignQueue> &queues, const QDateTime &readAt);
    //! A read failed at @p failedAt: the lists last read stay, said to be old.
    void showFailure(const QString &error, const QDateTime &failedAt);
    //! Posts of the lists shown.
    int postCount() const;

signals:
    void refreshRequested();

protected:
    void changeEvent(QEvent *event) override;

private:
    //! The words no read sets, again in the language of the moment.
    void applyTexts();
    void render();
    void updateText();
    static QString sectionText(const queue::ForeignQueue &list);
    static QString when(const QDateTime &at);

    QLabel *_text = nullptr;
    QPushButton *_refresh = nullptr;
    QTreeWidget *_tree = nullptr;
    QList<queue::ForeignQueue> _queues;
    QDateTime _readAt; //!< of the lists shown; invalid before any answer
    QString _failure;  //!< why the last read failed, if it did
    QDateTime _failedAt;
};

#endif // HMI_FOREIGNQUEUESVIEW_H
