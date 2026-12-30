// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "hmi/NavRail.h"

#include "hmi/QueueIcons.h"
#include "hmi/UiTheme.h"

#include <QEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QToolButton>
#include <QVBoxLayout>

#include <utility>

using queueicons::Glyph;

namespace
{
// The sizes of the design, in its pixels.
constexpr int kWidth = 200;
constexpr int kCompactWidth = 56;
constexpr int kIcon = 18;
constexpr int kWarnIcon = 15;
constexpr int kMost = 999; //!< a longer number would not fit

Glyph glyphOf(NavRail::Entry entry)
{
    switch (entry) {
    case NavRail::Entry::Queue: return Glyph::List;
    case NavRail::Entry::Post: return Glyph::Upload;
    case NavRail::Entry::Auto: return Glyph::Eye;
    case NavRail::Entry::History: return Glyph::Clock;
    case NavRail::Entry::Vpn: return Glyph::Shield;
    case NavRail::Entry::Settings: break;
    }
    return Glyph::Gear;
}
} // namespace

NavRail::NavRail(QWidget *parent)
    : QWidget(parent)
{
    setObjectName(QStringLiteral("navRail"));
    setAttribute(Qt::WA_StyledBackground);
    uitheme::setLook(this, "rail");
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(8, 12, 8, 12);
    layout->setSpacing(4);
    _add(layout, Entry::Queue, "navQueue");
    _add(layout, Entry::Post, "navPost");
    _add(layout, Entry::Auto, "navAuto");
    _add(layout, Entry::History, "navHistory");
    layout->addStretch(1);
    _add(layout, Entry::Vpn, "navVpn");
    _add(layout, Entry::Settings, "navSettings");
    _buildQueueMarks();
    applyScale(1.0);
}

void NavRail::_add(QVBoxLayout *layout, Entry entry, const char *name)
{
    auto *button = new QPushButton(this);
    button->setObjectName(QLatin1String(name));
    button->setCheckable(true);
    button->setCursor(Qt::PointingHandCursor);
    button->setIcon(queueicons::navIcon(glyphOf(entry)));
    uitheme::setLook(button, "nav");
    layout->addWidget(button);
    _buttons.insert(entry, { button, {}, {} });
    // The window says which page is shown: a click alone ticks nothing.
    connect(button, &QPushButton::clicked, this, [this, entry, button] {
        button->setChecked(!button->isChecked());
        emit picked(entry);
    });
    button->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(button,
            &QWidget::customContextMenuRequested,
            this,
            [this, entry, button](const QPoint &pos) {
        emit menuRequested(entry, button->mapToGlobal(pos));
    });
}

void NavRail::_buildQueueMarks()
{
    QPushButton *queue = button(Entry::Queue);
    _blocked = new QToolButton(queue);
    _blocked->setObjectName(QStringLiteral("queueBlockedBadge"));
    _blocked->setCursor(Qt::PointingHandCursor);
    uitheme::setLook(_blocked, "mark");
    connect(_blocked, &QToolButton::clicked, this, &NavRail::blockedPicked);
    _count = new QLabel(queue);
    _count->setObjectName(QStringLiteral("queueCountBadge"));
    _count->setAttribute(Qt::WA_TransparentForMouseEvents);
    uitheme::setLook(_count, "badge");
    auto *marks = new QHBoxLayout(queue);
    marks->setContentsMargins(0, 0, 8, 0);
    marks->setSpacing(6);
    marks->addStretch(1);
    marks->addWidget(_blocked, 0, Qt::AlignVCenter);
    marks->addWidget(_count, 0, Qt::AlignVCenter);
    setQueue(0, 0);
}

void NavRail::setCurrent(Entry entry)
{
    for (auto it = _buttons.cbegin(); it != _buttons.cend(); ++it)
        it->button->setChecked(it.key() == entry);
}

void NavRail::setTexts(Entry entry, const QString &name, const QString &tip)
{
    Item &item = _buttons[entry];
    item.name = name;
    item.tip = tip;
    item.button->setAccessibleName(name);
    _refresh();
}

void NavRail::setShown(Entry entry, bool shown)
{
    button(entry)->setVisible(shown);
}

void NavRail::setStartup(std::optional<Entry> entry, const QString &said)
{
    _startup = entry;
    _startupSaid = said;
    _refresh();
}

void NavRail::setQueue(int total, int blocked)
{
    _count->setText(total > kMost ? QStringLiteral("%1+").arg(kMost) : QString::number(total));
    _count->setVisible(total > 0);
    _blocked->setAccessibleDescription(QString::number(blocked));
    _blocked->setVisible(blocked > 0);
}

void NavRail::setBlockedTip(const QString &tip)
{
    _blocked->setToolTip(tip);
    _blocked->setAccessibleName(tip);
}

void NavRail::setCompact(bool compact)
{
    if (_compact == compact)
        return;
    _compact = compact;
    applyScale(_scale);
}

void NavRail::applyScale(qreal scale)
{
    _scale = scale;
    setFixedWidth(qRound((_compact ? kCompactWidth : kWidth) * scale));
    const int icon = qRound(kIcon * scale);
    for (const Item &item : std::as_const(_buttons))
        item.button->setIconSize({ icon, icon });
    _refreshMarks();
    _refresh();
}

void NavRail::_refreshMarks()
{
    // Over a corner of the icon, where there is only the icon.
    const int side = qRound((_compact ? kIcon - 6 : kWarnIcon) * _scale);
    _blocked->setIcon(queueicons::icon(Glyph::Warn, uitheme::colors().warn, side));
    _blocked->setIconSize({ side, side });
    uitheme::setLook(_count, _compact ? "smallbadge" : "badge");
    auto *marks = static_cast<QHBoxLayout *>(button(Entry::Queue)->layout());
    marks->setContentsMargins(0, 0, _compact ? 0 : qRound(8 * _scale), 0);
    marks->setSpacing(_compact ? 0 : qRound(6 * _scale));
    marks->setAlignment(_count, _compact ? Qt::AlignTop : Qt::AlignVCenter);
    marks->setAlignment(_blocked, _compact ? Qt::AlignBottom : Qt::AlignVCenter);
}

void NavRail::_refresh()
{
    for (auto it = _buttons.cbegin(); it != _buttons.cend(); ++it) {
        // The name is close to the icon in Qt: the design has more room.
        it->button->setText(_compact ? QString() : QStringLiteral("  ") + it->name);
        QStringList tip;
        if (_compact)
            tip << it->name;
        if (!it->tip.isEmpty())
            tip << it->tip;
        if (_startup == it.key())
            tip << _startupSaid;
        it->button->setToolTip(tip.join(QLatin1Char('\n')));
    }
}

void NavRail::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::PaletteChange && _blocked)
        _refreshMarks();
}
