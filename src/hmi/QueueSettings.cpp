// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The Queue page of the settings (hmi/QueueSettings.h).
//
//========================================================================

#include "hmi/QueueSettings.h"
#include "NgPost.h"
#include "hmi/QueueTableModel.h"
#include "hmi/SettingsPage.h"
#include "utils/PathHelper.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QLabel>
#include <QLineEdit>
#include <QSignalBlocker>
#include <QVBoxLayout>

#include <algorithm>
#include <array>

namespace
{
constexpr double kMibPerGib = 1024.0;
constexpr double kMaxMargin = 1024.0 * 1024.0; //!< a whole pebibyte, in GiB
constexpr int kMostAhead = 5;                  //!< more only when the file asks for it
constexpr int kUsualAhead = 2;
constexpr int kUsualMarginMb = 1024;
//! QUEUE_KEEP_ON_CLOSE, in the order they are shown.
constexpr std::array kOnClose = { "ask", "keep", "clear" };
} // namespace

QueueSettings::QueueSettings(NgPost *ngPost, QWidget *parent)
    : QWidget(parent)
    , _ngPost(ngPost)
    , _form("QueueSettings", this)
{
    _form.startPage(static_cast<int>(SettingsPage::Page::Queue));
    auto *page = new QVBoxLayout(this);
    page->setContentsMargins(0, 0, 0, 0);
    page->setSpacing(11);
    _form.addSection(page, QT_TR_NOOP("Starting and closing"));
    _restore = _form.choices("queueRestoreCB",
                             { QT_TR_NOOP("Ask me whether to resume them"),
                               QT_TR_NOOP("Bring them back paused, without asking"),
                               QT_TR_NOOP("Resume them at once"),
                               QT_TR_NOOP("Keep them apart, without running them") });
    _form.addRow(page,
                 QT_TR_NOOP("At startup, with posts still queued"),
                 QT_TR_NOOP("To ask, they come back paused and a banner offers to resume them, to "
                            "review them or to set them aside. From the next start on."),
                 _restore,
                 "QUEUE_RESTORE");
    _onClose = _form.choices("queueKeepOnCloseCB",
                             { QT_TR_NOOP("Ask me"),
                               QT_TR_NOOP("Keep them for the next start"),
                               QT_TR_NOOP("Clear the queue") });
    _form.addRow(page,
                 QT_TR_NOOP("When closing, with posts still queued"),
                 QT_TR_NOOP("From the next time ngPost closes."),
                 _onClose,
                 "QUEUE_KEEP_ON_CLOSE");

    _form.addSection(page, QT_TR_NOOP("Preparation while posting"));
    _ahead = _form.choices("queueAheadCB", {});
    _form.addRow(page,
                 QT_TR_NOOP("Prepare ahead"),
                 QT_TR_NOOP("The archives and the PAR2 files of the next posts, to go from one to "
                            "the next without waiting. It takes room in the temporary folder. For "
                            "the next preparations."),
                 _ahead,
                 "PREPARE_PACKING, QUEUE_PREPARED_MAX");
    _margin = new QDoubleSpinBox(this);
    _margin->setObjectName(QStringLiteral("queueMarginSB"));
    _margin->setKeyboardTracking(false);
    _margin->setDecimals(1);
    _form.setWidth(_margin, settingsform::kNumberWidth);
    _form.say(QT_TR_NOOP(" GiB"), [this](const QString &text) { _margin->setSuffix(text); });
    _free = _form.note("queueFreeLabel");
    _form.addNotedRow(page, QT_TR_NOOP("Space to keep free"), _free, _margin, "QUEUE_TMP_MARGIN");

    _form.addSection(page, QT_TR_NOOP("Confirmations"));
    _asksPostNow = _form.addCheck(page,
                                  "queueAsksPostNowCB",
                                  QT_TR_NOOP("Ask before \"Post now\" interrupts the post being "
                                             "sent"),
                                  QT_TR_NOOP("Applies at once."));

    connect(_restore, &QComboBox::activated, this, &QueueSettings::_pickRestore);
    connect(_onClose, &QComboBox::activated, this, &QueueSettings::_pickOnClose);
    connect(_ahead, &QComboBox::activated, this, &QueueSettings::_pickAhead);
    connect(_margin, &QDoubleSpinBox::valueChanged, this, &QueueSettings::_takeMargin);
    connect(_margin->findChild<QLineEdit *>(),
            &QLineEdit::textEdited,
            this,
            &QueueSettings::edited);
    connect(_asksPostNow, &QCheckBox::toggled, this, &QueueSettings::asksPostNowPicked);
    load();
}

void QueueSettings::load()
{
    using Restore = NgPost::QueueRestore;
    // Nothing asked for is asking, with a window.
    const Restore restore = _ngPost->_queueRestore;
    _restore->setCurrentIndex(restore == Restore::Default
                                  ? 0
                                  : static_cast<int>(restore) - static_cast<int>(Restore::Ask));
    const auto held = std::find_if(kOnClose.begin(), kOnClose.end(), [this](const char *policy) {
        return _ngPost->_queueKeepOnClose == QLatin1String(policy);
    });
    _onClose->setCurrentIndex(static_cast<int>(held - kOnClose.begin()));
    _showAhead();
    {
        const QSignalBlocker blocker(_margin);
        const double gib = static_cast<double>(_ngPost->_queueTmpMarginMb) / kMibPerGib;
        _margin->setRange(0.0, std::max(kMaxMargin, gib));
        _margin->setValue(gib);
    }
    _showFree();
}

