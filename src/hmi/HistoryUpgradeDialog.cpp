// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "HistoryUpgradeDialog.h"

#include "NgPost.h"
#include "WrappedLabels.h"
#include "history/PostHistoryStore.h"

#include <QCheckBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QProgressBar>
#include <QPushButton>
#include <QStyle>
#include <QThread>
#include <QVBoxLayout>

using historyupgrade::Outcome;
using historyupgrade::Report;
using historyupgrade::Request;
using historyupgrade::Room;
using historyupgrade::Step;

namespace
{

QString told(qint64 bytes)
{
    return QLocale().formattedDataSize(bytes, 1, QLocale::DataSizeTraditionalFormat);
}

//! The nearest folder there is: a folder not made yet has its room.
QString existingFolder(const QString &folder)
{
    QString path = QDir::cleanPath(folder);
    while (!QFileInfo(path).isDir()) {
        const QString up = QFileInfo(path).path();
        if (up == path)
            break;
        path = up;
    }
    return path;
}

} // namespace

HistoryUpgradeDialog::HistoryUpgradeDialog(const historyupgrade::Facts &facts, QWidget *parent)
    : QDialog(parent)
    , _facts(facts)
{
    setObjectName(QStringLiteral("historyUpgradeDialog"));
    setWindowTitle(tr("ngPost: history upgrade"));
    auto *box = new QVBoxLayout(this);
    box->setContentsMargins(24, 20, 24, 18);
    box->setSpacing(10);

    QLabel *title = _text(tr("Your history needs an upgrade"), "historyUpgradeTitle");
    QFont big = title->font();
    big.setPointSizeF(big.pointSizeF() * 1.4);
    big.setBold(true);
    title->setFont(big);
    box->addWidget(title);
    box->addWidget(_text(tr("This version of ngPost keeps the queue and the posts to resume in the "
                            "history. It has to be upgraded for that first."),
                         "historyUpgradeIntro"));

    _addHeading(box, tr("What changes for you"), "historyUpgradeChanges");
    _addPoint(box,
              QStyle::SP_DialogApplyButton,
              tr("<b>You keep everything</b>: your posts (%1), their passwords, the statistics "
                 "and what can be resumed.")
                  .arg(QLocale().toString(_facts.posts)),
              "historyUpgradeKept");
    _addPoint(box,
              QStyle::SP_MessageBoxWarning,
              tr("<b>ngPost 5.7 and older versions will not be able to open this history any "
                 "more.</b> The backup below lets you go back to them; it will not hold the posts "
                 "made after the upgrade."),
              "historyUpgradeImpact");
    if (_facts.orphans > 0)
        _addPoint(box,
                  QStyle::SP_MessageBoxInformation,
                  tr("Article records that belong to no file any more (%1) are not kept: nothing "
                     "can read them. They stay in the backup.")
                      .arg(QLocale().toString(_facts.orphans)),
                  "historyUpgradeOrphans");

    _buildBackup(box);
    box->addStretch(1);
    _buildButtons(box);

    connect(_browseButton, &QPushButton::clicked, this, &HistoryUpgradeDialog::_browse);
    connect(_folderEdit, &QLineEdit::textChanged, this, &HistoryUpgradeDialog::_refresh);
    connect(_noBackup, &QCheckBox::toggled, this, &HistoryUpgradeDialog::_refresh);
    connect(_close, &QPushButton::clicked, this, &HistoryUpgradeDialog::reject);
    connect(_upgrade, &QPushButton::clicked, this, &HistoryUpgradeDialog::_start);
    _sizeTimer.setInterval(200);
    connect(&_sizeTimer, &QTimer::timeout, this, [this] {
        // In thousandths: a backup may be larger than an int tells.
        if (_facts.usedBytes > 0)
            _bar->setValue(static_cast<int>(
                qMin(1000.0,
                     1000.0 * double(QFileInfo(_written).size()) / double(_facts.usedBytes))));
    });
    _refresh();
    _upgrade->setFocus();
    resize(640, sizeHint().height());
}

HistoryUpgradeDialog::~HistoryUpgradeDialog()
{
    if (_worker) {
        _worker->wait();
        delete _worker;
    }
}

QLabel *HistoryUpgradeDialog::_text(const QString &text, const char *name)
{
    auto *label = new QLabel(text, this);
    label->setObjectName(QLatin1String(name));
    label->setWordWrap(true);
    return label;
}

