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

#ifndef SIGNEDLISTWIDGET_H
#define SIGNEDLISTWIDGET_H

#include <QListWidget>

#include <atomic>
#include <memory>

class QFileInfo;

//! The files of a post, one a row: its name, its size, a cross to take it off
//! the list. The text of an item is its path, all the rest is only shown.
class SignedListWidget : public QListWidget
{
    Q_OBJECT

public:
    explicit SignedListWidget(QWidget *parent = nullptr);
    ~SignedListWidget() override;

    //! The names of its columns, above the rows.
    void setTitles(const QString &name, const QString &size);
    //! What came by itself: its state and where its NZB goes, no size nor cross.
    void setArrivalTitles(const QString &name, const QString &state, const QString &place);
    bool showsArrivals() const { return _arrivals; }
    enum class Tone {
        Waiting,
        Preparing,
        Posting,
        Good,
        Warning,
        Bad
    };
    //! @p item is @p file, whose NZB goes to @p place.
    void setArrival(QListWidgetItem *item, const QFileInfo &file, const QString &place);
    void setState(QListWidgetItem *item, const QString &said, Tone tone);
    //! What is listed, files and folders, and how much it weighs: -1 until
    //! every folder was measured.
    qint64 totalBytes() const;
    bool hasFolder() const;

    void addPath(const QString &path, bool isDir = false);
    bool addPathIfNotInList(const QString &path, int lastIndexToCheck, bool isDir = false);

    void removeItemWidget2(QListWidgetItem *item);

    //! Keeps \a item (the file in progress) centred, unless the user scrolled
    //! it out of sight. A hidden list, a background tab, only records it and
    //! catches up when shown. nullptr stops following.
    void followItem(QListWidgetItem *item);
    //! Row of the followed item, -1 when none.
    int followedRow() const;
    //! While false, Delete and Backspace leave the rows alone.
    void setEditable(bool editable);
    bool isEditable() const { return _editable; }

signals:
    void rightClick();
    void empty();
    //! The size of a folder is known.
    void measured();

public slots:
    void clear2();
    void onDeleteSelectedItems();



protected:
    void resizeEvent(QResizeEvent *e) override;
    void showEvent(QShowEvent *e) override;
    void mousePressEvent(QMouseEvent * e) override;
    void mouseReleaseEvent(QMouseEvent *e) override;
    void mouseMoveEvent(QMouseEvent *e) override;
    void changeEvent(QEvent *e) override;
    void keyPressEvent(QKeyEvent *e) override;
    bool eventFilter(QObject *obj, QEvent *event) override;


private:
    bool _isShown(const QModelIndex &index) const;
    void _fitTitles();
    //! Sums a folder up without holding the window, however slow its disk is.
    void _measure(const QString &folder);
    void _takeMeasure(const QString &folder, qint64 bytes, int files);
    //! The row whose cross is at @p pos; invalid when none is.
    QModelIndex _crossAt(const QPoint &pos) const;

    class Titles;
    Titles *_titles;
    QPersistentModelIndex _pressedCross;
    //! Set once nobody waits for the folders being measured.
    std::shared_ptr<std::atomic<bool>> _stopMeasures;
    QPersistentModelIndex _followed;
    //! Set when the user scrolls (bar, wheel, keys), cleared when following resumes.
    bool _scrolledAway = false;
    bool _editable = true;
    bool _arrivals = false;
};



#endif // SIGNEDLISTWIDGET_H
