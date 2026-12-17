// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// MainWindow side of the queue manager (plan_queue.md §4.1, §4.2, D1 and
// D12 as revised on 2026-12-01): a "Queue" tab pinned at the right of the
// post tabs, a "Queue (N)" button and a blocked badge at the left of the
// progress bar. The post tabs prepare: a post the queue runs leaves the bar,
// and "Open" brings its tab back.
//
// NGPOST_QUEUE_PREVIEW shows the same tab on a simulation.
//
//========================================================================

#include "MainWindow.h"
#include "ui_MainWindow.h"

#include "NgPost.h"
#include "PostingJob.h"
#include "PostingWidget.h"
#include "QueueIcons.h"
#include "QueuePanel.h"
#include "QueueTableModel.h"
#include "history/PostHistoryService.h"
#include "queue/PostQueue.h"
#include "queue/QueuePreview.h"

#include <QCheckBox>
#include <QFileDialog>
#include <QListWidget>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QTabBar>
#include <QToolButton>
#include <QVBoxLayout>

#include <memory>
#include <optional>


void MainWindow::_initQueuePanel()
{
    // Its tab comes in init(), before the fixed tabs.
    if (queue::QueuePreview::requested())
        _queuePreview = new queue::QueuePreview(this);
}

void MainWindow::_initEngineQueuePanel()
{
    if (_queuePreview) {
        _ensureQueueTab();
        _attachQueuePanel(_queuePreview->queue(), _queuePreview->executor());
        _queuePreview->addDemoPosts();
        _queuePanel->announceCounts();
        return;
    }
    if (_queuePanel || !_ngPost || !_ngPost->queueEngineEnabled())
        return;
    // The tab from the start; the queue in it as soon as it runs, at start-up
    // or at the first post (lots C7a.1, C7a.6).
    _ensureQueueTab();
    const auto attach = [this] {
        if (_queuePanel || !_ngPost->postQueue() || !_ngPost->queueExecutor())
            return;
        _attachQueuePanel(_ngPost->postQueue(), _ngPost->queueExecutor());
        connect(_queuePanel, &QueuePanel::editRequested, this, &MainWindow::_openQueuedPost);
        // Its tab in the bar already: "Open" goes to it (sequence 100.6).
        _queuePanel->setTabShown([this](qint64 postId) {
            for (const PostingWidget *post : _postingWidgets())
                if (post->queuedPostId() == postId)
                    return true;
            return false;
        });
        connect(_ui->postTabWidget,
                &StartupTabWidget::tabsChanged,
                _queuePanel,
                &QueuePanel::refreshActions);
        // What the VPN does to a "post now", said by its question (158 Q3).
        _queuePanel->setPostNowVpn([this](QString *why) {
            using Effect = NgPost::PostNowVpn::Effect;
            const NgPost::PostNowVpn vpn = _ngPost->postNowVpn();
            *why = vpn.why;
            switch (vpn.effect) {
            case Effect::StartsTunnel: return QueuePanel::VpnEffect::StartsTunnel;
            case Effect::Waits: return QueuePanel::VpnEffect::Waits;
            case Effect::Blocked: return QueuePanel::VpnEffect::Blocked;
            case Effect::Ready: return QueuePanel::VpnEffect::Ready;
            case Effect::NotRequired: return QueuePanel::VpnEffect::NotRequired;
            case Effect::None: break;
            }
            return QueuePanel::VpnEffect::None;
        });
        // A post that leaves the queue: its tab out of the bar comes back as
        // a draft, or goes with it once sent.
        connect(_ngPost->postQueue(), &queue::PostQueue::entryRemoved, this, [this](qint64 postId) {
            if (!_tabsOutOfBar.contains(postId))
                return;
            _tabsLeftQueue.insert(postId);
            _settleTabOutOfBar(postId);
        });
        // Ended, removed or abandoned, a post changes what the history shows:
        // read again when shown, its resume list included (review 129.2).
        connect(_ngPost->postQueue(), &queue::PostQueue::entryRemoved, this, [this] {
            _historyStale = true;
        });
        _queuePanel->announceCounts(); // its blocked posts too, restored ones first
        _connectRestoreBanner();
    };
    attach();
    if (!_queuePanel)
        connect(_ngPost, &NgPost::queueStarted, this, attach);
}

