#include "Par2SettingsDialog.h"
#include <QPointer>
#include <utility>
#include <memory>
#include <QScopedValueRollback>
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

#include "MainWindow.h"
#include "ui_MainWindow.h"
#include "PostingWidget.h"
#include "AutoPostWidget.h"
#include "StartupTabBar.h"
#include "UiTheme.h"
#include "NgPost.h"
#include "PostingJob.h"
#include "SettingsPage.h"
#include "history/PostHistoryService.h"
#include "history/PostHistoryStore.h"
#include "queue/PostQueue.h"
#include "nntp/NntpServerParams.h"
#include "nntp/NntpArticle.h"
#include "vpn/VpnManager.h"

#include <QCoreApplication>
#include <QAbstractScrollArea>
#include <QAction>
#include <QAbstractItemView>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QDebug>
#include <QDialog>
#include <QDialogButtonBox>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QFrame>
#include <QHeaderView>
#include <QLineEdit>
#include <QProgressBar>
#include <QProgressDialog>
#include <QHBoxLayout>
#include <QPainter>
#include <QScrollArea>
#include <QShortcut>
#include <QKeySequence>
#include <QSlider>
#include <QSplitter>
#include <QStyleOption>
#include <QTableWidget>
#include <QTabWidget>
#include <QTextStream>
#include <QTextBlock>
#include <QTimer>
#include <QVBoxLayout>
#include <QLabel>
#include <QScreen>
#include <QTextBrowser>
#include <QTextDocument>
#include <QMessageBox>
#include <QMenu>
#include <QPushButton>
#include <QToolButton>
#include <QSizePolicy>
#include <QSettings>
#include <QShowEvent>
#include <QStatusBar>
#include <QtCharts/QAbstractAxis>
#include <QtCharts/QBarCategoryAxis>
#include <QtCharts/QBarSeries>
#include <QtCharts/QBarSet>
#include <QtCharts/QChart>
#include <QtCharts/QChartView>
#include <QtCharts/QValueAxis>
#include <QDate>
#include <QDateEdit>
#include <QDesktopServices>
#include "utils/UpdateChecker.h"
#include "utils/PathHelper.h"

#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
QT_CHARTS_USE_NAMESPACE
#endif

namespace {
//! GUI-only preferences (window geometry, ...). Stored in an INI next to
//! ngPost.conf so it follows the per-user config, but stays separate from
//! the posting configuration the user edits by hand.
QString guiSettingsFilePath()
{
    return PathHelper::configDir() + QStringLiteral("/ngPost_gui.ini");
}
const QString kMainWindowGeometryKey = QStringLiteral("MainWindow/geometry");
const QString kPostDetailKey = QStringLiteral("MainWindow/postDetail");
const QString kLogBoxCollapsedKey = QStringLiteral("MainWindow/logBoxCollapsed");
const QString kLogBoxWidthKey = QStringLiteral("MainWindow/logBoxWidth");
const QString kUpdatePromptKey = QStringLiteral("MainWindow/lastUpdatePrompt");

//! Stamps the install popup in ngPost_gui.ini when one is due, so the once a
//! day holds across restarts now that every start checks for a release.
bool claimUpdatePrompt()
{
    QSettings guiSettings(guiSettingsFilePath(), QSettings::IniFormat);
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    if (!UpdateChecker::isPromptDue(guiSettings.value(kUpdatePromptKey).toLongLong(), now))
        return false;
    guiSettings.setValue(kUpdatePromptKey, now);
    guiSettings.sync();
    return true;
}

//! What one line of the log pane actually costs, laid out in a live
//! QTextBrowser: about 7 KB. Measured rather than guessed -- 120 000 typical
//! debug lines took 877 MB of resident memory, some seventy-five times the
//! text they contain. The memory is what has to be bounded, so the block count
//! is derived from a budget rather than picked.
constexpr int kLogBytesPerBlock = 7000;

//! How many lines are dropped in one go once the pane is over budget.
//!
//! QTextDocument::maximumBlockCount would do the trimming for us, but it drops
//! exactly one block per append, and each of those is a cursor edit and a
//! relayout: measured at 1 000 lines/s against 16 800 with no trimming at all,
//! on the GUI thread, fed by the posting threads. Taking a slice at a time
//! amortises that away -- 15 000 lines/s, and it holds less memory too, 73 MB
//! against 99 MB after 150 000 lines, because it churns the allocator far
//! less.
constexpr int kLogTrimSlice = 1000;

//! QTextDocument lays out one whole block as a unit. A compressor's normal
//! progress display is an unbroken stream of log("*", false), and a 100k
//! character block already makes the GUI visibly stall. Split such streams
//! early enough that layout remains cheap; the normal block budget then
//! bounds their total lifetime like every other log line.
constexpr int kLogMaxBlockCharacters = 2048;

//! Measured cost of the two things a document holds: ~8 B per character, and
//! ~6.2 KB of fixed structure per block (a 100-char line costs ~7 KB in
//! total, a single 100 001-character block 0.8 MB).
//!
//! The block count alone stopped being a bound once blocks could legitimately
//! reach kLogMaxBlockCharacters: a pane full of maximal blocks costs several
//! times its stated budget. Charging each character its own cost plus its
//! share of the block structure gives a cap that holds whatever the shape of
//! the traffic, and that never binds before the block cap on normal lines.
constexpr int kLogBytesPerCharacter = 8;
constexpr int kLogBlockOverheadBytes = 6200;
constexpr int kLogWorstCaseBytesPerCharacter =
    kLogBytesPerCharacter + kLogBlockOverheadBytes / kLogMaxBlockCharacters;

//! Characters dropped in one go, for the same amortisation reason as above.
constexpr int kLogCharacterTrimSlice = 64 * 1024;

//! What the pane may hold, by debug level. With debug off it is a status log
//! and 20 MB is a few thousand lines, far more than anyone scrolls back
//! through. With debug on, the posting threads emit several lines per article
//! and scrollback is the whole reason it was turned on, so the budget grows.
constexpr int kLogBudgetBytes[] = {
    20 * 1024 * 1024, // debug off
    50 * 1024 * 1024, // debug 1
    100 * 1024 * 1024 // debug 2
};
constexpr int kLogMaxDebugLevel = int(sizeof kLogBudgetBytes / sizeof *kLogBudgetBytes) - 1;

//! Stable preference IDs: quick=0, auto=1, history=2, queue=3, whatever their
//! place in the bar; no key means Quick Post.
const QString kStartupTabKey = QStringLiteral("MainWindow/startupTab");
constexpr int kQuickStartupId = 0;
constexpr int kAutoStartupId = 1;
constexpr int kHistoryStartupId = 2;
constexpr int kQueueStartupId = 3;

//! The stable id of the pinned tab, or -1 when nothing valid is pinned.
int readStartupTab()
{
    QSettings guiSettings(guiSettingsFilePath(), QSettings::IniFormat);
    bool ok = false;
    int const id = guiSettings.value(kStartupTabKey, -1).toInt(&ok);
    return (ok && id >= kQuickStartupId && id <= kQueueStartupId) ? id : -1;
}
}


QString MainWindow::_guiSettingsFile()
{
    return guiSettingsFilePath();
}

const QColor  MainWindow::sPostingColor = QColor(255,162, 0); // gold (#FFA200)
const QString MainWindow::sPostingIcon  = ":/icons/uploading.png";
const QColor  MainWindow::sPendingColor = Qt::darkBlue;
const QString MainWindow::sPendingIcon  = ":/icons/pending.png";
const QString MainWindow::sPendingLightIcon = ":/icons/pending_light.png";
const QColor  MainWindow::sDoneOKColor  = Qt::darkGreen;
const QString MainWindow::sDoneOKIcon   = ":/icons/ok.png";
const QColor  MainWindow::sDoneKOColor  = Qt::darkRed;
const QString MainWindow::sDoneKOIcon   = ":/icons/ko.png";
const QColor  MainWindow::sArticlesFailedColor  = Qt::darkYellow;


MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
    , _ui(new Ui::MainWindow)
    , _ngPost(nullptr)
    , _state(STATE::IDLE)
    , _quickJobTab(nullptr)
    , _autoPostTab(nullptr)
    , _startupTabId(-1)
    , _logBlockCap(0)
    , _logCharacterCap(0)
{
    setAcceptDrops(true);

    _ui->setupUi(this);

    _ui->postSplitter->setStretchFactor(0, 3);
    _ui->postSplitter->setStretchFactor(1, 1);
    _ui->postSplitter->setCollapsible(0, false);
    _baseFont = font();
    _buildShell();
    _initSettingsShortcut();
    _initQueuePanel();
    _progressBar->setRange(0, 100);
    updateProgressBar(0, 0, "");

    QSize screenSize = qApp->screens()[0]->size();
    resize(screenSize * 0.8);
    setWindowIcon(QIcon(":/icons/ngPost.png"));
    setGeometry((screenSize.width() - width())/2,  (screenSize.height() - height())/2, width(), height());

    // Restore the previous session's window size/position. The centered 80%
    // default computed just above is the fallback for the very first run.
    QSettings guiSettings(guiSettingsFilePath(), QSettings::IniFormat);
    _postDetailShown = guiSettings.value(kPostDetailKey, false).toBool();
    const QByteArray savedGeometry = guiSettings.value(kMainWindowGeometryKey).toByteArray();
    if (!savedGeometry.isEmpty())
        restoreGeometry(savedGeometry);

    _applyLogCapacity(0);
    // Nothing can undo an output pane, and the document would otherwise record
    // an undo step for every line it is handed.
    _ui->logBrowser->document()->setUndoRedoEnabled(false);

    connect(_ui->clearLogButton, &QAbstractButton::clicked, _ui->logBrowser, &QTextEdit::clear);
    connect(_ui->debugBox, &QAbstractButton::toggled, this, &MainWindow::onDebugToggled);

#if QT_VERSION < QT_VERSION_CHECK(5, 12, 0)
    connect(_ui->debugSB, static_cast<void(QSpinBox::*)(int)>(&QSpinBox::valueChanged), this, &MainWindow::onDebugValue);
#else
    connect(_ui->debugSB,   qOverload<int>(&QSpinBox::valueChanged),   this,    &MainWindow::onDebugValue);
#endif
}

MainWindow::~MainWindow()
{
    for (auto *post : findChildren<PostingWidget *>())
        disconnect(post, nullptr, this, nullptr);
    if (_ui->postTabWidget) disconnect(_ui->postTabWidget, nullptr, this, nullptr);
    delete _ui;
}

void MainWindow::init(NgPost *ngPost)
{
    _ngPost = ngPost;
    _applyLogCapacity(_ngPost->debugFull() ? 2 : (_ngPost->debugMode() ? 1 : 0));

    _quickJobTab = new PostingWidget(ngPost, this, 1);
    _connectPostingWidget(_quickJobTab);
    _autoPostTab = new AutoPostWidget(ngPost, this);

    _ui->debugBox->setChecked(_ngPost->debugMode());
    _ui->debugSB->setEnabled(_ngPost->debugMode());

    QTabBar *tabBar = _ui->postTabWidget->tabBar();
    tabBar->setContextMenuPolicy(Qt::CustomContextMenu);
    // Once the bar is full, quick post tabs lose the start of their title before
    // scroll arrows show up, never their "#N" (see StartupTabBar).
    tabBar->setElideMode(Qt::TextElideMode::ElideLeft);

    _ui->postTabWidget->clear();
    _ui->postTabWidget->setUsesScrollButtons(true);
    // The queue tab, when it exists, goes before them (_initEngineQueuePanel).
    _ui->postTabWidget->addTab(_buildHistoryTab(), QIcon(":/icons/monitor.png"), tr("History"));
    tabBar->setTabToolTip(_fixedTab(FixedTab::History),
                          tr("Post history, statistics and resume center"));
    _ui->postTabWidget->addTab(_autoPostTab,
                               QIcon(":/icons/auto.png"),
                               _ngPost->folderMonitoringName());
    tabBar->setTabToolTip(_fixedTab(FixedTab::Auto), _ngPost->folderMonitoringName());
    _ui->postTabWidget->addTab(_quickJobTab, _tabTitle(_quickJobTab));
    tabBar->setTabToolTip(_fixedTab(FixedTab::Quick),
                          tr("Default %1").arg(_ngPost->quickJobName()));

    connect(tabBar, &QWidget::customContextMenuRequested, this, &MainWindow::onTabContextMenu);
    connect(tabBar, &QTabBar::tabCloseRequested,          this, &MainWindow::onCloseJob);
    connect(_ui->postTabWidget,
            &StartupTabWidget::emptyStripDoubleClicked,
            this,
            &MainWindow::onNewQuickTab);
    _ui->postTabWidget->setTabsClosable(true);
    for (FixedTab tab : { FixedTab::History, FixedTab::Auto, FixedTab::Quick })
        _pinTab(_fixedTab(tab));
    // The rail leads to these: their tabs are not shown.
    for (FixedTab tab : { FixedTab::History, FixedTab::Auto })
        tabBar->setTabVisible(_fixedTab(tab), false);
    _buildPostingControls();
    _ui->postTabWidget->installEventFilter(this);
    // The queue tab, first in the bar (lot C7a.6, design 154).
    _initEngineQueuePanel();

    _initSettings();
    _retranslateShell();
    _connectVpn();
    _quickJobTab->init();
    _autoPostTab->init();

    // Every tab is built: open on the one the user pinned from the tab context
    // menu. Nothing pinned is the quick post tab, where ngPost has always
    // started.
    _startupTabId = readStartupTab();
    _applyStartupTab();
    // Posts restored from an earlier session wait for a decision: the queue
    // tab comes first (lot C7a.6).
    if (_restoreBannerOpened)
        _showQueueTab();
    if (_ngPost->uiZoom() != 100)
        applyUiZoom(_ngPost->uiZoom(), false);
    applyUiTheme(_ngPost->uiTheme(), false);

    updateProgressBar(0, 0);
    _ngPost->rememberOwnConfig();
}

