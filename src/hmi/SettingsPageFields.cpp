// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The settings, page by page: the fields, and what they give NgPost
// (hmi/SettingsPage.h).
//
//========================================================================

#include "hmi/SettingsPage.h"
#include "NgPost.h"
#include "hmi/AfterPostingSettings.h"
#include "hmi/PackingSettings.h"
#include "hmi/QueueIcons.h"
#include "hmi/QueueSettings.h"
#include "hmi/ServerSettings.h"
#include "hmi/UiTheme.h"
#include "hmi/WelcomeDialog.h"
#include "nntp/Nntp.h"
#include "utils/PathHelper.h"
#include "vpn/VpnManager.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QThread>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <initializer_list>
#include <utility>

using settingsform::showChecked;
using settingsform::showValue;

namespace
{
constexpr int kAdvisedRetries = 5;
constexpr int kZoomStep = 10;
constexpr int kMsPerSec = 1000;
constexpr int kMaxPort = 65535;
} // namespace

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
    _form.addRow(page, QT_TR_NOOP("Language"), nullptr, _language, "lang");
    _buildWindow(page);

    _form.addSection(page, QT_TR_NOOP("Updates"));
    _checkForUpdates = _form.addCheck(page,
                                      "checkForUpdatesCB",
                                      QT_TR_NOOP("Check for updates"),
                                      QT_TR_NOOP(
                                          "Asks GitHub for a new ngPost release at each start."),
                                      "CHECK_FOR_UPDATES");
    _updateChannel = _form.choices("updateChannelCB",
                                   { QT_TR_NOOP("Stable"),
                                     QT_TR_NOOP("Unstable"),
                                     QT_TR_NOOP("Preview") });
    _form.addRow(page,
                 QT_TR_NOOP("Update channel"),
                 QT_TR_NOOP("Where the updates come from. Choosing another channel looks for its "
                            "newest version at once."),
                 _updateChannel,
                 "UPDATE_CHANNEL");

    _form.addSection(page, QT_TR_NOOP("Quick Post tabs"));
    _autoClose = _form.addCheck(page,
                                "autoCloseCB",
                                QT_TR_NOOP("Auto Close Tabs"),
                                QT_TR_NOOP("Closes the tab of a post once it was posted "
                                           "successfully."),
                                "AUTO_CLOSE_TABS");
    for (QCheckBox *box : { _checkForUpdates, _autoClose })
        connect(box, &QCheckBox::toggled, this, &SettingsPage::_takeChoices);
    _buildGeneralAdvanced(_form.addAdvanced(page,
                                            "generalAdvancedButton",
                                            QT_TR_NOOP("Advanced options: log file, command that "
                                                       "switches the computer off")));
}

void SettingsPage::_buildWindow(QVBoxLayout *page)
{
    _form.addSection(page, QT_TR_NOOP("Window"));
    _theme = _form.choices("themeCB",
                           { QT_TR_NOOP("Auto (follows the system)"),
                             QT_TR_NOOP("Light"),
                             QT_TR_NOOP("Dark") });
    const std::array modes = { uitheme::Mode::Auto, uitheme::Mode::Light, uitheme::Mode::Dark };
    for (size_t at = 0; at < modes.size(); ++at)
        _theme->setItemData(static_cast<int>(at), uitheme::name(modes.at(at)));
    _form.addRow(page, QT_TR_NOOP("Colors"), nullptr, _theme, "UI_THEME");
    connect(_theme, &QComboBox::activated, this, [this](int index) {
        emit themePicked(_theme->itemData(index).toString());
    });
    _zoom = _form.spinBox("zoomSB");
    _zoom->setSuffix(QStringLiteral(" %"));
    _zoom->setSingleStep(kZoomStep);
    _form.addRow(page,
                 QT_TR_NOOP("Zoom"),
                 QT_TR_NOOP("The size of the texts and of the buttons, from 80 to 150 %."),
                 _zoom,
                 "UI_ZOOM");
    connect(_zoom, &QSpinBox::valueChanged, this, &SettingsPage::zoomPicked);
    _startPage = new QComboBox(this);
    _startPage->setObjectName(QStringLiteral("startPageCB"));
    _form.setWidth(_startPage, settingsform::kListWidth);
    _form.addRow(page,
                 QT_TR_NOOP("Page shown at startup"),
                 QT_TR_NOOP("A right click on a page of the list on the left picks it too."),
                 _startPage);
    connect(_startPage, &QComboBox::activated, this, [this](int index) {
        emit startPagePicked(_startPage->itemData(index).toInt());
    });
}

