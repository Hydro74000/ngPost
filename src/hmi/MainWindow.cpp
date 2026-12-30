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
#include "PostingControlIcon.h"
#include "UiTheme.h"
#include "NgPost.h"
#include "PostingJob.h"
#include "CompressionSettingsDialog.h"
#include "VpnSettingsDialog.h"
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

//! What sTabWidgetStyle puts around the contents of an unselected tab, the
//! tallest: a 2px border above and below, and a 2px top margin.
constexpr int kTabFrameHeight = 2 + 2 + 2;

//! The posts of the rows selected in \a table, read before any question: a
//! history read arriving meanwhile rebuilds the table, and other posts may then
//! be on those rows (review 130.1).
QList<qint64> selectedPostIds(const QTableWidget *table)
{
    QList<qint64> ids;
    for (const QModelIndex &idx : table->selectionModel()->selectedRows())
        if (const QTableWidgetItem *item = table->item(idx.row(), 0))
            ids << item->data(Qt::UserRole).toLongLong();
    return ids;
}

//! How much taller than a corner widget of \a height the tab bar of \a tabs must
//! be for the style to give that widget its whole height. Most styles stand it on
//! the pane, which overlaps the bar (Fusion by 2px); QTabWidget also caps it at
//! the bar height less PM_TabBarBaseHeight. The style is asked where it would go.
int tabBarExcessOverCorner(const QTabWidget *tabs, int height)
{
    QStyleOptionTabWidgetFrame frame;
    frame.initFrom(tabs);
    frame.lineWidth = tabs->style()->pixelMetric(QStyle::PM_DefaultFrameWidth, nullptr, tabs);
    frame.shape = QTabBar::RoundedNorth;
    frame.tabBarSize = QSize(tabs->width(), height);
    frame.rightCornerWidgetSize = QSize(1, height);
    const QRect corner = tabs->style()->subElementRect(QStyle::SE_TabWidgetRightCorner,
                                                       &frame,
                                                       tabs);
    return qMax(tabs->style()->pixelMetric(QStyle::PM_TabBarBaseHeight, nullptr, tabs),
                -corner.top());
}

//! Column widths of the history table, as QHeaderView::saveState() writes
//! them. Absent as long as the user has not resized a column: ngPost then
//! computes the widths itself, run after run.
const QString kHistoryColumnsKey = QStringLiteral("MainWindow/historyColumns");

//! Column of the post name in the history table, the one given the room the
//! others leave (see MainWindow::_fitHistoryColumns).
constexpr int kHistoryNameColumn = 1;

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


const QList<const char *> MainWindow::sServerListHeaders = {
    QT_TRANSLATE_NOOP("MainWindow", "on"),
    QT_TRANSLATE_NOOP("MainWindow", "Host (name or IP)"),
    QT_TRANSLATE_NOOP("MainWindow", "Port"),
    QT_TRANSLATE_NOOP("MainWindow", "SSL"),
    QT_TRANSLATE_NOOP("MainWindow", "Use VPN"),
    QT_TRANSLATE_NOOP("MainWindow", "Connections"),
    QT_TRANSLATE_NOOP("MainWindow", "Username"),
    QT_TRANSLATE_NOOP("MainWindow", "Password"),
    "" // for the delete button
};
const QVector<int> MainWindow::sServerListSizes   = {30, 200, 50, 30, 60, 100, 150, 150, sDeleteColumnWidth};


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

    // The servers table has a fixed shape, so give it that shape now rather
    // than in init(). setCellWidget() cannot place anything into a column that
    // does not exist, and the VPN column has to exist before it can be hidden.
    _ui->serversTable->setColumnCount(sServerListHeaders.size());
    _applyVpnPlatformVisibility();

    _ui->serverBox->setStyleSheet(sGroupBoxStyle);
    _ui->fileBox->setStyleSheet(sGroupBoxStyle);
    _ui->postingBox->setStyleSheet(sGroupBoxStyle);
    _ui->logBox->setStyleSheet(sGroupBoxStyle);

    _ui->hSplitter->setStretchFactor(0, 1);
    _ui->hSplitter->setStretchFactor(1, 1);

    _ui->vSplitter->setStretchFactor(0, 1);
    _ui->vSplitter->setStretchFactor(1, 3);
    _ui->vSplitter->setCollapsible(1, false);

    _ui->postSplitter->setStretchFactor(0, 3);
    _ui->postSplitter->setStretchFactor(1, 1);
    _ui->postSplitter->setCollapsible(0, false);
    _initLogBoxToggle();
    _initThemeControl(); // first: the zoom comes after it, at the right end
    _initZoomControl();
    _initQueuePanel();
    _ui->progressBar->setRange(0, 100);
    updateProgressBar(0, 0, "");

    QSize screenSize = qApp->screens()[0]->size();
    resize(screenSize * 0.8);
    setWindowIcon(QIcon(":/icons/ngPost.png"));
    setGeometry((screenSize.width() - width())/2,  (screenSize.height() - height())/2, width(), height());

    // Restore the previous session's window size/position. The centered 80%
    // default computed just above is the fallback for the very first run.
    QSettings guiSettings(guiSettingsFilePath(), QSettings::IniFormat);
    const QByteArray savedGeometry = guiSettings.value(kMainWindowGeometryKey).toByteArray();
    if (!savedGeometry.isEmpty())
        restoreGeometry(savedGeometry);

    _applyLogCapacity(0);
    // Nothing can undo an output pane, and the document would otherwise record
    // an undo step for every line it is handed.
    _ui->logBrowser->document()->setUndoRedoEnabled(false);

    connect(_ui->clearLogButton, &QAbstractButton::clicked, _ui->logBrowser, &QTextEdit::clear);
    connect(_ui->debugBox,       &QAbstractButton::toggled, this,            &MainWindow::onDebugToggled);
    connect(_ui->pauseButton,    &QAbstractButton::clicked, this,            &MainWindow::onPauseClicked);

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
    _par2SettingsButton = new QPushButton(tr("PAR2 Settings…"), this);
    _par2SettingsButton->setObjectName(QStringLiteral("par2SettingsButton"));
    _ui->horizontalLayout_keepNfo->insertWidget(2, _par2SettingsButton);
    connect(_par2SettingsButton, &QPushButton::clicked, this, &MainWindow::onPar2Settings);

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
    tabBar->setIconSize({18, 18});

    _ui->postTabWidget->clear();
    _ui->postTabWidget->setUsesScrollButtons(true);
    _ui->postTabWidget->setStyleSheet(sTabWidgetStyle);
    // The queue tab, when it exists, goes before them (_initEngineQueuePanel).
    _ui->postTabWidget->addTab(_buildHistoryTab(), QIcon(":/icons/monitor.png"), tr("History"));
    tabBar->setTabToolTip(_fixedTab(FixedTab::History),
                          tr("Post history, statistics and resume center"));
    _ui->postTabWidget->addTab(_autoPostTab,
                               QIcon(":/icons/auto.png"),
                               _ngPost->folderMonitoringName());
    tabBar->setTabToolTip(_fixedTab(FixedTab::Auto), _ngPost->folderMonitoringName());
    _ui->postTabWidget->addTab(_quickJobTab,
                               QIcon(":/icons/quick.svg"),
                               QString("%1 #1").arg(_ngPost->quickJobName()));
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
    _buildPostingControls();
    _ui->postTabWidget->installEventFilter(this);
    // The queue tab, first in the bar (lot C7a.6, design 154).
    _initEngineQueuePanel();

    refreshJobLabel();


    for (const QString &lang : _ngPost->languages())
        _ui->langCB->addItem(QIcon(QString(":/icons/flag_%1.png").arg(lang.toUpper())), lang.toUpper(), lang);
    _ui->langCB->setCurrentText(_ngPost->_lang.toUpper());
    connect(_ui->langCB, &QComboBox::currentTextChanged, this, &MainWindow::onLangChanged);

    _initServerBox();
    _initPostingBox();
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
}

#ifdef NGPOST_TESTING
QWidget *MainWindow::buildHistoryTabForTest()
{
    return _buildHistoryTab();
}
#endif


void MainWindow::updateProgressBar(uint nbArticlesTotal,
                                   uint nbArticlesUploaded,
                                   const QString &avgSpeed
#ifdef __COMPUTE_IMMEDIATE_SPEED__
                                   ,
                                   const QString &immediateSpeed
#endif
)
{
//    qDebug() << "[MainWindow::updateProgressBar] _nbArticlesUploaded: " << nbArticlesUploaded;
    _ui->progressBar->setValue(static_cast<int>(nbArticlesUploaded));

#ifdef __COMPUTE_IMMEDIATE_SPEED__
    _ui->uploadLbl->setText(QString("%5 (%1 / %2) %3: %4").arg(
                                nbArticlesUploaded).arg(
                                nbArticlesTotal).arg(
                                tr("avg speed")).arg(
                                avgSpeed).arg(
                                immediateSpeed));
#else
    _ui->uploadLbl->setText(QString("(%1 / %2) %3: %4").arg(
                                nbArticlesUploaded).arg(
                                nbArticlesTotal).arg(
                                tr("avg speed")).arg(
                                avgSpeed));
#endif
    _showActiveEta(true); // the queue's transfer, with its counters (lot C7b.7)
}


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
    return _ui->autoCompressCB->isChecked();
}

void MainWindow::setPackingDefaultsEnabled(bool enabled)
{
    {
        const QSignalBlocker blocker(_ui->autoCompressCB);
        _ui->autoCompressCB->setChecked(enabled);
    }
    onAutoCompressToggled(enabled);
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
        int currentTabIdx = _ui->postTabWidget->currentIndex();
        if (_ui->postTabWidget->currentWidget() == _autoPostTab)
            _autoPostTab->handleKeyEvent(keyEvent);
        else if (PostingWidget *postWidget = _getPostWidget(currentTabIdx))
            postWidget->handleKeyEvent(keyEvent);
    }
    if (event->type() == QEvent::FocusOut && obj == _ui->groupsEdit)
        _takeGroups();
    return QObject::eventFilter(obj, event);
}

void MainWindow::resizeEvent(QResizeEvent *event)
{
    QMainWindow::resizeEvent(event);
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
    }
}

bool MainWindow::_currentTabTakesDrops() const
{
    // The Auto Posting tab, or a Quick Post tab taking files: nothing else
    // here does anything with them (91.2).
    if (_ui->postTabWidget->currentWidget() == _autoPostTab)
        return _autoPostTab->takesDrops(); // not while it monitors (92.2)
    auto *post = qobject_cast<PostingWidget *>(_ui->postTabWidget->currentWidget());
    return post && post->takesFiles();
}

void MainWindow::dropEvent(QDropEvent *e)
{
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
        // once the whole application has taken it.
        if (!_repolishPending) {
            _repolishPending = true;
            QTimer::singleShot(0, this, [this] {
                _repolishPending = false;
                uitheme::repolishStyleSheets();
            });
        }
        _refreshThemeButton();
        _refreshPostingControls();
        _refreshNewQuickTab();
        if (_autoPostTab)
            _autoPostTab->refreshPendingColors();
    }
}

