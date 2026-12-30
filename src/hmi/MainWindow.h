//========================================================================
//
// Copyright (C) 2020 Matthieu Bruel <Matthieu.Bruel@gmail.com>
// Copyright (C) 2024-2026 Hydro74000 <acymap@gmail.com>
// This file is a part of ngPost : https://github.com/Hydro74000/ngPost
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 3..
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program. If not, see <http://www.gnu.org/licenses/>
//
//========================================================================

#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include "utils/NativeFileIdentity.h"
#include "vpn/VpnManager.h"
#include "history/PostHistoryService.h"
#include "history/PostHistoryStore.h"
#include "hmi/NavRail.h"
#include "utils/LogTimestamp.h"

#include <QTextCharFormat>
#include <QMainWindow>
#include <QFileInfoList>
#include <QFont>
#include <QHash>
#include <QPointer>
#include <QSet>
#include <QUrl>

#include <array>
class NgPost;
class UpdateChecker;
class NntpFile;
class SettingsPage;
class PostingWidget;
class PostingJob;
class AutoPostWidget;
class QAction;
class QCheckBox;
class QComboBox;
class QHBoxLayout;
class QVBoxLayout;
class QSplitter;
class QDateEdit;
class QDialog;
class QLabel;
class QLineEdit;
class QMenu;
class QPushButton;
class QProgressBar;
class QSlider;
class QStatusBar;
class QToolButton;
class QueuePanel;
namespace queue
{
class QueuePreview;
class PostQueue;
class QueueExecutor;
struct QueueView;
}
class QFrame;
class QResizeEvent;
class QShowEvent;
class QTableWidget;
class QTabBar;
class QTabWidget;
class QStackedWidget;
class QTimer;
class StartupTabBar;
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
class QChart;
#else
namespace QtCharts { class QChart; }
using QtCharts::QChart;
#endif

namespace Ui {
class MainWindow;
}

class MainWindow : public QMainWindow
{
    Q_OBJECT

private:
    enum class STATE {IDLE, POSTING, STOPPING};