#ifdef NGPOST_TESTING
QWidget *MainWindow::buildHistoryTabForTest()
{
    return _buildHistoryTab();
}
#endif


//! Ask what to do about a VPN state ngPost did not create. Returns false when
//! the user cancelled, so the caller can stop rather than open the settings on
//! top of an unanswered question.
bool MainWindow::_showUnattributedVpnDecision()
{
    VpnManager *vpn = _ngPost->vpnManager();
    if (!vpn)
        return true;

    QString const message =
        _unattributedVpn.legacyOwnerActive
            ? tr("The VPN configured in ngPost already seems to be running.\n\n"
                 "Another ngPost is using it, most likely an older version.\n\n"
                 "Close that other ngPost to use the VPN here.")
            : tr("The VPN configured in ngPost already seems to be running.\n\n"
                 "Another ngPost may be using it.\n\n"
                 "Close that other ngPost to use the VPN here. If none is running, "
                 "you can remove these leftover settings.");

    QMessageBox box(QMessageBox::Information, tr("The VPN seems to be already in use"),
                    message, QMessageBox::NoButton, this);
    box.setDetailedText(_unattributedVpn.diagnostic);
    QPushButton *close = box.addButton(tr("Close"), QMessageBox::RejectRole);
    QPushButton *remove = box.addButton(tr("Remove leftover settings..."),
                                        QMessageBox::DestructiveRole);
    remove->setEnabled(!_unattributedVpn.legacyOwnerActive);
    if (_unattributedVpn.legacyOwnerActive)
        remove->setToolTip(tr("Another ngPost is using them."));
    box.setDefaultButton(close);
    box.exec();

    if (box.clickedButton() == remove) {
        if (vpn->cleanupUnattributed(true))
            _unattributedVpn = {};
        else
            QMessageBox::warning(this, tr("VPN"),
                                 tr("These settings could not be removed. "
                                    "See the VPN log for details."));
    }
    return true;
}

void MainWindow::_applyLogCapacity(int debugLevel)
{
    const int level      = qBound(0, debugLevel, kLogMaxDebugLevel);
    const int blocks     = kLogBudgetBytes[level] / kLogBytesPerBlock;
    const int characters = kLogBudgetBytes[level] / kLogWorstCaseBytesPerCharacter;
    _logCharacterCap     = qMax(_logCharacterCap, characters);

    // Only ever raised within a session. Losing the trace you just captured
    // because you switched debug back off in order to read it would be a poor
    // trade.
    _logBlockCap = qMax(_logBlockCap, blocks);
}

#ifdef NGPOST_TESTING
int MainWindow::logBlockCountForTest() const
{
    return _ui->logBrowser->document()->blockCount();
}

int MainWindow::logMaxBlockCharactersForTest() const
{
    return kLogMaxBlockCharacters;
}
#endif

namespace
{
bool isLogLineBreak(QChar ch)
{
    return ch == QLatin1Char('\r') || ch == QLatin1Char('\n')
        || ch.category() == QChar::Separator_Line || ch.category() == QChar::Separator_Paragraph;
}

//! Inserts text[pos, runEnd), which holds no line break, in blocks of at most
//! kLogMaxBlockCharacters.
void insertBoundedLogRun(QTextCursor &cursor,
                         const QString &text,
                         qsizetype pos,
                         qsizetype runEnd,
                         const QTextCharFormat &format)
{
    while (pos < runEnd) {
        const int currentLength = qMax(0, cursor.block().length() - 1);
        if (currentLength >= kLogMaxBlockCharacters) {
            cursor.insertBlock();
            continue;
        }

        qsizetype take = qMin<qsizetype>(kLogMaxBlockCharacters - currentLength, runEnd - pos);
        // The limit is expressed in UTF-16 units, but never split a
        // surrogate pair merely because it straddles the boundary.
        if (pos + take < runEnd && text.at(pos + take - 1).isHighSurrogate()
            && text.at(pos + take).isLowSurrogate()) {
            if (take == 1) {
                cursor.insertBlock();
                continue;
            }
            --take;
        }
        cursor.insertText(text.mid(pos, take), format);
        pos += take;
    }
}
}

void MainWindow::_insertBoundedLogText(const QString &text, bool startNewBlock,
                                       const QTextCharFormat &format) const
{
    QTextCursor cursor = _ui->logBrowser->textCursor();
    cursor.movePosition(QTextCursor::End);
    // QTextEdit::append() starts a paragraph of its own, but it also inserts
    // the whole string as one block however long it is -- which is the case
    // the per-block cap exists to prevent. Reproduce its paragraph break here
    // and let the same bounded insertion handle every caller.
    if (startNewBlock && !_ui->logBrowser->document()->isEmpty())
        cursor.insertBlock();
    cursor.setCharFormat(format);

    qsizetype pos = 0;
    while (pos < text.size()) {
        const QChar ch = text.at(pos);
        if (isLogLineBreak(ch)) {
            // QTextDocument treats CRLF as one paragraph boundary. Normalise
            // every supported separator to the same explicit block operation.
            if (ch == QLatin1Char('\r') && pos + 1 < text.size()
                && text.at(pos + 1) == QLatin1Char('\n'))
                ++pos;
            cursor.insertBlock();
            ++pos;
            continue;
        }

        qsizetype runEnd = pos + 1;
        while (runEnd < text.size() && !isLogLineBreak(text.at(runEnd)))
            ++runEnd;
        insertBoundedLogRun(cursor, text, pos, runEnd, format);
        pos = runEnd;
    }

    _ui->logBrowser->setTextCursor(cursor);
    _ui->logBrowser->ensureCursorVisible();
}

void MainWindow::_trimLogPane() const
{
    QTextDocument *doc = _ui->logBrowser->document();
    const bool tooManyBlocks = doc->blockCount() > _logBlockCap + kLogTrimSlice;
    const bool tooManyCharacters =
        doc->characterCount() > _logCharacterCap + kLogCharacterTrimSlice;
    if (!tooManyBlocks && !tooManyCharacters)
        return;

    // Blocks are the unit either way: dropping whole ones keeps the pane
    // readable, and with kLogMaxBlockCharacters bounding each of them the
    // character axis converges in a handful of blocks.
    int drop = tooManyBlocks ? doc->blockCount() - _logBlockCap : 0;
    if (tooManyCharacters) {
        qint64 excess = qint64(doc->characterCount()) - _logCharacterCap;
        QTextBlock block = doc->firstBlock();
        int byCharacters = 0;
        while (block.isValid() && excess > 0 && byCharacters < doc->blockCount() - 1) {
            excess -= block.length();
            ++byCharacters;
            block = block.next();
        }
        drop = qMax(drop, byCharacters);
    }
    drop = qBound(0, drop, doc->blockCount() - 1);
    if (drop <= 0)
        return;

    QTextCursor cursor(doc);
    cursor.movePosition(QTextCursor::Start);
    cursor.movePosition(QTextCursor::NextBlock, QTextCursor::KeepAnchor, drop);
    cursor.removeSelectedText();
}

void MainWindow::log(const QString &aMsg, bool newline) const
{
    const bool newBlock = newline || _logEntryComplete;
    _insertBoundedLogText(_logTimestamp.format(aMsg, newBlock), newBlock);
    if (!aMsg.isEmpty() || newline)
        _logEntryComplete = newline;
    _trimLogPane();
}

void MainWindow::logError(const QString &error) const
{
    if (_isLogBoxCollapsed())
        const_cast<MainWindow *>(this)->_setLogBoxCollapsed(false);
    QTextCharFormat red;
    red.setForeground(QBrush(QColor(Qt::red)));
    _insertBoundedLogText(_logTimestamp.format(error, true), true, red);
    _logEntryComplete = true;
    _trimLogPane();
}

bool MainWindow::useFixedPassword() const
{
    // The fixed password moved out of the head into the Compression settings
    // dialog, so its state cannot live in a widget between two openings. An
    // empty RAR_PASS already means "no fixed password" everywhere else in
    // ngPost, including the command line branch of saveConfig().
    return !_ngPost->_rarPassFixed.isEmpty();
}

bool MainWindow::hasAutoCompress() const
{
    return _ngPost->_packAuto;
}

#include <QGraphicsDropShadowEffect>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QResizeEvent>
namespace
{
bool widgetWithin(const QWidget *area, const QWidget *widget)
{
    return area && widget && (widget == area || area->isAncestorOf(widget));
}

//! Closes the zoom popup on Escape or on a press outside it and its button. It
//! filters the whole application only while the popup shows, and on its own:
//! MainWindow::eventFilter must keep seeing just the objects it watches.
class ZoomPopupDismisser : public QObject
{
public:
    //! Owned by \a popup, on which makeDismissable() installs it.
    ZoomPopupDismisser(QWidget *popup, QWidget *button)
        : QObject(popup)
        , _popup(popup)
        , _button(button)
    {
    }

protected:
    bool eventFilter(QObject *obj, QEvent *event) override
    {
        if (obj == _popup && event->type() == QEvent::Show)
            qApp->installEventFilter(this);
        else if (obj == _popup && event->type() == QEvent::Hide)
            qApp->removeEventFilter(this);
        else if (event->type() == QEvent::MouseButtonPress && obj->isWidgetType())
            _dismissOutside(static_cast<QWidget *>(obj), static_cast<QMouseEvent *>(event));
        else if (event->type() == QEvent::KeyPress && _popup->isVisible()
                 && static_cast<QKeyEvent *>(event)->key() == Qt::Key_Escape) {
            _popup->hide();
            return true;
        }
        return false;
    }

private:
    void _dismissOutside(QWidget *receiver, const QMouseEvent *event)
    {
        // The press travels up to the parents a widget ignores it for, its
        // position mapped at each step: look up what lies under it every time
        // rather than trusting the receiver, and never use global coordinates,
        // which Wayland does not provide.
        QWidget *pressed = receiver->childAt(event->position().toPoint());
        if (!pressed)
            pressed = receiver;
        if (_popup->isVisible() && !widgetWithin(_popup, pressed)
            && !widgetWithin(_button, pressed))
            _popup->hide();
    }

    QWidget *const _popup;
    QWidget *const _button;
};

//! Hides \a popup until it is asked for, then closes it on Escape or on a
//! press outside it and \a button.
void makeDismissable(QWidget *popup, QWidget *button)
{
    popup->hide();
    popup->installEventFilter(new ZoomPopupDismisser(popup, button));
}
}

bool MainWindow::eventFilter(QObject *obj, QEvent *event)
{
    if (event->type() == QEvent::Resize && _historyTable && obj == _historyTable->viewport())
        _fitHistoryColumns(false);

    if (event->type() == QEvent::KeyPress && obj == _ui->postTabWidget)
    {
        QKeyEvent *keyEvent = static_cast<QKeyEvent *>(event);
        qDebug() << "[MainWindow] getting key event: " << keyEvent->key();
        if (_ui->postTabWidget->currentWidget() == _autoPostTab)
            _autoPostTab->handleKeyEvent(keyEvent);
        else if (auto *postWidget = qobject_cast<PostingWidget *>(
                     _ui->postTabWidget->currentWidget()))
            postWidget->handleKeyEvent(keyEvent);
    }
    return QObject::eventFilter(obj, event);
}

