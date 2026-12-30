// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The History page of the main window: the posts, their statistics and those
// that can be resumed.
//
//========================================================================

#include "MainWindow.h"
#include "ui_MainWindow.h"
#include "NgPost.h"
#include "QueueIcons.h"
#include "QueueTableModel.h"
#include "UiTheme.h"
#include "history/PostHistoryService.h"

#include <QBarCategoryAxis>
#include <QCategoryAxis>
#include <QHorizontalBarSeries>
#include <QBarSeries>
#include <QBarSet>
#include <QChart>
#include <QChartView>
#include <QClipboard>
#include <QComboBox>
#include <QDateEdit>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLegend>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollArea>
#include <QSettings>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSplitter>
#include <QStackedWidget>
#include <QStatusBar>
#include <QTabBar>
#include <QTableWidget>
#include <QTextStream>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QValueAxis>

#include <algorithm>
#include <array>

namespace
{
//! From the last letter typed to the search.
constexpr int kHistorySearchDelayMs = 300;
//! Told by their detail: shown in the table when asked for.
constexpr std::array kHistoryHiddenColumns = { 6, 10 };
//! What a cell is sorted by, when it is not its text.
constexpr int kSortRole = Qt::UserRole + 1;
constexpr double kMega = 1024.0 * 1024.0;

//! The periods of the posts, in the order they are shown.
enum Period {
    AnyDate,
    LastWeek,
    LastMonth,
    ThisYear,
    ChosenDates
};

//! How a state is shown: its words, its sign and its colour.
struct StateLook
{
    const char *text;
    queueicons::Glyph glyph;
    QColor uitheme::Colors::*ink;
};

StateLook stateLook(const QString &status)
{
    using queueicons::Glyph;
    using uitheme::Colors;
    static const QHash<QString, StateLook> looks = {
        { QStringLiteral("success"),
          { QT_TRANSLATE_NOOP("MainWindow", "Posted"), Glyph::Check, &Colors::ok } },
        { QStringLiteral("partial"),
          { QT_TRANSLATE_NOOP("MainWindow", "Incomplete"), Glyph::Warn, &Colors::warn } },
        { QStringLiteral("failed"),
          { QT_TRANSLATE_NOOP("MainWindow", "Failed"), Glyph::Warn, &Colors::bad } },
        { QStringLiteral("cancelled"),
          { QT_TRANSLATE_NOOP("MainWindow", "Cancelled"), Glyph::Cross, &Colors::mute } },
        { QStringLiteral("resumable"),
          { QT_TRANSLATE_NOOP("MainWindow", "To resume"), Glyph::Resume, &Colors::link } },
        { QStringLiteral("posting"),
          { QT_TRANSLATE_NOOP("MainWindow", "Posting"), Glyph::Upload, &Colors::link } },
        { QStringLiteral("unknown"),
          { QT_TRANSLATE_NOOP("MainWindow", "Unknown"), Glyph::Warn, &Colors::mute } },
        { QStringLiteral("partial_resumable"),
          { QT_TRANSLATE_NOOP("MainWindow", "Partly resumable"), Glyph::Resume, &Colors::warn } },
        { QStringLiteral("finalization_only"),
          { QT_TRANSLATE_NOOP("MainWindow", "NZB to write"), Glyph::File, &Colors::link } },
        { QStringLiteral("posted"),
          { QT_TRANSLATE_NOOP("MainWindow", "Posted"), Glyph::Check, &Colors::ok } },
    };
    // Any other one, a newer ngPost's too, in its own word.
    return looks.value(status, { nullptr, Glyph::Clock, &Colors::mute });
}

QString stateWords(const QString &status)
{
    const StateLook look = stateLook(status);
    return look.text ? QCoreApplication::translate("MainWindow", look.text) : status;
}

QColor stateInk(const QString &status)
{
    return uitheme::colors().*(stateLook(status).ink);
}

QString sizeText(qint64 bytes)
{
    return QueueTableModel::sizeText(bytes);
}

//! A date of the history, to the minute, as the table has room for.
QString dateText(const QString &stored)
{
    const QDateTime date = QDateTime::fromString(stored, Qt::ISODate);
    return date.isValid() ? date.toLocalTime().toString(QStringLiteral("yyyy-MM-dd  HH:mm"))
                          : stored;
}

QString orDash(const QString &text)
{
    return text.isEmpty() ? QStringLiteral("\u2014") : text;
}

//! Sorted by its number when it has one, else by its text.
class HistoryCell : public QTableWidgetItem
{
public:
    using QTableWidgetItem::QTableWidgetItem;
    bool operator<(const QTableWidgetItem &other) const override
    {
        const QVariant mine = data(kSortRole);
        const QVariant its = other.data(kSortRole);
        if (mine.isValid() && its.isValid())
            return mine.toDouble() < its.toDouble();
        return QTableWidgetItem::operator<(other);
    }
};

QTableWidgetItem *numberCell(const QString &text, double value)
{
    auto *cell = new HistoryCell(text);
    cell->setData(kSortRole, value);
    cell->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
    cell->setFont(uitheme::monoFont());
    return cell;
}

QTableWidgetItem *dateCell(const QString &stored)
{
    auto *cell = new HistoryCell(dateText(stored));
    cell->setFont(uitheme::monoFont());
    return cell;
}

QTableWidgetItem *stateCell(const QString &status)
{
    auto *cell = new HistoryCell(queueicons::icon(stateLook(status).glyph, stateInk(status)),
                                 stateWords(status));
    cell->setForeground(stateInk(status));
    return cell;
}

//! "68.4 MB/s" as a number of bytes: told apart from "900 KB/s".
//! Nothing when it is written otherwise (an imported history).
std::optional<double> speedValue(const QString &speed)
{
    const QStringList parts = speed.simplified().split(QLatin1Char(' '));
    bool read = false;
    const double number = QString(parts.value(0)).replace(',', '.').toDouble(&read);
    static const QHash<QString, double> units{ { QStringLiteral("B/s"), 1.0 },
                                               { QStringLiteral("kB/s"), 1024.0 },
                                               { QStringLiteral("KB/s"), 1024.0 },
                                               { QStringLiteral("MB/s"), kMega },
                                               { QStringLiteral("GB/s"), kMega * 1024.0 } };
    const double unit = parts.size() == 2 ? units.value(parts.at(1)) : 0;
    if (!read || unit <= 0)
        return std::nullopt;
    return number * unit;
}

//! A speed as everywhere else in the window, in the user's language.
QString speedWords(double bytesPerSecond)
{
    return MainWindow::tr("%1/s").arg(sizeText(qRound64(bytesPerSecond)));
}

QString speedWords(const QString &speed)
{
    const std::optional<double> read = speedValue(speed);
    return read ? speedWords(*read) : speed;
}

void readOnlyTable(QTableWidget *table)
{
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setShowGrid(false);
    table->setWordWrap(false);
    table->setTextElideMode(Qt::ElideMiddle);
    table->verticalHeader()->hide();
    table->horizontalHeader()->setHighlightSections(false);
    table->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
}

//! The titles of @p columns of figures, above their figures.
void alignFigures(QTableWidget *table, std::initializer_list<int> columns)
{
    for (int column : columns)
        table->horizontalHeaderItem(column)->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
}

QPushButton *actionButton(QWidget *parent, queueicons::Glyph glyph, const char *look = "flat")
{
    const bool danger = qstrcmp(look, "danger") == 0;
    auto *button = new QPushButton(danger ? queueicons::badIcon(glyph) : queueicons::inkIcon(glyph),
                                   QString(),
                                   parent);
    uitheme::setLook(button, look);
    return button;
}

QLabel *lookLabel(QWidget *parent, const char *look)
{
    auto *label = new QLabel(parent);
    label->setTextFormat(Qt::PlainText);
    uitheme::setLook(label, look);
    return label;
}

//! @p chart in the colours of the theme, as a card holds it.
void dressChart(QChart *chart)
{
    const uitheme::Colors &colors = uitheme::colors();
    chart->setBackgroundVisible(false);
    chart->setMargins(QMargins(0, 0, 0, 0));
    chart->setTitleBrush(colors.text);
    for (QAbstractAxis *axis : chart->axes()) {
        axis->setLabelsColor(colors.mute);
        axis->setGridLineColor(colors.line);
        axis->setLinePenColor(colors.line);
    }
}

//! The posts of the rows selected in \a table, read before any question: a
//! history read arriving meanwhile rebuilds the table, and other posts may then
//! be on those rows (review 130.1).
QList<qint64> selectedPostIds(const QTableWidget *table)
{
    QList<qint64> ids;
    for (const QModelIndex &idx : table->selectionModel()->selectedRows())
        if (const QTableWidgetItem *item = table->item(idx.row(), 0))
            ids << item->data(Qt::UserRole).toLongLong();
    return ids;
}

//! Column widths of the history table, as QHeaderView::saveState() writes
//! them. Absent as long as the user has not resized a column: ngPost then
//! computes the widths itself, run after run.
const QString kHistoryColumnsKey = QStringLiteral("MainWindow/historyColumns");

//! Column of the post name in the history table, the one given the room the
//! others leave (see MainWindow::_fitHistoryColumns).
constexpr int kHistoryNameColumn = 1;

//! Empties \a chart before it is filled again. removeAllSeries() deletes the
//! series, but removeAxis() only hands each axis back, parentless: without the
//! deleteLater() every refresh would leak them. Later, not now, because the
//! chart drops the axis' graphics item with a deleteLater() of its own.
void clearChart(QChart *chart)
{
    chart->removeAllSeries();
    for (QAbstractAxis *axis : chart->axes()) {
        chart->removeAxis(axis);
        axis->deleteLater();
    }
}

} // namespace

QWidget *MainWindow::_buildHistoryTab()
{
    auto *root = new QWidget(_ui->postTabWidget);
    auto *layout = new QVBoxLayout(root);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(10);
    layout->addLayout(_buildHistoryHeader(root));
    _historyPages = new QStackedWidget(root);
    layout->addWidget(_historyPages, 1);

    auto *posts = new QWidget(_historyPages);
    auto *postsLayout = new QVBoxLayout(posts);
    postsLayout->setContentsMargins(0, 0, 0, 0);
    postsLayout->setSpacing(10);
    _buildHistoryFilters(posts, postsLayout);
    auto *splitter = new QSplitter(Qt::Vertical, posts);
    splitter->setChildrenCollapsible(false);
    splitter->setHandleWidth(10);
    postsLayout->addWidget(splitter, 1);
    _buildHistoryTable(splitter);
    _buildHistoryDetail(splitter);
    _buildHistoryFooter(posts, postsLayout);
    _historyPages->addWidget(posts);

    _buildHistoryStats();
    _buildHistoryResume();
    _connectHistoryControls();
    _retranslateHistoryTab();
    _refreshHistoryViews();
    return root;
}

