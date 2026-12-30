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

#ifndef POSTINGWIDGET_H
#define POSTINGWIDGET_H

#include <QWidget>
class NgPost;
class NntpFile;
class MainWindow;
class PostingJob;
struct PostingJobOptions;
#include "hmi/ProtectionPicker.h"
#include "postinfo/PostInfoData.h"
#include "queue/QueueEntry.h"

#include <QFileInfoList>
#include <QMap>

#include <memory>

class QCheckBox;
class QLabel;
class QLineEdit;
class QListWidgetItem;
class QPushButton;
class QSpinBox;
class QWidget;

namespace Ui {
class PostingWidget;
}

class PostingWidget : public QWidget
{
    Q_OBJECT

private:
    enum class STATE {IDLE, POSTING, STOPPING};

    Ui::PostingWidget *_ui;
    MainWindow        *_hmi;
    NgPost            *_ngPost;
    const uint         _jobNumber;
    PostingJob        *_postingJob;
    //! Queue engine: the post this tab submitted, before and while it has a
    //! runtime; its sources, to give them back if it leaves the queue unsent.
    qint64 _queuedPostId = 0;
    QStringList _queuedInputPaths;
    //! Queue engine (lot C7a.7a): its post waits and its fields may be edited,
    //! changed since loaded or saved, the version the changes apply to.
    bool _queueEditable = false;
    bool _queueEdited = false;
    bool _loadingRecipe = false;
    //! Part of it sent (its manifest engaged): only keepRar may change (79.2).
    bool _keepRarOnly = false;
    quint64 _editSession = 0; //!< each load or leave: a question's answer is for one only
    //! What its recipe controls allow now: a draft's, a queued post's.
    enum class RecipeLock {
        Draft,       //!< not queued: everything as a draft has it
        Editable,    //!< waiting: its recipe, its frozen NFO copy aside
        KeepRarOnly, //!< part of it sent
        Locked       //!< preparing, sending, finalizing
    };
    RecipeLock _recipeLock = RecipeLock::Draft;
    //! Dialogs open that it opened, or that are about it (reviews 81, 82).
    int _openDialogs = 0;
    bool _closeAfterDialogs = false;
    //! Its recipe controls follow the queue's rights (review 80.6).
    void _applyRecipeLock();
    //! What a switch just enabled again stays as the queue's rights say (81.6).
    void _enforceRecipeLock();
    queue::QueueView _editView;
    QPushButton *_saveButton = nullptr;
    void _initQueueEdit();
    void _noteQueueEdit();
    //! Its post's recipe in the fields, as the queue holds it now.
    void _loadQueuedRecipe(const queue::QueueEntry &entry);
    //! Still editable now: waiting, not engaged, not followed by a runtime.
    bool _editableNow(const queue::QueueEntry &entry) const;
    //! Its options as @p job holds them: packing, PAR2, kept archives, NFO
    //! copy, post information (not its files nor its NZB).
    void _showRecipeOptions(const PostingJobOptions &job);
    //! No longer editable: unsaved changes are dropped, and said to be.
    void _leaveQueueEdit();
    void _refreshQueueEdit();
    void _refreshQueueEditControls();
    //! What the tab says of its queued post, checked; false: refused, said why.
    bool _queueEditFromTab(const queue::QueueEntry &entry, PostingJobOptions *fromTab);
    void onQueueEntryChanged(qint64 postId);
    STATE              _state;
    bool               _postingFinished;
    //! A finished post this tab may submit again from scratch: its preparation
    //! failed before any transfer, or the user stopped it.
    bool _resubmittable = false;
    bool _postSent = false; //!< its last post went through, every article posted
    QString _blockedWhy;    //!< why the queue keeps its post blocked, if it does
    //! What a stopped post leaves behind until this tab posts again: the NZB
    //! it may have written, its history row and its temporary archives.
    struct StoppedAttempt
    {
        qint64 historyPostId = 0;
        QString nzbPath;
        QString archiveFolder;
    };
    StoppedAttempt _stoppedAttempt;
    void _armResubmission(const PostingJob *job);
    void _supersedeStoppedAttempt();
    void _fillJobOptions(PostingJobOptions &options,
                         const QString &nzbPath,
                         const QFileInfoList &files) const;
    //! From the submission until the job is over, queued and paused included.
    bool _isSubmitted() const;
    //! The password this post announces: the one of the archive ngPost builds,
    //! so none without compression, even if the greyed box is still ticked.
    QString _archivePassword() const;
    //! Greys what would change the list while it is not this tab's to change.
    void _refreshFileControls();
    void _refreshPostButton();
    bool _isStoppedAttemptNzb(const QString &nzbPath) const;
    bool _stoppedAttemptIsReplaceable() const;

