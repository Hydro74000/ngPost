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

#include "AutoPostWidget.h"
#include "ui_AutoPostWidget.h"
#include "PostInfoDialog.h"
#include "PostingWidget.h"
#include "MainWindow.h"
#include "NgPost.h"
#include "hmi/FlowLayout.h"
#include "hmi/QueueIcons.h"
#include "hmi/QueueTableModel.h"
#include "hmi/UiTheme.h"
#include "queue/PostQueue.h"
#include "utils/PathHelper.h"
#include "FoldersMonitorForNewFiles.h"
#include <QComboBox>
#include <QFileDialog>
#include <QFrame>
#include <QDebug>
#include <QMessageBox>
#include <QKeyEvent>
#include <QMimeData>
#include <QSpinBox>

namespace
{
//! The "- path" a row stood for before a "[…]" suffix annotated it.
constexpr int kRowSourceRole = Qt::UserRole + 1;
//! The queue post a row stands for, once admitted (review 70.4).
constexpr int kRowPostRole = Qt::UserRole + 2;
//! The arrival of a monitored file a row was added for (review 72.1).
constexpr int kRowArrivalRole = Qt::UserRole + 3;

QString rowSource(const QListWidgetItem *item)
{
    const QVariant source = item->data(kRowSourceRole);
    return source.isValid() ? source.toString() : item->text();
}

//! A row whose post is over: a file dropped again at the same path is
//! another row, never this one (review 69.5).
bool rowFinished(const QListWidgetItem *item)
{
    const QVariant waiting = item->data(Qt::UserRole);
    return waiting.isValid() && !waiting.toBool();
}


} // namespace

AutoPostWidget::AutoPostWidget(NgPost *ngPost, MainWindow *hmi) :
    QWidget(hmi),
    _ui(new Ui::AutoPostWidget),
    _hmi(hmi),
    _ngPost(ngPost),
    _isMonitoring(false),
    _currentPostIdx(1)
{
    _ui->setupUi(this);
    _buildPage();
    _buildRules();
    _buildMonitorCard();
    connect(_ui->filesList, &SignedListWidget::rightClick, this, &AutoPostWidget::onSelectFilesClicked);
}

void AutoPostWidget::_buildPage()
{
    using queueicons::Glyph;
    uitheme::setLook(_ui->pageTitle, "h1");
    uitheme::setLook(_ui->monitorLabel, "mute");
    _ui->autoDirButton->setIcon({});
    _ui->scanAutoDirButton->setIcon(queueicons::inkIcon(Glyph::Search));
    _ui->addMonitoringFolderButton->setIcon(queueicons::inkIcon(Glyph::Plus));
    uitheme::setLook(_ui->selectFilesButton, "flat");
    _ui->selectFilesButton->setIcon(queueicons::inkIcon(Glyph::Plus));
    uitheme::setLook(_ui->dropHint, "small");
    uitheme::setLook(_ui->postButton, "primary");
    connect(_ui->selectFilesButton,
            &QAbstractButton::clicked,
            this,
            &AutoPostWidget::onSelectFilesClicked);
    const QAbstractItemModel *rows = _ui->filesList->model();
    connect(rows, &QAbstractItemModel::rowsInserted, this, &AutoPostWidget::_refreshCount);
    connect(rows, &QAbstractItemModel::rowsRemoved, this, &AutoPostWidget::_refreshCount);
    connect(rows, &QAbstractItemModel::modelReset, this, &AutoPostWidget::_refreshCount);
}

