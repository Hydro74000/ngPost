// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "hmi/WelcomeDialog.h"

#include "NgPost.h"
#include "hmi/SettingsForm.h"
#include "hmi/UiTheme.h"
#include "par2/Par2Settings.h"
#include "tools/ExternalToolResolver.h"

#include <QCheckBox>
#include <QDir>
#include <QFileDialog>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QRegularExpression>
#include <QSpinBox>
#include <QVBoxLayout>

using protection::Level;

namespace
{
constexpr int kWidth = 760;
constexpr int kMargin = 36;
constexpr int kMaxPort = 65535;
constexpr int kMaxConnections = 999;
constexpr int kConnections = 10;

template <typename Widget>
Widget *named(Widget *widget, const char *name)
{
    widget->setObjectName(QLatin1String(name));
    return widget;
}

QSpinBox *number(const char *name, int most, int value, QWidget *parent)
{
    auto *box = named(new QSpinBox(parent), name);
    box->setRange(1, most);
    box->setValue(value);
    return box;
}
} // namespace

WelcomeDialog::WelcomeDialog(NgPost *ngPost, Level level, QWidget *parent)
    : QDialog(parent)
    , _ngPost(ngPost)
    , _host(named(new QLineEdit(this), "welcomeHostEdit"))
    , _user(named(new QLineEdit(this), "welcomeUserEdit"))
    , _pass(named(new QLineEdit(this), "welcomePassEdit"))
    , _port(number("welcomePortSB", kMaxPort, NntpServerParams::sDefaultSslPort, this))
    , _connections(number("welcomeConnectionsSB", kMaxConnections, kConnections, this))
    , _ssl(named(new QCheckBox(QStringLiteral("SSL"), this), "welcomeSslCB"))
    , _folder(named(new QLineEdit(this), "welcomeFolderEdit"))
    , _folderError(named(new QLabel(this), "welcomeFolderError"))
{
    setObjectName(QStringLiteral("welcomeDialog"));
    setWindowTitle(QStringLiteral("ngPost"));
    auto *box = new QVBoxLayout(this);
    box->setContentsMargins(kMargin, 28, kMargin, 22);
    box->setSpacing(11);
    auto *title = named(new QLabel(tr("Welcome to ngPost"), this), "welcomeTitle");
    uitheme::setLook(title, "h1");
    box->addWidget(title);
    auto *intro = new QLabel(tr("Your server is all it takes to start. Everything can be changed "
                                "later in the settings."),
                             this);
    intro->setWordWrap(true);
    uitheme::setLook(intro, "mute");
    box->addWidget(intro);
    _buildServer(box);
    _buildPosts(box, level);
    _buildFolder(box);
    box->addStretch(1);
    _buildButtons(box);
    _refresh();
    _host->setFocus();
    resize(qMax(kWidth, sizeHint().width()), sizeHint().height());
}

void WelcomeDialog::_addHeading(QVBoxLayout *box, const QString &text)
{
    auto *heading = new QLabel(text, this);
    uitheme::setLook(heading, "h2");
    auto *line = new QFrame(this);
    uitheme::setLook(line, "line");
    box->addSpacing(6);
    box->addWidget(heading);
    box->addWidget(line);
}

QLabel *WelcomeDialog::_label(const QString &text, QWidget *buddy)
{
    auto *label = new QLabel(text, this);
    label->setBuddy(buddy);
    buddy->setAccessibleName(text);
    return label;
}