QLayout *MainWindow::_buildHistoryHeader(QWidget *root)
{
    _historyTitle = lookLabel(root, "h1");
    _historyTabs = new QTabBar(root);
    _historyTabs->setObjectName(QStringLiteral("historyTabs"));
    _historyTabs->setDrawBase(false);
    _historyTabs->setExpanding(false);
    for (int tab = 0; tab < 3; ++tab)
        _historyTabs->addTab(QString());
    _historySearchEdit = new QLineEdit(root);
    _historySearchEdit->setObjectName(QStringLiteral("historySearch"));
    _historySearchEdit->setClearButtonEnabled(true);
    _historySearchEdit->addAction(queueicons::muteIcon(queueicons::Glyph::Search),
                                  QLineEdit::LeadingPosition);
    _historySearchEdit->setMinimumWidth(110);
    _historySearchEdit->setMaximumWidth(230);
    _historySearchEdit->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    _histRefreshBtn = new QPushButton(queueicons::inkIcon(queueicons::Glyph::Resume), {}, root);
    _histRefreshBtn->setObjectName(QStringLiteral("historyRefreshButton"));
    _histExportCsvBtn = new QPushButton(root);
    _histExportCsvBtn->setObjectName(QStringLiteral("historyExportButton"));

    auto *header = new QHBoxLayout;
    header->setSpacing(8);
    header->addWidget(_historyTitle);
    header->addSpacing(8);
    header->addWidget(_historyTabs);
    header->addStretch(1);
    header->addWidget(_historySearchEdit, 100);
    header->addWidget(_histRefreshBtn);
    header->addWidget(_histExportCsvBtn);
    return header;
}

void MainWindow::_buildHistoryFilters(QWidget *page, QVBoxLayout *layout)
{
    _historyStatusFilter = new QComboBox(page);
    _historyStatusFilter->setObjectName(QStringLiteral("historyStatusCB"));
    _historyStatusFilter->addItem(QString());
    for (const char *status :
         { "success", "partial", "failed", "cancelled", "resumable", "posting", "unknown" })
        _historyStatusFilter->addItem(QString(), QLatin1String(status));
    _historyPeriodFilter = new QComboBox(page);
    _historyPeriodFilter->setObjectName(QStringLiteral("historyPeriodCB"));
    _historyPeriodFilter->addItems({ {}, {}, {}, {}, {} });

    const auto dateEdit = [page](const char *name) {
        auto *edit = new QDateEdit(QDate::currentDate(), page);
        edit->setObjectName(QLatin1String(name));
        edit->setCalendarPopup(true);
        edit->setDisplayFormat(QStringLiteral("yyyy-MM-dd"));
        return edit;
    };
    _historyDates = new QWidget(page);
    _historyDateFrom = dateEdit("historyFromDate");
    _historyDateTo = dateEdit("historyToDate");
    _histFromLabel = lookLabel(_historyDates, "mute");
    _histToLabel = lookLabel(_historyDates, "mute");
    auto *dates = new QHBoxLayout(_historyDates);
    dates->setContentsMargins(0, 0, 0, 0);
    dates->setSpacing(6);
    for (QWidget *part : { static_cast<QWidget *>(_histFromLabel),
                           static_cast<QWidget *>(_historyDateFrom),
                           static_cast<QWidget *>(_histToLabel),
                           static_cast<QWidget *>(_historyDateTo) })
        dates->addWidget(part);
    dates->addStretch(1);
    _historyDates->hide();

    _historyGroupEdit = new QLineEdit(page);
    _historyGroupEdit->setObjectName(QStringLiteral("historyGroupEdit"));
    _historyGroupEdit->setClearButtonEnabled(true);
    _historyGroupEdit->setMaximumWidth(170);
    const auto chip = [page](const char *name) {
        auto *button = new QPushButton(page);
        button->setObjectName(QLatin1String(name));
        button->setCheckable(true);
        uitheme::setLook(button, "chipbutton");
        return button;
    };
    _historyPassFilter = chip("historyPasswordChip");
    _historyErrorsFilter = chip("historyErrorsChip");
    _histClearBtn = new QPushButton(page);
    _histClearBtn->setObjectName(QStringLiteral("historyClearButton"));
    uitheme::setLook(_histClearBtn, "link");

    auto *line = new QHBoxLayout;
    line->setSpacing(6);
    line->addWidget(_historyStatusFilter);
    line->addWidget(_historyPeriodFilter);
    line->addWidget(_historyGroupEdit);
    line->addSpacing(4);
    line->addWidget(_historyPassFilter);
    line->addWidget(_historyErrorsFilter);
    line->addStretch(1);
    line->addWidget(_histClearBtn);
    layout->addLayout(line);
    layout->addWidget(_historyDates);
}

void MainWindow::_buildHistoryTable(QSplitter *splitter)
{
    _historyTable = new QTableWidget(0, 11, splitter);
    _historyTable->setObjectName(QStringLiteral("historyTable"));
    readOnlyTable(_historyTable);
    _historyTable->setSelectionMode(QAbstractItemView::ExtendedSelection);
    _historyTable->setMinimumHeight(110);
    QHeaderView *header = _historyTable->horizontalHeader();
    header->setSortIndicator(0, Qt::DescendingOrder);
    _historyTable->setSortingEnabled(true);
    header->setStretchLastSection(false);
    // Every column is draggable, the name one included. It used to be a Stretch
    // section so that it filled the width, but the header sizes those itself
    // and the mouse cannot touch them -- the name column, the widest and the
    // first one anybody wants to narrow, could not be resized at all. The room
    // is now given to it by _fitHistoryColumns(), which steps aside for good as
    // soon as the user drags a column of their own.
    header->setSectionResizeMode(QHeaderView::Interactive);
    for (const int column : kHistoryHiddenColumns)
        header->hideSection(column);

    // A drag fires one of these per pixel: the widths are written to the
    // settings once it has settled, not five hundred times on the way.
    _historyColumnsSaveTimer = new QTimer(this);
    _historyColumnsSaveTimer->setSingleShot(true);
    _historyColumnsSaveTimer->setInterval(500);
    connect(_historyColumnsSaveTimer, &QTimer::timeout, this, &MainWindow::_saveHistoryColumns);
    connect(header, &QHeaderView::sectionResized, this, [this](int, int, int) {
        if (_resizingHistoryColumns)
            return;
        _historyColumnsResizedByUser = true;
        _historyColumnsSaveTimer->start();
    });
    // The name column follows the width of the table until then.
    _historyTable->viewport()->installEventFilter(this);

    // Right click on the header: the columns shown, and their widths.
    header->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(header,
            &QWidget::customContextMenuRequested,
            this,
            &MainWindow::_onHistoryHeaderContextMenu);
    _historyTable->setContextMenuPolicy(Qt::CustomContextMenu);

    // Last, once the header is wired: widths kept from the previous run.
    _restoreHistoryColumns();
    splitter->addWidget(_historyTable);
}

QLayout *MainWindow::_buildHistoryActions(QWidget *card)
{
    using queueicons::Glyph;
    _historyDetailName = lookLabel(card, "h2");
    _historyDetailName->setObjectName(QStringLiteral("historyDetailName"));
    _historyDetailName->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    _historyDetailState = new QLabel(card);
    _historyDetailMeta = lookLabel(card, "small");
    _histRegenNzbBtn = actionButton(card, Glyph::File);
    _histExportInfoBtn = actionButton(card, Glyph::Edit);
    _histOpenNzbBtn = actionButton(card, Glyph::Folder);
    _histDeleteBtn = actionButton(card, Glyph::Trash, "danger");
    _histDeleteBtn->setObjectName(QStringLiteral("historyDeleteButton"));
    auto *names = new QVBoxLayout;
    names->setSpacing(1);
    names->addWidget(_historyDetailName);
    auto *meta = new QHBoxLayout;
    meta->setSpacing(8);
    meta->addWidget(_historyDetailState);
    meta->addWidget(_historyDetailMeta, 1);
    names->addLayout(meta);
    auto *line = new QHBoxLayout;
    line->setSpacing(4);
    line->addLayout(names, 1);
    for (QPushButton *button :
         { _histRegenNzbBtn, _histExportInfoBtn, _histOpenNzbBtn, _histDeleteBtn })
        line->addWidget(button);
    return line;
}

QLayout *MainWindow::_buildHistoryPassword(QWidget *card)
{
    using queueicons::Glyph;
    _historyPassword = new QLineEdit(card);
    _historyPassword->setObjectName(QStringLiteral("historyPassword"));
    _historyPassword->setReadOnly(true);
    _historyPassword->setEchoMode(QLineEdit::Password);
    uitheme::setMono(_historyPassword);
    _histShowPassBtn = actionButton(card, Glyph::Eye);
    _histShowPassBtn->setObjectName(QStringLiteral("historyShowPasswordButton"));
    _histShowPassBtn->setCheckable(true);
    _histCopyPassBtn = actionButton(card, Glyph::Copy);
    _histCopyPassBtn->setObjectName(QStringLiteral("historyCopyPasswordButton"));
    _histPurgePassBtn = actionButton(card, Glyph::Trash, "danger");
    _histPurgePassBtn->setObjectName(QStringLiteral("historyPurgePasswordButton"));
    auto *line = new QHBoxLayout;
    line->setSpacing(4);
    line->addWidget(_historyPassword, 1);
    line->addWidget(_histShowPassBtn);
    line->addWidget(_histCopyPassBtn);
    line->addWidget(_histPurgePassBtn);
    connect(_histShowPassBtn, &QPushButton::toggled, this, [this](bool shown) {
        _historyPassword->setEchoMode(shown ? QLineEdit::Normal : QLineEdit::Password);
    });
    return line;
}