void SettingsPage::showStartPages(const QList<std::pair<QString, int>> &pages, int current)
{
    _startPage->clear();
    for (const auto &[name, id] : pages)
        _startPage->addItem(name, id);
    _startPage->setCurrentIndex(std::max(0, _startPage->findData(current)));
}

void SettingsPage::showLook()
{
    _theme->setCurrentIndex(std::max(0, _theme->findData(_ngPost->uiTheme())));
    showValue(_zoom, 80, 150, static_cast<int>(_ngPost->uiZoom()));
}

void SettingsPage::_buildGeneralAdvanced(QVBoxLayout *page)
{
    _logInFile = _form.addCheck(page,
                                "logInFileCB",
                                QT_TR_NOOP("Write the log in a file"),
                                nullptr,
                                "LOG_IN_FILE");
    _logFile = _form.addNote("logFileLabel");
    connect(_logInFile, &QCheckBox::toggled, this, [this](bool on) {
        if (_ngPost->logInFile(on))
            emit changed();
        showChecked(_logInFile, _ngPost->logsInFile());
    });
    _shutdown = new QLineEdit(this);
    _shutdown->setObjectName(QStringLiteral("shutdownCommandEdit"));
    _form.setWidth(_shutdown, settingsform::kFolderWidth + 80);
    _form.addRow(page,
                 QT_TR_NOOP("Command that switches the computer off"),
                 QT_TR_NOOP("Run once everything is posted, when \"At the end\" says so in the "
                            "bottom bar. Any other command can take its place."),
                 _shutdown,
                 "SHUTDOWN_CMD");
    _texts.add({ { _shutdown }, _form.addError("shutdownCommandError"), [this] {
        return QStringList(_ngPost->_shutdownCmd);
    }, [this](const QStringList &typed) {
        const QString command = typed.first().trimmed();
        if (QProcess::splitCommand(command).isEmpty())
            return tr("A command is needed: the computer would stay on.");
        _set(_ngPost->_shutdownCmd, command);
        return QString();
    } });
}

void SettingsPage::_buildServers()
{
    QVBoxLayout *page = _addPage(Page::Servers);
    _servers = new ServerList(_ngPost, this);
    connect(_addServer, &QPushButton::clicked, _servers, &ServerList::addServer);
    connect(_servers, &ServerList::changed, this, &SettingsPage::serversChanged);
    _form.addWide(page,
                  QT_TR_NOOP("Servers"),
                  _servers,
                  "SERVER, HOST, PORT, SSL, USER, PASS, CONNECTION, ENABLED, NZBCHECK, useVpn");

    _form.addSection(page, QT_TR_NOOP("Connection"));
    _onConnectionLost = _form.choices("connectionLostCB",
                                      { QT_TR_NOOP("Resume automatically"),
                                        QT_TR_NOOP("Stop the post") });
    _form.addRow(page,
                 QT_TR_NOOP("When the network is lost"),
                 QT_TR_NOOP("The articles already confirmed are never sent again: a post that "
                            "stopped is resumed from the History."),
                 _onConnectionLost,
                 "NO_RESUME_AUTO");
    connect(_onConnectionLost, &QComboBox::activated, this, [this](int index) {
        _set(_ngPost->_tryResumePostWhenConnectionLost, index == 0);
    });

    page = _form.addAdvanced(page,
                             "serversAdvancedButton",
                             QT_TR_NOOP("Advanced options: attempts, waiting times, threads, "
                                        "article size"));
    _retries = _form.spinBox("nbRetrySB");
    _form.addRow(page,
                 QT_TR_NOOP("Attempts for each article"),
                 QT_TR_NOOP("How often an article a server refuses is tried again. A post being "
                            "sent keeps the number it started with."),
                 _retries,
                 "retry");
    _buildDelays(page);
    _threads = _form.spinBox("threadSB");
    _form.addRow(page,
                 QT_TR_NOOP("Threads"),
                 QT_TR_NOOP("The connections are spread over them."),
                 _threads,
                 "thread");
    _articleSize = _form.spinBox("articleSizeSB");
    _form.setWidth(_articleSize, settingsform::kNumberWidth + 40);
    QLocale digits = QLocale::c();
    digits.setNumberOptions(QLocale::OmitGroupSeparator | QLocale::RejectGroupSeparator);
    _articleSize->setLocale(digits);
    _articleSize->setSingleStep(1024);
    _form.say(QT_TR_NOOP(" bytes"), [this](const QString &text) { _articleSize->setSuffix(text); });
    _form.addRow(page,
                 QT_TR_NOOP("Article size"),
                 QT_TR_NOOP("Leave it as it is unless your provider asks for another one."),
                 _articleSize,
                 "article_size");
    connect(_retries, &QSpinBox::valueChanged, this, &SettingsPage::_takeRetries);
    connect(_threads, &QSpinBox::valueChanged, this, &SettingsPage::_takeThreads);
    connect(_articleSize, &QSpinBox::valueChanged, this, &SettingsPage::_takeArticleSize);
}

