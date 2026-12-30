// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The frame of the window: the rail at the left, the page it picked, the
// posting log at the right when asked, and the bar at the bottom (what is
// being sent, its controls, what to do at the end, the display).
//
//========================================================================

#include "hmi/MainWindow.h"
#include "ui_MainWindow.h"

#include "NgPost.h"
#include "PostingJob.h"
#include "hmi/AutoPostWidget.h"
#include "hmi/PostingWidget.h"
#include "hmi/QueueIcons.h"
#include "hmi/SettingsPage.h"
#include "hmi/UiTheme.h"
#include "nntp/NntpServerParams.h"

#include <QActionGroup>
#include <QComboBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QResizeEvent>
#include <QSignalBlocker>
#include <QStatusBar>
#include <QToolButton>

using queueicons::Glyph;
using Entry = NavRail::Entry;

namespace
{
// The sizes of the design, in its pixels.
constexpr int kBarHeight = 46;
constexpr int kNameWidth = 260; //!< the most the name of the post sent takes
constexpr int kIcon = 16;
constexpr int kCompactUnder = 960; //!< a narrower window shows icons alone

//! A button of the bar, or beside the title of a page: an icon, no frame.
QPushButton *flatButton(QWidget *parent, const char *name, Glyph glyph)
{
    auto *button = new QPushButton(parent);
    button->setObjectName(QLatin1String(name));
    button->setIcon(queueicons::inkIcon(glyph));
    button->setIconSize({ kIcon, kIcon });
    button->setCursor(Qt::PointingHandCursor);
    uitheme::setLook(button, "flat");
    return button;
}
} // namespace

void MainWindow::_buildShell()
{
    _rail = new NavRail(this);
    _ui->centralLayout->insertWidget(0, _rail);
    _ui->centralLayout->setStretch(1, 1);
    connect(_rail, &NavRail::picked, this, &MainWindow::_onRailPicked);
    connect(_rail, &NavRail::menuRequested, this, [this](Entry entry, const QPoint &pos) {
        const int index = _tabOf(entry);
        if (index < 0)
            return;
        QMenu menu(this);
        _fillTabContextMenu(menu, index);
        menu.exec(pos);
    });
    _rail->setShown(Entry::Vpn, VpnManager::vpnPlatformSupported());
    _ui->postSplitter->setCollapsible(0, false); // the log alone closes when dragged away
    _ui->logBox->setAttribute(Qt::WA_StyledBackground);
    uitheme::setLook(_ui->logBox, "side");
    uitheme::setLook(_ui->logTitle, "h2");
    uitheme::setLook(_ui->clearLogButton, "flat");
    _ui->clearLogButton->setIcon(queueicons::inkIcon(Glyph::Trash));

    // A new post still empty has no tab to show: the name of the page does.
    _postHeader = new QWidget(_ui->postsPage);
    auto *header = new QHBoxLayout(_postHeader);
    header->setContentsMargins(0, 0, 0, 0);
    _postTitle = new QLabel(_postHeader);
    _postTitle->setObjectName(QStringLiteral("newPostTitle"));
    uitheme::setLook(_postTitle, "h1");
    header->addWidget(_postTitle, 1);
    _postMenuButton = flatButton(_postHeader, "postMenuButton", Glyph::Dots);
    auto *menu = new QMenu(_postMenuButton);
    _pasteFilesAction = menu->addAction(QString(), this, [this] {
        if (auto *post = qobject_cast<PostingWidget *>(_ui->postTabWidget->currentWidget()))
            post->pasteFiles();
    });
    _pasteFilesAction->setIcon(queueicons::inkIcon(Glyph::Copy));
    _newPostsAction = menu->addAction(QString(), this, [this] {
        showSettings(true);
        _settings->showPage(SettingsPage::Page::Preparation);
    });
    _newPostsAction->setIcon(queueicons::inkIcon(Glyph::Gear));
    _postMenuButton->setMenu(menu);
    header->addWidget(_postMenuButton);
    _ui->postsLayout->insertWidget(0, _postHeader);
    _ui->postsLayout->setSpacing(0);

    _buildBottomBar();
    uitheme::dress(this, _baseFont);
}

