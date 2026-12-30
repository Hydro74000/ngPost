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

#include "SignedListWidget.h"

#include "hmi/QueueIcons.h"
#include "hmi/QueueTableModel.h"
#include "hmi/UiTheme.h"

#include <QApplication>
#include <QDirIterator>
#include <QFileInfo>
#include <QKeyEvent>
#include <QPainter>
#include <QPointer>
#include <QResizeEvent>
#include <QScrollBar>
#include <QStyledItemDelegate>
#include <QThreadPool>

#include <utility>

namespace
{
constexpr int kFolderRole = Qt::UserRole + 10; //!< true for a folder
constexpr int kBytesRole = Qt::UserRole + 11;  //!< unset until it is known
constexpr int kFilesRole = Qt::UserRole + 12;  //!< in a folder, once measured
constexpr int kNameRole = Qt::UserRole + 13;   //!< of an arrival
constexpr int kStateRole = Qt::UserRole + 14;
constexpr int kToneRole = Qt::UserRole + 15;
constexpr int kPlaceRole = Qt::UserRole + 16;

// The sizes of the design, in its pixels, for a text 13 pixels high.
constexpr qreal kDesignFont = 13.0;
constexpr int kRow = 35;
constexpr int kTitles = 37;
constexpr int kMargin = 8;
constexpr int kIcon = 16;
constexpr int kCross = 14;
constexpr int kCrossColumn = 44;
constexpr int kSizeColumn = 110;
constexpr int kStateColumn = 200;
constexpr int kPlaceColumn = 260;
constexpr int kArrivalRoom = 760; //!< under it, those two shrink

int scaled(const QWidget *widget, int pixels)
{
    return qRound(pixels * QFontInfo(widget->font()).pixelSize() / kDesignFont);
}

QRect crossColumn(const QWidget *list, const QRect &row)
{
    const int width = scaled(list, kCrossColumn);
    return { row.right() - width + 1, row.top(), width, row.height() };
}

QRect sizeColumn(const QWidget *list, const QRect &row)
{
    const int width = scaled(list, kSizeColumn);
    return { crossColumn(list, row).left() - width, row.top(), width, row.height() };
}

QRect placeColumn(const QWidget *list, const QRect &row)
{
    const int width = qMin(scaled(list, kPlaceColumn), row.width() * kPlaceColumn / kArrivalRoom);
    return { row.right() - width + 1, row.top(), width, row.height() };
}

QRect stateColumn(const QWidget *list, const QRect &row)
{
    const int width = qMin(scaled(list, kStateColumn), row.width() * kStateColumn / kArrivalRoom);
    return { placeColumn(list, row).left() - width, row.top(), width, row.height() };
}

class FileRow : public QStyledItemDelegate
{
public:
    explicit FileRow(SignedListWidget *list)
        : QStyledItemDelegate(list)
        , _list(list)
    {
    }

    QSize sizeHint(const QStyleOptionViewItem &, const QModelIndex &) const override
    {
        return { 0, scaled(_list, kRow) };
    }