void SettingsPage::_buildDelays(QVBoxLayout *page)
{
    _resumeWait = _form.spinBox("resumeWaitSB");
    _form.addRow(page,
                 QT_TR_NOOP("Wait before trying again"),
                 QT_TR_NOOP("When no server answers any more, before each new attempt."),
                 _resumeWait,
                 "RESUME_WAIT");
    _socketTimeout = _form.spinBox("socketTimeoutSB");
    _form.addRow(page,
                 QT_TR_NOOP("Silence that ends a connection"),
                 QT_TR_NOOP("A connection where nothing happens for that long is opened again."),
                 _socketTimeout,
                 "SOCK_TIMEOUT");
    _form.say(QT_TR_NOOP(" s"), [this](const QString &text) {
        for (QSpinBox *box : { _resumeWait, _socketTimeout })
            box->setSuffix(text);
    });
    connect(_resumeWait, &QSpinBox::valueChanged, this, [this](int seconds) {
        _set(_ngPost->_waitDurationBeforeAutoResume, static_cast<ushort>(seconds));
    });
    connect(_socketTimeout, &QSpinBox::valueChanged, this, [this](int seconds) {
        if (_ngPost->_socketTimeOut.exchange(seconds * kMsPerSec) != seconds * kMsPerSec)
            emit changed();
    });
}

void SettingsPage::_buildPosting()
{
    QVBoxLayout *page = _addPage(Page::Posting);
    _form.addSection(page, QT_TR_NOOP("Poster"));
    _fromMode = _form.choices("fromModeCB",
                              { QT_TR_NOOP("Random, another one for each post"),
                                QT_TR_NOOP("Random, the same until ngPost closes"),
                                QT_TR_NOOP("Always the address below"),
                                QT_TR_NOOP("The address below, until ngPost closes") });
    _form.setWidth(_fromMode, settingsform::kListWidth + 80); // its texts are long
    _form.addRow(page,
                 QT_TR_NOOP("Email address"),
                 QT_TR_NOOP("Everyone sees it on the posts."),
                 _fromMode,
                 "GEN_FROM, FROM");

    _from = new QLineEdit(this);
    _from->setObjectName(QStringLiteral("fromEdit"));
    _form.setWidth(_from, settingsform::kFolderWidth);
    _genFrom = new QPushButton(this);
    _genFrom->setIcon(queueicons::inkIcon(queueicons::Glyph::Dice));
    _genFrom->setObjectName(QStringLiteral("genPoster"));
    _form.say(QT_TR_NOOP("generate random Poster"), [this](const QString &text) {
        _genFrom->setToolTip(text);
        _genFrom->setAccessibleName(text);
    });
    QWidget *address = _form.group({ _from, _genFrom });
    address->setFocusProxy(_from);
    _form.addRow(page, QT_TR_NOOP("Address"), nullptr, address, "FROM");
    _fromHidden = _form.addHelp(QT_TR_NOOP("Not used now: with \"Subjects and poster\" obfuscated "
                                           "(Preparation), each article gets a random one."));
    _fromHidden->setObjectName(QStringLiteral("fromHiddenLabel"));

    _form.addSection(page, QT_TR_NOOP("Newsgroups"));
    _groups = new QPlainTextEdit(this);
    _groups->setObjectName(QStringLiteral("groupsEdit"));
    _groups->setTabChangesFocus(true);
    _groups->setFixedHeight(110);
    _groups->installEventFilter(this); // taken when it loses the focus
    _form.addWide(page, QT_TR_NOOP("Newsgroups"), _groups, "GROUPS");
    _form.addHelp(QT_TR_NOOP("Where to post, separated by commas, spaces or new lines."));

    _groupPolicy = _form.choices("groupPolicyCB",
                                 { QT_TR_NOOP("In all of them"),
                                   QT_TR_NOOP("In one of them, drawn for each post"),
                                   QT_TR_NOOP("In one of them, drawn for each file") });
    _form.addRow(page,
                 QT_TR_NOOP("With several newsgroups, post"),
                 QT_TR_NOOP("For each file, only when the subjects are obfuscated."),
                 _groupPolicy,
                 "GROUP_POLICY");
    connect(_groupPolicy, &QComboBox::activated, this, [this](int index) {
        _set(_ngPost->_groupPolicy, static_cast<NgPost::GROUP_POLICY>(index)); // their order
    });
    _buildPostingAdvanced(_form.addAdvanced(page,
                                            "postingAdvancedButton",
                                            QT_TR_NOOP("Advanced options: message identifiers")));

    connect(_fromMode, &QComboBox::activated, this, &SettingsPage::_pickFrom);
    connect(_from, &QLineEdit::editingFinished, this, &SettingsPage::_takeFrom);
    connect(_groups, &QPlainTextEdit::textChanged, this, [this] {
        if (_groups->toPlainText() != _groupsShown)
            showUnsaved();
    });
    connect(_genFrom, &QPushButton::clicked, this, &SettingsPage::_drawFrom);
}