void MainWindow::_buildHistoryDetail(QSplitter *splitter)
{
    auto *card = new QFrame(splitter);
    uitheme::setLook(card, "card");
    auto *cardLayout = new QVBoxLayout(card);
    cardLayout->setContentsMargins(14, 10, 10, 10);
    _historyDetail = new QStackedWidget(card);
    cardLayout->addWidget(_historyDetail);
    _historyDetailNone = lookLabel(_historyDetail, "mute");
    _historyDetailNone->setAlignment(Qt::AlignCenter);
    _historyDetailNone->setWordWrap(true);
    _historyDetail->addWidget(_historyDetailNone);

    auto *shown = new QWidget(_historyDetail);
    auto *layout = new QVBoxLayout(shown);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(8);
    layout->addLayout(_buildHistoryActions(card));
    auto *rule = new QFrame(card);
    uitheme::setLook(rule, "line");
    layout->addWidget(rule);

    auto *content = new QWidget(shown);
    auto *grid = new QGridLayout(content);
    grid->setContentsMargins(0, 0, 6, 0);
    grid->setHorizontalSpacing(12);
    grid->setVerticalSpacing(6);
    grid->setColumnStretch(1, 1);
    int row = 0;
    const auto addLine = [&](QLabel **name) {
        *name = lookLabel(content, "mute");
        grid->addWidget(*name, row, 0, Qt::AlignLeft | Qt::AlignTop);
        auto *value = new QLabel(content);
        value->setTextFormat(Qt::PlainText);
        value->setWordWrap(true);
        value->setTextInteractionFlags(Qt::TextSelectableByMouse);
        value->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        grid->addWidget(value, row++, 1);
        return value;
    };
    _histPassLabel = lookLabel(content, "mute");
    grid->addWidget(_histPassLabel, row, 0, Qt::AlignLeft | Qt::AlignVCenter);
    grid->addLayout(_buildHistoryPassword(content), row++, 1);
    _historyPassInfo = addLine(&_histOriginLabel);
    _historyNzbPath = addLine(&_histNzbLabel);
    _historyGroups = addLine(&_histGroupLabel);
    _historyArchive = addLine(&_histArchiveLabel);
    _historyContent = addLine(&_histContentLabel);
    _historyDetailInfo = new QLabel(content); // the files, one a line
    _historyDetailInfo->setObjectName(QStringLiteral("historyDetailInfo"));
    _historyDetailInfo->setTextFormat(Qt::RichText);
    _historyDetailInfo->setTextInteractionFlags(Qt::TextSelectableByMouse);
    _historyDetailInfo->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    grid->addWidget(_historyDetailInfo, row++, 1);
    grid->setRowStretch(row, 1);

    auto *scroll = new QScrollArea(shown);
    scroll->setObjectName(QStringLiteral("historyDetailScroll"));
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setSizeAdjustPolicy(QAbstractScrollArea::AdjustIgnored);
    scroll->setWidget(content);
    layout->addWidget(scroll, 1);
    _historyDetail->addWidget(shown);
    card->setMinimumHeight(156);
    splitter->addWidget(card);
    splitter->setStretchFactor(0, 3);
    splitter->setStretchFactor(1, 2);
}

void MainWindow::_buildHistoryFooter(QWidget *page, QVBoxLayout *layout)
{
    _histPageLabel = lookLabel(page, "small");
    _histPrevPageBtn = actionButton(page, queueicons::Glyph::Back);
    _histNextPageBtn = actionButton(page, queueicons::Glyph::Right);
    _histNextPageBtn->setLayoutDirection(Qt::RightToLeft); // its arrow after its name
    _histPrevPageBtn->setEnabled(false);
    _histNextPageBtn->setEnabled(false);
    auto *line = new QHBoxLayout;
    line->setSpacing(8);
    line->addWidget(_histPageLabel);
    line->addStretch(1);
    line->addWidget(_histPrevPageBtn);
    line->addWidget(_histNextPageBtn);
    layout->addLayout(line);
}

QWidget *MainWindow::_buildStatsFigures(QWidget *page)
{
    auto *figures = new QWidget(page);
    auto *line = new QHBoxLayout(figures);
    line->setContentsMargins(0, 0, 0, 0);
    line->setSpacing(12);
    for (StatsFigure &figure : _statsFigures) {
        auto *card = new QFrame(figures);
        uitheme::setLook(card, "card");
        auto *layout = new QVBoxLayout(card);
        layout->setContentsMargins(14, 10, 14, 10);
        layout->setSpacing(1);
        figure.name = lookLabel(card, "small");
        figure.value = lookLabel(card, "h1");
        figure.note = lookLabel(card, "small");
        const auto place = std::distance(_statsFigures.data(), &figure);
        figure.value->setObjectName(QStringLiteral("statsFigure%1").arg(place));
        figure.note->setObjectName(QStringLiteral("statsNote%1").arg(place));
        for (QLabel *label : { figure.name, figure.value, figure.note })
            layout->addWidget(label);
        line->addWidget(card, 1);
    }
    return figures;
}

void MainWindow::_buildHistoryStats()
{
    auto *page = new QWidget(_historyPages);
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(12);
    _statsPeriodFilter = new QComboBox(page);
    _statsPeriodFilter->addItems({ {}, {}, {}, {}, {} });
    _statsPeriodFilter->setCurrentIndex(1);
    _statsGroupFilter = new QComboBox(page);
    _statsGroupFilter->addItem(QString());
    _statsGroupFilter->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    auto *filters = new QHBoxLayout;
    filters->setSpacing(6);
    filters->addWidget(_statsPeriodFilter);
    filters->addWidget(_statsGroupFilter);
    filters->addStretch(1);
    layout->addLayout(filters);
    layout->addWidget(_buildStatsFigures(page));

    const auto chartCard = [page](QChart **chart, QLabel **title) {
        auto *card = new QFrame(page);
        uitheme::setLook(card, "card");
        auto *inside = new QVBoxLayout(card);
        inside->setContentsMargins(14, 10, 14, 10);
        inside->setSpacing(4);
        *title = lookLabel(card, "h2");
        auto *head = new QHBoxLayout;
        head->addWidget(*title);
        head->addStretch(1);
        inside->addLayout(head);
        *chart = new QChart;
        auto *view = new QChartView(*chart, card);
        view->setRenderHint(QPainter::Antialiasing);
        view->setFrameShape(QFrame::NoFrame);
        view->setStyleSheet(QStringLiteral("background: transparent;"));
        view->setMinimumHeight(110);
        (*chart)->legend()->hide();
        inside->addWidget(view, 1);
        return std::make_pair(card, head);
    };
    const auto [timeline, timelineHead] = chartCard(&_statsTimelineChart, &_statsTimelineTitle);
    // What each colour is, next to the title rather than under the dates.
    _statsTimelineLegend = lookLabel(timeline, "small");
    _statsTimelineLegend->setTextFormat(Qt::RichText);
    timelineHead->addWidget(_statsTimelineLegend);
    auto *charts = new QHBoxLayout;
    charts->setSpacing(12);
    charts->addWidget(timeline, 3);
    charts->addWidget(chartCard(&_statsGroupChart, &_statsGroupTitle).first, 2);
    layout->addLayout(charts, 3);

    _statsTopTitle = lookLabel(page, "h2");
    layout->addWidget(_statsTopTitle);
    _statsTopTable = new QTableWidget(0, 5, page);
    readOnlyTable(_statsTopTable);
    _statsTopTable->setSelectionMode(QAbstractItemView::SingleSelection);
    _statsTopTable->setMinimumHeight(100);
    _statsTopTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    layout->addWidget(_statsTopTable, 2);
    _historyPages->addWidget(page);
}

void MainWindow::_buildHistoryResume()
{
    using queueicons::Glyph;
    auto *page = new QWidget(_historyPages);
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(10);

    auto *note = new QFrame(page);
    uitheme::setLook(note, "note");
    auto *noteLayout = new QVBoxLayout(note);
    noteLayout->setContentsMargins(14, 8, 14, 8);
    _resumeDetailInfo = new QLabel(note);
    _resumeDetailInfo->setWordWrap(true);
    _resumeDetailInfo->setTextFormat(Qt::RichText);
    noteLayout->addWidget(_resumeDetailInfo);
    layout->addWidget(note);

    _resumeResumeBtn = new QPushButton(page);
    uitheme::setLook(_resumeResumeBtn, "primary");
    _resumeAbandonBtn = actionButton(page, Glyph::Stop);
    _resumePurgeBtn = actionButton(page, Glyph::Cross);
    _resumeIgnoreBtn = actionButton(page, Glyph::Hold);
    _resumeDeleteBtn = actionButton(page, Glyph::Trash, "danger");
    auto *actions = new QHBoxLayout;
    actions->setSpacing(4);
    for (QPushButton *button : { _resumeResumeBtn,
                                 _resumeAbandonBtn,
                                 _resumePurgeBtn,
                                 _resumeIgnoreBtn,
                                 _resumeDeleteBtn }) {
        button->setEnabled(false);
        actions->addWidget(button);
    }
    actions->insertSpacing(1, 8);
    actions->addStretch(1);
    layout->addLayout(actions);

    _resumeTable = new QTableWidget(0, 6, page);
    readOnlyTable(_resumeTable);
    _resumeTable->setSelectionMode(QAbstractItemView::MultiSelection);
    _resumeTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    layout->addWidget(_resumeTable, 1);
    _historyPages->addWidget(page);
}

void MainWindow::_connectHistoryControls()
{
    const auto readAgain = [this] {
        _historyPageOffset = 0;
        _refreshHistoryViews();
    };
    connect(_histRefreshBtn, &QPushButton::clicked, this, &MainWindow::_onHistoryRefresh);
    connect(_historyTabs, &QTabBar::currentChanged, this, [this](int tab) {
        _historyPages->setCurrentIndex(tab);
        _historySearchEdit->setVisible(tab == 0);
        _histExportCsvBtn->setVisible(tab == 0);
        _refreshHistoryIfStale();
    });
    connect(_histExportCsvBtn, &QPushButton::clicked, this, &MainWindow::_onHistoryExportCsv);

    auto *typing = new QTimer(this);
    typing->setSingleShot(true);
    typing->setInterval(kHistorySearchDelayMs);
    connect(typing, &QTimer::timeout, this, readAgain);
    for (const QLineEdit *edit : { _historySearchEdit, _historyGroupEdit })
        connect(edit, &QLineEdit::textChanged, typing, qOverload<>(&QTimer::start));
    auto *find = new QShortcut(QKeySequence::Find, _historyTabs->parentWidget());
    find->setContext(Qt::WidgetWithChildrenShortcut);
    connect(find, &QShortcut::activated, this, [this] {
        _historyTabs->setCurrentIndex(0);
        _historySearchEdit->setFocus(Qt::ShortcutFocusReason);
        _historySearchEdit->selectAll();
    });
    connect(_historyStatusFilter, &QComboBox::currentIndexChanged, this, readAgain);
    connect(_historyPeriodFilter, &QComboBox::currentIndexChanged, this, [this, readAgain](int at) {
        _historyDates->setVisible(at == ChosenDates);
        readAgain();
    });
    for (const QPushButton *chip : { _historyPassFilter, _historyErrorsFilter })
        connect(chip, &QPushButton::toggled, this, readAgain);
    for (const QDateEdit *date : { _historyDateFrom, _historyDateTo })
        connect(date, &QDateEdit::dateChanged, this, readAgain);
    connect(_histClearBtn, &QPushButton::clicked, this, [this, readAgain] {
        const QList<QObject *> filters = { _historySearchEdit,   _historyStatusFilter,
                                           _historyPassFilter,   _historyErrorsFilter,
                                           _historyPeriodFilter, _historyGroupEdit };
        for (QObject *filter : filters) // one read for them all
            filter->blockSignals(true);
        _historySearchEdit->clear();
        _historyStatusFilter->setCurrentIndex(0);
        _historyPassFilter->setChecked(false);
        _historyErrorsFilter->setChecked(false);
        _historyPeriodFilter->setCurrentIndex(AnyDate);
        _historyGroupEdit->clear();
        for (QObject *filter : filters)
            filter->blockSignals(false);
        _historyDates->hide();
        readAgain();
    });
    connect(_histPrevPageBtn, &QPushButton::clicked, this, &MainWindow::_onHistoryPreviousPage);
    connect(_histNextPageBtn, &QPushButton::clicked, this, &MainWindow::_onHistoryNextPage);
    connect(_historyTable, &QTableWidget::currentCellChanged, this, [this](int row, int, int, int) {
        _onHistoryRowSelected(row);
    });
    _connectHistoryActions();
}

