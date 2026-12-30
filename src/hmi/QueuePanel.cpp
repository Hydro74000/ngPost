// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "QueuePanel.h"

#include "ForeignQueuesView.h"
#include "QueueIcons.h"
#include "QueueItemDelegate.h"
#include "QueueTableModel.h"
#include "UiTheme.h"

#include <QAction>
#include <QTimer>
#include <QApplication>
#include <QButtonGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QCoreApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QDragMoveEvent>
#include <QFileInfo>
#include <QFontInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QPushButton>
#include <QScopeGuard>
#include <QScopedValueRollback>
#include <QSettings>
#include <QShortcut>
#include <QTableView>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <utility>

using namespace queue;
using queueicons::Glyph;

namespace
{

//! Auto posts waiting in a row from which they fold into one row (plan §4.3).
constexpr int kFoldFrom = 10;

const char *kConfirmPostNowKey = "Queue/confirmPostNow";

QString commandError(const QueueCommandResult &result)
{
    static const QHash<QString, const char *> texts{
        { QStringLiteral("stale_view"),
          QT_TRANSLATE_NOOP("QueuePanel",
                            "The queue changed meanwhile: check the new order and try again.") },
        { QStringLiteral("unknown_post"),
          QT_TRANSLATE_NOOP("QueuePanel",
                            "One of these posts left the queue meanwhile: nothing was changed.") },
        { QStringLiteral("store_failed"),
          QT_TRANSLATE_NOOP("QueuePanel", "The change could not be saved; nothing was changed.") },
        { QStringLiteral("before_active"),
          QT_TRANSLATE_NOOP("QueuePanel",
                            "Nothing goes before the post being sent: use Post now.") },
        { QStringLiteral("intent_pending"),
          QT_TRANSLATE_NOOP("QueuePanel",
                            "That place is kept for the post waiting to be posted now.") },
        { QStringLiteral("intent_exists"),
          QT_TRANSLATE_NOOP("QueuePanel", "Another post is already waiting to be posted now.") },
        { QStringLiteral("intent_switching"),
          QT_TRANSLATE_NOOP("QueuePanel", "The switch to the post to post now is in progress.") },
        { QStringLiteral("manifest_engaged"),
          QT_TRANSLATE_NOOP(
              "QueuePanel",
              "Part of this post is already on Usenet: only Keep Archives can change.") },
        { QStringLiteral("still_blocked"),
          QT_TRANSLATE_NOOP("QueuePanel", "The problem is still there.") },
    };
    const char *text = texts.value(result.errorCode, nullptr);
    return text ? QCoreApplication::translate("QueuePanel", text)
                : QCoreApplication::translate("QueuePanel", "Refused (%1).").arg(result.errorCode);
}

//! A question naming posts shows their names as they are: Qt would take a
//! tag in one for rich text (review 166.4). Once its texts are set.
void showPlainText(QMessageBox &box)
{
    box.setTextFormat(Qt::PlainText);
    for (QLabel *label : box.findChildren<QLabel *>())
        label->setTextFormat(Qt::PlainText);
}

//! Why a command is refused, from the code of the first post that refuses it
//! (sequence 100.6): what its tooltip says.
QString refusalText(const QString &code)
{
    static const QHash<QString, const char *> texts{
        { QStringLiteral("held"), QT_TRANSLATE_NOOP("QueuePanel", "Held: release it first") },
        { QStringLiteral("blocked"), QT_TRANSLATE_NOOP("QueuePanel", "Blocked: resolve it first") },
        { QStringLiteral("preparing"), QT_TRANSLATE_NOOP("QueuePanel", "Being prepared") },
        { QStringLiteral("active"), QT_TRANSLATE_NOOP("QueuePanel", "Already being sent") },
        { QStringLiteral("finalizing"), QT_TRANSLATE_NOOP("QueuePanel", "Being finalized") },
        { QStringLiteral("deferred"),
          QT_TRANSLATE_NOOP("QueuePanel", "Not restored: restore its lot first") },
        { QStringLiteral("foreign"), QT_TRANSLATE_NOOP("QueuePanel", "Another instance's post") },
        { QStringLiteral("busy"), QT_TRANSLATE_NOOP("QueuePanel", "Being stopped or recovered") },
        { QStringLiteral("intent_switching"),
          QT_TRANSLATE_NOOP("QueuePanel", "The switch to the post to post now is in progress") },
        { QStringLiteral("intent_exists"),
          QT_TRANSLATE_NOOP("QueuePanel",
                            "Another post waits to be posted now: cancel its “Post now” first") },
        { QStringLiteral("not_blocked"), QT_TRANSLATE_NOOP("QueuePanel", "Nothing to resolve") },
        { QStringLiteral("not_finalizing"),
          QT_TRANSLATE_NOOP("QueuePanel", "Not being finalized") },
        { QStringLiteral("already_held"), QT_TRANSLATE_NOOP("QueuePanel", "Already held") },
        { QStringLiteral("not_held"), QT_TRANSLATE_NOOP("QueuePanel", "Not held") },
    };
    if (code == QLatin1String(queue::kOptionsUnreadable))
        return QueueTableModel::blockText({ code, {} });
    const char *text = texts.value(code, nullptr);
    return text ? QCoreApplication::translate("QueuePanel", text)
                : QCoreApplication::translate("QueuePanel", "Not possible now (%1)").arg(code);
}

QLabel *looksAs(const char *look, QWidget *parent)
{
    auto *label = new QLabel(parent);
    uitheme::setLook(label, look);
    return label;
}

QPushButton *chip(const char *name, const char *look, QWidget *parent)
{
    auto *button = new QPushButton(parent);
    button->setObjectName(QLatin1String(name));
    button->setCheckable(true);
    uitheme::setLook(button, look);
    return button;
}

//! Never selects a row the filter hides: Ctrl+A and Shift ranges take the
//! rows shown only, so a range keeps growing and shrinking as Qt recomputes
//! it, whatever rows the filter hides or shows meanwhile (reviews 107–109).
class ShownRowsSelectionModel : public QItemSelectionModel
{
public:
    ShownRowsSelectionModel(QAbstractItemModel *model,
                            std::function<bool(int)> hidden,
                            QObject *parent)
        : QItemSelectionModel(model, parent)
        , _hidden(std::move(hidden))
    {
    }
    using QItemSelectionModel::select;
    void select(const QItemSelection &selection, SelectionFlags command) override
    {
        if (!(command & (Select | Toggle)))
            return QItemSelectionModel::select(selection, command);
        if (requested)
            requested(selection);
        QItemSelection shown;
        for (const QItemSelectionRange &range : selection) {
            int first = -1;
            for (int row = range.top(); row <= range.bottom() + 1; ++row) {
                const bool keep = row <= range.bottom() && !_hidden(row);
                if (keep && first < 0)
                    first = row;
                if (!keep && first >= 0) {
                    shown.select(model()->index(first, range.left(), range.parent()),
                                 model()->index(row - 1, range.right(), range.parent()));
                    first = -1;
                }
            }
        }
        QItemSelectionModel::select(shown, command);
    }
    //! The rows a Select or Toggle asks for, before the hidden ones are left
    //! out: a key brings back only the dropped posts it asks for (125.1).
    std::function<void(const QItemSelection &)> requested;

private:
    std::function<bool(int)> _hidden;
};

//! A key held down while a menu opens chooses nothing in it: its repeats are
//! ignored, and no command's shortcut fires on them, their shortcut override
//! being taken (reviews 141.1, 142.1).
class RepeatsIgnored : public QObject
{
public:
    using QObject::QObject;
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        const bool key = event->type() == QEvent::KeyPress
            || event->type() == QEvent::ShortcutOverride;
        if (key && static_cast<QKeyEvent *>(event)->isAutoRepeat()) {
            event->accept();
            return true;
        }
        return QObject::eventFilter(watched, event);
    }
};

//! Tells of each mouse press the application gives a widget, wherever it is.
class PressWatcher : public QObject
{
public:
    explicit PressWatcher(std::function<void(QObject *)> pressed)
        : _pressed(std::move(pressed))
    {
    }
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if ((event->type() == QEvent::MouseButtonPress
             || event->type() == QEvent::MouseButtonDblClick)
            && watched->isWidgetType())
            _pressed(watched);
        return QObject::eventFilter(watched, event);
    }

private:
    std::function<void(QObject *)> _pressed;
};

//! The queue's table. Rows may come and go, or be hidden, while a key or
//! the mouse extends a selection; the range always runs from the post it
//! started on, wherever it is now, to the post under the pointer or the
//! current one (reviews 112–118).
class QueueTableView : public QTableView
{
public:
    using QTableView::QTableView;