void MainWindow::_buildBottomBar()
{
    QStatusBar *bar = statusBar();
    bar->setObjectName(QStringLiteral("bottomBar"));
    bar->setSizeGripEnabled(false);
    bar->setFixedHeight(kBarHeight); // until a zoom is applied (_scaleShell)
    uitheme::setLook(bar, "bar");

    // A passing message takes the place of this part, never of the controls.
    auto *transfer = new QWidget(bar);
    auto *line = new QHBoxLayout(transfer);
    line->setContentsMargins(12, 0, 0, 0);
    line->setSpacing(8);
    _jobLabel = new QLabel(transfer);
    _jobLabel->setObjectName(QStringLiteral("jobLabel"));
    _jobLabel->setTextFormat(Qt::PlainText);
    _progressBar = new QProgressBar(transfer);
    _progressBar->setObjectName(QStringLiteral("progressBar"));
    _progressBar->setTextVisible(false);
    _uploadLbl = new QLabel(transfer);
    _uploadLbl->setObjectName(QStringLiteral("uploadLbl"));
    _queueActiveEtaLabel = new QLabel(transfer);
    _queueActiveEtaLabel->setObjectName(QStringLiteral("queueActiveEtaLabel"));
    _queueEtaLabel = new QLabel(transfer);
    _queueEtaLabel->setObjectName(QStringLiteral("queueEtaLabel"));
    uitheme::setLook(_queueEtaLabel, "mute");
    _idleLabel = new QLabel(transfer);
    _idleLabel->setObjectName(QStringLiteral("idleLabel"));
    uitheme::setLook(_idleLabel, "mute");
    line->addWidget(_jobLabel);
    line->addWidget(_idleLabel, 1);
    line->addWidget(_progressBar, 1);
    line->addWidget(_uploadLbl);
    line->addWidget(_queueActiveEtaLabel);
    line->addWidget(_queueEtaLabel);
    _queueActiveEtaLabel->hide();
    _queueEtaLabel->hide();
    bar->addWidget(transfer, 1);

    _pauseButton = flatButton(bar, "pauseButton", Glyph::Pause);
    _stopAllButton = flatButton(bar, "stopAllTabsButton", Glyph::Stop);
    bar->addPermanentWidget(_pauseButton);
    bar->addPermanentWidget(_stopAllButton);
    connect(_pauseButton, &QAbstractButton::clicked, this, &MainWindow::onPauseClicked);
    connect(_stopAllButton, &QAbstractButton::clicked, this, &MainWindow::_onStopAll);
    _buildAtEnd(bar);
    _initLogBoxToggle();
    _initThemeControl();
    _initZoomControl();
}

void MainWindow::_buildAtEnd(QStatusBar *bar)
{
    _atEndLabel = new QLabel(bar);
    uitheme::setLook(_atEndLabel, "mute");
    _atEnd = new QComboBox(bar);
    _atEnd->setObjectName(QStringLiteral("atEndCB"));
    _atEnd->addItems({ QString(), QString() });
    _atEnd->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    _atEndLabel->setBuddy(_atEnd);
    // The same choice, where the window is narrow.
    _atEndMenu = flatButton(bar, "atEndButton", Glyph::Chevron);
    auto *menu = new QMenu(_atEndMenu);
    auto *choices = new QActionGroup(menu);
    for (int choice = 0; choice < _atEnd->count(); ++choice) {
        QAction *action = menu->addAction(QString());
        action->setCheckable(true);
        action->setChecked(choice == 0);
        choices->addAction(action);
        connect(action, &QAction::triggered, this, [this, choice] {
            _atEnd->setCurrentIndex(choice);
        });
    }
    // The menu owns the group of its choices.
    // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
    _atEndMenu->setMenu(menu);
    bar->addPermanentWidget(_atEndLabel);
    bar->addPermanentWidget(_atEnd);
    bar->addPermanentWidget(_atEndMenu);
    connect(_atEnd, &QComboBox::currentIndexChanged, this, [this](int choice) {
        onShutdownToggled(choice == 1);
        _refreshAtEnd();
    });
}

