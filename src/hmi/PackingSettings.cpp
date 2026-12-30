// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The Preparation page of the settings (hmi/PackingSettings.h).
//
//========================================================================

#include "hmi/PackingSettings.h"
#include "NgPost.h"
#include "hmi/DependentControl.h"
#include "hmi/ExternalToolPathWidget.h"
#include "hmi/QueueIcons.h"
#include "hmi/ProtectionPicker.h"
#include "hmi/SettingsPage.h"
#include "hmi/UiTheme.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QVBoxLayout>

#include <climits>
#include <functional>

using settingsform::showChecked;
using settingsform::showValue;

namespace
{
constexpr int kMinLength = 5;
constexpr int kMaxLength = 50;
constexpr int kMaxVolumeSize = 1000000;
constexpr int kUsualPar2 = 10; //!< when a level needs PAR2 and the rate is 0
constexpr int kAdvisedNameLength = 17;
constexpr int kAdvisedPassLength = 16;
constexpr int kAdvisedVolumeSize = 100;
constexpr int kToolWidth = 160;
constexpr int kPathWidth = 440;
constexpr double kRatioStep = 0.05;

//! A rate whose first step up from none goes where it is told; "1" typed is 1.
class RateFromNoneSpinBox : public QSpinBox
{
public:
    RateFromNoneSpinBox(std::function<int()> first, QWidget *parent)
        : QSpinBox(parent)
        , _first(std::move(first))
    {
    }
    void stepBy(int steps) override
    {
        if (value() == 0 && steps > 0)
            setValue(_first());
        else
            QSpinBox::stepBy(steps);
    }

private:
    std::function<int()> _first;
};

int shown(uint value)
{
    return static_cast<int>(qMin(value, uint(INT_MAX)));
}

QString keywordOf(NgPost::Opt option)
{
    return NgPost::optionName(option);
}

//! In the order the configuration file has always had them.
QStringList ordered(const QStringList &packing)
{
    QStringList sorted;
    for (const QString &keyword : NgPost::defaultPackKeywords())
        if (packing.contains(keyword, Qt::CaseInsensitive))
            sorted << keyword;
    return sorted;
}

QStringList withKeyword(QStringList packing, NgPost::Opt option, bool wanted)
{
    packing.removeAll(keywordOf(option));
    if (wanted)
        packing << keywordOf(option);
    return ordered(packing);
}

void showChoice(QComboBox *box, int choice)
{
    const QSignalBlocker blocker(box);
    box->setCurrentIndex(choice);
}
} // namespace

PackingSettings::PackingSettings(NgPost *ngPost, QWidget *parent)
    : QWidget(parent)
    , _ngPost(ngPost)
    , _form("PackingSettings", this)
    , _texts([this] { emit edited(); })
{
    _form.startPage(static_cast<int>(SettingsPage::Page::Preparation));
    setObjectName(QStringLiteral("packingSettings"));
    auto *page = new QVBoxLayout(this);
    page->setContentsMargins(0, 0, 0, 0);
    page->setSpacing(11);
    _buildLevels(page);
    _buildProtection(page);
    _buildArchives(page);
    _buildFolder(page);
    page = _form.addAdvanced(page,
                             "packingAdvancedButton",
                             QT_TR_NOOP("Advanced options: lengths, number of volumes, "
                                        "archives kept, path of the tool, PAR2"));
    _buildAdvanced(page);
    _buildMemory(page);
    for (const QSpinBox *box : { _par2, _nameLength, _passLength, _volumeSize, _maxVolumes })
        connect(box->findChild<QLineEdit *>(),
                &QLineEdit::textEdited,
                this,
                &PackingSettings::edited);
    for (const QLineEdit *line : { _pass, _folder })
        connect(line, &QLineEdit::textEdited, this, &PackingSettings::edited);
    load();
}

void PackingSettings::_buildLevels(QVBoxLayout *page)
{
    _form.addSection(page, QT_TR_NOOP("Protection of the new posts"));
    _levels = new ProtectionPicker(QStringLiteral("level"), this);
    _form.addWide(page,
                  QT_TR_NOOP("Protection of the new posts"),
                  _levels,
                  "PACK, obfuscate, RAR_PASS, PAR2_PCT");
    connect(_levels, &ProtectionPicker::picked, this, &PackingSettings::_pickLevel);
    _levelSaid = _form.addNote("levelLabel");
}

