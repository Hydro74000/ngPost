// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The settings, page by page (hmi/SettingsPage.h).
//
//========================================================================

#include "hmi/SettingsPage.h"
#include "NgPost.h"
#include "hmi/QueueIcons.h"
#include "hmi/ServerSettings.h"
#include "vpn/VpnManager.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLocale>
#include <QPalette>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStackedWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <utility>

namespace
{
constexpr int kNavWidth = 210;
constexpr int kControlWidth = 300;
constexpr int kPathWidth = 440;
constexpr int kMaxTextWidth = 900;

constexpr std::array kPageNames = {
    QT_TRANSLATE_NOOP("SettingsPage", "General"),
    QT_TRANSLATE_NOOP("SettingsPage", "Servers"),
    QT_TRANSLATE_NOOP("SettingsPage", "Posting"),
    QT_TRANSLATE_NOOP("SettingsPage", "Preparation"),
    QT_TRANSLATE_NOOP("SettingsPage", "After posting"),
    QT_TRANSLATE_NOOP("SettingsPage", "VPN and network"),
};

//! What a change made on each page applies to.
constexpr std::array kPageScopes = {
    QT_TRANSLATE_NOOP("SettingsPage", "Applies at once."),
    QT_TRANSLATE_NOOP("SettingsPage",
                      "Applies to the next post: one being sent keeps its servers and its "
                      "attempts."),
    QT_TRANSLATE_NOOP("SettingsPage",
                      "Applies to the posts not submitted yet, and to the command line, which "
                      "reads the same file."),
    QT_TRANSLATE_NOOP("SettingsPage",
                      "Applies to the posts not submitted yet, and to the command line, which "
                      "reads the same file."),
    QT_TRANSLATE_NOOP("SettingsPage",
                      "Applies to the next Quick Posts, and to the command line, which reads the "
                      "same file."),
    QT_TRANSLATE_NOOP("SettingsPage", "Applies to the next connection."),
};

//! Never narrower than the value held: one the file gives out of this range is
//! shown as it is, and kept until the user changes it.
void showValue(QSpinBox *box, int least, int most, int value)
{
    const QSignalBlocker blocker(box);
    box->setRange(std::min(least, value), std::max(most, value));
    box->setValue(value);
}

void showChecked(QCheckBox *box, bool checked)
{
    const QSignalBlocker blocker(box);
    box->setChecked(checked);
}

//! Says less than what it explains: the ink of the page, lighter, in any theme.
//! The palette's own secondary ink is too pale to be read on a light window.
class HelpLabel : public QLabel
{
public:
    explicit HelpLabel(QWidget *parent)
        : QLabel(parent)
    {
        setWordWrap(true);
        _lighten();
    }

protected:
    void changeEvent(QEvent *event) override
    {
        QLabel::changeEvent(event);
        if (event->type() == QEvent::PaletteChange || event->type() == QEvent::ParentChange)
            _lighten();
    }

private:
    void _lighten()
    {
        QColor ink = QApplication::palette().color(QPalette::Active, QPalette::WindowText);
        ink.setAlphaF(0.7F);
        if (palette().color(QPalette::Active, QPalette::WindowText) == ink)
            return;
        QPalette own = palette();
        own.setColor(QPalette::WindowText, ink);
        setPalette(own);
    }
};
} // namespace

SettingsPage::SettingsPage(NgPost *ngPost, QWidget *parent)
    : QWidget(parent)
    , _ngPost(ngPost)
{
    setObjectName(QStringLiteral("settingsPage"));
    _buildFrame();
    _buildGeneral();
    _buildServers();
    _buildPosting();
    _buildPreparation();
    _buildAfterPosting();
    _buildVpn();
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
    for (QVBoxLayout *page : std::as_const(_pageLayouts))
        page->addStretch(1); // everything at the top
    applyScale(1.0);
    load();
    showPage(Page::General);
}