    //! The last password ngPost drew for this tab: the history tells a drawn
    //! password from a typed one.
    QString _drawnPassword;
    //! The same for the archive name, and the one the first file gave: neither
    //! was typed, a level may replace it.
    QString _drawnName;
    QString _filesName;

    // The protection of the post (PostingWidgetRecipe.cpp).
    ProtectionPicker *_levels = nullptr;
    ChipsRow *_chips = nullptr;
    QSpinBox *_nameLengthSB = nullptr;
    QSpinBox *_passLengthSB = nullptr;
    void _buildFilesArea();
    void _buildRecipe();
    //! The length a dice draws, in the menu of its right click.
    QSpinBox *_buildLength(QPushButton *dice, const char *name);
    void _pickLevel(protection::Level level);
    void _showDetail(bool shown);
    bool _nameIsTyped() const;
    //! PAR2 files are made: neither at 0 %, nor left out.
    bool _isRepaired() const;
    protection::Options _protection() const;
    //! What the options amount to, said again: level, chips, notes.
    void _refreshRecipe();
    void _refreshLevels();
    void _refreshChips();
    void _refreshRecipeNotes();
    void _refreshPar2General();
    QStringList _protectionNotes() const;
    void _refreshFilesArea();
    void _refreshFilesCount();
    void _drawIcons();

    // Post info file, per post. One discreet checkbox on the tab; everything
    // else lives in a dialog, because a posting tab is about posting.
    QCheckBox   *_postInfoCB;
    QPushButton *_postInfoButton;
    //! Model this post uses, empty when it takes the one from the config.
    QString _postInfoTemplate;
    QString _postInfoOutput;
    //! What the user typed for THIS post, never shared with the next one.
    QMap<QString, MetaValue> _postInfoMeta;

public:
    explicit PostingWidget(NgPost *ngPost, MainWindow *hmi, uint jobNumber);
    ~PostingWidget() override;

    void setIDLE();
    void setPosting();
    void attachResumeJob(PostingJob *job, const QFileInfoList &files, bool hasStarted);
    //! Queue engine: a resume of the History tab, queued for this tab.
    void attachQueuedResume(qint64 postId, const QString &nzbPath, const QFileInfoList &files);
    //! A queued post shown in a tab opened from the queue (lot C7a.6): its
    //! files and its NZB, nothing started again.
    void showQueuedPost(qint64 postId, const QString &nzbPath, const QFileInfoList &files);
    //! Queue engine: the runtime of this tab's post is about to transfer.
    void bindQueueRuntime(PostingJob *job);
    //! Queue engine: this tab's post left the queue without transferring.
    void onQueuedPostRemoved();
    //! Queue engine: the transfer was kept for later; the post waits again.
    void onQueueRuntimeKept();
    //! Queue engine: its post is kept blocked for @p why; empty: no longer.
    void showQueuedBlock(const QString &why);
    qint64 queuedPostId() const { return _queuedPostId; }
    //! Queue engine (lot C7a.7a): opened from the queue while its post waits,
    //! its recipe is loaded to be edited and saved; changes not saved yet are
    //! kept as typed.
    void openForEdit();
    bool isEditingQueuedPost() const { return _queueEditable; }
    //! A queued post's options shown as they are, editable or not (83.3).
    void showQueuedOptions(const PostingJobOptions &job);
    //! What posting this draft would submit, checked as a post is, without
    //! asking anything nor submitting (files dropped on the queue, C7a.7b).
    bool draftOptions(PostingJobOptions *options, QString *error);
    bool hasUnsavedQueueEdits() const { return _queueEditable && _queueEdited; }
    //! Saves the changes to its queued post: true when nothing is left unsaved,
    //! false when refused (the log says why) or not confirmed.
    bool saveQueueEdits();
    //! Drops them: the fields show its post's recipe again.
    void discardQueueEdits();
    //! While a dialog it opened, or one about it, is open: its tab is never
    //! deleted then, and ngPost does not shut down (reviews 81, 82).
    std::shared_ptr<void> dialogScope();
    bool hasOpenDialog() const { return _openDialogs > 0; }
    //! Its tab closes once its last dialog is closed (dialogsEnded()).
    void closeWhenDialogsEnd() { _closeAfterDialogs = true; }
    //! Files may be added or removed: a draft, or a queued post being edited.
    bool takesFiles() const { return acceptsFiles() || (_queueEditable && !_keepRarOnly); }
    //! Its last post went through (lot C7a.6): out of the queue, its tab goes.
    bool postSent() const { return _postSent; }
    bool followsRuntime(const PostingJob *job) const { return job && _postingJob == job; }