void MainWindow::_connectHistoryActions()
{
    connect(_histRegenNzbBtn, &QPushButton::clicked, this, &MainWindow::_onHistoryRegenNzb);
    connect(_histExportInfoBtn, &QPushButton::clicked, this, &MainWindow::_onHistoryExportInfo);
    connect(_histCopyPassBtn, &QPushButton::clicked, this, &MainWindow::_onHistoryCopyPassword);
    connect(_histPurgePassBtn, &QPushButton::clicked, this, &MainWindow::_onHistoryPurgePassword);
    connect(_histDeleteBtn, &QPushButton::clicked, this, &MainWindow::_onHistoryDeleteEntry);
    // Del key triggers the delete button, but only while the history table has
    // focus (so it never fires from the resume tab or a text field).
    auto *remove = new QShortcut(QKeySequence::Delete, _historyTable);
    remove->setContext(Qt::WidgetShortcut);
    connect(remove, &QShortcut::activated, this, &MainWindow::_onHistoryDeleteEntry);
    connect(_histOpenNzbBtn, &QPushButton::clicked, this, &MainWindow::_onHistoryOpenNzb);
    connect(_historyTable,
            &QTableWidget::customContextMenuRequested,
            this,
            &MainWindow::_onHistoryContextMenu);
    connect(_statsPeriodFilter,
            &QComboBox::currentIndexChanged,
            this,
            &MainWindow::_onStatsRefresh);
    connect(_statsGroupFilter, &QComboBox::currentIndexChanged, this, &MainWindow::_onStatsRefresh);
    connect(_resumeTable,
            &QTableWidget::itemSelectionChanged,
            this,
            &MainWindow::_onResumeSelectionChanged);
    connect(_resumeResumeBtn, &QPushButton::clicked, this, &MainWindow::_onResumePost);
    connect(_resumeAbandonBtn, &QPushButton::clicked, this, &MainWindow::_onResumeAbandon);
    connect(_resumePurgeBtn, &QPushButton::clicked, this, &MainWindow::_onResumePurge);
    connect(_resumeIgnoreBtn, &QPushButton::clicked, this, &MainWindow::_onResumeIgnore);
    connect(_resumeDeleteBtn, &QPushButton::clicked, this, &MainWindow::_onResumeDeleteEntries);
}

void MainWindow::_retranslateHistoryTab()
{
    if (!_historyTabs)
        return;
    _historyTitle->setText(tr("History"));
    _historyTabs->setTabText(0, tr("Posts"));
    _historyTabs->setTabText(1, tr("Stats"));
    _sayResumable(_resumeTable->rowCount());
    _historySearchEdit->setPlaceholderText(tr("Search  (Ctrl+F)"));
    _historySearchEdit->setAccessibleName(_historySearchEdit->placeholderText());
    _historySearchEdit->setToolTip(tr("In the names, the NZB files and the archives"));
    _histRefreshBtn->setText(tr("Refresh"));
    _histExportCsvBtn->setText(tr("Export CSV\u2026"));
    _historyStatusFilter->setItemText(0, tr("All the states"));
    _historyStatusFilter->setAccessibleName(tr("State"));
    for (int at = 1; at < _historyStatusFilter->count(); ++at)
        _historyStatusFilter->setItemText(at,
                                          stateWords(
                                              _historyStatusFilter->itemData(at).toString()));
    _historyPeriodFilter->setAccessibleName(tr("Dates"));
    _historyPeriodFilter->setItemText(AnyDate, tr("All the dates"));
    _historyPeriodFilter->setItemText(LastWeek, tr("Last 7 days"));
    _historyPeriodFilter->setItemText(LastMonth, tr("Last 30 days"));
    _historyPeriodFilter->setItemText(ThisYear, tr("This year"));
    _historyPeriodFilter->setItemText(ChosenDates, tr("Between two dates\u2026"));
    _histFromLabel->setText(tr("From:"));
    _histToLabel->setText(tr("To:"));
    _historyDateFrom->setAccessibleName(_histFromLabel->text());
    _historyDateTo->setAccessibleName(_histToLabel->text());
    _historyGroupEdit->setPlaceholderText(tr("Group"));
    _historyGroupEdit->setAccessibleName(tr("Group"));
    _historyTable->setAccessibleName(tr("Posts"));
    _historyPassFilter->setText(tr("With a password"));
    _historyErrorsFilter->setText(tr("With errors"));
    _histClearBtn->setText(tr("Reset"));
    _histClearBtn->setToolTip(tr("Clear all filters"));
    _histPrevPageBtn->setText(tr("Previous"));
    _histNextPageBtn->setText(tr("Next"));
    _historyTable->setHorizontalHeaderLabels({ tr("Date"),
                                               tr("Post"),
                                               tr("State"),
                                               tr("Size"),
                                               tr("Speed"),
                                               tr("Files"),
                                               tr("Articles"),
                                               tr("Errors"),
                                               tr("Groups"),
                                               tr("Password"),
                                               tr("NZB path") });
    alignFigures(_historyTable, { 3, 4, 5, 6, 7 });
    _retranslateHistoryDetail();
    _retranslateHistoryStats();
    _retranslateHistoryResume();
}

void MainWindow::_retranslateHistoryDetail()
{
    _histRegenNzbBtn->setText(tr("Regenerate NZB\u2026"));
    _histExportInfoBtn->setText(tr("Export info file\u2026"));
    _histOpenNzbBtn->setText(tr("Open the folder"));
    _histOpenNzbBtn->setToolTip(tr("Open NZB location"));
    _histDeleteBtn->setText(tr("Delete"));
    _histDeleteBtn->setToolTip(tr("Remove the selected posts from the history"));
    const std::initializer_list<std::pair<QPushButton *, QString>> tips = {
        { _histShowPassBtn, tr("Show the password") },
        { _histCopyPassBtn, tr("Copy password") },
        { _histPurgePassBtn, tr("Purge password") },
    };
    for (const auto &[button, tip] : tips) {
        button->setToolTip(tip);
        button->setAccessibleName(tip);
    }
    _histPassLabel->setText(tr("Password"));
    _historyPassword->setAccessibleName(_histPassLabel->text());
    _histNzbLabel->setText(tr("NZB"));
    _histGroupLabel->setText(tr("Groups"));
    _histArchiveLabel->setText(tr("Archive"));
    _histContentLabel->setText(tr("Content"));
    if (_selectedHistoryId)
        _onHistoryRowSelected(_historyTable->currentRow());
    else
        _clearHistoryDetails(tr("Select a post to see its details."));
}

void MainWindow::_retranslateHistoryStats()
{
    _statsPeriodFilter->setAccessibleName(tr("Period"));
    _statsPeriodFilter->setItemText(0, tr("Last 7 days"));
    _statsPeriodFilter->setItemText(1, tr("Last 30 days"));
    _statsPeriodFilter->setItemText(2, tr("Last 90 days"));
    _statsPeriodFilter->setItemText(3, tr("This year"));
    _statsPeriodFilter->setItemText(4, tr("All time"));
    _statsGroupFilter->setAccessibleName(tr("Group"));
    _statsGroupFilter->setItemText(0, tr("All groups"));
    _statsFigures[0].name->setText(tr("Volume posted"));
    _statsFigures[1].name->setText(tr("Average speed"));
    _statsFigures[2].name->setText(tr("Success rate"));
    _statsTimelineTitle->setText(tr("Volume and failures per day"));
    _statsGroupTitle->setText(tr("Posts by newsgroup"));
    _statsTopTitle->setText(tr("Top posts"));
    _statsTopTable->setHorizontalHeaderLabels(
        { tr("Post"), tr("Date"), tr("Size"), tr("State"), tr("Groups") });
    alignFigures(_statsTopTable, { 2 });
}

void MainWindow::_retranslateHistoryResume()
{
    _resumeTable->setHorizontalHeaderLabels(
        { tr("Post"), tr("State"), tr("Posted"), tr("To repost"), tr("Unknown"), tr("Reason") });
    alignFigures(_resumeTable, { 2, 3, 4 });
    _resumeResumeBtn->setText(tr("Resume the post"));
    _resumeResumeBtn->setToolTip(tr("Resume posting the selected post(s) from where they stopped"));
    _resumeAbandonBtn->setText(tr("Abandon"));
    _resumeAbandonBtn->setToolTip(tr("Mark selected post(s) as abandoned (keep history entry)"));
    _resumePurgeBtn->setText(tr("Purge resume data"));
    _resumePurgeBtn->setToolTip(tr("Delete the technical resume data for selected post(s)"));
    _resumeIgnoreBtn->setText(tr("Ignore (session)"));
    _resumeIgnoreBtn->setToolTip(tr("Hide selected post(s) from this view for this session"));
    _resumeDeleteBtn->setText(tr("Delete"));
    _resumeDeleteBtn->setToolTip(
        tr("Permanently delete selected post(s) from the history database"));
    _onResumeSelectionChanged();
}

void MainWindow::_sayResumable(int posts)
{
    _historyTabs->setTabText(2, posts > 0 ? tr("Resume (%1)").arg(posts) : tr("Resume"));
}

PostHistoryStore::ListFilter MainWindow::_historyFilter() const
{
    PostHistoryStore::ListFilter filter;
    filter.status = _historyStatusFilter->currentData().toString();
    filter.search = _historySearchEdit->text().trimmed();
    filter.onlyWithPassword = _historyPassFilter->isChecked();
    filter.onlyWithErrors = _historyErrorsFilter->isChecked();
    filter.group = _historyGroupEdit->text().trimmed();
    const QDate today = QDate::currentDate();
    switch (_historyPeriodFilter->currentIndex()) {
    case LastWeek: filter.dateFrom = today.addDays(-6).toString(Qt::ISODate); break;
    case LastMonth: filter.dateFrom = today.addDays(-29).toString(Qt::ISODate); break;
    case ThisYear: filter.dateFrom = QDate(today.year(), 1, 1).toString(Qt::ISODate); break;
    case ChosenDates:
        filter.dateFrom = _historyDateFrom->date().toString(Qt::ISODate);
        filter.dateTo = _historyDateTo->date().toString(Qt::ISODate);
        break;
    default: break;
    }
    filter.limit = sHistoryPageSize;
    filter.offset = _historyPageOffset;
    return filter;
}

