// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// What a post is made of, in its tab: where its files are dropped or listed,
// how much it is protected (a level, what it amounts to, the options behind
// it), and what the reader of the post will be able to see.
//
//========================================================================

#include "PostingWidget.h"
#include "ui_PostingWidget.h"

#include "NgPost.h"
#include "hmi/DependentControl.h"
#include "hmi/MainWindow.h"
#include "hmi/QueueIcons.h"
#include "hmi/QueueTableModel.h"
#include "hmi/UiTheme.h"
#include "tools/ExternalToolProcess.h"
#include "tools/ExternalToolResolver.h"
#include "utils/PathHelper.h"

#include <QClipboard>
#include <QCursor>
#include <QDir>
#include <QEvent>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QTimer>
#include <QToolTip>
#include <QWidgetAction>

using protection::Level;
using queueicons::Glyph;

namespace
{
constexpr int kUsualPar2 = 10; //!< a level that repairs never does so at 0 %
constexpr int kIcon = 16;
constexpr int kDropIcon = 40;
constexpr int kDropIconCompact = 28;
constexpr int kRateWidth = 84;
constexpr int kCopiedMs = 1200;

void setGlyph(QPushButton *button, const char *look, Glyph glyph)
{
    uitheme::setLook(button, look);
    button->setIcon(queueicons::inkIcon(glyph));
    button->setIconSize({ kIcon, kIcon });
}
} // namespace

void PostingWidget::_buildFilesArea()
{
    uitheme::setLook(_ui->dropZone, "drop");
    uitheme::setLook(_ui->dropTitle, "h1");
    _ui->dropFilesButton->setIcon(queueicons::inkIcon(Glyph::File));
    _ui->dropFolderButton->setIcon(queueicons::inkIcon(Glyph::Folder));
    setGlyph(_ui->selectFilesButton, "flat", Glyph::Plus);
    setGlyph(_ui->selectFolderButton, "flat", Glyph::Folder);
    setGlyph(_ui->clearFilesButton, "flat", Glyph::Trash);
    uitheme::setLook(_ui->filesCountLabel, "mute");
    _ui->dropZone->setFocusPolicy(Qt::ClickFocus); // where files are pasted
    // A right click picks files, as it does on the list.
    _ui->dropZone->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(_ui->dropZone,
            &QWidget::customContextMenuRequested,
            this,
            &PostingWidget::onSelectFilesClicked);
    connect(this,
            &PostingWidget::submissionEligibilityChanged,
            this,
            &PostingWidget::_refreshFilesArea);
    connect(_ui->filesList, &SignedListWidget::measured, this, &PostingWidget::_refreshFilesCount);
}

