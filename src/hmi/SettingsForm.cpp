// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "hmi/SettingsForm.h"
#include "hmi/QueueIcons.h"
#include "hmi/UiTheme.h"

#include <QCoreApplication>
#include <QAbstractButton>
#include <QCheckBox>
#include <QComboBox>
#include <QFileInfo>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QPushButton>
#include <QScopedValueRollback>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStyleOptionButton>
#include <QVBoxLayout>

#include <algorithm>
#include <utility>

namespace
{
constexpr int kFoldIcon = 12;

QLabel *smallLabel(QWidget *parent)
{
    auto *label = new QLabel(parent);
    label->setWordWrap(true);
    uitheme::setLook(label, "small");
    return label;
}

//! A link whose text is cut when the page is narrow, never what makes it wide.
class FoldLink : public QPushButton
{
public:
    explicit FoldLink(QWidget *parent)
        : QPushButton(parent)
    {
        setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    }
    QSize minimumSizeHint() const override
    {
        return { 4 * QPushButton::minimumSizeHint().height(),
                 QPushButton::minimumSizeHint().height() };
    }

protected:
    void initStyleOption(QStyleOptionButton *option) const override
    {
        QPushButton::initStyleOption(option);
        if (_measuring)
            return;
        const QScopedValueRollback<bool> measuring(_measuring, true); // it asks for the option too
        const int around = sizeHint().width() - fontMetrics().horizontalAdvance(text());
        option->text = fontMetrics().elidedText(text(), Qt::ElideRight, width() - around);
    }

private:
    mutable bool _measuring = false;
};
} // namespace

SettingsForm::SettingsForm(const char *context, QWidget *owner)
    : _context(context)
    , _owner(owner)
{
}

void SettingsForm::addSection(QVBoxLayout *layout, const char *name)
{
    auto *section = new QWidget(_owner);
    auto *inside = new QVBoxLayout(section);
    inside->setContentsMargins(0, 6, 0, 0);
    inside->setSpacing(layout->spacing());
    auto *label = new QLabel(section);
    uitheme::setLook(label, "h2");
    say(name, [label](const QString &text) { label->setText(text); });
    auto *line = new QFrame(section);
    uitheme::setLook(line, "line");
    inside->addWidget(label);
    inside->addWidget(line);
    layout->addWidget(section);
    _sections << section;
}

SettingsForm::Row &SettingsForm::_addRow(QVBoxLayout *layout, const char *label, const char *keys)
{
    Row row;
    row.page = _page;
    row.widget = new QWidget(_owner);
    auto *all = new QVBoxLayout(row.widget);
    all->setContentsMargins(0, 0, 0, 0);
    all->setSpacing(6);
    row.line = new QHBoxLayout;
    row.line->setSpacing(16);
    all->addLayout(row.line);
    row.texts = new QVBoxLayout;
    row.texts->setSpacing(1);
    row.line->addLayout(row.texts, 1);
    row.name = new QLabel(row.widget);
    row.name->setWordWrap(true);
    row.texts->addWidget(row.name);
    row.keyNames = QLatin1String(keys);
    row.keys = smallLabel(row.widget);
    uitheme::setMono(row.keys);
    row.keys->hide();
    row.texts->addWidget(row.keys);
    layout->addWidget(row.widget);
    _rows.push_back(row);
    const size_t at = _rows.size() - 1;
    say(label, [this, at](const QString &text) {
        _rows[at].label = text;
        if (!_filtered)
            _rows[at].name->setText(text);
    });
    return _rows.back();
}

QWidget *SettingsForm::addRow(QVBoxLayout *layout,
                              const char *label,
                              const char *help,
                              QWidget *control,
                              const char *keys)
{
    QLabel *said = nullptr;
    if (help) {
        said = smallLabel(_owner);
        say(help, [said](const QString &text) { said->setText(text); });
    }
    return addNotedRow(layout, label, said, control, keys);
}

QWidget *SettingsForm::addNotedRow(QVBoxLayout *layout,
                                   const char *label,
                                   QLabel *said,
                                   QWidget *control,
                                   const char *keys)
{
    Row &row = _addRow(layout, label, keys);
    row.name->setBuddy(control);
    say(label, [control](const QString &text) {
        control->setAccessibleName(text);
        // A box says what it is itself.
        QWidget *field = control->focusProxy();
        if (field && !qobject_cast<QAbstractButton *>(field))
            field->setAccessibleName(text);
    });
    if (said) {
        row.help = said;
        row.texts->insertWidget(1, said);
    }
    row.line->addWidget(control, 0, Qt::AlignVCenter);
    return row.widget;
}

