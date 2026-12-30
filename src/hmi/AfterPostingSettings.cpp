// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The "After posting" page of the settings (hmi/AfterPostingSettings.h).
//
//========================================================================

#include "hmi/AfterPostingSettings.h"
#include "NgPost.h"
#include "hmi/SettingsPage.h"
#include "hmi/UiTheme.h"
#include "postinfo/PostInfoTemplate.h"
#include "utils/NativeFileIdentity.h"
#include "utils/PathHelper.h"

#include <QCheckBox>
#include <QCoreApplication>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFocusEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QTextDocument>
#include <QUrl>
#include <QVBoxLayout>

#include <filesystem>
#include <system_error>

using settingsform::showChecked;
using settingsform::showValue;

namespace
{
constexpr int kWideField = settingsform::kFolderWidth + 80;
constexpr int kCommandsHeight = 96;
constexpr int kDaySec = 24 * 60 * 60;
constexpr int kMaxSeparator = 3;

QString native(const QString &path)
{
    return QDir::toNativeSeparators(path);
}

//! What a file of the user becomes when it is typed: a full path.
QString fullPath(const QString &typed)
{
    const QString path = QDir::fromNativeSeparators(typed.trimmed());
    return path.isEmpty() ? path : QDir::cleanPath(QFileInfo(path).absoluteFilePath());
}

//! Where @p path leads, links followed as the system does, even when nothing is
//! there yet.
QString placeOf(const QString &path)
{
    constexpr int kMaxLinks = 64; // more than any system follows
    std::error_code error;
    std::filesystem::path place = QFileInfo(path).filesystemAbsoluteFilePath();
    for (int link = 0; link < kMaxLinks; ++link) {
        const auto whole = std::filesystem::canonical(place, error);
        if (!error)
            return QFileInfo(whole).filePath();
        const auto target = std::filesystem::read_symlink(place, error);
        if (error)
            break;
        place = place.parent_path() / target;
    }
    const auto folder = std::filesystem::canonical(place.parent_path(), error);
    return QFileInfo(error ? place : folder / place.filename()).filePath();
}

bool isSameFile(const QString &one, const QString &other)
{
    if (one.isEmpty() || other.isEmpty())
        return false;
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    constexpr Qt::CaseSensitivity pathCase = Qt::CaseInsensitive;
#else
    constexpr Qt::CaseSensitivity pathCase = Qt::CaseSensitive;
#endif
    if (placeOf(one).compare(placeOf(other), pathCase) == 0)
        return true;
    // Another name of the same file.
    const auto a = PathIdentity::of(one).target;
    const auto b = PathIdentity::of(other).target;
    return a && b && a->sameFile(*b);
}

//! Nothing yet, or an SQLite database: never another file.
bool isDatabase(const QString &path)
{
    QFile file(path);
    if (!file.exists() || file.size() == 0)
        return true;
    return file.open(QIODevice::ReadOnly) && file.read(15) == "SQLite format 3";
}
} // namespace

AfterPostingSettings::AfterPostingSettings(NgPost *ngPost, QWidget *parent)
    : QWidget(parent)
    , _ngPost(ngPost)
    , _form("AfterPostingSettings", this)
    , _texts([this] { emit edited(); })
{
    _form.startPage(static_cast<int>(SettingsPage::Page::AfterPosting));
    auto *page = new QVBoxLayout(this);
    page->setContentsMargins(0, 0, 0, 0);
    page->setSpacing(11);
    _buildSheet(page);
    page = _form.addAdvanced(page,
                             "afterPostingAdvancedButton",
                             QT_TR_NOOP("Advanced options: commands, upload of the NZB, files of "
                                        "the history"));
    _buildCommands(page);
    _buildUpload(page);
    _buildFiles(page);
    load();
}