void PackingSettings::_buildProtection(QVBoxLayout *page)
{
    _archive = new QComboBox(this);
    _archive->setObjectName(QStringLiteral("archiveNameCB"));
    _archive->addItems({ {}, {}, {} });
    _form.setWidth(_archive, settingsform::kListWidth);
    _form.addRow(page, QT_TR_NOOP("Archive name"), nullptr, _archive, "PACK, LENGTH_NAME");
    connect(_archive, &QComboBox::activated, this, &PackingSettings::_pickArchive);

    _password = new QComboBox(this);
    _password->setObjectName(QStringLiteral("archivePasswordCB"));
    _password->addItems({ {}, {}, {} });
    _form.setWidth(_password, settingsform::kListWidth);
    _form.addRow(page,
                 QT_TR_NOOP("Archive password"),
                 nullptr,
                 _password,
                 "RAR_PASS, PACK, LENGTH_PASS");
    connect(_password, &QComboBox::activated, this, &PackingSettings::_pickPassword);

    _pass = new QLineEdit(this);
    _pass->setObjectName(QStringLiteral("rarPassEdit"));
    _form.setWidth(_pass, settingsform::kFolderWidth);
    _drawPass = new QPushButton(this);
    _drawPass->setObjectName(QStringLiteral("genPass"));
    _drawPass->setIcon(queueicons::inkIcon(queueicons::Glyph::Dice));
    _form.say(QT_TR_NOOP("Draw a random password"), [this](const QString &text) {
        _drawPass->setToolTip(text);
        _drawPass->setAccessibleName(text);
    });
    _fixed = _form.addRow(page,
                          QT_TR_NOOP("Password of every archive"),
                          QT_TR_NOOP("Like any other, it is also written in the NZB file."),
                          _form.group({ _pass, _drawPass }),
                          "RAR_PASS");
    connect(_pass, &QLineEdit::editingFinished, this, &PackingSettings::_takeTypedPassword);
    connect(_drawPass, &QPushButton::clicked, this, &PackingSettings::_drawPassword);

    // Up from none: back to the rate there was, not to 1 %.
    auto *rate = new RateFromNoneSpinBox([this] {
        const int held = shown(_ngPost->_par2PctDefault);
        return held > 0 ? held : kUsualPar2;
    }, this);
    _par2 = _form.spinBox("par2DefaultSB", rate);
    _par2->setSuffix(QStringLiteral(" %"));
    _form.say(QT_TR_NOOP("None"),
              [this](const QString &text) { _par2->setSpecialValueText(text); });
    _form.addRow(page, QT_TR_NOOP("PAR2 repair files"), nullptr, _par2, "PAR2_PCT, PACK");
    connect(_par2, &QSpinBox::valueChanged, this, &PackingSettings::_takePar2);

    _hideSubjects = new QCheckBox(this);
    _hideSubjects->setObjectName(QStringLiteral("obfuscateMsgIdCB"));
    _form.say(QT_TR_NOOP("Subjects and poster"),
              [this](const QString &text) { _hideSubjects->setText(text); });
    _hideFileNames = new QCheckBox(this);
    _hideFileNames->setObjectName(QStringLiteral("obfuscateFileNameCB"));
    _form.say(QT_TR_NOOP("File names"),
              [this](const QString &text) { _hideFileNames->setText(text); });
    _form.addRow(page,
                 QT_TR_NOOP("Obfuscation"),
                 QT_TR_NOOP("Hiding the file names makes them lose their real name and their "
                            "extension once extracted. It needs an archive."),
                 _form.group({ _hideSubjects, _hideFileNames }),
                 "obfuscate");
    for (QCheckBox *box : { _hideSubjects, _hideFileNames })
        connect(box, &QCheckBox::toggled, this, &PackingSettings::_takeObfuscation);

    QPushButton *own = _form.button("autoPostingButton", QT_TR_NOOP("Change…"));
    uitheme::setLook(own, "link");
    _form.addRow(page,
                 QT_TR_NOOP("Auto Posting"),
                 QT_TR_NOOP("It has its own archive, password and PAR2 options, which do not "
                            "follow these."),
                 own,
                 "AUTO_PACK, AUTO_OBFUSCATE");
    connect(own, &QPushButton::clicked, this, &PackingSettings::autoPostingRequested);
}

void PackingSettings::_buildArchives(QVBoxLayout *page)
{
    _form.addSection(page, QT_TR_NOOP("Archives"));
    _tool = new QComboBox(this);
    _tool->setObjectName(QStringLiteral("rarTool"));
    _tool->addItem(QStringLiteral("RAR"), QStringLiteral("rar"));
    _tool->addItem(QStringLiteral("7-Zip"), QStringLiteral("7zip"));
    _form.setWidth(_tool, kToolWidth);
    _toolFound = _form.note("archiverFoundLabel");
    _toolFound->setWordWrap(false);
    _form.addRow(page, QT_TR_NOOP("Tool"), nullptr, _form.group({ _toolFound, _tool }), "RAR_TOOL");
    connect(_tool, &QComboBox::currentIndexChanged, this, &PackingSettings::_pickArchiver);

    _volumeSize = _form.spinBox("rarSizeSB");
    _form.say(QT_TR_NOOP(" MiB"), [this](const QString &text) { _volumeSize->setSuffix(text); });
    _volumeCount = _form.note("volumeCountLabel");
    _volumeCount->setWordWrap(false);
    _form.addRow(page,
                 QT_TR_NOOP("Volume size"),
                 nullptr,
                 _form.group({ _volumeSize, _volumeCount }),
                 "RAR_SIZE, RAR_MAX");
    connect(_volumeSize, &QSpinBox::valueChanged, this, [this](int size) {
        _set(_ngPost->_rarSize, static_cast<uint>(size));
        _refreshVolumes();
    });
}