void AutoPostWidget::_buildMonitorCard()
{
    uitheme::setLook(_ui->monitorCard, "card");
    uitheme::setLook(_ui->delNote, "small");
    uitheme::setLook(_ui->advancedButton, "link");
    QWidget *area = _ui->monitorArea;
    const auto named = [](auto *field, const char *name) {
        field->setObjectName(QLatin1String(name));
        return field;
    };
    _extensionsLabel = new QLabel(area);
    _extensions = named(new QLineEdit(area), "extensionFilterEdit");
    _extensions->setFixedWidth(200);
    _extensionsLabel->setBuddy(_extensions);
    _foldersToo = named(new QCheckBox(area), "dirAllowedCB");
    _bundleNfo = named(new QCheckBox(area), "copyNfoCB");
    // Like the nfo, the sheet goes with every post of the page, in either mode.
    _postInfoCB = named(new QCheckBox(area), "autoPostInfoCB");
    _postInfoCB->setChecked(!_ngPost->postInfoTemplatePath().isEmpty());
    _postInfoButton = named(new QPushButton(area), "autoPostInfoButton");
    uitheme::setLook(_postInfoButton, "link");
    _postInfoButton->setVisible(_postInfoCB->isChecked());
    connect(_postInfoCB, &QCheckBox::toggled, this, &AutoPostWidget::onPostInfoToggled);
    connect(_postInfoButton, &QAbstractButton::clicked, this, &AutoPostWidget::onEditPostInfo);
    auto *extensions = new QWidget(area);
    auto *pair = new QHBoxLayout(extensions);
    pair->setContentsMargins(0, 0, 0, 0);
    pair->setSpacing(8);
    pair->addWidget(_extensionsLabel);
    pair->addWidget(_extensions);
    auto *line = new FlowLayout(area, 20, 8);
    for (QWidget *field : std::initializer_list<QWidget *>{ extensions,
                                                            _foldersToo,
                                                            _bundleNfo,
                                                            _postInfoCB,
                                                            _postInfoButton })
        line->addWidget(field);

    QWidget *advanced = _ui->advancedArea;
    _delayLabel = new QLabel(advanced);
    _delay = named(new QSpinBox(advanced), "monitorDelaySB");
    _delay->setRange(1, 120);
    _delayLabel->setBuddy(_delay);
    _nzbFolders = named(new QCheckBox(advanced), "monitorNzbFoldersCB");
    auto *delay = new QWidget(advanced);
    auto *waited = new QHBoxLayout(delay);
    waited->setContentsMargins(0, 0, 0, 0);
    waited->setSpacing(8);
    waited->addWidget(_delayLabel);
    waited->addWidget(_delay);
    auto *more = new FlowLayout(advanced, 20, 8);
    more->addWidget(delay);
    more->addWidget(_nzbFolders);
    advanced->hide();
    connect(_ui->advancedButton, &QAbstractButton::clicked, this, [this] {
        _ui->advancedArea->setVisible(_ui->advancedArea->isHidden());
        _drawAdvanced();
    });
    _drawAdvanced();
}

void AutoPostWidget::_drawAdvanced()
{
    _ui->advancedButton->setIcon(queueicons::linkIcon(
        _ui->advancedArea->isHidden() ? queueicons::Glyph::Chevron : queueicons::Glyph::ChevronUp));
}

void AutoPostWidget::_retranslatePage()
{
    _ui->pageTitle->setText(_ngPost->folderMonitoringName());
    _ui->autoDirEdit->setAccessibleName(tr("Folder"));
    _ui->filesList->setAccessibleName(tr("Files"));
    _extensionsLabel->setText(tr("Monitored extensions"));
    _extensions->setPlaceholderText(tr("all of them"));
    _extensions->setToolTip(tr("Only the files with these extensions are posted, separated by "
                               "commas (ex: mkv, mp4, iso)"));
    _foldersToo->setText(tr("Folders too"));
    _foldersToo->setToolTip(tr("shall we post incoming folders"));
    _bundleNfo->setText(tr("Add the .nfo of the same name"));
    _bundleNfo->setToolTip(
        tr("When a posted file has a sibling .nfo (same name, different extension) next to it, "
           "include that .nfo in the same post (the lone .nfo is not posted separately)"));
    _postInfoCB->setText(tr("Post info sheet"));
    // Said plainly: this is not a per post choice here.
    _postInfoCB->setToolTip(tr("Applies to every post this auto posting launches."));
    _postInfoButton->setText(tr("Edit the sheet\342\200\246"));
    _postInfoButton->setToolTip(tr("Model and fields used by all the posts of this run."));
    _delayLabel->setText(tr("Look at the folder every"));
    _delay->setSuffix(tr(" s"));
    _nzbFolders->setText(tr("Put the NZB files in a subfolder named after the monitored folder"));
}