void MainWindow::_refreshAtEnd()
{
    const bool armed = _atEnd->currentIndex() == 1;
    // Said for as long as it holds, whatever the width.
    uitheme::setLook(_atEnd, armed ? "armed" : "");
    uitheme::setLook(_atEndMenu, armed ? "flatarmed" : "flat");
    _atEndMenu->setText(armed ? tr("Shut down") : tr("At the end"));
    const QList<QAction *> choices = _atEndMenu->menu()->actions();
    for (int choice = 0; choice < choices.size(); ++choice) {
        choices.at(choice)->setText(_atEnd->itemText(choice));
        choices.at(choice)->setChecked(choice == _atEnd->currentIndex());
    }
}

void MainWindow::onShutdownToggled(bool checked)
{
    if (checked) {
        const int res = QMessageBox::question(
            this,
            tr("Automatic Shutdown?"),
            QString("%1\n%2").arg(tr("You're about to schedule the shutdown of the computer once "
                                     "all the current Postings will be finished"),
                                  tr("Are you sure you want to switch off the computer?")),
            QMessageBox::Yes,
            QMessageBox::No);
        if (res != QMessageBox::Yes) {
            const QSignalBlocker blocker(_atEnd);
            _atEnd->setCurrentIndex(0);
            return;
        }
    }
    _ngPost->setShutdownWhenDone(checked);
}

void MainWindow::forgetShutdown()
{
    const QSignalBlocker blocker(_atEnd);
    _atEnd->setCurrentIndex(0);
    _refreshAtEnd();
}

//! The tab of a page of the rail, -1 for one that is not a tab.
int MainWindow::_tabOf(Entry entry) const
{
    switch (entry) {
    case Entry::Queue: return _ui->postTabWidget->indexOf(_queueTab);
    case Entry::Post: return _fixedTab(FixedTab::Quick);
    case Entry::Auto: return _fixedTab(FixedTab::Auto);
    case Entry::History: return _fixedTab(FixedTab::History);
    case Entry::Vpn:
    case Entry::Settings: break;
    }
    return -1;
}

void MainWindow::_onRailPicked(Entry entry)
{
    if (entry == Entry::Vpn || entry == Entry::Settings) {
        showSettings(true);
        if (entry == Entry::Vpn)
            _settings->showPage(SettingsPage::Page::Vpn);
        return;
    }
    showSettings(false);
    if (entry != Entry::Post)
        _ui->postTabWidget->setCurrentIndex(_tabOf(entry));
    else if (_ui->postTabWidget->indexOf(_lastPost) >= 0) // back to the post one was at
        _ui->postTabWidget->setCurrentWidget(_lastPost);
    else
        _ui->postTabWidget->setCurrentWidget(_quickJobTab);
    // Its keys (paste, delete) work at once, after a click; Tab stays on the rail.
    if (QWidget *page = _ui->postTabWidget->currentWidget();
        !focusWidget() || !focusWidget()->property("kbFocus").toBool())
        page->setFocus();
}

void MainWindow::_refreshPage()
{
    if (!_rail || !_quickJobTab)
        return;
    QWidget *shown = _ui->postTabWidget->currentWidget();
    auto *post = qobject_cast<PostingWidget *>(shown);
    if (post)
        _lastPost = post;
    const bool alone = _postingWidgets().size() == 1 && post && post->isBlank();
    _postHeader->setVisible(alone);
    _ui->postTabWidget->showStrip(post && !alone);
    if (settingsShown())
        _rail->setCurrent(Entry::Settings);
    else if (post)
        _rail->setCurrent(Entry::Post);
    else if (shown && shown == _queueTab)
        _rail->setCurrent(Entry::Queue);
    else
        _rail->setCurrent(shown == _autoPostTab ? Entry::Auto : Entry::History);
}