void PostingWidget::_buildRecipe()
{
    uitheme::setLook(_ui->recipeCard, "card");
    uitheme::setLook(_ui->protectionTitle, "h2");
    uitheme::setLook(_ui->detailLine, "line");
    uitheme::setLook(_ui->obfuscationLabel, "mute");
    uitheme::setLook(_ui->attachedLabel, "mute");
    uitheme::setLook(_ui->recipeWarning, "warn");
    uitheme::setLook(_ui->postButton, "primary");
    _levels = new ProtectionPicker(QStringLiteral("postLevel"), this);
    _ui->levelLayout->insertWidget(1, _levels);
    connect(_levels, &ProtectionPicker::picked, this, &PostingWidget::_pickLevel);

    _chips = new ChipsRow(_ui->recipeCard);
    _ui->recipeLayout->insertWidget(1, _chips);
    _ui->recipeWarning->setTextFormat(Qt::RichText);
    connect(_ui->recipeWarning, &QLabel::linkActivated, this, [this] {
        if (_ui->compressNameEdit->isEnabled())
            onGenCompressName();
    });

    uitheme::setLook(_ui->detailButton, "link");
    connect(_ui->detailButton, &QAbstractButton::clicked, this, [this] {
        _showDetail(_ui->detailArea->isHidden());
    });

    setGlyph(_ui->copyNameButton, "flat", Glyph::Copy);
    setGlyph(_ui->genCompressName, "flat", Glyph::Dice);
    setGlyph(_ui->showPassButton, "flat", Glyph::Eye);
    setGlyph(_ui->copyPassButton, "flat", Glyph::Copy);
    setGlyph(_ui->genPass, "flat", Glyph::Dice);
    for (QPushButton *button : { _ui->copyNameButton,
                                 _ui->genCompressName,
                                 _ui->showPassButton,
                                 _ui->copyPassButton,
                                 _ui->genPass })
        button->setCursor(Qt::PointingHandCursor);
    uitheme::setMono(_ui->compressNameEdit);
    uitheme::setMono(_ui->nzbPassEdit);
    connect(_ui->copyNameButton, &QAbstractButton::clicked, this, [this] {
        _copyToClipboard(_ui->copyNameButton, _ui->compressNameEdit);
    });
    connect(_ui->copyPassButton, &QAbstractButton::clicked, this, [this] {
        _copyToClipboard(_ui->copyPassButton, _ui->nzbPassEdit);
    });
    connect(_ui->showPassButton, &QAbstractButton::toggled, this, [this](bool shown) {
        _ui->nzbPassEdit->setEchoMode(shown ? QLineEdit::Normal : QLineEdit::Password);
    });
    _nameLengthSB = _buildLength(_ui->genCompressName, "nameLengthSB");
    _passLengthSB = _buildLength(_ui->genPass, "passLengthSB");
    // The rate of this post, or the general one again.
    connect(_ui->par2GeneralButton, &QAbstractButton::clicked, this, [this] {
        _ui->redundancySB->setValue(-1);
    });

    for (const QAbstractButton *box : std::initializer_list<QAbstractButton *>{
             _ui->compressCB,
             _ui->nzbPassCB,
             _ui->par2CB,
             _ui->hideSubjectsCB,
             _ui->hideNamesCB,
         })
        connect(box, &QAbstractButton::toggled, this, &PostingWidget::_refreshRecipe);
    for (const QLineEdit *edit : { _ui->compressNameEdit, _ui->nzbPassEdit })
        connect(edit, &QLineEdit::textChanged, this, &PostingWidget::_refreshRecipe);
    connect(_ui->redundancySB, &QSpinBox::valueChanged, this, &PostingWidget::_refreshPar2General);
    _showDetail(_hmi->postDetailShown());
    _retranslateRecipe();
}

QSpinBox *PostingWidget::_buildLength(QPushButton *dice, const char *name)
{
    auto *menu = new QMenu(this);
    auto *line = new QWidget(menu);
    auto *layout = new QHBoxLayout(line);
    auto *label = new QLabel(line);
    label->setObjectName(QLatin1String(name) + QStringLiteral("Label"));
    auto *length = new QSpinBox(line);
    length->setObjectName(QLatin1String(name));
    label->setBuddy(length);
    layout->addWidget(label);
    layout->addWidget(length);
    auto *entry = new QWidgetAction(menu);
    entry->setDefaultWidget(line);
    menu->addAction(entry);
    dice->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(dice, &QWidget::customContextMenuRequested, menu, [dice, menu](const QPoint &pos) {
        menu->popup(dice->mapToGlobal(pos));
    });
    return length;
}