QWidget *AfterPostingSettings::_file(const char *name, QLineEdit **path, bool save)
{
    QPushButton *pick = nullptr;
    QWidget *file = _form.folder(name, path, &pick);
    _form.setWidth(*path, kWideField);
    _form.say(QT_TR_NOOP("Select a file"), [pick](const QString &text) {
        pick->setToolTip(text);
        pick->setAccessibleName(text);
    });
    connect(pick, &QPushButton::clicked, this, [this, line = *path, save] {
        const auto shutdownHold = _ngPost->holdShutdown();
        const QString title = tr("Select a file");
        // Taking an existing one is not writing over it.
        const QString picked = save
            ? QFileDialog::getSaveFileName(this,
                                           title,
                                           line->text(),
                                           QString(),
                                           nullptr,
                                           QFileDialog::DontConfirmOverwrite)
            : QFileDialog::getOpenFileName(this, title, line->text());
        if (picked.isEmpty())
            return;
        line->setText(native(picked));
        line->setModified(true);
        emit line->editingFinished();
    });
    return file;
}

void AfterPostingSettings::_buildSheet(QVBoxLayout *page)
{
    _form.addSection(page, QT_TR_NOOP("Record sheet"));
    _form.addRow(page,
                 QT_TR_NOOP("Model of the sheet"),
                 QT_TR_NOOP("A text file whose blanks ngPost fills in after each post. Empty: no "
                            "sheet. Each post can still pick another one."),
                 _file("postInfoTemplate", &_model, false),
                 "POST_INFO_TEMPLATE");
    _texts.add({ { _model }, _form.addError("postInfoTemplateError"), [this] {
        return QStringList(native(_ngPost->_postInfoTemplate));
    }, [this](const QStringList &typed) { return _takeModel(typed.first()); } });

    _sheet = new QLineEdit(this);
    _sheet->setObjectName(QStringLiteral("postInfoOutputEdit"));
    _form.setWidth(_sheet, kWideField);
    _form.addRow(page,
                 QT_TR_NOOP("Where the sheet goes"),
                 QT_TR_NOOP("The variables of the commands work here too: __nzbDir__, "
                            "__nzbName__..."),
                 _sheet,
                 "POST_INFO_OUTPUT");
    _texts.add({ { _sheet }, nullptr, [this] {
        return QStringList(_ngPost->_postInfoOutput);
    }, [this](const QStringList &typed) {
        const QString pattern = typed.first().trimmed();
        // Emptied: the usual place again.
        const QString place = pattern.isEmpty() ? QString(NgPost::sDefaultPostInfoOutput) : pattern;
        if (place != _ngPost->_postInfoOutput) {
            _ngPost->setPostInfoOutput(place);
            emit changed();
        }
        return QString();
    } });
    _onlySuccess = _form.addCheck(page,
                                  "postInfoOnlySuccessCB",
                                  QT_TR_NOOP("Only for a complete post"),
                                  QT_TR_NOOP("No sheet for a failed or a partial one."),
                                  "POST_INFO_ONLY_ON_SUCCESS");
    connect(_onlySuccess, &QCheckBox::toggled, this, [this](bool only) {
        _set(_ngPost->_postInfoOnlySuccess, only);
    });
}

void AfterPostingSettings::_buildCommands(QVBoxLayout *page)
{
    _form.addSection(page, QT_TR_NOOP("Commands run after each post"));
    _commands = new QPlainTextEdit(this);
    _commands->setObjectName(QStringLiteral("postCommandsEdit"));
    _commands->setLineWrapMode(QPlainTextEdit::NoWrap);
    _commands->setTabChangesFocus(true);
    _commands->setFixedHeight(kCommandsHeight);
    _commands->installEventFilter(this); // taken when it loses the focus
    _form.addWide(page, QT_TR_NOOP("Commands run after each post"), _commands, "NZB_POST_CMD");
    _form.addHelp(QT_TR_NOOP("One per line, run in that order with the rights of ngPost. A path "
                             "with spaces goes between quotes."));
    _addVariable = _form.button("addVariableButton", QT_TR_NOOP("Add a variable"));
    uitheme::setLook(_addVariable, "link");
    _variables = new QMenu(_addVariable);
    _variables->setToolTipsVisible(true);
    _addVariable->setMenu(_variables);
    page->addWidget(_addVariable, 0, Qt::AlignLeft);
    _fillVariables();
    connect(_commands, &QPlainTextEdit::textChanged, this, [this] {
        if (_typedCommands() != _commandsShown)
            emit edited();
    });

    _commandLimit = _form.spinBox("postCommandTimeoutSB");
    _form.say(QT_TR_NOOP(" s"), [this](const QString &text) { _commandLimit->setSuffix(text); });
    _form.say(QT_TR_NOOP("No limit"),
              [this](const QString &text) { _commandLimit->setSpecialValueText(text); });
    _form.addRow(page,
                 QT_TR_NOOP("Time limit of a command"),
                 QT_TR_NOOP("One still running then is stopped. ngPost waits for its commands "
                            "before it closes."),
                 _commandLimit,
                 "POST_CMD_TIMEOUT");
    connect(_commandLimit, &QSpinBox::valueChanged, this, [this](int seconds) {
        _set(_ngPost->_postCmdTimeoutSec, seconds);
    });
    _failIsError = _form.addCheck(page,
                                  "postCommandFailCB",
                                  QT_TR_NOOP("A command that fails is an error"),
                                  QT_TR_NOOP("For scripts: ngPost then ends with an error code. "
                                             "The log says it either way."),
                                  "POST_CMD_FAIL_IS_ERROR");
    connect(_failIsError, &QCheckBox::toggled, this, [this](bool error) {
        _set(_ngPost->_postCmdFailIsError, error);
    });
    _exposePassword = _form.addCheck(page,
                                     "exposePasswordCB",
                                     QT_TR_NOOP("Give the password to the commands"),
                                     QT_TR_NOOP("In the environment and the JSON of the commands "
                                                "run after a post. __rarPass__ in their arguments "
                                                "works either way."),
                                     "POST_CMD_EXPOSE_PASSWORD");
    connect(_exposePassword, &QCheckBox::toggled, this, [this](bool given) {
        _set(_ngPost->_postCmdExposePassword, given);
    });
}