    //! A hidden row has no place on screen: Qt would take the top left corner
    //! for it, and a range anchored there would start at the top of the
    //! table (112.1). While the selection moves, and only then, it stands for
    //! its nearest shown neighbour toward the current row; elsewhere
    //! (repaints, accessibility) it keeps its empty place (113).
    QRect visualRect(const QModelIndex &index) const override
    {
        if (!_movingSelection || !index.isValid() || !isRowHidden(index.row()))
            return QTableView::visualRect(index);
        const int shown = shownNear(index.row(), currentIndex().row());
        return shown < 0 ? QTableView::visualRect(index)
                         : QTableView::visualRect(model()->index(shown, index.column()));
    }
    //! The mouse is selecting by dragging: what it selects is left as it is
    //! until its release (review 119.3).
    bool dragSelecting() const { return state() == DragSelectingState; }
    //! A key is being handled: it may select posts dropped earlier.
    bool keySelecting() const { return _keySelecting; }
    std::function<void()> released;     //!< after each left-button release
    std::function<void()> freshGesture; //!< a new left press: the user selects anew
    std::function<bool(int)> foldHead;  //!< the row sums up a folded run (lot C7b.5)
    std::function<void(int)> unfoldRow; //!< shows the run that row sums up
    std::function<bool(const QKeyEvent *)> commandKey; //!< a panel command's shortcut
    std::function<bool()> linkPressed; //!< the left button went down on a row's link
    //! The context menu being asked for comes from the keyboard (the menu key,
    //! Shift+F10), not from the mouse.
    bool menuByKeyboard() const { return _menuByKeyboard; }

protected:
    bool onSummary() const
    {
        const QModelIndex at = currentIndex();
        return at.isValid() && foldHead && foldHead(at.row());
    }
    //! On a folded run's row, Right or + shows its posts: keys no command
    //! uses, whose repeats then only move the cursor (review 145). A key
    //! pressed for it only, never a repeat of one held while the row became a
    //! summary (146.3); + with Shift too, as some layouts type it (146.2).
    bool unfolds(const QKeyEvent *event) const
    {
        const bool plus = event->key() == Qt::Key_Plus;
        const Qt::KeyboardModifiers allowed = plus ? Qt::KeypadModifier | Qt::ShiftModifier
                                                   : Qt::KeypadModifier;
        return (plus || event->key() == Qt::Key_Right) && !event->isAutoRepeat() && onSummary()
            && unfoldRow && !(event->modifiers() & ~allowed);
    }
    //! On a summary row, Enter, Space and every panel command's shortcut do
    //! nothing, whatever the modifiers: they would act on a selection the row
    //! is not (139.2, 146.1). Held down, they still do nothing, the row
    //! staying current.
    bool inertOnSummary(const QKeyEvent *event) const
    {
        const bool activation = event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter
            || event->key() == Qt::Key_Space;
        return onSummary() && (activation || (commandKey && commandKey(event)));
    }
    bool event(QEvent *event) override
    {
        // The keyboard's menu comes here, the mouse's through the viewport.
        if (event->type() == QEvent::ContextMenu) {
            const QScopedValueRollback<bool> keyboard(
                _menuByKeyboard,
                static_cast<QContextMenuEvent *>(event)->reason() == QContextMenuEvent::Keyboard);
            return QTableView::event(event);
        }
        // Taken before the commands' shortcuts.
        if (event->type() == QEvent::ShortcutOverride) {
            const auto *key = static_cast<QKeyEvent *>(event);
            if (unfolds(key) || inertOnSummary(key)) {
                event->accept();
                return true;
            }
        }
        return QTableView::event(event);
    }
    void keyPressEvent(QKeyEvent *event) override
    {
        if (inertOnSummary(event)) {
            event->accept();
            return;
        }
        if (unfolds(event)) {
            unfoldRow(currentIndex().row());
            event->accept();
            return;
        }
        // A key brings back, of the posts dropped earlier, only those whose
        // rows it asks to select (Ctrl+A all, Tab or Space its row, a Shift
        // range its rows); one that asks nothing (a modifier alone, an arrow at
        // the end, Ctrl+arrow) keeps them out (123.1, 123.3, 124, 125.1).
        const QModelIndex before = currentIndex();
        {
            const QScopedValueRollback<bool> moving(_movingSelection, true);
            const QScopedValueRollback<bool> keyed(_keySelecting, true);
            QTableView::keyPressEvent(event);
        }
        const bool moved = currentIndex() != before;
        // Qt's anchor, mirrored by post: a move without Shift sets it to the
        // new row; a Shift move keeps it, or, gone from the queue, takes the
        // row it starts from, as Qt does (120.2, 123.2).
        if (moved && currentIndex().isValid()) {
            if (!(event->modifiers() & Qt::ShiftModifier))
                _anchorPost = postAt(currentIndex());
            else if (!anchorInQueue() && before.isValid())
                _anchorPost = postAt(before);
        }
    }
    //! A left press, double click or release on a row's "Cancel" link is
    //! its delegate's alone: Qt would select, drag or open (reviews 165.1,
    //! 166.1, 166.2). True when it was.
    bool toLink(QMouseEvent *event)
    {
        auto *delegate = qobject_cast<QueueItemDelegate *>(itemDelegate());
        const QPoint at = event->position().toPoint();
        const QModelIndex index = indexAt(at);
        if (!delegate || event->button() != Qt::LeftButton || !index.isValid())
            return false;
        QStyleOptionViewItem option;
        initViewItemOption(&option);
        option.rect = visualRect(index);
        if (!delegate->linkRect(option, index).contains(at))
            return false;
        static_cast<QAbstractItemDelegate *>(delegate)->editorEvent(event, model(), option, index);
        event->accept();
        return true;
    }
    bool linkGesture() const { return _linkEcho || (linkPressed && linkPressed()); }
    //! Qt tells a double click, from the press before it alone, and delivers
    //! its second press as that double click, never as a press (reviews
    //! 169.1, 169.2). Begun on a link, it is that link's, whatever it lands
    //! on: its row may no longer draw it, or draw a new one. Never a second
    //! "Cancel", a selection, a drag or an "Open" (167.1, 168.1).
    bool echoOfLink(QMouseEvent *event)
    {
        if (event->button() != Qt::LeftButton || !_linkPressedLast)
            return false;
        _linkEcho = true;
        event->accept();
        return true;
    }
    void mouseDoubleClickEvent(QMouseEvent *event) override
    {
        if (!echoOfLink(event) && !toLink(event))
            QTableView::mouseDoubleClickEvent(event);
    }
    void mousePressEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton)
            _linkEcho = false;
        setLinkPressedLast(toLink(event));
        if (_linkPressedLast)
            return; // no selection, no drag, no current row: the link only
        // The post a drag of the mouse selects from. A plain or Ctrl press:
        // the post pressed, or nothing (an empty place, 119.5). A Shift
        // press: the row the keyboard was on, where Qt anchors it (119.2).
        if (event->button() == Qt::LeftButton && freshGesture)
            freshGesture();
        if (!(event->modifiers() & Qt::ShiftModifier)) {
            _pressedPost = postAt(indexAt(event->position().toPoint()));
            _anchorPost = _pressedPost; // Qt's anchor too
        } else {
            // Its anchor gone from the queue, Qt moved it to the current row
            // (121.2).
            if (!anchorInQueue())
                _anchorPost = postAt(currentIndex()); // kept, as Qt keeps it (122.2)
            _pressedPost = _anchorPost;
        }
        const QScopedValueRollback<bool> moving(_movingSelection, true);
        QTableView::mousePressEvent(event);
    }
    void mouseMoveEvent(QMouseEvent *event) override
    {
        // Pressed on a row's link, the gesture is the link's: Qt, from the
        // press it last saw, would drag the selected rows or select (165.1).
        if ((event->buttons() & Qt::LeftButton) && linkGesture()) {
            event->accept();
            return;
        }
        const QScopedValueRollback<bool> moving(_movingSelection, true);
        const QScopedValueRollback<bool> dragging(_mouseMoving, true);
        QTableView::mouseMoveEvent(event);
    }
    void mouseReleaseEvent(QMouseEvent *event) override
    {
        // A right click on no row keeps the selection, as where its menu
        // opens on the press: Qt would clear it on the release, which comes
        // before the menu on Windows (review 161.3).
        if (event->button() == Qt::RightButton && !indexAt(event->position().toPoint()).isValid()) {
            setState(NoState);
            event->accept();
            return;
        }
        // The end of a gesture begun on a link: on it, the link cancels;
        // elsewhere, nothing. Qt never applies a selection it put off (166.2).
        if (event->button() == Qt::LeftButton && linkGesture()) {
            if (!std::exchange(_linkEcho, false))
                toLink(event);
            event->accept();
        } else {
            QTableView::mouseReleaseEvent(event);
        }
        if (event->button() == Qt::LeftButton && released)
            released(); // forgets a press on a link
    }
    // Minimized, or the focus gone: a release may never come, and Qt's auto
    // scroll would keep extending the selection (119.4).
    void hideEvent(QHideEvent *event) override
    {
        stopDragSelecting();
        QTableView::hideEvent(event);
    }
    void focusOutEvent(QFocusEvent *event) override
    {
        stopDragSelecting();
        QTableView::focusOutEvent(event);
    }
    //! Qt selects from the point the mouse was pressed: a row that slid there
    //! since would join the range. It starts from the pressed post itself,
    //! wherever it is now, or its nearest shown neighbour toward the pointer
    //! if hidden; nothing pressed or gone: the post under the pointer alone
    //! (114.1, 115.2, 118, 119.1, 119.5).
    void setSelection(const QRect &rect, QItemSelectionModel::SelectionFlags command) override
    {
        if (!_mouseMoving)
            return QTableView::setSelection(rect, command);
        int row = _pressedPost ? queueModel()->rowOf(_pressedPost) : -1;
        if (row >= 0 && isRowHidden(row))
            row = shownNear(row, rowAt(rect.bottom()) < 0 ? row + 1 : rowAt(rect.bottom()));
        const QPoint from = row < 0
            ? rect.bottomRight()
            : QPoint(rect.left(), QTableView::visualRect(model()->index(row, 0)).center().y());
        QTableView::setSelection(QRect(from, rect.bottomRight()), command);
    }
    //! Posts dragged within the table: where dropping them puts them, or why
    //! not, by the pointer. A drag never changes the layout: the message line
    //! above the table is left alone until it drops (review 184: a reason
    //! said there moved the table under the pointer, onto another reason, and
    //! back). What the last move said goes first: one Qt weighs without the
    //! queue (files, the dragged rows themselves) says nothing (180.3). Qt
    //! asks the model whether they may drop at the row its drop would take,
    //! which asks the rule their move goes by (lot C7b.6c): allowed, where
    //! they go; refused, why, Qt ignoring the move. Weighed again with the
    //! pointer still, a place the platform was last told is refused is not
    //! offered: released there, the platform drops nothing (180.2, 181). Off
    //! the rows, the table having moved or shrunk under a still pointer,
    //! nothing is offered (183).
    void dragMoveEvent(QDragMoveEvent *event) override
    {
        if (!_reweighing)
            _move = lastMove(*event);
        if (forgetMove)
            forgetMove();
        if (offRows(*event))
            event->ignore();
        else
            QTableView::dragMoveEvent(event);
        if (!_reweighing)
            _move.accepted = event->isAccepted();
        _offered = event->isAccepted() && _move.accepted;
        _hintRow = -1;
        _hint = dropHint ? dropHint(&_hintRow, _offered) : QString();
        _hintRefuses = !_offered;
        if (_hint.isEmpty())
            _hintRow = -1;
        viewport()->update();
    }
    void dragLeaveEvent(QDragLeaveEvent *event) override
    {
        endHint();
        QTableView::dragLeaveEvent(event);
    }
    //! Dropped: the model moves them, where the drag said. Never through
    //! QTableView's own drop (Qt 6.8 and later): for rows dragged within it,
    //! it moves them itself, or takes some already in place for a move done
    //! and accepts, the model never asked (review 180.1). Where the drag last
    //! offered no place, nothing drops, whatever the platform last heard: a
    //! move weighed again since may have found none, Qt's own check onto the
    //! dragged rows differing between a move and a drop (181.1), nor off the
    //! rows (183.2), nor anywhere but at the place it said: Qt weighs the
    //! drop where the pointer now is, and the table may have moved with an
    //! ancestor, no event telling it (185.3). Refused, its reason goes to
    //! the message line, the drag
    //! over (184): a platform delivers the drop where it was last told a
    //! place is offered (the place or the queue changed since); released
    //! where it was told none is, it ends the drag with a leave, the reason
    //! said by the pointer until then. A place shown and not taken, whatever
    //! refused it (off the rows, Qt's own check, the queue), says why
    //! (185.3 to 187).
    void dropEvent(QDropEvent *event) override
    {
        const bool offered = _offered && !offRows(*event);
        const int said = _offered ? _hintRow : -1;
        clearHint();
        if (offered) {
            if (dropping)
                dropping(said);                  // its place weighed anew, held to it
            QAbstractItemView::dropEvent(event); // NOLINT(bugprone-parent-virtual-call)
        } else {
            event->ignore();
            stopAutoScroll();
            setState(NoState);
        }
        if (!event->isAccepted() && dropRefused)
            dropRefused(said);
        if (forgetMove)
            forgetMove();
    }
    //! Qt's auto scroll moves the rows under a still pointer, and sends no
    //! move (180.2).
    void scrollContentsBy(int dx, int dy) override
    {
        QTableView::scrollContentsBy(dx, dy);
        reweighDrag();
    }
    //! The table itself moved under a still pointer: a message above it on
    //! more lines or fewer, a bar shown or hidden (review 182), or shrunk
    //! from below past it (183.2).
    void moveEvent(QMoveEvent *event) override
    {
        QTableView::moveEvent(event);
        reweighDrag();
    }
    void resizeEvent(QResizeEvent *event) override
    {
        QTableView::resizeEvent(event);
        reweighDrag();
    }
    //! Between two rows, across the whole table, where they go; refused, no
    //! line, and why, on several lines in a narrow table (review 184).
    void paintEvent(QPaintEvent *event) override
    {
        QTableView::paintEvent(event);
        if (_hintRow < 0 || _hint.isEmpty())
            return;
        const int rows = model()->rowCount();
        const int y = _hintRow < rows ? rowViewportPosition(_hintRow)
            : rows > 0                ? rowViewportPosition(rows - 1) + rowHeight(rows - 1)
                                      : 0;
        QPainter p(viewport());
        p.setRenderHint(QPainter::Antialiasing);
        const QColor line = palette().color(_hintRefuses ? QPalette::Mid : QPalette::Highlight);
        if (!_hintRefuses)
            p.fillRect(QRect(0, y - 1, viewport()->width(), 2), line);
        const int room = std::max(1, viewport()->width() - 28);
        const QRect text = QFontMetrics(font()).boundingRect(QRect(0, 0, room, 1 << 16),
                                                             Qt::TextWordWrap,
                                                             _hint);
        const QSize size(text.width() + 12, text.height() + 4);
        QRect box(QPoint(viewport()->width() - size.width() - 8, y - size.height() / 2), size);
        box.moveTop(std::clamp(box.top(), 0, std::max(0, viewport()->height() - box.height())));
        p.setPen(line);
        p.setBrush(palette().color(QPalette::Base));
        p.drawRoundedRect(QRectF(box).adjusted(0.5, 0.5, -0.5, -0.5), 4, 4);
        p.setPen(palette().color(QPalette::Text));
        p.drawText(box.adjusted(6, 2, -6, -2), Qt::AlignCenter | Qt::TextWordWrap, _hint);
    }

public:
    //! After a move of a drag the table takes, the row it drops at and what
    //! to say there: where they go if @p offered, else why not (or nothing).
    std::function<QString(int *row, bool offered)> dropHint;
    //! Before each move is weighed, and once the drag leaves or drops: what
    //! the last move found goes.
    std::function<void()> forgetMove;
    //! Dropped where it offered a place: the row it said they drop at, the
    //! one the drop must take.
    std::function<void(int row)> dropping;
    //! Dropped, Qt taking none in (a drop of rows never is, the queue
    //! reordering itself): why it was refused, if it was; @p said, the row
    //! the drag showed a place at, or -1.
    std::function<void(int said)> dropRefused;
    //! What the drag under way says (tests).
    QString hint() const { return _hint; }
    //! The rows under a still pointer changed (scrolled, the queue
    //! refreshed, another list shown, the table moved): the drag under way
    //! is weighed again where the pointer is (180.2, 182), whatever state Qt
    //! left the table in (a reset ends its own, 181.2).
    void reweighDrag()
    {
        if (!_move.mime)
            return;
        QDragMoveEvent again(viewport()->mapFromGlobal(_move.pointer),
                             _move.actions,
                             _move.mime,
                             _move.buttons,
                             _move.keys);
        again.setDropAction(_move.action);
        const QScopedValueRollback<bool> reweighing(_reweighing, true);
        // Qt would start its auto scroll anew, at its slowest pace.
        const bool scrolls = hasAutoScroll();
        setAutoScroll(false);
        dragMoveEvent(&again);
        setAutoScroll(scrolls);
    }

private:
    //! Rows of this table dragged off its rows: files go to the end of the
    //! queue wherever they drop (review 183).
    bool offRows(const QDropEvent &event) const
    {
        return !viewport()->rect().contains(event.position().toPoint())
            && !QueueTableModel::draggedIds(event.mimeData()).isEmpty();
    }
    //! The drag gone: nothing more to say, nor to weigh again.
    void clearHint()
    {
        _move = {};
        _offered = false;
        _hint.clear();
        _hintRow = -1;
        viewport()->update();
    }
    void endHint()
    {
        clearHint();
        if (forgetMove)
            forgetMove();
    }
    //! The drag's last move as the platform sent it, and its answer.
    struct LastMove
    {
        QPointer<const QMimeData> mime;
        QPoint pointer; //!< global: the table may move under it
        Qt::DropActions actions;
        Qt::DropAction action = Qt::IgnoreAction;
        Qt::MouseButtons buttons;
        Qt::KeyboardModifiers keys;
        bool accepted = false;
    };
    LastMove lastMove(const QDragMoveEvent &event) const
    {
        LastMove move;
        move.mime = event.mimeData();
        move.pointer = viewport()->mapToGlobal(event.position().toPoint());
        move.actions = event.possibleActions();
        move.action = event.dropAction();
        move.buttons = event.buttons();
        move.keys = event.modifiers();
        return move;
    }
    LastMove _move;
    bool _offered = false;     //!< the last move, as weighed last, offers a place
    bool _hintRefuses = false; //!< what it says is why not
    bool _reweighing = false;
    QString _hint;
    int _hintRow = -1;
    QueueTableModel *queueModel() const { return static_cast<QueueTableModel *>(model()); }
    bool anchorInQueue() const { return _anchorPost && queueModel()->rowOf(_anchorPost) >= 0; }
    qint64 postAt(const QModelIndex &index) const
    {
        return index.isValid() ? queueModel()->postIdAt(index.row()) : 0;
    }
    //! The shown row nearest to @p row, looking toward @p toward first.
    int shownNear(int row, int toward) const
    {
        const int first = toward >= row ? 1 : -1;
        for (int step : { first, -first })
            for (int r = row + step; r >= 0 && r < model()->rowCount(); r += step)
                if (!isRowHidden(r))
                    return r;
        return -1;
    }
    //! A press on a link is the last one while no other comes, on the table
    //! or anywhere else in the application: one taking no focus too, never
    //! the keyboard moving the focus (review 170.1).
    void setLinkPressedLast(bool pressed)
    {
        if (std::exchange(_linkPressedLast, pressed) == pressed)
            return;
        if (pressed)
            qApp->installEventFilter(&_pressWatcher);
        else
            qApp->removeEventFilter(&_pressWatcher);
    }
    void stopDragSelecting()
    {
        stopAutoScroll();
        if (state() != DragSelectingState)
            return;
        setState(NoState);
        if (released)
            released(); // what it left waiting, now (120.3)
    }
    bool _movingSelection = false;
    bool _mouseMoving = false;
    qint64 _pressedPost = 0;
    qint64 _anchorPost = 0; //!< the post Qt anchors a Shift range on
    bool _keySelecting = false;
    bool _menuByKeyboard = false;
    bool _linkPressedLast = false; //!< the last press was a link's: so is its double click
    PressWatcher _pressWatcher{ [this](QObject *on) {
        if (on != viewport()) // the table's own presses come to mousePressEvent
            setLinkPressedLast(false);
    } };
    bool _linkEcho = false; //!< the gesture under way is that double click's rest
};

} // namespace