void MainWindow::_ensureQueueTab()
{
    if (_queueTab)
        return;
    _queueTab = new QWidget(this);
    _queueTab->setObjectName(QStringLiteral("queueTab"));
    auto *box = new QVBoxLayout(_queueTab);
    box->setContentsMargins(0, 0, 0, 0);
    auto *waiting = new QLabel(_queueTab);
    waiting->setObjectName(QStringLiteral("queueTabWaiting"));
    waiting->setAlignment(Qt::AlignCenter);
    box->addWidget(waiting);
    QTabBar *bar = _ui->postTabWidget->tabBar();
    // First in the bar, before History (design 154): the fixed tabs move one
    // place right (_fixedTab).
    const int index = _ui->postTabWidget->insertTab(
        0,
        _queueTab,
        queueicons::icon(queueicons::Glyph::List, palette().color(QPalette::ButtonText)),
        QString());
    // Pinned: it never closes.
    bar->setTabButton(index, QTabBar::LeftSide, nullptr);
    bar->setTabButton(index, QTabBar::RightSide, nullptr);
    _retranslateQueueTab();
}

void MainWindow::_retranslateQueueTab()
{
    if (!_queueTab)
        return;
    const int index = _ui->postTabWidget->indexOf(_queueTab);
    _ui->postTabWidget->tabBar()
        ->setTabToolTip(index, tr("The queue: every post sent, and in which order"));
    if (auto *waiting = _queueTab->findChild<QLabel *>(QStringLiteral("queueTabWaiting")))
        waiting->setText(tr("The queue starts with the first post."));
    if (_queueToggle)
        _queueToggle->setToolTip(tr("Show the queue (Ctrl+Shift+Q)"));
    if (_queueBlockedBadge)
        _queueBlockedBadge->setToolTip(tr("Blocked posts: show the queue"));
    if (_queuePanel) {
        _queuePanel->announceCounts(); // "Queue (N)" in the tab and the bar
        _queuePanel->announceEta();
    } else
        _ui->postTabWidget->setTabText(index, tr("Queue (%1)").arg(0));
}

void MainWindow::_showQueueTab()
{
    if (_queueTab)
        _ui->postTabWidget->setCurrentWidget(_queueTab);
}

void MainWindow::_insertQuickTab(PostingWidget *post)
{
    const QString title = QString("%1 #%2").arg(_ngPost->quickJobName()).arg(post->displayNumber());
    // A tab back in the bar shows its post as it is: its icon, its colour.
    const QIcon kept = post->property(kTabIconProperty).value<QIcon>();
    const QIcon icon = kept.isNull() ? QIcon(":/icons/quick.svg") : kept;
    const QString tip = post->property(kTabToolTipProperty).toString();
    // At the end of the bar, the queue tab being first (design 154).
    const int index = _ui->postTabWidget->addTab(post, icon, title);
    _ui->postTabWidget->setTabToolTip(index, tip.isEmpty() ? title : tip);
    if (!kept.isNull())
        _ui->postTabWidget->tabBar()->setTabTextColor(index, post->postingTextColor());
}

void MainWindow::detachQueuedTab(PostingWidget *post, qint64 postId)
{
    if (!_queueTab || !post || _ui->postTabWidget->indexOf(post) < 0)
        return; // the historical engine: the tab follows its post, as always
    // Always a tab to prepare the next post.
    if (post == _quickJobTab)
        _replaceDefaultQuickTab();
    _ui->postTabWidget->removeTab(_ui->postTabWidget->indexOf(post));
    _keepTabOutOfBar(postId, post);
    _showQueueTab();
}

void MainWindow::_keepTabOutOfBar(qint64 postId, PostingWidget *post)
{
    post->hide();
    _tabsOutOfBar.insert(postId, post);
    // Its post may end after it left the queue: settled then. Under the post
    // it holds now: a tab posted again leaves the bar under a new one.
    if (!post->property("followedOutOfBar").toBool()) {
        post->setProperty("followedOutOfBar", true);
        connect(post, &PostingWidget::submissionEligibilityChanged, this, [this, post] {
            _settleTabOutOfBar(_tabsOutOfBar.key(post));
        });
    }
}

