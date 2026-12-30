// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The queue manager drawer: rows follow the queue, actions follow the
// capabilities of the selection, toolbar / keyboard / drag and drop all go
// through PostQueue with the view that was displayed (plan_queue.md §4).
//
//========================================================================

#include "QueueTestHelpers.h"
#include "hmi/QueueItemDelegate.h"
#include "hmi/QueuePanel.h"
#include "hmi/QueueTableModel.h"
#include "queue/FakeQueueExecutor.h"
#include "queue/InMemoryQueueStore.h"

#include <QAbstractItemModelTester>
#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QContextMenuEvent>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QElapsedTimer>
#include <QHelpEvent>
#include <QLabel>
#include <QLayout>
#include <QLineEdit>
#include <QCheckBox>
#include <QLocale>
#include <QComboBox>
#include <QToolButton>
#include <QUrl>
#include <QMenu>
#include <QMessageBox>
#include <QSortFilterProxyModel>
#include <QPainter>
#include <QTimer>
#include <QToolTip>
#include <QTreeWidget>
#include <QMimeData>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPushButton>
#include <QScopeGuard>
#include <QScrollBar>
#include <QHeaderView>
#include <QSettings>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QTableView>
#include <QTemporaryDir>
#include <QTranslator>
#include <QtTest>

#include <functional>
#include <memory>

using namespace queue;
using queuetest::makeOptions;
using queuetest::settle;

namespace
{

//! Two lists of other instances: a running one, an ended one.
QList<ForeignQueue> twoOtherInstances()
{
    ForeignQueue running;
    running.queueId = QStringLiteral("b1b2b3b4-running");
    running.owner = ForeignQueue::Owner::Alive;
    for (int i = 1; i <= 2; ++i) {
        ForeignRow row;
        row.postId = 100 + i;
        row.rank = i;
        row.name = QStringLiteral("theirs-%1").arg(i);
        row.stage = i == 1 ? QStringLiteral("posting") : QStringLiteral("queued");
        row.origin = QStringLiteral("auto");
        row.held = i == 2;
        row.sourceBytes = 1 << 20;
        row.enqueuedAt = QDateTime::currentDateTimeUtc().addSecs(-60 * i);
        running.rows << row;
    }
    ForeignQueue ended;
    ended.queueId = QStringLiteral("c1c2c3c4-ended");
    ended.owner = ForeignQueue::Owner::Ended;
    ForeignRow left;
    left.postId = 200;
    left.rank = 1;
    left.name = QStringLiteral("left-1");
    left.stage = QStringLiteral("queued");
    left.origin = QStringLiteral("cli");
    left.blocked = true;
    left.enqueuedAt = QDateTime::currentDateTimeUtc();
    ended.rows << left;
    return { running, ended };
}

//! Opens the table's context menu with @p event sent to @p receiver, runs
//! @p onMenu once the menu shows, then closes it. False when none opened.
bool withMenu(QWidget *receiver,
              QContextMenuEvent &event,
              const std::function<void(QMenu *)> &onMenu)
{
    bool seen = false;
    QTimer pick;
    QObject::connect(&pick, &QTimer::timeout, [&seen, &onMenu] {
        auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
        if (!menu || seen)
            return;
        seen = true;
        onMenu(menu);
        if (menu->isVisible())
            menu->close();
    });
    pick.start(5);
    QApplication::sendEvent(receiver, &event);
    pick.stop();
    return seen;
}

//! A context menu asked for at @p pos of @p widget, as Qt sends it.
QContextMenuEvent menuAt(QContextMenuEvent::Reason reason, const QWidget *widget, QPoint pos)
{
    return QContextMenuEvent(reason, pos, widget->mapToGlobal(pos));
}

QStringList textsOf(const QMenu *menu)
{
    QStringList texts;
    for (const QAction *action : menu->actions())
        if (!action->isSeparator())
            texts << action->text();
    return texts;
}

//! The GUI settings file of the panels under test: never the user's, and one
//! Windows keeps too (a QSettings() of no organization keeps nothing there).
QString guiIni()
{
    static const QTemporaryDir dir;
    return dir.path() + QStringLiteral("/ngPost_gui.ini");
}

//! Whether "post now" asks first, as its "Don't ask again" leaves it.
void askPostNow(bool asks)
{
    QSettings(guiIni(), QSettings::IniFormat)
        .setValue(QStringLiteral("Queue/confirmPostNow"), asks);
}

bool asksPostNow()
{
    return QSettings(guiIni(), QSettings::IniFormat)
        .value(QStringLiteral("Queue/confirmPostNow"), true)
        .toBool();
}

} // namespace

//! The URLs ngPost asks the desktop to open, caught instead.
class UrlCatcher : public QObject
{
    Q_OBJECT

public:
    QList<QUrl> urls;

public slots:
    void open(const QUrl &url) { urls << url; }
};

//! Counts the objects given to what it watches: a drag of rows starts with
//! the view's QDrag.
class ChildrenCounter : public QObject
{
public:
    int added = 0;

protected:
    bool eventFilter(QObject *, QEvent *event) override
    {
        if (event->type() == QEvent::ChildAdded)
            ++added;
        return false;
    }
};

//! The queue's rows without their rank column, for QAbstractItemModelTester.
class WithoutRank : public QSortFilterProxyModel
{
protected:
    bool filterAcceptsColumn(int column, const QModelIndex &) const override
    {
        return column != QueueTableModel::RankColumn;
    }
};

//! The region a widget was painted in: a row drawn again (lot C7b.7c).
class PaintWatcher : public QObject
{
public:
    explicit PaintWatcher(QWidget *widget) { widget->installEventFilter(this); }
    QRegion painted;

protected:
    bool eventFilter(QObject *, QEvent *event) override
    {
        if (event->type() == QEvent::Paint)
            painted += static_cast<QPaintEvent *>(event)->region();
        return false;
    }
};

class tst_QueuePanel : public QObject
{
    Q_OBJECT

private:
    struct Fixture
    {
        InMemoryQueueStore store;
        PostQueue queue{ &store, QStringLiteral("session") };
        FakeQueueExecutor executor;
        std::unique_ptr<QueuePanel> panel;

        Fixture()
        {
            panel = std::make_unique<QueuePanel>(&queue, &executor);
            panel->setSettingsFile(guiIni());
        }
        qint64 add(const QString &name, bool compress = false)
        {
            const qint64 id = queue.submit(makeOptions(name, compress), Origin::Auto)
                                  .postIds.value(0);
            settle();
            return id;
        }
        qint64 addAs(const QString &name, Origin origin)
        {
            const qint64 id = queue.submit(makeOptions(name), origin).postIds.value(0);
            settle();
            return id;
        }
        QPushButton *button(const QString &name) const
        {
            return panel->findChild<QPushButton *>(name);
        }
        QComboBox *origins() const
        {
            return panel->findChild<QComboBox *>(QStringLiteral("queueOrigin"));
        }
        //! The posts of \a origin alone; -1, all of them.
        void showOrigin(int origin) const
        {
            origins()->setCurrentIndex(origins()->findData(origin));
        }
        QString originText(int origin) const
        {
            return origins()->itemText(origins()->findData(origin));
        }
        QList<qint64> shown() const
        {
            QList<qint64> ids;
            for (int row = 0; row < model()->rowCount(); ++row)
                if (!panel->table()->isRowHidden(row))
                    ids << model()->postIdAt(row);
            return ids;
        }
        QueueTableModel *model() const { return panel->model(); }
        QString cell(int row, int column) const
        {
            return model()->index(row, column).data().toString();
        }
        void select(const QList<qint64> &ids)
        {
            settle();
            panel->selectPosts(ids);
        }
        bool enabled(QueuePanel::Command c) const { return panel->action(c)->isEnabled(); }
        //! The question @p command asks, its text then its facts, answered
        //! with @p answer; empty when none is asked.
        QString asked(QueuePanel::Command command,
                      QMessageBox::StandardButton answer = QMessageBox::Cancel)
        {
            QString said;
            QTimer pick;
            QObject::connect(&pick, &QTimer::timeout, [this, &said, answer] {
                auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
                if (!box || !said.isEmpty())
                    return;
                said = box->text() + QLatin1Char('\n') + box->informativeText();
                for (const QLabel *label : box->findChildren<QLabel *>())
                    if (!label->text().isEmpty() && label->textFormat() != Qt::PlainText)
                        richLabels << label->text();
                box->button(answer)->click();
            });
            pick.start(5);
            panel->trigger(command);
            pick.stop();
            settle();
            return said;
        }
        QString detail(qint64 id) const
        {
            return cell(model()->rowOf(id), QueueTableModel::ProgressColumn);
        }
        //! Labels of the questions asked that Qt may read as rich text.
        QStringList richLabels;
    };

    //! Rows dragged over the table as a platform delivers a drag: entered and
    //! moved, dropped or left (its source() unknown offscreen, lot C7b.6c).
    struct Dragging
    {
        Fixture &f;
        QWidget *viewport() const { return f.panel->table()->viewport(); }
        std::unique_ptr<QMimeData> rows(const QList<qint64> &ids) const
        {
            QModelIndexList indexes;
            for (qint64 id : ids)
                indexes << f.model()->index(f.model()->rowOf(id), 0);
            return std::unique_ptr<QMimeData>(f.model()->mimeData(indexes));
        }
        //! The upper half of a post's row drops before it, the lower half after.
        QPoint at(qint64 post, bool upper) const
        {
            const QRect r = f.panel->table()->visualRect(
                f.model()->index(f.model()->rowOf(post), QueueTableModel::PostColumn));
            return QPoint(r.center().x(),
                          upper ? r.top() + r.height() / 4 : r.bottom() - r.height() / 4);
        }
        bool hover(const QMimeData *mime, QPoint p, Qt::DropAction action = Qt::MoveAction) const
        {
            QDragEnterEvent enter(p, action, mime, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(viewport(), &enter);
            QDragMoveEvent move(p, action, mime, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(viewport(), &move);
            return move.isAccepted();
        }
        void drop(const QMimeData *mime, QPoint p) const
        {
            QDropEvent event(QPointF(p), Qt::MoveAction, mime, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(viewport(), &event);
        }
        void leave() const
        {
            QDragLeaveEvent event;
            QCoreApplication::sendEvent(viewport(), &event);
        }
    };

private slots:
    void rowsFollowTheQueue()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("alpha"));
        const qint64 b = f.add(QStringLiteral("beta"), true);
        QCOMPARE(f.model()->rowCount(), 2);
        QCOMPARE(f.cell(0, QueueTableModel::PostColumn), QStringLiteral("alpha"));
        QCOMPARE(f.cell(1, QueueTableModel::StateColumn), QStringLiteral("Queued"));
        QVERIFY(f.queue.engineActivate(b));
        settle();
        QCOMPARE(f.model()->postIdAt(0), b);
        QCOMPARE(f.cell(0, QueueTableModel::StateColumn), QStringLiteral("Posting"));
        QCOMPARE(f.cell(1, QueueTableModel::RankColumn), QStringLiteral("2"));
        QCOMPARE(f.model()->postIdAt(1), a);
    }

    void actionsFollowTheSelectedEntries()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        QVERIFY(f.queue.engineActivate(a));
        f.select({ a });
        QVERIFY(!f.enabled(QueuePanel::Command::Up));
        QVERIFY(!f.enabled(QueuePanel::Command::PostNow));
        QVERIFY(f.enabled(QueuePanel::Command::Hold));
        QVERIFY(f.enabled(QueuePanel::Command::Remove));
        f.select({ b });
        QVERIFY(f.enabled(QueuePanel::Command::PostNow));
        QVERIFY(f.enabled(QueuePanel::Command::Edit));
        f.select({ a, b });
        QVERIFY(!f.enabled(QueuePanel::Command::PostNow)); // single target only
        QVERIFY(!f.enabled(QueuePanel::Command::Down));    // the active cannot move
    }

    void toolbarCommandsGoThroughTheQueue()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.engineActivate(a));
        f.select({ c });
        f.panel->trigger(QueuePanel::Command::PostNext);
        settle();
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, c, b }));
        QCOMPARE(f.panel->selectedPostIds(), QList<qint64>{ c }); // selection follows the post
        f.panel->trigger(QueuePanel::Command::Bottom);
        settle();
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, b, c }));
        f.panel->trigger(QueuePanel::Command::Up);
        settle();
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, c, b }));
        f.panel->trigger(QueuePanel::Command::Up); // never before the active entry
        settle();
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, c, b }));
        QVERIFY(!f.panel->lastMessage().isEmpty());
    }

    void dropRowsBecomeQueuePositions()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        const qint64 d = f.add(QStringLiteral("d"));
        auto drop = [&f](int sourceRow, int targetRow) {
            std::unique_ptr<QMimeData> mime(
                f.model()->mimeData({ f.model()->index(sourceRow, 0) }));
            f.model()->dropMimeData(mime.get(), Qt::MoveAction, targetRow, 0, {});
            settle();
        };
        drop(3, 1); // d dropped between a and b
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, d, b, c }));
        drop(0, 3); // a dropped between b and c
        QCOMPARE(f.queue.order(), (QList<qint64>{ d, b, a, c }));
    }

    //! Files dropped on the queue are read, never taken: only a copy is
    //! accepted, so their source never deletes them (review 90.1).
    void fileDropsAreCopiesNeverMoves()
    {
        Fixture f;
        QMimeData mime;
        mime.setUrls({ QUrl::fromLocalFile(QStringLiteral("/tmp/dropped.bin")) });
        QVERIFY(!f.model()->canDropMimeData(&mime, Qt::MoveAction, -1, 0, {}));
        QVERIFY(f.model()->canDropMimeData(&mime, Qt::CopyAction, -1, 0, {}));
        QSignalSpy dropped(f.model(), &QueueTableModel::filesDropped);
        QVERIFY(!f.model()->dropMimeData(&mime, Qt::MoveAction, -1, 0, {}));
        QCOMPARE(dropped.count(), 0);
        QVERIFY(f.model()->dropMimeData(&mime, Qt::CopyAction, -1, 0, {}));
        QCOMPARE(dropped.count(), 1);
        // Through the table itself, as a file manager's drag reaches it (91.3):
        // the move and drop answers are what the source acts upon.
        auto *table = f.panel->findChild<QTableView *>();
        QVERIFY(table);
        QSignalSpy requested(f.panel.get(), &QueuePanel::addFilesRequested);
        const QPoint at = table->viewport()->rect().center();
        const Qt::DropActions both = Qt::CopyAction | Qt::MoveAction;
        // One whole drag, its action proposed as a user does: Shift to move.
        // What its move and its drop answer is what the source acts upon.
        auto dragged = [&](Qt::DropAction proposed) {
            const Qt::KeyboardModifiers keys = proposed == Qt::MoveAction ? Qt::ShiftModifier
                                                                          : Qt::NoModifier;
            QDragEnterEvent enter(at, both, &mime, Qt::LeftButton, keys);
            QDragMoveEvent move(at, both, &mime, Qt::LeftButton, keys);
            QDropEvent drop(QPointF(at), both, &mime, Qt::LeftButton, keys);
            if (enter.proposedAction() != proposed || move.proposedAction() != proposed
                || drop.proposedAction() != proposed)
                return std::pair(Qt::LinkAction, Qt::LinkAction); // not what is tested
            QCoreApplication::sendEvent(table->viewport(), &enter);
            QCoreApplication::sendEvent(table->viewport(), &move);
            QCoreApplication::sendEvent(table->viewport(), &drop);
            return std::pair(move.isAccepted() ? move.dropAction() : Qt::IgnoreAction,
                             drop.isAccepted() ? drop.dropAction() : Qt::IgnoreAction);
        };
        QCOMPARE(dragged(Qt::MoveAction), std::pair(Qt::IgnoreAction, Qt::IgnoreAction));
        QCOMPARE(requested.count(), 0);
        QCOMPARE(dragged(Qt::CopyAction), std::pair(Qt::CopyAction, Qt::CopyAction));
        QCOMPARE(requested.count(), 1);
    }

    void aStaleViewIsReportedNotApplied()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        f.select({ a });
        QVERIFY(f.queue.move({ b }, 0, f.queue.view()).ok()); // changed behind the view's back
        f.panel->trigger(QueuePanel::Command::Bottom);        // before the view refreshed
        QVERIFY(f.panel->lastMessage().contains(QStringLiteral("changed meanwhile")));
        QCOMPARE(f.queue.order(), (QList<qint64>{ b, a }));
    }

    //! Arrivals, removals and moves are rows inserted, removed and moved, never
    //! a reset: the selection, the current row and the scroll stay on their
    //! posts (lot C7b.1).
    void rowsChangeInPlaceKeepingSelectionAndScroll()
    {
        Fixture f;
        // Checked without its rank column: the rank is the row, by design, and
        // the tester expects a row to keep its data while others go (C7b.1).
        WithoutRank checked;
        checked.setSourceModel(f.model());
        QAbstractItemModelTester tester(&checked,
                                        QAbstractItemModelTester::FailureReportingMode::QtTest);
        QList<qint64> ids;
        for (int i = 0; i < 60; ++i)
            ids << f.add(QStringLiteral("p%1").arg(i));
        auto *table = f.panel->findChild<QTableView *>();
        f.panel->resize(800, 320);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        table->scrollTo(f.model()->index(30, 0), QAbstractItemView::PositionAtTop);
        const qint64 top = f.model()->postIdAt(table->rowAt(0));
        f.select({ ids.at(31), ids.at(33) });
        table->selectionModel()->setCurrentIndex(f.model()->index(31, 0),
                                                 QItemSelectionModel::NoUpdate);
        const QString shots = qEnvironmentVariable("NGPOST_QUEUE_SHOT_DIR");
        if (!shots.isEmpty())
            QVERIFY(f.panel->grab().save(shots + "/c7b1-before.png"));
        QSignalSpy resets(f.model(), &QAbstractItemModel::modelReset);
        QSignalSpy inserted(f.model(), &QAbstractItemModel::rowsInserted);
        QSignalSpy removed(f.model(), &QAbstractItemModel::rowsRemoved);

        // Two arrivals, one removal below and one above the scrolled view.
        f.add(QStringLiteral("late-1"));
        f.add(QStringLiteral("late-2"));
        QVERIFY(
            f.queue.remove({ ids.at(50), ids.at(2) }, RemovePolicy::Default, f.queue.view()).ok());
        settle();
        // And a move that takes a selected post to the bottom.
        QVERIFY(f.queue.moveToEdge({ ids.at(33) }, Edge::Bottom, f.queue.view()).ok());
        settle();
        QCOMPARE(resets.count(), 0);
        QVERIFY(inserted.count() > 0 && removed.count() > 0);
        QCOMPARE(f.model()->rowCount(), 60);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ ids.at(31), ids.at(33) }));
        QCOMPARE(f.model()->postIdAt(table->currentIndex().row()), ids.at(31));
        // A row went away above it: the view still starts at the same post.
        QCOMPARE(f.model()->postIdAt(table->rowAt(0)), top);
        // Moved to the very top, it is still the first row shown (101.5).
        QVERIFY(f.queue.moveToEdge({ top }, Edge::Top, f.queue.view()).ok());
        settle();
        QCOMPARE(table->rowAt(0), 0);
        QCOMPARE(f.model()->postIdAt(0), top);
        if (!shots.isEmpty())
            QVERIFY(f.panel->grab().save(shots + "/c7b1-after.png"));
    }

    //! A removal asked about acts on what the question named, as shown then: a
    //! post that left meanwhile refuses it whole (lot C7b.1).
    void aRemovalAskedAboutIsRefusedIfItsPostsChanged()
    {
        Fixture f;
        QList<qint64> ids;
        for (int i = 0; i < 11; ++i) // more than 10: asked
            ids << f.add(QStringLiteral("r%1").arg(i));
        f.select(ids);
        bool asked = false;
        QTimer answer;
        connect(&answer, &QTimer::timeout, this, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box)
                return;
            asked = true;
            // One of them removed while the question is open.
            QVERIFY(f.queue.remove({ ids.at(4) }, RemovePolicy::Default, f.queue.view()).ok());
            settle();
            box->button(QMessageBox::Yes)->click();
        });
        answer.start(5);
        f.panel->trigger(QueuePanel::Command::Remove);
        answer.stop();
        settle();
        QVERIFY(asked);
        QCOMPARE(f.queue.order().size(), 10); // none of the others taken unseen
        QVERIFY2(!f.panel->lastMessage().isEmpty(), "the refusal is said");
    }

    //! A removal asked about is refused whole if one of its posts started
    //! meanwhile: removing it would stop it, which the question never said
    //! (review 101.1).
    void aRemovalIsRefusedIfOneOfItsPostsStartedMeanwhile()
    {
        Fixture f;
        QList<qint64> ids{ f.add(QStringLiteral("packed"), true) };
        for (int i = 1; i < 11; ++i)
            ids << f.add(QStringLiteral("s%1").arg(i));
        f.select(ids);
        bool started = false;
        QTimer answer;
        connect(&answer, &QTimer::timeout, this, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box)
                return;
            started = f.queue.engineBeginPreparation(ids.first(),
                                                     { QStringLiteral("s"), 1, 0, 0, QString() });
            settle();
            box->button(QMessageBox::Yes)->click();
        });
        answer.start(5);
        f.panel->trigger(QueuePanel::Command::Remove);
        answer.stop();
        settle();
        QVERIFY(started);
        QCOMPARE(f.queue.order().size(), 11);
        QVERIFY(f.panel->lastMessage().contains(QStringLiteral("started or changed meanwhile")));
    }

    //! A command from a menu left open while its post started does nothing:
    //! holding it would now interrupt it (review 102.1).
    void aMenuLeftOpenWhileItsPostStartedDoesNothing()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        f.select({ a });
        auto *table = f.panel->findChild<QTableView *>();
        bool started = false;
        QTimer pick;
        connect(&pick, &QTimer::timeout, this, [&] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu)
                return;
            started = f.queue.engineBeginPreparation(a,
                                                     { QStringLiteral("s"), 1, 0, 0, QString() });
            settle();
            f.panel->action(QueuePanel::Command::Hold)->trigger();
            menu->close();
        });
        pick.start(5);
        emit table->customContextMenuRequested(table->visualRect(f.model()->index(0, 0)).center());
        pick.stop();
        settle();
        QVERIFY(started);
        QVERIFY(!f.queue.find(a)->held);
        QVERIFY(f.panel->lastMessage().contains(QStringLiteral("started or changed meanwhile")));
    }

    //! A command acts on the stage the table shows: a preparation that began
    //! before the table caught up is never held unseen (review 103.1).
    void aCommandNeverActsOnAStageTheTableHasNotShown()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        f.select({ a });
        QVERIFY(f.queue.engineBeginPreparation(a, { QStringLiteral("s"), 1, 0, 0, QString() }));
        QSignalSpy adding(f.panel.get(), &QueuePanel::addFilesRequested);
        f.panel->trigger(QueuePanel::Command::Hold); // before the table caught up
        f.panel->trigger(QueuePanel::Command::AddFiles); // acts on none of them (104.2)
        settle();
        QVERIFY(!f.queue.find(a)->held);
        QVERIFY(f.panel->lastMessage().contains(QStringLiteral("started or changed meanwhile")));
        QCOMPARE(adding.count(), 1);
    }

    //! "Don't ask again" is kept in the GUI settings file, for every panel
    //! that reads it; a panel without one keeps it for its session only.
    void columnsAnswerToTheMouse()
    {
        Fixture f;
        f.panel->setSettingsFile(QString()); // nothing written for the other tests
        f.add(QStringLiteral("a"));
        // Wide enough for the name to have room left whatever the fonts.
        f.panel->resize(1800, 400);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        QHeaderView *h = table->horizontalHeader();
        // Every column sized by its edge, moved by its title; # stays first.
        for (int col = 0; col < QueueTableModel::ColumnCount; ++col)
            QCOMPARE(h->sectionResizeMode(col), QHeaderView::Interactive);
        QVERIFY(h->sectionsMovable());
        QVERIFY(!h->isFirstSectionMovable());
        QVERIFY(!h->stretchLastSection());
        // Until the user sizes one, the post's name and its progress share what
        // the others leave, the progress the most of it.
        const auto fitted = [table, h] {
            return h->length() == table->viewport()->width()
                && h->sectionSize(QueueTableModel::ProgressColumn)
                > h->sectionSize(QueueTableModel::PostColumn);
        };
        QTRY_VERIFY2(fitted(),
                     qPrintable(QStringLiteral("%1 in %2, name %3, progress %4")
                                    .arg(h->length())
                                    .arg(table->viewport()->width())
                                    .arg(h->sectionSize(QueueTableModel::PostColumn))
                                    .arg(h->sectionSize(QueueTableModel::ProgressColumn))));
        // A post that starts changes the order of the rows, not who sized what.
        const qint64 next = f.add(QStringLiteral("b"));
        QVERIFY(f.queue.engineActivate(next));
        settle();
        QCOMPARE(f.model()->postIdAt(0), next);
        const int name = h->sectionSize(QueueTableModel::PostColumn);
        f.panel->resize(2200, 400);
        QTRY_VERIFY(fitted());
        QVERIFY(h->sectionSize(QueueTableModel::PostColumn) > name);
        // Then each column keeps the width given to it, whatever the window does.
        h->resizeSection(QueueTableModel::StateColumn, 211);
        const int kept = h->sectionSize(QueueTableModel::PostColumn);
        f.panel->resize(1800, 400);
        settle();
        QCOMPARE(h->sectionSize(QueueTableModel::PostColumn), kept);
        QCOMPARE(h->sectionSize(QueueTableModel::StateColumn), 211);
        h->moveSection(h->visualIndex(QueueTableModel::SizeColumn), 1);
        QCOMPARE(h->visualIndex(QueueTableModel::SizeColumn), 1);
    }

    void columnsAreKeptInTheGuiSettings()
    {
        QTemporaryDir dir;
        const QString ini = dir.filePath(QStringLiteral("ngPost_gui.ini"));
        const QString key = QStringLiteral("Queue/tableColumns");
        {
            Fixture f;
            f.panel->setSettingsFile(ini);
            f.panel->resize(1800, 400);
            f.panel->show();
            QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
            settle();
            // Laid out by ngPost: nothing written.
            QVERIFY(!QSettings(ini, QSettings::IniFormat).contains(key));
            QHeaderView *h = f.panel->table()->horizontalHeader();
            h->resizeSection(QueueTableModel::StateColumn, 211);
            h->moveSection(h->visualIndex(QueueTableModel::SizeColumn), 2);
            QTRY_VERIFY(QSettings(ini, QSettings::IniFormat).contains(key));
        }
        // ngPost started again: the columns as they were left, still the user's.
        Fixture f;
        f.panel->setSettingsFile(ini);
        f.panel->resize(2200, 400);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        settle();
        QHeaderView *h = f.panel->table()->horizontalHeader();
        QCOMPARE(h->sectionSize(QueueTableModel::StateColumn), 211);
        QCOMPARE(h->visualIndex(QueueTableModel::SizeColumn), 2);
        QCOMPARE(h->visualIndex(QueueTableModel::RankColumn), 0);
        // Not fitted to the wider window: the name kept the width it had.
        QVERIFY(h->length() < f.panel->table()->viewport()->width());
        // "Reset columns": ngPost's order and widths, and the settings forget them.
        f.panel->resetColumns();
        QVERIFY(!QSettings(ini, QSettings::IniFormat).contains(key));
        for (int col = 0; col < QueueTableModel::ColumnCount; ++col)
            QCOMPARE(h->visualIndex(col), col);
        QTRY_COMPARE(h->length(), f.panel->table()->viewport()->width()); // fitted again
        // A state kept for other columns is not read back.
        h->resizeSection(QueueTableModel::StateColumn, 99);
        QSettings settings(ini, QSettings::IniFormat);
        settings.setValue(key, h->saveState());
        settings.setValue(QStringLiteral("Queue/tableColumnCount"), 3);
        settings.sync();
        QueuePanel other(&f.queue, &f.executor);
        other.setSettingsFile(ini);
        QVERIFY(other.table()->horizontalHeader()->sectionSize(QueueTableModel::StateColumn) != 99);
    }

    void aDoubleClickOnAColumnEdgeFitsItsContents()
    {
        Fixture f;
        f.panel->setSettingsFile(QString()); // nothing written for the other tests
        const QString name = QStringLiteral("a.post.with.a.rather.long.name.to.fit.2026");
        f.add(name);
        f.panel->resize(1800, 400);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        QHeaderView *h = table->horizontalHeader();
        const QFontMetrics fm(table->font());
        // A double click on the edge on its right, as in any table.
        const auto fitByItsEdge = [h](int column) {
            h->resizeSection(column, 30);
            const int edge = h->sectionViewportPosition(column) + h->sectionSize(column) - 1;
            QTest::mouseDClick(h->viewport(), Qt::LeftButton, {}, QPoint(edge, h->height() / 2));
            return h->sectionSize(column);
        };
        // The name whole, past the room the cell leaves around its text.
        QVERIFY(fitByItsEdge(QueueTableModel::PostColumn) >= fm.horizontalAdvance(name) + 14);
        // The state whole: its icon, its text, its margins.
        const QString state =
            f.panel->model()->index(0, QueueTableModel::StateColumn).data().toString();
        QVERIFY(!state.isEmpty());
        QVERIFY(fitByItsEdge(QueueTableModel::StateColumn)
                >= fm.horizontalAdvance(state) + 16 + 14);
    }

    void wordsFollowTheLanguage()
    {
        Fixture f;
        f.add(QStringLiteral("a"));
        QTranslator french;
        QVERIFY(french.load(QStringLiteral(NGPOST_SOURCE_ROOT "/src/resources/lang/ngPost_fr.qm")));
        const auto english = qScopeGuard(
            [&french] { QCoreApplication::removeTranslator(&french); });
        QCOMPARE(f.panel->action(QueuePanel::Command::PostNext)->text(),
                 QStringLiteral("Post next"));
        // The language changes while the panel is there: every word follows,
        // those no update sets too (a user saw them left in English).
        QCoreApplication::installTranslator(&french);
        QTRY_COMPARE(f.panel->action(QueuePanel::Command::PostNext)->text(),
                     QStringLiteral("Poster ensuite"));
        QCOMPARE(f.panel->action(QueuePanel::Command::PostNow)->text(),
                 QStringLiteral("Poster maintenant"));
        QCOMPARE(f.panel->action(QueuePanel::Command::AddFiles)->text(),
                 QStringLiteral("Ajouter des fichiers"));
        QVERIFY(f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"))
                    ->placeholderText()
                    .startsWith(QStringLiteral("Rechercher")));
        QCOMPARE(f.panel->findChild<QPushButton *>(QStringLiteral("queueRestoreLot"))->text(),
                 QStringLiteral("Restaurer le lot"));
        QVERIFY(f.originText(-1).startsWith(QStringLiteral("Tous les posts")));
        QCOMPARE(f.panel->model()
                     ->headerData(QueueTableModel::StateColumn, Qt::Horizontal, Qt::DisplayRole)
                     .toString(),
                 QStringLiteral("État"));
        QCoreApplication::removeTranslator(&french);
        QTRY_COMPARE(f.panel->action(QueuePanel::Command::PostNext)->text(),
                     QStringLiteral("Post next"));
    }

    void dontAskAgainIsKeptInTheGuiSettings()
    {
        askPostNow(true);
        const auto asking = qScopeGuard([] { askPostNow(true); });
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.engineActivate(a));
        settle();
        int asked = 0;
        QTimer answer;
        connect(&answer, &QTimer::timeout, this, [&asked] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box || !box->isVisible() || !box->checkBox())
                return;
            ++asked;
            box->checkBox()->setChecked(true);
            box->button(QMessageBox::Yes)->click();
        });
        answer.start(5);
        const auto postNow = [&f](QueuePanel &panel, qint64 id) {
            if (!f.queue.intent().isNull())
                QVERIFY(f.queue.cancelPostNow(f.queue.intent().intentId).ok());
            panel.selectPosts({ id });
            panel.trigger(QueuePanel::Command::PostNow);
            settle();
            QCOMPARE(f.queue.intent().targetPostId, id);
        };
        postNow(*f.panel, b);
        QCOMPARE(asked, 1);
        QVERIFY(!asksPostNow());
        QueuePanel next(&f.queue, &f.executor); // ngPost started again
        next.setSettingsFile(guiIni());
        postNow(next, c);
        QCOMPARE(asked, 1);

        askPostNow(true);
        QueuePanel bare(&f.queue, &f.executor);
        postNow(bare, b);
        QCOMPARE(asked, 2);
        QVERIFY(asksPostNow()); // nothing written
        postNow(bare, c);
        QCOMPARE(asked, 2);
        answer.stop();
    }

    //! "Post now" whose target itself started while it was asked is refused,
    //! never asked about again against itself (review 103.2).
    void postNowRefusesATargetThatStartedWhileAsked()
    {
        askPostNow(true); // the box is shown
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        QVERIFY(f.queue.engineActivate(a));
        settle();
        f.select({ b });
        int asked = 0;
        QTimer answer;
        connect(&answer, &QTimer::timeout, this, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box)
                return;
            if (++asked == 1) {
                // a ended (its slot freed), b is sent now: one active (104.3).
                QVERIFY(f.queue.engineSetLifecycle(a, Lifecycle::Queued, Slot::None));
                QVERIFY(f.queue.engineActivate(b));
                QCOMPARE(f.queue.activeEntry()->postId, b);
                settle();
                box->button(QMessageBox::Yes)->click();
            } else {
                box->button(QMessageBox::Cancel)->click(); // never asked again
            }
        });
        answer.start(5);
        f.panel->trigger(QueuePanel::Command::PostNow);
        answer.stop();
        QCOMPARE(asked, 1);
        QVERIFY(f.panel->lastMessage().contains(QStringLiteral("started or changed meanwhile")));
    }

    //! "Post now" whose target was blocked while it was asked, the post being
    //! sent having changed too, is refused rather than asked about again
    //! (review 104.1).
    void postNowRefusesATargetBlockedWhileAsked()
    {
        askPostNow(true); // the box is shown
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.engineActivate(a));
        settle();
        f.select({ b });
        int asked = 0;
        QTimer answer;
        connect(&answer, &QTimer::timeout, this, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box)
                return;
            if (++asked == 1) {
                QVERIFY(
                    f.queue.engineBlock(b, { QStringLiteral("resources"), {} }, Lifecycle::Queued));
                QVERIFY(f.queue.engineSetLifecycle(a, Lifecycle::Queued, Slot::None));
                QVERIFY(f.queue.engineActivate(c)); // c replaced a
                QCOMPARE(f.queue.activeEntry()->postId, c);
                settle();
                box->button(QMessageBox::Yes)->click();
            } else {
                box->button(QMessageBox::Cancel)->click(); // never asked again
            }
        });
        answer.start(5);
        f.panel->trigger(QueuePanel::Command::PostNow);
        answer.stop();
        QCOMPARE(asked, 1);
        QVERIFY(f.panel->lastMessage().contains(QStringLiteral("started or changed meanwhile")));
    }

    //! "Resolve" from the context menu acts on the post as the menu showed it:
    //! a block changed while the menu was open is not asked about unseen
    //! (101.3); since 104.1 the panel itself refuses it.
    void resolveFromAMenuLeftOpenIsRefusedIfItsPostChanged()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue.engineBlock(a, { QStringLiteral("resources"), {} }, Lifecycle::Queued));
        settle();
        f.select({ a });
        const quint64 shown = f.queue.find(a)->recipeRevision;
        quint64 carried = 0;
        connect(f.panel.get(),
                &QueuePanel::resolveRequested,
                this,
                [&carried, a](qint64 id, const QueueView &seen) {
            if (id == a)
                carried = seen.recipeRevisions.value(a);
        });
        auto *table = f.panel->findChild<QTableView *>();
        QTimer pick;
        connect(&pick, &QTimer::timeout, this, [&] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu)
                return;
            // Blocked again, for another reason, while the menu is open.
            QVERIFY(
                f.queue.engineBlock(a, { QStringLiteral("tool_missing"), {} }, Lifecycle::Queued));
            settle();
            for (QAction *action : menu->actions())
                if (action == f.panel->action(QueuePanel::Command::Resolve))
                    action->trigger();
            menu->close();
        });
        pick.start(5);
        emit table->customContextMenuRequested(table->visualRect(f.model()->index(0, 0)).center());
        pick.stop();
        QVERIFY(f.queue.find(a)->recipeRevision != shown);
        QCOMPARE(carried, quint64(0)); // never asked about as it is now
        QVERIFY(f.panel->lastMessage().contains(QStringLiteral("started or changed meanwhile")));
        // Asked from the view as it is shown now, it carries that view.
        settle();
        f.select({ a });
        f.panel->trigger(QueuePanel::Command::Resolve);
        QCOMPARE(carried, f.queue.find(a)->recipeRevision);
        // Gone before the table caught up: said, never asked about (105.1).
        carried = 0;
        QVERIFY(f.queue.remove({ a }, RemovePolicy::Default, f.queue.view()).ok());
        f.panel->trigger(QueuePanel::Command::Resolve);
        QCOMPARE(carried, quint64(0));
        QVERIFY(f.panel->lastMessage().contains(QStringLiteral("left the queue meanwhile")));
    }

    //! The context menu's commands act on the rows it was opened on, even if
    //! the selection changes while it is open (lot C7b.1).
    void theContextMenuActsOnWhatItWasOpenedOn()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        QVERIFY(f.queue.setHeld({ b }, true, f.queue.view()).ok());
        settle();
        f.select({ a });
        auto *table = f.panel->findChild<QTableView *>();
        QAction *hold = f.panel->action(QueuePanel::Command::Hold);
        QString saidWhileOpen;
        QTimer pick;
        connect(&pick, &QTimer::timeout, this, [&] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu)
                return;
            f.select({ b });              // changed while it is open, to a held post
            saidWhileOpen = hold->text(); // still what it does to a (101.2)
            hold->trigger();
            menu->close();
        });
        pick.start(5);
        emit table->customContextMenuRequested(table->visualRect(f.model()->index(0, 0)).center());
        pick.stop();
        settle();
        QCOMPARE(saidWhileOpen, QStringLiteral("Hold"));
        QVERIFY(f.queue.find(a)->held);
        QVERIFY(f.queue.find(b)->held);                    // left as it was
        QCOMPARE(hold->text(), QStringLiteral("Release")); // the selection's again
    }

    //! A drag of rows is checked at its drop against the queue it began on:
    //! an order changed meanwhile refuses it (lot C7b.1).
    void aDragIsCheckedAgainstTheQueueItBeganOn()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        std::unique_ptr<QMimeData> mime(f.model()->mimeData({ f.model()->index(0, 0) }));
        QVERIFY(f.queue.moveToEdge({ c }, Edge::Top, f.queue.view()).ok()); // during the drag
        settle();
        QVERIFY(!f.model()->dropMimeData(mime.get(), Qt::MoveAction, 3, 0, {}));
        settle();
        QCOMPARE(f.queue.order(), (QList<qint64>{ c, a, b })); // why: said by the
        // table it drops on (aDragSaysWhereItDropsOrWhyNot, review 184)
        // Each drag its own: an earlier one, still around, keeps its old view
        // and a newer one, begun on the queue as it is, goes through (101.4).
        std::unique_ptr<QMimeData> earlier(f.model()->mimeData({ f.model()->index(0, 0) }));
        QVERIFY(f.queue.moveToEdge({ a }, Edge::Top, f.queue.view()).ok());
        settle(); // a, c, b
        mime.reset(f.model()->mimeData({ f.model()->index(0, 0) }));
        QVERIFY(!f.model()->dropMimeData(earlier.get(), Qt::MoveAction, 3, 0, {}));
        settle();
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, c, b }));
        QVERIFY(!f.model()->dropMimeData(mime.get(), Qt::MoveAction, 3, 0, {}));
        settle();
        QCOMPARE(f.queue.order(), (QList<qint64>{ c, b, a }));
        // Row ids from no drag of this view are never moved.
        QMimeData foreign;
        foreign.setData(QStringLiteral("application/x-ngpost-queue-ids"), QByteArray::number(c));
        QVERIFY(!f.model()->dropMimeData(&foreign, Qt::MoveAction, 3, 0, {}));
        settle();
        QCOMPARE(f.queue.order(), (QList<qint64>{ c, b, a }));
    }

    // --- posts not restored (lot C7b.3) ------------------------------------------------

    //! The posts not restored are a domain of their own, offered only when
    //! there are some: shown as a lot, they run nothing and move nowhere.
    void postsNotRestoredAreShownAsALot()
    {
        // A local time away from UTC: a date left in UTC would show (129.3, 130.4).
        const bool hadTz = qEnvironmentVariableIsSet("TZ");
        const QByteArray tz = qgetenv("TZ");
        qputenv("TZ", "JST-9");
        const auto restoreTz = qScopeGuard([&] {
            if (hadTz)
                qputenv("TZ", tz);
            else
                qunsetenv("TZ");
        });
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(!f.button(QStringLiteral("queueDomain_deferred"))->isVisibleTo(f.panel.get()));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.deferEntries({ b, c }).ok());
        settle();
        QPushButton *deferred = f.button(QStringLiteral("queueDomain_deferred"));
        QVERIFY(deferred->isVisibleTo(f.panel.get()));
        QCOMPARE(deferred->text(), QStringLiteral("Not restored (2)"));
        QCOMPARE(f.button(QStringLiteral("queueDomain_session"))->text(),
                 QStringLiteral("This session (1)"));
        deferred->click();
        settle();
        QCOMPARE(f.shown(), (QList<qint64>{ b, c }));
        auto *bar = f.panel->findChild<QFrame *>(QStringLiteral("queueLotBar"));
        QVERIFY(bar && bar->isVisibleTo(f.panel.get()));
        const QString shots = qEnvironmentVariable("NGPOST_QUEUE_SHOT_DIR");
        if (!shots.isEmpty()) {
            f.panel->resize(860, 300);
            QVERIFY(f.panel->grab().save(shots + "/c7b3-not-restored.png"));
        }
        // Its queue and its date, the first admission's in local time as the
        // Added column shows it (128.5, 129.3).
        const QString queueId = f.queue.view(Domain::Deferred).queueId;
        QVERIFY(!queueId.isEmpty());
        const QDateTime first = f.queue.find(b)->enqueuedAt;