QueuePanel::QueuePanel(PostQueue *queue, QueueExecutor *executor, QWidget *parent)
    : QFrame(parent)
    , _queue(queue)
{
    setObjectName(QStringLiteral("queuePanel"));
    _model = new QueueTableModel(queue, executor, this);
    createActions();
    auto *box = new QVBoxLayout(this);
    box->setContentsMargins(0, 0, 0, 0); // those of its page are the shell's
    box->setSpacing(12);
    buildHeader();
    buildRestoreBanner();
    buildDomains();
    buildToolbar();
    buildLotBar();
    buildTable();
    buildFooter(box);
    applyTexts();
    connect(_model,
            &QueueTableModel::moveRequested,
            this,
            [this](const QList<qint64> &ids, int targetRow, const QueueView &seen) {
        _dropAnswered = true;                                       // whatever it says now
        if (!_folds.isEmpty() && !isFiltered() && showsSession()) { // folded in the meantime
            _message->setText(tr("Dragging is off while posts are folded: show them to reorder."));
            return;
        }
        if (isFiltered()
            || !showsSession()) { // a drop's place among hidden rows is ambiguous (C7b.2)
            _message->setText(tr("Dragging is off while a filter or a search is on: "
                                 "clear it to reorder."));
            return;
        }
        moveTo(ids, targetRow, seen);
    });
    connect(_model, &QueueTableModel::filesDropped, this, [this](const QStringList &paths) {
        if (isFiltered()) { // turned on during the drag: never added unseen
            _message->setText(tr("Dropping is off while a filter or a search is on: clear it "
                                 "first."));
            return;
        }
        emit addFilesRequested(paths);
    });
    // Rows shown or hidden again whenever the queue changes (lot C7b.2).
    for (auto signal : { &QAbstractItemModel::rowsInserted, &QAbstractItemModel::rowsRemoved })
        connect(_model, signal, this, &QueuePanel::applyFilter);
    connect(_model, &QAbstractItemModel::layoutChanged, this, &QueuePanel::applyFilter);
    // Progress ticks only repaint their row. Other changes update filters and actions.
    connect(_model,
            &QAbstractItemModel::dataChanged,
            this,
            [this](const QModelIndex &, const QModelIndex &, const QList<int> &roles) {
        if (QueueTableModel::isLiveOnly(roles))
            return;
        applyFilter();
        updateActions();
    });
    connect(_model, &QAbstractItemModel::layoutChanged, this, &QueuePanel::updateActions);
    connect(_model, &QAbstractItemModel::modelReset, this, &QueuePanel::updateActions);
    connect(_model, &QAbstractItemModel::rowsInserted, this, &QueuePanel::updateActions);
    connect(_model, &QAbstractItemModel::rowsRemoved, this, &QueuePanel::updateActions);
    // The post at the top of the view stays there while rows come and go.
    connect(_model, &QueueTableModel::rowsAboutToShift, this, [this] {
        const int top = _table->rowAt(0);
        _scrollAnchor = top >= 0 ? _model->postIdAt(top) : 0;
    });
    connect(_model, &QueueTableModel::rowsShifted, this, [this] {
        const int row = _scrollAnchor ? _model->rowOf(_scrollAnchor) : -1;
        if (row >= 0 && _table->rowAt(0) != row)
            _table->scrollTo(_model->index(row, 0), QAbstractItemView::PositionAtTop);
    });
    connect(_queue, &PostQueue::changed, this, &QueuePanel::updateFooter);
    connect(_queue, &PostQueue::changed, this, &QueuePanel::updateDomains);
    connect(_model, &QAbstractItemModel::modelReset, this, &QueuePanel::applyFilter);
    applyFilter();
    updateDomains();
    updateActions();
    updateFooter();
}

// --- construction --------------------------------------------------------------------------

QString QueuePanel::commandText(Command command) const
{
    switch (command) {
    case Command::PostNow: return tr("Post now");
    case Command::PostNext: return tr("Post next");
    case Command::Top: return tr("Move to top");
    case Command::Up: return tr("Move up");
    case Command::Down: return tr("Move down");
    case Command::Bottom: return tr("Move to bottom");
    case Command::Hold: return tr("Hold");
    case Command::Edit: return tr("Open");
    case Command::Duplicate: return tr("Duplicate");
    case Command::Remove: return tr("Remove from queue");
    case Command::Resolve: return tr("Resolve…");
    case Command::OpenNzbFolder: return tr("Open the NZB folder");
    case Command::AddFiles: return tr("Add files");
    }
    return {};
}

void QueuePanel::applyTexts()
{
    for (auto it = _actions.cbegin(); it != _actions.cend(); ++it)
        it.value()->setText(commandText(it.key()));
    _actions[Command::Remove]->setIconText(tr("Remove")); // in the toolbar
    _title->setText(tr("Queue"));
    _moveButton->setText(tr("Move"));
    _addButton->setText(tr("Add files"));
    const QList<std::pair<const char *, QString>> buttons{
        { "restoreResume", tr("Resume the queue") },
        { "restoreCheck", tr("Check") },
        { "restoreDefer", tr("Defer") },
        { "restoreClear", tr("Clear…") },
        { "queueRestoreLot", tr("Restore the lot") },
        { "queueAbandonLot", tr("Abandon the lot…") }
    };
    for (const auto &[name, text] : buttons)
        if (auto *button = findChild<QPushButton *>(QLatin1String(name)))
            button->setText(text);
    if (auto *close = findChild<QToolButton *>(QStringLiteral("restoreClose"))) {
        close->setToolTip(tr("Hide: the queue stays paused"));
        close->setAccessibleName(close->toolTip());
    }
#ifdef Q_OS_MACOS
    // ⌘F there; elsewhere the translated "Ctrl+F" ("Strg+F"), Qt's own
    // modifier names not being in ngPost's catalogs (review 108.2).
    _search->setPlaceholderText(
        tr("Search (%1)").arg(QKeySequence(QKeySequence::Find).toString(QKeySequence::NativeText)));
#else
    _search->setPlaceholderText(tr("Search (Ctrl+F)"));
#endif
    _search->setAccessibleName(tr("Search the queue"));
    _originCombo->setAccessibleName(tr("Posts shown"));
}

void QueuePanel::retranslate()
{
    applyTexts();
    if (!_restoreBanner->isHidden())
        setRestoreBanner(_bannerRestored, _bannerBlocked, _bannerIntentDropped);
    // What updates set, set again in the new language: names, counts, states.
    _model->retranslate();
    updateDomains();
    updateFilterCounts();
    updateFooter();
    updateActions();
}

void QueuePanel::changeEvent(QEvent *event)
{
    QFrame::changeEvent(event);
    if (event->type() == QEvent::LanguageChange && _search)
        retranslate();
    if (event->type() == QEvent::StyleChange && _toolbar) // another zoom
        QMetaObject::invokeMethod(this, [this] {
            defaultColumnWidths();
            fitColumns();
            fitToolbar();
        }, Qt::QueuedConnection);
}

void QueuePanel::createActions()
{
    auto add = [this](Command c, Glyph g, const QKeySequence &key) {
        auto *a = new QAction(c == Command::Remove ? queueicons::badIcon(g)
                                                   : queueicons::inkIcon(g),
                              commandText(c),
                              this);
        a->setShortcut(key);
        // Once per keystroke: a key held down repeats no command, under a
        // menu or anywhere (review 145); moving up or down excepted, below.
        a->setAutoRepeat(false);
        // The table's, once it exists: never while typing in the search
        // field, where Enter or Ctrl+D mean something else (review 107.2).
        a->setShortcutContext(Qt::WidgetShortcut);
        connect(a, &QAction::triggered, this, [this, c] { trigger(c); });
        _actions.insert(c, a);
        _keys.insert(c, key); // its tooltip, set with its state (setCommandState)
    };
    add(Command::PostNow, Glyph::Play, QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_Return));
    add(Command::PostNext, Glyph::Next, QKeySequence(Qt::SHIFT | Qt::Key_Return));
    add(Command::Top, Glyph::Top, QKeySequence(Qt::ALT | Qt::Key_Home));
    add(Command::Up, Glyph::Up, QKeySequence(Qt::ALT | Qt::Key_Up));
    add(Command::Down, Glyph::Down, QKeySequence(Qt::ALT | Qt::Key_Down));
    for (Command step : { Command::Up, Command::Down })
        _actions[step]->setAutoRepeat(true); // held down: rank after rank
    add(Command::Bottom, Glyph::Bottom, QKeySequence(Qt::ALT | Qt::Key_End));
    add(Command::Hold, Glyph::Hold, QKeySequence(Qt::Key_Space));
    // Its tab, out of the bar or made for it: to follow it, or edit it while
    // it can be (D12, lot C7a.6).
    add(Command::Edit, Glyph::Edit, QKeySequence(Qt::Key_F2));
    add(Command::Duplicate, Glyph::Plus, QKeySequence(Qt::CTRL | Qt::Key_D));
    add(Command::Remove, Glyph::Trash, QKeySequence(QKeySequence::Delete));
    add(Command::Resolve, Glyph::Warn, QKeySequence(Qt::Key_Return));
    // Enter resolves a blocked post as a double click does, and opens any
    // other: its own action, the one that knows which (review 158).
    _actions[Command::Resolve]->setShortcut(QKeySequence());
    _activate = new QAction(this);
    _activate->setShortcuts({ QKeySequence(Qt::Key_Return), QKeySequence(Qt::Key_Enter) });
    _activate->setShortcutContext(Qt::WidgetShortcut);
    _activate->setAutoRepeat(false);
    connect(_activate, &QAction::triggered, this, &QueuePanel::activate);
    add(Command::OpenNzbFolder, Glyph::Folder, QKeySequence());
    add(Command::AddFiles, Glyph::Plus, QKeySequence());
}

void QueuePanel::buildHeader()
{
    auto *header = new QHBoxLayout;
    header->setSpacing(8);
    _title = looksAs("h1", this); // its text: applyTexts()
    header->addWidget(_title);
    header->addSpacing(10);
    _counts = looksAs("mute", this);
    _counts->setObjectName(QStringLiteral("queueCounts"));
    header->addWidget(_counts);
    _filterNote = looksAs("mute", this);
    _filterNote->setObjectName(QStringLiteral("queueFilterNote"));
    header->addWidget(_filterNote);
    header->addStretch(1);
    _search = new QLineEdit(this);
    _search->setObjectName(QStringLiteral("queueSearch"));
    _search->setClearButtonEnabled(true);
    _search->addAction(queueicons::muteIcon(Glyph::Search), QLineEdit::LeadingPosition);
    // Its placeholder: applyTexts().
    _search->setMinimumWidth(120);
    _search->setMaximumWidth(230);
    _search->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    connect(_search, &QLineEdit::textChanged, this, &QueuePanel::applyFilter);
    header->addWidget(_search, 100);
    auto *find = new QShortcut(QKeySequence::Find, this);
    find->setContext(Qt::WidgetWithChildrenShortcut);
    connect(find, &QShortcut::activated, this, [this] {
        _search->setFocus(Qt::ShortcutFocusReason);
        _search->selectAll();
    });
    _addButton = new QPushButton(queueicons::inkIcon(Glyph::Plus), QString(), this);
    _addButton->setObjectName(QStringLiteral("queueAddButton"));
    connect(_addButton, &QPushButton::clicked, _actions[Command::AddFiles], &QAction::trigger);
    header->addWidget(_addButton);
    static_cast<QVBoxLayout *>(layout())->addLayout(header);
}

void QueuePanel::buildRestoreBanner()
{
    _restoreBanner = new QFrame(this);
    _restoreBanner->setObjectName(QStringLiteral("queueRestoreBanner"));
    uitheme::setLook(_restoreBanner, "note");
    auto *row = new QHBoxLayout(_restoreBanner);
    row->setContentsMargins(12, 8, 8, 8);
    row->setSpacing(8);
    _restoreText = new QLabel(_restoreBanner);
    _restoreText->setWordWrap(true);
    row->addWidget(_restoreText, 1);
    const auto add = [this, row](const QString &name, void (QueuePanel::*signal)()) {
        auto *button = new QPushButton(_restoreBanner); // its text: applyTexts()
        button->setObjectName(name);
        connect(button, &QPushButton::clicked, this, signal);
        row->addWidget(button);
        return button;
    };
    _restoreResume = add(QStringLiteral("restoreResume"), &QueuePanel::restoreResumeRequested);
    _restoreCheck = add(QStringLiteral("restoreCheck"), &QueuePanel::restoreCheckRequested);
    add(QStringLiteral("restoreDefer"), &QueuePanel::restoreDeferRequested);
    add(QStringLiteral("restoreClear"), &QueuePanel::restoreClearRequested);
    auto *close = new QToolButton(_restoreBanner);
    close->setObjectName(QStringLiteral("restoreClose"));
    close->setIcon(queueicons::muteIcon(Glyph::Cross));
    connect(close, &QToolButton::clicked, this, &QueuePanel::restoreBannerClosed);
    row->addWidget(close);
    _restoreBanner->hide();
    static_cast<QVBoxLayout *>(layout())->addWidget(_restoreBanner);
}

void QueuePanel::setRestoreBanner(int restored, int blocked, bool intentDropped)
{
    _bannerRestored = restored;
    _bannerBlocked = blocked;
    _bannerIntentDropped = intentDropped;
    if (restored <= 0) {
        _restoreBanner->hide();
        return;
    }
    _restoreText->setText(restoreBannerText(restored, blocked, intentDropped));
    // "Check" leads when something is blocked, "Resume" otherwise.
    _restoreCheck->setVisible(blocked > 0);
    _restoreCheck->setDefault(blocked > 0);
    _restoreResume->setDefault(blocked == 0);
    _restoreBanner->show();
}

QString QueuePanel::restoreBannerText(int restored, int blocked, bool intentDropped) const
{
    QString text = tr("%1 posts restored from an earlier session — the queue is paused.")
                       .arg(restored);
    if (blocked > 0)
        text += QLatin1Char(' ') + tr("%1 to check before resuming.").arg(blocked);
    if (intentDropped)
        text += QLatin1Char(' ')
            + tr("The \"Post now\" asked before ngPost stopped is not replayed.");
    return text;
}