void MainWindow::resizeEvent(QResizeEvent *event)
{
    QMainWindow::resizeEvent(event);
    _fitShell();
    if (_zoomPopup && _zoomPopup->isVisible())
        _repositionZoomPopup();
}

#include <QMimeData>
void MainWindow::dragEnterEvent(QDragEnterEvent *e)
{
    // Refused up front, so the cursor says what the drop would not do.
    if (e->mimeData()->hasUrls() && _currentTabTakesDrops()
        && e->possibleActions().testFlag(Qt::CopyAction)) {
        // Read, never taken: a move would let the source delete them (90.1).
        e->setDropAction(Qt::CopyAction);
        e->accept();
        _showDropTarget(true);
    }
}

void MainWindow::dragLeaveEvent(QDragLeaveEvent *e)
{
    QMainWindow::dragLeaveEvent(e);
    _showDropTarget(false);
}

void MainWindow::setPostDetailShown(bool shown)
{
    if (std::exchange(_postDetailShown, shown) == shown)
        return;
    QSettings guiSettings(guiSettingsFilePath(), QSettings::IniFormat);
    guiSettings.setValue(kPostDetailKey, shown);
}

void MainWindow::_showDropTarget(bool over)
{
    if (auto *post = qobject_cast<PostingWidget *>(_ui->postTabWidget->currentWidget()))
        post->showDropTarget(over);
}

bool MainWindow::_currentTabTakesDrops() const
{
    // The Auto Posting tab, or a Quick Post tab taking files: nothing else
    // here does anything with them (91.2).
    if (settingsShown())
        return false;
    if (_ui->postTabWidget->currentWidget() == _autoPostTab)
        return _autoPostTab->takesDrops(); // not while it monitors (92.2)
    auto *post = qobject_cast<PostingWidget *>(_ui->postTabWidget->currentWidget());
    return post && post->takesFiles();
}

void MainWindow::dropEvent(QDropEvent *e)
{
    _showDropTarget(false);
    // A move only, or a tab that does nothing with them: never confirmed (90.1).
    if (!e->possibleActions().testFlag(Qt::CopyAction) || !_currentTabTakesDrops())
        return e->ignore();
    e->setDropAction(Qt::CopyAction);
    e->accept();
    if (_ui->postTabWidget->currentWidget() == _autoPostTab)
        _autoPostTab->handleDropEvent(e);
    else if (PostingWidget *postWidget = qobject_cast<PostingWidget*>(_ui->postTabWidget->currentWidget()))
        postWidget->handleDropEvent(e);
}


void MainWindow::closeEvent(QCloseEvent *event)
{
    const auto shutdownHold = _ngPost->holdShutdown();
    // Persist the current window geometry so the next run reopens at the
    // same size/position (saveGeometry also captures the maximized state).
    QSettings guiSettings(guiSettingsFilePath(), QSettings::IniFormat);
    guiSettings.setValue(kMainWindowGeometryKey, saveGeometry());
    guiSettings.sync();
    // A column dragged in the last half second: its width has not been written
    // yet, and closing must not be what loses it.
    if (_historyColumnsSaveTimer && _historyColumnsSaveTimer->isActive())
    {
        _historyColumnsSaveTimer->stop();
        _saveHistoryColumns();
    }

    if (_keepingQueueForClose) {
        event->ignore(); // the queue is being saved: the window closes after
        return;
    }
    // Changes to queued posts first, before how the queue itself is closed.
    if (!_closeApproved && !_ngPost->isExiting()) {
        QList<QPointer<PostingWidget>> posts; // a tab may go while one is asked about
        for (PostingWidget *post : _postingWidgets())
            posts << post;
        for (const QPointer<PostingWidget> &post : std::as_const(posts))
            if (post && !_settleQueueEdits(post)) {
                event->ignore();
                return;
            }
    }
    // Already leaving (a stop signal, the end of the session): no question.
    const bool exiting = _ngPost->isExiting();
    if (exiting && !_ngPost->queueHasEntries())
        _ngPost->closeAllPostingJobs(); // what answering Yes did; a queue is kept
    // The queue engine's posts: kept for the next start, or cleared, as
    // QUEUE_KEEP_ON_CLOSE says or as asked (lot C7a.4).
    if (!_closeApproved && !exiting && _ngPost->queueHasEntries()) {
        event->ignore();
        const QString choice = _askHowToCloseWithQueue();
        if (choice == QLatin1String("keep"))
            _keepQueueThenClose();
        else if (choice == QLatin1String("clear"))
            _clearQueueThenClose();
        return;
    }
    if (!_closeApproved && !exiting && _ngPost->hasPostingJobs()) {
        int res = QMessageBox::question(this,
                                        tr("close while still posting?"),
                                        tr("ngPost is currently posting.\nAre you sure you want to quit?"),
                                        QMessageBox::Yes,
                                        QMessageBox::No);
        if (res == QMessageBox::Yes && _ngPost->queueHasEntries()) {
            // Nothing is lost: the window waits until the queue is kept.
            event->ignore();
            _keepQueueThenClose();
            return;
        }
        if (res == QMessageBox::Yes)
        {
            _ngPost->closeAllPostingJobs();
            event->accept();
        }
        else
        {
            event->ignore();
            return;
        }
    } else
        event->accept();

    // Take any field still mid-edit (focus still in it means editingFinished
    // never fired) so nothing typed just before closing is silently lost; what
    // is not valid leaves the last valid value.
    takeSettings();
    _ngPost->saveConfig();

    // Phase 3 — tear down the VPN here, while the event loop is still
    // alive (waitForFinished needs it). If we let ~VpnManager handle it
    // in the destructor chain, the event loop is already gone and the
    // helper script doesn't get the EOF signal in time, leaving an
    // orphan tunnel that gets detected as "stale state" on next launch.
    if (VpnManager *vpn = _ngPost->vpnManager()) {
        if (vpn->state() == VpnManager::State::Connected
            || vpn->state() == VpnManager::State::Starting
            || vpn->state() == VpnManager::State::Reconnecting) {
            vpn->stop();
            // Spin the event loop briefly so the helper's stdin closure is
            // processed and its trap can run cleanup.
            QElapsedTimer t; t.start();
            while (vpn->state() != VpnManager::State::Disabled
                   && t.elapsed() < 5000) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
            }
        }
    }
}

void MainWindow::_onStopAll()
{
    queue::PostQueue *queue = _ngPost->postQueue();
    if (!queue || !_ngPost->queueHasEntries()) {
        _ngPost->cancelAllPostingJobs(); // as it always did
        return;
    }
    // The queue engine's: what to stop is said, pausing first (D11, lot C7a.5).
    const auto hold = std::make_optional(_ngPost->holdShutdown());
    // Named, not pointed to: the box runs an event loop, where the post being
    // sent may end and leave the queue.
    const queue::QueueEntry *active = queue->activeEntry();
    const qint64 activeId = active ? active->postId : 0;
    const QString activeRun = active ? active->runId : QString();
    const QString activeName = active ? active->name : QString();
    QMessageBox box(QMessageBox::Question,
                    tr("Stop"),
                    tr("What should stop?"),
                    QMessageBox::Cancel,
                    this);
    box.setObjectName(QStringLiteral("queueStopBox"));
    box.setInformativeText(tr("Pausing keeps every post where it is; the queue goes on when "
                              "resumed."));
    QPushButton *pause = box.addButton(tr("Pause the queue"), QMessageBox::AcceptRole);
    pause->setObjectName(QStringLiteral("pause"));
    QPushButton *stopActive = nullptr;
    if (activeId) {
        stopActive = box.addButton(tr("Stop the post being sent"), QMessageBox::ActionRole);
        stopActive->setObjectName(QStringLiteral("stopActive"));
        stopActive->setToolTip(
            tr("%1 stops; it stays resumable from the history.").arg(activeName));
    }
    QPushButton *clear = box.addButton(tr("Clear the queue…"), QMessageBox::DestructiveRole);
    clear->setObjectName(QStringLiteral("clear"));
    box.setDefaultButton(pause);
    box.exec();
    if (box.clickedButton() == pause)
        _ngPost->pause();
    else if (stopActive && box.clickedButton() == stopActive) {
        // Only the post the box named, and only while it is still the one sent.
        const queue::QueueEntry *now = queue->activeEntry();
        if (!now || now->postId != activeId || now->runId != activeRun) {
            QMessageBox::information(
                this,
                tr("Stop"),
                tr("%1 is no longer the post being sent: nothing was stopped.").arg(activeName));
            return;
        }
        const queue::QueueCommandResult result = queue->remove({ activeId },
                                                               queue::RemovePolicy::Default,
                                                               queue->view());
        if (!result.ok())
            QMessageBox::warning(
                this,
                tr("Stop"),
                tr("The post being sent could not be stopped (%1).").arg(result.errorCode));
    } else if (box.clickedButton() == clear)
        _confirmClearQueue();
}

QSet<qint64> MainWindow::_queuedPostIds() const
{
    QSet<qint64> ids;
    if (const queue::PostQueue *queue = _ngPost->postQueue())
        for (const queue::QueueEntry &entry : queue->snapshot())
            ids.insert(entry.postId);
    return ids;
}

bool MainWindow::_queueGrewSince(const QSet<qint64> &shown) const
{
    QSet<qint64> now = _queuedPostIds();
    return !now.subtract(shown).isEmpty();
}

void MainWindow::_confirmClearQueue()
{
    const auto hold = std::make_optional(_ngPost->holdShutdown());
    // What is cleared is what was shown: posts queued while the box was open
    // are asked about again (review 66d.2).
    QSet<qint64> shown = _queuedPostIds();
    for (;;) {
        QMessageBox box(QMessageBox::Warning,
                        tr("Clear the queue"),
                        tr("Take the %1 posts out of the queue?").arg(shown.size()),
                        QMessageBox::Cancel,
                        this);
        box.setObjectName(QStringLiteral("queueStopClearBox"));
        box.setInformativeText(tr("The post being sent stops; whatever was already sent stays "
                                  "resumable from the history. Prepared archives go as each "
                                  "post's \"Keep Archives\" says."));
        QPushButton *clear = box.addButton(tr("Clear"), QMessageBox::DestructiveRole);
        clear->setObjectName(QStringLiteral("clear"));
        box.exec();
        if (box.clickedButton() != clear)
            return;
        if (!_queueGrewSince(shown))
            break;
        shown = _queuedPostIds();
    }
    _ngPost->cancelAllPostingJobs();
}

QString MainWindow::_askHowToCloseWithQueue()
{
    QString policy = _ngPost->queueKeepOnClose();
    if (policy != QLatin1String("ask"))
        return policy;
    // Cleared is what was shown: posts queued while the box was open are
    // asked about again (review 66d.2).
    QSet<qint64> shown;
    QString choice;
    do {
        shown = _queuedPostIds();
        choice = _askHowToCloseWith(static_cast<int>(shown.size()));
    } while (choice == QLatin1String("clear") && _queueGrewSince(shown));
    return choice;
}

QString MainWindow::_askHowToCloseWith(int total)
{
    const queue::PostQueue *queue = _ngPost->postQueue();
    const bool sending = queue->activeEntry() != nullptr;
    QMessageBox box(QMessageBox::Question,
                    tr("Quit ngPost?"),
                    tr("Quit ngPost?"),
                    QMessageBox::NoButton,
                    this);
    box.setObjectName(QStringLiteral("queueCloseBox"));
    box.setInformativeText(sending
                               ? tr("1 post is being sent and %1 others are queued.").arg(total - 1)
                               : tr("%1 posts are queued.").arg(total));
    QPushButton *keep = box.addButton(tr("Keep the queue and quit"), QMessageBox::AcceptRole);
    QPushButton *clear = box.addButton(tr("Clear the queue and quit"),
                                       QMessageBox::DestructiveRole);
    box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(keep);
    box.exec();
    if (box.clickedButton() == keep)
        return QStringLiteral("keep");
    if (box.clickedButton() == clear)
        return QStringLiteral("clear");
    return {};
}