void PostingWidget::_retranslateRecipe()
{
    _ui->filesList->setTitles(tr("File"), tr("Size"));
    const QString copy = tr("Copy to the clipboard");
    for (QPushButton *button : { _ui->copyNameButton, _ui->copyPassButton }) {
        button->setToolTip(copy);
        button->setAccessibleName(copy);
    }
    _ui->filesList->setAccessibleName(tr("Files"));
    _ui->compressNameEdit->setAccessibleName(_ui->compressCB->text());
    _ui->nzbPassEdit->setAccessibleName(_ui->nzbPassCB->text());
    _ui->redundancySB->setAccessibleName(_ui->par2CB->text());
    _ui->nzbFileEdit->setAccessibleName(_ui->nzbFileLbl->text());
    _ui->genCompressName->setAccessibleName(tr("Draw a random name"));
    _ui->genPass->setAccessibleName(tr("Draw a random password"));
    _ui->showPassButton->setToolTip(tr("Show the password"));
    _ui->showPassButton->setAccessibleName(_ui->showPassButton->toolTip());
    _ui->par2GeneralButton->setToolTip(tr("Follow the general setting again"));
    for (const char *name : { "nameLengthSBLabel", "passLengthSBLabel" })
        if (auto *label = findChild<QLabel *>(QLatin1String(name)))
            label->setText(tr("Length:"));
    _showDetail(!_ui->detailArea->isHidden());
    _refreshFilesArea();
    _refreshPar2General();
}

void PostingWidget::_showDetail(bool shown)
{
    _ui->detailLine->setVisible(shown);
    _ui->detailArea->setVisible(shown);
    _ui->detailButton->setText(shown ? tr("Hide the detail") : tr("Detail"));
    _ui->detailButton->setIcon(queueicons::linkIcon(shown ? Glyph::ChevronUp : Glyph::Chevron));
    _hmi->setPostDetailShown(shown);
}

bool PostingWidget::_nameIsTyped() const
{
    const QString name = _ui->compressNameEdit->text();
    return !name.isEmpty() && name != _drawnName && name != _filesName;
}

bool PostingWidget::_isRepaired() const
{
    return _ui->par2CB->isChecked()
        && (_ui->redundancySB->rate() > 0 || !_ngPost->_par2ArgsCustom.isEmpty());
}

protection::Options PostingWidget::_protection() const
{
    const QString name = _ui->compressNameEdit->text();
    protection::Options options;
    options.archive = _ui->compressCB->isChecked();
    options.randomName = !name.isEmpty() && name == _drawnName;
    options.password = !_archivePassword().isEmpty();
    options.repaired = _isRepaired();
    options.hiddenSubjects = _ui->hideSubjectsCB->isChecked();
    return options;
}

void PostingWidget::_pickLevel(Level level)
{
    if (level == Level::Custom) { // the options below are how it is made
        _showDetail(true);
        _ui->compressCB->setFocus();
        return;
    }
    const bool packs = level == Level::Protected || level == Level::Secret;
    _ui->compressCB->setChecked(packs);
    if (packs) {
        // What was typed is kept, and what was drawn before too.
        if (!_nameIsTyped() && !_protection().randomName)
            onGenCompressName();
        _ui->nzbPassCB->setChecked(true);
        if (_ui->nzbPassEdit->text().isEmpty())
            _renewArchivePassword(true);
    }
    _ui->par2CB->setChecked(level != Level::Direct);
    if (level != Level::Direct && !_isRepaired())
        _ui->redundancySB->setValue(kUsualPar2);
    _ui->hideSubjectsCB->setChecked(level == Level::Secret);
    _refreshRecipe();
}

void PostingWidget::_refreshRecipe()
{
    if (!_levels)
        return;
    _refreshLevels();
    _refreshChips();
    _refreshRecipeNotes();
}

void PostingWidget::_refreshLevels()
{
    const bool archiver = externaltool::executable(_ngPost->_rarPath);
    const bool par2 = externaltool::executable(_ngPost->_par2Path);
    for (const Level level :
         { Level::Direct, Level::Repairable, Level::Protected, Level::Secret, Level::Custom }) {
        const bool packs = level == Level::Protected || level == Level::Secret;
        const bool repairs = packs || level == Level::Repairable;
        const QString missing = packs && !archiver
            ? tr("No archive tool was found on this computer (Settings, Preparation).")
            : repairs && !par2
            ? tr("No PAR2 tool was found on this computer (Settings, Preparation).")
            : QString();
        _levels->setMissing(level,
                            ProtectionPicker::said(level, _ngPost->_historyStorePasswords),
                            missing);
    }
    _levels->setLevel(protection::levelOf(_protection()));
}