    Ui::MainWindow *_ui;
    NgPost         *_ngPost;
    STATE           _state;
    PostingWidget  *_quickJobTab;
    AutoPostWidget *_autoPostTab;
    //! The "+" next to Post All, and its Ctrl+T.
    QAction *_newQuickTabAction = nullptr;
    QToolButton *_newQuickTabButton = nullptr;
    QPushButton *_postAllButton = nullptr;
    QPushButton *_stopAllButton = nullptr;
    //! What is seldom done with the tabs: closing them, all or the finished ones.
    QPushButton *_draftsMenuButton = nullptr;
    QPushButton *_postMenuButton = nullptr; //!< of a post still empty
    QAction *_pasteFilesAction = nullptr;
    QAction *_newPostsAction = nullptr;
    QAction *_closeAllAction = nullptr;
    QAction *_closeFinishedAction = nullptr;
    void _refreshPostingControls();
    void _refreshDraftsMenu();
    bool _hasTabsToReset() const;
    void _buildPostingControls();
    //! Text, tooltip and icon of the "+": language and palette changes.
    void _refreshNewQuickTab();
    void _retranslate();
    //! Post All during a restoration pause: one question (arbitrage 79.6).
    enum class PostAllRestore {
        NotAsked,
        Resume,
        KeepPaused,
        Cancel
    };
    PostAllRestore _askRestoredQueueForPostAll();
    //! The tabs ready to post, each with its name, in tab order.
    using PreparedTabs = QList<QPair<QPointer<PostingWidget>, QString>>;
    PreparedTabs _preparedTabs();
    void _submitPreparedTabs(const PreparedTabs &posts, PostAllRestore restore, quint64 generation);
    struct PostAllSummary
    {
        int admitted = 0;
        QList<QPair<QString, QString>> refused;   //!< tab, why
        QList<QPair<QString, QString>> untouched; //!< tab, why it was not handled
    };
    void _logPostAllSummary(const PostAllSummary &summary, PostAllRestore restore) const;
    //! The release announced last: the status-bar link reopens its popup.
    QString _updateTag, _updateNotes;
    QUrl _updateReleasePage;
    void _showUpdateLink();
    //! The update channel (MainWindowUpdate.cpp).
    void _initUpdateChannel();
    void _retranslateUpdateChannel();
    void _pickUpdateChannel(int index);
    void _onUpdateChannelChanged();
    void _onNothingOffered(int reason, const QString &tag);
    QString _updateChannelLabel() const;
    QString _updateHeader(const QString &tag, const QUrl &releasePage) const;
    bool _promptingUpdate = false;    //!< its popup is open: never two of them
    bool _updateChannelAsked = false; //!< the user waits for the answer of a check
    void _promptUpdate();
    QDialog *_createUpdateDialog(const QString &tag,
                                 const QString &notes,
                                 const QUrl &releasePage,
                                 bool install);
    void _addReleaseNotes(QDialog *dialog, const QString &notes);
    void _downloadUpdate(UpdateChecker *checker);
    bool _isPostingQueueRunning() const;
    uint _nextQuickJobNumber();
    uint _highestQuickJobNumber = 1;
    bool _submittingAll = false;
    //! Queue engine: the queue is being kept before the window closes.
    bool _keepingQueueForClose = false;
    bool _closeApproved = false; //!< the queue was kept: the next close goes through
    void _keepQueueThenClose();
    //! QUEUE_KEEP_ON_CLOSE, or the user's answer: "keep", "clear", or empty
    //! to stay open (lot C7a.4).
    QString _askHowToCloseWithQueue();
    QString _askHowToCloseWith(int total);
    //! The posts in the queue now, and whether one came since @p shown.
    QSet<qint64> _queuedPostIds() const;
    bool _queueGrewSince(const QSet<qint64> &shown) const;
    void _clearQueueThenClose();
    //! The stop of every post: with the queue engine, pause it, stop the post
    //! being sent, or clear the queue, said explicitly (D11, lot C7a.5).
    void _onStopAll();
    void _confirmClearQueue();
    //! The NZB folder of the settings changed: the prepared tabs may follow.
    void _offerNzbPathToTabs(const QString &path);

    //! Tab opened when ngPost starts, by its stable id: 0 quick post, 1 folder
    //! monitoring, 2 history, 3 queue, and -1 when the user never picked one --
    //! which is the quick post tab, without a setting written anywhere.
    int _startupTabId;

    //! An unattributed VPN state seen at startup. Recorded rather than shown
    //! in a modal: nothing is broken, ngPost still runs and still posts to
    //! every server that does not need the VPN. The decision only matters
    //! when the user goes to the VPN settings, so it is offered there.
    struct PendingUnattributedVpn
    {
        bool    detected = false;
        bool    legacyOwnerActive = false;
        QString diagnostic;
    };
    PendingUnattributedVpn _unattributedVpn;

    //! Lines the log pane currently keeps. Derived from a memory budget that
    //! grows with the debug level; see _applyLogCapacity().
    int             _logBlockCap;
    mutable LogTimestamp _logTimestamp;
    mutable bool _logEntryComplete = true;
    //! Characters the pane may keep. Bounds the case the block count cannot:
    //! a pane whose blocks all reached kLogMaxBlockCharacters.
    int             _logCharacterCap;

    static const int  sHistoryPageSize    = 200;

