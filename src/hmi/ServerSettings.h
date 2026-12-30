// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The servers in the settings: their list, one card each, and the dialog that
// edits one. A server reaches NgPost whole, once its dialog is accepted.
//
//========================================================================

#ifndef SERVERSETTINGS_H
#define SERVERSETTINGS_H

#include "nntp/NntpServerParams.h"

#include <QDialog>
#include <QWidget>

class NgPost;
class QCheckBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;
class QVBoxLayout;

class ServerEditDialog : public QDialog
{
    Q_OBJECT
public:
    //! @p added: a server not there yet, only said in the title.
    ServerEditDialog(const NntpServerParams &server, bool added, QWidget *parent);
    NntpServerParams server() const;

private:
    void _refresh();

    NntpServerParams _server;
    QLineEdit *_host, *_user, *_pass;
    QSpinBox *_port, *_connections;
    QCheckBox *_ssl, *_vpn, *_nzbCheck;
    QPushButton *_save;
};

class ServerList : public QWidget
{
    Q_OBJECT
public:
    ServerList(NgPost *ngPost, QWidget *parent);
    //! The cards again, from the servers NgPost holds.
    void load();
    void retranslate();

public slots:
    void addServer();

signals:
    //! NgPost holds other servers now: to be saved.
    void changed();

private:
    void _addCard(const NntpServerParams &server, int row);
    void _edit(const NntpServerParams &server);
    void _remove(const NntpServerParams &server);
    void _enable(const NntpServerParams &server, bool enabled);
    //! @p server as NgPost holds it now replaced by @p by, or removed without
    //! it. By what it is, not by its place: a question left open may have seen
    //! the list change.
    void _replace(const NntpServerParams &server, const NntpServerParams *by);
    static QString _summary(const NntpServerParams &server);

    NgPost *_ngPost;
    QVBoxLayout *_cards;
    QLabel *_empty;
};

#endif // SERVERSETTINGS_H