void PostingWidget::_refreshChips()
{
    const QString password = _archivePassword();
    protection::Details details;
    details.archiver = _ngPost->archiverName();
    details.password = password.isEmpty()    ? protection::Password::None
        : password == _drawnPassword         ? protection::Password::Random
        : password == _ngPost->_rarPassFixed ? protection::Password::Usual
                                             : protection::Password::Chosen;
    // Its own arguments say how much.
    details.rate = !_ngPost->_par2ArgsCustom.isEmpty() && _ui->redundancySB->value() < 0
        ? -1
        : _ui->redundancySB->rate();
    details.hiddenNames = _ui->hideNamesCB->isChecked();
    _chips->say(protection::said(_protection(), details, _hmi->isCompact()));
}

//! What can still be read of a post whose subjects are hidden, only if so.
QStringList PostingWidget::_protectionNotes() const
{
    const protection::Options is = _protection();
    QStringList notes;
    if (is.archive && _ui->hideNamesCB->isChecked()) {
        QString lost = tr("The extracted files lose their real name and their extension.");
        if (_ui->filesList->hasFolder())
            lost += QLatin1Char(' ') + tr("The names inside the folder do not change.");
        notes << lost;
    }
    if (!is.hiddenSubjects)
        return notes;
    if (!is.archive) {
        notes << (is.repaired ? tr("The real names can still be read in the PAR2 files and in the "
                                   "NZB file.")
                              : tr("The real names can still be read in the NZB file."));
        return notes;
    }
    if (!is.password)
        notes << tr("Anyone can read what the archive holds.");
    if (!is.randomName)
        notes << (is.repaired
                      ? tr("The name of the archive can be read in the PAR2 files and in the NZB "
                           "file.")
                      : tr("The name of the archive can be read in the NZB file."));
    bool hasNfo = false;
    for (int i = 0; i < _ui->filesList->count(); ++i)
        hasNfo = hasNfo
            || _ui->filesList->item(i)->text().endsWith(QLatin1String(".nfo"), Qt::CaseInsensitive);
    if (hasNfo && _ngPost->_keepNfoExtension)
        notes << tr("Anyone can read the .nfo.");
    if (is.password)
        notes << tr("Keep the NZB file: it holds the password, and it alone finds the post.");
    return notes;
}

void PostingWidget::_refreshRecipeNotes()
{
    const protection::Options is = _protection();
    const QStringList notes = _protectionNotes();
    _ui->recipeNote->setText(notes.join(QLatin1Char('\n')));
    _ui->recipeNote->setVisible(!notes.isEmpty());
    uitheme::setLook(_ui->recipeNote,
                     is.archive && _ui->hideNamesCB->isChecked() ? "warn" : "small");

    // Said with the detail folded too.
    QStringList warnings;
    if (!is.archive && _ui->filesList->hasFolder())
        warnings << tr("A folder is only posted in an archive: choose \"Protected\", or compress "
                       "this post.")
                        .toHtmlEscaped();
    if (_ui->par2CB->isChecked() && !is.repaired)
        warnings << tr("PAR2 at 0 %: no repair file is made.").toHtmlEscaped();
    if (is.archive && _nameIsTyped() && is.password && is.repaired)
        warnings << tr("With an archive name of your own, this post is neither \"Protected\" nor "
                       "\"Secret\".")
                        .toHtmlEscaped()
                + (_ui->compressNameEdit->isEnabled() ? QStringLiteral(" <a href=\"name\">%1</a>")
                                                            .arg(tr("Random name").toHtmlEscaped())
                                                      : QString());
    _ui->recipeWarning->setText(warnings.join(QStringLiteral("<br/>")));
    _ui->recipeWarning->setVisible(!warnings.isEmpty());
}