void MainWindow::_settleTabOutOfBar(qint64 postId)
{
    PostingWidget *post = _tabsOutOfBar.value(postId);
    if (!post || !_tabsLeftQueue.contains(postId))
        return;
    if (post->postSent()) {
        _tabsOutOfBar.remove(postId);
        _tabsLeftQueue.remove(postId);
        post->deleteLater(); // sent: the History holds it
    } else if (post->canSubmit() || post->isPostingFinished()) {
        // Stopped, removed or failed: back in the bar, to post it again or
        // see what happened.
        _tabsOutOfBar.remove(postId);
        _tabsLeftQueue.remove(postId);
        _insertQuickTab(post);
    }
}

void MainWindow::_replaceDefaultQuickTab()
{
    // A new draft takes the default place, numbered after every post queued.
    auto *fresh = new PostingWidget(_ngPost, this, _nextQuickJobNumber());
    fresh->init();
    if (_ngPost->uiZoom() != 100)
        _scaleWidgetChildren(fresh, _ngPost->uiZoom() / 100.0);
    _connectPostingWidget(fresh);
    // In the default one's place, before it leaves the bar.
    const int defaultAt = _ui->postTabWidget->indexOf(_quickJobTab);
    _ui->postTabWidget->insertTab(
        defaultAt,
        fresh,
        QIcon(":/icons/quick.svg"),
        QString("%1 #%2").arg(_ngPost->quickJobName()).arg(fresh->displayNumber()));
    _ui->postTabWidget->tabBar()->setTabToolTip(defaultAt,
                                                tr("Default %1").arg(_ngPost->quickJobName()));
    _quickJobTab = fresh;
}

void MainWindow::_openQueuedPost(qint64 postId)
{
    queue::PostQueue *queue = _ngPost->postQueue();
    const queue::QueueEntry *entry = queue ? queue->find(postId) : nullptr;
    if (!entry)
        return;
    // Its own tab, out of the bar: back in, as it was, following its post.
    PostingWidget *view = _tabsOutOfBar.take(postId);
    if (!view)
        view = _ngPost->queueViewOf(postId);
    if (view && _ui->postTabWidget->indexOf(view) < 0)
        _insertQuickTab(view);
    if (!view) {
        // A post with no tab (Auto, command line, restored): one is made
        // from it, and follows its progress from now on.
        view = addNewQuickTab();
        view->showQueuedPost(postId, entry->options.job.nzbFilePath, entry->options.job.files);
        // Prepared: what it posts is its set's list (archives, PAR2), not its
        // sources. Being prepared, the list comes when its preparation ends.
        if (!entry->artifacts.isNull() && _ngPost->historyService()) {
            QStringList posted;
            if (const auto set = _ngPost->historyService()->artifactSet(entry->artifacts.id))
                for (const PostHistoryStore::ArtifactRecord &artifact : set->artifacts)
                    if (artifact.publish)
                        posted << artifact.path;
            if (!posted.isEmpty())
                view->onArchiveFileNames(posted);
        }
        _ngPost->followQueuedPost(postId, view);
    }
    // What it holds, whichever tab shows it (84.4), unless changes are pending.
    if (!view->hasUnsavedQueueEdits())
        view->showQueuedOptions(entry->options.job);
    view->openForEdit(); // waiting: its recipe, to change and save (lot C7a.7a)
    _ui->postTabWidget->setCurrentWidget(view);
    // Its tab follows it only now, after it entered the bar: "Go to tab"
    // (review 161.1).
    if (_queuePanel)
        _queuePanel->refreshActions();
}

bool MainWindow::_settleQueueEdits(PostingWidget *post)
{
    if (!post || !post->hasUnsavedQueueEdits())
        return true;
    // Its post may start and end while this asks: its tab stays until the
    // answer (reviews 80.2, 82.2), and nothing shuts down meanwhile.
    const QPointer<PostingWidget> guarded(post);
    const auto scope = post->dialogScope();
    if (_ui->postTabWidget->indexOf(post) >= 0)
        _ui->postTabWidget->setCurrentWidget(post);
    const QString name = _ui->postTabWidget->tabText(_ui->postTabWidget->indexOf(post));
    switch (QMessageBox::question(
        this,
        tr("Changes not saved"),
        tr("The changes made to the queued post %1 are not saved yet.").arg(name),
        QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel,
        QMessageBox::Save)) {
    case QMessageBox::Save: return !guarded || guarded->saveQueueEdits();
    case QMessageBox::Discard:
        if (guarded)
            guarded->discardQueueEdits();
        return true;
    default: return false;
    }
}