void PackingSettings::_buildFolder(QVBoxLayout *page)
{
    _form.addRow(page,
                 QT_TR_NOOP("Temporary folder"),
                 nullptr,
                 _form.folder("compressPath", &_folder, &_folderButton),
                 "TMP_DIR");
    _form.say(QT_TR_NOOP("Select a Folder"), [this](const QString &text) {
        _folderButton->setToolTip(text);
        _folderButton->setAccessibleName(text);
    });
    _folderError = _form.addError("compressPathError");
    connect(_folder, &QLineEdit::editingFinished, this, &PackingSettings::_takeFolder);
    connect(_folderButton, &QPushButton::clicked, this, &PackingSettings::_browseFolder);
}

void PackingSettings::_buildMemory(QVBoxLayout *page)
{
#ifdef __USE_TMP_RAM__
    QPushButton *pick = nullptr;
    _form.addRow(page,
                 QT_TR_NOOP("Temporary folder in memory"),
                 QT_TR_NOOP("A folder kept in memory (tmpfs), used before the other one by the "
                            "posts that fit in it. Empty: none."),
                 _form.folder("ramFolder", &_ram, &pick),
                 "TMP_RAM");
    _form.say(QT_TR_NOOP("Select a Folder"), [pick](const QString &text) {
        pick->setToolTip(text);
        pick->setAccessibleName(text);
    });
    connect(pick, &QPushButton::clicked, this, [this] {
        const auto shutdownHold = _ngPost->holdShutdown();
        const QString path = QFileDialog::getExistingDirectory(this,
                                                               tr("Select a Folder"),
                                                               _ram->text(),
                                                               QFileDialog::ShowDirsOnly);
        if (path.isEmpty())
            return;
        _ram->setText(path);
        _ram->setModified(true);
        _texts.commit();
    });
    _texts.add({ { _ram }, _form.addError("ramFolderError"), [this] {
        return QStringList(QDir::toNativeSeparators(_ngPost->_ramPath));
    }, [this](const QStringList &typed) {
        const QString typedPath = QDir::fromNativeSeparators(typed.first().trimmed());
        if (!typedPath.isEmpty() && !settingsform::isWritableFolder(typedPath))
            return tr("This folder does not exist, or nothing can be written in it.");
        const QString path = typedPath.isEmpty() ? QString()
                                                 : QFileInfo(typedPath).absoluteFilePath();
        if (path != _ngPost->_ramPath) {
            _ngPost->setRamFolder(path);
            _ngPost->_updateQueueRoom();
            emit changed();
        }
        return QString();
    } });
    _ramRatio = new QDoubleSpinBox(this);
    _ramRatio->setObjectName(QStringLiteral("ramRatioSB"));
    _ramRatio->setKeyboardTracking(false);
    _ramRatio->setPrefix(QStringLiteral("\u00d7 "));
    _ramRatio->setSingleStep(kRatioStep);
    _ramRatio->setRange(NgPost::sRamRatioMin, NgPost::sRamRatioMax);
    _form.setWidth(_ramRatio, settingsform::kNumberWidth);
    _form.addRow(page,
                 QT_TR_NOOP("Room a post takes there"),
                 QT_TR_NOOP("Compared with the size of its files: the archives and the PAR2 files "
                            "are counted."),
                 _ramRatio,
                 "TMP_RAM_RATIO");
    connect(_ramRatio, &QDoubleSpinBox::valueChanged, this, [this](double ratio) {
        _ngPost->_ramRatio = ratio;
        _ngPost->_updateQueueRoom();
        emit changed();
    });
#else
    Q_UNUSED(page)
#endif
}

void PackingSettings::_showMemory()
{
#ifdef __USE_TMP_RAM__
    _texts.refresh();
    const QSignalBlocker blocker(_ramRatio);
    _ramRatio->setValue(_ngPost->_ramRatio);
#endif
}

