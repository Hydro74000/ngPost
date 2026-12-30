// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// How the Auto Post page protects the posts to come: a level, what it amounts
// to, and the rules behind it (AUTO_*). Rules, not values: each post draws its
// own name and its own password.
//
//========================================================================

#include "AutoPostWidget.h"
#include "ui_AutoPostWidget.h"

#include "NgPost.h"
#include "hmi/DependentControl.h"
#include "hmi/FlowLayout.h"
#include "hmi/MainWindow.h"
#include "hmi/PostingWidget.h"
#include "hmi/ProtectionPicker.h"
#include "hmi/QueueIcons.h"
#include "hmi/UiTheme.h"
#include "tools/ExternalToolProcess.h"
#include "tools/ExternalToolResolver.h"

#include <QCheckBox>
#include <QComboBox>
#include <QLabel>
#include <QScopedValueRollback>
#include <QSpinBox>
#include <QStandardItemModel>
#include <QVBoxLayout>

using protection::Level;
using queueicons::Glyph;

namespace
{
constexpr int kUsualPar2 = 10; //!< a level that repairs never does so at 0 %
constexpr int kAcross = 8;     //!< between what is on a line of the detail
constexpr int kBetween = 8;    //!< between its lines, once there are several

//! The rows of the password choice.
enum PassRow {
    kNoPass,
    kRandomPass,
    kDefaultPass
};

int rowOf(NgPost::AutoPass pass)
{
    return pass == NgPost::AutoPass::Random ? kRandomPass
        : pass == NgPost::AutoPass::Default ? kDefaultPass
                                            : kNoPass;
}

//! What stays together when a line is too long: a name and its fields.
QWidget *group(QWidget *parent, const std::initializer_list<QWidget *> &fields)
{
    auto *box = new QWidget(parent);
    auto *line = new QHBoxLayout(box);
    line->setContentsMargins(0, 0, 10, 0);
    line->setSpacing(kAcross);
    for (QWidget *field : fields)
        line->addWidget(field);
    return box;
}

template <typename Field>
Field *named(const char *name, QWidget *parent)
{
    auto *field = new Field(parent);
    field->setObjectName(QLatin1String(name));
    return field;
}
} // namespace

void AutoPostWidget::_buildRules()
{
    uitheme::setLook(_ui->recipeCard, "card");
    uitheme::setLook(_ui->protectionTitle, "h2");
    uitheme::setLook(_ui->detailLine, "line");
    uitheme::setLook(_ui->detailButton, "link");
    uitheme::setLook(_ui->lockedLabel, "small");
    _levels = new ProtectionPicker(QStringLiteral("autoLevel"), this);
    _ui->levelLayout->insertWidget(1, _levels);
    connect(_levels, &ProtectionPicker::picked, this, &AutoPostWidget::_pickLevel);
    _chips = new ChipsRow(_ui->recipeCard);
    _ui->recipeLayout->insertWidget(1, _chips);

    QWidget *area = _ui->detailArea;
    _archiveLabel = new QLabel(area);
    _archiveMode = named<QComboBox>("archiveModeCB", area);
    _nameLength = named<QSpinBox>("nameLengthSB", area);
    _passLabel = new QLabel(area);
    _passMode = named<QComboBox>("passModeCB", area);
    _passLength = named<QSpinBox>("passLengthSB", area);
    _par2Label = new QLabel(area);
    _par2Mode = named<QComboBox>("par2ModeCB", area);
    _par2Rate = named<QSpinBox>("redundancySB", area);
    _hideLabel = new QLabel(area);
    _hideSubjects = named<QCheckBox>("hideSubjectsCB", area);
    _hideNames = named<QCheckBox>("hideNamesCB", area);
    _keepArchives = named<QCheckBox>("keepRarCB", area);
    // Filled here, said by _retranslateRules().
    for (QComboBox *box : { _archiveMode, _passMode, _par2Mode }) {
        box->addItems({ QString(), QString(), QString() });
        box->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    }
    _par2Rate->setRange(0, 100);
    _par2Rate->setSuffix(QStringLiteral(" %"));

    auto *lines = new QVBoxLayout(area);
    lines->setContentsMargins(0, 0, 0, 0);
    lines->setSpacing(10);
    auto *rules = new FlowLayout(nullptr, kAcross, kBetween);
    rules->addWidget(group(area, { _archiveLabel, _archiveMode, _nameLength }));
    rules->addWidget(group(area, { _passLabel, _passMode, _passLength }));
    rules->addWidget(group(area, { _par2Label, _par2Mode, _par2Rate }));
    lines->addLayout(rules);
    auto *hidden = new FlowLayout(nullptr, kAcross, kBetween);
    hidden->addWidget(group(area, { _hideLabel, _hideSubjects }));
    hidden->addWidget(group(area, { _hideNames }));
    hidden->addWidget(group(area, { _keepArchives }));
    lines->addLayout(hidden);
    _note = named<QLabel>("autoRulesNote", area);
    _note->setWordWrap(true);
    uitheme::setLook(_note, "warn");
    lines->addWidget(_note);

    connect(_ui->detailButton, &QAbstractButton::clicked, this, [this] {
        _showDetail(_ui->detailArea->isHidden());
    });
    _showDetail(false);
}