QWidget *SettingsForm::addWide(QVBoxLayout *layout,
                               const char *label,
                               QWidget *control,
                               const char *keys)
{
    Row &row = _addRow(layout, label, keys);
    row.named = false;
    row.name->hide();
    say(label, [control](const QString &text) { control->setAccessibleName(text); });
    row.widget->layout()->addWidget(control);
    return row.widget;
}

QVBoxLayout *SettingsForm::addAdvanced(QVBoxLayout *layout, const char *name, const char *text)
{
    QPushButton *link = button(name, text, new FoldLink(_owner));
    say(text, [link](const QString &said) { link->setToolTip(said); });
    uitheme::setLook(link, "link");
    link->setCheckable(true);
    link->setIconSize(QSize(kFoldIcon, kFoldIcon));
    link->setProperty(uitheme::kIconSizeProperty, kFoldIcon);
    link->setIcon(queueicons::linkIcon(queueicons::Glyph::Chevron));
    layout->addWidget(link, 0, Qt::AlignLeft);
    auto *options = new QWidget(_owner);
    auto *inside = new QVBoxLayout(options);
    inside->setContentsMargins(0, 0, 0, 0);
    inside->setSpacing(layout->spacing());
    options->hide();
    layout->addWidget(options);
    _folds.push_back({ link, options });
    QObject::connect(link, &QPushButton::toggled, options, [link, options](bool open) {
        options->setVisible(open);
        link->setIcon(
            queueicons::linkIcon(open ? queueicons::Glyph::ChevronUp : queueicons::Glyph::Chevron));
    });
    return inside;
}

QCheckBox *SettingsForm::addCheck(QVBoxLayout *layout,
                                  const char *name,
                                  const char *text,
                                  const char *help,
                                  const char *keys)
{
    auto *box = new QCheckBox(_owner);
    box->setObjectName(QLatin1String(name));
    Row &row = _addRow(layout, text, keys);
    row.box = box;
    row.named = false;
    row.name->hide();
    row.texts->insertWidget(1, box, 0, Qt::AlignLeft);
    say(text, [this, box](const QString &said) {
        box->setAccessibleName(said);
        if (!_filtered)
            box->setText(said);
    });
    if (help) {
        QLabel *said = smallLabel(row.widget);
        row.help = said;
        row.texts->insertWidget(2, said);
        say(help, [said](const QString &now) { said->setText(now); });
    }
    return box;
}

QLabel *SettingsForm::addHelp(const char *text)
{
    QLabel *help = smallLabel(_owner);
    say(text, [help](const QString &said) { help->setText(said); });
    _rows.back().widget->layout()->addWidget(help);
    return help;
}

QLabel *SettingsForm::addNote(const char *name)
{
    QLabel *said = note(name);
    _rows.back().widget->layout()->addWidget(said);
    return said;
}

QLabel *SettingsForm::note(const char *name)
{
    QLabel *said = smallLabel(_owner);
    said->setObjectName(QLatin1String(name));
    return said;
}

QLabel *SettingsForm::addError(const char *name)
{
    auto *error = new QLabel(_owner);
    error->setObjectName(QLatin1String(name));
    error->setWordWrap(true);
    error->setTextFormat(Qt::PlainText);
    uitheme::setLook(error, "error");
    error->hide();
    _rows.back().widget->layout()->addWidget(error);
    return error;
}

void SettingsForm::setRowShown(QWidget *row, bool shown)
{
    for (Row &held : _rows)
        if (held.widget == row) {
            held.shown = shown;
            // Being searched, a row is shown by the next search only.
            row->setVisible(shown && (!_filtered || !row->isHidden()));
        }
}

void SettingsForm::filter(const QString &query, QHash<int, int> &found)
{
    const bool filtered = !query.isEmpty();
    if (!filtered && !_filtered)
        return;
    _filtered = filtered;
    for (QWidget *section : std::as_const(_sections))
        section->setHidden(filtered);
    QList<const QWidget *> kept;
    for (Row &row : _rows) {
        _showPlain(row);
        const bool matches = filtered && row.shown && _showFound(row, query);
        if (row.box)
            _placeBox(row, matches);
        row.widget->setVisible(row.shown && (matches || !filtered));
        if (matches) {
            ++found[row.page];
            kept << row.widget;
        }
    }
    for (const Fold &fold : _folds) {
        fold.link->setHidden(filtered);
        const bool holds = std::any_of(kept.cbegin(), kept.cend(), [&fold](const QWidget *row) {
            return fold.options->isAncestorOf(row);
        });
        fold.options->setVisible(filtered ? holds : fold.link->isChecked());
    }
}

void SettingsForm::_showPlain(Row &row)
{
    row.keys->hide();
    row.name->setTextFormat(Qt::AutoText);
    row.name->setText(row.label);
    row.name->setVisible(row.named);
    if (!row.help)
        return;
    // Unless it says something else since.
    if (!row.markedHelp.isEmpty() && row.help->text() == row.markedHelp)
        row.help->setText(row.plainHelp);
    row.markedHelp.clear();
    row.help->show();
}