QToolButton *QueuePanel::barButton(Command command, const char *look)
{
    auto *button = new QToolButton(_toolbar);
    button->setDefaultAction(_actions[command]);
    button->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    button->setFocusPolicy(Qt::TabFocus);
    uitheme::setLook(button, look);
    _barButtons << button;
    return button;
}

void QueuePanel::buildMoveButton()
{
    _moveButton = new QToolButton(_toolbar);
    _moveButton->setObjectName(QStringLiteral("queueMoveButton"));
    _moveButton->setIcon(queueicons::inkIcon(Glyph::Chevron));
    _moveButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    _moveButton->setFocusPolicy(Qt::TabFocus);
    _moveButton->setPopupMode(QToolButton::InstantPopup);
    uitheme::setLook(_moveButton, "flat");
    _barButtons << _moveButton;
    _moveMenu = new QMenu(_moveButton);
    _moveMenu->installEventFilter(new RepeatsIgnored(_moveMenu));
    _moveMenu->setToolTipsVisible(true);
    for (Command c : { Command::Top, Command::Up, Command::Down, Command::Bottom })
        _moveMenu->addAction(_actions[c]);
    _moveButton->setMenu(_moveMenu);
    // Its commands act on what it was opened on, as the context menu's do
    // (C7b.1); let go once the one chosen, triggered after it hides, has run.
    connect(_moveMenu, &QMenu::aboutToShow, this, [this] {
        _moveHold = holdShutdown();
        _pinned = targets();
        updateActions();
    });
    connect(_moveMenu, &QMenu::aboutToHide, this, [this] {
        _moveHold.reset();
        _pinned.reset();
        updateActions();
    }, Qt::QueuedConnection);
}

void QueuePanel::buildToolbar()
{
    // What the selection may be asked, then what is shown (mockup 04).
    _toolbar = new QWidget(this);
    _toolbar->setMinimumWidth(1); // fitToolbar() makes it fit, never the window
    auto *bar = new QHBoxLayout(_toolbar);
    bar->setContentsMargins(0, 0, 0, 0);
    bar->setSpacing(4);
    for (Command c : { Command::PostNow, Command::PostNext, Command::Hold, Command::Edit })
        bar->addWidget(barButton(c, "flat"));
    buildMoveButton();
    bar->addWidget(_moveButton);
    bar->addWidget(barButton(Command::Remove, "danger"));
    bar->addStretch(1);
    _blockedChip = chip("queueBlockedChip", "warnchip", _toolbar);
    _heldChip = chip("queueHeldChip", "chipbutton", _toolbar);
    for (QPushButton *button : { _blockedChip, _heldChip }) {
        connect(button, &QPushButton::toggled, this, &QueuePanel::applyFilter);
        bar->addWidget(button);
    }
    bar->addSpacing(6);
    _originCombo = new QComboBox(_toolbar);
    _originCombo->setObjectName(QStringLiteral("queueOrigin"));
    _originCombo->setMinimumWidth(170);
    for (int origin : { -1,
                        int(Origin::Quick),
                        int(Origin::Auto),
                        int(Origin::Drop),
                        int(Origin::Resume),
                        int(Origin::Cli) })
        _originCombo->addItem(QString(), origin); // its text: updateFilterCounts()
    connect(_originCombo, &QComboBox::currentIndexChanged, this, [this](int index) {
        setOrigin(_originCombo->itemData(index).toInt());
    });
    bar->addWidget(_originCombo);
    static_cast<QVBoxLayout *>(layout())->addWidget(_toolbar);
}

void QueuePanel::fitToolbar()
{
    // Words give way to the icons, the least used first, their tooltips
    // still naming them.
    const QList<int> steps{ 0, 2, static_cast<int>(_barButtons.size()) };
    for (int icons : steps) {
        const auto count = static_cast<int>(_barButtons.size());
        for (int i = 0; i < count; ++i) {
            const auto style = i >= count - icons ? Qt::ToolButtonIconOnly
                                                  : Qt::ToolButtonTextBesideIcon;
            if (_barButtons.at(i)->toolButtonStyle() != style)
                _barButtons.at(i)->setToolButtonStyle(style);
        }
        _toolbar->layout()->invalidate();
        if (_toolbar->layout()->sizeHint().width() <= width())
            return;
    }
}

void QueuePanel::resizeEvent(QResizeEvent *event)
{
    QFrame::resizeEvent(event);
    fitToolbar();
}

void QueuePanel::buildDomains()
{
    // This session, the posts not restored (lot C7b.3) or the other
    // instances' (C7b.4): shown only when there is more than this session.
    _domains = new QWidget(this);
    auto *row = new QHBoxLayout(_domains);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(0);
    auto *group = new QButtonGroup(this);
    _sessionButton = chip("queueDomain_session", "segmentfirst", _domains);
    _deferredButton = chip("queueDomain_deferred", "segment", _domains);
    _foreignButton = chip("queueDomain_foreign", "segmentlast", _domains);
    for (QPushButton *button : { _sessionButton, _deferredButton, _foreignButton }) {
        group->addButton(button);
        row->addWidget(button);
    }
    // The panel owns the group of the segments.
    // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
    row->addStretch(1);
    _sessionButton->setChecked(true);
    connect(_sessionButton, &QPushButton::clicked, this, [this] { showDomain(Domain::Session); });
    connect(_deferredButton, &QPushButton::clicked, this, [this] { showDomain(Domain::Deferred); });
    connect(_foreignButton, &QPushButton::clicked, this, [this] { showDomain(Domain::Foreign); });
    static_cast<QVBoxLayout *>(layout())->addWidget(_domains);
}

void QueuePanel::buildLotBar()
{
    // The posts not restored, as a lot: taken up again, or abandoned.
    _lotBar = new QFrame(this);
    _lotBar->setObjectName(QStringLiteral("queueLotBar"));
    uitheme::setLook(_lotBar, "note");
    auto *row = new QHBoxLayout(_lotBar);
    row->setContentsMargins(12, 8, 12, 8);
    row->setSpacing(8);
    _lotText = new QLabel(_lotBar);
    _lotText->setWordWrap(true);
    row->addWidget(_lotText, 1);
    auto *restore = new QPushButton(_lotBar); // its text: applyTexts()
    restore->setObjectName(QStringLiteral("queueRestoreLot"));
    auto *abandon = new QPushButton(_lotBar);
    abandon->setObjectName(QStringLiteral("queueAbandonLot"));
    row->addWidget(restore);
    row->addWidget(abandon);
    connect(restore, &QPushButton::clicked, this, &QueuePanel::restoreLot);
    connect(abandon, &QPushButton::clicked, this, &QueuePanel::abandonLot);
    _lotBar->hide();
    static_cast<QVBoxLayout *>(layout())->addWidget(_lotBar);
}

void QueuePanel::showDomain(Domain domain)
{
    // The other instances' queues are a view of their own: the table keeps
    // this process's lists, and none of its commands reach those (C7b.4).
    _foreignShown = domain == Domain::Foreign;
    if (!_foreignShown)
        _model->setDomain(domain);
    _table->setVisible(!_foreignShown);
    _foreign->setVisible(_foreignShown);
    (domain == Domain::Deferred      ? _deferredButton
         : domain == Domain::Foreign ? _foreignButton
                                     : _sessionButton)
        ->setChecked(true);
    updateDomains();
    applyFilter();
    updateActions();
}

bool QueuePanel::showsSession() const
{
    return !_foreignShown && _model->domain() == Domain::Session;
}

void QueuePanel::requestForeignQueues()
{
    emit foreignQueuesRequested(++_foreignGeneration);
}

void QueuePanel::showForeignQueues(int generation,
                                   const std::optional<QList<ForeignQueue>> &queues,
                                   const QString &error)
{
    if (generation != _foreignGeneration)
        return; // a later request answers for now
    if (queues)
        _foreign->showRead(*queues, QDateTime::currentDateTime());
    else
        _foreign->showFailure(error, QDateTime::currentDateTime());
    updateDomains(); // its count; whatever is shown stays shown
}

void QueuePanel::showEvent(QShowEvent *event)
{
    QFrame::showEvent(event);
    // Read again whenever the queue is looked at: the button is offered only
    // when another instance has a queue. After the turn, so that whoever
    // answers is connected (lot C7b.4).
    QMetaObject::invokeMethod(this, &QueuePanel::requestForeignQueues, Qt::QueuedConnection);
}

void QueuePanel::updateDomains()
{
    const int deferred = static_cast<int>(_queue->order(Domain::Deferred).size());
    if (deferred == 0 && !_foreignShown && _model->domain() == Domain::Deferred) {
        showDomain(Domain::Session); // nothing left to show there
        return;
    }
    const int foreign = _foreign->postCount();
    _sessionButton->setText(
        tr("This session (%1)").arg(static_cast<int>(_queue->order(Domain::Session).size())));
    _deferredButton->setText(tr("Not restored (%1)").arg(deferred));
    _foreignButton->setText(tr("Other instances (%1)").arg(foreign));
    // Offered only when there is something else than this session to show;
    // the other instances' view stays while it is looked at, even emptied.
    const bool offerForeign = foreign > 0 || _foreignShown;
    _deferredButton->setVisible(deferred > 0);
    _foreignButton->setVisible(offerForeign);
    uitheme::setLook(_deferredButton, offerForeign ? "segment" : "segmentlast");
    _domains->setVisible(deferred > 0 || offerForeign);
    _lotBar->setVisible(!_foreignShown && _model->domain() == Domain::Deferred);
    // Their filters are this process's lists'.
    for (QWidget *filter :
         std::initializer_list<QWidget *>{ _originCombo, _blockedChip, _heldChip, _search })
        filter->setEnabled(!_foreignShown);
    // The lot named: its queue and since when it waits (128.5).
    QDateTime since;
    for (const QueueEntry &entry : _queue->snapshot(Domain::Deferred))
        if (entry.enqueuedAt.isValid() && (!since.isValid() || entry.enqueuedAt < since))
            since = entry.enqueuedAt;
    _lotText->setText(tr("%1 posts kept from an earlier session (queue %2, since %3), not "
                         "restored: they never run until taken up again.")
                          .arg(deferred)
                          .arg(_queue->view(Domain::Deferred).queueId.left(8),
                               // local, as the Added column (review 129.3)
                               QLocale().toString(since.toLocalTime(), QLocale::ShortFormat)));
}

QList<qint64> QueuePanel::shownLot() const
{
    // The lot as the table shows it, every row of it, filtered out or not.
    QList<qint64> ids;
    for (int row = 0; row < _model->rowCount(); ++row)
        ids << _model->postIdAt(row);
    return ids;
}

void QueuePanel::restoreLot()
{
    const QList<qint64> ids = shownLot();
    if (ids.isEmpty() || _foreignShown || _model->domain() != Domain::Deferred)
        return;
    const QueueCommandResult result = _queue->restoreDeferred(ids, _model->shownView());
    report(result);
    if (!result.ok())
        return;
    showDomain(Domain::Session);
    _message->setText(tr("The %1 posts not restored are back at the end of the queue.")
                          .arg(static_cast<int>(ids.size())));
}

void QueuePanel::abandonLot()
{
    // What the question names is what goes, as shown then (C7b.1).
    const QList<qint64> ids = shownLot();
    const QueueView seen = _model->shownView();
    if (ids.isEmpty() || _foreignShown || _model->domain() != Domain::Deferred)
        return;
    if (!confirm(tr("Abandon the posts not restored"),
                 tr("Abandon the %1 posts kept from an earlier session? They leave the queue for "
                    "good; what they already sent stays resumable from History › Resume.")
                     .arg(static_cast<int>(ids.size()))))
        return;
    // The lot as a whole, as asked about: changed meanwhile (an entry come or
    // gone), nothing goes (128.3).
    if (_queue->view(Domain::Deferred).orderRevision != seen.orderRevision) {
        _message->setText(tr("The posts not restored changed meanwhile: nothing was abandoned."));
        return;
    }
    report(_queue->remove(ids, RemovePolicy::Default, seen));
}

void QueuePanel::setOrigin(int origin)
{
    if (_origin == origin)
        return;
    _origin = origin;
    _originCombo->setCurrentIndex(_originCombo->findData(origin));
    applyFilter();
}

bool QueuePanel::isFiltered() const
{
    return _origin >= 0 || _blockedChip->isChecked() || _heldChip->isChecked()
        || !_search->text().trimmed().isEmpty();
}

void QueuePanel::showBlocked()
{
    if (!showsSession())
        showDomain(Domain::Session); // the blocked counted are the session's (128.4)
    setOrigin(-1);
    _heldChip->setChecked(false);
    _search->clear();
    _blockedChip->setChecked(true);
    applyFilter();
}

bool QueuePanel::shows(const QueueEntry &entry, const QString &needle) const
{
    if (_origin >= 0 && int(entry.origin) != _origin)
        return false;
    // The chips together show what needs attention: blocked, or held.
    if ((_blockedChip->isChecked() || _heldChip->isChecked())
        && !((_blockedChip->isChecked() && entry.blocked.isBlocked())
             || (_heldChip->isChecked() && entry.held)))
        return false;
    if (needle.isEmpty())
        return true;
    // Its name, its sources' names and paths, its NZB, why it is blocked; never
    // its live progress, which would show and hide it as it moves (111.1).
    QStringList haystack{ entry.name, entry.options.job.nzbFilePath };
    if (entry.blocked.isBlocked())
        haystack << QueueTableModel::blockText(entry.blocked);
    for (const PersistedSource &source : entry.options.sources)
        haystack << source.path;
    for (const QString &text : std::as_const(haystack))
        if (text.contains(needle, Qt::CaseInsensitive))
            return true;
    return false;
}

void QueuePanel::applyFilter()
{
    const QString needle = _search->text().trimmed();
    updateFolds();
    int shown = 0;
    bool selectedHidden = false;
    for (int row = 0; row < _model->rowCount(); ++row) {
        const QueueEntry *entry = _model->entryAt(row);
        const qint64 id = _model->postIdAt(row);
        const bool show = entry && shows(*entry, needle) && !_folded.contains(id);
        _table->setRowHidden(row, !show);
        shown += show ? 1 : 0;
        // Hidden, or summed up in a folded run's row: out of the selection.
        if ((!show || _folds.contains(id)) && _table->selectionModel()->isRowSelected(row, {})) {
            selectedHidden = true;
            _dropped.insert(id);
        }
    }
    if (selectedHidden || !_dropped.isEmpty())
        dropHiddenFromSelection();
    const bool filtered = isFiltered();
    // Where a drop lands among hidden rows is ambiguous: no drag and drop;
    // nor among the posts not restored, which move nowhere (128.1).
    const bool session = showsSession();
    // Nor across a folded run, whose posts are not seen (plan §4.3).
    const bool reorder = !filtered && session && _folds.isEmpty();
    _model->setReorderEnabled(reorder);
    _model->setFileDropsEnabled(!filtered && session && !_unavailable.contains(Command::AddFiles));
    _table->setDragEnabled(reorder);
    _filterNote->setText(!filtered        ? QString()
                             : shown == 0 ? QStringLiteral("· ") + tr("No post matches")
                                          : QStringLiteral("· ")
                                 + tr("%1 of %2 shown").arg(shown).arg(_model->rowCount()));
    _filterNote->setVisible(filtered);
    updateFilterCounts();
    // The commands follow: a user's filter deselects what it hides (a
    // selection change), and a post hidden as it changes comes with a
    // dataChanged that runs updateActions after this (109.2).
}