void PackingSettings::_buildAdvanced(QVBoxLayout *page)
{
    // The dice of every post draw with them too, whatever the level.
    _nameLength = _form.spinBox("nameLengthDefaultSB");
    _form.addRow(page,
                 QT_TR_NOOP("Length of the random names"),
                 nullptr,
                 _nameLength,
                 "LENGTH_NAME");
    _passLength = _form.spinBox("passLengthDefaultSB");
    _form.addRow(page,
                 QT_TR_NOOP("Length of the random passwords"),
                 nullptr,
                 _passLength,
                 "LENGTH_PASS");
    const auto takeLength = [this](uint &held, int length) {
        if (_set(held, static_cast<uint>(length)))
            emit newPostsChanged();
        _refresh();
    };
    connect(_nameLength, &QSpinBox::valueChanged, this, [this, takeLength](int length) {
        takeLength(_ngPost->_lengthNameDefault, length);
    });
    connect(_passLength, &QSpinBox::valueChanged, this, [this, takeLength](int length) {
        takeLength(_ngPost->_lengthPassDefault, length);
    });

    _limitVolumes = new QCheckBox(this);
    _limitVolumes->setObjectName(QStringLiteral("rarMaxCB"));
    _form.say(QT_TR_NOOP("At most"), [this](const QString &text) { _limitVolumes->setText(text); });
    _maxVolumes = _form.spinBox("rarMaxSB");
    _form.say(QT_TR_NOOP("Number of volumes"),
              [this](const QString &text) { _maxVolumes->setAccessibleName(text); });
    _volumeHelp = _form.note("volumeHelpLabel");
    _form.addNotedRow(page,
                      QT_TR_NOOP("Number of volumes"),
                      _volumeHelp,
                      _form.group({ _limitVolumes, _maxVolumes }),
                      "RAR_MAX");
    connect(_limitVolumes, &QCheckBox::toggled, this, [this](bool limited) {
        _set(_ngPost->_useRarMax, limited);
        _refreshVolumes();
    });
    connect(_maxVolumes, &QSpinBox::valueChanged, this, [this](int most) {
        _set(_ngPost->_rarMax, static_cast<uint>(most));
        _refreshVolumes();
    });

    _keepArchives = _form.addCheck(page,
                                   "keepRarDefaultCB",
                                   QT_TR_NOOP("Keep the archives on disk"),
                                   QT_TR_NOOP("They stay in the temporary folder once the post is "
                                              "done. Each post can still change it."),
                                   "KEEP_RAR");
    _noRootFolder = _form.addCheck(page,
                                   "rarNoRootFolderCB",
                                   QT_TR_NOOP("Archive a folder without its own name"),
                                   QT_TR_NOOP("With RAR, for a post made of one folder: its files "
                                              "are at the top of the archive."),
                                   "RAR_NO_ROOT_FOLDER");
    connect(_noRootFolder, &QCheckBox::toggled, this, [this](bool without) {
        _set(_ngPost->_rarNoRootFolder, without);
    });
    _keepNfoExtension = _form.addCheck(page,
                                       "keepNfoExtensionCB",
                                       QT_TR_NOOP("Keep the .nfo readable"),
                                       QT_TR_NOOP("The .nfo stays in the archive and is also "
                                                  "posted next to it, under the name of the "
                                                  "archive: anyone can read it."),
                                       "KEEP_NFO_EXTENSION");
    connect(_keepArchives, &QCheckBox::toggled, this, [this](bool keep) {
        // The default of the posts to come: _keepRar is what one of them decided.
        if (_set(_ngPost->_keepRarDefault, keep))
            emit newPostsChanged();
    });
    connect(_keepNfoExtension, &QCheckBox::toggled, this, [this](bool keep) {
        _set(_ngPost->_keepNfoExtension, keep);
    });

    if (!_ngPost->queueEngineEnabled()) { // else, on the page of the queue
        _prepareNext = _form.addCheck(page,
                                      "preparePackingCB",
                                      QT_TR_NOOP("Prepare the next post while one is being sent"),
                                      nullptr,
                                      "PREPARE_PACKING");
        connect(_prepareNext, &QCheckBox::toggled, this, [this](bool prepare) {
            _set(_ngPost->_preparePacking, prepare);
        });
    }
    _buildTools(page);
}