bool SettingsForm::_showFound(Row &row, const QString &query)
{
    const QString name = settingsform::marked(row.label, query);
    const QString keys = settingsform::marked(row.keyNames, query);
    const QString help = row.help ? settingsform::marked(row.help->text(), query) : QString();
    // The boxes of a group say their own names.
    const auto boxes = row.widget->findChildren<QCheckBox *>();
    const bool boxed = std::any_of(boxes.cbegin(), boxes.cend(), [&query](const QCheckBox *box) {
        return !settingsform::marked(box->text(), query).isEmpty();
    });
    if (name.isEmpty() && keys.isEmpty() && help.isEmpty() && !boxed)
        return false;
    row.name->setTextFormat(name.isEmpty() ? Qt::PlainText : Qt::RichText);
    row.name->setText(name.isEmpty() ? row.label : name);
    row.name->show();
    row.keys->setTextFormat(keys.isEmpty() ? Qt::PlainText : Qt::RichText);
    row.keys->setText(keys.isEmpty() ? row.keyNames : keys);
    row.keys->setHidden(row.keyNames.isEmpty());
    if (row.help) {
        // Its name and its keys say enough, unless only its help has the words.
        const bool why = name.isEmpty() && keys.isEmpty() && !help.isEmpty();
        if (why) {
            row.plainHelp = row.help->text();
            row.markedHelp = help;
            row.help->setText(help);
        }
        row.help->setVisible(why);
    }
    return true;
}

void SettingsForm::_placeBox(const Row &row, bool found) const
{
    // On its page, a box and its text; in the results, where every control is.
    const bool beside = row.line->indexOf(row.box) >= 0;
    if (found && !beside) {
        row.texts->removeWidget(row.box);
        row.line->addWidget(row.box, 0, Qt::AlignVCenter);
    } else if (!found && beside) {
        row.line->removeWidget(row.box);
        row.texts->insertWidget(1, row.box, 0, Qt::AlignLeft);
    }
    row.box->setText(found ? QString() : row.label);
}

QPushButton *SettingsForm::button(const char *name, const char *text, QPushButton *button)
{
    if (!button)
        button = new QPushButton(_owner);
    button->setObjectName(QLatin1String(name));
    say(text, [button](const QString &said) { button->setText(said); });
    return button;
}

QSpinBox *SettingsForm::spinBox(const char *name, QSpinBox *box)
{
    if (!box)
        box = new QSpinBox(_owner);
    box->setObjectName(QLatin1String(name));
    box->setKeyboardTracking(false); // "1" is not a value while typing 15
    setWidth(box, settingsform::kNumberWidth);
    return box;
}

QComboBox *SettingsForm::choices(const char *name, std::initializer_list<const char *> texts)
{
    auto *box = new QComboBox(_owner);
    box->setObjectName(QLatin1String(name));
    setWidth(box, settingsform::kListWidth);
    for (const char *text : texts) {
        const int at = box->count();
        box->addItem(QString());
        say(text, [box, at](const QString &said) { box->setItemText(at, said); });
    }
    return box;
}

QWidget *SettingsForm::folder(const char *name, QLineEdit **path, QPushButton **pick)
{
    *path = new QLineEdit(_owner);
    (*path)->setObjectName(QLatin1String(name) + QStringLiteral("Edit"));
    setWidth(*path, settingsform::kFolderWidth);
    *pick = new QPushButton(QStringLiteral("\u2026"), _owner);
    (*pick)->setObjectName(QLatin1String(name) + QStringLiteral("Button"));
    QWidget *folder = group({ *path, *pick });
    folder->setFocusProxy(*path);
    return folder;
}

QWidget *SettingsForm::group(std::initializer_list<QWidget *> controls)
{
    auto *group = new QWidget(_owner);
    auto *line = new QHBoxLayout(group);
    line->setContentsMargins(0, 0, 0, 0);
    line->setSpacing(8);
    for (QWidget *control : controls) {
        line->addWidget(control);
        if (!group->focusProxy() && control->focusPolicy() != Qt::NoFocus)
            group->setFocusProxy(control);
    }
    return group;
}

void SettingsForm::setWidth(QWidget *widget, int width)
{
    widget->setFixedWidth(width);
    _widths.emplace_back(widget, width);
}

void SettingsForm::applyScale(qreal scale)
{
    for (const auto &[widget, width] : _widths)
        widget->setFixedWidth(qRound(width * scale));
}

void SettingsForm::say(const char *source, std::function<void(const QString &)> set)
{
    set(QCoreApplication::translate(_context, source));
    _texts.push_back({ source, std::move(set) });
}

void SettingsForm::retranslate()
{
    for (const Text &text : _texts)
        text.set(QCoreApplication::translate(_context, text.source));
}

