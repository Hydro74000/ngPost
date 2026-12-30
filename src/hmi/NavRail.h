// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The left rail of the window: one entry for each page, the posts in the queue
// beside theirs, the VPN and the settings at the bottom. Icons alone, with
// their names as tooltips, where the window is narrow. It shows and says what
// was picked; the window decides.
//
//========================================================================

#ifndef HMI_NAVRAIL_H
#define HMI_NAVRAIL_H

#include <QHash>
#include <QWidget>

#include <optional>

class QLabel;
class QPushButton;
class QToolButton;
class QVBoxLayout;

class NavRail : public QWidget
{
    Q_OBJECT

public:
    enum class Entry {
        Queue,
        Post,
        Auto,
        History,
        Vpn,
        Settings
    };

    explicit NavRail(QWidget *parent = nullptr);

    //! The page shown.
    void setCurrent(Entry entry);
    QPushButton *button(Entry entry) const { return _buttons.value(entry).button; }
    //! Its name, and what its tooltip says besides.
    void setTexts(Entry entry, const QString &name, const QString &tip);
    void setShown(Entry entry, bool shown);
    //! The page ngPost opens on when the user picked one: its tooltip says so.
    void setStartup(std::optional<Entry> entry, const QString &said);
    //! How many posts the queue holds, @p blocked of them waiting for the user.
    void setQueue(int total, int blocked);
    void setBlockedTip(const QString &tip);
    //! Icons alone.
    void setCompact(bool compact);
    bool isCompact() const { return _compact; }
    void applyScale(qreal scale);

signals:
    void picked(NavRail::Entry entry);
    void blockedPicked();
    void menuRequested(NavRail::Entry entry, const QPoint &globalPos);

protected:
    void changeEvent(QEvent *event) override;

private:
    struct Item
    {
        QPushButton *button = nullptr;
        QString name;
        QString tip;
    };
    void _add(QVBoxLayout *layout, Entry entry, const char *name);
    void _buildQueueMarks();
    void _refresh();
    void _refreshMarks();

    QHash<Entry, Item> _buttons;
    QToolButton *_blocked = nullptr;
    QLabel *_count = nullptr;
    std::optional<Entry> _startup;
    QString _startupSaid;
    bool _compact = false;
    qreal _scale = 1.0;
};

#endif // HMI_NAVRAIL_H