    void paint(QPainter *painter,
               const QStyleOptionViewItem &option,
               const QModelIndex &index) const override
    {
        QStyleOptionViewItem row = option;
        initStyleOption(&row, index);
        row.text.clear();
        row.icon = {};
        row.features &= ~QStyleOptionViewItem::HasDecoration;
        row.state &= ~QStyle::State_HasFocus;
        _list->style()->drawControl(QStyle::CE_ItemViewItem, &row, painter, _list);

        painter->save();
        const uitheme::Colors &colors = uitheme::colors();
        const int margin = scaled(_list, kMargin);
        const int icon = scaled(_list, kIcon);
        const bool arrivals = _list->showsArrivals();
        const QRect sizes = arrivals ? stateColumn(_list, option.rect)
                                     : sizeColumn(_list, option.rect);
        QRect name = option.rect;
        name.setRight(sizes.left() - margin);
        const QRect sign(name.left() + margin / 2, name.center().y() - icon / 2, icon, icon);
        const bool folder = index.data(kFolderRole).toBool();
        const auto drawn = index.data(Qt::DecorationRole).value<QIcon>();
        const QIcon glyph = !drawn.isNull() ? drawn
            : folder                        ? queueicons::muteIcon(queueicons::Glyph::Folder)
                                            : queueicons::muteIcon(queueicons::Glyph::File);
        glyph.paint(painter, sign);
        name.setLeft(sign.right() + margin);
        const QBrush ink = index.data(Qt::ForegroundRole).value<QBrush>();
        painter->setPen(arrivals || ink.style() == Qt::NoBrush ? colors.text : ink.color());
        painter->setFont(_list->font());
        painter->drawText(name,
                          Qt::AlignVCenter | Qt::AlignLeft | Qt::TextSingleLine,
                          painter->fontMetrics().elidedText(_said(index),
                                                            Qt::ElideMiddle,
                                                            name.width()));
        if (arrivals)
            _paintArrival(painter, option.rect, index);
        const QVariant bytes = arrivals ? QVariant() : index.data(kBytesRole);
        painter->setPen(colors.text);
        if (bytes.isValid())
            painter->drawText(sizes,
                              Qt::AlignVCenter | Qt::AlignRight,
                              QueueTableModel::sizeText(bytes.toLongLong()));
        if (_list->isEditable() && !arrivals) {
            const int cross = scaled(_list, kCross);
            QRect place(0, 0, cross, cross);
            place.moveCenter(crossColumn(_list, option.rect).center());
            queueicons::muteIcon(queueicons::Glyph::Cross).paint(painter, place);
        }
        painter->restore();
    }

private:
    void _paintArrival(QPainter *painter, const QRect &row, const QModelIndex &index) const
    {
        using queueicons::Glyph;
        const uitheme::Colors &colors = uitheme::colors();
        const auto [glyph, ink] = [&]() -> std::pair<Glyph, QColor> {
            switch (static_cast<SignedListWidget::Tone>(index.data(kToneRole).toInt())) {
            case SignedListWidget::Tone::Preparing: return { Glyph::Box, colors.link };
            case SignedListWidget::Tone::Posting: return { Glyph::Play, colors.link };
            case SignedListWidget::Tone::Good: return { Glyph::Check, colors.ok };
            case SignedListWidget::Tone::Warning: return { Glyph::Warn, colors.warn };
            case SignedListWidget::Tone::Bad: return { Glyph::Cross, colors.bad };
            case SignedListWidget::Tone::Waiting: break;
            }
            return { Glyph::Clock, colors.mute };
        }();
        const int margin = scaled(_list, kMargin);
        const int side = scaled(_list, kIcon);
        const auto said = [painter](const QRect &where, const QString &text) {
            painter->drawText(where,
                              Qt::AlignVCenter | Qt::AlignLeft | Qt::TextSingleLine,
                              painter->fontMetrics().elidedText(text,
                                                                Qt::ElideMiddle,
                                                                where.width()));
        };
        const QRect state = stateColumn(_list, row);
        const QString text = index.data(kStateRole).toString();
        if (!text.isEmpty()) {
            queueicons::icon(glyph, ink, side)
                .paint(painter, state.left(), state.center().y() - side / 2, side, side);
            painter->setPen(ink);
            said(state.adjusted(side + margin / 2 + 2, 0, -margin, 0), text);
        }
        painter->setPen(colors.text);
        said(placeColumn(_list, row).adjusted(0, 0, -margin, 0), index.data(kPlaceRole).toString());
    }

    //! A path by its last name: the whole of it is the tip of the row.
    static QString _said(const QModelIndex &index)
    {
        QString arrival = index.data(kNameRole).toString();
        if (!arrival.isEmpty())
            return arrival;
        const QString text = index.data().toString();
        const QString name = text.mid(text.lastIndexOf(QLatin1Char('/')) + 1);
        const QString shown = name.isEmpty() ? text : name;
        const QVariant files = index.data(kFilesRole);
        return files.isValid()
            ? SignedListWidget::tr("%1  (folder, %n file(s))", nullptr, files.toInt()).arg(shown)
            : shown;
    }

    SignedListWidget *_list;
};

//! One folder at a time: the others wait, the window never does.
QThreadPool *measurers()
{
    static QPointer<QThreadPool> pool;
    if (!pool) {
        pool = new QThreadPool(qApp);
        pool->setMaxThreadCount(1);
    }
    return pool.data();
}
} // namespace

//! The names of the columns: they stay while the rows scroll.
class SignedListWidget::Titles : public QWidget
{
public:
    explicit Titles(SignedListWidget *list)
        : QWidget(list)
        , _list(list)
    {
        setAttribute(Qt::WA_TransparentForMouseEvents);
    }
    void set(const QString &name, const QString &size)
    {
        _name = name;
        _size = size;
        update();
    }
    void setPlace(const QString &place) { _place = place; }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        const uitheme::Colors &colors = uitheme::colors();
        painter.setPen(colors.line);
        painter.drawLine(rect().bottomLeft(), rect().bottomRight());
        painter.setPen(colors.mute);
        QFont small = _list->font();
        small.setPixelSize(scaled(_list, 12));
        painter.setFont(small);
        const int margin = scaled(_list, kMargin);
        painter.drawText(rect().adjusted(margin, 0, 0, 0), Qt::AlignVCenter | Qt::AlignLeft, _name);
        const QRect row(0, 0, _list->viewport()->width(), height());
        if (_list->showsArrivals()) {
            painter.drawText(stateColumn(_list, row), Qt::AlignVCenter | Qt::AlignLeft, _size);
            painter.drawText(placeColumn(_list, row), Qt::AlignVCenter | Qt::AlignLeft, _place);
            return;
        }
        painter.drawText(sizeColumn(_list, row), Qt::AlignVCenter | Qt::AlignRight, _size);
    }