void MainWindow::_attachQueuePanel(queue::PostQueue *queue, queue::QueueExecutor *executor)
{
    _queuePanel = new QueuePanel(queue, executor, _queueTab);
    _queuePanel->setTabbed();
    _queuePanel->setSettingsFile(_guiSettingsFile());
    _queuePanel->setDialogGuard([this]() -> std::shared_ptr<void> {
        if (!_ngPost)
            return nullptr;
        using Hold = decltype(std::declval<NgPost &>().holdShutdown());
        return std::make_shared<Hold>(_ngPost->holdShutdown());
    });
    // The other instances' queues, read on the history worker and answered
    // to the request that asked (lot C7b.4): never this session's queue.
    connect(_queuePanel, &QueuePanel::foreignQueuesRequested, this, [this, queue](int generation) {
        PostHistoryService *history = _ngPost ? _ngPost->historyService() : nullptr;
        QPointer<QueuePanel> panel = _queuePanel;
        if (!history || !panel)
            return;
        history->requestForeignQueues(
            queue->view(queue::Domain::Session).queueId,
            panel,
            [panel, generation](const std::optional<QList<queue::ForeignQueue>> &queues,
                                const QString &error) {
            if (panel)
                panel->showForeignQueues(generation, queues, error);
        });
    });
    if (auto *waiting = _queueTab->findChild<QLabel *>(QStringLiteral("queueTabWaiting")))
        waiting->deleteLater();
    _queueTab->layout()->addWidget(_queuePanel);

    _queueToggle = new QToolButton(this);
    _queueToggle->setObjectName(QStringLiteral("queueToggle"));
    _queueToggle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    _queueToggle->setIcon(
        queueicons::icon(queueicons::Glyph::List, palette().color(QPalette::ButtonText), 12));
    _queueToggle->setToolTip(tr("Show the queue (Ctrl+Shift+Q)"));
    _queueToggle->setShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_Q));
    QFont bold = _queueToggle->font();
    bold.setBold(true);
    _queueToggle->setFont(bold);
    connect(_queueToggle, &QToolButton::clicked, this, &MainWindow::_showQueueTab);

    _queueBlockedBadge = new QToolButton(this);
    _queueBlockedBadge->setObjectName(QStringLiteral("queueBlockedBadge"));
    _queueBlockedBadge->setAutoRaise(true);
    _queueBlockedBadge->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    _queueBlockedBadge->setIcon(
        queueicons::icon(queueicons::Glyph::Warn, QColor(0xc2, 0x41, 0x0c), 14));
    _queueBlockedBadge->setToolTip(tr("Blocked posts: show the queue"));
    _queueBlockedBadge->hide();
    connect(_queueBlockedBadge, &QToolButton::clicked, this, [this] {
        _showQueueTab();
        if (_queuePanel)
            _queuePanel->showBlocked(); // every blocked post, nothing else (C7b.2)
    });
    if (auto *bar = qobject_cast<QHBoxLayout *>(_ui->uploadFrame->layout())) {
        bar->insertWidget(0, _queueBlockedBadge);
        bar->insertWidget(0, _queueToggle);
    }
    _queueToggle->show(); // the window may be shown already (a queue started later)
    _buildQueueEtaLabels();

    connect(_queuePanel, &QueuePanel::countsChanged, this, &MainWindow::_onQueueCounts);
    connect(_queuePanel, &QueuePanel::resolveRequested, this, &MainWindow::_resolveQueuePost);
    connect(_queuePanel, &QueuePanel::addFilesRequested, this, [this](const QStringList &dropped) {
        if (!_queuePreview)
            return _addFilesToQueue(dropped); // the queue engine's (lot C7a.7b)
        QStringList paths = dropped;
        if (paths.isEmpty()) {
            const auto hold = _ngPost ? std::make_optional(_ngPost->holdShutdown()) : std::nullopt;
            paths = QFileDialog::getOpenFileNames(this, tr("Add files to the queue"));
        }
        _queuePreview->addPaths(paths);
    });
}

