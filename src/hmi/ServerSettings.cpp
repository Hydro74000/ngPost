// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The servers in the settings (hmi/ServerSettings.h).
//
//========================================================================

#include "hmi/ServerSettings.h"
#include "hmi/QueueIcons.h"
#include "hmi/SettingsForm.h"
#include "hmi/UiTheme.h"
#include "NgPost.h"
#include "vpn/VpnManager.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>

#include <algorithm>

namespace
{
constexpr int kMaxPort = 65535;
constexpr int kMaxConnections = 99999;
constexpr ushort kNewServerConnections = 5;

QLineEdit *lineEdit(const char *name, const std::string &text, QWidget *parent)
{
    auto *edit = new QLineEdit(QString::fromStdString(text), parent);
    edit->setObjectName(QLatin1String(name));
    return edit;
}

QSpinBox *spinBox(const char *name, int most, int value, QWidget *parent)
{
    auto *box = new QSpinBox(parent);
    box->setObjectName(QLatin1String(name));
    box->setRange(1, std::max(most, value));
    box->setValue(value);
    return box;
}

QCheckBox *checkBox(const char *name, const QString &text, bool checked, QWidget *parent)
{
    auto *box = new QCheckBox(text, parent);
    box->setObjectName(QLatin1String(name));
    box->setChecked(checked);
    return box;
}
} // namespace

ServerEditDialog::ServerEditDialog(const NntpServerParams &server, bool added, QWidget *parent)
    : QDialog(parent)
    , _server(server)
    , _host(lineEdit("serverHostEdit", {}, this))
    , _user(lineEdit("serverUserEdit", server.user, this))
    , _pass(lineEdit("serverPassEdit", server.pass, this))
    , _port(spinBox("serverPortSB", kMaxPort, server.port, this))
    , _connections(spinBox("serverNbConsSB", kMaxConnections, server.nbCons, this))
    , _ssl(checkBox("serverSslCB", tr("Encrypted connection (SSL/TLS)"), server.useSSL, this))
    , _vpn(checkBox("serverUseVpnCB", tr("Through the VPN"), server.useVpn, this))
    , _nzbCheck(checkBox("serverNzbCheckCB",
                         tr("Also check NZB files with it (--check on the command line)"),
                         server.nzbCheck,
                         this))
{
    setObjectName(QStringLiteral("serverEditDialog"));
    setWindowTitle(added ? tr("Add a server") : tr("Edit the server"));
    _host->setText(server.host);
    _host->setPlaceholderText(QStringLiteral("news.example.net"));
    _pass->setEchoMode(QLineEdit::PasswordEchoOnEdit);
    _vpn->setVisible(VpnManager::vpnPlatformSupported());

    auto *form = new QFormLayout;
    form->addRow(tr("Host (name or IP):"), _host);
    form->addRow(tr("Port:"), _port);
    form->addRow(QString(), _ssl);
    form->addRow(tr("Connections:"), _connections);
    form->addRow(tr("Username:"), _user);
    form->addRow(tr("Password:"), _pass);
    form->addRow(QString(), _vpn);
    form->addRow(QString(), _nzbCheck);

    auto *buttons = new QDialogButtonBox(this);
    _save = buttons->addButton(tr("Save"), QDialogButtonBox::AcceptRole);
    _save->setObjectName(QStringLiteral("serverSaveButton"));
    buttons->addButton(tr("Cancel"), QDialogButtonBox::RejectRole);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(_host, &QLineEdit::textChanged, this, &ServerEditDialog::_refresh);
    // Encrypted on the plain port: the file is read back as on the SSL port.
    const auto sslPort = [this] {
        if (_ssl->isChecked() && _port->value() == NntpServerParams::sDefaultPort)
            _port->setValue(NntpServerParams::sDefaultSslPort);
    };
    connect(_ssl, &QCheckBox::toggled, this, sslPort);
    connect(_port, &QSpinBox::editingFinished, this, sslPort);
    connect(this, &QDialog::accepted, this, sslPort);

    auto *layout = new QVBoxLayout(this);
    layout->addLayout(form);
    layout->addWidget(buttons);
    _refresh();
    _host->setFocus();
}