void SettingsPage::_buildPostingAdvanced(QVBoxLayout *page)
{
    _msgId = new QLineEdit(this);
    _msgId->setObjectName(QStringLiteral("msgIdEdit"));
    _form.setWidth(_msgId, settingsform::kFolderWidth);
    // "<32 letters@suffix>": a longer identifier would be refused.
    _msgId->setMaxLength(Nntp::MAX_MSG_ID_LEN - 35);
    _form.addRow(page,
                 QT_TR_NOOP("End of the message identifiers"),
                 QT_TR_NOOP("What follows the @ of each article, visible to everyone. A post being "
                            "sent keeps the one it started with."),
                 _msgId,
                 "msg_id");
    _texts.add({ { _msgId }, _form.addError("msgIdError"), [this] {
        return QStringList(_ngPost->msgIdSuffix());
    }, [this](const QStringList &typed) {
        // What an identifier is made of: anything else would be refused by the
        // servers, article after article.
        static const QRegularExpression valid(QStringLiteral("^[A-Za-z0-9]([A-Za-z0-9._-]*"
                                                             "[A-Za-z0-9])?$"));
        const QString suffix = typed.first().trimmed();
        if (!valid.match(suffix).hasMatch())
            return tr("Only letters, digits, dots and hyphens.");
        if (suffix != _ngPost->msgIdSuffix()) {
            _ngPost->setMsgIdSuffix(suffix);
            emit changed();
        }
        return QString();
    } });
}

void SettingsPage::_buildPreparation()
{
    QVBoxLayout *page = _addPage(Page::Preparation);
    _packing = new PackingSettings(_ngPost, this);
    page->addWidget(_packing);
    connect(_packing, &PackingSettings::changed, this, [this] {
        _refreshFrom(); // the address is not used with every protection
        emit changed();
    });
    connect(_packing, &PackingSettings::edited, this, &SettingsPage::showUnsaved);
    connect(_packing, &PackingSettings::newPostsChanged, this, &SettingsPage::newPostsChanged);
    connect(_packing,
            &PackingSettings::autoPostingRequested,
            this,
            &SettingsPage::autoPostingRequested);
    connect(_packing,
            &PackingSettings::par2SettingsRequested,
            this,
            &SettingsPage::par2SettingsRequested);
}