void MainWindow::_refreshHistoryViews(bool rewindEmptyPage)
{
    PostHistoryService *history = _ngPost ? _ngPost->historyService() : nullptr;
    if (!history || !_historyTable)
        return;
    _historyStale = false; // what leaves the queue from now on marks it again
    _historyPageOffset = qMax(0, _historyPageOffset);
    const PostHistoryStore::ListFilter filter = _historyFilter();
    _histClearBtn->setVisible(!filter.status.isEmpty() || !filter.search.isEmpty()
                              || !filter.group.isEmpty() || !filter.dateFrom.isEmpty()
                              || filter.onlyWithPassword || filter.onlyWithErrors);
    const int generation = ++_historyRefreshGeneration;
    history->requestHistorySnapshot(filter,
                                    _ignoredResumeIds,
                                    this,
                                    [this, generation, rewindEmptyPage](
                                        const PostHistoryService::HistorySnapshot &snapshot) {
        if (generation != _historyRefreshGeneration)
            return;
        if (!snapshot.error.isEmpty()) {
            statusBar()->showMessage(tr("History refresh failed: %1").arg(snapshot.error), 6000);
            _historyStale = true; // still to read: tried again when shown (review 130.3)
            return;
        }
        if (rewindEmptyPage && snapshot.posts.isEmpty() && snapshot.hasPreviousPage) {
            _historyPageOffset = qMax(0, _historyPageOffset - sHistoryPageSize);
            _refreshHistoryViews();
            return;
        }
        const qint64 selected = _selectedHistoryId;
        {
            // The same cell kept would be a row selected without its details.
            const QSignalBlocker blocker(_historyTable);
            _historyTable->setCurrentCell(-1, -1);
            _showHistoryPosts(snapshot);
        }
        _showResumePosts(snapshot);
        _selectedHistoryId = 0;
        _clearHistoryDetails(snapshot.posts.isEmpty() ? tr("No post here yet, or none like this.")
                                                      : tr("Select a post to see its details."));
        _onResumeSelectionChanged();
        _selectHistoryPost(selected);
    });

    _onStatsRefresh();
}

void MainWindow::_selectHistoryPost(qint64 postId)
{
    for (int row = 0; postId && row < _historyTable->rowCount(); ++row) {
        const QTableWidgetItem *item = _historyTable->item(row, 0);
        if (item && item->data(Qt::UserRole).toLongLong() == postId)
            return _historyTable->setCurrentCell(row, 0); // its details are read again
    }
}

void MainWindow::_showHistoryPosts(const PostHistoryService::HistorySnapshot &snapshot)
{
    _historyTable->setSortingEnabled(false);
    const QList<PostHistoryStore::PostSummary> &posts = snapshot.posts;
    _historyTable->setRowCount(static_cast<int>(posts.size()));
    const uitheme::Colors &colors = uitheme::colors();
    for (int row = 0; row < posts.size(); ++row) {
        const PostHistoryStore::PostSummary &post = posts.at(row);
        const auto text = [](const QString &said) { return new HistoryCell(said); };
        auto *failed = numberCell(QString::number(post.nbFailedArticles), post.nbFailedArticles);
        failed->setForeground(post.nbFailedArticles > 0 ? colors.bad : colors.mute);
        auto *password = text(post.hasPassword ? QString() : QStringLiteral("\u2014"));
        password->setForeground(colors.mute);
        if (post.hasPassword) {
            password->setIcon(queueicons::inkIcon(queueicons::Glyph::Lock));
            password->setToolTip(post.passwordStored ? tr("Its password is kept")
                                                     : tr("Its password was not kept"));
        }
        password->setData(kSortRole, post.hasPassword ? 1 : 0);
        const std::array<QTableWidgetItem *, 11> cells = {
            dateCell(post.createdAt),
            text(post.nzbName),
            stateCell(post.status),
            numberCell(sizeText(post.sizeBytes), static_cast<double>(post.sizeBytes)),
            numberCell(orDash(speedWords(post.avgSpeed)), speedValue(post.avgSpeed).value_or(0)),
            numberCell(QString::number(post.nbFiles), post.nbFiles),
            numberCell(QString::number(post.nbArticles), post.nbArticles),
            failed,
            text(post.groups),
            password,
            text(QDir::toNativeSeparators(post.nzbPath)),
        };
        for (int column = 0; column < static_cast<int>(cells.size()); ++column) {
            QTableWidgetItem *cell = cells.at(static_cast<size_t>(column));
            cell->setData(Qt::UserRole, post.id);
            _historyTable->setItem(row, column, cell);
        }
        cells[1]->setToolTip(post.nzbName);
        cells[8]->setForeground(colors.mute);
    }
    _fitHistoryColumns(true);
    _historyTable->setSortingEnabled(true);
    _histPrevPageBtn->setEnabled(snapshot.hasPreviousPage);
    _histNextPageBtn->setEnabled(snapshot.hasNextPage);
    _histPrevPageBtn->setVisible(snapshot.hasPreviousPage || snapshot.hasNextPage);
    _histNextPageBtn->setVisible(snapshot.hasPreviousPage || snapshot.hasNextPage);
    _histPageLabel->setText(posts.isEmpty() ? tr("No entries")
                                            : tr("Entries %1-%2")
                                                  .arg(snapshot.pageOffset + 1)
                                                  .arg(snapshot.pageOffset + posts.size()));
}

void MainWindow::_showResumePosts(const PostHistoryService::HistorySnapshot &snapshot)
{
    // Nothing left to send but its NZB: the queue engine's alone (C6.5d).
    QList<PostHistoryService::ResumeRow> rows;
    for (const PostHistoryService::ResumeRow &resume : snapshot.resumeRows)
        if (_ngPost->queueEngineEnabled() || resume.state != QLatin1String("finalization_only"))
            rows << resume;
    const QSignalBlocker blocker(_resumeTable); // its selection is told at the end
    _resumeTable->clearSelection();
    _resumeTable->setRowCount(static_cast<int>(rows.size()));
    for (int row = 0; row < rows.size(); ++row) {
        const PostHistoryService::ResumeRow &resume = rows.at(row);
        const int again = resume.pendingArticles + resume.failedArticles;
        int column = 0;
        const auto put = [&](QTableWidgetItem *cell) {
            cell->setData(Qt::UserRole, resume.postId);
            _resumeTable->setItem(row, column++, cell);
        };
        put(new HistoryCell(resume.name));
        put(stateCell(resume.state));
        put(numberCell(QString::number(resume.postedArticles), resume.postedArticles));
        put(numberCell(QString::number(again), again));
        put(numberCell(QString::number(resume.unknownArticles), resume.unknownArticles));
        put(new HistoryCell(resume.reason));
    }
    _resumeTable->resizeColumnsToContents();
    _resumeTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    _sayResumable(static_cast<int>(rows.size()));
    _onResumeSelectionChanged();
}

void MainWindow::_onHistoryHeaderContextMenu(const QPoint &pos)
{
    if (!_historyTable || !_ngPost)
        return;
    const auto shutdownHold = _ngPost->holdShutdown(); // through the menu (review 132.1)

    QHeaderView *header = _historyTable->horizontalHeader();
    QMenu menu(this);
    for (int column = 0; column < header->count(); ++column) {
        if (column == kHistoryNameColumn)
            continue;
        QAction *shown = menu.addAction(_historyTable->horizontalHeaderItem(column)->text());
        shown->setCheckable(true);
        shown->setChecked(!header->isSectionHidden(column));
        connect(shown, &QAction::toggled, this, [this, header, column](bool on) {
            _resizingHistoryColumns = true; // not a drag
            header->setSectionHidden(column, !on);
            _resizingHistoryColumns = false;
            _fitHistoryColumns(true);
            _saveHistoryColumns();
        });
    }
    menu.addSeparator();
    QAction *reset = menu.addAction(tr("Reset the columns"));
    if (menu.exec(header->mapToGlobal(pos)) == reset)
        _resetHistoryColumns();
}

void MainWindow::_clearHistoryDetails(const QString &why)
{
    _historyDetailNone->setText(why);
    _historyDetail->setCurrentIndex(0);
    _lockHistoryDetails();
}

void MainWindow::_lockHistoryDetails()
{
    _historyPassword->clear();
    _histShowPassBtn->setChecked(false);
    for (QPushButton *button : { _histRegenNzbBtn,
                                 _histExportInfoBtn,
                                 _histCopyPassBtn,
                                 _histShowPassBtn,
                                 _histPurgePassBtn,
                                 _histOpenNzbBtn,
                                 _histDeleteBtn })
        button->setEnabled(false);
}

void MainWindow::_onHistoryRowSelected(int row)
{
    const QTableWidgetItem *item = row < 0 ? nullptr : _historyTable->item(row, 0);
    if (!item) {
        _selectedHistoryId = 0;
        _clearHistoryDetails(tr("Select a post to see its details."));
        return;
    }
    _selectedHistoryId = item->data(Qt::UserRole).toLongLong();

    PostHistoryService *history = _ngPost ? _ngPost->historyService() : nullptr;
    if (!history || !_selectedHistoryId)
        return;
    // Until they are read, those of the post before: nothing of it may be done.
    _lockHistoryDetails();
    const qint64 requestedId = _selectedHistoryId;
    history->requestPostDetails(requestedId,
                                this,
                                [this, requestedId](bool ok,
                                                    const PostHistoryStore::PostDetails &details,
                                                    const QString &err) {
        if (requestedId != _selectedHistoryId)
            return;
        if (ok)
            _showHistoryDetails(details);
        else
            _clearHistoryDetails(tr("Could not load details: %1").arg(err));
    });
}