void AfterPostingSettings::_buildUpload(QVBoxLayout *page)
{
    _form.addSection(page, QT_TR_NOOP("Upload of the NZB files"));
    const auto line = [this](const char *name, int width) {
        auto *edit = new QLineEdit(this);
        edit->setObjectName(QLatin1String(name));
        _form.setWidth(edit, width);
        return edit;
    };
    _upload = line("nzbUploadEdit", kWideField);
    _upload->setPlaceholderText(QStringLiteral("https://"));
    _form.addRow(page,
                 QT_TR_NOOP("Address"),
                 QT_TR_NOOP("Each NZB is sent there once its post is done: ftp, http or https. "
                            "Empty: nowhere."),
                 _upload,
                 "NZB_UPLOAD_URL");
    QLabel *error = _form.addError("nzbUploadError");
    _uploadUser = line("nzbUploadUserEdit", settingsform::kFolderWidth);
    _form.addRow(page, QT_TR_NOOP("User"), nullptr, _uploadUser, "NZB_UPLOAD_URL");
    _uploadPass = line("nzbUploadPassEdit", settingsform::kFolderWidth);
    _uploadPass->setEchoMode(QLineEdit::Password);
    _form.addRow(page, QT_TR_NOOP("Password"), nullptr, _uploadPass, "NZB_UPLOAD_URL");
    settingsform::needs(_upload, { _uploadUser, _uploadPass });
    _texts.add({ { _upload, _uploadUser, _uploadPass }, error, [this] {
        const QUrl url = _ngPost->_urlNzbUpload ? *_ngPost->_urlNzbUpload : QUrl();
        QUrl address = url;
        address.setUserInfo(QString());
        return QStringList{ address.toString(QUrl::FullyEncoded),
                            url.userName(QUrl::FullyDecoded),
                            url.password(QUrl::FullyDecoded) };
    }, [this](const QStringList &typed) { return _takeUpload(typed); } });

    _uploadLimit = _form.spinBox("nzbUploadTimeoutSB");
    _form.say(QT_TR_NOOP(" s"), [this](const QString &text) { _uploadLimit->setSuffix(text); });
    _form.say(QT_TR_NOOP("No limit"),
              [this](const QString &text) { _uploadLimit->setSpecialValueText(text); });
    _form.addRow(page,
                 QT_TR_NOOP("Time limit of an upload"),
                 nullptr,
                 _uploadLimit,
                 "NZB_UPLOAD_TIMEOUT");
    connect(_uploadLimit, &QSpinBox::valueChanged, this, [this](int seconds) {
        _set(_ngPost->_nzbUploadTimeoutSec, seconds);
    });
}