QString MainWindow::_tabTitle(const PostingWidget *post) const
{
    // The post by its name once it has one, by its number until then.
    const QString name = post->isBlank() ? QString() : post->postName();
    return name.isEmpty()
        ? QStringLiteral("%1 #%2").arg(NgPost::quickJobName()).arg(post->displayNumber())
        : name;
}

void MainWindow::_refreshTabTitle(PostingWidget *post)
{
    const int index = _ui->postTabWidget->indexOf(post);
    if (index < 0)
        return;
    if (const QString title = _tabTitle(post); title != _ui->postTabWidget->tabText(index))
        _ui->postTabWidget->setTabText(index, title);
}

void MainWindow::_retranslateShell()
{
    _rail->setTexts(Entry::Queue,
                    tr("Queue"),
                    tr("The queue: every post sent, and in which order")
                        + QStringLiteral(" (%1)").arg(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_Q)
                                                          .toString(QKeySequence::NativeText)));
    _rail->setTexts(Entry::Post, tr("Post", "verb"), tr("Prepare the posts"));
    _rail->setTexts(Entry::Auto, NgPost::folderMonitoringName(), QString());
    _rail->setTexts(Entry::History,
                    tr("History"),
                    tr("Post history, statistics and resume center"));
    _rail->setTexts(Entry::Settings, tr("Settings"), tr("Servers and every setting (Ctrl+,)"));
    _rail->setBlockedTip(tr("Blocked posts: show the queue"));
    _refreshStartupMark();
    _postTitle->setText(tr("New post"));
    _postMenuButton->setToolTip(tr("More"));
    _postMenuButton->setAccessibleName(tr("More"));
    _pasteFilesAction->setText(
        tr("Paste files") + QLatin1Char('\t')
        + QKeySequence(QKeySequence::Paste).toString(QKeySequence::NativeText));
    _newPostsAction->setText(tr("Defaults of the new posts…"));
    _ui->logTitle->setText(tr("Posting Log"));

    _atEndLabel->setText(tr("At the end:"));
    _atEnd->setItemText(0, tr("Do nothing"));
    _atEnd->setItemText(1, tr("Shut down the computer"));
    _atEnd->setToolTip(tr("Shutdown the computer once all the posts are done"));
    _atEnd->setAccessibleName(tr("At the end:"));
    _atEndMenu->setToolTip(_atEnd->toolTip());
    _refreshAtEnd();
    _updateLogToggleBtn();
    _refreshBottomBar();
}

void MainWindow::_refreshStartupMark()
{
    std::optional<Entry> startup;
    const int index = _startupTabIndex();
    for (const Entry entry : { Entry::Queue, Entry::Post, Entry::Auto, Entry::History })
        if (index >= 0 && index == _tabOf(entry))
            startup = entry;
    _rail->setStartup(startup, tr("ngPost opens on this page"));
}

QString MainWindow::_idleText() const
{
    if (_ngPost->hasPostingJobs())
        return _ngPost->isPaused() ? tr("The queue is paused") : tr("Preparing the next post");
    int servers = 0, connections = 0;
    for (const NntpServerParams *server : std::as_const(_ngPost->_nntpServers))
        if (server->enabled) {
            ++servers;
            connections += server->nbCons;
        }
    if (servers == 0)
        return tr("No active server: add one in the settings");
    return tr("Ready · %1, %2")
        .arg(tr("%n active server(s)", nullptr, servers),
             tr("%n connection(s)", nullptr, connections));
}

void MainWindow::_refreshBottomBar()
{
    if (!_ngPost)
        return;
    const PostingJob *sending = _ngPost->_activeJob;
    if (!sending)
        _idleLabel->setText(_idleText());
    _idleLabel->setVisible(!sending);
    for (QWidget *part : { static_cast<QWidget *>(_jobLabel),
                           static_cast<QWidget *>(_progressBar),
                           static_cast<QWidget *>(_uploadLbl) })
        part->setVisible(sending);
}

