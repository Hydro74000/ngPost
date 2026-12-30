// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The settings, page by page: the pages, their list and the search
// (hmi/SettingsPage.h). Their fields are in SettingsPageFields.cpp.
//
//========================================================================

#include "hmi/SettingsPage.h"
#include "NgPost.h"
#include "hmi/PackingSettings.h"
#include "hmi/QueueIcons.h"
#include "hmi/QueueSettings.h"
#include "hmi/ServerSettings.h"
#include "hmi/UiTheme.h"
#include "vpn/VpnManager.h"

#include <QEvent>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <array>

namespace
{
// The sizes of the design, in its pixels.
constexpr int kNavWidth = 232;
constexpr int kPageMargin = 28;
constexpr int kMaxPageWidth = 1060;
constexpr int kFooterHeight = 40;
constexpr int kSpacing = 11;
constexpr int kGroupsHeight = 110;
constexpr int kSignSize = 14;
constexpr int kEmptySign = 32;
//! From the last letter typed to the search.
constexpr int kSearchDelayMs = 80;

constexpr std::array kPageNames = {
    QT_TRANSLATE_NOOP("SettingsPage", "General"),
    QT_TRANSLATE_NOOP("SettingsPage", "Servers"),
    QT_TRANSLATE_NOOP("SettingsPage", "Posting"),
    QT_TRANSLATE_NOOP("SettingsPage", "Preparation"),
    QT_TRANSLATE_NOOP("SettingsPage", "Queue"),
    QT_TRANSLATE_NOOP("SettingsPage", "After posting"),
    QT_TRANSLATE_NOOP("SettingsPage", "VPN and network"),
};

//! What a change made on each page applies to.
constexpr std::array kPageScopes = {
    QT_TRANSLATE_NOOP("SettingsPage", "Applies at once."),
    QT_TRANSLATE_NOOP("SettingsPage", "Applies to the next post."),
    QT_TRANSLATE_NOOP("SettingsPage", "Applies to the next drafts and to the command line."),
    QT_TRANSLATE_NOOP("SettingsPage", "Applies to the next drafts and to the command line."),
    QT_TRANSLATE_NOOP("SettingsPage", "Each line says when it takes effect."),
    QT_TRANSLATE_NOOP("SettingsPage", "Applies to the next drafts and to the command line."),
    QT_TRANSLATE_NOOP("SettingsPage", "Applies to the next connection."),
};
} // namespace

SettingsPage::SettingsPage(NgPost *ngPost, QWidget *parent)
    : QWidget(parent)
    , _ngPost(ngPost)
    , _form("SettingsPage", this)
{
    setObjectName(QStringLiteral("settingsPage"));
    _buildFrame();
    _buildGeneral();
    _buildServers();
    _buildPosting();
    _buildPreparation();
    _buildAuto();
    _buildQueue();
    _buildAfterPosting();
    _buildVpn();
    _content->addWidget(_buildEmpty());
    _content->addStretch(1); // everything at the top
    // A page that has nothing to set here is not in the list, nor found.
    _nav->item(static_cast<int>(Page::Vpn))->setHidden(!VpnManager::vpnPlatformSupported());
    _nav->item(static_cast<int>(Page::Queue))->setHidden(!_ngPost->queueEngineEnabled());
    // Being typed is not saved.
    for (const QWidget *box : { static_cast<QWidget *>(_from),
                                static_cast<QWidget *>(_nzbPath),
                                static_cast<QWidget *>(_retries),
                                static_cast<QWidget *>(_threads),
                                static_cast<QWidget *>(_articleSize) }) {
        const auto *line = qobject_cast<const QLineEdit *>(box);
        connect(line ? line : box->findChild<QLineEdit *>(),
                &QLineEdit::textEdited,
                this,
                &SettingsPage::showUnsaved);
    }
    applyScale(1.0);
    load();
    showPage(Page::General);
}

