//========================================================================
//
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

#ifndef STARTUPTABBAR_H
#define STARTUPTABBAR_H

#include <QTabBar>
#include <QTabWidget>

class QToolButton;

//! Tab bar that writes the title of the current tab in bold without moving the
//! others: every tab is measured in bold, which a style sheet cannot do.
//!
//! It also keeps which tab the user picked to be opened at startup (tab context
//! menu, "Open this tab on startup").
//!
//! A Ctrl+click on one of the scroll arrows runs the bar to that end.
//! A double click on the bar where no tab stands emits emptyAreaDoubleClicked().
class StartupTabBar : public QTabBar
{
    Q_OBJECT

public:
    explicit StartupTabBar(QWidget *parent = nullptr);

    //! Index of the tab opened at startup, -1 when no tab is pinned.
    int startupTab() const { return _startupTab; }
    void setStartupTab(int index) { _startupTab = index; }

    //! Scroll the bar to its first tab, or to its last one when \a toEnd;
    //! the current tab stays the same.
    void scrollToEnd(bool toEnd);

signals:
    void emptyAreaDoubleClicked();

protected:
    void changeEvent(QEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void  paintEvent(QPaintEvent *event) override;
    QSize tabSizeHint(int index) const override;
    //! How far a full bar may shrink a tab before scrolling: down to "…#N" for
    //! a title ending with a number, not at all for the others. Qt's own floor
    //! is three letters and an ellipsis, which leaves every quick post tab
    //! looking the same.
    QSize minimumTabSizeHint(int index) const override;

private:
    void _retranslate();

    int _startupTab = -1;
    //! QTabBar's own scroll arrows, found by the names Qt gives them.
    QToolButton *_scrollLeft = nullptr;
    QToolButton *_scrollRight = nullptr;
};

//! The tab widget holding a StartupTabBar. QTabWidget::setTabBar() is
//! protected and wants to be called before the first tab is added, so the bar
//! is installed here in the constructor: MainWindow.ui promotes its
//! postTabWidget to this class.
//!
//! A double click on the empty part of the tab strip, in the bar or beside it,
//! emits emptyStripDoubleClicked(): the browser gesture for a new tab.
class StartupTabWidget : public QTabWidget
{
    Q_OBJECT

public:
    explicit StartupTabWidget(QWidget *parent = nullptr);

    StartupTabBar *startupTabBar() const;

    //! \a button stands after the last tab, and beside the corner widget once
    //! the bar is full, which keeps a place for it.
    void setTrailingButton(QWidget *button);
    //! The tabs, the button and the corner widget: a page led to from elsewhere
    //! has none of them.
    void showStrip(bool shown);

signals:
    void emptyStripDoubleClicked();
    //! A tab came into the bar or left it.
    void tabsChanged();

protected:
    bool event(QEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void tabInserted(int index) override;
    void tabRemoved(int index) override;

private:
    void _placeTrailingButton();

    QWidget *_trailing = nullptr;
    bool _stripShown = true;
};

#endif // STARTUPTABBAR_H
