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
class QBoxLayout;
class QHBoxLayout;
class QLabel;
class QPushButton;
class QLineEdit;
class QTableView;
class QTimer;
class QComboBox;
class QMenu;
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
    ~QueuePanel() override;
    //! Whether "Post now" asks before it interrupts the post being sent.
    bool asksPostNow() const;
    void setAsksPostNow(bool asks);

    //! Called around every dialog: keeps "shut down when done" from firing.
    void setDialogGuard(std::function<std::shared_ptr<void>()> guard) { _guard = std::move(guard); }
    QueueTableModel *model() const { return _model; }
    queue::PostQueue *queue() const { return _queue; }
    QTableView *table() const { return _table; }
    QAction *action(Command command) const { return _actions.value(command); }
    //! Commands not offered here (yet): hidden, never enabled.
    void setUnavailable(const QList<QueuePanel::Command> &commands);
    //! Whether a post's own tab is in the bar: "Open" is then "Go to tab"
    //! (sequence 100.6). Asked whenever the commands are updated.
    void setTabShown(std::function<bool(qint64)> shown);
    //! What the VPN does to a "post now", said by its question (review 158 Q3).
    enum class VpnEffect {
        None, //!< no VPN needed
        StartsTunnel,
        Waits,
        Blocked,
        Ready,      //!< needed and ready now, checked again at the switch (175.1)
        NotRequired //!< not needed now, but switched on for every post (177.1)
    };
    //! Asked when that question opens; @p why says what blocks it.
    void setPostNowVpn(std::function<VpnEffect(QString *why)> probe)
    {
        _postNowVpn = std::move(probe);
    }
    //! The INI file that keeps the "Don't ask again" of that question and the
    //! columns as the user left them (ngPost_gui.ini), read back from it now;
    //! none, both hold for this session only.
    void setSettingsFile(const QString &path);
    //! The columns back as ngPost lays them out, forgotten by the settings too.
    void resetColumns();
    //! Selects the rows of these posts (tests, "show in queue").
    void selectPosts(const QList<qint64> &postIds);
    QList<qint64> selectedPostIds() const;
    QString lastMessage() const;
    //! What a drag over the table says where it would drop, empty if none.
    QString dragHint() const;
    //! The restoration banner (lot C7a.3): @p restored posts back from an
    //! earlier session, the queue paused, @p blocked of them to check first;
    //! hidden when @p restored is 0.
    void setRestoreBanner(int restored, int blocked, bool intentDropped = false);
    //! Emits countsChanged() now, for whoever connected after its construction.
    void announceCounts() { updateFooter(); }
    //! Emits etaChanged() now, the same again too: for whoever connected after
    //! its construction, or speaks another language (review 192).
    void announceEta() { emit etaChanged(_etaText); }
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
    void countsChanged(int total, int blocked);
    void asksPostNowSaved(bool written); //!< each time setAsksPostNow() wrote it, or not
    //! The session queue's time left as QueueEta::text() writes it, its
    //! footer's; empty when nothing is left to run (lot C7b.7).
    void etaChanged(const QString &queueLeft);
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
    void changeEvent(QEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void buildHeader();
    void buildRestoreBanner();
    QString restoreBannerText(int restored, int blocked, bool intentDropped) const;
    void buildToolbar();
    QToolButton *barButton(Command command, const char *look);
    void buildMoveButton();
    void buildDomains();
    //! The commands keep their words as long as the page is wide enough.
    void fitToolbar();
    void buildTable();
    //! What a command is called, in the language of the moment.
    QString commandText(Command command) const;
    //! The words of the panel that no update sets: at its construction, and
    //! whenever the language changes (a user saw them left in English).
    void applyTexts();
    void retranslate();
    //! Every column sized by its edge and moved by its title, # first.
    void buildColumns();
    void defaultColumnWidths();
    //! Until the user sizes or moves one, the post's name and its progress
    //! share what the others leave of the table's width.
    void fitColumns();
    void restoreColumns();
    void saveColumns();
    void showHeaderMenu(const QPoint &pos);
    void buildFilters();
    void buildLotBar();
    void wireFolding();
    //! The "Cancel" link on the row a "post now" waits for (review 158 Q5).
    void wireCancelLinks();
    void wireDragHints();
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
    //! Rows shown or hidden, counters, drag and drop: after any change.
    void applyFilter();
    bool shows(const queue::QueueEntry &entry, const QString &needle) const;
    void updateFilterCounts();
    void setOrigin(int origin);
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
    //! The footer, and the timer that works out its time left.
    void buildFooter(QBoxLayout *box);
    void updateFooter();
    //! The time left of @p session, the queue's snapshot: in the footer, and
    //! said by etaChanged() when it changed; at each change of the queue, and
    //! within a second of what the executor measures.
    void updateEta(const QList<queue::QueueEntry> &session);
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
        //! The "post now" pending on its one post, as shown: Post now then
        //! cancels that one, whatever comes meanwhile (review 158).
        QString intentId;
    };
    Targets targets() const;
    Targets captured(const QList<qint64> &ids) const; //!< as shown now
    //! Still at the stage they were shown at; said and false otherwise (102.1).
    bool stillAsShown(const Targets &on);
    //! Still shown: neither folded nor filtered out meanwhile; said and false
    //! otherwise.
    bool stillInView(qint64 postId);
    void postNow(const Targets &on);
    //! What its question says: the switch, promised only as far as the VPN
    //! lets it be, then the progress of the post set aside and what the VPN
    //! does (reviews 158, 165.3).
    struct PostNowQuestion
    {
        QString text;
        QStringList facts;
    };
    PostNowQuestion postNowQuestion(const queue::QueueEntry &target,
                                    const queue::QueueEntry &active) const;
    //! What the VPN does to the switch to @p target, a fact of that question.
    QString vpnFact(VpnEffect vpn, const QString &why, const queue::QueueEntry &target) const;
    qint64 preparationStoppedFor(const queue::QueueEntry &target) const;
    //! True once cancelled.
    bool cancelPostNow(const Targets &on);
    //! What removing them does, as the queue holds it now: what stops, what
    //! stays resumable, what becomes of their archives (review 158).
    QStringList removalFacts(const QList<qint64> &ids) const;
    //! Asks, saying @p facts (removalFacts()).
    bool confirmRemoval(const QList<qint64> &ids, QStringList facts);
    void openNzbFolder(const Targets &on);
    void moveBy(int delta);
    void moveTo(const QList<qint64> &ids, int targetRow, const queue::QueueView &seen);
    int dropIndex(const QList<qint64> &ids, int targetRow) const;
    bool checkDrop(const QList<qint64> &ids, int row, const queue::QueueView &seen);
    void forgetDrop();
    void toggleHold();
    void removeSelected();
    bool confirm(const QString &title, const QString &text) const;

    queue::PostQueue *_queue;
    QueueTableModel *_model = nullptr;
    QTableView *_table = nullptr;
    QLabel *_title = nullptr;
    QLabel *_counts = nullptr; //!< posts, bytes and time left, by the title
    QLabel *_footer = nullptr;
    QString _countsText;   //!< those counts, the time left coming after them
    QString _etaText;      //!< the time left said last, empty for none
    QTimer *_etaTimer = nullptr;
    QLabel *_message = nullptr;
    QString _dropHint;          //!< where the drag under way drops, by its last check
    QString _dropRefusal;       //!< or why it may not
    int _dropSaid = -1;         //!< dropped: the row the drag said, the drop's own
    bool _dropAnswered = false; //!< dropped: the move asked for, answered
    int _dropHintRow = -1;
    QFrame *_restoreBanner = nullptr;
    QLabel *_restoreText = nullptr;
    QPushButton *_restoreCheck = nullptr;
    QPushButton *_restoreResume = nullptr;
    QHash<Command, QAction *> _actions;
    QHash<Command, QKeySequence> _keys; //!< as their tooltips say them
    QAction *_activate = nullptr;       //!< Enter and the keypad's Enter
    std::function<bool(qint64)> _tabShown;
    std::function<VpnEffect(QString *)> _postNowVpn;
    QString _settingsFile;
    int _bannerRestored = 0; //!< what the restoration banner says, said again
    int _bannerBlocked = 0;  //!< in another language
    bool _bannerIntentDropped = false;
    bool _asksPostNow = true;       //!< without a settings file
    bool _columnsByUser = false;    //!< sized or moved by the user: no longer fitted
    bool _layingColumns = false;    //!< ngPost sizes or moves them: not the user
    QTimer *_columnsSave = nullptr; //!< a drag settles before it is written
    QSet<Command> _unavailable;
    std::function<std::shared_ptr<void>()> _guard;
    QWidget *_toolbar = nullptr;
    QList<QToolButton *> _barButtons;
    QToolButton *_moveButton = nullptr;
    QMenu *_moveMenu = nullptr;
    std::shared_ptr<void> _moveHold; //!< while that menu is open
    QPushButton *_addButton = nullptr;
    QComboBox *_originCombo = nullptr; //!< its data: an origin, -1 for all of them
    int _origin = -1;
    QPushButton *_blockedChip = nullptr;
    QPushButton *_heldChip = nullptr;
    QLineEdit *_search = nullptr;
    QLabel *_filterNote = nullptr;
    QWidget *_domains = nullptr;
    QPushButton *_sessionButton = nullptr;
    QPushButton *_deferredButton = nullptr;
    QFrame *_lotBar = nullptr;
    QLabel *_lotText = nullptr;
    QPushButton *_foreignButton = nullptr;
    ForeignQueuesView *_foreign = nullptr; //!< over the table while shown
    bool _foreignShown = false;
    int _foreignGeneration = 0; //!< of the last request
    QueueItemDelegate *_delegate = nullptr;
    QHash<qint64, Fold> _folds;  //!< by the post whose row sums them up
    QSet<qint64> _folded;        //!< every post of a fold but its summary's
    QSet<qint64> _unfolded;      //!< posts of runs the user showed: they stay shown
    //! A click just unfolded a run or cancelled a "post now": its double
    //! click opens nothing.
    QDeadlineTimer _clickActed;
    QString _linkCancelled; //!< the "post now" its row's link cancelled last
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