void ServerEditDialog::_refresh()
{
    _save->setEnabled(!settingsform::oneLine(_host->text()).isEmpty());
}

NntpServerParams ServerEditDialog::server() const
{
    NntpServerParams server = _server;
    server.host = settingsform::oneLine(_host->text());
    server.port = static_cast<ushort>(_port->value());
    server.useSSL = _ssl->isChecked();
    server.nbCons = _connections->value();
    // As the file gives them back: a space around them, often pasted with
    // them, would sign in until the next start only.
    server.user = settingsform::oneLine(_user->text()).toStdString();
    // Kept while there is no user, for the day there is one again.
    server.pass = settingsform::oneLine(_pass->text()).toStdString();
    server.auth = !server.user.empty();
    server.useVpn = _vpn->isChecked();
    server.nzbCheck = _nzbCheck->isChecked();
    return server;
}

ServerList::ServerList(NgPost *ngPost, QWidget *parent)
    : QWidget(parent)
    , _ngPost(ngPost)
    , _cards(new QVBoxLayout)
    , _empty(new QLabel(this))
{
    setObjectName(QStringLiteral("serverList"));
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    _cards->setSpacing(11);
    _empty->setObjectName(QStringLiteral("noServerLabel"));
    _empty->setWordWrap(true);
    layout->addWidget(_empty);
    layout->addLayout(_cards);
    load();
}

void ServerList::load()
{
    // The keyboard stays where it was, on the card made again.
    const QWidget *focused = focusWidget();
    const QString focusedName = focused && focused->hasFocus() ? focused->objectName() : QString();
    while (QLayoutItem *item = _cards->takeAt(0)) {
        if (QWidget *card = item->widget()) {
            card->hide();
            card->setParent(nullptr); // one of its buttons may be who asks
            card->deleteLater();
        }
        delete item;
    }
    const QList<NntpServerParams> servers = _ngPost->nntpServers();
    for (int row = 0; row < servers.size(); ++row)
        _addCard(servers.at(row), row);
    if (auto *again = focusedName.isEmpty() ? nullptr : findChild<QWidget *>(focusedName))
        again->setFocus();
    _empty->setVisible(servers.isEmpty());
    _empty->setText(
        tr("No server yet: ngPost needs one to post. Your Usenet provider gives you its "
           "address, a username and a password."));
}

void ServerList::retranslate()
{
    load();
}

QString ServerList::_summary(const NntpServerParams &server)
{
    QStringList parts;
    parts << (server.useSSL ? tr("Port %1, SSL") : tr("Port %1, not encrypted")).arg(server.port);
    parts << tr("%n connection(s)", nullptr, server.nbCons);
    parts << (server.auth ? tr("user \"%1\"").arg(QString::fromStdString(server.user))
                          : tr("no username"));
    if (server.nzbCheck)
        parts << tr("checks NZB files");
    return parts.join(QStringLiteral(" \u00b7 "));
}