void PackingSettings::_buildTools(QVBoxLayout *page)
{
    _toolPath = new ExternalToolPathWidget(_ngPost->_rarTool,
                                           _ngPost->_rarPathMode,
                                           _ngPost->_rarPathConfig,
                                           QStringLiteral("rar"),
                                           this);
    _form.setWidth(_toolPath, kPathWidth);
    _form.addRow(page,
                 QT_TR_NOOP("Path of the archive tool"),
                 nullptr,
                 _toolPath,
                 "RAR_PATH, RAR_SOURCE");
    _form.say(QT_TR_NOOP("Path of the archive tool"),
              [this](const QString &text) { _toolPath->editor()->setAccessibleName(text); });
    _ownOptions = _form.addHelp(QT_TR_NOOP("It is also given the options written in ngPost.conf "
                                           "(RAR_EXTRA)."));
    connect(_toolPath,
            &ExternalToolPathWidget::selectionChanged,
            this,
            &PackingSettings::_pathChanged);
    connect(_toolPath->editor(),
            &QLineEdit::editingFinished,
            this,
            &PackingSettings::_takeArchiver);

    QPushButton *par2 = _form.button("par2SettingsButton", QT_TR_NOOP("PAR2 Settings…"));
    _form.addRow(page,
                 QT_TR_NOOP("PAR2 tool"),
                 QT_TR_NOOP("Its path, the blocks and the recovery volumes, the threads, the GPU."),
                 par2,
                 "PAR2_TOOL, PAR2_PATH, PAR2_SOURCE, PAR2_ARGS, PAR2_ARGS_CUSTOM, PAR2_BLOCK_SIZE");
    connect(par2, &QPushButton::clicked, this, &PackingSettings::par2SettingsRequested);
}

void PackingSettings::load()
{
    _archiverTouched = false;
    _folder->setText(_folderShown);
    _texts.load();
    _show();
}

void PackingSettings::_show()
{
    _loadProtection();
    if (!_archiverTouched)
        _loadArchiver();
    showValue(_volumeSize, 0, kMaxVolumeSize, shown(_ngPost->_rarSize));
    showChecked(_limitVolumes, _ngPost->_useRarMax);
    showValue(_maxVolumes, 1, INT_MAX, shown(_ngPost->_rarMax));
    if (_folder->text() == _folderShown)
        _showFolder();
    showChecked(_keepArchives, _ngPost->_keepRarDefault);
    showChecked(_keepNfoExtension, _ngPost->_keepNfoExtension);
    showChecked(_noRootFolder, _ngPost->_rarNoRootFolder);
    _showMemory();
    if (_prepareNext)
        showChecked(_prepareNext, _ngPost->_preparePacking);
    _refresh();
}

void PackingSettings::_loadProtection()
{
    showValue(_nameLength, kMinLength, kMaxLength, shown(_ngPost->_lengthNameDefault));
    showValue(_passLength, kMinLength, kMaxLength, shown(_ngPost->_lengthPassDefault));
    const QStringList packing = _packing();
    const auto packs = [&packing](NgPost::Opt option) {
        return packing.contains(keywordOf(option));
    };
    showChoice(_archive,
               !packs(NgPost::Opt::COMPRESS)      ? NoArchive
                   : packs(NgPost::Opt::GEN_NAME) ? RandomArchive
                                                  : NamedArchive);
    // The password of every post, whatever PACK asks for.
    const QString fixed = _ngPost->_rarPassFixed;
    showChoice(_password,
               !fixed.isEmpty()                   ? FixedPassword
                   : packs(NgPost::Opt::GEN_PASS) ? RandomPassword
                                                  : NoPassword);
    // Another choice made, the one that was there can be taken again.
    if (!fixed.isEmpty())
        _pass->setText(fixed);
    _pass->setModified(false);
    showValue(_par2, 0, 100, packs(NgPost::Opt::GEN_PAR2) ? shown(_ngPost->_par2PctDefault) : 0);
    showChecked(_hideSubjects, _ngPost->_obfuscateArticles);
    showChecked(_hideFileNames, _ngPost->_obfuscateFileName);
}

void PackingSettings::_loadArchiver()
{
    const QSignalBlocker toolBlocker(_tool);
    const QSignalBlocker pathBlocker(_toolPath);
    _chosenTool = _ngPost->_rarTool;
    _tool->setCurrentIndex(_tool->findData(_chosenTool));
    _toolPath->showTool(_chosenTool, _ngPost->_rarPathMode, _ngPost->_rarPathConfig);
    _archiverTouched = false;
}

void PackingSettings::commit()
{
    for (QSpinBox *box : { _par2, _nameLength, _passLength, _volumeSize, _maxVolumes })
        box->interpretText();
    _takeTypedPassword();
    _takeArchiver();
    _takeFolder();
    if (_ramRatio)
        _ramRatio->interpretText();
    _texts.commit();
}

bool PackingSettings::typing() const
{
    for (const QSpinBox *box : { _par2, _nameLength, _passLength, _volumeSize, _maxVolumes })
        if (settingsform::isTyped(box))
            return true;
    return _pass->isModified() || _folder->text() != _folderShown || _archiverTouched
        || _texts.typing()
        || (_ramRatio && _ramRatio->cleanText() != _ramRatio->textFromValue(_ramRatio->value()));
}

QStringList PackingSettings::_packing() const
{
    return _ngPost->_packAuto ? ordered(_ngPost->_packAutoKeywords) : QStringList();
}

