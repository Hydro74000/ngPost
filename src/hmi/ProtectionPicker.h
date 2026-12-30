// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// How much a post is protected, in one choice of five. The level is never a
// setting of its own: it is what the options of the post amount to.
//
//========================================================================

#ifndef HMI_PROTECTIONPICKER_H
#define HMI_PROTECTIONPICKER_H

#include <QStringList>
#include <QWidget>

#include <array>

class QLabel;
class QPushButton;

namespace protection
{
//! In the order they are shown.
enum class Level {
    Direct,
    Repairable,
    Protected,
    Secret,
    Custom
};

//! What a post really does, whatever its boxes say.
struct Options
{
    bool archive = false;
    bool randomName = false;
    bool password = false;
    bool repaired = false; //!< some PAR2 files are made: not at 0 %
    bool hiddenSubjects = false;
};
Level levelOf(const Options &options);

enum class Password {
    None,
    Random,
    Usual, //!< the default password of the settings
    Chosen
};
//! What said() needs to tell those options by their names.
struct Details
{
    QString archiver;
    Password password = Password::None;
    int rate = -1; //!< of the repair files; below 0, not told
    bool hiddenNames = false;
};
//! What @p options amount to, a few words each; fewer when @p compact.
QStringList said(const Options &options, const Details &details, bool compact);
} // namespace protection

//! Those words, one a chip. What does not fit is cut: a row of words never
//! widens the window.
class ChipsRow : public QWidget
{
public:
    explicit ChipsRow(QWidget *parent = nullptr);
    void say(const QStringList &words);

private:
    QList<QLabel *> _chips;
};

class ProtectionPicker : public QWidget
{
    Q_OBJECT
public:
    //! Its buttons are named @p prefix + Direct, Repairable...
    explicit ProtectionPicker(const QString &prefix, QWidget *parent = nullptr);

    void setLevel(protection::Level level);
    protection::Level level() const { return _level; }
    //! Greyed when @p missing says what it lacks; else @p help is its tip.
    void setMissing(protection::Level level, const QString &help, const QString &missing);
    //! The level shown stays: the others are greyed, for @p why, until
    //! setMissing() says otherwise.
    void lockOthers(const QString &why);
    //! What @p level does; @p kept: the passwords go in the history too.
    static QString said(protection::Level level, bool kept);
    QPushButton *button(protection::Level level) const;

signals:
    //! Clicked: the level shown stays until setLevel().
    void picked(protection::Level level);

protected:
    void changeEvent(QEvent *event) override;

private:
    void _retranslate();

    std::array<QPushButton *, 5> _buttons{};
    protection::Level _level = protection::Level::Custom;
};

#endif // HMI_PROTECTIONPICKER_H