void SettingsPage::_buildAuto()
{
    // Its rules are on its own page: only found from here.
    QVBoxLayout *page = _addPanel(kAutoPanel, QT_TR_NOOP("Auto Post"));
    const std::initializer_list<std::pair<const char *, const char *>> rules = {
        { QT_TR_NOOP("Folder"), "inputDir" },
        { QT_TR_NOOP("Protection"), "AUTO_PACK" },
        { QT_TR_NOOP("Archive name"), "AUTO_PACK, AUTO_LENGTH_NAME" },
        { QT_TR_NOOP("Archive password"), "AUTO_PASS, AUTO_LENGTH_PASS" },
        { QT_TR_NOOP("PAR2 repair files"), "AUTO_PAR2_PCT" },
        { QT_TR_NOOP("Obfuscation"), "AUTO_OBFUSCATE" },
        { QT_TR_NOOP("Keep the archives on disk"), "AUTO_KEEP_RAR" },
        { QT_TR_NOOP("Add the .nfo of the same name"), "AUTO_INCLUDE_NFO" },
        { QT_TR_NOOP("Monitored extensions"), "MONITOR_EXTENSIONS" },
        { QT_TR_NOOP("Monitored folders"), "MONITOR_IGNORE_DIR" },
        { QT_TR_NOOP("Monitoring delay"), "MONITOR_SEC_DELAY_SCAN" },
        { QT_TR_NOOP("NZB subfolders"), "MONITOR_NZB_FOLDERS" },
    };
    for (const auto &[label, keys] : rules) {
        QPushButton *open = _form.button("openAutoButton", QT_TR_NOOP("Open Auto Post…"));
        uitheme::setLook(open, "link");
        connect(open, &QPushButton::clicked, this, &SettingsPage::autoPostingRequested);
        _form.addRow(page, label, nullptr, open, keys);
    }
}

void SettingsPage::_buildQueue()
{
    QVBoxLayout *page = _addPage(Page::Queue);
    _queue = new QueueSettings(_ngPost, this);
    page->addWidget(_queue);
    connect(_queue, &QueueSettings::changed, this, &SettingsPage::changed);
    connect(_queue, &QueueSettings::edited, this, &SettingsPage::showUnsaved);
    connect(_queue, &QueueSettings::asksPostNowPicked, this, &SettingsPage::asksPostNowPicked);
}

void SettingsPage::showAsksPostNow(bool asks)
{
    _queue->showAsksPostNow(asks);
}

void SettingsPage::showAsksPostNowSaved(bool written)
{
    _asksPostNowLost = !written;
    _refreshStatus();
}

void SettingsPage::_buildAfterPosting()
{
    QVBoxLayout *page = _addPage(Page::AfterPosting);
    _form.addSection(page, QT_TR_NOOP("NZB files"));
    QWidget *folder = _form.folder("nzbPath", &_nzbPath, &_nzbPathButton);
    _form.say(QT_TR_NOOP("Select a Folder"), [this](const QString &text) {
        _nzbPathButton->setToolTip(text);
        _nzbPathButton->setAccessibleName(text);
    });
    _form.addRow(page, QT_TR_NOOP("Folder of the NZB files"), nullptr, folder, "nzbPath");
    _nzbPathError = _form.addError("nzbPathError");
    _copyNfo = _form.addCheck(page,
                              "nzbCopyNfoCB",
                              QT_TR_NOOP("Copy the .nfo next to the NZB"),
                              QT_TR_NOOP(
                                  "When the posted files hold one. It stays on this computer. "
                                  "Each post can still change it in its own tab."),
                              "NZB_COPY_NFO");
    _form.addSection(page, QT_TR_NOOP("History"));
    _keepPasswords = _form.addCheck(page,
                                    "historyPasswordsCB",
                                    QT_TR_NOOP("Keep the passwords in the history"),
                                    QT_TR_NOOP("On this computer, to find the one of an old post "
                                               "again. Those already kept stay until they are "
                                               "removed from the History page."),
                                    "HISTORY_STORE_PASSWORDS");
    _after = new AfterPostingSettings(_ngPost, this);
    page->addWidget(_after);
    connect(_after, &AfterPostingSettings::changed, this, &SettingsPage::changed);
    connect(_after, &AfterPostingSettings::edited, this, &SettingsPage::showUnsaved);
    connect(_keepPasswords, &QCheckBox::toggled, this, &SettingsPage::_takeChoices);
    connect(_nzbPath, &QLineEdit::editingFinished, this, &SettingsPage::_takeNzbPath);
    connect(_nzbPathButton, &QPushButton::clicked, this, &SettingsPage::_browseNzbPath);
    connect(_copyNfo, &QCheckBox::toggled, this, &SettingsPage::_takeChoices);
}