void AutoPostWidget::_showMode()
{
    using queueicons::Glyph;
    _ui->monitorLabel->setVisible(_isMonitoring);
    _ui->monitorLabel->setText(
        tr("Monitoring · %n folder(s)", nullptr, static_cast<int>(_monitored.size())));
    _ui->monitorLabel->setToolTip(_monitored.join(QLatin1Char('\n')));
    _ui->monitorButton->setText(_isMonitoring ? tr("Stop Monitoring") : tr("Monitor this folder"));
    _ui->monitorButton->setIcon(queueicons::inkIcon(_isMonitoring ? Glyph::Stop : Glyph::Eye));
    _ui->autoDirEdit->setEnabled(!_isMonitoring);
    _ui->autoDirButton->setEnabled(!_isMonitoring);
    _ui->scanAutoDirButton->setVisible(!_isMonitoring);
    _ui->addMonitoringFolderButton->setVisible(_isMonitoring);
    _ui->scanBox->setVisible(!_isMonitoring);
    _ui->lockedLabel->setVisible(_isMonitoring);
    _ui->delNote->setText(_isMonitoring ? tr("Unticking it also spares the posts under way.")
                                        : tr("Only while a folder is monitored."));
    if (_isMonitoring)
        _ui->filesList->setArrivalTitles(tr("Arrivals"), tr("State"), tr("NZB saved in"));
    else
        _ui->filesList->setTitles(tr("To post"), tr("Size"));
    _ui->filesList->setEditable(!_isMonitoring);
    _refreshRules(); // frozen while monitoring, each to its own rule otherwise
    _refreshCount();
}

void AutoPostWidget::_addMonitored(const QString &folder)
{
    // A row of its own, out of sight: the arrivals are counted after it.
    _monitored << QDir::toNativeSeparators(folder);
    auto *row = new QListWidgetItem(tr("Monitoring %1").arg(folder));
    _ui->filesList->addItem(row);
    row->setHidden(true);
    _ui->monitorLabel->setText(
        tr("Monitoring · %n folder(s)", nullptr, static_cast<int>(_monitored.size())));
    _ui->monitorLabel->setToolTip(_monitored.join(QLatin1Char('\n')));
}

QString AutoPostWidget::_nzbFolderOf(const QFileInfo &file) const
{
    const QString folder = _ngPost->_nzbPath;
    return _ngPost->_monitor_nzb_folders
        ? QDir(folder).filePath(QDir(file.absolutePath()).dirName())
        : folder;
}

void AutoPostWidget::_refreshCount()
{
    if (_isMonitoring)
        return;
    int posts = 0;
    for (int i = 0; i < _ui->filesList->count(); ++i) {
        const QString path = _ui->filesList->item(i)->text();
        // Bundled with its sibling, it makes no post.
        posts += path.endsWith(QLatin1String(".nfo"), Qt::CaseInsensitive)
                && _ngPost->_autoIsBundledNfo(QFileInfo(path))
            ? 0
            : 1;
    }
    _ui->postButton->setText(posts ? tr("Generate %n post(s)", nullptr, posts)
                                   : tr("Generate Posts"));
}

void AutoPostWidget::refreshCompact()
{
    const bool compact = _hmi->isCompact();
    _ui->protectionTitle->setVisible(!compact);
    _ui->dropHint->setVisible(!compact);
    _ui->delNote->setVisible(!compact);
    _refreshRules();
}

void AutoPostWidget::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    // A tool may have been installed, or its path given, meanwhile.
    refreshCompact();
}

void AutoPostWidget::followQueue(const queue::PostQueue &queue)
{
    if (!_isMonitoring)
        return;
    QHash<qint64, int> places;
    int place = 0;
    for (const queue::QueueEntry &entry : queue.snapshot())
        places.insert(entry.postId, ++place);
    for (int i = 1; i < _ui->filesList->count(); ++i) {
        QListWidgetItem *item = _ui->filesList->item(i);
        const qint64 post = item->data(kRowPostRole).toLongLong();
        const queue::QueueEntry *entry = post && !rowFinished(item) ? queue.find(post) : nullptr;
        if (!entry || entry->blocked.isBlocked() || entry->lifecycle == queue::Lifecycle::Posting)
            continue; // said by its own notification
        using Tone = SignedListWidget::Tone;
        if (entry->lifecycle == queue::Lifecycle::Queued && !entry->held)
            _ui->filesList->setState(item,
                                     tr("In the queue, place %1").arg(places.value(post)),
                                     Tone::Waiting);
        else
            _ui->filesList->setState(item,
                                     QueueTableModel::stateText(*entry),
                                     entry->held ? Tone::Waiting : Tone::Preparing);
    }
}