    void init();
    //! Takes the packing of the Auto Posting tab (its AUTO_* settings) in place
    //! of the defaults of a new tab. Before any file is added: without a random
    //! archive name, the first file gives its own.
    void applyAutoPacking();
    inline uint jobNumber() const;

    void handleDropEvent(QDropEvent *e);
    void handleKeyEvent(QKeyEvent *keyEvent);
    //! Lists the files, or the paths, of the clipboard.
    void pasteFiles();

    void addPath(const QString &path, int currentNbFiles, int isDir = false);

    inline bool isPosting() const;
    inline bool isPostingFinished() const;
    //! False while a post holds the list, and for good once one ran to its end:
    //! only a post that can start over (stopped, or failed before any
    //! transfer) takes files again. Emptying the tab frees it.
    bool acceptsFiles() const;
    inline MainWindow *hmi() const;

    void udatePostingParams();

    //! True when this post asks for a record sheet.
    bool writesPostInfoFile() const;
    //! Values the record sheet can already show while the post is prepared.
    PostInfoData _postInfoPreview() const;
    //! Applied by the auto-post tab to every post it launches.
    void setPostInfo(bool enabled,
                     const QString &templateOverride,
                     const QString &outputOverride,
                     const QMap<QString, MetaValue> &meta);
    QString postInfoTemplateOverride() const { return _postInfoTemplate; }
    QMap<QString, MetaValue> postInfoMeta() const { return _postInfoMeta; }

    void retranslate();
    //! A narrow window says less.
    void refreshCompact();
    //! The folder its NZB goes to, among others.
    void refreshFilesArea() { _refreshFilesArea(); }
    //! Files are held over the window: where they would land shows it.
    void showDropTarget(bool over);
    uint displayNumber() const { return _jobNumber; }
    void refreshPostingState();
    QColor postingTextColor() const;

    void setNzbPassword(const QString &pass);
    void setPackingAuto(bool enabled, const QStringList &keys);