PackingSettings::Level PackingSettings::level() const
{
    const QStringList packing = _packing();
    const auto packs = [&packing](NgPost::Opt option) {
        return packing.contains(keywordOf(option));
    };
    protection::Options options;
    options.archive = packs(NgPost::Opt::COMPRESS);
    options.randomName = packs(NgPost::Opt::GEN_NAME);
    options.password = packs(NgPost::Opt::GEN_PASS) || !_ngPost->_rarPassFixed.isEmpty();
    // At 0 %, no repair file is made: PAR2 asked for or not.
    options.repaired = packs(NgPost::Opt::GEN_PAR2)
        && (_ngPost->_par2PctDefault > 0 || !_ngPost->_par2ArgsCustom.isEmpty());
    options.hiddenSubjects = _ngPost->_obfuscateArticles;
    return protection::levelOf(options);
}

void PackingSettings::_takePacking(const QStringList &packing)
{
    if (packing == _packing())
        return;
    // Nothing asked for is the switch turned off: an empty PACK means nothing.
    // Its last options stay, for --pack and in the file's comment.
    _ngPost->setPackingDefaults(!packing.isEmpty(),
                                packing.isEmpty() ? _ngPost->_packAutoKeywords : packing);
    emit changed();
}

void PackingSettings::_pickLevel(Level level)
{
    if (level == Level::Custom)
        _archive->setFocus(); // the options below are how it is made
    else if (level != this->level()) {
        QStringList packing;
        if (level == Level::Repairable)
            packing << keywordOf(NgPost::Opt::GEN_PAR2);
        else if (level != Level::Direct)
            packing = NgPost::defaultPackKeywords();
        if (level != Level::Direct && _ngPost->_par2PctDefault == 0
            && _ngPost->_par2ArgsCustom.isEmpty())
            _setPar2Percentage(kUsualPar2);
        _ngPost->_keepAutoObfuscation();
        // Before the posts take it: a password they all have is kept.
        if (_set(_ngPost->_obfuscateArticles, level == Level::Secret))
            emit newPostsChanged();
        _takePacking(packing);
    }
    _show();
}

std::vector<settingsform::Advice> PackingSettings::advice()
{
    // What this computer can do of "Protected".
    const bool repairs = externaltool::executable(_ngPost->_par2Path);
    const Level advised = !repairs                    ? Level::Direct
        : externaltool::executable(_ngPost->_rarPath) ? Level::Protected
                                                      : Level::Repairable;
    std::vector<settingsform::Advice> advice;
    if (level() != advised) {
        // Said when it brings one: the posts had no password until now.
        const bool brings = advised == Level::Protected && _ngPost->_rarPassFixed.isEmpty()
            && !_packing().contains(keywordOf(NgPost::Opt::GEN_PASS));
        const QString name = _levels->button(advised)->text();
        advice.push_back({ _levels->accessibleName(),
                           brings ? tr("%1 (with a random password)").arg(name) : name,
                           [this, advised] { _pickLevel(advised); } });
    }
    if (_ngPost->_obfuscateFileName)
        advice.push_back(
            { _hideFileNames->text(), tr("No"), [this] { _hideFileNames->setChecked(false); } });
    const auto advise = [&advice](QSpinBox *box, uint held, int value) {
        if (held != static_cast<uint>(value))
            advice.push_back({ box->accessibleName(),
                               QString::number(value) + box->suffix(),
                               [box, value] { box->setValue(value); } });
    };
    if (repairs)
        advise(_par2, _ngPost->_par2PctDefault, kUsualPar2);
    advise(_nameLength, _ngPost->_lengthNameDefault, kAdvisedNameLength);
    advise(_passLength, _ngPost->_lengthPassDefault, kAdvisedPassLength);
    advise(_volumeSize, _ngPost->_rarSize, kAdvisedVolumeSize);
    if (!_ngPost->_useRarMax || _ngPost->_rarMax != NgPost::sDefaultRarMax)
        advice.push_back(
            { _maxVolumes->accessibleName(), QString::number(NgPost::sDefaultRarMax), [this] {
            _limitVolumes->setChecked(true);
            _maxVolumes->setValue(static_cast<int>(NgPost::sDefaultRarMax));
        } });
    if (_ngPost->_keepRarDefault)
        advice.push_back({ _keepArchives->accessibleName(), tr("No"), [this] {
            _keepArchives->setChecked(false);
        } });
    return advice;
}