void ServerList::_addCard(const NntpServerParams &server, int row)
{
    const auto named = [row](auto *widget, const char *name) {
        widget->setObjectName(QStringLiteral("%1_%2").arg(QLatin1String(name)).arg(row));
        return widget;
    };
    auto *card = named(new QFrame(this), "serverCard");
    uitheme::setLook(card, "card");
    auto *line = new QHBoxLayout(card);
    line->setContentsMargins(14, 10, 10, 10);
    line->setSpacing(12);

    auto *enabled = named(new QCheckBox(card), "serverEnabledCB");
    enabled->setChecked(server.enabled);
    enabled->setToolTip(tr("Post with this server"));
    enabled->setAccessibleName(tr("Post with %1").arg(server.host));
    connect(enabled, &QCheckBox::toggled, this, [this, server](bool on) { _enable(server, on); });

    auto *texts = new QVBoxLayout;
    texts->setSpacing(1);
    auto *host = named(new QLabel(server.host, card), "serverHostLabel");
    host->setTextFormat(Qt::PlainText);
    uitheme::setLook(host, "h2");
    auto *summary = named(new QLabel(_summary(server), card), "serverSummaryLabel");
    summary->setTextFormat(Qt::PlainText);
    summary->setWordWrap(true);
    uitheme::setLook(summary, "small");
    texts->addWidget(host);
    texts->addWidget(summary);

    auto *edit = named(new QPushButton(tr("Edit"), card), "serverEditButton");
    edit->setAccessibleName(tr("Edit %1").arg(server.host));
    connect(edit, &QPushButton::clicked, this, [this, server] { _edit(server); });
    auto *remove = named(new QPushButton(queueicons::inkIcon(queueicons::Glyph::Trash), {}, card),
                         "serverDelButton");
    uitheme::setLook(remove, "flat");
    remove->setToolTip(tr("Remove this server"));
    remove->setAccessibleName(tr("Remove %1").arg(server.host));
    connect(remove, &QPushButton::clicked, this, [this, server] { _remove(server); });

    line->addWidget(enabled);
    line->addLayout(texts, 1);
    if (server.useVpn && VpnManager::vpnPlatformSupported()) {
        auto *chip = named(new QLabel(tr("Through the VPN"), card), "serverVpnLabel");
        uitheme::setLook(chip, "chip");
        line->addWidget(chip, 0, Qt::AlignVCenter);
    }
    line->addWidget(edit);
    line->addWidget(remove);
    _cards->addWidget(card);
}

void ServerList::addServer()
{
    NntpServerParams server(QString(), NntpServerParams::sDefaultSslPort);
    server.useSSL = true;
    server.nbCons = kNewServerConnections;
    const auto shutdownHold = _ngPost->holdShutdown();
    ServerEditDialog dialog(server, true, this);
    if (dialog.exec() != QDialog::Accepted)
        return;
    _ngPost->setNntpServers(_ngPost->nntpServers() << dialog.server());
    load();
    emit changed();
}

void ServerList::_edit(const NntpServerParams &server)
{
    // A copy: its card, and the reference with it, may go under the dialog.
    // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
    const NntpServerParams before = server;
    const auto shutdownHold = _ngPost->holdShutdown();
    ServerEditDialog dialog(before, false, this);
    if (dialog.exec() != QDialog::Accepted)
        return;
    const NntpServerParams after = dialog.server();
    if (!(after == before))
        _replace(before, &after);
}

void ServerList::_remove(const NntpServerParams &server)
{
    // NOLINTNEXTLINE(performance-unnecessary-copy-initialization): as above
    const NntpServerParams gone = server;
    const auto shutdownHold = _ngPost->holdShutdown();
    if (QMessageBox::question(
            this,
            tr("Remove the server?"),
            tr("Remove %1 and its username and password from ngPost?").arg(gone.host),
            QMessageBox::Yes,
            QMessageBox::No)
        == QMessageBox::Yes)
        _replace(gone, nullptr);
}

void ServerList::_enable(const NntpServerParams &server, bool enabled)
{
    NntpServerParams after = server;
    after.enabled = enabled;
    _replace(NntpServerParams(server), &after);
}

void ServerList::_replace(const NntpServerParams &server, const NntpServerParams *by)
{
    QList<NntpServerParams> servers = _ngPost->nntpServers();
    const auto at = std::find(servers.begin(), servers.end(), server);
    if (at == servers.end()) {
        if (!by)
            return load();
        servers << *by; // gone meanwhile: what was typed is not lost
    } else if (by) {
        *at = *by;
    } else {
        servers.erase(at);
    }
    _ngPost->setNntpServers(servers);
    load();
    emit changed();
}