    // The History page (MainWindowHistory.cpp)
    QLabel *_historyTitle = nullptr;
    QTabBar *_historyTabs = nullptr; //!< Posts, Stats, Resume
    QStackedWidget *_historyPages = nullptr;
    QLineEdit *_historySearchEdit = nullptr;
    QPushButton *_histRefreshBtn = nullptr;
    QPushButton *_histExportCsvBtn = nullptr;
    QComboBox *_historyStatusFilter = nullptr;
    QComboBox *_historyPeriodFilter = nullptr;
    QWidget *_historyDates = nullptr;
    QLabel *_histFromLabel = nullptr;
    QLabel *_histToLabel = nullptr;
    QDateEdit *_historyDateFrom = nullptr;
    QDateEdit *_historyDateTo = nullptr;
    QLineEdit *_historyGroupEdit = nullptr;
    QPushButton *_historyPassFilter = nullptr;
    QPushButton *_historyErrorsFilter = nullptr;
    QPushButton *_histClearBtn = nullptr;
    QTableWidget *_historyTable = nullptr;
    QPushButton *_histPrevPageBtn = nullptr;
    QPushButton *_histNextPageBtn = nullptr;
    QLabel *_histPageLabel = nullptr;

    QStackedWidget *_historyDetail = nullptr; //!< nothing selected, or the post
    QLabel *_historyDetailNone = nullptr;
    QLabel *_historyDetailName = nullptr;
    QLabel *_historyDetailState = nullptr;
    QLabel *_historyDetailMeta = nullptr;
    QPushButton *_histRegenNzbBtn = nullptr;
    QPushButton *_histExportInfoBtn = nullptr;
    QPushButton *_histOpenNzbBtn = nullptr;
    QPushButton *_histDeleteBtn = nullptr;
    QLabel *_histPassLabel = nullptr;
    QLineEdit *_historyPassword = nullptr;
    QPushButton *_histShowPassBtn = nullptr;
    QPushButton *_histCopyPassBtn = nullptr;
    QPushButton *_histPurgePassBtn = nullptr;
    QLabel *_histOriginLabel = nullptr;
    QLabel *_historyPassInfo = nullptr;
    QLabel *_histNzbLabel = nullptr;
    QLabel *_historyNzbPath = nullptr;
    QLabel *_histGroupLabel = nullptr;
    QLabel *_historyGroups = nullptr;
    QLabel *_histArchiveLabel = nullptr;
    QLabel *_historyArchive = nullptr;
    QLabel *_histContentLabel = nullptr;
    QLabel *_historyContent = nullptr;
    QLabel *_historyDetailInfo = nullptr; //!< its files

    struct StatsFigure
    {
        QLabel *name = nullptr;
        QLabel *value = nullptr;
        QLabel *note = nullptr;
    };
    std::array<StatsFigure, 3> _statsFigures;
    QComboBox *_statsPeriodFilter = nullptr;
    QComboBox *_statsGroupFilter = nullptr;
    QLabel *_statsTimelineTitle = nullptr;
    QLabel *_statsTimelineLegend = nullptr;
    QChart *_statsTimelineChart = nullptr;
    QLabel *_statsGroupTitle = nullptr;
    QChart *_statsGroupChart = nullptr;
    QLabel *_statsTopTitle = nullptr;
    QTableWidget *_statsTopTable = nullptr;

    QTableWidget *_resumeTable = nullptr;
    QLabel *_resumeDetailInfo = nullptr;
    QPushButton *_resumeResumeBtn = nullptr;
    QPushButton *_resumeAbandonBtn = nullptr;
    QPushButton *_resumePurgeBtn = nullptr;
    QPushButton *_resumeIgnoreBtn = nullptr;
    QPushButton *_resumeDeleteBtn = nullptr;

    qint64        _selectedHistoryId  = 0;
    QSet<qint64>  _ignoredResumeIds;
    int           _historyPageOffset  = 0;
    int           _historyRefreshGeneration = 0;
    //! A post left the queue since the history was read: read again when shown.
    bool _historyStale = false;

    //! The user dragged a history column: ngPost stops sizing them.
    bool          _historyColumnsResizedByUser = false;
    //! Set while _fitHistoryColumns() resizes, so its own sections do not read
    //! as a drag.
    bool          _resizingHistoryColumns      = false;
    //! Debounces the write of the column widths: a drag fires one signal per
    //! pixel, the settings are written once it stops.
    QTimer       *_historyColumnsSaveTimer     = nullptr;

public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override;