void SettingsPage::_buildFrame()
{
    auto *back = _button("closeSettingsButton", QT_TR_NOOP("Back to the posts"));
    back->setIcon(queueicons::inkIcon(queueicons::Glyph::Back));
    connect(back, &QPushButton::clicked, this, &SettingsPage::closeRequested);
    auto *escape = new QShortcut(QKeySequence(Qt::Key_Escape), this);
    escape->setContext(Qt::WidgetWithChildrenShortcut);
    connect(escape, &QShortcut::activated, this, &SettingsPage::closeRequested);

    _nav = new QListWidget(this);
    _nav->setObjectName(QStringLiteral("settingsNav"));
    _nav->setFrameShape(QFrame::NoFrame);
    _nav->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    _nav->setStyleSheet(QStringLiteral("QListWidget { background: transparent; }"
                                       "QListWidget::item { padding: 8px; }"));
    _say(QT_TR_NOOP("Settings"), [this](const QString &text) { _nav->setAccessibleName(text); });

    auto *left = new QWidget(this);
    left->setObjectName(QStringLiteral("settingsNavColumn"));
    left->setFixedWidth(kNavWidth);
    auto *leftLayout = new QVBoxLayout(left);
    leftLayout->setContentsMargins(0, 0, 0, 0);
    leftLayout->addWidget(back);
    leftLayout->addWidget(_nav, 1);

    _title = new QLabel(this);
    _title->setObjectName(QStringLiteral("settingsTitle"));
    _pages = new QStackedWidget(this);
    _pages->setObjectName(QStringLiteral("settingsPages"));
    _status = new QLabel(this);
    _status->setObjectName(QStringLiteral("settingsStatus"));
    _status->setWordWrap(true);

    auto *right = new QVBoxLayout;
    right->setSpacing(12);
    right->addWidget(_title);
    right->addWidget(_pages, 1);
    right->addWidget(_status);

    auto *layout = new QHBoxLayout(this);
    layout->setSpacing(24);
    layout->addWidget(left);
    layout->addLayout(right, 1);
    connect(_nav, &QListWidget::currentRowChanged, this, [this](int row) {
        if (row < 0)
            return;
        _pages->setCurrentIndex(row);
        _title->setText(_nav->item(row)->text());
        _refreshScope();
    });
}

QVBoxLayout *SettingsPage::_addPage(Page page)
{
    auto *area = new QScrollArea(_pages);
    area->setFrameShape(QFrame::NoFrame);
    area->setWidgetResizable(true);
    auto *content = new QWidget(area);
    auto *layout = new QVBoxLayout(content);
    layout->setContentsMargins(0, 0, 8, 0);
    layout->setSpacing(12);
    content->setMaximumWidth(kMaxTextWidth);
    area->setWidget(content);
    _pageLayouts << layout;
    _pages->addWidget(area);

    const char *name = kPageNames[static_cast<size_t>(page)];
    auto *item = new QListWidgetItem(_nav);
    item->setData(Qt::UserRole, static_cast<int>(page));
    _say(name, [this, item, area](const QString &text) {
        item->setText(text);
        area->setAccessibleName(text);
        if (_nav->currentItem() == item)
            _title->setText(text);
    });
    return layout;
}

void SettingsPage::_addSection(QVBoxLayout *layout, const char *name)
{
    auto *label = new QLabel(this);
    QFont bold = label->font();
    bold.setBold(true);
    label->setFont(bold);
    _say(name, [label](const QString &text) { label->setText(text); });
    auto *line = new QFrame(this);
    line->setFrameShape(QFrame::HLine);
    line->setFrameShadow(QFrame::Sunken);
    if (layout->count() > 0)
        layout->addSpacing(10);
    auto *title = new QVBoxLayout;
    title->setSpacing(4);
    title->addWidget(label);
    title->addWidget(line);
    layout->addLayout(title);
}

QLabel *SettingsPage::_addHelp(QVBoxLayout *layout, const char *text)
{
    auto *help = new HelpLabel(this);
    _say(text, [help](const QString &said) { help->setText(said); });
    layout->addWidget(help);
    return help;
}