void MainWindow::_showHistoryDetails(const PostHistoryStore::PostDetails &details)
{
    const PostHistoryStore::PostSummary &post = details.post;
    // Left to the newer ngPost that marked it: shown, nothing done with it here.
    const bool own = !post.foreign;
    _historyDetailName->setText(post.nzbName);
    _historyDetailName->setToolTip(post.nzbName);
    _historyDetailState->setText(
        QStringLiteral("<span style='color:%1'>%2</span>")
            .arg(stateInk(post.status).name(), stateWords(post.status).toHtmlEscaped()));
    QStringList meta = { dateText(post.createdAt), sizeText(post.sizeBytes) };
    if (!post.avgSpeed.isEmpty())
        meta << speedWords(post.avgSpeed);
    if (!post.finishedAt.isEmpty())
        meta << tr("finished %1").arg(dateText(post.finishedAt));
    if (!own)
        meta.prepend(_newerPostNote());
    _historyDetailMeta->setText(meta.join(QStringLiteral(" \u00b7 ")));

    _historyNzbPath->setText(orDash(QDir::toNativeSeparators(details.nzbPath)));
    _historyGroups->setText(orDash(post.groups));
    _historyArchive->setText(orDash(details.rarName));
    _historyContent->setText(tr("%n file(s)", nullptr, post.nbFiles) + QStringLiteral(" \u00b7 ")
                             + tr("%n article(s)", nullptr, post.nbArticles)
                             + QStringLiteral(" \u00b7 ")
                             + tr("%n failed", nullptr, post.nbFailedArticles));

    const bool stored = post.hasPassword && post.passwordStored;
    _histShowPassBtn->setChecked(false);
    _historyPassword->setText(own && stored ? details.rarPass : QString());
    _historyPassword->setPlaceholderText(!post.hasPassword ? tr("None")
                                             : stored      ? QString()
                                                           : tr("Not kept"));
    _histOriginLabel->setVisible(post.hasPassword);
    _historyPassInfo->setVisible(post.hasPassword);
    _histOriginLabel->setText(tr("Its origin"));
    _historyPassInfo->setText(orDash(details.passwordOrigin));

    QString files;
    for (const PostHistoryStore::FileSummary &file : details.files)
        files += QStringLiteral("<tr><td>%1</td><td align='right'>&nbsp;&nbsp;%2</td>"
                                "<td>&nbsp;&nbsp;<span style='color:%3'>%4</span></td></tr>")
                     .arg((file.postedName.isEmpty() ? file.originalPath : file.postedName)
                              .toHtmlEscaped(),
                          sizeText(file.sizeBytes),
                          stateInk(file.status).name(),
                          stateWords(file.status).toHtmlEscaped());
    _historyDetailInfo->setText(
        files.isEmpty() ? QString()
                        : QStringLiteral("<table cellspacing='2'>%1</table>").arg(files));

    for (QPushButton *button : { _histRegenNzbBtn, _histExportInfoBtn, _histDeleteBtn })
        button->setEnabled(own);
    for (QPushButton *button : { _histCopyPassBtn, _histShowPassBtn, _histPurgePassBtn })
        button->setEnabled(own && stored);
    _histOpenNzbBtn->setEnabled(own && !details.nzbPath.isEmpty());
    _historyDetail->setCurrentIndex(1);
}

void MainWindow::_onStatsRefresh()
{
    PostHistoryService *history = _ngPost ? _ngPost->historyService() : nullptr;
    if (!history || !_statsPeriodFilter)
        return;
    const QDate today = QDate::currentDate();
    QDate from;
    switch (_statsPeriodFilter->currentIndex()) {
    case 0: from = today.addDays(-6); break;
    case 1: from = today.addDays(-29); break;
    case 2: from = today.addDays(-89); break;
    case 3: from = QDate(today.year(), 1, 1); break;
    default: break; // All time
    }
    const QString group = _statsGroupFilter->currentIndex() > 0 ? _statsGroupFilter->currentText()
                                                                : QString();
    history->requestStatsSnapshot(from.isValid() ? from.toString(Qt::ISODate) : QString(),
                                  today.toString(Qt::ISODate),
                                  group,
                                  this,
                                  [this, group](const PostHistoryService::StatsSnapshot &snapshot) {
        if (!snapshot.error.isEmpty()) {
            statusBar()->showMessage(tr("History stats refresh failed: %1").arg(snapshot.error),
                                     6000);
            return;
        }
        const QSignalBlocker blocker(_statsGroupFilter);
        _statsGroupFilter->clear();
        _statsGroupFilter->addItem(tr("All groups"));
        _statsGroupFilter->addItems(snapshot.groups);
        if (!group.isEmpty())
            _statsGroupFilter->setCurrentIndex(qMax(0, _statsGroupFilter->findText(group)));
        _showStatsFigures(snapshot);
        _showStatsCharts(snapshot);
        _showTopPosts(snapshot);
    });
}

void MainWindow::_showStatsFigures(const PostHistoryService::StatsSnapshot &snapshot)
{
    int posts = 0, succeeded = 0, incomplete = 0, measured = 0;
    qint64 bytes = 0;
    double speeds = 0, best = 0;
    for (const PostHistoryStore::DayStats &day : snapshot.days) {
        posts += day.nbPosts;
        succeeded += day.nbSucceeded;
        incomplete += day.nbIncomplete;
        bytes += day.totalBytes;
        if (day.avgSpeedBps > 0) {
            speeds += day.avgSpeedBps * day.nbPosts;
            measured += day.nbPosts;
            best = qMax(best, day.avgSpeedBps);
        }
    }
    const QString none = QStringLiteral("\u2014");
    _statsFigures[0].value->setText(sizeText(bytes));
    _statsFigures[0].note->setText(tr("%n post(s)", nullptr, posts));
    _statsFigures[1].value->setText(measured ? speedWords(speeds / measured) : none);
    _statsFigures[1].note->setText(measured ? tr("best day: %1").arg(speedWords(best)) : QString());
    const int ended = succeeded + incomplete;
    _statsFigures[2].value->setText(
        ended ? tr("%1 %").arg(QLocale().toString(100.0 * succeeded / ended, 'f', 1)) : none);
    _statsFigures[2].note->setText(tr("%n failed", nullptr, incomplete));
}

void MainWindow::_showStatsCharts(const PostHistoryService::StatsSnapshot &snapshot)
{
    const uitheme::Colors &colors = uitheme::colors();
    const auto countAxis =
        [](QChart *chart, Qt::Alignment side, QAbstractBarSeries *series, double most) {
        auto *axis = new QValueAxis(chart);
        axis->setLabelFormat(QStringLiteral("%.0f"));
        axis->setTickCount(4);
        chart->addAxis(axis, side);
        series->attachAxis(axis);
        // Nothing but zeros has no nice numbers: its range would not be one.
        axis->setRange(0, qMax(1.0, most));
        axis->applyNiceNumbers();
        return axis;
    };
    const auto addBars = [](QChart *chart, QAbstractBarSeries *series, QBarSet *set) {
        set->setPen(Qt::NoPen);
        series->append(set);
        chart->addSeries(series);
    };

    // The volume on the left scale; the failures, far smaller numbers, on theirs.
    auto *volume = new QBarSet(tr("Volume (MB)"));
    auto *failed = new QBarSet(tr("Failed articles"));
    volume->setColor(colors.accent);
    failed->setColor(colors.bad);
    int failures = 0, mostFailures = 0;
    double mostVolume = 0;
    for (const PostHistoryStore::DayStats &day : snapshot.days) {
        *volume << static_cast<double>(day.totalBytes) / kMega;
        mostVolume = qMax(mostVolume, static_cast<double>(day.totalBytes) / kMega);
        mostFailures = qMax(mostFailures, day.nbFailed);
        *failed << day.nbFailed;
        failures += day.nbFailed;
    }
    const auto key = [](QBarSet *set) {
        return QStringLiteral("<span style='color:%1'>\u25a0</span> %2")
            .arg(set->color().name(), set->label().toHtmlEscaped());
    };
    _statsTimelineLegend->setText(key(volume) + QStringLiteral(" &nbsp; ") + key(failed));
    clearChart(_statsTimelineChart);
    auto *volumes = new QBarSeries(_statsTimelineChart);
    addBars(_statsTimelineChart, volumes, volume);
    auto *failedBars = new QBarSeries(_statsTimelineChart);
    addBars(_statsTimelineChart, failedBars, failed);
    // A few dates across, all of them readable.
    const int days = static_cast<int>(snapshot.days.size());
    auto *across = new QCategoryAxis(_statsTimelineChart);
    across->setLabelsPosition(QCategoryAxis::AxisLabelsPositionOnValue);
    across->setGridLineVisible(false);
    const int step = qMax(1, (days + 7) / 8);
    for (int day = 0; day < days; day += step)
        across->append(snapshot.days.at(day).date.mid(5), day); // MM-DD
    across->setRange(-0.5, qMax(1, days) - 0.5);
    _statsTimelineChart->addAxis(across, Qt::AlignBottom);
    volumes->attachAxis(across);
    failedBars->attachAxis(across);
    countAxis(_statsTimelineChart, Qt::AlignLeft, volumes, mostVolume);
    QValueAxis *right = countAxis(_statsTimelineChart, Qt::AlignRight, failedBars, mostFailures);
    right->setVisible(failures > 0);
    dressChart(_statsTimelineChart);
    right->setGridLineVisible(false);
    right->setLabelsColor(colors.bad);

    // The names of the groups in full height: one bar under the other.
    clearChart(_statsGroupChart);
    auto *posts = new QBarSet(tr("Posts"));
    posts->setColor(colors.accent);
    QStringList groups;
    int mostPosts = 0;
    for (auto it = snapshot.groupStats.crbegin(); it != snapshot.groupStats.crend(); ++it) {
        *posts << it->nbPosts;
        mostPosts = qMax(mostPosts, it->nbPosts);
        QString name = it->group;
        groups << name.replace(QStringLiteral("alt.binaries."), QStringLiteral("a.b."));
    }
    auto *bars = new QHorizontalBarSeries(_statsGroupChart);
    addBars(_statsGroupChart, bars, posts);
    auto *names = new QBarCategoryAxis(_statsGroupChart);
    names->append(groups);
    names->setGridLineVisible(false);
    _statsGroupChart->addAxis(names, Qt::AlignLeft);
    bars->attachAxis(names);
    countAxis(_statsGroupChart, Qt::AlignBottom, bars, mostPosts);
    dressChart(_statsGroupChart);
}

void MainWindow::_showTopPosts(const PostHistoryService::StatsSnapshot &snapshot)
{
    _statsTopTable->setRowCount(static_cast<int>(snapshot.topPosts.size()));
    for (int row = 0; row < snapshot.topPosts.size(); ++row) {
        const PostHistoryStore::PostSummary &post = snapshot.topPosts.at(row);
        int column = 0;
        const auto put = [&](QTableWidgetItem *cell) {
            _statsTopTable->setItem(row, column++, cell);
        };
        put(new HistoryCell(post.nzbName));
        put(dateCell(post.createdAt));
        put(numberCell(sizeText(post.sizeBytes), static_cast<double>(post.sizeBytes)));
        put(stateCell(post.status));
        put(new HistoryCell(post.groups));
    }
    _statsTopTable->resizeColumnsToContents();
    _statsTopTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
}