void WelcomeDialog::_buildServer(QVBoxLayout *box)
{
    _addHeading(box, tr("Usenet server"));
    _host->setPlaceholderText(QStringLiteral("news.example.net"));
    _pass->setEchoMode(QLineEdit::Password);
    _ssl->setChecked(true);
    auto *grid = new QGridLayout;
    grid->setHorizontalSpacing(12);
    grid->setVerticalSpacing(9);
    grid->setColumnStretch(1, 1);
    grid->addWidget(_label(tr("Address"), _host), 0, 0);
    grid->addWidget(_host, 0, 1);
    grid->addWidget(_label(tr("Port"), _port), 0, 2);
    auto *port = new QHBoxLayout;
    port->setSpacing(8);
    port->addWidget(_port);
    port->addWidget(_ssl);
    grid->addLayout(port, 0, 3);
    grid->addWidget(_label(tr("Username"), _user), 1, 0);
    grid->addWidget(_user, 1, 1);
    grid->addWidget(_label(tr("Connections"), _connections), 1, 2);
    grid->addWidget(_connections, 1, 3);
    grid->addWidget(_label(tr("Password"), _pass), 2, 0);
    grid->addWidget(_pass, 2, 1);
    box->addLayout(grid);
    connect(_host, &QLineEdit::textChanged, this, &WelcomeDialog::_refresh);
    // The usual port goes with the box; any other one is the user's.
    connect(_ssl, &QCheckBox::toggled, this, [this](bool ssl) {
        const int usual = ssl ? NntpServerParams::sDefaultPort : NntpServerParams::sDefaultSslPort;
        if (_port->value() == usual)
            _port->setValue(ssl ? NntpServerParams::sDefaultSslPort
                                : NntpServerParams::sDefaultPort);
    });
    connect(_port, &QSpinBox::editingFinished, this, &WelcomeDialog::_settleServer);
    connect(_host, &QLineEdit::editingFinished, this, &WelcomeDialog::_settleServer);
}

void WelcomeDialog::_settleServer()
{
    // An address often comes with its port.
    static const QRegularExpression withPort(QStringLiteral("^([^:/\\s]+):(\\d{1,5})$"));
    const auto both = withPort.match(settingsform::oneLine(_host->text()));
    const int port = both.captured(2).toInt();
    if (both.hasMatch() && port > 0 && port <= kMaxPort) {
        _host->setText(both.captured(1));
        _port->setValue(port);
    }
    // Encrypted on the plain port: the file is read back as on the SSL port.
    if (_ssl->isChecked() && _port->value() == NntpServerParams::sDefaultPort)
        _port->setValue(NntpServerParams::sDefaultSslPort);
}

void WelcomeDialog::_buildPosts(QVBoxLayout *box, Level level)
{
    _addHeading(box, tr("Your posts"));
    const bool archiver = externaltool::executable(_ngPost->_rarPath);
    const bool par2 = externaltool::executable(_ngPost->_par2Path);
    // Both write there before the post is sent.
    const bool folder = settingsform::isWritableFolder(_ngPost->_tmpPath);
    const auto add =
        [this, box, level](Level one, const char *name, const QString &text, bool can) {
        auto *choice = named(new QRadioButton(text, this), name);
        choice->setEnabled(can);
        choice->setChecked(one == level);
        box->addWidget(choice);
        _levels << choice;
    };
    add(Level::Direct, "welcomeDirect", tr("Direct: files as they are"), true);
    add(Level::Repairable,
        "welcomeRepairable",
        tr("Repairable: files as they are, with PAR2 repair files"),
        folder && par2);
    add(Level::Protected,
        "welcomeProtected",
        tr("Protected: archive with a password, with PAR2 repair files"),
        folder && par2 && archiver);
    add(Level::Secret,
        "welcomeSecret",
        tr("Secret: like Protected, with the subjects and the poster hidden"),
        folder && par2 && archiver);
    auto *tools = named(new QLabel(_toolsSaid(), this), "welcomeToolsLabel");
    tools->setWordWrap(true);
    uitheme::setLook(tools, folder && par2 && archiver ? "small" : "warn");
    box->addWidget(tools);
}

QString WelcomeDialog::_toolsSaid() const
{
    const bool archiver = externaltool::executable(_ngPost->_rarPath);
    const bool par2 = externaltool::executable(_ngPost->_par2Path);
    if (!settingsform::isWritableFolder(_ngPost->_tmpPath))
        return tr("The temporary folder cannot be written in: archives and repair files need one. "
                  "Choose another one in the settings.");
    const QString repairer = par2::toolName(par2::detectTool(_ngPost->_par2Path));
    if (archiver && par2)
        return QStringLiteral("\u2713 ")
            + tr("%1 and %2 found on this computer").arg(_ngPost->archiverName(), repairer);
    if (par2)
        return tr("%1 found on this computer, but no archive tool: install 7-Zip to protect your "
                  "posts with a password.")
            .arg(repairer);
    return tr("No PAR2 tool was found on this computer: a damaged post could not be repaired.");
}