void MainWindow::_clearQueueThenClose()
{
    // Every post stopped or taken out (those that sent something stay
    // resumable from the history), then the window goes.
    _keepingQueueForClose = true;
    centralWidget()->setEnabled(false);
    statusBar()->showMessage(tr("Clearing the queue before closing..."));
    auto hold = std::make_shared<decltype(_ngPost->holdShutdown())>(_ngPost->holdShutdown());
    auto watch = std::make_shared<QMetaObject::Connection>();
    auto settled = std::make_shared<bool>(false);
    const auto check = [this, hold, watch, settled] {
        // Clearing until the cancel says it is over, done or refused: a post
        // it could not take out never keeps the window waiting (review 66d.3).
        if (*settled || (_ngPost->isCancelingAll() && !_ngPost->queueTechnicallyPaused()))
            return; // still clearing, or already settled
        *settled = true;
        disconnect(*watch);
        _keepingQueueForClose = false;
        centralWidget()->setEnabled(true);
        statusBar()->clearMessage();
        if (!_ngPost->queueHasEntries()) {
            _closeApproved = true;
            // Once the close event that asked is over (review 66d.4).
            QTimer::singleShot(0, this, &MainWindow::close);
            return;
        }
        QMessageBox::warning(this,
                             tr("Queue not cleared"),
                             tr("The queue could not be cleared, so ngPost stays open.\n"
                                "The log tells why; resuming the posts tries again."));
    };
    *watch = connect(_ngPost, &NgPost::postingStateChanged, this, check);
    _ngPost->cancelAllPostingJobs();
    check();
}

void MainWindow::_keepQueueThenClose()
{
    _keepingQueueForClose = true;
    centralWidget()->setEnabled(false);
    statusBar()->showMessage(tr("Saving the queue before closing..."));
    auto hold = std::make_shared<decltype(_ngPost->holdShutdown())>(_ngPost->holdShutdown());
    connect(_ngPost, &NgPost::queueClosed, this, [this, hold](bool ok) {
        _keepingQueueForClose = false;
        centralWidget()->setEnabled(true);
        statusBar()->clearMessage();
        if (ok) {
            _closeApproved = true;
            QTimer::singleShot(0, this, &MainWindow::close); // after the close event that asked
            return;
        }
        QMessageBox::warning(this,
                             tr("Queue not saved"),
                             tr("The queue could not be saved, so ngPost stays open.\n"
                                "The log tells why; resuming the posts tries again."));
    }, Qt::SingleShotConnection);
    _ngPost->closeQueueKeeping();
}

void MainWindow::changeEvent(QEvent *event)
{
    QMainWindow::changeEvent(event);
    if (event->type() == QEvent::StyleChange)
        QTimer::singleShot(0, this, &MainWindow::_configureWaylandSplitters);
    if (!_ngPost || !_postAllButton)
        return;
    if (event->type() == QEvent::LanguageChange)
        _retranslate();
    if (event->type() == QEvent::PaletteChange) {
        // A system switch, in auto: the style sheets read the palette anew,
        // once the whole application has taken it. Polished, they tell of a
        // palette in turn: polishing again for that one would never end.
        if (!_repolishPending && !_repolishing) {
            _repolishPending = true;
            QTimer::singleShot(0, this, [this] {
                _repolishPending = false;
                const QScopedValueRollback repolishing(_repolishing, true);
                uitheme::repolishStyleSheets();
            });
        }
        _refreshThemeButton();
        _refreshPostingControls();
        _refreshNewQuickTab();
        if (_autoPostTab)
            _autoPostTab->refreshPendingColors();
        _historyStale = true; // its states and its charts have the colours of the theme
        _refreshHistoryIfStale();
    }
}

void MainWindow::_retranslate()
{
    QTabBar *tabBar = _ui->postTabWidget->tabBar();
    qDebug() << "MainWindow::changeEvent";
    _ui->retranslateUi(this);
    _retranslateSettings();
    updatePostAllButton();
    _retranslateShell();
    if (_zoomBtn)
        _zoomBtn->setToolTip(tr("UI Zoom: %1% (Click to adjust)").arg(_ngPost->uiZoom()));
    _refreshThemeButton();

    const int quick = _fixedTab(FixedTab::Quick);
    for (PostingWidget *post : _postingWidgets())
        _refreshTabTitle(post);
    tabBar->setTabToolTip(quick, tr("Default %1").arg(_ngPost->quickJobName()));
    tabBar->setTabText(_fixedTab(FixedTab::Auto), _ngPost->folderMonitoringName());
    tabBar->setTabToolTip(_fixedTab(FixedTab::Auto), _ngPost->folderMonitoringName());
    tabBar->setTabText(_fixedTab(FixedTab::History), tr("History"));
    tabBar->setTabToolTip(_fixedTab(FixedTab::History),
                          tr("Post history, statistics and resume center"));
    _refreshNewQuickTab();

    refreshJobLabel();

    _quickJobTab->retranslate();
    _autoPostTab->retranslate();
    for (int i = _fixedTab(FixedTab::FirstPost); i < _ui->postTabWidget->count(); ++i)
        if (PostingWidget *postWidget = _getPostWidget(i))
            postWidget->retranslate();
    // Out of the bar, a queued post's tab comes back in today's language.
    for (const QPointer<PostingWidget> &post : std::as_const(_tabsOutOfBar))
        if (post)
            post->retranslate();
    _retranslateQueueTab();
    _retranslateHistoryTab();
}


void MainWindow::onTabContextMenu(const QPoint &point)
{
//    qDebug() << "MainWindow::onTabContextMenu: " << point;
    if (point.isNull())
        return;

    QMenu menu(tr("Quick Tabs Menu"), this);
    _fillTabContextMenu(menu, _ui->postTabWidget->tabBar()->tabAt(point));
    menu.exec(QCursor::pos());
}

void MainWindow::_fillTabContextMenu(QMenu &menu, int tabIndex)
{
    // Only the queue and the three fixed tabs can be the startup one: the
    // quick post tabs after them are created on the fly and gone by the next
    // launch. Ticked by identity: the same tab whatever its place.
    if (const int id = _startupIdOf(tabIndex); id >= 0) {
        QAction *startupAction = menu.addAction(tr("Open this tab on startup"));
        startupAction->setCheckable(true);
        startupAction->setChecked(_startupTabId == id);
        connect(startupAction, &QAction::triggered,
                this, [this, tabIndex]() { onToggleStartupTab(tabIndex); });
        menu.addSeparator();
    }

#if QT_VERSION >= QT_VERSION_CHECK(5, 6, 0)
    QAction *action = menu.addAction(QIcon(":/icons/clear.png"), tr("Close All finished Tabs"), this, &MainWindow::onCloseAllFinishedQuickTabs);
#else
    QAction *action = menu.addAction(QIcon(":/icons/clear.png"), tr("Close All finished Tabs"), this, SLOT(onCloseAllFinishedQuickTabs));
#endif
    action->setEnabled(hasFinishedPosts());
}

StartupTabBar *MainWindow::_startupTabBar() const
{
    return _ui->postTabWidget->startupTabBar();
}

int MainWindow::_fixedTab(FixedTab tab) const
{
    // Contiguous, after the queue tab: a new default Quick Post tab takes the
    // place of the one it replaces (_replaceDefaultQuickTab).
    return static_cast<int>(tab) + (_queueTab ? 1 : 0);
}

int MainWindow::_startupIdOf(int tabIndex) const
{
    if (tabIndex < 0)
        return -1;
    if (tabIndex == _ui->postTabWidget->indexOf(_startupQueueTab())) // -1 for none
        return kQueueStartupId;
    if (tabIndex == _fixedTab(FixedTab::Quick))
        return kQuickStartupId;
    if (tabIndex == _fixedTab(FixedTab::Auto))
        return kAutoStartupId;
    return tabIndex == _fixedTab(FixedTab::History) ? kHistoryStartupId : -1;
}

int MainWindow::_startupTabIndex() const
{
    switch (_startupTabId) {
    case kQuickStartupId: return _fixedTab(FixedTab::Quick);
    case kAutoStartupId: return _fixedTab(FixedTab::Auto);
    case kHistoryStartupId: return _fixedTab(FixedTab::History);
    case kQueueStartupId: return _ui->postTabWidget->indexOf(_startupQueueTab());
    default: return -1;
    }
}

QWidget *MainWindow::_startupQueueTab() const
{
    return (_ngPost && _ngPost->queueEngineEnabled()) ? _queueTab : nullptr;
}

void MainWindow::_applyStartupTab()
{
    // The queue tab picked, without the queue engine: the quick post tab,
    // unbolded; the setting stays for when the engine is back (design 154).
    const int index = _startupTabIndex();
    _startupTabBar()->setStartupTab(index);
    _ui->postTabWidget->setCurrentIndex(index < 0 ? _fixedTab(FixedTab::Quick) : index);
}

void MainWindow::onToggleStartupTab(int tabIndex)
{
    const int id = _startupIdOf(tabIndex);
    if (id < 0)
        return;

    // Picking the tab that already opens at startup takes the setting away:
    // back to nothing chosen, which is the quick post tab again.
    _setStartupTab(_startupTabId == id ? -1 : id);
}

void MainWindow::_setStartupTab(int id)
{
    _startupTabId = id;

    QSettings guiSettings(guiSettingsFilePath(), QSettings::IniFormat);
    if (_startupTabId < 0)
        guiSettings.remove(kStartupTabKey);
    else
        guiSettings.setValue(kStartupTabKey, _startupTabId);
    guiSettings.sync(); // saved now, not when ngPost is closed

    // The bold moves at once; the tick is read from _startupTabId the next
    // time the menu is opened, so it follows on its own.
    _startupTabBar()->setStartupTab(_startupTabIndex());
    _refreshStartupMark();
    _showStartPages();
}

void MainWindow::_showStartPages()
{
    if (!_settings)
        return;
    QList<std::pair<QString, int>> pages;
    if (_startupQueueTab())
        pages << std::pair(tr("Queue"), kQueueStartupId);
    pages << std::pair(tr("Post", "verb"), kQuickStartupId)
          << std::pair(NgPost::folderMonitoringName(), kAutoStartupId)
          << std::pair(tr("History"), kHistoryStartupId);
    // Nothing picked, or the queue without its engine: the posts.
    const bool known = std::any_of(pages.cbegin(), pages.cend(), [this](const auto &page) {
        return page.second == _startupTabId;
    });
    _settings->showStartPages(pages, known ? _startupTabId : kQuickStartupId);
}

bool MainWindow::hasUnsubmittedPosts() const
{
    // Post All needs no flag here: while one of its dialogs is open, that tab
    // and the ones after it are still submittable.
    for (const auto *post : _postingWidgets())
        if (post->canSubmit())
            return true;
    return false;
}

QList<PostingWidget *> MainWindow::_postingWidgets() const
{
    QList<PostingWidget *> posts;
    for (int i = 0; i < _ui->postTabWidget->count(); ++i)
        if (auto *post = qobject_cast<PostingWidget *>(_ui->postTabWidget->widget(i)))
            posts << post;
    return posts;
}

void MainWindow::_connectPostingWidget(PostingWidget *post)
{
    connect(post, &PostingWidget::dialogsEnded, this, [this, post] { closeTab(post); });
    // Re-evaluate after the tab or list change has settled, including the
    // default tab being emptied and tabs removed by either close path.
    // ~MainWindow() disconnects every PostingWidget from this first.
    const auto changed = [this] {
        updatePostAllButton();
        _ngPost->requestShutdownRecheck();
    };
    connect(post, &PostingWidget::submissionEligibilityChanged, this, changed);
    connect(post, &PostingWidget::nameChanged, this, [this, post] {
        _refreshTabTitle(post);
        _refreshPage();
    });
    connect(post, &QObject::destroyed, this, changed);
}

bool MainWindow::hasFinishedPosts() const
{
    // Closable post tabs are the ones after the fixed tabs.
    for (int idx = _fixedTab(FixedTab::FirstPost); idx < _ui->postTabWidget->count(); ++idx) {
        PostingWidget *postWidget = _getPostWidget(idx);
        if (postWidget && postWidget->isPostingFinished())
            return true;
    }
    return false;
}

void MainWindow::onCloseAllFinishedQuickTabs()
{
    // go backwards as we may delete the current tab ;)
    for (int idx = _ui->postTabWidget->count() - 1; idx >= _fixedTab(FixedTab::FirstPost); --idx) {
        PostingWidget *postWidget = _getPostWidget(idx);
        if (postWidget && postWidget->isPostingFinished())
            onCloseJob(idx);
    }
}

void MainWindow::onNewVersionAvailable(const QString &tag, const QString &notes, const QUrl &releasePage)
{
    if (!_ngPost->updateChecker())
        return;
    _updateTag = tag;
    _updateNotes = notes;
    _updateReleasePage = releasePage;
    // Between two popups, and after "Later", the status-bar link keeps the
    // update visible and reopens the popup.
    _showUpdateLink();
    // Asked for by choosing a channel: at once, whenever the last popup was.
    const bool due = claimUpdatePrompt();
    if (std::exchange(_updateChannelAsked, false) || due)
        _promptUpdate();
}

