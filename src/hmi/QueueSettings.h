// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The Queue page of the settings: what a start and a close do with the posts
// still queued, and how far ahead the next ones are prepared.
//
//========================================================================

#ifndef QUEUESETTINGS_H
#define QUEUESETTINGS_H

#include "hmi/SettingsForm.h"

#include <QWidget>

#include <vector>

class NgPost;
class QComboBox;
class QDoubleSpinBox;

class QueueSettings : public QWidget
{
    Q_OBJECT
public:
    explicit QueueSettings(NgPost *ngPost, QWidget *parent = nullptr);

    SettingsForm &form() { return _form; }
    //! Every field, as NgPost holds it: what was typed and not valid goes.
    void load();
    //! Takes what is shown and valid now, a field still being typed included.
    void commit();
    //! Something typed is still to be taken.
    bool typing() const;
    void retranslate();
    //! Whether "Post now" asks first: a preference of the window, kept with it.
    void showAsksPostNow(bool asks);
    std::vector<settingsform::Advice> advice() const;

signals:
    //! A validated setting is not what it was: to be saved.
    void changed();
    //! A field is being typed in.
    void edited();
    void asksPostNowPicked(bool asks);

private:
    void _pickRestore(int index);
    void _pickOnClose(int index);
    void _pickAhead(int index);
    void _takeMargin(double gib);
    //! How many posts are prepared ahead, 0 for none.
    int _held() const;
    void _setAhead(int posts);
    void _showAhead();
    void _showFree();

    NgPost *_ngPost;
    SettingsForm _form;
    QComboBox *_restore = nullptr;
    QComboBox *_onClose = nullptr;
    QComboBox *_ahead = nullptr;
    QDoubleSpinBox *_margin = nullptr;
    QLabel *_free = nullptr;
    QCheckBox *_asksPostNow = nullptr;
};

#endif // QUEUESETTINGS_H