void MainWindow::_addFilesToQueue(QStringList paths)
{
    const auto hold = _ngPost->holdShutdown();
    if (paths.isEmpty())
        paths = QFileDialog::getOpenFileNames(this,
                                              tr("Add files to the queue"),
                                              _ngPost->_inputDir);
    if (paths.isEmpty())
        return;
    // What each one names now, before any question (arbitrage 79.5).
    QHash<QString, PathIdentity> arrived;
    for (const QString &path : std::as_const(paths))
        arrived.insert(QFileInfo(path).absoluteFilePath(), PathIdentity::of(path));
    QList<QStringList> posts;
    if (paths.size() == 1)
        posts << paths;
    else {
        QMessageBox box(
            QMessageBox::Question,
            tr("Add to the queue"),
            tr("%1 items were dropped on the queue: how should they be posted?").arg(paths.size()),
            QMessageBox::NoButton,
            this);
        QAbstractButton *together = box.addButton(tr("One post with all"), QMessageBox::AcceptRole);
        QAbstractButton *each = box.addButton(tr("One post per item"), QMessageBox::AcceptRole);
        box.addButton(QMessageBox::Cancel);
        box.exec();
        if (box.clickedButton() == together)
            posts << paths;
        else if (box.clickedButton() == each)
            for (const QString &path : std::as_const(paths))
                posts << QStringList{ path };
        else
            return;
    }
    updateServers();
    updateParams();
    int added = 0;
    for (const QStringList &post : std::as_const(posts)) {
        QString why;
        if (_admitDroppedPost(post, arrived, &why))
            ++added;
        else if (why.isEmpty()) // its admission said why already
            logError(tr("Not added to the queue: %1").arg(QFileInfo(post.first()).fileName()));
        else
            logError(
                tr("Not added to the queue (%1): %2").arg(QFileInfo(post.first()).fileName(), why));
    }
    if (added)
        log(tr("Posts added to the queue: %1").arg(added));
}

bool MainWindow::_admitDroppedPost(const QStringList &paths,
                                   const QHash<QString, PathIdentity> &arrived,
                                   QString *why)
{
    // A new Quick Post's defaults, as a tab would have them (79.5), never shown.
    PostingWidget draft(_ngPost, this, 0);
    draft.hide();
    draft.init();
    for (const QString &path : paths)
        draft.addPath(path,
                      draft.findChild<QListWidget *>(QStringLiteral("filesList"))->count(),
                      QFileInfo(path).isDir());
    PostingJobOptions options;
    if (!draft.draftOptions(&options, why))
        return false;
    // Another NZB there: the history picks another name, nothing replaced.
    options.overwriteNzb = false;
    const NgPost::QueueAdmission admission = _ngPost->admitPost(options,
                                                                queue::Origin::Drop,
                                                                0,
                                                                nullptr,
                                                                0,
                                                                &arrived);
    if (!admission.accepted)
        *why = admission.error; // some refusals are not logged by the admission (90.3)
    return admission.accepted;
}

void MainWindow::_connectRestoreBanner()
{
    connect(_ngPost, &NgPost::postingStateChanged, this, &MainWindow::_updateRestoreBanner);
    connect(_ngPost->postQueue(),
            &queue::PostQueue::changed,
            this,
            &MainWindow::_updateRestoreBanner);
    connect(_queuePanel, &QueuePanel::restoreResumeRequested, _ngPost, &NgPost::resume);
    connect(_queuePanel, &QueuePanel::restoreBannerClosed, _ngPost, &NgPost::dismissRestoreBanner);
    connect(_queuePanel, &QueuePanel::restoreCheckRequested, this, [this] {
        QList<qint64> blocked;
        for (qint64 id : _ngPost->restoredLot())
            if (const queue::QueueEntry *entry = _ngPost->postQueue()->find(id);
                entry && entry->blocked.isBlocked())
                blocked << id;
        _setQueuePanelShown(true);
        _queuePanel->showBlocked(); // the same view as the badge's (C7b.2)
        _queuePanel->selectPosts(blocked);
    });
    connect(_queuePanel, &QueuePanel::restoreDeferRequested, this, [this] {
        QString why;
        if (_ngPost->deferRestoredLot(&why))
            return;
        const auto hold = std::make_optional(_ngPost->holdShutdown());
        QMessageBox::warning(this,
                             tr("Restored posts"),
                             tr("The restored posts could not be set aside (%1).").arg(why));
    });
    connect(_queuePanel, &QueuePanel::restoreClearRequested, this, &MainWindow::_clearRestoredLot);
    _updateRestoreBanner();
}