//! Where ngPost cannot replace itself (AppImage, source build, Setup install),
//! the popup is the same, but its button opens the release page instead.
void MainWindow::_promptUpdate()
{
    UpdateChecker *uc = _ngPost->updateChecker();
    if (!uc || _updateTag.isEmpty() || _promptingUpdate)
        return;
    const QString shown = _updateTag;
    const bool install = uc->canInstallAutomatically();
    const QUrl releasePage = _updateReleasePage;
    const auto shutdownHold = _ngPost->holdShutdown();
    const std::unique_ptr<QDialog> dialog(
        _createUpdateDialog(_updateTag, _updateNotes, releasePage, install));
    _promptingUpdate = true;
    const bool accepted = dialog->exec() == QDialog::Accepted;
    _promptingUpdate = false;
    if (!accepted)
        return;
    // A check ended while the popup was open: what it showed is not what
    // would be installed any more.
    if (_updateTag != shown) {
        _promptUpdate();
        return;
    }
    if (install)
        _downloadUpdate(uc);
    else
        QDesktopServices::openUrl(releasePage);
}

//! The update popup: a link to the release page -- all a release published
//! without notes offers -- and the release notes in full, folded at first.
QDialog *MainWindow::_createUpdateDialog(const QString &tag,
                                         const QString &notes,
                                         const QUrl &releasePage,
                                         bool install)
{
    auto *dialog = new QDialog(this);
    dialog->setObjectName(QStringLiteral("updateDialog"));
    const bool moves = UpdateChecker::offerFor(tag,
                                               UpdateChecker::buildTag(),
                                               _ngPost->updateChecker()->channel())
        == UpdateChecker::Offer::ChannelSwitch;
    dialog->setWindowTitle(moves ? tr("Update channel") : tr("New version available"));
    dialog->setMinimumWidth(QFontMetrics(font()).averageCharWidth() * 60);
    auto *layout = new QVBoxLayout(dialog);
    auto *header = new QLabel(_updateHeader(tag, releasePage), dialog);
    header->setObjectName(QStringLiteral("updateHeader"));
    header->setTextFormat(Qt::RichText);
    header->setWordWrap(true);
    header->setOpenExternalLinks(true);
    layout->addWidget(header);
    if (!notes.trimmed().isEmpty())
        _addReleaseNotes(dialog, notes);

    auto *buttons = new QDialogButtonBox(dialog);
    buttons
        ->addButton(install ? tr("Install and Restart") : tr("Open Release Page"),
                    QDialogButtonBox::AcceptRole)
        ->setDefault(true);
    buttons->addButton(tr("Later"), QDialogButtonBox::RejectRole);
    connect(buttons, &QDialogButtonBox::accepted, dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    layout->addWidget(buttons);
    dialog->adjustSize();
    return dialog;
}

//! The release notes, folded under a link at first so the popup stays small.
//! Unfolding grows it to a screenful of notes; folding shrinks it back.
void MainWindow::_addReleaseNotes(QDialog *dialog, const QString &notes)
{
    const QFontMetrics metrics(font());
    // A link like the one above it -- its colour, underlined -- with an arrow the
    // style draws: fonts disagree on the shape and size of the arrow glyphs.
    auto *toggle = new QToolButton(dialog);
    toggle->setObjectName(QStringLiteral("updateNotesToggle"));
    toggle->setAutoRaise(true);
    toggle->setCursor(Qt::PointingHandCursor);
    toggle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    toggle->setIconSize(QSize(metrics.height(), metrics.height()) * 2 / 3);
    QPalette palette = toggle->palette();
    palette.setColor(QPalette::ButtonText, palette.color(QPalette::Link));
    toggle->setPalette(palette);
    QFont underlined = toggle->font();
    underlined.setUnderline(true);
    toggle->setFont(underlined);
    auto *browser = new QTextBrowser(dialog);
    browser->setObjectName(QStringLiteral("updateNotesBrowser"));
    // As plain as the popup around it: no frame, no background of its own.
    browser->setFrameShape(QFrame::NoFrame);
    browser->setStyleSheet(QStringLiteral("QTextBrowser { background: transparent; }"));
    // Raw HTML stays text, and only web links open: a relative one would
    // otherwise load a local file into the pane.
    browser->document()->setMarkdown(UpdateChecker::releaseNotesMarkdown(notes),
                                     QTextDocument::MarkdownFeatures(
                                         QTextDocument::MarkdownDialectGitHub
                                         | QTextDocument::MarkdownNoHTML));
    browser->moveCursor(QTextCursor::Start); // open on the top of the notes
    browser->setOpenLinks(false);
    connect(browser, &QTextBrowser::anchorClicked, browser, [](const QUrl &url) {
        if (url.scheme() == QLatin1String("https"))
            QDesktopServices::openUrl(url);
    });
    browser->setMinimumHeight(metrics.lineSpacing() * 12);
    dialog->layout()->addWidget(toggle);
    dialog->layout()->addWidget(browser);

    const auto fold = [dialog, toggle, browser, metrics](bool open) {
        toggle->setArrowType(open ? Qt::DownArrow : Qt::RightArrow);
        toggle->setText(open ? tr("Hide release notes") : tr("Show release notes"));
        const QPoint centre = dialog->frameGeometry().center();
        browser->setVisible(open);
        if (!dialog->isVisible())
            return; // folded from the start: sized by its builder, placed by Qt
        const QRect area = dialog->screen() ? dialog->screen()->availableGeometry() : QRect();
        if (open) {
            // A screenful of notes, within the screen the popup is on.
            QSize size(metrics.averageCharWidth() * 100, metrics.lineSpacing() * 36);
            if (area.isValid())
                size = size.boundedTo(area.size() * 0.8);
            dialog->resize(size.expandedTo(dialog->minimumSizeHint()));
        } else {
            dialog->adjustSize();
        }
        // Grow and shrink about its centre, so folding puts it back in place,
        // without leaving the screen.
        QRect frame = dialog->frameGeometry();
        frame.moveCenter(centre);
        if (area.isValid())
            frame.moveTopLeft({ qBound(area.left(), frame.left(), area.right() - frame.width()),
                                qBound(area.top(), frame.top(), area.bottom() - frame.height()) });
        dialog->move(frame.topLeft());
    };
    // Not checkable: a checked button is filled in by some styles (Windows 11).
    connect(toggle, &QToolButton::clicked, dialog, [fold, browser] { fold(browser->isHidden()); });
    fold(false);
}

void MainWindow::_showUpdateLink()
{
    auto *label = statusBar()->findChild<QLabel *>(QStringLiteral("updateAvailableLabel"));
    if (!label) {
        label = new QLabel(statusBar());
        label->setObjectName(QStringLiteral("updateAvailableLabel"));
        label->setTextFormat(Qt::RichText);
        label->setTextInteractionFlags(Qt::TextBrowserInteraction);
        connect(label, &QLabel::linkActivated, this, &MainWindow::_promptUpdate);
        // After what is being sent, which is not one of the permanent items.
        statusBar()->insertPermanentWidget(1, label);
    }
    const QString text = tr("Update available: %1").arg(_updateTag);
    label->setText(QStringLiteral("<a href=\"%1\" style=\"color: #ff5252;\">%2</a>")
                       .arg(_updateReleasePage.toString().toHtmlEscaped(), text.toHtmlEscaped()));
    label->show();
}

void MainWindow::_downloadUpdate(UpdateChecker *uc)
{
    auto *progress = new QProgressDialog(tr("Downloading update..."), tr("Cancel"), 0, 100, this);
    auto progressHold = std::make_shared<decltype(_ngPost->holdShutdown())>(
        _ngPost->holdShutdown());
    connect(progress, &QObject::destroyed, this, [progressHold] {});
    progress->setWindowModality(Qt::WindowModal);
    progress->setAttribute(Qt::WA_DeleteOnClose);
    progress->setAutoClose(false);
    progress->setAutoReset(false);
    progress->setMinimumDuration(0);
    progress->setValue(0);

    connect(uc, &UpdateChecker::downloadProgress, progress,
            [progress](qint64 received, qint64 total) {
                if (total > 0)
                {
                    progress->setMaximum(static_cast<int>(total));
                    progress->setValue(static_cast<int>(received));
                }
            });
    connect(uc, &UpdateChecker::installStarting, progress, [uc, progress] {
        // closeEvent emits canceled too. A successful handoff is not a cancel.
        disconnect(progress, nullptr, uc, nullptr);
        progress->close();
    });
    connect(uc, &UpdateChecker::downloadFailed, progress,
            [this, uc, progress](const QString &msg) {
                disconnect(progress, nullptr, uc, nullptr);
                progress->close();
                const auto shutdownHold = _ngPost->holdShutdown();
                QMessageBox::warning(this, tr("Update failed"), msg);
            });
    connect(progress, &QProgressDialog::canceled, uc, &UpdateChecker::cancelDownload);
    connect(progress, &QProgressDialog::canceled, progress, &QObject::deleteLater);

    uc->startDownloadAndInstall();
}


//! Hide every VPN affordance where the platform has no VPN integration.
//!
//! Idempotent and called from each of the three places that bring one of these
//! widgets into existence -- the constructor for the button and the label, and
//! both table-population paths for the column -- because there is no single
//! moment when all three exist. Hiding rather than removing keeps the column
//! indices aligned with sServerListHeaders, and keeps a useVpn flag written on
//! another platform intact in the user's configuration file.
QString MainWindow::fixedArchivePassword() const
{
    return _ngPost->_rarPassFixed;
}

bool MainWindow::_isPostingQueueRunning() const
{
    if (_ngPost && (_ngPost->hasPostingJobs() || _ngPost->isPosting()))
        return true;
    for (const auto *post : _postingWidgets()) {
        if (post && post->isPosting())
            return true;
    }
    return false;
}

uint MainWindow::_nextQuickJobNumber()
{
    // Never a number in use: the tabs in the bar or out of it, and the queue's
    // posts that show theirs, restored ones included (lot C7a.6). The default
    // tab a queued post left may already be past 1.
    uint inUse = 1;
    for (const auto *post : _postingWidgets())
        inUse = qMax(inUse, post->jobNumber());
    for (const PostingWidget *post : std::as_const(_tabsOutOfBar))
        if (post)
            inUse = qMax(inUse, post->jobNumber());
    if (_ngPost && _ngPost->postQueue())
        for (const queue::QueueEntry &entry : _ngPost->postQueue()->snapshot())
            inUse = qMax(inUse, static_cast<uint>(qMax(0, entry.tabNumber)));
    const bool canReset = !_isPostingQueueRunning() && _postingWidgets().size() <= 1;
    _highestQuickJobNumber = canReset ? inUse : qMax(_highestQuickJobNumber, inUse);
    return ++_highestQuickJobNumber;
}

PostingWidget *MainWindow::addNewQuickTab(const QFileInfoList &files)
{
    PostingWidget *newPostingWidget = new PostingWidget(_ngPost, this, _nextQuickJobNumber());
    newPostingWidget->init();
    if (_ngPost->uiZoom() != 100)
        _scaleWidgetChildren(newPostingWidget, _ngPost->uiZoom() / 100.0);
    _connectPostingWidget(newPostingWidget);
    _insertQuickTab(newPostingWidget);

    for (const QFileInfo &file : files)
        newPostingWidget->addPath(file.absoluteFilePath(), 0, file.isDir());

    updatePostAllButton();
    return newPostingWidget;
}

bool MainWindow::_startResumePost(qint64 postId, bool askConfirmation)
{
    if (!postId || !_ngPost)
        return false;

    const auto shutdownHold = _ngPost->holdShutdown();
    if (askConfirmation) {
        const int res = QMessageBox::question(
            this,
            tr("Resume post"),
            tr("Resume posting for this post?\nOnly missing or failed articles will be re-sent."),
            QMessageBox::Yes,
            QMessageBox::No);
        if (res != QMessageBox::Yes)
            return false;
    }

    PostingWidget *widget = addNewQuickTab();
    _ui->postTabWidget->setCurrentWidget(widget);

    QString err;
    if (!_ngPost->resumePostGui(postId, widget, &err)) {
        closeTab(widget);
        QMessageBox::warning(this,
                             tr("Resume failed"),
                             err.isEmpty()
                                 ? tr("This post could not be resumed.")
                                 : tr("This post could not be resumed:\n%1").arg(err));
        return false;
    }

    // The queue runs it: its tab leaves the bar (D12, lot C7a.6).
    if (widget->queuedPostId())
        detachQueuedTab(widget, widget->queuedPostId());
    _refreshHistoryViews();
    return true;
}

void MainWindow::setTab(QWidget *postWidget)
{
    int nbJob = _ui->postTabWidget->count();
    for (int i = 0 ; i < nbJob ; ++i)
    {
        if (_ui->postTabWidget->widget(i) == postWidget)
        {
            _ui->postTabWidget->setCurrentIndex(i);
            break;
        }
    }
}

void MainWindow::clearJobTab(QWidget *postWidget)
{
    if (postWidget) {
        postWidget->setProperty(kTabIconProperty, QVariant());
        postWidget->setProperty(kTabToolTipProperty, QVariant());
    }
    const int index = _ui->postTabWidget->indexOf(postWidget);
    if (index < 0)
        return;
    auto *bar = _ui->postTabWidget->tabBar();
    bar->setTabToolTip(index, "");
    bar->setTabTextColor(index, palette().color(QPalette::WindowText));
    bar->setTabIcon(index, QIcon());
}

void MainWindow::updateJobTab(QWidget *postWidget, const QColor &color, const QIcon &icon, const QString &tooltip)
{
    // Kept on the tab's widget: out of the bar, it comes back as it was (C7a.6).
    if (postWidget && !icon.isNull())
        postWidget->setProperty(kTabIconProperty, QVariant::fromValue(icon));
    if (postWidget && !tooltip.isEmpty())
        postWidget->setProperty(kTabToolTipProperty, tooltip);
    const int index = _ui->postTabWidget->indexOf(postWidget);
    if (index < 0)
        return;
    auto *bar = _ui->postTabWidget->tabBar();
    auto *post = qobject_cast<PostingWidget *>(postWidget);
    if (!tooltip.isEmpty())
        bar->setTabToolTip(index, tooltip);
    bar->setTabTextColor(index, post ? post->postingTextColor() : color);
    if (!icon.isNull())
        bar->setTabIcon(index, icon);
}

bool MainWindow::isDarkMode() const
{
    return palette().color(QPalette::Window).lightness() < 128;
}

QColor MainWindow::pendingColor() const
{
    return pendingColor(isDarkMode());
}

QIcon MainWindow::pendingIcon() const
{
    return pendingIcon(isDarkMode());
}

QString MainWindow::pendingIconPath(bool dark)
{
    return dark ? sPendingLightIcon : sPendingIcon;
}

QColor MainWindow::pendingColor(bool dark)
{
    return dark ? QColor(0x66, 0xAA, 0xFF) : sPendingColor;
}

QIcon MainWindow::pendingIcon(bool dark)
{
    return QIcon(pendingIconPath(dark));
}

PostingWidget *MainWindow::_getPostWidget(int tabIndex) const
{
    if (tabIndex >= _fixedTab(FixedTab::FirstPost) && tabIndex < _ui->postTabWidget->count())
        return qobject_cast<PostingWidget*>(_ui->postTabWidget->widget(tabIndex));
    else
        return nullptr;
}

int MainWindow::_getPostWidgetIndex(PostingWidget *postWidget) const
{
    int nbJob = _ui->postTabWidget->count();
    for (int i = _fixedTab(FixedTab::FirstPost); i < nbJob; ++i) {
        if (_ui->postTabWidget->widget(i) == postWidget)
            return i;
    }
    return 0;
}


void MainWindow::onDebugToggled(bool checked)
{
#ifdef __DEBUG__
    qDebug() << "Debug mode: " << checked;
#endif
    if (checked)
    {
        if (!_ui->debugSB->value())
            _ui->debugSB->setValue(1);
        _ngPost->setDebug(static_cast<ushort>(_ui->debugSB->value()));
    }
    else
        _ngPost->setDebug(0);
    _ui->debugSB->setEnabled(checked);
    _applyLogCapacity(checked ? _ui->debugSB->value() : 0);
}

void MainWindow::onDebugValue(int value)
{
    _ngPost->setDebug(static_cast<ushort>(value));
    _applyLogCapacity(value);
}


void MainWindow::onPar2Settings()
{
    auto *post = qobject_cast<PostingWidget *>(_ui->postTabWidget->currentWidget());
    const auto *compress = post ? post->findChild<QCheckBox *>(QStringLiteral("compressCB")) : nullptr;
    Par2SettingsDialog dialog(_ngPost, post ? post->previewFiles() : QFileInfoList{},
                              compress && compress->isChecked(),
                              post && post->hasPar2PercentageOverride(), this);
    dialog.exec();
}

void MainWindow::_buildPostingControls()
{
    auto *controls = new QWidget(_ui->postTabWidget);
    auto *layout = new QHBoxLayout(controls);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(8);

    // After the last tab, where neither a full bar nor its scrolling hides it.
    _newQuickTabAction = new QAction(tr("New"), this);
    // Not QKeySequence::AddTab: under KDE its first binding is Ctrl+Shift+N.
    _newQuickTabAction->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_T));
    _newQuickTabButton = new QToolButton(_ui->postTabWidget);
    _newQuickTabButton->setObjectName(QStringLiteral("newQuickTabButton"));
    _newQuickTabButton->setDefaultAction(_newQuickTabAction);
    _newQuickTabButton->setCursor(Qt::PointingHandCursor);
    uitheme::setLook(_newQuickTabButton, "flat");
    _ui->postTabWidget->setTrailingButton(_newQuickTabButton);
    connect(_newQuickTabAction, &QAction::triggered, this, &MainWindow::onNewQuickTab);
    addAction(_newQuickTabAction); // its shortcut answers from every page of the rail
    _refreshNewQuickTab();

    _draftsMenuButton = new QPushButton(controls);
    _draftsMenuButton->setObjectName(QStringLiteral("draftsMenuButton"));
    _draftsMenuButton->setIcon(queueicons::inkIcon(queueicons::Glyph::Dots));
    _draftsMenuButton->setCursor(Qt::PointingHandCursor);
    uitheme::setLook(_draftsMenuButton, "flat");
    auto *menu = new QMenu(_draftsMenuButton);
    _closeAllAction = menu->addAction(QString(), this, &MainWindow::onCloseAllTabs);
    _closeAllAction->setObjectName(QStringLiteral("closeAllTabsAction"));
    _closeFinishedAction = menu->addAction(QString(),
                                           this,
                                           &MainWindow::onCloseAllFinishedQuickTabs);
    connect(menu, &QMenu::aboutToShow, this, &MainWindow::_refreshDraftsMenu);
    _draftsMenuButton->setMenu(menu);
    layout->addWidget(_draftsMenuButton);

    _postAllButton = new QPushButton(controls);
    _postAllButton->setObjectName(QStringLiteral("postAllTabsButton"));
    _postAllButton->setIcon(queueicons::inkIcon(queueicons::Glyph::List));
    layout->addWidget(_postAllButton);

    _ui->postTabWidget->setCornerWidget(controls, Qt::TopRightCorner);
    connect(_ngPost, &NgPost::postingStateChanged, this, &MainWindow::updatePostAllButton);
    connect(_ngPost, &NgPost::postingStateChanged, this, &MainWindow::refreshJobLabel);
    connect(_postAllButton, &QPushButton::clicked, this, &MainWindow::onPostAllTabs);
    connect(_ui->postTabWidget, &QTabWidget::currentChanged, this, [this] {
        updatePostAllButton();
        _refreshPage();
        _refreshHistoryIfStale();
    });
    connect(_ui->postTabWidget, &StartupTabWidget::tabsChanged, this, &MainWindow::_refreshPage);
    updatePostAllButton();
}

