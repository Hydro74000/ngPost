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

#ifndef AUTOPOSTWIDGET_H
#define AUTOPOSTWIDGET_H

#include "hmi/ProtectionPicker.h"
#include "postinfo/PostInfoData.h"

#include <QMap>
#include <QWidget>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QSpinBox;
namespace queue
{
class PostQueue;
}
class QPushButton;
class NgPost;
class MainWindow;
class QFileInfo;
struct PostingJobOptions;


namespace Ui {
class AutoPostWidget;
}

class AutoPostWidget : public QWidget
{
    Q_OBJECT
private:
    Ui::AutoPostWidget *_ui;

    //! Post info file for the whole auto-post run: one choice, applied to
    //! every post it launches.
    QCheckBox   *_postInfoCB = nullptr;
    QPushButton *_postInfoButton = nullptr;
    QString _postInfoTemplate;
    QString _postInfoOutput;
    QMap<QString, MetaValue> _postInfoMeta;

    //! The choices of the detail, in the order they are listed.
    enum ArchiveMode {
        kRandomName,
        kFileName,
        kNoArchive
    };
    enum Par2Mode {
        kGeneralRate,
        kOwnRate,
        kNoPar2
    };
    ProtectionPicker *_levels = nullptr;
    ChipsRow *_chips = nullptr;
    QLabel *_archiveLabel = nullptr;
    QComboBox *_archiveMode = nullptr;
    QSpinBox *_nameLength = nullptr;
    QLabel *_passLabel = nullptr;
    QComboBox *_passMode = nullptr;
    QSpinBox *_passLength = nullptr;
    QLabel *_par2Label = nullptr;
    QComboBox *_par2Mode = nullptr;
    QSpinBox *_par2Rate = nullptr;
    QLabel *_hideLabel = nullptr;
    QCheckBox *_hideSubjects = nullptr;
    QCheckBox *_hideNames = nullptr;
    QCheckBox *_keepArchives = nullptr;
    QLabel *_note = nullptr;

    QLabel *_extensionsLabel = nullptr;
    QLineEdit *_extensions = nullptr;
    QCheckBox *_foldersToo = nullptr;
    QCheckBox *_bundleNfo = nullptr;
    QLabel *_delayLabel = nullptr;
    QSpinBox *_delay = nullptr;
    QCheckBox *_nzbFolders = nullptr;
    QStringList _monitored; //!< the folders, as they are said

    void _buildPage();
    void _buildMonitorCard();
    void _drawAdvanced();
    void _retranslatePage();
    //! What monitoring shows and freezes, and what it gives back.
    void _showMode();
    void _addMonitored(const QString &folder);
    QString _nzbFolderOf(const QFileInfo &file) const;
    void _refreshCount();

    // The rules of the posts to come (AutoPostWidgetRules.cpp).
    void _buildRules();
    void _connectRules();
    void _retranslateRules();
    void _loadRules();
    void _rulesChanged();
    void _refreshRules();
    void _refreshLevels();
    void _showDetail(bool shown);
    void _pickLevel(protection::Level level);
    protection::Options _protection() const;

    MainWindow         *_hmi;
    NgPost             *_ngPost;
    bool                _isMonitoring;
    int                 _currentPostIdx;

public:
    explicit AutoPostWidget(NgPost *ngPost, MainWindow *hmi);
    ~AutoPostWidget() override;

    void init();
    void refreshPar2Default();

    void handleKeyEvent(QKeyEvent *keyEvent);
    void handleDropEvent(QDropEvent *e);
    //! Files dropped here are listed: never while the folders are monitored.
    bool takesDrops() const { return !_isMonitoring; }


    void udatePostingParams();

private:
    //! Each setting goes to NgPost once validated, and never half typed.
    void _connectSettings();
    void _takeChoices();
    void _takeFolder();
    void _takeExtensions();

public:
    //! Its line, for arrival @p arrival: what its admission names (72.1), NgPost
    //! numbering every arrival, with or without a window (74.3).
    void newFileToProcess(const QFileInfo &fileInfo, quint64 arrival = 0);
    //! The line of arrival @p arrival is post @p postId's from now on.
    void tagArrival(quint64 arrival, qint64 postId);
    void updateStartedJob(const QString &path, qint64 postId = 0);
    //! The line of @p path waiting for its post, @p postId from now on.
    void tagRow(const QString &path, qint64 postId);
    //! Its post kept in the queue, blocked for @p why; empty: no longer.
    void updateBlockedJob(const QString &path, const QString &why, qint64 postId = 0);
    void updateFinishedJob(const QString &path,
                           uint nbArticles,
                           uint nbUploaded,
                           uint nbFailed,
                           qint64 postId = 0);

    bool deleteFilesOncePosted() const;
    //! The information sheet of this page, for a post its monitoring makes.
    void fillPostInfo(PostingJobOptions &options) const;

    void retranslate();

    //! Its words given way to the icons in a narrow window, or back.
    void refreshCompact();
    //! What became of each arrival in the queue.
    void followQueue(const queue::PostQueue &queue);

protected:
    void showEvent(QShowEvent *event) override;

public:
    //! Offers the default password only while one is configured.
    void refreshPasswordChoices();

    void refreshPendingColors();

public slots:
    void onMonitorJobStart();

private slots:
    void onPostInfoToggled(bool checked);
    void onEditPostInfo();

private:
    //! Values the record sheet can already show for the whole run.
    PostInfoData _postInfoPreview() const;

    //! Greys what the other rules command, and says what each one waits for.
    void updatePackingDependents();

    void _handleFinishedJob(const QString &path,
                            uint nbArticles,
                            uint nbUploaded,
                            uint nbFailed,
                            qint64 postId);
    int _rowOf(const QString &srcPath, qint64 postId, int from) const;

private slots:
    void onSelectFilesClicked();
    void onGenQuickPosts();
    void onSelectAutoDirClicked();
    void onScanAutoDirClicked();
    void onMonitoringClicked();
    void onDelFilesToggled(bool checked);
    void onAddMonitoringFolder();
};

#endif // AUTOPOSTWIDGET_H