AutoPostWidget::~AutoPostWidget()
{
    // The list goes after this body, and says so to whoever still listens.
    disconnect(_ui->filesList->model(), nullptr, this, nullptr);
    delete _ui;
}

void AutoPostWidget::init()
{
    connect(_ngPost,
            &NgPost::par2DefaultsChanged,
            this,
            &AutoPostWidget::refreshPar2Default,
            Qt::UniqueConnection);
    _ui->autoDirEdit->setText(_ngPost->_inputDir);
    // Its own settings (AUTO_*): neither PACK nor the defaults of a posting tab.
    for (QSpinBox *box : { _nameLength, _passLength })
        box->setRange(5, 50);
    _ui->filesList->setSelectionMode(QAbstractItemView::ExtendedSelection);

    connect(_ui->autoDirButton,     &QAbstractButton::clicked, this, &AutoPostWidget::onSelectAutoDirClicked);
    connect(_ui->scanAutoDirButton,
            &QAbstractButton::clicked,
            this,
            &AutoPostWidget::onScanAutoDirClicked);
    _ui->startJobsCB->setChecked(true);

    _ui->latestFilesFirstCB->setChecked(true);

    connect(_ui->postButton,   &QAbstractButton::clicked, this,    &AutoPostWidget::onGenQuickPosts);

    connect(_ui->monitorButton, &QAbstractButton::clicked, this, &AutoPostWidget::onMonitoringClicked);

    connect(_ui->delFilesCB, &QAbstractButton::toggled, this, &AutoPostWidget::onDelFilesToggled);


    connect(_ui->addMonitoringFolderButton, &QAbstractButton::clicked, this, &AutoPostWidget::onAddMonitoringFolder);


    _extensions->setText(_ngPost->_monitorExtensions.join(QStringLiteral(", ")));
    _foldersToo->setChecked(!_ngPost->_monitorIgnoreDir);
    _bundleNfo->setChecked(_ngPost->_autoIncludeNfo);
    _delay->setValue(_ngPost->_monitorSecDelayScan);
    _nzbFolders->setChecked(_ngPost->_monitor_nzb_folders);
    refreshPasswordChoices();
    _connectSettings();
    retranslate();
}


void AutoPostWidget::onGenQuickPosts()
{
    const bool compress = _ngPost->_autoPacking.compress;

    QFileInfoList files;
    for (int i = 0 ; i < _ui->filesList->count() ; ++i)
    {
        QFileInfo fileInfo(_ui->filesList->item(i)->text());
        if (fileInfo.exists())
            files << fileInfo;
        if (!compress && fileInfo.isDir())
        {
            _ngPost->error(tr("You can't use auto posting without compression on folders... (%1)").arg(fileInfo.fileName()));
            return ;
        }
    }
    if (files.isEmpty())
    {
        QMessageBox::warning(nullptr,
                             tr("Nothing to post..."),
                             tr("There is nothing to post!\n\
Press the Scan button and remove what you don't want to post ;)\n\
(To remove files, select in the list and press DEL or BackSpace)"));
        return;
    }

    _hmi->takeSettings();

    bool startPost = _ui->startJobsCB->isChecked();
    for (const QFileInfo &file : files)
    {
        // For every post, as for a monitored file: the previous post wrote its
        // tab's values (password length...) over the shared ones.
        udatePostingParams();
        // "copy nfo alongside other files": a lone .nfo that has a sibling is not
        // posted on its own, and any other file pulls in its sibling .nfo so both
        // end up in the same post (udatePostingParams() above refreshed the flag)
        if (_ngPost->_autoIsBundledNfo(file))
            continue;

        QFileInfoList postFiles{file};
        QFileInfo nfo = _ngPost->_autoSiblingNfo(file);
        if (nfo.isFile())
            postFiles << nfo;

        // This tab's packing, archive password included, before the files:
        // without a random archive name, the first file gives its own.
        PostingWidget *quickPostWidget = _hmi->addNewQuickTab();
        quickPostWidget->applyAutoPacking();
        for (const QFileInfo &postFile : postFiles)
            quickPostWidget->addPath(postFile.absoluteFilePath(), 0, postFile.isDir());
        // One choice for the whole run: every post it launches gets it.
        quickPostWidget->setPostInfo(_postInfoCB && _postInfoCB->isChecked(),
                                     _postInfoTemplate,
                                     _postInfoOutput,
                                     _postInfoMeta);

        if (startPost)
            quickPostWidget->postFiles(false);
    }
}