void MainWindow::_refreshDraftsMenu()
{
    _closeAllAction->setEnabled(!_ngPost->hasPostingJobs() && _hasTabsToReset());
    _closeFinishedAction->setEnabled(hasFinishedPosts());
}

void MainWindow::_refreshNewQuickTab()
{
    if (!_newQuickTabAction)
        return;
    _newQuickTabAction->setText(tr("New"));
    _newQuickTabAction->setToolTip(
        tr("New tab (%1)\nor double-click the empty part of the tab bar")
            .arg(_newQuickTabAction->shortcut().toString(QKeySequence::NativeText)));
    _newQuickTabAction->setIcon(queueicons::inkIcon(queueicons::Glyph::Plus));
}

void MainWindow::updatePostAllButton()
{
    if (!_postAllButton)
        return;
    int tabs = 0, ready = 0;
    for (const auto *post : _postingWidgets()) {
        ++tabs;
        ready += post->canSubmit();
    }
    _postAllButton->setText(_ngPost->queueEngineEnabled() ? tr("Queue them all (%1)").arg(ready)
                                                          : tr("Post them all (%1)").arg(ready));
    _postAllButton->setVisible(tabs > 1);
    _postAllButton->setToolTip(tr("Submit %1 prepared posts in tab order. Empty, finished, queued and active posts are skipped. Requires at least two posting tabs.").arg(ready));
    _postAllButton->setEnabled(!_submittingAll && !_ngPost->_cancelingAll && tabs > 1 && ready > 0);
    _refreshPostingControls();
}

void MainWindow::onPostAllTabs()
{
    if (_submittingAll || !_postAllButton || !_postAllButton->isEnabled())
        return;
    {
        QScopedValueRollback<bool> guard(_submittingAll, true);
        updatePostAllButton();
        // Taken before the question: a stop while it is open counts (94.1),
        // and only the tabs ready at the click are Post All's (95.1).
        const quint64 generation = _ngPost->_postingCancelGeneration;
        const PreparedTabs posts = _preparedTabs();
        const PostAllRestore restore = _askRestoredQueueForPostAll();
        if (restore != PostAllRestore::Cancel) // Cancel: nothing posted, nothing resumed
            _submitPreparedTabs(posts, restore, generation);
    }
    updatePostAllButton();
}

MainWindow::PostAllRestore MainWindow::_askRestoredQueueForPostAll()
{
    // Asked once for all the tabs; a single Post is queued and says so (79.6).
    if (!_ngPost->queuePausedByRestoration())
        return PostAllRestore::NotAsked;
    const auto hold = _ngPost->holdShutdown();
    QMessageBox box(QMessageBox::Question,
                    tr("The restored queue is paused"),
                    tr("Posts left by an earlier session wait in the queue, which is paused.\n"
                       "Resume it and post all the tabs, or add them to the queue while it "
                       "stays paused?"),
                    QMessageBox::NoButton,
                    this);
    box.setObjectName(QStringLiteral("postAllRestoredBox"));
    QPushButton *resume = box.addButton(tr("Resume and post all"), QMessageBox::AcceptRole);
    QPushButton *keep = box.addButton(tr("Queue them, keeping the pause"), QMessageBox::ActionRole);
    box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(keep); // nothing starts that was not asked for
    box.exec();
    if (box.clickedButton() == resume)
        return PostAllRestore::Resume;
    return box.clickedButton() == keep ? PostAllRestore::KeepPaused : PostAllRestore::Cancel;
}

MainWindow::PreparedTabs MainWindow::_preparedTabs()
{
    PreparedTabs posts; // each with its name, kept for the summary
    for (auto *post : _postingWidgets())
        if (post->canSubmit())
            posts.append(
                { post, QString("%1 #%2").arg(NgPost::quickJobName()).arg(post->displayNumber()) });
    return posts;
}

void MainWindow::_submitPreparedTabs(const PreparedTabs &posts,
                                     PostAllRestore restore,
                                     quint64 generation)
{
    // Show the first post at once: the queue only switches tabs when it moves
    // on to the next job, so the first one would stay out of view until then.
    if (!posts.isEmpty())
        _ui->postTabWidget->setCurrentWidget(posts.first().first);
    takeSettings();
    // In tab order, each on its own: one refused never undoes another (79.7).
    PostAllSummary summary;
    for (const auto &[post, name] : std::as_const(posts)) {
        // Stopped before its turn, or during one of its questions: not handled.
        const bool stopped = generation != _ngPost->_postingCancelGeneration;
        if (!stopped && (!post || !post->canSubmit())) {
            summary.untouched.append({ name, tr("its tab changed meanwhile") });
            continue;
        }
        const PostingWidget::Submission submitted = stopped
            ? PostingWidget::Submission{ false, {}, true }
            : post->postFiles(false);
        if (submitted.admitted)
            ++summary.admitted;
        else if (submitted.stopped)
            summary.untouched.append({ name, tr("every post was stopped") });
        else
            summary.refused.append({ name, submitted.why });
    }
    if (_ngPost->queueEngineEnabled())
        _logPostAllSummary(summary, restore);
    // Resumed once all are in, unless a stop came meanwhile: one that could
    // not be written leaves the queue paused with its posts, and resuming
    // would send them against it (review 96.1). A resume that fails says why
    // and leaves them queued.
    if (restore == PostAllRestore::Resume && generation == _ngPost->_postingCancelGeneration)
        _ngPost->resume();
}