void SettingsPage::_addRow(QVBoxLayout *layout,
                           const char *label,
                           const char *help,
                           QWidget *control)
{
    auto *texts = new QVBoxLayout;
    texts->setSpacing(2);
    auto *name = new QLabel(this);
    name->setWordWrap(true);
    name->setBuddy(control);
    _say(label, [name, control](const QString &text) {
        name->setText(text);
        control->setAccessibleName(text);
    });
    texts->addWidget(name);
    if (help)
        _addHelp(texts, help);
    auto *row = new QHBoxLayout;
    row->addLayout(texts, 1);
    row->addWidget(control, 0, Qt::AlignVCenter);
    layout->addLayout(row);
}

QCheckBox *SettingsPage::_addCheck(QVBoxLayout *layout,
                                   const char *name,
                                   const char *text,
                                   const char *help)
{
    auto *box = new QCheckBox(this);
    box->setObjectName(QLatin1String(name));
    _say(text, [box](const QString &said) { box->setText(said); });
    auto *texts = new QVBoxLayout;
    texts->setSpacing(2);
    texts->addWidget(box);
    if (help) {
        QLabel *said = _addHelp(texts, help);
        said->setIndent(box->iconSize().width() + 8);
    }
    layout->addLayout(texts);
    return box;
}

QPushButton *SettingsPage::_button(const char *name, const char *text)
{
    auto *button = new QPushButton(this);
    button->setObjectName(QLatin1String(name));
    _say(text, [button](const QString &said) { button->setText(said); });
    return button;
}

QSpinBox *SettingsPage::_spinBox(const char *name)
{
    auto *box = new QSpinBox(this);
    box->setObjectName(QLatin1String(name));
    box->setKeyboardTracking(false); // "1" is not a value while typing 15
    return box;
}

void SettingsPage::_say(const char *source, std::function<void(const QString &)> set)
{
    set(tr(source));
    _texts.push_back({ source, std::move(set) });
}

void SettingsPage::_buildGeneral()
{
    QVBoxLayout *page = _addPage(Page::General);
    _language = new QComboBox(this);
    _language->setObjectName(QStringLiteral("langCB"));
    for (const QString &lang : _ngPost->languages())
        _language->addItem(QIcon(QStringLiteral(":/icons/flag_%1.png").arg(lang.toUpper())),
                           lang.toUpper(),
                           lang);
    connect(_language, &QComboBox::activated, this, [this](int index) {
        emit languagePicked(_language->itemData(index).toString());
        emit changed();
    });
    _addRow(page, QT_TR_NOOP("Language"), nullptr, _language);

    _addSection(page, QT_TR_NOOP("Updates"));
    _checkForUpdates = _addCheck(page,
                                 "checkForUpdatesCB",
                                 QT_TR_NOOP("Check for updates"),
                                 QT_TR_NOOP("Asks GitHub for a new ngPost release at each start."));
    _updateChannel = new QComboBox(this);
    _updateChannel->setObjectName(QStringLiteral("updateChannelCB"));
    for (const char *channel :
         { QT_TR_NOOP("Stable"), QT_TR_NOOP("Unstable"), QT_TR_NOOP("Preview") }) {
        const int at = _updateChannel->count();
        _updateChannel->addItem(QString());
        _say(channel, [this, at](const QString &text) { _updateChannel->setItemText(at, text); });
    }
    _addRow(page,
            QT_TR_NOOP("Update channel"),
            QT_TR_NOOP("Where the updates come from. Choosing another channel looks for its "
                       "newest version at once."),
            _updateChannel);

    _addSection(page, QT_TR_NOOP("Quick Post tabs"));
    _autoClose = _addCheck(page,
                           "autoCloseCB",
                           QT_TR_NOOP("Auto Close Tabs"),
                           QT_TR_NOOP("Closes the tab of a post once it was posted "
                                      "successfully."));
    for (QCheckBox *box : { _checkForUpdates, _autoClose })
        connect(box, &QCheckBox::toggled, this, &SettingsPage::_takeChoices);
}