QList<QueuePanel::Fold> QueuePanel::computeFolds() const
{
    // Only this session's list, unfiltered: a search shows what it finds.
    QList<Fold> folds;
    if (isFiltered() || !showsSession())
        return folds;
    const int rows = _model->rowCount();
    // The post being sent and the three after it stay as they are; without
    // one, the first three (plan §4.3, sequence 100.5).
    int from = 3;
    for (int row = 0; row < rows; ++row)
        if (const QueueEntry *entry = _model->entryAt(row);
            entry && entry->slot == Slot::Transfer) {
            from = row + 4;
            break;
        }
    const qint64 target = _queue->intent().isNull() ? 0 : _queue->intent().targetPostId;
    Fold run;
    const auto close = [&] {
        bool shownByUser = false;
        for (qint64 id : std::as_const(run.ids))
            shownByUser = shownByUser || _unfolded.contains(id);
        if (run.ids.size() >= kFoldFrom && !shownByUser)
            folds << run;
        run = {};
    };
    for (int row = from; row < rows; ++row) {
        const QueueEntry *e = _model->entryAt(row);
        // Anything that asks to be seen breaks a run: held, blocked, resuming
        // what it already sent, or the target of "post now".
        const bool foldable = e && e->origin == Origin::Auto && e->lifecycle == Lifecycle::Queued
            && !e->held && !e->blocked.isBlocked() && !e->transferManifestEngaged
            && e->postId != target;
        if (!foldable) {
            close();
            continue;
        }
        run.ids << e->postId;
        run.bytes += e->sourceBytes;
    }
    close();
    return folds;
}

void QueuePanel::updateFolds()
{
    // Shown runs forgotten once their posts leave this session's list, not
    // while another list is looked at (139.4).
    const QList<qint64> session = _queue->order(Domain::Session);
    _unfolded.intersect(QSet<qint64>(session.cbegin(), session.cend()));
    _folds.clear();
    _folded.clear();
    _table->clearSpans();
    QHash<qint64, QString> summaries;
    for (const Fold &fold : computeFolds()) {
        const qint64 head = fold.ids.first();
        _folds.insert(head, fold);
        for (int i = 1; i < fold.ids.size(); ++i)
            _folded.insert(fold.ids.at(i));
        const int row = _model->rowOf(head);
        _table->setSpan(row, 0, 1, QueueTableModel::ColumnCount);
        summaries.insert(head, foldSummaryAt(row));
    }
    _delegate->setSummaries(summaries);
    _table->viewport()->update();
}

bool QueuePanel::isFoldHead(int row) const
{
    return row >= 0 && _folds.contains(_model->postIdAt(row));
}

QString QueuePanel::foldSummaryAt(int row) const
{
    if (!isFoldHead(row))
        return {};
    const Fold fold = _folds.value(_model->postIdAt(row));
    return tr("Auto Posting: %1 posts waiting (%2), #%3 to #%4. Click, or press → or +, to "
              "show them.")
        .arg(static_cast<int>(fold.ids.size()))
        .arg(QueueTableModel::sizeText(fold.bytes))
        .arg(row + 1)
        .arg(row + static_cast<int>(fold.ids.size()));
}

void QueuePanel::unfold(const QList<qint64> &ids, bool select)
{
    // The run as asked about, wherever it begins now: a post sent meanwhile
    // may have moved its first row (139.5). Shown, it stays so while queued.
    if (ids.isEmpty())
        return;
    for (qint64 id : ids)
        _unfolded.insert(id);
    applyFilter();
    if (select) {
        QList<qint64> queued; // a fresh selection, of those still there
        for (qint64 id : ids)
            if (_model->rowOf(id) >= 0)
                queued << id;
        selectPosts(queued);
    }
    updateActions();
}

void QueuePanel::dropHiddenFromSelection()
{
    // A hidden row leaves the selection at once, for good (107.1, 110.1,
    // 111.1). Written back as the current selection: a plain Deselect would
    // freeze a Shift range in progress, which could no longer shrink
    // (108.1, 109.1); the next Shift move recomputes it from its anchor.
    // While the mouse drags a selection, its release does it: the rewrite
    // would drop what a Ctrl drag adds to (119.3); hidden, they are no
    // target meanwhile (selectedPostIds).
    // Correctness does not rest on it: a dropped post is no target, and the
    // selection model never takes it again before a fresh gesture (_dropped).
    if (static_cast<QueueTableView *>(_table)->dragSelecting())
        return;
    QItemSelection kept;
    for (const QModelIndex &idx : _table->selectionModel()->selectedRows())
        if (!_table->isRowHidden(idx.row()) && !_dropped.contains(_model->postIdAt(idx.row())))
            kept.select(_model->index(idx.row(), 0),
                        _model->index(idx.row(), QueueTableModel::ColumnCount - 1));
    _table->selectionModel()->select(kept,
                                     QItemSelectionModel::ClearAndSelect
                                         | QItemSelectionModel::Current);
}

void QueuePanel::updateFilterCounts()
{
    // Counted over the whole session, whatever is filtered out.
    QHash<int, int> byOrigin;
    int blocked = 0, held = 0;
    for (int row = 0; row < _model->rowCount(); ++row)
        if (const QueueEntry *entry = _model->entryAt(row)) {
            ++byOrigin[int(entry->origin)];
            blocked += entry->blocked.isBlocked() ? 1 : 0;
            held += entry->held ? 1 : 0;
        }
    const QHash<int, QString> names{ { -1, tr("All the posts (%1)") },
                                     { int(Origin::Quick), tr("By hand (%1)") },
                                     { int(Origin::Auto), tr("Auto Post (%1)") },
                                     { int(Origin::Cli), tr("Command line (%1)") },
                                     { int(Origin::Resume), tr("Resumed (%1)") },
                                     { int(Origin::Drop), tr("Drops (%1)") } };
    for (int i = 0; i < _originCombo->count(); ++i) {
        const int origin = _originCombo->itemData(i).toInt();
        const int count = origin < 0 ? _model->rowCount() : byOrigin.value(origin);
        _originCombo->setItemText(i, names.value(origin).arg(count));
    }
    _blockedChip->setText(tr("%1 blocked").arg(blocked));
    _heldChip->setText(tr("%1 held").arg(held));
    // Shown only when there is something to see, or while they filter.
    _blockedChip->setVisible(blocked > 0 || _blockedChip->isChecked());
    _heldChip->setVisible(held > 0 || _heldChip->isChecked());
    fitToolbar();
}

void QueuePanel::wireCancelLinks()
{
    // The link on the row a "post now" waits for (review 158 Q5). The rest
    // of its double click never reaches Qt (QueueTableView::echoOfLink): no
    // double click of the table is held back for it (168.4).
    _delegate->setCancelLinks(true);
    _delegate->setResolveLinks(true);
    connect(_delegate, &QueueItemDelegate::resolveClicked, this, [this](qint64 postId) {
        // The post of that row, whatever is selected.
        if (showsSession() && !_unavailable.contains(Command::Resolve)
            && _queue->capabilityOf(_queue->tryAgainAction(postId), postId).allowed)
            emit resolveRequested(postId, _model->shownView());
    });
    connect(_delegate,
            &QueueItemDelegate::cancelPostNowClicked,
            this,
            [this](qint64 postId, const QString &intentId) {
        // That one cancelled already, on a row not repainted yet: nothing
        // more is said. One that could not be cancelled may be clicked again
        // (review 163.3).
        if (intentId == _linkCancelled)
            return;
        // The one shown when the link was pressed, as for the menu (163.4).
        Targets on = captured({ postId });
        on.intentId = intentId;
        if (cancelPostNow(on))
            _linkCancelled = intentId;
    });
}

void QueuePanel::wireFolding()
{
    // What folded runs ask of the table: their rows, their keys, a click on
    // them (lot C7b.5).
    auto *view = static_cast<QueueTableView *>(_table);
    view->foldHead = [this](int row) { return isFoldHead(row); };
    view->unfoldRow = [this](int row) { unfold(_folds.value(_model->postIdAt(row)).ids, false); };
    view->commandKey = [this](const QKeyEvent *key) {
        // As Qt matches shortcuts: the keypad's keys too, which it tries again
        // without their KeypadModifier (review 147.1).
        const QKeySequence pressed(
            QKeyCombination(key->modifiers() & ~Qt::KeypadModifier, Qt::Key(key->key())));
        for (const QAction *action : std::as_const(_actions))
            if (!action->shortcut().isEmpty() && action->shortcut() == pressed)
                return true;
        return false;
    };
    // A click on a folded run's row shows its posts; the double click it may
    // start opens nothing on the row that comes there (lot C7b.5).
    connect(_table, &QAbstractItemView::clicked, this, [this](const QModelIndex &index) {
        if (!index.isValid() || !isFoldHead(index.row()))
            return;
        _clickActed.setRemainingTime(QApplication::doubleClickInterval());
        unfold(_folds.value(_model->postIdAt(index.row())).ids, false);
    });
    connect(_table, &QAbstractItemView::doubleClicked, this, [this] {
        if (_clickActed.hasExpired())
            activate();
    });
}

void QueuePanel::buildTable()
{
    auto *view = new QueueTableView(this);
    view->released = [this] {
        applyFilter(); // what a drag left hidden
        _delegate->forgetPress();
    };
    view->linkPressed = [this] { return _delegate->linkPressed(); };
    view->freshGesture = [this] { // the user selects anew
        _delegate->forgetPress();
        _dropped.clear();
        updateActions(); // what was out of the targets may be in again (124.1)
    };
    _table = view;
    for (QAction *action : std::as_const(_actions))
        _table->addAction(action); // their shortcuts work where the posts are
    _table->addAction(_activate);
    _table->setModel(_model);
    QItemSelectionModel *byDefault = _table->selectionModel();
    auto *rows = new ShownRowsSelectionModel(_model, [this](int row) {
        return _table->isRowHidden(row) || isFoldHead(row) // a summary is no post (C7b.5)
            || (!static_cast<QueueTableView *>(_table)->keySelecting()
                && _dropped.contains(_model->postIdAt(row)));
    }, _table);
    rows->requested = [this](const QItemSelection &asked) {
        if (!static_cast<QueueTableView *>(_table)->keySelecting())
            return; // only a key, or a fresh press, brings a dropped post back
        bool back = false;
        for (const QItemSelectionRange &range : asked)
            for (int row = range.top(); row <= range.bottom(); ++row)
                // Shown rows only: one still hidden is not selected (126.1).
                back = (!_table->isRowHidden(row) && !isFoldHead(row)
                        && _dropped.remove(_model->postIdAt(row)))
                    || back;
        // The targets changed even if Qt's selection does not (126.2).
        if (back)
            updateActions();
    };
    _table->setSelectionModel(rows);
    delete byDefault;
    _delegate = new QueueItemDelegate(_model, _table);
    _table->setItemDelegate(_delegate);
    wireCancelLinks();
    wireFolding();
    wireDragHints();
    _table->setShowGrid(false);
    _table->verticalHeader()->hide();
    _table->setSelectionBehavior(QAbstractItemView::SelectRows);
    _table->setSelectionMode(QAbstractItemView::ExtendedSelection);
    _table->setDragDropMode(QAbstractItemView::DragDrop);
    _table->setDefaultDropAction(Qt::MoveAction);
    _table->setDragDropOverwriteMode(false);
    // The drag's own line is the only one: Qt keeps its indicator of an
    // earlier move over a refused one (review 180.3).
    _table->setDropIndicatorShown(false);
    _table->setContextMenuPolicy(Qt::CustomContextMenu);
    buildColumns();
    connect(_table, &QWidget::customContextMenuRequested, this, &QueuePanel::showContextMenu);
    connect(_table->selectionModel(),
            &QItemSelectionModel::selectionChanged,
            this,
            &QueuePanel::updateActions);
    static_cast<QVBoxLayout *>(layout())->addWidget(_table, 1);
    // The other instances' queues take the table's place while shown (C7b.4).
    _foreign = new ForeignQueuesView(this);
    _foreign->hide();
    connect(_foreign,
            &ForeignQueuesView::refreshRequested,
            this,
            &QueuePanel::requestForeignQueues);
    static_cast<QVBoxLayout *>(layout())->addWidget(_foreign, 1);
}

// --- columns -------------------------------------------------------------------------------

namespace
{
const QString kColumnsKey = QStringLiteral("Queue/tableColumns");
//! Which columns that state is for: another ngPost's is never read back.
const QString kColumnsCountKey = QStringLiteral("Queue/tableColumnCount");
} // namespace

void QueuePanel::buildColumns()
{
    // Every column answers to the mouse, as in any table: its edge sizes it,
    // its title moves it. The post's name was a Stretch section, sized by the
    // header and never by the mouse, which made every other column's edge
    // move it too. # stays first: a folded run's row spans from it (C7b.5).
    QHeaderView *h = _table->horizontalHeader();
    h->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    h->setHighlightSections(false);
    h->setSectionResizeMode(QHeaderView::Interactive);
    h->setStretchLastSection(false);
    h->setSectionsMovable(true);
    h->setFirstSectionMovable(false);
    defaultColumnWidths();
    // A drag resizes a column once per pixel: written once it has settled.
    _columnsSave = new QTimer(this);
    _columnsSave->setSingleShot(true);
    _columnsSave->setInterval(500);
    connect(_columnsSave, &QTimer::timeout, this, &QueuePanel::saveColumns);
    const auto byUser = [this] {
        if (_layingColumns)
            return;
        _columnsByUser = true;
        _columnsSave->start();
    };
    connect(h, &QHeaderView::sectionResized, this, [byUser](int, int before, int after) {
        // A column hidden or shown again: Qt does both, to the hidden one, each
        // time the rows change their order.
        if (before > 0 && after > 0)
            byUser();
    });
    connect(h, &QHeaderView::sectionMoved, this, byUser);
    _table->viewport()->installEventFilter(this); // the name follows the width until then
    h->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(h, &QWidget::customContextMenuRequested, this, &QueuePanel::showHeaderMenu);
}

