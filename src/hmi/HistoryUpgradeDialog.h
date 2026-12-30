// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Asked at start, before the main window: the history an older ngPost wrote
// has to be upgraded, and that older ngPost will not open it any more. Says
// what is kept, what is not possible any more and what the backup takes, then
// does it. Anything but "Upgrade" leaves the history as it is.
//
//========================================================================

#ifndef HISTORYUPGRADEDIALOG_H
#define HISTORYUPGRADEDIALOG_H

#include "history/HistoryUpgrade.h"

#include <QDialog>
#include <QTimer>

class QCheckBox;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QThread;
class QVBoxLayout;

class HistoryUpgradeDialog : public QDialog
{
    Q_OBJECT

public:
    explicit HistoryUpgradeDialog(const historyupgrade::Facts &facts, QWidget *parent = nullptr);
    //! Waits for an upgrade under way: it is never left halfway.
    ~HistoryUpgradeDialog() override;

    //! What became of it: Done once upgraded, the dialog then accepted.
    const historyupgrade::Report &report() const { return _report; }
    //! Shown again: what it read is not true any more.
    bool askAgain() const { return _askAgain; }

    void reject() override;

protected:
    bool event(QEvent *event) override;

private:
    QLabel *_text(const QString &text, const char *name);
    void _addPoint(QVBoxLayout *box, int icon, const QString &text, const char *name);
    //! A title inside the dialog.
    void _addHeading(QVBoxLayout *box, const QString &text, const char *name);
    void _buildBackup(QVBoxLayout *box);
    void _buildButtons(QVBoxLayout *box);
    QString _folder() const;
    void _browse();
    //! What the folder chosen has room for, and what may be done with it.
    void _refresh();
    void _start();
    void _progress(historyupgrade::Step step, const QString &file);
    void _finished();
    void _setWorking(bool working);

    const historyupgrade::Facts _facts;
    historyupgrade::Report _report;
    bool _askAgain = false;
    bool _backupFailed = false; //!< going without one is offered then too
    QThread *_worker = nullptr;
    QString _written; //!< the backup being written
    QTimer _sizeTimer;

    QLineEdit *_folderEdit = nullptr;
    QPushButton *_browseButton = nullptr;
    QLabel *_room = nullptr;
    QCheckBox *_noBackup = nullptr;
    QLabel *_failure = nullptr;
    QProgressBar *_bar = nullptr;
    QLabel *_hint = nullptr;
    QPushButton *_close = nullptr;
    QPushButton *_upgrade = nullptr;
};

#endif // HISTORYUPGRADEDIALOG_H