void SettingsPage::_buildFrame()
{
    auto *escape = new QShortcut(QKeySequence(Qt::Key_Escape), this);
    escape->setContext(Qt::WidgetWithChildrenShortcut);
    connect(escape, &QShortcut::activated, this, [this] {
        if (_search->text().isEmpty())
            emit closeRequested();
        else
            _search->clear();
    });

    auto *left = new QWidget(this);
    left->setObjectName(QStringLiteral("settingsNavColumn"));
    left->setAttribute(Qt::WA_StyledBackground);
    uitheme::setLook(left, "column");
    _form.setWidth(left, kNavWidth);
    _nav = new QListWidget(left);
    _nav->setObjectName(QStringLiteral("settingsNav"));
    uitheme::setLook(_nav, "nav");
    _nav->setFrameShape(QFrame::NoFrame);
    _nav->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    _form.say(QT_TR_NOOP("Settings"),
              [this](const QString &text) { _nav->setAccessibleName(text); });
    auto *file = _form.button("openConfigButton", QT_TR_NOOP("Open ngPost.conf"));
    uitheme::setLook(file, "link");
    connect(file, &QPushButton::clicked, this, &SettingsPage::configFileRequested);
    auto *leftLayout = new QVBoxLayout(left);
    leftLayout->setContentsMargins(12, 14, 12, 12);
    leftLayout->setSpacing(kSpacing);
    leftLayout->addWidget(_buildSearch());
    leftLayout->addWidget(_nav, 1);
    leftLayout->addWidget(file, 0, Qt::AlignHCenter);

    auto *right = new QVBoxLayout;
    right->setSpacing(0);
    right->addWidget(_buildArea(), 1);
    right->addWidget(_buildFooter());
    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(left);
    layout->addLayout(right, 1);
    connect(_nav, &QListWidget::currentRowChanged, this, [this](int row) {
        if (row >= 0)
            _showCurrent();
    });
    // In the results, back to a page already current.
    connect(_nav, &QListWidget::itemClicked, this, [this] {
        if (!_query.isEmpty())
            _showCurrent();
    });
}

QWidget *SettingsPage::_buildSearch()
{
    _search = new QLineEdit(this);
    _search->setObjectName(QStringLiteral("settingsSearch"));
    _search->setClearButtonEnabled(true);
    _search->addAction(queueicons::muteIcon(queueicons::Glyph::Search), QLineEdit::LeadingPosition);
    _form.say(QT_TR_NOOP("Search a setting"), [this](const QString &text) {
        _search->setPlaceholderText(text);
        _search->setAccessibleName(text);
    });
    auto *wait = new QTimer(this);
    wait->setSingleShot(true);
    wait->setInterval(kSearchDelayMs);
    connect(wait, &QTimer::timeout, this, &SettingsPage::_find);
    connect(_search, &QLineEdit::textChanged, wait, qOverload<>(&QTimer::start));
    auto *find = new QShortcut(QKeySequence::Find, this);
    find->setContext(Qt::WidgetWithChildrenShortcut);
    connect(find, &QShortcut::activated, this, [this] {
        _search->setFocus(Qt::ShortcutFocusReason);
        _search->selectAll();
    });
    return _search;
}

QWidget *SettingsPage::_buildArea()
{
    _area = new QScrollArea(this);
    _area->setFrameShape(QFrame::NoFrame);
    _area->setWidgetResizable(true);
    _area->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto *content = new QWidget(_area);
    content->setObjectName(QStringLiteral("settingsPages"));
    content->setMaximumWidth(kMaxPageWidth);
    _content = new QVBoxLayout(content);
    _content->setContentsMargins(kPageMargin, 14, kPageMargin, 14);
    _content->setSpacing(kSpacing);
    _area->setWidget(content);

    _title = new QLabel(content);
    _title->setObjectName(QStringLiteral("settingsTitle"));
    _title->setTextFormat(Qt::PlainText);
    uitheme::setLook(_title, "h1");
    _addServer = _form.button("addServerButton", QT_TR_NOOP("Add Server"));
    _addServer->setIcon(queueicons::inkIcon(queueicons::Glyph::Plus));
    auto *title = new QHBoxLayout;
    title->addWidget(_title, 1);
    title->addWidget(_addServer);
    _content->addLayout(title);
    return _area;
}

QWidget *SettingsPage::_buildFooter()
{
    auto *footer = new QWidget(this);
    footer->setObjectName(QStringLiteral("settingsFooter"));
    footer->setMaximumWidth(kMaxPageWidth);
    _statusIcon = new QLabel(footer);
    _status = new QLabel(footer);
    _status->setObjectName(QStringLiteral("settingsStatus"));
    _status->setWordWrap(true);
    uitheme::setLook(_status, "small");
    _advise = _form.button("settingsAdviceButton", QT_TR_NOOP("Recommended values for this page"));
    uitheme::setLook(_advise, "link");
    connect(_advise, &QPushButton::clicked, this, &SettingsPage::_takeAdvice);
    auto *line = new QHBoxLayout(footer);
    line->setContentsMargins(kPageMargin, 0, kPageMargin, 0);
    line->setSpacing(6);
    line->addWidget(_statusIcon);
    line->addWidget(_status, 1);
    line->addWidget(_advise);
    _footer = footer;
    return footer;
}