private:
    SignedListWidget *_list;
    QString _name;
    QString _size; //!< the state, of arrivals
    QString _place;
};

SignedListWidget::SignedListWidget(QWidget *parent)
    : QListWidget(parent)
    , _titles(new Titles(this))
    , _stopMeasures(std::make_shared<std::atomic<bool>>(false))
{
    setItemDelegate(new FileRow(this));
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setMouseTracking(true);
    setUniformItemSizes(true);
    _fitTitles();
    // Only user moves on the scroll bar or the wheel trigger an action: scrollTo()
    // does not. Keys are caught in keyPressEvent().
    connect(verticalScrollBar(), &QAbstractSlider::actionTriggered, this, [this] {
        _scrolledAway = true;
    });
}

SignedListWidget::~SignedListWidget()
{
    _stopMeasures->store(true);
}

void SignedListWidget::setTitles(const QString &name, const QString &size)
{
    _arrivals = false;
    _titles->set(name, size);
    viewport()->update();
}

void SignedListWidget::setArrivalTitles(const QString &name,
                                        const QString &state,
                                        const QString &place)
{
    _arrivals = true;
    _titles->setPlace(place);
    _titles->set(name, state);
    viewport()->update();
}

void SignedListWidget::setArrival(QListWidgetItem *item,
                                  const QFileInfo &file,
                                  const QString &place)
{
    item->setData(kNameRole, file.fileName());
    item->setData(kFolderRole, file.isDir());
    item->setData(kPlaceRole, place);
    item->setToolTip(QDir::toNativeSeparators(file.absoluteFilePath()));
}

void SignedListWidget::setState(QListWidgetItem *item, const QString &said, Tone tone)
{
    item->setData(kStateRole, said);
    item->setData(kToneRole, static_cast<int>(tone));
}

void SignedListWidget::_fitTitles()
{
    const int height = scaled(this, kTitles);
    setViewportMargins(0, height, 0, 0);
    const QRect inside = contentsRect();
    _titles->setGeometry(inside.left(), inside.top(), inside.width(), height);
}

void SignedListWidget::setEditable(bool editable)
{
    _editable = editable;
    viewport()->update();
}

qint64 SignedListWidget::totalBytes() const
{
    qint64 total = 0;
    for (int i = 0; i < count(); ++i) {
        const QVariant bytes = item(i)->data(kBytesRole);
        if (!bytes.isValid())
            return -1;
        total += bytes.toLongLong();
    }
    return total;
}

bool SignedListWidget::hasFolder() const
{
    for (int i = 0; i < count(); ++i)
        if (item(i)->data(kFolderRole).toBool())
            return true;
    return false;
}

void SignedListWidget::_measure(const QString &folder)
{
    const QPointer<SignedListWidget> self(this);
    measurers()->start([self, folder, stop = _stopMeasures] {
        qint64 bytes = 0;
        int files = 0;
        QDirIterator it(folder,
                        QDir::Files | QDir::Hidden | QDir::System,
                        QDirIterator::Subdirectories);
        while (it.hasNext()) {
            if (stop->load())
                return;
            it.next();
            bytes += it.fileInfo().size();
            ++files;
        }
        QMetaObject::invokeMethod(qApp, [self, folder, bytes, files] {
            if (self)
                self->_takeMeasure(folder, bytes, files);
        }, Qt::QueuedConnection);
    });
}

void SignedListWidget::_takeMeasure(const QString &folder, qint64 bytes, int files)
{
    for (int i = 0; i < count(); ++i) {
        QListWidgetItem *row = item(i);
        if (!row->data(kFolderRole).toBool() || row->text() != folder)
            continue;
        row->setData(kBytesRole, bytes);
        row->setData(kFilesRole, files);
    }
    emit measured();
}

QModelIndex SignedListWidget::_crossAt(const QPoint &pos) const
{
    const QModelIndex index = indexAt(pos);
    return _editable && index.isValid() && crossColumn(this, visualRect(index)).contains(pos)
        ? index
        : QModelIndex();
}