void AutoPostWidget::onSelectAutoDirClicked()
{
    QString path = QFileDialog::getExistingDirectory(
                this,
                tr("Select a Folder"),
                _ui->autoDirEdit->text(),
                QFileDialog::ShowDirsOnly);

    if (!path.isEmpty()) {
        _ui->autoDirEdit->setText(path);
        _takeFolder();
    }
}

void AutoPostWidget::onScanAutoDirClicked()
{
    QDir autoDir(_ui->autoDirEdit->text());
    if (autoDir.exists())
    {
        _ui->filesList->clear2();
        QDir::SortFlags sort = _ui->latestFilesFirstCB->isChecked() ? QDir::Time : QDir::Name;
        for (const QFileInfo &file : autoDir.entryInfoList(QDir::Files|QDir::Dirs|QDir::NoDotAndDotDot, sort))
            if (!_ngPost->_isOfTheHistory(file))
                _ui->filesList->addPathIfNotInList(file.absoluteFilePath(), 0, file.isDir());
    }
    else
        QMessageBox::warning(nullptr,
                             tr("No auto directory selected..."),
                             tr("There is no auto directory!\nPlease select one."));
}

void AutoPostWidget::onMonitoringClicked()
{
    if (_isMonitoring)
    {
        if (_ngPost->hasMonitoringPostingJobs())
        {
            int res = QMessageBox::question(this,
                                  tr("Ongoing Monitoring post"),
                                  tr("There are still ongoing or pending Monitoring Posts.\n We're going to stop all of them.\nAre you sure you want to proceed?")
                                  );
            if (res == QMessageBox::No)
                return;
            else
                _ngPost->closeAllMonitoringJobs();
        }
        _ui->filesList->clear2();
        _ngPost->_stopMonitoring();
        _monitored.clear();
    }
    else
    {
        _currentPostIdx = 1;
        _ui->filesList->clear2();
        QString folderPath = _ui->autoDirEdit->text();
        QFileInfo fi(folderPath);
        if (!fi.exists() || !fi.isDir() || !fi.isReadable())
        {
            QMessageBox::warning(this, tr("Error accessing Auto Dir..."), tr("The auto directory must exist and be readable..."));
            return;
        }
        if (!_ngPost->_autoPacking.compress) {
            _showDetail(true); // its note says why, beside the choice to change
            _archiveMode->setFocus();
            return;
        }
        _hmi->takeSettings(); // it posts with what is shown now
        _addMonitored(folderPath);
        _ngPost->_startMonitoring(folderPath);
    }

    _isMonitoring = !_isMonitoring;
    _showMode();

    if (_isMonitoring)
        _ui->filesList->setSelectionMode(QAbstractItemView::NoSelection);
    else
        _ui->filesList->setSelectionMode(QAbstractItemView::ExtendedSelection);
}

void AutoPostWidget::newFileToProcess(const QFileInfo &fileInfo, quint64 arrival)
{
    auto *newItem = new QListWidgetItem(QStringLiteral("- %1").arg(fileInfo.absoluteFilePath()));
    _ui->filesList->setArrival(newItem, fileInfo, PathHelper::homely(_nzbFolderOf(fileInfo)));
    _ui->filesList->setState(newItem, tr("Found"), SignedListWidget::Tone::Waiting);
    newItem->setData(Qt::UserRole, true);
    newItem->setData(kRowArrivalRole, arrival);
    newItem->setForeground(_hmi->pendingColor());
    _ui->filesList->addItem(newItem);
}

void AutoPostWidget::tagArrival(quint64 arrival, qint64 postId)
{
    for (int i = 1; i < _ui->filesList->count(); ++i) {
        QListWidgetItem *item = _ui->filesList->item(i);
        if (item->data(kRowArrivalRole).toULongLong() == arrival) {
            item->setData(kRowPostRole, postId);
            return;
        }
    }
}