void HistoryUpgradeDialog::_addPoint(QVBoxLayout *box,
                                     int icon,
                                     const QString &text,
                                     const char *name)
{
    auto *row = new QHBoxLayout;
    auto *sign = new QLabel(this);
    const int side = style()->pixelMetric(QStyle::PM_SmallIconSize, nullptr, this);
    sign->setPixmap(style()
                        ->standardIcon(static_cast<QStyle::StandardPixmap>(icon), nullptr, this)
                        .pixmap(side, side));
    row->addWidget(sign, 0, Qt::AlignTop);
    QLabel *label = _text(text, name);
    label->setAlignment(Qt::AlignLeft | Qt::AlignTop); // its height is measured tags included
    row->addWidget(label, 1);
    box->addLayout(row);
}

void HistoryUpgradeDialog::_addHeading(QVBoxLayout *box, const QString &text, const char *name)
{
    QLabel *label = _text(text, name);
    QFont bold = label->font();
    bold.setBold(true);
    label->setFont(bold);
    box->addSpacing(6);
    box->addWidget(label);
}

void HistoryUpgradeDialog::_buildBackup(QVBoxLayout *box)
{
    _addHeading(box, tr("Backup of the current history"), "historyUpgradeBackup");
    auto *row = new QHBoxLayout;
    auto *folderLabel = new QLabel(tr("&Folder"), this);
    _folderEdit = new QLineEdit(QDir::toNativeSeparators(QFileInfo(_facts.file).absolutePath()),
                                this);
    _folderEdit->setObjectName(QStringLiteral("historyUpgradeFolder"));
    folderLabel->setBuddy(_folderEdit);
    _browseButton = new QPushButton(tr("Change..."), this);
    _browseButton->setObjectName(QStringLiteral("historyUpgradeBrowse"));
    _browseButton->setAutoDefault(false);
    row->addWidget(folderLabel);
    row->addWidget(_folderEdit, 1);
    row->addWidget(_browseButton);
    box->addLayout(row);
    _room = _text(QString(), "historyUpgradeRoom");
    box->addWidget(_room);
    _noBackup = new QCheckBox(tr("Go on without a backup: I will not be able to go back to "
                                 "ngPost 5.7"),
                              this);
    _noBackup->setObjectName(QStringLiteral("historyUpgradeNoBackup"));
    box->addWidget(_noBackup);
    _failure = _text(QString(), "historyUpgradeFailure");
    _failure->hide();
    box->addWidget(_failure);
    _bar = new QProgressBar(this);
    _bar->setObjectName(QStringLiteral("historyUpgradeProgress"));
    _bar->hide();
    box->addWidget(_bar);
}

void HistoryUpgradeDialog::_buildButtons(QVBoxLayout *box)
{
    _hint = _text(tr("If you close ngPost, nothing is changed: you will be asked again next time."),
                  "historyUpgradeHint");
    box->addWidget(_hint);
    auto *buttons = new QHBoxLayout;
    _close = new QPushButton(tr("Close ngPost"), this);
    _close->setObjectName(QStringLiteral("historyUpgradeClose"));
    _close->setAutoDefault(false);
    _upgrade = new QPushButton(tr("Upgrade the history"), this);
    _upgrade->setObjectName(QStringLiteral("historyUpgradeStart"));
    _upgrade->setDefault(true);
    buttons->addWidget(_close);
    buttons->addStretch(1);
    buttons->addWidget(_upgrade);
    box->addLayout(buttons);
}

bool HistoryUpgradeDialog::event(QEvent *event)
{
    const bool handled = QDialog::event(event);
    if (refitsWrappedLabels(event))
        fitWrappedLabels(*this);
    return handled;
}

QString HistoryUpgradeDialog::_folder() const
{
    return QDir::fromNativeSeparators(_folderEdit->text().trimmed());
}

void HistoryUpgradeDialog::_browse()
{
    const QString chosen = QFileDialog::getExistingDirectory(this,
                                                             tr("Where to keep the backup"),
                                                             existingFolder(_folder()));
    if (!chosen.isEmpty())
        _folderEdit->setText(QDir::toNativeSeparators(chosen));
}