void AfterPostingSettings::_buildFiles(QVBoxLayout *page)
{
    _form.addSection(page, QT_TR_NOOP("Files"));
    _plainNames = _form.addCheck(page,
                                 "nzbRemoveAccentsCB",
                                 QT_TR_NOOP("NZB names without accents"),
                                 QT_TR_NOOP("Nor special characters, for the programs that do not "
                                            "read them."),
                                 "NZB_RM_ACCENTS");
    connect(_plainNames, &QCheckBox::toggled, this, [this](bool plain) {
        _set(_ngPost->_removeAccentsOnNzbFileName, plain);
    });
    _form.addRow(page,
                 QT_TR_NOOP("Database of the history"),
                 QT_TR_NOOP("From the next start on. The history and the queue stay in the current "
                            "file: move it yourself first, with ngPost closed, to keep them."),
                 _file("postDb", &_database, true),
                 "POST_DB");
    _texts.add({ { _database }, _form.addError("postDbError"), [this] {
        return QStringList(native(_ngPost->postDbAtNextStart()));
    }, [this](const QStringList &typed) { return _takeDatabase(typed.first()); } });
    _form.addRow(page,
                 QT_TR_NOOP("CSV list of the posts"),
                 QT_TR_NOOP("One line for each post, its archive password included. Empty: none."),
                 _file("postHistory", &_csv, true),
                 "POST_HISTORY");
    _texts.add({ { _csv }, _form.addError("postHistoryError"), [this] {
        return QStringList(native(_ngPost->_postHistoryFile));
    }, [this](const QStringList &typed) { return _takeCsv(typed.first()); } });
    _separator = new QLineEdit(this);
    _separator->setObjectName(QStringLiteral("fieldSeparatorEdit"));
    _separator->setMaxLength(kMaxSeparator);
    _form.setWidth(_separator, settingsform::kNumberWidth);
    _form.addRow(page,
                 QT_TR_NOOP("Separator of the CSV list"),
                 QT_TR_NOOP("For the lines to come: those already written stay as they are."),
                 _separator,
                 "FIELD_SEPARATOR");
    _texts.add({ { _separator }, nullptr, [this] {
        return QStringList(_ngPost->_historyFieldSeparator);
    }, [this](const QStringList &typed) {
        // A space is not read back from the file.
        if (const QString separator = typed.first().trimmed(); !separator.isEmpty())
            _set(_ngPost->_historyFieldSeparator, separator);
        return QString();
    } });
}

void AfterPostingSettings::_fillVariables()
{
    _variables->clear();
    for (const PostInfoTemplate::FieldDoc &field : PostInfoTemplate::fields()) {
        const QString name = QString::fromLatin1(field.placeholder);
        const QString said = QCoreApplication::translate("PostInfoTemplate", field.description);
        QAction *action = _variables->addAction(name + QStringLiteral("  \u2014  ") + said);
        connect(action, &QAction::triggered, this, [this, name, path = field.isPath] {
            _commands->insertPlainText(path ? QLatin1Char('"') + name + QLatin1Char('"') : name);
            _commands->setFocus();
        });
    }
}

void AfterPostingSettings::load()
{
    _texts.load();
    _showCommands();
    refresh();
}

void AfterPostingSettings::refresh()
{
    _texts.refresh();
    if (_typedCommands() == _commandsShown)
        _showCommands();
    showChecked(_onlySuccess, _ngPost->_postInfoOnlySuccess);
    showValue(_commandLimit, 0, kDaySec, _ngPost->_postCmdTimeoutSec);
    showChecked(_failIsError, _ngPost->_postCmdFailIsError);
    showChecked(_exposePassword, _ngPost->_postCmdExposePassword);
    showValue(_uploadLimit, 0, kDaySec, _ngPost->_nzbUploadTimeoutSec);
    showChecked(_plainNames, _ngPost->_removeAccentsOnNzbFileName);
}

void AfterPostingSettings::commit()
{
    for (QSpinBox *box : { _commandLimit, _uploadLimit })
        box->interpretText();
    _takeCommands();
    _texts.commit();
}

bool AfterPostingSettings::typing() const
{
    return _texts.typing() || _typedCommands() != _commandsShown
        || settingsform::isTyped(_commandLimit) || settingsform::isTyped(_uploadLimit);
}