void PostingWidget::_refreshPar2General()
{
    const int general = static_cast<int>(_ngPost->par2DefaultPercentage());
    _ui->redundancySB->setGeneral(general);
    const bool own = hasPar2PercentageOverride();
    QPushButton *said = _ui->par2GeneralButton;
    said->setText(own ? tr("General setting: %1 %").arg(general) : tr("general setting"));
    uitheme::setLook(said, own ? "link" : "hint");
    said->setEnabled(own && _ui->redundancySB->isEnabled());
    _refreshRecipe();
}

void PostingWidget::_refreshFilesArea()
{
    const int listed = _ui->filesList->count();
    _ui->filesStack->setCurrentWidget(listed == 0 && takesFiles() ? _ui->dropPage : _ui->filesPage);
    const QString folder = _ngPost->_nzbPath;
    _ui->nzbFileEdit->setPlaceholderText(
        folder.isEmpty() ? tr("Named after the first file")
                         : tr("Named after the first file, in %1").arg(PathHelper::homely(folder)));
    _refreshFilesCount();
    _refreshRecipe();
}

void PostingWidget::_refreshFilesCount()
{
    const qint64 bytes = _ui->filesList->totalBytes();
    QString said = tr("%n item(s)", nullptr, _ui->filesList->count());
    if (bytes >= 0)
        said += QStringLiteral(" · ") + QueueTableModel::sizeText(bytes);
    _ui->filesCountLabel->setText(said);
}

void PostingWidget::refreshCompact()
{
    _ui->protectionTitle->setVisible(!_hmi->isCompact());
    _drawIcons();
    _refreshChips();
}

void PostingWidget::_drawIcons()
{
    const qreal scale = _ngPost->uiZoom() / 100.0;
    const int size = qRound((_hmi->isCompact() ? kDropIconCompact : kDropIcon) * scale);
    _ui->dropIcon->setPixmap(queueicons::icon(Glyph::Upload, uitheme::colors().link, size)
                                 .pixmap(QSize(size, size), devicePixelRatioF()));
    const int icon = qRound(kIcon * scale);
    for (QPushButton *button : std::initializer_list<QPushButton *>{ _ui->dropFilesButton,
                                                                     _ui->dropFolderButton,
                                                                     _ui->selectFilesButton,
                                                                     _ui->selectFolderButton,
                                                                     _ui->clearFilesButton,
                                                                     _ui->detailButton,
                                                                     _ui->copyNameButton,
                                                                     _ui->genCompressName,
                                                                     _ui->showPassButton,
                                                                     _ui->copyPassButton,
                                                                     _ui->genPass })
        button->setIconSize({ icon, icon });
    _ui->redundancySB->setFixedWidth(qRound(kRateWidth * scale));
}

void PostingWidget::showDropTarget(bool over)
{
    uitheme::setLook(_ui->dropZone, over ? "dropover" : "drop");
}

void PostingWidget::_copyToClipboard(QPushButton *button, QLineEdit *edit)
{
    const QString text = edit->text();
    if (text.isEmpty()) {
        QToolTip::showText(QCursor::pos(), tr("Nothing to copy"), edit, {}, 1500);
        return;
    }
    QGuiApplication::clipboard()->setText(text);
    QToolTip::showText(QCursor::pos(), tr("Copied!"), edit, {}, 1500);
    button->setIcon(queueicons::inkIcon(Glyph::Check));
    // The last click counts: the sign stays as long after it.
    auto *timer = button->findChild<QTimer *>();
    if (!timer) {
        timer = new QTimer(button);
        timer->setSingleShot(true);
        connect(timer, &QTimer::timeout, button, [button] {
            button->setIcon(queueicons::inkIcon(Glyph::Copy));
        });
    }
    timer->start(kCopiedMs);
}

void PostingWidget::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (!_levels)
        return; // still being built
    if (event->type() == QEvent::PaletteChange || event->type() == QEvent::FontChange)
        _drawIcons();
}

void PostingWidget::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    // A tool may have been installed, or its path given, meanwhile.
    refreshCompact();
    _refreshLevels();
}