void SignedListWidget::followItem(QListWidgetItem *item)
{
    const QPersistentModelIndex previous = _followed;
    _followed = item ? QPersistentModelIndex(indexFromItem(item)) : QPersistentModelIndex();
    // Nothing to compute for a background tab: showEvent catches up.
    if (!_followed.isValid() || !isVisible())
        return;
    // The user went to look elsewhere: follow again once the row is back in sight.
    if (_scrolledAway && previous.isValid() && !_isShown(previous))
        return;
    _scrolledAway = false;
    scrollTo(_followed, PositionAtCenter);
}

int SignedListWidget::followedRow() const
{
    return _followed.isValid() ? _followed.row() : -1;
}

bool SignedListWidget::_isShown(const QModelIndex &index) const
{
    return viewport()->rect().intersects(visualRect(index));
}


void SignedListWidget::addPath(const QString &path, bool isDir)
{
    auto *row = new QListWidgetItem(path);
    row->setToolTip(QDir::toNativeSeparators(path));
    row->setData(kFolderRole, isDir);
    if (!isDir)
        row->setData(kBytesRole, QFileInfo(path).size());
    addItem(row);
    if (isDir)
        _measure(path);
}

bool SignedListWidget::addPathIfNotInList(const QString &path, int lastIndexToCheck, bool isDir)
{
    for (int i = 0 ; i < lastIndexToCheck ; ++i)
    {
        if (item(i)->text() == path)
            return false;
    }

    addPath(path, isDir);
    return true;
}

void SignedListWidget::removeItemWidget2(QListWidgetItem *item)
{
    takeItem(row(item));
    if (count() == 0)
        emit empty();
}

void SignedListWidget::clear2()
{
    clear();
}

void SignedListWidget::onDeleteSelectedItems()
{
    if (!_editable)
        return;
    for (QListWidgetItem *item : selectedItems())
    {
        removeItemWidget2(item);
        delete item;
    }
}

void SignedListWidget::resizeEvent(QResizeEvent *e)
{
    QListView::resizeEvent(e);
    _fitTitles();
    if (_followed.isValid() && isVisible() && !_scrolledAway)
        scrollTo(_followed, PositionAtCenter);
}

void SignedListWidget::showEvent(QShowEvent *e)
{
    QListWidget::showEvent(e);
    // Back on this tab: the post went on meanwhile, the old position is stale.
    _scrolledAway = false;
    if (_followed.isValid())
        scrollTo(_followed, PositionAtCenter);
}

void SignedListWidget::keyPressEvent(QKeyEvent *e)
{
    if (e->key() == Qt::Key_Delete || e->key() == Qt::Key_Backspace)
    {
        onDeleteSelectedItems();
        e->accept();
        return;
    }
    const int position = verticalScrollBar()->value();
    QListWidget::keyPressEvent(e);
    // Home, Page Down...: no scroll bar action, but the user went to look too.
    if (verticalScrollBar()->value() != position)
        _scrolledAway = true;
}

void SignedListWidget::mousePressEvent(QMouseEvent *e)
{
    // A cross takes its own row off, whatever is selected.
    _pressedCross = e->button() == Qt::LeftButton ? _crossAt(e->position().toPoint())
                                                  : QModelIndex();
    if (_pressedCross.isValid())
        return e->accept();
    QListWidget::mousePressEvent(e);
    if (e->button() == Qt::RightButton)
    {
        emit rightClick();
        e->accept();
    }
}

void SignedListWidget::mouseReleaseEvent(QMouseEvent *e)
{
    const QPersistentModelIndex pressed = std::exchange(_pressedCross, {});
    if (!pressed.isValid())
        return QListWidget::mouseReleaseEvent(e);
    e->accept();
    if (_crossAt(e->position().toPoint()) != pressed)
        return;
    QListWidgetItem *row = itemFromIndex(pressed);
    removeItemWidget2(row);
    delete row;
}

void SignedListWidget::mouseMoveEvent(QMouseEvent *e)
{
    QListWidget::mouseMoveEvent(e);
    viewport()->setCursor(_crossAt(e->position().toPoint()).isValid() ? Qt::PointingHandCursor
                                                                      : Qt::ArrowCursor);
}

void SignedListWidget::changeEvent(QEvent *e)
{
    QListWidget::changeEvent(e);
    // Asked too while the list is still being built, before its titles are.
    if (e->type() == QEvent::FontChange && _stopMeasures) {
        _fitTitles();
        scheduleDelayedItemsLayout();
    }
}

bool SignedListWidget::eventFilter(QObject *obj, QEvent *event)
{
    if (event->type() == QEvent::KeyPress)
    {
        QKeyEvent *keyEvent = static_cast<QKeyEvent *>(event);
        if(keyEvent->key() == Qt::Key_Delete || keyEvent->key() == Qt::Key_Backspace)
            onDeleteSelectedItems();
    }
    return QListWidget::eventFilter(obj, event);       
}