#ifdef Q_OS_LINUX
        QVERIFY(first.toLocalTime().offsetFromUtc() != 0); // the zone above taken
#endif
        QCOMPARE(bar->findChild<QLabel *>()->text(),
                 QStringLiteral("2 posts kept from an earlier session (queue %1, since %2), not "
                                "restored: they never run until taken up again.")
                     .arg(queueId.left(8),
                          QLocale().toString(first.toLocalTime(), QLocale::ShortFormat)));
        // Nothing moves there, by drag and drop either (128.1).
        QVERIFY(!f.panel->table()->dragEnabled());
        std::unique_ptr<QMimeData> rows(f.model()->mimeData({ f.model()->index(0, 0) }));
        QVERIFY(!f.model()->canDropMimeData(rows.get(), Qt::MoveAction, 2, 0, {}));
        f.select({ b });
        for (QueuePanel::Command command : { QueuePanel::Command::PostNow,
                                             QueuePanel::Command::Hold,
                                             QueuePanel::Command::Remove,
                                             QueuePanel::Command::Up,
                                             QueuePanel::Command::Edit })
            QVERIFY(!f.panel->action(command)->isEnabled());
        f.button(QStringLiteral("queueDomain_session"))->click();
        QCOMPARE(f.shown(), (QList<qint64>{ a }));
        QVERIFY(!bar->isVisibleTo(f.panel.get()));
    }

    //! Restored, the lot goes to the end of the session as it was shown, and
    //! the view comes back to the session.
    void theLotIsRestoredAtTheEndOfTheSession()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.deferEntries({ b, c }).ok());
        settle();
        f.button(QStringLiteral("queueDomain_deferred"))->click();
        settle();
        f.panel->findChild<QPushButton *>(QStringLiteral("queueRestoreLot"))->click();
        settle();
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, b, c }));
        QVERIFY(f.queue.order(Domain::Deferred).isEmpty());
        QCOMPARE(f.shown(), (QList<qint64>{ a, b, c }));
        QVERIFY(!f.button(QStringLiteral("queueDomain_deferred"))->isVisibleTo(f.panel.get()));
        QVERIFY(f.panel->lastMessage().contains(QStringLiteral("back at the end of the queue")));
    }

    //! Abandoned after a question naming it; cancelled, nothing goes.
    void theLotIsAbandonedAfterAQuestion()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        QVERIFY(f.queue.deferEntries({ b }).ok());
        settle();
        f.button(QStringLiteral("queueDomain_deferred"))->click();
        settle();
        auto *abandon = f.panel->findChild<QPushButton *>(QStringLiteral("queueAbandonLot"));
        QString asked;
        bool yes = false;
        QTimer answer;
        connect(&answer, &QTimer::timeout, this, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box)
                return;
            asked = box->text();
            box->button(yes ? QMessageBox::Yes : QMessageBox::Cancel)->click();
        });
        answer.start(5);
        abandon->click();
        settle();
        QVERIFY(asked.contains(QStringLiteral("Abandon the 1 posts")));
        QCOMPARE(f.queue.order(Domain::Deferred), (QList<qint64>{ b })); // cancelled
        yes = true;
        abandon->click();
        answer.stop();
        settle();
        QVERIFY(f.queue.order(Domain::Deferred).isEmpty());
        QCOMPARE(f.queue.order(), (QList<qint64>{ a }));
    }

    //! Abandoned as asked about: a lot changed while the question was open is
    //! refused whole (128.3); the badge's blocked view is the session's (128.4).
    void anAbandonAskedAboutAChangedLotTakesNothing()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.engineBlock(a, { QStringLiteral("resources"), {} }, Lifecycle::Queued));
        QVERIFY(f.queue.deferEntries({ b }).ok());
        settle();
        f.button(QStringLiteral("queueDomain_deferred"))->click();
        settle();
        QTimer answer;
        connect(&answer, &QTimer::timeout, this, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box)
                return;
            QVERIFY(f.queue.deferEntries({ c }).ok()); // joins the lot meanwhile
            box->button(QMessageBox::Yes)->click();
        });
        answer.start(5);
        f.panel->findChild<QPushButton *>(QStringLiteral("queueAbandonLot"))->click();
        answer.stop();
        settle();
        QCOMPARE(f.queue.order(Domain::Deferred), (QList<qint64>{ b, c }));
        QVERIFY(f.panel->lastMessage().contains(QStringLiteral("nothing was abandoned")));
        f.panel->showBlocked(); // from the posts not restored
        QVERIFY(f.button(QStringLiteral("queueDomain_session"))->isChecked());
        QCOMPARE(f.shown(), (QList<qint64>{ a }));
    }

    //! A lot changed since it was shown is refused whole, and said.
    void aLotChangedSinceShownIsRefused()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.deferEntries({ b }).ok());
        settle();
        f.button(QStringLiteral("queueDomain_deferred"))->click();
        settle();
        QVERIFY(f.queue.deferEntries({ c }).ok()); // behind the view's back
        f.panel->findChild<QPushButton *>(QStringLiteral("queueRestoreLot"))->click();
        QCOMPARE(f.queue.order(Domain::Deferred), (QList<qint64>{ b, c }));
        QCOMPARE(f.queue.order(), (QList<qint64>{ a }));
        QVERIFY(f.panel->lastMessage().contains(QStringLiteral("changed meanwhile")));
    }

    // --- other instances (lot C7b.4) ------------------------------------------------------

    //! The other instances' queues: asked when the panel shows, offered once
    //! known, shown in a view of their own where nothing is a command.
    void otherInstancesAreShownReadOnly()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QList<int> asked;
        connect(f.panel.get(), &QueuePanel::foreignQueuesRequested, this, [&asked](int g) {
            asked << g;
        });
        f.panel->show();
        settle();
        QCOMPARE(asked.size(), 1); // read when looked at
        QPushButton *other = f.button(QStringLiteral("queueDomain_foreign"));
        QVERIFY(!other->isVisibleTo(f.panel.get())); // nothing known yet
        f.panel->showForeignQueues(asked.last(), twoOtherInstances(), {});
        QVERIFY(other->isVisibleTo(f.panel.get()));
        QCOMPARE(other->text(), QStringLiteral("Other instances (3)"));
        QVERIFY(f.button(QStringLiteral("queueDomain_session"))->isVisibleTo(f.panel.get()));
        QVERIFY(f.panel->table()->isVisible()); // this session still shown
        f.select({ a }); // selected there: none of its commands reaches the other view
        other->click();
        settle();
        auto *tree = f.panel->findChild<QTreeWidget *>(QStringLiteral("queueForeignTree"));
        QVERIFY(tree && tree->isVisible());
        QVERIFY(!f.panel->table()->isVisible());
        QCOMPARE(tree->header()->sectionResizeMode(1), QHeaderView::Stretch);
        QCOMPARE(tree->topLevelItemCount(), 2);
        const QTreeWidgetItem *running = tree->topLevelItem(0);
        QVERIFY2(running->text(0).startsWith(
                     QStringLiteral("Instance b1b2b3b4, running · 2 posts since ")),
                 qPrintable(running->text(0)));
        QCOMPARE(running->childCount(), 2);
        QCOMPARE(running->child(0)->text(0), QStringLiteral("1"));
        QCOMPARE(running->child(0)->text(1), QStringLiteral("theirs-1"));
        QCOMPARE(running->child(0)->text(2), QStringLiteral("Posting"));
        QCOMPARE(running->child(0)->text(3), QStringLiteral("Auto"));
        QCOMPARE(running->child(1)->text(2), QStringLiteral("Held"));
        const QTreeWidgetItem *ended = tree->topLevelItem(1);
        QVERIFY2(ended->text(0).startsWith(QStringLiteral(
                     "Instance c1c2c3c4, ended: the next start of ngPost takes it up · 1 posts")),
                 qPrintable(ended->text(0)));
        QCOMPARE(ended->child(0)->text(2), QStringLiteral("Blocked"));
        QVERIFY(f.panel->findChild<QLabel *>(QStringLiteral("queueForeignText"))
                    ->text()
                    .contains(QStringLiteral("shown only, they run there")));
        // Nothing there is a command: no selection, menu, drag nor row command.
        QCOMPARE(tree->selectionMode(), QAbstractItemView::NoSelection);
        QCOMPARE(tree->contextMenuPolicy(), Qt::NoContextMenu);
        QVERIFY(!tree->dragEnabled());
        for (QueuePanel::Command c : { QueuePanel::Command::PostNow,
                                       QueuePanel::Command::PostNext,
                                       QueuePanel::Command::Top,
                                       QueuePanel::Command::Up,
                                       QueuePanel::Command::Down,
                                       QueuePanel::Command::Bottom,
                                       QueuePanel::Command::Hold,
                                       QueuePanel::Command::Edit,
                                       QueuePanel::Command::Duplicate,
                                       QueuePanel::Command::Remove,
                                       QueuePanel::Command::Resolve })
            QVERIFY(!f.enabled(c));
        QVERIFY(!f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"))->isEnabled());
        QVERIFY(!f.origins()->isEnabled());
        QVERIFY(!f.panel->findChild<QFrame *>(QStringLiteral("queueLotBar"))->isVisible());
        const QString shots = qEnvironmentVariable("NGPOST_QUEUE_SHOT_DIR");
        if (!shots.isEmpty()) {
            f.panel->resize(860, 320);
            settle();
            QVERIFY(f.panel->grab().save(shots + "/c7b4-other-instances.png"));
        }
        // Back to this session: its table, its commands, its filters.
        f.button(QStringLiteral("queueDomain_session"))->click();
        settle();
        QVERIFY(f.panel->table()->isVisible() && !tree->isVisible());
        f.select({ a });
        QVERIFY(f.enabled(QueuePanel::Command::Hold));
        QVERIFY(f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"))->isEnabled());
    }

    //! A read that fails keeps the lists last read, said to be as they were.
    void aFailedReadKeepsTheListsShownAsOld()
    {
        Fixture f;
        QList<int> asked;
        connect(f.panel.get(), &QueuePanel::foreignQueuesRequested, this, [&asked](int g) {
            asked << g;
        });
        f.panel->show();
        settle();
        f.panel->showForeignQueues(asked.last(), twoOtherInstances(), {});
        f.button(QStringLiteral("queueDomain_foreign"))->click();
        settle();
        auto *tree = f.panel->findChild<QTreeWidget *>(QStringLiteral("queueForeignTree"));
        auto *text = f.panel->findChild<QLabel *>(QStringLiteral("queueForeignText"));
        f.panel->findChild<QPushButton *>(QStringLiteral("queueForeignRefresh"))->click();
        QCOMPARE(asked.size(), 2);
        f.panel->showForeignQueues(asked.last(),
                                   std::nullopt,
                                   QStringLiteral("database is locked"));
        QCOMPARE(tree->topLevelItemCount(), 2); // kept
        QCOMPARE(f.button(QStringLiteral("queueDomain_foreign"))->text(),
                 QStringLiteral("Other instances (3)"));
        QVERIFY2(text->text().contains(QStringLiteral("Reading them again failed"))
                     && text->text().contains(QStringLiteral("database is locked"))
                     && text->text().contains(QStringLiteral("Shown as they were then.")),
                 qPrintable(text->text()));
        const QString shots = qEnvironmentVariable("NGPOST_QUEUE_SHOT_DIR");
        if (!shots.isEmpty()) {
            f.panel->resize(860, 320);
            settle();
            QVERIFY(f.panel->grab().save(shots + "/c7b4-other-instances-old.png"));
        }
        // Read again: no longer said old.
        f.panel->findChild<QPushButton *>(QStringLiteral("queueForeignRefresh"))->click();
        f.panel->showForeignQueues(asked.last(),
                                   QList<ForeignQueue>{ twoOtherInstances().first() },
                                   {});
        QCOMPARE(tree->topLevelItemCount(), 1);
        QVERIFY(!text->text().contains(QStringLiteral("failed")));
    }

    //! An answer comes when it comes: an earlier request's is dropped, and
    //! none changes the list being looked at.
    void aLateAnswerLeavesTheShownListAlone()
    {
        Fixture f;
        f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        QVERIFY(f.queue.deferEntries({ b }).ok());
        settle();
        QList<int> asked;
        connect(f.panel.get(), &QueuePanel::foreignQueuesRequested, this, [&asked](int g) {
            asked << g;
        });
        f.panel->show();
        settle();
        f.button(QStringLiteral("queueDomain_deferred"))->click();
        settle();
        f.panel->requestForeignQueues(); // asked again before any answer
        QCOMPARE(asked.size(), 2);
        f.panel->showForeignQueues(asked.first(), twoOtherInstances(), {});
        QVERIFY(!f.button(QStringLiteral("queueDomain_foreign"))->isVisibleTo(f.panel.get()));
        f.panel->showForeignQueues(asked.last(), twoOtherInstances(), {});
        QVERIFY(f.button(QStringLiteral("queueDomain_foreign"))->isVisibleTo(f.panel.get()));
        QVERIFY(f.button(QStringLiteral("queueDomain_deferred"))->isChecked());
        QVERIFY(f.panel->table()->isVisible());
        QCOMPARE(f.shown(), (QList<qint64>{ b }));
        QVERIFY(f.panel->findChild<QFrame *>(QStringLiteral("queueLotBar"))->isVisible());
    }

    //! Their queues gone: said in their view while it is looked at, then no
    //! longer offered.
    void otherInstancesGoneAreSaidThenNoLongerOffered()
    {
        Fixture f;
        QList<int> asked;
        connect(f.panel.get(), &QueuePanel::foreignQueuesRequested, this, [&asked](int g) {
            asked << g;
        });
        f.panel->show();
        settle();
        f.panel->showForeignQueues(asked.last(), twoOtherInstances(), {});
        f.button(QStringLiteral("queueDomain_foreign"))->click();
        settle();
        f.panel->findChild<QPushButton *>(QStringLiteral("queueForeignRefresh"))->click();
        f.panel->showForeignQueues(asked.last(), QList<ForeignQueue>{}, {});
        auto *tree = f.panel->findChild<QTreeWidget *>(QStringLiteral("queueForeignTree"));
        QVERIFY(tree->isVisible());
        QCOMPARE(tree->topLevelItemCount(), 0);
        QVERIFY(f.panel->findChild<QLabel *>(QStringLiteral("queueForeignText"))
                    ->text()
                    .startsWith(QStringLiteral("No other ngPost instance sharing this history has "
                                               "a queue")));
        QVERIFY(f.button(QStringLiteral("queueDomain_foreign"))->isVisibleTo(f.panel.get()));
        f.button(QStringLiteral("queueDomain_session"))->click();
        settle();
        QVERIFY(!f.button(QStringLiteral("queueDomain_foreign"))->isVisibleTo(f.panel.get()));
        QVERIFY(!f.button(QStringLiteral("queueDomain_session"))->isVisibleTo(f.panel.get()));
    }

    // --- folded Auto runs (lot C7b.5) -------------------------------------------------------

    //! Ten Auto posts waiting in a row, after the first rows, fold into one.
    void aRunOfAutoPostsFoldsFromTen()
    {
        Fixture f;
        QList<qint64> ids;
        for (int i = 0; i < 12; ++i)
            ids << f.add(QStringLiteral("p%1").arg(i));
        settle();
        QCOMPARE(f.shown().size(), 12); // the first three, then nine: not folded
        QVERIFY(f.panel->foldSummaryAt(3).isEmpty());
        QVERIFY(f.panel->table()->dragEnabled());
        ids << f.add(QStringLiteral("p12"));
        settle();
        QCOMPARE(f.shown(), (QList<qint64>{ ids[0], ids[1], ids[2], ids[3] }));
        const QString summary = f.panel->foldSummaryAt(3);
        QVERIFY2(summary.startsWith(QStringLiteral("Auto Posting: 10 posts waiting (")),
                 qPrintable(summary));
        QVERIFY(summary.contains(QStringLiteral("#4 to #13")));
        QCOMPARE(f.panel->table()->columnSpan(3, 0), int(QueueTableModel::ColumnCount));
        QVERIFY(!f.panel->table()->dragEnabled()); // nothing dragged past unseen posts
        // The post being sent and the three after it stay: nine left, unfolded.
        QVERIFY(f.queue.engineActivate(ids[0]));
        settle();
        QCOMPARE(f.shown().size(), 13);
        ids << f.add(QStringLiteral("p13"));
        settle();
        QCOMPARE(f.shown().size(), 5);
        QVERIFY(f.panel->foldSummaryAt(4).contains(QStringLiteral("#5 to #14")));
    }

    void whatAsksToBeSeenBreaksARun_data()
    {
        QTest::addColumn<QString>("breaker");
        QTest::newRow("held") << "held";
        QTest::newRow("blocked") << "blocked";
        QTest::newRow("another origin") << "quick";
        QTest::newRow("post now target") << "postNow";
    }

    //! A post held, blocked, of another origin or about to be sent breaks a
    //! run: two short runs, none folded.
    void whatAsksToBeSeenBreaksARun()
    {
        QFETCH(QString, breaker);
        Fixture f;
        QList<qint64> ids;
        for (int i = 0; i < 9; ++i)
            ids << f.add(QStringLiteral("p%1").arg(i));
        const qint64 x = breaker == QLatin1String("quick")
            ? f.addAs(QStringLiteral("x"), Origin::Quick)
            : f.add(QStringLiteral("x"));
        for (int i = 9; i < 15; ++i)
            ids << f.add(QStringLiteral("p%1").arg(i));
        QVERIFY(f.queue.engineActivate(ids[0])); // rows 0 to 3 stay; then 5, x, 6
        settle();
        if (breaker == QLatin1String("held"))
            QVERIFY(f.queue.setHeld({ x }, true, f.queue.view()).ok());
        else if (breaker == QLatin1String("blocked"))
            QVERIFY(f.queue.engineBlock(x, { QStringLiteral("resources"), {} }, Lifecycle::Queued));
        else if (breaker == QLatin1String("postNow"))
            QVERIFY(f.queue.postNow(x, f.queue.view()).ok());
        settle();
        QVERIFY(f.shown().contains(x)); // always seen
        if (breaker == QLatin1String("postNow"))
            return; // placed after the post being sent, among the rows always shown
        QCOMPARE(f.shown().size(), 16);
        for (int row = 0; row < 16; ++row)
            QVERIFY(f.panel->foldSummaryAt(row).isEmpty());
    }

    //! A post folded leaves the selection; a summary row is never selected,
    //! not even by Ctrl+A.
    void aFoldNeverHoldsTheSelection()
    {
        Fixture f;
        QList<qint64> ids;
        for (int i = 0; i < 12; ++i)
            ids << f.add(QStringLiteral("p%1").arg(i));
        f.select({ ids[5] });
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ ids[5] }));
        ids << f.add(QStringLiteral("p12"));
        settle();
        QVERIFY(f.panel->selectedPostIds().isEmpty()); // folded: never a target unseen
        QVERIFY(!f.enabled(QueuePanel::Command::Hold));
        f.panel->table()->selectRow(3); // the summary
        QVERIFY(!f.panel->table()->selectionModel()->isRowSelected(3, {}));
        QVERIFY(f.panel->selectedPostIds().isEmpty());
        f.panel->table()->setFocus();
        QTest::keyClick(f.panel->table(), Qt::Key_A, Qt::ControlModifier);
        settle();
        QVERIFY(!f.panel->table()->selectionModel()->isRowSelected(3, {}));
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ ids[0], ids[1], ids[2] }));
    }

    //! Enter on a summary row, a click on it or its menu shows the run, which
    //! stays shown while its posts are queued.
    void aFoldIsShownByKeyClickOrMenu()
    {
        {
            Fixture f;
            QList<qint64> ids;
            for (int i = 0; i < 13; ++i)
                ids << f.add(QStringLiteral("p%1").arg(i));
            settle();
            QCOMPARE(f.shown().size(), 4);
            f.panel->table()->selectionModel()->setCurrentIndex(f.model()->index(3, 1),
                                                                QItemSelectionModel::NoUpdate);
            QTest::keyClick(f.panel->table(),
                            Qt::Key_Plus,
                            Qt::ShiftModifier); // as AZERTY types it
            settle();
            QCOMPARE(f.shown().size(), 13);
            QVERIFY(f.panel->table()->dragEnabled());
            f.add(QStringLiteral("p13")); // joins the run shown: shown too
            settle();
            QCOMPARE(f.shown().size(), 14);
        }
        {
            Fixture f;
            QList<qint64> ids;
            for (int i = 0; i < 13; ++i)
                ids << f.add(QStringLiteral("p%1").arg(i));
            f.panel->resize(860, 600);
            f.panel->show();
            settle();
            f.select({ ids[0] }); // what a double click would open, were it let through
            QSignalSpy edits(f.panel.get(), &QueuePanel::editRequested);
            QTableView *table = f.panel->table();
            // A double click as Qt delivers it: press, release, then a double
            // click event in place of the second press, and a release. With
            // Ctrl, which keeps the selection the summary row does not join;
            // on the rank, the one cell the summary and the shown post share.
            const QPoint at(table->columnViewportPosition(0) + 8,
                            table->rowViewportPosition(3) + table->rowHeight(3) / 2);
            QTest::mousePress(table->viewport(), Qt::LeftButton, Qt::ControlModifier, at);
            QTest::mouseRelease(table->viewport(), Qt::LeftButton, Qt::ControlModifier, at);
            QMouseEvent again(QEvent::MouseButtonDblClick,
                              QPointF(at),
                              QPointF(table->viewport()->mapToGlobal(at)),
                              Qt::LeftButton,
                              Qt::LeftButton,
                              Qt::ControlModifier);
            QApplication::sendEvent(table->viewport(), &again);
            QTest::mouseRelease(table->viewport(), Qt::LeftButton, Qt::ControlModifier, at);
            settle();
            QCOMPARE(f.shown().size(), 13); // shown by its click
            QCOMPARE(edits.count(), 0);     // and its double click opens nothing
            // Later, a double click on a post opens it, as it always did.
            QTest::qWait(QApplication::doubleClickInterval() + 50);
            const QPoint post = table->visualRect(f.model()->index(1, 1)).center();
            QTest::mouseClick(table->viewport(), Qt::LeftButton, {}, post);
            QTest::mouseDClick(table->viewport(), Qt::LeftButton, {}, post);
            settle();
            QCOMPARE(edits.count(), 1);
        }
        {
            Fixture f;
            QList<qint64> ids;
            for (int i = 0; i < 13; ++i)
                ids << f.add(QStringLiteral("p%1").arg(i));
            settle();
            QTableView *table = f.panel->table();
            QTimer pick;
            connect(&pick, &QTimer::timeout, this, [&] {
                auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
                if (!menu)
                    return;
                for (QAction *action : menu->actions())
                    if (action->text() == QStringLiteral("Show and select them"))
                        action->trigger();
                menu->close();
            });
            pick.start(5);
            emit table->customContextMenuRequested(
                table->visualRect(f.model()->index(3, 1)).center());
            pick.stop();
            settle();
            QCOMPARE(f.shown().size(), 13);
            QCOMPARE(f.panel->selectedPostIds(), ids.mid(3));
        }
    }

    //! A search shows the posts it finds, folded or not.
    void aSearchShowsFoldedPostsDirectly()
    {
        Fixture f;
        QList<qint64> ids;
        for (int i = 0; i < 13; ++i)
            ids << f.add(QStringLiteral("post-%1").arg(i, 2, 10, QLatin1Char('0')));
        settle();
        QCOMPARE(f.shown().size(), 4);
        f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"))
            ->setText(QStringLiteral("post-09"));
        settle();
        QCOMPARE(f.shown(), (QList<qint64>{ ids[9] }));
        for (int row = 0; row < 13; ++row)
            QVERIFY(f.panel->foldSummaryAt(row).isEmpty());
        f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"))->clear();
        settle();
        QCOMPARE(f.shown().size(), 4); // folded again
    }

    //! Up and Down step over a folded run whole: its posts keep their order.
    void upAndDownStepOverAFold()
    {
        Fixture f;
        QList<qint64> ids;
        for (int i = 0; i < 13; ++i)
            ids << f.add(QStringLiteral("p%1").arg(i));
        const qint64 x = f.addAs(QStringLiteral("x"), Origin::Quick);
        settle();
        QCOMPARE(f.shown().size(), 5); // three, the summary, x
        f.select({ x });
        f.panel->trigger(QueuePanel::Command::Up);
        settle();
        QList<qint64> above = ids.mid(0, 3);
        above << x << ids.mid(3);
        QCOMPARE(f.queue.order(), above);
        QVERIFY(f.panel->foldSummaryAt(4).contains(QStringLiteral("10 posts"))); // still one run
        f.select({ x });
        f.panel->trigger(QueuePanel::Command::Down);
        settle();
        QList<qint64> below = ids;
        below << x;
        QCOMPARE(f.queue.order(), below);
    }

    //! A command left open on a post that folds meanwhile does nothing to it:
    //! its row now sums up the run (139.1).
    void aCommandOpenOnAPostFoldedMeanwhileDoesNothing()
    {
        // Rank 4 becomes the summary; rank 5 is folded behind it (140.2).
        for (const int rank : { 4, 5 })
            for (const QueuePanel::Command command :
                 { QueuePanel::Command::Hold, QueuePanel::Command::Edit }) {
                Fixture f;
                QList<qint64> ids;
                for (int i = 0; i < 12; ++i)
                    ids << f.add(QStringLiteral("p%1").arg(i));
                f.select({ ids[rank - 1] });
                QSignalSpy edits(f.panel.get(), &QueuePanel::editRequested);
                QTableView *table = f.panel->table();
                QTimer pick;
                connect(&pick, &QTimer::timeout, this, [&] {
                    auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
                    if (!menu)
                        return;
                    pick.stop();
                    f.queue.submit(makeOptions(QStringLiteral("p12")), Origin::Auto);
                    settle(); // ids[3]'s row now sums up the run
                    f.panel->action(command)->trigger();
                    menu->close();
                });
                pick.start(5);
                emit table->customContextMenuRequested(
                    table->visualRect(f.model()->index(rank - 1, 1)).center());
                settle();
                QVERIFY(f.panel->foldSummaryAt(3).contains(QStringLiteral("10 posts")));
                QVERIFY(!f.queue.find(ids[rank - 1])->held);
                QCOMPARE(edits.count(), 0);
                QVERIFY2(f.panel->lastMessage().contains(QStringLiteral("folded meanwhile")),
                         qPrintable(f.panel->lastMessage()));
            }
    }

    //! On a summary row, Enter and Space do nothing, held down or with Shift:
    //! never acting on a selection the row is not (139.2, 145).
    void keysOnASummaryRowNeverActOnTheSelection_data()
    {
        QTest::addColumn<int>("key");
        QTest::addColumn<int>("modifiers");
        QTest::newRow("Space") << int(Qt::Key_Space) << int(Qt::NoModifier);
        QTest::newRow("Enter") << int(Qt::Key_Return) << int(Qt::NoModifier);
        QTest::newRow("Shift+Enter") << int(Qt::Key_Return) << int(Qt::ShiftModifier);
        QTest::newRow("Delete") << int(Qt::Key_Delete) << int(Qt::NoModifier); // 146.1
        QTest::newRow("F2") << int(Qt::Key_F2) << int(Qt::NoModifier);
        QTest::newRow("keypad Delete") << int(Qt::Key_Delete) << int(Qt::KeypadModifier); // 147.1
        QTest::newRow("keypad Enter") << int(Qt::Key_Enter) << int(Qt::KeypadModifier);   // 158
    }

    void keysOnASummaryRowNeverActOnTheSelection()
    {
        QFETCH(int, key);
        QFETCH(int, modifiers);
        Fixture f;
        QList<qint64> ids;
        for (int i = 0; i < 14; ++i)
            ids << f.add(QStringLiteral("p%1").arg(i));
        QVERIFY(f.queue.engineActivate(ids[0])); // rows 0 to 3 stay, then a run of 10
        QVERIFY(
            f.queue.engineBlock(ids[2], { QStringLiteral("resources"), {} }, Lifecycle::Queued));
        settle();
        QSignalSpy resolves(f.panel.get(), &QueuePanel::resolveRequested);
        QSignalSpy edits(f.panel.get(), &QueuePanel::editRequested);
        f.panel->show();
        f.panel->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(f.panel.get()));
        f.select({ ids[2] }); // held by Space, resolved by Enter, posted next by Shift+Enter,
                              // removed by Delete, opened by F2
        QVERIFY(f.enabled(QueuePanel::Command::Hold) && f.enabled(QueuePanel::Command::Resolve));
        QTableView *table = f.panel->table();
        table->setFocus();
        table->selectionModel()->setCurrentIndex(f.model()->index(4, 1),
                                                 QItemSelectionModel::NoUpdate);
        const QList<qint64> order = f.queue.order();
        const auto mods = Qt::KeyboardModifiers(modifiers);
        const QString text = key == Qt::Key_Space ? QStringLiteral(" ")
            : key == Qt::Key_Return               ? QStringLiteral("\r")
                                                  : QString();
        QTest::keyPress(table, Qt::Key(key), mods);
        for (int i = 0; i < 3; ++i) // held down
            if (!qt_sendShortcutOverrideEvent(table, 0, key, mods, text, true, 1)) {
                QKeyEvent repeat(QEvent::KeyPress, key, mods, text, true);
                QApplication::sendEvent(table, &repeat);
            }
        QTest::keyRelease(table, Qt::Key(key), mods);
        settle();
        QCOMPARE(f.shown().size(), 5); // still folded
        QVERIFY(!f.queue.find(ids[2])->held);
        QCOMPARE(resolves.count(), 0);
        QCOMPARE(edits.count(), 0);
        QCOMPARE(f.queue.order(), order);
    }

    //! A key held down while a menu opens chooses nothing in it: only a key
    //! pressed for the menu does (141.1).
    void aHeldKeyNeverChoosesInAMenu()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue.engineBlock(a, { QStringLiteral("resources"), {} }, Lifecycle::Queued));
        f.select({ a });
        QVERIFY(f.enabled(QueuePanel::Command::Resolve));
        QSignalSpy resolves(f.panel.get(), &QueuePanel::resolveRequested);
        QTableView *table = f.panel->table();
        for (const bool repeated : { true, false }) {
            QTimer pick;
            connect(&pick, &QTimer::timeout, this, [&] {
                auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
                if (!menu)
                    return;
                pick.stop();
                const auto closing = qScopeGuard([menu] { menu->close(); });
                menu->setActiveAction(f.panel->action(QueuePanel::Command::Resolve));
                QKeyEvent enter(QEvent::KeyPress,
                                Qt::Key_Return,
                                Qt::NoModifier,
                                QStringLiteral("\\r"),
                                repeated);
                QApplication::sendEvent(menu, &enter);
            });
            pick.start(5);
            emit table->customContextMenuRequested(
                table->visualRect(f.model()->index(0, 1)).center());
            settle();
            QCOMPARE(resolves.count(), repeated ? 0 : 1); // a fresh press, the witness
        }
    }

    //! A key held down holds nothing more, a menu open or not: a command fires
    //! once per keystroke (142.1, 145).
    void aHeldKeyNeverHoldsUnderAMenu()
    {
        Fixture f;
        QList<qint64> ids;
        for (int i = 0; i < 3; ++i)
            ids << f.add(QStringLiteral("p%1").arg(i));
        f.panel->show();
        f.panel->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(f.panel.get()));
        f.select({ ids[0] });
        QVERIFY(f.enabled(QueuePanel::Command::Hold));
        QTableView *table = f.panel->table();
        table->setFocus();
        QTimer pick;
        connect(&pick, &QTimer::timeout, this, [&] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu)
                return;
            pick.stop();
            const auto closing = qScopeGuard([menu] { menu->close(); });
            QFocusEvent popup(QEvent::FocusOut, Qt::PopupFocusReason);
            QApplication::sendEvent(table, &popup);
            for (int i = 0; i < 3; ++i)
                if (!qt_sendShortcutOverrideEvent(table,
                                                  0,
                                                  Qt::Key_Space,
                                                  {},
                                                  QStringLiteral(" "),
                                                  true,
                                                  1)) {
                    QKeyEvent repeat(QEvent::KeyPress,
                                     Qt::Key_Space,
                                     Qt::NoModifier,
                                     QStringLiteral(" "),
                                     true);
                    QApplication::sendEvent(menu, &repeat);
                }
        });
        pick.start(5);
        emit table->customContextMenuRequested(table->visualRect(f.model()->index(0, 1)).center());
        settle();
        QVERIFY(!f.queue.find(ids[0])->held);
    }

    //! The Move submenu is a menu of its own: a held key chooses nothing in it
    //! either (142.2).
    void aHeldKeyNeverChoosesInTheMoveMenu()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        f.select({ c });
        QVERIFY(f.enabled(QueuePanel::Command::Top));
        QTableView *table = f.panel->table();
        for (const bool repeated : { true, false }) {
            QTimer pick;
            connect(&pick, &QTimer::timeout, this, [&] {
                auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
                if (!menu)
                    return;
                pick.stop();
                const auto closing = qScopeGuard([menu] { menu->close(); });
                QMenu *move = nullptr;
                for (QAction *action : menu->actions())
                    if (action->menu())
                        move = action->menu();
                QVERIFY(move);
                move->setActiveAction(f.panel->action(QueuePanel::Command::Top));
                QKeyEvent enter(QEvent::KeyPress,
                                Qt::Key_Return,
                                Qt::NoModifier,
                                QStringLiteral("\\r"),
                                repeated);
                QApplication::sendEvent(move, &enter);
            });
            pick.start(5);
            emit table->customContextMenuRequested(
                table->visualRect(f.model()->index(2, 1)).center());
            settle();
            QCOMPARE(f.queue.order(),
                     repeated ? (QList<qint64>{ a, b, c })
                              : (QList<qint64>{ c, a, b })); // the witness
            f.select({ c });
        }
    }

    //! A repeat never unfolds: a key held while its row became a summary shows
    //! nothing until pressed for it (146.3).
    void aRepeatNeverUnfolds()
    {
        Fixture f;
        QList<qint64> ids;
        for (int i = 0; i < 12; ++i)
            ids << f.add(QStringLiteral("p%1").arg(i));
        QTableView *table = f.panel->table();
        table->selectionModel()->setCurrentIndex(f.model()->index(3, 1),
                                                 QItemSelectionModel::NoUpdate);
        QTest::keyPress(table, Qt::Key_Right); // an ordinary row: the cursor moves
        f.add(QStringLiteral("p12"));          // the row now sums up a run
        QVERIFY(!f.panel->foldSummaryAt(3).isEmpty());
        QKeyEvent repeat(QEvent::KeyPress, Qt::Key_Right, Qt::NoModifier, QString(), true);
        QApplication::sendEvent(table, &repeat);
        settle();
        QCOMPARE(f.shown().size(), 4); // still folded
        QTest::keyRelease(table, Qt::Key_Right);
        table->selectionModel()->setCurrentIndex(f.model()->index(3, 1),
                                                 QItemSelectionModel::NoUpdate);
        QTest::keyClick(table, Qt::Key_Right); // pressed for it
        settle();
        QCOMPARE(f.shown().size(), 13);
    }

    //! The key that unfolds is one no command uses: held down after unfolding,
    //! its repeats only move the cursor (145).
    void aHeldRightArrowOnlyMovesTheCursor()
    {
        Fixture f;
        QList<qint64> ids;
        for (int i = 0; i < 13; ++i)
            ids << f.add(QStringLiteral("p%1").arg(i));
        f.select({ ids[0] });
        QTableView *table = f.panel->table();
        table->selectionModel()->setCurrentIndex(f.model()->index(3, 1),
                                                 QItemSelectionModel::NoUpdate);
        const QList<qint64> order = f.queue.order();
        QTest::keyPress(table, Qt::Key_Right); // unfolds
        settle();
        QCOMPARE(f.shown().size(), 13);
        QCOMPARE(table->currentIndex().column(), 1);
        for (int i = 0; i < 2; ++i) {
            QKeyEvent repeat(QEvent::KeyPress, Qt::Key_Right, Qt::NoModifier, QString(), true);
            QApplication::sendEvent(table, &repeat);
        }
        QTest::keyRelease(table, Qt::Key_Right);
        QCOMPARE(table->currentIndex().column(), 3); // the cursor, as any arrow's
        QCOMPARE(f.queue.order(), order);
        QVERIFY(!f.queue.find(ids[0])->held);
    }

    //! Files may still be dropped while posts are folded; rows may not move.
    void filesMayBeDroppedOnAFoldedQueue()
    {
        Fixture f;
        for (int i = 0; i < 13; ++i)
            f.add(QStringLiteral("p%1").arg(i));
        settle();
        QVERIFY(!f.panel->foldSummaryAt(3).isEmpty());
        QVERIFY(f.model()->flags(QModelIndex()) & Qt::ItemIsDropEnabled); // 139.3
        QMimeData files;
        files.setUrls({ QUrl::fromLocalFile(QStringLiteral("/tmp/a.bin")) });
        QVERIFY(f.model()->canDropMimeData(&files, Qt::CopyAction, -1, -1, {}));
        std::unique_ptr<QMimeData> rows(f.model()->mimeData({ f.model()->index(0, 0) }));
        QVERIFY(!f.model()->canDropMimeData(rows.get(), Qt::MoveAction, 2, 0, {}));
    }

    //! A run shown stays shown while the posts not restored are looked at (139.4).
    void aRunShownStaysShownAcrossTheOtherList()
    {
        Fixture f;
        for (int i = 0; i < 13; ++i)
            f.add(QStringLiteral("p%1").arg(i));
        const qint64 aside = f.add(QStringLiteral("aside"));
        QVERIFY(f.queue.deferEntries({ aside }).ok());
        settle();
        QCOMPARE(f.shown().size(), 4);
        f.panel->table()->selectionModel()->setCurrentIndex(f.model()->index(3, 1),
                                                            QItemSelectionModel::NoUpdate);
        QTest::keyClick(f.panel->table(), Qt::Key_Right);
        settle();
        QCOMPARE(f.shown().size(), 13);
        f.button(QStringLiteral("queueDomain_deferred"))->click();
        settle();
        f.button(QStringLiteral("queueDomain_session"))->click();
        settle();
        QCOMPARE(f.shown().size(), 13);
    }

    //! The summary's menu shows the run it was opened for, even if a post sent
    //! meanwhile moved where the run begins (139.5).
    void theSummaryMenuShowsItsRunWhereverItBegins()
    {
        Fixture f;
        QList<qint64> ids;
        for (int i = 0; i < 14; ++i)
            ids << f.add(QStringLiteral("p%1").arg(i));
        settle();
        QVERIFY(f.panel->foldSummaryAt(3).contains(QStringLiteral("11 posts")));
        QTableView *table = f.panel->table();
        QTimer pick;
        connect(&pick, &QTimer::timeout, this, [&] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu)
                return;
            pick.stop();
            const auto closing = qScopeGuard([menu] { menu->close(); }); // whatever fails (140.3)
            QVERIFY(f.queue.engineActivate(ids[0])); // the run now begins a row later
            settle();
            for (QAction *action : menu->actions())
                if (action->text() == QStringLiteral("Show them"))
                    action->trigger();
            menu->close();
        });
        pick.start(5);
        emit table->customContextMenuRequested(table->visualRect(f.model()->index(3, 1)).center());
        settle();
        QCOMPARE(f.shown().size(), 14);
    }

    //! More than 200 posts: one summary row, then all of them once shown.
    void aLongQueueFoldsIntoOneRow()
    {
        Fixture f;
        for (int i = 0; i < 230; ++i)
            f.queue.submit(makeOptions(QStringLiteral("auto-%1").arg(i, 3, 10, QLatin1Char('0'))),
                           Origin::Auto);
        settle();
        QCOMPARE(f.shown().size(), 4);
        QVERIFY(f.panel->foldSummaryAt(3).startsWith(QStringLiteral("Auto Posting: 227 posts")));
        const QString shots = qEnvironmentVariable("NGPOST_QUEUE_SHOT_DIR");
        if (!shots.isEmpty()) {
            f.panel->resize(860, 360);
            settle();
            QVERIFY(f.panel->grab().save(shots + "/c7b5-folded.png"));
        }
        f.panel->table()->selectionModel()->setCurrentIndex(f.model()->index(3, 1),
                                                            QItemSelectionModel::NoUpdate);
        if (!shots.isEmpty()) // the current summary row, framed (139.6)
            QVERIFY(f.panel->grab().save(shots + "/c7b5-current.png"));
        QTest::keyClick(f.panel->table(), Qt::Key_Right);
        settle();
        QCOMPARE(f.shown().size(), 230);
        if (!shots.isEmpty())
            QVERIFY(f.panel->grab().save(shots + "/c7b5-shown.png"));
    }
    // --- 200+ posts (lot C7b.7c) -------------------------------------------------------

    //! 250 posts, one sent and one prepared: ticks, a search, a filter, a run
    //! shown and ten changes of the queue stay far under a loose bound; 200 ms
    //! for ten refreshes is a mark in the log, not a check (review 198.4).
    void twoHundredFiftyPostsStayResponsive()
    {
        Fixture f;
        QList<qint64> ids;
        for (int i = 0; i < 250; ++i) // Auto runs, a tab's post every fifty
            ids << f.queue
                       .submit(makeOptions(QStringLiteral("p%1").arg(i, 3, 10, QLatin1Char('0')),
                                           i == 1),
                               i % 50 == 49 ? Origin::Quick : Origin::Auto)
                       .postIds.value(0);
        settle();
        QVERIFY(f.queue.engineActivate(ids[0]));
        QVERIFY(
            f.queue.engineBeginPreparation(ids[1], { QStringLiteral("s"), 1, 0, 0, QString() }));
        settle();
        f.panel->resize(1200, 800); // drawn, as a user sees it
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        const QString folded = f.panel->foldSummaryAt(4);
        QVERIFY2(folded.startsWith(QStringLiteral("Auto Posting: 45 posts")), qPrintable(folded));
        const int shownFolded = static_cast<int>(f.shown().size());
        QElapsedTimer clock;
        qint64 total = 0;
        const auto lap = [&clock, &total](const char *what) {
            const qint64 ms = clock.restart();
            total += ms;
            qInfo("%s: %lld ms", what, ms);
        };
        clock.start();
        for (int i = 1; i <= 10; ++i) {
            emit f.executor.progress(ids[0], i * 5, 1000000, (100 - i * 5) * 100000LL);
            emit f.executor.stepProgress(ids[1], PrepStep::Compress, i * 5);
            QCoreApplication::processEvents();
        }
        lap("20 progress ticks");
        QVERIFY2(f.detail(ids[0]).startsWith(QStringLiteral("50 %")), qPrintable(f.detail(ids[0])));
        QVERIFY2(f.detail(ids[1]).startsWith(QStringLiteral("RAR 50 %")),
                 qPrintable(f.detail(ids[1])));
        auto *search = f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"));
        search->setText(QStringLiteral("p123"));
        QCOMPARE(f.shown(), (QList<qint64>{ ids[123] }));
        search->clear();
        QCOMPARE(f.panel->foldSummaryAt(4), folded); // folded again
        lap("search, cleared");
        f.showOrigin(int(Origin::Quick));
        QCOMPARE(f.shown(), (QList<qint64>{ ids[49], ids[99], ids[149], ids[199], ids[249] }));
        f.showOrigin(-1);
        QCOMPARE(f.panel->foldSummaryAt(4), folded);
        lap("filter, all again");
        f.panel->table()->selectionModel()->setCurrentIndex(f.model()->index(4, 1),
                                                            QItemSelectionModel::NoUpdate);
        QTest::keyClick(f.panel->table(), Qt::Key_Right);
        settle();
        QCOMPARE(f.shown().size(), shownFolded + 44); // its 45 posts, no summary
        lap("a run shown");
        for (int i = 0; i < 10; ++i) { // each one taken in on its own (review 198.4)
            QVERIFY(f.queue.setHeld({ ids[220] }, i % 2 == 0, f.queue.view()).ok());
            settle();
        }
        lap("10 queue changes");
        QVERIFY2(total < 5000, qPrintable(QStringLiteral("%1 ms").arg(total)));

        // Rows found by post id once moved, removed or added (review 198.3).
        QCOMPARE(f.model()->rowOf(ids[5]), 5);
        QVERIFY(f.queue.moveToEdge({ ids[5] }, Edge::Bottom, f.queue.view()).ok());
        settle();
        QCOMPARE(f.model()->rowOf(ids[5]), 249);
        QCOMPARE(f.model()->rowOf(ids[6]), 5);
        QVERIFY(f.queue.engineRetire(ids[6]));
        settle();
        QCOMPARE(f.model()->rowOf(ids[6]), -1);
        QCOMPARE(f.model()->rowOf(ids[7]), 5);
        const qint64 added = f.add(QStringLiteral("added"));
        QCOMPARE(f.model()->rowOf(added), 249);
        QCOMPARE(f.model()->postIdAt(f.model()->rowOf(ids[5])), ids[5]);
        // Another list shown: its own rows (review 198.3).
        QVERIFY(f.queue.deferEntries({ ids[100], ids[200] }).ok());
        settle();
        QCOMPARE(f.model()->rowOf(ids[100]), -1);
        f.model()->setDomain(Domain::Deferred);
        QCOMPARE(f.model()->rowOf(ids[7]), -1);
        QCOMPARE(f.model()->postIdAt(f.model()->rowOf(ids[100])), ids[100]);
        QCOMPARE(f.model()->postIdAt(f.model()->rowOf(ids[200])), ids[200]);
    }

    //! A progress tick draws its row again and nothing else: no filter, fold
    //! or command is worked out again; a change of the queue does it all, the
    //! filter before the commands (reviews 189.4, 198.5).
    void aProgressTickRecomputesNothingElse()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"), true);
        const qint64 c = f.add(QStringLiteral("c"));
        const qint64 d = f.add(QStringLiteral("d"));
        const qint64 e = f.add(QStringLiteral("e"));
        QVERIFY(f.queue.engineActivate(a));
        QVERIFY(f.queue.engineBeginPreparation(b, { QStringLiteral("s"), 1, 0, 0, QString() }));
        settle();
        f.panel->resize(1200, 400);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        f.select({ c });
        QVERIFY(f.enabled(QueuePanel::Command::Edit));
        // What only a filter, a fold or a command update would set right.
        QTableView *table = f.panel->table();
        const int hidden = f.model()->rowOf(c);
        const int spanned = f.model()->rowOf(d);
        PaintWatcher watcher(table->viewport());
        table->setRowHidden(hidden, true);
        table->setSpan(spanned, 0, 1, 2);
        f.panel->action(QueuePanel::Command::Edit)->setEnabled(false);
        // Their own repaint done before any tick: never taken for a tick's
        // (review 199.1).
        settle();
        QVERIFY(watcher.painted.intersects(table->visualRect(f.model()->index(spanned, 0))));
        QSignalSpy changed(f.model(), &QAbstractItemModel::dataChanged);
        const QList<std::function<void()>> ticks{
            [&] { emit f.executor.progress(a, 40, 1000, 60000); },
            [&] { emit f.executor.stepProgress(b, PrepStep::Compress, 30); },
        };
        for (int i = 0; i < ticks.size(); ++i) {
            const qint64 id = i == 0 ? a : b;
            const int row = f.model()->rowOf(id);
            changed.clear();
            watcher.painted = QRegion();
            ticks.at(i)();
            settle();
            QCOMPARE(changed.size(), 1);
            const auto first = changed.at(0).at(0).value<QModelIndex>();
            const auto last = changed.at(0).at(1).value<QModelIndex>();
            QCOMPARE(first, f.model()->index(row, QueueTableModel::StateColumn));
            QCOMPARE(last, f.model()->index(row, QueueTableModel::ProgressColumn));
            QCOMPARE(changed.at(0).at(2).value<QList<int>>(), QueueTableModel::liveRoles());
            // Drawn as the events are taken in, before the time left's
            // timer could move anything (review 199.1).
            const QRect cell = table->visualRect(last);
            QVERIFY(watcher.painted.intersects(cell));
            QVERIFY(table->isRowHidden(hidden));
            QCOMPARE(table->columnSpan(spanned, 0), 2);
            QVERIFY(!f.enabled(QueuePanel::Command::Edit));
        }
        QVERIFY2(f.detail(a).startsWith(QStringLiteral("40 %")), qPrintable(f.detail(a)));
        QVERIFY2(f.detail(b).startsWith(QStringLiteral("RAR 30 %")), qPrintable(f.detail(b)));
        // Nor is a drag held still weighed again: its place stays drawn, only
        // the row ticking is (review 198.2).
        const Dragging drag{ f };
        const std::unique_ptr<QMimeData> dragged = drag.rows({ e });
        drag.hover(dragged.get(), drag.at(d, true));
        settle();
        watcher.painted = QRegion();
        emit f.executor.progress(a, 45, 1000, 55000);
        settle();
        const QRect cell = table->visualRect(
            f.model()->index(f.model()->rowOf(a), QueueTableModel::ProgressColumn));
        QVERIFY(watcher.painted.intersects(cell));
        QVERIFY(!watcher.painted.contains(table->visualRect(f.model()->index(spanned, 1))));
        drag.leave();
        settle();
        // Another post held, the order kept: all is set right again.
        QVERIFY(f.queue.setHeld({ e }, true, f.queue.view()).ok());
        settle();
        QVERIFY(!table->isRowHidden(hidden));
        QCOMPARE(table->columnSpan(spanned, 0), 1);
        QVERIFY(f.enabled(QueuePanel::Command::Edit));
    }

    // --- filters and search (lot C7b.2) ------------------------------------------------

    //! One origin at a time, counted over the whole session; the attention
    //! chips show only when there is something to see, and combine with it.
    void originsAndChipsFilterAndCount()
    {
        Fixture f;
        const qint64 a = f.addAs(QStringLiteral("a"), Origin::Auto);
        const qint64 b = f.addAs(QStringLiteral("b"), Origin::Quick);
        const qint64 c = f.addAs(QStringLiteral("c"), Origin::Drop);
        const qint64 d = f.addAs(QStringLiteral("d"), Origin::Auto);
        const qint64 e = f.addAs(QStringLiteral("e"), Origin::Auto);
        QVERIFY(!f.button(QStringLiteral("queueBlockedChip"))->isVisibleTo(f.panel.get()));
        QVERIFY(f.queue.engineBlock(d, { QStringLiteral("resources"), {} }, Lifecycle::Queued));
        QVERIFY(f.queue.setHeld({ e }, true, f.queue.view()).ok());
        settle();
        QCOMPARE(f.originText(-1), QStringLiteral("All the posts (5)"));
        QCOMPARE(f.originText(int(Origin::Quick)), QStringLiteral("By hand (1)"));
        QCOMPARE(f.originText(int(Origin::Auto)), QStringLiteral("Auto Post (3)"));
        QCOMPARE(f.originText(int(Origin::Cli)), QStringLiteral("Command line (0)"));
        QCOMPARE(f.button(QStringLiteral("queueBlockedChip"))->text(), QStringLiteral("1 blocked"));
        QVERIFY(f.button(QStringLiteral("queueBlockedChip"))->isVisibleTo(f.panel.get()));
        QVERIFY(!f.panel->isFiltered());

        f.showOrigin(int(Origin::Quick));
        QCOMPARE(f.shown(), (QList<qint64>{ b }));
        f.showOrigin(int(Origin::Auto));
        QCOMPARE(f.shown(), (QList<qint64>{ a, d, e }));
        f.button(QStringLiteral("queueBlockedChip"))->click();
        QCOMPARE(f.shown(), (QList<qint64>{ d }));
        f.button(QStringLiteral("queueHeldChip"))->click();
        QCOMPARE(f.shown(), (QList<qint64>{ d, e }));
        QVERIFY(f.panel->isFiltered());
        f.showOrigin(-1);
        f.button(QStringLiteral("queueBlockedChip"))->click();
        f.button(QStringLiteral("queueHeldChip"))->click();
        QCOMPARE(f.shown(), (QList<qint64>{ a, b, c, d, e }));
        QVERIFY(!f.panel->isFiltered());
    }

    //! The search reads the name, the sources, the NZB and what the table says;
    //! ranks stay the queue's, and an empty result says so.
    void searchMatchesNamesSourcesNzbAndDiagnostic()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("Alpha"));
        f.add(QStringLiteral("beta"));
        const qint64 c = f.add(QStringLiteral("gamma"));
        QVERIFY(f.queue.engineBlock(c, { QStringLiteral("resources"), {} }, Lifecycle::Queued));
        settle();
        auto *search = f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"));
        QVERIFY(search);
        search->setText(QStringLiteral("ALPHA")); // any case
        QCOMPARE(f.shown(), (QList<qint64>{ a }));
        search->setText(QStringLiteral("gamma.bin")); // a source's name, not its NZB's
        QCOMPARE(f.shown(), (QList<qint64>{ c }));
        search->setText(QStringLiteral("beta.nzb")); // the NZB's
        QCOMPARE(f.shown().size(), 1);
        search->setText(QStringLiteral("temporary space")); // its diagnostic
        QCOMPARE(f.shown(), (QList<qint64>{ c }));
        search->setText(QStringLiteral("a"));
        QCOMPARE(f.shown().size(), 3);
        search->setText(QStringLiteral("mm")); // gamma only: rank 3 shown alone
        QCOMPARE(f.shown(), (QList<qint64>{ c }));
        QCOMPARE(f.model()->index(f.model()->rowOf(c), QueueTableModel::RankColumn).data().toInt(),
                 3);
        const QString shots = qEnvironmentVariable("NGPOST_QUEUE_SHOT_DIR");
        if (!shots.isEmpty())
            QVERIFY(f.panel->grab().save(shots + "/c7b2-search.png"));
        search->setText(QStringLiteral("nothing like it"));
        QVERIFY(f.shown().isEmpty());
        bool said = false;
        for (QLabel *label : f.panel->findChildren<QLabel *>())
            said = said || label->text() == QStringLiteral("· No post matches");
        QVERIFY(said);
        if (!shots.isEmpty())
            QVERIFY(f.panel->grab().save(shots + "/c7b2-empty.png"));
    }

    //! A hidden row leaves the selection for good: clearing the filter does
    //! not bring it back.
    void hiddenRowsLeaveTheSelectionForGood()
    {
        Fixture f;
        const qint64 a = f.addAs(QStringLiteral("a"), Origin::Auto);
        const qint64 b = f.addAs(QStringLiteral("b"), Origin::Quick);
        f.select({ a, b });
        f.showOrigin(int(Origin::Quick));
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b }));
        f.showOrigin(-1);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b }));
    }

    //! Under a filter, positional commands act on the visible targets with
    //! the queue's real ranks.
    void positionalCommandsUseRealRanksAcrossHiddenRows()
    {
        Fixture f;
        const qint64 a = f.addAs(QStringLiteral("a"), Origin::Auto);
        const qint64 b = f.addAs(QStringLiteral("b"), Origin::Quick);
        const qint64 c = f.addAs(QStringLiteral("c"), Origin::Auto);
        f.showOrigin(int(Origin::Auto));
        f.select({ c });
        f.panel->trigger(QueuePanel::Command::Up); // one real rank: above b
        settle();
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, c, b }));
        f.panel->trigger(QueuePanel::Command::Top);
        settle();
        QCOMPARE(f.queue.order(), (QList<qint64>{ c, a, b }));
    }

    //! A filter or a search turns drag and drop off: at the model's door, and
    //! for a drag begun before it.
    void noDragAndDropUnderAFilter()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        std::unique_ptr<QMimeData> rows(f.model()->mimeData({ f.model()->index(0, 0) }));
        f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"))
            ->setText(QStringLiteral("a"));
        QVERIFY(!f.model()->canDropMimeData(rows.get(), Qt::MoveAction, 2, 0, {}));
        QVERIFY(!f.model()->dropMimeData(rows.get(), Qt::MoveAction, 2, 0, {}));
        settle();
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, b }));
        QMimeData files;
        files.setUrls({ QUrl::fromLocalFile(QStringLiteral("/tmp/dropped.bin")) });
        QSignalSpy adding(f.panel.get(), &QueuePanel::addFilesRequested);
        QVERIFY(!f.model()->canDropMimeData(&files, Qt::CopyAction, -1, 0, {}));
        QVERIFY(!f.model()->dropMimeData(&files, Qt::CopyAction, -1, 0, {}));
        QCOMPARE(adding.count(), 0);
        QVERIFY(!f.panel->table()->dragEnabled());
        // "Add files…" stays: it adds at the end of the session.
        f.panel->trigger(QueuePanel::Command::AddFiles);
        QCOMPARE(adding.count(), 1);
        f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"))->clear();
        QVERIFY(f.model()->canDropMimeData(&files, Qt::CopyAction, -1, 0, {}));
        QVERIFY(f.panel->table()->dragEnabled());
    }

    //! The badge's and "Check"'s view: every origin, the blocked posts only.
    void showBlockedIsTheBadgesView()
    {
        Fixture f;
        f.addAs(QStringLiteral("a"), Origin::Auto);
        const qint64 b = f.addAs(QStringLiteral("b"), Origin::Quick);
        QVERIFY(f.queue.engineBlock(b, { QStringLiteral("resources"), {} }, Lifecycle::Queued));
        settle();
        f.showOrigin(int(Origin::Auto));
        f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"))
            ->setText(QStringLiteral("a"));
        f.panel->showBlocked();
        QCOMPARE(f.origins()->currentData().toInt(), -1);
        QVERIFY(f.button(QStringLiteral("queueBlockedChip"))->isChecked());
        QVERIFY(f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"))->text().isEmpty());
        QCOMPARE(f.shown(), (QList<qint64>{ b }));
        const QString shots = qEnvironmentVariable("NGPOST_QUEUE_SHOT_DIR");
        if (!shots.isEmpty())
            QVERIFY(f.panel->grab().save(shots + "/c7b2-blocked.png"));
    }

    //! Ctrl+A under a filter selects the posts shown, never the hidden ones,
    //! which do not come back selected with the filter cleared (review 107.1).
    void selectAllNeverTakesHiddenRows()
    {
        Fixture f;
        f.addAs(QStringLiteral("a"), Origin::Auto);
        const qint64 b = f.addAs(QStringLiteral("b"), Origin::Quick);
        f.addAs(QStringLiteral("c"), Origin::Auto);
        f.showOrigin(int(Origin::Quick));
        f.panel->table()->selectAll();
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b }));
        f.showOrigin(-1);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b }));
    }

    //! A Shift range across a hidden row grows and shrinks as the user moves,
    //! and the hidden row never comes back selected (review 108.1).
    void aShiftRangeShrinksAcrossAHiddenRow()
    {
        Fixture f;
        const qint64 a = f.addAs(QStringLiteral("a"), Origin::Auto);
        f.addAs(QStringLiteral("x"), Origin::Quick);
        const qint64 b = f.addAs(QStringLiteral("b"), Origin::Auto);
        f.showOrigin(int(Origin::Auto));
        f.panel->show();
        f.panel->activateWindow();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        table->setFocus();
        table->setCurrentIndex(f.model()->index(f.model()->rowOf(a), QueueTableModel::PostColumn));
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a }));
        QTest::keyClick(table, Qt::Key_Down, Qt::ShiftModifier);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, b }));
        QTest::keyClick(table, Qt::Key_Up, Qt::ShiftModifier);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a }));
        QTest::keyClick(table, Qt::Key_Down, Qt::ShiftModifier);
        f.showOrigin(-1); // x shown again, unselected
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, b }));
    }

    //! A row shown again in the middle of a Shift range, as its post changes,
    //! is not selected, and the range still shrinks (review 109.1).
    void aRowShownDuringAShiftRangeStaysOut()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 x = f.add(QStringLiteral("x"));
        const qint64 b = f.add(QStringLiteral("b"));
        for (qint64 id : { a, b })
            QVERIFY(
                f.queue.engineBlock(id, { QStringLiteral("resources"), {} }, Lifecycle::Queued));
        settle();
        f.panel->showBlocked(); // x hidden
        f.panel->show();
        f.panel->activateWindow();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        table->setFocus();
        table->setCurrentIndex(f.model()->index(f.model()->rowOf(a), QueueTableModel::PostColumn));
        QTest::keyClick(table, Qt::Key_Down, Qt::ShiftModifier);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, b }));
        QVERIFY(f.queue.engineBlock(x, { QStringLiteral("resources"), {} }, Lifecycle::Queued));
        settle(); // x shown, between them
        QVERIFY(!table->isRowHidden(f.model()->rowOf(x)));
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, b }));
        QTest::keyClick(table, Qt::Key_Up, Qt::ShiftModifier);
        QTest::keyClick(table, Qt::Key_Up, Qt::ShiftModifier);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a }));
    }

    //! A post hidden as it changes (released under "Held") does not come back
    //! selected when the user clears the filter (review 110.1); meanwhile the
    //! commands follow the one target left (110.2).
    void aPostHiddenAsItChangesLeavesTheSelectionWithTheFilter()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        QVERIFY(f.queue.setHeld({ a, b }, true, f.queue.view()).ok());
        settle();
        f.button(QStringLiteral("queueHeldChip"))->click();
        f.select({ a, b });
        QVERIFY(!f.panel->action(QueuePanel::Command::Edit)->isEnabled());
        QVERIFY(f.queue.setHeld({ a }, false, f.queue.view()).ok()); // released: hidden
        settle();
        QVERIFY(f.panel->table()->isRowHidden(f.model()->rowOf(a)));
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b }));
        QVERIFY(f.panel->action(QueuePanel::Command::Edit)->isEnabled()); // one target
        f.button(QStringLiteral("queueHeldChip"))->click();               // cleared by the user
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b }));
    }

    //! A post hidden as it changes leaves the selection at once: shown again
    //! by a later change, it is not selected (review 111.1).
    void aPostShownAgainAsItChangesDoesNotComeBackSelected()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue.engineBlock(a, { QStringLiteral("resources"), {} }, Lifecycle::Queued));
        settle();
        f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"))
            ->setText(QStringLiteral("temporary space"));
        f.select({ a });
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a }));
        QVERIFY(f.queue.engineUnblock(a, QStringLiteral("resources")));
        settle(); // hidden: no longer matches
        QVERIFY(f.panel->table()->isRowHidden(f.model()->rowOf(a)));
        QVERIFY(f.queue.engineBlock(a, { QStringLiteral("resources"), {} }, Lifecycle::Queued));
        settle(); // shown again
        QVERIFY(!f.panel->table()->isRowHidden(f.model()->rowOf(a)));
        QVERIFY(f.panel->selectedPostIds().isEmpty());
    }

    //! A selected row hidden in the middle of a Shift range leaves it, and
    //! the range still shrinks as the user moves back (reviews 108.1, 111.1).
    void aRowHiddenMidShiftRangeLetsTheRangeShrink()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 x = f.add(QStringLiteral("x"));
        const qint64 b = f.add(QStringLiteral("b"));
        QVERIFY(f.queue.setHeld({ a, x, b }, true, f.queue.view()).ok());
        settle();
        f.button(QStringLiteral("queueHeldChip"))->click();
        f.panel->show();
        f.panel->activateWindow();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        table->setFocus();
        table->setCurrentIndex(f.model()->index(f.model()->rowOf(a), QueueTableModel::PostColumn));
        QTest::keyClick(table, Qt::Key_Down, Qt::ShiftModifier);
        QTest::keyClick(table, Qt::Key_Down, Qt::ShiftModifier);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, x, b }));
        QVERIFY(f.queue.setHeld({ x }, false, f.queue.view()).ok());
        settle(); // x released: hidden, out of the selection
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, b }));
        QTest::keyClick(table, Qt::Key_Up, Qt::ShiftModifier);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a }));
    }

    //! A Shift range whose anchor the filter hides shrinks from the nearest
    //! shown row, never from the top of the table (review 112.1).
    void aShiftRangeWhoseAnchorIsHiddenShrinksFromItsNeighbour()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 x = f.add(QStringLiteral("x"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.setHeld({ a, x, b, c }, true, f.queue.view()).ok());
        settle();
        f.button(QStringLiteral("queueHeldChip"))->click();
        f.panel->show();
        f.panel->activateWindow();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        table->setFocus();
        table->setCurrentIndex(f.model()->index(f.model()->rowOf(x), QueueTableModel::PostColumn));
        QTest::keyClick(table, Qt::Key_Down, Qt::ShiftModifier);
        QTest::keyClick(table, Qt::Key_Down, Qt::ShiftModifier);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ x, b, c }));
        QVERIFY(f.queue.setHeld({ x }, false, f.queue.view()).ok());
        settle(); // its anchor hidden
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b, c }));
        // Outside a selection move a hidden row keeps its empty place: no
        // repaint walk, nothing shown to accessibility at another's place (113).
        QVERIFY(table->visualRect(f.model()->index(f.model()->rowOf(x), 1)).isEmpty());
        QTest::keyClick(table, Qt::Key_Up, Qt::ShiftModifier);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b })); // never a
    }

    //! A row the filter hides while the mouse drags a selection: the post
    //! sliding to where it was pressed never joins the range, which runs from
    //! the pressed post's neighbour (reviews 114.1, 118).
    void aDragSelectionNeverTakesARowThatSlidUnderThePointer()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 x = f.add(QStringLiteral("x"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.setHeld({ a, b, x, c }, true, f.queue.view()).ok());
        settle();
        f.button(QStringLiteral("queueHeldChip"))->click();
        f.panel->resize(800, 320);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        auto centre = [&](qint64 id) {
            return table
                ->visualRect(f.model()->index(f.model()->rowOf(id), QueueTableModel::PostColumn))
                .center();
        };
        const QPoint onB = centre(b);
        const QPoint pressedAt = centre(x);
        QTest::mousePress(table->viewport(), Qt::LeftButton, {}, pressedAt);
        QTest::mouseMove(table->viewport(), centre(a));
        QVERIFY(f.queue.setHeld({ x }, false, f.queue.view()).ok());
        settle(); // x released: hidden at once, c slides where it was pressed
        QVERIFY(table->isRowHidden(f.model()->rowOf(x)));
        QCOMPARE(centre(c), pressedAt);
        QTest::mouseMove(table->viewport(), onB);
        QTest::mouseRelease(table->viewport(), Qt::LeftButton, {}, onB);
        settle();
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b })); // never c
    }

    //! A row the queue removes while the mouse drags a selection: the range
    //! still runs from the pressed post, wherever it moved, never from the
    //! post that slid to where it was pressed (reviews 115.2, 118).
    void aDragSelectionRunsFromThePressedPost()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 x = f.add(QStringLiteral("x"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        // Every row shown, reordering off: the mouse selects (116.2).
        f.showOrigin(int(Origin::Auto));
        f.panel->resize(800, 320);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        auto centre = [&](qint64 id) {
            return table
                ->visualRect(f.model()->index(f.model()->rowOf(id), QueueTableModel::PostColumn))
                .center();
        };
        const QPoint onX = centre(x);
        QTest::mousePress(table->viewport(), Qt::LeftButton, {}, onX);
        QTest::mouseMove(table->viewport(), centre(c));
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ x, b, c }));
        QVERIFY(f.queue.remove({ a }, RemovePolicy::Default, f.queue.view()).ok()); // a ended
        settle(); // the rows move up at once: b now where x was pressed
        QCOMPARE(f.model()->rowCount(), 3);
        QCOMPARE(centre(b), onX);
        const QPoint onXNow = centre(x);
        QTest::mouseMove(table->viewport(), onXNow); // back on x, where it is now
        QTest::mouseRelease(table->viewport(), Qt::LeftButton, {}, onXNow);
        settle();
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ x }));
    }

    // --- mouse selection while the queue changes (review 119) ---------------------

    //! Sends a mouse event to the table, buttons and keys as given.
    static void mouseOn(QTableView *table,
                        QEvent::Type type,
                        const QPoint &at,
                        Qt::MouseButtons buttons,
                        Qt::KeyboardModifiers keys = {})
    {
        const Qt::MouseButton button = type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton;
        QMouseEvent event(type, at, table->viewport()->mapToGlobal(at), button, buttons, keys);
        QApplication::sendEvent(table->viewport(), &event);
    }
    static QPoint centreOf(const Fixture &f, qint64 id)
    {
        return f.panel->table()
            ->visualRect(f.model()->index(f.model()->rowOf(id), QueueTableModel::PostColumn))
            .center();
    }

    //! Past an anchor the filter hid, the range starts from its neighbour on
    //! the pointer's side, never the other one (119.1).
    void aDragPastAHiddenAnchorStartsOnThePointersSide()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 x = f.add(QStringLiteral("x"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.setHeld({ a, x, b, c }, true, f.queue.view()).ok());
        settle();
        f.button(QStringLiteral("queueHeldChip"))->click();
        f.panel->resize(800, 320);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        mouseOn(table, QEvent::MouseButtonPress, centreOf(f, x), Qt::LeftButton);
        mouseOn(table, QEvent::MouseMove, centreOf(f, a), Qt::LeftButton);
        QVERIFY(f.queue.setHeld({ x }, false, f.queue.view()).ok());
        settle();                                                          // x hidden
        mouseOn(table, QEvent::MouseMove, centreOf(f, b), Qt::LeftButton); // straight to b
        mouseOn(table, QEvent::MouseButtonRelease, centreOf(f, b), Qt::NoButton);
        settle();
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b }));
        Q_UNUSED(c)
    }

    //! A Shift drag starts where the keyboard was, as Qt's Shift anchor (119.2).
    void aShiftDragStartsWhereTheKeyboardWas()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        const qint64 d = f.add(QStringLiteral("d"));
        f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"))
            ->setText(QStringLiteral("ngpost")); // every row, reordering off
        f.panel->resize(800, 320);
        f.panel->show();
        f.panel->activateWindow();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        table->setFocus();
        mouseOn(table, QEvent::MouseButtonPress, centreOf(f, a), Qt::LeftButton);
        mouseOn(table, QEvent::MouseButtonRelease, centreOf(f, a), Qt::NoButton);
        QTest::keyClick(table, Qt::Key_Down); // on b
        QTest::mousePress(table->viewport(), Qt::LeftButton, Qt::ShiftModifier, centreOf(f, c));
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b, c }));
        QTest::mouseMove(table->viewport(), centreOf(f, d));
        QTest::mouseRelease(table->viewport(), Qt::LeftButton, Qt::ShiftModifier, centreOf(f, d));
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b, c, d }));
    }

    //! A Ctrl drag keeps what was selected before it, even when a row it took
    //! is hidden meanwhile (119.3).
    void aCtrlDragKeepsTheEarlierSelectionWhenARowHides()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 m = f.add(QStringLiteral("m"));
        const qint64 x = f.add(QStringLiteral("x"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.setHeld({ a, m, x, b, c }, true, f.queue.view()).ok());
        settle();
        f.button(QStringLiteral("queueHeldChip"))->click();
        f.panel->resize(800, 320);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        f.select({ a });
        mouseOn(table,
                QEvent::MouseButtonPress,
                centreOf(f, x),
                Qt::LeftButton,
                Qt::ControlModifier);
        mouseOn(table, QEvent::MouseMove, centreOf(f, b), Qt::LeftButton, Qt::ControlModifier);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, x, b }));
        QVERIFY(f.queue.setHeld({ x }, false, f.queue.view()).ok());
        settle(); // x hidden in the middle of the drag
        mouseOn(table, QEvent::MouseMove, centreOf(f, c), Qt::LeftButton, Qt::ControlModifier);
        mouseOn(table,
                QEvent::MouseButtonRelease,
                centreOf(f, c),
                Qt::NoButton,
                Qt::ControlModifier);
        settle();
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, b, c }));
        QCOMPARE(table->selectionModel()->selectedRows().size(), 3); // x out, for good
        Q_UNUSED(m)
    }

    //! Hidden in the middle of a drag (its window minimized), the table stops
    //! selecting: a row hidden afterwards leaves the selection at once (119.4).
    void hidingTheTableStopsItsDragSelection()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.setHeld({ a, b, c }, true, f.queue.view()).ok());
        settle();
        f.button(QStringLiteral("queueHeldChip"))->click();
        f.panel->resize(800, 320);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        mouseOn(table, QEvent::MouseButtonPress, centreOf(f, a), Qt::LeftButton);
        mouseOn(table, QEvent::MouseMove, centreOf(f, c), Qt::LeftButton);
        QVERIFY(f.queue.setHeld({ b }, false, f.queue.view()).ok());
        settle(); // b hidden in the middle of the drag: left for its end
        QCOMPARE(table->selectionModel()->selectedRows().size(), 3);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, c })); // no target meanwhile
        f.panel->hide(); // no release will come: the drag ends here (120.3)
        QCOMPARE(table->selectionModel()->selectedRows().size(), 2);
    }

    //! A post hidden and shown again during a drag does not come back selected
    //! at its end, nor is it a target meanwhile (120.1).
    void aPostHiddenAndShownDuringADragLeavesTheSelection()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.setHeld({ a, b, c }, true, f.queue.view()).ok());
        settle();
        f.button(QStringLiteral("queueHeldChip"))->click();
        f.panel->resize(800, 320);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        mouseOn(table, QEvent::MouseButtonPress, centreOf(f, a), Qt::LeftButton);
        mouseOn(table, QEvent::MouseMove, centreOf(f, c), Qt::LeftButton);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, b, c }));
        QVERIFY(f.queue.setHeld({ b }, false, f.queue.view()).ok());
        settle(); // hidden
        QVERIFY(f.queue.setHeld({ b }, true, f.queue.view()).ok());
        settle(); // shown again, before the release
        QVERIFY(!table->isRowHidden(f.model()->rowOf(b)));
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, c })); // no target meanwhile
        QTest::keyPress(table, Qt::Key_Shift); // a modifier alone selects nothing (122.1)
        QTest::keyRelease(table, Qt::Key_Shift);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, c }));
        QTest::keyClick(table, Qt::Key_Down); // c is the last row: nothing moves (123.1)
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, c }));
        mouseOn(table, QEvent::MouseButtonRelease, centreOf(f, c), Qt::NoButton);
        settle();
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, c }));
        QCOMPARE(table->selectionModel()->selectedRows().size(), 2);
    }

    //! A post dropped from a drag stays out of it whatever resets Qt's drag
    //! (another row leaving the queue), even shown again (121.1).
    void aDroppedPostStaysOutWhenAnotherRowLeaves()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        const qint64 d = f.add(QStringLiteral("d"));
        const qint64 x = f.add(QStringLiteral("x"));
        QVERIFY(f.queue.setHeld({ a, b, c, d, x }, true, f.queue.view()).ok());
        settle();
        f.button(QStringLiteral("queueHeldChip"))->click();
        f.panel->resize(800, 360);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        mouseOn(table, QEvent::MouseButtonPress, centreOf(f, a), Qt::LeftButton);
        mouseOn(table, QEvent::MouseMove, centreOf(f, c), Qt::LeftButton);
        QVERIFY(f.queue.setHeld({ b }, false, f.queue.view()).ok());
        settle(); // b hidden: dropped
        QVERIFY(f.queue.remove({ x }, RemovePolicy::Default, f.queue.view()).ok());
        settle(); // another row leaves: Qt resets its drag state
        QVERIFY(f.queue.setHeld({ b }, true, f.queue.view()).ok());
        settle(); // b shown again
        mouseOn(table, QEvent::MouseMove, centreOf(f, d), Qt::LeftButton);
        QCOMPARE(table->selectionModel()->selectedRows().size(), 3); // never b again
        mouseOn(table, QEvent::MouseButtonRelease, centreOf(f, d), Qt::NoButton);
        settle();
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, c, d }));
        // A fresh click may select it again.
        mouseOn(table, QEvent::MouseButtonPress, centreOf(f, b), Qt::LeftButton);
        mouseOn(table, QEvent::MouseButtonRelease, centreOf(f, b), Qt::NoButton);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b }));
    }

    //! Its anchor gone from the queue, a Shift drag extends from where Qt moved
    //! it: the current row (121.2).
    void aShiftDragWhoseAnchorLeftExtendsFromTheCurrentRow()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        const qint64 d = f.add(QStringLiteral("d"));
        const qint64 e = f.add(QStringLiteral("e"));
        const qint64 g = f.add(QStringLiteral("g"));
        f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"))
            ->setText(QStringLiteral("ngpost")); // every row, reordering off
        f.panel->resize(800, 400);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        mouseOn(table, QEvent::MouseButtonPress, centreOf(f, a), Qt::LeftButton);
        mouseOn(table, QEvent::MouseButtonRelease, centreOf(f, a), Qt::NoButton);
        QVERIFY(f.queue.remove({ a }, RemovePolicy::Default, f.queue.view()).ok());
        settle(); // Qt moves the current row and its anchor to b
        QTest::mousePress(table->viewport(), Qt::LeftButton, Qt::ShiftModifier, centreOf(f, d));
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b, c, d }));
        QTest::mouseMove(table->viewport(), centreOf(f, e));
        QTest::mouseRelease(table->viewport(), Qt::LeftButton, Qt::ShiftModifier, centreOf(f, e));
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b, c, d, e }));
        // The next Shift gesture keeps that anchor, as Qt does (122.2).
        QTest::mousePress(table->viewport(), Qt::LeftButton, Qt::ShiftModifier, centreOf(f, d));
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b, c, d }));
        QTest::mouseMove(table->viewport(), centreOf(f, g));
        QTest::mouseRelease(table->viewport(), Qt::LeftButton, Qt::ShiftModifier, centreOf(f, g));
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b, c, d, e, g }));
    }

    //! The focus taken in the middle of a drag (Ctrl+F) settles it; the drag
    //! that goes on never takes a dropped post back (121.3).
    void aDragGoingOnAfterTheFocusLeftKeepsDroppedPostsOut()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        const qint64 d = f.add(QStringLiteral("d"));
        QVERIFY(f.queue.setHeld({ a, b, c, d }, true, f.queue.view()).ok());
        settle();
        f.button(QStringLiteral("queueHeldChip"))->click();
        f.panel->resize(800, 360);
        f.panel->show();
        f.panel->activateWindow();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        table->setFocus();
        mouseOn(table, QEvent::MouseButtonPress, centreOf(f, a), Qt::LeftButton);
        mouseOn(table, QEvent::MouseMove, centreOf(f, c), Qt::LeftButton);
        QVERIFY(f.queue.setHeld({ b }, false, f.queue.view()).ok());
        settle(); // b hidden: dropped
        f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"))->setFocus();
        QTRY_VERIFY(!table->hasFocus()); // as Ctrl+F does, the button still down
        QVERIFY(f.queue.setHeld({ b }, true, f.queue.view()).ok());
        settle();                                                          // b shown again
        mouseOn(table, QEvent::MouseMove, centreOf(f, d), Qt::LeftButton); // the drag goes on
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, c, d }));
        QCOMPARE(table->selectionModel()->selectedRows().size(), 3); // b not taken back
        mouseOn(table, QEvent::MouseButtonRelease, centreOf(f, d), Qt::NoButton);
        settle();
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, c, d }));
    }

    //! A key that only moves the current row (Ctrl+arrow) is no new selection:
    //! a dropped post stays out; Ctrl+A asks for every row, it is (124.2, 124.3).
    void onlyKeysThatSelectTakeDroppedPostsBack()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        const qint64 d = f.add(QStringLiteral("d"));
        QVERIFY(f.queue.setHeld({ a, b, c, d }, true, f.queue.view()).ok());
        settle();
        f.button(QStringLiteral("queueHeldChip"))->click();
        f.panel->resize(800, 360);
        f.panel->show();
        f.panel->activateWindow();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        table->setFocus();
        mouseOn(table, QEvent::MouseButtonPress, centreOf(f, a), Qt::LeftButton);
        mouseOn(table, QEvent::MouseMove, centreOf(f, c), Qt::LeftButton);
        QVERIFY(f.queue.setHeld({ b }, false, f.queue.view()).ok());
        settle();
        QVERIFY(f.queue.setHeld({ b }, true, f.queue.view()).ok());
        settle(); // b dropped, shown again
        QTRY_VERIFY(table->hasFocus());
        const QModelIndex current = table->currentIndex();
        QTest::keyClick(table, Qt::Key_Down, Qt::ControlModifier);
        QVERIFY(table->currentIndex() != current);                     // it moved
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, c })); // b still out
        QTest::keyClick(table, Qt::Key_A, Qt::ControlModifier);        // every row asked for
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, b, c, d }));
        mouseOn(table, QEvent::MouseButtonRelease, centreOf(f, c), Qt::NoButton);
        settle();
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, b, c, d }));
    }

    //! Ctrl+Space toggles the current row only: a dropped post elsewhere stays
    //! out of the targets and of the selection (125.1).
    void ctrlSpaceBringsBackOnlyTheRowItToggles()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.setHeld({ a, b, c }, true, f.queue.view()).ok());
        settle();
        f.button(QStringLiteral("queueHeldChip"))->click();
        f.panel->resize(800, 320);
        f.panel->show();
        f.panel->activateWindow();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        table->setFocus();
        mouseOn(table, QEvent::MouseButtonPress, centreOf(f, a), Qt::LeftButton);
        mouseOn(table, QEvent::MouseMove, centreOf(f, c), Qt::LeftButton);
        QVERIFY(f.queue.setHeld({ b }, false, f.queue.view()).ok());
        settle();
        QVERIFY(f.queue.setHeld({ b }, true, f.queue.view()).ok());
        settle(); // b dropped, shown again
        QTRY_VERIFY(table->hasFocus());
        QCOMPARE(f.model()->postIdAt(table->currentIndex().row()), c);
        QTest::keyClick(table, Qt::Key_Space, Qt::ControlModifier); // c toggled off
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a }));
        mouseOn(table, QEvent::MouseButtonRelease, centreOf(f, c), Qt::NoButton);
        settle();
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a }));
    }

    //! Ctrl+A asks for every row even when the selection already holds them:
    //! a dropped post shown again is taken back (124.3).
    void selectAllTakesADroppedPostBackEvenWithNothingToAdd()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.setHeld({ a, b, c }, true, f.queue.view()).ok());
        settle();
        f.button(QStringLiteral("queueHeldChip"))->click();
        f.panel->resize(800, 320);
        f.panel->show();
        f.panel->activateWindow();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        table->setFocus();
        mouseOn(table, QEvent::MouseButtonPress, centreOf(f, a), Qt::LeftButton);
        mouseOn(table, QEvent::MouseMove, centreOf(f, c), Qt::LeftButton);
        QVERIFY(f.queue.setHeld({ b }, false, f.queue.view()).ok());
        settle();
        QVERIFY(f.queue.setHeld({ b }, true, f.queue.view()).ok());
        settle(); // b dropped, shown again, still in Qt's range
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, c }));
        QTRY_VERIFY(table->hasFocus());
        QTest::keyClick(table, Qt::Key_A, Qt::ControlModifier);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, b, c }));
        mouseOn(table, QEvent::MouseButtonRelease, centreOf(f, c), Qt::NoButton);
        settle();
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, b, c }));
    }

    //! Ctrl+A brings back only dropped posts it can select: one still hidden
    //! stays out, even shown again later in the drag (126.1); the commands
    //! follow the targets it brings back (126.2).
    void selectAllBringsBackOnlyShownPostsAndUpdatesTheCommands()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        const qint64 d = f.add(QStringLiteral("d"));
        QVERIFY(f.queue.setHeld({ a, b, c, d }, true, f.queue.view()).ok());
        settle();
        f.button(QStringLiteral("queueHeldChip"))->click();
        f.panel->resize(800, 360);
        f.panel->show();
        f.panel->activateWindow();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        table->setFocus();
        mouseOn(table, QEvent::MouseButtonPress, centreOf(f, a), Qt::LeftButton);
        mouseOn(table, QEvent::MouseMove, centreOf(f, c), Qt::LeftButton);
        QVERIFY(f.queue.setHeld({ b }, false, f.queue.view()).ok());
        settle(); // b hidden, dropped
        QTRY_VERIFY(table->hasFocus());
        QTest::keyClick(table, Qt::Key_A, Qt::ControlModifier); // while b is hidden
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, c, d }));
        QVERIFY(f.queue.setHeld({ b }, true, f.queue.view()).ok());
        settle(); // shown again
        mouseOn(table, QEvent::MouseMove, centreOf(f, d), Qt::LeftButton);
        mouseOn(table, QEvent::MouseButtonRelease, centreOf(f, d), Qt::NoButton);
        settle();
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, c, d }));

        // Two posts: b dropped from {a, b}, "Open" applies to a alone; Ctrl+A
        // brings b back without changing Qt's selection: "Open" no longer.
        Fixture g;
        const qint64 x = g.add(QStringLiteral("x"));
        const qint64 y = g.add(QStringLiteral("y"));
        QVERIFY(g.queue.setHeld({ x, y }, true, g.queue.view()).ok());
        settle();
        g.button(QStringLiteral("queueHeldChip"))->click();
        g.panel->resize(800, 320);
        g.panel->show();
        g.panel->activateWindow();
        QVERIFY(QTest::qWaitForWindowExposed(g.panel.get()));
        QTableView *view = g.panel->table();
        view->setFocus();
        mouseOn(view, QEvent::MouseButtonPress, centreOf(g, x), Qt::LeftButton);
        mouseOn(view, QEvent::MouseMove, centreOf(g, y), Qt::LeftButton);
        QVERIFY(g.queue.setHeld({ y }, false, g.queue.view()).ok());
        settle();
        QVERIFY(g.queue.setHeld({ y }, true, g.queue.view()).ok());
        settle();
        QCOMPARE(g.panel->selectedPostIds(), (QList<qint64>{ x }));
        QVERIFY(g.panel->action(QueuePanel::Command::Edit)->isEnabled());
        QTRY_VERIFY(view->hasFocus());
        QTest::keyClick(view, Qt::Key_A, Qt::ControlModifier);
        QCOMPARE(g.panel->selectedPostIds(), (QList<qint64>{ x, y }));
        QVERIFY(!g.panel->action(QueuePanel::Command::Edit)->isEnabled());
        mouseOn(view, QEvent::MouseButtonRelease, centreOf(g, y), Qt::NoButton);
        settle();
        QVERIFY(!g.panel->action(QueuePanel::Command::Edit)->isEnabled());
        Q_UNUSED(b)
    }

    //! Its anchor gone from the queue, a Shift+arrow starts from the row it
    //! moves from, which a Shift drag then keeps, as Qt does (123.2).
    void aShiftArrowAfterTheAnchorLeftAnchorsWhereItStarts()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        const qint64 d = f.add(QStringLiteral("d"));
        const qint64 e = f.add(QStringLiteral("e"));
        f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"))
            ->setText(QStringLiteral("ngpost")); // every row, reordering off
        f.panel->resize(800, 360);
        f.panel->show();
        f.panel->activateWindow();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        table->setFocus();
        mouseOn(table, QEvent::MouseButtonPress, centreOf(f, a), Qt::LeftButton);
        mouseOn(table, QEvent::MouseButtonRelease, centreOf(f, a), Qt::NoButton);
        QVERIFY(f.queue.remove({ a }, RemovePolicy::Default, f.queue.view()).ok());
        settle(); // the current row is b now
        QTest::keyClick(table, Qt::Key_Down, Qt::ShiftModifier);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b, c }));
        QTest::mousePress(table->viewport(), Qt::LeftButton, Qt::ShiftModifier, centreOf(f, d));
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b, c, d }));
        QTest::mouseMove(table->viewport(), centreOf(f, e));
        QTest::mouseRelease(table->viewport(), Qt::LeftButton, Qt::ShiftModifier, centreOf(f, e));
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b, c, d, e }));
    }

    //! A key that moves (Tab to the next cell) may select a post dropped
    //! earlier and shown again (123.3).
    void tabSelectsAPostShownAgain()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        QVERIFY(f.queue.setHeld({ a, b }, true, f.queue.view()).ok());
        settle();
        f.button(QStringLiteral("queueHeldChip"))->click();
        f.panel->resize(800, 320);
        f.panel->show();
        f.panel->activateWindow();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        table->setFocus();
        const QModelIndex first = f.model()->index(f.model()->rowOf(b), 0);
        mouseOn(table, QEvent::MouseButtonPress, table->visualRect(first).center(), Qt::LeftButton);
        mouseOn(table, QEvent::MouseButtonRelease, table->visualRect(first).center(), Qt::NoButton);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b }));
        QVERIFY(f.queue.setHeld({ b }, false, f.queue.view()).ok());
        settle(); // hidden: dropped
        QVERIFY(f.queue.setHeld({ b }, true, f.queue.view()).ok());
        settle(); // shown again, not selected
        QVERIFY(f.panel->selectedPostIds().isEmpty());
        QTRY_VERIFY(table->hasFocus());
        QTest::keyClick(table, Qt::Key_Tab); // to the next cell of b
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b }));
        QVERIFY(
            f.panel->action(QueuePanel::Command::Edit)->isEnabled()); // its commands too (124.1)
        Q_UNUSED(a)
    }

    //! After Shift+arrow, Qt keeps its anchor: a Shift drag extends that range
    //! (120.2).
    void aShiftDragAfterShiftArrowKeepsQtsAnchor()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        const qint64 d = f.add(QStringLiteral("d"));
        f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"))
            ->setText(QStringLiteral("ngpost")); // every row, reordering off
        f.panel->resize(800, 320);
        f.panel->show();
        f.panel->activateWindow();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        table->setFocus();
        mouseOn(table, QEvent::MouseButtonPress, centreOf(f, a), Qt::LeftButton);
        mouseOn(table, QEvent::MouseButtonRelease, centreOf(f, a), Qt::NoButton);
        QTest::keyClick(table, Qt::Key_Down, Qt::ShiftModifier);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, b }));
        QTest::mousePress(table->viewport(), Qt::LeftButton, Qt::ShiftModifier, centreOf(f, c));
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, b, c }));
        QTest::mouseMove(table->viewport(), centreOf(f, d));
        QTest::mouseRelease(table->viewport(), Qt::LeftButton, Qt::ShiftModifier, centreOf(f, d));
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, b, c, d }));
    }

    //! A press on an empty place selects from nothing: posts appearing there
    //! afterwards never join the range (119.5).
    void aPressOnNothingNeverAnchorsOnAPostAppearingThere()
    {
        Fixture f;
        f.add(QStringLiteral("a"));
        const qint64 c = f.add(QStringLiteral("c"));
        const qint64 d = f.add(QStringLiteral("d"));
        const qint64 a = f.queue.order().first();
        QVERIFY(f.queue.setHeld({ a }, true, f.queue.view()).ok());
        settle();
        f.button(QStringLiteral("queueHeldChip"))->click(); // a alone
        f.panel->resize(800, 320);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        const QPoint below = centreOf(f, a) + QPoint(0, table->rowHeight(0));
        QVERIFY(!table->indexAt(below).isValid());
        mouseOn(table, QEvent::MouseButtonPress, below, Qt::LeftButton);
        QVERIFY(f.queue.setHeld({ c, d }, true, f.queue.view()).ok());
        settle(); // c now where the press was, d below it
        QCOMPARE(centreOf(f, c), below);
        mouseOn(table, QEvent::MouseMove, centreOf(f, d), Qt::LeftButton);
        mouseOn(table, QEvent::MouseButtonRelease, centreOf(f, d), Qt::NoButton);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ d }));
    }

    //! A right click opens the menu, which gets its release: the filter is
    //! never held back after it (review 115.1).
    void aRightClickNeverHoldsTheFilterBack()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        QVERIFY(f.queue.setHeld({ b }, true, f.queue.view()).ok());
        settle();
        f.select({ a });
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        bool menuSeen = false;
        QTimer closer;
        connect(&closer, &QTimer::timeout, this, [&menuSeen] {
            if (auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget())) {
                menuSeen = true;
                menu->close();
            }
        });
        closer.start(5);
        // The right press reaches the table, then its menu opens, as Qt does
        // on a press; the menu gets the release.
        const QPoint at = table->visualRect(f.model()->index(0, 1)).center();
        QTest::mousePress(table->viewport(), Qt::RightButton, {}, at);
        emit table->customContextMenuRequested(at);
        QVERIFY(menuSeen); // its menu opened (116.3)
        closer.stop();
        f.button(QStringLiteral("queueHeldChip"))->click(); // no release seen by the table
        QVERIFY(table->isRowHidden(f.model()->rowOf(a)));
        QVERIFY(!table->isRowHidden(f.model()->rowOf(b)));
    }

    //! A filter that leaves one target shown lets the commands for one post
    //! apply at once (review 109.2).
    void commandsFollowTheTargetsAFilterLeaves()
    {
        Fixture f;
        const qint64 a = f.addAs(QStringLiteral("a"), Origin::Auto);
        const qint64 b = f.addAs(QStringLiteral("b"), Origin::Quick);
        f.select({ a, b });
        QVERIFY(!f.panel->action(QueuePanel::Command::Edit)->isEnabled());
        f.showOrigin(int(Origin::Quick));
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b }));
        QVERIFY(f.panel->action(QueuePanel::Command::Edit)->isEnabled());
    }

    //! The queue's shortcuts are the table's: Enter or Ctrl+D typed in the
    //! search field never act on the selected post (review 107.2).
    void shortcutsAreTheTablesNotTheSearchFields()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue.engineBlock(a, { QStringLiteral("resources"), {} }, Lifecycle::Queued));
        settle();
        f.select({ a });
        int resolved = 0;
        connect(f.panel.get(), &QueuePanel::resolveRequested, this, [&resolved] { ++resolved; });
        f.panel->show();
        f.panel->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(f.panel.get()));
        auto *search = f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"));
        search->setFocus();
        QTRY_VERIFY(search->hasFocus());
        QTest::keyClick(search, Qt::Key_Return);
        QTest::keyClick(search, Qt::Key_D, Qt::ControlModifier);
        settle();
        QCOMPARE(resolved, 0);
        QCOMPARE(f.queue.order().size(), 1); // not duplicated
        f.panel->table()->setFocus();
        QTRY_VERIFY(f.panel->table()->hasFocus());
        QTest::keyClick(f.panel->table(), Qt::Key_Return);
        QCOMPARE(resolved, 1); // where the posts are, it works
    }

    //! A post the filter hid while a menu was open is never acted upon.
    void aTargetHiddenByTheFilterIsRefused()
    {
        Fixture f;
        const qint64 a = f.addAs(QStringLiteral("a"), Origin::Auto);
        f.addAs(QStringLiteral("b"), Origin::Quick);
        f.select({ a });
        auto *table = f.panel->findChild<QTableView *>();
        QTimer pick;
        connect(&pick, &QTimer::timeout, this, [&] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu)
                return;
            f.showOrigin(int(Origin::Quick));
            f.panel->action(QueuePanel::Command::Hold)->trigger();
            f.panel->action(QueuePanel::Command::Edit)->trigger(); // Open too (107.3)
            menu->close();
        });
        int opened = 0;
        connect(f.panel.get(), &QueuePanel::editRequested, this, [&opened] { ++opened; });
        pick.start(5);
        emit table->customContextMenuRequested(table->visualRect(f.model()->index(0, 0)).center());
        pick.stop();
        settle();
        QCOMPARE(opened, 0);
        QVERIFY(!f.queue.find(a)->held);
        QVERIFY(f.panel->lastMessage().contains(QStringLiteral("hidden by the filter")));
    }

    void holdTogglesAndRemoveNeedsNoDialogForPlainEntries()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        f.add(QStringLiteral("b"));
        f.select({ a });
        QCOMPARE(f.panel->action(QueuePanel::Command::Hold)->text(), QStringLiteral("Hold"));
        f.panel->trigger(QueuePanel::Command::Hold);
        f.select({ a });
        QVERIFY(f.queue.find(a)->held);
        QCOMPARE(f.panel->action(QueuePanel::Command::Hold)->text(), QStringLiteral("Release"));
        QCOMPARE(f.cell(0, QueueTableModel::StateColumn), QStringLiteral("Held"));
        f.panel->trigger(QueuePanel::Command::Remove);
        settle();
        QVERIFY(!f.queue.find(a));
        QCOMPARE(f.model()->rowCount(), 1);
    }

    void theTitleCountsTheQueue()
    {
        Fixture f;
        f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        QVERIFY(f.queue.engineBlock(b, { QStringLiteral("resources"), {} }, Lifecycle::Queued));
        QSignalSpy counted(f.panel.get(), &QueuePanel::countsChanged);
        settle();
        const QString counts = f.panel->findChild<QLabel *>(QStringLiteral("queueCounts"))->text();
        QVERIFY2(counts.startsWith(QStringLiteral("2 posts · ")), qPrintable(counts));
        f.panel->announceCounts();
        QCOMPARE(counted.last(), (QVariantList{ 2, 1 })); // all of them, then those blocked
        QCOMPARE(f.cell(1, QueueTableModel::ProgressColumn),
                 QStringLiteral("Not enough temporary space"));
    }

    void livePreparationProgressIsShown()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        QVERIFY(f.queue.engineBeginPreparation(a, { QStringLiteral("s"), 1, 0, 0, QString() }));
        emit f.executor.stepProgress(a, PrepStep::Par2, 42);
        settle();
        // Its time left unknown: no time spent since its step began (lot C7b.7).
        QCOMPARE(f.cell(0, QueueTableModel::ProgressColumn),
                 QStringLiteral("PAR2 42 % · --:--:-- left"));
        QCOMPARE(f.model()->index(0, 0).data(QueueTableModel::PercentRole).toInt(), 42);
        // Its step over, the next starts from nothing, never from its 100 %.
        emit f.executor
            .stepFinished(a, QString(), QStringLiteral("s"), PrepStep::Par2, true, {}, 0);
        settle();
        QCOMPARE(f.model()->index(0, 0).data(QueueTableModel::PercentRole).toInt(), -1);
        QCOMPARE(f.cell(0, QueueTableModel::ProgressColumn),
                 QStringLiteral("PAR2 0 % · --:--:-- left"));
    }

    //! A post being sent says its time left, "--:--:--" until measured; the
    //! queue's goes beside its title and is told the bottom bar, the same, held
    //! posts left out, nothing said once nothing is left to run (lot C7b.7).
    void aRunningPostAndTheQueueSayTheirTimeLeft()
    {
        Fixture f;
        QSignalSpy eta(f.panel.get(), &QueuePanel::etaChanged);
        const auto counts = [&f] {
            return f.panel->findChild<QLabel *>(QStringLiteral("queueCounts"))->text();
        };
        auto *timer = f.panel->findChild<QTimer *>(QStringLiteral("queueEtaTimer"));
        QVERIFY(timer);
        QVERIFY2(!counts().contains(QStringLiteral(" left")), qPrintable(counts()));
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        QVERIFY(!eta.isEmpty());
        QCOMPARE(eta.last().at(0).toString(), QStringLiteral("--:--:--")); // no rate yet
        QVERIFY2(counts().endsWith(QStringLiteral(" · --:--:-- left")), qPrintable(counts()));
        QVERIFY(f.queue.engineActivate(a));
        settle();
        QCOMPARE(f.detail(a), QStringLiteral("Starting… · --:--:-- left"));
        emit f.executor.progress(a, 64, 1000, 36000);
        QVERIFY2(f.detail(a).startsWith(QStringLiteral("64 % · ")), qPrintable(f.detail(a)));
        QVERIFY2(f.detail(a).endsWith(QStringLiteral(" · 00:00:36 left")), qPrintable(f.detail(a)));
        // What it has left, then b's 1000 bytes at its rate: told within the
        // second of the measure, with nothing else changing.
        QTRY_COMPARE_WITH_TIMEOUT(eta.last().at(0).toString(), QStringLiteral("00:00:37"), 3000);
        QVERIFY2(counts().endsWith(QStringLiteral(" · 00:00:37 left")), qPrintable(counts()));
        QVERIFY(f.queue.setHeld({ b }, true, f.queue.view(Domain::Session)).ok());
        settle();
        QCOMPARE(eta.last().at(0).toString(), QStringLiteral("00:00:36"));
        // It sends no more, its confirmations waiting for the history, still
        // "posting": no time left for it, nothing held up (review 194.1).
        emit f.executor.historyRefused(a,
                                       f.queue.find(a)->runId,
                                       QStringLiteral("history_flush_failed"));
        QVERIFY2(!f.detail(a).contains(QStringLiteral("left")), qPrintable(f.detail(a)));
        QTRY_COMPARE_WITH_TIMEOUT(eta.last().at(0).toString(), QStringLiteral("00:00:00"), 3000);
        // Nothing measured any more: nothing worked out any more, the history
        // refusing it again every second included (review 195.2).
        QTRY_VERIFY_WITH_TIMEOUT(!timer->isActive(), 3000);
        emit f.executor.historyRefused(a,
                                       f.queue.find(a)->runId,
                                       QStringLiteral("history_flush_failed"));
        QVERIFY(!timer->isActive());
        // Set aside and held too: nothing left to run, nothing said.
        QVERIFY(f.queue.engineInterrupt(a, true, true, false));
        settle();
        QCOMPARE(eta.last().at(0).toString(), QString());
        QVERIFY2(!counts().contains(QStringLiteral(" left")), qPrintable(counts()));
    }

    //! A transfer set aside whose confirmations the history refuses sends no
    //! more either: its time left goes, the bar's too (review 195.1).
    void aTransferSetAsideStopsSendingToo()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue.engineActivate(a));
        settle();
        emit f.executor.progress(a, 64, 1000, 36000);
        QVERIFY(f.queue.engineSetLifecycle(a, Lifecycle::Quiescing, Slot::Transfer));
        settle();
        QVERIFY(!f.model()->sendingStopped(*f.queue.find(a)));
        emit f.executor.historyRefused(a,
                                       f.queue.find(a)->runId,
                                       QStringLiteral("history_flush_failed"));
        QVERIFY(f.model()->sendingStopped(*f.queue.find(a)));
    }

    //! A transfer that stopped before its first measure is forgotten once
    //! its post is gone, never kept for the panel's life (review 196.2).
    void aStopBeforeAnyMeasureGoesWithItsPost()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue.engineActivate(a));
        settle();
        const QueueEntry sent = *f.queue.find(a);
        emit f.executor.historyRefused(a, sent.runId, QStringLiteral("history_flush_failed"));
        QVERIFY(f.model()->sendingStopped(sent));
        QVERIFY(f.queue.engineRetire(a));
        settle();
        QVERIFY(!f.queue.find(a));
        QVERIFY(!f.model()->sendingStopped(sent));
    }

    //! A preparation's time left stays while another list is shown and
    //! refreshed: what runs in the session is never forgotten (review 192).
    void aPreparationKeepsItsTimeLeftWhileAnotherListIsShown()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        QVERIFY(f.queue.engineBeginPreparation(a, { QStringLiteral("s"), 1, 0, 0, QString() }));
        emit f.executor.stepProgress(a, PrepStep::Compress, 0);
        QTest::qWait(20); // some time spent: its end can be guessed
        emit f.executor.stepProgress(a, PrepStep::Compress, 48);
        settle();
        const QRegularExpression said(QStringLiteral("^RAR 48 % · \\d\\d:\\d\\d:\\d\\d left$"));
        QVERIFY2(said.match(f.detail(a)).hasMatch(), qPrintable(f.detail(a)));
        f.model()->setDomain(Domain::Deferred);
        f.model()->refresh();
        f.model()->setDomain(Domain::Session);
        QVERIFY2(said.match(f.detail(a)).hasMatch(), qPrintable(f.detail(a)));
    }

    //! A step that went well is not counted again while the next one waits
    //! (review 190.3), as the model tells the estimate its end.
    void aStepThatWentWellIsNotCountedAgain()
    {
        Fixture f;
        QSignalSpy eta(f.panel.get(), &QueuePanel::etaChanged);
        // 400 MB to compress (10 s at the rough rate) and protect (2 s), then
        // 440 MB sent at the 10 MB/s measured on b, which has nothing left.
        const qint64 a = f.queue
                             .submit(makeOptions(QStringLiteral("a"), true, true, 400'000'000),
                                     Origin::Auto)
                             .postIds.value(0);
        const qint64 b = f.add(QStringLiteral("b"));
        QVERIFY(f.queue.engineActivate(b));
        QVERIFY(f.queue.engineBeginPreparation(a, { QStringLiteral("s"), 1, 0, 0, QString() }));
        settle();
        emit f.executor.progress(b, 99, 10'000'000, 0);
        emit f.executor.stepProgress(a, PrepStep::Compress, 0);
        QTRY_COMPARE_WITH_TIMEOUT(eta.last().at(0).toString(), QStringLiteral("00:00:56"), 3000);
        emit f.executor.stepFinished(a,
                                     f.queue.find(a)->runId,
                                     QStringLiteral("s"),
                                     PrepStep::Compress,
                                     true,
                                     {},
                                     0);
        QTRY_COMPARE_WITH_TIMEOUT(eta.last().at(0).toString(), QStringLiteral("00:00:46"), 3000);
    }

    //! A blocked entry says why in its tooltip, with what its reason holds
    //! (lot C7a.2).
    void aBlockedEntrySaysWhyInItsTooltip()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        const qint64 b = f.add(QStringLiteral("b"), true);
        QVERIFY(f.queue.engineBlock(a,
                                    { QStringLiteral("preparation_failed"),
                                      { { QStringLiteral("error"),
                                          QStringLiteral("Error during compression: 2") } } },
                                    Lifecycle::Queued));
        QVERIFY(f.queue.engineBlock(b,
                                    { QStringLiteral("resources"),
                                      { { QStringLiteral("required"), Q_INT64_C(3) << 30 },
                                        { QStringLiteral("free"), Q_INT64_C(1) << 30 },
                                        { QStringLiteral("root"), QStringLiteral("/tmp") } } },
                                    Lifecycle::Queued));
        settle();
        const QString first =
            f.model()->index(0, QueueTableModel::StateColumn).data(Qt::ToolTipRole).toString();
        QVERIFY2(first.contains(QStringLiteral("Archive or PAR2 creation failed"))
                     && first.contains(QStringLiteral("Error during compression: 2")),
                 qPrintable(first));
        const QString second =
            f.model()->index(1, QueueTableModel::ProgressColumn).data(Qt::ToolTipRole).toString();
        QVERIFY2(second.contains(QStringLiteral("Not enough temporary space"))
                     && second.contains(QStringLiteral("QUEUE_TMP_MARGIN")),
                 qPrintable(second));
    }

    //! Renders the real drawer for a visual review; runs only on demand.
    //! Enter does what a double click does: Resolve on a blocked post, Open
    //! on any other; the keypad's Enter too (review 158).
    void enterActsAsADoubleClick()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        QVERIFY(f.queue.engineBlock(a, { QStringLiteral("resources"), {} }, Lifecycle::Queued));
        settle();
        QSignalSpy resolves(f.panel.get(), &QueuePanel::resolveRequested);
        QSignalSpy edits(f.panel.get(), &QueuePanel::editRequested);
        f.panel->show();
        f.panel->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(f.panel.get()));
        QTableView *table = f.panel->table();
        table->setFocus();
        QTRY_VERIFY(table->hasFocus());
        f.select({ a });
        QTest::keyClick(table, Qt::Key_Return);
        QTest::keyClick(table, Qt::Key_Enter, Qt::KeypadModifier);
        QCOMPARE(resolves.count(), 2);
        QCOMPARE(edits.count(), 0);
        // Resolve still says its key.
        QVERIFY(f.panel->action(QueuePanel::Command::Resolve)
                    ->toolTip()
                    .contains(QKeySequence(Qt::Key_Return).toString(QKeySequence::NativeText)));
        f.select({ b });
        QTest::keyClick(table, Qt::Key_Return);
        QTest::keyClick(table, Qt::Key_Enter, Qt::KeypadModifier);
        QCOMPARE(edits.count(), 2);
        QCOMPARE(edits.at(1).at(0).toLongLong(), b);
        QCOMPARE(resolves.count(), 2);
    }

    //! A right click on a row outside the selection takes that row alone; on
    //! a selected row, the selection; on no row, what needs no post. From the
    //! keyboard, the selection stays (review 158 Q2).
    void aRightClickTakesTheRowItIsOn()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        f.panel->resize(800, 500);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        QAction *hold = f.panel->action(QueuePanel::Command::Hold);
        const auto at = [&f, table](qint64 id) {
            return table->visualRect(f.model()->index(f.model()->rowOf(id), 1)).center();
        };
        f.select({ a, b });
        QList<qint64> targets;
        QContextMenuEvent onC = menuAt(QContextMenuEvent::Mouse, table->viewport(), at(c));
        QVERIFY(withMenu(table->viewport(), onC, [&](QMenu *) {
            targets = f.panel->selectedPostIds();
            hold->trigger();
        }));
        settle();
        QCOMPARE(targets, (QList<qint64>{ c }));
        QVERIFY(f.queue.find(c)->held);
        QVERIFY(!f.queue.find(a)->held && !f.queue.find(b)->held);
        QCOMPARE(table->currentIndex().row(), f.model()->rowOf(c));

        f.select({ a, b });
        QContextMenuEvent onA = menuAt(QContextMenuEvent::Mouse, table->viewport(), at(a));
        QVERIFY(withMenu(table->viewport(), onA, [&](QMenu *) { hold->trigger(); }));
        settle();
        QVERIFY(f.queue.find(a)->held && f.queue.find(b)->held);
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, b }));

        // On no row, with the mouse's own press and release around it: the
        // release comes before the menu on Windows (review 161.3).
        QStringList offered;
        const QPoint nothing(10, table->viewport()->height() - 4);
        QVERIFY(!table->indexAt(nothing).isValid());
        QTimer closer;
        connect(&closer, &QTimer::timeout, this, [&offered] {
            if (auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget())) {
                offered = textsOf(menu);
                menu->close();
            }
        });
        closer.start(5);
        QTest::mousePress(table->viewport(), Qt::RightButton, {}, nothing);
        QTest::mouseRelease(table->viewport(), Qt::RightButton, {}, nothing);
        QContextMenuEvent onNothing = menuAt(QContextMenuEvent::Mouse, table->viewport(), nothing);
        QApplication::sendEvent(table->viewport(), &onNothing);
        closer.stop();
        QCOMPARE(offered, QStringList{ QStringLiteral("Add files") });
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ a, b }));

        f.select({ a });
        table->selectionModel()->setCurrentIndex(f.model()->index(f.model()->rowOf(c), 1),
                                                 QItemSelectionModel::NoUpdate);
        QContextMenuEvent byKey = menuAt(QContextMenuEvent::Keyboard, table, QPoint(5, 5));
        QVERIFY(withMenu(table, byKey, [&](QMenu *menu) {
            offered = textsOf(menu);
            targets = f.panel->selectedPostIds();
        }));
        QCOMPARE(targets, (QList<qint64>{ a }));
        QVERIFY(offered.contains(QStringLiteral("Remove from queue")));
    }

    //! A greyed out command says why in its tooltip, in the menu and on the
    //! toolbar: the first post refusing it, named among several (sequence
    //! 100.6, review 158).
    void greyedCommandsSayWhy()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.engineActivate(a));
        QVERIFY(f.queue.setHeld({ b }, true, f.queue.view()).ok());
        settle();
        const auto tip = [&f](QueuePanel::Command command) {
            return f.panel->action(command)->toolTip();
        };
        using C = QueuePanel::Command;
        f.select({});
        QVERIFY2(tip(C::Remove).endsWith("\nSelect a post first"), qPrintable(tip(C::Remove)));
        f.select({ b });
        QVERIFY(!f.enabled(C::PostNow));
        QCOMPARE(tip(C::PostNow),
                 QStringLiteral("Post now (%1)\nHeld: release it first")
                     .arg(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_Return)
                              .toString(QKeySequence::NativeText)));
        for (QToolButton *button : f.panel->findChildren<QToolButton *>())
            if (button->defaultAction() == f.panel->action(C::PostNow))
                QCOMPARE(button->toolTip(), tip(C::PostNow));
        f.select({ a, c });
        QVERIFY2(tip(C::Up).endsWith("\nAlready being sent (“a”)"), qPrintable(tip(C::Up)));
        QVERIFY(tip(C::PostNow).endsWith("\nOne post at a time"));
        f.select({ b, c });
        QCOMPARE(f.panel->action(C::Hold)->text(), QStringLiteral("Hold"));
        QVERIFY2(tip(C::Hold).endsWith("\nAlready held (“b”)"), qPrintable(tip(C::Hold)));
        f.select({ c });
        QVERIFY(f.enabled(C::Remove));
        QCOMPARE(tip(C::Remove),
                 QStringLiteral("Remove from queue (%1)")
                     .arg(QKeySequence(QKeySequence::Delete).toString(QKeySequence::NativeText)));
        // The menu and its Move submenu show them.
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        bool tips = false;
        QContextMenuEvent onC = menuAt(
            QContextMenuEvent::Mouse,
            f.panel->table()->viewport(),
            f.panel->table()->visualRect(f.model()->index(f.model()->rowOf(c), 1)).center());
        QVERIFY(withMenu(f.panel->table()->viewport(), onC, [&](QMenu *menu) {
            tips = menu->toolTipsVisible();
            for (QAction *action : menu->actions())
                if (action->menu())
                    tips = tips && action->menu()->toolTipsVisible();
        }));
        QVERIFY(tips);
        // Not restored: their lot's commands only.
        QVERIFY(f.queue.deferEntries({ c }).ok());
        settle();
        f.button(QStringLiteral("queueDomain_deferred"))->click();
        f.select({ c });
        QVERIFY(tip(C::PostNow).endsWith("\nNot restored: restore their lot first"));
    }

    //! "Open" is "Go to tab" while the post's tab is in the bar: asked when
    //! the commands are updated, and again as a menu opens (sequence 100.6).
    void openSaysGoToTabWhileItsTabIsShown()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        f.select({ a });
        QAction *open = f.panel->action(QueuePanel::Command::Edit);
        QCOMPARE(open->text(), QStringLiteral("Open"));
        bool shown = false;
        QList<qint64> asked;
        f.panel->setTabShown([&shown, &asked](qint64 postId) {
            asked << postId;
            return shown;
        });
        QCOMPARE(open->text(), QStringLiteral("Open"));
        shown = true;
        f.panel->refreshActions();
        QCOMPARE(open->text(), QStringLiteral("Go to tab"));
        QCOMPARE(open->toolTip(), QStringLiteral("Go to tab (F2)"));
        QVERIFY(asked.contains(a));
        // Gone since, unknown to the panel: its menu asks again.
        shown = false;
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QSignalSpy edits(f.panel.get(), &QueuePanel::editRequested);
        QString inMenu;
        QContextMenuEvent onA = menuAt(
            QContextMenuEvent::Mouse,
            f.panel->table()->viewport(),
            f.panel->table()->visualRect(f.model()->index(0, 1)).center());
        QVERIFY(withMenu(f.panel->table()->viewport(), onA, [&](QMenu *) {
            inMenu = open->text();
            open->trigger();
        }));
        QCOMPARE(inMenu, QStringLiteral("Open"));
        QCOMPARE(edits.count(), 1); // the same command
    }

    //! "Open the NZB folder": one post whose folder exists, in this session
    //! or among the posts not restored; checked again when chosen (sequence
    //! 100.6, review 158).
    void theNzbFolderOpensWhereItIs()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        UrlCatcher catcher;
        QDesktopServices::setUrlHandler(QStringLiteral("file"), &catcher, "open");
        const auto unset = qScopeGuard(
            [] { QDesktopServices::unsetUrlHandler(QStringLiteral("file")); });
        Fixture f;
        const QString folder = dir.path() + QStringLiteral("/nzb");
        const auto addIn = [&f, &folder](const QString &name) {
            PersistedQueueOptions options = makeOptions(name);
            options.job.nzbFilePath = folder + QStringLiteral("/%1.nzb").arg(name);
            const qint64 id = f.queue.submit(options, Origin::Auto).postIds.value(0);
            settle();
            return id;
        };
        const qint64 a = addIn(QStringLiteral("a"));
        const qint64 b = addIn(QStringLiteral("b"));
        using C = QueuePanel::Command;
        f.select({ a });
        QVERIFY(!f.enabled(C::OpenNzbFolder));
        QVERIFY(f.panel->action(C::OpenNzbFolder)
                    ->toolTip()
                    .endsWith("\nThe NZB folder does not exist yet"));
        QVERIFY(QDir(dir.path()).mkdir(QStringLiteral("nzb")));
        f.panel->refreshActions();
        QVERIFY(f.enabled(C::OpenNzbFolder));
        f.panel->trigger(C::OpenNzbFolder);
        QCOMPARE(catcher.urls, QList<QUrl>{ QUrl::fromLocalFile(folder) });
        f.select({ a, b });
        QVERIFY(!f.enabled(C::OpenNzbFolder));

        // Changed while its menu was open: said, nothing opened.
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        const auto menuOn = [&f](qint64 id) {
            return menuAt(
                QContextMenuEvent::Mouse,
                f.panel->table()->viewport(),
                f.panel->table()->visualRect(f.model()->index(f.model()->rowOf(id), 1)).center());
        };
        f.select({ a });
        QContextMenuEvent onA = menuOn(a);
        QVERIFY(withMenu(f.panel->table()->viewport(), onA, [&](QMenu *) {
            QVERIFY(QDir(folder).removeRecursively());
            f.panel->action(C::OpenNzbFolder)->trigger();
        }));
        QCOMPARE(catcher.urls.size(), 1);
        QCOMPARE(f.panel->lastMessage(),
                 QStringLiteral("The NZB folder does not exist yet: nothing was opened."));
        QVERIFY(QDir(dir.path()).mkdir(QStringLiteral("nzb")));
        f.select({ b });
        QContextMenuEvent onB = menuOn(b);
        QVERIFY(withMenu(f.panel->table()->viewport(), onB, [&](QMenu *) {
            QVERIFY(f.queue.remove({ b }, RemovePolicy::Default, f.queue.view()).ok());
            settle();
            f.panel->action(C::OpenNzbFolder)->trigger();
        }));
        QCOMPARE(catcher.urls.size(), 1);
        QCOMPARE(f.panel->lastMessage(),
                 QStringLiteral("This post left the list meanwhile: nothing was opened."));
        // Hidden by the filter while its menu was open (review 161.2).
        auto *search = f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"));
        f.select({ a });
        QContextMenuEvent onAgain = menuOn(a);
        QVERIFY(withMenu(f.panel->table()->viewport(), onAgain, [&](QMenu *) {
            search->setText(QStringLiteral("nothing like it"));
            settle();
            f.panel->action(C::OpenNzbFolder)->trigger();
        }));
        QCOMPARE(catcher.urls.size(), 1);
        QCOMPARE(f.panel->lastMessage(),
                 QStringLiteral("One of these posts is hidden by the filter: nothing was done."));
        search->clear();

        // Not restored: its folder opens there too, nothing else runs.
        QVERIFY(f.queue.deferEntries({ a }).ok());
        settle();
        f.button(QStringLiteral("queueDomain_deferred"))->click();
        f.select({ a });
        QVERIFY(f.enabled(C::OpenNzbFolder));
        QVERIFY(!f.enabled(C::Remove));
        f.panel->trigger(C::OpenNzbFolder);
        QCOMPARE(catcher.urls.size(), 2);
    }

    //! The removal question says what removing does, as the queue holds it:
    //! what stops, what stays resumable, what becomes of each set of archives;
    //! a set of no size recorded is asked about too (review 158).
    void theRemovalQuestionSaysWhatItDoes()
    {
        using C = QueuePanel::Command;
        Fixture f;
        PersistedQueueOptions kept = makeOptions(QStringLiteral("kept"), true);
        kept.job.keepRar = true;
        const qint64 sent = f.add(QStringLiteral("sent"));
        const qint64 ready = f.add(QStringLiteral("ready"), true);
        const qint64 keep = f.queue.submit(kept, Origin::Auto).postIds.value(0);
        const qint64 unknown = f.add(QStringLiteral("unknown"), true);
        const qint64 resume = f.add(QStringLiteral("resume"), true);
        const qint64 prep = f.add(QStringLiteral("prep"), true);
        const qint64 plain = f.add(QStringLiteral("plain"));
        const qint64 gib = qint64(1) << 30;
        const auto set = [](const char *id, qint64 bytes) {
            return ArtifactSetRef{ QLatin1String(id), 1, 0, bytes, QString() };
        };
        QVERIFY(f.queue.engineRecordPrepared(ready, set("s1", gib)));
        QVERIFY(f.queue.engineRecordPrepared(keep, set("s2", 2 * gib)));
        QVERIFY(f.queue.engineRecordPrepared(unknown, set("s3", 0)));
        QVERIFY(f.queue.engineRecordPrepared(resume, set("s4", gib)));
        QVERIFY(f.queue.engineInterrupt(resume, true, false, true)); // a resume, its set kept
        QVERIFY(f.queue.engineBeginPreparation(prep, set("s5", 0)));
        QVERIFY(f.queue.engineActivate(sent));
        settle();
        const QString gibText = QueueTableModel::sizeText(gib);

        // Nothing kept, nothing running: removed without a question.
        f.select({ plain });
        QVERIFY(f.asked(C::Remove).isEmpty());
        QVERIFY(!f.queue.find(plain));
        // Its archives deleted, their size said.
        f.select({ ready });
        QString said = f.asked(C::Remove);
        QVERIFY2(said.startsWith(QStringLiteral("Remove “ready” from the queue?")),
                 qPrintable(said));
        QVERIFY2(said.contains(
                     QStringLiteral("Archives to delete, if still recognized as ngPost's: ")
                     + gibText),
                 qPrintable(said));
        QVERIFY2(!said.contains(QStringLiteral("confirmed articles")), qPrintable(said));
        // Kept by Keep Archives.
        f.select({ keep });
        said = f.asked(C::Remove);
        QVERIFY2(said.contains(QStringLiteral("Archives kept (Keep Archives): ")
                               + QueueTableModel::sizeText(2 * gib)),
                 qPrintable(said));
        QVERIFY2(!said.contains(QStringLiteral("deleted")), qPrintable(said));
        // Let go of, kept by Keep Archives all the same.
        QVERIFY(f.queue.engineInterrupt(keep, false, false, false));
        settle();
        QVERIFY(f.queue.find(keep)->artifacts.isNull());
        said = f.asked(C::Remove);
        QVERIFY2(said.contains(QStringLiteral("Archives kept (Keep Archives): ")
                               + QueueTableModel::sizeText(2 * gib)),
                 qPrintable(said));
        // A set of no size recorded: asked about, and said so.
        f.select({ unknown });
        said = f.asked(C::Remove);
        QVERIFY2(said.contains(QStringLiteral(
                     "Archives to delete, if still recognized as ngPost's: size unknown")),
                 qPrintable(said));
        f.select({ ready, unknown });
        said = f.asked(C::Remove);
        QVERIFY2(said.startsWith(QStringLiteral("Remove 2 posts from the queue?")),
                 qPrintable(said));
        QVERIFY2(said.contains(QStringLiteral(
                                   "Archives to delete, if still recognized as ngPost's: at least ")
                               + gibText),
                 qPrintable(said));
        // A resume: still resumable, its set kept for it.
        f.select({ resume });
        said = f.asked(C::Remove);
        QVERIFY2(said.contains(
                     QStringLiteral("“resume” keeps its confirmed articles: resumed later, it "
                                    "does not send them again (History › Resume, while its "
                                    "files are unchanged).")),
                 qPrintable(said));
        QVERIFY2(said.contains(QStringLiteral("Archives kept for the resume: ") + gibText),
                 qPrintable(said));
        // A preparation stops.
        f.select({ prep });
        said = f.asked(C::Remove);
        QVERIFY2(said.contains(QStringLiteral("Preparing “prep” stops.")), qPrintable(said));
        // The post being sent: its sending stops; resumable only once its
        // transfer started, its manifest engaged.
        f.select({ sent });
        said = f.asked(C::Remove);
        QVERIFY2(said.contains(QStringLiteral("Sending “sent” stops.")), qPrintable(said));
        QVERIFY2(!said.contains(QStringLiteral("confirmed articles")), qPrintable(said));
        // Its transfer engages its manifest while asked, its transferStarted()
        // not delivered yet: what the question said is no longer true,
        // nothing is done (reviews 163.1, 164.1).
        const QString sentRun = f.queue.find(sent)->runId;
        QSignalSpy stops(&f.queue, &PostQueue::runtimeActionRequested);
        bool shown = false;
        QTimer starting;
        connect(&starting, &QTimer::timeout, this, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box || shown)
                return;
            shown = true;
            f.executor.setManifestEngaged(sentRun);
            box->button(QMessageBox::Yes)->click();
        });
        starting.start(5);
        f.panel->trigger(C::Remove);
        starting.stop();
        settle();
        QVERIFY(shown);
        QCOMPARE(stops.count(), 0);
        QCOMPARE(f.queue.find(sent)->lifecycle, Lifecycle::Posting);
        QCOMPARE(f.panel->lastMessage(),
                 QStringLiteral("What removing them does changed meanwhile: nothing was done."));
        said = f.asked(C::Remove);
        QVERIFY2(said.contains(QStringLiteral("“sent” keeps its confirmed articles")),
                 qPrintable(said));
        // Told by transferStarted(), once its job no longer answers.
        f.executor.setManifestEngaged(sentRun, false);
        said = f.asked(C::Remove);
        QVERIFY2(!said.contains(QStringLiteral("confirmed articles")), qPrintable(said));
        emit f.executor.transferStarted(sent, sentRun);
        said = f.asked(C::Remove);
        QVERIFY2(said.contains(QStringLiteral("“sent” keeps its confirmed articles")),
                 qPrintable(said));
        f.select({ resume, sent });
        said = f.asked(C::Remove);
        QVERIFY2(said.contains(
                     QStringLiteral("Posts that keep their confirmed articles, never sent "
                                    "again on a resume (History › Resume, while their "
                                    "files are unchanged): 2")),
                 qPrintable(said));
        // Answered: what it named is removed, nothing else.
        f.select({ ready, keep });
        QVERIFY(!f.asked(C::Remove, QMessageBox::Yes).isEmpty());
        QVERIFY(!f.queue.find(ready) && !f.queue.find(keep));
        QVERIFY2(f.richLabels.isEmpty(), qPrintable(f.richLabels.join(QLatin1Char('|'))));
        QVERIFY(f.queue.find(unknown));
    }

    void thePostNowQuestionSaysProgressAndVpn_data()
    {
        using E = QueuePanel::VpnEffect;
        QTest::addColumn<int>("effect");
        QTest::addColumn<bool>("paused");
        QTest::addColumn<bool>("resumed");
        QTest::addColumn<bool>("packed"); // still to prepare
        QTest::addColumn<QString>("said");
        // What the VPN is now, then what the switch's own check settles for
        // sure, whatever the VPN has become, ready included (172.2 to 176.2).
        // Refused, the switch leaves the post being sent where it is, which
        // its own VPN may hold (review 171.1).
        const QString check = QStringLiteral(
            " When the switch comes, ngPost checks the VPN again: if one is required then and "
            "cannot be used, “b” stays in 2nd place, where it may be prepared, and the post "
            "being sent keeps its place; otherwise, the VPN may be waited for or started before "
            "“b” is sent.");
        const QString starts = QStringLiteral("The VPN is off now.") + check;
        const QString waits = QStringLiteral("The VPN is not ready now.") + check;
        const QString ready = QStringLiteral("The VPN is ready now.") + check;
        const QString notRequired = QStringLiteral("No VPN is required now.") + check;
        const QString blocked = QStringLiteral("The VPN cannot be used now (no tunnel).") + check;
        QTest::newRow("no VPN") << int(E::None) << false << false << false << QString();
        QTest::newRow("starts") << int(E::StartsTunnel) << false << false << false << starts;
        QTest::newRow("waits") << int(E::Waits) << false << false << false << waits;
        QTest::newRow("blocked") << int(E::Blocked) << false << false << false << blocked;
        QTest::newRow("ready") << int(E::Ready) << false << false << false << ready;
        // Switched on for every post but unusable now: may be required again
        // at the switch (177.1).
        QTest::newRow("not required")
            << int(E::NotRequired) << false << false << false << notRequired;
        QTest::newRow("paused") << int(E::None) << true << false << false << QString();
        QTest::newRow("paused, waits") << int(E::Waits) << true << false << false << waits;
        QTest::newRow("paused, blocked") << int(E::Blocked) << true << false << false << blocked;
        QTest::newRow("paused, ready") << int(E::Ready) << true << false << false << ready;
        QTest::newRow("paused, not required")
            << int(E::NotRequired) << true << false << false << notRequired;
        // To be prepared first (reviews 168.2, 170.2).
        QTest::newRow("to prepare") << int(E::None) << false << false << true << QString();
        QTest::newRow("paused, to prepare") << int(E::None) << true << false << true << QString();
        QTest::newRow("resumed") << int(E::None) << false << true << false << QString();
        // Nothing left, no switch comes: the VPN fact holds for one, as said
        // (171.2, 172.2).
        QTest::newRow("resumed, starts")
            << int(E::StartsTunnel) << false << true << false << starts;
        QTest::newRow("resumed, waits") << int(E::Waits) << false << true << false << waits;
        QTest::newRow("resumed, blocked") << int(E::Blocked) << false << true << false << blocked;
    }

    //! The "post now" question says how far the post set aside is, measured
    //! for the attempt being sent, and what the VPN does (review 158).
    void thePostNowQuestionSaysProgressAndVpn()
    {
        QFETCH(int, effect);
        QFETCH(bool, paused);
        QFETCH(bool, resumed);
        QFETCH(bool, packed);
        QFETCH(QString, said);
        askPostNow(true); // the box is shown
        Fixture f;
        // A marker in a name is never filled in by a later value (169.3).
        const qint64 a = f.add(QStringLiteral("a%1"));
        const qint64 b = f.add(QStringLiteral("b"), packed);
        if (resumed) { // its manifest engaged by an attempt set aside
            QVERIFY(f.queue.engineActivate(b));
            QVERIFY(f.queue.engineInterrupt(b, true, false, true));
        }
        QVERIFY(f.queue.engineActivate(a));
        f.queue.setPaused(paused);
        settle();
        f.panel->setPostNowVpn([effect](QString *why) {
            *why = QStringLiteral("no tunnel");
            return QueuePanel::VpnEffect(effect);
        });
        f.select({ b });
        // A step's percentage is no upload's.
        emit f.executor.stepProgress(a, PrepStep::Compress, 48);
        QString asked = f.asked(QueuePanel::Command::PostNow);
        QVERIFY(!asked.isEmpty());
        QVERIFY2(!asked.contains(QStringLiteral("Upload progress")), qPrintable(asked));
        emit f.executor.progress(a, 64, 1000, 36000);
        asked = f.asked(QueuePanel::Command::PostNow);
        QVERIFY2(asked.contains(QStringLiteral("Upload progress of “a%1”: 64 %")),
                 qPrintable(asked));
        // Set aside when the switch comes; what holds it back or calls it
        // off is said beside (reviews 165.3, 166.3, 167.2, 167.3).
        QVERIFY2(asked.startsWith(QStringLiteral(
                     "“b” goes right after the post being sent. When the switch comes, “a%1” is "
                     "set aside and comes back in 2nd place")),
                 qPrintable(asked));
        // Its preparation is said, never that the post being sent goes on
        // meanwhile: a pause or the VPN may hold it (168.2, 170.2).
        QCOMPARE(asked.contains(
                     QStringLiteral("“b” is prepared first: the switch waits until it is ready.")),
                 packed);
        QVERIFY2(!asked.contains(QStringLiteral("keeps sending")), qPrintable(asked));
        QCOMPARE(asked.contains(
                     QStringLiteral("The queue is paused: the switch waits for it to resume.")),
                 paused);
        // Its finalization may fail or wait (172.3, 173.2).
        QCOMPARE(asked.contains(QStringLiteral(
                     "“b” resumes a post: if all its articles are already confirmed, no switch "
                     "comes: ngPost tries to write its NZB from its history beside the post being "
                     "sent, which is not set aside.")),
                 resumed);
        // No other post is being prepared here (172.1).
        QVERIFY2(!asked.contains(QStringLiteral("the preparation of")), qPrintable(asked));
        QVERIFY2(f.richLabels.isEmpty(), qPrintable(f.richLabels.join(QLatin1Char('|'))));
        if (said.isEmpty())
            QVERIFY2(!asked.contains(QStringLiteral("VPN")), qPrintable(asked));
        else
            QVERIFY2(asked.contains(said), qPrintable(asked));
        QVERIFY(f.queue.intent().isNull()); // cancelled: nothing asked for
        // Another attempt of the same post, asked before the table caught up:
        // the figure was the last one's.
        QVERIFY(f.queue.engineInterrupt(a, true, false, true));
        QVERIFY(f.queue.engineActivate(a));
        asked = f.asked(QueuePanel::Command::PostNow);
        QVERIFY(!asked.isEmpty());
        QVERIFY2(!asked.contains(QStringLiteral("Upload progress")), qPrintable(asked));
        QCOMPARE(f.detail(a), QStringLiteral("Starting… · --:--:-- left"));
    }

    //! A target still to prepare takes the place of another post being
    //! prepared, which starts over: the question says so (review 172.1).
    void thePostNowQuestionSaysWhosePreparationStops()
    {
        askPostNow(true); // the box is shown
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"), true);
        const qint64 c = f.add(QStringLiteral("c"), true);
        QVERIFY(f.queue.engineActivate(a));
        QVERIFY(f.queue.engineBeginPreparation(b, { QStringLiteral("s"), 1, 0, 0, QString() }));
        settle();
        const QString stops = QStringLiteral(
            "If there is room for “c”, the preparation of “b” stops for it and starts over later.");
        f.select({ c });
        QString asked = f.asked(QueuePanel::Command::PostNow);
        QVERIFY2(asked.contains(stops), qPrintable(asked));
        // The post being prepared itself: nothing of its own stops.
        f.select({ b });
        asked = f.asked(QueuePanel::Command::PostNow);
        QVERIFY(!asked.isEmpty());
        QVERIFY2(!asked.contains(QStringLiteral("the preparation of")), qPrintable(asked));
        QVERIFY(f.queue.intent().isNull()); // cancelled: nothing asked for
    }

    //! Another preparation that would stop for it, started while asked: the
    //! question is asked again, naming it, never answered for the one gone
    //! (review 178.1).
    void postNowAsksAgainWhenAnotherPreparationWouldStop()
    {
        askPostNow(true); // the box is shown
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"), true);
        const qint64 c = f.add(QStringLiteral("c"), true);
        const qint64 d = f.add(QStringLiteral("d"), true);
        QVERIFY(f.queue.engineActivate(a));
        QVERIFY(f.queue.engineBeginPreparation(b, { QStringLiteral("s"), 1, 0, 0, QString() }));
        settle();
        f.select({ c });
        QStringList facts;
        QTimer answer;
        connect(&answer, &QTimer::timeout, this, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box)
                return;
            facts << box->informativeText();
            if (facts.size() == 1) {
                // b is ready, d is prepared now: d's would stop, not b's.
                QVERIFY(
                    f.queue.engineRecordPrepared(b,
                                                 { QStringLiteral("s"), 1, 0, 1000, QString() }));
                QVERIFY(
                    f.queue.engineBeginPreparation(d, { QStringLiteral("s"), 1, 0, 0, QString() }));
                settle();
                box->button(QMessageBox::Yes)->click();
            } else {
                box->button(QMessageBox::Cancel)->click();
            }
        });
        answer.start(5);
        f.panel->trigger(QueuePanel::Command::PostNow);
        answer.stop();
        QCOMPARE(facts.size(), 2);
        QVERIFY2(facts.first().contains(QStringLiteral("the preparation of “b” stops")),
                 qPrintable(facts.first()));
        QVERIFY2(facts.last().contains(QStringLiteral("the preparation of “d” stops")),
                 qPrintable(facts.last()));
        QVERIFY(f.queue.intent().isNull()); // the second was cancelled: nothing asked for
        QCOMPARE(f.queue.find(d)->lifecycle, Lifecycle::Preparing);
    }

    //! Posts dragged within the table say by the pointer where they go,
    //! between two rows ("N posts → position R"), or get the forbidden cursor
    //! and the reason their drop would get: on the place kept for a "post
    //! now", above the post being sent, each its own. The message line is
    //! left alone while they hover, and says the reason once dropped where
    //! refused (lot C7b.6c, design 158, review 184).
    void aDragSaysWhereItDropsOrWhyNot()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        const qint64 d = f.add(QStringLiteral("d"));
        const qint64 e = f.add(QStringLiteral("e"));
        QVERIFY(f.queue.engineActivate(a));
        QVERIFY(f.queue.postNow(c, f.queue.view()).ok());
        settle();
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, c, b, d, e }));
        f.panel->resize(900, 420);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        QVERIFY(!table->showDropIndicator()); // the drag's own line only (review 180.3)
        const Dragging drag{ f };
        const auto rowsOf = [&](const QList<qint64> &ids) { return drag.rows(ids); };
        const auto at = [&](qint64 post, bool upper) { return drag.at(post, upper); };
        const auto hover = [&](const QMimeData *mime, QPoint p) { return drag.hover(mime, p); };
        const auto drop = [&](const QMimeData *mime, QPoint p) { drag.drop(mime, p); };
        const QString shots = qEnvironmentVariable("NGPOST_QUEUE_SHOT_DIR");
        const QString beforeActive = QStringLiteral(
            "Nothing goes before the post being sent: use Post now.");
        const QString kept = QStringLiteral(
            "That place is kept for the post waiting to be posted now.");
        const QString stale = QStringLiteral(
            "The queue changed meanwhile: check the new order and try again.");
        const std::unique_ptr<QMimeData> dragged = rowsOf({ d });
        QVERIFY(hover(dragged.get(), at(e, true)));
        QCOMPARE(f.panel->dragHint(), QStringLiteral("1 post → position 4"));
        if (!shots.isEmpty())
            QVERIFY(f.panel->grab().save(shots + "/c7b6c-drag.png"));
        // On the place kept, then above the post being sent: refused, each
        // with its reason, the message line left alone; dropped there,
        // nothing moves and the message line says why.
        for (const auto &[before, why] : { std::pair(c, kept), std::pair(a, beforeActive) }) {
            const QString said = f.panel->lastMessage();
            QVERIFY(!hover(dragged.get(), at(before, true)));
            QCOMPARE(f.panel->dragHint(), why);
            QCOMPARE(f.panel->lastMessage(), said);
            if (!shots.isEmpty() && before == c)
                QVERIFY(f.panel->grab().save(shots + "/c7b6c-refused.png"));
            drop(dragged.get(), at(before, true));
            QVERIFY(f.panel->dragHint().isEmpty());
            QCOMPARE(f.panel->lastMessage(), why);
            QCOMPARE(f.queue.order(), (QList<qint64>{ a, c, b, d, e }));
        }
        // Over the posts again: what the last drop said stays, as any
        // command's, the drag's places said by the pointer alone.
        QVERIFY(hover(dragged.get(), at(c, false)));
        QCOMPARE(f.panel->dragHint(), QStringLiteral("1 post → position 3"));
        QVERIFY(!hover(dragged.get(), at(a, false))); // after a: the place kept
        QCOMPARE(f.panel->dragHint(), kept);
        QCOMPARE(f.panel->lastMessage(), beforeActive);
        // Gone from the table: nothing said any more, the message line as it was.
        drag.leave();
        QVERIFY(f.panel->dragHint().isEmpty());
        QCOMPARE(f.panel->lastMessage(), beforeActive);
        // Two posts below every row: at the end, where they are dropped.
        const std::unique_ptr<QMimeData> two = rowsOf({ b, d });
        const QRect last = table->visualRect(f.model()->index(f.model()->rowCount() - 1, 1));
        const QPoint below(last.center().x(), last.bottom() + 20);
        QVERIFY(below.y() < table->viewport()->height());
        QVERIFY(hover(two.get(), below));
        QCOMPARE(f.panel->dragHint(), QStringLiteral("2 posts → position 4"));
        drop(two.get(), below);
        QVERIFY(f.panel->dragHint().isEmpty());
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, c, e, b, d }));
        settle();                             // the table shows it
        QCOMPARE(f.model()->rowOf(b) + 1, 4); // the position it said
        QVERIFY(f.panel->lastMessage().isEmpty());
        // A drag of the queue as it was before: refused while it hovers, and
        // dropped.
        QVERIFY(!hover(dragged.get(), at(e, false)));
        QCOMPARE(f.panel->dragHint(), stale);
        QVERIFY(f.panel->lastMessage().isEmpty());
        drop(dragged.get(), at(e, false));
        QCOMPARE(f.panel->lastMessage(), stale);
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, c, e, b, d }));
    }

    //! What a hover said goes with the next move, even one Qt weighs without
    //! the queue (files, the dragged rows themselves), and once the drag
    //! ends; a hover never touches the message line, a command's message
    //! staying through it; an allowed drop's place is never said again over
    //! files (reviews 180.3, 180.4, 184).
    void aHoverForgetsWhatItSaidAndOnlyThat()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.engineActivate(a));
        settle();
        f.panel->resize(900, 420);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        const Dragging drag{ f };
        const QString beforeActive = QStringLiteral(
            "Nothing goes before the post being sent: use Post now.");
        QMimeData files;
        files.setUrls({ QUrl::fromLocalFile(QStringLiteral("/tmp/dropped.bin")) });
        const std::unique_ptr<QMimeData> mine = drag.rows({ c });
        QVERIFY(!drag.hover(mine.get(), drag.at(a, true)));
        QCOMPARE(f.panel->dragHint(), beforeActive);
        QVERIFY(f.panel->lastMessage().isEmpty());
        // Files next: weighed without the queue, the posts' refusal gone.
        QVERIFY(drag.hover(&files, drag.at(b, true), Qt::CopyAction));
        QVERIFY(f.panel->dragHint().isEmpty());
        drag.leave();
        // A command's message stays through a drag, refused or allowed, and
        // its end.
        f.select({ b });
        f.panel->trigger(QueuePanel::Command::Up); // b can't go before a either
        QCOMPARE(f.panel->lastMessage(), beforeActive);
        QVERIFY(!drag.hover(mine.get(), drag.at(a, true)));
        QVERIFY(drag.hover(mine.get(), drag.at(b, true)));
        QCOMPARE(f.panel->lastMessage(), beforeActive);
        drag.leave();
        QVERIFY(f.panel->dragHint().isEmpty());
        QCOMPARE(f.panel->lastMessage(), beforeActive);
        // Dropped where it said; files dragged then say nothing of it.
        QVERIFY(drag.hover(mine.get(), drag.at(b, true)));
        QCOMPARE(f.panel->dragHint(), QStringLiteral("1 post → position 2"));
        drag.drop(mine.get(), drag.at(b, true));
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, c, b }));
        QVERIFY(f.panel->lastMessage().isEmpty());
        settle();
        QVERIFY(drag.hover(&files, drag.at(b, true), Qt::CopyAction));
        QVERIFY(f.panel->dragHint().isEmpty());
        drag.leave();
    }

    //! Rows that change under a still pointer (Qt's auto scroll sends no move,
    //! a queue refreshed or another list shown sends none either): the drag
    //! is weighed again where it is, and dropped there where it said, or
    //! refused with the reason it then says; a place the platform was told
    //! was refused is never offered until the pointer moves, nor dropped on
    //! (reviews 180.2, 181, 184).
    void aDragIsWeighedAgainWhenRowsMoveUnderAStillPointer()
    {
        Fixture f;
        QList<qint64> ids;
        for (int i = 0; i < 30; ++i)
            ids << f.addAs(QStringLiteral("p%1").arg(i, 2, 10, QLatin1Char('0')), Origin::Quick);
        QVERIFY(f.queue.engineActivate(ids.first()));
        QVERIFY(f.queue.postNow(ids.at(5), f.queue.view()).ok()); // 2nd place kept
        settle();
        f.panel->resize(900, 420);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        const Dragging drag{ f };
        QTableView *table = f.panel->table();
        // Qt's auto scroll kept away from the point, whatever the height of the
        // rows (lower on Windows): only the scroll bar moves them here.
        table->setAutoScrollMargin(table->rowHeight(0) / 4);
        QScrollBar *bar = table->verticalScrollBar();
        QCOMPARE(bar->value(), 0);
        QVERIFY(bar->maximum() >= 10);
        const auto scrollRows = [&](int rows) {
            const bool perItem = table->verticalScrollMode() == QAbstractItemView::ScrollPerItem;
            bar->setValue(bar->value() + (perItem ? rows : rows * table->rowHeight(0)));
        };
        const qint64 moved = ids.last();
        const std::unique_ptr<QMimeData> mine = drag.rows({ moved });
        // Before the 2nd row, the place kept: refused. Away from the margins.
        const QPoint p = drag.at(f.model()->postIdAt(1), true);
        QVERIFY(p.y() > 2 * table->autoScrollMargin());
        QVERIFY(!drag.hover(mine.get(), p));
        QCOMPARE(f.panel->dragHint(),
                 QStringLiteral("That place is kept for the post waiting to be posted now."));
        // Five rows on: allowed there, but the platform still refuses it.
        scrollRows(5);
        QCOMPARE(table->rowAt(p.y()), 6);
        QVERIFY(f.panel->dragHint().isEmpty()); // that refusal no longer applies
        // Released there, nothing drops, whatever reaches the table (181.1),
        // and no reason is said: there was none.
        const QList<qint64> unmoved = f.queue.order();
        drag.drop(mine.get(), p);
        settle();
        QCOMPARE(f.queue.order(), unmoved);
        QVERIFY(f.panel->lastMessage().isEmpty());
        QVERIFY(drag.hover(mine.get(), p)); // moved: offered
        QCOMPARE(f.panel->dragHint(), QStringLiteral("1 post → position 7"));
        // Five more: the row under it now, and dropped there.
        scrollRows(5);
        QCOMPARE(table->rowAt(p.y()), 11);
        QCOMPARE(f.panel->dragHint(), QStringLiteral("1 post → position 12"));
        drag.drop(mine.get(), p);
        settle();
        QCOMPARE(f.model()->rowOf(moved), 11);
        QCOMPARE(f.queue.order().indexOf(moved), 11);
        // The queue changed under it: the drag, of the queue as it was,
        // refused, and dropped there as the platform last heard it may.
        const std::unique_ptr<QMimeData> again = drag.rows({ moved });
        QVERIFY(drag.hover(again.get(), p));
        QVERIFY(!f.panel->dragHint().isEmpty());
        f.addAs(QStringLiteral("late"), Origin::Quick);
        settle();
        const QString stale = QStringLiteral(
            "The queue changed meanwhile: check the new order and try again.");
        QCOMPARE(f.panel->dragHint(), stale);
        QVERIFY(f.panel->lastMessage().isEmpty());
        const QList<qint64> late = f.queue.order();
        drag.drop(again.get(), p);
        settle();
        QCOMPARE(f.queue.order(), late);
        QCOMPARE(f.panel->lastMessage(), stale);
        // Another list shown under a still pointer, Qt resetting the table:
        // nothing said there any more, nothing dropped (181.2).
        QVERIFY(f.queue.deferEntries({ ids.at(20) }).ok());
        settle();
        const std::unique_ptr<QMimeData> fresh = drag.rows({ moved });
        QVERIFY(drag.hover(fresh.get(), p));
        QVERIFY(!f.panel->dragHint().isEmpty());
        f.button(QStringLiteral("queueDomain_deferred"))->click();
        settle();
        QVERIFY(f.panel->dragHint().isEmpty());
        const QList<qint64> session = f.queue.order();
        drag.drop(fresh.get(), p);
        settle();
        QCOMPARE(f.queue.order(), session);
    }

    //! The table moved under a still pointer (a message above it on more
    //! lines or fewer, a bar shown or hidden): the drag is weighed again
    //! where the pointer is, and dropped where it then said (review 182);
    //! moved with the window, no event telling it, never dropped elsewhere,
    //! and the drop says why; nor when Qt refuses it by itself (185.3, 187).
    void aDragIsWeighedAgainWhenTheTableMovesUnderIt()
    {
        Fixture f;
        QList<qint64> ids;
        for (int i = 0; i < 12; ++i)
            ids << f.addAs(QStringLiteral("p%1").arg(i, 2, 10, QLatin1Char('0')), Origin::Quick);
        QVERIFY(f.queue.engineActivate(ids.first()));
        settle();
        f.panel->resize(900, 640);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        const Dragging drag{ f };
        QTableView *table = f.panel->table();
        QWidget *viewport = table->viewport();
        const qint64 moved = ids.last();
        const std::unique_ptr<QMimeData> mine = drag.rows({ moved });
        // Room below the table, given to the top later: it moves, same size.
        const int shift = 2 * table->rowHeight(0);
        const QMargins margins = f.panel->layout()->contentsMargins();
        f.panel->layout()->setContentsMargins(margins + QMargins(0, 0, 0, shift));
        f.panel->layout()->activate();
        const QRect before = table->geometry();
        // Still on the screen: before the 6th row.
        const QPoint pointer = viewport->mapToGlobal(drag.at(ids.at(5), true));
        QVERIFY(drag.hover(mine.get(), viewport->mapFromGlobal(pointer)));
        QCOMPARE(f.panel->dragHint(), QStringLiteral("1 post → position 6"));
        // Everything above the table two rows taller: it moves down under it.
        f.panel->layout()->setContentsMargins(margins + QMargins(0, shift, 0, 0));
        f.panel->layout()->activate();
        QCOMPARE(table->geometry(), before.translated(0, shift));
        QCOMPARE(table->rowAt(viewport->mapFromGlobal(pointer).y()), 3);
        QCOMPARE(f.panel->dragHint(), QStringLiteral("1 post → position 4"));
        drag.drop(mine.get(), viewport->mapFromGlobal(pointer));
        settle();
        QCOMPARE(f.queue.order().indexOf(moved), 3);
        QVERIFY(f.panel->lastMessage().isEmpty());
        const QString rowsMoved = QStringLiteral(
            "The rows moved under the pointer: nothing was moved.");
        // A place shown, and a drop Qt refuses by itself before the model is
        // asked, as over the dragged rows once the window moved under them
        // (their source unknown offscreen, an action it takes no drop for
        // stands in): nothing moves, and the drop says why (review 187).
        const std::unique_ptr<QMimeData> first = drag.rows({ moved });
        const QPoint here = drag.at(ids.at(5), true);
        QVERIFY(drag.hover(first.get(), here));
        QVERIFY(!f.panel->dragHint().isEmpty());
        const QList<qint64> unmoved = f.queue.order();
        QDropEvent link(QPointF(here), Qt::LinkAction, first.get(), Qt::LeftButton, Qt::NoModifier);
        QCOMPARE(link.dropAction(), Qt::LinkAction);
        QCoreApplication::sendEvent(viewport, &link);
        settle();
        QCOMPARE(f.queue.order(), unmoved);
        QCOMPARE(f.panel->lastMessage(), rowsMoved);
        f.select({ ids.at(7) });
        f.panel->trigger(QueuePanel::Command::Hold); // done: says nothing
        settle();
        QVERIFY(f.panel->lastMessage().isEmpty());
        // The window moved up a row under a still pointer, the table with it
        // and nothing telling it: the drop takes no place but the one the
        // drag said, and says why (review 185.3).
        const std::unique_ptr<QMimeData> again = drag.rows({ moved });
        const int row = f.model()->rowOf(ids.at(5));
        const QPoint still = viewport->mapToGlobal(drag.at(ids.at(5), true));
        QVERIFY(drag.hover(again.get(), viewport->mapFromGlobal(still)));
        const QString said = f.panel->dragHint();
        QCOMPARE(said, QStringLiteral("1 post → position %1").arg(row));
        f.panel->move(f.panel->pos() - QPoint(0, table->rowHeight(0)));
        QTRY_COMPARE(table->rowAt(viewport->mapFromGlobal(still).y()), row + 1);
        QCOMPARE(f.panel->dragHint(), said);
        drag.drop(again.get(), viewport->mapFromGlobal(still));
        settle();
        QCOMPARE(f.queue.order(), unmoved);
        QCOMPARE(f.panel->lastMessage(), rowsMoved);
    }

    //! A drag never moves the table: what it says goes by the pointer, the
    //! message line above left alone until it drops, even over two places a
    //! still pointer in one row takes in turn, refused for reasons of
    //! different lengths (review 184: the table moved under it, onto the
    //! other reason, and back). The table moved or shrunk until a still
    //! pointer is off its rows: nothing offered there, nor dropped (183).
    void aDragNeverMovesTheTableAndOffersNothingOffTheRows()
    {
        Fixture f;
        QList<qint64> ids;
        for (int i = 0; i < 12; ++i)
            ids << f.addAs(QStringLiteral("p%1").arg(i, 2, 10, QLatin1Char('0')), Origin::Quick);
        QVERIFY(f.queue.engineActivate(ids.first()));
        QVERIFY(f.queue.postNow(ids.at(2), f.queue.view()).ok()); // 2nd place kept
        settle();
        f.panel->resize(900, 640);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        auto *message = f.panel->findChild<QLabel *>(QStringLiteral("queueMessage"));
        QVERIFY(message);
        message->setMaximumWidth(80); // a reason said there on several lines
        settle();
        const Dragging drag{ f };
        QTableView *table = f.panel->table();
        QWidget *viewport = table->viewport();
        const std::unique_ptr<QMimeData> mine = drag.rows({ ids.last() });
        const QString beforeActive = QStringLiteral(
            "Nothing goes before the post being sent: use Post now.");
        const QString kept = QStringLiteral(
            "That place is kept for the post waiting to be posted now.");
        struct Moves : QObject
        {
            int count = 0;
            bool eventFilter(QObject *, QEvent *event) override
            {
                count += event->type() == QEvent::Move || event->type() == QEvent::Resize ? 1 : 0;
                return false;
            }
        } moves;
        table->installEventFilter(&moves);
        const QRect where = table->geometry();
        // The first row's two halves: before the post being sent, then on the
        // place kept after it, each its reason, the table never moving.
        for (const auto &[upper, why] : { std::pair(true, beforeActive), std::pair(false, kept) }) {
            QVERIFY(!drag.hover(mine.get(), drag.at(ids.first(), upper)));
            for (int i = 0; i < 4; ++i)
                settle();
            QCOMPARE(f.panel->dragHint(), why);
            QVERIFY(f.panel->lastMessage().isEmpty());
        }
        table->removeEventFilter(&moves);
        QCOMPARE(moves.count, 0);
        QCOMPARE(table->geometry(), where);
        // Dropped there: nothing moves, the message line says why.
        const QList<qint64> unmoved = f.queue.order();
        drag.drop(mine.get(), drag.at(ids.first(), false));
        settle();
        QCOMPARE(f.queue.order(), unmoved);
        QCOMPARE(f.panel->lastMessage(), kept);
        message->setMaximumWidth(QWIDGETSIZE_MAX);
        settle();
        // Refused at the top, then the table moved down past the still
        // pointer: off the rows, its reason no longer said.
        const QMargins margins = f.panel->layout()->contentsMargins();
        const QMargins lowered = margins + QMargins(0, 3 * table->rowHeight(0), 0, 0);
        const std::unique_ptr<QMimeData> middle = drag.rows({ ids.at(3) });
        const QPoint first = viewport->mapToGlobal(drag.at(ids.first(), true));
        QVERIFY(!drag.hover(middle.get(), viewport->mapFromGlobal(first)));
        QCOMPARE(f.panel->dragHint(), beforeActive);
        f.panel->layout()->setContentsMargins(lowered);
        f.panel->layout()->activate();
        QVERIFY(viewport->mapFromGlobal(first).y() < 0);
        QVERIFY(f.panel->dragHint().isEmpty());
        drag.leave();
        f.panel->layout()->setContentsMargins(margins);
        f.panel->layout()->activate();
        // Offered near the top, then moved the same way: nothing offered
        // there, nor dropped (183.1).
        const QPoint high = viewport->mapToGlobal(drag.at(f.model()->postIdAt(2), true));
        QVERIFY(drag.hover(middle.get(), viewport->mapFromGlobal(high)));
        QCOMPARE(f.panel->dragHint(), QStringLiteral("1 post → position 3"));
        f.panel->layout()->setContentsMargins(lowered);
        f.panel->layout()->activate();
        QVERIFY(viewport->mapFromGlobal(high).y() < 0);
        QVERIFY(f.panel->dragHint().isEmpty());
        drag.drop(middle.get(), viewport->mapFromGlobal(high));
        settle();
        QCOMPARE(f.queue.order(), unmoved);
        f.panel->layout()->setContentsMargins(margins);
        f.panel->layout()->activate();
        // Offered there again, then the window moved down past the still
        // pointer, nothing telling the table: dropped above its rows, nothing
        // moves, and the drop says why (review 186).
        QVERIFY(drag.hover(middle.get(), viewport->mapFromGlobal(high)));
        QCOMPARE(f.panel->dragHint(), QStringLiteral("1 post → position 3"));
        QCOMPARE(f.panel->lastMessage(), kept);
        const QPoint place = f.panel->pos();
        f.panel->move(place + QPoint(0, 3 * table->rowHeight(0)));
        QTRY_VERIFY(viewport->mapFromGlobal(high).y() < 0);
        QCOMPARE(f.panel->dragHint(), QStringLiteral("1 post → position 3"));
        drag.drop(middle.get(), viewport->mapFromGlobal(high));
        settle();
        QCOMPARE(f.queue.order(), unmoved);
        QCOMPARE(f.panel->lastMessage(),
                 QStringLiteral("The rows moved under the pointer: nothing was moved."));
        f.panel->move(place);
        QTRY_COMPARE(viewport->mapFromGlobal(high), drag.at(f.model()->postIdAt(2), true));
        // The last row offered, but dropped off the rows (the table moved by
        // some way no move told of): nothing drops.
        const int top = table->y();
        const QPoint lower = viewport->mapToGlobal(drag.at(ids.last(), true));
        QVERIFY(drag.hover(middle.get(), viewport->mapFromGlobal(lower)));
        QVERIFY(!f.panel->dragHint().isEmpty());
        drag.drop(middle.get(), QPoint(viewport->width() / 2, viewport->height() + 5));
        settle();
        QCOMPARE(f.queue.order(), unmoved);
        // Offered again, then the table shrunk from below past it.
        QVERIFY(drag.hover(mine.get(), viewport->mapFromGlobal(lower)));
        QVERIFY(!f.panel->dragHint().isEmpty());
        const int cut = viewport->height() - viewport->mapFromGlobal(lower).y() + 10;
        f.panel->layout()->setContentsMargins(margins + QMargins(0, 0, 0, cut));
        f.panel->layout()->activate();
        QCOMPARE(table->y(), top);
        QVERIFY(!viewport->rect().contains(viewport->mapFromGlobal(lower)));
        QVERIFY(f.panel->dragHint().isEmpty());
        drag.drop(mine.get(), viewport->mapFromGlobal(lower));
        settle();
        QCOMPARE(f.queue.order(), unmoved);
    }

    //! On the post a "post now" waits for, Post now cancels it: the one shown
    //! when its menu opened, even prepared meanwhile; one replaced meanwhile
    //! is said, never cancelled; a switch under way cannot be (review 158).
    void postNowCancelsTheOneItWaitsFor()
    {
        using C = QueuePanel::Command;
        askPostNow(false);
        const auto asking = qScopeGuard([] { askPostNow(true); });
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"), true);
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.engineActivate(a));
        settle();
        f.select({ b });
        QCOMPARE(f.panel->action(C::PostNow)->text(), QStringLiteral("Post now"));
        f.panel->trigger(C::PostNow);
        settle();
        QCOMPARE(f.queue.intent().targetPostId, b);
        QCOMPARE(f.panel->action(C::PostNow)->text(), QStringLiteral("Cancel “Post now”"));
        QVERIFY(f.enabled(C::PostNow));
        f.select({ c }); // not the post it waits for
        QCOMPARE(f.panel->action(C::PostNow)->text(), QStringLiteral("Post now"));
        // One at a time: greyed, said why, and never asked about then
        // refused, the question shown or not (review 173.3).
        QVERIFY(!f.enabled(C::PostNow));
        QVERIFY2(f.panel->action(C::PostNow)
                     ->toolTip()
                     .contains(QStringLiteral(
                         "Another post waits to be posted now: cancel its “Post now” first")),
                 qPrintable(f.panel->action(C::PostNow)->toolTip()));
        f.panel->trigger(C::PostNow);
        settle();
        QCOMPARE(f.queue.intent().targetPostId, b);
        QCOMPARE(f.panel->lastMessage(),
                 QStringLiteral("Another post is already waiting to be posted now."));
        askPostNow(true);
        QVERIFY(f.asked(C::PostNow).isEmpty());
        askPostNow(false);
        QCOMPARE(f.queue.intent().targetPostId, b);
        f.select({ b, c });
        QCOMPARE(f.panel->action(C::PostNow)->text(), QStringLiteral("Post now"));

        // Prepared while its menu is open: the same one, cancelled.
        f.select({ b });
        QTableView *table = f.panel->table();
        const QPoint at = table->visualRect(f.model()->index(f.model()->rowOf(b), 1)).center();
        QContextMenuEvent onB = menuAt(QContextMenuEvent::Mouse, table->viewport(), at);
        QVERIFY(withMenu(table->viewport(), onB, [&](QMenu *menu) {
            QVERIFY(textsOf(menu).contains(QStringLiteral("Cancel “Post now”")));
            QVERIFY(f.queue.engineBeginPreparation(b, { QStringLiteral("s"), 1, 0, 0, QString() }));
            QVERIFY(
                f.queue.engineRecordPrepared(b, { QStringLiteral("s"), 1, 0, 1000, QString() }));
            settle();
            f.panel->action(C::PostNow)->trigger();
        }));
        QVERIFY(f.queue.intent().isNull());
        QCOMPARE(f.panel->lastMessage(),
                 QStringLiteral("“Post now” cancelled: the post being sent keeps its place."));
        QCOMPARE(f.queue.order().indexOf(b), 1); // still next

        // Replaced while its menu is open: the new one stays.
        settle(); // the table shows it cancelled
        QCOMPARE(f.panel->action(C::PostNow)->text(), QStringLiteral("Post now"));
        f.panel->trigger(C::PostNow);
        settle();
        const QString first = f.queue.intent().intentId;
        QVERIFY(!first.isEmpty());
        QContextMenuEvent onBAgain = menuAt(QContextMenuEvent::Mouse, table->viewport(), at);
        QVERIFY(withMenu(table->viewport(), onBAgain, [&](QMenu *) {
            QVERIFY(f.queue.cancelPostNow(first).ok());
            QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
            settle();
            f.panel->action(C::PostNow)->trigger();
        }));
        QVERIFY(!f.queue.intent().isNull());
        QVERIFY(f.queue.intent().intentId != first);
        QCOMPARE(f.panel->lastMessage(),
                 QStringLiteral("That “Post now” was over meanwhile: nothing was cancelled."));

        // Hidden by the filter while its menu is open: nothing is cancelled.
        auto *search = f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"));
        QContextMenuEvent onBHidden = menuAt(QContextMenuEvent::Mouse, table->viewport(), at);
        QVERIFY(withMenu(table->viewport(), onBHidden, [&](QMenu *) {
            search->setText(QStringLiteral("nothing like it"));
            settle();
            f.panel->action(C::PostNow)->trigger();
        }));
        QVERIFY(!f.queue.intent().isNull());
        QCOMPARE(f.panel->lastMessage(),
                 QStringLiteral("One of these posts is hidden by the filter: nothing was done."));
        search->clear();
        f.select({ b });
        QCOMPARE(f.panel->selectedPostIds(), QList<qint64>{ b });

        // A switch under way: greyed, said why.
        QVERIFY(f.queue.engineSetIntentSwitching());
        settle();
        QVERIFY(!f.enabled(C::PostNow));
        QVERIFY2(f.panel->action(C::PostNow)
                     ->toolTip()
                     .contains(QStringLiteral("The switch to the post to post now is in progress")),
                 qPrintable(f.panel->action(C::PostNow)->toolTip()));
        f.panel->trigger(C::PostNow);
        QVERIFY(!f.queue.intent().isNull());
        QCOMPARE(f.panel->lastMessage(),
                 QStringLiteral("The switch to the post to post now is in progress."));
        // On another post too: nothing can be cancelled any more (174.2).
        f.select({ c });
        QVERIFY(!f.enabled(C::PostNow));
        QVERIFY2(f.panel->action(C::PostNow)
                     ->toolTip()
                     .contains(QStringLiteral("The switch to the post to post now is in progress")),
                 qPrintable(f.panel->action(C::PostNow)->toolTip()));
        QVERIFY2(!f.panel->action(C::PostNow)->toolTip().contains(QStringLiteral("cancel")),
                 qPrintable(f.panel->action(C::PostNow)->toolTip()));
        f.panel->trigger(C::PostNow);
        QCOMPARE(f.queue.intent().targetPostId, b);
        QCOMPARE(f.panel->lastMessage(),
                 QStringLiteral("The switch to the post to post now is in progress."));
    }

    //! The row a "post now" waits for says what for, and its "Cancel" link
    //! cancels it, the selection untouched; its double click opens nothing
    //! (review 158 Q5).
    void theRowOfAPostNowSaysWhatForAndCancels()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"), true);
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.engineActivate(a));
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        QCOMPARE(f.detail(b), QStringLiteral("Post now: waiting for its preparation"));
        QVERIFY(f.queue.engineBeginPreparation(b, { QStringLiteral("s"), 1, 0, 0, QString() }));
        settle();
        // What it waits for, never a start: steps may remain (review 164.3).
        QVERIFY2(f.detail(b).endsWith(QStringLiteral(" · Post now: waiting for its preparation")),
                 qPrintable(f.detail(b)));
        f.queue.setPaused(true); // its next step waits too (163.6)
        settle();
        QVERIFY2(f.detail(b).endsWith(QStringLiteral(" · Post now: waits for the queue to resume")),
                 qPrintable(f.detail(b)));
        f.queue.setPaused(false);
        QVERIFY(f.queue.engineRecordPrepared(b, { QStringLiteral("s"), 1, 0, 1000, QString() }));
        settle();
        QCOMPARE(f.detail(b),
                 QStringLiteral("Post now: waiting to take over from the post being sent"));
        f.queue.setPaused(true);
        settle();
        QCOMPARE(f.detail(b), QStringLiteral("Post now: waits for the queue to resume"));
        f.queue.setPaused(false);
        settle();

        f.panel->resize(1200, 400);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        f.select({ c });
        QTableView *table = f.panel->table();
        auto *delegate = qobject_cast<QueueItemDelegate *>(table->itemDelegate());
        QVERIFY(delegate);
        const auto linkOf = [&](qint64 id) {
            const QModelIndex cell = f.model()->index(f.model()->rowOf(id),
                                                      QueueTableModel::ProgressColumn);
            QStyleOptionViewItem option;
            option.rect = table->visualRect(cell);
            option.font = table->font();
            return delegate->linkRect(option, cell);
        };
        QVERIFY(!linkOf(b).isNull());
        QVERIFY(linkOf(c).isNull());
        QVERIFY(linkOf(a).isNull());
        QHelpEvent hover(QEvent::ToolTip,
                         linkOf(b).center(),
                         table->viewport()->mapToGlobal(linkOf(b).center()));
        QApplication::sendEvent(table->viewport(), &hover);
        QCOMPARE(QToolTip::text(),
                 QStringLiteral("Cancel “Post now”: the post being sent keeps its place"));
        // The link's alone: gone once the pointer leaves it (review 170.3).
        QVERIFY(QToolTip::isVisible());
        const QPoint left(linkOf(b).left() - 30, linkOf(b).center().y());
        QMouseEvent leaving(QEvent::MouseMove,
                            left,
                            table->viewport()->mapToGlobal(left),
                            Qt::NoButton,
                            Qt::NoButton,
                            Qt::NoModifier);
        QApplication::sendEvent(table->viewport(), &leaving);
        QTRY_VERIFY(!QToolTip::isVisible());
        QToolTip::hideText();
        // A Shift click ranges from where Qt anchors it, the same after a
        // click on the link: that press is never Qt's (review 166.2).
        QTest::mouseClick(table->viewport(), Qt::LeftButton, Qt::ShiftModifier, centreOf(f, c));
        f.select({ c }); // anchored by that first Shift click, then kept
        QTest::mouseClick(table->viewport(), Qt::LeftButton, Qt::ShiftModifier, centreOf(f, c));
        const QList<qint64> ranged = f.panel->selectedPostIds();
        f.select({ c });
        QTest::mouseClick(table->viewport(), Qt::LeftButton, {}, linkOf(b).center());
        QCOMPARE(f.panel->selectedPostIds(), QList<qint64>{ c }); // the click selects nothing
        QTest::mouseClick(table->viewport(), Qt::LeftButton, Qt::ShiftModifier, centreOf(f, c));
        QCOMPARE(f.panel->selectedPostIds(), ranged);
        f.select({ c });
        settle();
        QVERIFY(f.queue.intent().isNull());
        QCOMPARE(f.panel->lastMessage(),
                 QStringLiteral("“Post now” cancelled: the post being sent keeps its place."));
        QCOMPARE(f.panel->selectedPostIds(), QList<qint64>{ c });
        QVERIFY(linkOf(b).isNull());

        // Two clicks before its row is repainted: cancelled once, the second
        // one never said to come too late.
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        QWidget *viewport = table->viewport();
        QPoint on = linkOf(b).center();
        QTest::mouseClick(viewport, Qt::LeftButton, {}, on);
        QTest::mouseClick(viewport, Qt::LeftButton, {}, on);
        settle();
        QVERIFY(f.queue.intent().isNull());
        QCOMPARE(f.panel->lastMessage(),
                 QStringLiteral("“Post now” cancelled: the post being sent keeps its place."));

        // Held on the link past the double click interval, then pressed again
        // at once: no double click, Qt measuring from the press, and the row
        // is clicked as any other (review 169.2).
        QTest::qWait(QApplication::doubleClickInterval() + 50);
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        on = linkOf(b).center();
        QTest::mousePress(viewport, Qt::LeftButton, {}, on);
        QTest::qWait(QApplication::doubleClickInterval() + 50);
        QTest::mouseRelease(viewport, Qt::LeftButton, {}, on);
        settle();
        QVERIFY(f.queue.intent().isNull());
        QVERIFY(linkOf(b).isNull());
        QTest::mouseClick(viewport, Qt::LeftButton, {}, on);
        QCOMPARE(f.panel->selectedPostIds(), QList<qint64>{ b });
        f.select({ c });
        // Then a double click on another post: it opens, the click on the
        // link holding back no double click elsewhere (review 168.4).
        QTest::qWait(QApplication::doubleClickInterval() + 50);
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        on = linkOf(b).center();
        QSignalSpy opened(f.panel.get(), &QueuePanel::editRequested);
        QTest::mouseClick(viewport, Qt::LeftButton, {}, on);
        settle();
        QVERIFY(f.queue.intent().isNull());
        const QPoint onC = centreOf(f, c);
        QTest::mousePress(viewport, Qt::LeftButton, {}, onC);
        QTest::mouseRelease(viewport, Qt::LeftButton, {}, onC);
        QTest::mouseDClick(viewport, Qt::LeftButton, {}, onC);
        QTest::mouseRelease(viewport, Qt::LeftButton, {}, onC);
        QCOMPARE(opened.count(), 1);
        f.select({ c });

        // A double click on it, as the system sends it: cancelled, nothing
        // opened.
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        QTest::qWait(QApplication::doubleClickInterval() + 50); // the clicks above are over
        QSignalSpy editing(f.panel.get(), &QueuePanel::editRequested);
        on = linkOf(b).center();
        QTest::mousePress(viewport, Qt::LeftButton, {}, on);
        QTest::mouseRelease(viewport, Qt::LeftButton, {}, on);
        QTest::mouseDClick(viewport, Qt::LeftButton, {}, on);
        QTest::mouseRelease(viewport, Qt::LeftButton, {}, on);
        settle();
        QVERIFY(f.queue.intent().isNull());
        QCOMPARE(f.panel->lastMessage(),
                 QStringLiteral("“Post now” cancelled: the post being sent keeps its place."));
        QCOMPARE(editing.count(), 0);
        QCOMPARE(f.panel->selectedPostIds(), QList<qint64>{ c });

        // Its row repainted between the two presses, the link gone with what
        // it cancelled: the rest of that double click, held and moved, is
        // still the link's (review 167.1).
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        QTest::qWait(QApplication::doubleClickInterval() + 50);
        // Qt's last press on that very cell: its double click would be one.
        QTest::mouseClick(viewport, Qt::LeftButton, {}, QPoint(linkOf(b).left() - 30, on.y()));
        f.select({ c });
        QTest::qWait(QApplication::doubleClickInterval() + 50);
        QSignalSpy doubled(table, &QAbstractItemView::doubleClicked);
        ChildrenCounter dragged;
        QTest::mouseClick(viewport, Qt::LeftButton, {}, on);
        settle();
        QVERIFY(f.queue.intent().isNull());
        QVERIFY(linkOf(b).isNull());
        table->installEventFilter(&dragged);
        // Its second press, as Qt Widgets delivers it: a double click alone.
        QTest::mouseDClick(viewport, Qt::LeftButton, {}, on);
        for (QPoint at = on; at.y() < on.y() + 72;) {
            at += QPoint(-8, 12);
            QMouseEvent move(QEvent::MouseMove,
                             at,
                             viewport->mapToGlobal(at),
                             Qt::NoButton,
                             Qt::LeftButton,
                             Qt::NoModifier);
            QApplication::sendEvent(viewport, &move);
        }
        QTest::mouseRelease(viewport, Qt::LeftButton, {}, on + QPoint(-48, 72));
        table->removeEventFilter(&dragged);
        settle();
        QCOMPARE(dragged.added, 0);
        QCOMPARE(doubled.count(), 0);
        QCOMPARE(editing.count(), 0);
        QCOMPARE(f.panel->selectedPostIds(), QList<qint64>{ c });
        // A new "post now" drawn there before the rest of that double click:
        // never cancelled by it (review 168.1).
        QTest::qWait(QApplication::doubleClickInterval() + 50);
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        QTest::mouseClick(viewport, Qt::LeftButton, {}, on);
        QVERIFY(f.queue.intent().isNull());
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        QVERIFY(!linkOf(b).isNull());
        const QString renewed = f.queue.intent().intentId;
        QTest::mouseDClick(viewport, Qt::LeftButton, {}, on);
        QTest::mouseRelease(viewport, Qt::LeftButton, {}, on);
        settle();
        QCOMPARE(f.queue.intent().intentId, renewed);
        QCOMPARE(f.panel->selectedPostIds(), QList<qint64>{ c });
        QVERIFY(f.queue.cancelPostNow(renewed).ok());
        settle();
        // A third press at once, which Qt delivers as a press of its own:
        // the row is clicked as any other (review 169.1).
        QTest::mouseClick(viewport, Qt::LeftButton, {}, on);
        QCOMPARE(f.panel->selectedPostIds(), QList<qint64>{ b });
        f.select({ c });
        // A press elsewhere since the one on the link, on a label taking no
        // focus: a double click the table is given then began there, and is
        // Qt's (review 170.1).
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        QTest::qWait(QApplication::doubleClickInterval() + 50);
        QTest::mouseClick(viewport, Qt::LeftButton, {}, on);
        settle();
        QVERIFY(f.queue.intent().isNull());
        QLabel *label = nullptr;
        for (QLabel *each : f.panel->findChildren<QLabel *>())
            if (each->isVisible() && each->focusPolicy() == Qt::NoFocus)
                label = each;
        QVERIFY(label);
        QTest::mouseClick(label, Qt::LeftButton);
        QVERIFY(table->hasFocus());
        const QPoint onA = centreOf(f, a);
        QTest::mouseDClick(viewport, Qt::LeftButton, {}, onA);
        QTest::mouseRelease(viewport, Qt::LeftButton, {}, onA);
        QCOMPARE(f.panel->selectedPostIds(), QList<qint64>{ a });
        f.select({ c });
        // The focus moved by the keyboard in between, Ctrl+F: no press, and
        // the double click is still the link's, never Qt's "Open" (170.1).
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        QTest::qWait(QApplication::doubleClickInterval() + 50);
        // Qt's last press on that very cell: its double click would be one.
        QTest::mouseClick(viewport, Qt::LeftButton, {}, QPoint(linkOf(b).left() - 30, on.y()));
        f.select({ c });
        QTest::qWait(QApplication::doubleClickInterval() + 50);
        QTest::mouseClick(viewport, Qt::LeftButton, {}, on);
        settle();
        QVERIFY(f.queue.intent().isNull());
        QTest::keyClick(table, Qt::Key_F, Qt::ControlModifier);
        auto *search = f.panel->findChild<QLineEdit *>(QStringLiteral("queueSearch"));
        QVERIFY(search && search->hasFocus());
        QSignalSpy doubledThen(table, &QAbstractItemView::doubleClicked);
        QSignalSpy openedThen(f.panel.get(), &QueuePanel::editRequested);
        QTest::mouseDClick(viewport, Qt::LeftButton, {}, on);
        QTest::mouseRelease(viewport, Qt::LeftButton, {}, on);
        QCOMPARE(doubledThen.count(), 0);
        QCOMPARE(openedThen.count(), 0);
        QCOMPARE(f.panel->selectedPostIds(), QList<qint64>{ c });
        f.select({ c });

        // Not saved: still pending, and the link cancels it when clicked
        // again (review 163.3).
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        f.store.failNextCommits(1);
        on = linkOf(b).center();
        QTest::mouseClick(viewport, Qt::LeftButton, {}, on);
        settle();
        QVERIFY(!f.queue.intent().isNull());
        QCOMPARE(f.panel->lastMessage(),
                 QStringLiteral("The change could not be saved; nothing was changed."));
        QTest::qWait(QApplication::doubleClickInterval() + 50); // a click of its own
        QTest::mouseClick(viewport, Qt::LeftButton, {}, on);
        settle();
        QVERIFY(f.queue.intent().isNull());

        // Replaced between the press and the release: the new one stays
        // (review 163.4).
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        const QString pressed = f.queue.intent().intentId;
        QTest::qWait(QApplication::doubleClickInterval() + 50);
        QTest::mousePress(viewport, Qt::LeftButton, {}, on);
        QVERIFY(f.queue.cancelPostNow(pressed).ok());
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        QTest::mouseRelease(viewport, Qt::LeftButton, {}, on);
        settle();
        QVERIFY(!f.queue.intent().isNull());
        QVERIFY(f.queue.intent().intentId != pressed);
        QCOMPARE(f.panel->lastMessage(),
                 QStringLiteral("That “Post now” was over meanwhile: nothing was cancelled."));

        // A press on the link released beside it, in its cell or off the
        // rows, then a gesture from there released on it: none cancels
        // (review 164.2).
        const QString kept = f.queue.intent().intentId;
        const QPoint beside(linkOf(b).left() - 30, on.y());
        const QPoint below(
            on.x(),
            table->visualRect(f.model()->index(f.model()->rowCount() - 1, 0)).bottom() + 20);
        QVERIFY(table->indexAt(beside) == table->indexAt(on));
        QVERIFY(!table->indexAt(below).isValid());
        for (const QPoint &off : { beside, below }) {
            QTest::mousePress(viewport, Qt::LeftButton, {}, on);
            QTest::mouseRelease(viewport, Qt::LeftButton, {}, off);
            QTest::qWait(QApplication::doubleClickInterval() + 50); // two gestures, no double click
            QTest::mousePress(viewport, Qt::LeftButton, {}, beside);
            QTest::mouseRelease(viewport, Qt::LeftButton, {}, on);
            QTest::qWait(QApplication::doubleClickInterval() + 50);
            settle();
            QCOMPARE(f.queue.intent().intentId, kept);
        }
        // Pressed on the link, then moved with the button down: the link's
        // gesture, never a drag of the selected rows (review 165.1).
        f.select({ c });
        settle();
        const QList<qint64> order = f.queue.order(Domain::Session);
        ChildrenCounter drags;
        table->installEventFilter(&drags);
        QTest::mousePress(viewport, Qt::LeftButton, {}, on);
        QPoint to = on;
        for (int step = 0; step < 6; ++step) {
            to += QPoint(-8, 12);
            QMouseEvent move(QEvent::MouseMove,
                             to,
                             viewport->mapToGlobal(to),
                             Qt::NoButton,
                             Qt::LeftButton,
                             Qt::NoModifier);
            QApplication::sendEvent(viewport, &move);
        }
        QTest::mouseRelease(viewport, Qt::LeftButton, {}, to);
        table->removeEventFilter(&drags);
        settle();
        QCOMPARE(drags.added, 0);
        QCOMPARE(f.panel->selectedPostIds(), QList<qint64>{ c });
        QCOMPARE(f.queue.order(Domain::Session), order);
        QCOMPARE(f.queue.intent().intentId, kept);

        // Clicked within a selection that holds its row: Qt, which puts off
        // such a press's selection to the release, never applies it (166.2).
        f.select({ b, c });
        settle();
        QTest::mouseClick(viewport, Qt::LeftButton, {}, on);
        settle();
        QVERIFY(f.queue.intent().isNull());
        QCOMPARE(f.panel->selectedPostIds(), (QList<qint64>{ b, c }));

        // Its write refused, then the second press of a double click, held
        // and moved: still the link's gesture, never a drag (166.1).
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        f.select({ c });
        settle();
        QTest::qWait(QApplication::doubleClickInterval() + 50);
        f.store.failNextCommits(1);
        QTest::mouseClick(viewport, Qt::LeftButton, {}, on);
        QVERIFY(!f.queue.intent().isNull());
        const QList<qint64> before = f.queue.order(Domain::Session);
        QSignalSpy doubles(table, &QAbstractItemView::doubleClicked); // Qt's: it opens a post
        table->installEventFilter(&drags);
        QTest::mouseDClick(viewport, Qt::LeftButton, {}, on);
        to = on;
        for (int step = 0; step < 6; ++step) {
            to += QPoint(-8, 12);
            QMouseEvent move(QEvent::MouseMove,
                             to,
                             viewport->mapToGlobal(to),
                             Qt::NoButton,
                             Qt::LeftButton,
                             Qt::NoModifier);
            QApplication::sendEvent(viewport, &move);
        }
        QTest::mouseRelease(viewport, Qt::LeftButton, {}, to);
        table->removeEventFilter(&drags);
        settle();
        QCOMPARE(drags.added, 0);
        QCOMPARE(f.panel->selectedPostIds(), QList<qint64>{ c });
        QCOMPARE(f.queue.order(Domain::Session), before);
        QCOMPARE(doubles.count(), 0);
        QVERIFY(!f.queue.intent().isNull()); // released off the link: kept

        // Being switched to: said, and no link any more.
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        QVERIFY(f.queue.engineSetIntentSwitching());
        settle();
        QCOMPARE(f.detail(b), QStringLiteral("Post now: the post being sent is set aside…"));
        QVERIFY(linkOf(b).isNull());
    }

    //! However narrow its column, the bar of a post being prepared never runs
    //! under the "Cancel" link of the "post now" waiting for it, and what the
    //! column has no room for is in its tip (reviews 170.4, 171.3).
    void theProgressBarNeverRunsUnderTheLink()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"), true);
        QVERIFY(f.queue.engineActivate(a));
        settle();
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        QVERIFY(f.queue.engineBeginPreparation(b, { QStringLiteral("s"), 1, 0, 0, QString() }));
        settle();
        f.panel->resize(1200, 400);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        auto *delegate = qobject_cast<QueueItemDelegate *>(table->itemDelegate());
        QVERIFY(delegate);
        const QModelIndex cell = f.model()->index(f.model()->rowOf(b),
                                                  QueueTableModel::ProgressColumn);
        const auto linkIn = [&] {
            QStyleOptionViewItem option;
            option.rect = table->visualRect(cell);
            option.font = table->font();
            return delegate->linkRect(option, cell);
        };
        QVERIFY(!linkIn().isNull());
        // Room for the link and a little: far less than the bar's own length.
        table->setColumnWidth(QueueTableModel::ProgressColumn, linkIn().width() + 60);
        settle();
        const QRect link = linkIn();
        QVERIFY(!link.isNull());
        const auto drawn = [&](int percent) {
            emit f.executor.stepProgress(b, PrepStep::Compress, percent);
            settle();
            return table->viewport()->grab(link).toImage();
        };
        const QImage empty = drawn(0);
        QCOMPARE(cell.data(QueueTableModel::PercentRole).toInt(), 0);
        QVERIFY(!empty.isNull());
        const QImage full = drawn(100);
        QCOMPARE(cell.data(QueueTableModel::PercentRole).toInt(), 100);
        QCOMPARE(full, empty); // the filled bar never reaches it
        // What the column has no room for is in its tip, whole (171.3).
        const QPoint bar(table->visualRect(cell).left() + 10, link.center().y());
        QHelpEvent hover(QEvent::ToolTip, bar, table->viewport()->mapToGlobal(bar));
        QApplication::sendEvent(table->viewport(), &hover);
        QCOMPARE(QToolTip::text(), cell.data().toString());
        QVERIFY2(QToolTip::text().contains(QStringLiteral("Post now: waiting for its preparation")),
                 qPrintable(QToolTip::text()));
        QToolTip::hideText();
    }

    //! The removal question, the "post now" question and the row a "post now"
    //! waits for, for the maintainer (NGPOST_QUEUE_SHOT_DIR=<dir>).
    void renderConfirmationsForReview()
    {
        const QString shots = qEnvironmentVariable("NGPOST_QUEUE_SHOT_DIR");
        if (shots.isEmpty())
            QSKIP("set NGPOST_QUEUE_SHOT_DIR=<dir> to render the questions");
        askPostNow(true); // the box is shown
        Fixture f;
        const qint64 a = f.add(QStringLiteral("Linux_Mint_22_Cinnamon_x64"));
        const qint64 b = f.add(QStringLiteral("Debian_13_Netinst"), true);
        const qint64 c = f.add(QStringLiteral("Archlinux-2026.11.01-x86_64"), true);
        f.add(QStringLiteral("Fedora-Workstation-Live-43"));
        QVERIFY(f.queue.engineActivate(a));
        QVERIFY(
            f.queue.engineRecordPrepared(c, { QStringLiteral("s2"), 1, 0, 1288490189, QString() }));
        settle();
        emit f.executor.progress(a, 64, 71700000, 71700000);
        emit f.executor.transferStarted(a, f.queue.find(a)->runId);
        f.panel->setPostNowVpn([](QString *) { return QueuePanel::VpnEffect::StartsTunnel; });
        f.panel->resize(1300, 420);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        // The removal of the post being sent and of a prepared one.
        f.select({ a, c });
        QPixmap removal;
        {
            QTimer pick;
            connect(&pick, &QTimer::timeout, this, [&] {
                auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
                if (!box || !removal.isNull())
                    return;
                removal = f.panel->grab();
                QPainter painter(&removal);
                const QPixmap dialog = box->grab();
                painter.drawPixmap((removal.width() - dialog.width()) / 2, 20, dialog);
                box->button(QMessageBox::Cancel)->click();
            });
            pick.start(5);
            f.panel->trigger(QueuePanel::Command::Remove);
        }
        QVERIFY(removal.save(shots + QStringLiteral("/c7b6b-remove.png")));
        // The "post now" question on b.
        f.select({ b });
        QPixmap postNow;
        {
            QTimer pick;
            connect(&pick, &QTimer::timeout, this, [&] {
                auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
                if (!box || !postNow.isNull())
                    return;
                postNow = f.panel->grab();
                QPainter painter(&postNow);
                const QPixmap dialog = box->grab();
                painter.drawPixmap((postNow.width() - dialog.width()) / 2, 20, dialog);
                box->button(QMessageBox::Yes)->click();
            });
            pick.start(5);
            f.panel->trigger(QueuePanel::Command::PostNow);
        }
        QVERIFY(postNow.save(shots + QStringLiteral("/c7b6b-postnow.png")));
        // Its row then: what it waits for, and its link.
        settle();
        QCOMPARE(f.queue.intent().targetPostId, b);
        f.select({ c });
        settle(); // its toolbar laid out again
        QVERIFY(f.panel->grab().save(shots + QStringLiteral("/c7b6b-row.png")));
    }

    //! The menu on a held post, Post now greyed with its reason, for the
    //! maintainer (NGPOST_QUEUE_SHOT_DIR=<dir>): the popups drawn where they
    //! open, over the panel.
    void renderMenuForReview()
    {
        const QString shots = qEnvironmentVariable("NGPOST_QUEUE_SHOT_DIR");
        if (shots.isEmpty())
            QSKIP("set NGPOST_QUEUE_SHOT_DIR=<dir> to render the menu");
        Fixture f;
        const qint64 a = f.add(QStringLiteral("Linux_Mint_22_Cinnamon_x64"));
        const qint64 b = f.add(QStringLiteral("Debian_13_Netinst"));
        f.add(QStringLiteral("Fedora-Workstation-Live-43"));
        QVERIFY(f.queue.engineActivate(a));
        QVERIFY(f.queue.setHeld({ b }, true, f.queue.view()).ok());
        settle();
        f.panel->resize(1100, 520);
        f.panel->show();
        QVERIFY(QTest::qWaitForWindowExposed(f.panel.get()));
        QTableView *table = f.panel->table();
        const QPoint click = table->visualRect(f.model()->index(f.model()->rowOf(b), 1)).center();
        QContextMenuEvent onB = menuAt(QContextMenuEvent::Mouse, table->viewport(), click);
        QPixmap canvas;
        QVERIFY(withMenu(table->viewport(), onB, [&](QMenu *menu) {
            canvas = f.panel->grab(); // its row selected by the click
            QAction *postNow = f.panel->action(QueuePanel::Command::PostNow);
            const QRect item = menu->actionGeometry(postNow);
            QToolTip::showText(menu->mapToGlobal(item.center()), postNow->toolTip(), menu);
            QWidget *tip = nullptr;
            for (QWidget *widget : QApplication::topLevelWidgets())
                if (widget->inherits("QTipLabel") && widget->isVisible())
                    tip = widget;
            QPainter painter(&canvas);
            const QPoint at = table->viewport()->mapTo(f.panel.get(), click);
            painter.drawPixmap(at, menu->grab());
            if (tip)
                painter.drawPixmap(at + item.center() + QPoint(14, 10), tip->grab());
        }));
        QVERIFY(canvas.save(shots + QStringLiteral("/c7b6a-menu.png")));
    }

    void renderForReview()
    {
        const QString path = qEnvironmentVariable("NGPOST_QUEUE_SHOT");
        if (path.isEmpty())
            QSKIP("set NGPOST_QUEUE_SHOT=<file.png> to render the drawer");
        Fixture f;
        const qint64 a = f.add(QStringLiteral("Linux_Mint_22_Cinnamon_x64"));
        const qint64 b = f.add(QStringLiteral("Debian_13_Netinst"), true);
        const qint64 c = f.add(QStringLiteral("Archlinux-2026.11.01-x86_64"), true);
        f.add(QStringLiteral("Fedora-Workstation-Live-43"), true);
        const qint64 e = f.add(QStringLiteral("Ubuntu-26.04-Desktop-amd64"), true);
        const qint64 g = f.add(QStringLiteral("FreeBSD_15_Release_amd64"));
        QVERIFY(f.queue.engineActivate(a));
        QVERIFY(f.queue.engineBeginPreparation(b, { QStringLiteral("s1"), 1, 0, 0, QString() }));
        QVERIFY(
            f.queue.engineRecordPrepared(c, { QStringLiteral("s2"), 1, 0, 1200000000, QString() }));
        QVERIFY(
            f.queue.engineBlock(e, { QStringLiteral("password_required"), {} }, Lifecycle::Queued));
        QVERIFY(f.queue.engineInterrupt(g, true, true, true));
        emit f.executor.progress(a, 64, 71700000, 71700000);
        emit f.executor.stepProgress(b, PrepStep::Compress, 48);
        settle();
        f.select({ f.model()->postIdAt(3) });
        f.panel->resize(1500, 420);
        f.panel->show();
        settle();
        QVERIFY(f.panel->grab().save(path));
    }
};

QTEST_MAIN(tst_QueuePanel)
#include "tst_QueuePanel.moc"
