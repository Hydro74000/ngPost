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

#include "postinfo/PostInfoData.h"

#include <QMap>
#include <QWidget>

class QCheckBox;
class QPushButton;
class NgPost;
class MainWindow;
class QFileInfo;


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

    void _buildPostInfoRow();
    void retranslatePostInfoTexts();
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

    void retranslate();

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

    //! Greys what compression and PAR2 command, and says what each one waits
    //! for. Separate from the toggle handlers so it can be replayed without
    //! replaying their coupling (compress off forces PAR2 on, and back).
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
    void onCompressToggled(bool checked);
    void onGenPar2Toggled(bool checked);
    void onPassChoiceChanged();
};

#endif // AUTOPOSTWIDGET_H
