// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The settings page in the main window: shown in place of the posts, and saved
// by itself.
//
//========================================================================

#include "MainWindow.h"
#include "ui_MainWindow.h"
#include "AutoPostWidget.h"
#include "NgPost.h"
#include "PostingWidget.h"
#include "QueueIcons.h"
#include "QueuePanel.h"
#include "SettingsPage.h"
#include "VpnSettingsDialog.h"
#include "WelcomeDialog.h"
#include "utils/PathHelper.h"
#include "vpn/VpnManager.h"

#include <QDesktopServices>
#include <QDir>
#include <QMessageBox>
#include <QShortcut>
#include <QStatusBar>
#include <QTimer>
#include <QUrl>

#include <utility>

namespace
{
//! Several changes at once are one write.
constexpr int kSaveDelayMs = 250;
} // namespace

void MainWindow::_initSettingsShortcut()
{
    auto *shortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_Comma), this);
    connect(shortcut, &QShortcut::activated, this, [this] { showSettings(!settingsShown()); });
}

void MainWindow::_initSettings()
{
    _settings = new SettingsPage(_ngPost, this);
    _ui->mainPages->addWidget(_settings);
    _settingsSaveTimer = new QTimer(this);
    _settingsSaveTimer->setSingleShot(true);
    _settingsSaveTimer->setInterval(kSaveDelayMs);
    connect(_settingsSaveTimer, &QTimer::timeout, this, [this] { _ngPost->saveConfig(true); });
    connect(_settings, &SettingsPage::changed, this, [this] {
        _settingsUnsaved = true;
        _settings->showUnsaved();
        _settingsSaveTimer->start();
    });
    connect(_settings, &SettingsPage::serversChanged, this, [this] {
        _settingsUnsaved = true;
        _ngPost->saveConfig(true);
    });
    connect(_ngPost, &NgPost::configSaved, this, [this](bool written) {
        if (written)
            _settingsSaveTimer->stop(); // whoever saved, all of it was
        // Another save, with nothing of these settings at stake: not told.
        if (std::exchange(_settingsUnsaved, !written) || !written)
            _settings->showSaved(written);
    });

    connect(_settings, &SettingsPage::asksPostNowPicked, this, [this](bool asks) {
        if (_queuePanel)
            _queuePanel->setAsksPostNow(asks);
    });
    connect(_settings, &SettingsPage::themePicked, this, [this](const QString &theme) {
        applyUiTheme(theme, true);
    });
    connect(_settings, &SettingsPage::zoomPicked, this, [this](int percent) {
        applyUiZoom(percent, true);
    });
    connect(_settings, &SettingsPage::startPagePicked, this, &MainWindow::_setStartupTab);
    connect(_settings, &SettingsPage::closeRequested, this, [this] { showSettings(false); });
    connect(_settings, &SettingsPage::languagePicked, this, &MainWindow::onLangChanged);
    connect(_settings, &SettingsPage::newPostsChanged, this, &MainWindow::_giveDefaults);
    connect(_settings, &SettingsPage::autoPostingRequested, this, [this] {
        showSettings(false);
        _ui->postTabWidget->setCurrentWidget(_autoPostTab);
    });
    connect(_settings, &SettingsPage::configFileRequested, this, &MainWindow::_openConfigFile);
    connect(_settings, &SettingsPage::par2SettingsRequested, this, &MainWindow::onPar2Settings);
    connect(_settings,
            &SettingsPage::vpnSettingsRequested,
            this,
            &MainWindow::onVpnSettingsClicked);
    connect(_settings, &SettingsPage::nzbFolderChanged, this, [this](const QString &folder) {
        for (auto *post : _postingWidgets())
            post->refreshFilesArea();
        if (!_takingSettings)
            _offerNzbPathToTabs(folder);
    });
    connect(_settings, &SettingsPage::copyNfoToggled, this, [this] {
        // A tab still empty is a new post, as for the packing.
        for (auto *post : _postingWidgets())
            if (post->isBlank())
                post->takeNfoDefault();
    });
    _initUpdateChannel();
}

void MainWindow::welcome()
{
    const auto shutdownHold = _ngPost->holdShutdown();
    WelcomeDialog dialog(_ngPost, _settings->level(), this);
    if (dialog.exec() == QDialog::Accepted)
        _settings->takeWelcome(dialog);
    _refreshBottomBar(); // which says whether there is a server
}

void MainWindow::setPackingDefaultsEnabled(bool enabled)
{
    _ngPost->enableAutoPacking(enabled);
    if (_settings)
        _settings->showPackingDefaults();
    _giveDefaults();
}

void MainWindow::_giveDefaults()
{
    // A tab still empty is a new post; one that was begun keeps its choices.
    for (auto *post : _postingWidgets())
        if (post->isBlank())
            post->takePackingDefaults();
    if (_autoPostTab)
        _autoPostTab->refreshPasswordChoices();
}

void MainWindow::_openConfigFile()
{
    takeSettings();
    _ngPost->saveConfig(true); // the file as the settings are now
    const QString file = PathHelper::configFilePath();
    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(file)))
        _ngPost->error(tr("No application could open %1").arg(QDir::toNativeSeparators(file)));
}

