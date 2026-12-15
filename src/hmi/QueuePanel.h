// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The queue manager drawer (plan_queue.md §4): toolbar, table, context
// menu, keyboard shortcuts, drag and drop, footer. Every command goes to
// PostQueue with the view the user saw; the panel decides nothing itself.
// Dialogs it opens hold the automatic shutdown (AGENTS.md §3.1).
//
//========================================================================

#ifndef HMI_QUEUEPANEL_H
#define HMI_QUEUEPANEL_H

#include "queue/ForeignQueues.h"
#include "queue/PostQueue.h"
#include "queue/QueueExecutor.h"

#include <QDeadlineTimer>
#include <QFrame>
#include <QHash>
#include <QKeySequence>
#include <QSet>

#include <functional>
#include <memory>
#include <optional>

class QAction;
class QHBoxLayout;
class QLabel;
class QPushButton;
class QLineEdit;
class QTableView;
class QToolButton;
class QueueTableModel;
class ForeignQueuesView;
class QueueItemDelegate;

class QueuePanel : public QFrame
{
    Q_OBJECT

public:
    enum class Command {
        PostNow,
        PostNext,
        Top,
        Up,
        Down,
        Bottom,
        Hold,
        Edit,
        Duplicate,
        Remove,
        Resolve,
        OpenNzbFolder,
        AddFiles
    };

    QueuePanel(queue::PostQueue *queue, queue::QueueExecutor *executor, QWidget *parent = nullptr);

    //! Called around every dialog: keeps "shut down when done" from firing.
    void setDialogGuard(std::function<std::shared_ptr<void>()> guard) { _guard = std::move(guard); }
    QueueTableModel *model() const { return _model; }
    queue::PostQueue *queue() const { return _queue; }
    //! In the queue tab (lot C7a.6): no enlarge, detach or fold.
    void setTabbed();
    QTableView *table() const { return _table; }
    QAction *action(Command command) const { return _actions.value(command); }
    //! Commands not offered here (yet): hidden, never enabled.
    void setUnavailable(const QList<QueuePanel::Command> &commands);
    //! Whether a post's own tab is in the bar: "Open" is then "Go to tab"
    //! (sequence 100.6). Asked whenever the commands are updated.
    void setTabShown(std::function<bool(qint64)> shown);
    //! Selects the rows of these posts (tests, "show in queue").
    void selectPosts(const QList<qint64> &postIds);
    QList<qint64> selectedPostIds() const;
    QString lastMessage() const;
    //! The restoration banner (lot C7a.3): @p restored posts back from an
    //! earlier session, the queue paused, @p blocked of them to check first;
    //! hidden when @p restored is 0.
    void setRestoreBanner(int restored, int blocked, bool intentDropped = false);
    //! Emits countsChanged() now, for whoever connected after its construction.
    void announceCounts() { updateFooter(); }
    QFrame *restoreBanner() const { return _restoreBanner; }
    //! Every origin, the blocked posts only, no search: the badge's and
    //! "Check"'s view (lot C7b.2).
    void showBlocked();
    //! An origin, an attention chip or a search hides some posts.
    bool isFiltered() const;
    //! What the row summing up a folded run of Auto posts says; empty for any
    //! other row (lot C7b.5).
    QString foldSummaryAt(int row) const;
    //! Asks the other instances' queues again (foreignQueuesRequested()).
    void requestForeignQueues();
    //! The answer to request @p generation: the lists read, or nothing and
    //! why; an answer to an earlier request is dropped (lot C7b.4).
    void showForeignQueues(int generation,
                           const std::optional<QList<queue::ForeignQueue>> &queues,
                           const QString &error);

public slots:
    void trigger(QueuePanel::Command command);
    //! The commands said again: what they depend on outside the queue changed
    //! (a post's tab came or went).
    void refreshActions() { updateActions(); }

signals:
    //! Empty list: let the user pick files.
    void addFilesRequested(const QStringList &paths);
    void editRequested(qint64 postId);
    //! seen: the queue as shown when it was asked, checked before and after its box.
    void resolveRequested(qint64 postId, const queue::QueueView &seen);
    void expandToggled();
    void detachRequested();
    void collapseRequested();
    void countsChanged(int total, int blocked);
    //! The restoration banner's answers.
    void restoreResumeRequested();
    void restoreCheckRequested();
    void restoreDeferRequested();
    void restoreClearRequested();
    void restoreBannerClosed();
    //! To answer with showForeignQueues(@p generation, ...): asked each time
    //! the panel is shown, and by "Refresh" (lot C7b.4).
    void foreignQueuesRequested(int generation);

protected:
    void showEvent(QShowEvent *event) override;

private:
    void buildHeader();
    void buildRestoreBanner();
    void buildToolbar();
    void buildTable();
    void buildFilters();
    void buildLotBar();
    void wireFolding();
    void showDomain(queue::Domain domain);
    void updateDomains();
    //! This session's posts in the table: no other list over it.
    bool showsSession() const;
    //! A run of Auto posts waiting in a row, shown as one summary row: that of
    //! its first post, ids.first() (plan §4.3, lot C7b.5).
    struct Fold
    {
        QList<qint64> ids;
        qint64 bytes = 0;
    };
    QList<Fold> computeFolds() const;
    void updateFolds();
    bool isFoldHead(int row) const;
    //! Shows the run of @p ids, as asked about; @p select selects them then.
    void unfold(const QList<qint64> &ids, bool select);
    QList<qint64> shownLot() const;
    void restoreLot();
    void abandonLot();
    QToolButton *filterButton(const QString &name, QHBoxLayout *row);
    //! Rows shown or hidden, counters, drag and drop: after any change.
    void applyFilter();
    bool shows(const queue::QueueEntry &entry, const QString &needle) const;
    void updateFilterCounts();
    void dropHiddenFromSelection();
    void createActions();
    void updateActions();
    //! Enabled when @p refused is empty; its tooltip says why otherwise.
    void setCommandState(Command command, const QString &refused);
    //! Why one of @p ids refuses @p action, naming it among several; empty
    //! when every one allows it.
    QString refusal(queue::Action action, const QList<qint64> &ids) const;
    //! The folder of its NZB; empty, with @p why, when there is none to open.
    QString nzbFolderOf(qint64 postId, QString *why = nullptr) const;
    //! Enter, as a double click: Resolve a blocked post, Open any other.
    void activate();
    void updateFooter();
    void showContextMenu(const QPoint &pos);
    //! A folded run's menu: show its posts, or show and select them.
    void showFoldMenu(const QList<qint64> &run, const QPoint &global);
    void report(const queue::QueueCommandResult &result);
    std::shared_ptr<void> holdShutdown() const;

