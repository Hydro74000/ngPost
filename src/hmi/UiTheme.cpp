// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The display mode of ngPost's window (see UiTheme.h).
//
//========================================================================

#include "hmi/UiTheme.h"

#include <QAbstractButton>
#include <QAbstractItemView>
#include <QApplication>
#include <QFocusEvent>
#include <QFont>
#include <QFontDatabase>
#include <QFontInfo>
#include <QHash>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPixmap>
#include <QPointer>
#include <QRegularExpression>
#include <QStyle>
#include <QStyleHints>
#include <QVariant>
#include <QWidget>
#include <QtMath>

#include <utility>

namespace uitheme
{
namespace
{

constexpr auto kDressed = "uiDressed";
constexpr auto kLook = "look";
constexpr auto kRing = "kbFocus";
constexpr qreal kDesignFont = 13.0; //!< the text of the design, in pixels
constexpr qreal kFocusRing = 2.0;   //!< around what has the focus, in pixels of the design

//! A style sheet does not see a property change by itself.
void polishAgain(QWidget *widget)
{
    widget->style()->unpolish(widget);
    widget->style()->polish(widget);
    widget->update();
}

//! What every palette of ngPost sets: none of its roles left to the system.
QPalette paletteOf(const Colors &c)
{
    QPalette p;
    p.setColor(QPalette::Window, c.window);
    p.setColor(QPalette::WindowText, c.text);
    p.setColor(QPalette::Base, c.base);
    p.setColor(QPalette::AlternateBase, c.window);
    p.setColor(QPalette::ToolTipBase, c.base);
    p.setColor(QPalette::ToolTipText, c.text);
    p.setColor(QPalette::PlaceholderText, c.mute);
    p.setColor(QPalette::Text, c.text);
    p.setColor(QPalette::Button, c.base);
    p.setColor(QPalette::ButtonText, c.text);
    p.setColor(QPalette::BrightText, c.bad);
    p.setColor(QPalette::Light, c.base.lighter(115));
    p.setColor(QPalette::Midlight, c.window);
    p.setColor(QPalette::Mid, c.line);
    p.setColor(QPalette::Dark, c.control);
    p.setColor(QPalette::Shadow, QColor(0, 0, 0));
    p.setColor(QPalette::Highlight, c.accent);
    p.setColor(QPalette::HighlightedText, QColor(255, 255, 255));
    p.setColor(QPalette::Link, c.link);
    p.setColor(QPalette::LinkVisited, c.link);
    for (const QPalette::ColorRole role :
         { QPalette::WindowText, QPalette::Text, QPalette::ButtonText })
        p.setColor(QPalette::Disabled, role, c.offText);
    p.setColor(QPalette::Disabled, QPalette::Highlight, c.control);
    return p;
}

Mode &asked()
{
    static Mode mode = Mode::Auto;
    return mode;
}

//! What the system uses, as Qt tells it, or as its own palette shows it.
bool systemIsDark()
{
    // Before ngPost has a palette of its own.
    static const bool wasDark = QApplication::palette().color(QPalette::Window).lightness() < 128;
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
    const auto scheme = QGuiApplication::styleHints()->colorScheme();
    if (scheme != Qt::ColorScheme::Unknown)
        return scheme == Qt::ColorScheme::Dark;
#endif
    return wasDark;
}

//! Marks what the keyboard gave the focus to: the style sheet rings it, a
//! click leaves no ring behind.
class FocusRing : public QObject
{
public:
    using QObject::QObject;