void MainWindow::_retranslateSettings()
{
    if (_settings)
        _settings->retranslate();
    _showStartPages();
    _retranslateUpdateChannel();
    if (VpnManager *vpn = _ngPost->vpnManager())
        onVpnStateChanged(vpn->state());
}

bool MainWindow::settingsShown() const
{
    return _settings && _ui->mainPages->currentWidget() == _settings;
}

void MainWindow::showSettings(bool shown)
{
    if (!_settings)
        return;
    if (shown == settingsShown())
        return;
    if (shown) {
        _settings->load();
        _settings->showAsksPostNow(!_queuePanel || _queuePanel->asksPostNow());
        _showStartPages();
        _ui->mainPages->setCurrentWidget(_settings);
        _settings->setFocus();
        _refreshPage();
        return;
    }
    // A field left as the page goes gives its value; what is not valid goes.
    _settings->commit();
    _ui->mainPages->setCurrentWidget(_ui->postsPage);
    _refreshPage();
}

void MainWindow::takeSettings()
{
    // Before a post, or while closing: no question about the open tabs now.
    const bool taking = std::exchange(_takingSettings, true);
    if (_settings)
        _settings->commit();
    if (_autoPostTab)
        _autoPostTab->udatePostingParams();
    _takingSettings = taking;
}

void MainWindow::_connectVpn()
{
    VpnManager *vpn = _ngPost->vpnManager();
    if (!vpn)
        return;
    connect(vpn, &VpnManager::stateChanged, this, &MainWindow::onVpnStateChanged);
    // Phase 3: surface VPN-required-but-unavailable as a popup so the
    // user knows why their job didn't start.
    connect(vpn,
            &VpnManager::vpnRequiredButUnavailable,
            this,
            [this](VpnManager::JobBlockReason, QString const &detail) {
        QMessageBox::warning(this,
                             tr("VPN required"),
                             tr("This job needs the VPN but it cannot be started:\n\n%1\n\n"
                                "The job stays in the queue.")
                                 .arg(detail));
    });
    connect(vpn,
            &VpnManager::unattributedVpnStateDetected,
            this,
            [this](QString const &diagnostic, bool legacyOwnerActive) {
        // Deliberately not a modal. Finding a tunnel we did not create is
        // not a failure: ngPost opens, and it still posts to every server
        // that does not need the VPN. Interrupting the launch with a
        // dialog on every start -- for as long as the other instance keeps
        // its tunnel up -- makes the application feel broken when it is
        // not. The notice goes to the status bar and the VPN log; the
        // decision is offered where it belongs, in the VPN settings.
        _unattributedVpn = { true, legacyOwnerActive, diagnostic };
        statusBar()->showMessage(tr("The VPN configured in ngPost already seems to be running; "
                                    "another ngPost may be using it. See VPN settings."),
                                 15000);
    });
    connect(vpn, &VpnManager::recoveryExhausted, this, [this, vpn](VpnManager::FailureKind) {
        const auto shutdownHold = _ngPost->holdShutdown();
        QMessageBox box(QMessageBox::Critical,
                        tr("VPN recovery exhausted"),
                        tr("The posting job is paused and preserved for a later resume."),
                        QMessageBox::NoButton,
                        this);
        QPushButton *retry = box.addButton(tr("Retry"), QMessageBox::AcceptRole);
        QPushButton *stop = box.addButton(tr("Stop and preserve for resume"),
                                          QMessageBox::RejectRole);
        box.exec();
        if (box.clickedButton() == retry && !vpn->retryVpn())
            QMessageBox::warning(this,
                                 tr("VPN recovery"),
                                 tr("The VPN recovery could not be restarted."));
        else if (box.clickedButton() == stop)
            _ngPost->stopActivePostingForResume();
    });
    onVpnStateChanged(vpn->state());
}

void MainWindow::onVpnSettingsClicked()
{
    if (!VpnManager::vpnPlatformSupported())
        return;
    if (!_ngPost->vpnManager())
        return;
    if (_unattributedVpn.detected && !_showUnattributedVpnDecision())
        return;
    VpnSettingsDialog dlg(_ngPost->vpnManager(), this);
    dlg.exec();
}

void MainWindow::onVpnStateChanged(VpnManager::State newState)
{
    if (!VpnManager::vpnPlatformSupported())
        return;
    QString text;
    switch (newState) {
    case VpnManager::State::Disabled: text = tr("VPN: disabled"); break;
    case VpnManager::State::Starting: text = tr("VPN: starting..."); break;
    case VpnManager::State::Connected:
        text = tr("VPN: connected (%1)").arg(_ngPost->vpnManager()->tunInterface());
        break;
    case VpnManager::State::LeaseBusy: text = tr("VPN: in use by another instance"); break;
    case VpnManager::State::Reconnecting: text = tr("VPN: reconnecting..."); break;
    case VpnManager::State::Stopping: text = tr("VPN: stopping..."); break;
    case VpnManager::State::Failed: text = tr("VPN: failed"); break;
    }
    _settings->showVpnState(text);
    _rail->setTexts(NavRail::Entry::Vpn, text, tr("The VPN and its settings"));
}
