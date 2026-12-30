// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// What the pages of the settings are made of: sections, rows (what it is and
// what it does on the left, its field on the right), and their texts, said
// again when the language changes.
//
//========================================================================

#ifndef SETTINGSFORM_H
#define SETTINGSFORM_H

#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>

#include <functional>
#include <initializer_list>
#include <utility>
#include <vector>

class QCheckBox;
class QComboBox;
class QHBoxLayout;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;
class QVBoxLayout;
class QWidget;

class SettingsForm
{
public:
    //! @p context is the class whose QT_TR_NOOP() texts are given here.
    SettingsForm(const char *context, QWidget *owner);

    //! The rows added next are on this page: what filter() counts them by.
    void startPage(int page) { _page = page; }
    void addSection(QVBoxLayout *layout, const char *name);
    //! @p label and its @p help on the left, @p control on the right. @p keys
    //! are its names in ngPost.conf, found and shown by the search.
    QWidget *addRow(QVBoxLayout *layout,
                    const char *label,
                    const char *help,
                    QWidget *control,
                    const char *keys = nullptr);
    //! The same, its help being \p said, a note() whose text changes.
    QWidget *addNotedRow(QVBoxLayout *layout,
                         const char *label,
                         QLabel *said,
                         QWidget *control,
                         const char *keys = nullptr);
    //! A setting as wide as the page: @p label is only said by the search, the
    //! section above it says it on the page.
    QWidget *addWide(QVBoxLayout *layout,
                     const char *label,
                     QWidget *control,
                     const char *keys = nullptr);
    //! Options few people need, folded under a link that names them. Returns
    //! where to add them.
    QVBoxLayout *addAdvanced(QVBoxLayout *layout, const char *name, const char *text);
    QCheckBox *addCheck(QVBoxLayout *layout,
                        const char *name,
                        const char *text,
                        const char *help,
                        const char *keys = nullptr);
    //! Under the last row, and part of it.
    QLabel *addHelp(const char *text);
    //! The same, its text set by the caller.
    QLabel *addNote(const char *name);
    QLabel *note(const char *name);
    //! Says why what was typed is not taken; hidden until it has to.
    QLabel *addError(const char *name);
    QPushButton *button(const char *name, const char *text, QPushButton *button = nullptr);
    //! @p box, or a plain one.
    QSpinBox *spinBox(const char *name, QSpinBox *box = nullptr);
    QComboBox *choices(const char *name, std::initializer_list<const char *> texts);
    //! A folder: its path, and a button to pick it (@p name + "Button").
    QWidget *folder(const char *name, QLineEdit **path, QPushButton **pick);

    //! A row that has nothing to say now is not shown, not found either.
    void setRowShown(QWidget *row, bool shown);
    //! Only the rows @p query is found in, whatever the page or the fold they
    //! are in, counted by page in @p found; every one of them without a query.
    void filter(const QString &query, QHash<int, int> &found);

    //! @p source in today's language, now and at each retranslate().
    void say(const char *source, std::function<void(const QString &)> set);
    void retranslate();
    //! Several controls side by side, as one; the first one that can be is focused.
    QWidget *group(std::initializer_list<QWidget *> controls);
    //! @p width of the design, at the zoom of the window.
    void setWidth(QWidget *widget, int width);
    void applyScale(qreal scale);

private:
    struct Text
    {
        const char *source = nullptr;
        std::function<void(const QString &)> set;
    };
    struct Row
    {
        int page = 0;
        QWidget *widget = nullptr;
        QVBoxLayout *texts = nullptr;
        QHBoxLayout *line = nullptr;
        QLabel *name = nullptr;
        QLabel *help = nullptr;
        QLabel *keys = nullptr;
        QCheckBox *box = nullptr; //!< it says its name itself, but in the results
        QString label;
        QString plainHelp;  //!< under the marks of a search
        QString markedHelp; //!< with them
        QString keyNames;
        bool named = true; //!< its name is shown on the page too
        bool shown = true;
    };
    struct Fold
    {
        QPushButton *link = nullptr;
        QWidget *options = nullptr;
    };

    Row &_addRow(QVBoxLayout *layout, const char *label, const char *keys);
    void _showPlain(Row &row);
    static bool _showFound(Row &row, const QString &query);
    void _placeBox(const Row &row, bool found) const;

    const char *_context;
    QWidget *_owner;
    int _page = 0;
    std::vector<Text> _texts;
    std::vector<std::pair<QWidget *, int>> _widths;
    std::vector<Row> _rows;
    std::vector<Fold> _folds;
    QList<QWidget *> _sections;
    bool _filtered = false;
};

namespace settingsform
{
//! The widths of the design, in its pixels.
constexpr int kListWidth = 290;
constexpr int kNumberWidth = 120;
constexpr int kFolderWidth = 240;
//! Never narrower than the value held: one the file gives out of this range is
//! shown as it is, and kept until the user changes it.
void showValue(QSpinBox *box, int least, int most, int value);
void showChecked(QCheckBox *box, bool checked);
//! What its text says is not its value yet.
bool isTyped(const QSpinBox *box);
//! @p text with every place @p query is found in it marked, as rich text; empty
//! if it is nowhere there. Neither the case nor the accents matter.
QString marked(const QString &text, const QString &query);
//! A setting that is not at the value advised for it.
struct Advice
{
    QString name;
    QString value; //!< the advised one, as it is shown
    std::function<void()> apply;
};
//! A folder where files can be written.
bool isWritableFolder(const QString &path);
//! What was typed, as one line of the configuration gives it back.
QString oneLine(const QString &typed);
//! @p others have nothing to say while @p address is empty.
void needs(const QLineEdit *address, const QList<QLineEdit *> &others);

//! Lines of text, taken once valid. What was typed and is not valid stays, with
//! the reason under it, until it is corrected or the settings are opened again.
class TextFields
{
public:
    using Values = QStringList;
    //! One setting, typed in one field or in several: @p held is what NgPost
    //! has, @p take gives it what was typed, or says why it does not.
    struct Field
    {
        QList<QLineEdit *> lines;
        QLabel *error = nullptr;
        std::function<Values()> held;
        std::function<QString(const Values &)> take;
    };

    //! @p edited is told when a line is typed in.
    explicit TextFields(std::function<void()> edited)
        : _edited(std::move(edited))
    {
    }
    void add(Field field);
    void load();    //!< every field, as NgPost holds it
    void refresh(); //!< but for those being typed in
    void commit();
    bool typing() const;
    //! The reasons said again, in today's language.
    void retranslate();

private:
    static void _show(const Field &field);
    static bool _typed(const Field &field);
    static void _take(const Field &field);

    std::function<void()> _edited;
    std::vector<Field> _fields;
};
} // namespace settingsform

#endif // SETTINGSFORM_H