QString AfterPostingSettings::_typedCommands() const
{
    // toPlainText() makes a plain space of an unbreakable one.
    return _commands->document()->toRawText().replace(QChar::ParagraphSeparator, QLatin1Char('\n'));
}

void AfterPostingSettings::_showCommands()
{
    _commandsShown = _ngPost->_nzbPostCmd.join(QLatin1Char('\n'));
    if (_typedCommands() != _commandsShown)
        _commands->setPlainText(_commandsShown);
}

void AfterPostingSettings::_takeCommands()
{
    // Not touched here: not a change, however the file writes it.
    QString typed = _typedCommands();
    if (typed == _commandsShown)
        return;
    typed.replace(QChar::LineSeparator, QLatin1Char('\n')); // Shift+Enter
    QStringList commands;
    const QStringList lines = typed.split(QLatin1Char('\n'));
    for (const QString &line : lines)
        if (const QString command = line.trimmed(); !command.isEmpty())
            commands << command;
    _set(_ngPost->_nzbPostCmd, commands);
    _showCommands();
}

QString AfterPostingSettings::_takeModel(const QString &typed)
{
    const QString path = QDir::fromNativeSeparators(typed.trimmed());
    if (path == _ngPost->_postInfoTemplate)
        return {};
    if (!path.isEmpty()) {
        const QString base = _ngPost->_loadedConfigDir.isEmpty() ? PathHelper::configDir()
                                                                 : _ngPost->_loadedConfigDir;
        const QFileInfo model(PostInfoTemplate::resolveTemplatePath(path, base));
        if (!model.isFile() || !model.isReadable())
            return tr("This file does not exist, or cannot be read.");
    }
    _ngPost->setPostInfoTemplate(path);
    emit changed();
    return {};
}

QString AfterPostingSettings::_takeUpload(const QStringList &typed)
{
    const QString address = typed.at(0).trimmed();
    QUrl url;
    if (!address.isEmpty()) {
        url = QUrl(address, QUrl::StrictMode);
        if (!url.isValid() || url.host().isEmpty()
            || !NgPost::nzbUploadSchemes().contains(url.scheme()))
            return tr("This address must start with ftp://, http:// or https://.");
        // Pasted with its user and password, it says them itself.
        if (url.userInfo().isEmpty()) {
            url.setUserName(typed.at(1), QUrl::DecodedMode);
            url.setPassword(typed.at(2), QUrl::DecodedMode);
        }
    }
    if (url != (_ngPost->_urlNzbUpload ? *_ngPost->_urlNzbUpload : QUrl())) {
        _ngPost->setNzbUpload(url);
        emit changed();
    }
    return {};
}

QString AfterPostingSettings::_takeDatabase(const QString &typed)
{
    const QString path = fullPath(typed);
    if (path == _ngPost->postDbAtNextStart())
        return {};
    const QFileInfo file(path);
    if (path.isEmpty() || file.isDir() || !settingsform::isWritableFolder(file.absolutePath())
        || (file.exists() && !file.isWritable()))
        return tr("A file cannot be written there.");
    if (!isDatabase(path) || isSameFile(path, _ngPost->_postHistoryFile))
        return tr("This file is not a history of ngPost.");
    _ngPost->setPostDbAtNextStart(path);
    emit changed();
    return {};
}

QString AfterPostingSettings::_takeCsv(const QString &typed)
{
    const QString path = fullPath(typed);
    if (path == _ngPost->_postHistoryFile)
        return {};
    if (!path.isEmpty() && (!NgPost::postHistoryProblem(path).isEmpty()))
        return tr("A file cannot be written there.");
    if (isSameFile(path, _ngPost->_postDbFile) || isSameFile(path, _ngPost->postDbAtNextStart()))
        return tr("This is the database of the history: pick another file.");
    _ngPost->setPostHistoryFile(path);
    emit changed();
    return {};
}

bool AfterPostingSettings::eventFilter(QObject *watched, QEvent *event)
{
    // Not for its own menus: the text is still being written.
    if (watched == _commands && event->type() == QEvent::FocusOut
        && static_cast<QFocusEvent *>(event)->reason() != Qt::PopupFocusReason)
        _takeCommands();
    return QWidget::eventFilter(watched, event);
}

void AfterPostingSettings::retranslate()
{
    _form.retranslate();
    _fillVariables();
    _texts.retranslate();
}