void AutoPostWidget::onDelFilesToggled(bool checked)
{
    if (checked)
        QMessageBox::warning(this,
                         tr("Deleting files/folders once posted"),
                         tr("You're about to delete files from your computer once they've been posted!\nUse it at your own risk!\nIt will be irreversible..."));
    // Ticked, it is for the files this tab posts from now on, which read it when
    // they arrive: a post under way may be another tab's, whose files nobody
    // asked to delete. Unticked, no post deletes anything any more.
    else
        _ngPost->keepFilesOfCurrentPosts();
}

void AutoPostWidget::onAddMonitoringFolder()
{
    QString path = QFileDialog::getExistingDirectory(
                this,
                tr("Select a Monitoring Folder to add"),
                _ui->autoDirEdit->text(),
                QFileDialog::ShowDirsOnly);

    if (!path.isEmpty())
    {
        QFileInfo newDir(path);
        if (newDir.exists() && newDir.isDir() && newDir.isReadable())
        {
            _addMonitored(newDir.absoluteFilePath());
            _ngPost->addMonitoringFolder(newDir.absoluteFilePath());
        }
    }
}

#include "PostingJob.h"
void AutoPostWidget::onMonitorJobStart()
{
    const auto *job = static_cast<PostingJob *>(sender());
    updateStartedJob(job->getFirstOriginalFile(), job->isQueueRuntime() ? job->historyPostId() : 0);
}

int AutoPostWidget::_rowOf(const QString &srcPath, qint64 postId, int from) const
{
    // The line of its post first; else the first open one with its path that
    // no other post holds: two posts at one path keep their own (review 70.4).
    const int count = _ui->filesList->count();
    if (postId > 0)
        for (int i = 1; i < count; ++i)
            if (_ui->filesList->item(i)->data(kRowPostRole).toLongLong() == postId)
                return i;
    for (int i = qMax(1, from); i < count; ++i) {
        const QListWidgetItem *item = _ui->filesList->item(i);
        const qint64 tag = item->data(kRowPostRole).toLongLong();
        if (rowSource(item) == srcPath && !rowFinished(item) && (tag == 0 || tag == postId))
            return i;
    }
    return -1;
}

void AutoPostWidget::tagRow(const QString &path, qint64 postId)
{
    // The line of this arrival: the last one of its path, still open and no
    // post's yet; an earlier one an admission refused never takes it (71.2).
    const QString srcPath = QString("- %1").arg(path);
    for (int i = _ui->filesList->count() - 1; i > 0; --i) {
        QListWidgetItem *item = _ui->filesList->item(i);
        if (rowSource(item) == srcPath && !rowFinished(item)
            && item->data(kRowPostRole).toLongLong() == 0) {
            item->setData(kRowPostRole, postId);
            return;
        }
    }
}

void AutoPostWidget::updateStartedJob(const QString &path, qint64 postId)
{
    const QString srcPath = QString("- %1").arg(path);
    // From the post in progress on; one blocked earlier and taken up again
    // may be above it.
    int row = _rowOf(srcPath, postId, _currentPostIdx);
    if (row < 0)
        row = _rowOf(srcPath, postId, 1);
    if (row < 0)
        return;
    QListWidgetItem *item = _ui->filesList->item(row);
    item->setText(srcPath); // a block it showed is over
    item->setForeground(_hmi->sPostingColor);
    _ui->filesList->setState(item, tr("Posting"), SignedListWidget::Tone::Posting);
    _ui->filesList->followItem(item);
    _currentPostIdx = row;
}

void AutoPostWidget::updateBlockedJob(const QString &path, const QString &why, qint64 postId)
{
    const QString srcPath = QString("- %1").arg(path);
    const int row = _rowOf(srcPath, postId, 1);
    if (row < 0)
        return;
    QListWidgetItem *item = _ui->filesList->item(row);
    item->setData(kRowSourceRole, srcPath);
    if (why.isEmpty()) {
        item->setText(srcPath); // waiting again, its turn to come
        item->setData(Qt::ForegroundRole, QVariant());
        _ui->filesList->setState(item, tr("Waiting"), SignedListWidget::Tone::Waiting);
    } else {
        item->setText(QString("%1 [%2]").arg(srcPath, why));
        item->setForeground(_hmi->sDoneKOColor);
        _ui->filesList->setState(item, tr("Blocked: %1").arg(why), SignedListWidget::Tone::Warning);
    }
}

