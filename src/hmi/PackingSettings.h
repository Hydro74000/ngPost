// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The Preparation page of the settings: the protection the new posts start
// with (a level, and the options it stands for), the archiver, the volumes and
// the temporary folder. The level is never kept: it is read from the options.
//
// Each field gives NgPost its value once it is validated, and only when the
// user changed it: the file may have been edited meanwhile, and NgPost took it
// from there (_adoptConfigValue).
//
//========================================================================

#ifndef PACKINGSETTINGS_H
#define PACKINGSETTINGS_H

#include "hmi/ProtectionPicker.h"
#include "hmi/SettingsForm.h"

#include <QHash>
#include <QStringList>
#include <QWidget>

#include <vector>

class ExternalToolPathWidget;
class NgPost;
class QComboBox;
class QDoubleSpinBox;

class PackingSettings : public QWidget
{
    Q_OBJECT
public:
    using Level = protection::Level;

    explicit PackingSettings(NgPost *ngPost, QWidget *parent = nullptr);

    //! Every field, as NgPost holds it: what was typed and not valid goes.
    void load(); //!< all of it, what is typed and not taken yet left out
    //! Again, but for what is being typed: another setting changed.
    void refresh() { _show(); }
    //! Takes what is shown and valid now, a field still being typed included.
    void commit();
    //! Something typed is still to be taken.
    bool typing() const;
    void retranslate();
    SettingsForm &form() { return _form; }
    std::vector<settingsform::Advice> advice();
    //! What the options amount to.
    Level level() const;
    //! The options of @p level, as its button gives them.
    void pickLevel(Level level) { _pickLevel(level); }

signals:
    //! A validated setting is not what it was: to be saved.
    void changed();
    //! A field is being typed in.
    void edited();
    //! The new posts start with something else.
    void newPostsChanged();
    void autoPostingRequested();
    void par2SettingsRequested();

private:
    enum Archive {
        NoArchive,
        NamedArchive,
        RandomArchive
    };
    enum Password {
        NoPassword,
        RandomPassword,
        FixedPassword
    };

    void _buildLevels(QVBoxLayout *page);
    void _buildProtection(QVBoxLayout *page);
    void _buildArchives(QVBoxLayout *page);
    void _buildFolder(QVBoxLayout *page);
    void _buildAdvanced(QVBoxLayout *page);
    void _buildTools(QVBoxLayout *page);
    void _buildMemory(QVBoxLayout *page);
    void _showMemory();
    void _loadProtection();
    void _loadArchiver();
    void _show();
    void _refresh();
    void _refreshLevels();
    void _refreshVolumes();

    template <typename T>
    bool _set(T &held, const T &value)
    {
        if (held == value)
            return false;
        held = value;
        emit changed();
        return true;
    }
    //! What PACK asks for, nothing when it is off.
    QStringList _packing() const;
    void _takePacking(const QStringList &packing);
    void _pickLevel(Level level);
    void _pickArchive(int choice);
    void _pickPassword(int choice);
    void _takePassword(const QString &password);
    void _takeTypedPassword();
    void _drawPassword();
    void _takePar2(int percentage);
    void _setPar2Percentage(int percentage);
    void _takeObfuscation();
    void _pickArchiver();
    void _pathChanged();
    void _takeArchiver();
    void _takeFolder();
    void _showFolder();
    void _browseFolder();

    NgPost *_ngPost;
    SettingsForm _form;
    settingsform::TextFields _texts;

    ProtectionPicker *_levels = nullptr;
    QLabel *_levelSaid = nullptr;
    QComboBox *_archive = nullptr;
    QComboBox *_password = nullptr;
    QWidget *_fixed = nullptr; //!< the row of the password of every archive
    QLineEdit *_pass = nullptr;
    QPushButton *_drawPass = nullptr;
    QSpinBox *_par2 = nullptr;
    QCheckBox *_hideSubjects = nullptr;
    QCheckBox *_hideFileNames = nullptr;
    QSpinBox *_nameLength = nullptr;
    QSpinBox *_passLength = nullptr;

    QComboBox *_tool = nullptr;
    QLabel *_toolFound = nullptr;
    ExternalToolPathWidget *_toolPath = nullptr;
    QString _chosenTool; //!< as picked, whatever the custom path names
    bool _archiverTouched = false;
    //! RAR_EXTRA is written for one archiver: the other one's never gets it,
    //! and it is back with its own.
    QHash<QString, QString> _extraArgs;
    QSpinBox *_volumeSize = nullptr;
    QLabel *_volumeCount = nullptr;
    QCheckBox *_limitVolumes = nullptr;
    QSpinBox *_maxVolumes = nullptr;
    QLabel *_volumeHelp = nullptr;
    QCheckBox *_keepArchives = nullptr;
    QCheckBox *_keepNfoExtension = nullptr;
    QCheckBox *_noRootFolder = nullptr;
    QLineEdit *_ram = nullptr;
    QDoubleSpinBox *_ramRatio = nullptr;
    QLabel *_ownOptions = nullptr;     //!< RAR_EXTRA, said only when it is set
    QCheckBox *_prepareNext = nullptr; //!< only without the queue engine
    QLineEdit *_folder = nullptr;
    QString _folderShown; //!< as last shown: told from what the user typed
    QPushButton *_folderButton = nullptr;
    QLabel *_folderError = nullptr;
};

#endif // PACKINGSETTINGS_H