void SettingsPage::_buildServers()
{
    QVBoxLayout *page = _addPage(Page::Servers);
    _servers = new ServerList(_ngPost, this);
    auto *add = _button("addServerButton", QT_TR_NOOP("Add Server"));
    add->setIcon(queueicons::inkIcon(queueicons::Glyph::Plus));
    connect(add, &QPushButton::clicked, _servers, &ServerList::addServer);
    connect(_servers, &ServerList::changed, this, &SettingsPage::serversChanged);
    page->addWidget(add, 0, Qt::AlignLeft);
    page->addWidget(_servers);

    _addSection(page, QT_TR_NOOP("Transfer"));
    _retries = _spinBox("nbRetrySB");
    _addRow(page,
            QT_TR_NOOP("Attempts for each article"),
            QT_TR_NOOP("How often an article a server refuses is tried again. A post being sent "
                       "keeps the number it started with."),
            _retries);
    _threads = _spinBox("threadSB");
    _addRow(page,
            QT_TR_NOOP("Threads"),
            QT_TR_NOOP("The connections are spread over them."),
            _threads);
    _articleSize = _spinBox("articleSizeSB");
    QLocale digits = QLocale::c();
    digits.setNumberOptions(QLocale::OmitGroupSeparator | QLocale::RejectGroupSeparator);
    _articleSize->setLocale(digits);
    _articleSize->setSingleStep(1024);
    _say(QT_TR_NOOP(" bytes"), [this](const QString &text) { _articleSize->setSuffix(text); });
    _addRow(page,
            QT_TR_NOOP("Article size"),
            QT_TR_NOOP("Leave it as it is unless your provider asks for another one."),
            _articleSize);
    connect(_retries, &QSpinBox::valueChanged, this, &SettingsPage::_takeRetries);
    connect(_threads, &QSpinBox::valueChanged, this, &SettingsPage::_takeThreads);
    connect(_articleSize, &QSpinBox::valueChanged, this, &SettingsPage::_takeArticleSize);
}

void SettingsPage::_buildPosting()
{
    QVBoxLayout *page = _addPage(Page::Posting);
    _addSection(page, QT_TR_NOOP("Poster"));
    _fromMode = new QComboBox(this);
    _fromMode->setObjectName(QStringLiteral("fromModeCB"));
    _fromMode->setMinimumWidth(kControlWidth);
    for (const char *choice : { QT_TR_NOOP("Random, another one for each post"),
                                QT_TR_NOOP("Random, the same until ngPost closes"),
                                QT_TR_NOOP("Always the address below"),
                                QT_TR_NOOP("The address below, until ngPost closes") }) {
        const int at = _fromMode->count();
        _fromMode->addItem(QString());
        _say(choice, [this, at](const QString &text) { _fromMode->setItemText(at, text); });
    }
    _addRow(page,
            QT_TR_NOOP("Email address"),
            QT_TR_NOOP("Everyone sees it on the posts."),
            _fromMode);

    auto *address = new QWidget(this);
    auto *line = new QHBoxLayout(address);
    line->setContentsMargins(0, 0, 0, 0);
    _from = new QLineEdit(address);
    _from->setObjectName(QStringLiteral("fromEdit"));
    _genFrom = new QPushButton(QIcon(QStringLiteral(":/icons/genKey.png")), {}, address);
    _genFrom->setObjectName(QStringLiteral("genPoster"));
    _say(QT_TR_NOOP("generate random Poster"), [this](const QString &text) {
        _genFrom->setToolTip(text);
        _genFrom->setAccessibleName(text);
    });
    line->addWidget(_from, 1);
    line->addWidget(_genFrom);
    address->setMinimumWidth(kControlWidth);
    address->setFocusProxy(_from);
    _addRow(page, QT_TR_NOOP("Address"), nullptr, address);
    _say(QT_TR_NOOP("Address"), [this](const QString &text) { _from->setAccessibleName(text); });
    _fromHidden = _addHelp(page,
                           QT_TR_NOOP("Not used now: with \"Subjects and poster\" obfuscated "
                                      "(Preparation), each article gets a random one."));
    _fromHidden->setObjectName(QStringLiteral("fromHiddenLabel"));

    _addSection(page, QT_TR_NOOP("Newsgroups"));
    _groups = new QPlainTextEdit(this);
    _groups->setObjectName(QStringLiteral("groupsEdit"));
    _groups->setTabChangesFocus(true);
    _groups->setFixedHeight(110);
    _groups->installEventFilter(this); // taken when it loses the focus
    _say(QT_TR_NOOP("Newsgroups"),
         [this](const QString &text) { _groups->setAccessibleName(text); });
    page->addWidget(_groups);
    _addHelp(page, QT_TR_NOOP("Where to post, separated by commas, spaces or new lines."));

    connect(_fromMode, &QComboBox::activated, this, &SettingsPage::_pickFrom);
    connect(_from, &QLineEdit::editingFinished, this, &SettingsPage::_takeFrom);
    connect(_groups, &QPlainTextEdit::textChanged, this, [this] {
        if (_groups->toPlainText() != _groupsShown)
            showUnsaved();
    });
    connect(_genFrom, &QPushButton::clicked, this, &SettingsPage::_drawFrom);
}