void MainWindow::_onResumeSelectionChanged()
{
    const QModelIndexList selected = _resumeTable->selectionModel()->selectedRows();
    for (QPushButton *button : { _resumeResumeBtn,
                                 _resumeAbandonBtn,
                                 _resumePurgeBtn,
                                 _resumeIgnoreBtn,
                                 _resumeDeleteBtn })
        button->setEnabled(!selected.isEmpty());
    const QTableWidgetItem *item = selected.isEmpty()
        ? nullptr
        : _resumeTable->item(selected.first().row(), 0);
    if (!item) {
        _resumeDetailInfo->setText(
            _resumeTable->rowCount()
                ? tr("These posts were interrupted: only their missing articles are sent again. "
                     "Select one to see what is left.")
                : tr("Nothing to resume. A post interrupted before its end comes here, with what "
                     "is left to send."));
        return;
    }
    const qint64 postId = item->data(Qt::UserRole).toLongLong();
    PostHistoryService *history = _ngPost ? _ngPost->historyService() : nullptr;
    if (!postId || !history)
        return;

    PostHistoryService::ResumeRow left;
    QString err;
    history->checkResume(postId, &left, &err);
    // Only its NZB left to publish: the queue engine's alone (lot C6.5).
    const uitheme::Colors &colors = uitheme::colors();
    const bool finalizationOnly = left.state == QLatin1String("finalization_only")
        && _ngPost->queueEngineEnabled();
    const bool resumable = left.state == QLatin1String("resumable");
    const bool partly = left.state == QLatin1String("partial_resumable");
    const QString state = resumable ? tr("Resumable")
        : partly                    ? tr("Partially resumable")
        : finalizationOnly          ? tr("Finalization only")
                                    : tr("Not resumable");
    const QColor ink = resumable ? colors.ok
        : partly                 ? colors.warn
        : finalizationOnly       ? colors.link
                                 : colors.bad;
    _resumeDetailInfo->setText(
        QStringLiteral("<b>%1</b> \u2014 <span style='color:%2'>%3</span> \u00b7 %4%5")
            .arg(item->text().toHtmlEscaped(),
                 ink.name(),
                 state,
                 tr("Posted: %1 · To send: %2 · Failed: %3 · Unknown: %4")
                     .arg(left.postedArticles)
                     .arg(left.pendingArticles)
                     .arg(left.failedArticles)
                     .arg(left.unknownArticles),
                 left.reason.isEmpty() ? QString()
                                       : QStringLiteral("<br/>") + left.reason.toHtmlEscaped()));
}

void MainWindow::_fitHistoryColumns(bool toContents)
{
    // Widths belong to the user from the moment they drag one: a refresh, or a
    // window resize, must not undo what they set.
    if (!_historyTable || _historyColumnsResizedByUser)
        return;

    // sectionResized cannot tell a drag from a resize we asked for, so ours
    // run behind this flag.
    _resizingHistoryColumns = true;
    if (toContents)
        _historyTable->resizeColumnsToContents();

    QHeaderView *header = _historyTable->horizontalHeader();
    int taken = 0;
    for (int col = 0; col < _historyTable->columnCount(); ++col)
        if (col != kHistoryNameColumn)
            taken += header->sectionSize(col);

    // What the other columns leave goes to the name, whether that widens it or
    // narrows it: a window made smaller must take the room back, as it did when
    // the section was a Stretch one. Nothing left at all and the horizontal
    // scroll bar takes over, again as before.
    int const room = _historyTable->viewport()->width() - taken;
    if (room >= header->minimumSectionSize())
        header->resizeSection(kHistoryNameColumn, room);
    _resizingHistoryColumns = false;
}

void MainWindow::_restoreHistoryColumns()
{
    if (!_historyTable)
        return;

    QSettings guiSettings(_guiSettingsFile(), QSettings::IniFormat);
    QByteArray const state = guiSettings.value(kHistoryColumnsKey).toByteArray();
    if (state.isEmpty())
        return;

    // restoreState() resizes sections, which our handler must not read as a
    // drag. It also refuses a state that does not fit the table -- a history
    // written by an ngPost with other columns -- and the widths ngPost computes
    // itself stay in charge, which is exactly the right fallback.
    _resizingHistoryColumns = true;
    bool const restored = _historyTable->horizontalHeader()->restoreState(state);
    _resizingHistoryColumns = false;

    // Restored widths are the user's: ngPost must not size the columns again.
    _historyColumnsResizedByUser = restored;
}

void MainWindow::_saveHistoryColumns()
{
    if (!_historyTable)
        return;

    QSettings guiSettings(_guiSettingsFile(), QSettings::IniFormat);
    guiSettings.setValue(kHistoryColumnsKey, _historyTable->horizontalHeader()->saveState());
    guiSettings.sync();
}

void MainWindow::_resetHistoryColumns()
{
    if (!_historyTable)
        return;

    // Nothing left in the settings to bring the old widths back on the next
    // run, and ngPost sizes the columns again from here on.
    if (_historyColumnsSaveTimer)
        _historyColumnsSaveTimer->stop();
    _historyColumnsResizedByUser = false;
    QHeaderView *header = _historyTable->horizontalHeader();
    _resizingHistoryColumns = true;
    for (int column = 0; column < header->count(); ++column)
        header->setSectionHidden(column,
                                 std::find(kHistoryHiddenColumns.begin(),
                                           kHistoryHiddenColumns.end(),
                                           column)
                                     != kHistoryHiddenColumns.end());
    _resizingHistoryColumns = false;

    QSettings guiSettings(_guiSettingsFile(), QSettings::IniFormat);
    guiSettings.remove(kHistoryColumnsKey);
    guiSettings.sync();

    _fitHistoryColumns(true);
}

void MainWindow::_onHistoryRefresh()
{
    _refreshHistoryViews();
}

void MainWindow::_refreshHistoryIfStale()
{
    // Read again only once shown: a selection being made there is never reset
    // under the user's eyes (review 129.2).
    if (!_historyStale || _ui->postTabWidget->currentIndex() != _fixedTab(FixedTab::History))
        return;
    _refreshHistoryViews();
}

void MainWindow::_onHistoryPreviousPage()
{
    _historyPageOffset = qMax(0, _historyPageOffset - sHistoryPageSize);
    _refreshHistoryViews();
}

void MainWindow::_onHistoryNextPage()
{
    _historyPageOffset += sHistoryPageSize;
    _refreshHistoryViews();
}

QString MainWindow::_newerPostNote()
{
    return tr("Managed by a newer ngPost: read only here");
}

void MainWindow::_onHistoryRegenNzb()
{
    if (!_selectedHistoryId || !_ngPost)
        return;
    const auto shutdownHold = _ngPost->holdShutdown();
    // Read once: a history read during its dialogs may select another row (review 131.1).
    const qint64 postId = _selectedHistoryId;

    PostHistoryService *history = _ngPost->historyService();
    if (!history)
        return;

    PostHistoryStore::PostDetails details;
    QString err;
    if (!history->loadPostDetails(postId, &details, &err))
        return;

    bool includePassword = false;
    if (details.post.hasPassword && details.post.passwordStored) {
        const int res = QMessageBox::question(this,
                                              tr("Include password?"),
                                              tr("This post has a stored password.\n"
                                                 "Include the password in the regenerated NZB?"),
                                              QMessageBox::Yes | QMessageBox::No);
        includePassword = (res == QMessageBox::Yes);
    }

    const QString outPath = QFileDialog::getSaveFileName(this,
                                                         tr("Save regenerated NZB"),
                                                         _ngPost->_nzbPath,
                                                         tr("NZB files (*.nzb)"));
    if (outPath.isEmpty())
        return;

    if (_ngPost->regenerateNzbGui(postId, outPath, includePassword))
        QMessageBox::information(this,
                                 tr("NZB regenerated"),
                                 tr("NZB written to:\n%1").arg(outPath));
    else
        QMessageBox::warning(this,
                             tr("NZB regeneration failed"),
                             tr("Could not regenerate the NZB.\n"
                                "Check that the post has complete article history."));
}

void MainWindow::_onHistoryExportInfo()
{
    if (_selectedHistoryId && _ngPost)
        _exportPostInfo(_selectedHistoryId);
}

void MainWindow::_exportPostInfo(qint64 postId)
{
    // The post read before its dialogs: a history read meanwhile may select
    // another row (review 131.1).
    const auto shutdownHold = _ngPost->holdShutdown();

    // The model can be the configured one, or any file the user picks: it is
    // the index that decides the format, not ngPost.
    QString templatePath = _ngPost->postInfoTemplatePath();
    if (templatePath.isEmpty() || !QFileInfo::exists(templatePath)) {
        QMessageBox::information(
            this,
            tr("Pick a model"),
            tr("A post info file is written from a model you provide: a small text file "
               "where the values are written as __variables__.\n\n"
               "Pick one now, or set POST_INFO_TEMPLATE in your configuration to always "
               "use the same."));
        templatePath = QFileDialog::getOpenFileName(this,
                                                    tr("Post info model"),
                                                    QString(),
                                                    tr("Text files (*.txt *.tpl);;All files (*)"));
        if (templatePath.isEmpty())
            return;
    }

    // Only ask about the password when the model actually asks for it.
    bool includePassword = false;
    QFile tmpl(templatePath);
    if (tmpl.open(QIODevice::ReadOnly)) {
        const QString content = QString::fromUtf8(tmpl.readAll());
        tmpl.close();
        if (content.contains(QStringLiteral("__rarPass__"))) {
            const int res = QMessageBox::question(
                this,
                tr("Include password?"),
                tr("This model writes the archive password into the file.\n"
                   "Include it?"),
                QMessageBox::Yes | QMessageBox::No);
            includePassword = (res == QMessageBox::Yes);
        }
    }

    const QString outPath = QFileDialog::getSaveFileName(this,
                                                         tr("Save post info file"),
                                                         _ngPost->_nzbPath,
                                                         tr("Text files (*.txt);;All files (*)"));
    if (outPath.isEmpty())
        return;

    QString error;
    bool incomplete = false;
    QStringList warnings;
    if (_ngPost->exportPostInfoGui(postId,
                                   templatePath,
                                   outPath,
                                   includePassword,
                                   &error,
                                   &incomplete,
                                   &warnings)) {
        QString msg = tr("Post info file written to:\n%1").arg(outPath);
        if (!warnings.isEmpty())
            msg += QStringLiteral("\n\n") + warnings.join(QStringLiteral("\n"));
        if (incomplete) {
            // Being explicit beats a file that quietly pretends to be complete.
            msg += tr("\n\nThis post was made before ngPost recorded these details, so the "
                      "par2 percentage, the source name and your own information are empty.");
        }
        QMessageBox::information(this, tr("Post info file written"), msg);
    } else {
        QMessageBox::warning(this,
                             tr("Export failed"),
                             error.isEmpty() ? tr("Could not write the post info file.") : error);
    }
}