void QueueSettings::commit()
{
    _margin->interpretText();
}

bool QueueSettings::typing() const
{
    return _margin->cleanText() != _margin->textFromValue(_margin->value());
}

int QueueSettings::_held() const
{
    return _ngPost->_preparedAhead();
}

void QueueSettings::_showAhead()
{
    const int held = _held();
    _ahead->clear();
    _ahead->addItem(tr("No"), 0);
    for (int posts = 1; posts <= kMostAhead; ++posts)
        _ahead->addItem(tr("%n post(s)", nullptr, posts), posts);
    if (held > kMostAhead)
        _ahead->addItem(tr("%n post(s)", nullptr, held), held);
    _ahead->setCurrentIndex(_ahead->findData(held));
}

void QueueSettings::_showFree()
{
    const qint64 free = _ngPost->temporaryFreeBytes();
    const QString folder = PathHelper::homely(_ngPost->temporaryRoot());
    QString text = tr("A post that would take this room waits.") + QLatin1Char(' ');
    if (free >= 0)
        text += tr("Free now: %1 in %2.").arg(QueueTableModel::sizeText(free), folder)
            + QLatin1Char(' ');
    _free->setText(text + tr("For the next preparations."));
}

void QueueSettings::_pickRestore(int index)
{
    using Restore = NgPost::QueueRestore;
    const auto picked = static_cast<Restore>(static_cast<int>(Restore::Ask) + index);
    // What is not written says "ask" with a window, "never" without one: it
    // stays so as long as another choice is not made.
    const Restore held = _ngPost->_queueRestore;
    if (picked == held || (picked == Restore::Ask && held == Restore::Default))
        return;
    _ngPost->_queueRestore = picked;
    emit changed();
}

void QueueSettings::_pickOnClose(int index)
{
    const QString picked = QLatin1String(kOnClose.at(static_cast<size_t>(index)));
    if (picked == _ngPost->_queueKeepOnClose)
        return;
    _ngPost->_queueKeepOnClose = picked;
    emit changed();
}

void QueueSettings::_pickAhead(int index)
{
    _setAhead(_ahead->itemData(index).toInt());
}

void QueueSettings::_setAhead(int posts)
{
    if (posts == _held())
        return;
    // None is PREPARE_PACKING off: the number of posts stays, for when it is on.
    _ngPost->_preparePacking = posts > 0;
    if (posts > 0)
        _ngPost->_queuePreparedMax = posts;
    _ngPost->_updateQueueRoom();
    emit changed();
}

void QueueSettings::_takeMargin(double gib)
{
    _ngPost->_queueTmpMarginMb = qRound64(gib * kMibPerGib);
    _ngPost->_updateQueueRoom();
    emit changed();
}

void QueueSettings::showAsksPostNow(bool asks)
{
    settingsform::showChecked(_asksPostNow, asks);
}

std::vector<settingsform::Advice> QueueSettings::advice() const
{
    using Restore = NgPost::QueueRestore;
    std::vector<settingsform::Advice> advice;
    if (_ngPost->_queueRestore != Restore::Default && _ngPost->_queueRestore != Restore::Ask)
        advice.push_back({ tr("At startup, with posts still queued"),
                           _restore->itemText(0),
                           [this] { _ngPost->_queueRestore = Restore::Ask; } });
    if (_ngPost->_queueKeepOnClose != QLatin1String(kOnClose.front()))
        advice.push_back(
            { tr("When closing, with posts still queued"), _onClose->itemText(0), [this] {
            _ngPost->_queueKeepOnClose = QLatin1String(kOnClose.front());
        } });
    if (_held() != kUsualAhead)
        advice.push_back({ tr("Prepare ahead"), tr("%n post(s)", nullptr, kUsualAhead), [this] {
            _ngPost->_preparePacking = true;
            _ngPost->_queuePreparedMax = kUsualAhead;
            _ngPost->_updateQueueRoom();
        } });
    if (_ngPost->_queueTmpMarginMb != kUsualMarginMb)
        advice.push_back({ tr("Space to keep free"),
                           _margin->textFromValue(kUsualMarginMb / kMibPerGib) + _margin->suffix(),
                           [this] {
            _ngPost->_queueTmpMarginMb = kUsualMarginMb;
            _ngPost->_updateQueueRoom();
        } });
    if (!_asksPostNow->isChecked())
        advice.push_back({ _asksPostNow->accessibleName(), tr("Yes"), [this] {
            _asksPostNow->setChecked(true);
        } });
    return advice;
}

void QueueSettings::retranslate()
{
    _form.retranslate();
    _showAhead();
    _showFree();
}
