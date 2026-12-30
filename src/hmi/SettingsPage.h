// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The settings, page by page. A field gives NgPost its value once it is
// validated, never half typed; changed() then says there is something to save.
//
//========================================================================

#ifndef SETTINGSPAGE_H
#define SETTINGSPAGE_H

#include <QList>
#include <QWidget>

#include <functional>
#include <vector>

class NgPost;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QPlainTextEdit;
class QPushButton;
class QSpinBox;
class QStackedWidget;
class QVBoxLayout;
class ServerList;

class SettingsPage : public QWidget
{
    Q_OBJECT
public:
    //! In the order of the list on the left.
    enum class Page {
        General,
        Servers,
        Posting,
        Preparation,
        AfterPosting,
        Vpn
    };

    explicit SettingsPage(NgPost *ngPost, QWidget *parent = nullptr);

    void showPage(Page page);
    //! Every field, as NgPost holds it: what was typed and not valid goes.
    void load();
    //! Takes what is shown and valid now, a field still being typed included.
    void commit();
    //! What the bottom line says: saved, or not.
    void showSaved(bool written);
    //! Something changed and is not written yet: "saved" is no longer said.
    void showUnsaved();
    void retranslate();
    void applyScale(qreal scale);

    QCheckBox *checkForUpdatesBox() const { return _checkForUpdates; }
    QComboBox *updateChannelBox() const { return _updateChannel; }
    //! The switch of the packing the new posts start with, without its signal.
    void showPackingDefaults(bool enabled);
    void showVpnState(const QString &state);

signals:
    //! A validated setting is not what it was: to be saved.
    void changed();
    //! The same, for the servers: saved at once, they are what took typing.
    void serversChanged();
    void nzbFolderChanged(const QString &folder);
    void copyNfoToggled();
    void packingDefaultsToggled(bool enabled);
    void languagePicked(const QString &language);
    void compressionSettingsRequested();
    void par2SettingsRequested();
    void vpnSettingsRequested();
    void closeRequested();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    //! Where the address of the poster comes from: GEN_FROM and FROM.
    enum class From {
        EachPost,
        Session,
        Fixed,
        ThisSession
    };

    void _buildFrame();
    void _buildGeneral();
    void _buildServers();
    void _buildPosting();
    void _buildPreparation();
    void _buildAfterPosting();
    void _buildVpn();
    //! A page of its own, scrolled when it does not fit, and its layout.
    QVBoxLayout *_addPage(Page page);
    void _addSection(QVBoxLayout *layout, const char *name);
    //! @p label and its @p help on the left, @p control on the right.
    void _addRow(QVBoxLayout *layout, const char *label, const char *help, QWidget *control);
    QCheckBox *_addCheck(QVBoxLayout *layout, const char *name, const char *text, const char *help);
    QLabel *_addHelp(QVBoxLayout *layout, const char *text);
    QPushButton *_button(const char *name, const char *text);
    QSpinBox *_spinBox(const char *name);
    //! @p source in today's language, now and at each retranslate().
    void _say(const char *source, std::function<void(const QString &)> set);

    template <typename T>
    void _set(T &held, const T &value)
    {
        if (held == value)
            return;
        held = value;
        emit changed();
    }
    void _takeChoices();
    void _takeThreads();
    void _takeRetries();
    void _takeArticleSize();
    void _pickFrom(int index);
    void _takeFrom();
    void _takeGroups();
    void _takeNzbPath();
    void _browseNzbPath();
    void _drawFrom();
    QString _heldFrom() const;
    void _refreshFrom();
    void _refreshScope();
    //! Something typed is still to be taken.
    bool _typing() const;
    void _showGroups();

    struct Text
    {
        const char *source = nullptr;
        std::function<void(const QString &)> set;
    };

    NgPost *_ngPost;
    std::vector<Text> _texts;
    QString _groupsShown;  //!< as last shown: told from what the user typed
    bool _unsaved = false; //!< the last writing failed

    QListWidget *_nav = nullptr;
    QLabel *_title = nullptr;
    QLabel *_status = nullptr;
    QStackedWidget *_pages = nullptr;
    QList<QVBoxLayout *> _pageLayouts;

    QComboBox *_language = nullptr;
    QCheckBox *_checkForUpdates = nullptr;
    QComboBox *_updateChannel = nullptr;
    QCheckBox *_autoClose = nullptr;

    ServerList *_servers = nullptr;
    QSpinBox *_retries = nullptr;
    QSpinBox *_threads = nullptr;
    QSpinBox *_articleSize = nullptr;

    QComboBox *_fromMode = nullptr;
    QLineEdit *_from = nullptr;
    QPushButton *_genFrom = nullptr;
    QLabel *_fromHidden = nullptr;
    QPlainTextEdit *_groups = nullptr;

    QCheckBox *_packing = nullptr;
    QCheckBox *_obfuscateArticles = nullptr;
    QCheckBox *_obfuscateFileName = nullptr;
    QCheckBox *_keepNfoExtension = nullptr;

    QLineEdit *_nzbPath = nullptr;
    QPushButton *_nzbPathButton = nullptr;
    QLabel *_nzbPathError = nullptr;
    QCheckBox *_copyNfo = nullptr;

    QLabel *_vpnState = nullptr;
};

#endif // SETTINGSPAGE_H