void SettingsPage::_buildVpn()
{
    QVBoxLayout *page = _addPage(Page::Vpn);
    auto *settings = _form.button("vpnSettingsBtn", QT_TR_NOOP("VPN settings..."));
    connect(settings, &QPushButton::clicked, this, &SettingsPage::vpnSettingsRequested);
    _form.addRow(page,
                 QT_TR_NOOP("VPN"),
                 QT_TR_NOOP(
                     "Tunnel ngPost connections through OpenVPN or WireGuard (the rest of the "
                     "system is unaffected)"),
                 settings,
                 "VPN_ACTIVE_PROFILE, VPN_AUTO_CONNECT, VPN_PROFILE");
    _vpnState = _form.addNote("vpnStateLbl");
    _buildVpnAdvanced(_form.addAdvanced(page,
                                        "vpnAdvancedButton",
                                        QT_TR_NOOP("Advanced options: attempts, waiting time")));
    _buildProxy(page);
}

void SettingsPage::_buildVpnAdvanced(QVBoxLayout *page)
{
    _vpnAttempts = _form.spinBox("vpnAttemptsSB");
    _form.say(QT_TR_NOOP("No limit"),
              [this](const QString &text) { _vpnAttempts->setSpecialValueText(text); });
    _form.addRow(page,
                 QT_TR_NOOP("Attempts to bring a lost VPN back"),
                 QT_TR_NOOP("The posts wait meanwhile, then are kept to be resumed."),
                 _vpnAttempts,
                 "VPN_RECOVERY_MAX_ATTEMPTS");
    _vpnLease = _form.spinBox("vpnLeaseSB");
    _form.say(QT_TR_NOOP(" min"), [this](const QString &text) { _vpnLease->setSuffix(text); });
    _form.say(QT_TR_NOOP("Do not wait"),
              [this](const QString &text) { _vpnLease->setSpecialValueText(text); });
    _form.addRow(page,
                 QT_TR_NOOP("Wait for a VPN another ngPost is using"),
                 QT_TR_NOOP("On the command line only: the window asks."),
                 _vpnLease,
                 "VPN_LEASE_WAIT_MINUTES");
    connect(_vpnAttempts, &QSpinBox::valueChanged, this, [this](int attempts) {
        _ngPost->vpnManager()->setRecoveryMaxAttempts(attempts);
        emit changed();
    });
    connect(_vpnLease, &QSpinBox::valueChanged, this, [this](int minutes) {
        _ngPost->vpnManager()->setLeaseWaitMinutes(minutes);
        emit changed();
    });
}

void SettingsPage::_buildProxy(QVBoxLayout *page)
{
    _form.addSection(page, QT_TR_NOOP("Proxy"));
    const auto line = [this](const char *name) {
        auto *edit = new QLineEdit(this);
        edit->setObjectName(QLatin1String(name));
        _form.setWidth(edit, settingsform::kFolderWidth);
        return edit;
    };
    _proxy = line("proxyEdit");
    _proxy->setPlaceholderText(QStringLiteral("192.168.1.1:1080"));
    _form.addRow(page,
                 QT_TR_NOOP("SOCKS5 proxy"),
                 QT_TR_NOOP("Its address and its port. Empty: no proxy. A post being sent "
                            "keeps the one it started with."),
                 _proxy,
                 "PROXY_SOCKS5");
    QLabel *error = _form.addError("proxyError");
    _proxyUser = line("proxyUserEdit");
    _form.addRow(page, QT_TR_NOOP("Proxy user"), nullptr, _proxyUser, "PROXY_SOCKS5");
    _proxyPass = line("proxyPassEdit");
    _proxyPass->setEchoMode(QLineEdit::Password);
    _form.addRow(page, QT_TR_NOOP("Proxy password"), nullptr, _proxyPass, "PROXY_SOCKS5");
    settingsform::needs(_proxy, { _proxyUser, _proxyPass });
    _texts.add({ { _proxy, _proxyUser, _proxyPass }, error, [this] {
        const QRegularExpressionMatch held = NgPost::proxyMatch(_ngPost->_proxyUrl);
        const QString address = held.captured(4) + QLatin1Char(':') + held.captured(5);
        return QStringList{ held.hasMatch() ? address : QString(),
                            held.captured(2),
                            held.captured(3) };
    }, [this](const QStringList &typed) { return _takeProxy(typed); } });
}