void SettingsPage::_buildPreparation()
{
    QVBoxLayout *page = _addPage(Page::Preparation);
    _addSection(page, QT_TR_NOOP("New posts"));
    _packing = _addCheck(page,
                         "autoCompressCB",
                         QT_TR_NOOP("Enable compression by default on posts"),
                         QT_TR_NOOP("Every new Quick Post starts with the options ticked in the "
                                    "Compression Settings: archive, random name, random password, "
                                    "PAR2 repair files. The Auto Posting tab keeps its own "
                                    "options."));
    auto *compression = _button("compressionSettingsBtn", QT_TR_NOOP("Compression Settings"));
    connect(compression, &QPushButton::clicked, this, &SettingsPage::compressionSettingsRequested);
    _addRow(page,
            QT_TR_NOOP("Archives"),
            QT_TR_NOOP("The tool, the folder and the size of the volumes, the default password, "
                       "and the options of the new posts."),
            compression);
    auto *par2 = _button("par2SettingsButton", QT_TR_NOOP("PAR2 Settings…"));
    connect(par2, &QPushButton::clicked, this, &SettingsPage::par2SettingsRequested);
    _addRow(page,
            QT_TR_NOOP("PAR2 repair files"),
            QT_TR_NOOP("How much can be repaired, and the tool that makes them."),
            par2);

    _addSection(page, QT_TR_NOOP("Obfuscation"));
    _obfuscateArticles = _addCheck(page,
                                   "obfuscateMsgIdCB",
                                   QT_TR_NOOP("Subjects and poster"),
                                   QT_TR_NOOP("Each article gets a random subject and a random "
                                              "poster: keep the NZB file, nothing else finds the "
                                              "post."));
    _obfuscateFileName = _addCheck(page,
                                   "obfuscateFileNameCB",
                                   QT_TR_NOOP("File names"),
                                   QT_TR_NOOP("With an archive only: the files are renamed before "
                                              "they go in it. Once extracted, they no longer have "
                                              "their real name nor their extension."));
    _keepNfoExtension = _addCheck(page,
                                  "keepNfoExtensionCB",
                                  QT_TR_NOOP("Keep the .nfo readable"),
                                  QT_TR_NOOP("The .nfo stays in the archive and is also posted "
                                             "next to it, under the name of the archive: anyone "
                                             "can read it."));
    connect(_packing, &QCheckBox::toggled, this, [this](bool enabled) {
        emit packingDefaultsToggled(enabled);
        emit changed();
    });
    for (QCheckBox *box : { _obfuscateArticles, _obfuscateFileName, _keepNfoExtension })
        connect(box, &QCheckBox::toggled, this, &SettingsPage::_takeChoices);
}