void MainWindow::_retranslate()
{
    QStringList serverTableHeader;
    QTabBar *tabBar = _ui->postTabWidget->tabBar();
    qDebug() << "MainWindow::changeEvent";
    _ui->retranslateUi(this);
    _retranslateUpdateChannel();
    if (_par2SettingsButton)
        _par2SettingsButton->setText(tr("PAR2 Settings…"));
    updatePostAllButton();
#ifdef __COMPUTE_IMMEDIATE_SPEED__
    _ui->uploadLbl->setToolTip(tr("Immediate speed (avg on %1 sec) - (nb Articles uploaded / total "
                                  "number of Articles) - avg speed")
                                   .arg(NgPost::immediateSpeedDuration()));
#endif
    _ui->shutdownCB->setToolTip(tr("Shutdown the computer once all the posts are done"));

    _ui->serverBox->setTitle(tr("Servers"));
    _ui->fileBox->setTitle(tr("Files"));
    _ui->postingBox->setTitle(tr("Parameters"));
    _ui->logBox->setTitle(tr("Posting Log"));
    _updateLogToggleBtn();
    if (_zoomBtn)
        _zoomBtn->setToolTip(tr("UI Zoom: %1% (Click to adjust)").arg(_ngPost->uiZoom()));
    _refreshThemeButton();

    const int quick = _fixedTab(FixedTab::Quick);
    tabBar->setTabText(
        quick,
        QString("%1 #%2").arg(_ngPost->quickJobName()).arg(_quickJobTab->displayNumber()));
    tabBar->setTabToolTip(quick, tr("Default %1").arg(_ngPost->quickJobName()));
    tabBar->setTabText(_fixedTab(FixedTab::Auto), _ngPost->folderMonitoringName());
    tabBar->setTabToolTip(_fixedTab(FixedTab::Auto), _ngPost->folderMonitoringName());
    tabBar->setTabText(_fixedTab(FixedTab::History), tr("History"));
    tabBar->setTabToolTip(_fixedTab(FixedTab::History),
                          tr("Post history, statistics and resume center"));
    for (int i = _fixedTab(FixedTab::FirstPost); i < tabBar->count(); ++i)
        if (auto *post = _getPostWidget(i))
            tabBar->setTabText(
                i,
                QString("%1 #%2").arg(_ngPost->quickJobName()).arg(post->displayNumber()));
    _refreshNewQuickTab();

    refreshJobLabel();

    for (const char *header : sServerListHeaders)
        serverTableHeader << tr(header);
    _ui->serversTable->setHorizontalHeaderLabels(serverTableHeader);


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


#include "CheckBoxCenterWidget.h"
void MainWindow::onAddServer()
{
    _addServer(nullptr);
}

void MainWindow::onDelServer()
{
    QObject *delButton = sender();
    int row = _serverRow(delButton);
    if (row < _ui->serversTable->rowCount())
        _ui->serversTable->removeRow(row);
    // The list again from the table, never through the server the button was
    // made with: a rebuild since may have replaced it (review 86.1). A post
    // under way keeps reading its own.
    updateServers();
    // Persist the deletion immediately, same as any other server edit
    // (see _onServerFieldEdited): don't require an explicit "Save Config".
    _ngPost->saveConfig();
}

void MainWindow::onObfucateToggled(bool checked)
{
    bool enabled = !checked;
    _ui->fromEdit->setEnabled(enabled);
    _ui->genPoster->setEnabled(enabled);
    _ui->saveFromCB->setEnabled(enabled);
    _ui->uniqueFromCB->setEnabled(enabled);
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
    _startupTabId = (_startupTabId == id) ? -1 : id;

    QSettings guiSettings(guiSettingsFilePath(), QSettings::IniFormat);
    if (_startupTabId < 0)
        guiSettings.remove(kStartupTabKey);
    else
        guiSettings.setValue(kStartupTabKey, _startupTabId);
    guiSettings.sync(); // saved now, not when ngPost is closed

    // The bold moves at once; the tick is read from _startupTabId the next
    // time the menu is opened, so it follows on its own.
    _startupTabBar()->setStartupTab(_startupTabIndex());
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

void MainWindow::onSetProgressBarRange(int nbArticles)
{
    qDebug() << "MainWindow::onSetProgressBarRange: " << nbArticles;
    _ui->progressBar->setRange(0, nbArticles);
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
        // Left of the zoom control, which stays the rightmost item.
        statusBar()->insertPermanentWidget(0, label);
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
void MainWindow::_applyVpnPlatformVisibility()
{
    if (VpnManager::vpnPlatformSupported())
        return;
    _ui->vpnSettingsBtn->setVisible(false);
    _ui->vpnStateLbl->setVisible(false);
    if (_ui->serversTable->columnCount() > kServerUseVpnColumn)
        _ui->serversTable->setColumnHidden(kServerUseVpnColumn, true);
}

//! Digits alone, as they are read: "700,000", valid in some languages, is not.
static QIntValidator *wholeNumbers(int from, int to, QObject *parent)
{
    auto *numbers = new QIntValidator(from, to, parent);
    QLocale digits = QLocale::c();
    digits.setNumberOptions(QLocale::RejectGroupSeparator);
    numbers->setLocale(digits);
    return numbers;
}

void MainWindow::_initServerBox()
{
    _ui->serversTable->verticalHeader()->hide();
    _ui->serversTable->setColumnCount(sServerListHeaders.size());

    // The accumulated total fed a setMaximumWidth() that was commented out
    // long ago: the table is meant to follow its container, not to pin itself
    // to the sum of its default column widths.
    int col = 0;
    for (int size : sServerListSizes)
        _ui->serversTable->setColumnWidth(col++, size);

    _applyVpnPlatformVisibility();

    connect(_ui->addServerButton,   &QAbstractButton::clicked, this, &MainWindow::onAddServer);

    for (NntpServerParams *srv : _ngPost->_nntpServers)
        _addServer(srv);
}


void MainWindow::_initPostingBox()
{
    connect(_ui->shutdownCB,        &QAbstractButton::toggled, this, &MainWindow::onShutdownToggled);
    connect(_ui->saveButton,        &QAbstractButton::clicked, this, &MainWindow::onSaveConfig);

    connect(_ui->genPoster,         &QAbstractButton::clicked, this, &MainWindow::onGenPoster);
    connect(_ui->obfuscateMsgIdCB,  &QAbstractButton::toggled, this, &MainWindow::onObfucateToggled);
    connect(_ui->uniqueFromCB,      &QAbstractButton::toggled, this, &MainWindow::onUniqueFromToggled);
    connect(_ui->autoCompressCB,    &QAbstractButton::toggled, this, &MainWindow::onAutoCompressToggled);
    connect(_ui->compressionSettingsBtn, &QAbstractButton::clicked,
            this, &MainWindow::onCompressionSettingsClicked);

    _ui->fromEdit->setText(_ngPost->xml2txt(_ngPost->_from.c_str()));
    _ui->groupsEdit->setText(_ngPost->groups());
    _ui->uniqueFromCB->setChecked(_ngPost->_genFrom);
    _ui->saveFromCB->setChecked(_ngPost->_saveFrom);

    _ui->autoCompressCB->setChecked(_ngPost->_packAuto);
    _ui->autoCloseCB->setChecked(_ngPost->_autoCloseTabs);
    _ui->checkForUpdatesCB->setChecked(_ngPost->_checkForUpdates);
    _initUpdateChannel();

    connect(_ui->vpnSettingsBtn, &QAbstractButton::clicked, this, &MainWindow::onVpnSettingsClicked);
    if (VpnManager *vpn = _ngPost->vpnManager()) {
        connect(vpn, &VpnManager::stateChanged, this, &MainWindow::onVpnStateChanged);
        // Phase 3: surface VPN-required-but-unavailable as a popup so the
        // user knows why their job didn't start.
        connect(vpn, &VpnManager::vpnRequiredButUnavailable,
                this, [this](VpnManager::JobBlockReason, QString const &detail) {
            QMessageBox::warning(this, tr("VPN required"),
                tr("This job needs the VPN but it cannot be started:\n\n%1\n\n"
                   "The job stays in the queue.").arg(detail));
        });
        connect(vpn, &VpnManager::unattributedVpnStateDetected,
                this, [this](QString const &diagnostic, bool legacyOwnerActive) {
            // Deliberately not a modal. Finding a tunnel we did not create is
            // not a failure: ngPost opens, and it still posts to every server
            // that does not need the VPN. Interrupting the launch with a
            // dialog on every start -- for as long as the other instance keeps
            // its tunnel up -- makes the application feel broken when it is
            // not. The notice goes to the status bar and the VPN log; the
            // decision is offered where it belongs, in the VPN settings.
            _unattributedVpn = { true, legacyOwnerActive, diagnostic };
            statusBar()->showMessage(
                tr("The VPN configured in ngPost already seems to be running; "
                   "another ngPost may be using it. See VPN settings."),
                15000);
        });

        connect(vpn, &VpnManager::recoveryExhausted, this, [this, vpn](VpnManager::FailureKind) {
            const auto shutdownHold = _ngPost->holdShutdown();
            QMessageBox box(QMessageBox::Critical, tr("VPN recovery exhausted"),
                tr("The posting job is paused and preserved for a later resume."),
                QMessageBox::NoButton, this);
            QPushButton *retry = box.addButton(tr("Retry"), QMessageBox::AcceptRole);
            QPushButton *stop = box.addButton(tr("Stop and preserve for resume"),
                                               QMessageBox::RejectRole);
            box.exec();
            if (box.clickedButton() == retry && !vpn->retryVpn())
                QMessageBox::warning(this, tr("VPN recovery"),
                                     tr("The VPN recovery could not be restarted."));
            else if (box.clickedButton() == stop)
                _ngPost->stopActivePostingForResume();
        });
        onVpnStateChanged(vpn->state());
    }

    _ui->obfuscateMsgIdCB->setChecked(_ngPost->_obfuscateArticles);
    _ui->obfuscateFileNameCB->setChecked(_ngPost->_obfuscateFileName);
    _ui->keepNfoExtensionCB->setChecked(_ngPost->_keepNfoExtension);

    _ui->articleSizeEdit->setText(QString::number(_ngPost->articleSize()));
    _ui->articleSizeEdit->setValidator(wholeNumbers(100000, 10000000, _ui->articleSizeEdit));

    _ui->nbRetrySB->setRange(0, 15);
    _ui->nbRetrySB->setValue(NntpArticle::nbMaxTrySending());

    _ui->threadSB->setRange(0, 50);
    _ui->threadSB->setValue(_ngPost->_nbThreads);

    _ui->nzbPathEdit->setText(_ngPost->_nzbPath);
    _offeredNzbPath = QFileInfo(_ngPost->_nzbPath).absoluteFilePath();
    connect(_ui->nzbPathButton, &QAbstractButton::clicked, this, &MainWindow::onNzbPathClicked);
    connect(_ui->nzbPathEdit, &QLineEdit::returnPressed, this, &MainWindow::_offerNzbPathToTabs);
    _connectSettings();
}

//! The port of a server's row: the last valid one while the field holds none
//! (emptied, or being typed), as a port above 65535 used to be saved as 0.
static ushort portOf(QLineEdit *portEdit)
{
    // 0 for what is no port: empty, or above 65535.
    if (const ushort port = portEdit->text().toUShort())
        portEdit->setProperty("validPort", port);
    return static_cast<ushort>(portEdit->property("validPort").toUInt());
}

//! The host of a server's row: the last one while the field is emptied, for a
//! server only goes with its delete button.
static QString hostOf(QLineEdit *hostEdit)
{
    const QString host = hostEdit->text().trimmed();
    if (!host.isEmpty())
        hostEdit->setProperty("validHost", host);
    return hostEdit->property("validHost").toString();
}

//! Its connections, likewise: none used to be saved as 0.
static int connectionsOf(QLineEdit *nbConsEdit)
{
    if (nbConsEdit->hasAcceptableInput())
        nbConsEdit->setProperty("validConnections", nbConsEdit->text().toInt());
    return nbConsEdit->property("validConnections").toInt();
}

static void setUpPortEdit(QLineEdit *portEdit, ushort port)
{
    portEdit->setFrame(false);
    portEdit->setValidator(wholeNumbers(1, 65535, portEdit));
    portEdit->setProperty("validPort", port);
    portEdit->setText(QString::number(port));
    portEdit->setAlignment(Qt::AlignCenter);
}

void MainWindow::updateServers()
{
    // A post under way keeps reading the ones it connected with.
    _ngPost->retireNntpServers(std::exchange(_ngPost->_nntpServers, {}));

    int nbRows = _ui->serversTable->rowCount();
    for (int row = 0 ; row < nbRows; ++row)
    {
        int col = 0;
        bool isEnabled =  static_cast<CheckBoxCenterWidget*>(_ui->serversTable->cellWidget(row, col++))->isChecked();

        QLineEdit *hostEdit = static_cast<QLineEdit*>(_ui->serversTable->cellWidget(row, col++));
        const QString host = hostOf(hostEdit);
        if (host.isEmpty())
            continue; // a new row, not filled yet

        QLineEdit *portEdit = static_cast<QLineEdit*>(_ui->serversTable->cellWidget(row, col++));
        CheckBoxCenterWidget *sslCb = static_cast<CheckBoxCenterWidget*>(_ui->serversTable->cellWidget(row, col++));
        CheckBoxCenterWidget *vpnCb = static_cast<CheckBoxCenterWidget*>(_ui->serversTable->cellWidget(row, col++));
        QLineEdit *nbConsEdit = static_cast<QLineEdit*>(_ui->serversTable->cellWidget(row, col++));
        QLineEdit *userEdit = static_cast<QLineEdit*>(_ui->serversTable->cellWidget(row, col++));
        QLineEdit *passEdit = static_cast<QLineEdit*>(_ui->serversTable->cellWidget(row, col++));

        NntpServerParams *srvParams = new NntpServerParams(host, portOf(portEdit));
        srvParams->useSSL = sslCb->isChecked();
        srvParams->useVpn = vpnCb->isChecked();
        srvParams->nbCons = connectionsOf(nbConsEdit);
        srvParams->enabled = isEnabled;
        // Not shown in the table, kept with its row through rebuilds (87.1).
        srvParams->nzbCheck = hostEdit->property("nzbCheck").toBool();
        // The password stays with the row while its user is emptied.
        srvParams->user = userEdit->text().toStdString();
        srvParams->pass = passEdit->text().toStdString();
        srvParams->auth = !srvParams->user.empty();

        _ngPost->_nntpServers << srvParams;
    }
}

void MainWindow::_takeChoices()
{
    _ngPost->_genFrom  = _ui->uniqueFromCB->isChecked();
    _ngPost->_saveFrom = _ui->saveFromCB->isChecked();
    _ngPost->_autoCloseTabs = _ui->autoCloseCB->isChecked();
    _ngPost->_checkForUpdates = _ui->checkForUpdatesCB->isChecked();
    _ngPost->_obfuscateArticles = _ui->obfuscateMsgIdCB->isChecked();
    _ngPost->_obfuscateFileName = _ui->obfuscateFileNameCB->isChecked();
    _ngPost->_keepNfoExtension = _ui->keepNfoExtensionCB->isChecked();
}

void MainWindow::_takeThreads()
{
    _ngPost->_nbThreads = std::max(1, _ui->threadSB->value());
}

void MainWindow::_takeRetries()
{
    NntpArticle::setNbMaxRetry(static_cast<ushort>(_ui->nbRetrySB->value()));
}

void MainWindow::_takeFrom()
{
    QString from = _ui->fromEdit->text().trimmed();
    if (from.isEmpty())
        return;
    static const QRegularExpression email("\\w+@\\w+\\.\\w+");
    if (!email.match(from).hasMatch())
        from += QString("@%1.com").arg(_ngPost->aticleSignature().c_str());
    _ngPost->_from = _ngPost->escapeXML(from).toStdString();
}

void MainWindow::_takeGroups()
{
    // Pasted over several lines, or with spaces: one line of names in the file.
    static const QRegularExpression separators(QStringLiteral("[,\\s]+"));
    const QStringList groups = _ui->groupsEdit->toPlainText().split(separators, Qt::SkipEmptyParts);
    if (!groups.isEmpty())
        _ngPost->updateGroups(groups.join(QLatin1Char(',')));
}

void MainWindow::_takeArticleSize()
{
    if (_ui->articleSizeEdit->hasAcceptableInput())
        NgPost::sArticleSize = _ui->articleSizeEdit->text().toUInt();
}

void MainWindow::_takeNzbPath()
{
    const QFileInfo folder(_ui->nzbPathEdit->text());
    if (folder.isDir() && folder.isWritable())
        _ngPost->_nzbPath = folder.absoluteFilePath();
}

void MainWindow::_connectSettings()
{
    for (QCheckBox *box : { _ui->uniqueFromCB,
                            _ui->saveFromCB,
                            _ui->autoCloseCB,
                            _ui->checkForUpdatesCB,
                            _ui->obfuscateMsgIdCB,
                            _ui->obfuscateFileNameCB,
                            _ui->keepNfoExtensionCB })
        connect(box, &QAbstractButton::toggled, this, &MainWindow::_takeChoices);
    for (QSpinBox *box : { _ui->nbRetrySB, _ui->threadSB })
        box->setKeyboardTracking(false); // "1" is not a value while typing 15
    connect(_ui->threadSB, &QSpinBox::valueChanged, this, &MainWindow::_takeThreads);
    connect(_ui->nbRetrySB, &QSpinBox::valueChanged, this, &MainWindow::_takeRetries);
    connect(_ui->fromEdit, &QLineEdit::editingFinished, this, &MainWindow::_takeFrom);
    connect(_ui->articleSizeEdit, &QLineEdit::editingFinished, this, &MainWindow::_takeArticleSize);
    connect(_ui->nzbPathEdit, &QLineEdit::editingFinished, this, &MainWindow::_takeNzbPath);
    _ui->groupsEdit->installEventFilter(this); // taken when it loses the focus
}

void MainWindow::updateParams()
{
    for (QSpinBox *box : { _ui->nbRetrySB, _ui->threadSB })
        box->interpretText();
    _takeChoices();
    _takeThreads();
    _takeRetries();
    _takeFrom();
    _takeGroups();
    _takeArticleSize();
    _takeNzbPath();
    // The fixed password is no longer read from a widget here: it is owned by
    // the Compression settings dialog, which writes it straight into NgPost.
    _ngPost->enableAutoPacking(_ui->autoCompressCB->isChecked());
}

void MainWindow::takeSettings()
{
    updateServers();
    updateParams();
    if (_autoPostTab)
        _autoPostTab->udatePostingParams();
}

QString MainWindow::fixedArchivePassword() const
{
    return _ngPost->_rarPassFixed;
}

namespace {

static QString histHumanSize(qint64 bytes)
{
    if (bytes < 1024LL)
        return QStringLiteral("%1 B").arg(bytes);
    if (bytes < 1024LL * 1024)
        return QStringLiteral("%1 KB").arg(bytes / 1024.0, 0, 'f', 1);
    if (bytes < 1024LL * 1024 * 1024)
        return QStringLiteral("%1 MB").arg(bytes / (1024.0 * 1024), 0, 'f', 1);
    return QStringLiteral("%1 GB").arg(bytes / (1024.0 * 1024 * 1024), 0, 'f', 2);
}

static bool isDarkMode()
{
    return qApp->palette().color(QPalette::Window).lightness() < 128;
}

static QColor statusColor(const QString &status)
{
    const bool dark = isDarkMode();
    if (status == QStringLiteral("success"))
        return dark ? QColor(0x4C, 0xFF, 0x4C) : QColor(Qt::darkGreen);
    if (status == QStringLiteral("partial"))
        return QColor(0xFF, 0xA2, 0x00);
    if (status == QStringLiteral("failed"))
        return dark ? QColor(0xFF, 0x60, 0x60) : QColor(Qt::darkRed);
    if (status == QStringLiteral("cancelled"))
        return dark ? QColor(0xAA, 0xAA, 0xAA) : QColor(Qt::gray);
    if (status == QStringLiteral("resumable"))
        return dark ? QColor(0x66, 0xAA, 0xFF) : QColor(Qt::darkBlue);
    if (status == QStringLiteral("partial_resumable"))
        return QColor(0xFF, 0xA2, 0x00);
    if (status == QStringLiteral("posting"))
        return QColor(0xFF, 0xA2, 0x00);
    if (status == QStringLiteral("unknown"))
        return dark ? QColor(0xFF, 0x66, 0xFF) : QColor(Qt::darkMagenta);
    return qApp->palette().color(QPalette::WindowText);
}

//! Empties \a chart before it is filled again. removeAllSeries() deletes the
//! series, but removeAxis() only hands each axis back, parentless: without the
//! deleteLater() every refresh would leak them. Later, not now, because the
//! chart drops the axis' graphics item with a deleteLater() of its own.
static void clearChart(QChart *chart)
{
    chart->removeAllSeries();
    for (QAbstractAxis *axis : chart->axes()) {
        chart->removeAxis(axis);
        axis->deleteLater();
    }
}

} // namespace

void MainWindow::_retranslateHistoryTab()
{
    if (!_innerHistoryTabs)
        return;

    // Inner tab labels
    _innerHistoryTabs->setTabText(0, tr("History"));
    _innerHistoryTabs->setTabText(1, tr("Stats"));
    _innerHistoryTabs->setTabText(2, tr("Resume"));

    // Banner
    if (_bannerLabel && _bannerLabel->isVisible()) {
        // Re-emit the count from the current text is fragile; just retranslate the format.
        // The actual count will be refreshed next time _buildHistoryTab triggers the banner.
    }
    if (_bannerResumeBtn)
        _bannerResumeBtn->setText(tr("Open Resume \342\206\222"));

    // History filter row 1
    if (_histSearchLabel)  _histSearchLabel->setText(tr("Search:"));
    if (_histStatusLabel)  _histStatusLabel->setText(tr("Status:"));
    if (_histRefreshBtn)   _histRefreshBtn->setText(tr("Refresh"));
    if (_histExportCsvBtn) _histExportCsvBtn->setText(tr("Export CSV\342\200\246"));
    if (_historySearchEdit)
        _historySearchEdit->setPlaceholderText(tr("Search name, NZB, archive\342\200\246"));
    if (_historyStatusFilter) {
        const int cur = _historyStatusFilter->currentIndex();
        _historyStatusFilter->setItemText(0, tr("All statuses"));
        _historyStatusFilter->setCurrentIndex(cur);
    }
    if (_historyPassFilter)  _historyPassFilter->setText(tr("Has password"));

    // History filter row 2
    if (_histFromLabel)  _histFromLabel->setText(tr("From:"));
    if (_histToLabel)    _histToLabel->setText(tr("To:"));
    if (_histGroupLabel) _histGroupLabel->setText(tr("Group:"));
    if (_historyGroupEdit)
        _historyGroupEdit->setPlaceholderText(tr("Group filter\342\200\246"));
    if (_historyErrorsFilter) _historyErrorsFilter->setText(tr("Has errors"));
    if (_histClearBtn) {
        _histClearBtn->setText(tr("Clear"));
        _histClearBtn->setToolTip(tr("Clear all filters"));
    }
    if (_histPrevPageBtn) _histPrevPageBtn->setText(tr("Previous"));
    if (_histNextPageBtn) _histNextPageBtn->setText(tr("Next"));
    if (_historyDateFrom) _historyDateFrom->setSpecialValueText(tr("Any date"));
    if (_historyDateTo)   _historyDateTo->setSpecialValueText(tr("Any date"));

    // History table headers
    if (_historyTable)
        _historyTable->setHorizontalHeaderLabels({
            tr("Date"), tr("Name"), tr("Status"), tr("Size"), tr("Speed"),
            tr("Files"), tr("Articles"), tr("Failed"), tr("Groups"), tr("Password"), tr("NZB path")});

    // History detail panel
    if (_historyDetailInfo && _historyDetailInfo->text().contains("Select a post"))
        _historyDetailInfo->setText(tr("<i>Select a post to see its details.</i>"));
    if (_histRegenNzbBtn)  _histRegenNzbBtn->setText(tr("Regenerate NZB\342\200\246"));
    if (_histExportInfoBtn) _histExportInfoBtn->setText(tr("Export info file\342\200\246"));
    if (_histCopyPassBtn)  _histCopyPassBtn->setText(tr("Copy password"));
    if (_histPurgePassBtn) _histPurgePassBtn->setText(tr("Purge password"));
    if (_histOpenNzbBtn)   _histOpenNzbBtn->setText(tr("Open NZB location"));
    if (_histDeleteBtn)    _histDeleteBtn->setText(tr("Delete entry"));

    // Stats filter bar
    if (_statsPeriodLabel) _statsPeriodLabel->setText(tr("Period:"));
    if (_statsGroupLabel)  _statsGroupLabel->setText(tr("Group:"));
    if (_statsRefreshBtn)  _statsRefreshBtn->setText(tr("Refresh"));
    if (_statsPeriodFilter) {
        const int cur = _statsPeriodFilter->currentIndex();
        _statsPeriodFilter->setItemText(0, tr("Last 7 days"));
        _statsPeriodFilter->setItemText(1, tr("Last 30 days"));
        _statsPeriodFilter->setItemText(2, tr("Last 90 days"));
        _statsPeriodFilter->setItemText(3, tr("This year"));
        _statsPeriodFilter->setItemText(4, tr("All time"));
        _statsPeriodFilter->setCurrentIndex(cur);
    }
    if (_statsGroupFilter && _statsGroupFilter->count() > 0)
        _statsGroupFilter->setItemText(0, tr("All groups"));

    // Stats inner tabs
    if (_statsInnerTabs) {
        _statsInnerTabs->setTabText(0, tr("Timeline"));
        _statsInnerTabs->setTabText(1, tr("By group"));
        _statsInnerTabs->setTabText(2, tr("Top posts"));
    }
    if (_statsTimelineChart) _statsTimelineChart->setTitle(tr("Volume and failures per day"));
    if (_statsGroupChart)    _statsGroupChart->setTitle(tr("Posts by newsgroup"));
    if (_statsTopTable)
        _statsTopTable->setHorizontalHeaderLabels({
            tr("Name"), tr("Date"), tr("Size"), tr("Status"), tr("Groups")});

    // Resume tab
    if (_resumeDetailInfo && _resumeDetailInfo->text().contains("Select a post"))
        _resumeDetailInfo->setText(tr("<i>Select a post to see resume details.</i>"));
    if (_resumeTable)
        _resumeTable->setHorizontalHeaderLabels({
            tr("Name"), tr("Status"), tr("Posted"), tr("To repost"), tr("Unknown"), tr("Reason")});
    if (_resumeResumeBtn) {
        _resumeResumeBtn->setText(tr("Resume"));
        _resumeResumeBtn->setToolTip(tr("Resume posting the selected post(s) from where they stopped"));
    }
    if (_resumeAbandonBtn) {
        _resumeAbandonBtn->setText(tr("Abandon"));
        _resumeAbandonBtn->setToolTip(tr("Mark selected post(s) as abandoned (keep history entry)"));
    }
    if (_resumePurgeBtn) {
        _resumePurgeBtn->setText(tr("Purge resume data"));
        _resumePurgeBtn->setToolTip(tr("Delete the technical resume data for selected post(s)"));
    }
    if (_resumeIgnoreBtn) {
        _resumeIgnoreBtn->setText(tr("Ignore (session)"));
        _resumeIgnoreBtn->setToolTip(tr("Hide selected post(s) from this view for this session"));
    }
    if (_resumeDeleteBtn) {
        _resumeDeleteBtn->setText(tr("Delete entry"));
        _resumeDeleteBtn->setToolTip(tr("Permanently delete selected post(s) from the history database"));
    }
    if (_resumeRefreshBtn) _resumeRefreshBtn->setText(tr("Refresh"));
}

QWidget *MainWindow::_buildHistoryTab()
{
    QWidget *root = new QWidget(_ui->postTabWidget);
    QVBoxLayout *rootLayout = new QVBoxLayout(root);
    rootLayout->setContentsMargins(4, 4, 4, 4);

    // Banner: shown when resumable posts exist
    _bannerLabel = new QLabel(root);
    _bannerLabel->setVisible(false);
    _bannerLabel->setStyleSheet(
        "QLabel { border: 2px solid #FFA200; color: palette(windowText); "
        "padding: 6px; border-radius: 4px; }");
    _bannerResumeBtn = new QPushButton(tr("Open Resume \342\206\222"), root);
    _bannerResumeBtn->setFlat(true);
    _bannerResumeBtn->setCursor(Qt::PointingHandCursor);
    _bannerResumeBtn->setVisible(false);
    QHBoxLayout *bannerRow = new QHBoxLayout();
    bannerRow->addWidget(_bannerLabel, 1);
    bannerRow->addWidget(_bannerResumeBtn);
    rootLayout->addLayout(bannerRow);

    _innerHistoryTabs = new QTabWidget(root);
    rootLayout->addWidget(_innerHistoryTabs);

    // ===== Tab 0: History =====
    QWidget *histTab = new QWidget(_innerHistoryTabs);
    QVBoxLayout *histLayout = new QVBoxLayout(histTab);
    histLayout->setContentsMargins(4, 4, 4, 4);

    _buildHistoryFilters(histTab, histLayout);

    // Splitter: table / detail panel
    QSplitter *histSplitter = new QSplitter(Qt::Vertical, histTab);
    histLayout->addWidget(histSplitter);

    _buildHistoryTable(histSplitter);

    _buildHistoryDetail(histSplitter);

    QHBoxLayout *historyPageRow = new QHBoxLayout();
    _histPrevPageBtn = new QPushButton(tr("Previous"), histTab);
    _histNextPageBtn = new QPushButton(tr("Next"), histTab);
    _histPageLabel = new QLabel(histTab);
    _histPrevPageBtn->setEnabled(false);
    _histNextPageBtn->setEnabled(false);
    _histPageLabel->setAlignment(Qt::AlignCenter);
    historyPageRow->addStretch();
    historyPageRow->addWidget(_histPrevPageBtn);
    historyPageRow->addWidget(_histPageLabel);
    historyPageRow->addWidget(_histNextPageBtn);
    historyPageRow->addStretch();
    histLayout->addLayout(historyPageRow);

    _innerHistoryTabs->addTab(histTab, tr("History"));

    _buildHistoryStats();

    _buildHistoryResume();

    _connectHistoryControls();

    // ===== Initial data load =====
    _refreshHistoryViews();

    return root;
}

void MainWindow::_buildHistoryFilters(QWidget *histTab, QVBoxLayout *histLayout)
{
    // Filter row 1: search / status / password
    QHBoxLayout *filterRow1 = new QHBoxLayout();
    _historySearchEdit = new QLineEdit(histTab);
    _historySearchEdit->setPlaceholderText(tr("Search name, NZB, archive\342\200\246"));
    _historyStatusFilter = new QComboBox(histTab);
    _historyStatusFilter->addItems({tr("All statuses"),
                                    QStringLiteral("success"),
                                    QStringLiteral("partial"),
                                    QStringLiteral("failed"),
                                    QStringLiteral("cancelled"),
                                    QStringLiteral("resumable"),
                                    QStringLiteral("posting"),
                                    QStringLiteral("unknown")});
    _historyPassFilter = new QCheckBox(tr("Has password"), histTab);
    _histRefreshBtn   = new QPushButton(tr("Refresh"), histTab);
    _histExportCsvBtn = new QPushButton(tr("Export CSV\342\200\246"), histTab);
    _histSearchLabel = new QLabel(tr("Search:"), histTab);
    filterRow1->addWidget(_histSearchLabel);
    filterRow1->addWidget(_historySearchEdit, 1);
    _histStatusLabel = new QLabel(tr("Status:"), histTab);
    filterRow1->addWidget(_histStatusLabel);
    filterRow1->addWidget(_historyStatusFilter);
    filterRow1->addWidget(_historyPassFilter);
    filterRow1->addWidget(_histRefreshBtn);
    filterRow1->addWidget(_histExportCsvBtn);
    histLayout->addLayout(filterRow1);

    // Filter row 2: date range / group / errors
    QHBoxLayout *filterRow2 = new QHBoxLayout();
    _historyDateFrom = new QDateEdit(histTab);
    _historyDateFrom->setCalendarPopup(true);
    _historyDateFrom->setDisplayFormat(QStringLiteral("yyyy-MM-dd"));
    _historyDateFrom->setSpecialValueText(tr("Any date"));
    _historyDateFrom->setMinimumDate(QDate(2000, 1, 1));
    _historyDateFrom->setDate(_historyDateFrom->minimumDate());

    _historyDateTo = new QDateEdit(histTab);
    _historyDateTo->setCalendarPopup(true);
    _historyDateTo->setDisplayFormat(QStringLiteral("yyyy-MM-dd"));
    _historyDateTo->setSpecialValueText(tr("Any date"));
    _historyDateTo->setMinimumDate(QDate(2000, 1, 1));
    _historyDateTo->setDate(_historyDateTo->minimumDate());

    _historyGroupEdit = new QLineEdit(histTab);
    _historyGroupEdit->setPlaceholderText(tr("Group filter\342\200\246"));
    _historyGroupEdit->setMaximumWidth(200);

    _historyErrorsFilter = new QCheckBox(tr("Has errors"), histTab);

    _histClearBtn = new QPushButton(tr("Clear"), histTab);
    _histClearBtn->setToolTip(tr("Clear all filters"));

    _histFromLabel  = new QLabel(tr("From:"), histTab);
    _histToLabel    = new QLabel(tr("To:"), histTab);
    _histGroupLabel = new QLabel(tr("Group:"), histTab);
    filterRow2->addWidget(_histFromLabel);
    filterRow2->addWidget(_historyDateFrom);
    filterRow2->addWidget(_histToLabel);
    filterRow2->addWidget(_historyDateTo);
    filterRow2->addWidget(_histGroupLabel);
    filterRow2->addWidget(_historyGroupEdit);
    filterRow2->addWidget(_historyErrorsFilter);
    filterRow2->addWidget(_histClearBtn);
    filterRow2->addStretch();
    histLayout->addLayout(filterRow2);
}

void MainWindow::_buildHistoryTable(QSplitter *histSplitter)
{
    // History table — 11 columns
    _historyTable = new QTableWidget(histSplitter);
    _historyTable->setObjectName(QStringLiteral("historyTable"));
    _historyTable->setColumnCount(11);
    _historyTable->setHorizontalHeaderLabels({
        tr("Date"), tr("Name"), tr("Status"), tr("Size"), tr("Speed"),
        tr("Files"), tr("Articles"), tr("Failed"), tr("Groups"), tr("Password"), tr("NZB path")});
    _historyTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    _historyTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    _historyTable->setSelectionMode(QAbstractItemView::ExtendedSelection);
    _historyTable->setSortingEnabled(true);
    QHeaderView *historyHeader = _historyTable->horizontalHeader();
    historyHeader->setStretchLastSection(false);
    // Every column is draggable, the name one included. It used to be a Stretch
    // section so that it filled the width, but the header sizes those itself
    // and the mouse cannot touch them -- the name column, the widest and the
    // first one anybody wants to narrow, could not be resized at all. The room
    // is now given to it by _fitHistoryColumns(), which steps aside for good as
    // soon as the user drags a column of their own.
    historyHeader->setSectionResizeMode(QHeaderView::Interactive);

    // A drag fires one of these per pixel: the widths are written to the
    // settings once it has settled, not five hundred times on the way.
    _historyColumnsSaveTimer = new QTimer(this);
    _historyColumnsSaveTimer->setSingleShot(true);
    _historyColumnsSaveTimer->setInterval(500);
    connect(_historyColumnsSaveTimer, &QTimer::timeout, this, &MainWindow::_saveHistoryColumns);

    connect(historyHeader, &QHeaderView::sectionResized, this, [this](int, int, int) {
        if (_resizingHistoryColumns)
            return;
        _historyColumnsResizedByUser = true;
        _historyColumnsSaveTimer->start();
    });
    // The name column follows the width of the table until then.
    _historyTable->viewport()->installEventFilter(this);

    // Right click on the header hands the columns back to ngPost.
    historyHeader->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(historyHeader, &QWidget::customContextMenuRequested,
            this, &MainWindow::_onHistoryHeaderContextMenu);

    _historyTable->verticalHeader()->hide();
    _historyTable->setContextMenuPolicy(Qt::CustomContextMenu);

    // Last, once the header is wired: widths kept from the previous run.
    _restoreHistoryColumns();
    histSplitter->addWidget(_historyTable);
}

void MainWindow::_buildHistoryDetail(QSplitter *histSplitter)
{
    // Detail panel
    QWidget *detailPanel = new QWidget(histSplitter);
    QVBoxLayout *detailLayout = new QVBoxLayout(detailPanel);
    detailLayout->setContentsMargins(4, 4, 4, 4);
    QScrollArea *detailScroll = new QScrollArea(detailPanel);
    detailScroll->setObjectName(QStringLiteral("historyDetailScroll"));
    detailScroll->setWidgetResizable(true);
    detailScroll->setFrameShape(QFrame::NoFrame);
    detailScroll->setSizeAdjustPolicy(QAbstractScrollArea::AdjustIgnored);
    detailScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    detailScroll->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    detailScroll->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    _historyDetailInfo = new QLabel(
        tr("<i>Select a post to see its details.</i>"), detailScroll);
    _historyDetailInfo->setObjectName(QStringLiteral("historyDetailInfo"));
    _historyDetailInfo->setWordWrap(true);
    _historyDetailInfo->setTextFormat(Qt::RichText);
    _historyDetailInfo->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    _historyDetailInfo->setTextInteractionFlags(Qt::TextSelectableByMouse);
    _historyDetailInfo->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    _historyDetailInfo->setMinimumSize(0, 0);
    detailScroll->setWidget(_historyDetailInfo);
    detailLayout->addWidget(detailScroll, 1);

    QHBoxLayout *detailActions = new QHBoxLayout();
    _histRegenNzbBtn  = new QPushButton(tr("Regenerate NZB\342\200\246"), detailPanel);
    _histExportInfoBtn = new QPushButton(tr("Export info file\342\200\246"), detailPanel);
    _histCopyPassBtn  = new QPushButton(tr("Copy password"), detailPanel);
    _histPurgePassBtn = new QPushButton(tr("Purge password"), detailPanel);
    _histOpenNzbBtn   = new QPushButton(tr("Open NZB location"), detailPanel);
    _histDeleteBtn    = new QPushButton(tr("Delete entry"), detailPanel);
    _histDeleteBtn->setStyleSheet("QPushButton { color: #dd4444; }");
    for (QPushButton *btn : {_histRegenNzbBtn, _histExportInfoBtn, _histCopyPassBtn,
                             _histPurgePassBtn, _histOpenNzbBtn, _histDeleteBtn})
        btn->setEnabled(false);
    detailActions->addWidget(_histRegenNzbBtn);
    detailActions->addWidget(_histExportInfoBtn);
    detailActions->addWidget(_histCopyPassBtn);
    detailActions->addWidget(_histPurgePassBtn);
    detailActions->addWidget(_histOpenNzbBtn);
    detailActions->addStretch();
    detailActions->addWidget(_histDeleteBtn);
    detailLayout->addLayout(detailActions);
    histSplitter->addWidget(detailPanel);
    histSplitter->setStretchFactor(0, 3);
    histSplitter->setStretchFactor(1, 1);
}

void MainWindow::_buildHistoryStats()
{
    // ===== Tab 1: Stats =====
    QWidget *statsTab = new QWidget(_innerHistoryTabs);
    QVBoxLayout *statsLayout = new QVBoxLayout(statsTab);
    statsLayout->setContentsMargins(4, 4, 4, 4);

    // Stats filter bar
    QHBoxLayout *statsFilterBar = new QHBoxLayout();
    _statsPeriodFilter = new QComboBox(statsTab);
    _statsPeriodFilter->addItems({tr("Last 7 days"), tr("Last 30 days"), tr("Last 90 days"),
                                  tr("This year"), tr("All time")});
    _statsPeriodFilter->setCurrentIndex(1);
    _statsGroupFilter = new QComboBox(statsTab);
    _statsGroupFilter->addItem(tr("All groups"));
    _statsRefreshBtn = new QPushButton(tr("Refresh"), statsTab);
    _statsPeriodLabel = new QLabel(tr("Period:"), statsTab);
    _statsGroupLabel  = new QLabel(tr("Group:"), statsTab);
    statsFilterBar->addWidget(_statsPeriodLabel);
    statsFilterBar->addWidget(_statsPeriodFilter);
    statsFilterBar->addWidget(_statsGroupLabel);
    statsFilterBar->addWidget(_statsGroupFilter);
    statsFilterBar->addWidget(_statsRefreshBtn);
    statsFilterBar->addStretch();
    statsLayout->addLayout(statsFilterBar);

    // Stats inner tabs: Timeline / By group / Top posts
    _statsInnerTabs = new QTabWidget(statsTab);
    statsLayout->addWidget(_statsInnerTabs, 1);

    const QChart::ChartTheme chartTheme = isDarkMode()
                                              ? QChart::ChartThemeDark
                                              : QChart::ChartThemeLight;

    _statsTimelineChart = new QChart();
    _statsTimelineChart->setTheme(chartTheme);
    _statsTimelineChart->setTitle(tr("Volume and failures per day"));
    _statsTimelineChart->legend()->setVisible(true);
    QChartView *timelineView = new QChartView(_statsTimelineChart, statsTab);
    timelineView->setRenderHint(QPainter::Antialiasing);
    _statsInnerTabs->addTab(timelineView, tr("Timeline"));

    _statsGroupChart = new QChart();
    _statsGroupChart->setTheme(chartTheme);
    _statsGroupChart->setTitle(tr("Posts by newsgroup"));
    _statsGroupChart->legend()->setVisible(false);
    QChartView *groupView = new QChartView(_statsGroupChart, statsTab);
    groupView->setRenderHint(QPainter::Antialiasing);
    _statsInnerTabs->addTab(groupView, tr("By group"));

    _statsTopTable = new QTableWidget(statsTab);
    _statsTopTable->setColumnCount(5);
    _statsTopTable->setHorizontalHeaderLabels({
        tr("Name"), tr("Date"), tr("Size"), tr("Status"), tr("Groups")});
    _statsTopTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    _statsTopTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    _statsTopTable->setSelectionMode(QAbstractItemView::SingleSelection);
    _statsTopTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    _statsTopTable->verticalHeader()->hide();
    _statsInnerTabs->addTab(_statsTopTable, tr("Top posts"));

    _innerHistoryTabs->addTab(statsTab, tr("Stats"));
}

void MainWindow::_buildHistoryResume()
{
    // ===== Tab 2: Resume =====
    QWidget *resumeTab = new QWidget(_innerHistoryTabs);
    QVBoxLayout *resumeLayout = new QVBoxLayout(resumeTab);
    resumeLayout->setContentsMargins(4, 4, 4, 4);

    _resumeDetailInfo = new QLabel(tr("<i>Select a post to see resume details.</i>"), resumeTab);
    _resumeDetailInfo->setWordWrap(true);
    _resumeDetailInfo->setTextFormat(Qt::RichText);
    resumeLayout->addWidget(_resumeDetailInfo);

    _resumeTable = new QTableWidget(resumeTab);
    _resumeTable->setColumnCount(6);
    _resumeTable->setHorizontalHeaderLabels({
        tr("Name"), tr("Status"), tr("Posted"), tr("To repost"), tr("Unknown"), tr("Reason")});
    _resumeTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    _resumeTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    _resumeTable->setSelectionMode(QAbstractItemView::MultiSelection);
    _resumeTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    _resumeTable->verticalHeader()->hide();
    resumeLayout->addWidget(_resumeTable, 1);

    QHBoxLayout *resumeActions = new QHBoxLayout();
    _resumeResumeBtn  = new QPushButton(tr("Resume"), resumeTab);
    _resumeAbandonBtn = new QPushButton(tr("Abandon"), resumeTab);
    _resumePurgeBtn   = new QPushButton(tr("Purge resume data"), resumeTab);
    _resumeIgnoreBtn  = new QPushButton(tr("Ignore (session)"), resumeTab);
    _resumeDeleteBtn  = new QPushButton(tr("Delete entry"), resumeTab);
    _resumeRefreshBtn = new QPushButton(tr("Refresh"), resumeTab);
    _resumeResumeBtn->setToolTip(tr("Resume posting the selected post(s) from where they stopped"));
    _resumeAbandonBtn->setToolTip(tr("Mark selected post(s) as abandoned (keep history entry)"));
    _resumePurgeBtn->setToolTip(tr("Delete the technical resume data for selected post(s)"));
    _resumeIgnoreBtn->setToolTip(tr("Hide selected post(s) from this view for this session"));
    _resumeDeleteBtn->setToolTip(tr("Permanently delete selected post(s) from the history database"));
    _resumeDeleteBtn->setStyleSheet("QPushButton { color: #dd4444; }");
    for (QPushButton *btn : {_resumeResumeBtn, _resumeAbandonBtn, _resumePurgeBtn,
                             _resumeIgnoreBtn, _resumeDeleteBtn})
        btn->setEnabled(false);
    resumeActions->addWidget(_resumeResumeBtn);
    resumeActions->addWidget(_resumeAbandonBtn);
    resumeActions->addWidget(_resumePurgeBtn);
    resumeActions->addWidget(_resumeIgnoreBtn);
    resumeActions->addStretch();
    resumeActions->addWidget(_resumeDeleteBtn);
    resumeActions->addWidget(_resumeRefreshBtn);
    resumeLayout->addLayout(resumeActions);

    _innerHistoryTabs->addTab(resumeTab, tr("Resume"));
}

void MainWindow::_connectHistoryControls()
{
    // ===== Connect signals =====
    auto refreshFirstHistoryPage = [this]() {
        _historyPageOffset = 0;
        _refreshHistoryViews();
    };
    connect(_histRefreshBtn,      &QPushButton::clicked,  this, &MainWindow::_onHistoryRefresh);
    connect(_resumeRefreshBtn,    &QPushButton::clicked,  this, &MainWindow::_onHistoryRefresh);
    connect(_innerHistoryTabs, &QTabWidget::currentChanged, this, [this] {
        _refreshHistoryIfStale();
    });
    connect(_histExportCsvBtn,    &QPushButton::clicked,  this, &MainWindow::_onHistoryExportCsv);
    connect(_historySearchEdit,   &QLineEdit::returnPressed, this, refreshFirstHistoryPage);
    connect(_historyStatusFilter, qOverload<int>(&QComboBox::currentIndexChanged),
            this, [refreshFirstHistoryPage](int) { refreshFirstHistoryPage(); });
    connect(_historyPassFilter,   &QCheckBox::toggled,
            this, [refreshFirstHistoryPage](bool) { refreshFirstHistoryPage(); });
    connect(_historyErrorsFilter, &QCheckBox::toggled,
            this, [refreshFirstHistoryPage](bool) { refreshFirstHistoryPage(); });
    connect(_historyDateFrom,     &QDateEdit::dateChanged,
            this, [refreshFirstHistoryPage](const QDate &) { refreshFirstHistoryPage(); });
    connect(_historyDateTo,       &QDateEdit::dateChanged,
            this, [refreshFirstHistoryPage](const QDate &) { refreshFirstHistoryPage(); });
    connect(_historyGroupEdit,    &QLineEdit::returnPressed, this, refreshFirstHistoryPage);
    connect(_histPrevPageBtn,     &QPushButton::clicked,  this, &MainWindow::_onHistoryPreviousPage);
    connect(_histNextPageBtn,     &QPushButton::clicked,  this, &MainWindow::_onHistoryNextPage);
    connect(_histClearBtn,        &QPushButton::clicked,  this, [this]() {
        _historySearchEdit->clear();
        _historyStatusFilter->setCurrentIndex(0);
        _historyPassFilter->setChecked(false);
        _historyErrorsFilter->setChecked(false);
        _historyDateFrom->setDate(_historyDateFrom->minimumDate());
        _historyDateTo->setDate(_historyDateTo->minimumDate());
        _historyGroupEdit->clear();
        _historyPageOffset = 0;
        _onHistoryRefresh();
    });
    connect(_historyTable,        &QTableWidget::currentCellChanged,
            this, [this](int row, int, int, int) { _onHistoryRowSelected(row); });
    connect(_histRegenNzbBtn,     &QPushButton::clicked,  this, &MainWindow::_onHistoryRegenNzb);
    connect(_histExportInfoBtn,   &QPushButton::clicked,  this, &MainWindow::_onHistoryExportInfo);
    connect(_histCopyPassBtn,     &QPushButton::clicked,  this, &MainWindow::_onHistoryCopyPassword);
    connect(_histPurgePassBtn,    &QPushButton::clicked,  this, &MainWindow::_onHistoryPurgePassword);
    connect(_histDeleteBtn,       &QPushButton::clicked,  this, &MainWindow::_onHistoryDeleteEntry);
    // Del key triggers the delete button, but only while the history table has
    // focus (so it never fires from the resume tab or a text field).
    auto *histDeleteShortcut = new QShortcut(QKeySequence::Delete, _historyTable);
    histDeleteShortcut->setContext(Qt::WidgetShortcut);
    connect(histDeleteShortcut,   &QShortcut::activated,  this, &MainWindow::_onHistoryDeleteEntry);
    connect(_histOpenNzbBtn,      &QPushButton::clicked,  this, &MainWindow::_onHistoryOpenNzb);
    connect(_historyTable,        &QTableWidget::customContextMenuRequested,
            this, &MainWindow::_onHistoryContextMenu);
    connect(_statsRefreshBtn,     &QPushButton::clicked,  this, &MainWindow::_onStatsRefresh);
    connect(_statsPeriodFilter,   qOverload<int>(&QComboBox::currentIndexChanged),
            this, &MainWindow::_onStatsRefresh);
    connect(_statsGroupFilter,    qOverload<int>(&QComboBox::currentIndexChanged),
            this, &MainWindow::_onStatsRefresh);
    connect(_resumeTable,         &QTableWidget::itemSelectionChanged,
            this, &MainWindow::_onResumeSelectionChanged);
    connect(_resumeResumeBtn,     &QPushButton::clicked,  this, &MainWindow::_onResumePost);
    connect(_resumeAbandonBtn,    &QPushButton::clicked,  this, &MainWindow::_onResumeAbandon);
    connect(_resumePurgeBtn,      &QPushButton::clicked,  this, &MainWindow::_onResumePurge);
    connect(_resumeIgnoreBtn,     &QPushButton::clicked,  this, &MainWindow::_onResumeIgnore);
    connect(_resumeDeleteBtn,     &QPushButton::clicked,  this, &MainWindow::_onResumeDeleteEntries);
    connect(_bannerResumeBtn, &QPushButton::clicked, this, [this]() {
        _innerHistoryTabs->setCurrentIndex(2);
    });
}

void MainWindow::_refreshHistoryViews(bool rewindEmptyPage)
{
    PostHistoryService *history = _ngPost ? _ngPost->historyService() : nullptr;
    if (!history)
        return;
    _historyStale = false; // what leaves the queue from now on marks it again

    PostHistoryStore::ListFilter filter;
    if (_historyStatusFilter && _historyStatusFilter->currentIndex() > 0)
        filter.status = _historyStatusFilter->currentText();
    if (_historySearchEdit)
        filter.search = _historySearchEdit->text().trimmed();
    filter.onlyWithPassword = _historyPassFilter && _historyPassFilter->isChecked();
    filter.onlyWithErrors   = _historyErrorsFilter && _historyErrorsFilter->isChecked();
    if (_historyGroupEdit)
        filter.group = _historyGroupEdit->text().trimmed();
    if (_historyDateFrom && _historyDateFrom->date() > _historyDateFrom->minimumDate())
        filter.dateFrom = _historyDateFrom->date().toString(Qt::ISODate);
    if (_historyDateTo && _historyDateTo->date() > _historyDateTo->minimumDate())
        filter.dateTo = _historyDateTo->date().toString(Qt::ISODate);
    filter.limit = sHistoryPageSize;
    filter.offset = _historyPageOffset > 0 ? _historyPageOffset : 0;
    _historyPageOffset = filter.offset;

    const QSet<qint64> ignoredResumeIds = _ignoredResumeIds;
    const int generation = ++_historyRefreshGeneration;
    history->requestHistorySnapshot(filter, ignoredResumeIds, this, [this, generation, rewindEmptyPage](const PostHistoryService::HistorySnapshot &snapshot) {
        if (generation != _historyRefreshGeneration)
            return;
        if (!snapshot.error.isEmpty()) {
            statusBar()->showMessage(tr("History refresh failed: %1").arg(snapshot.error), 6000);
            _historyStale = true; // still to read: tried again when shown (review 130.3)
            return;
        }

        if (!_historyTable || !_resumeTable)
            return;

        if (rewindEmptyPage && snapshot.posts.isEmpty() && snapshot.hasPreviousPage) {
            _historyPageOffset = qMax(0, _historyPageOffset - sHistoryPageSize);
            _refreshHistoryViews();
            return;
        }

        _historyTable->setSortingEnabled(false);
        const QList<PostHistoryStore::PostSummary> posts = snapshot.posts;
        _historyTable->setRowCount(posts.size());
        for (int row = 0; row < posts.size(); ++row) {
            const PostHistoryStore::PostSummary &p = posts.at(row);
            const QStringList values = {
                p.createdAt,
                p.nzbName,
                p.status,
                histHumanSize(p.sizeBytes),
                p.avgSpeed,
                QString::number(p.nbFiles),
                QString::number(p.nbArticles),
                p.nbFailedArticles > 0 ? QString::number(p.nbFailedArticles) : QString(),
                p.groups,
                p.hasPassword ? QStringLiteral("***") : QString(),
                p.nzbPath
            };
            for (int col = 0; col < values.size(); ++col) {
                auto *item = new QTableWidgetItem(values.at(col));
                if (col == 2)
                    item->setForeground(statusColor(p.status));
                item->setData(Qt::UserRole, p.id);
                _historyTable->setItem(row, col, item);
            }
        }
        _fitHistoryColumns(true);
        _historyTable->setSortingEnabled(true);

        if (_histPrevPageBtn)
            _histPrevPageBtn->setEnabled(snapshot.hasPreviousPage);
        if (_histNextPageBtn)
            _histNextPageBtn->setEnabled(snapshot.hasNextPage);
        if (_histPageLabel) {
            if (posts.isEmpty())
                _histPageLabel->setText(tr("No entries"));
            else
                _histPageLabel->setText(tr("Entries %1-%2")
                                            .arg(snapshot.pageOffset + 1)
                                            .arg(snapshot.pageOffset + posts.size()));
        }

        // Nothing left to send but its NZB: the queue engine's alone (C6.5d).
        QList<PostHistoryService::ResumeRow> resumeRows;
        for (const PostHistoryService::ResumeRow &resume : snapshot.resumeRows)
            if (_ngPost->queueEngineEnabled() || resume.state != QLatin1String("finalization_only"))
                resumeRows << resume;
        const int resumableCount = static_cast<int>(resumeRows.size());
        if (_bannerLabel) {
            _bannerLabel->setText(tr("%1 post(s) can be resumed.").arg(resumableCount));
            _bannerLabel->setVisible(resumableCount > 0);
        }
        if (_bannerResumeBtn)
            _bannerResumeBtn->setVisible(resumableCount > 0);

        _resumeTable->setRowCount(0);
        for (const PostHistoryService::ResumeRow &resume : std::as_const(resumeRows)) {
            const int row = _resumeTable->rowCount();
            _resumeTable->setRowCount(row + 1);
            const QStringList values = {
                resume.name, resume.state,
                QString::number(resume.postedArticles),
                QString::number(resume.pendingArticles + resume.failedArticles),
                QString::number(resume.unknownArticles), resume.reason
            };
            for (int col = 0; col < values.size(); ++col) {
                auto *item = new QTableWidgetItem(values.at(col));
                if (col == 1)
                    item->setForeground(statusColor(resume.status));
                item->setData(Qt::UserRole, resume.postId);
                _resumeTable->setItem(row, col, item);
            }
        }
        _resumeTable->resizeColumnsToContents();
        _resumeTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);

        // Reset selection state only after a successful snapshot.
        _selectedHistoryId = 0;
        for (QPushButton *btn : {_histRegenNzbBtn, _histCopyPassBtn, _histPurgePassBtn,
                                 _histOpenNzbBtn, _histDeleteBtn})
            if (btn) btn->setEnabled(false);
        for (QPushButton *btn : {_resumeResumeBtn, _resumeAbandonBtn, _resumePurgeBtn,
                                 _resumeIgnoreBtn, _resumeDeleteBtn})
            if (btn) btn->setEnabled(false);
        if (_historyDetailInfo)
            _historyDetailInfo->setText(tr("<i>Select a post to see its details.</i>"));
        if (_resumeDetailInfo)
            _resumeDetailInfo->setText(tr("<i>Select a post to see resume details.</i>"));
    });

    _onStatsRefresh();
}

void MainWindow::_fitHistoryColumns(bool toContents)
{
    // Widths belong to the user from the moment they drag one: a refresh, or a
    // window resize, must not undo what they set.
    if (!_historyTable || _historyColumnsResizedByUser)
        return;

    // sectionResized cannot tell a drag from a resize we asked for, so ours
    // run behind this flag.
    _resizingHistoryColumns = true;
    if (toContents)
        _historyTable->resizeColumnsToContents();

    QHeaderView *header = _historyTable->horizontalHeader();
    int          taken  = 0;
    for (int col = 0; col < _historyTable->columnCount(); ++col)
        if (col != kHistoryNameColumn)
            taken += header->sectionSize(col);

    // What the other columns leave goes to the name, whether that widens it or
    // narrows it: a window made smaller must take the room back, as it did when
    // the section was a Stretch one. Nothing left at all and the horizontal
    // scroll bar takes over, again as before.
    int const room = _historyTable->viewport()->width() - taken;
    if (room >= header->minimumSectionSize())
        header->resizeSection(kHistoryNameColumn, room);
    _resizingHistoryColumns = false;
}

void MainWindow::_restoreHistoryColumns()
{
    if (!_historyTable)
        return;

    QSettings guiSettings(guiSettingsFilePath(), QSettings::IniFormat);
    QByteArray const state = guiSettings.value(kHistoryColumnsKey).toByteArray();
    if (state.isEmpty())
        return;

    // restoreState() resizes sections, which our handler must not read as a
    // drag. It also refuses a state that does not fit the table -- a history
    // written by an ngPost with other columns -- and the widths ngPost computes
    // itself stay in charge, which is exactly the right fallback.
    _resizingHistoryColumns = true;
    bool const restored = _historyTable->horizontalHeader()->restoreState(state);
    _resizingHistoryColumns = false;

    // Restored widths are the user's: ngPost must not size the columns again.
    _historyColumnsResizedByUser = restored;
}

void MainWindow::_saveHistoryColumns()
{
    if (!_historyTable)
        return;

    QSettings guiSettings(guiSettingsFilePath(), QSettings::IniFormat);
    guiSettings.setValue(kHistoryColumnsKey, _historyTable->horizontalHeader()->saveState());
    guiSettings.sync();
}

void MainWindow::_resetHistoryColumns()
{
    if (!_historyTable)
        return;

    // Nothing left in the settings to bring the old widths back on the next
    // run, and ngPost sizes the columns again from here on.
    if (_historyColumnsSaveTimer)
        _historyColumnsSaveTimer->stop();
    _historyColumnsResizedByUser = false;

    QSettings guiSettings(guiSettingsFilePath(), QSettings::IniFormat);
    guiSettings.remove(kHistoryColumnsKey);
    guiSettings.sync();

    _fitHistoryColumns(true);
}

void MainWindow::_onHistoryHeaderContextMenu(const QPoint &pos)
{
    if (!_historyTable || !_ngPost)
        return;
    const auto shutdownHold = _ngPost->holdShutdown(); // through the menu (review 132.1)

    QMenu    menu(this);
    QAction *reset = menu.addAction(tr("Reset column widths"));
    reset->setEnabled(_historyColumnsResizedByUser);
    if (menu.exec(_historyTable->horizontalHeader()->mapToGlobal(pos)) == reset)
        _resetHistoryColumns();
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
    bar->setTabTextColor(index,
                         palette().color(QPalette::Window).lightness() < 128
                             ? QColor(Qt::white)
                             : palette().color(QPalette::WindowText));
    bar->setTabIcon(index, QIcon(":/icons/quick.svg"));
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

void MainWindow::refreshJobLabel()
{
    // The selected tab can be unrelated to the transfer shown by the progress bar.
    // Keep the last identity when the queue empties, including on retranslation.
    if (_ngPost && _ngPost->_activeJob) {
        const auto *post = _ngPost->_activeJob->widget();
        _progressJobNumber = post ? static_cast<int>(post->jobNumber()) : -1;
    }
    _ui->jobLabel->setText(
        QString("<b><u>Post #%1</u></b>")
            .arg(_progressJobNumber > 0 ? QString::number(_progressJobNumber) : "Auto"));
}


void MainWindow::_addServer(NntpServerParams *serverParam)
{
    int nbRows = _ui->serversTable->rowCount(), col = 0;
    _ui->serversTable->setRowCount(nbRows+1);

    // Object names on the dynamically-created server row widgets make
    // findChild<>() lookups deterministic for GUI tests. The naming
    // convention is "server<Role>_<row>" so a test can target row N
    // unambiguously.
    const QString suffix = QStringLiteral("_%1").arg(nbRows);

    auto *enabledCb = new CheckBoxCenterWidget(_ui->serversTable,
                                               serverParam ? serverParam->enabled : true);
    enabledCb->setObjectName(QStringLiteral("serverEnabledCb") + suffix);
    _ui->serversTable->setCellWidget(nbRows, col++, enabledCb);
    connect(enabledCb, &CheckBoxCenterWidget::toggled,
            this, &MainWindow::_onServerFieldEdited);

    QLineEdit *hostEdit = new QLineEdit(_ui->serversTable);
    hostEdit->setObjectName(QStringLiteral("serverHostEdit") + suffix);
    if (serverParam) {
        hostEdit->setText(serverParam->host);
        hostEdit->setProperty("validHost", serverParam->host);
    }
    hostEdit->setProperty("nzbCheck", serverParam && serverParam->nzbCheck);
    hostEdit->setFrame(false);
    _ui->serversTable->setCellWidget(nbRows, col++, hostEdit);
    connect(hostEdit, &QLineEdit::editingFinished,
            this, &MainWindow::_onServerFieldEdited);

    QLineEdit *portEdit = new QLineEdit(_ui->serversTable);
    portEdit->setObjectName(QStringLiteral("serverPortEdit") + suffix);
    setUpPortEdit(portEdit, serverParam ? serverParam->port : sDefaultServerPort);
    _ui->serversTable->setCellWidget(nbRows, col++, portEdit);
    connect(portEdit, &QLineEdit::editingFinished,
            this, &MainWindow::_onServerFieldEdited);

    auto *sslCb = new CheckBoxCenterWidget(_ui->serversTable,
                                           serverParam ? serverParam->useSSL : sDefaultServerSSL);
    sslCb->setObjectName(QStringLiteral("serverSslCb") + suffix);
    _ui->serversTable->setCellWidget(nbRows, col++, sslCb);
    connect(sslCb, &CheckBoxCenterWidget::toggled,
            this, &MainWindow::_onServerFieldEdited);

    // Phase 3: per-server "Use VPN" — when checked, the server's NNTP
    // sockets are bound to the VPN tun (and the VPN is auto-started for
    // any job that uses this server).
    // Phase 5d/6: persist immediately on any field change so the user
    // doesn't have to hit "Save Config" after each tweak (see
    // _onServerFieldEdited).
    CheckBoxCenterWidget *vpnCb = new CheckBoxCenterWidget(
        _ui->serversTable, serverParam ? serverParam->useVpn : false);
    vpnCb->setObjectName(QStringLiteral("serverUseVpnCb") + suffix);
    _ui->serversTable->setCellWidget(nbRows, col++, vpnCb);
    connect(vpnCb, &CheckBoxCenterWidget::toggled,
            this, &MainWindow::_onServerFieldEdited);

    QLineEdit *nbConsEdit = new QLineEdit(_ui->serversTable);
    nbConsEdit->setObjectName(QStringLiteral("serverNbConsEdit") + suffix);
    nbConsEdit->setFrame(false);
    nbConsEdit->setValidator(wholeNumbers(1, 99999, nbConsEdit));
    const int connections = serverParam ? serverParam->nbCons : sDefaultConnections;
    nbConsEdit->setText(QString::number(connections));
    nbConsEdit->setProperty("validConnections", connections);
    nbConsEdit->setAlignment(Qt::AlignCenter);
    _ui->serversTable->setCellWidget(nbRows, col++, nbConsEdit);
    connect(nbConsEdit, &QLineEdit::editingFinished,
            this, &MainWindow::_onServerFieldEdited);


    QLineEdit *userEdit = new QLineEdit(_ui->serversTable);
    userEdit->setObjectName(QStringLiteral("serverUserEdit") + suffix);
    if (serverParam)
        userEdit->setText(serverParam->user.c_str());
    userEdit->setFrame(false);
    _ui->serversTable->setCellWidget(nbRows, col++, userEdit);
    connect(userEdit, &QLineEdit::editingFinished,
            this, &MainWindow::_onServerFieldEdited);

    QLineEdit *passEdit = new QLineEdit(_ui->serversTable);
    passEdit->setObjectName(QStringLiteral("serverPassEdit") + suffix);
    passEdit->setEchoMode(QLineEdit::EchoMode::PasswordEchoOnEdit);
    if (serverParam)
        passEdit->setText(serverParam->pass.c_str());
    passEdit->setFrame(false);
    _ui->serversTable->setCellWidget(nbRows, col++, passEdit);
    connect(passEdit, &QLineEdit::editingFinished,
            this, &MainWindow::_onServerFieldEdited);

    QPushButton *delButton = new QPushButton(_ui->serversTable);
    delButton->setObjectName(QStringLiteral("serverDelButton") + suffix);
    delButton->setProperty("server", QVariant::fromValue(static_cast<void*>(serverParam)));
    delButton->setIcon(QIcon(":/icons/clear.png"));
    delButton->setMaximumWidth(sDeleteColumnWidth);
    connect(delButton, &QAbstractButton::clicked, this, &MainWindow::onDelServer);
    _ui->serversTable->setCellWidget(nbRows, col++, delButton);

    // setCellWidget is what grows the column count, so this is the first
    // moment the VPN column exists on a table that was not sized up front.
    _applyVpnPlatformVisibility();
}

int MainWindow::_serverRow(QObject *delButton)
{
    int nbRows = _ui->serversTable->rowCount(), delCol =_ui->serversTable->columnCount()-1;
    for (int row = 0 ; row < nbRows; ++row)
    {
        if (_ui->serversTable->cellWidget(row, delCol) == delButton)
            return row;
    }
    return nbRows;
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



void MainWindow::onGenPoster()
{
    _ui->fromEdit->setText(_ngPost->randomFrom());
    _takeFrom();
}

void MainWindow::onUniqueFromToggled(bool checked)
{
    bool enabled = !checked;
    _ui->genPoster->setEnabled(enabled);
    _ui->fromEdit->setEnabled(enabled);
    _ui->saveFromCB->setEnabled(enabled);
}

void MainWindow::onRarPassUpdated(const QString &fixedPass)
{
    _ngPost->_rarPassFixed = fixedPass;
//    if (!_quickJobTab->isPosting())
        _quickJobTab->setNzbPassword(fixedPass);
    PostingWidget *currentQuickPost = _getPostWidget(_ui->postTabWidget->currentIndex());
    if (currentQuickPost) //&& !currentQuickPost->isPosting())
        currentQuickPost->setNzbPassword(fixedPass);
}

void MainWindow::onCompressionSettingsClicked()
{
    CompressionSettingsDialog dlg(_ngPost, this);
    if (dlg.exec() != QDialog::Accepted)
        return;

    // The dialog already wrote everything into NgPost; only the tabs still show
    // the previous password. An empty one means the default password was
    // switched off, and ticking a tab's box over an empty field would be a lie.
    QString const pass = dlg.fixedPassword();
    if (!pass.isEmpty())
        onRarPassUpdated(pass);
    _autoPostTab->refreshPasswordChoices();
}

void MainWindow::onAutoCompressToggled(bool checked)
{
    // The defaults of the posting tabs only: the Auto Posting tab has its own.
    _ngPost->enableAutoPacking(checked);
    if (!_quickJobTab->isPosting())
        _quickJobTab->setPackingAuto(checked, _ngPost->_packAutoKeywords);
    PostingWidget *currentQuickPost = _getPostWidget(_ui->postTabWidget->currentIndex());
    if (currentQuickPost && !currentQuickPost->isPosting())
        currentQuickPost->setPackingAuto(checked, _ngPost->_packAutoKeywords);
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


void MainWindow::_onServerFieldEdited()
{
    // A per-row server field (checkbox toggled, or a text field losing
    // focus) changed. Pull the current state of the whole table back into
    // the in-memory NntpServerParams list, then flush to disk. We can't
    // target a single row here because the sender widget doesn't carry its
    // row index — `updateServers()` is cheap enough that doing the full
    // sync is simpler than introducing per-row bookkeeping. This is what
    // makes adding/editing/deleting a server survive a restart without the
    // user having to find and click the separate "Save Config" button.
    updateServers();
    _ngPost->saveConfig();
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
    layout->setSpacing(4);

    // Outside the tab bar, so neither a full bar nor its scrolling can hide it.
    _newQuickTabAction = new QAction(tr("New"), this);
    // Not QKeySequence::AddTab: under KDE its first binding is Ctrl+Shift+N.
    _newQuickTabAction->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_T));
    _newQuickTabButton = new QToolButton(controls);
    _newQuickTabButton->setObjectName(QStringLiteral("newQuickTabButton"));
    _newQuickTabButton->setDefaultAction(_newQuickTabAction);
    layout->addWidget(_newQuickTabButton);
    connect(_newQuickTabAction, &QAction::triggered, this, &MainWindow::onNewQuickTab);
    _refreshNewQuickTab();

    _postAllButton = new QPushButton(controls);
    _postAllButton->setObjectName(QStringLiteral("postAllTabsButton"));
    _postAllButton->setIcon(QIcon(":/icons/ngPost.png"));
    layout->addWidget(_postAllButton);

    // Move the existing global pause control next to Post All Tabs.
    layout->addWidget(_ui->pauseButton);
    _ui->pauseButton->setIconSize(_postAllButton->iconSize());
    _newQuickTabButton->setIconSize(_postAllButton->iconSize());

    // One of the two is shown at a time, see _refreshStopOrCloseAll().
    _stopAllButton = _addPostingControl(layout, "stopAllTabsButton", QIcon());
    _closeAllButton = _addPostingControl(layout,
                                         "closeAllTabsButton",
                                         QIcon(QStringLiteral(":/icons/closeAll.png")));

    _ui->postTabWidget->setCornerWidget(controls, Qt::TopRightCorner);
    connect(_stopAllButton, &QPushButton::clicked, this, &MainWindow::_onStopAll);
    connect(_closeAllButton, &QPushButton::clicked, this, &MainWindow::onCloseAllTabs);
    connect(_ngPost, &NgPost::postingStateChanged, this, &MainWindow::updatePostAllButton);
    connect(_ngPost, &NgPost::postingStateChanged, this, &MainWindow::refreshJobLabel);
    connect(_postAllButton, &QPushButton::clicked, this, &MainWindow::onPostAllTabs);
    connect(_ui->postTabWidget,
            &QTabWidget::currentChanged,
            this,
            &MainWindow::updatePostAllButton);
    connect(_ui->postTabWidget, &QTabWidget::currentChanged, this, [this] {
        _refreshHistoryIfStale();
    });
    updatePostAllButton();
}

void MainWindow::_refreshNewQuickTab()
{
    if (!_newQuickTabAction)
        return;
    _newQuickTabAction->setText(tr("New"));
    _newQuickTabAction->setToolTip(
        tr("New tab (%1)\nor double-click the empty part of the tab bar")
            .arg(_newQuickTabAction->shortcut().toString(QKeySequence::NativeText)));

    _newQuickTabAction->setIcon(
        PostingControlIcon::icon(PostingControlIcon::Glyph::NewTab, isDarkMode()));
}

QPushButton *MainWindow::_addPostingControl(QHBoxLayout *layout,
                                            const char *name,
                                            const QIcon &icon)
{
    auto *button = new QPushButton(layout->parentWidget());
    button->setObjectName(QLatin1String(name));
    button->setIcon(icon);
    button->setIconSize(_postAllButton->iconSize());
    layout->addWidget(button);
    return button;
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
    _postAllButton->setText(tr("Post all tabs"));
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
    updateServers();
    updateParams();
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

void MainWindow::onSaveConfig()
{
    _offerNzbPathToTabs();
    takeSettings();
    _ngPost->saveConfig();
}

void MainWindow::_offerNzbPathToTabs()
{
    // Only a folder updateParams() will take, and once per new path: saving
    // again, or Enter pressed twice, must not ask the same question again.
    QFileInfo const folder(_ui->nzbPathEdit->text());
    if (!folder.isDir() || !folder.isWritable() || folder.absoluteFilePath() == _offeredNzbPath)
        return;
    QString const path = folder.absoluteFilePath();
    _offeredNzbPath = path;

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


void MainWindow::toBeImplemented()
{
    QMessageBox::information(nullptr, "To be implemented...", "To be implemented...", QMessageBox::Ok);
}

#include <QFileDialog>
void MainWindow::onNzbPathClicked()
{
    QString path = QFileDialog::getExistingDirectory(
                this,
                tr("Select a Folder"),
                _ui->nzbPathEdit->text(),
                QFileDialog::ShowDirsOnly);

    if (!path.isEmpty()) {
        _ui->nzbPathEdit->setText(path);
        _takeNzbPath();
    }
}

void MainWindow::onLangChanged(const QString &lang)
{
    qDebug() << "Changing lang to " << lang;
    _ngPost->changeLanguage(lang.toLower());
}

void MainWindow::onShutdownToggled(bool checked)
{
    if (checked)
    {
        int res = QMessageBox::question(this,
                                        tr("Automatic Shutdown?"),
                                        QString("%1\n%2").arg(
                                            tr("You're about to schedule the shutdown of the computer once all the current Postings will be finished")).arg(
                                            tr("Are you sure you want to switch off the computer?")),
                                        QMessageBox::Yes,
                                        QMessageBox::No);
        if (res == QMessageBox::Yes)
            _ngPost->setShutdownWhenDone(checked);
        else
            _ui->shutdownCB->setChecked(false);
    }
    else
        _ngPost->setShutdownWhenDone(false);
}

void MainWindow::_fitPostingControls()
{
    if (!_postAllButton)
        return;
    // "+", Pause and Stop (or Close all) are squares as tall as Post all tabs, and the tabs
    // beside them take that height too: with them the tab bar and its scroll arrows.
    // The "+" is a tool button, whose own size hint is a size smaller.
    const int buttonHeight = _postAllButton->sizeHint().height();
    _newQuickTabButton->setFixedSize(buttonHeight, buttonHeight);
    for (auto *button : { _ui->pauseButton, _stopAllButton, _closeAllButton })
        button->setFixedSize(buttonHeight, buttonHeight);

    // What the tabs have beyond the buttons reaches down over the top line of
    // the pane.
    QTabBar *tabBar = _ui->postTabWidget->tabBar();
    const int barHeight = buttonHeight + tabBarExcessOverCorner(_ui->postTabWidget, buttonHeight);
    const int contents = qMax(barHeight - kTabFrameHeight, tabBar->fontMetrics().height());
    const QString sheet = QStringLiteral("QTabBar::tab { height: %1px; }").arg(contents);
    // A new style sheet repolishes the whole bar, and this runs on every change
    // of the posting state.
    if (tabBar->styleSheet() != sheet)
        tabBar->setStyleSheet(sheet);
}

void MainWindow::_refreshPostingControls()
{
    _fitPostingControls();
    // A restoration to finish is taken up from here, even with nothing queued.
    const bool retry = _ngPost->restorationIncomplete();
    const bool enabled = (_ngPost->hasPostingJobs() || retry) && !_ngPost->_cancelingAll;
    const bool paused = _ngPost->isPaused() || retry;
    _ui->pauseButton->setEnabled(enabled);
    _ui->pauseButton->setIcon(PostingControlIcon::icon(paused ? PostingControlIcon::Glyph::Resume
                                                              : PostingControlIcon::Glyph::Pause,
                                                       isDarkMode()));
    _ui->pauseButton->setToolTip(paused ? tr("Resume all tabs") : tr("Pause all tabs"));
    _ui->pauseButton->setAccessibleName(_ui->pauseButton->toolTip());
    _refreshStopOrCloseAll();
    for (auto *post : _postingWidgets())
        post->refreshPostingState();
    for (const QPointer<PostingWidget> &post : std::as_const(_tabsOutOfBar))
        if (post)
            post->refreshPostingState();
}

void MainWindow::_refreshStopOrCloseAll()
{
    // Stop is there while a post is in progress, greyed until the cancellation
    // it started is over. Otherwise the same place closes the tabs: a stopped
    // tab can be posted again or thrown away, never left stranded.
    const bool posting = _ngPost->hasPostingJobs();
    _stopAllButton->setVisible(posting);
    _stopAllButton->setEnabled(posting && !_ngPost->_cancelingAll);
    _stopAllButton->setIcon(
        PostingControlIcon::icon(PostingControlIcon::Glyph::Stop, isDarkMode()));
    _stopAllButton->setAccessibleName(tr("Stop all tabs"));
    _stopAllButton->setToolTip(tr("Cancel all active and queued posts"));
    _closeAllButton->setVisible(!posting);
    _closeAllButton->setEnabled(!posting && _hasTabsToReset());
    _closeAllButton->setAccessibleName(tr("Close all tabs"));
    _closeAllButton->setToolTip(tr("Close every Quick Post tab and empty Quick Post #1"));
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

// ============================================================
// History tab slots
// ============================================================

void MainWindow::_onHistoryRefresh()
{
    _refreshHistoryViews();
}

void MainWindow::_refreshHistoryIfStale()
{
    // Read again only once shown: a selection being made there is never reset
    // under the user's eyes (review 129.2).
    if (!_historyStale || _ui->postTabWidget->currentIndex() != _fixedTab(FixedTab::History))
        return;
    _refreshHistoryViews();
}

void MainWindow::_onHistoryPreviousPage()
{
    _historyPageOffset = qMax(0, _historyPageOffset - sHistoryPageSize);
    _refreshHistoryViews();
}

void MainWindow::_onHistoryNextPage()
{
    _historyPageOffset += sHistoryPageSize;
    _refreshHistoryViews();
}

void MainWindow::_onHistoryRowSelected(int row)
{
    if (!_historyTable || row < 0) {
        _selectedHistoryId = 0;
        if (_historyDetailInfo)
            _historyDetailInfo->setText(tr("<i>Select a post to see its details.</i>"));
        for (QPushButton *btn : {_histRegenNzbBtn, _histCopyPassBtn, _histPurgePassBtn,
                                 _histOpenNzbBtn, _histDeleteBtn})
            if (btn) btn->setEnabled(false);
        return;
    }

    QTableWidgetItem *item = _historyTable->item(row, 0);
    if (!item) return;
    _selectedHistoryId = item->data(Qt::UserRole).toLongLong();

    PostHistoryService *history = _ngPost ? _ngPost->historyService() : nullptr;
    if (!history || !_selectedHistoryId) return;
    const qint64 requestedId = _selectedHistoryId;
    history->requestPostDetails(requestedId, this, [this, requestedId](bool ok,
                                                                       const PostHistoryStore::PostDetails &details,
                                                                       const QString &err) {
        if (requestedId != _selectedHistoryId)
            return;
        if (!ok) {
            if (_historyDetailInfo)
                _historyDetailInfo->setText(tr("<i>Could not load details: %1</i>").arg(err));
            return;
        }
        _showHistoryDetails(details);
    });
}

QString MainWindow::_newerPostNote()
{
    return tr("Managed by a newer ngPost: read only here");
}

void MainWindow::_showHistoryDetails(const PostHistoryStore::PostDetails &details)
{
    const PostHistoryStore::PostSummary &s = details.post;
    QString html = QStringLiteral(
        "<table cellspacing='4'>"
        "<tr><td><b>%1</b></td><td>%2</td>"
        "<td>&nbsp;&nbsp;<b>%3</b></td><td>%4</td></tr>"
        "<tr><td><b>%5</b></td><td>%6</td>"
        "<td>&nbsp;&nbsp;<b>%7</b></td><td>%8</td></tr>"
        "<tr><td><b>%9</b></td><td>%10</td>"
        "<td>&nbsp;&nbsp;<b>%11</b></td><td>%12</td></tr>"
        "<tr><td><b>%13</b></td><td>%14</td>"
        "<td>&nbsp;&nbsp;<b>%15</b></td><td>%16</td></tr>"
        "<tr><td><b>%17</b></td><td colspan='3'>%18</td></tr>"
        "<tr><td><b>%19</b></td><td colspan='3'>%20</td></tr>"
        "</table>")
        .arg(tr("Name:"), s.nzbName,
             tr("Status:"),
             QStringLiteral("<span style='color:%1'>%2</span>")
                 .arg(statusColor(s.status).name(), s.status))
        .arg(tr("Created:"), s.createdAt,
             tr("Finished:"), s.finishedAt.isEmpty() ? tr("\342\200\224") : s.finishedAt)
        .arg(tr("Size:"), histHumanSize(s.sizeBytes),
             tr("Speed:"), s.avgSpeed.isEmpty() ? tr("\342\200\224") : s.avgSpeed)
        .arg(tr("Files:"), QString::number(s.nbFiles),
             tr("Articles:"), QString("%1 / %2 failed")
                 .arg(s.nbArticles).arg(s.nbFailedArticles))
        .arg(tr("Groups:"), s.groups.isEmpty() ? tr("\342\200\224") : s.groups)
        .arg(tr("Archive:"), details.rarName.isEmpty() ? tr("\342\200\224") : details.rarName);

    if (!details.nzbPath.isEmpty())
        html += QStringLiteral("<table cellspacing='4'><tr><td><b>%1</b></td><td>%2</td></tr></table>")
                    .arg(tr("NZB path:"), details.nzbPath);

    if (s.hasPassword) {
        const QString passInfo = s.passwordStored
            ? tr("stored (%1 \342\200\224 hidden)").arg(details.passwordOrigin)
            : tr("present but not stored (%1)").arg(details.passwordOrigin);
        html += QStringLiteral("<table cellspacing='4'><tr><td><b>%1</b></td><td>%2</td></tr></table>")
                    .arg(tr("Password:"), passInfo);
    }

    if (!details.files.isEmpty()) {
        html += QStringLiteral("<br/><b>%1</b><br/><table cellspacing='2'>"
                               "<tr><th align='left'>%2</th><th>%3</th><th>%4</th></tr>")
                    .arg(tr("Files:"), tr("Name"), tr("Size"), tr("Status"));
        for (const PostHistoryStore::FileSummary &f : details.files) {
            html += QStringLiteral("<tr><td>%1</td><td align='right'>%2</td>"
                                   "<td align='center'><span style='color:%3'>%4</span></td></tr>")
                        .arg(f.postedName.isEmpty() ? f.originalPath : f.postedName,
                             histHumanSize(f.sizeBytes),
                             statusColor(f.status).name(),
                             f.status);
        }
        html += QStringLiteral("</table>");
    }

    // Left to the newer ngPost that marked it: shown, nothing done with it here.
    const bool own = !s.foreign;
    if (!own)
        html = QStringLiteral("<p><b>%1</b></p>").arg(_newerPostNote().toHtmlEscaped()) + html;

    if (_historyDetailInfo)
        _historyDetailInfo->setText(html);

    if (_histRegenNzbBtn)
        _histRegenNzbBtn->setEnabled(own);
    if (_histExportInfoBtn)
        _histExportInfoBtn->setEnabled(own);
    if (_histDeleteBtn)
        _histDeleteBtn->setEnabled(own);
    if (_histCopyPassBtn)
        _histCopyPassBtn->setEnabled(own && s.hasPassword && s.passwordStored);
    if (_histPurgePassBtn)
        _histPurgePassBtn->setEnabled(own && s.hasPassword && s.passwordStored);
    if (_histOpenNzbBtn)
        _histOpenNzbBtn->setEnabled(own && !details.nzbPath.isEmpty());
}

void MainWindow::_onHistoryRegenNzb()
{
    if (!_selectedHistoryId || !_ngPost) return;
    const auto shutdownHold = _ngPost->holdShutdown();
    // Read once: a history read during its dialogs may select another row (review 131.1).
    const qint64 postId = _selectedHistoryId;

    PostHistoryService *history = _ngPost->historyService();
    if (!history) return;

    PostHistoryStore::PostDetails details;
    QString err;
    if (!history->loadPostDetails(postId, &details, &err))
        return;

    bool includePassword = false;
    if (details.post.hasPassword && details.post.passwordStored) {
        const int res = QMessageBox::question(
            this, tr("Include password?"),
            tr("This post has a stored password.\n"
               "Include the password in the regenerated NZB?"),
            QMessageBox::Yes | QMessageBox::No);
        includePassword = (res == QMessageBox::Yes);
    }

    const QString outPath = QFileDialog::getSaveFileName(
        this,
        tr("Save regenerated NZB"),
        _ngPost->_nzbPath,
        tr("NZB files (*.nzb)"));
    if (outPath.isEmpty()) return;

    if (_ngPost->regenerateNzbGui(postId, outPath, includePassword))
        QMessageBox::information(this, tr("NZB regenerated"),
                                 tr("NZB written to:\n%1").arg(outPath));
    else
        QMessageBox::warning(this, tr("NZB regeneration failed"),
                             tr("Could not regenerate the NZB.\n"
                                "Check that the post has complete article history."));
}

void MainWindow::_onHistoryExportInfo()
{
    if (_selectedHistoryId && _ngPost)
        _exportPostInfo(_selectedHistoryId);
}

void MainWindow::_exportPostInfo(qint64 postId)
{
    // The post read before its dialogs: a history read meanwhile may select
    // another row (review 131.1).
    const auto shutdownHold = _ngPost->holdShutdown();

    // The model can be the configured one, or any file the user picks: it is
    // the index that decides the format, not ngPost.
    QString templatePath = _ngPost->postInfoTemplatePath();
    if (templatePath.isEmpty() || !QFileInfo::exists(templatePath)) {
        QMessageBox::information(
            this, tr("Pick a model"),
            tr("A post info file is written from a model you provide: a small text file "
               "where the values are written as __variables__.\n\n"
               "Pick one now, or set POST_INFO_TEMPLATE in your configuration to always "
               "use the same."));
        templatePath = QFileDialog::getOpenFileName(this, tr("Post info model"), QString(),
                                                    tr("Text files (*.txt *.tpl);;All files (*)"));
        if (templatePath.isEmpty()) return;
    }

    // Only ask about the password when the model actually asks for it.
    bool includePassword = false;
    QFile tmpl(templatePath);
    if (tmpl.open(QIODevice::ReadOnly)) {
        const QString content = QString::fromUtf8(tmpl.readAll());
        tmpl.close();
        if (content.contains(QStringLiteral("__rarPass__"))) {
            const int res = QMessageBox::question(
                this, tr("Include password?"),
                tr("This model writes the archive password into the file.\n"
                   "Include it?"),
                QMessageBox::Yes | QMessageBox::No);
            includePassword = (res == QMessageBox::Yes);
        }
    }

    const QString outPath = QFileDialog::getSaveFileName(
        this, tr("Save post info file"), _ngPost->_nzbPath, tr("Text files (*.txt);;All files (*)"));
    if (outPath.isEmpty()) return;

    QString error;
    bool incomplete = false;
    QStringList warnings;
    if (_ngPost->exportPostInfoGui(postId,
                                   templatePath,
                                   outPath,
                                   includePassword,
                                   &error,
                                   &incomplete,
                                   &warnings)) {
        QString msg = tr("Post info file written to:\n%1").arg(outPath);
        if (!warnings.isEmpty())
            msg += QStringLiteral("\n\n") + warnings.join(QStringLiteral("\n"));
        if (incomplete) {
            // Being explicit beats a file that quietly pretends to be complete.
            msg += tr("\n\nThis post was made before ngPost recorded these details, so the "
                      "par2 percentage, the source name and your own information are empty.");
        }
        QMessageBox::information(this, tr("Post info file written"), msg);
    } else {
        QMessageBox::warning(this, tr("Export failed"),
                             error.isEmpty() ? tr("Could not write the post info file.") : error);
    }
}

void MainWindow::_onHistoryExportCsv()
{
    PostHistoryService *history = _ngPost ? _ngPost->historyService() : nullptr;
    if (!history) return;
    const auto shutdownHold = _ngPost->holdShutdown();

    const QString path = QFileDialog::getSaveFileName(
        this, tr("Export history as CSV"), QString(), tr("CSV files (*.csv)"));
    if (path.isEmpty()) return;

    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text)) {
        QMessageBox::warning(this, tr("Export failed"),
                             tr("Cannot write file:\n%1").arg(path));
        return;
    }
    QTextStream stream(&f);
    QString err;
    if (history->exportCsv(stream, false, &err))
        QMessageBox::information(this, tr("Export done"),
                                 tr("History exported to:\n%1").arg(path));
    else
        QMessageBox::warning(this, tr("Export failed"), err);
}

void MainWindow::_onHistoryCopyPassword()
{
    if (!_selectedHistoryId || !_ngPost) return;
    PostHistoryService *history = _ngPost->historyService();
    if (!history) return;

    PostHistoryStore::PostDetails details;
    QString err;
    if (!history->loadPostDetails(_selectedHistoryId, &details, &err)) return;
    if (details.rarPass.isEmpty()) return;

    QApplication::clipboard()->setText(details.rarPass);
    statusBar()->showMessage(tr("Password copied to clipboard."), 4000);
}

void MainWindow::_onHistoryPurgePassword()
{
    if (!_selectedHistoryId || !_ngPost) return;
    const auto shutdownHold = _ngPost->holdShutdown();
    // Read before the question: a history read may select another row meanwhile.
    const qint64 postId = _selectedHistoryId;
    const int res = QMessageBox::question(
        this, tr("Purge password"),
        tr("Remove the stored password for this post?\n"
           "The history entry is kept; only the password value is erased."),
        QMessageBox::Yes, QMessageBox::No);
    if (res != QMessageBox::Yes) return;

    PostHistoryService *history = _ngPost->historyService();
    QString err;
    if (!history || !history->purgePassword(postId, &err))
        QMessageBox::warning(this, tr("Error"), err.isEmpty()
                             ? tr("Could not purge password.") : err);
    else
        _refreshHistoryViews();
}

void MainWindow::_onHistoryDeleteEntry()
{
    if (!_historyTable || !_ngPost) return;

    // Collect the post id of every selected row (multi-selection), falling back
    // to the current row if the selection model happens to be empty.
    QList<qint64> postIds;
    for (const QModelIndex &idx : _historyTable->selectionModel()->selectedRows()) {
        if (QTableWidgetItem *item = _historyTable->item(idx.row(), 0))
            postIds << item->data(Qt::UserRole).toLongLong();
    }
    if (postIds.isEmpty() && _selectedHistoryId)
        postIds << _selectedHistoryId;
    if (postIds.isEmpty()) return;
    const auto shutdownHold = _ngPost->holdShutdown(); // review 131.2

    const int res = QMessageBox::question(
        this, tr("Delete history entries"),
        tr("Permanently delete %1 selected post(s) from the history?\n"
           "This also removes all associated file and article records.")
            .arg(postIds.size()),
        QMessageBox::Yes, QMessageBox::No);
    if (res != QMessageBox::Yes) return;

    PostHistoryService *history = _ngPost->historyService();
    if (!history) return;

    QString firstError;
    int failures = 0;
    for (const qint64 postId : postIds) {
        QString err;
        if (!history->deletePost(postId, &err)) {
            ++failures;
            if (firstError.isEmpty())
                firstError = err;
        }
    }
    if (failures)
        QMessageBox::warning(this, tr("Error"),
                             firstError.isEmpty()
                                 ? tr("Could not delete %1 of %2 selected entries.")
                                       .arg(failures).arg(postIds.size())
                                 : firstError);
    _refreshHistoryViews();
}

void MainWindow::_onHistoryOpenNzb()
{
    if (!_selectedHistoryId || !_ngPost) return;
    const auto shutdownHold = _ngPost->holdShutdown();
    PostHistoryService *history = _ngPost->historyService();
    if (!history) return;
    PostHistoryStore::PostDetails details;
    QString err;
    if (!history->loadPostDetails(_selectedHistoryId, &details, &err)) return;
    if (details.nzbPath.isEmpty()) {
        QMessageBox::information(this, tr("No NZB path"),
                                 tr("No NZB path stored for this post."));
        return;
    }
    QDesktopServices::openUrl(
        QUrl::fromLocalFile(QFileInfo(details.nzbPath).absolutePath()));
}

void MainWindow::_onHistoryResumePost()
{
    if (!_selectedHistoryId)
        return;
    _startResumePost(_selectedHistoryId, true);
}

// ============================================================
// Stats tab slots
// ============================================================

void MainWindow::_onStatsRefresh()
{
    PostHistoryService *history = _ngPost ? _ngPost->historyService() : nullptr;
    if (!history) return;

    // Compute date range from period combo
    QString dateFrom, dateTo;
    if (_statsPeriodFilter) {
        const QDate today = QDate::currentDate();
        switch (_statsPeriodFilter->currentIndex()) {
        case 0: dateFrom = today.addDays(-6).toString(Qt::ISODate); break;
        case 1: dateFrom = today.addDays(-29).toString(Qt::ISODate); break;
        case 2: dateFrom = today.addDays(-89).toString(Qt::ISODate); break;
        case 3: dateFrom = QDate(today.year(), 1, 1).toString(Qt::ISODate); break;
        default: break; // All time
        }
        dateTo = today.toString(Qt::ISODate);
    }

    const QString groupFilter = (_statsGroupFilter && _statsGroupFilter->currentIndex() > 0)
                                    ? _statsGroupFilter->currentText() : QString();

    const QString previousGroup = (_statsGroupFilter && _statsGroupFilter->currentIndex() > 0)
                                      ? _statsGroupFilter->currentText() : QString();

    history->requestStatsSnapshot(dateFrom, dateTo, groupFilter, this, [this, previousGroup](const PostHistoryService::StatsSnapshot &snapshot) {
    if (!snapshot.error.isEmpty()) {
        statusBar()->showMessage(tr("History stats refresh failed: %1").arg(snapshot.error), 6000);
        return;
    }

    if (_statsGroupFilter) {
        _statsGroupFilter->blockSignals(true);
        _statsGroupFilter->clear();
        _statsGroupFilter->addItem(tr("All groups"));
        for (const QString &g : snapshot.groups)
            _statsGroupFilter->addItem(g);
        if (!previousGroup.isEmpty()) {
            const int idx = _statsGroupFilter->findText(previousGroup);
            if (idx >= 0)
                _statsGroupFilter->setCurrentIndex(idx);
        }
        _statsGroupFilter->blockSignals(false);
    }

    if (_statsTimelineChart) {
        clearChart(_statsTimelineChart);

        auto *volSet  = new QBarSet(tr("Volume (MB)"), _statsTimelineChart);
        auto *failSet = new QBarSet(tr("Failed"), _statsTimelineChart);
        volSet->setColor(QColor(Qt::darkGreen));
        failSet->setColor(QColor(Qt::darkRed));

        QStringList labels;
        for (const PostHistoryStore::DayStats &d : snapshot.days) {
            *volSet  << (d.totalBytes / (1024.0 * 1024.0));
            *failSet << d.nbFailed;
            labels   << d.date.mid(5); // MM-DD
        }

        auto *series = new QBarSeries(_statsTimelineChart);
        series->append(volSet);
        series->append(failSet);
        _statsTimelineChart->addSeries(series);

        auto *axisX = new QBarCategoryAxis(_statsTimelineChart);
        axisX->append(labels);
        _statsTimelineChart->addAxis(axisX, Qt::AlignBottom);
        series->attachAxis(axisX);

        auto *axisY = new QValueAxis(_statsTimelineChart);
        axisY->setLabelFormat("%.0f");
        _statsTimelineChart->addAxis(axisY, Qt::AlignLeft);
        series->attachAxis(axisY);
    }

    if (_statsGroupChart) {
        clearChart(_statsGroupChart);

        auto *set = new QBarSet(tr("Posts"), _statsGroupChart);
        set->setColor(QColor(Qt::darkBlue));
        QStringList labels;
        for (const PostHistoryStore::GroupStats &g : snapshot.groupStats) {
            *set << g.nbPosts;
            labels << g.group;
        }

        auto *series = new QBarSeries(_statsGroupChart);
        series->append(set);
        _statsGroupChart->addSeries(series);

        auto *axisX = new QBarCategoryAxis(_statsGroupChart);
        axisX->append(labels);
        _statsGroupChart->addAxis(axisX, Qt::AlignBottom);
        series->attachAxis(axisX);

        auto *axisY = new QValueAxis(_statsGroupChart);
        axisY->setLabelFormat("%d");
        _statsGroupChart->addAxis(axisY, Qt::AlignLeft);
        series->attachAxis(axisY);
    }

    if (_statsTopTable) {
        _statsTopTable->setRowCount(0);
        const QList<PostHistoryStore::PostSummary> tops = snapshot.topPosts;
        _statsTopTable->setRowCount(tops.size());
        for (int row = 0; row < tops.size(); ++row) {
            const PostHistoryStore::PostSummary &p = tops.at(row);
            const QStringList values = {
                p.nzbName, p.createdAt, histHumanSize(p.sizeBytes), p.status, p.groups
            };
            for (int col = 0; col < values.size(); ++col) {
                auto *item = new QTableWidgetItem(values.at(col));
                if (col == 3) item->setForeground(statusColor(p.status));
                _statsTopTable->setItem(row, col, item);
            }
        }
        _statsTopTable->resizeColumnsToContents();
        _statsTopTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    }
    });
}

// ============================================================
// Resume tab slots
// ============================================================

void MainWindow::_onResumeSelectionChanged()
{
    if (!_resumeTable) return;
    const QModelIndexList selected = _resumeTable->selectionModel()->selectedRows();
    const bool hasSelection = !selected.isEmpty();
    for (QPushButton *btn : {_resumeResumeBtn, _resumeAbandonBtn, _resumePurgeBtn,
                             _resumeIgnoreBtn, _resumeDeleteBtn})
        if (btn) btn->setEnabled(hasSelection);

    if (!_resumeDetailInfo) return;
    if (!hasSelection) {
        _resumeDetailInfo->setText(tr("<i>Select a post to see resume details.</i>"));
        return;
    }

    const int firstRow = selected.first().row();
    QTableWidgetItem *item = _resumeTable->item(firstRow, 0);
    if (!item) return;
    const qint64 postId = item->data(Qt::UserRole).toLongLong();
    if (!postId || !_ngPost) return;
    PostHistoryService *history = _ngPost->historyService();
    if (!history) return;

    PostHistoryService::ResumeRow dec;
    QString err;
    history->checkResume(postId, &dec, &err);
    // Only its NZB left to publish: the queue engine's alone (lot C6.5).
    const bool finalizationOnly = dec.state == QStringLiteral("finalization_only")
        && _ngPost->queueEngineEnabled();
    const QString stateStr = dec.state == QStringLiteral("resumable")
        ? tr("<span style='color:darkgreen'>Resumable</span>")
        : dec.state == QStringLiteral("partial_resumable")
        ? tr("<span style='color:#FFA200'>Partially resumable</span>")
        : finalizationOnly ? tr("<span style='color:darkblue'>Finalization only</span>")
                           : tr("<span style='color:darkred'>Not resumable</span>");
    _resumeDetailInfo->setText(
        QStringLiteral("<b>%1</b> ") + QChar(0x2014) + QStringLiteral(" %2 | "
                       "Posted: %3 | Pending: %4 | Failed: %5 | Unknown: %6%7")
            .arg(item->text(), stateStr)
            .arg(dec.postedArticles).arg(dec.pendingArticles)
            .arg(dec.failedArticles).arg(dec.unknownArticles)
            .arg(dec.reason.isEmpty()
                     ? QString()
                     : QStringLiteral("<br/>%1").arg(dec.reason)));
}

void MainWindow::_onResumePost()
{
    if (!_resumeTable || !_ngPost) return;
    const auto shutdownHold = _ngPost->holdShutdown();
    const QList<qint64> postIds = selectedPostIds(_resumeTable);
    if (postIds.isEmpty())
        return;
    const int res = QMessageBox::question(this,
                                          tr("Resume post(s)"),
                                          tr("Resume posting for %1 selected post(s)?\n"
                                             "Only missing or failed articles will be re-sent.")
                                              .arg(postIds.size()),
                                          QMessageBox::Yes,
                                          QMessageBox::No);
    if (res != QMessageBox::Yes) return;
    int failed = 0;
    for (const qint64 postId : postIds)
        if (!_startResumePost(postId, false))
            ++failed;
    if (failed)
        QMessageBox::warning(this, tr("Resume failed"),
                             tr("%1 post(s) could not be resumed.\n"
                                "Source files may be missing.").arg(failed));
    _refreshHistoryViews();
}

void MainWindow::_onResumeAbandon()
{
    if (!_resumeTable || !_ngPost) return;
    const auto shutdownHold = _ngPost->holdShutdown();
    const QList<qint64> postIds = selectedPostIds(_resumeTable);
    if (postIds.isEmpty())
        return;
    const int res = QMessageBox::question(
        this,
        tr("Abandon post(s)"),
        tr("Mark %1 selected post(s) as abandoned?\n"
           "The history entries are kept but the posts will no longer be offered for resume.")
            .arg(postIds.size()),
        QMessageBox::Yes,
        QMessageBox::No);
    if (res != QMessageBox::Yes) return;
    PostHistoryService *history = _ngPost->historyService();
    if (!history) return;
    for (const qint64 postId : postIds) {
        QString err;
        history->setPostAbandoned(postId, &err);
    }
    _refreshHistoryViews();
}

void MainWindow::_onResumePurge()
{
    if (!_resumeTable || !_ngPost) return;
    const auto shutdownHold = _ngPost->holdShutdown();
    const QList<qint64> postIds = selectedPostIds(_resumeTable);
    if (postIds.isEmpty())
        return;
    const int res = QMessageBox::question(
        this,
        tr("Purge resume data"),
        tr("Delete the technical resume data for %1 selected post(s)?\n"
           "The posts will no longer be resumable but the history entries are kept.")
            .arg(postIds.size()),
        QMessageBox::Yes,
        QMessageBox::No);
    if (res != QMessageBox::Yes) return;
    PostHistoryService *history = _ngPost->historyService();
    if (!history) return;
    for (const qint64 postId : postIds) {
        QString err;
        history->purgeResumeData(postId, &err);
    }
    _refreshHistoryViews();
}

void MainWindow::_onResumeIgnore()
{
    if (!_resumeTable) return;
    for (const qint64 postId : selectedPostIds(_resumeTable))
        _ignoredResumeIds.insert(postId);
    _refreshHistoryViews();
}

void MainWindow::_onResumeDeleteEntries()
{
    if (!_resumeTable || !_ngPost) return;
    const auto shutdownHold = _ngPost->holdShutdown();
    const QList<qint64> postIds = selectedPostIds(_resumeTable);
    if (postIds.isEmpty())
        return;
    const int res = QMessageBox::question(
        this,
        tr("Delete history entries"),
        tr("Permanently delete %1 selected post(s) from the history database?\n"
           "This also removes all associated file and article records.")
            .arg(postIds.size()),
        QMessageBox::Yes,
        QMessageBox::No);
    if (res != QMessageBox::Yes) return;
    PostHistoryService *history = _ngPost->historyService();
    if (!history) return;
    for (const qint64 postId : postIds) {
        QString err;
        history->deletePost(postId, &err);
    }
    _refreshHistoryViews();
}

// ============================================================
// History table context menu (reveal password)
// ============================================================

void MainWindow::_onHistoryContextMenu(const QPoint &pos)
{
    if (!_historyTable || !_ngPost) return;
    QTableWidgetItem *clicked = _historyTable->itemAt(pos);
    if (!clicked) return;

    const int row = clicked->row();
    QTableWidgetItem *idItem = _historyTable->item(row, 0);
    if (!idItem) return;
    _historyTable->setCurrentCell(row, clicked->column());
    _onHistoryRowSelected(row);
    const qint64 postId = idItem->data(Qt::UserRole).toLongLong();
    if (!postId) return;

    PostHistoryService *history = _ngPost->historyService();
    if (!history) return;
    const auto shutdownHold = _ngPost->holdShutdown();

    PostHistoryStore::PostDetails details;
    QString err;
    if (!history->loadPostDetails(postId, &details, &err)) return;

    QMenu menu(this);
    QAction *resumeAct = nullptr;
    PostHistoryService::ResumeRow dec;
    if (history->checkResume(postId, &dec, &err))
        resumeAct = menu.addAction(tr("Resume"));

    if (!menu.actions().isEmpty())
        menu.addSeparator();
    QAction *exportInfoAct = menu.addAction(tr("Export info file\342\200\246"));

    QAction *revealAct = nullptr;
    QAction *copyAct = nullptr;
    if (details.post.hasPassword && details.post.passwordStored) {
        if (!menu.actions().isEmpty())
            menu.addSeparator();
        revealAct = menu.addAction(tr("Reveal password"));
        copyAct   = menu.addAction(tr("Copy password"));
    }

    if (menu.actions().isEmpty())
        return;

    const QAction *chosen = menu.exec(_historyTable->viewport()->mapToGlobal(pos));
    if (!chosen) return;

    if (chosen == resumeAct) {
        _startResumePost(postId, true);
    } else if (chosen == exportInfoAct) {
        _exportPostInfo(postId); // the row clicked, whatever is selected since
    } else if (chosen == revealAct) {
        QMessageBox box(this);
        box.setWindowTitle(tr("Archive password"));
        box.setText(tr("Password for <b>%1</b>:").arg(details.post.nzbName));
        box.setInformativeText(details.rarPass);
        box.setIcon(QMessageBox::Information);
        box.setStandardButtons(QMessageBox::Ok);
        box.exec();
    } else if (chosen == copyAct) {
        QApplication::clipboard()->setText(details.rarPass);
        statusBar()->showMessage(tr("Password copied to clipboard."), 4000);
    }
}

void MainWindow::onVpnSettingsClicked()
{
    if (!VpnManager::vpnPlatformSupported())
        return;
    if (!_ngPost->vpnManager())
        return;
    if (_unattributedVpn.detected && !_showUnattributedVpnDecision())
        return;
    VpnSettingsDialog dlg(_ngPost->vpnManager(), this);
    dlg.exec();
}

void MainWindow::onVpnStateChanged(VpnManager::State newState)
{
    if (!VpnManager::vpnPlatformSupported())
        return;
    QString text;
    switch (newState) {
    case VpnManager::State::Disabled:  text = tr("VPN: disabled");                 break;
    case VpnManager::State::Starting:  text = tr("VPN: starting...");              break;
    case VpnManager::State::Connected:
        text = tr("VPN: connected (%1)").arg(_ngPost->vpnManager()->tunInterface());
        break;
    case VpnManager::State::LeaseBusy: text = tr("VPN: in use by another instance"); break;
    case VpnManager::State::Reconnecting: text = tr("VPN: reconnecting...");          break;
    case VpnManager::State::Stopping:  text = tr("VPN: stopping...");              break;
    case VpnManager::State::Failed:    text = tr("VPN: failed");                   break;
    }
    _ui->vpnStateLbl->setText(text);
}

void MainWindow::_initLogBoxToggle()
{
    // A direct QWidget child of QSplitter becomes another pane. Reserve a
    // narrow strip beside the tabs so the button also survives hiding logBox.
    _logToggleBtn = new QToolButton(_ui->fileBox);
    _logToggleBtn->setObjectName(QStringLiteral("logToggleBtn"));
    _logToggleBtn->setFixedSize(14, 38);
    _logToggleBtn->setCursor(Qt::PointingHandCursor);
    _logToggleBtn->setFocusPolicy(Qt::StrongFocus);
    _logToggleBtn->setStyleSheet(QStringLiteral("QToolButton#logToggleBtn {"
                                                "  border: none;"
                                                "  background: transparent;"
                                                "  padding: 0px;"
                                                "  margin: 0px;"
                                                "}"
                                                "QToolButton#logToggleBtn:hover {"
                                                "  background: rgba(128, 128, 128, 0.25);"
                                                "  border-radius: 2px;"
                                                "}"
                                                "QToolButton#logToggleBtn:pressed {"
                                                "  background: rgba(128, 128, 128, 0.4);"
                                                "}"));

    connect(_logToggleBtn, &QToolButton::clicked, this, &MainWindow::_onToggleLogBox);
    connect(_ui->postSplitter, &QSplitter::splitterMoved, this, &MainWindow::_onPostSplitterMoved);
    _ui->verticalLayout_3->removeWidget(_ui->postTabWidget);
    auto *layout = new QHBoxLayout;
    layout->setSpacing(0);
    layout->addWidget(_ui->postTabWidget, 1);
    layout->addWidget(_logToggleBtn, 0, Qt::AlignVCenter);
    _ui->verticalLayout_3->addLayout(layout);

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
    _logToggleBtn->setArrowType(collapsed ? Qt::LeftArrow : Qt::RightArrow);
    _logToggleBtn->setToolTip(collapsed ? tr("Open Posting Log") : tr("Close Posting Log"));
    _logToggleBtn->setAccessibleName(collapsed ? tr("Open Posting Log") : tr("Close Posting Log"));
}

void MainWindow::_setLogBoxCollapsed(bool collapsed, bool saveSetting)
{
    if (_logBoxStateRestored) {
        const int currentWidth = _ui->postSplitter->sizes().value(1);
        if (collapsed && !_logBoxCollapsed && currentWidth > 0)
            _lastLogBoxWidth = currentWidth;
        // Hiding releases the log's minimum width on smaller screens. The
        // toggle belongs to fileBox and remains available beside the tabs.
        _ui->logBox->setVisible(!collapsed);
        const int total = _ui->postSplitter->width()
            - (collapsed ? 0 : _ui->postSplitter->handleWidth());
        const int available = qMax(1, total - _ui->fileBox->minimumSizeHint().width());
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
    _themeBtn->setStyleSheet(QStringLiteral("QToolButton#themeBtn {"
                                            "  border: none;"
                                            "  background: transparent;"
                                            "  padding: 2px 6px;"
                                            "  margin: 0px;"
                                            "}"
                                            "QToolButton#themeBtn:hover {"
                                            "  background: rgba(128, 128, 128, 0.25);"
                                            "  border-radius: 3px;"
                                            "}"
                                            "QToolButton#themeBtn:pressed {"
                                            "  background: rgba(128, 128, 128, 0.4);"
                                            "}"));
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
    if (userInteractive && _ngPost)
        _ngPost->saveConfig(true);
}

void MainWindow::_initZoomControl()
{
    _baseFont = font();

    _zoomBtn = new QToolButton(statusBar());
    _zoomBtn->setObjectName(QStringLiteral("zoomBtn"));
    _zoomBtn->setIcon(QIcon(QStringLiteral(":/icons/zoom.svg")));
    _zoomBtn->setIconSize(QSize(16, 16));
    _zoomBtn->setText(QStringLiteral("100%"));
    _zoomBtn->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    _zoomBtn->setCursor(Qt::PointingHandCursor);
    _zoomBtn->setFocusPolicy(Qt::NoFocus);
    _zoomBtn->setStyleSheet(QStringLiteral("QToolButton#zoomBtn {"
                                           "  border: none;"
                                           "  background: transparent;"
                                           "  padding: 2px 6px;"
                                           "  margin: 0px;"
                                           "}"
                                           "QToolButton#zoomBtn:hover {"
                                           "  background: rgba(128, 128, 128, 0.25);"
                                           "  border-radius: 3px;"
                                           "}"
                                           "QToolButton#zoomBtn:pressed {"
                                           "  background: rgba(128, 128, 128, 0.4);"
                                           "}"));
    _zoomBtn->setToolTip(tr("UI Zoom: %1% (Click to adjust)").arg(100));
    statusBar()->addPermanentWidget(_zoomBtn);
    connect(_zoomBtn, &QToolButton::clicked, this, &MainWindow::_toggleZoomPopup);

    _createZoomPopup();
}

void MainWindow::_createZoomPopup()
{
    _zoomPopup = new QFrame(this);
    _zoomPopup->setObjectName(QStringLiteral("zoomPopup"));
    _zoomPopup->setStyleSheet(QStringLiteral(
        "QFrame#zoomPopup { background-color: #2b2b2b; border: 1px solid #555555; border-radius: "
        "6px; }\n"
        "QLabel { color: #e0e0e0; }\n"
        "QPushButton#zoomResetBtn { border: 1px solid #555555; border-radius: 3px; "
        "background-color: #3a3a3a; color: #e0e0e0; padding: 1px 6px; font-size: 11px; }\n"
        "QPushButton#zoomResetBtn:hover { background-color: #4a4a4a; }\n"
        "QToolButton#zoomStepBtn { border: 1px solid #555555; border-radius: 3px; "
        "background-color: #3a3a3a; color: #e0e0e0; font-weight: bold; }\n"
        "QToolButton#zoomStepBtn:hover { background-color: #4a4a4a; }"));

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
    if (!parent)
        return;

    const int iconBtnSize = qRound(24 * scale);
    const int iconSize = qRound(16 * scale);

    for (auto *btn : parent->findChildren<QPushButton *>(QStringLiteral("genCompressName"))) {
        btn->setFixedSize(iconBtnSize, iconBtnSize);
        btn->setIconSize(QSize(iconSize, iconSize));
    }
    for (auto *btn : parent->findChildren<QPushButton *>(QStringLiteral("genPass"))) {
        btn->setFixedSize(iconBtnSize, iconBtnSize);
        btn->setIconSize(QSize(iconSize, iconSize));
    }
    for (auto *btn : parent->findChildren<QPushButton *>(QStringLiteral("nzbFileButton")))
        btn->setMaximumWidth(qRound(30 * scale));

    for (auto *sb : parent->findChildren<QSpinBox *>(QStringLiteral("nameLengthSB")))
        sb->setMaximumWidth(qRound(60 * scale));
    for (auto *sb : parent->findChildren<QSpinBox *>(QStringLiteral("passLengthSB")))
        sb->setMaximumWidth(qRound(60 * scale));
    for (auto *sb : parent->findChildren<QSpinBox *>(QStringLiteral("redundancySB")))
        sb->setMaximumWidth(qRound(70 * scale));
}

void MainWindow::_scaleTables(int rowHeight)
{
    if (_ui->serversTable) {
        _ui->serversTable->verticalHeader()->setDefaultSectionSize(rowHeight);
        for (int r = 0; r < _ui->serversTable->rowCount(); ++r)
            _ui->serversTable->setRowHeight(r, rowHeight);
    }
    if (_historyTable) {
        _historyTable->verticalHeader()->setDefaultSectionSize(rowHeight);
        for (int r = 0; r < _historyTable->rowCount(); ++r)
            _historyTable->setRowHeight(r, rowHeight);
    }
    if (_resumeTable) {
        _resumeTable->verticalHeader()->setDefaultSectionSize(rowHeight);
        for (int r = 0; r < _resumeTable->rowCount(); ++r)
            _resumeTable->setRowHeight(r, rowHeight);
    }
    if (_statsTopTable) {
        _statsTopTable->verticalHeader()->setDefaultSectionSize(rowHeight);
        for (int r = 0; r < _statsTopTable->rowCount(); ++r)
            _statsTopTable->setRowHeight(r, rowHeight);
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
    _scaleTables(qMax(26, QFontMetrics(f).height() + 10));
    _scaleZoomedControls(scale);
    _showZoomLevel(percent);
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

    if (_ui->postTabWidget && _ui->postTabWidget->tabBar()) {
        _ui->postTabWidget->tabBar()->setFont(f);
        _ui->postTabWidget->tabBar()->setIconSize(QSize(qRound(16 * scale), qRound(16 * scale)));
        _ui->postTabWidget->tabBar()->updateGeometry();
        _ui->postTabWidget->tabBar()->update();
        _ui->postTabWidget->updateGeometry();
    }
}

void MainWindow::_scaleZoomedControls(qreal scale)
{
    const int iconBtnSize = qRound(24 * scale);
    const QSize iconSize(qRound(16 * scale), qRound(16 * scale));

    if (_ui->genPoster) {
        _ui->genPoster->setFixedSize(iconBtnSize, iconBtnSize);
        _ui->genPoster->setIconSize(iconSize);
    }
    if (_ui->nzbPathButton)
        _ui->nzbPathButton->setMaximumWidth(qRound(30 * scale));
    if (_ui->articleSizeEdit)
        _ui->articleSizeEdit->setMaximumWidth(qRound(80 * scale));
    if (_zoomBtn)
        _zoomBtn->setIconSize(iconSize);
    if (_themeBtn)
        _themeBtn->setIconSize(iconSize);
    if (_logToggleBtn)
        _logToggleBtn->setIconSize(iconSize);
    _fitPostingControls();
    _scaleWidgetChildren(this, scale);
}

void MainWindow::_showZoomLevel(int percent)
{
    if (_zoomValueLabel)
        _zoomValueLabel->setText(QString("%1%").arg(percent));
    if (_zoomBtn) {
        _zoomBtn->setText(QString("%1%").arg(percent));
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
        if (proxy == centralWidget() || proxy == menuBar() || proxy == statusBar())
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


const QString MainWindow::sGroupBoxStyle = "\
        QGroupBox {\
        border: 1px solid palette(mid);\
        border-radius: 6px;\
        margin-top: 6px;\
        }\
        QGroupBox::title {\
        font-weight: bold;\
        subcontrol-origin:  margin;\
        left: 7px;\
        padding: 0 5px 0 5px;\
        }";

const QString MainWindow::sTabWidgetStyle = "\
        QTabWidget::pane {\
            border-top: 2px solid palette(mid);\
        }\
        QTabWidget::tab-bar {\
            left: 0px;\
        }\
        QTabBar::tab {\
            background: palette(button);\
            border: 2px solid palette(mid);\
            border-bottom-color: palette(window);\
            border-top-left-radius: 4px;\
            border-top-right-radius: 4px;\
            min-width: 10ex;\
            padding: 0 0.8em;\
        }\
        QTabBar::tab:selected, QTabBar::tab:hover {\
            background: palette(window);\
        }\
        QTabBar::tab:selected {\
            border-color: palette(dark);\
            border-bottom-color: palette(window);\
            margin-left: -4px;\
            margin-right: -4px;\
        }\
        QTabBar::tab:!selected {\
            margin-top: 2px;\
        }\
        QTabBar::tab:first:selected { margin-left: 0; }\
        QTabBar::tab:last:selected  { margin-right: 0; }\
        QTabBar::tab:only-one       { margin: 0; }\
        QTabBar::scroller { width: 40px; }\
        QTabBar QToolButton::right-arrow { image: url(:/icons/right.png); }\
        QTabBar QToolButton::left-arrow  { image: url(:/icons/left.png);  }\
";
