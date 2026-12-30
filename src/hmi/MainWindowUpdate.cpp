/*
 * Copyright (c) 2024-2026 Hydro74000 <acymap@gmail.com>
 * Licensed under the GNU General Public License v3.0
 */

// The update channel of the main window: which releases ngPost offers, and
// what it says when another channel is chosen.

#include "MainWindow.h"
#include "NgPost.h"
#include "SettingsPage.h"
#include "ui_MainWindow.h"
#include "utils/UpdateChecker.h"

#include <QLabel>
#include <QCheckBox>
#include <QComboBox>
#include <QMessageBox>
#include <QStatusBar>

using Channel = UpdateChecker::Channel;

namespace
{
// The list shows the channels in this order.
constexpr Channel kChannels[] = { Channel::Stable, Channel::Unstable, Channel::Preview };

QString channelSummary(Channel channel)
{
    switch (channel) {
    case Channel::Unstable:
        return MainWindow::tr("Unstable: the next release while it is being prepared.");
    case Channel::Preview:
        return MainWindow::tr(
            "Preview: work in progress, ahead of the unstable versions and less tested.");
    case Channel::Stable: break;
    }
    return MainWindow::tr("Stable: finished releases, the safest choice.");
}
} // namespace

void MainWindow::_initUpdateChannel()
{
    UpdateChecker *uc = _ngPost->updateChecker();
    _retranslateUpdateChannel();
    _onUpdateChannelChanged();
    // activated, not currentIndexChanged: only a choice of the user, the same
    // channel again included, asks GitHub.
    connect(_settings->updateChannelBox(),
            &QComboBox::activated,
            this,
            &MainWindow::_pickUpdateChannel);
    connect(uc, &UpdateChecker::channelChanged, this, &MainWindow::_onUpdateChannelChanged);
    connect(uc,
            &UpdateChecker::nothingOffered,
            this,
            [this](UpdateChecker::NoOffer reason, const QString &tag) {
        _onNothingOffered(static_cast<int>(reason), tag);
    });
    connect(uc, &UpdateChecker::checkFailed, this, [this](const QString &reason) {
        if (!std::exchange(_updateChannelAsked, false))
            return;
        const auto shutdownHold = _ngPost->holdShutdown();
        QMessageBox::warning(this,
                             tr("Update channel"),
                             tr("The %1 channel is saved, but GitHub could not be asked for its "
                                "newest version:\n%2")
                                 .arg(_updateChannelLabel(), reason));
    });
}

void MainWindow::_retranslateUpdateChannel()
{
    for (int i = 0; i < _settings->updateChannelBox()->count(); ++i)
        _settings->updateChannelBox()->setItemData(i,
                                                   channelSummary(kChannels[i]),
                                                   Qt::ToolTipRole);
}

QString MainWindow::_updateChannelLabel() const
{
    return _settings->updateChannelBox()->currentText();
}

//! Saved at once: installing the version of that channel restarts ngPost.
void MainWindow::_pickUpdateChannel(int index)
{
    UpdateChecker *uc = _ngPost->updateChecker();
    uc->chooseChannel(kChannels[index]);
    _ngPost->saveConfig(true);
    // An UPDATE_CHANNEL added to the file meanwhile, or commented out, was just
    // taken from there: the choice made here is the last one.
    if (!uc->isChannelChosen() || uc->channel() != kChannels[index]) {
        uc->chooseChannel(kChannels[index]);
        _ngPost->saveConfig(true);
    }
    _updateChannelAsked = true;
    statusBar()->showMessage(
        tr("Looking for the newest version of the %1 channel...").arg(_updateChannelLabel()),
        5000);
    uc->checkLatestRelease();
}

//! Chosen here or in the configuration file: what the previous channel offered
//! must not be installed any more.
void MainWindow::_onUpdateChannelChanged()
{
    const Channel channel = _ngPost->updateChecker()->channel();
    for (int i = 0; i < _settings->updateChannelBox()->count(); ++i)
        if (kChannels[i] == channel)
            _settings->updateChannelBox()->setCurrentIndex(i);
    _updateTag.clear();
    if (auto *link = statusBar()->findChild<QLabel *>(QStringLiteral("updateAvailableLabel")))
        link->hide();
}

void MainWindow::_onNothingOffered(int reason, const QString &tag)
{
    if (!std::exchange(_updateChannelAsked, false))
        return;
    const QString channel = _updateChannelLabel();
    QString text;
    switch (static_cast<UpdateChecker::NoOffer>(reason)) {
    case UpdateChecker::NoOffer::HistoryTooNew:
        text = tr("The newest version of the %1 channel, ngPost %2, cannot open your posting "
                  "history: it is older than the history this version uses.\n\n"
                  "You keep your current version, with your history. The next version of that "
                  "channel that can open it will be offered.")
                   .arg(channel, tag);
        break;
    case UpdateChecker::NoOffer::NothingPublished:
        text = tr("Nothing has been published on the %1 channel yet. Its first version will be "
                  "offered.")
                   .arg(channel);
        break;
    case UpdateChecker::NoOffer::UpToDate:
        text = tr("The %1 channel has no other version for you now. Its next one will be offered.")
                   .arg(channel);
        break;
    }
    if (!_settings->checkForUpdatesBox()->isChecked())
        text += QStringLiteral("\n\n")
            + tr("\"%1\" is off: tick it to be told.").arg(_settings->checkForUpdatesBox()->text());
    const auto shutdownHold = _ngPost->holdShutdown();
    QMessageBox::information(this, tr("Update channel"), text);
}

QString MainWindow::_updateHeader(const QString &tag, const QUrl &releasePage) const
{
    const QString current = UpdateChecker::buildTag();
    const Channel channel = _ngPost->updateChecker()->channel();
    const QString running = UpdateChecker::stripVersionPrefix(current);
    if (UpdateChecker::offerFor(tag, current, channel) != UpdateChecker::Offer::ChannelSwitch)
        return tr("<h3>New version available: <b>ngPost %1</b></h3>"
                  "<p>Current: v%2</p>"
                  "<p><a href=\"%3\">View release on GitHub</a></p>")
            .arg(tag, running, releasePage.toString());
    QString text = tr("<h3>Move to the %1 channel: <b>ngPost %2</b></h3>"
                      "<p>Current: v%3</p>")
                       .arg(_updateChannelLabel(), tag, running);
    text += QStringLiteral("<p>%1</p>").arg(channelSummary(channel));
    if (UpdateChecker::isOlderVersion(tag, current))
        text += QStringLiteral("<p>%1</p>")
                    .arg(tr("This version is older than yours: it does not have the latest "
                            "additions."));
    text += QStringLiteral("<p>%1</p>").arg(tr("Your settings and your history are kept."));
    return text
        + tr("<p><a href=\"%1\">View release on GitHub</a></p>").arg(releasePage.toString());
}