void WelcomeDialog::_buildFolder(QVBoxLayout *box)
{
    auto *line = new QHBoxLayout;
    line->setSpacing(8);
    _folder->setText(QDir::toNativeSeparators(_ngPost->_nzbPath));
    _folder->setCursorPosition(0);
    auto *browse = named(new QPushButton(QStringLiteral("\u2026"), this), "welcomeFolderButton");
    browse->setAutoDefault(false);
    browse->setToolTip(tr("Select a Folder"));
    browse->setAccessibleName(tr("Select a Folder"));
    line->addWidget(_label(tr("NZB files go to"), _folder));
    line->addWidget(_folder, 1);
    line->addWidget(browse);
    box->addSpacing(4);
    box->addLayout(line);
    _folderError->setWordWrap(true);
    uitheme::setLook(_folderError, "error");
    _folderError->hide();
    box->addWidget(_folderError);
    connect(browse, &QPushButton::clicked, this, &WelcomeDialog::_browse);
    connect(_folder, &QLineEdit::textChanged, _folderError, &QWidget::hide);
}

void WelcomeDialog::_buildButtons(QVBoxLayout *box)
{
    auto *line = new QHBoxLayout;
    auto *later = named(new QPushButton(tr("Later"), this), "welcomeLaterButton");
    later->setAutoDefault(false);
    uitheme::setLook(later, "flat");
    _start = named(new QPushButton(tr("Start"), this), "welcomeStartButton");
    _start->setDefault(true);
    uitheme::setLook(_start, "primary");
    line->addWidget(later);
    line->addStretch(1);
    line->addWidget(_start);
    box->addSpacing(14);
    box->addLayout(line);
    connect(later, &QPushButton::clicked, this, &QDialog::reject);
    connect(_start, &QPushButton::clicked, this, &WelcomeDialog::accept);
}

void WelcomeDialog::_browse()
{
    const QString folder = QFileDialog::getExistingDirectory(this,
                                                             tr("Select a Folder"),
                                                             _folder->text());
    if (!folder.isEmpty())
        _folder->setText(QDir::toNativeSeparators(folder));
}

void WelcomeDialog::_refresh()
{
    _start->setEnabled(!settingsform::oneLine(_host->text()).isEmpty());
}

void WelcomeDialog::accept()
{
    _settleServer();
    // The folder as the settings would take it: a new one is made.
    const QString folder = nzbFolder();
    if (folder.isEmpty() || settingsform::oneLine(folder) != folder || !QDir().mkpath(folder)
        || !settingsform::isWritableFolder(folder)) {
        _folderError->setText(tr("This folder cannot be used: nothing can be written in it."));
        _folderError->show();
        _folder->setFocus();
        return;
    }
    QDialog::accept();
}

NntpServerParams WelcomeDialog::server() const
{
    NntpServerParams server(settingsform::oneLine(_host->text()),
                            static_cast<ushort>(_port->value()));
    server.useSSL = _ssl->isChecked();
    server.nbCons = _connections->value();
    server.user = settingsform::oneLine(_user->text()).toStdString();
    server.pass = settingsform::oneLine(_pass->text()).toStdString();
    server.auth = !server.user.empty();
    return server;
}

Level WelcomeDialog::level() const
{
    for (qsizetype at = 0; at < _levels.size(); ++at)
        if (_levels.at(at)->isChecked())
            return static_cast<Level>(at);
    return Level::Direct;
}

QString WelcomeDialog::nzbFolder() const
{
    const QString typed = QDir::fromNativeSeparators(_folder->text().trimmed());
    return typed.isEmpty() ? typed : QDir::cleanPath(QDir().absoluteFilePath(typed));
}
