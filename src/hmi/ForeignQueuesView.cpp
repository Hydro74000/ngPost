// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "ForeignQueuesView.h"

#include "QueueTableModel.h"
#include "UiTheme.h"
#include "queue/QueueEntry.h"

#include <QEvent>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLocale>
#include <QPushButton>
#include <QTreeWidget>
#include <QVBoxLayout>

using queue::ForeignQueue;
using queue::ForeignRow;

ForeignQueuesView::ForeignQueuesView(QWidget *parent)
    : QFrame(parent)
{
    setObjectName(QStringLiteral("queueForeignView"));
    auto *box = new QVBoxLayout(this);
    box->setContentsMargins(0, 0, 0, 0);
    box->setSpacing(12);
    auto *bar = new QFrame(this);
    bar->setObjectName(QStringLiteral("queueForeignBar"));
    uitheme::setLook(bar, "note");
    auto *row = new QHBoxLayout(bar);
    row->setContentsMargins(12, 8, 12, 8);
    _text = new QLabel(bar);
    _text->setObjectName(QStringLiteral("queueForeignText"));
    _text->setWordWrap(true);
    row->addWidget(_text, 1);
    _refresh = new QPushButton(bar);
    _refresh->setObjectName(QStringLiteral("queueForeignRefresh"));
    row->addWidget(_refresh);
    connect(_refresh, &QPushButton::clicked, this, &ForeignQueuesView::refreshRequested);
    box->addWidget(bar);
    // Read only: nothing to select, drag, edit or open (lot C7b.4).
    _tree = new QTreeWidget(this);
    _tree->setObjectName(QStringLiteral("queueForeignTree"));
    _tree->setSelectionMode(QAbstractItemView::NoSelection);
    _tree->setEditTriggers(QAbstractItemView::NoEditTriggers);
    _tree->setDragEnabled(false);
    _tree->setAcceptDrops(false);
    _tree->setContextMenuPolicy(Qt::NoContextMenu);
    _tree->setUniformRowHeights(true);
    applyTexts(); // creates the header sections before configuring them
    _tree->header()->setSectionResizeMode(1, QHeaderView::Stretch);
    _tree->header()->setStretchLastSection(false);
    box->addWidget(_tree, 1);
    updateText();
}

void ForeignQueuesView::applyTexts()
{
    _refresh->setText(tr("Refresh"));
    _tree->setHeaderLabels(
        { tr("#"), tr("Post"), tr("State"), tr("Origin"), tr("Size"), tr("Added") });
}

void ForeignQueuesView::changeEvent(QEvent *event)
{
    QFrame::changeEvent(event);
    if (event->type() == QEvent::LanguageChange && _refresh) {
        applyTexts();
        render(); // its rows and its text, named anew
        updateText();
    }
}

void ForeignQueuesView::showRead(const QList<ForeignQueue> &queues, const QDateTime &readAt)
{
    _queues = queues;
    _readAt = readAt;
    _failure.clear();
    render();
    updateText();
}

void ForeignQueuesView::showFailure(const QString &error, const QDateTime &failedAt)
{
    // What was read before stays, as it was then: said old, never emptied.
    _failure = error.isEmpty() ? tr("the history could not be read") : error;
    _failedAt = failedAt;
    updateText();
}

int ForeignQueuesView::postCount() const
{
    int posts = 0;
    for (const ForeignQueue &list : _queues)
        posts += static_cast<int>(list.rows.size());
    return posts;
}

void ForeignQueuesView::render()
{
    _tree->clear();
    for (const ForeignQueue &list : std::as_const(_queues)) {
        auto *section = new QTreeWidgetItem(_tree);
        section->setText(0, sectionText(list));
        section->setFirstColumnSpanned(true);
        section->setData(0, Qt::UserRole, list.queueId);
        QFont bold = section->font(0);
        bold.setBold(true);
        section->setFont(0, bold);
        for (const ForeignRow &row : list.rows) {
            // Its state and origin named as this session's own rows are.
            queue::QueueEntry shown;
            queue::parseLifecycle(row.stage, shown.lifecycle);
            queue::parseOrigin(row.origin, shown.origin);
            shown.held = row.held;
            if (row.blocked)
                shown.blocked.code = QStringLiteral("blocked");
            auto *item = new QTreeWidgetItem(section);
            item->setText(0, QString::number(row.rank));
            item->setText(1, row.name);
            item->setText(2, QueueTableModel::stateText(shown));
            item->setText(3, QueueTableModel::originText(shown));
            item->setText(4, QueueTableModel::sizeText(row.sourceBytes));
            item->setText(5, when(row.enqueuedAt));
            item->setData(0, Qt::UserRole, row.postId);
        }
        section->setExpanded(true);
    }
}

void ForeignQueuesView::updateText()
{
    if (!_readAt.isValid()) {
        _text->setText(_failure.isEmpty()
                           ? tr("Reading the queues of the other ngPost instances…")
                           : tr("The queues of the other ngPost instances could not be read "
                                "(%1): %2")
                                 .arg(when(_failedAt), _failure));
        return;
    }
    QString text = _queues.isEmpty()
        ? tr("No other ngPost instance sharing this history has a queue (read at %1).")
              .arg(when(_readAt))
        : tr("Queues of the other ngPost instances sharing this history, read at %1: shown "
             "only, they run there.")
              .arg(when(_readAt));
    if (!_failure.isEmpty())
        text += QLatin1Char(' ')
            + tr("Reading them again failed (%1): %2. Shown as they were then.")
                  .arg(when(_failedAt), _failure);
    _text->setText(text);
}

QString ForeignQueuesView::sectionText(const ForeignQueue &list)
{
    const QString id = list.queueId.left(8);
    QString who;
    switch (list.owner) {
    case ForeignQueue::Owner::Alive: who = tr("Instance %1, running").arg(id); break;
    case ForeignQueue::Owner::Ended:
        who = tr("Instance %1, ended: the next start of ngPost takes it up").arg(id);
        break;
    case ForeignQueue::Owner::Unknown:
        who = tr("Instance %1, whether it still runs is unknown").arg(id);
        break;
    case ForeignQueue::Owner::Nobody: who = tr("Queue %1, held by no instance").arg(id); break;
    }
    if (list.deferred)
        who = tr("%1 (posts it did not restore)").arg(who);
    QDateTime since;
    for (const ForeignRow &row : list.rows)
        if (row.enqueuedAt.isValid() && (!since.isValid() || row.enqueuedAt < since))
            since = row.enqueuedAt;
    return tr("%1 · %2 posts since %3")
        .arg(who)
        .arg(static_cast<int>(list.rows.size()))
        .arg(when(since));
}

QString ForeignQueuesView::when(const QDateTime &at)
{
    // In local time, as the Added column of the queue says it.
    const QDateTime local = at.toLocalTime();
    return local.date() == QDate::currentDate()
        ? QLocale().toString(local.time(), QLocale::ShortFormat)
        : QLocale().toString(local, QLocale::ShortFormat);
}
