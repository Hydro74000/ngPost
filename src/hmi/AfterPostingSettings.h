// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// What the "After posting" page of the settings (hmi/SettingsPage.h) says
// besides the NZB files: the record sheet, the commands, the upload of the NZB
// and the files of the history.
//
//========================================================================

#ifndef AFTERPOSTINGSETTINGS_H
#define AFTERPOSTINGSETTINGS_H

#include "hmi/SettingsForm.h"

#include <QWidget>

class NgPost;
class QMenu;
class QPlainTextEdit;

class AfterPostingSettings : public QWidget
{
    Q_OBJECT
public:
    explicit AfterPostingSettings(NgPost *ngPost, QWidget *parent = nullptr);

    SettingsForm &form() { return _form; }
    //! Every field, as NgPost holds it: what was typed and not valid goes.
    void load();
    //! Again, but for what is being typed: another setting changed.
    void refresh();
    //! Takes what is shown and valid now, a field still being typed included.
    void commit();
    //! Something typed is still to be taken.
    bool typing() const;
    void retranslate();

signals:
    //! A validated setting is not what it was: to be saved.
    void changed();
    //! A field is being typed in.
    void edited();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void _buildSheet(QVBoxLayout *page);
    void _buildCommands(QVBoxLayout *page);
    void _buildUpload(QVBoxLayout *page);
    void _buildFiles(QVBoxLayout *page);
    //! A file and the button that picks it, @p save for one that may not exist.
    QWidget *_file(const char *name, QLineEdit **path, bool save);
    void _fillVariables();
    void _takeCommands();
    QString _typedCommands() const;
    void _showCommands();
    QString _takeModel(const QString &typed);
    QString _takeUpload(const QStringList &typed);
    QString _takeDatabase(const QString &typed);
    QString _takeCsv(const QString &typed);

    template <typename T>
    void _set(T &held, const T &value)
    {
        if (held == value)
            return;
        held = value;
        emit changed();
    }

    NgPost *_ngPost;
    SettingsForm _form;
    settingsform::TextFields _texts;

    QLineEdit *_model = nullptr;
    QLineEdit *_sheet = nullptr;
    QCheckBox *_onlySuccess = nullptr;

    QPlainTextEdit *_commands = nullptr;
    QString _commandsShown; //!< as last shown: told from what the user typed
    QPushButton *_addVariable = nullptr;
    QMenu *_variables = nullptr;
    QSpinBox *_commandLimit = nullptr;
    QCheckBox *_failIsError = nullptr;
    QCheckBox *_exposePassword = nullptr;

    QLineEdit *_upload = nullptr;
    QLineEdit *_uploadUser = nullptr;
    QLineEdit *_uploadPass = nullptr;
    QSpinBox *_uploadLimit = nullptr;

    QCheckBox *_plainNames = nullptr;
    QLineEdit *_database = nullptr;
    QLineEdit *_csv = nullptr;
    QLineEdit *_separator = nullptr;
};

#endif // AFTERPOSTINGSETTINGS_H