QString SettingsPage::_takeProxy(const QStringList &typed)
{
    QString proxy = typed.at(0).trimmed();
    const QString user = typed.at(1).trimmed();
    const QString &pass = typed.at(2);
    if (!proxy.isEmpty()) {
        const QRegularExpressionMatch address = NgPost::proxyMatch(proxy);
        const int port = address.captured(5).toInt();
        if (!address.hasMatch() || port < 1 || port > kMaxPort)
            return tr("An address and a port are needed, as in 192.168.1.1:1080.");
        // Pasted with its user and password, it says them itself.
        const bool alone = address.captured(1).isEmpty();
        if (alone && user.isEmpty() != pass.isEmpty())
            return tr("A user goes with a password.");
        // As ngPost.conf writes them, "user:password@address:port".
        if (alone && (user.contains(QLatin1Char(':')) || pass.contains(QLatin1Char('@'))))
            return tr("ngPost.conf cannot hold a user with a \":\", nor a password with an "
                      "\"@\".");
        if (alone && !user.isEmpty())
            proxy = user + QLatin1Char(':') + pass + QLatin1Char('@') + address.captured(4)
                + QLatin1Char(':') + address.captured(5);
    }
    if (proxy == _ngPost->_proxyUrl)
        return {};
    _ngPost->setProxy(proxy);
    emit changed();
    return {};
}

void SettingsPage::load()
{
    _packing->load();
    _nzbPath->setText(_ngPost->_nzbPath);
    _nzbPathError->hide();
    _nzbPath->setCursorPosition(0); // a long path is read from its start
    _texts.load();
    _after->load();
    _showValues();
}

void SettingsPage::_showValues()
{
    {
        const QSignalBlocker blocker(_language);
        _language->setCurrentIndex(_language->findData(_ngPost->_lang.toLower()));
    }
    showChecked(_checkForUpdates, _ngPost->_checkForUpdates);
    showChecked(_autoClose, _ngPost->_autoCloseTabs);
    showLook();
    showChecked(_logInFile, _ngPost->logsInFile());
    _logFile->setText(
        tr("In %1. Each start of ngPost begins it again: keep it before that, after a "
           "crash.")
            .arg(PathHelper::homely(NgPost::logFilePath())));
    _texts.refresh();
    _servers->load();
    _onConnectionLost->setCurrentIndex(_ngPost->_tryResumePostWhenConnectionLost ? 0 : 1);
    showValue(_retries, 0, 15, _ngPost->nbRetry());
    showValue(_resumeWait,
              NgPost::sDefaultResumeWaitInSec,
              3600,
              _ngPost->_waitDurationBeforeAutoResume);
    // What the file is read with takes nothing under it.
    showValue(_socketTimeout,
              NgPost::sMinSocketTimeOut / kMsPerSec + 1,
              3600,
              _ngPost->_socketTimeOut / kMsPerSec);
    showValue(_threads, 1, 50, _ngPost->_nbThreads);
    showValue(_articleSize, 100000, 10000000, static_cast<int>(NgPost::articleSize()));

    if (_ngPost->_genFrom)
        _fromMode->setCurrentIndex(static_cast<int>(From::EachPost));
    else if (_ngPost->_saveFrom)
        _fromMode->setCurrentIndex(static_cast<int>(From::Fixed));
    else if (_fromMode->currentIndex() != static_cast<int>(From::ThisSession))
        _fromMode->setCurrentIndex(static_cast<int>(From::Session));
    _showGroups();
    _groupPolicy->setCurrentIndex(static_cast<int>(_ngPost->_groupPolicy));
    if (const VpnManager *vpn = _ngPost->vpnManager()) {
        showValue(_vpnAttempts, 0, 1000, vpn->recoveryMaxAttempts());
        showValue(_vpnLease, 0, 1440, vpn->leaseWaitMinutes());
    }

    _packing->refresh();
    _refreshFrom();
    _queue->load();
    _after->refresh();

    showChecked(_copyNfo, _ngPost->_copyNfoWithNzb);
    showChecked(_keepPasswords, _ngPost->_historyStorePasswords);
}

void SettingsPage::commit()
{
    for (QSpinBox *box : _numbers())
        box->interpretText();
    _texts.commit();
    _after->commit();
    _takeFrom();
    _takeGroups();
    _takeNzbPath();
    _packing->commit();
    _queue->commit();
}

