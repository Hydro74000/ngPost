// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Shown once, the first time ngPost starts on a computer: the server, how the
// posts are protected and where the NZB files go. Everything already has a
// value: "Later" keeps them, and nothing is asked again.
//
//========================================================================

#ifndef WELCOMEDIALOG_H
#define WELCOMEDIALOG_H

#include "hmi/ProtectionPicker.h"
#include "nntp/NntpServerParams.h"

#include <QDialog>

class NgPost;
class QCheckBox;
class QGridLayout;
class QLabel;
class QLineEdit;
class QPushButton;
class QRadioButton;
class QSpinBox;
class QVBoxLayout;

class WelcomeDialog : public QDialog
{
    Q_OBJECT
public:
    //! @p level: what the posts start with now.
    WelcomeDialog(NgPost *ngPost, protection::Level level, QWidget *parent);

    NntpServerParams server() const;
    protection::Level level() const;
    QString nzbFolder() const;

    void accept() override;

private:
    void _addHeading(QVBoxLayout *box, const QString &text);
    void _buildServer(QVBoxLayout *box);
    void _buildPosts(QVBoxLayout *box, protection::Level level);
    void _buildFolder(QVBoxLayout *box);
    void _buildButtons(QVBoxLayout *box);
    QLabel *_label(const QString &text, QWidget *buddy);
    //! The tools found, or what is missing and what it prevents.
    QString _toolsSaid() const;
    void _browse();
    void _refresh();
    void _settleServer();

    NgPost *_ngPost;
    QLineEdit *_host, *_user, *_pass;
    QSpinBox *_port, *_connections;
    QCheckBox *_ssl;
    QList<QRadioButton *> _levels; //!< in the order of protection::Level
    QLineEdit *_folder;
    QLabel *_folderError;
    QPushButton *_start = nullptr;
};

#endif // WELCOMEDIALOG_H