namespace settingsform
{
void showValue(QSpinBox *box, int least, int most, int value)
{
    const QSignalBlocker blocker(box);
    box->setRange(std::min(least, value), std::max(most, value));
    box->setValue(value);
}

void showChecked(QCheckBox *box, bool checked)
{
    const QSignalBlocker blocker(box);
    box->setChecked(checked);
}

bool isTyped(const QSpinBox *box)
{
    return box->locale().toInt(box->cleanText()) != box->value();
}

QString marked(const QString &text, const QString &query)
{
    // Folded letter by letter, each remembering where it comes from: an accent
    // or a ligature makes the folded text longer or shorter than the text.
    const auto folded = [](const QString &from, QList<qsizetype> *places) {
        QString plain;
        for (qsizetype at = 0; at < from.size(); ++at)
            for (const QChar letter :
                 QString(from.at(at)).normalized(QString::NormalizationForm_KD))
                if (!letter.isMark()) {
                    plain += letter.toLower();
                    if (places)
                        *places << at;
                }
        return plain;
    };
    QList<qsizetype> places;
    const QString where = folded(text, &places);
    const QString what = folded(query.simplified(), nullptr);
    if (what.isEmpty())
        return {};
    const uitheme::Colors &colors = uitheme::colors();
    const QString mark = QStringLiteral("<span style=\"background-color:%1;color:%2;\">%3</span>");
    const QString ink = colors.text.name();
    QString rich;
    qsizetype shown = 0;
    for (qsizetype at = where.indexOf(what); at >= 0; at = where.indexOf(what, at + what.size())) {
        const qsizetype first = places.at(at);
        const qsizetype last = places.at(at + what.size() - 1) + 1;
        if (first < shown)
            continue;
        rich += text.mid(shown, first - shown).toHtmlEscaped();
        rich += mark.arg(colors.match.name(), ink, text.mid(first, last - first).toHtmlEscaped());
        shown = last;
    }
    return shown == 0 ? QString() : rich + text.mid(shown).toHtmlEscaped();
}

bool isWritableFolder(const QString &path)
{
    if (oneLine(path) != path) // read back as another one
        return false;
    const QFileInfo folder(path);
#ifndef Q_OS_WIN
    if (!folder.isExecutable()) // written in only when it can be entered too
        return false;
#endif
    return folder.isDir() && folder.isWritable();
}

QString oneLine(const QString &typed)
{
    QString line = typed;
    line.removeIf([](QChar c) { return c.category() == QChar::Other_Control; });
    return line.trimmed();
}

void needs(const QLineEdit *address, const QList<QLineEdit *> &others)
{
    const auto refresh = [others](const QString &text) {
        for (QLineEdit *other : others)
            other->setEnabled(!text.trimmed().isEmpty());
    };
    QObject::connect(address, &QLineEdit::textChanged, others.first(), refresh);
    refresh(address->text());
}

void TextFields::add(Field field)
{
    // Each line has its copy: the fields are added one after the other.
    for (QLineEdit *line : std::as_const(field.lines)) {
        QObject::connect(line, &QLineEdit::textEdited, line, [this] { _edited(); });
        QObject::connect(line, &QLineEdit::editingFinished, line, [field] { _take(field); });
    }
    _fields.push_back(std::move(field));
}

void TextFields::_show(const Field &field)
{
    const Values held = field.held();
    for (qsizetype at = 0; at < field.lines.size(); ++at) {
        field.lines.at(at)->setText(held.value(at));
        field.lines.at(at)->setCursorPosition(0); // a long path is read from its start
    }
    if (field.error)
        field.error->hide();
}

bool TextFields::_typed(const Field &field)
{
    return std::any_of(field.lines.cbegin(), field.lines.cend(), [](const QLineEdit *line) {
        return line->isModified();
    });
}

void TextFields::_take(const Field &field)
{
    if (!_typed(field))
        return;
    Values typed;
    for (const QLineEdit *line : field.lines)
        typed << line->text();
    const QString problem = field.take(typed);
    if (problem.isEmpty()) {
        _show(field);
        return;
    }
    if (field.error) {
        field.error->setText(problem);
        field.error->show();
    }
}

void TextFields::load()
{
    for (const Field &field : _fields)
        _show(field);
}

void TextFields::refresh()
{
    for (const Field &field : _fields)
        if (!_typed(field))
            _show(field);
}

void TextFields::commit()
{
    for (const Field &field : _fields)
        _take(field);
}

bool TextFields::typing() const
{
    return std::any_of(_fields.cbegin(), _fields.cend(), _typed);
}

void TextFields::retranslate()
{
    for (const Field &field : _fields)
        if (field.error && !field.error->isHidden())
            _take(field);
}
} // namespace settingsform