void MainWindow::_updateRestoreBanner()
{
    if (!_queuePanel || !_ngPost || !_ngPost->restoreBannerWanted()) {
        if (_queuePanel)
            _queuePanel->setRestoreBanner(0, 0);
        return;
    }
    const QList<qint64> lot = _ngPost->restoredLot();
    int blocked = 0;
    for (qint64 id : lot)
        if (const queue::QueueEntry *entry = _ngPost->postQueue()->find(id);
            entry && entry->blocked.isBlocked())
            ++blocked;
    _queuePanel->setRestoreBanner(static_cast<int>(lot.size()),
                                  blocked,
                                  _ngPost->restoreIntentDropped());
    // A decision waits: the drawer opens for it, once.
    if (!_restoreBannerOpened) {
        _restoreBannerOpened = true;
        _setQueuePanelShown(true);
    }
}

void MainWindow::_clearRestoredLot()
{
    const QList<qint64> lot = _ngPost->restoredLot();
    const auto hold = std::make_optional(_ngPost->holdShutdown());
    QMessageBox box(QMessageBox::Question,
                    tr("Restored posts"),
                    tr("Take the %1 restored posts out of the queue?").arg(lot.size()),
                    QMessageBox::Cancel,
                    this);
    box.setObjectName(QStringLiteral("queueClearRestoredBox"));
    box.setInformativeText(tr("Their source files are never touched; what they already sent stays "
                              "in the history."));
    auto *discard = new QCheckBox(tr("Also delete their prepared archives"), &box);
    discard->setObjectName(QStringLiteral("discardArchives"));
    box.setCheckBox(discard);
    QPushButton *clear = box.addButton(tr("Clear"), QMessageBox::DestructiveRole);
    box.exec();
    if (box.clickedButton() != clear)
        return;
    QString why;
    if (!_ngPost->clearRestoredLot(discard->isChecked(), &why))
        QMessageBox::warning(this,
                             tr("Restored posts"),
                             tr("The restored posts could not be taken out (%1).").arg(why));
}

void MainWindow::_resolveQueuePost(qint64 postId, const queue::QueueView &seen)
{
    queue::PostQueue *queue = _queuePanel ? _queuePanel->queue() : nullptr;
    const queue::QueueEntry *entry = queue ? queue->find(postId) : nullptr;
    if (!entry || !entry->blocked.isBlocked())
        return;
    const QString name = entry->name;
    // Before any box, the refusal's too (review 102.2).
    const auto hold = _ngPost ? std::make_optional(_ngPost->holdShutdown()) : std::nullopt;
    // Changed since it was asked (from a menu left open, say): looked at
    // again, never asked about as it is now unseen (review 101.3).
    if (seen.recipeRevisions.value(postId, ~quint64(0)) != entry->recipeRevision) {
        QMessageBox::information(
            this,
            tr("Blocked post"),
            tr("%1 changed while this was open: look at it again before trying again.").arg(name));
        return;
    }
    const QString why = QueueTableModel::blockText(entry->blocked);
    const QString detail = QueueTableModel::blockDetail(entry->blocked);
    // Tried again only if the post is still the one asked about when the box
    // is answered (lot C7b.1).
    QMessageBox box(QMessageBox::Warning,
                    tr("Blocked post"),
                    tr("%1 is blocked: %2").arg(name, why),
                    QMessageBox::Cancel,
                    this);
    box.setObjectName(QStringLiteral("queueResolveBox"));
    box.setInformativeText((detail.isEmpty() ? QString() : detail + QStringLiteral("\n\n"))
                           + tr("Fix the cause, then try again: the post goes back in its place."));
    QPushButton *retry = box.addButton(tr("Try again"), QMessageBox::AcceptRole);
    box.setDefaultButton(retry);
    box.exec();
    if (box.clickedButton() != retry)
        return;
    const queue::QueueCommandResult result = queue->revalidate(postId, seen);
    if (result.ok())
        return;
    const queue::QueueEntry *now = queue->find(postId);
    QString told;
    if (result.errorCode == QLatin1String("stale_view") || !now)
        told = tr("%1 changed while this was open: look at it again before trying again.")
                   .arg(name);
    else if (now->blocked.isBlocked())
        told = tr("%1 is still blocked: %2").arg(name, QueueTableModel::blockText(now->blocked));
    else
        told = tr("%1 could not be tried again (%2).").arg(name, result.errorCode);
    QMessageBox::information(this, tr("Blocked post"), told);
}