void MainWindow::_logPostAllSummary(const PostAllSummary &summary, PostAllRestore restore) const
{
    log(tr("Post all tabs: %1 added to the queue, %2 refused, %3 not handled")
            .arg(summary.admitted)
            .arg(summary.refused.size())
            .arg(summary.untouched.size()));
    for (const auto &[name, why] : summary.refused)
        logError(tr("Not added to the queue (%1): %2")
                     .arg(name, why.isEmpty() ? tr("see the messages above") : why));
    for (const auto &[name, why] : summary.untouched)
        logError(tr("Not handled (%1): %2").arg(name, why));
    if (restore == PostAllRestore::KeepPaused && summary.admitted > 0)
        log(tr("The queue stays paused: resume it to send them."));
}

void MainWindow::_offerNzbPathToTabs(const QString &path)
{
    // Prepared tabs only: a queued, running, paused or finished post keeps
    // the nzb it was started with.
    QList<QPointer<PostingWidget>> posts;
    for (auto *post : _postingWidgets())
        if (post->canSubmit() && !post->nzbFolder().isEmpty() && post->nzbFolder() != path)
            posts << post;
    if (posts.isEmpty())
        return;

    const auto shutdownHold = _ngPost->holdShutdown();
    if (QMessageBox::question(this,
                              tr("Change the NZB path of the tabs?"),
                              tr("Tabs waiting to be posted: %1.\n"
                                 "Write their NZB file to %2 instead of their current folder?")
                                  .arg(posts.size())
                                  .arg(QDir::toNativeSeparators(path)),
                              QMessageBox::Yes,
                              QMessageBox::No)
        != QMessageBox::Yes)
        return;
    for (const auto &post : posts)
        if (post && post->canSubmit())
            post->setNzbFolder(path);
}

void MainWindow::onNewQuickTab()
{
    showSettings(false);
    // Selecting it is also what scrolls a full tab bar to it.
    _ui->postTabWidget->setCurrentWidget(addNewQuickTab());
}

//! A tab that never closes shows no close button.
void MainWindow::_pinTab(int index)
{
    QTabBar *bar = _ui->postTabWidget->tabBar();
    bar->setTabButton(index, QTabBar::LeftSide, nullptr);
    bar->setTabButton(index, QTabBar::RightSide, nullptr);
}

void MainWindow::onCloseJob(int index)
{
    qDebug() << "onCloseJob on tab: " << index << ", count: " << _ui->postTabWidget->count();
    if (index >= _fixedTab(FixedTab::FirstPost)) {
        PostingWidget *postWidget = _getPostWidget(index);
        if (!postWidget)
            return;
        // A queued post's tab: it leaves the bar, the post goes on (D12).
        const qint64 queued = postWidget->queuedPostId();
        if (_queueTab && queued && _ngPost->postQueue() && _ngPost->postQueue()->find(queued)) {
            const QPointer<PostingWidget> guarded(postWidget);
            if (!_settleQueueEdits(postWidget) || !guarded || !_ngPost->postQueue()->find(queued))
                return; // canceled, refused, or its post ended meanwhile
            _ui->postTabWidget->removeTab(_ui->postTabWidget->indexOf(postWidget));
            _keepTabOutOfBar(queued, postWidget);
            return;
        }
        if (postWidget->isPosting())
        {
            QMessageBox::warning(this,
                                 tr("Quick Post is working.."),
                                 tr("The Quick post is currentling uploading.\n Please Stop it before closing it.."));
        }
        else
        {
            _ui->postTabWidget->removeTab(index);
            delete postWidget;
        }
    }
}

void MainWindow::closeTab(PostingWidget *postWidget)
{
    if (!postWidget)
        return;
    // A dialog of its own still open: closed once it is (reviews 81, 82).
    if (postWidget->hasOpenDialog()) {
        postWidget->closeWhenDialogsEnd();
        return;
    }
    // The default Quick Post tab is a fixed one: it has no close button and
    // _getPostWidgetIndex never finds it. Auto close still has to leave it
    // ready for the next post, so it is emptied instead, back to how it opens.
    if (postWidget == _quickJobTab)
    {
        postWidget->resetForNextPost();
        _ui->postTabWidget->tabBar()->setTabToolTip(_fixedTab(FixedTab::Quick),
                                                    tr("Default %1").arg(_ngPost->quickJobName()));
        return;
    }

    int index = _getPostWidgetIndex(postWidget);
    if (index) {
        _ui->postTabWidget->removeTab(index);
        delete postWidget;
    }
}


void MainWindow::onLangChanged(const QString &lang)
{
    qDebug() << "Changing lang to " << lang;
    _ngPost->changeLanguage(lang.toLower());
}

void MainWindow::_refreshPostingControls()
{
    // A restoration to finish is taken up from here, even with nothing queued.
    const bool retry = _ngPost->restorationIncomplete();
    const bool enabled = (_ngPost->hasPostingJobs() || retry) && !_ngPost->_cancelingAll;
    const bool paused = _ngPost->isPaused() || retry;
    const bool posting = _ngPost->hasPostingJobs();
    _pauseButton->setVisible(posting || retry);
    _pauseButton->setEnabled(enabled);
    _pauseButton->setIcon(
        queueicons::inkIcon(paused ? queueicons::Glyph::Play : queueicons::Glyph::Pause));
    _pauseButton->setToolTip(paused ? tr("Resume the posts") : tr("Pause the posts"));
    _pauseButton->setAccessibleName(_pauseButton->toolTip());
    // Greyed until the cancellation it started is over.
    _stopAllButton->setVisible(posting);
    _stopAllButton->setEnabled(posting && !_ngPost->_cancelingAll);
    _stopAllButton->setAccessibleName(tr("Stop the posts"));
    _stopAllButton->setToolTip(tr("Cancel all active and queued posts"));
    _draftsMenuButton->setToolTip(tr("Close the tabs"));
    _draftsMenuButton->setAccessibleName(_draftsMenuButton->toolTip());
    _closeAllAction->setText(tr("Close all tabs"));
    _closeFinishedAction->setText(tr("Close All finished Tabs"));
    for (auto *post : _postingWidgets())
        post->refreshPostingState();
    for (const QPointer<PostingWidget> &post : std::as_const(_tabsOutOfBar))
        if (post)
            post->refreshPostingState();
}

bool MainWindow::_hasTabsToReset() const
{
    return _postingWidgets().size() > 1 || (_quickJobTab && !_quickJobTab->isBlank());
}

void MainWindow::onCloseAllTabs()
{
    const auto shutdownHold = _ngPost->holdShutdown();
    if (QMessageBox::question(this,
                              tr("Close all tabs"),
                              tr("Are you sure? All tabs will be lost."),
                              QMessageBox::Yes | QMessageBox::No,
                              QMessageBox::No)
        != QMessageBox::Yes)
        return;
    // The question ran an event loop, long enough for an Auto post to start:
    // a tab that is posting is left alone, whatever was answered.
    for (auto *post : _postingWidgets())
        if (!post->isPosting())
            closeTab(post); // the default tab is emptied, the others deleted
    _ui->postTabWidget->setCurrentWidget(_quickJobTab);
    updatePostAllButton();
}

void MainWindow::onPauseClicked()
{
    if (_ngPost->restorationIncomplete())
        _ngPost->resume(); // tries the restoration again (review 66a.4)
    else if (_ngPost->hasPostingJobs()) {
        if (_ngPost->isPaused())
            _ngPost->resume();
        else
            _ngPost->pause();
    }
}

void MainWindow::_initLogBoxToggle()
{
    _logToggleBtn = new QPushButton(statusBar());
    _logToggleBtn->setObjectName(QStringLiteral("logToggleBtn"));
    _logToggleBtn->setIcon(queueicons::inkIcon(queueicons::Glyph::Log));
    _logToggleBtn->setCheckable(true);
    _logToggleBtn->setCursor(Qt::PointingHandCursor);
    uitheme::setLook(_logToggleBtn, "flat");
    statusBar()->addPermanentWidget(_logToggleBtn);

    connect(_logToggleBtn, &QAbstractButton::clicked, this, &MainWindow::_onToggleLogBox);
    connect(_ui->postSplitter, &QSplitter::splitterMoved, this, &MainWindow::_onPostSplitterMoved);

    QSettings guiSettings(guiSettingsFilePath(), QSettings::IniFormat);
    _logBoxCollapsed = guiSettings.value(kLogBoxCollapsedKey, true).toBool();
    _lastLogBoxWidth = guiSettings.value(kLogBoxWidthKey, 250).toInt();
    if (_lastLogBoxWidth < 80)
        _lastLogBoxWidth = 250;

    _ui->logBox->setVisible(!_logBoxCollapsed);
    _updateLogToggleBtn();
}

bool MainWindow::_isLogBoxCollapsed() const
{
    return _logBoxCollapsed;
}

void MainWindow::_updateLogToggleBtn()
{
    if (!_logToggleBtn)
        return;
    const bool collapsed = _isLogBoxCollapsed();
    _logToggleBtn->setChecked(!collapsed);
    _logToggleBtn->setText(_rail->isCompact() ? QString() : tr("Log"));
    _logToggleBtn->setToolTip(collapsed ? tr("Open Posting Log") : tr("Close Posting Log"));
    _logToggleBtn->setAccessibleName(_logToggleBtn->toolTip());
    _ui->debugSB->setAccessibleName(_ui->debugBox->text());
}

void MainWindow::_setLogBoxCollapsed(bool collapsed, bool saveSetting)
{
    if (_logBoxStateRestored) {
        const int currentWidth = _ui->postSplitter->sizes().value(1);
        if (collapsed && !_logBoxCollapsed && currentWidth > 0)
            _lastLogBoxWidth = currentWidth;
        // Hiding releases the log's minimum width on smaller screens.
        _ui->logBox->setVisible(!collapsed);
        const int total = _ui->postSplitter->width()
            - (collapsed ? 0 : _ui->postSplitter->handleWidth());
        const int available = qMax(1, total - _ui->mainPages->minimumSizeHint().width());
        const int width = collapsed ? 0 : qMin(_lastLogBoxWidth, available);
        _ui->postSplitter->setSizes({ qMax(1, total - width), width });
    }
    _logBoxCollapsed = collapsed;
    _updateLogToggleBtn();
    if (saveSetting)
        _saveLogBoxState();
}

void MainWindow::_saveLogBoxState() const
{
    QSettings guiSettings(guiSettingsFilePath(), QSettings::IniFormat);
    guiSettings.setValue(kLogBoxCollapsedKey, _isLogBoxCollapsed());
    if (_lastLogBoxWidth >= 80)
        guiSettings.setValue(kLogBoxWidthKey, _lastLogBoxWidth);
    guiSettings.sync();
}

void MainWindow::_onToggleLogBox()
{
    _setLogBoxCollapsed(!_isLogBoxCollapsed(), true);
}

void MainWindow::_onPostSplitterMoved(int pos, int index)
{
    Q_UNUSED(pos);
    if (index != 1 || !_logBoxStateRestored)
        return;
    const int width = _ui->postSplitter->sizes().value(1);
    _logBoxCollapsed = width == 0;
    if (_logBoxCollapsed)
        _ui->logBox->hide();
    if (width > 0)
        _lastLogBoxWidth = width;
    _updateLogToggleBtn();
    _saveLogBoxState();
}

namespace
{
QString themeLabel(uitheme::Mode mode)
{
    switch (mode) {
    case uitheme::Mode::Light: return MainWindow::tr("Light");
    case uitheme::Mode::Dark: return MainWindow::tr("Dark");
    case uitheme::Mode::Auto: break;
    }
    return MainWindow::tr("Auto (follows the system)");
}

uitheme::Mode themeOf(const NgPost *ngPost)
{
    uitheme::Mode mode = uitheme::Mode::Auto;
    if (ngPost)
        uitheme::parse(ngPost->uiTheme(), mode);
    return mode;
}
} // namespace

void MainWindow::_initThemeControl()
{
    _themeBtn = new QToolButton(statusBar());
    _themeBtn->setObjectName(QStringLiteral("themeBtn"));
    _themeBtn->setToolButtonStyle(Qt::ToolButtonIconOnly);
    _themeBtn->setIconSize(QSize(16, 16));
    _themeBtn->setCursor(Qt::PointingHandCursor);
    _themeBtn->setFocusPolicy(Qt::NoFocus);
    uitheme::setLook(_themeBtn, "flat");
    statusBar()->addPermanentWidget(_themeBtn);
    connect(_themeBtn, &QToolButton::clicked, this, [this] {
        applyUiTheme(uitheme::name(uitheme::next(themeOf(_ngPost))), true);
    });
    _refreshThemeButton();
}