void SettingsPage::_buildAfterPosting()
{
    QVBoxLayout *page = _addPage(Page::AfterPosting);
    _addSection(page, QT_TR_NOOP("NZB files"));
    auto *folder = new QWidget(this);
    auto *line = new QHBoxLayout(folder);
    line->setContentsMargins(0, 0, 0, 0);
    _nzbPath = new QLineEdit(folder);
    _nzbPath->setObjectName(QStringLiteral("nzbPathEdit"));
    _nzbPathButton = new QPushButton(QStringLiteral("..."), folder);
    _nzbPathButton->setObjectName(QStringLiteral("nzbPathButton"));
    _say(QT_TR_NOOP("Select a Folder"), [this](const QString &text) {
        _nzbPathButton->setToolTip(text);
        _nzbPathButton->setAccessibleName(text);
    });
    line->addWidget(_nzbPath, 1);
    line->addWidget(_nzbPathButton);
    folder->setMinimumWidth(kPathWidth);
    folder->setFocusProxy(_nzbPath);
    _addRow(page, QT_TR_NOOP("Folder of the NZB files"), nullptr, folder);
    _say(QT_TR_NOOP("Folder of the NZB files"),
         [this](const QString &text) { _nzbPath->setAccessibleName(text); });
    _nzbPathError = new QLabel(this);
    _nzbPathError->setObjectName(QStringLiteral("nzbPathError"));
    _nzbPathError->setWordWrap(true);
    _nzbPathError->setTextFormat(Qt::PlainText);
    page->addWidget(_nzbPathError);
    _copyNfo = _addCheck(page,
                         "nzbCopyNfoCB",
                         QT_TR_NOOP("Copy the .nfo next to the NZB"),
                         QT_TR_NOOP("When the posted files hold one. It stays on this computer. "
                                    "Each post can still change it in its own tab."));
    connect(_nzbPath, &QLineEdit::editingFinished, this, &SettingsPage::_takeNzbPath);
    connect(_nzbPathButton, &QPushButton::clicked, this, &SettingsPage::_browseNzbPath);
    connect(_copyNfo, &QCheckBox::toggled, this, &SettingsPage::_takeChoices);
}

void SettingsPage::_buildVpn()
{
    QVBoxLayout *page = _addPage(Page::Vpn);
    auto *settings = _button("vpnSettingsBtn", QT_TR_NOOP("VPN settings..."));
    connect(settings, &QPushButton::clicked, this, &SettingsPage::vpnSettingsRequested);
    _addRow(page,
            QT_TR_NOOP("VPN"),
            QT_TR_NOOP("Tunnel ngPost connections through OpenVPN or WireGuard (the rest of the "
                       "system is unaffected)"),
            settings);
    _vpnState = new QLabel(this);
    _vpnState->setObjectName(QStringLiteral("vpnStateLbl"));
    page->addWidget(_vpnState);
    _nav->item(static_cast<int>(Page::Vpn))->setHidden(!VpnManager::vpnPlatformSupported());
}

void SettingsPage::showPage(Page page)
{
    _nav->setCurrentRow(static_cast<int>(page));
}

void SettingsPage::load()
{
    {
        const QSignalBlocker blocker(_language);
        _language->setCurrentIndex(_language->findData(_ngPost->_lang.toLower()));
    }
    showChecked(_checkForUpdates, _ngPost->_checkForUpdates);
    showChecked(_autoClose, _ngPost->_autoCloseTabs);
    _servers->load();
    showValue(_retries, 0, 15, _ngPost->nbRetry());
    showValue(_threads, 1, 50, _ngPost->_nbThreads);
    showValue(_articleSize, 100000, 10000000, static_cast<int>(NgPost::articleSize()));

    if (_ngPost->_genFrom)
        _fromMode->setCurrentIndex(static_cast<int>(From::EachPost));
    else if (_ngPost->_saveFrom)
        _fromMode->setCurrentIndex(static_cast<int>(From::Fixed));
    else if (_fromMode->currentIndex() != static_cast<int>(From::ThisSession))
        _fromMode->setCurrentIndex(static_cast<int>(From::Session));
    _showGroups();

    showChecked(_packing, _ngPost->_packAuto);
    showChecked(_obfuscateArticles, _ngPost->_obfuscateArticles);
    showChecked(_obfuscateFileName, _ngPost->_obfuscateFileName);
    showChecked(_keepNfoExtension, _ngPost->_keepNfoExtension);
    _refreshFrom();

    _nzbPath->setText(_ngPost->_nzbPath);
    _nzbPathError->hide();
    showChecked(_copyNfo, _ngPost->_copyNfoWithNzb);
}