void SettingsPage::_takeChoices()
{
    _set(_ngPost->_checkForUpdates, _checkForUpdates->isChecked());
    _set(_ngPost->_autoCloseTabs, _autoClose->isChecked());
    if (_ngPost->_historyStorePasswords != _keepPasswords->isChecked()) {
        _ngPost->setHistoryStorePasswords(_keepPasswords->isChecked());
        _packing->refresh(); // where a password goes is said there
        emit changed();
    }
    if (_ngPost->_copyNfoWithNzb != _copyNfo->isChecked()) {
        _set(_ngPost->_copyNfoWithNzb, _copyNfo->isChecked());
        emit copyNfoToggled();
    }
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
    if (!settingsform::isWritableFolder(_nzbPath->text())) {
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

protection::Level SettingsPage::level() const
{
    return _packing->level();
}

void SettingsPage::takeWelcome(const WelcomeDialog &welcome)
{
    load();
    _packing->pickLevel(welcome.level());
    _nzbPath->setText(welcome.nzbFolder());
    _takeNzbPath();
    _ngPost->setNntpServers(_ngPost->nntpServers() << welcome.server());
    _servers->load();
    emit serversChanged();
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

void SettingsPage::showPackingDefaults()
{
    _packing->refresh();
}

void SettingsPage::showVpnState(const QString &state)
{
    _vpnState->setText(state);
}

QList<QSpinBox *> SettingsPage::_numbers() const
{
    return { _zoom,    _retries,     _resumeWait,  _socketTimeout,
             _threads, _articleSize, _vpnAttempts, _vpnLease };
}

bool SettingsPage::_typing() const
{
    using settingsform::isTyped;
    const QList<QSpinBox *> numbers = _numbers();
    return _from->isModified() || _nzbPath->isModified() || _groups->toPlainText() != _groupsShown
        || std::any_of(numbers.begin(), numbers.end(), isTyped) || _texts.typing()
        || _after->typing() || _packing->typing() || _queue->typing();
}

std::vector<settingsform::Advice> SettingsPage::_advice()
{
    std::vector<settingsform::Advice> advice;
    const auto advise =
        [&advice](bool held, QString name, QString value, std::function<void()> apply) {
        if (!held)
            advice.push_back({ std::move(name), std::move(value), std::move(apply) });
    };
    switch (_page()) {
    case Page::General:
        advise(_checkForUpdates->isChecked(),
               _checkForUpdates->accessibleName(),
               tr("Yes"),
               [this] { _checkForUpdates->setChecked(true); });
        break;
    case Page::Servers:
        advise(_ngPost->_tryResumePostWhenConnectionLost,
               _onConnectionLost->accessibleName(),
               _onConnectionLost->itemText(0),
               [this] { _set(_ngPost->_tryResumePostWhenConnectionLost, true); });
        advise(_ngPost->nbRetry() == kAdvisedRetries,
               _retries->accessibleName(),
               QString::number(kAdvisedRetries),
               [this] { _retries->setValue(kAdvisedRetries); });
        advise(_ngPost->_nbThreads == QThread::idealThreadCount(),
               _threads->accessibleName(),
               QString::number(QThread::idealThreadCount()),
               [this] { _threads->setValue(QThread::idealThreadCount()); });
        advise(NgPost::articleSize() == NgPost::sDefaultArticleSize,
               _articleSize->accessibleName(),
               QString::number(NgPost::sDefaultArticleSize) + _articleSize->suffix(),
               [this] { _articleSize->setValue(NgPost::sDefaultArticleSize); });
        break;
    case Page::Posting:
        advise(_ngPost->_genFrom,
               _fromMode->accessibleName(),
               _fromMode->itemText(static_cast<int>(From::EachPost)),
               [this] { _pickFrom(static_cast<int>(From::EachPost)); });
        break;
    case Page::Preparation: return _packing->advice();
    case Page::Queue: return _queue->advice();
    case Page::AfterPosting:
    case Page::Vpn: break;
    }
    return advice;
}

void SettingsPage::_takeAdvice()
{
    commit();
    const std::vector<settingsform::Advice> advice = _advice();
    const auto shutdownHold = _ngPost->holdShutdown();
    if (advice.empty()) {
        QMessageBox::information(this,
                                 tr("Recommended values"),
                                 tr("This page already has the recommended values."));
        return;
    }
    QString said;
    for (const settingsform::Advice &one : advice)
        said += QStringLiteral("\n\u2022 %1: %2").arg(one.name, one.value);
    if (QMessageBox::question(this,
                              tr("Recommended values"),
                              tr("Change these settings?") + QLatin1Char('\n') + said,
                              QMessageBox::Yes | QMessageBox::No)
        != QMessageBox::Yes)
        return;
    for (const settingsform::Advice &one : advice)
        one.apply();
    _showValues(); // a path still to correct, on another page, stays there
    emit changed();
}