void MainWindow::_refreshThemeButton()
{
    if (!_themeBtn)
        return;
    const uitheme::Mode mode = themeOf(_ngPost);
    _themeBtn->setIcon(uitheme::icon(mode, _themeBtn->palette().color(QPalette::ButtonText)));
    _themeBtn->setToolTip(tr("Display mode: %1 (click for %2)")
                              .arg(themeLabel(mode), themeLabel(uitheme::next(mode))));
}

void MainWindow::applyUiTheme(const QString &theme, bool userInteractive)
{
    uitheme::Mode mode = uitheme::Mode::Auto;
    if (!uitheme::parse(theme, mode))
        return;
    if (_ngPost)
        _ngPost->setUiTheme(uitheme::name(mode));
    uitheme::apply(mode);
    _refreshThemeButton();
    if (_settings)
        _settings->showLook();
    if (userInteractive && _ngPost)
        _ngPost->saveConfig(true);
}

void MainWindow::_initZoomControl()
{
    _zoomBtn = new QToolButton(statusBar());
    _zoomBtn->setObjectName(QStringLiteral("zoomBtn"));
    _zoomBtn->setIcon(queueicons::inkIcon(queueicons::Glyph::Zoom));
    _zoomBtn->setIconSize(QSize(16, 16));
    _zoomBtn->setText(tr("%1 %").arg(100));
    _zoomBtn->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    _zoomBtn->setCursor(Qt::PointingHandCursor);
    _zoomBtn->setFocusPolicy(Qt::NoFocus);
    uitheme::setLook(_zoomBtn, "flat");
    _zoomBtn->setToolTip(tr("UI Zoom: %1% (Click to adjust)").arg(100));
    statusBar()->addPermanentWidget(_zoomBtn);
    connect(_zoomBtn, &QToolButton::clicked, this, &MainWindow::_toggleZoomPopup);

    _createZoomPopup();
}

void MainWindow::_createZoomPopup()
{
    _zoomPopup = new QFrame(this);
    _zoomPopup->setObjectName(QStringLiteral("zoomPopup"));
    uitheme::setLook(_zoomPopup, "card");

    auto *shadow = new QGraphicsDropShadowEffect(_zoomPopup);
    shadow->setBlurRadius(12);
    shadow->setColor(QColor(0, 0, 0, 160));
    shadow->setOffset(0, 2);
    _zoomPopup->setGraphicsEffect(shadow);
    makeDismissable(_zoomPopup, _zoomBtn);

    auto *popupLayout = new QVBoxLayout(_zoomPopup);
    popupLayout->setContentsMargins(10, 8, 10, 8);
    popupLayout->setSpacing(6);

    auto *topRow = new QHBoxLayout;
    topRow->setSpacing(8);
    auto *titleLabel = new QLabel(tr("UI Zoom"), _zoomPopup);
    QFont boldFont = titleLabel->font();
    boldFont.setBold(true);
    titleLabel->setFont(boldFont);

    _zoomValueLabel = new QLabel(QStringLiteral("100%"), _zoomPopup);
    _zoomValueLabel->setObjectName(QStringLiteral("zoomValueLabel"));

    auto *resetBtn = new QPushButton(QStringLiteral("100%"), _zoomPopup);
    resetBtn->setObjectName(QStringLiteral("zoomResetBtn"));
    resetBtn->setToolTip(tr("Reset zoom to 100%"));
    resetBtn->setCursor(Qt::PointingHandCursor);

    topRow->addWidget(titleLabel);
    topRow->addStretch();
    topRow->addWidget(_zoomValueLabel);
    topRow->addWidget(resetBtn);
    popupLayout->addLayout(topRow);

    auto *sliderRow = new QHBoxLayout;
    sliderRow->setSpacing(6);

    auto *outBtn = new QToolButton(_zoomPopup);
    outBtn->setObjectName(QStringLiteral("zoomStepBtn"));
    outBtn->setText(QStringLiteral("-"));
    outBtn->setToolTip(tr("Zoom out (-5%)"));
    outBtn->setFixedSize(22, 22);
    outBtn->setCursor(Qt::PointingHandCursor);

    _zoomSlider = new QSlider(Qt::Horizontal, _zoomPopup);
    _zoomSlider->setObjectName(QStringLiteral("zoomSlider"));
    _zoomSlider->setRange(80, 150);
    _zoomSlider->setSingleStep(5);
    _zoomSlider->setPageStep(10);
    _zoomSlider->setTickInterval(10);
    _zoomSlider->setTickPosition(QSlider::TicksBelow);
    _zoomSlider->setValue(100);
    _zoomSlider->setFixedWidth(160);

    auto *inBtn = new QToolButton(_zoomPopup);
    inBtn->setObjectName(QStringLiteral("zoomStepBtn"));
    inBtn->setText(QStringLiteral("+"));
    inBtn->setToolTip(tr("Zoom in (+5%)"));
    inBtn->setFixedSize(22, 22);
    inBtn->setCursor(Qt::PointingHandCursor);

    sliderRow->addWidget(outBtn);
    sliderRow->addWidget(_zoomSlider);
    sliderRow->addWidget(inBtn);
    popupLayout->addLayout(sliderRow);

    connect(outBtn, &QToolButton::clicked, this, [this]() {
        _zoomSlider->setValue(qMax(_zoomSlider->minimum(), _zoomSlider->value() - 5));
    });
    connect(inBtn, &QToolButton::clicked, this, [this]() {
        _zoomSlider->setValue(qMin(_zoomSlider->maximum(), _zoomSlider->value() + 5));
    });
    connect(resetBtn, &QPushButton::clicked, this, [this]() { _zoomSlider->setValue(100); });
    connect(_zoomSlider, &QSlider::valueChanged, this, [this](int value) {
        applyUiZoom(value, true);
    });
}

void MainWindow::_repositionZoomPopup()
{
    if (!_zoomPopup || !_zoomBtn)
        return;
    _zoomPopup->adjustSize();
    const QPoint btnPos = _zoomBtn->mapTo(this, QPoint(0, 0));
    const int popupWidth = _zoomPopup->sizeHint().width();
    const int popupHeight = _zoomPopup->sizeHint().height();
    const int x = qBound(4,
                         btnPos.x() + _zoomBtn->width() - popupWidth,
                         qMax(4, width() - popupWidth - 4));
    const int y = qBound(4, btnPos.y() - popupHeight - 4, qMax(4, height() - popupHeight - 4));
    _zoomPopup->setGeometry(x, y, popupWidth, popupHeight);
}

void MainWindow::_toggleZoomPopup()
{
    if (!_zoomPopup || !_zoomBtn)
        return;
    if (_zoomPopup->isVisible()) {
        _zoomPopup->hide();
        return;
    }
    _repositionZoomPopup();
    _zoomPopup->raise();
    _zoomPopup->show();
}

void MainWindow::_scaleWidgetChildren(QWidget *parent, qreal scale)
{
    // A smaller icon than the others' says its own size.
    const auto buttons = parent->findChildren<QAbstractButton *>();
    for (QAbstractButton *button : buttons) {
        const int own = button->property(uitheme::kIconSizeProperty).toInt();
        const int side = qRound((own > 0 ? own : 16) * scale);
        button->setIconSize({ side, side });
    }
}

void MainWindow::_scaleTables(int rowHeight, int iconSide)
{
    for (QTableWidget *table : { _historyTable, _resumeTable, _statsTopTable }) {
        if (!table)
            continue;
        table->setIconSize({ iconSide, iconSide });
        table->verticalHeader()->setDefaultSectionSize(rowHeight);
        for (int r = 0; r < table->rowCount(); ++r)
            table->setRowHeight(r, rowHeight);
    }
}

namespace
{
QFont scaledFont(const QFont &base, qreal scale)
{
    QFont f = base;
    if (base.pointSizeF() > 0)
        f.setPointSizeF(base.pointSizeF() * scale);
    else if (base.pointSize() > 0)
        f.setPointSize(qRound(base.pointSize() * scale));
    else if (base.pixelSize() > 0)
        f.setPixelSize(qRound(base.pixelSize() * scale));
    else
        f.setPointSize(qMax(6, qRound(10 * scale)));
    return f;
}

//! \a font with the size of \a sized, whatever unit that size is expressed in.
QFont resizedFont(QFont font, const QFont &sized)
{
    if (sized.pointSizeF() > 0)
        font.setPointSizeF(sized.pointSizeF());
    else if (sized.pixelSize() > 0)
        font.setPixelSize(sized.pixelSize());
    else
        font.setPointSize(sized.pointSize());
    return font;
}
}

void MainWindow::applyUiZoom(int percent, bool userInteractive)
{
    percent = qBound(80, percent, 150);
    if (_ngPost)
        _ngPost->setUiZoom(static_cast<uint>(percent));

    const qreal scale = percent / 100.0;
    const QFont f = scaledFont(_baseFont, scale);
    _applyZoomFont(f, scale);
    _scaleTables(qMax(26, QFontMetrics(f).height() + 16), qRound(16 * scale));
    _scaleZoomedControls(scale);
    _showZoomLevel(percent);
    if (_settings)
        _settings->showLook();
    if (userInteractive)
        _scheduleZoomSave();
}

void MainWindow::_applyZoomFont(const QFont &f, qreal scale)
{
    setFont(f);
    QApplication::setFont(f);

    // The popup keeps its own size, so that the control stays usable at any zoom.
    const auto allWidgets = findChildren<QWidget *>();
    for (QWidget *w : allWidgets) {
        if (!widgetWithin(_zoomPopup, w))
            w->setFont(resizedFont(w->font(), f));
    }

    // The style sheet is made for the size of the text.
    uitheme::dress(this, f);
    _ui->postTabWidget->tabBar()->setIconSize(QSize(qRound(16 * scale), qRound(16 * scale)));
}

void MainWindow::_scaleZoomedControls(qreal scale)
{
    const QSize iconSize(qRound(16 * scale), qRound(16 * scale));

    if (_settings)
        _settings->applyScale(scale);
    // First every button, then the ones that have their own sizes (the rail).
    _scaleWidgetChildren(this, scale);
    _scaleShell(scale);
}

void MainWindow::_showZoomLevel(int percent)
{
    if (_zoomValueLabel)
        _zoomValueLabel->setText(tr("%1 %").arg(percent));
    if (_zoomBtn) {
        _zoomBtn->setText(tr("%1 %").arg(percent));
        _zoomBtn->setToolTip(tr("UI Zoom: %1% (Click to adjust)").arg(percent));
    }
    if (_zoomSlider && _zoomSlider->value() != percent) {
        QSignalBlocker blocker(_zoomSlider);
        _zoomSlider->setValue(percent);
    }

    if (_zoomPopup && _zoomPopup->isVisible())
        _repositionZoomPopup();
}

void MainWindow::_scheduleZoomSave()
{
    // A slider drag moves through every step: write the configuration once it
    // settles, and silently, like the rest of the window layout.
    if (!_zoomSaveTimer) {
        _zoomSaveTimer = new QTimer(this);
        _zoomSaveTimer->setSingleShot(true);
        _zoomSaveTimer->setInterval(500);
        connect(_zoomSaveTimer, &QTimer::timeout, this, [this]() {
            if (_ngPost)
                _ngPost->saveConfig(true);
        });
    }
    _zoomSaveTimer->start();
}

void MainWindow::_configureWaylandSplitters()
{
    if (!QGuiApplication::platformName().startsWith(QLatin1String("wayland")))
        return;
    const auto handles = findChildren<QSplitterHandle *>();
    for (auto *proxy : findChildren<QWidget *>(QString(), Qt::FindDirectChildrenOnly)) {
        if (proxy == centralWidget() || proxy == statusBar())
            continue;
        const QString name = QString::fromLatin1(proxy->metaObject()->className());
        if (!name.endsWith(QLatin1String("SplitterProxy"))
            && !proxy->inherits("Breeze::SplitterProxy"))
            continue;
        removeEventFilter(proxy);
        for (auto *handle : handles) {
            handle->removeEventFilter(proxy);
            if (auto *splitter = handle->splitter())
                splitter->setHandleWidth(qMax(6, splitter->handleWidth()));
        }
        proxy->hide();
    }
}

void MainWindow::showEvent(QShowEvent *event)
{
    QMainWindow::showEvent(event);
    _configureWaylandSplitters();
    if (!_logBoxStateRestored) {
        // Restore once the window has its actual layout, not Designer's placeholder geometry.
        _logBoxStateRestored = true;
        _setLogBoxCollapsed(_logBoxCollapsed, false);
    }
}