void AutoPostWidget::onSelectFilesClicked()
{
    if (!_isMonitoring)
    {
        QStringList files = QFileDialog::getOpenFileNames(
                    this,
                    tr("Select one or more files"),
                    _ngPost->_inputDir);

        int currentNbFiles = _ui->filesList->count();
        for (const QString &file : files)
            _ui->filesList->addPathIfNotInList(file, currentNbFiles);
    }
}

void AutoPostWidget::_takeChoices()
{
    _ngPost->_monitorIgnoreDir = !_foldersToo->isChecked();
    _ngPost->_autoIncludeNfo = _bundleNfo->isChecked();
    _ngPost->_monitor_nzb_folders = _nzbFolders->isChecked();
    _refreshCount();
}

void AutoPostWidget::_takeFolder()
{
    const QFileInfo inputDir(_ui->autoDirEdit->text());
    if (inputDir.isDir() && inputDir.isWritable())
        _ngPost->_inputDir = inputDir.absoluteFilePath();
}

void AutoPostWidget::_takeExtensions()
{
    _ngPost->_monitorExtensions.clear();
    for (const QString &extension : _extensions->text().split(QLatin1Char(','), Qt::SkipEmptyParts))
        if (!extension.trimmed().isEmpty())
            _ngPost->_monitorExtensions << extension.trimmed();
}

void AutoPostWidget::_connectSettings()
{
    _connectRules();
    for (const QCheckBox *box : { _foldersToo, _bundleNfo, _nzbFolders })
        connect(box, &QAbstractButton::toggled, this, &AutoPostWidget::_takeChoices);
    _delay->setKeyboardTracking(false);
    connect(_delay, &QSpinBox::valueChanged, this, [this](int seconds) {
        _ngPost->_setMonitorDelay(static_cast<ushort>(seconds));
    });
    connect(_ui->autoDirEdit, &QLineEdit::editingFinished, this, &AutoPostWidget::_takeFolder);
    connect(_extensions, &QLineEdit::editingFinished, this, &AutoPostWidget::_takeExtensions);
}

void AutoPostWidget::udatePostingParams()
{
    // What is still being typed is a value now.
    for (QSpinBox *box : { _nameLength, _passLength, _par2Rate, _delay })
        box->interpretText();
    _takeChoices();
    _takeFolder();
    _takeExtensions();
}

void AutoPostWidget::updateFinishedJob(const QString &path,
                                       uint nbArticles,
                                       uint nbUploaded,
                                       uint nbFailed,
                                       qint64 postId)
{
    _handleFinishedJob(path, nbArticles, nbUploaded, nbFailed, postId);
}

void AutoPostWidget::_handleFinishedJob(const QString &path,
                                        uint nbArticles,
                                        uint nbUploaded,
                                        uint nbFailed,
                                        qint64 postId)
{
    QString srcPath = QString("- %1").arg(path);
    const int row = _rowOf(srcPath, postId, 1);
    if (row < 0)
        return;
    QListWidgetItem *item = _ui->filesList->item(row);
    item->setData(kRowSourceRole, srcPath);
    QColor color(_hmi->sDoneOKColor);
    if (nbUploaded > 0 && nbFailed == 0) {
        item->setText(QString("%1 [%2 ok]").arg(srcPath).arg(nbArticles));
        _ui->filesList->setState(item, tr("Posted"), SignedListWidget::Tone::Good);
    } else {
        item->setText(QString("%1 [%2 err / %3]").arg(srcPath).arg(nbFailed).arg(nbArticles));
        if (nbFailed == nbArticles)
            color = _hmi->sDoneKOColor;
        else
            color = _hmi->sArticlesFailedColor;
        _ui->filesList->setState(
            item,
            nbFailed == nbArticles ? tr("Not posted")
                                   : tr("%1 articles of %2 missing").arg(nbFailed).arg(nbArticles),
            SignedListWidget::Tone::Bad);
    }
    item->setData(Qt::UserRole, false);
    item->setForeground(color);
    // No scroll: the next job's start brings the list there.
}

bool AutoPostWidget::deleteFilesOncePosted() const { return _ui->delFilesCB->isChecked(); }

void AutoPostWidget::fillPostInfo(PostingJobOptions &options) const
{
    options.writePostInfoFile = _postInfoCB->isChecked();
    if (!options.writePostInfoFile)
        return;
    options.meta = _postInfoMeta;
    options.postInfoTemplate = _postInfoTemplate;
    options.postInfoOutput = _postInfoOutput;
}