QWidget *SettingsPage::_buildEmpty()
{
    _empty = new QWidget(this);
    _empty->setObjectName(QStringLiteral("settingsEmpty"));
    _emptyIcon = new QLabel(_empty);
    _emptyText = new QLabel(_empty);
    uitheme::setLook(_emptyText, "h2");
    _emptyText->setTextFormat(Qt::PlainText);
    auto *help = new QLabel(_empty);
    uitheme::setLook(help, "mute");
    help->setWordWrap(true);
    help->setAlignment(Qt::AlignHCenter);
    _form.say(QT_TR_NOOP("Try another word, or a key of ngPost.conf (PAR2, SSL, VPN...)."),
              [help](const QString &text) { help->setText(text); });
    auto *clear = _form.button("clearSettingsSearchButton", QT_TR_NOOP("Clear the search"));
    connect(clear, &QPushButton::clicked, _search, &QLineEdit::clear);
    auto *layout = new QVBoxLayout(_empty);
    layout->setContentsMargins(0, 90, 0, 0);
    layout->setSpacing(8);
    layout->addWidget(_emptyIcon, 0, Qt::AlignHCenter);
    layout->addWidget(_emptyText, 0, Qt::AlignHCenter);
    layout->addWidget(help);
    layout->addSpacing(4);
    layout->addWidget(clear, 0, Qt::AlignHCenter);
    _empty->hide();
    return _empty;
}

QVBoxLayout *SettingsPage::_addPanel(int number, const char *name)
{
    Panel panel;
    panel.number = number;
    panel.widget = new QWidget(_area->widget());
    auto *layout = new QVBoxLayout(panel.widget);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(kSpacing);
    // Its name, over what the search found in it.
    panel.header = new QWidget(panel.widget);
    auto *header = new QVBoxLayout(panel.header);
    header->setContentsMargins(0, 6, 0, 0);
    header->setSpacing(kSpacing);
    auto *title = new QLabel(panel.header);
    uitheme::setLook(title, "h2");
    auto *line = new QFrame(panel.header);
    uitheme::setLook(line, "line");
    header->addWidget(title);
    header->addWidget(line);
    layout->addWidget(panel.header);
    _content->addWidget(panel.widget);
    _panels << panel;
    _form.startPage(number);
    _form.say(name, [title, held = panel.widget](const QString &text) {
        title->setText(text);
        held->setAccessibleName(text);
    });
    return layout;
}

QVBoxLayout *SettingsPage::_addPage(Page page)
{
    const char *name = kPageNames[static_cast<size_t>(page)];
    auto *item = new QListWidgetItem(_nav);
    _form.say(name, [item](const QString &text) { item->setText(text); });
    return _addPanel(static_cast<int>(page), name);
}

SettingsPage::Page SettingsPage::_page() const
{
    return static_cast<Page>(std::max(0, _nav->currentRow()));
}

void SettingsPage::showPage(Page page)
{
    if (!_search->text().isEmpty()) {
        _search->clear();
        _find();
    }
    _nav->setCurrentRow(static_cast<int>(page));
}

void SettingsPage::_showCurrent()
{
    _refreshNav();
    _refreshStatus();
    const int page = static_cast<int>(_page());
    _advise->setVisible(_query.isEmpty() && _page() != Page::AfterPosting && _page() != Page::Vpn);
    if (!_query.isEmpty()) {
        for (const Panel &panel : std::as_const(_panels))
            if (panel.number == page)
                _area->verticalScrollBar()->setValue(panel.widget->y() - kSpacing);
        return;
    }
    _title->show();
    _title->setText(_nav->currentItem()->text());
    _addServer->setVisible(_page() == Page::Servers);
    for (const Panel &panel : std::as_const(_panels)) {
        panel.header->hide();
        panel.widget->setVisible(panel.number == page);
    }
    _empty->hide();
    _area->verticalScrollBar()->setValue(0);
}

QList<SettingsForm *> SettingsPage::_forms()
{
    return { &_form, &_packing->form(), &_queue->form() };
}