void HistoryUpgradeDialog::_refresh()
{
    const bool folderGiven = QDir::isAbsolutePath(_folder());
    const Room room = historyupgrade::room(_facts,
                                           folderGiven ? existingFolder(_folder()) : QString());
    const bool convertible = room.enoughToConvert();
    const bool backup = folderGiven && room.enoughForBackup();
    if (!convertible)
        _room->setText(tr("Not enough room to upgrade the history: %1 are needed on its disk and "
                          "%2 are free. Free some room, then start ngPost again.")
                           .arg(told(room.conversionNeeded), told(room.conversionFree)));
    else if (!folderGiven)
        _room->setText(tr("Give the full path of a folder."));
    else if (!backup)
        _room->setText(tr("Not enough room here: %1 are needed and %2 are free. Choose another "
                          "folder or free some room.")
                           .arg(told(room.neededWithBackup()), told(room.backupFree)));
    else if (room.backupFree < 0)
        _room->setText(tr("The backup will take about %1. How much room this disk has cannot be "
                          "told.")
                           .arg(told(_facts.usedBytes)));
    else
        _room->setText(tr("The backup will take about %1; %2 are free on this disk.")
                           .arg(told(_facts.usedBytes), told(room.backupFree)));
    // Never offered as an easy way out: only when a backup cannot be made.
    const bool offered = convertible && (!backup || _backupFailed);
    if (!offered && _noBackup->isChecked()) {
        const QSignalBlocker blocker(_noBackup);
        _noBackup->setChecked(false);
    }
    _noBackup->setVisible(offered);
    _upgrade->setEnabled(convertible && (backup || _noBackup->isChecked()));
}

void HistoryUpgradeDialog::_setWorking(bool working)
{
    for (QWidget *w : { static_cast<QWidget *>(_folderEdit),
                        static_cast<QWidget *>(_browseButton),
                        static_cast<QWidget *>(_noBackup),
                        static_cast<QWidget *>(_close),
                        static_cast<QWidget *>(_upgrade) })
        w->setEnabled(!working);
    _bar->setVisible(working);
    if (working)
        _failure->hide();
    _hint->setText(working
                       ? tr("Please wait: ngPost starts right after.")
                       : tr("If you close ngPost, nothing is changed: you will be asked again next "
                            "time."));
}

void HistoryUpgradeDialog::_start()
{
    if (_worker)
        return;
    const Request request{ _facts, _noBackup->isChecked() ? QString() : _folder() };
    _setWorking(true);
    _progress(Step::Reserving, _facts.file);
    // The history may be huge: off the GUI thread. The dialog outlives it.
    _worker = QThread::create([this, request] {
        const Report report = PostHistoryStore::upgrade(request,
                                                        [this](Step step, const QString &file) {
            QMetaObject::invokeMethod(this, [this, step, file] {
                _progress(step, file);
            }, Qt::QueuedConnection);
        });
        QMetaObject::invokeMethod(this, [this, report] { _report = report; }, Qt::QueuedConnection);
    });
    connect(_worker, &QThread::finished, this, &HistoryUpgradeDialog::_finished);
    _worker->start();
}

void HistoryUpgradeDialog::_progress(Step step, const QString &file)
{
    _sizeTimer.stop();
    _bar->setRange(0, 0);
    switch (step) {
    case Step::Reserving: _bar->setFormat(QString()); break;
    case Step::BackingUp:
        _written = file;
        _bar->setRange(0, 1000);
        _bar->setValue(0);
        _bar->setFormat(tr("Backup in progress: %p%"));
        _sizeTimer.start();
        break;
    case Step::Checking: _bar->setFormat(tr("Checking the backup...")); break;
    case Step::Converting: _bar->setFormat(tr("Upgrading the history...")); break;
    }
    if (step == Step::BackingUp)
        _room->setText(tr("Backup in progress..."));
    else if (step == Step::Checking)
        _room->setText(tr("Checking the backup..."));
    else if (step == Step::Converting)
        _room->setText(tr("Upgrading the history..."));
}

void HistoryUpgradeDialog::_finished()
{
    _sizeTimer.stop();
    _worker->deleteLater();
    _worker = nullptr;
    if (_report.outcome == Outcome::Done) {
        accept();
        return;
    }
    if (_report.outcome == Outcome::Changed) {
        _askAgain = true;
        QDialog::reject();
        return;
    }
    _backupFailed = _report.outcome == Outcome::BackupFailed;
    _setWorking(false);
    _refresh();
    _failure->setText(NgPost::historyUpgradeFailure(_report));
    _failure->show();
}

void HistoryUpgradeDialog::reject()
{
    if (!_worker) // else it ends first: never left halfway
        QDialog::reject();
}
