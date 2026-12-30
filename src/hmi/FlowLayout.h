// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// What does not fit on a line goes on the next one, as words do: a row of
// options never widens the window. Each line is centred on its height.
//
//========================================================================

#ifndef HMI_FLOWLAYOUT_H
#define HMI_FLOWLAYOUT_H

#include <QLayout>
#include <QWidget>

class FlowLayout : public QLayout
{
public:
    FlowLayout(QWidget *parent, int across, int between)
        : QLayout(parent)
        , _across(across)
        , _between(between)
    {
        setContentsMargins(0, 0, 0, 0);
    }
    ~FlowLayout() override
    {
        while (QLayoutItem *item = takeAt(0))
            delete item;
    }

    void addItem(QLayoutItem *item) override { _items << item; }
    int count() const override { return static_cast<int>(_items.size()); }
    QLayoutItem *itemAt(int index) const override { return _items.value(index); }
    QLayoutItem *takeAt(int index) override
    {
        return index >= 0 && index < _items.size() ? _items.takeAt(index) : nullptr;
    }
    Qt::Orientations expandingDirections() const override { return {}; }
    bool hasHeightForWidth() const override { return true; }
    int heightForWidth(int width) const override { return _place({ 0, 0, width, 0 }, false); }
    void setGeometry(const QRect &rect) override
    {
        QLayout::setGeometry(rect);
        _place(rect, true);
    }
    QSize sizeHint() const override
    {
        QSize size;
        for (const QLayoutItem *item : _items)
            if (!item->isEmpty())
                size = { size.width() + item->sizeHint().width() + (size.width() ? _across : 0),
                         qMax(size.height(), item->sizeHint().height()) };
        return size;
    }
    QSize minimumSize() const override
    {
        QSize size;
        for (const QLayoutItem *item : _items)
            if (!item->isEmpty())
                size = size.expandedTo(item->minimumSize());
        return size;
    }

private:
    //! Its height once placed in @p rect.
    int _place(const QRect &rect, bool forGood) const
    {
        QList<QLayoutItem *> line;
        int x = 0;
        int y = rect.y();
        int height = 0;
        const auto endLine = [&] {
            int left = rect.x();
            for (QLayoutItem *item : std::as_const(line)) {
                const QSize size = item->sizeHint().boundedTo({ rect.width(), height });
                if (forGood)
                    item->setGeometry({ QPoint(left, y + (height - size.height()) / 2), size });
                left += size.width() + _across;
            }
            line.clear();
        };
        for (QLayoutItem *item : _items) {
            if (item->isEmpty())
                continue;
            const QSize size = item->sizeHint();
            if (!line.isEmpty() && x + size.width() > rect.width()) {
                endLine();
                y += height + _between;
                x = height = 0;
            }
            line << item;
            x += size.width() + _across;
            height = qMax(height, size.height());
        }
        endLine();
        return y + height - rect.y();
    }

    QList<QLayoutItem *> _items;
    int _across;
    int _between;
};

#endif // HMI_FLOWLAYOUT_H