void SettingsPage::_find()
{
    _query = _search->text().simplified();
    QHash<int, int> found;
    for (SettingsForm *form : _forms())
        form->filter(_query, found);
    int first = -1;
    {
        const QSignalBlocker blocker(_nav);
        for (int row = 0; row < _nav->count(); ++row) {
            QListWidgetItem *item = _nav->item(row);
            if (item->isHidden())
                found.remove(row);
            const bool enabled = _query.isEmpty() || found.contains(row);
            item->setFlags(enabled ? Qt::ItemIsEnabled | Qt::ItemIsSelectable : Qt::NoItemFlags);
            if (enabled && first < 0)
                first = row;
        }
        if (!_query.isEmpty() && first >= 0 && !found.contains(_nav->currentRow()))
            _nav->setCurrentRow(first);
    }
    if (_query.isEmpty()) {
        _showCurrent();
        return;
    }
    int total = 0;
    for (const int count : std::as_const(found))
        total += count;
    for (const Panel &panel : std::as_const(_panels)) {
        panel.header->show();
        panel.widget->setVisible(found.contains(panel.number));
    }
    _addServer->hide();
    _advise->hide();
    _title->setVisible(total > 0);
    _title->setText(tr("%n setting(s) for \"%1\"", nullptr, total).arg(_query));
    _emptyText->setText(tr("No setting for \"%1\"").arg(_query));
    _empty->setVisible(total == 0);
    _refreshNav();
    _refreshStatus();
    _area->verticalScrollBar()->setValue(0);
}

void SettingsPage::_refreshNav()
{
    // The page shown is in bold, which a style sheet cannot say of an item.
    for (int row = 0; row < _nav->count(); ++row) {
        QFont own = _nav->font();
        own.setWeight(row == _nav->currentRow() ? QFont::DemiBold : QFont::Normal);
        _nav->item(row)->setFont(own);
    }
}

void SettingsPage::showSaved(bool written)
{
    _unsaved = !written;
    // Not while something typed is still to be taken.
    if (written && !_typing())
        _pending = false;
    _refreshStatus();
}

void SettingsPage::showUnsaved()
{
    _pending = true;
    _refreshStatus();
}

void SettingsPage::_say(const QString &text, std::optional<queueicons::Glyph> sign)
{
    _status->setText(text);
    _statusSign = sign;
    _drawSigns();
}

void SettingsPage::_drawSigns()
{
    const uitheme::Colors &colors = uitheme::colors();
    const int side = qRound(kSignSize * _scale);
    _statusIcon->setVisible(_statusSign.has_value());
    if (_statusSign) {
        const QColor ink = *_statusSign == queueicons::Glyph::Check ? colors.ok : colors.bad;
        _statusIcon->setPixmap(queueicons::icon(*_statusSign, ink, side).pixmap(side, side));
    }
    const int empty = qRound(kEmptySign * _scale);
    _emptyIcon->setPixmap(
        queueicons::icon(queueicons::Glyph::Search, colors.mute, empty).pixmap(empty, empty));
}

void SettingsPage::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (event->type() != QEvent::PaletteChange || !_emptyIcon)
        return;
    _drawSigns();
    if (!_query.isEmpty())
        _find(); // its marks have the colours of the theme
}

void SettingsPage::_refreshStatus()
{
    if (_unsaved) { // on every page, until it is written
        _say(tr("Not saved: the configuration file could not be written. It is tried again at "
                "the next change, and when ngPost closes. The log says why."),
             queueicons::Glyph::Warn);
        return;
    }
    if (_asksPostNowLost) {
        _say(tr("Not saved: whether to ask before \"Post now\" could not be written. Change it "
                "again to try again."),
             queueicons::Glyph::Warn);
        return;
    }
    const QString scope = _query.isEmpty() ? tr(kPageScopes[static_cast<size_t>(_page())])
                                           : tr("Each setting applies as its page says.");
    if (_pending)
        _say(scope, std::nullopt);
    else
        _say(tr("Saved.") + QLatin1Char(' ') + scope, queueicons::Glyph::Check);
}

void SettingsPage::retranslate()
{
    _form.retranslate();
    _servers->retranslate();
    _packing->retranslate();
    _queue->retranslate();
    if (_query.isEmpty())
        _showCurrent();
    else
        _find();
}

void SettingsPage::applyScale(qreal scale)
{
    _scale = scale;
    for (SettingsForm *form : _forms())
        form->applyScale(scale);
    _area->widget()->setMaximumWidth(qRound(kMaxPageWidth * scale));
    _footer->setMaximumWidth(qRound(kMaxPageWidth * scale));
    _footer->setMinimumHeight(qRound(kFooterHeight * scale));
    _groups->setFixedHeight(qRound(kGroupsHeight * scale));
    _refreshNav();
    _drawSigns();
}