    //! What a click on Post came to, for Post All's summary (lot C7a.7c).
    struct Submission
    {
        bool admitted = false;
        QString why;          //!< why not, when it was not
        bool stopped = false; //!< not, because every post was stopped meanwhile
    };
    Submission postFiles(bool updateMainParams);
    bool canSubmit() const;
    //! Folder of this post's nzb file, empty while it has none.
    QString nzbFolder() const;
    void setNzbFolder(const QString &folder);
    //! Nothing listed, nothing posted: what a new tab looks like.
    bool isBlank() const;
    //! Its NZB file without its folder and extension: what the post is called.
    QString postName() const;
    //! The .nfo choice of a new post, that of the settings.
    void takeNfoDefault();
    //! The packing a new post starts with, names and passwords drawn for it.
    void takePackingDefaults();
    QFileInfoList previewFiles() const;
    void refreshPar2Default();
    //! Shows the global PAR2 redundancy as \a box's special value, and widens
    //! \a box to fit it. The Auto tab shares it.
    static void showPar2Default(QSpinBox *box, uint percentage);
    //! Loads the configured obfuscated name and password lengths. The Auto tab
    //! shares it.
    static void loadObfuscationLengths(QSpinBox *nameLength,
                                       QSpinBox *passLength,
                                       const NgPost *ngPost);
    //! Keep Archives keeps whatever a post generates, its archives or its PAR2
    //! volumes alone, so it waits for either box. The Auto tab shares it.
    static void showKeepArchivesRule(QCheckBox *keepRar,
                                     const QCheckBox *compress,
                                     const QCheckBox *par2);
    void setPar2PercentageOverride(int percentage);
    bool hasPar2PercentageOverride() const;

    //! Empty the tab and its decorations so the next post starts from scratch.
    void resetForNextPost();


protected:
    void changeEvent(QEvent *event) override;
    void showEvent(QShowEvent *event) override;

signals:
    void submissionEligibilityChanged();
    //! What the post is called, or whether it is still empty, may have changed.
    void nameChanged();
    //! Its last dialog closed while a close of its tab waited for it.
    void dialogsEnded();

public slots: // for PostingJob
    void onFilePosted(const QString &filePath, uint nbArticles, uint nbFailed);
    void onArchiveFileNames(const QStringList &paths);
    void onArticlesNumber(int nbArticles);
    void onPostingJobDone();

    void onPostFiles(); //!< for the post button but also can be used by the AutoPostWidget

private slots: // for the HMI

    void onNzbPassToggled(bool checked);
    void onPostInfoToggled(bool checked);
    void onEditPostInfo();
    void onGenNzbPassword();


    void onSelectFilesClicked();
    void onSelectFolderClicked();
    void onClearFilesClicked();
    void onCompressCB(bool checked);
    void onPar2CB(bool checked);
    void onGenCompressName();
    void onNzbFileClicked();


private:
    bool _confirmNzbOverwrite(const QString &nzbPath);
    void _buildPostInfoRow();
    void retranslatePostInfoTexts();
    void _buildFilesList(QFileInfoList &files, bool &hasFolder);
    bool _fileAlreadyInList(const QString &fileName, int currentNbFiles) const;
    void _retranslateRecipe();
    void _copyToClipboard(QPushButton *button, QLineEdit *edit);
    void _handleFilePosted(const QString &filePath, uint nbArticles, uint nbFailed);
    void _showFilePosted(QListWidgetItem *item,
                         const QString &filePath,
                         uint nbArticles,
                         uint nbFailed);
    void _showFilesPostedBefore(const PostingJob *job);
    void _setArchiveFilesAndHighlight(const QStringList &paths);
    void _activatePosting();
    void _handlePostingJobDone();
    void _attachResumeJob(PostingJob *job, const QFileInfoList &files, bool hasStarted);
    Submission _submitFiles(bool updateMainParams);
    Submission _submitToQueue(const PostingJobOptions &options,
                              const QString &nzbPath,
                              const QFileInfoList &files);
    bool _highlightFirstPendingFile();
    void _clearActivePostingHighlights();
    //! The configured password when there is one, else a draw if \a genPass.
    void _renewArchivePassword(bool genPass);
    //! Back to the packing options the configuration gives a new tab.
    void _restoreConfiguredOptions();
    void _restorePacking();
    void _drawPacking();
};

uint PostingWidget::jobNumber() const { return _jobNumber; }
bool PostingWidget::isPosting() const
{
    return _postingJob != nullptr || _queuedPostId != 0;
}
bool PostingWidget::isPostingFinished() const { return _postingFinished; }

MainWindow *PostingWidget::hmi() const { return _hmi; }

#endif // POSTINGWIDGET_H