void AutoPostWidget::retranslate()
{
    _ui->retranslateUi(this);
    _retranslatePage();
    _retranslateRules();
    _showMode(); // names what both modes call differently
}

void AutoPostWidget::handleKeyEvent(QKeyEvent *keyEvent)
{
    if (!_isMonitoring)
    {
        qDebug() << "[AutoPostWidget::handleKeyEvent] key event: " << keyEvent->key();
        if(keyEvent->key() == Qt::Key_Delete || keyEvent->key() == Qt::Key_Backspace)
        {
            for (QListWidgetItem *item : _ui->filesList->selectedItems())
            {
                qDebug() << "[AutoPostWidget::handleKeyEvent] remove item: " << item->text();
                _ui->filesList->removeItemWidget2(item);
                delete item;
            }
        }
    }
}


void AutoPostWidget::handleDropEvent(QDropEvent *e)
{
    if (!_isMonitoring)
    {
        int currentNbFiles = _ui->filesList->count();
        for (const QUrl &url : e->mimeData()->urls())
        {
            QString fileName = url.toLocalFile();
            _ui->filesList->addPathIfNotInList(fileName, currentNbFiles, QFileInfo(fileName).isDir());
        }
    }
}

//! An auto posting run knows none of the per post names yet: every post it
//! creates gets its own nzb and archive. Only the settings shared by the whole
//! run can be shown.
PostInfoData AutoPostWidget::_postInfoPreview() const
{
    PostInfoData postData;
    postData.appVersion = QString(APP_VERSION);
    postData.groups = _ngPost->groups();
    if (!_ngPost->_genFrom && !_ngPost->_from.empty())
        postData.nzbPoster = QString::fromStdString(_ngPost->_from);
    const NgPost::AutoPacking &packing = _ngPost->_autoPacking;
    postData.par2Pct = !packing.doPar2 ? -1
        : packing.par2Pct < 0          ? static_cast<int>(_ngPost->_par2PctDefault)
                                       : packing.par2Pct;
    return postData;
}

void AutoPostWidget::onPostInfoToggled(bool checked)
{
    _postInfoButton->setVisible(checked);
}

void AutoPostWidget::onEditPostInfo()
{
    PostInfoDialog dlg(_ngPost->postInfoTemplatePath(),
                       _postInfoTemplate,
                       _postInfoMeta,
                       _ngPost->sessionPostInfoTemplates(),
                       _postInfoPreview(),
                       _ngPost->postInfoOutputPattern(),
                       _postInfoOutput,
                       this);
    int const answer = dlg.exec();

    // The list of models is kept whatever the answer: opening a file, or
    // dropping one from the list, is housekeeping, not a change to this post.
    _ngPost->setSessionPostInfoTemplates(dlg.sessionTemplates());

    if (answer != QDialog::Accepted)
        return;

    QString duplicate;
    const QMap<QString, MetaValue> meta = dlg.meta(&duplicate);
    if (!duplicate.isEmpty())
    {
        _hmi->logError(tr("The post information lists '%1' twice. "
                          "Remove one of the two lines.")
                           .arg(duplicate));
        return;
    }

    _postInfoTemplate = dlg.templateOverride();
    _postInfoOutput   = dlg.outputOverride();
    _postInfoMeta     = meta;

    if (dlg.setAsDefault())
    {
        _ngPost->setPostInfoTemplate(_postInfoTemplate.isEmpty() ? _ngPost->postInfoTemplatePath()
                                                                 : _postInfoTemplate);
        _postInfoTemplate.clear();
        if (!_postInfoOutput.isEmpty())
        {
            _ngPost->setPostInfoOutput(_postInfoOutput);
            _postInfoOutput.clear();
        }
        _ngPost->saveConfig();
        _hmi->log(tr("Post info defaults saved: model %1, written to %2")
                      .arg(_ngPost->postInfoTemplatePath(), _ngPost->postInfoOutputPattern()));
    }
}

void AutoPostWidget::refreshPendingColors()
{
    for (int i = 0; i < _ui->filesList->count(); ++i) {
        auto *item = _ui->filesList->item(i);
        if (item->data(Qt::UserRole).toBool())
            item->setForeground(_hmi->pendingColor());
    }
}