    void init(NgPost *ngPost);
    //! Post All is submitting its tabs: each tab leaves the summary to it.
    bool submittingAll() const { return _submittingAll; }
#ifdef NGPOST_TESTING
    QWidget *buildHistoryTabForTest();
    bool resumePostForTest(qint64 id) { return _startResumePost(id, true); }
    QTableWidget *resumeTableForTest() const { return _resumeTable; }
    void     fitHistoryColumnsForTest(bool toContents) { _fitHistoryColumns(toContents); }
    int startupTabForTest() const { return _startupTabIndex(); }
    int      logBlockCapForTest() const { return _logBlockCap; }
    int      logBlockCountForTest() const;
    int      logMaxBlockCharactersForTest() const;
    void     setLogBlockCapForTest(int blocks) { _logBlockCap = blocks; }
    void     fillTabContextMenuForTest(QMenu &menu, int tabIndex) { _fillTabContextMenu(menu, tabIndex); }
    QPushButton *logToggleBtnForTest() const { return _logToggleBtn; }
    bool isLogBoxCollapsedForTest() const { return _isLogBoxCollapsed(); }
    void toggleLogBoxForTest() { _onToggleLogBox(); }
    void setLogBoxCollapsedForTest(bool collapsed) { _setLogBoxCollapsed(collapsed, true); }
    QDialog *createUpdateDialogForTest(const QString &tag,
                                       const QString &notes,
                                       const QUrl &page,
                                       bool install = true)
    {
        return _createUpdateDialog(tag, notes, page, install);
    }
#endif

    void updateProgressBar(uint nbArticlesTotal, uint nbArticlesUploaded, const QString &avgSpeed = "0 B/s"
                       #ifdef __COMPUTE_IMMEDIATE_SPEED__
                           , const QString &immediateSpeed = "0 B/s"
                       #endif
                           );
    //! The queue post whose transfer @p job is, as it becomes the one the
    //! counters show (lot C7b.7): their time left follows that attempt only.
    void showQueueTransfer(qint64 postId, PostingJob *job);

    //! Every setting shown that is valid, taken now, one still being typed
    //! included: before a post, or before closing.
    void takeSettings();
    //! The settings in place of the posts, or the posts back.
    void showSettings(bool shown);
    bool settingsShown() const;
    //! Too narrow for its texts: icons and short words.
    bool isCompact() const { return _rail && _rail->isCompact(); }
    //! The options behind the protection of a post are shown, in a new tab as
    //! in the last one where that was chosen.
    bool postDetailShown() const { return _postDetailShown; }
    void setPostDetailShown(bool shown);
    SettingsPage *settingsPage() const { return _settings; }
    //! The first start of all: the server, the protection, the NZB folder.
    void welcome();

    QString fixedArchivePassword() const;

    //! Appends a Quick Post tab holding \a files, without selecting it.
    PostingWidget *addNewQuickTab(const QFileInfoList &files = QFileInfoList());

    void setTab(QWidget *postWidget);
    //! A tab whose post the queue now runs leaves the bar (D12, lot C7a.6):
    //! kept as that post's view until it leaves the queue, the default tab
    //! replaced by a new draft. Nothing without the queue engine.
    void detachQueuedTab(PostingWidget *post, qint64 postId);
    //! The queue tab, null without the queue engine (tests).
    QWidget *queueTab() const { return _queueTab; }
    void clearJobTab(QWidget *postWidget);
    void updateJobTab(QWidget *postWidget, const QColor &color, const QIcon &icon, const QString &tooltip = "");

    void refreshJobLabel();
    //! The computer is asked to shut down once: nothing is left to do at the end.
    void forgetShutdown();

    void log(const QString &aMsg, bool newline = true) const; //!< log function for QString
    void logError(const QString &error) const; //!< log function for QString

    bool useFixedPassword() const;
    bool hasAutoCompress() const;
    //! Sets the switch of the posting tabs' default packing and applies it, as
    //! a click would, even when only the options behind it changed.
    void setPackingDefaultsEnabled(bool enabled);


