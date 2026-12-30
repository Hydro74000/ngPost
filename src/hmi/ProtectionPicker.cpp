// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "hmi/ProtectionPicker.h"

#include "hmi/DependentControl.h"
#include "hmi/UiTheme.h"

#include <QCoreApplication>
#include <QEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>

using protection::Level;

namespace
{
struct Segment
{
    const char *suffix;
    const char *text;
    const char *look;
};
constexpr std::array kSegments = {
    Segment{ "Direct", QT_TRANSLATE_NOOP("ProtectionPicker", "Direct"), "segmentfirst" },
    Segment{ "Repairable", QT_TRANSLATE_NOOP("ProtectionPicker", "Repairable"), "segment" },
    Segment{ "Protected", QT_TRANSLATE_NOOP("ProtectionPicker", "Protected"), "segment" },
    Segment{ "Secret", QT_TRANSLATE_NOOP("ProtectionPicker", "Secret"), "segment" },
    Segment{ "Custom", QT_TRANSLATE_NOOP("ProtectionPicker", "Custom"), "segmentlast" },
};
} // namespace

Level protection::levelOf(const Options &options)
{
    if (!options.archive)
        return options.hiddenSubjects ? Level::Custom
            : options.repaired        ? Level::Repairable
                                      : Level::Direct;
    if (!options.randomName || !options.password || !options.repaired)
        return Level::Custom;
    return options.hiddenSubjects ? Level::Secret : Level::Protected;
}

QStringList protection::said(const Options &options, const Details &details, bool compact)
{
    // Not tr(): lupdate would not see the words inside it.
    const auto word = [](const char *text) {
        return QCoreApplication::translate("ProtectionPicker", text);
    };
    QStringList words;
    if (!options.archive) {
        words << word(QT_TRANSLATE_NOOP("ProtectionPicker", "Files as they are"));
    } else {
        const QString named = options.randomName
            ? word(QT_TRANSLATE_NOOP("ProtectionPicker", "%1, random name"))
            : word(QT_TRANSLATE_NOOP("ProtectionPicker", "%1, chosen name"));
        words << named.arg(
            compact
                ? details.archiver
                : word(QT_TRANSLATE_NOOP("ProtectionPicker", "%1 archive")).arg(details.archiver));
        const bool kept = details.password != Password::None;
        words << (!kept         ? word(QT_TRANSLATE_NOOP("ProtectionPicker", "No password"))
                      : compact ? word(QT_TRANSLATE_NOOP("ProtectionPicker", "Password"))
                      : details.password == Password::Random
                      ? word(QT_TRANSLATE_NOOP("ProtectionPicker", "Random password"))
                      : details.password == Password::Usual
                      ? word(QT_TRANSLATE_NOOP("ProtectionPicker", "Usual password"))
                      : word(QT_TRANSLATE_NOOP("ProtectionPicker", "Chosen password")));
    }
    if (!options.repaired)
        words << word(QT_TRANSLATE_NOOP("ProtectionPicker", "No repair files"));
    else if (details.rate < 0)
        words << QStringLiteral("PAR2");
    else
        words << word(QT_TRANSLATE_NOOP("ProtectionPicker", "PAR2 %1 %")).arg(details.rate);
    words << (options.hiddenSubjects
                  ? word(QT_TRANSLATE_NOOP("ProtectionPicker", "Hidden subjects"))
                  : word(QT_TRANSLATE_NOOP("ProtectionPicker", "Readable subjects")));
    if (options.archive && details.hiddenNames)
        words << word(QT_TRANSLATE_NOOP("ProtectionPicker", "Hidden names"));
    return words;
}

ChipsRow::ChipsRow(QWidget *parent)
    : QWidget(parent)
{
    setObjectName(QStringLiteral("chipsRow"));
    setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    auto *row = new QHBoxLayout(this);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(6);
    row->addStretch(1);
}

void ChipsRow::say(const QStringList &words)
{
    auto *row = static_cast<QHBoxLayout *>(layout());
    while (_chips.size() < words.size()) {
        auto *chip = new QLabel(this);
        uitheme::setLook(chip, "chip");
        row->insertWidget(static_cast<int>(_chips.size()), chip);
        _chips << chip;
    }
    for (qsizetype i = 0; i < _chips.size(); ++i) {
        _chips[i]->setVisible(i < words.size());
        _chips[i]->setText(words.value(i));
    }
}

ProtectionPicker::ProtectionPicker(const QString &prefix, QWidget *parent)
    : QWidget(parent)
{
    auto *line = new QHBoxLayout(this);
    line->setContentsMargins(0, 0, 0, 0);
    line->setSpacing(0);
    for (size_t at = 0; at < kSegments.size(); ++at) {
        auto *button = new QPushButton(this);
        button->setObjectName(prefix + QLatin1String(kSegments[at].suffix));
        button->setCheckable(true);
        uitheme::setLook(button, kSegments[at].look);
        line->addWidget(button);
        _buttons[at] = button;
        connect(button, &QPushButton::clicked, this, [this, at] {
            setLevel(_level); // what it amounts to says it, not the click
            emit picked(static_cast<Level>(at));
        });
    }
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    _retranslate();
    setLevel(_level);
}

void ProtectionPicker::setLevel(Level level)
{
    _level = level;
    for (size_t at = 0; at < _buttons.size(); ++at)
        _buttons[at]->setChecked(static_cast<Level>(at) == level);
}

void ProtectionPicker::setMissing(Level level, const QString &help, const QString &missing)
{
    setDependentEnabled(button(level), missing.isEmpty(), help, missing);
}

void ProtectionPicker::lockOthers(const QString &why)
{
    for (size_t at = 0; at < _buttons.size(); ++at)
        if (static_cast<Level>(at) != _level)
            setDependentEnabled(_buttons[at], false, QString(), why);
}

QPushButton *ProtectionPicker::button(Level level) const
{
    return _buttons[static_cast<size_t>(level)];
}

QString ProtectionPicker::said(Level level, bool kept)
{
    switch (level) {
    case Level::Direct: return tr("The files are posted as they are: no archive, no repair files.");
    case Level::Repairable: return tr("The files are posted as they are, with PAR2 repair files.");
    case Level::Protected:
        return kept ? tr("An archive with a random name, protected by a password, with PAR2 repair "
                         "files. The password is written in the NZB file and in the history.")
                    : tr("An archive with a random name, protected by a password, with PAR2 repair "
                         "files. The password is written in the NZB file.");
    case Level::Secret:
        return tr("Like \"Protected\", with random subjects and a random poster. Keep the NZB "
                  "file: it holds the password, and nothing else finds the post.");
    case Level::Custom: break;
    }
    return tr("Your own choice of the options.");
}

void ProtectionPicker::_retranslate()
{
    for (size_t at = 0; at < _buttons.size(); ++at)
        _buttons[at]->setText(tr(kSegments[at].text));
}

void ProtectionPicker::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::LanguageChange)
        _retranslate();
}
