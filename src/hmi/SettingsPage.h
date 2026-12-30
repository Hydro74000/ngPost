// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The settings, page by page. A field gives NgPost its value once it is
// validated, never half typed; changed() then says there is something to save.
//
//========================================================================

#ifndef SETTINGSPAGE_H
#define SETTINGSPAGE_H

#include "hmi/ProtectionPicker.h"
#include "hmi/QueueIcons.h"
#include "hmi/SettingsForm.h"

#include <QList>
#include <QWidget>

#include <optional>
#include <vector>

class NgPost;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QPlainTextEdit;
class QPushButton;
class QScrollArea;
class QSpinBox;
class QVBoxLayout;
class AfterPostingSettings;
class PackingSettings;
class QueueSettings;
class ServerList;
class WelcomeDialog;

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
        Queue,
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
    //! What the new posts start with, changed elsewhere.
    void showPackingDefaults();
    void showVpnState(const QString &state);
    //! Whether "Post now" asks first: a preference of the window.
    void showAsksPostNow(bool asks);
    //! That one has a file of its own: whether it could be written there.
    void showAsksPostNowSaved(bool written);
    //! What the first start asked: taken as if typed here.
    void takeWelcome(const WelcomeDialog &welcome);
    protection::Level level() const;
    //! The theme and the zoom, changed elsewhere.
    void showLook();
    //! The pages a start can show, by their id, and the one it does.
    void showStartPages(const QList<std::pair<QString, int>> &pages, int current);

signals:
    //! A validated setting is not what it was: to be saved.
    void changed();
    //! The same, for the servers: saved at once, they are what took typing.
    void serversChanged();
    void nzbFolderChanged(const QString &folder);
    void copyNfoToggled();
    void languagePicked(const QString &language);
    void newPostsChanged();
    void autoPostingRequested();
    void configFileRequested();
    void par2SettingsRequested();
    void vpnSettingsRequested();
    void closeRequested();
    void asksPostNowPicked(bool asks);
    void themePicked(const QString &theme);
    void zoomPicked(int percent);
    void startPagePicked(int id);

protected:
    void changeEvent(QEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    //! Where the address of the poster comes from: GEN_FROM and FROM.
    enum class From {
        EachPost,
        Session,
        Fixed,
        ThisSession
    };
    //! The Auto Post page has its own rules: only found from here.
    static constexpr int kAutoPanel = -1;
    //! What one page shows; its header only over what the search found.
    struct Panel
    {
        int number = 0;
        QWidget *widget = nullptr;
        QWidget *header = nullptr;
    };

    void _buildFrame();
    QWidget *_buildSearch();
    QWidget *_buildArea();
    QWidget *_buildFooter();
    QWidget *_buildEmpty();
    void _buildGeneral();
    void _buildWindow(QVBoxLayout *page);
    void _buildGeneralAdvanced(QVBoxLayout *page);
    void _buildServers();
    void _buildDelays(QVBoxLayout *page);
    void _buildPosting();
    void _buildPostingAdvanced(QVBoxLayout *page);
    void _buildPreparation();
    void _buildAuto();
    void _buildQueue();
    void _buildAfterPosting();
    void _buildVpn();
    void _buildVpnAdvanced(QVBoxLayout *page);
    void _buildProxy(QVBoxLayout *page);
    //! A page of the list on the left, and its layout.
    QVBoxLayout *_addPage(Page page);
    QVBoxLayout *_addPanel(int number, const char *name);
    Page _page() const;
    QList<SettingsForm *> _forms();
    //! The page picked, or where it is in what the search found.
    void _showCurrent();
    //! What the search field asks for, from every page.
    void _find();
    //! What the page shown is not at, of the values advised for it.
    std::vector<settingsform::Advice> _advice();
    void _takeAdvice();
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
    void _refreshNav();
    void _takeRetries();
    QString _takeProxy(const QStringList &typed);
    //! The numbers typed on these pages, but on those of a class of their own.
    QList<QSpinBox *> _numbers() const;
    void _takeArticleSize();
    void _pickFrom(int index);
    void _takeFrom();
    void _takeGroups();
    void _takeNzbPath();
    void _browseNzbPath();
    void _drawFrom();
    QString _heldFrom() const;
    void _refreshFrom();
    //! The bottom line: saved or not, and what a change applies to.
    void _refreshStatus();
    //! Something typed is still to be taken.
    bool _typing() const;
    void _showValues(); //!< but what is still typed and not taken
    void _showGroups();
    void _say(const QString &text, std::optional<queueicons::Glyph> sign);
    void _drawSigns();

    NgPost *_ngPost;
    SettingsForm _form;
    settingsform::TextFields _texts;
    QString _groupsShown;          //!< as last shown: told from what the user typed
    bool _asksPostNowLost = false; //!< its last change could not be written
    bool _unsaved = false;         //!< the last writing failed
    bool _pending = false;         //!< typed, or not written yet
    qreal _scale = 1.0;
    QString _query; //!< what is searched, nothing for the pages

    QLineEdit *_search = nullptr;
    QListWidget *_nav = nullptr;
    QScrollArea *_area = nullptr;
    QVBoxLayout *_content = nullptr;
    QList<Panel> _panels;
    QWidget *_empty = nullptr;
    QLabel *_emptyIcon = nullptr;
    QLabel *_emptyText = nullptr;
    QWidget *_footer = nullptr;
    QPushButton *_advise = nullptr;
    QLabel *_title = nullptr;
    QPushButton *_addServer = nullptr; //!< next to the title of its page
    QLabel *_statusIcon = nullptr;
    QLabel *_status = nullptr;
    std::optional<queueicons::Glyph> _statusSign;

    QComboBox *_language = nullptr;
    QCheckBox *_checkForUpdates = nullptr;
    QComboBox *_updateChannel = nullptr;
    QCheckBox *_autoClose = nullptr;
    QComboBox *_theme = nullptr;
    QSpinBox *_zoom = nullptr;
    QComboBox *_startPage = nullptr;
    QCheckBox *_logInFile = nullptr;
    QLabel *_logFile = nullptr;
    QLineEdit *_shutdown = nullptr;

    ServerList *_servers = nullptr;
    QComboBox *_onConnectionLost = nullptr;
    QSpinBox *_retries = nullptr;
    QSpinBox *_resumeWait = nullptr;
    QSpinBox *_socketTimeout = nullptr;
    QSpinBox *_threads = nullptr;
    QSpinBox *_articleSize = nullptr;

    QComboBox *_fromMode = nullptr;
    QLineEdit *_from = nullptr;
    QPushButton *_genFrom = nullptr;
    QLabel *_fromHidden = nullptr;
    QPlainTextEdit *_groups = nullptr;
    QComboBox *_groupPolicy = nullptr;
    QLineEdit *_msgId = nullptr;

    PackingSettings *_packing = nullptr;
    QueueSettings *_queue = nullptr;

    QLineEdit *_nzbPath = nullptr;
    QPushButton *_nzbPathButton = nullptr;
    QLabel *_nzbPathError = nullptr;
    QCheckBox *_copyNfo = nullptr;
    QCheckBox *_keepPasswords = nullptr;
    AfterPostingSettings *_after = nullptr;

    QLabel *_vpnState = nullptr;
    QSpinBox *_vpnAttempts = nullptr;
    QSpinBox *_vpnLease = nullptr;
    QLineEdit *_proxy = nullptr;
    QLineEdit *_proxyUser = nullptr;
    QLineEdit *_proxyPass = nullptr;
};

#endif // SETTINGSPAGE_H