void AutoPostWidget::_connectRules()
{
    connect(_archiveMode, &QComboBox::currentIndexChanged, this, [this](int mode) {
        NgPost::AutoPacking &packing = _ngPost->_autoPacking;
        packing.compress = mode != kNoArchive;
        packing.genName = mode == kRandomName;
        // This page never posts files bare.
        if (!packing.compress)
            packing.doPar2 = true;
        _rulesChanged();
    });
    connect(_par2Mode, &QComboBox::currentIndexChanged, this, [this](int mode) {
        NgPost::AutoPacking &packing = _ngPost->_autoPacking;
        packing.doPar2 = mode != kNoPar2;
        if (packing.doPar2)
            packing.par2Pct = mode == kGeneralRate
                ? -1
                : qMin(static_cast<int>(_ngPost->par2DefaultPercentage()), _par2Rate->maximum());
        else if (!packing.compress)
            packing.compress = true;
        _rulesChanged();
    });
    connect(_passMode, &QComboBox::currentIndexChanged, this, [this](int row) {
        _ngPost->_autoPass = row == kRandomPass ? NgPost::AutoPass::Random
            : row == kDefaultPass               ? NgPost::AutoPass::Default
                                                : NgPost::AutoPass::None;
        _rulesChanged();
    });
    // Each number alone: one the file gave out of the range of its box stays as
    // it is until the user changes that one.
    for (QSpinBox *box : { _nameLength, _passLength, _par2Rate })
        box->setKeyboardTracking(false); // "1" is not a value while typing 15
    connect(_nameLength, &QSpinBox::valueChanged, this, [this](int length) {
        _ngPost->_autoPacking.lengthName = static_cast<uint>(length);
    });
    connect(_passLength, &QSpinBox::valueChanged, this, [this](int length) {
        _ngPost->_autoPacking.lengthPass = static_cast<uint>(length);
    });
    connect(_par2Rate, &QSpinBox::valueChanged, this, [this](int rate) {
        _ngPost->_autoPacking.par2Pct = rate;
        _rulesChanged();
    });
    connect(_keepArchives, &QAbstractButton::toggled, this, [this](bool kept) {
        _ngPost->_autoPacking.keepRar = kept;
    });
    const auto hide = [this] {
        _ngPost->_autoPacking.obfuscation = NgPost::Obfuscation{ _hideSubjects->isChecked(),
                                                                 _hideNames->isChecked() };
        _rulesChanged();
    };
    for (const QCheckBox *box : { _hideSubjects, _hideNames })
        connect(box, &QAbstractButton::toggled, this, hide);
}

void AutoPostWidget::_loadRules()
{
    // Shown, never taken for a choice of the user.
    const QSignalBlocker archive(_archiveMode), pass(_passMode), par2(_par2Mode);
    const QSignalBlocker nameLength(_nameLength), passLength(_passLength), rate(_par2Rate);
    const QSignalBlocker subjects(_hideSubjects), names(_hideNames), kept(_keepArchives);
    const NgPost::AutoPacking &packing = _ngPost->_autoPacking;
    const NgPost::Obfuscation hidden = _ngPost->_autoObfuscation();
    _archiveMode->setCurrentIndex(!packing.compress     ? kNoArchive
                                      : packing.genName ? kRandomName
                                                        : kFileName);
    _nameLength->setValue(static_cast<int>(packing.lengthName));
    _passLength->setValue(static_cast<int>(packing.lengthPass));
    _passMode->setCurrentIndex(rowOf(_ngPost->autoPassChoice()));
    _par2Mode->setCurrentIndex(!packing.doPar2           ? kNoPar2
                                   : packing.par2Pct < 0 ? kGeneralRate
                                                         : kOwnRate);
    _par2Rate->setValue(packing.par2Pct < 0 ? static_cast<int>(_ngPost->par2DefaultPercentage())
                                            : packing.par2Pct);
    _keepArchives->setChecked(packing.keepRar);
    _hideSubjects->setChecked(hidden.articles);
    _hideNames->setChecked(hidden.fileName);
}