    //! What a command acts upon, and the queue as it was shown then: taken
    //! before any question or menu, checked by the queue when it runs (C7b.1).
    struct Targets
    {
        QList<qint64> ids;
        queue::QueueView seen;
        //! Each one's stage then: what a command does to it depends on it.
        QHash<qint64, QPair<queue::Lifecycle, QString>> stages;
    };
    Targets targets() const;
    Targets captured(const QList<qint64> &ids) const; //!< as shown now
    //! Still at the stage they were shown at; said and false otherwise (102.1).
    bool stillAsShown(const Targets &on);
    void postNow(const Targets &on);
    void openNzbFolder(const Targets &on);
    void moveBy(int delta);
    void moveTo(const QList<qint64> &ids, int targetRow, const queue::QueueView &seen);
    void toggleHold();
    void removeSelected();
    bool confirm(const QString &title, const QString &text) const;

    queue::PostQueue *_queue;
    QueueTableModel *_model = nullptr;
    QTableView *_table = nullptr;
    QLabel *_title = nullptr;
    QLabel *_footer = nullptr;
    QLabel *_message = nullptr;
    QFrame *_restoreBanner = nullptr;
    QList<QToolButton *> _drawerButtons; //!< enlarge, detach, fold
    QLabel *_restoreText = nullptr;
    QPushButton *_restoreCheck = nullptr;
    QPushButton *_restoreResume = nullptr;
    QHash<Command, QAction *> _actions;
    QHash<Command, QKeySequence> _keys; //!< as their tooltips say them
    QAction *_activate = nullptr;       //!< Enter and the keypad's Enter
    std::function<bool(qint64)> _tabShown;
    QSet<Command> _unavailable;
    std::function<std::shared_ptr<void>()> _guard;
    QHash<int, QToolButton *> _originButtons; //!< by origin, -1 for all of them
    int _origin = -1;
    QToolButton *_blockedChip = nullptr;
    QToolButton *_heldChip = nullptr;
    QLineEdit *_search = nullptr;
    QLabel *_filterNote = nullptr;
    QToolButton *_sessionButton = nullptr;
    QToolButton *_deferredButton = nullptr;
    QFrame *_lotBar = nullptr;
    QLabel *_lotText = nullptr;
    QToolButton *_foreignButton = nullptr;
    ForeignQueuesView *_foreign = nullptr; //!< over the table while shown
    bool _foreignShown = false;
    int _foreignGeneration = 0; //!< of the last request
    QueueItemDelegate *_delegate = nullptr;
    QHash<qint64, Fold> _folds;  //!< by the post whose row sums them up
    QSet<qint64> _folded;        //!< every post of a fold but its summary's
    QSet<qint64> _unfolded;      //!< posts of runs the user showed: they stay shown
    QDeadlineTimer _unfoldClick; //!< a click just unfolded: its double click opens nothing
    //! Posts hidden while selected: never selected again, nor targets, before
    //! the user's next fresh gesture in the table (reviews 120.1, 121.1).
    QSet<qint64> _dropped;
    std::optional<Targets> _pinned; //!< while the context menu is open
    qint64 _scrollAnchor = 0;       //!< the post at the top of the view, across a refresh
};

inline size_t qHash(QueuePanel::Command command, size_t seed = 0) noexcept
{
    return ::qHash(static_cast<int>(command), seed);
}

#endif // HMI_QUEUEPANEL_H