void SettingsPage::commit()
{
    for (QSpinBox *box : { _retries, _threads, _articleSize })
        box->interpretText();
    _takeFrom();
    _takeGroups();
    _takeNzbPath();
}

void SettingsPage::_takeChoices()
{
    _set(_ngPost->_checkForUpdates, _checkForUpdates->isChecked());
    _set(_ngPost->_autoCloseTabs, _autoClose->isChecked());
    _set(_ngPost->_obfuscateArticles, _obfuscateArticles->isChecked());
    _set(_ngPost->_obfuscateFileName, _obfuscateFileName->isChecked());
    _set(_ngPost->_keepNfoExtension, _keepNfoExtension->isChecked());
    if (_ngPost->_copyNfoWithNzb != _copyNfo->isChecked()) {
        _set(_ngPost->_copyNfoWithNzb, _copyNfo->isChecked());
        emit copyNfoToggled();
    }
    _refreshFrom();
}

void SettingsPage::_takeThreads()
{
    _set(_ngPost->_nbThreads, _threads->value());
}

void SettingsPage::_takeRetries()
{
    const auto retries = static_cast<ushort>(_retries->value());
    if (retries == _ngPost->nbRetry())
        return;
    _ngPost->setNbRetry(retries);
    emit changed();
}

void SettingsPage::_takeArticleSize()
{
    if (_articleSize->value() == NgPost::articleSize())
        return;
    NgPost::sArticleSize = _articleSize->value();
    emit changed();
}

void SettingsPage::_pickFrom(int index)
{
    const auto choice = static_cast<From>(index);
    _set(_ngPost->_genFrom, choice == From::EachPost);
    // The saved address stays in the file while each post draws its own.
    if (choice != From::EachPost)
        _set(_ngPost->_saveFrom, choice == From::Fixed);
    if (choice == From::Session)
        _drawFrom();
    _refreshFrom();
}

void SettingsPage::_drawFrom()
{
    _set(_ngPost->_from, _ngPost->escapeXML(_ngPost->randomFrom()).toStdString());
    _refreshFrom();
}

QString SettingsPage::_heldFrom() const
{
    return _ngPost->xml2txt(_ngPost->_from.c_str());
}

void SettingsPage::_refreshFrom()
{
    const bool shown = !_ngPost->_obfuscateArticles;
    const auto choice = static_cast<From>(_fromMode->currentIndex());
    _from->setText(_heldFrom());
    _fromMode->setEnabled(shown);
    _from->setEnabled(shown && (choice == From::Fixed || choice == From::ThisSession));
    _genFrom->setEnabled(shown && choice != From::EachPost);
    _fromHidden->setVisible(!shown);
}

void SettingsPage::_takeFrom()
{
    QString from = _from->text().trimmed();
    if (from.isEmpty() || from == _heldFrom() || !_from->isEnabled()) {
        _from->setText(_heldFrom());
        return;
    }
    static const QRegularExpression email("\\w+@\\w+\\.\\w+");
    if (!email.match(from).hasMatch())
        from += QStringLiteral("@%1.com").arg(_ngPost->aticleSignature().c_str());
    _set(_ngPost->_from, _ngPost->escapeXML(from).toStdString());
    _from->setText(_heldFrom());
}

void SettingsPage::_takeGroups()
{
    // Not touched here: not a change, however the file writes it.
    if (_groups->toPlainText() == _groupsShown)
        return;
    // Pasted over several lines, or with spaces: one line of names in the file.
    static const QRegularExpression separators(QStringLiteral("[,\\s]+"));
    const QString groups =
        _groups->toPlainText().split(separators, Qt::SkipEmptyParts).join(QLatin1Char(','));
    if (!groups.isEmpty() && groups != _ngPost->groups()) {
        _ngPost->updateGroups(groups);
        emit changed();
    }
    _showGroups();
}