    bool hasFinishedPosts() const;
    //! Prepared posts that have not yet entered NgPost's queue.
    bool hasUnsubmittedPosts() const;

    inline AutoPostWidget *autoWidget() const;
    void closeTab(PostingWidget *postWidget);

    QToolButton *zoomButton() const { return _zoomBtn; }
    //! Queue manager drawer; null until the queue manager is enabled.
    QueuePanel *queuePanel() const { return _queuePanel; }
    QFrame *zoomPopup() const { return _zoomPopup; }
    QSlider *zoomSlider() const { return _zoomSlider; }
    void applyUiZoom(int percent, bool userInteractive = false);
    //! The display mode "auto", "light" or "dark" (UI_THEME), applied to the
    //! whole application, and saved when @p userInteractive.
    void applyUiTheme(const QString &theme, bool userInteractive = false);
    QToolButton *themeButton() const { return _themeBtn; }


    static const QColor  sPostingColor;
    static const QString sPostingIcon;
    static const QColor  sPendingColor;
    static const QString sPendingIcon;
    static const QString sPendingLightIcon;
    static const QColor  sDoneOKColor;
    static const QString sDoneOKIcon;
    static const QColor  sDoneKOColor;
    static const QString sDoneKOIcon;
    static const QColor sArticlesFailedColor;

    bool isDarkMode() const;
    QColor pendingColor() const;
    QIcon pendingIcon() const;
    static QColor pendingColor(bool dark);
    static QIcon pendingIcon(bool dark);
    static QString pendingIconPath(bool dark);

protected:
    bool eventFilter(QObject *obj, QEvent *event) override;
    void dragEnterEvent(QDragEnterEvent *e) override;
    void dragLeaveEvent(QDragLeaveEvent *e) override;
    void dropEvent(QDropEvent *e) override;