void MainWindow::_onHistoryExportCsv()
{
    PostHistoryService *history = _ngPost ? _ngPost->historyService() : nullptr;
    if (!history)
        return;
    const auto shutdownHold = _ngPost->holdShutdown();

    const QString path = QFileDialog::getSaveFileName(this,
                                                      tr("Export history as CSV"),
                                                      QString(),
                                                      tr("CSV files (*.csv)"));
    if (path.isEmpty())
        return;

    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text)) {
        QMessageBox::warning(this, tr("Export failed"), tr("Cannot write file:\n%1").arg(path));
        return;
    }
    QTextStream stream(&f);
    QString err;
    if (history->exportCsv(stream, false, &err))
        QMessageBox::information(this, tr("Export done"), tr("History exported to:\n%1").arg(path));
    else
        QMessageBox::warning(this, tr("Export failed"), err);
}

void MainWindow::_onHistoryCopyPassword()
{
    if (!_selectedHistoryId || !_ngPost)
        return;
    PostHistoryService *history = _ngPost->historyService();
    if (!history)
        return;

    PostHistoryStore::PostDetails details;
    QString err;
    if (!history->loadPostDetails(_selectedHistoryId, &details, &err))
        return;
    if (details.rarPass.isEmpty() || details.post.foreign)
        return;

    QApplication::clipboard()->setText(details.rarPass);
    statusBar()->showMessage(tr("Password copied to clipboard."), 4000);
}

void MainWindow::_onHistoryPurgePassword()
{
    if (!_selectedHistoryId || !_ngPost)
        return;
    const auto shutdownHold = _ngPost->holdShutdown();
    // Read before the question: a history read may select another row meanwhile.
    const qint64 postId = _selectedHistoryId;
    const int res = QMessageBox::question(
        this,
        tr("Purge password"),
        tr("Remove the stored password for this post?\n"
           "The history entry is kept; only the password value is erased."),
        QMessageBox::Yes,
        QMessageBox::No);
    if (res != QMessageBox::Yes)
        return;

    PostHistoryService *history = _ngPost->historyService();
    QString err;
    if (!history || !history->purgePassword(postId, &err))
        QMessageBox::warning(this,
                             tr("Error"),
                             err.isEmpty() ? tr("Could not purge password.") : err);
    else
        _refreshHistoryViews();
}

void MainWindow::_onHistoryDeleteEntry()
{
    if (!_historyTable || !_ngPost)
        return;

    // Collect the post id of every selected row (multi-selection), falling back
    // to the current row if the selection model happens to be empty.
    QList<qint64> postIds;
    for (const QModelIndex &idx : _historyTable->selectionModel()->selectedRows()) {
        if (QTableWidgetItem *item = _historyTable->item(idx.row(), 0))
            postIds << item->data(Qt::UserRole).toLongLong();
    }
    if (postIds.isEmpty() && _selectedHistoryId)
        postIds << _selectedHistoryId;
    if (postIds.isEmpty())
        return;
    const auto shutdownHold = _ngPost->holdShutdown(); // review 131.2

    const int res = QMessageBox::question(
        this,
        tr("Delete history entries"),
        tr("Permanently delete %1 selected post(s) from the history?\n"
           "This also removes all associated file and article records.")
            .arg(postIds.size()),
        QMessageBox::Yes,
        QMessageBox::No);
    if (res != QMessageBox::Yes)
        return;

    PostHistoryService *history = _ngPost->historyService();
    if (!history)
        return;

    QString firstError;
    int failures = 0;
    for (const qint64 postId : postIds) {
        QString err;
        if (!history->deletePost(postId, &err)) {
            ++failures;
            if (firstError.isEmpty())
                firstError = err;
        }
    }
    if (failures)
        QMessageBox::warning(this,
                             tr("Error"),
                             firstError.isEmpty()
                                 ? tr("Could not delete %1 of %2 selected entries.")
                                       .arg(failures)
                                       .arg(postIds.size())
                                 : firstError);
    _refreshHistoryViews();
}

void MainWindow::_onHistoryOpenNzb()
{
    if (!_selectedHistoryId || !_ngPost)
        return;
    const auto shutdownHold = _ngPost->holdShutdown();
    PostHistoryService *history = _ngPost->historyService();
    if (!history)
        return;
    PostHistoryStore::PostDetails details;
    QString err;
    if (!history->loadPostDetails(_selectedHistoryId, &details, &err))
        return;
    if (details.nzbPath.isEmpty()) {
        QMessageBox::information(this, tr("No NZB path"), tr("No NZB path stored for this post."));
        return;
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(details.nzbPath).absolutePath()));
}

void MainWindow::_onHistoryResumePost()
{
    if (!_selectedHistoryId)
        return;
    _startResumePost(_selectedHistoryId, true);
}

void MainWindow::_onResumePost()
{
    if (!_resumeTable || !_ngPost)
        return;
    const auto shutdownHold = _ngPost->holdShutdown();
    const QList<qint64> postIds = selectedPostIds(_resumeTable);
    if (postIds.isEmpty())
        return;
    const int res = QMessageBox::question(this,
                                          tr("Resume post(s)"),
                                          tr("Resume posting for %1 selected post(s)?\n"
                                             "Only missing or failed articles will be re-sent.")
                                              .arg(postIds.size()),
                                          QMessageBox::Yes,
                                          QMessageBox::No);
    if (res != QMessageBox::Yes)
        return;
    int failed = 0;
    for (const qint64 postId : postIds)
        if (!_startResumePost(postId, false))
            ++failed;
    if (failed)
        QMessageBox::warning(this,
                             tr("Resume failed"),
                             tr("%1 post(s) could not be resumed.\n"
                                "Source files may be missing.")
                                 .arg(failed));
    _refreshHistoryViews();
}

void MainWindow::_onResumeAbandon()
{
    if (!_resumeTable || !_ngPost)
        return;
    const auto shutdownHold = _ngPost->holdShutdown();
    const QList<qint64> postIds = selectedPostIds(_resumeTable);
    if (postIds.isEmpty())
        return;
    const int res = QMessageBox::question(
        this,
        tr("Abandon post(s)"),
        tr("Mark %1 selected post(s) as abandoned?\n"
           "The history entries are kept but the posts will no longer be offered for resume.")
            .arg(postIds.size()),
        QMessageBox::Yes,
        QMessageBox::No);
    if (res != QMessageBox::Yes)
        return;
    PostHistoryService *history = _ngPost->historyService();
    if (!history)
        return;
    for (const qint64 postId : postIds) {
        QString err;
        history->setPostAbandoned(postId, &err);
    }
    _refreshHistoryViews();
}

void MainWindow::_onResumePurge()
{
    if (!_resumeTable || !_ngPost)
        return;
    const auto shutdownHold = _ngPost->holdShutdown();
    const QList<qint64> postIds = selectedPostIds(_resumeTable);
    if (postIds.isEmpty())
        return;
    const int res = QMessageBox::question(
        this,
        tr("Purge resume data"),
        tr("Delete the technical resume data for %1 selected post(s)?\n"
           "The posts will no longer be resumable but the history entries are kept.")
            .arg(postIds.size()),
        QMessageBox::Yes,
        QMessageBox::No);
    if (res != QMessageBox::Yes)
        return;
    PostHistoryService *history = _ngPost->historyService();
    if (!history)
        return;
    for (const qint64 postId : postIds) {
        QString err;
        history->purgeResumeData(postId, &err);
    }
    _refreshHistoryViews();
}

void MainWindow::_onResumeIgnore()
{
    if (!_resumeTable)
        return;
    for (const qint64 postId : selectedPostIds(_resumeTable))
        _ignoredResumeIds.insert(postId);
    _refreshHistoryViews();
}

void MainWindow::_onResumeDeleteEntries()
{
    if (!_resumeTable || !_ngPost)
        return;
    const auto shutdownHold = _ngPost->holdShutdown();
    const QList<qint64> postIds = selectedPostIds(_resumeTable);
    if (postIds.isEmpty())
        return;
    const int res = QMessageBox::question(
        this,
        tr("Delete history entries"),
        tr("Permanently delete %1 selected post(s) from the history database?\n"
           "This also removes all associated file and article records.")
            .arg(postIds.size()),
        QMessageBox::Yes,
        QMessageBox::No);
    if (res != QMessageBox::Yes)
        return;
    PostHistoryService *history = _ngPost->historyService();
    if (!history)
        return;
    for (const qint64 postId : postIds) {
        QString err;
        history->deletePost(postId, &err);
    }
    _refreshHistoryViews();
}

void MainWindow::_onHistoryContextMenu(const QPoint &pos)
{
    if (!_historyTable || !_ngPost)
        return;
    QTableWidgetItem *clicked = _historyTable->itemAt(pos);
    if (!clicked)
        return;

    const int row = clicked->row();
    QTableWidgetItem *idItem = _historyTable->item(row, 0);
    if (!idItem)
        return;
    _historyTable->setCurrentCell(row, clicked->column());
    _onHistoryRowSelected(row);
    const qint64 postId = idItem->data(Qt::UserRole).toLongLong();
    if (!postId)
        return;

    PostHistoryService *history = _ngPost->historyService();
    if (!history)
        return;
    const auto shutdownHold = _ngPost->holdShutdown();

    PostHistoryStore::PostDetails details;
    QString err;
    if (!history->loadPostDetails(postId, &details, &err))
        return;

    QMenu menu(this);
    QAction *resumeAct = nullptr;
    PostHistoryService::ResumeRow dec;
    if (history->checkResume(postId, &dec, &err))
        resumeAct = menu.addAction(tr("Resume the post"));

    menu.addSeparator(); // not shown when nothing comes before or after it
    // Left to the newer ngPost that marked it.
    const bool own = !details.post.foreign;
    QAction *exportInfoAct = own ? menu.addAction(tr("Export info file\342\200\246")) : nullptr;

    QAction *revealAct = nullptr;
    QAction *copyAct = nullptr;
    if (own && details.post.hasPassword && details.post.passwordStored) {
        menu.addSeparator();
        revealAct = menu.addAction(tr("Reveal password"));
        copyAct = menu.addAction(tr("Copy password"));
    }

    if (menu.actions().isEmpty())
        return;

    const QAction *chosen = menu.exec(_historyTable->viewport()->mapToGlobal(pos));
    if (!chosen)
        return;

    if (chosen == resumeAct) {
        _startResumePost(postId, true);
    } else if (chosen == exportInfoAct) {
        _exportPostInfo(postId); // the row clicked, whatever is selected since
    } else if (chosen == revealAct) {
        QMessageBox box(this);
        box.setWindowTitle(tr("Archive password"));
        box.setText(tr("Password for <b>%1</b>:").arg(details.post.nzbName));
        box.setInformativeText(details.rarPass);
        box.setIcon(QMessageBox::Information);
        box.setStandardButtons(QMessageBox::Ok);
        box.exec();
    } else if (chosen == copyAct) {
        QApplication::clipboard()->setText(details.rarPass);
        statusBar()->showMessage(tr("Password copied to clipboard."), 4000);
    }
}