void MainWindow::_onQueueCounts(int total, int blocked)
{
    if (!_queueToggle)
        return;
    _queueToggle->setText(tr("Queue (%1)").arg(total));
    if (_queueTab)
        _ui->postTabWidget->setTabText(_ui->postTabWidget->indexOf(_queueTab),
                                       tr("Queue (%1)").arg(total));
    _queueBlockedBadge->setText(QString::number(blocked));
    _queueBlockedBadge->setVisible(blocked > 0);
}

void MainWindow::_buildQueueEtaLabels()
{
    // Time left (lot C7b.7): the queue's by its button, the transfer's after
    // its counters, each hidden when there is none.
    _queueEtaLabel = new QLabel(this);
    _queueEtaLabel->setObjectName(QStringLiteral("queueEtaLabel"));
    _queueEtaLabel->hide();
    _queueActiveEtaLabel = new QLabel(this);
    _queueActiveEtaLabel->setObjectName(QStringLiteral("queueActiveEtaLabel"));
    _queueActiveEtaLabel->hide();
    if (auto *bar = qobject_cast<QHBoxLayout *>(_ui->uploadFrame->layout())) {
        bar->insertWidget(bar->indexOf(_queueBlockedBadge) + 1, _queueEtaLabel);
        bar->insertWidget(bar->indexOf(_ui->uploadLbl) + 1, _queueActiveEtaLabel);
    }
    connect(_queuePanel, &QueuePanel::etaChanged, this, &MainWindow::_onQueueEta);
    _queuePanel->announceEta(); // worked out as the panel was built (review 192)
    // Gone as soon as its transfer is no longer the one shown or sends no
    // more, never shown again but with its counters (reviews 193, 194.1).
    const auto check = [this] { _showActiveEta(false); };
    connect(_queuePanel->model(), &QueueTableModel::measured, this, check);
    if (_ngPost)
        connect(_ngPost, &NgPost::postingStateChanged, this, check);
}

void MainWindow::_onQueueEta(const QString &queueLeft)
{
    if (!_queueEtaLabel)
        return;
    _queueEtaLabel->setText(QueueTableModel::leftText(queueLeft));
    _queueEtaLabel->setVisible(!queueLeft.isEmpty());
}

void MainWindow::showQueueTransfer(qint64 postId, PostingJob *job)
{
    const queue::PostQueue *queue = _ngPost ? _ngPost->postQueue() : nullptr;
    const queue::QueueEntry *entry = queue ? queue->find(postId) : nullptr;
    _etaJob = job;
    _etaPostId = entry ? postId : 0;
    _etaRunId = entry ? entry->runId : QString();
    if (_queueActiveEtaLabel)
        _queueActiveEtaLabel->hide(); // until its own counters are shown
}

void MainWindow::_showActiveEta(bool withCounters)
{
    if (!_queueActiveEtaLabel)
        return;
    // Only the transfer the counters show, that attempt, until it ends, even
    // if its post stays "posting" (its result not written yet, review 193).
    const queue::PostQueue *queue = _ngPost ? _ngPost->postQueue() : nullptr;
    const queue::QueueEntry *entry = queue && _etaJob && _ngPost->_activeJob == _etaJob
        ? queue->find(_etaPostId)
        : nullptr;
    if (!entry || entry->runId != _etaRunId || !_queuePanel
        || _queuePanel->model()->sendingStopped(*entry)) {
        _queueActiveEtaLabel->hide();
        return;
    }
    if (!withCounters)
        return; // never ahead of them
    _queueActiveEtaLabel->setText(QStringLiteral("· ")
                                  + QueueTableModel::leftText(queue::QueueEta::text(
                                      _queuePanel->model()->entryLeft(*entry))));
    _queueActiveEtaLabel->show();
}

void MainWindow::_setQueuePanelShown(bool shown)
{
    // The queue tab is always there: shown means brought to the front.
    if (shown)
        _showQueueTab();
}