void QueuePanel::defaultColumnWidths()
{
    const QScopedValueRollback<bool> laying(_layingColumns, true);
    const QFontMetrics fm(_table->font());
    const double scale = QFontInfo(_table->font()).pixelSize() / 13.0; // the design's text
    const auto px = [scale](int pixels) { return qRound(pixels * scale); };
    _table->verticalHeader()->setDefaultSectionSize(px(35));
    if (_columnsByUser)
        return;
    _table->setColumnWidth(QueueTableModel::RankColumn,
                           std::max(px(40), fm.horizontalAdvance(QStringLiteral("0000")) + px(16)));
    _table->setColumnWidth(QueueTableModel::StateColumn,
                           std::max(px(130),
                                    fm.horizontalAdvance(tr("Held · ready")) + px(16 + 22)));
    _table->setColumnWidth(QueueTableModel::SizeColumn, px(90));
    _table->setColumnWidth(QueueTableModel::OriginColumn, px(90));
    _table->setColumnWidth(QueueTableModel::AddedColumn, px(110));
    _table->setColumnHidden(QueueTableModel::AddedColumn, true); // its title's menu shows it
}

void QueuePanel::fitColumns()
{
    if (_columnsByUser)
        return; // theirs from the first one they sized or moved
    QHeaderView *h = _table->horizontalHeader();
    int room = _table->viewport()->width();
    for (int col = 0; col < QueueTableModel::ColumnCount; ++col)
        if (col != QueueTableModel::PostColumn && col != QueueTableModel::ProgressColumn)
            room -= h->sectionSize(col);
    // A window made smaller takes the room back, down to the header's least
    // width: the scroll bar takes over there.
    const QScopedValueRollback<bool> laying(_layingColumns, true);
    const int name = std::max(room / 3, h->minimumSectionSize());
    h->resizeSection(QueueTableModel::PostColumn, name);
    h->resizeSection(QueueTableModel::ProgressColumn,
                     std::max(room - name, h->minimumSectionSize()));
}

void QueuePanel::setSettingsFile(const QString &path)
{
    _settingsFile = path;
    restoreColumns();
}

void QueuePanel::restoreColumns()
{
    if (_settingsFile.isEmpty())
        return;
    QSettings settings(_settingsFile, QSettings::IniFormat);
    const QByteArray state = settings.value(kColumnsKey).toByteArray();
    if (state.isEmpty() || settings.value(kColumnsCountKey).toInt() != QueueTableModel::ColumnCount)
        return; // nothing kept, or another table's: ngPost lays them out
    QHeaderView *h = _table->horizontalHeader();
    const QScopedValueRollback<bool> laying(_layingColumns, true);
    _columnsByUser = h->restoreState(state);
    // What this table needs, whatever the state said: by hand, # first.
    h->setSectionResizeMode(QHeaderView::Interactive);
    h->setStretchLastSection(false);
    h->setSectionsMovable(true);
    h->setFirstSectionMovable(false);
    if (const int rank = h->visualIndex(QueueTableModel::RankColumn); rank != 0)
        h->moveSection(rank, 0);
}

void QueuePanel::saveColumns()
{
    if (_settingsFile.isEmpty() || !_columnsByUser)
        return;
    QSettings settings(_settingsFile, QSettings::IniFormat);
    settings.setValue(kColumnsKey, _table->horizontalHeader()->saveState());
    settings.setValue(kColumnsCountKey, int(QueueTableModel::ColumnCount));
    settings.sync();
}

void QueuePanel::resetColumns()
{
    _columnsSave->stop();
    _columnsByUser = false;
    if (!_settingsFile.isEmpty()) {
        // Or the old layout would come back at the next start.
        QSettings settings(_settingsFile, QSettings::IniFormat);
        settings.remove(kColumnsKey);
        settings.remove(kColumnsCountKey);
        settings.sync();
    }
    QHeaderView *h = _table->horizontalHeader();
    {
        const QScopedValueRollback<bool> laying(_layingColumns, true);
        for (int col = 0; col < QueueTableModel::ColumnCount; ++col)
            if (const int at = h->visualIndex(col); at != col)
                h->moveSection(at, col);
    }
    defaultColumnWidths();
    fitColumns();
}

void QueuePanel::showHeaderMenu(const QPoint &pos)
{
    const auto hold = holdShutdown();
    QMenu menu(this);
    QAction *added = menu.addAction(
        _model->headerData(QueueTableModel::AddedColumn, Qt::Horizontal, Qt::DisplayRole)
            .toString());
    added->setCheckable(true);
    added->setChecked(!_table->isColumnHidden(QueueTableModel::AddedColumn));
    menu.addSeparator();
    QAction *reset = menu.addAction(tr("Reset columns"));
    reset->setEnabled(_columnsByUser);
    QAction *chosen = menu.exec(_table->horizontalHeader()->mapToGlobal(pos));
    if (chosen == reset)
        resetColumns();
    if (chosen != added)
        return;
    {
        const QScopedValueRollback<bool> laying(_layingColumns, true);
        _table->setColumnHidden(QueueTableModel::AddedColumn, !added->isChecked());
    }
    fitColumns(); // before the columns are the user's
    _columnsByUser = true;
    _columnsSave->start();
}

QueuePanel::~QueuePanel()
{
    // Sized or moved in the last half second: closing must not lose it.
    if (_columnsSave && _columnsSave->isActive())
        saveColumns();
}

bool QueuePanel::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == _table->viewport() && event->type() == QEvent::Resize)
        fitColumns();
    return QFrame::eventFilter(watched, event);
}

// --- selection and state ---------------------------------------------------------------------

QList<qint64> QueuePanel::selectedPostIds() const
{
    QList<qint64> ids;
    const QModelIndexList rows = _table->selectionModel()->selectedRows();
    QList<int> sorted;
    for (const QModelIndex &idx : rows)
        sorted << idx.row();
    std::sort(sorted.begin(), sorted.end());
    for (int row : sorted)
        if (!_table->isRowHidden(row) // Ctrl+A selects them too (review 107.1)
            && !isFoldHead(row) && !_dropped.contains(_model->postIdAt(row)))
            ids << _model->postIdAt(row);
    return ids;
}

void QueuePanel::selectPosts(const QList<qint64> &postIds)
{
    // Asked for by name: the folded runs holding any are shown first (C7b.5).
    QList<qint64> heads;
    for (auto it = _folds.cbegin(); it != _folds.cend(); ++it)
        for (qint64 id : postIds)
            if (it->ids.contains(id)) {
                heads << it.key();
                break;
            }
    for (qint64 head : std::as_const(heads))
        for (qint64 id : _folds.value(head).ids)
            _unfolded.insert(id);
    if (!heads.isEmpty())
        applyFilter();
    _dropped.clear(); // asked for by name: a fresh selection
    QItemSelection selection;
    for (qint64 id : postIds) {
        const int row = _model->rowOf(id);
        if (row >= 0)
            selection.select(_model->index(row, 0),
                             _model->index(row, QueueTableModel::ColumnCount - 1));
    }
    _table->selectionModel()->select(selection, QItemSelectionModel::ClearAndSelect);
}

QString QueuePanel::lastMessage() const
{
    return _message->text();
}

void QueuePanel::updateActions()
{
    // While the context menu is open, its actions say what they do to its
    // targets, not to a selection changed meanwhile (review 101.2).
    const Targets on = targets();
    const QList<qint64> &ids = on.ids;
    const QueueEntry *one = ids.size() == 1 ? _queue->find(ids.first()) : nullptr;
    const bool held = one && one->held;
    // On the post a "post now" waits for, Post now cancels it (review 158).
    const bool cancels = !on.intentId.isEmpty();
    _actions[Command::PostNow]->setText(cancels ? tr("Cancel “Post now”") : tr("Post now"));
    _actions[Command::Hold]->setText(held ? tr("Release") : tr("Hold"));
    _actions[Command::Edit]->setText(one && _tabShown && _tabShown(one->postId) ? tr("Go to tab")
                                                                                : tr("Open"));
    // What refuses each command, said in its tooltip (sequence 100.6).
    const QString none = ids.isEmpty() ? tr("Select a post first") : QString();
    const QString single = ids.size() > 1 ? tr("One post at a time") : none;
    const auto refused = [this, &ids, &none, &single](Action a, bool onePost = false) {
        const QString first = onePost ? single : none;
        return first.isEmpty() ? refusal(a, ids) : first;
    };
    const PostNowIntent &intent = _queue->intent();
    const bool switches = intent.state == PostNowIntent::State::Switching;
    const bool switching = intent.intentId == on.intentId && switches;
    // One "post now" at a time: another post's waits until that one is
    // cancelled or done, never asked about then refused (plan §3, 173.3);
    // once it switches, it can no longer be cancelled (174.2).
    const QString another = cancels || intent.isNull()
        ? QString()
        : refusalText(switches ? QStringLiteral("intent_switching")
                               : QStringLiteral("intent_exists"));
    QHash<Command, QString> why{
        { Command::PostNow,
          cancels ? (switching ? refusalText(QStringLiteral("intent_switching")) : QString())
              : !single.isEmpty()  ? single
              : !another.isEmpty() ? another
                                   : refused(Action::PostNow, true) },
        { Command::PostNext, refused(Action::PostNext) },
        { Command::Hold, refused(held ? Action::Release : Action::Hold) },
        { Command::Edit, single }, // opening is always possible
        { Command::Duplicate, refused(Action::Duplicate, true) },
        { Command::Remove, refused(Action::Remove) },
        { Command::Resolve,
          refused(one ? _queue->tryAgainAction(one->postId) : Action::Revalidate, true) },
        { Command::OpenNzbFolder, single },
        { Command::AddFiles, QString() },
    };
    for (Command c : { Command::Top, Command::Up, Command::Down, Command::Bottom })
        why.insert(c, refused(Action::Move));
    if (one && why.value(Command::OpenNzbFolder).isEmpty())
        nzbFolderOf(one->postId, &why[Command::OpenNzbFolder]);
    // The posts not restored run nothing, nor move: only their lot's own
    // commands apply, and their NZB folder opens (lot C7b.3). Nothing acts on
    // the other instances' posts (C7b.4).
    if (!showsSession())
        for (auto it = why.begin(); it != why.end(); ++it)
            if (it.key() != Command::AddFiles
                && (_foreignShown || it.key() != Command::OpenNzbFolder))
                it.value() = _foreignShown ? tr("Other instances' posts are only shown")
                                           : tr("Not restored: restore their lot first");
    for (auto it = why.cbegin(); it != why.cend(); ++it)
        setCommandState(it.key(), it.value());
    const QList<Command> moves{ Command::Top, Command::Up, Command::Down, Command::Bottom };
    _moveButton->setEnabled(std::any_of(moves.cbegin(), moves.cend(), [this](Command c) {
        return _actions[c]->isEnabled();
    }));
    const QString still = why.value(Command::Top);
    _moveButton->setToolTip(still.isEmpty() ? tr("Move") : tr("Move") + QLatin1Char('\n') + still);
}

void QueuePanel::setCommandState(Command command, const QString &refused)
{
    QAction *action = _actions[command];
    action->setEnabled(refused.isEmpty() && !_unavailable.contains(command));
    const QKeySequence key = _keys.value(command);
    const QString tip = key.isEmpty()
        ? action->text()
        : QStringLiteral("%1 (%2)").arg(action->text(), key.toString(QKeySequence::NativeText));
    action->setToolTip(refused.isEmpty() ? tip : QStringLiteral("%1\n%2").arg(tip, refused));
}

QString QueuePanel::refusal(Action action, const QList<qint64> &ids) const
{
    for (qint64 id : ids) {
        const Capability capability = _queue->capabilityOf(action, id);
        if (capability.allowed)
            continue;
        const QString why = refusalText(capability.reason);
        const QueueEntry *entry = _queue->find(id);
        return ids.size() > 1 && entry ? tr("%1 (“%2”)").arg(why, entry->name) : why;
    }
    return {};
}

QString QueuePanel::nzbFolderOf(qint64 postId, QString *why) const
{
    const QueueEntry *entry = _queue->find(postId);
    const QString nzb = entry ? entry->options.job.nzbFilePath : QString();
    const QFileInfo folder(nzb.isEmpty() ? QString() : QFileInfo(nzb).absolutePath());
    if (nzb.isEmpty() || !folder.isDir()) {
        if (why)
            *why = nzb.isEmpty() ? tr("No NZB file for this post")
                                 : tr("The NZB folder does not exist yet");
        return {};
    }
    return folder.absoluteFilePath();
}

void QueuePanel::setTabShown(std::function<bool(qint64)> shown)
{
    _tabShown = std::move(shown);
    updateActions();
}

void QueuePanel::activate()
{
    trigger(_actions[Command::Resolve]->isEnabled() ? Command::Resolve : Command::Edit);
}

void QueuePanel::setUnavailable(const QList<Command> &commands)
{
    if (commands.contains(Command::PostNow)) // nor its row's link
        _delegate->setCancelLinks(false);
    for (Command c : commands) {
        _unavailable.insert(c);
        _actions[c]->setVisible(false);
        _actions[c]->setEnabled(false);
        for (QToolButton *button : std::as_const(_barButtons))
            if (button->defaultAction() == _actions[c])
                button->hide();
    }
    if (commands.contains(Command::AddFiles))
        _addButton->hide();
    if (commands.contains(Command::Resolve))
        _delegate->setResolveLinks(false);
    if (commands.contains(Command::Up))
        _moveButton->hide();
    applyFilter(); // the drop policy follows the commands offered too
    updateActions();
}

void QueuePanel::buildFooter(QBoxLayout *box)
{
    auto *row = new QHBoxLayout;
    row->setSpacing(12);
    _footer = looksAs("small", this);
    _footer->setObjectName(QStringLiteral("queueFooter"));
    row->addWidget(_footer);
    // What a command or a drag has to say: under the table, which stays
    // where it is while rows are dragged over it.
    _message = looksAs("small", this);
    _message->setObjectName(QStringLiteral("queueMessage"));
    _message->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    _message->setWordWrap(true);
    row->addWidget(_message, 1);
    box->addLayout(row);
    // The time left follows what the executor measures, at most once a
    // second; nothing measured, nothing to work out (reviews 192, 194.1).
    _etaTimer = new QTimer(this);
    _etaTimer->setObjectName(QStringLiteral("queueEtaTimer"));
    _etaTimer->setSingleShot(true);
    _etaTimer->setInterval(1000);
    connect(_etaTimer, &QTimer::timeout, this, [this] { updateEta(_queue->snapshot()); });
    connect(_model, &QueueTableModel::measured, this, [this] {
        if (!_etaTimer->isActive())
            _etaTimer->start();
    });
}