void SettingsPage::_showGroups()
{
    _groupsShown = _ngPost->groups();
    if (_groups->toPlainText() != _groupsShown)
        _groups->setPlainText(_groupsShown);
}

void SettingsPage::_takeNzbPath()
{
    if (_nzbPath->text() == _ngPost->_nzbPath) {
        _nzbPath->setModified(false);
        _nzbPathError->hide();
        return;
    }
    const QFileInfo folder(_nzbPath->text());
    if (!folder.isDir() || !folder.isWritable()) {
        // What was typed stays, to be corrected: leaving the settings drops it.
        _nzbPathError->setText(tr("This folder does not exist, or nothing can be written in it. "
                                  "The NZB files still go to %1.")
                                   .arg(QDir::toNativeSeparators(_ngPost->_nzbPath)));
        _nzbPathError->show();
        return;
    }
    _nzbPathError->hide();
    const QString path = folder.absoluteFilePath();
    const bool other = path != _ngPost->_nzbPath;
    _set(_ngPost->_nzbPath, path);
    _nzbPath->setText(path);
    if (other)
        emit nzbFolderChanged(path);
}

void SettingsPage::_browseNzbPath()
{
    const auto shutdownHold = _ngPost->holdShutdown();
    const QString path = QFileDialog::getExistingDirectory(this,
                                                           tr("Select a Folder"),
                                                           _nzbPath->text(),
                                                           QFileDialog::ShowDirsOnly);
    if (path.isEmpty())
        return;
    _nzbPath->setText(path);
    _takeNzbPath();
}

bool SettingsPage::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == _groups && event->type() == QEvent::FocusOut)
        _takeGroups();
    return QWidget::eventFilter(watched, event);
}

void SettingsPage::showPackingDefaults(bool enabled)
{
    showChecked(_packing, enabled);
}

void SettingsPage::showVpnState(const QString &state)
{
    _vpnState->setText(state);
}

void SettingsPage::showSaved(bool written)
{
    _unsaved = !written;
    _refreshScope();
    // Not while something typed is still to be taken.
    if (written && !_typing())
        _status->setText(QStringLiteral("\u2713 ") + tr("Saved.") + QLatin1Char(' ')
                         + _status->text());
}

bool SettingsPage::_typing() const
{
    const auto typed = [](const QSpinBox *box) {
        return box->locale().toInt(box->cleanText()) != box->value();
    };
    return _from->isModified() || _nzbPath->isModified() || _groups->toPlainText() != _groupsShown
        || typed(_retries) || typed(_threads) || typed(_articleSize);
}

void SettingsPage::showUnsaved()
{
    _refreshScope();
}

void SettingsPage::_refreshScope()
{
    if (_unsaved) { // on every page, until it is written
        _status->setText(QStringLiteral("\u26a0 ")
                         + tr("Not saved: the configuration file could not be written. It is "
                              "tried again at the next change, and when ngPost closes. The "
                              "log says why."));
        return;
    }
    const int row = std::max(0, _nav->currentRow());
    _status->setText(tr(kPageScopes[static_cast<size_t>(row)]));
}

void SettingsPage::retranslate()
{
    for (const Text &text : _texts)
        text.set(tr(text.source));
    _servers->retranslate();
    _refreshScope();
}

void SettingsPage::applyScale(qreal scale)
{
    const int button = qRound(24 * scale);
    const int icon = qRound(16 * scale);
    _genFrom->setFixedSize(button, button);
    _genFrom->setIconSize(QSize(icon, icon));
    _nzbPathButton->setMaximumWidth(qRound(30 * scale));
    findChild<QWidget *>(QStringLiteral("settingsNavColumn"))
        ->setFixedWidth(qRound(kNavWidth * scale));
    // From the page's own font: the zoom gives every label the same size first.
    QFont title = font();
    title.setBold(true);
    if (title.pointSizeF() > 0)
        title.setPointSizeF(title.pointSizeF() * 1.35);
    else
        title.setPixelSize(qRound(title.pixelSize() * 1.35));
    _title->setFont(title);
}