void MainWindow::updateProgressBar(uint nbArticlesTotal,
                                   uint nbArticlesUploaded,
                                   const QString &avgSpeed
#ifdef __COMPUTE_IMMEDIATE_SPEED__
                                   ,
                                   const QString &immediateSpeed
#endif
)
{
    _progressBar->setValue(static_cast<int>(nbArticlesUploaded));
    const uint percent = nbArticlesTotal
        ? static_cast<uint>(quint64(nbArticlesUploaded) * 100 / nbArticlesTotal)
        : 0;
#ifdef __COMPUTE_IMMEDIATE_SPEED__
    const QString &speed = immediateSpeed;
#else
    const QString &speed = avgSpeed;
#endif
    _uploadLbl->setText(tr("%1 % · %2").arg(QLocale().toString(percent), speed));
    _uploadLbl->setToolTip(tr("Articles sent: %1 of %2. Average speed: %3")
                               .arg(nbArticlesUploaded)
                               .arg(nbArticlesTotal)
                               .arg(avgSpeed));
    _showActiveEta(true); // the queue's transfer, with its counters (lot C7b.7)
}

void MainWindow::onSetProgressBarRange(int nbArticles)
{
    _progressBar->setRange(0, nbArticles);
}

void MainWindow::refreshJobLabel()
{
    // The selected tab can be unrelated to the transfer shown by the progress bar.
    const PostingJob *sending = _ngPost ? _ngPost->_activeJob : nullptr;
    if (sending) {
        const auto *post = sending->widget();
        const QString number = post ? tr("Post #%1").arg(post->jobNumber()) : tr("Auto post");
        QString name = sending->nzbName();
        if (name.endsWith(QLatin1String(".nzb"), Qt::CaseInsensitive))
            name.chop(4);
        const QString full = name.isEmpty() ? number : number + QStringLiteral(" · ") + name;
        _jobLabel->setText(
            _rail->isCompact()
                ? number
                : _jobLabel->fontMetrics().elidedText(full,
                                                      Qt::ElideMiddle,
                                                      qRound(kNameWidth * _uiScale())));
        _jobLabel->setToolTip(full);
    }
    _refreshBottomBar();
}

qreal MainWindow::_uiScale() const
{
    // The font of the system may be a large one already.
    return qMax(_ngPost ? _ngPost->uiZoom() / 100.0 : 1.0, uitheme::scaleOf(font()));
}

void MainWindow::_fitShell()
{
    if (!_atEnd)
        return;
    // Narrow for the size of its text, not in pixels.
    const bool compact = width() < qRound(kCompactUnder * _uiScale());
    const bool changed = compact != _rail->isCompact();
    _rail->setCompact(compact);
    if (!changed && _atEndMenu->isHidden() != compact)
        return;
    _atEndLabel->setVisible(!compact);
    _atEnd->setVisible(!compact);
    _atEndMenu->setVisible(compact);
    _zoomBtn->setToolButtonStyle(compact ? Qt::ToolButtonIconOnly : Qt::ToolButtonTextBesideIcon);
    _updateLogToggleBtn();
    refreshJobLabel();
    if (changed)
        for (auto *post : _postingWidgets())
            post->refreshCompact();
    if (changed && _autoPostTab)
        _autoPostTab->refreshCompact();
}

void MainWindow::_scaleShell(qreal scale)
{
    const QSize icon(qRound(kIcon * scale), qRound(kIcon * scale));
    _rail->applyScale(scale);
    statusBar()->setFixedHeight(qRound(kBarHeight * scale));
    for (QPushButton *button : { _pauseButton,
                                 _stopAllButton,
                                 _atEndMenu,
                                 _logToggleBtn,
                                 _ui->clearLogButton,
                                 _postAllButton,
                                 _postMenuButton,
                                 _draftsMenuButton })
        if (button)
            button->setIconSize(icon);
    for (QToolButton *button : { _zoomBtn, _themeBtn, _newQuickTabButton })
        if (button)
            button->setIconSize(icon);
    _fitShell();
}