void QueuePanel::updateFooter()
{
    int blocked = 0;
    qint64 remaining = 0, temp = 0;
    const QList<QueueEntry> entries = _queue->snapshot();
    for (const QueueEntry &e : entries) {
        blocked += e.blocked.isBlocked() ? 1 : 0;
        remaining += e.sourceBytes;
        temp += e.retainedBytes();
    }
    _countsText = entries.isEmpty()
        ? tr("No post")
        : tr("%1 posts · %2").arg(entries.size()).arg(QueueTableModel::sizeText(remaining));
    _footer->setText(temp > 0 ? tr("%1 of temporary files").arg(QueueTableModel::sizeText(temp))
                              : QString());
    updateEta(entries);
    emit countsChanged(static_cast<int>(entries.size()), blocked);
}

void QueuePanel::updateEta(const QList<QueueEntry> &session)
{
    const QueueEta::Total total = _model->queueLeft(session);
    // Worked out once, read by the page and the bottom bar alike.
    const QString eta = total.work ? QueueEta::text(total.seconds) : QString();
    _counts->setText(eta.isEmpty() ? _countsText
                                   : _countsText + QStringLiteral(" · ") + tr("%1 left").arg(eta));
    if (eta == _etaText)
        return;
    _etaText = eta;
    emit etaChanged(_etaText);
}

void QueuePanel::report(const QueueCommandResult &result)
{
    _message->setText(result.ok() ? QString() : commandError(result));
}

std::shared_ptr<void> QueuePanel::holdShutdown() const
{
    return _guard ? _guard() : nullptr;
}

bool QueuePanel::confirm(const QString &title, const QString &text) const
{
    const auto hold = holdShutdown();
    return QMessageBox::question(const_cast<QueuePanel *>(this),
                                 title,
                                 text,
                                 QMessageBox::Yes | QMessageBox::Cancel,
                                 QMessageBox::Yes)
        == QMessageBox::Yes;
}

// --- commands ----------------------------------------------------------------------------------

QueuePanel::Targets QueuePanel::targets() const
{
    return _pinned ? *_pinned : captured(selectedPostIds());
}

QueuePanel::Targets QueuePanel::captured(const QList<qint64> &ids) const
{
    // The stage the table shows, not the engine's: a preparation that began
    // before the table caught up was never shown (review 103.1).
    Targets on{ ids, _model->shownView(), {}, {} };
    for (qint64 id : ids)
        if (const QueueEntry *e = _model->entryAt(_model->rowOf(id)))
            on.stages.insert(id, { e->lifecycle, e->runId });
    const PostNowIntent &intent = _model->shownIntent();
    if (ids.size() == 1 && !intent.isNull() && intent.targetPostId == ids.first())
        on.intentId = intent.intentId;
    return on;
}

bool QueuePanel::stillAsShown(const Targets &on)
{
    // A post that started, ran again or changed (blocked, edited) meanwhile
    // would not be acted upon as shown: holding it would interrupt it,
    // removing it would stop it (reviews 101.1, 102.1, 104.1). One gone is
    // said here too, Resolve having no queue command to say it (105.1).
    for (qint64 id : on.ids) {
        const QueueEntry *e = _queue->find(id);
        if (e && !stillInView(id))
            return false;
        if (!e) {
            _message->setText(
                tr("One of these posts left the queue meanwhile: nothing was changed."));
            return false;
        }
        if ((on.stages.value(id) != qMakePair(e->lifecycle, e->runId)
             || on.seen.recipeRevisions.value(id, ~quint64(0)) != e->recipeRevision)) {
            _message->setText(
                tr("One of these posts started or changed meanwhile: nothing was done."));
            return false;
        }
    }
    return true;
}

bool QueuePanel::stillInView(qint64 postId)
{
    const int row = _model->rowOf(postId);
    if (row >= 0 && (isFoldHead(row) || _folded.contains(postId))) { // 139.1, 140.2
        _message->setText(tr("One of these posts was folded meanwhile: nothing was done."));
        return false;
    }
    if (row >= 0 && _table->isRowHidden(row)) { // filtered out meanwhile (C7b.2, 107.3)
        _message->setText(tr("One of these posts is hidden by the filter: nothing was done."));
        return false;
    }
    return true;
}

void QueuePanel::trigger(Command command)
{
    if (command == Command::AddFiles) { // acts on no selected post (104.2)
        emit addFilesRequested({});
        return;
    }
    const Targets on = targets();
    // Open changes nothing: it shows the post as it is now, whatever the
    // table showed a moment ago.
    if (command == Command::Edit) {
        if (on.ids.size() == 1 && _actions[Command::Edit]->isEnabled()
            && stillInView(on.ids.first()))
            emit editRequested(on.ids.first());
        return;
    }
    if (command == Command::OpenNzbFolder) { // nothing changes either
        openNzbFolder(on);
        return;
    }
    // The "post now" it was shown for, at whatever stage its post is now: one
    // prepared meanwhile is still cancelled (review 158).
    if (command == Command::PostNow && !on.intentId.isEmpty()) {
        cancelPostNow(on);
        return;
    }
    const QList<qint64> &ids = on.ids;
    const QueueView &seen = on.seen;
    if (!stillAsShown(on)) // a menu left open while one of them started
        return;
    switch (command) {
    case Command::PostNow: postNow(on); return;
    case Command::PostNext: report(_queue->postNext(ids, seen)); return;
    case Command::Top: report(_queue->moveToEdge(ids, Edge::Top, seen)); return;
    case Command::Bottom: report(_queue->moveToEdge(ids, Edge::Bottom, seen)); return;
    case Command::Up: moveBy(-1); return;
    case Command::Down: moveBy(+1); return;
    case Command::Hold: toggleHold(); return;
    case Command::Remove: removeSelected(); return;
    case Command::Duplicate:
        if (ids.size() == 1)
            report(_queue->duplicate(ids.first(), seen));
        return;
    case Command::Edit: return; // handled above
    case Command::Resolve:
        if (ids.size() == 1 && _actions[Command::Resolve]->isEnabled())
            emit resolveRequested(ids.first(), seen);
        return;
    case Command::OpenNzbFolder:
    case Command::AddFiles: return; // handled above
    }
}

void QueuePanel::openNzbFolder(const Targets &on)
{
    // Checked as things are now, the menu having been open a while: the post
    // still in the list shown, its folder still there (review 158).
    if (on.ids.size() != 1 || !_actions[Command::OpenNzbFolder]->isEnabled())
        return;
    const qint64 id = on.ids.first();
    const int row = _model->rowOf(id);
    if (_foreignShown || on.seen.domain != _model->domain() || row < 0) {
        _message->setText(tr("This post left the list meanwhile: nothing was opened."));
        return;
    }
    if (!stillInView(id)) // as for Open (review 161.2)
        return;
    QString why;
    const QString folder = nzbFolderOf(id, &why);
    if (folder.isEmpty()) {
        _message->setText(tr("%1: nothing was opened.").arg(why));
        return;
    }
    _message->clear();
    QDesktopServices::openUrl(QUrl::fromLocalFile(folder));
}

//! The place in the queue of rows dropped at @p targetRow: the drop row
//! counts the moving rows, PostQueue counts without them. A drag's hover and
//! its drop both go through it (lot C7b.6c, design 158 Q4).
int QueuePanel::dropIndex(const QList<qint64> &ids, int targetRow) const
{
    int target = targetRow;
    for (qint64 id : ids) {
        const int row = _model->rowOf(id);
        if (row >= 0 && row < targetRow)
            --target;
    }
    return std::max(0, target);
}

void QueuePanel::moveTo(const QList<qint64> &ids, int targetRow, const QueueView &seen)
{
    report(_queue->move(ids, dropIndex(ids, targetRow), seen));
}

namespace
{
//! A drop that would not take the place its drag said (reviews 185.3, 186).
QString rowsMoved()
{
    return QueuePanel::tr("The rows moved under the pointer: nothing was moved.");
}
} // namespace

//! Whether posts dragged may drop at @p row, asked by Qt at the row its drop
//! takes, while it hovers and when it drops: by the move's own rule. Allowed,
//! "N posts → position R" where the first of them goes; refused, the move's
//! reason (before_active, intent_pending, stale_view...), said by the pointer
//! while it hovers, in the message line once dropped (review 184). Dropped,
//! only at the row the drag said (185.3).
bool QueuePanel::checkDrop(const QList<qint64> &ids, int row, const QueueView &seen)
{
    const PostQueue::MovePlan plan = _queue->planMove(ids, dropIndex(ids, row), seen);
    forgetDrop();
    _dropHintRow = row;
    if (_dropSaid >= 0 && row != _dropSaid) {
        _dropRefusal = rowsMoved();
        return false;
    }
    if (!plan.error.isEmpty()) {
        _dropRefusal = commandError(QueueCommandResult::rejected(plan.error));
        return false;
    }
    const int position = plan.index + 1;
    _dropHint = plan.moving.size() == 1
        ? tr("1 post → position %1").arg(position)
        : tr("%1 posts → position %2").arg(plan.moving.size()).arg(position);
    return true;
}

//! Posts dragged within the table: Qt asks the model where they may drop,
//! the model asks checkDrop(), the table says what it left (lot C7b.6c).
void QueuePanel::wireDragHints()
{
    auto *view = static_cast<QueueTableView *>(_table);
    view->dropHint = [this](int *row, bool offered) {
        *row = _dropHintRow;
        return offered ? _dropHint : _dropRefusal;
    };
    view->forgetMove = [this] {
        forgetDrop();
        _dropSaid = -1;
        _dropAnswered = false;
    };
    view->dropping = [this](int row) {
        forgetDrop();
        _dropSaid = row;
    };
    // A place shown, and the panel never asked to move them there: Qt
    // weighed the drop elsewhere than the drag (reviews 185.3 to 187).
    view->dropRefused = [this](int said) {
        QString why = _dropRefusal;
        if (why.isEmpty() && said >= 0 && !_dropAnswered)
            why = rowsMoved();
        if (!why.isEmpty())
            _message->setText(why);
    };
    _model->setDropCheck([this](const QList<qint64> &ids, int row, const QueueView &seen) {
        return checkDrop(ids, row, seen);
    });
    // The queue refreshed under a still pointer: the drag is weighed again
    // there, once the panel took the change in (review 180.2).
    const auto reweigh = [view] { view->reweighDrag(); };
    // Not for a tick: a percentage moves no place (lot C7b.7c).
    connect(_model,
            &QAbstractItemModel::dataChanged,
            view,
            [view](const QModelIndex &, const QModelIndex &, const QList<int> &roles) {
        if (!QueueTableModel::isLiveOnly(roles))
            view->reweighDrag();
    },
            Qt::QueuedConnection);
    connect(_model, &QAbstractItemModel::modelReset, view, reweigh, Qt::QueuedConnection);
    connect(_model, &QueueTableModel::rowsShifted, view, reweigh, Qt::QueuedConnection);
}

//! What a drag's last move found goes with its next move, or its end.
void QueuePanel::forgetDrop()
{
    _dropHint.clear();
    _dropRefusal.clear();
    _dropHintRow = -1;
}

QString QueuePanel::dragHint() const
{
    return static_cast<const QueueTableView *>(_table)->hint();
}

void QueuePanel::moveBy(int delta)
{
    const Targets on = targets();
    const QList<qint64> &ids = on.ids;
    if (ids.isEmpty())
        return;
    // A folded run counts as one row: stepped over whole, its posts never
    // swapped one by one with what moves past them (plan §4.3, lot C7b.5).
    const auto runOf = [this](int row) -> const Fold * {
        if (row < 0 || row >= _model->rowCount())
            return nullptr;
        const qint64 id = _model->postIdAt(row);
        for (auto it = _folds.cbegin(); it != _folds.cend(); ++it)
            if (it->ids.contains(id))
                return &it.value();
        return nullptr;
    };
    if (delta < 0) {
        int target = std::max(0, _model->rowOf(ids.first()) - 1);
        if (const Fold *run = runOf(target))
            target = _model->rowOf(run->ids.first());
        moveTo(ids, target, on.seen);
        return;
    }
    const int last = _model->rowOf(ids.last());
    if (last + 1 >= _model->rowCount())
        return;
    int over = last + 1; // the row stepped over
    if (const Fold *run = runOf(over))
        over = _model->rowOf(run->ids.last());
    moveTo(ids, over + 1, on.seen);
}

void QueuePanel::toggleHold()
{
    const Targets on = targets();
    if (on.ids.isEmpty())
        return;
    const QueueEntry *first = _queue->find(on.ids.first());
    report(_queue->setHeld(on.ids, !(first && first->held), on.seen));
}

void QueuePanel::removeSelected()
{
    // What the question names is what is removed, as shown then: a post that
    // changed while it was open is refused, never taken unseen (C7b.1).
    const Targets on = targets();
    const QList<qint64> &ids = on.ids;
    if (ids.isEmpty())
        return;
    bool ask = ids.size() > 10;
    for (qint64 id : ids)
        ask = ask || _queue->capabilityOf(Action::Remove, id).needsConfirmation;
    const QStringList facts = ask ? removalFacts(ids) : QStringList();
    if (ask && !confirmRemoval(ids, facts))
        return;
    // One that started while asked would be stopped, which it never said (101.1).
    if (!stillAsShown(on))
        return;
    // Said true when asked, no longer: a transfer that started sending meanwhile
    // keeps for its resume what the question said deleted (review 163.1).
    if (ask && removalFacts(ids) != facts) {
        _message->setText(tr("What removing them does changed meanwhile: nothing was done."));
        return;
    }
    report(_queue->remove(ids, RemovePolicy::Default, on.seen));
}

bool QueuePanel::confirmRemoval(const QList<qint64> &ids, QStringList facts)
{
    const QueueEntry *one = ids.size() == 1 ? _queue->find(ids.first()) : nullptr;
    const auto hold = holdShutdown();
    QMessageBox box(QMessageBox::Question,
                    tr("Remove from the queue"),
                    one ? tr("Remove “%1” from the queue?").arg(one->name)
                        : tr("Remove %1 posts from the queue?").arg(ids.size()),
                    QMessageBox::Yes | QMessageBox::Cancel,
                    this);
    box.button(QMessageBox::Yes)->setText(tr("Remove"));
    for (QString &fact : facts)
        fact.prepend(QStringLiteral("• "));
    box.setInformativeText(facts.join(QLatin1Char('\n')));
    showPlainText(box);
    return box.exec() == QMessageBox::Yes;
}