void AutoPostWidget::_rulesChanged()
{
    _loadRules();
    _refreshRules();
}

protection::Options AutoPostWidget::_protection() const
{
    const NgPost::AutoPacking &packing = _ngPost->_autoPacking;
    const int rate = packing.par2Pct < 0 ? static_cast<int>(_ngPost->par2DefaultPercentage())
                                         : packing.par2Pct;
    protection::Options options;
    options.archive = packing.compress;
    options.randomName = packing.genName;
    options.password = _ngPost->autoPassChoice() != NgPost::AutoPass::None;
    options.repaired = packing.doPar2 && (rate > 0 || !_ngPost->_par2ArgsCustom.isEmpty());
    options.hiddenSubjects = _ngPost->_autoObfuscation().articles;
    return options;
}

void AutoPostWidget::_pickLevel(Level level)
{
    if (level == Level::Custom) { // the rules below are how it is made
        _showDetail(true);
        _archiveMode->setFocus();
        return;
    }
    NgPost::AutoPacking &packing = _ngPost->_autoPacking;
    packing.compress = level != Level::Repairable;
    if (packing.compress) {
        packing.genName = true;
        if (_ngPost->autoPassChoice() == NgPost::AutoPass::None)
            _ngPost->_autoPass = NgPost::AutoPass::Random;
    }
    packing.doPar2 = true;
    if (!_protection().repaired)
        packing.par2Pct = kUsualPar2;
    NgPost::Obfuscation hidden = _ngPost->_autoObfuscation();
    if (hidden.articles != (level == Level::Secret)) {
        hidden.articles = level == Level::Secret;
        packing.obfuscation = hidden;
    }
    _rulesChanged();
}

void AutoPostWidget::_refreshRules()
{
    _refreshLevels();
    const NgPost::AutoPacking &packing = _ngPost->_autoPacking;
    const NgPost::AutoPass pass = _ngPost->autoPassChoice();
    protection::Details details;
    details.archiver = _ngPost->archiverName();
    details.password = pass == NgPost::AutoPass::Random ? protection::Password::Random
        : pass == NgPost::AutoPass::Default             ? protection::Password::Usual
                                                        : protection::Password::None;
    if (packing.par2Pct >= 0)
        details.rate = packing.par2Pct;
    else if (_ngPost->_par2ArgsCustom.isEmpty())
        details.rate = static_cast<int>(_ngPost->par2DefaultPercentage());
    const NgPost::Obfuscation hidden = _ngPost->_autoObfuscation();
    details.hiddenNames = hidden.fileName;
    _chips->say(protection::said(_protection(), details, _hmi->isCompact()));

    QStringList notes;
    if (!packing.compress)
        notes << tr("Without an archive, a folder can neither be posted nor monitored.");
    if (packing.compress && hidden.fileName)
        notes << tr("The extracted files lose their real name and their extension. The names "
                    "inside a folder do not change.");
    _note->setText(notes.join(QLatin1Char('\n')));
    _note->setVisible(!notes.isEmpty());
    updatePackingDependents();
}

void AutoPostWidget::_refreshLevels()
{
    const bool archiver = externaltool::executable(_ngPost->_rarPath);
    const bool par2 = externaltool::executable(_ngPost->_par2Path);
    for (const Level level :
         { Level::Direct, Level::Repairable, Level::Protected, Level::Secret, Level::Custom }) {
        const bool packs = level == Level::Protected || level == Level::Secret;
        const bool repairs = packs || level == Level::Repairable;
        const QString missing = level == Level::Direct
            ? tr("Auto Post never sends files without an archive or repair files.")
            : packs && !archiver
            ? tr("No archive tool was found on this computer (Settings, Preparation).")
            : repairs && !par2
            ? tr("No PAR2 tool was found on this computer (Settings, Preparation).")
            : QString();
        _levels->setMissing(level,
                            ProtectionPicker::said(level, _ngPost->_historyStorePasswords),
                            missing);
    }
    _levels->setLevel(protection::levelOf(_protection()));
    if (_isMonitoring)
        _levels->lockOthers(_ui->lockedLabel->text());
}