void PackingSettings::_pickArchive(int choice)
{
    const QStringList before = _packing();
    QStringList packing = withKeyword(before, NgPost::Opt::COMPRESS, choice != NoArchive);
    packing = withKeyword(packing, NgPost::Opt::GEN_NAME, choice == RandomArchive);
    // A new archive is protected, unless the user then says it is not.
    const bool password = before.contains(keywordOf(NgPost::Opt::COMPRESS))
        ? before.contains(keywordOf(NgPost::Opt::GEN_PASS))
        : true;
    _takePacking(withKeyword(packing, NgPost::Opt::GEN_PASS, choice != NoArchive && password));
    _show();
}

void PackingSettings::_pickPassword(int choice)
{
    if (choice == FixedPassword) {
        _takeTypedPassword(); // the one that was there, if any
        _refresh();
        _pass->setFocus();
        return;
    }
    _takePassword({});
    _takePacking(withKeyword(_packing(), NgPost::Opt::GEN_PASS, choice == RandomPassword));
    _show();
}

void PackingSettings::_takeTypedPassword()
{
    if (_password->currentIndex() != FixedPassword)
        return;
    // As the file gives it back, without the spaces around it. An empty field
    // is no password: RAR_PASS has no other way to say so.
    const QString typed = _pass->text().trimmed();
    _pass->setModified(false);
    if (typed == _ngPost->_rarPassFixed)
        return;
    _takePassword(typed);
    _show();
}

void PackingSettings::_takePassword(const QString &password)
{
    if (password == _ngPost->_rarPassFixed)
        return;
    _ngPost->setDefaultArchivePassword(password);
    if (!password.isEmpty())
        _ngPost->_rarPass = password;
    emit newPostsChanged();
    emit changed();
}

void PackingSettings::_drawPassword()
{
    _pass->setText(_ngPost->randomPass(static_cast<uint>(_passLength->value())));
    _takeTypedPassword();
}

void PackingSettings::_takePar2(int percentage)
{
    // None is no PAR2 at all: the rate stays for the posts that ask for some.
    if (percentage > 0)
        _setPar2Percentage(percentage);
    _takePacking(withKeyword(_packing(), NgPost::Opt::GEN_PAR2, percentage > 0));
    _refresh();
}

void PackingSettings::_setPar2Percentage(int percentage)
{
    if (!_set(_ngPost->_par2PctDefault, static_cast<uint>(percentage)))
        return;
    _ngPost->_par2Pct = _ngPost->_par2PctDefault;
    emit _ngPost->par2DefaultsChanged();
}

void PackingSettings::_takeObfuscation()
{
    _ngPost->_keepAutoObfuscation();
    const bool subjects = _set(_ngPost->_obfuscateArticles, _hideSubjects->isChecked());
    const bool names = _set(_ngPost->_obfuscateFileName, _hideFileNames->isChecked());
    if (subjects || names)
        emit newPostsChanged();
    _refresh();
}

void PackingSettings::_pickArchiver()
{
    _chosenTool = _tool->currentData().toString();
    _toolPath->selectTool(_chosenTool);
}

void PackingSettings::_pathChanged()
{
    // A custom executable named after an archiver decides the engine: the
    // other archiver's switches would make every compression fail. A name
    // that says neither gives the engine back to the one chosen, so a prefix
    // met while typing ("/opt/7z" of "/opt/7z-tools/winrar-cli") leaves
    // nothing behind.
    const QString archiver = externaltool::archiverForFile(_toolPath->customPath());
    const int named = _tool->findData(archiver.isEmpty() ? _chosenTool : archiver);
    if (named >= 0 && named != _tool->currentIndex()) {
        const QSignalBlocker blocker(_tool);
        _tool->setCurrentIndex(named);
        _toolPath->setTool(_tool->currentData().toString());
    }
    _archiverTouched = true;
    if (_toolPath->editor()->hasFocus())
        emit edited(); // half a path is none: taken when it is finished
    else
        _takeArchiver();
}

void PackingSettings::_takeArchiver()
{
    if (!_archiverTouched)
        return;
    if (_toolPath->mode() == externaltool::PathMode::Custom
        && !externaltool::executable(_toolPath->customPath())) {
        emit edited(); // the row says why
        return;
    }
    _archiverTouched = false;
    const QString tool = _tool->currentData().toString();
    if (tool != _ngPost->_rarTool) {
        _extraArgs.insert(_ngPost->_rarTool, _ngPost->_rarArgs);
        _ngPost->_rarArgs = _extraArgs.value(tool);
    }
    _set(_ngPost->_rarTool, tool);
    _set(_ngPost->_rarPathMode, _toolPath->mode());
    _set(_ngPost->_rarPathConfig, _toolPath->customPath());
    _set(_ngPost->_rarPath, _toolPath->editor()->text());
    _refresh(); // the levels that need it
}