    void closeEvent(QCloseEvent *event) override;
    void changeEvent(QEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;

public slots:
    void onSetProgressBarRange(int nbArticles);
    void onNewVersionAvailable(const QString &tag, const QString &notes, const QUrl &releasePage);


private slots:
    void onTabContextMenu(const QPoint &point);
    void onCloseAllFinishedQuickTabs();

    //! Tab context menu: pin \a tabIndex as the tab to open at startup, or
    //! unpin it when it already is the one.
    void onToggleStartupTab(int tabIndex);


    void onDebugToggled(bool checked);
    void onDebugValue(int value);

    void onPostAllTabs();
    //! Closes every Quick Post tab and empties #1, once the user confirms.
    void onCloseAllTabs();
    void onPar2Settings();
    void updatePostAllButton();

    void onNewQuickTab();
    void onCloseJob(int index);

    void onLangChanged(const QString &lang);

    void onShutdownToggled(bool checked);

    void onPauseClicked();

    void onVpnSettingsClicked();
    void onVpnStateChanged(VpnManager::State newState);

    void _onHistoryRefresh();
    void _onHistoryPreviousPage();
    void _onHistoryNextPage();
    void _onHistoryRowSelected(int row);
    void _onHistoryRegenNzb();
    void _onHistoryExportInfo();
    void _onHistoryExportCsv();
    void _onHistoryCopyPassword();
    void _onHistoryPurgePassword();
    void _onHistoryDeleteEntry();
    void _onHistoryOpenNzb();
    void _onHistoryResumePost();
    void _onStatsRefresh();
    void _onResumeSelectionChanged();
    void _onResumePost();
    void _onResumeAbandon();
    void _onResumePurge();
    void _onResumeIgnore();
    void _onResumeDeleteEntries();

    void _onHistoryContextMenu(const QPoint &pos);
    //! Right click on the history header: offers to hand the column widths
    //! back to ngPost.
    void _onHistoryHeaderContextMenu(const QPoint &pos);
    //! Forget the widths the user set, here and in the settings, and size the
    //! columns again.
    void _resetHistoryColumns();

private:
    //! Re-derive the block limit of the log pane from \a debugLevel. Called
    //! at construction, once NgPost is known, and whenever the debug level
    //! changes.
    bool _showUnattributedVpnDecision();

    void _applyLogCapacity(int debugLevel);

    //! Insert a stream fragment without allowing one QTextDocument block to
    //! grow large enough to make layout stall.
    //! Append \a text to the log pane, never letting one block grow past
    //! kLogMaxBlockCharacters. \a startNewBlock reproduces the paragraph break
    //! QTextEdit::append() would make.
    void _insertBoundedLogText(const QString &text, bool startNewBlock,
                               const QTextCharFormat &format = QTextCharFormat()) const;

    //! Drop the oldest lines once the pane is a whole slice over its budget.
    void _trimLogPane() const;

    // The rail, the bar at the bottom, what they show (MainWindowShell.cpp).
    void _buildShell();
    void _buildBottomBar();
    void _buildAtEnd(QStatusBar *bar);
    void _refreshAtEnd();
    void _retranslateShell();
    void _refreshStartupMark();
    int _tabOf(NavRail::Entry entry) const;
    void _onRailPicked(NavRail::Entry entry);
    //! The rail, and what is above the post, follow the page shown.
    void _refreshPage();
    QString _tabTitle(const PostingWidget *post) const;
    void _refreshTabTitle(PostingWidget *post);
    QString _idleText() const;
    void _refreshBottomBar();
    qreal _uiScale() const;
    //! Icons alone in a narrow window.
    void _fitShell();
    void _scaleShell(qreal scale);
    NavRail *_rail = nullptr;
    QPointer<PostingWidget> _lastPost; //!< the post shown last on its page
    QWidget *_postHeader = nullptr;
    QLabel *_postTitle = nullptr;
    QLabel *_jobLabel = nullptr;
    QLabel *_idleLabel = nullptr;
    QProgressBar *_progressBar = nullptr;
    QLabel *_uploadLbl = nullptr;
    QPushButton *_pauseButton = nullptr;
    QLabel *_atEndLabel = nullptr;
    QComboBox *_atEnd = nullptr;
    QPushButton *_atEndMenu = nullptr;

    // The settings (MainWindowSettings.cpp).
    void _initSettingsShortcut();
    void _initSettings();
    void _retranslateSettings();
    //! What a new post starts with, to the tabs that are still one.
    void _giveDefaults();
    void _openConfigFile();
    void _connectVpn();
    QWidget *_buildHistoryTab();
    QLayout *_buildHistoryHeader(QWidget *root);
    void _buildHistoryFilters(QWidget *page, QVBoxLayout *layout);
    void _buildHistoryTable(QSplitter *splitter);
    void _buildHistoryDetail(QSplitter *splitter);
    QLayout *_buildHistoryActions(QWidget *card);
    QLayout *_buildHistoryPassword(QWidget *card);
    void _buildHistoryFooter(QWidget *page, QVBoxLayout *layout);
    void _buildHistoryStats();
    QWidget *_buildStatsFigures(QWidget *page);
    void _buildHistoryResume();
    void _connectHistoryControls();
    void _connectHistoryActions();
    void _retranslateHistoryTab();
    void _retranslateHistoryDetail();
    void _retranslateHistoryStats();
    void _retranslateHistoryResume();
    //! How many posts can be resumed, on their tab.
    void _sayResumable(int posts);
    PostHistoryStore::ListFilter _historyFilter() const;
    void _refreshHistoryViews(bool rewindEmptyPage = true);
    void _showHistoryPosts(const PostHistoryService::HistorySnapshot &snapshot);
    void _showResumePosts(const PostHistoryService::HistorySnapshot &snapshot);
    void _showStatsFigures(const PostHistoryService::StatsSnapshot &snapshot);
    void _showStatsCharts(const PostHistoryService::StatsSnapshot &snapshot);
    void _showTopPosts(const PostHistoryService::StatsSnapshot &snapshot);
    void _clearHistoryDetails(const QString &why);
    void _selectHistoryPost(qint64 postId);
    void _lockHistoryDetails(); //!< no command, no password: its post is not the selected one
    void _refreshHistoryIfStale();
    void _exportPostInfo(qint64 postId);
    //! Size the history columns to their content (\a toContents) and hand the
    //! name column the room the others leave. Does nothing once the user has
    //! resized a column themselves.
    void _fitHistoryColumns(bool toContents);
    //! Column widths kept from the last run, and their write back. Restoring
    //! any leaves them to the user: _fitHistoryColumns() then stands aside.
    void _restoreHistoryColumns();
    void _saveHistoryColumns();
    //! What a post a newer ngPost left is, said where it is shown.
    static QString _newerPostNote();
    void _showHistoryDetails(const PostHistoryStore::PostDetails &details);
    bool _startResumePost(qint64 postId, bool askConfirmation = true);

    //! The tabs always there, in this order, after the queue tab, which comes
    //! first when it exists. FirstPost: where the extra Quick Post tabs start.
    enum class FixedTab {
        History,
        Auto,
        Quick,
        FirstPost
    };
    //! Where @p tab is in the bar.
    int _fixedTab(FixedTab tab) const;
    //! The stable id of the tab at @p tabIndex as a startup tab, -1 for one
    //! that cannot be (an extra Quick Post tab).
    int _startupIdOf(int tabIndex) const;
    //! Where the startup tab is, -1 when none is picked or it is not there
    //! (the queue tab without the queue engine).
    int _startupTabIndex() const;
    //! The queue tab when it can open at startup: only with the queue engine,
    //! never the preview's (NGPOST_QUEUE_PREVIEW) alone.
    QWidget *_startupQueueTab() const;
    PostingWidget *_getPostWidget(int tabIndex) const;
    int _getPostWidgetIndex(PostingWidget *postWidget) const;
    //! Every posting tab, the default one included, in visual order.
    QList<PostingWidget *> _postingWidgets() const;
    void _connectPostingWidget(PostingWidget *post);

    StartupTabBar *_startupTabBar() const;
    void _fillTabContextMenu(QMenu &menu, int tabIndex);
    void _applyStartupTab();
    void _setStartupTab(int id); //!< -1 for none picked
    void _showStartPages();      //!< in the settings

    void _configureWaylandSplitters();
    void _initLogBoxToggle();
    void _updateLogToggleBtn();
    bool _isLogBoxCollapsed() const;
    void _setLogBoxCollapsed(bool collapsed, bool saveSetting = true);
    void _onToggleLogBox();
    void _onPostSplitterMoved(int pos, int index);
    void _saveLogBoxState() const;

    void _initZoomControl();
    //! The display mode button, before the zoom: an icon, a click the next
    //! mode (light, dark, auto).
    void _initThemeControl();
    //! Its icon and tooltip, as the mode and the palette are now.
    void _refreshThemeButton();
    void _createZoomPopup();
    void _toggleZoomPopup();
    void _repositionZoomPopup();
    void _applyZoomFont(const QFont &f, qreal scale);
    void _scaleZoomedControls(qreal scale);
    void _showZoomLevel(int percent);
    void _scheduleZoomSave();
    void _scaleWidgetChildren(QWidget *parent, qreal scale);
    void _scaleTables(int rowHeight, int iconSide);

    QPushButton *_logToggleBtn = nullptr;
    int _lastLogBoxWidth = 250;
    bool _logBoxCollapsed = true;
    bool _logBoxStateRestored = false;

    // Queue manager drawer (plan_queue.md §4), see MainWindowQueue.cpp.
    void _initQueuePanel();
    void _initEngineQueuePanel();
    void _attachQueuePanel(queue::PostQueue *queue, queue::QueueExecutor *executor);
    //! ngPost_gui.ini: the GUI-only preferences, the queue panel's too.
    static QString _guiSettingsFile();
    //! "Resolve…": why the post is blocked, and its retry (lot C7a.2).
    void _resolveQueuePost(qint64 postId, const queue::QueueView &seen);
    //! The restoration banner of the drawer and its answers (lot C7a.3).
    void _connectRestoreBanner();
    void _updateRestoreBanner();
    void _clearRestoredLot();
    bool _restoreBannerOpened = false; //!< the drawer opened once for it
    void _setQueuePanelShown(bool shown);
    //! The "Queue" tab, pinned at the right of the post tabs (D1, lot C7a.6).
    void _ensureQueueTab();
    void _showQueueTab();
    void _retranslateQueueTab();
    //! What updateJobTab() last showed of a post tab, kept on its widget.
    static constexpr const char *kTabIconProperty = "ngpostTabIcon";
    static constexpr const char *kTabToolTipProperty = "ngpostTabToolTip";
    //! "Open" from the queue: the post's tab back in the bar, or a new one
    //! made from the post, following its progress (lot C7a.6).
    void _openQueuedPost(qint64 postId);
    //! The tab in front does something with files dropped on the window.
    bool _currentTabTakesDrops() const;
    void _showDropTarget(bool over);
    bool _postDetailShown = false;
    //! Files dropped on the queue or picked by "Add files…" (lot C7a.7b): one
    //! post, or one per item, as asked, each admitted with a new tab's
    //! defaults, without a tab; the log says what was added or refused.
    void _addFilesToQueue(QStringList paths);
    //! False with @p why for a draft that cannot be posted or a refused
    //! admission (its reason, when it gives one).
    bool _admitDroppedPost(const QStringList &paths,
                           const QHash<QString, PathIdentity> &arrived,
                           QString *why);
    //! A queued post's tab with changes not saved (lot C7a.7a): saved,
    //! dropped, or kept as they are; true unless canceled or refused.
    bool _settleQueueEdits(PostingWidget *post);
    void _replaceDefaultQuickTab();
    void _pinTab(int index);
    void _insertQuickTab(PostingWidget *post);
    QWidget *_queueTab = nullptr;
    QHash<qint64, QPointer<PostingWidget>> _tabsOutOfBar; //!< queued posts' views
    QSet<qint64> _tabsLeftQueue; //!< of those, posts already out of the queue
    //! A tab out of the bar whose post left the queue: back as a draft when it
    //! can be posted again (stopped, removed), gone once its post was sent.
    void _settleTabOutOfBar(qint64 postId);
    void _keepTabOutOfBar(qint64 postId, PostingWidget *post);
    void _onQueueCounts(int total, int blocked);
    void _followQueueEta();
    void _onQueueEta(const QString &queueLeft);
    //! The time left of the transfer the counters show, beside them: written
    //! with them (@p withCounters), hidden as soon as it is no longer theirs.
    void _showActiveEta(bool withCounters);

    QueuePanel *_queuePanel = nullptr;
    queue::QueuePreview *_queuePreview = nullptr;
    QLabel *_queueEtaLabel = nullptr;       //!< the queue's time left, by its button
    QLabel *_queueActiveEtaLabel = nullptr; //!< the transfer's, after its counters
    QPointer<PostingJob> _etaJob;           //!< the transfer they are about
    qint64 _etaPostId = 0;
    QString _etaRunId;

    SettingsPage *_settings = nullptr;
    QTimer *_settingsSaveTimer = nullptr;
    bool _settingsUnsaved = false; //!< one of them changed since the file was written
    bool _takingSettings = false;
    QToolButton *_zoomBtn = nullptr;
    QToolButton *_themeBtn = nullptr;
    bool _repolishPending = false; //!< the style sheets polished again after the turn
    bool _repolishing = false;     //!< the style sheets are being polished anew
    QFrame *_zoomPopup = nullptr;
    QSlider *_zoomSlider = nullptr;
    QLabel *_zoomValueLabel = nullptr;
    QTimer *_zoomSaveTimer = nullptr;
    QFont _baseFont;
};

AutoPostWidget *MainWindow::autoWidget() const { return _autoPostTab; }

#endif // MAINWINDOW_H