void AutoPostWidget::updatePackingDependents()
{
    const bool compress = _archiveMode->currentIndex() != kNoArchive;
    const QString needsArchive = tr("Only with an archive");
    setDependentEnabled(_nameLength,
                        _archiveMode->currentIndex() == kRandomName,
                        tr("length of the random archive name"),
                        tr("Only for a random name"));
    setDependentEnabled(_passMode,
                        compress,
                        tr("password of the archives: none, a random one, or the default password "
                           "of the settings"),
                        needsArchive);
    setDependentEnabled(_passLength,
                        compress && _passMode->currentIndex() == kRandomPass,
                        tr("length of the random archive password"),
                        compress ? tr("Only for a random password") : needsArchive);
    setDependentEnabled(_hideNames,
                        compress,
                        tr("The files are renamed at random before they are packed"),
                        needsArchive);
    _hideSubjects->setToolTip(tr("Random subjects and a random poster: only the NZB file finds "
                                 "the post"));
    _keepArchives->setToolTip(tr("The archives and the PAR2 files stay on disk once they are "
                                 "posted, instead of being deleted"));
    _par2Mode->setToolTip(
        tr("Using the PAR2 arguments of the configuration: %1").arg(_ngPost->par2ArgsInUse()));
    _par2Rate->setVisible(_par2Mode->currentIndex() == kOwnRate);

    // Every new file of a monitored folder reads these: frozen until it stops,
    // whatever calls this meanwhile (a language change, new PAR2 defaults).
    _archiveMode->setEnabled(!_isMonitoring);
    _par2Mode->setEnabled(!_isMonitoring);
    _par2Rate->setEnabled(!_isMonitoring);
    _hideSubjects->setEnabled(!_isMonitoring);
    _keepArchives->setEnabled(!_isMonitoring);
    if (_isMonitoring)
        for (QWidget *field :
             std::initializer_list<QWidget *>{ _nameLength, _passMode, _passLength, _hideNames })
            field->setEnabled(false);
}

void AutoPostWidget::_showDetail(bool shown)
{
    _ui->detailLine->setVisible(shown);
    _ui->detailArea->setVisible(shown);
    _ui->detailButton->setText(shown ? tr("Hide the detail") : tr("Detail"));
    _ui->detailButton->setIcon(queueicons::linkIcon(shown ? Glyph::ChevronUp : Glyph::Chevron));
}

void AutoPostWidget::_retranslateRules()
{
    _archiveLabel->setText(tr("Archive name"));
    _passLabel->setText(tr("Password"));
    _par2Label->setText(QStringLiteral("PAR2"));
    _hideLabel->setText(tr("Obfuscation"));
    _archiveMode->setItemText(kRandomName, tr("Random"));
    _archiveMode->setItemText(kFileName, tr("That of the file"));
    _archiveMode->setItemText(kNoArchive, tr("No archive"));
    _passMode->setItemText(kNoPass, tr("None"));
    _passMode->setItemText(kRandomPass, tr("Random"));
    _passMode->setItemText(kDefaultPass, tr("Usual"));
    _par2Mode->setItemText(kGeneralRate,
                           tr("General rate (%1 %)").arg(_ngPost->par2DefaultPercentage()));
    _par2Mode->setItemText(kOwnRate, tr("Its own rate"));
    _par2Mode->setItemText(kNoPar2, tr("None"));
    _nameLength->setSuffix(tr(" char."));
    _passLength->setSuffix(tr(" char."));
    _hideSubjects->setText(tr("Subjects and poster"));
    _hideNames->setText(tr("Names of the files"));
    _keepArchives->setText(tr("Keep the archives"));
    _archiveMode->setAccessibleName(_archiveLabel->text());
    _nameLength->setAccessibleName(tr("Length of the archive name"));
    _passMode->setAccessibleName(_passLabel->text());
    _passLength->setAccessibleName(tr("Length of the password"));
    _par2Mode->setAccessibleName(_par2Label->text());
    _par2Rate->setAccessibleName(tr("PAR2 rate"));
    _showDetail(!_ui->detailArea->isHidden());
}

void AutoPostWidget::refreshPasswordChoices()
{
    // The default password can only be chosen while there is one. Gone, the
    // archives stay protected by a random one, never by a password nobody set.
    const bool hasDefault = !_ngPost->_rarPassFixed.isEmpty();
    auto *rows = qobject_cast<QStandardItemModel *>(_passMode->model());
    if (QStandardItem *row = rows ? rows->item(kDefaultPass) : nullptr)
        row->setEnabled(hasDefault);
    if (!hasDefault && _ngPost->_autoPass == NgPost::AutoPass::Default)
        _ngPost->_autoPass = NgPost::AutoPass::Random;
    _rulesChanged();
}

void AutoPostWidget::refreshPar2Default()
{
    _par2Mode->setItemText(kGeneralRate,
                           tr("General rate (%1 %)").arg(_ngPost->par2DefaultPercentage()));
    _rulesChanged();
}