void PackingSettings::_takeFolder()
{
    const QString path = _folder->text().trimmed();
    if (_folder->text() == _folderShown || path == _ngPost->_tmpPath)
        return _showFolder();
    if (!settingsform::isWritableFolder(path)) {
        _folderError->setText(
            tr("This folder does not exist, or nothing can be written in it. The one used is "
               "still %1.")
                .arg(QDir::toNativeSeparators(_ngPost->_tmpPath)));
        _folderError->show();
        return;
    }
    _set(_ngPost->_tmpPath, path);
    _showFolder();
}

void PackingSettings::_showFolder()
{
    _folderShown = _ngPost->_tmpPath;
    _folder->setText(_folderShown);
    _folder->setCursorPosition(0); // a long path is read from its start
    _folderError->hide();
}

void PackingSettings::_browseFolder()
{
    const auto shutdownHold = _ngPost->holdShutdown();
    const QString path = QFileDialog::getExistingDirectory(this,
                                                           tr("Select a Folder"),
                                                           _folder->text(),
                                                           QFileDialog::ShowDirsOnly);
    if (path.isEmpty())
        return;
    _folder->setText(path);
    _takeFolder();
}

void PackingSettings::_refresh()
{
    _archive->setItemText(NoArchive, tr("No archive"));
    _archive->setItemText(NamedArchive, tr("The name of the posted files"));
    _archive->setItemText(RandomArchive,
                          tr("Random, %n character(s)", nullptr, _nameLength->value()));
    _password->setItemText(NoPassword, tr("No password"));
    _password->setItemText(RandomPassword,
                           tr("Random, %n character(s)", nullptr, _passLength->value()));
    _password->setItemText(FixedPassword, tr("Always the same"));
    const bool archive = _archive->currentIndex() != NoArchive;
    setDependentEnabled(_password,
                        archive || _password->currentIndex() == FixedPassword,
                        QString(),
                        tr("Needs an archive."));
    _form.setRowShown(_fixed, _password->currentIndex() == FixedPassword);
    _refreshLevels();
    _refreshVolumes();
}

void PackingSettings::_refreshLevels()
{
    const bool archiver = externaltool::executable(_ngPost->_rarPath);
    const bool par2 = externaltool::executable(_ngPost->_par2Path);
    const QString noPar2 = tr("No PAR2 tool was found on this computer (advanced options).");
    const QString noArchiver = tr("No archive tool was found on this computer (advanced options).");
    const auto said = [this](Level level) {
        return ProtectionPicker::said(level, _ngPost->_historyStorePasswords);
    };
    for (const Level level :
         { Level::Direct, Level::Repairable, Level::Protected, Level::Secret, Level::Custom }) {
        const bool packs = level == Level::Protected || level == Level::Secret;
        const bool repairs = packs || level == Level::Repairable;
        const QString missing = packs && !archiver ? noArchiver
            : repairs && !par2                     ? noPar2
                                                   : QString();
        _levels->setMissing(level, said(level), missing);
    }
    _levels->setLevel(level());
    QString note = said(level());
    if (!archiver)
        note += QLatin1Char('\n') + noArchiver;
    if (!par2)
        note += QLatin1Char('\n') + noPar2;
    _levelSaid->setText(note);
}

void PackingSettings::_refreshVolumes()
{
    const externaltool::Origin found = _toolPath->origin();
    _toolFound->setText(found == externaltool::Origin::Missing ? tr("Not found on this computer")
                            : found == externaltool::Origin::Bundled ? tr("Included with ngPost")
                            : found == externaltool::Origin::Custom  ? tr("At the path you gave")
                                                                    : tr("Found on this computer"));
    const bool limited = _limitVolumes->isChecked();
    _maxVolumes->setEnabled(limited);
    _ownOptions->setVisible(!_ngPost->_rarArgs.isEmpty());
    _volumeSize->setSpecialValueText(limited ? tr("Automatic") : tr("Not split"));
    _volumeCount->setText(limited ? tr("%n volume(s) at most", nullptr, _maxVolumes->value())
                                  : QString());
    _volumeCount->setVisible(limited);
    QString help;
    if (_volumeSize->value() == 0)
        help = limited ? tr("The volume size is calculated automatically from the source size and "
                            "the volume limit.")
                       : tr("The archive is not split into volumes.");
    else
        help = limited ? tr("If necessary, ngPost increases the volume size to meet this limit. "
                            "The volume limit then takes priority over the size entered.")
                       : tr("The requested volume size is kept; the last volume may be smaller.");
    help += QLatin1Char('\n')
        + tr("1 MiB = 1,048,576 bytes. The calculation uses the source size, with rounding.");
    _volumeHelp->setText(help);
    _volumeSize->setToolTip(help);
}

void PackingSettings::retranslate()
{
    _form.retranslate();
    _refresh();
    _texts.retranslate();
    if (!_folderError->isHidden())
        _takeFolder();
}