    bool eventFilter(QObject *watched, QEvent *event) override
    {
        const QEvent::Type type = event->type();
        if ((type == QEvent::FocusIn || type == QEvent::FocusOut) && watched->isWidgetType()) {
            auto *widget = static_cast<QWidget *>(watched);
            const Qt::FocusReason reason = static_cast<QFocusEvent *>(event)->reason();
            const bool ring = type == QEvent::FocusIn
                && (reason == Qt::TabFocusReason || reason == Qt::BacktabFocusReason
                    || reason == Qt::ShortcutFocusReason);
            if (widget->property(kRing).toBool() != ring
                && (qobject_cast<QAbstractButton *>(widget)
                    || qobject_cast<QAbstractItemView *>(widget))) {
                widget->setProperty(kRing, ring);
                polishAgain(widget);
            }
        }
        return QObject::eventFilter(watched, event);
    }
};

void setApplicationLook(bool dark)
{
    const QPalette palette = paletteOf(colors(dark));
    const bool fusion = QApplication::style()->name().compare(QLatin1String("fusion"),
                                                              Qt::CaseInsensitive)
        == 0;
    if (fusion && QApplication::palette() == palette)
        return;
    if (!fusion)
        QApplication::setStyle(QStringLiteral("Fusion"));
    QApplication::setPalette(palette);
    repolishStyleSheets();
}

//! The style sheet of the design: sizes in its own pixels, colours by name;
//! "rpx" is a padding inside a focus ring.
constexpr auto kDesign = R"(
QWidget { color: @text; }
QMainWindow, QDialog, QMessageBox { background: @window; }
QScrollArea, QScrollArea > QWidget > QWidget, QStackedWidget { background: transparent; border: 0; }
QToolTip { background: @base; color: @text; border: 1px solid @line; padding: 5px 8px;
    font-size: 12px; }
*[look="rail"] { background: @rail; border: 0; border-right: 1px solid @line; }
*[look="bar"] { background: @rail; border: 0; border-top: 1px solid @line; }
*[look="side"] { background: @window; border: 0; border-left: 1px solid @line; }
*[look="column"] { background: @window; border: 0; border-right: 1px solid @line; }
*[look="footer"] { background: @window; border: 0; border-top: 1px solid @line; }
*[look="card"] { background: @base; border: 1px solid @line; border-radius: 8px; }
*[look="note"] { background: @soft; border: 0; border-radius: 6px; }
*[look="drop"] { background: @base; border: 2px dashed @control; border-radius: 10px; }
*[look="dropover"] { background: @soft; border: 2px dashed @accent; border-radius: 10px; }
*[look="line"] { background: @line; border: 0; max-height: 1px; min-height: 1px; }
QStatusBar::item { border: 0; }
QSplitter::handle { background: transparent; }

QLabel[look="h1"] { font-size: 19px; font-weight: 600; }
QLabel[look="h2"] { font-size: 14px; font-weight: 600; }
QLabel[look="mute"] { color: @mute; }
QLabel[look="small"] { color: @mute; font-size: 12px; }
QLabel[look="warn"] { color: @warn; font-size: 12px; }
QLabel[look="error"] { color: @bad; font-size: 12px; }
QLabel[look="chip"] { background: @window; border: 1px solid @line; border-radius: 12px;
    padding: 0px 13px; min-height: 23px; max-height: 23px; font-size: 12px; }
QLabel[look="badge"] { background: @accent; color: #FFFFFF; border-radius: 9px; padding: 0px 6px;
    min-width: 6px; min-height: 18px; max-height: 18px; font-size: 11px; font-weight: 600; }
QLabel[look="smallbadge"] { background: @accent; color: #FFFFFF; border-radius: 7px;
    padding: 0px 4px; min-width: 6px; min-height: 14px; max-height: 14px; font-size: 9px;
    font-weight: 600; }
QLabel:disabled { color: @offText; }

QPushButton { background: @base; border: 1px solid @control; border-radius: 6px;
    padding: 0px 14px; min-height: 30px; }
QPushButton:hover { background: @baseHover; border-color: @controlHover; }
QPushButton:pressed { background: @basePress; }
QPushButton:checked { background: @soft; border-color: @accent; font-weight: 600; }
QPushButton[kbFocus="true"] { border: 2px solid @link; padding: 0px 14rpx; }
QPushButton:disabled { background: @off; color: @offText; border-color: @line; }
QPushButton:default, QPushButton[look="primary"] { background: @accent; border-color: @accent;
    color: #FFFFFF; font-weight: 600; }
QPushButton[look="primary"] { padding: 0px 20px; min-height: 32px; }
QPushButton:default:hover, QPushButton[look="primary"]:hover { background: @accentHover;
    border-color: @accentHover; }
QPushButton:default:pressed, QPushButton[look="primary"]:pressed { background: @accentPress;
    border-color: @accentPress; }
QPushButton:default[kbFocus="true"] { border-color: @text; }
QPushButton[look="primary"][kbFocus="true"] { border-color: @text; padding: 0px 20rpx; }
QPushButton:default:disabled, QPushButton[look="primary"]:disabled { background: @line;
    color: @offText; border-color: @line; }
QPushButton[look="flat"], QPushButton[look="flatarmed"], QPushButton[look="danger"]
    { background: transparent; border: 2px solid transparent; padding: 0px 6px; min-height: 26px; }
QPushButton[look="flat"]:hover, QPushButton[look="flatarmed"]:hover { background: @hover; }
QPushButton[look="flat"]:pressed, QPushButton[look="flatarmed"]:pressed { background: @press; }
QPushButton[look="flat"]:checked { background: @soft; }
QPushButton[look="flat"][kbFocus="true"], QPushButton[look="flatarmed"][kbFocus="true"]
    { border-color: @link; padding: 0px 6px; }
QPushButton[look="flatarmed"] { color: @warn; font-weight: 600; }
QPushButton[look="danger"] { color: @bad; }
QPushButton[look="danger"]:hover { background: @badSoft; }
QPushButton[look="danger"]:pressed { background: @badPress; }
QPushButton[look="danger"][kbFocus="true"] { border-color: @bad; padding: 0px 6px; }
QPushButton[look="flat"]:disabled, QPushButton[look="danger"]:disabled { color: @offText;
    background: transparent; }
QPushButton[look="link"] { background: transparent; border: 2px solid transparent;
    border-radius: 4px; color: @link; padding: 2px 4px; min-height: 20px; font-weight: 600; }
QPushButton[look="link"]:hover { background: @soft; }
QPushButton[look="link"]:pressed { background: @softHover; }
QPushButton[look="link"][kbFocus="true"] { border-color: @link; padding: 2px 4px; }
QPushButton[look="link"]:disabled { color: @offText; background: transparent; }
QPushButton[look="hint"], QPushButton[look="hint"]:disabled { background: transparent; border: 0;
    color: @mute; padding: 0px 2px; min-height: 20px; font-size: 12px; }
QPushButton[look="warnchip"], QPushButton[look="chipbutton"] { background: @window;
    border: 1px solid @line; border-radius: 12px; padding: 0px 10px; min-height: 23px;
    max-height: 23px; font-size: 12px; }
QPushButton[look="chipbutton"]:hover { background: @hover; border-color: @control; }
QPushButton[look="chipbutton"]:checked { background: @soft; border-color: @accent; }
QPushButton[look="warnchip"] { background: @warnSoft; border-color: @warnSoft; color: @warn; }
QPushButton[look="warnchip"]:hover { background: @warnHover; border-color: @warn; }
QPushButton[look="warnchip"]:checked { border-color: @warn; font-weight: 600; }
QPushButton[look="warnchip"][kbFocus="true"], QPushButton[look="chipbutton"][kbFocus="true"]
    { border-color: @link; }
QPushButton[look="nav"] { background: transparent; border: 2px solid transparent;
    text-align: left; padding: 0px 9px; min-height: 32px; }
QPushButton[look="nav"]:hover { background: @hover; }
QPushButton[look="nav"]:pressed { background: @press; }
QPushButton[look="nav"]:checked { background: @soft; }
QPushButton[look="nav"]:checked:hover { background: @softHover; }
QPushButton[look="nav"][kbFocus="true"] { border-color: @link; padding: 0px 9px; }
QPushButton[look="nav"]:disabled { color: @offText; }
QPushButton[look="segment"], QPushButton[look="segmentfirst"], QPushButton[look="segmentlast"]
    { border-radius: 0; padding: 0px 18px; }
QPushButton[look="segment"], QPushButton[look="segmentlast"] { border-left-width: 0px; }
QPushButton[look="segmentfirst"] { border-top-left-radius: 6px; border-bottom-left-radius: 6px; }
QPushButton[look="segmentlast"] { border-top-right-radius: 6px; border-bottom-right-radius: 6px; }
QPushButton[look="segmentfirst"]:checked, QPushButton[look="segment"]:checked,
    QPushButton[look="segmentlast"]:checked { border: 1px solid @accent; }
QPushButton[look="segment"]:checked:hover, QPushButton[look="segmentfirst"]:checked:hover,
    QPushButton[look="segmentlast"]:checked:hover { background: @softHover; }
QPushButton[look="segment"][kbFocus="true"], QPushButton[look="segmentfirst"][kbFocus="true"],
    QPushButton[look="segmentlast"][kbFocus="true"] { border: 2px solid @link;
    padding: 0px 18rpx; }
QPushButton::menu-indicator { image: none; width: 0px; }

QToolButton { background: transparent; border: 2px solid transparent; border-radius: 6px;
    padding: 3px; }
QToolButton:hover { background: @hover; }
QToolButton:pressed { background: @press; }
QToolButton:checked { background: @soft; }
QToolButton[kbFocus="true"] { border-color: @link; }
QToolButton:disabled { color: @offText; }
QToolButton::menu-indicator { image: none; width: 0px; }
QToolButton[look="flat"], QToolButton[look="danger"] { padding: 0px 2px; min-height: 26px; }
QToolButton[look="danger"] { color: @bad; }
QToolButton[look="danger"]:hover { background: @badSoft; }
QToolButton[look="danger"]:pressed { background: @badPress; }
QToolButton[look="danger"][kbFocus="true"] { border-color: @bad; }
QToolButton[look="danger"]:disabled { color: @offText; background: transparent; }
QToolButton[look="mark"] { padding: 0px; border: 0; border-radius: 4px; }
QLineEdit QToolButton { padding: 0px; border: 0; }

QLineEdit, QPlainTextEdit, QTextEdit, QComboBox, QAbstractSpinBox { background: @base;
    border: 1px solid @control; border-radius: 6px; selection-background-color: @accent;
    selection-color: #FFFFFF; }
QLineEdit, QComboBox, QAbstractSpinBox { padding: 0px 9px; min-height: 30px; }
QAbstractSpinBox { max-height: 30px; }
QPlainTextEdit, QTextEdit { padding: 5px 8px; }
QLineEdit:hover, QPlainTextEdit:hover, QComboBox:hover, QAbstractSpinBox:hover
    { border-color: @controlHover; }
QLineEdit:focus, QComboBox:focus, QAbstractSpinBox:focus { border: 2px solid @link;
    padding: 0px 9rpx; min-height: 30rrpx; }
QAbstractSpinBox:focus { max-height: 30rrpx; }
QPlainTextEdit:focus, QTextEdit:focus { border: 2px solid @link; padding: 5rpx 8rpx; }
QLineEdit[readOnly="true"] { background: @window; border-color: @line; }
QLineEdit:disabled, QPlainTextEdit:disabled, QComboBox:disabled, QAbstractSpinBox:disabled
    { background: @off; color: @offText; border-color: @line; }
QTextBrowser { border: 1px solid @line; border-radius: 8px; padding: 8px; }
QTextBrowser:focus { border: 1px solid @link; padding: 8px; }
QAbstractSpinBox QLineEdit, QComboBox QLineEdit { background: transparent; border: 0; padding: 0;
    min-height: 0px; }
QComboBox::drop-down { border: 0; width: 24px; }
QComboBox::down-arrow { image: url(@down); width: 14px; height: 14px; }
QComboBox QAbstractItemView { background: @base; border: 1px solid @line; border-radius: 0;
    padding: 4px; outline: 0; selection-background-color: @soft; selection-color: @text; }
QComboBox QAbstractItemView::item { min-height: 28px; padding: 0px 8px; border: 0;
    border-radius: 4px; }
QComboBox QAbstractItemView::item:hover { background: @hover; }
QComboBox QAbstractItemView::item:selected { background: @soft; color: @text; }
QComboBox[look="armed"] { background: @warnSoft; border-color: @warn; color: @warn;
    font-weight: 600; }
QAbstractSpinBox::up-button, QAbstractSpinBox::down-button { border: 0; width: 20px;
    background: transparent; }
QAbstractSpinBox::up-button { border-top-right-radius: 5px; }
QAbstractSpinBox::down-button { border-bottom-right-radius: 5px; }
QAbstractSpinBox::up-button:hover, QAbstractSpinBox::down-button:hover { background: @hover; }
QAbstractSpinBox::up-arrow { image: url(@up); width: 11px; height: 11px; }
QAbstractSpinBox::down-arrow { image: url(@down); width: 11px; height: 11px; }

QCheckBox, QRadioButton { spacing: 8px; }
QCheckBox:disabled, QRadioButton:disabled { color: @offText; }
QCheckBox[look="danger"]:enabled { color: @bad; }
QCheckBox::indicator { width: 16px; height: 16px; border: 1px solid @control; border-radius: 4px;
    background: @base; }
QCheckBox::indicator:hover { border-color: @link; background: @baseHover; }
QCheckBox::indicator:checked { background: @accent; border-color: @accent; image: url(@check); }
QCheckBox::indicator:checked:hover { background: @accentHover; border-color: @accentHover; }
QCheckBox[kbFocus="true"]::indicator { border: 2px solid @link; width: 14px; height: 14px; }
QCheckBox[kbFocus="true"]::indicator:checked { border-color: @text; }
QCheckBox::indicator:disabled { background: @off; border-color: @line; }
QCheckBox::indicator:checked:disabled { background: @control; border-color: @control; }
QRadioButton::indicator { width: 14px; height: 14px; border: 1px solid @control;
    border-radius: 8px; background: @base; }
QRadioButton::indicator:hover { border-color: @link; }
QRadioButton::indicator:checked { border: 5px solid @accent; width: 6px; height: 6px; }
QRadioButton[kbFocus="true"]::indicator { border-color: @link; }
QRadioButton::indicator:disabled { border-color: @line; background: @off; }

QGroupBox { background: @base; border: 1px solid @line; border-radius: 8px; margin-top: 24px;
    padding: 6px; }
QGroupBox::title { subcontrol-origin: margin; subcontrol-position: top left; padding: 0px; }

QTabWidget::pane { background: transparent; border: 0; }
QTabBar { background: transparent; color: @text; }
QTabBar::tab { background: transparent; border: 0;
    border-bottom: 2px solid transparent; padding: 0px 14px; min-height: 34px; }
QTabBar::tab:hover { background: @hover; border-top-left-radius: 6px;
    border-top-right-radius: 6px; }
QTabBar::tab:selected { border-bottom: 2px solid @accent; }
QTabBar::tab:disabled { color: @offText; }
QTabBar::close-button { image: url(@cross); width: 14px; height: 14px; border-radius: 4px; }
QTabBar::close-button:hover { background: @press; }
QTabBar::scroller { width: 56px; }
QTabBar QToolButton { background: @window; border: 0; border-radius: 0; padding: 0px; }
QTabBar QToolButton:hover { background: @hover; }
QTabBar QToolButton::left-arrow { image: url(@left); width: 14px; height: 14px; }
QTabBar QToolButton::right-arrow { image: url(@right); width: 14px; height: 14px; }

QTreeView, QTableView, QListView { background: @base; alternate-background-color: @base;
    border: 1px solid @line; border-radius: 8px; outline: 0; gridline-color: @line;
    selection-background-color: @soft; selection-color: @text; }
QTreeView::item, QTableView::item, QListView::item { border: 0; border-bottom: 1px solid @line; }
QTreeView::item { min-height: 33px; }
QTableView::item { padding: 0px 5px; }
QListView::item { min-height: 28px; padding: 0px 8px; }
QTreeView::item:hover, QTableView::item:hover, QListView::item:hover { background: @baseHover; }
QTreeView::item:selected, QTableView::item:selected, QListView::item:selected
    { background: @soft; color: @text; }
QHeaderView { background: transparent; border: 0; }
QHeaderView::section { background: @base; color: @mute; border: 0; border-bottom: 1px solid @line;
    padding: 0px 8px; min-height: 31px; font-size: 12px; }
QHeaderView::section:hover { background: @baseHover; color: @text; }
QHeaderView::section:first { border-top-left-radius: 7px; }
QHeaderView::section:last, QHeaderView::section:only-one { border-top-right-radius: 7px; }
QTableCornerButton::section { background: @base; border: 0; }
QListView[look="nav"] { background: transparent; border: 0; }
QListView[look="nav"]::item { color: @text; border: 0; border-radius: 6px; padding: 0px 10px;
    margin-bottom: 3px; min-height: 34px; }
QListView[look="nav"]::item:hover { background: @hover; }
QListView[look="nav"]::item:selected { background: @soft; color: @text; }
QListView[look="nav"]::item:disabled { color: @offText; background: transparent; }
QListView[look="nav"][kbFocus="true"]::item:selected { border: 2px solid @link; }

QProgressBar { background: @line; border: 0; border-radius: 4px; min-height: 8px; max-height: 8px; }
QProgressBar::chunk { background: @accent; border-radius: 4px; }
QProgressBar[look="paused"]::chunk { background: @control; }
QSlider::groove:horizontal { background: @line; height: 4px; border-radius: 2px; }
QSlider::sub-page:horizontal { background: @accent; border-radius: 2px; }
QSlider::handle:horizontal { background: @accent; width: 14px; height: 14px; margin: -5px 0px;
    border-radius: 7px; }
QMenu { background: @base; border: 1px solid @line; padding: 4px; }
QMenu::item { padding: 6px 24px 6px 10px; border-radius: 4px; min-height: 20px; }
QMenu::item:selected { background: @soft; color: @text; }
QMenu::item:disabled { color: @offText; background: transparent; }
QMenu::separator { background: @line; height: 1px; margin: 4px 8px; }

QScrollBar { background: transparent; border: 0; margin: 0px; }
QScrollBar:vertical { width: 10px; }
QScrollBar:horizontal { height: 10px; }
QScrollBar::handle { background: @control; border-radius: 3px; margin: 2px; }
QScrollBar::handle:hover { background: @controlHover; }
QScrollBar::handle:vertical { min-height: 32px; }
QScrollBar::handle:horizontal { min-width: 32px; }
QScrollBar::add-line, QScrollBar::sub-line { height: 0px; width: 0px; border: 0; }
QScrollBar::add-page, QScrollBar::sub-page { background: transparent; }
)";

QString designSheet(const QFont &font)
{
    static const QRegularExpression token(
        QStringLiteral("(?<px>-?\\d+)(?<ring>r{0,2})px|@(?<name>[a-zA-Z]+)"));
    const bool dark = isDark();
    const Colors &c = colors(dark);
    const QString theme = dark ? QStringLiteral("dark") : QStringLiteral("light");
    const QHash<QString, QString> names = {
        { QStringLiteral("window"), c.window.name() },
        { QStringLiteral("base"), c.base.name() },
        { QStringLiteral("rail"), c.rail.name() },
        { QStringLiteral("line"), c.line.name() },
        { QStringLiteral("control"), c.control.name() },
        { QStringLiteral("text"), c.text.name() },
        { QStringLiteral("mute"), c.mute.name() },
        { QStringLiteral("accent"), c.accent.name() },
        { QStringLiteral("accentHover"), c.accentHover.name() },
        { QStringLiteral("link"), c.link.name() },
        { QStringLiteral("soft"), c.soft.name() },
        { QStringLiteral("ok"), c.ok.name() },
        { QStringLiteral("okSoft"), c.okSoft.name() },
        { QStringLiteral("warn"), c.warn.name() },
        { QStringLiteral("warnSoft"), c.warnSoft.name() },
        { QStringLiteral("bad"), c.bad.name() },
        { QStringLiteral("controlHover"), c.controlHover.name() },
        { QStringLiteral("off"), c.off.name() },
        { QStringLiteral("offText"), c.offText.name() },
        { QStringLiteral("hover"), c.hover.name() },
        { QStringLiteral("press"), c.press.name() },
        { QStringLiteral("baseHover"), c.baseHover.name() },
        { QStringLiteral("basePress"), c.basePress.name() },
        { QStringLiteral("accentPress"), c.accentPress.name() },
        { QStringLiteral("softHover"), c.softHover.name() },
        { QStringLiteral("warnHover"), c.warnHover.name() },
        { QStringLiteral("badSoft"), c.badSoft.name() },
        { QStringLiteral("badPress"), c.badPress.name() },
        { QStringLiteral("cross"), QStringLiteral(":/icons/ui/cross-%1.png").arg(theme) },
        { QStringLiteral("left"), QStringLiteral(":/icons/ui/left-%1.png").arg(theme) },
        { QStringLiteral("right"), QStringLiteral(":/icons/ui/right-%1.png").arg(theme) },
        { QStringLiteral("down"), QStringLiteral(":/icons/ui/down-%1.png").arg(theme) },
        { QStringLiteral("up"), QStringLiteral(":/icons/ui/up-%1.png").arg(theme) },
        { QStringLiteral("check"), QStringLiteral(":/icons/ui/check.png") },
    };
    const qreal scale = scaleOf(font);
    const QString design = QString::fromLatin1(kDesign);
    QString sheet;
    qsizetype from = 0;
    for (auto it = token.globalMatch(design); it.hasNext();) {
        const QRegularExpressionMatch match = it.next();
        sheet += QStringView(design).mid(from, match.capturedStart() - from);
        from = match.capturedEnd();
        if (match.hasCaptured(u"name")) {
            sheet += names.value(match.captured(u"name"));
            continue;
        }
        const int pixels = match.capturedView(u"px").toInt();
        // A hairline stays one, at any zoom.
        int shown = qAbs(pixels) <= 1 ? pixels : qRound(pixels * scale);
        // The padding inside a focus ring, or a height with two of its sides
        // around (rr): what it takes over a hairline is given back, so that
        // nothing moves with the focus.
        if (match.capturedLength(u"ring") > 0)
            shown = qMax(0,
                         shown
                             - static_cast<int>(match.capturedLength(u"ring"))
                                 * (qRound(kFocusRing * scale) - 1));
        sheet += QString::number(shown) + QLatin1String("px");
    }
    sheet += QStringView(design).mid(from);
    return sheet;
}

QPixmap glyph(Mode mode, const QColor &ink, qreal ratio)
{
    // Drawn on a 16 by 16 grid, at the screen's pixel ratio.
    QPixmap pixmap(QSize(16, 16) * ratio);
    pixmap.setDevicePixelRatio(ratio);
    pixmap.fill(Qt::transparent);
    QPainter p(&pixmap);
    p.setRenderHint(QPainter::Antialiasing);
    const QPointF centre(8, 8);
    QPen pen(ink, 1.5);
    pen.setCapStyle(Qt::RoundCap);
    switch (mode) {
    case Mode::Light: // a sun: a disc and eight rays
        p.setPen(Qt::NoPen);
        p.setBrush(ink);
        p.drawEllipse(centre, 3.0, 3.0);
        p.setPen(pen);
        for (int i = 0; i < 8; ++i) {
            const QPointF ray(qCos(i * M_PI / 4), qSin(i * M_PI / 4));
            p.drawLine(centre + ray * 5.2, centre + ray * 7.0);
        }
        break;
    case Mode::Dark: { // a crescent moon
        QPainterPath moon;
        moon.addEllipse(centre, 6.0, 6.0);
        QPainterPath bite;
        bite.addEllipse(QPointF(11.5, 4.5), 5.0, 5.0);
        p.setPen(Qt::NoPen);
        p.setBrush(ink);
        p.drawPath(moon.subtracted(bite));
        break;
    }
    case Mode::Auto: { // half light, half dark: the system's
        p.setPen(pen);
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(centre, 6.0, 6.0);
        QPainterPath half;
        half.moveTo(centre.x(), centre.y() - 6.0);
        half.arcTo(QRectF(2, 2, 12, 12), 90, 180);
        half.closeSubpath();
        p.setPen(Qt::NoPen);
        p.setBrush(ink);
        p.drawPath(half);
        break;
    }
    }
    return pixmap;
}

} // namespace

QString name(Mode mode)
{
    switch (mode) {
    case Mode::Light: return QStringLiteral("light");
    case Mode::Dark: return QStringLiteral("dark");
    case Mode::Auto: break;
    }
    return QStringLiteral("auto");
}

Mode next(Mode mode)
{
    switch (mode) {
    case Mode::Light: return Mode::Dark;
    case Mode::Dark: return Mode::Auto;
    case Mode::Auto: break;
    }
    return Mode::Light;
}

bool parse(const QString &text, Mode &mode)
{
    for (const Mode candidate : { Mode::Auto, Mode::Light, Mode::Dark })
        if (text.trimmed().compare(name(candidate), Qt::CaseInsensitive) == 0) {
            mode = candidate;
            return true;
        }
    return false;
}

const Colors &colors(bool dark)
{
    // In the order of the structure: window, base, rail, line, control, text, mute,
    // accent, accentHover, link, soft, ok, okSoft, warn, warnSoft, bad, then the
    // states: controlHover, off, offText, hover, press, baseHover, basePress,
    // accentPress, softHover, warnHover, badSoft, badPress, match.
    static const Colors light{
        QRgb(0xF5F6F8), QRgb(0xFFFFFF), QRgb(0xECEEF2), QRgb(0xD9DDE4), QRgb(0x7F889B),
        QRgb(0x111827), QRgb(0x4B5563), QRgb(0x1D5FD6), QRgb(0x174EB3), QRgb(0x1D5FD6),
        QRgb(0xE3ECFB), QRgb(0x157347), QRgb(0xE8F5EE), QRgb(0x8A5200), QRgb(0xFEF3C7),
        QRgb(0xC42B1C), QRgb(0x647085), QRgb(0xECEEF2), QRgb(0x8C95A6), QRgb(0xE4E8EF),
        QRgb(0xD8DEE8), QRgb(0xF3F5F8), QRgb(0xE7EBF2), QRgb(0x123F91), QRgb(0xDBE7FB),
        QRgb(0xFDE68A), QRgb(0xFDECEC), QRgb(0xFCE0E0), QRgb(0xFEF08A),
    };
    static const Colors night{
        QRgb(0x181A1F), QRgb(0x21242B), QRgb(0x131519), QRgb(0x343944), QRgb(0x6F788C),
        QRgb(0xF1F3F7), QRgb(0x9CA3B4), QRgb(0x2563EB), QRgb(0x346FEB), QRgb(0x60A5FA),
        QRgb(0x1F3257), QRgb(0x4ADE80), QRgb(0x143324), QRgb(0xFBBF24), QRgb(0x382A11),
        QRgb(0xF87171), QRgb(0x8A94A8), QRgb(0x1C1F26), QRgb(0x5F6778), QRgb(0x262A33),
        QRgb(0x313642), QRgb(0x2A2E37), QRgb(0x323845), QRgb(0x1D4ED8), QRgb(0x233863),
        QRgb(0x4B3817), QRgb(0x3B1C1E), QRgb(0x4F2326), QRgb(0x5A4510),
    };
    return dark ? night : light;
}

qreal scaleOf(const QFont &font)
{
    return QFontInfo(font).pixelSize() / kDesignFont;
}

const Colors &colors()
{
    return colors(isDark());
}

bool isDark()
{
    return QApplication::palette().color(QPalette::Window).lightness() < 128;
}

void apply(Mode mode)
{
    asked() = mode;
    systemIsDark(); // asked first while the palette is still the system's
    static QPointer<FocusRing> ring;
    if (!ring) {
        ring = new FocusRing(qApp);
        qApp->installEventFilter(ring);
    }
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
    // The system goes from one to the other: auto follows.
    static QPointer<QCoreApplication> followed;
    if (followed != qApp) {
        followed = qApp;
        QObject::connect(QGuiApplication::styleHints(), &QStyleHints::colorSchemeChanged, qApp, [] {
            if (asked() == Mode::Auto)
                setApplicationLook(systemIsDark());
        });
    }
#endif
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    // Asked of the platform too: Windows draws the title bar with it.
    QGuiApplication::styleHints()->setColorScheme(mode == Mode::Light ? Qt::ColorScheme::Light
                                                      : mode == Mode::Dark
                                                      ? Qt::ColorScheme::Dark
                                                      : Qt::ColorScheme::Unknown);
#endif
    setApplicationLook(mode == Mode::Auto ? systemIsDark() : mode == Mode::Dark);
}

void repolishStyleSheets()
{
    // Its own style sheet set again repolishes a widget and all it holds;
    // their palette(...) references read the palette anew (a user saw the
    // fields of the previous mode).
    for (QWidget *top : QApplication::topLevelWidgets()) {
        QList<QWidget *> widgets = top->findChildren<QWidget *>();
        widgets.prepend(top);
        for (QWidget *widget : std::as_const(widgets)) {
            const QVariant font = widget->property(kDressed);
            if (font.isValid())
                widget->setStyleSheet(designSheet(font.value<QFont>()));
            else if (const QString sheet = widget->styleSheet(); !sheet.isEmpty())
                widget->setStyleSheet(sheet);
        }
    }
}

void dress(QWidget *page, const QFont &font)
{
    page->setProperty(kDressed, font);
    page->setStyleSheet(designSheet(font));
}

void setLook(QWidget *widget, const char *look)
{
    if (widget->property(kLook).toString() == QLatin1String(look))
        return;
    widget->setProperty(kLook, QLatin1String(look));
    polishAgain(widget);
}

QFont monoFont()
{
    // Its family alone: the size goes on following the zoom.
    QFont font;
    font.setFamilies(QFontDatabase::systemFont(QFontDatabase::FixedFont).families());
    return font;
}

void setMono(QWidget *widget)
{
    widget->setFont(monoFont());
}

QIcon icon(Mode mode, const QColor &ink)
{
    QIcon icon;
    icon.addPixmap(glyph(mode, ink, 1.0));
    icon.addPixmap(glyph(mode, ink, 2.0));
    return icon;
}

} // namespace uitheme