QStringList QueuePanel::removalFacts(const QList<qint64> &ids) const
{
    struct Sets
    {
        qint64 bytes = 0;
        bool unknown = false; //!< one of them has no size recorded
        bool any = false;
        void add(const ArtifactSetRef &set)
        {
            any = true;
            bytes += std::max<qint64>(0, set.bytes);
            unknown = unknown || set.bytes <= 0;
        }
    };
    Sets deleted, keptByOption, keptForResume;
    QStringList facts, resumable;
    for (qint64 id : ids) {
        const QueueEntry *e = _queue->find(id);
        if (!e)
            continue;
        if (e->lifecycle == Lifecycle::Posting)
            facts << tr("Sending “%1” stops.").arg(e->name);
        else if (e->lifecycle == Lifecycle::Preparing)
            facts << tr("Preparing “%1” stops.").arg(e->name);
        // Its manifest engaged: its sets stay for the resume, unless keepRar
        // keeps them anyway; sets let go of earlier are kept by keepRar. The
        // others go only once proven ngPost's (PreparationRecovery, 163.2).
        const bool resumes = _model->resumable(*e);
        if (resumes)
            resumable << e->name;
        for (const ArtifactSetRef &set : e->retainedSets)
            keptByOption.add(set);
        if (!e->artifacts.isNull())
            (e->options.job.keepRar ? keptByOption
                 : resumes          ? keptForResume
                                    : deleted)
                .add(e->artifacts);
    }
    // What is kept, never a promise: History › Resume leaves out a post
    // whose files changed meanwhile (ResumePlanner, review 165.2).
    if (resumable.size() == 1)
        facts << tr("“%1” keeps its confirmed articles: resumed later, it does not send them "
                    "again (History › Resume, while its files are unchanged).")
                     .arg(resumable.first());
    else if (!resumable.isEmpty())
        facts << tr("Posts that keep their confirmed articles, never sent again on a resume "
                    "(History › Resume, while their files are unchanged): %1")
                     .arg(resumable.size());
    const auto size = [](const Sets &sets) {
        if (!sets.unknown)
            return QueueTableModel::sizeText(sets.bytes);
        return sets.bytes > 0 ? tr("at least %1").arg(QueueTableModel::sizeText(sets.bytes))
                              : tr("size unknown");
    };
    if (deleted.any)
        facts << tr("Archives to delete, if still recognized as ngPost's: %1").arg(size(deleted));
    if (keptForResume.any)
        facts << tr("Archives kept for the resume: %1").arg(size(keptForResume));
    if (keptByOption.any)
        facts << tr("Archives kept (Keep Archives): %1").arg(size(keptByOption));
    return facts;
}

void QueuePanel::postNow(const Targets &on)
{
    const QList<qint64> &ids = on.ids;
    if (ids.size() != 1)
        return;
    const QueueEntry *target = _queue->find(ids.first());
    const QueueEntry *active = _queue->activeEntry();
    const PostNowIntent &pending = _queue->intent();
    if (!pending.isNull() && pending.targetPostId != ids.first()) {
        // Never asked, then refused as PostQueue::postNow would (173.3, 174.2).
        const bool switching = pending.state == PostNowIntent::State::Switching;
        report(QueueCommandResult::rejected(switching ? QStringLiteral("intent_switching")
                                                      : QStringLiteral("intent_exists")));
        return;
    }
    if (target && active && active->lifecycle == Lifecycle::Posting && asksPostNow()) {
        // The box runs an event loop: the post it says is set aside is named
        // here, and checked again once it is answered (review 66d.8).
        const qint64 announcedId = active->postId;
        const QString announcedRun = active->runId;
        const qint64 announcedStop = preparationStoppedFor(*target); // 178.1
        const auto hold = holdShutdown();
        const PostNowQuestion question = postNowQuestion(*target, *active);
        QMessageBox box(QMessageBox::Question,
                        tr("Post now?"),
                        question.text,
                        QMessageBox::Yes | QMessageBox::Cancel,
                        this);
        box.setObjectName(QStringLiteral("queuePostNowBox")); // macOS shows no title
        box.button(QMessageBox::Yes)->setText(tr("Post now"));
        box.setInformativeText(question.facts.join(QLatin1Char('\n')));
        showPlainText(box);
        auto *dontAsk = new QCheckBox(tr("Don't ask again"), &box);
        box.setCheckBox(dontAsk);
        if (box.exec() != QMessageBox::Yes)
            return;
        // Its target first: one that started while asked is refused, never
        // asked about again against itself (review 103.2).
        if (!stillAsShown(on))
            return;
        const QueueEntry *now = _queue->activeEntry();
        const QueueEntry *still = _queue->find(ids.first());
        if ((now && now->lifecycle == Lifecycle::Posting
             && (now->postId != announcedId || now->runId != announcedRun))
            || (still && preparationStoppedFor(*still) != announcedStop)) {
            // Another post is being sent now, or another preparation would
            // stop for it (review 178.1): asked about that, against the queue
            // as it is shown when asked again.
            postNow(captured(ids));
            return;
        }
        if (dontAsk->isChecked())
            setAsksPostNow(false);
    }
    report(_queue->postNow(ids.first(), on.seen, false));
}

bool QueuePanel::asksPostNow() const
{
    // Never QSettings(): ngPost names no organization, and Windows then
    // keeps nothing (the question came back every time).
    if (_settingsFile.isEmpty())
        return _asksPostNow;
    return QSettings(_settingsFile, QSettings::IniFormat)
        .value(QLatin1String(kConfirmPostNowKey), true)
        .toBool();
}

void QueuePanel::setAsksPostNow(bool asks)
{
    _asksPostNow = asks;
    if (_settingsFile.isEmpty())
        return;
    QSettings settings(_settingsFile, QSettings::IniFormat);
    settings.setValue(QLatin1String(kConfirmPostNowKey), asks);
    settings.sync(); // kept now, not when ngPost is closed
    emit asksPostNowSaved(settings.status() == QSettings::NoError);
}

QueuePanel::PostNowQuestion QueuePanel::postNowQuestion(const QueueEntry &target,
                                                        const QueueEntry &active) const
{
    PostNowQuestion question;
    QString why;
    const VpnEffect vpn = _postNowVpn ? _postNowVpn(&why) : VpnEffect::None;
    // Its target moves up at once; the post being sent is set aside when the
    // switch comes, which the facts below may hold back or call off: its
    // target's preparation, the queue's pause, the scheduler's VPN check, a
    // resumed post with nothing left to send (reviews 165.3, 166.3, 167.2,
    // 167.3, 170.2).
    question.text = tr("“%1” goes right after the post being sent. When the switch comes, “%2” "
                       "is set aside and comes back in 2nd place: it resumes later without "
                       "sending its confirmed articles again.")
                        .arg(target.name, active.name);
    // Measured for the attempt being sent: never a figure of an earlier one.
    const int percent = _model->transferPercent(active);
    if (percent >= 0)
        question.facts << tr("Upload progress of “%1”: %2 %")
                              .arg(active.name, QString::number(percent)); // one pass (169.3)
    // Whether the post being sent goes on meanwhile is not said: a pause or
    // the VPN may hold it (168.2, 170.2).
    if (!target.isReady()) {
        question.facts
            << tr("“%1” is prepared first: the switch waits until it is ready.").arg(target.name);
        // Its preparation takes the place of another's, which starts over:
        // the scheduler does it before looking at the pause or the VPN
        // (review 172.1).
        const qint64 stopped = preparationStoppedFor(target);
        if (const QueueEntry *preparing = stopped ? _queue->find(stopped) : nullptr)
            question.facts << tr("If there is room for “%1”, the preparation of “%2” stops for it "
                                 "and starts over later.")
                                  .arg(target.name, preparing->name);
    }
    if (vpn != VpnEffect::None)
        question.facts << vpnFact(vpn, why, target);
    if (_queue->isPaused())
        question.facts << tr("The queue is paused: the switch waits for it to resume.");
    // Finalized beside the transfer, never by interrupting it (C6.5d), which
    // may fail or wait (172.3, 173.2).
    if (target.transferManifestEngaged)
        question.facts << tr("“%1” resumes a post: if all its articles are already confirmed, no "
                             "switch comes: ngPost tries to write its NZB from its history beside "
                             "the post being sent, which is not set aside.")
                              .arg(target.name);
    return question;
}

//! The post whose preparation a "post now" towards @p target stops if there
//! is room for it: the one being prepared while the target still has to be
//! (QueueScheduler, review 172.1); 0 for none.
qint64 QueuePanel::preparationStoppedFor(const QueueEntry &target) const
{
    if (target.isReady())
        return 0;
    const QueueEntry *preparing = _queue->entryInSlot(Slot::Preparation);
    return preparing && preparing->postId != target.postId
            && preparing->lifecycle == Lifecycle::Preparing
        ? preparing->postId
        : 0;
}

QString QueuePanel::vpnFact(VpnEffect vpn, const QString &why, const QueueEntry &target) const
{
    // What the VPN is now, then the one thing the switch's own check
    // (VpnManager::preflightJob) settles for sure: a VPN required then and
    // unusable keeps the post being sent. Whether one is required, and if it
    // is started or waited for, may change meanwhile, so neither is promised
    // (reviews 171.2 to 176.2). Said whenever one is or may be required: with
    // none, only a setting the user changes can require one (177.1).
    // Refused, the switch leaves the post being sent where it is (171.1).
    QString now;
    switch (vpn) {
    case VpnEffect::None: return {};
    case VpnEffect::StartsTunnel: now = tr("The VPN is off now."); break;
    case VpnEffect::Ready: now = tr("The VPN is ready now."); break;
    case VpnEffect::NotRequired: now = tr("No VPN is required now."); break;
    case VpnEffect::Waits: now = tr("The VPN is not ready now."); break;
    case VpnEffect::Blocked: now = tr("The VPN cannot be used now (%1).").arg(why); break;
    }
    return now + QLatin1Char(' ')
        + tr("When the switch comes, ngPost checks the VPN again: if one is required then and "
             "cannot be used, “%1” stays in 2nd place, where it may be prepared, and the post "
             "being sent keeps its place; otherwise, the VPN may be waited for or started "
             "before “%1” is sent.")
              .arg(target.name);
}

bool QueuePanel::cancelPostNow(const Targets &on)
{
    // The one it was shown for, frozen with it: one replaced or gone is said,
    // never another cancelled (review 158).
    if (on.ids.size() != 1 || !stillInView(on.ids.first()))
        return false;
    const QueueCommandResult result = _queue->cancelPostNow(on.intentId);
    if (result.ok())
        _message->setText(tr("“Post now” cancelled: the post being sent keeps its place."));
    else if (result.errorCode == QLatin1String("stale_view"))
        _message->setText(tr("That “Post now” was over meanwhile: nothing was cancelled."));
    else
        report(result);
    return result.ok();
}

void QueuePanel::showContextMenu(const QPoint &pos)
{
    // From the keyboard: at the current row, the selection kept. From the
    // mouse: on the row under it, selected alone unless it is selected
    // already; on no row, what needs no post (review 158 Q2).
    const bool byKeyboard = static_cast<QueueTableView *>(_table)->menuByKeyboard();
    const QModelIndex at = byKeyboard ? _table->currentIndex() : _table->indexAt(pos);
    const QPoint global = _table->viewport()->mapToGlobal(
        byKeyboard && at.isValid() ? _table->visualRect(at).center() : pos);
    // A folded run's row: show its posts, or show and select them, the only
    // things done to a run as a whole (plan §4.3, sequence 100.5).
    if (at.isValid() && isFoldHead(at.row())) {
        showFoldMenu(_folds.value(_model->postIdAt(at.row())).ids, global);
        return;
    }
    if (!byKeyboard && at.isValid() && !selectedPostIds().contains(_model->postIdAt(at.row()))) {
        selectPosts({ _model->postIdAt(at.row()) });
        _table->selectionModel()->setCurrentIndex(at, QItemSelectionModel::NoUpdate);
    }
    QMenu menu(this);
    menu.installEventFilter(new RepeatsIgnored(&menu));
    menu.setToolTipsVisible(true); // why a command is greyed out
    const auto hold = holdShutdown();
    if ((!byKeyboard && !at.isValid()) || selectedPostIds().isEmpty()) {
        if (_unavailable.contains(Command::AddFiles))
            return;
        menu.addAction(_actions[Command::AddFiles]);
        menu.exec(global);
        return;
    }
    // Its commands act on what it was opened on, as shown then (C7b.1), and
    // say what they do to it now: the post's tab, its NZB folder.
    _pinned = targets();
    const auto unpin = qScopeGuard([this] {
        _pinned.reset();
        updateActions(); // the selection's again
    });
    updateActions();
    menu.addAction(_actions[Command::PostNow]);
    menu.addAction(_actions[Command::PostNext]);
    menu.addSeparator();
    menu.addAction(_actions[Command::Hold]);
    if (_actions[Command::Resolve]->isEnabled())
        menu.addAction(_actions[Command::Resolve]);
    QMenu *move = menu.addMenu(tr("Move"));
    move->installEventFilter(new RepeatsIgnored(move)); // a menu of its own (142.2)
    move->setToolTipsVisible(true);
    for (Command c : { Command::Top, Command::Up, Command::Down, Command::Bottom })
        move->addAction(_actions[c]);
    menu.addSeparator();
    menu.addAction(_actions[Command::Edit]);
    menu.addAction(_actions[Command::Duplicate]);
    menu.addAction(_actions[Command::OpenNzbFolder]);
    menu.addSeparator();
    menu.addAction(_actions[Command::Remove]);
    menu.exec(global);
}

void QueuePanel::showFoldMenu(const QList<qint64> &run, const QPoint &global)
{
    QMenu menu(this);
    menu.installEventFilter(new RepeatsIgnored(&menu));
    int chosen = 0; // 1 show, 2 show and select
    connect(menu.addAction(tr("Show them")), &QAction::triggered, &menu, [&chosen] { chosen = 1; });
    connect(menu.addAction(tr("Show and select them")), &QAction::triggered, &menu, [&chosen] {
        chosen = 2;
    });
    const auto hold = holdShutdown();
    menu.exec(global);
    if (chosen > 0)
        unfold(run, chosen == 2);
}
