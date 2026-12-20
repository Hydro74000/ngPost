//========================================================================
//
// Copyright (C) 2020 Matthieu Bruel <Matthieu.Bruel@gmail.com>
// Copyright (C) 2024-2026 Hydro74000 <acymap@gmail.com>
// This file is a part of ngPost : https://github.com/Hydro74000/ngPost
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 3..
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program. If not, see <http://www.gnu.org/licenses/>
//
//========================================================================

#include "PostingJob.h"
#include "NgPost.h"
#include "NntpConnection.h"
#include "history/PostHistoryService.h"
#include "history/PostHistoryStore.h"
#include "nntp/NntpArticle.h"
#include "nntp/NntpFile.h"
#include "nntp/NntpServerParams.h"
#include "postinfo/PostInfoTemplate.h"
#include "tools/ExternalToolProcess.h"
#include "tools/ExternalToolResolver.h"
#include "tools/PreparedSet.h"
#include "utils/AtomicPublish.h"
#include "utils/NativeFileIdentity.h"
#include "utils/NoReplaceRename.h"
#include "utils/PathHelper.h"
#include "utils/SecretMasker.h"
#ifdef __USE_HMI__
#include "hmi/PostingWidget.h"
#endif
#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QMetaObject>
#include <QStorageInfo>
#include <QMutex>
#include <QProcess>
#include <QRegularExpression>
#include <QTemporaryFile>
#include <QUuid>
#include <QThread>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <system_error>
#include <tuple>
#include <utility>

namespace
{
using ToolState = ExternalToolProcess::State;

bool toolOver(ToolState state)
{
    return state == ToolState::Idle || state == ToolState::StoppedVerified
        || state == ToolState::Exited || state == ToolState::Unproven;
}

//! The progress formats of the tools, each in its own words. rar and 7-Zip
//! redraw it after their backspaces, three characters wide ("  6%", " 57%",
//! "100%"), par2cmdline as "Processing: 57.0%", ParPar as
//! "Calculating :  57.00%". A file name is never one: none follows a
//! backspace, nor starts a line with those words. 7-Zip starts a line with a
//! missing "100% off.txt", and with the first measure of a line: that one is
//! not read, the next redraw is (rar 7.23, 7-Zip 26.02, reviews 152-153).
//! MultiPar (par2j 1.3.3.5, on its output) names each phase as it starts it,
//! "  0.0% : Computing file hash", then redraws its bare percentage, " 23.8%",
//! each one after a carriage return and before the next.
using ProgressFormat = PostingJob::ProgressFormat;

const QRegularExpression *progressPattern(ProgressFormat format)
{
    static const QRegularExpression archiver(QStringLiteral("\\x08(  \\d| \\d\\d|100)%"));
    static const QRegularExpression par2cmdline(
        QStringLiteral("[\\r\\n](?:Processing|Constructing): {0,8}(\\d{1,3})(?:\\.\\d{1,3})?%"));
    static const QRegularExpression parpar(QStringLiteral(
        "[\\r\\n](?:Calculating|Finished) {0,24}: {0,8}(\\d{1,3})(?:\\.\\d{1,3})?%"));
    // Whole once the carriage return after it has come (not taken: it starts
    // the next one): a read cut in it waits for the next one.
    static const QRegularExpression multipar(
        QStringLiteral("[\\r\\n] {0,2}(\\d{1,3})\\.\\d%(?: : ([A-Za-z ]{1,40}))?(?=\\r)"));
    switch (format) {
    case ProgressFormat::Archiver: return &archiver;
    case ProgressFormat::Par2cmdline: return &par2cmdline;
    case ProgressFormat::ParPar: return &parpar;
    case ProgressFormat::MultiPar: return &multipar;
    case ProgressFormat::None: break;
    }
    return nullptr;
}

//! MultiPar's percentage of @p phase as one of the whole run, which never goes
//! back: its file hash then its recovery slices read all of the input, half
//! each, the phases between them take a moment. A phase it is not known by
//! leaves the last one as it was.
int multiParPercent(int &phase, const QString &named, int percent)
{
    static const QStringList phases{ QStringLiteral("Computing file hash"),
                                     QStringLiteral("Making index file"),
                                     QStringLiteral("Constructing recovery file"),
                                     QStringLiteral("Creating recovery slice") };
    if (const qsizetype at = phases.indexOf(named.trimmed()); at >= 0)
        phase = static_cast<int>(at);
    switch (phase) {
    case 0: return percent / 2;
    case 3: return 50 + percent / 2;
    default: return 50;
    }
}

//! The end of a read kept with the next one: longer than any progress, so a
//! percentage cut by a read is read whole, and what two reads bring tells
//! what one read of the same bytes tells.
constexpr qsizetype kProgressCarry = 96;
//! What is kept of what a tool wrote, its end, in whole lines.
constexpr qsizetype kToolKept = qsizetype(16) * 1024;

//! The last percentage @p output tells in @p format, -1 if none; @p carry
//! holds the end of the reads before, a line start before the first, and
//! @p phase MultiPar's phase so far. What the carry holds is read again:
//! a phase named there names it again, in the same order.
int readProgress(ProgressFormat format, QByteArray &carry, int &phase, const QByteArray &output)
{
    const QRegularExpression *pattern = progressPattern(format);
    if (!pattern)
        return -1;
    const QByteArray window = (carry.isEmpty() ? QByteArray("\n") : carry) + output;
    carry = window.right(kProgressCarry);
    int percent = -1;
    for (auto it = pattern->globalMatch(QString::fromLatin1(window)); it.hasNext();) {
        const QRegularExpressionMatch match = it.next();
        const int value = match.captured(1).trimmed().toInt();
        if (value > 100)
            continue;
        percent = format == ProgressFormat::MultiPar
            ? multiParPercent(phase, match.captured(2), value)
            : value;
    }
    return percent;
}

//! @p output added to @p kept, of which only its end stays, in whole lines: a
//! line cut short, with a piece of a secret maybe, never stays. @p cut tells
//! the line a cut left goes on: what follows is skipped up to its end, in the
//! reads after too (review 152.1).
void keepEnd(QByteArray &kept, bool &cut, const QByteArray &output)
{
    const auto isLineEnd = [](char c) { return c == '\n' || c == '\r'; };
    QByteArrayView rest(output);
    if (cut) {
        const auto lineEnd = std::find_if(rest.cbegin(), rest.cend(), isLineEnd);
        if (lineEnd == rest.cend())
            return;
        rest = rest.sliced(lineEnd - rest.cbegin() + 1);
        cut = false;
    }
    kept += rest;
    if (kept.size() <= kToolKept)
        return;
    kept = kept.right(kToolKept);
    const auto lineEnd = std::find_if(kept.cbegin(), kept.cend(), isLineEnd);
    cut = lineEnd == kept.cend();
    kept = cut ? QByteArray() : kept.mid(lineEnd - kept.cbegin() + 1);
}

//! What a tool printed, as a terminal shows it, line by line, without
//! ParPar's progress if it is @p parpar (another tool's line in those words
//! is one of its words, review 152.3): every secret of @p args masked first,
//! before a backspace could leave a piece of one.
QStringList shownLines(const QByteArray &printed, const QStringList &args, bool parpar)
{
    QString shown;
    for (const QChar c : SecretMasker::maskedText(QString::fromLocal8Bit(printed), args)) {
        if (c != QLatin1Char('\b'))
            shown += c;
        else if (!shown.isEmpty() && shown.back() != QLatin1Char('\n')
                 && shown.back() != QLatin1Char('\r'))
            shown.chop(1);
    }
    static const QRegularExpression lineEnd(QStringLiteral("[\\r\\n]"));
    static const QRegularExpression parparProgress(
        QStringLiteral("^(?:Calculating|Finished) *: *\\d{1,3}(?:\\.\\d+)?%$"));
    QStringList lines;
    for (const QString &raw : shown.split(lineEnd, Qt::SkipEmptyParts)) {
        const QString line = raw.simplified();
        if (!line.isEmpty() && !(parpar && parparProgress.match(line).hasMatch()))
            lines << line;
    }
    return lines;
}

//! The last words of @p lines: the last one, and the one before when both
//! fit. The last goes first: the cause is there, after a long path maybe.
QString lastWords(const QStringList &lines)
{
    if (lines.isEmpty())
        return {};
    constexpr qsizetype kMax = 300;
    const QString &last = lines.last();
    if (last.size() > kMax)
        return QStringLiteral("...") + last.right(kMax - 3);
    const QString both = lines.size() > 1
        ? lines.at(lines.size() - 2) + QStringLiteral(" / ") + last
        : last;
    return both.size() > kMax ? last : both;
}

//! How and where @p tool ("rar", "7zip", "par2cmdline", "parpar", "multipar")
//! prints its progress, as @p args chose: rar on its output, on its error
//! output if told -ierr; 7-Zip as its last -bsp switch says; par2cmdline and
//! MultiPar on their output;
//! ParPar on its error output unless told --progress stdout or none. Only
//! that stream is read: 7-Zip names a missing "50% off.txt" on both (152.2).
std::pair<ProgressFormat, bool> progressSource(const QString &tool, const QStringList &args)
{
    const auto is = [](const QString &arg, const char *word) {
        return arg.compare(QLatin1String(word), Qt::CaseInsensitive) == 0; // as they read it
    };
    if (tool == QLatin1String("rar"))
        return { ProgressFormat::Archiver,
                 std::any_of(args.cbegin(), args.cend(), [&](const QString &arg) {
            return is(arg, "-ierr");
        }) };
    if (tool == QLatin1String("7zip")) {
        std::pair<ProgressFormat, bool> source{ ProgressFormat::Archiver, false };
        for (const QString &arg : args) {
            if (is(arg, "-bsp0"))
                source = { ProgressFormat::None, false };
            else if (is(arg, "-bsp1") || is(arg, "-bsp2"))
                source = { ProgressFormat::Archiver, is(arg, "-bsp2") };
        }
        return source;
    }
    if (tool == QLatin1String("par2cmdline"))
        return { ProgressFormat::Par2cmdline, false };
    if (tool == QLatin1String("multipar"))
        return { ProgressFormat::MultiPar, false };
    if (tool != QLatin1String("parpar"))
        return { ProgressFormat::None, false };
    QString stream = QStringLiteral("stderr");
    for (qsizetype i = 0; i < args.size(); ++i) {
        if (args.at(i) == QLatin1String("--progress") && i + 1 < args.size())
            stream = args.at(i + 1);
        else if (args.at(i).startsWith(QLatin1String("--progress=")))
            stream = args.at(i).mid(11);
    }
    if (stream == QLatin1String("none"))
        return { ProgressFormat::None, false };
    return { ProgressFormat::ParPar, stream != QLatin1String("stdout") };
}

//! The name progressSource() knows @p tool by, "" for one without progress.
QString par2ToolName(par2::Tool tool)
{
    switch (tool) {
    case par2::Tool::ParPar: return QStringLiteral("parpar");
    case par2::Tool::Par2cmdline: return QStringLiteral("par2cmdline");
    case par2::Tool::MultiPar: return QStringLiteral("multipar");
    case par2::Tool::Auto: break;
    }
    return {};
}

//! 7-Zip prints its progress, read for the queue, only on a terminal unless
//! told: -bsp1, when its arguments choose no stream for it.
void askProgress(QStringList &args)
{
    const auto chosen = [](const QString &arg) {
        return arg.startsWith(QLatin1String("-bsp"), Qt::CaseInsensitive); // as 7-Zip reads it
    };
    if (std::none_of(args.cbegin(), args.cend(), chosen))
        args << QStringLiteral("-bsp1");
}

} // namespace

namespace
{

int decimalPadding(uint count)
{
    int padding = 1;
    while (count >= 10) {
        ++padding;
        count /= 10;
    }
    return padding;
}

//! Move a path, or fail -- never copy, never replace (lot C5.7).
//!
//! QFile::rename() silently falls back to copying the whole file when the
//! kernel answers EXDEV, which on a 50 GB post is not a rename at all, and
//! rename(2) replaces whatever sits at the target. No pre-check predicts EXDEV
//! reliably either: two btrfs subvolumes report the same QStorageInfo::device()
//! and still refuse rename(2). So ask the kernel, atomically: see
//! utils/NoReplaceRename. Where it has no such call (NFS, some FUSE mounts),
//! nothing moves.
bool renameNoReplace(QString const &from, QString const &to)
{
    return noreplace::rename(from, to) == noreplace::Result::Renamed;
}

//! Restore obfuscated inputs without throwing away failed mappings. The
//! optional NgPost pointer only supplies monitor suppression; keeping the
//! filesystem transition here also lets the regression test exercise the
//! exact production algorithm.
bool restoreObfuscatedPaths(QMap<QString, QString> &paths,
                            QString &stagingPath,
                            NgPost *ngPost,
                            QList<QPair<QString, QString>> *failedRestores = nullptr)
{
    auto it = paths.begin();
    while (it != paths.end()) {
        const QString stagedPath = it.key();
        const QString originalPath = it.value();

        if (ngPost)
            ngPost->ignoreMonitorPath(originalPath);

        if (renameNoReplace(stagedPath, originalPath)) {
            if (ngPost)
                ngPost->stopIgnoringMonitorPath(stagedPath);
            it = paths.erase(it);
        } else {
            // Nothing appeared at the destination, so that reservation is moot
            // -- release it or it would swallow a genuine drop of the same name
            // later. The staged path keeps its reservation: the file is STILL
            // there, and that reservation is the only thing stopping the
            // monitor from adopting it should the staging folder sit inside a
            // watched tree. It is released on success, when the file leaves.
            if (ngPost)
                ngPost->stopIgnoringMonitorPath(originalPath);
            if (failedRestores)
                failedRestores->append(qMakePair(stagedPath, originalPath));
            ++it;
        }
    }

    if (paths.isEmpty() && !stagingPath.isEmpty()) {
        if (!QFileInfo::exists(stagingPath) || QDir().rmdir(stagingPath))
            stagingPath.clear();
    }

    return paths.isEmpty() && stagingPath.isEmpty();
}

QString par2RedundancyArg(bool useParPar, bool useMultiPar, uint redundancy)
{
    if (useParPar)
        return QString("-r%1%").arg(redundancy);
    if (useMultiPar)
        return QString("/rr%1").arg(redundancy);
    return QString("-r%1").arg(redundancy);
}

bool isSeparateRedundancyArg(const QString &arg, bool useParPar)
{
    return arg.trimmed() == QStringLiteral("-r")
        || (useParPar && arg.trimmed() == QStringLiteral("--recovery-slices"));
}

bool isInlineRedundancyArg(const QString &arg, bool useMultiPar, bool useParPar)
{
    const QString trimmed = arg.trimmed();
    if (useMultiPar)
        return trimmed.startsWith(QStringLiteral("/rr"), Qt::CaseInsensitive);
    return (trimmed.startsWith(QStringLiteral("-r")) && trimmed.size() > 2)
        || (useParPar && trimmed.startsWith(QStringLiteral("--recovery-slices=")));
}

bool isParParAutoSliceLimitArg(const QString &arg)
{
    const QString trimmed = arg.trimmed();
    const QString lowered = arg.trimmed().toLower();
    return trimmed == QStringLiteral("-S")
           || lowered == QStringLiteral("--auto-slice-size")
           || lowered.startsWith(QStringLiteral("--max-input-slices"));
}

int parParInputSlicesEndIndex(const QStringList &args)
{
    for (int i = 0; i < args.size(); ++i) {
        const QString trimmed = args.at(i).trimmed();
        const QString lowered = args.at(i).trimmed().toLower();
        if (trimmed == QStringLiteral("-s") || lowered == QStringLiteral("--input-slices"))
            return (i + 1 < args.size()) ? i + 1 : i;
        if ((trimmed.startsWith(QStringLiteral("-s")) && trimmed.size() > 2)
            || lowered.startsWith(QStringLiteral("--input-slices=")))
            return i;
    }
    return -1;
}

void normalizeParParSliceSize(QStringList &args)
{
    bool hasSliceLimit = false;
    for (int i = 0; i < args.size(); ++i) {
        if (isParParAutoSliceLimitArg(args.at(i))) {
            hasSliceLimit = true;
            break;
        }
    }

    int inputSlicesEnd = parParInputSlicesEndIndex(args);
    if (inputSlicesEnd < 0) {
        args.prepend(QStringLiteral("-s1M"));
        inputSlicesEnd = 0;
    }

    if (!hasSliceLimit)
        args.insert(inputSlicesEnd + 1, QStringLiteral("--auto-slice-size"));
}

QStringList buildPar2Args(const QString &configuredArgs,
                          bool useParPar,
                          bool useMultiPar,
                          uint redundancy)
{
    const QString redundancyArg = par2RedundancyArg(useParPar, useMultiPar, redundancy);
    if (configuredArgs.trimmed().isEmpty()) {
        if (useParPar)
            return { QStringLiteral("-s1M"),
                     QStringLiteral("--auto-slice-size"),
                     QStringLiteral("-m1024M"),
                     redundancyArg };
        // MultiPar (par2j) only understands '/'-prefixed switches; the
        // par2cmdline flags -l / -m1024 are rejected ("invalid option, -l").
        // par2j auto-tunes memory, so create + redundancy is all we need.
        if (useMultiPar)
            return { QStringLiteral("c"), redundancyArg };
        return { QStringLiteral("c"),
                 QStringLiteral("-l"),
                 QStringLiteral("-m1024"),
                 redundancyArg };
    }

    QStringList args = QProcess::splitCommand(configuredArgs);
    if (useParPar)
        normalizeParParSliceSize(args);

    bool hasRedundancy = false;
    for (int i = 0; i < args.size(); ++i) {
        if (isSeparateRedundancyArg(args.at(i), useParPar)) {
            args[i] = redundancyArg;
            if (i + 1 < args.size()
                && !args.at(i + 1).startsWith(QLatin1Char('-'))
                && !args.at(i + 1).startsWith(QLatin1Char('/'))) {
                args.removeAt(i + 1);
            }
            hasRedundancy = true;
            continue;
        }
        if (isInlineRedundancyArg(args.at(i), useMultiPar, useParPar)) {
            args[i] = redundancyArg;
            hasRedundancy = true;
        }
    }

    if (!hasRedundancy)
        args << redundancyArg;
    return args;
}

} // namespace

#ifdef NGPOST_TESTING
int PostingJob::progressForTest(const QString &tool, const QList<QByteArray> &reads)
{
    const ProgressFormat format = progressSource(tool, {}).first;
    QByteArray carry;
    int phase = 0;
    int percent = -1;
    for (const QByteArray &read : reads)
        if (const int value = readProgress(format, carry, phase, read); value >= 0)
            percent = value;
    return percent;
}

QString PostingJob::progressStreamForTest(const QString &tool, const QStringList &args)
{
    const auto [format, onErrors] = progressSource(tool, args);
    if (format == ProgressFormat::None)
        return QStringLiteral("none");
    return onErrors ? QStringLiteral("err") : QStringLiteral("out");
}

QString PostingJob::toolSaidForTest(const QByteArray &errors, const QStringList &args, bool parpar)
{
    return lastWords(shownLines(errors, args, parpar));
}

QByteArray PostingJob::keptForTest(const QList<QByteArray> &reads)
{
    QByteArray kept;
    bool cut = false;
    for (const QByteArray &read : reads)
        keepEnd(kept, cut, read);
    return kept;
}

QStringList PostingJob::buildPar2ArgsForTest(const QString &configuredArgs,
                                             bool useParPar,
                                             bool useMultiPar,
                                             uint redundancy)
{
    return buildPar2Args(configuredArgs, useParPar, useMultiPar, redundancy);
}
#endif

PostingJob::PostingJob(NgPost *ngPost,
                       const PostingJobOptions &options,
                       PostingWidget *postWidget,
                       QObject *parent)
    : PostingJob(ngPost, options, postWidget, parent, nullptr)
{
}

PostingJob::PostingJob(NgPost *ngPost,
                       const PostingJobOptions &options,
                       const JobExecutionContext &context,
                       PostingWidget *postWidget,
                       QObject *parent)
    : PostingJob(ngPost, options, postWidget, parent, &context)
{
}

PostingJob::PostingJob(NgPost *ngPost,
                       const PostingJobOptions &options,
                       PostingWidget *postWidget,
                       QObject *parent,
                       const JobExecutionContext *context)
    : QObject(parent)
    , _ngPost(ngPost)
    , _options(options)
    , _articleSizeBytes(options.articleSizeBytes > 0
                            ? options.articleSizeBytes
                            : (options.resumeHistoryPostId == 0 ? ngPost->articleSize() : 0))
    , _files(options.files)
    , _postWidget(postWidget)
    , _reportsToAutoTab(postWidget == nullptr)
    ,

    _extProc(nullptr)
    , _compressDir(nullptr)
    , _limitProcDisplay(false)
    , _extProcIsPar2(false)
    , _nbProcDisp(42)
    ,

    _tmpPath(options.tmpPath)
    , _rarPath(options.rarPath)
    , _rarArgs(options.rarArgs)
    , _rarSize(options.rarSize)
    , _useRarMax(options.useRarMax)
    , _par2Pct(options.par2Pct)
    , _par2Path(options.par2Tool == par2::Tool::Auto ? ngPost->_par2Path : options.par2Path)
    , _par2Args(options.par2Tool == par2::Tool::Auto ? ngPost->par2ArgsInUse()
                                                     : options.par2Arguments)
    , _par2Tool(options.par2Tool == par2::Tool::Auto
                    ? (ngPost->useParPar()         ? par2::Tool::ParPar
                           : ngPost->useMultiPar() ? par2::Tool::MultiPar
                                                   : par2::Tool::Par2cmdline)
                    : options.par2Tool)
    , _doCompress(options.doCompress)
    , _doPar2(options.doPar2)
    , _rarName(options.rarName)
    , _rarPass(options.rarPass)
    , _keepRar(options.keepRar)
    , _splitArchive(false)
    ,

    _nntpConnections()
    , _closedConnections()
    ,

    _nzbName(QFileInfo(options.nzbFilePath).fileName())
    , _filesToUpload()
    , _filesInProgress()
    , _filesFailed()
    , _nbFiles(0)
    , _nbPosted(0)
    ,

    _nzbFilePath(options.nzbFilePath)
    , _nzb(nullptr)
    , _nzbStream()
    , _nntpFile(nullptr)
    , _file(nullptr)
    , _part(0)
    , _timeStart()
    , _totalSize(0)
    , _postSizeBytes(0)
    , _copiedNfoPaths()
    , _startedAtWall()
    , _finishedAtWall()
    , _pauseTimer()
    , _pauseDuration(0)
    ,

    _nbConnections(0)
    , _nbThreads(_ngPost->_nbThreads)
    , _nbArticlesUploaded(0)
    , _nbArticlesFailed(0)
    , _uploadedSize(0)
    , _nbArticlesTotal(0)
    , _stopPosting(0x0)
    , _noMoreFiles(0x0)
    , _postStarted(false)
    , _queueRuntime(context != nullptr)
    , _context(context ? *context : JobExecutionContext())
    , _packed(false)
    , _postFinished(false)
    , _obfuscateArticles(options.obfuscateArticles)
    , _obfuscateFileName(options.obfuscateFileName)
    , _delFilesAfterPost(options.delFilesAfterPost ? 0x1 : 0x0)
    , _originalFiles(!postWidget || options.delFilesAfterPost || options.obfuscateFileName
                         ? options.files
                         : QFileInfoList())
    , _secureDiskAccess()
    , _posters()
    , _overwriteNzb(options.overwriteNzb)
    , _grpList(options.grpList)
    , _from(options.from)
    , _use7z(false)
    , _isPaused(0x0)
    , _pauseReason(PauseReason::None)
    , _vpnRequired(false)
    , _vpnRetained(false)
    , _resumeTimer()
    , _authRejectedCycles(0)
    , _isActiveJob(false)
    , _historyPostId(context ? context->postId : options.resumeHistoryPostId)
    , _resumeFromHistory(options.resumeHistoryPostId != 0)
    , _resumeFileStatesByPath(options.resumeFileStatesByPath)
#ifdef __COMPUTE_IMMEDIATE_SPEED__
    , _immediateSize(0)
    , _immediateSpeedTimer()
    , _immediateSpeed("0 B/s")
    , _useHMI(_ngPost->useHMI())
#endif
{
#ifdef __DEBUG__
    qDebug() << "[PostingJob] >>>> Construct " << this;
#endif
    if (_queueRuntime)
        _connectRuntimeSignals();
    else
        _connectJobSignals();

#ifdef __USE_HMI__
    _connectWidgetSignals();
#endif

    connect(&_resumeTimer, &QTimer::timeout, this, &PostingJob::onResumeTriggered);
#ifdef __COMPUTE_IMMEDIATE_SPEED__
    if (_useHMI)
        connect(&_immediateSpeedTimer,
                &QTimer::timeout,
                this,
                &PostingJob::onImmediateSpeedComputation,
                Qt::QueuedConnection);
#endif

    if (ngPost->debugMode())
        _log(NntpConnection::sslSupportInfo());

    // A queued post was admitted, and its history row written, before any
    // runtime existed.
    if (!_queueRuntime)
        _createHistoryRecord();
}

//! Only what a runtime needs for itself: its executor listens to the rest.
void PostingJob::_connectRuntimeSignals()
{
    connect(this, &PostingJob::pauseChanged, _ngPost, &NgPost::postingStateChanged);
    connect(this, &PostingJob::stopPosting, this, [this] {
        _cancelRequested = true;
    }, Qt::DirectConnection);
    connect(this, &PostingJob::stopPosting, this, &PostingJob::onStopPosting, Qt::QueuedConnection);
}

void PostingJob::_connectJobSignals()
{
    connect(this, &PostingJob::pauseChanged, _ngPost, &NgPost::postingStateChanged);
    connect(this, &PostingJob::startPosting, this, &PostingJob::onStartPosting, Qt::QueuedConnection);
    // Mark the request immediately: a natural completion may already be
    // queued ahead of onStopPosting, but must still count as cancelled.
    connect(this, &PostingJob::stopPosting, this, [this] {
        _cancelRequested = true;
    }, Qt::DirectConnection);
    connect(this, &PostingJob::stopPosting, this, &PostingJob::onStopPosting, Qt::QueuedConnection);
    // Synchronous, right after _finishPosting(): NgPost must see the end before
    // shutdown can be re-armed ahead of the queued onPostingJobFinished().
    for (auto ended : { &PostingJob::postingFinished, &PostingJob::noMoreConnection })
        connect(this, ended, _ngPost, [this] {
            _ngPost->_onPostingJobEnded(this);
        }, Qt::DirectConnection);
    connect(this,
            &PostingJob::postingStarted,
            _ngPost,
            &NgPost::onPostingJobStarted,
            Qt::QueuedConnection);
    connect(this, &PostingJob::packingDone, _ngPost, &NgPost::onPackingDone, Qt::QueuedConnection);
    connect(this,
            &PostingJob::postingFinished,
            _ngPost,
            &NgPost::onPostingJobFinished,
            Qt::QueuedConnection);
    connect(this,
            &PostingJob::noMoreConnection,
            _ngPost,
            &NgPost::onPostingJobFinished,
            Qt::QueuedConnection);
}

void PostingJob::attachWidget(PostingWidget *postWidget)
{
#ifdef __USE_HMI__
    if (_postWidget || !postWidget)
        return;
    _postWidget = postWidget;
    _connectWidgetSignals();
#else
    Q_UNUSED(postWidget)
#endif
}

#ifdef __USE_HMI__
void PostingJob::_connectWidgetSignals()
{
    if (_postWidget) {
        // A tab out of the bar goes with its post (lot C7a.6): never followed
        // once it is gone.
        connect(_postWidget, &QObject::destroyed, this, [this] { _postWidget = nullptr; });
        connect(this,
                &PostingJob::filePosted,
                _postWidget,
                &PostingWidget::onFilePosted,
                Qt::QueuedConnection);
        connect(this,
                &PostingJob::archiveFileNames,
                _postWidget,
                &PostingWidget::onArchiveFileNames,
                Qt::QueuedConnection);
        connect(this,
                &PostingJob::articlesNumber,
                _postWidget,
                &PostingWidget::onArticlesNumber,
                Qt::QueuedConnection);
        // A queue runtime outlives its transfer (NZB, then what follows): its
        // tab is told by NgPost when the runtime goes.
        if (_queueRuntime)
            return;
        connect(this,
                &PostingJob::postingFinished,
                _postWidget,
                &PostingWidget::onPostingJobDone,
                Qt::QueuedConnection);
        connect(this,
                &PostingJob::noMoreConnection,
                _postWidget,
                &PostingWidget::onPostingJobDone,
                Qt::QueuedConnection);
    }
}

#endif

void PostingJob::_createHistoryRecord()
{
    if (_ngPost->_ensureHistoryStore()) {
        PostHistoryService *history = _ngPost->historyService();
        if (_resumeFromHistory)
            return;

        PostHistoryStore::PostRecord rec;
        rec.nzbName = _nzbName;
        rec.nzbPath = _nzbFilePath;
        rec.rarName = _rarName;
        // -m "password=..." announces the password of an archive ngPost did not
        // build itself. It is a secret like any other: stored, purged and
        // published under the same rules, never as a metadata.
        rec.rarPass = _rarPass.isEmpty() ? _options.declaredPassword : _rarPass;
        rec.hasPassword = !rec.rarPass.isEmpty();
        if (rec.rarPass.isEmpty())
            rec.passwordOrigin = QStringLiteral("absent");
        else if (_rarPass.isEmpty())
            rec.passwordOrigin = QStringLiteral("declared");
        else if (_rarPass == _ngPost->_rarPassFixed)
            rec.passwordOrigin = QStringLiteral("fixed");
        // Auto Posting may draw one while a default password exists.
        else if (_options.passwordGenerated)
            rec.passwordOrigin = QStringLiteral("generated");
        else
            rec.passwordOrigin = QStringLiteral("provided");
        rec.from = QString::fromStdString(_from);
        rec.groups = _grpList;
        rec.doCompress = _doCompress;
        rec.doPar2 = _doPar2;
        rec.obfuscateArticles = _obfuscateArticles;
        rec.obfuscateFileName = _obfuscateFileName;

        // Facts known right now. The size and the transfer time are not among
        // them: the archive does not exist yet, and nothing has been sent.
        PostHistoryStore::PostInfo info;
        info.par2Pct      = _options.describedPar2Pct();
        info.articleSizeBytes = _articleSizeBytes;
        info.sourcePath   = _options.inputPaths.isEmpty() ? QString() : _options.inputPaths.first();
        info.originalName = info.sourcePath.isEmpty() ? QString()
                                                      : QFileInfo(info.sourcePath).fileName();
        info.appVersion   = QString(APP_VERSION);

        QString err;
        _historyPostId = history ? history->createPost(rec, info, _options.meta, &err) : 0;
        if (!_historyPostId && _ngPost->debugMode())
            _error(tr("History: could not create post record: %1").arg(err));
    }
}

PostingJob::~PostingJob()
{
#ifdef __DEBUG__
    _log("Destructing PostingJob");
    qDebug() << "[PostingJob] <<<< Destruction " << this;
#endif

    if (_ngPost->debugMode())
        _log("Deleting PostingJob");

    // A supervised tool still running goes with the end of its lifeline: its
    // supervisor stops the whole tree. Until that is proven, its files and the
    // renamed sources stay as they are (the guards below see it running).
    if (_tool)
        disconnect(_tool, nullptr, this, nullptr);

    // A queued pre-packing job can be destroyed while its compressor is still
    // running. Release every process handle before trying to move the user's
    // source files back, particularly for Windows file-locking semantics.
    //
    // This runs on the GUI thread, so the waits are deliberately short: a
    // compressor answers SIGTERM in milliseconds, and SIGKILL is not negotiable
    // at all. A wedged process must not freeze the interface for seconds --
    // failing to reap it only costs us this one restore attempt, which the
    // caller already treats as retryable.
    if (_extProc) {
        disconnect(_extProc, nullptr, this, nullptr);
        if (_extProc->state() != QProcess::NotRunning) {
            _extProc->terminate();
            if (!_extProc->waitForFinished(1500)) {
                _extProc->kill();
                if (!_extProc->waitForFinished(500))
                    _error(tr("Could not stop the external process before restoring source files"));
            }
        }
        _cleanExtProc();
    }

    // Last resort: a job torn down before onCompressionFinished() ran would
    // otherwise leave the user's files in the staging folder under a random
    // name.
    if (!_obfuscatedFileNames.isEmpty() || !_obfuscationStagingPath.isEmpty()
        || !_unsettledMoves.isEmpty())
        _restoreObfuscatedFileNames();

    if (_compressDir) {
        // A queue runtime is told by its controller; the historical job decides
        // from its own transfer.
        if (_queueRuntime ? _artifactCleanupAllowed : hasPostFinishedSuccessfully())
            _cleanCompressDir();
        delete _compressDir;
        _compressDir = nullptr;
    }

    qDeleteAll(_filesFailed);
    qDeleteAll(_filesInProgress);
    qDeleteAll(_filesToUpload);
    qDeleteAll(_nntpConnections);
    qDeleteAll(_closedConnections);
    qDeleteAll(_posters);

    if (_nzb)
        delete _nzb;
    if (_file)
        delete _file;
    delete _tool; // closes its lifeline
}

PostingJob::PauseReason PostingJob::_mergedPauseReason(PauseReason current,
                                                       PauseReason incoming)
{
    if (incoming == PauseReason::User)
        return PauseReason::User;
    if (current == PauseReason::User)
        return PauseReason::User;
    if (incoming == PauseReason::VpnRecovery)
        return PauseReason::VpnRecovery;
    return current;
}

void PostingJob::pause(PauseReason reason)
{
    if (MB_LoadAtomic(_isPaused)) {
        _pauseReason = _mergedPauseReason(_pauseReason, reason);
        // Neither a user pause nor VPN recovery may be undone by a stale
        // connection-backoff timeout. The callback is guarded as well; stopping
        // here avoids leaving an unnecessary wake-up pending.
        if (_pauseReason != PauseReason::ConnectionBackoff)
            _resumeTimer.stop();
        return;
    }
    _log("Pause posting...");
    // Block article admission before queuing connection shutdown, so a fast
    // NNTP reply cannot let a worker send again before killConnection runs.
    _isPaused = 0x1;
    _pauseReason = reason;
    _pauseTimer.start();
    for (NntpConnection *con : _nntpConnections)
        emit con->killConnection();
    emit pauseChanged();
}

void PostingJob::resume()
{
    if (!MB_LoadAtomic(_isPaused))
        return;
    _log("Resume posting...");
    // Clear the barrier before emitting startConnection: its thread may run
    // concurrently as soon as the signal is queued.
    _isPaused = 0x0;
    _pauseReason = PauseReason::None;
    _pauseDuration += _pauseTimer.elapsed();
    // A VPN interruption can supersede ConnectionBackoff after every socket
    // was moved to the closed set. The ordinary backoff callback no longer
    // runs in that case, so recovery itself must restore the connection set.
    if (_nntpConnections.isEmpty() && !_closedConnections.isEmpty())
        _nntpConnections.swap(_closedConnections);
    for (NntpConnection *con : _nntpConnections)
        emit con->startConnection();
    emit pauseChanged();
}

bool PostingJob::resumeIfPausedFor(PauseReason reason)
{
    if (!MB_LoadAtomic(_isPaused) || _pauseReason != reason)
        return false;
    resume();
    return true;
}

bool PostingJob::waitForVpnAfterUserResume()
{
    if (!MB_LoadAtomic(_isPaused) || _pauseReason != PauseReason::User)
        return false;
    _pauseReason = PauseReason::VpnRecovery;
    return true;
}

QString PostingJob::sslSupportInfo()
{
    return NntpConnection::sslSupportInfo();
}

bool PostingJob::supportsSsl()
{
    return NntpConnection::supportsSsl();
}

bool PostingJob::_flushHistoryService()
{
    PostHistoryService *history = _ngPost->historyService();
    if (!history)
        return true;

    QString err;
    if (history->flush(&err))
        return true;
    // Said whatever the log level, as a warning: what was confirmed is not in
    // the history yet and waits for it; the post fails only if it never gets
    // there (lot C6.5).
    _warn(tr("History: could not flush pending article events: %1").arg(err));
    return false;
}

qint64 PostingJob::registerHistoryFile(int ordinal, const QFileInfo &file, NntpFile *nntpFile)
{
    PostHistoryService *history = _ngPost->historyService();
    if (!_historyPostId || !history)
        return 0;

    if (_resumeFromHistory) {
        const ResumeFileState state =
            _resumeFileStatesByPath.value(file.absoluteFilePath());
        if (state.historyFileId)
            return state.historyFileId;
        _historyDataUnreliable = true;
        _warn(tr("History: missing resume state for file %1").arg(file.absoluteFilePath()));
        return 0;
    }

    PostHistoryStore::FileRecord rec;
    rec.postId = _historyPostId;
    rec.ordinal = ordinal;
    rec.originalPath = file.absoluteFilePath();
    rec.postedName = file.fileName();
    rec.sizeBytes = file.size();
    rec.mtimeEpoch = file.lastModified().toSecsSinceEpoch();
    rec.totalArticles = static_cast<int>(nntpFile->nbArticles());
    rec.groups = QString::fromStdString(nntpFile->groups()).split(',', Qt::SkipEmptyParts);
    rec.status = QStringLiteral("pending");
    QString err;
    const qint64 id = history->upsertFile(rec, &err);
    if (!id) {
        _historyDataUnreliable = true;
        _warn(tr("History: could not create file record: %1").arg(err));
    }
    return id;
}

void PostingJob::recordHistoryArticlePosting(NntpArticle *article, int attemptNo)
{
    PostHistoryService *history = _ngPost->historyService();
    if (!article || !article->nntpFile() || !history)
        return;
    history->enqueueArticlePosting(article->nntpFile()->historyFileId(),
                                   static_cast<int>(article->part()),
                                   article->id(),
                                   attemptNo,
                                   article->filePos(),
                                   article->fileBytes(),
                                   article->nzbBytes());
}

void PostingJob::recordHistoryArticlePosted(NntpArticle *article)
{
    PostHistoryService *history = _ngPost->historyService();
    if (!article || !article->nntpFile() || !history)
        return;
    history->enqueueArticlePosted(article->nntpFile()->historyFileId(),
                                  static_cast<int>(article->part()),
                                  article->id(),
                                  article->filePos(),
                                  article->fileBytes(),
                                  article->nzbBytes());
}

//! Records that \a article failed, or that its outcome is \a unknown. The
//! history service, or nullptr when there was nothing to record it in.
PostHistoryService *PostingJob::_recordHistoryArticleEnd(NntpArticle *article,
                                                         const QString &reason,
                                                         bool unknown)
{
    PostHistoryService *history = _ngPost->historyService();
    if (!article || !article->nntpFile() || !history)
        return nullptr;
    auto const enqueue = unknown ? &PostHistoryService::enqueueArticleUnknown
                                 : &PostHistoryService::enqueueArticleFailed;
    (history->*enqueue)(article->nntpFile()->historyFileId(),
                        static_cast<int>(article->part()),
                        article->id(),
                        reason,
                        article->filePos(),
                        article->fileBytes(),
                        article->nzbBytes());
    return history;
}

void PostingJob::recordHistoryArticleFailed(NntpArticle *article, const QString &reason)
{
    _recordHistoryArticleEnd(article, reason, false);
}

void PostingJob::recordHistoryArticleUnknown(NntpArticle *article, const QString &reason)
{
    PostHistoryService *history = _recordHistoryArticleEnd(article, reason, true);
    if (!history)
        return;
    // An unknown state is the crash-recovery boundary: do not leave it in the
    // normal batching window, because a second abrupt stop could otherwise
    // resurrect the preceding "posting" state and lose the ambiguity marker.
    QString error;
    if (!history->flush(&error))
        _error(tr("Could not persist interrupted article state: %1").arg(error));
}

void PostingJob::onResumeTriggered()
{
    // This timer belongs exclusively to the ordinary NNTP reconnect backoff.
    // It may still expire after a user or VPN pause superseded that reason;
    // in that case it must not move connections or resume the job.
    if (!MB_LoadAtomic(_isPaused) || _pauseReason != PauseReason::ConnectionBackoff)
        return;

    _log(tr("Try to resume posting"));
    _nntpConnections.swap(_closedConnections);
    _ngPost->resume();
}

#ifdef __COMPUTE_IMMEDIATE_SPEED__
void PostingJob::onImmediateSpeedComputation()
{
    QString power = " ";
    int immediateSpeedDurationMs = NgPost::immediateSpeedDurationMs();
    double bandwidth = 1000. * _immediateSize / immediateSpeedDurationMs;
    if (bandwidth > 1024) {
        bandwidth /= 1024;
        power = "k";
    }
    if (bandwidth > 1024) {
        bandwidth /= 1024;
        power = "M";
    }

    _immediateSpeed = QString("%1 %2B/s").arg(bandwidth, 6, 'f', 2).arg(power);
    _immediateSize = 0;
    _immediateSpeedTimer.start(immediateSpeedDurationMs);
}
#endif

void PostingJob::onStartPosting(bool isActiveJob)
{
    if (_finishIfCanceled())
        return;
    _isActiveJob = isActiveJob;
#ifdef __DEBUG__
    qDebug() << "[MB_TRACE][Issue#82][PostingJob::onStartPosting] job: " << this
             << ", file: " << nzbName() << " (isActive: " << isActiveJob << ")";
#endif
    _logStart();

    // Resolve the .nfo before packing changes _files; copy it only after success.
    if (_options.copyNfoWithNzb && !_nzbFilePath.isEmpty())
        _resolveNfoSource();

    // Validate all required executables before doing potentially long packing.
    // The selected tool and path are already frozen in this job's options.
    if ((_doCompress && !_canCompress(false)) || (_doPar2 && !_canGenPar2(false))) {
        _abortBeforeTransfer();
        return;
    }

    if (_doCompress) {
        _chooseTmpPath(false);
#ifdef __DEBUG__
        _log("[PostingJob::onStartPosting] Starting compression...");
#endif
        if (!startCompressFiles(_rarPath, _tmpPath, _rarName, _rarPass, _rarSize))
            _abortBeforeTransfer();
    } else if (_doPar2) {
        _chooseTmpPath(true);
        if (!startGenPar2(_tmpPath, _rarName, _par2Pct))
            _abortBeforeTransfer();
    } else {
        _packed = true;
        _postFiles();
    }
}

void PostingJob::_logStart()
{
#ifdef __USE_HMI__
    if (_postWidget)
        // Plain text, not an HTML fragment. The log pane builds its content
        // with a bounded QTextCursor rather than QTextEdit::append(), so markup
        // reaches the user as literal "<h3>...</h3>"; the very same string is
        // also written verbatim to the log file, where a tag never belonged
        // either. Emphasis, where the pane wants it, is a QTextCharFormat --
        // see MainWindow::logError(). The blank line is layout, so it stays out
        // of the translated sentence.
        _log(QStringLiteral("\n")
             + tr("Start Post #%1: %2").arg(_postWidget->jobNumber()).arg(_nzbName));
    else
#endif
        _log(QString("\n\n[%1] %2: %3").arg(timestamp()).arg(tr("Start posting")).arg(_nzbName));
}

void PostingJob::_chooseTmpPath(bool par2Only)
{
#ifdef __USE_TMP_RAM__
    if (!_ngPost->useTmpRam())
        return;
    qint64 sourceSize = 0;
    for (const QFileInfo &fi : _files)
        sourceSize += NgPost::recursiveSize(fi);
    const double ratio = par2Only ? _ngPost->ramRatio() - 1 : _ngPost->ramRatio();
    const double needed = ratio * static_cast<double>(sourceSize);
    const double available = static_cast<double>(_ngPost->ramAvailable());
    if (needed < available) {
        _tmpPath = _ngPost->_ramPath;
        _log((par2Only ? tr("Using TMP_RAM path as temporary folder for par2. Post size: %1")
                       : tr("Using TMP_RAM path as temporary folder. Post size: %1"))
                 .arg(humanSize(static_cast<double>(sourceSize))));
    } else if (par2Only) {
        _error(tr("Couldn't use TMP_RAM as there is not enough space: %1 available for a "
                  "par2 volume using TMP_RAM_RATIO of %2")
                   .arg(humanSize(available))
                   .arg(humanSize(needed)));
    } else {
        _error(tr("Couldn't use TMP_RAM as there is not enough space: %1 available for a "
                  "Post with ratio of %2")
                   .arg(humanSize(available))
                   .arg(humanSize(needed)));
    }
#else
    Q_UNUSED(par2Only)
#endif
}

bool PostingJob::runPreparationStep(queue::PrepStep step)
{
    _toolPercent = -1; // not the last step's: a supervised tool leaves it at its end
    if (!_stepDriven) {
        _stepDriven = true;
        _logStart();
        // As onStartPosting(): the .nfo is found before packing changes _files,
        // and every tool is checked before a long compression starts.
        if (_options.copyNfoWithNzb && !_nzbFilePath.isEmpty())
            _resolveNfoSource();
        const bool noArchiver = _doCompress && !_canCompress(false);
        if (noArchiver || (_doPar2 && !_canGenPar2(false))) {
            // The reason is already in the log; the queue keeps the post for
            // when the tool is there (review 66b.3).
            _finishStep(step,
                        false,
                        queue::stepError(queue::kStepToolMissing,
                                         noArchiver ? QStringLiteral("archiver")
                                                    : QStringLiteral("par2")));
            return false;
        }
    }
    switch (step) {
    case queue::PrepStep::Compress:
        if (_refuseUnprovableMoves(step))
            return false;
        // A queue runtime prepares in the folder of its set: its root was
        // chosen (TMP_RAM or TMP_DIR) before the set was recorded.
        if (!_openWorkspace()) {
            _finishStep(step, false, std::exchange(_stepFailure, QString()));
            return false;
        }
        _stepStartBytes = _compressDirBytes();
        if (_canCompress(false)
            && startCompressFiles(_rarPath, _tmpPath, _rarName, _rarPass, _rarSize))
            return true;
        _finishStep(step, false, std::exchange(_stepFailure, QString())); // also in the log
        return false;
    case queue::PrepStep::Par2:
        if (!_openWorkspace()) {
            _finishStep(step, false, std::exchange(_stepFailure, QString()));
            return false;
        }
        _stepStartBytes = _compressDirBytes(); // the archives are not this step's
        if (_canGenPar2(false) && startGenPar2(_tmpPath, _rarName, _par2Pct))
            return true;
        _finishStep(step, false, {}); // the reason is already in the log
        return false;
    case queue::PrepStep::Collect:
        // Nothing goes on while a source is aside (lot C5.7): no transfer,
        // finalization or Keep ever has an unsettled move to carry.
        if (!settleSources()) {
            _finishStep(step,
                        false,
                        queue::stepError(queue::kStepSourcesPending,
                                         tr("Some source files are still under their obfuscated "
                                            "name: nothing is posted before they are back.")));
            return false;
        }
        // NFO copies and the explicit list of files to publish, once: a later
        // activation posts exactly this list.
        if (!_collected) {
            _copyNfoToArchive();
            _collectPackedFiles();
            _collected = true;
        }
        // The explicit list, durable before the step is acknowledged (lot C5.8).
        if (_queueRuntime && (_doCompress || _doPar2)) {
            QString failure;
            if (!_syncPreparedFiles(&failure) || !_recordPreparedSet(&failure)) {
                // Never trusted, never posted: its tool proven stopped, what it
                // wrote goes as keepRar says (lot C5.12). A refusal of the
                // history keeps it all for the step tried again.
                if (!queue::stepErrorIs(failure, queue::kStepStoreFailed))
                    _cleanCompressDir();
                _finishStep(step, false, failure);
                return false;
            }
        }
        _packed = true;
        _finishStep(step, true, {});
        return true;
    }
    return false;
}

//! Where no stop of a tool can be proven ("unavailable", lot C5.12), what a set's
//! tools wrote stays: said once, with the folder to delete by hand once that
//! tool is known to have stopped.
void PostingJob::noticeArtifactsKept()
{
    if (!_queueRuntime || !_workspace || _keepRar || _keptNoticeGiven
        || ExternalToolProcess::provesStops())
        return;
    _keptNoticeGiven = true;
    _log(tr("The temporary files of %1 are kept in %2: this system cannot prove that the tool "
            "that wrote them has stopped. Delete that folder once you are sure it has.")
             .arg(_nzbName, _workspace->setDir));
}

QString PostingJob::sourceMovesRefusal()
{
    return tr("Compression with obfuscated file names is not available on this system: "
              "ngPost cannot prove here that the archive tool has stopped, so it could never "
              "give the source files their names back. Post without obfuscating the names, or "
              "without compression.");
}

//! An entry queued before (lot C5.12): where no stop can be proven, nothing
//! is renamed aside, not even its set's folder is made.
bool PostingJob::_refuseUnprovableMoves(queue::PrepStep step)
{
    if (!_queueRuntime || !_doCompress || !_obfuscateFileName || ExternalToolProcess::provesStops())
        return false;
    _error(sourceMovesRefusal());
    _finishStep(step, false, sourceMovesRefusal());
    return true;
}

void PostingJob::_finishStep(queue::PrepStep step, bool ok, const QString &reported)
{
    // A source move the history refused to record comes before any other
    // outcome (lot C5.7): the queue must treat it as a storage failure.
    QString error = reported;
    if (_moveRecordFailed && !queue::stepErrorIs(error, queue::kStepStoreFailed)) {
        ok = false;
        error = queue::stepError(queue::kStepStoreFailed,
                                 QStringLiteral("source move not recorded"));
    }
    qint64 bytes = 0;
    if (ok) {
        const qint64 total = _compressDirBytes();
        bytes = std::max<qint64>(0, total - _bytesReported);
        _bytesReported = std::max(total, _bytesReported);
    }
    QMetaObject::invokeMethod(this, [this, step, ok, error, bytes] {
        emit preparationStepFinished(step, ok, error, bytes);
    }, Qt::QueuedConnection);
}

void PostingJob::quiescePreparation()
{
    _preparationStopped = true;
    // A tool under way answers once its supervisor proved (or not) its stop.
    if (_tool && !toolOver(_tool->state())) {
        _stopSupervisedTool();
        return;
    }
    _answerQuiesce();
}

void PostingJob::_answerQuiesce()
{
    // Proven only when nothing it started can still write and the names are
    // back: a tool that only exited, or ended unproven, keeps everything.
    const bool proven = _toolStopProven() && _restoreObfuscatedFileNames();
    QMetaObject::invokeMethod(this, [this, proven] {
        emit preparationQuiesced(proven);
    }, Qt::QueuedConnection);
}

bool PostingJob::activateTransfer(const PreparedManifest &given)
{
    if (_finishIfCanceled())
        return false; // stopped before its start: nothing is sent
    // A queue runtime posts its durable manifest, read and checked in full
    // (lot C5.8); the history unreadable, nothing starts and its runtime says so.
    PreparedManifest manifest = given;
    QString failure;
    if (!_resumeManifestIntact())
        return false;
    if (_queueRuntime && !_context.setId.isEmpty()) {
        const PreparedManifest checked = _loadPreparedSet(&failure);
        if (_activationStoreFailed) {
            _error(tr("History database error: %1").arg(failure));
            return false;
        }
        if (_doCompress || _doPar2) {
            manifest = checked;
        } else if (!checked.isValid()) {
            // A resume of a prepared set: its own selection of articles, but
            // never from files that are no longer the ones recorded.
            _error(tr("The prepared files of %1 are not the ones recorded (%2): nothing is "
                      "posted.")
                       .arg(_nzbName, failure));
            _abortBeforeTransfer(_resumeFromHistory);
            return false;
        }
    }
    _isActiveJob = true;
    _logStart();
    // Like onStartPosting(): the .nfo is looked for among the original sources.
    if (_options.copyNfoWithNzb && !_nzbFilePath.isEmpty())
        _resolveNfoSource();
    if (_doCompress || _doPar2) {
        if (!manifest.isValid()) {
            if (failure.isEmpty())
                _error(
                    tr("The prepared files of %1 are missing: nothing is posted.").arg(_nzbName));
            else
                _error(tr("The prepared files of %1 are not the ones recorded (%2): nothing is "
                          "posted.")
                           .arg(_nzbName, failure));
            _abortBeforeTransfer();
            return false;
        }
        delete _compressDir;
        _compressDir = new QDir(manifest.dir);
        _loadWorkspace(); // its cleanup stays the set's own (lot C5.8)
        _files.clear();
        for (const QString &path : manifest.files)
            _files << QFileInfo(path);
        _copiedNfoPaths = QSet<QString>(manifest.copiedNfos.cbegin(), manifest.copiedNfos.cend());
        _compressedThisRun = manifest.compressed;
        _collected = true; // exactly the prepared list, in its order
        emit archiveFileNames(manifest.files);
    }
    _packed = true;
    _postFiles();
    return true;
}

QString PostingJob::_outOfSpaceError() const
{
    // Its file system all but full as its tool failed: the room ran out, and
    // what it wrote says how much more is needed at least.
    if (!_compressDir)
        return {};
    // A step that wrote nothing did not fill anything: another failure, even
    // beside the archives an earlier step made (reviews 69.3, 70.3).
    const qint64 written = _compressDirBytes();
    if (written - _stepStartBytes <= 0)
        return {};
    const QStorageInfo storage(_compressDir->absolutePath());
    constexpr qint64 kAllButFull = 64LL * 1024 * 1024;
    if (!storage.isValid() || !storage.isReady() || storage.bytesAvailable() >= kAllButFull)
        return {};
    return queue::stepError(queue::kStepOutOfSpace, QString::number(written));
}

qint64 PostingJob::_compressDirBytes() const
{
    qint64 total = 0;
    if (_compressDir)
        for (const QFileInfo &file : _compressDir->entryInfoList(QDir::Files))
            total += file.size();
    return total;
}

#include "Poster.h"
void PostingJob::_postFiles()
{
    if (_finishIfCanceled())
        return;
    _postStarted = true;
#ifdef __USE_HMI__
    if (_postWidget) // in case we were in Pending mode
        _postWidget->setPosting();
#endif

    for (const QFileInfo& file : _files) {
        auto fileDir = file.absoluteDir();
        _originalDirectory = fileDir.absolutePath();
    }

    if (!_collected) {
        _copyNfoToArchive();
        _collectPackedFiles();
        _collected = true;
    }

    if (!_initPosting()) {
        _abortBeforeTransfer(_resumeFromHistory);
        return;
    }

    if (_nbThreads > QThread::idealThreadCount())
        _nbThreads = QThread::idealThreadCount();

    int nbPosters = _nbThreads / 2, nbCon = _createNntpConnections();
    if (nbPosters < 1)
        nbPosters = 1;
    if (!nbCon) {
        _error(tr("Error: there are no NntpConnection..."));
        _abortBeforeTransfer(_resumeFromHistory);
        return;
    }

    if (!_nzb->open(QIODevice::WriteOnly)) {
        _error(tr("Error: Can't create nzb output file: %1").arg(_nzbFilePath));
        _abortBeforeTransfer(_resumeFromHistory);
        return;
    } else {
        _writeNzbHeader();
    }
    // The scratch as this run created it: only that file is ever removed (lot C5.10).
    if (_queueRuntime) {
        if (auto *scratch = qobject_cast<QFile *>(_nzb))
            _scratchIdentity = NativeFileIdentity::ofOpen(*scratch);
    }
    if (_queueRuntime && _ngPost->historyService()) {
        // Before the first article: where the NZB streams, and the transfer
        // manifest (every file and article of the post) as complete. From then
        // on an interrupted post is resumed, never prepared again. A manifest
        // missing a file would resume, and publish, without it: nothing is sent.
        QString err;
        if (_historyDataUnreliable) {
            _error(tr("History database error: %1").arg(QStringLiteral("file records")));
            _abortBeforeTransfer(_resumeFromHistory);
            return;
        }
        PostHistoryService *history = _ngPost->historyService();
        // The scratch known by the file it is: removed once published, by
        // whatever session publishes it (lot C6.5).
        bool ready = _scratchNzbPath.isEmpty()
            || history->setRunScratchNzb(_context.runId,
                                         _scratchNzbPath,
                                         _scratchIdentity ? _scratchIdentity->toJson() : QString(),
                                         &err);
        if (!ready)
            err = tr("History database error: %1").arg(err);
        ready = ready && _recordRunHeader(&err); // says itself what failed
        if (ready && !history->markTransferManifestComplete(_historyPostId, &err)) {
            err = tr("History database error: %1").arg(err);
            ready = false;
        }
        if (!ready) {
            _error(err);
            _abortBeforeTransfer(_resumeFromHistory);
            return;
        }
        _manifestEngaged = true;
    }

    // The transfer really starts here, which can be long after the job was
    // created: it may have waited in the queue, and been packed meanwhile.
    _timeStart.start();
    _startedAtWall = QDateTime::currentDateTime();
    if (_historyPostId && _ngPost->historyService()) {
        QString err;
        // Only now is the retry genuinely running: source validation,
        // connections and NZB creation all succeeded. Until this point a
        // refused resume leaves the previous terminal row exactly as it was.
        if (_resumeFromHistory
            && !_ngPost->historyService()->markPostResuming(_historyPostId, &err)) {
            _historyDataUnreliable = true;
            _warn(
                tr("History: could not mark post %1 as resuming: %2").arg(_historyPostId).arg(err));
        }
        if (!_ngPost->historyService()->markPostStarted(_historyPostId, &err)) {
            _historyDataUnreliable = true;
            _warn(tr("History: could not record the start of post %1: %2")
                      .arg(_historyPostId)
                      .arg(err));
        }
    }

    _startPosterThreads(nbPosters, nbCon);

    // Prepare 2 Articles for each connections
    _preparePostersArticles();

#ifdef __COMPUTE_IMMEDIATE_SPEED__
    _immediateSpeedTimer.start(NgPost::immediateSpeedDurationMs());
#endif

    for (Poster *poster : _posters)
        poster->unlockQueue();

    emit postingStarted();
}

void PostingJob::_copyNfoToArchive()
{
    // keep nfo visible: copy any .nfo file into the archive folder so it is
    // posted alongside the rar volumes (named after the archive)
    if (_options.keepNfoExtension && _compressDir && _doCompress) {
        int nfoCount = 0;
        // A queue runtime copies every .nfo admitted with its post, whatever
        // the job keeps of its sources (lot C5.8); each attempt is counted.
        for (const QFileInfo &origFi : _queueRuntime ? _options.files : _originalFiles) {
            if (origFi.suffix().compare("nfo", Qt::CaseInsensitive) != 0)
                continue;
            ++_nfoCopiesAsked;
            QString srcPath = origFi.absoluteFilePath();
            if (!QFileInfo::exists(srcPath)) {
                for (auto it = _obfuscatedFileNames.cbegin(); it != _obfuscatedFileNames.cend(); ++it) {
                    if (it.value() == origFi.absoluteFilePath()) {
                        srcPath = it.key();
                        break;
                    }
                }
            }
            QString destName = (nfoCount == 0)
                    ? QString("%1.nfo").arg(_rarName)
                    : QString("%1_%2.nfo").arg(_rarName).arg(nfoCount);
            QString destPath = _compressDir->filePath(destName);
            if (QFile::copy(srcPath, destPath)) {
                // Our copy, whatever the rights of its source: writable, as
                // Windows asks to make it durable (_syncPreparedFiles()).
                QFile::setPermissions(destPath,
                                      QFile::permissions(destPath) | QFileDevice::WriteOwner);
                // remembered, not guessed from the extension later: this is what
                // keeps __postSize__ on "rar + par2" only
                _copiedNfoPaths.insert(QFileInfo(destPath).absoluteFilePath());
                ++nfoCount;
            } else
                _error(tr("Couldn't copy nfo %1 to %2").arg(srcPath, destPath));
        }
    }
}

void PostingJob::_collectPackedFiles()
{
    // _compressDir exists whenever packing ran: startCompressFiles() and
    // startGenPar2() create it or fail the job, and a resumed post runs with
    // both options off (ResumePlanner). Testing it here instead would post the
    // original files, unencrypted, if that ever broke.
    // NOLINTBEGIN(clang-analyzer-core.CallAndMessage)
    if (_doCompress) {
        _files.clear();
        for (const QFileInfo &file : _compressDir->entryInfoList(QDir::Files, QDir::Name))
            _files << file;
    } else if (_doPar2) {
        for (const QFileInfo &file : _compressDir->entryInfoList(QDir::Files, QDir::Name))
            _files << file;
    }
    // NOLINTEND(clang-analyzer-core.CallAndMessage)

    // Sort the upload queue alphabetically by filename (case-insensitive) so
    // posting order is deterministic. With par2cmdline / parpar / multipar
    // naming conventions this naturally puts:
    //   archive.par2          (index, small)
    //   archive.part01.rar    (rar parts)
    //   archive.part02.rar
    //   archive.vol00+01.par2 (par2 volumes)
    //   ...
    // i.e. the par2 index goes out first so downloaders can validate filenames
    // before the bulk transfer arrives. Previously we relied solely on Qt's
    // QDir::Name flag, which left the par2-only path producing
    // [user-files... then par2-files...] (concatenation, not merged sort).
    if (_doCompress || _doPar2) {
        std::sort(_files.begin(), _files.end(),
                  [](QFileInfo const &a, QFileInfo const &b) {
                      return a.fileName().compare(b.fileName(),
                                                  Qt::CaseInsensitive) < 0;
                  });
        QStringList archiveNames;
        archiveNames.reserve(_files.size());
        for (QFileInfo const &file : _files) {
            archiveNames << file.absoluteFilePath();
            if (_ngPost->debugMode())
                _ngPost->_log(QString("  - %1").arg(file.fileName()));
        }
        emit archiveFileNames(archiveNames);
    }
}

void PostingJob::_writeNzbHeader()
{
    _nzbStream.setDevice(_nzb);
    _writeNzbHeaderTo(_nzbStream);
    _nzbStream << MB_FLUSH;
}

void PostingJob::_writeNzbHeaderTo(QTextStream &stream) const
{
    const QString &tab = _ngPost->space();
    stream << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
           << "<!DOCTYPE nzb PUBLIC \"-//newzBin//DTD NZB 1.1//EN\" "
              "\"http://www.newzbin.com/DTD/nzb/nzb-1.1.dtd\">\n"
           << "<nzb xmlns=\"http://www.newzbin.com/DTD/2003/nzb\">\n";

    // Only the metadata the user chose to publish: an nzb circulates, and
    // a portal link or a private note has no business travelling with it.
    QMap<QString, MetaValue> publishedMeta;
    for (auto it = _options.meta.cbegin(); it != _options.meta.cend(); ++it) {
        if (it.value().scope == MetaScope::Nzb)
            publishedMeta.insert(it.key(), it.value());
    }
    const QString declaredPass = _rarPass.isEmpty() ? _options.declaredPassword : _rarPass;

    if (!declaredPass.isEmpty() || !publishedMeta.isEmpty()) {
        stream << tab << "<head>\n";
        for (auto it = publishedMeta.cbegin(); it != publishedMeta.cend(); ++it)
            stream << tab << tab << "<meta type=\"" << NgPost::escapeXML(it.key()) << "\">"
                   << NgPost::escapeXML(it.value().value) << "</meta>\n";
        if (!declaredPass.isEmpty())
            stream << tab << tab << "<meta type=\"password\">" << NgPost::escapeXML(declaredPass)
                   << "</meta>\n";
        stream << tab << "</head>\n\n";
    }
    stream << MB_FLUSH;
}

//! Once the NZB holding the secret is published and confirmed: the header
//! witnesses and streamed copies the runs of this post left, each removed
//! only where it is still itself; one that changed stays, as does its record.
void PostingJob::_dropRunHeaders()
{
    PostHistoryService *history = _ngPost->historyService();
    QString headersError;
    for (const PostHistoryStore::RunHeader &header :
         history->runHeaders(_historyPostId, &headersError)) {
        NativeFileIdentity there;
        const auto head = NativeFileIdentity::fromJson(header.headIdentityJson);
        if (head
            && NativeFileIdentity::probe(header.headPath, &there)
                == NativeFileIdentity::Presence::Present
            && head->unchanged(there))
            QFile::remove(header.headPath);
    }
    // Every run's scratch, a witness or not, each only while it is the file
    // that run created (lot C6.5).
    QString scratchesError;
    for (const PostHistoryStore::RunHeader &run :
         history->runScratches(_historyPostId, &scratchesError)) {
        NativeFileIdentity there;
        const auto scratch = NativeFileIdentity::fromJson(run.scratchIdentityJson);
        if (scratch
            && NativeFileIdentity::probe(run.scratchPath, &there)
                == NativeFileIdentity::Presence::Present
            && !there.link && scratch->sameFile(there))
            QFile::remove(run.scratchPath);
        QDir().rmdir(QFileInfo(run.scratchPath).absolutePath()); // only if now empty
    }
    // Not all of them known again: whatever is left stays, and is said.
    if (!headersError.isEmpty() || !scratchesError.isEmpty())
        _warn(tr("The temporary files of %1 could not all be found again in the history; some "
                 "may be left in its work folder (%2).")
                  .arg(_nzbName, headersError.isEmpty() ? scratchesError : headersError));
}

//! In tests, a file of someone else's takes the witness's name first
//! (NGPOST_TEST_OCCUPY_HEAD).
static void occupyHeadForTest(const QString &path)
{
#ifdef NGPOST_TESTING
    if (!qEnvironmentVariableIsSet("NGPOST_TEST_OCCUPY_HEAD"))
        return;
    QFile theirs(path);
    if (theirs.open(QIODevice::WriteOnly | QIODevice::NewOnly))
        theirs.write("theirs");
#else
    Q_UNUSED(path)
#endif
}

//! A queued run whose NZB declares a password, before its first article (lot
//! C5.10): its header also goes into a witness written once, owner only and
//! durable, never written again, then recorded with its identity and the
//! scratch's. That witness alone gives the password back to a resume when
//! the history does not keep it; any failure here sends nothing.
bool PostingJob::_recordRunHeader(QString *error)
{
    const QString declared = _rarPass.isEmpty() ? _options.declaredPassword : _rarPass;
    if (declared.isEmpty() || _scratchNzbPath.isEmpty())
        return true; // no secret to give back
    _nzbStream.flush();
    auto *scratch = qobject_cast<QFile *>(_nzb);
    if (!scratch || !atomicpublish::syncFile(*scratch)) {
        *error = tr("the NZB being written cannot be made durable");
        return false;
    }
    PostHistoryStore::RunHeader header;
    header.runId = _context.runId;
    header.scratchPath = _scratchNzbPath;
    header.headPath = _scratchNzbPath + QStringLiteral(".head");
    if (_scratchIdentity)
        header.scratchIdentityJson = _scratchIdentity->toJson();
    occupyHeadForTest(header.headPath);
    QFile witness(header.headPath);
    // Not created: whatever is there is not ours, and stays.
    if (!witness.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
        *error = tr("the NZB header cannot be kept aside: %1").arg(header.headPath);
        return false;
    }
    if (!PathHelper::restrictToOwner(header.headPath)) {
        witness.remove(); // ours, still empty
        *error = tr("the NZB header cannot be kept aside: %1").arg(header.headPath);
        return false;
    }
    QTextStream head(&witness);
    _writeNzbHeaderTo(head);
    head << "</nzb>\n";
    head.flush();
    // The file, its folder, and that folder's own entry in the NZB folder.
    const QString work = atomicpublish::folderOf(header.headPath);
    const bool durable = head.status() == QTextStream::Ok && atomicpublish::syncFile(witness)
        && noreplace::syncDirectory(work)
        && noreplace::syncDirectory(atomicpublish::folderOf(work));
    const auto identity = NativeFileIdentity::ofOpen(witness);
    witness.close();
    if (!durable || !identity) {
        QFile::remove(header.headPath);
        *error = tr("the NZB header cannot be kept aside: %1").arg(header.headPath);
        return false;
    }
    header.headIdentityJson = identity->toJson();
    QString err;
    if (_ngPost->historyService()->recordRunHeader(_historyPostId, header, &err))
        return true;
    *error = tr("History database error: %1").arg(err);
    return false;
}

void PostingJob::_startPosterThreads(int nbPosters, int nbCon)
{
    //    QMutexLocker lock(&_secureArticles); // start the connections but they must wait _prepareArticles

    if (nbPosters > nbCon)
        nbPosters = nbCon; // we can't have more thread than available connections

    _posters.reserve(nbPosters);
    int nbConPerPoster = static_cast<int>(std::floor(nbCon / nbPosters));
    int nbExtraCon = nbCon - nbConPerPoster * nbPosters;
#ifdef __DEBUG__
    qDebug() << "[PostingJob::_postFiles] nbFiles: " << _filesToUpload.size()
             << ", nbPosters: " << nbPosters << ", nbCons: " << nbCon
             << " => nbCon per Poster: " << nbConPerPoster << " (nbExtraCon: " << nbExtraCon << ")";
#endif

    int conIdx = 0;
    for (int posterIdx = 0; posterIdx < nbPosters; ++posterIdx) {
        Poster *poster = new Poster(this, static_cast<ushort>(posterIdx));
        _posters.append(poster);
        poster->lockQueue(); // lock queue so the connection will wait before starting building Articles

        for (int i = 0; i < nbConPerPoster; ++i)
            poster->addConnection(_nntpConnections.at(conIdx++));

        if (nbExtraCon-- > 0)
            poster->addConnection(_nntpConnections.at(conIdx++));

        poster->startThreads();
    }
}

void PostingJob::onStopPosting()
{
    _cancelRequested = true;
    if (_finishedAtWall.isValid())
        return;
    if (_extProc && _extProc->state() != QProcess::NotRunning)
        _terminateExternalProcess();
    else if (_tool && !toolOver(_tool->state()))
        _stopSupervisedTool(); // its end finishes the cancel
    else
        _finishIfCanceled();
}

void PostingJob::_terminateExternalProcess()
{
    _log(tr("killing external process..."));
    _extProc->terminate();
    // Windows console tools and POSIX tools ignoring SIGTERM need a kill.
    // Keep the event loop responsive while giving the tool time to exit.
    QTimer::singleShot(1000, _extProc, [process = _extProc] {
        if (process->state() != QProcess::NotRunning)
            process->kill();
    });
}

bool PostingJob::_finishIfCanceled()
{
    if (!_cancelRequested)
        return false;
    if (_finishedAtWall.isValid())
        return true;
    _cleanExtProc();
    _restoreObfuscatedFileNames();
    // An unstarted retry must preserve the previous outcome and counters.
    if (_resumeFromHistory && !_timeStart.isValid())
        _finishedAtWall = QDateTime::currentDateTime();
    else
        _finishPosting();
    // After transfer starts, the generated files are the sources for resume.
    if (!_postStarted)
        _cleanCompressDir();
    emit postingFinished();
    return true;
}

void PostingJob::onDisconnectedConnection(NntpConnection *con)
{
    if (MB_LoadAtomic(_stopPosting))
        return; // we're destructing all the connections

    if (!con->hasNoMoreFiles())
        _error(tr("Error: disconnected connection: #%1\n").arg(con->getId()));

    if (_nntpConnections.removeOne(con)) {
        con->resetErrorCount(); // In case we will resume if we loose all
        _closedConnections.append(con);

        if (_nntpConnections.isEmpty()) {
            if (con->hasNoMoreFiles()) {
                // Article/file completion is delivered through queued signals.
                // The last connection can close before the final file slot has
                // written its NZB entry, so let that slot finish the job.
                if (_nbPosted == _nbFiles) {
                    _finishPosting();
                    if (!_postFinished)
                        emit noMoreConnection();
                }
            } else {
                _error(tr("we lost all the connections..."));
                // Every connection is idle now: read what its last attempt did.
                bool anyReady = false, allRejected = true;
                for (NntpConnection *closed : _closedConnections) {
                    if (closed->takeBecameReady())
                        anyReady = true;
                    if (!closed->authenticationRejected())
                        allRejected = false;
                }
                _authRejectedCycles = (!anyReady && allRejected) ? _authRejectedCycles + 1 : 0;

                if (_authRejectedCycles >= kMaxAuthRejectedCycles) {
                    _error(tr("The server refused the credentials %1 times in a row, with no "
                              "connection accepted in between: the post is stopped. Check the "
                              "user and password of the server.")
                               .arg(_authRejectedCycles));
                    _finishPosting();
                    if (!_postFinished)
                        emit noMoreConnection();
                } else if (_ngPost->_tryResumePostWhenConnectionLost) {
                    int sleepDurationInSec = _ngPost->waitDurationBeforeAutoResume();
                    _log(tr("Sleep for %1 sec before trying to reconnect").arg(sleepDurationInSec));
                    pause(PauseReason::ConnectionBackoff);
                    _resumeTimer.start(sleepDurationInSec * 1000);
                } else {
                    _finishPosting();
                    if (!_postFinished)
                        emit noMoreConnection();
                }
            }
        }
    }
}

void PostingJob::onNntpFileStartPosting()
{
    NntpFile *nntpFile = static_cast<NntpFile *>(sender());
    if (!_ngPost->useHMI())
        _log(QString("[%1][%2: %3] >>>>> %4")
                 .arg(timestamp())
                 .arg(tr("avg. speed"))
                 .arg(avgSpeed())
                 .arg(nntpFile->name()));
}

void PostingJob::onNntpFilePosted()
{
    if (_finishedAtWall.isValid())
        return;
    NntpFile *nntpFile = static_cast<NntpFile *>(sender());
    _totalSize += static_cast<quint64>(nntpFile->fileSize());
    ++_nbPosted;
    if (_postWidget)
        emit filePosted(nntpFile->path(), nntpFile->nbArticles(), nntpFile->nbFailedArticles());
    if (_ngPost->_dispFilesPosting && !_ngPost->useHMI())
        _log(QString("[%1][%2: %3] <<<<< %4")
                 .arg(timestamp())
                 .arg(tr("avg. speed"))
                 .arg(avgSpeed())
                 .arg(nntpFile->name()));
    if (_ngPost->historyService() && nntpFile->historyFileId())
        _ngPost->historyService()->enqueueUpdateFileStatus(
            nntpFile->historyFileId(),
            nntpFile->hasFailedArticles() ? QStringLiteral("partial") : QStringLiteral("posted"));
    if (!nntpFile->hasFailedArticles())
        nntpFile->writeToNZB(_nzbStream, QString::fromStdString(_from));
    else
        _error(tr("Skipping NZB entry for %1 because it has %2 failed articles")
                   .arg(nntpFile->name())
                   .arg(nntpFile->nbFailedArticles()));
    _filesInProgress.remove(nntpFile);
    emit nntpFile->scheduleDeletion();
    if (_nbPosted == _nbFiles) {
#ifdef __DEBUG__
        _log(QString(
                 "All files have been posted => closing Job (nb article uploaded: %1, failed: %2)")
                 .arg(_nbArticlesUploaded)
                 .arg(_nbArticlesFailed));
#endif

        _postFinished = true;
        _finishPosting();

        emit postingFinished();
    }
}

void PostingJob::onNntpErrorReading()
{
    if (_finishedAtWall.isValid())
        return;
    NntpFile *nntpFile = static_cast<NntpFile *>(sender());
    ++_nbPosted;
    if (_postWidget)
        emit filePosted(nntpFile->path(), nntpFile->nbArticles(), nntpFile->nbArticles());
    if (_ngPost->_dispFilesPosting && !_ngPost->useHMI())
        _log(tr("[avg. speed: %1] <<<<< %2").arg(avgSpeed()).arg(nntpFile->name()));
    _filesInProgress.remove(nntpFile);
    _filesFailed.insert(nntpFile);
    if (_ngPost->historyService() && nntpFile->historyFileId())
        _ngPost->historyService()->enqueueUpdateFileStatus(nntpFile->historyFileId(),
                                                           QStringLiteral("failed"));
    if (_nbPosted == _nbFiles) {
#ifdef __DEBUG__
        _log(QString(
                 "All files have been posted => closing Job (nb article uploaded: %1, failed: %2)")
                 .arg(_nbArticlesUploaded)
                 .arg(_nbArticlesFailed));
#endif

        _postFinished = true;
        _finishPosting();

        emit postingFinished();
    }
}

void PostingJob::_log(const QString &aMsg, bool newline) const
{
    emit _ngPost->log(aMsg, newline);
}

void PostingJob::_error(const QString &error) const
{
    emit _ngPost->error(error);
}

void PostingJob::_warn(const QString &warning) const
{
    emit _ngPost->log(tr("Warning: %1").arg(warning), true);
}

int PostingJob::_createNntpConnections()
{
    _nbConnections = 0;
    for (NntpServerParams *srvParams : _ngPost->_nntpServers) {
        if (srvParams->enabled)
            _nbConnections += srvParams->nbCons;
    }

    _nntpConnections.reserve(_nbConnections);
    int conIdx = 0;
    for (NntpServerParams *srvParams : _ngPost->_nntpServers) {
        if (srvParams->enabled) {
            for (int k = 0; k < srvParams->nbCons; ++k) {
                NntpConnection *nntpCon = new NntpConnection(_ngPost, ++conIdx, *srvParams);
                connect(nntpCon, &NntpConnection::log, _ngPost, &NgPost::onLog, Qt::QueuedConnection);
                connect(nntpCon,
                        &NntpConnection::retryingConnection,
                        _ngPost,
                        &NgPost::onConnectionRetry,
                        Qt::QueuedConnection);
                connect(nntpCon,
                        &NntpConnection::error,
                        _ngPost,
                        &NgPost::onError,
                        Qt::QueuedConnection);
                connect(nntpCon,
                        &NntpConnection::errorConnecting,
                        _ngPost,
                        &NgPost::onErrorConnecting,
                        Qt::QueuedConnection);
                connect(nntpCon,
                        &NntpConnection::disconnected,
                        this,
                        &PostingJob::onDisconnectedConnection,
                        Qt::QueuedConnection);
                _nntpConnections.append(nntpCon);
            }
        }
    }

    if (_ngPost->useHMI())
        _log(tr("Opening %1 configured NNTP connections…").arg(_nbConnections));
    else
        _log(QString("[%1] %2: %3")
                 .arg(timestamp())
                 .arg(tr("Configured NNTP connections"))
                 .arg(_nbConnections));

    return _nbConnections;
}

void PostingJob::_preparePostersArticles()
{
    if (_ngPost->debugFull())
        _log("PostingJob::_prepareArticles");

    for (Poster *poster : _posters)
        poster->scheduleArticlesInAdvance(_ngPost->sNbPreparedArticlePerConnection);
}

void PostingJob::_resolveNfoSource()
{
    _nfoSrcToCopy.clear();
    for (const QFileInfo &fi : _files) {
        if (fi.isFile() && fi.suffix().compare("nfo", Qt::CaseInsensitive) == 0) {
            _nfoSrcToCopy = fi.absoluteFilePath();
            return;
        }
        if (fi.isDir()) {
            QDir dir(fi.absoluteFilePath());
            const QFileInfoList entries = dir.entryInfoList(QDir::Files);
            for (const QFileInfo &candidate : entries) {
                if (candidate.suffix().compare("nfo", Qt::CaseInsensitive) == 0) {
                    _nfoSrcToCopy = candidate.absoluteFilePath();
                    return;
                }
            }
        }
    }
}

void PostingJob::_copyNfoNextToNzb()
{
    if (_nfoSrcToCopy.isEmpty() || !QFile::exists(_nfoSrcToCopy))
        return;
    if (_queueRuntime) {
        _publishNfoNextToNzb();
        return;
    }

    QString destDir = QFileInfo(_nzbFilePath).absolutePath();
    QString destPath = adjacentNfoPath(_nzbFilePath);

    QDir dir;
    if (!dir.exists(destDir) && !dir.mkpath(destDir)) {
        _error(tr("Couldn't copy nfo %1 to %2").arg(_nfoSrcToCopy, destPath));
        return;
    }
    if (QFile::exists(destPath))
        QFile::remove(destPath);
    if (QFile::copy(_nfoSrcToCopy, destPath))
        _log(tr("Copied nfo file %1 next to the nzb: %2").arg(_nfoSrcToCopy, destPath));
    else
        _error(tr("Couldn't copy nfo %1 to %2").arg(_nfoSrcToCopy, destPath));
}

//! Give every input file a random name so the archive stores nothing
//! recognisable, moving it out of its own folder while we are at it.
//!
//! Renaming in place used to make the folder monitor see a brand new file and
//! post it again -- and again after the rename was undone -- which is issue
//! #193: monitoring plus filename obfuscation looped forever. The staging
//! folder sits NEXT TO the archive folder rather than inside it, because
//! _cleanCompressDir() wipes the archive folder recursively on any compression
//! error and the user's own files must never live inside something we delete.
QString PostingJob::_obfuscateInputFileNames(QString const &tmpFolder, QString const &archiveName)
{
    QString const stagingPath = _workspace
        ? _workspace->stagingDir
        : QString("%1/.ngPost_src_%2").arg(tmpFolder, archiveName);
    QDir          staging(stagingPath);
    bool const    hasStaging = staging.exists() || staging.mkpath(QStringLiteral("."));
    if (!hasStaging)
        _error(tr("Couldn't create the staging folder '%1': obfuscated files will be renamed "
                  "where they are")
                   .arg(stagingPath));
    else
        _obfuscationStagingPath = stagingPath;

    _files.clear();
    for (const QFileInfo &fileInfo : _originalFiles) {
        QString randomBase = _ngPost->randomName(_options.lengthName);
        if (_options.keepNfoExtension && fileInfo.suffix().compare("nfo", Qt::CaseInsensitive) == 0)
            randomBase += ".nfo";
        if (_queueRuntime) {
            const QString failure = _obfuscateQueuedSource(fileInfo, randomBase);
            if (!failure.isEmpty())
                return failure;
            continue;
        }

        QString const fileName = fileInfo.absoluteFilePath();
        QString       obfuscatedName;
        bool          renamed = false;

        if (hasStaging) {
            obfuscatedName = QString("%1/%2").arg(stagingPath, randomBase);
            // Whatever appears at that path is us, not something new to post.
            // Registered before the move, because the watcher can fire on it
            // the instant it exists.
            _ngPost->ignoreMonitorPath(obfuscatedName);
            renamed = renameNoReplace(fileName, obfuscatedName);
            if (!renamed) {
                _ngPost->stopIgnoringMonitorPath(obfuscatedName);
                _log(tr("'%1' cannot be moved into the temporary folder without copying it "
                        "(they are on different filesystems): renaming it where it is instead")
                         .arg(fileName));
            }
        }

        if (!renamed) {
            // Same folder, so this one is a plain rename whatever the layout.
            obfuscatedName = QString("%1/%2").arg(fileInfo.absolutePath(), randomBase);
            _ngPost->ignoreMonitorPath(obfuscatedName);
            renamed = renameNoReplace(fileName, obfuscatedName);
            if (!renamed)
                _ngPost->stopIgnoringMonitorPath(obfuscatedName);
        }

        if (!renamed) {
            // Never posted under its real name: the post stops, what moved
            // comes back.
            const QString failure = tr("Couldn't rename %1 without copying it or replacing another "
                                       "file: nothing is posted, so that it never goes out under "
                                       "its real name.")
                                        .arg(fileName);
            _error(failure);
            return failure;
        }
        _obfuscatedFileNames.insert(obfuscatedName, fileName);
        _files << QFileInfo(obfuscatedName);
    }
    return {};
}

//! False when the sources could not all be moved aside (queue runtime only):
//! no tool ran yet, so what moved goes back, through its journal.
bool PostingJob::_obfuscateBeforeCompression(QString const &tmpFolder, QString const &archiveName)
{
    const QString failure = _obfuscateInputFileNames(tmpFolder, archiveName);
    if (failure.isEmpty())
        return true;
    _stepFailure = failure;
    if (!_restoreObfuscatedFileNames())
        _error(tr("Some source files are still under their obfuscated name; ngPost will try "
                  "again when the job ends."));
    _cleanCompressDir();
    return false;
}

//! Queue runtime (lot C5.7): each move journaled before and after it, through
//! the history worker; a staging folder on another file system falls back to
//! a rename in place, journaled too, once the first failure is recorded.
//! Empty, or why the source could not be moved aside: it is never posted
//! under its real name.
QString PostingJob::_obfuscateQueuedSource(const QFileInfo &fileInfo, const QString &randomBase)
{
    using sourcemoves::Outcome;
    PostHistoryService *history = _ngPost->historyService();
    const QString source = fileInfo.absoluteFilePath();
    if (!history)
        return queue::stepError(queue::kStepStoreFailed, QStringLiteral("no history"));
    const sourcemoves::Run run{ _context.postId, _context.runId, _context.setId };
    QStringList targets;
    if (!_obfuscationStagingPath.isEmpty())
        targets << _obfuscationStagingPath + QLatin1Char('/') + randomBase;
    targets << fileInfo.absolutePath() + QLatin1Char('/') + randomBase;
    for (const QString &target : std::as_const(targets)) {
        const int sequence = _nextMoveSequence++;
        // Whatever appears there is us: registered before the move.
        _ngPost->ignoreMonitorPath(target);
        const sourcemoves::Result result = history->moveSourceOut(run, sequence, source, target);
        const bool aside = result.outcome == Outcome::Moved
            || (result.outcome == Outcome::Unrecorded
                && result.where == sourcemoves::Where::Staged);
        if (aside) {
            _obfuscatedFileNames.insert(target, source);
            _moveSequences.insert(target, sequence);
            _files << QFileInfo(target);
        } else {
            _ngPost->stopIgnoringMonitorPath(target);
        }
        // Every journaled move is held until it is recorded as restored.
        if (result.planned && result.outcome != Outcome::NotMoved)
            _unsettledMoves.insert(sequence);
        if (result.outcome == Outcome::Moved)
            return {};
        if (result.outcome == Outcome::NotMoved) {
            if (target != targets.last())
                _log(tr("'%1' cannot be moved into the temporary folder without copying it "
                        "(they are on different filesystems): renaming it where it is instead")
                         .arg(source));
            continue; // its failure is recorded: the next place may be tried
        }
        if (result.outcome == Outcome::Unrecorded) {
            _error(tr("History database error: %1").arg(result.error));
            return queue::stepError(queue::kStepStoreFailed, result.error);
        }
        break; // refused or blocked: nothing else is tried
    }
    const QString failure = tr("Couldn't rename file %1").arg(source);
    _error(failure);
    return failure;
}

//! Queue runtime (lot C5.7): each source back through its journal; every move
//! not recorded as restored stays held (blocked ones are looked at again next
//! time), and a refused record fails the step (_moveRecordFailed).
bool PostingJob::_restoreQueuedSources()
{
    using sourcemoves::Outcome;
    PostHistoryService *history = _ngPost->historyService();
    if (!history)
        return false;
    // Moves without a path of ours: never left, already back, or ambiguous.
    const QList<int> mapped = _moveSequences.values();
    for (const int sequence : QSet<int>(_unsettledMoves)) {
        if (mapped.contains(sequence))
            continue; // settled with its file below
        const sourcemoves::Result result = history->moveSourceBack(_context.postId,
                                                                   _context.runId,
                                                                   sequence);
        if (result.outcome == Outcome::Restored)
            _unsettledMoves.remove(sequence);
        _moveRecordFailed = _moveRecordFailed || result.outcome == Outcome::Unrecorded;
    }
    auto it = _obfuscatedFileNames.begin();
    while (it != _obfuscatedFileNames.end()) {
        const QString staged = it.key();
        const QString original = it.value();
        const int sequence = _moveSequences.value(staged, -1);
        _ngPost->ignoreMonitorPath(original);
        const sourcemoves::Result result = history->moveSourceBack(_context.postId,
                                                                   _context.runId,
                                                                   sequence);
        const bool back = result.outcome == Outcome::Restored
            || (result.outcome == Outcome::Unrecorded
                && result.where == sourcemoves::Where::Source);
        if (result.outcome == Outcome::Restored)
            _unsettledMoves.remove(sequence);
        _moveRecordFailed = _moveRecordFailed || result.outcome == Outcome::Unrecorded;
        if (back) {
            _ngPost->stopIgnoringMonitorPath(staged);
            _moveSequences.remove(staged);
            it = _obfuscatedFileNames.erase(it);
            continue;
        }
        _ngPost->stopIgnoringMonitorPath(original);
        _error(tr("Couldn't restore %1 to its original name %2").arg(staged, original));
        ++it;
    }
    // The staging folder stays while a move is unsettled: making a later
    // return durable syncs it.
    if (_obfuscatedFileNames.isEmpty() && _unsettledMoves.isEmpty()
        && !_obfuscationStagingPath.isEmpty()
        && (!QFileInfo::exists(_obfuscationStagingPath) || QDir().rmdir(_obfuscationStagingPath)))
        _obfuscationStagingPath.clear();
    return _obfuscatedFileNames.isEmpty() && _obfuscationStagingPath.isEmpty()
        && _unsettledMoves.isEmpty();
}

//! Put every obfuscated input back under its real name and location. Failed
//! mappings are retained so cleanup can retry after the external process has
//! released its handles.
bool PostingJob::_restoreObfuscatedFileNames()
{
    // Only once nothing it started can still use them, and that is recorded:
    // otherwise the journal of lot C5.7 brings them back.
    if (!_toolStopProven())
        return _obfuscatedFileNames.isEmpty() && _obfuscationStagingPath.isEmpty()
            && _unsettledMoves.isEmpty();
    if (_queueRuntime) {
        const bool back = _restoreQueuedSources();
        if (!_obfuscationStagingPath.isEmpty())
            _error(tr("The staging folder '%1' is not empty: some obfuscated files could not be "
                      "put back")
                       .arg(_obfuscationStagingPath));
        return back;
    }
    QList<QPair<QString, QString>> failedRestores;
    const bool restored = restoreObfuscatedPaths(_obfuscatedFileNames,
                                                  _obfuscationStagingPath,
                                                  _ngPost,
                                                  &failedRestores);
    for (const auto &failure : failedRestores) {
        _error(tr("Couldn't restore %1 to its original name %2")
                   .arg(failure.first, failure.second));
    }

    if (!_obfuscationStagingPath.isEmpty())
        _error(tr("The staging folder '%1' is not empty: some obfuscated files could not be "
                  "put back")
                   .arg(_obfuscationStagingPath));
    return restored;
}

#ifdef NGPOST_TESTING
bool PostingJob::restoreObfuscatedPathsForTest(QMap<QString, QString> &paths,
                                                QString &stagingPath)
{
    return restoreObfuscatedPaths(paths, stagingPath, nullptr);
}
#endif

//! A failed restore keeps its mapping, so whatever is still in the map names a
//! source that never made it back to its real name. Deleting that original path
//! would not delete what was posted -- that file is still in the staging folder
//! under a random name -- and QFile::rename() fails on an occupied destination,
//! so the restore having failed is itself the sign that an unrelated file has
//! appeared there since. The destructor retries the restore afterwards;
//! removing the newcomer here would destroy a stranger's file and then hand the
//! path back to ours.
QSet<QString> PostingJob::_unrestoredOriginals(QMap<QString, QString> const &stillObfuscated)
{
    QSet<QString> paths;
    for (auto it = stillObfuscated.cbegin(); it != stillObfuscated.cend(); ++it)
        paths.insert(QFileInfo(it.value()).absoluteFilePath());
    return paths;
}

//! A source a post of a newer ngPost still holds (posts.min_schema): not
//! deleted, whichever engine posted it; nor when the history this post is
//! recorded in cannot tell. A post the history does not record goes on as
//! it always did.
bool PostingJob::_neededByNewerPost(const QString &path, bool folder)
{
    // Asked even when this post has no record: its sources are no less held.
    PostHistoryService *history = _ngPost->historyService();
    if (!history)
        return false;
    QString err;
    const std::optional<qint64> held = history->placeHeldByNewer(path, folder, true, &err);
    if (!held)
        _error(tr("Not deleting %1: the history could not tell whether a newer ngPost still "
                  "needs it (%2)")
                   .arg(path, err));
    else if (*held)
        _error(tr("Not deleting %1: post %2, managed by a newer ngPost, still needs it")
                   .arg(path)
                   .arg(*held));
    return !held || *held;
}

void PostingJob::_delOriginalFiles()
{
    QSet<QString> const unrestored = _unrestoredOriginals(_obfuscatedFileNames);

    for (const QFileInfo &fi : _originalFiles) {
        QString path = fi.absoluteFilePath();
        if (unrestored.contains(path)) {
            _error(tr("Not deleting %1: the posted source is still under its obfuscated name")
                       .arg(path));
            continue;
        }
        if (_neededByNewerPost(path, fi.isDir()))
            continue;
        _log(tr("Deleting posted %1: %2").arg(fi.isDir() ? tr("folder") : tr("file")).arg(path));
        if (fi.isDir()) {
            QDir dir(path);
            dir.removeRecursively();
        } else
            QFile::remove(path);
    }
}

NntpArticle *PostingJob::_readNextArticleIntoBufferPtr(const QString &threadName, char **bufferPtr)
{
    //qDebug() << "[PostingJob::readNextArticleIntoBufferPtr] " << threadName;
    for (;;) {
        if (!_nntpFile) {
            _nntpFile = _getNextFile();
            if (!_nntpFile) {
                _noMoreFiles = 0x1;
#ifdef __DEBUG__
                _log(tr("[%1] No more file to post...").arg(threadName));
#endif
                return nullptr;
            }
        }

        if (!_file) {
            _file = new QFile(_nntpFile->path());
            if (_file->open(QIODevice::ReadOnly)) {
                if (_ngPost->debugFull())
                    _log(tr("[%1] starting processing file %2")
                             .arg(threadName)
                             .arg(_nntpFile->path()));
                _part = 0;
            } else {
                if (_ngPost->debugMode())
                    _error(tr("[%1] Error: couldn't open file %2")
                               .arg(threadName)
                               .arg(_nntpFile->path()));
                else
                    _error(tr("Error: couldn't open file %1").arg(_nntpFile->path()));
                emit _nntpFile->errorReadingFile();
                delete _file;
                _file = nullptr;
                _nntpFile = nullptr;
                continue; // Check whether another file is available.
            }
        }

        qint64 pos = _file->pos();
        qint64 bytesRead = _file->read(*bufferPtr, _articleSizeBytes);
        if (bytesRead > 0) {
            (*bufferPtr)[bytesRead] = '\0';
            if (_ngPost->debugFull())
                _log(tr("[%1] we've read %2 bytes from %3 (=> new pos: %4)")
                         .arg(threadName)
                         .arg(bytesRead)
                         .arg(pos)
                         .arg(_file->pos()));
            ++_part;
            if (_resumeFromHistory && _nntpFile->isArticleAlreadyPosted(_part)) {
                if (_ngPost->debugFull())
                    _log(tr("[%1] skipping already posted article %2 from %3")
                             .arg(threadName)
                             .arg(_part)
                             .arg(_nntpFile->path()));
                // A large interrupted post can contain hundreds of thousands
                // of consecutive completed parts. Iteration keeps that normal
                // resume path at constant stack depth.
                continue;
            }
            NntpArticle *article = new NntpArticle(_nntpFile,
                                                   _part,
                                                   pos,
                                                   bytesRead,
                                                   _obfuscateArticles ? nullptr : &_from,
                                                   _obfuscateArticles);
            return article;
        } else {
            if (_ngPost->debugFull())
                _log(tr("[%1] finished processing file %2").arg(threadName).arg(_nntpFile->path()));

            _file->close();
            delete _file;
            _file = nullptr;
            _nntpFile = nullptr;
        }
    }
}

bool PostingJob::_initPosting()
{
    // A resume without a proven original boundary must never silently fall
    // back to the current global ARTICLE_SIZE: that would re-number parts and
    // combine already-posted and new segments into a corrupt NZB.
    if (_articleSizeBytes <= 0) {
        if (_resumeFromHistory) {
            _error(tr("Resume aborted: the original article size is missing or inconsistent in "
                      "history. Nothing was posted because resuming with another size would "
                      "corrupt the post."));
        } else {
            _error(tr("Posting aborted: ARTICLE_SIZE must be a positive integer."));
        }
        return false;
    }

    if (_resumeFromHistory && _options.resumePasswordUnavailable) {
        _error(tr("Resume aborted: this post advertised an archive password, but it was not "
                  "stored and could not be recovered from the existing NZB. Nothing was posted "
                  "because the consolidated NZB would lose the password."));
        return false;
    }

    // initialize buffer and nzb file. A queued post keeps the destination its
    // admission chose and reserved: never another name here (lot C5.9).
    if (!_overwriteNzb && !_queueRuntime) {
        QFileInfo fi(_nzbFilePath);
        if (fi.exists()) {
            QString baseName = fi.completeBaseName();
            ushort nbDuplicates = 1;
            do {
                _nzbFilePath = QString("%1/%2_%3.nzb")
                                   .arg(fi.absolutePath())
                                   .arg(baseName)
                                   .arg(nbDuplicates++);
                fi = QFileInfo(_nzbFilePath);
            } while (fi.exists());

            _nzbFilePath = fi.absoluteFilePath();
        }
    }
    if (_queueRuntime) {
        // Never the destination: the deliverable is published from the history
        // once the result is durable. The stream goes to a private scratch file,
        // kept for a recovery, named without any secret.
        // Inside the destination folder only: a folder that does not exist is
        // not created, and opening fails as it always did.
        const QDir destination = QFileInfo(_nzbFilePath).absoluteDir();
        const QDir work(destination.filePath(QStringLiteral(".ngpost-work")));
        if (destination.exists())
            destination.mkdir(QStringLiteral(".ngpost-work"));
        _scratchNzbPath = work.filePath(
            QStringLiteral("%1-%2-%3.nzb")
                .arg(_context.postId)
                .arg(_context.runId.left(8))
                .arg(QUuid::createUuid().toString(QUuid::Id128).left(8)));
        _nzb = new QFile(_scratchNzbPath);
    } else if (_resumeFromHistory) {
        // Never truncate the last usable NZB before the consolidated history
        // rewrite has succeeded. The streamed retry contains only the missing
        // files, so it is diagnostic scratch data, not a deliverable NZB.
        auto *scratch = new QTemporaryFile(
            QFileInfo(_nzbFilePath).absoluteDir().filePath(QStringLiteral(".ngpost-resume-XXXXXX.nzb")));
        scratch->setAutoRemove(true);
        _nzb = scratch;
    } else {
        _nzb = new QFile(_nzbFilePath);
    }

    // A resumed job can wait a long time in the queue after its plan was built,
    // so the sources are checked again here, right before being read. Posting
    // the remaining parts of a file that changed meanwhile would produce an nzb
    // nobody can reassemble.
    //
    // One bad source aborts the WHOLE resume. Merely leaving it out would let
    // the other files finish, and a post missing a file would then be recorded
    // as a success. The post stays resumable: put the source back as it was and
    // run the resume again.
    if (_resumeFromHistory) {
        QStringList changed;
        for (QFileInfo const &file : _files) {
            const QString path = file.absoluteFilePath();
            if (!_resumeFileStatesByPath.value(path).matches(QFileInfo(path)))
                changed << path;
        }
        if (!changed.isEmpty()) {
            _error(tr("Resume aborted: %1 changed or disappeared since the post was "
                      "interrupted. Nothing was posted; restore the file and resume again.")
                       .arg(changed.join(QStringLiteral(", "))));
            return false;
        }
    }

    _nbFiles = static_cast<uint>(_files.size());

    // Size of what is really posted, known here because _files is now the final
    // upload list (rar + par2, or the sources + par2 without compression). The
    // QFileInfo entries carry a cached stat and the rar/par2 volumes were just
    // written by an external process, so ask the filesystem again.
    _postSizeBytes = 0;
    for (QFileInfo const &file : _files) {
        QString const path = file.absoluteFilePath();
        if (_copiedNfoPaths.contains(path))
            continue; // posted, but not part of the archive
        _postSizeBytes += static_cast<quint64>(QFileInfo(path).size());
    }

    if (_historyPostId && _ngPost->historyService()) {
        PostHistoryService *history = _ngPost->historyService();
        QString err;
        // The nzb may just have been renamed to <name>_1.nzb, after the history
        // row was created with the original path.
        if (_nzbFilePath != _options.nzbFilePath
            && !history->updatePostNzbPath(_historyPostId, _nzbFilePath, &err)) {
            _historyDataUnreliable = true;
            _warn(tr("History: could not update the nzb path of post %1: %2")
                      .arg(_historyPostId)
                      .arg(err));
        }
        // Only the first attempt knows the size of the whole post. A resume
        // sees the leftovers only, and would record them as the whole size if
        // the first attempt never got to write it.
        if (!_resumeFromHistory
            && !history->setPostSizeIfUnset(_historyPostId,
                                            static_cast<qint64>(_postSizeBytes),
                                            &err)) {
            _historyDataUnreliable = true;
            _warn(tr("History: could not record the size of post %1: %2")
                      .arg(_historyPostId)
                      .arg(err));
        }
    }

    // initialize the NntpFiles (active objects)
    _filesToUpload.reserve(static_cast<int>(_nbFiles));
    uint fileNum = 0;
    int nbGroups = _grpList.size();
    for (const QFileInfo &file : _files) {
        ++fileNum;
        const ResumeFileState resumeState =
            _resumeFileStatesByPath.value(file.absoluteFilePath());
        const bool useResumeState = _resumeFromHistory && resumeState.historyFileId;
        const uint displayFileNum = useResumeState && resumeState.ordinal > 0
            ? static_cast<uint>(resumeState.ordinal)
            : fileNum;
        const uint displayNbFiles = useResumeState && resumeState.totalFiles > 0
            ? static_cast<uint>(resumeState.totalFiles)
            : _nbFiles;
        QList<QString> fileGroups;
        if (useResumeState && !resumeState.groups.isEmpty()) {
            fileGroups = resumeState.groups;
        } else if (_frozenGroups.contains(file.absoluteFilePath())) {
            fileGroups = _frozenGroups.value(file.absoluteFilePath()); // its manifest's
        } else {
            fileGroups = _obfuscateArticles && _options.groupPolicyPerFile && nbGroups > 1
                ? QStringList(_grpList.at(QRandomGenerator::global()->bounded(nbGroups)))
                : _grpList;
        }

        NntpFile *nntpFile = new NntpFile(this,
                                          file,
                                          displayFileNum,
                                          displayNbFiles,
                                          decimalPadding(displayNbFiles),
                                          fileGroups);
        connect(nntpFile,
                &NntpFile::allArticlesArePosted,
                this,
                &PostingJob::onNntpFilePosted,
                Qt::QueuedConnection);
        connect(nntpFile,
                &NntpFile::errorReadingFile,
                this,
                &PostingJob::onNntpErrorReading,
                Qt::QueuedConnection);
        if (_ngPost->_dispFilesPosting && _ngPost->debugMode())
            connect(nntpFile,
                    &NntpFile::startPosting,
                    this,
                    &PostingJob::onNntpFileStartPosting,
                    Qt::QueuedConnection);

        nntpFile->setHistoryFileId(registerHistoryFile(static_cast<int>(fileNum), file, nntpFile));
        if (useResumeState) {
            for (uint part : resumeState.postedParts)
                nntpFile->markAlreadyPosted(part);
        }
        _filesToUpload.enqueue(nntpFile);
        _nbArticlesTotal += nntpFile->nbArticles();
    }
    _countArticlesPostedBefore();
    emit articlesNumber(nbArticlesOfPost()); // the range of its progress bar
    return true;
}

void PostingJob::_countArticlesPostedBefore()
{
    if (!_resumeFromHistory)
        return;
    // Its progress is the whole post's: a resume does not start from 0 %.
    for (const NntpFile *nntpFile : std::as_const(_filesToUpload)) {
        const ResumeFileState state = _resumeFileStatesByPath.value(nntpFile->path());
        if (state.historyFileId)
            _nbArticlesConfirmedBefore += static_cast<uint>(state.postedParts.size());
    }
    for (const uint nbArticles : std::as_const(_options.resumeCompletedFiles))
        _nbArticlesOfCompletedFiles += nbArticles;
    _nbArticlesConfirmedBefore += _nbArticlesOfCompletedFiles;
}

void PostingJob::_abortBeforeTransfer(bool keepResumeResumable)
{
    // Finalize fresh failures, preserving the original history for a resume.
    if (!keepResumeResumable)
        _finishPosting();
    // No transfer owns these generated files yet; release them for a retry.
    if (!_resumeFromHistory && !_timeStart.isValid())
        _cleanCompressDir();
    emit postingFinished();
}

void PostingJob::_finishPosting()
{
    _ngPost->flushConnectionRetries();
#ifdef __DEBUG__
    qDebug() << "[MB_TRACE][PostingJob::_finishPosting]";
#endif
    // Finalising twice would count the transfer duration twice and rewrite the
    // final status; several paths can reach here (last file posted, read error
    // on the last file, connection lost, user stop).
    if (_finishedAtWall.isValid())
        return;
    if (_queueRuntime) {
        // Its controller records the result, publishes the NZB and runs what
        // follows, each step once it is durable (plan_queue.md §6.2).
        _stopProducers();
        _closeNzbStream();
        return;
    }
    _stopProducers();
    _recordHistoricalResult();

    // 2.: close nzb file
    _closeNzb();

    if (_ngPost->debugMode())
        _log("All posters stopped...");

#ifdef __DEBUG__
    _log("All connections are closed...");
#endif
    _reportUnpostedFiles();
    if (_filesToUpload.isEmpty() && _filesInProgress.isEmpty() && _filesFailed.isEmpty())
        _afterCompletePost();
}

//! The end of the transfer itself: the duration frozen, every producer stopped
//! and joined, the history flushed. Each in-flight article is classified by the
//! closing of its transport. No result is recorded and nothing is published.
void PostingJob::_stopProducers()
{
    _finishedAtWall = QDateTime::currentDateTime();

    // A job may be stopped while still paused. resume() normally accounts for
    // the pause, but in that terminal path it is never called again; without
    // this, the exported active duration and average speed include the whole
    // final pause.
    if (MB_LoadAtomic(_isPaused) && _pauseTimer.isValid()) {
        _pauseDuration += _pauseTimer.elapsed();
        _pauseTimer.invalidate();
        _isPaused = 0x0;
        _pauseReason = PauseReason::None;
    }

    _stopPosting = 0x1;
    _activeMsAtEnd = _activeMs(); // the transfer time, frozen once

    if (_timeStart.isValid() && _postFinished && _filesFailed.isEmpty()) {
        _nbArticlesUploaded = _nbArticlesTotal; // we might not have processed the last onArticlePosted
        _uploadedSize = _totalSize;
    }

    if (_ngPost->debugMode())
        _log("Finishing posting...");

    _ngPost->_finishPosting(); // to update progress bar

    for (NntpConnection *con : _nntpConnections) {
        if (con->thread() == QThread::currentThread())
            con->onKillConnection();
        else
            QMetaObject::invokeMethod(con, "onKillConnection", Qt::BlockingQueuedConnection);
    }

    // 3.: close all the connections (they're living in the _threadPool)
    for (Poster *poster : _posters)
        poster->stopThreads();

    _historyFlushed = _flushHistoryService();

    // Closing the transports above classifies every in-flight article before
    // the final CLI counters are produced.
    if (_timeStart.isValid())
        _printStats();
}

PostingJob::TransferOutcome PostingJob::transferOutcome() const
{
    TransferOutcome outcome;
    if (_postFinished)
        outcome.result = hasPostFinishedSuccessfully() ? QStringLiteral("success")
                                                       : QStringLiteral("partial");
    else
        // As the historical job: stopped once it sent something, a post failed
        // (and stays resumable); stopped before, it was cancelled.
        outcome.result = _cancelRequested && !_timeStart.isValid() ? QStringLiteral("cancelled")
                                                                   : QStringLiteral("failed");
    outcome.endCause = _cancelRequested && !_postFinished ? QStringLiteral("user_stop")
                                                          : QStringLiteral("normal");
    outcome.avgSpeed = avgSpeed();
    outcome.activeMs = _activeMsAtEnd >= 0 ? _activeMsAtEnd : _activeMs();
    outcome.transferred = _timeStart.isValid();
    outcome.flushed = _historyFlushed;
    return outcome;
}

qint64 PostingJob::_activeMs() const
{
    if (!_timeStart.isValid())
        return 0;
    const qint64 activeMs = _timeStart.elapsed() - _pauseDuration;
    return activeMs > 0 ? activeMs : 0;
}

//! The historical job queue: the result of the post, recorded by the job.
void PostingJob::_recordHistoricalResult()
{
    if (!_historyPostId || !_ngPost->historyService())
        return;
    QString status;
    if (_postFinished)
        status = hasPostFinishedSuccessfully() ? QStringLiteral("success")
                                               : QStringLiteral("partial");
    else
        status = QStringLiteral("failed");
    // Added, not set: a resumed post transfers in several sittings.
    const qint64 activeSeconds = (_activeMsAtEnd >= 0 ? _activeMsAtEnd : _activeMs()) / 1000;
    // One transaction: a crash in between must not leave a finished post
    // whose duration was never recorded.
    QString err;
    if (!_ngPost->historyService()
             ->finalizePost(_historyPostId, status, avgSpeed(), activeSeconds, &err)) {
        _historyDataUnreliable = true;
        // The post itself went out; say so rather than fail the run, but
        // say it: the history is what resume and the record sheets read.
        _warn(tr("History: could not record the outcome of post %1: %2")
                  .arg(_historyPostId)
                  .arg(err));
    }
}

//! 5.: print out the list of files that havn't been posted (in case of
//! disconnection).
void PostingJob::_reportUnpostedFiles()
{
    int nbPendingFiles = _filesToUpload.size() + _filesInProgress.size() + _filesFailed.size();
    if (!nbPendingFiles)
        return;
    _error(tr("ERROR: there were %1 on %2 that havn't been posted:")
               .arg(nbPendingFiles)
               .arg(_nbFiles));
    bool isDebugMode = _ngPost->debugMode();
    for (NntpFile *file : _filesInProgress) {
        QString msg = QString("  - %1").arg(file->stats());
        if (isDebugMode)
            msg += QString(" (fInProgress%1)").arg(file->missingArticles());
        _error(msg);
    }
    for (NntpFile *file : _filesToUpload) {
        QString msg = QString("  - %1").arg(file->stats());
        if (isDebugMode)
            msg += QString(" (fToUpload%1)").arg(file->missingArticles());
        _error(msg);
    }
    for (NntpFile *file : _filesFailed) {
        QString msg = QString("  - %1").arg(file->stats());
        if (isDebugMode)
            msg += QString(" (fFailed%1)").arg(file->missingArticles());
        _error(msg);
    }
    _error(tr("you can try to repost only those and concatenate the nzb with the current one ;)"));
}

//! What this post is about to publish at @p path, by the identity of its
//! staged file: recorded first, or not published at all (an output its
//! history cannot tell as its own could be posted again by a watcher).
bool PostingJob::_recordOutputIdentity(const QString &role,
                                       const QString &path,
                                       const std::optional<NativeFileIdentity> &identity)
{
    QString err;
    if (identity
        && _ngPost->historyService()
               ->recordOutputIdentity(_historyPostId, role, path, identity->toJson(), &err))
        return true;
    _warn(tr("%1 is not published: the history could not record it (%2)")
              .arg(path, err.isEmpty() ? QStringLiteral("no identity") : err));
    return false;
}

//! A queued post's NFO next to its NZB (lot C5.9c): copied whole under a
//! temporary name, then published over nothing unless overwriting is allowed.
//! A failure is said and does not fail the post.
void PostingJob::_publishNfoNextToNzb()
{
    const QString destPath = adjacentNfoPath(_nzbFilePath);
    const QString staged = atomicpublish::stagingPath(destPath);
    if (!QDir().mkpath(atomicpublish::folderOf(destPath)) || !_stageCopy(_nfoSrcToCopy, staged)) {
        QFile::remove(staged);
        _error(tr("Couldn't copy nfo %1 to %2").arg(_nfoSrcToCopy, destPath));
        return;
    }
    // Known by what it is before it takes its name (lot C5.11): a watcher
    // seeing it late, here or in another instance, knows it is ours.
    if (!_recordOutputIdentity(QStringLiteral("metadata"),
                               destPath,
                               NativeFileIdentity::of(staged))) {
        QFile::remove(staged);
        return;
    }
    _ngPost->ignoreMonitorPath(destPath);
    const atomicpublish::Result result = atomicpublish::publish(staged, destPath, _overwriteNzb);
    if (!result.published()) // what is there, if anything, is not ours
        _ngPost->stopIgnoringMonitorPath(destPath);
    if (result.published())
        _log(tr("Copied nfo file %1 next to the nzb: %2").arg(_nfoSrcToCopy, destPath));
    else if (result.outcome == atomicpublish::Outcome::Exists)
        _error(tr("Did not copy the nfo next to the nzb: %1 is already there").arg(destPath));
    else
        _error(tr("Couldn't copy nfo %1 to %2").arg(_nfoSrcToCopy, destPath));
    if (result.outcome == atomicpublish::Outcome::PublishedUnsynced)
        _warn(
            tr("The nfo was copied to %1, but its folder could not be made durable").arg(destPath));
    if (result.stagedLeft)
        _warn(tr("A temporary file was left next to the nzb: %1").arg(staged));
}

//! @p source copied whole into new file @p staged, writable whatever the
//! rights of the source, and made durable.
bool PostingJob::_stageCopy(const QString &source, const QString &staged)
{
    QFile from(source);
    QFile to(staged);
    if (!from.open(QIODevice::ReadOnly) || !to.open(QIODevice::WriteOnly | QIODevice::NewOnly))
        return false;
    while (!from.atEnd()) {
        const QByteArray chunk = from.read(1 << 16);
        if (chunk.isEmpty() || to.write(chunk) != chunk.size())
            return false;
    }
    return from.error() == QFileDevice::NoError && atomicpublish::syncFile(to);
}

//! What a complete post allows once its NZB exists: the .nfo next to it, and
//! the deletion of its sources when asked.
void PostingJob::_afterCompletePost()
{
    if (!_postFinished)
        return;
    if (!_nfoSrcToCopy.isEmpty())
        _copyNfoNextToNzb();
    if (MB_LoadAtomic(_delFilesAfterPost))
        _delOriginalFilesOfCompletePost();
}

void PostingJob::_delOriginalFilesOfCompletePost()
{
    // A file with a failed article is neither pending nor in _filesFailed: it
    // is finished, its NZB entry is skipped, and _postFinished comes true all
    // the same. Deleting on _postFinished alone removed the only complete copy
    // of what the post was missing. Generated archives are not concerned: the
    // temporary folder keeps its own rules, see _cleanCompressDir().
    if (!hasPostFinishedSuccessfully() || nbArticlesUnknown() > 0) {
        _error(tr("Not deleting the posted files: %1 article(s) failed or are unconfirmed. "
                  "Resume the post from the history once the problem is solved.")
                   .arg(_nbArticlesFailed + nbArticlesUnknown()));
        return;
    }
    // Queue runtime (lot C5.6): sources a tool read go only once that tool and
    // everything it started are proven stopped, and the history holds it.
    if (_queueRuntime && (!_toolStopProven() || !preparedSetStopProven())) {
        _error(tr("Not deleting the posted files: nothing proves that their archive or PAR2 "
                  "tool, and everything it started, stopped using them."));
        return;
    }
    if (_queueRuntime) {
        _deleteInventoriedSources();
        return;
    }
    _delOriginalFiles();
}

//! A queued post's sources, deleted only as they were when it was queued (lot
//! C5.11): each file of the inventory still that very file, unchanged, under
//! folders still those very folders; then each listed folder left empty,
//! deepest first. Never a link followed, never a folder emptied whole:
//! whatever is not listed, or changed, stays and is said.
void PostingJob::_deleteInventoriedSources()
{
    PostHistoryService *history = _ngPost->historyService();
    QString err;
    bool inUse = true;
    if (!history || !history->sourcesInUse(_historyPostId, _context.setId, &inUse, &err) || inUse) {
        _error(tr("Not deleting the posted files: an archive or PAR2 tool, or a rename, may "
                  "still be using them %1")
                   .arg(err.isEmpty() ? QString() : QStringLiteral("(%1)").arg(err)));
        return;
    }
    const QList<PostHistoryStore::InventoryEntry> inventory = history->sourceInventory(
        _historyPostId,
        &err);
    if (inventory.isEmpty()) {
        _error(tr("Not deleting the posted files: nothing recorded when the post was queued "
                  "tells what they were"));
        return;
    }
    // Held by this post, destructively, all along: no other post may use them.
    for (const PostHistoryStore::InventoryEntry &entry : inventory)
        if (entry.parent < 0
            && !history->holdsPlace(_historyPostId, QStringLiteral("source"), entry.path, &err)) {
            _error(tr("Not deleting the posted files: %1").arg(err));
            return;
        }
    QHash<int, const PostHistoryStore::InventoryEntry *> bySequence;
    for (const PostHistoryStore::InventoryEntry &entry : inventory)
        bySequence.insert(entry.sequence, &entry);
    // Still what it was: a folder the same folder, a file the same file, unchanged.
    auto still = [](const PostHistoryStore::InventoryEntry &entry) {
        NativeFileIdentity there;
        const auto recorded = NativeFileIdentity::fromJson(entry.identityJson);
        if (!recorded
            || NativeFileIdentity::probe(entry.path, &there)
                != NativeFileIdentity::Presence::Present
            || there.link || there.directory != entry.isDir)
            return false;
        return entry.isDir ? recorded->sameFile(there) : recorded->unchanged(there);
    };
    auto underItsFolders = [&](const PostHistoryStore::InventoryEntry &entry) {
        for (int parent = entry.parent; parent >= 0;) {
            const PostHistoryStore::InventoryEntry *folder = bySequence.value(parent);
            if (!folder || !still(*folder))
                return false;
            parent = folder->parent;
        }
        return true;
    };
    QStringList kept;
    // A source never listed (a link, a device...) is never deleted: said so.
    QSet<QString> roots;
    for (const PostHistoryStore::InventoryEntry &entry : inventory)
        if (entry.parent < 0)
            roots.insert(QDir::cleanPath(entry.path));
    for (const QFileInfo &source : std::as_const(_options.files))
        if (!roots.contains(QDir::cleanPath(source.absoluteFilePath())))
            kept << source.absoluteFilePath();
    int deleted = 0;
    for (const PostHistoryStore::InventoryEntry &entry : inventory) {
        if (entry.isDir)
            continue;
        if (underItsFolders(entry) && still(entry) && QFile::remove(entry.path))
            ++deleted;
        else
            kept << entry.path;
    }
    // Folders: the deepest first (later in the inventory), only when left empty.
    for (auto it = inventory.crbegin(); it != inventory.crend(); ++it) {
        if (!it->isDir)
            continue;
        if (underItsFolders(*it) && still(*it) && QDir().rmdir(it->path))
            ++deleted;
        else
            kept << it->path;
    }
    _log(tr("Deleted %1 posted source entries").arg(deleted));
    if (!kept.isEmpty())
        _warn(tr("Not deleted, changed or holding something else since the post was queued: %1")
                  .arg(kept.join(QStringLiteral(", "))));
}

void PostingJob::_closeNzb()
{
    if (!_nzb)
        return;
    if (_nzb->isOpen()) {
        _closeNzbStream();
        const bool nzbReady = _publishNzb(nullptr);
        _runPostActions(nzbReady);
    }
    delete _nzb;
    _nzb = nullptr;
}

//! The streamed NZB is complete: for a resume it is only scratch data.
void PostingJob::_closeNzbStream()
{
    if (!_nzb || !_nzb->isOpen())
        return;
    _nzbStream << "</nzb>\n";
    _nzb->close();
}

//! The deliverable, rebuilt from the history: what a resume or a crash can
//! rely on. False when no reliable NZB exists, with @p error saying why.
bool PostingJob::_publishNzb(QString *error)
{
    bool nzbReady = !(_resumeFromHistory && _historyDataUnreliable);
    if (!nzbReady) {
        const QString message = tr("Could not consolidate the resumed NZB because its history is "
                                   "incomplete; the previous NZB was left untouched.");
        _error(message);
        if (error)
            *error = message;
    }
    if (_historyPostId && _ngPost->historyService() && !_historyDataUnreliable) {
        QStringList warnings;
        QString err;
        const QString livePassword = _rarPass.isEmpty() ? _options.declaredPassword : _rarPass;
        if (!_ngPost->historyService()->regenerateNzbToFile(_historyPostId,
                                                            _nzbFilePath,
                                                            true,
                                                            &warnings,
                                                            &err,
                                                            livePassword)) {
            const QString message = tr("Could not regenerate final NZB from history: %1").arg(err);
            _error(message);
            if (error)
                *error = message;
            // A fresh post still has its complete streamed NZB. A
            // resume deliberately streamed only to a scratch file and
            // therefore has no new deliverable until consolidation
            // succeeds.
            if (_resumeFromHistory)
                nzbReady = false;
        }
        for (const QString &warning : warnings)
            _error(tr("NZB history warning: %1").arg(warning));
    }
    return nzbReady;
}

//! The post info file and the post commands, once the NZB they describe exists.
void PostingJob::_runPostActions(bool nzbReady)
{
    // Consolidated once, then used by both the post info file and the
    // post commands: they must describe the same post, and for a
    // resume that means the whole post, not the leftovers.
    bool postInfoReady = nzbReady;
    if (_ngPost->needsPostInfoData(_options))
        postInfoReady = postInfoReady && _buildFinalPostInfoData();
    // Written before the post commands so a script can pick it up with
    // __postInfoPath__, and only when an nzb exists: a post info file
    // without its nzb would describe nothing.
    if (postInfoReady) {
        _writePostInfoFile();
        _postActionsQueued = _ngPost->doNzbPostCMD(this);
    }
}

// --- queue runtime (plan_queue.md §6.2: F1, F2, then the work after F3) -------------

PostingJob::TransferOutcome PostingJob::finishTransfer()
{
    if (!_finishedAtWall.isValid()) {
        _ngPost->flushConnectionRetries();
        _stopProducers();
        _closeNzbStream();
    }
    return transferOutcome();
}

void PostingJob::flushHistoryLater(const std::function<void(bool flushed)> &done)
{
    PostHistoryService *history = _ngPost->historyService();
    if (!history) {
        _historyFlushed = true;
        QMetaObject::invokeMethod(this, [done] { done(true); }, Qt::QueuedConnection);
        return;
    }
    history->flushLater(this, [this, done](bool ok, const QString &) {
        _historyFlushed = _historyFlushed || ok;
        done(ok);
    });
}

bool PostingJob::publishDeliverable(QString *error)
{
    if (!_queueRuntime)
        return _publishNzb(error);
    // Nothing was sent: there is nothing to publish, but a repaired
    // finalization publishes what an earlier session sent (lot C6.5).
    if (_finalizationRepair)
        return _publishRepairedDeliverable(error);
    if (!_timeStart.isValid())
        return true;
    return _publishFromHistory(error);
}

namespace
{
enum class RepairedDeliverable {
    None,
    Refused,
    Publish
};

//! What a repaired F2 does with what its history holds (lot C6.5).
RepairedDeliverable repairedDeliverable(const PostHistoryStore::DeliverableFacts &facts,
                                        bool succeeded)
{
    if (!facts.posted) {
        // A success with nothing posted left contradicts itself: said, never
        // taken for done. Otherwise nothing is published, and whatever NZB
        // is already there (an empty one, or one the history no longer
        // backs) is left as it is.
        return succeeded ? RepairedDeliverable::Refused : RepairedDeliverable::None;
    }
    // Rebuilt only from a whole manifest whose posted articles NZBs can name,
    // and, for a run that succeeded, with every article of it posted.
    return facts.engaged && facts.intact && (!succeeded || facts.complete)
        ? RepairedDeliverable::Publish
        : RepairedDeliverable::Refused;
}
} // namespace

bool PostingJob::_publishRepairedDeliverable(QString *error)
{
    PostHistoryService *history = _ngPost->historyService();
    QString err = QStringLiteral("no history");
    // Its own facts are durable already: never held by the confirmations
    // another transfer still has on their way.
    const auto facts = history && _historyPostId
        ? history->deliverableFacts(_historyPostId, _context.runId, &err)
        : std::nullopt;
    if (!facts) {
        // The history cannot tell: the queue waits for it, nothing is decided.
        if (error)
            *error = queue::stepError(queue::kStepStoreFailed, err);
        return false;
    }
    // The result F1 recorded for this very run, not this runtime that sent
    // nothing nor the post's status: what its post info sheet goes by too.
    _repairSucceeded = facts->result == QLatin1String("success");
    switch (repairedDeliverable(*facts, _repairSucceeded)) {
    case RepairedDeliverable::None: return true; // none to publish, none touched
    case RepairedDeliverable::Refused:
        // Never rebuilt from what remains: the NZB there stays as it is.
        if (error)
            *error = NgPost::tr("the history no longer holds every file of post %1")
                         .arg(_historyPostId);
        return false;
    case RepairedDeliverable::Publish: break;
    }
    if (_repairNeedsSecret && _repairSecret.isEmpty()) {
        // Read again at each attempt: its NZB may be readable again since.
        QString why;
        _repairSecret = _ngPost->_provenSecretOf(_historyPostId, &why);
        if (_repairSecret.isEmpty()) {
            if (error)
                *error = why;
            return false;
        }
    }
    return _publishFromHistory(error, false);
}

QString PostingJob::_livePassword() const
{
    if (!_rarPass.isEmpty())
        return _rarPass;
    // A repaired finalization's, read from what the post proves its own.
    return _options.declaredPassword.isEmpty() ? _repairSecret : _options.declaredPassword;
}

bool PostingJob::_publishFromHistory(QString *error, bool flushFirst)
{
    if (_historyDataUnreliable || !_historyPostId || !_ngPost->historyService()) {
        if (error)
            *error = tr("Could not consolidate the resumed NZB because its history is incomplete; "
                        "the previous NZB was left untouched.");
        return false;
    }
    QStringList warnings;
    QString err;
    const QString livePassword = _livePassword();
    // Over what is there only when overwriting is allowed, or when it is the
    // NZB this post wrote there itself and nobody changed (lot C5.9c).
    // Allowed to overwrite what was there: once it published there itself,
    // only its own, never a file put there since; read from what the history
    // knows, so the same after a restart (reviews 84.1, 85.1).
    const auto replace = _overwriteNzb ? PostHistoryService::NzbReplace::OwnWhereRecorded
                                       : PostHistoryService::NzbReplace::Own;
    // Ours before it appears: a watched folder never posts it (lot C5.11);
    // left to the watcher to consume once it is there.
    _ngPost->ignoreMonitorPath(_nzbFilePath);
    bool published = false;
    bool storeFailed = false;
    if (!_ngPost->historyService()->publishNzb(_historyPostId,
                                               _nzbFilePath,
                                               replace,
                                               true,
                                               &warnings,
                                               &err,
                                               livePassword,
                                               &published,
                                               &storeFailed,
                                               flushFirst)) {
        // Nothing of ours took that name: whatever is there is not ours.
        if (!published)
            _ngPost->stopIgnoringMonitorPath(_nzbFilePath);
        for (const QString &warning : warnings)
            _error(tr("NZB history warning: %1").arg(warning));
        const QString why = tr("Could not regenerate final NZB from history: %1").arg(err);
        if (storeFailed) {
            // The history, not the NZB, failed: the queue waits and asks again
            // (lot C6.5); said here, the pause only names its cause.
            _error(why);
            if (error)
                *error = queue::stepError(queue::kStepStoreFailed, why);
            return false;
        }
        if (error)
            *error = why;
        return false;
    }
    for (const QString &warning : warnings)
        _error(tr("NZB history warning: %1").arg(warning));
    _repairPublished = _finalizationRepair;
    // Its info file's place, while the post is still queued (lot C5.9d).
    _reservePostInfo();
    // Published and confirmed: the streamed copies and header witnesses of
    // its runs served their purpose (lot C5.10), each removed only where it
    // is still the file that run wrote.
    NativeFileIdentity there;
    if (_scratchIdentity
        && NativeFileIdentity::probe(_scratchNzbPath, &there)
            == NativeFileIdentity::Presence::Present
        && !there.link && _scratchIdentity->sameFile(there))
        QFile::remove(_scratchNzbPath);
    _dropRunHeaders();
    if (!_scratchNzbPath.isEmpty())
        QDir().rmdir(QFileInfo(_scratchNzbPath).absolutePath()); // only if now empty
    return true;
}

void PostingJob::runPostFinalizationWork(bool nzbReady)
{
    if (_finalizationRepair) {
        // Its sheet only, never over another file; what else may have run
        // before the earlier session ended is never run again (lot C6.5).
        if (nzbReady && _buildFinalPostInfoData())
            _writePostInfoFile();
        if (_ngPost->hasPostActionsConfigured())
            _warn(tr("The post commands and the NZB upload of %1 are not run for a post "
                     "finished from its history; run them by hand if they are needed.")
                      .arg(_nzbName));
        if (MB_LoadAtomic(_delFilesAfterPost))
            _warn(tr("The sources of %1 are not deleted for a post finished from its history; "
                     "delete them by hand if they are no longer needed.")
                      .arg(_nzbName));
        return;
    }
    _runPostActions(nzbReady);
    _reportUnpostedFiles();
    if (nzbReady && _filesToUpload.isEmpty() && _filesInProgress.isEmpty()
        && _filesFailed.isEmpty())
        _afterCompletePost();
}

PostInfoData PostingJob::postInfoData() const
{
    // Once consolidated, that is the truth for everyone: the sheet, the post
    // commands and the json they receive.
    if (_finalPostInfoDataReady) {
        PostInfoData data = _finalPostInfoData;
        data.postInfoPath = _postInfoFilePath; // written after the merge
        return data;
    }
    return _livePostInfoData();
}

PostInfoData PostingJob::_livePostInfoData() const
{
    PostInfoData data;
    data.originalPath = _originalDirectory;
    data.sourcePath   = sourcePath();
    data.originalName = sourceName();

    const QFileInfo nzbFi(_nzbFilePath);
    data.nzbPath     = _nzbFilePath;
    data.nzbDir      = nzbFi.absolutePath();
    data.nzbName     = nzbFi.completeBaseName();
    data.nzbFileName = nzbFi.fileName();

    data.rarName = _rarName;
    data.rarPass = _livePassword();
    data.groups  = groups();
    // the poster declared in the nzb; under article obfuscation the real From:
    // of each article is random and differs from this one
    data.nzbPoster = nzbPoster();
    data.status    = _postFinished
                         ? (hasPostFinishedSuccessfully() ? QStringLiteral("success")
                                                          : QStringLiteral("partial"))
                         : QStringLiteral("failed");
    data.avgSpeed   = avgSpeed();
    data.appVersion = QString(APP_VERSION);

    data.postSizeBytes    = static_cast<qint64>(_postSizeBytes);
    data.legacySizeBytes  = _totalSize;
    data.par2Pct          = _options.describedPar2Pct();
    data.nbFiles          = _nbFiles;
    data.nbArticles       = _nbArticlesTotal;
    data.nbArticlesFailed = _nbArticlesFailed;
    data.nbArticlesPosted = _nbArticlesUploaded > _nbArticlesFailed
                                ? _nbArticlesUploaded - _nbArticlesFailed
                                : 0;
    data.durationSec = _timeStart.isValid() ? (_timeStart.elapsed() - _pauseDuration) / 1000 : 0;
    data.historyPostId = _historyPostId;

    data.startedAt  = _startedAtWall;
    data.finishedAt = _finishedAtWall.isValid() ? _finishedAtWall : QDateTime::currentDateTime();

    data.meta       = _options.meta;
    data.inputPaths = _options.inputPaths;
    // Empty while the post info file itself is being rendered (it does not
    // exist yet), filled in for the post commands that run right after.
    data.postInfoPath = _postInfoFilePath;
    return data;
}

//! Merges what the history knows into what this job knows, once, and caches
//! it. For a resume the live job only holds the leftovers: size, counters and
//! dates would describe the retry rather than the post.
bool PostingJob::_buildFinalPostInfoData()
{
    if (_finalPostInfoDataReady)
        return true;

    PostInfoData data = _livePostInfoData();
    // A resume holds only the leftovers, a repaired finalization nothing at
    // all: the history alone describes the post (lot C6.5).
    const bool historyOnly = _resumeFromHistory || _finalizationRepair;

    // The history holds the consolidated counters and, for a resume, the only
    // view of the whole post. The live job stays authoritative for the final
    // nzb path and for a password that HISTORY_STORE_PASSWORDS chose not to
    // keep.
    if (_historyPostId && _ngPost->historyService() && !_historyDataUnreliable) {
        PostHistoryStore::PostInfoRecord record;
        QString err;
        // A repaired finalization's facts are durable already: never held by
        // the confirmations another transfer has on their way (lot C6.5).
        PostHistoryService *history = _ngPost->historyService();
        const bool loaded = _finalizationRepair
            ? history->loadRecordedPostInfo(_historyPostId, &record, &err)
            : history->loadPostInfoRecord(_historyPostId, &record, &err);
        if (loaded) {
            PostInfoData fromHistory    = record.toPostInfoData();
            fromHistory.nzbPath         = data.nzbPath;
            fromHistory.nzbDir          = data.nzbDir;
            fromHistory.nzbName         = data.nzbName;
            fromHistory.nzbFileName     = data.nzbFileName;
            // A resumed job only sees the remaining upload files; its live
            // originalDirectory therefore describes the retry, not the post.
            // Keep the original path reconstructed from the post_info row.
            if (!historyOnly) {
                fromHistory.originalPath = data.originalPath;
                // A fresh job still owns the raw inputs and the historical
                // meaning of __sizeInByte__. A resumed job only owns the
                // remaining files, so replacing either value there would turn
                // the consolidated description back into a retry-only view.
                fromHistory.legacySizeBytes = data.legacySizeBytes;
                fromHistory.inputPaths      = data.inputPaths;
            }
            if (fromHistory.rarPass.isEmpty())
                fromHistory.rarPass = data.rarPass;
            if (fromHistory.meta.isEmpty())
                fromHistory.meta = data.meta;
            data = fromHistory;
        } else if (historyOnly) {
            // A resumed job only holds the leftovers: describing them as if
            // they were the whole post would be a lie.
            _warn(tr("Post info: could not read the history of post %1 (%2); a resumed post "
                     "cannot be described without it.")
                      .arg(_historyPostId)
                      .arg(err));
            return false;
        } else {
            _warn(tr("Post info: could not read the history (%1); falling back on what this "
                     "post knows.")
                      .arg(err));
        }
    } else if (_historyDataUnreliable && historyOnly) {
        // The live resume contains only the remaining files. If persistence of
        // its final counters failed, neither that view nor the pre-resume
        // snapshot can honestly describe the completed whole post.
        _warn(tr("Post info: the resumed post could not be finalized in history; no automatic "
                 "post info file or post-command data will be produced."));
        return false;
    }

    _finalPostInfoData      = data;
    _finalPostInfoDataReady = true;
    return true;
}

void PostingJob::_writePostInfoFile()
{
    if (_queueRuntime) {
        _publishPostInfo();
        return;
    }
    if (!_postInfoWanted())
        return;
    if (!_finalPostInfoDataReady) {
        _warn(tr("Post info: no post info file was written, the post could not be described."));
        return;
    }

    QStringList protectedPaths = _protectedPaths();
    protectedPaths << _postInfoTemplatePath();

    // A destination chosen for this post wins over the configured one. A
    // relative path is understood the same way either came: from the folder
    // of the configuration file, never from wherever the process was started.
    const PostInfoTemplate::Result result = PostInfoTemplate::renderToFile(_postInfoTemplatePath(),
                                                                           _postInfoOutputPattern(),
                                                                           _finalPostInfoData,
                                                                           protectedPaths,
                                                                           _postInfoBaseDir());

    for (const QString &warning : result.warnings)
        _warn(tr("Post info: %1").arg(warning));

    if (!result.ok) {
        _warn(tr("Post info: %1").arg(result.error));
        return;
    }

    _postInfoFilePath = result.outPath;
    _log(tr("Post info file written: %1").arg(result.outPath));
}

// --- post info choices: frozen with a queued post (lot C5.9d), else the configuration ---

QString PostingJob::_postInfoTemplatePath() const
{
    if (_options.postInfoFrozen || !_options.postInfoTemplate.isEmpty())
        return _options.postInfoTemplate;
    return _ngPost->postInfoTemplatePath();
}

QString PostingJob::_postInfoOutputPattern() const
{
    if (_options.postInfoFrozen || !_options.postInfoOutput.isEmpty())
        return _options.postInfoOutput;
    return _ngPost->_postInfoOutput;
}

QString PostingJob::_postInfoBaseDir() const
{
    return _options.postInfoFrozen ? _options.postInfoOutputBaseDir
                                   : _ngPost->postInfoOutputBaseDir();
}

//! Whether this post writes its info file: asked, with a model, and
//! successful when only success counts.
bool PostingJob::_postInfoWanted() const
{
    if (!_options.writePostInfoFile)
        return false; // this post was told not to
    if (_postInfoTemplatePath().isEmpty())
        return false; // feature off: nothing written, nothing said
    const bool onlySuccess = _options.postInfoFrozen ? _options.postInfoOnlySuccess
                                                     : _ngPost->_postInfoOnlySuccess;
    // A repaired finalization goes by the result its history recorded.
    const bool succeeded = _finalizationRepair ? _repairSucceeded : hasPostFinishedSuccessfully();
    if (onlySuccess && !succeeded) {
        if (_ngPost->debugMode())
            _log(tr("Post info: skipped, the post did not fully succeed "
                    "(POST_INFO_ONLY_ON_SUCCESS)"));
        return false;
    }
    return true;
}

//! A queued post's info file, at F2 once its NZB is published (lot C5.9d):
//! its place resolved with the final facts and reserved while the post is
//! still queued, nothing created. Said and given up when that fails: the
//! file is optional, the post is not.
void PostingJob::_reservePostInfo()
{
    // Decided once for the run: a replayed F2 neither moves nor revives it.
    if (_postInfoDecided)
        return;
    _postInfoDecided = true;
    if (!_postInfoWanted())
        return;
    if (!_buildFinalPostInfoData()) {
        _warn(tr("Post info: no post info file was written, the post could not be described."));
        return;
    }
    QStringList protectedPaths = _protectedPaths();
    protectedPaths << _postInfoTemplatePath();
    const PostInfoTemplate::Result resolved = PostInfoTemplate::resolveOutputPath(
        _postInfoOutputPattern(),
        _finalPostInfoData,
        protectedPaths,
        _postInfoBaseDir());
    if (!resolved.ok) {
        _warn(tr("Post info: %1").arg(resolved.error));
        return;
    }
    QString err;
    if (!_ngPost->historyService()->reservePlace(_historyPostId,
                                                 _context.runId,
                                                 QStringLiteral("postinfo"),
                                                 resolved.outPath,
                                                 &err)) {
        _warn(tr("Post info: %1 is not written: %2").arg(resolved.outPath, err));
        return;
    }
    _postInfoReservedPath = resolved.outPath;
}

//! A queued post's info file, after F3, at the place reserved at F2 only:
//! written whole under a temporary name, owner-only before its body when it
//! holds a secret, then published over nothing unless overwriting is allowed.
void PostingJob::_publishPostInfo()
{
    const QString path = _postInfoReservedPath;
    if (path.isEmpty())
        return; // not wanted, or already said at F2
    const PostInfoTemplate::RenderResult rendered = PostInfoTemplate::renderTemplateFile(
        _postInfoTemplatePath(),
        _finalPostInfoData);
    for (const QString &warning : rendered.warnings)
        _warn(tr("Post info: %1").arg(warning));
    if (!rendered.ok) {
        _warn(tr("Post info: %1").arg(rendered.error));
        return;
    }
    // Its place checked again before each step that touches the disk.
    QString err;
    auto held = [this, &path, &err] {
        return _ngPost->historyService()->holdsPlace(_historyPostId,
                                                     QStringLiteral("postinfo"),
                                                     path,
                                                     &err);
    };
    if (held() && !QDir().mkpath(atomicpublish::folderOf(path)))
        err = tr("its folder cannot be created");
    if (!err.isEmpty() || !held()) {
        _warn(tr("Post info: %1 is not written: %2").arg(path, err));
        return;
    }
    const QString staged = atomicpublish::stagingPath(path);
    std::optional<NativeFileIdentity> identity;
    const bool secret = PostInfoTemplate::bodyHoldsSecret(rendered.text,
                                                          _finalPostInfoData,
                                                          rendered.escape);
    if (!_stagePostInfo(staged, rendered.text, secret, &identity, &err)) {
        _dropStagedPostInfo(staged, identity);
        _warn(tr("Post info: %1 is not written: %2").arg(path, err));
        return;
    }
    // Still the place reserved, its temporary still there, now that it is
    // about to take its name.
    _postInfoParentSwapForTest(path);
    NativeFileIdentity there;
    const bool stagedThere = identity
        && NativeFileIdentity::probe(staged, &there) == NativeFileIdentity::Presence::Present
        && there.sameFile(*identity);
    if (!held() || !stagedThere) {
        _dropStagedPostInfo(staged, identity);
        _warn(tr("Post info: %1 is not written: %2")
                  .arg(path, err.isEmpty() ? tr("its folder changed") : err));
        return;
    }
    // Known by what it is before it takes its name (lot C5.11).
    if (!_recordOutputIdentity(QStringLiteral("postinfo"), path, identity)) {
        _dropStagedPostInfo(staged, identity);
        return;
    }
    _ngPost->ignoreMonitorPath(path);
    // A repaired finalization never replaces a sheet that may be its own.
    const atomicpublish::Result result = atomicpublish::publish(staged,
                                                                path,
                                                                _overwriteNzb
                                                                    && !_finalizationRepair);
    if (!result.published()) // what is there, if anything, is not ours
        _ngPost->stopIgnoringMonitorPath(path);
    if (result.outcome == atomicpublish::Outcome::Exists)
        _warn(tr("Post info: %1 is already there; it was not replaced").arg(path));
    else if (!result.published())
        _warn(tr("Post info: %1 is not written: %2").arg(path, qt_error_string(result.error)));
    if (result.outcome == atomicpublish::Outcome::PublishedUnsynced)
        _warn(tr("Post info: %1 was written, but its folder could not be made durable").arg(path));
    if (result.stagedLeft)
        _warn(tr("A temporary file was left next to the nzb: %1").arg(staged));
    if (!result.published())
        return;
    _postInfoFilePath = path;
    _log(tr("Post info file written: %1").arg(path));
}

//! The temporary file of a post info not published, removed only where it is
//! still itself; one that its folder took away is said, never searched for.
void PostingJob::_dropStagedPostInfo(const QString &staged,
                                     const std::optional<NativeFileIdentity> &identity) const
{
    NativeFileIdentity there;
    const auto presence = NativeFileIdentity::probe(staged, &there);
    if (!identity && presence == NativeFileIdentity::Presence::Absent)
        return; // never created
    if (presence == NativeFileIdentity::Presence::Present && identity && there.sameFile(*identity)
        && QFile::remove(staged))
        return;
    _warn(tr("Post info: a temporary file could not be removed: %1").arg(staged));
}

//! In tests, the folder of @p path is moved away right before the publication
//! (NGPOST_TEST_SWAP_PARENT_BEFORE_PUBLISH): "link" leaves a link to it in its
//! place, anything else a new folder of the same name.
void PostingJob::_postInfoParentSwapForTest(const QString &path)
{
#if defined(NGPOST_TESTING) && !defined(Q_OS_WIN)
    if (!qEnvironmentVariableIsSet("NGPOST_TEST_SWAP_PARENT_BEFORE_PUBLISH"))
        return;
    const QString folder = atomicpublish::folderOf(path);
    const QString moved = folder + QStringLiteral(".moved");
    if (!QDir().rename(folder, moved))
        return;
    if (qgetenv("NGPOST_TEST_SWAP_PARENT_BEFORE_PUBLISH") == "link")
        QFile::link(moved, folder); // the same folder, reached another way
    else
        QDir().mkpath(folder); // another folder, under the same name
#else
    Q_UNUSED(path)
#endif
}

//! @p body in new file @p staged, readable by its owner only before a byte of
//! it is written when it holds a secret, and made durable.
bool PostingJob::_stagePostInfo(const QString &staged,
                                const QString &body,
                                bool secret,
                                std::optional<NativeFileIdentity> *identity,
                                QString *error) const
{
    QFile file(staged);
    if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
        *error = file.errorString();
        return false;
    }
    *identity = NativeFileIdentity::of(staged);
    if (!*identity) {
        *error = tr("its temporary file cannot be identified");
        return false;
    }
    // Owner only, its DACL too on Windows, before a byte of a secret is in it.
    if (secret && !PathHelper::restrictToOwner(staged)) {
        *error = tr("it would hold the archive password and its permissions cannot be "
                    "restricted");
        return false;
    }
    const QByteArray encoded = body.toUtf8(); // UTF-8, no BOM
    if (file.write(encoded) != encoded.size() || !atomicpublish::syncFile(file)) {
        *error = file.errorString();
        return false;
    }
    return true;
}

//! Everything a generated file must never overwrite: the nzb, and every source
//! of the post. For a resume the sources come from the resume plan, since the
//! original input paths were not recorded.
QStringList PostingJob::_protectedPaths() const
{
    QStringList paths = _options.inputPaths;
    for (const QFileInfo &file : _files)
        paths << file.absoluteFilePath();
    if (_resumeFromHistory) {
        for (auto it = _resumeFileStatesByPath.cbegin(); it != _resumeFileStatesByPath.cend(); ++it)
            paths << it.key();
    }
    paths << _nzbFilePath;
    if (!_ngPost->_postDbFile.isEmpty())
        paths << _ngPost->_postDbFile << (_ngPost->_postDbFile + QStringLiteral("-wal"))
              << (_ngPost->_postDbFile + QStringLiteral("-shm"));
    if (!_ngPost->_postHistoryFile.isEmpty())
        paths << _ngPost->_postHistoryFile;
    paths.removeAll(QString());
    paths.removeDuplicates();
    return paths;
}

void PostingJob::_printStats() const
{
    QString size = postSize();

    // The time its transfer lasted, as its speed: not the history's wait after.
    int duration = static_cast<int>(_activeMsAtEnd >= 0 ? _activeMsAtEnd
                                                        : _timeStart.elapsed() - _pauseDuration);
    double sec = duration / 1000.0;

    QString msgEnd("\n"), ts = QString("[%1] ").arg(timestamp());
    if (!_ngPost->useHMI())
        msgEnd += ts;
    msgEnd += tr("Upload size: %1 in %2 (%3 sec) \
                 => average speed: %4 (%5 connections on %6 threads)\n")
                  .arg(size)
                  .arg(QTime::fromMSecsSinceStartOfDay(duration).toString("hh:mm:ss.zzz"))
                  .arg(sec)
                  .arg(avgSpeed())
                  .arg(_nntpConnections.size() + _closedConnections.size())
                  .arg(_posters.size() * 2);

    const uint unknown = nbArticlesUnknown();
    const uint posted = _nbArticlesUploaded >= _nbArticlesFailed
        ? _nbArticlesUploaded - _nbArticlesFailed : 0;
    if (!_ngPost->useHMI()) {
        msgEnd += tr("posted: %1\nfailed: %2\nunknown: %3\n")
                      .arg(posted)
                      .arg(_nbArticlesFailed)
                      .arg(unknown);
    }

    if (_nbArticlesFailed > 0)
        msgEnd += tr("%1 / %2 articles FAILED to be uploaded (even with %3 retries)...\n")
                      .arg(_nbArticlesFailed)
                      .arg(_nbArticlesTotal)
                      .arg(NntpArticle::nbMaxTrySending());

    if (_nzb) {
        if (!_ngPost->useHMI())
            msgEnd += ts;
        msgEnd += tr("nzb file: %1\n").arg(_nzbFilePath);
        if (_doCompress) {
            if (!_ngPost->useHMI())
                msgEnd += ts;
            msgEnd += tr("file: %1, rar name: %2").arg(_nzbName).arg(_rarName);
            if (!_rarPass.isEmpty())
                msgEnd += tr(", archive password: ***");
        }
        if (!_ngPost->_urlNzbUpload)
            msgEnd += "\n";
    }

    _log(msgEnd);

    // Preserve a non-zero CLI result for an interrupted but resumable post.
    if (unknown > 0 && !_ngPost->useHMI())
        emit _ngPost->error(tr("Post interrupted with %1 ambiguous article(s); resume data was preserved.")
                                .arg(unknown));
}

uint PostingJob::nbArticlesUnknown() const
{
    uint total = 0;
    for (NntpFile *file : _filesInProgress)
        if (file)
            total += file->nbUnknownArticles();
    for (NntpFile *file : _filesToUpload)
        if (file)
            total += file->nbUnknownArticles();
    for (NntpFile *file : _filesFailed)
        if (file)
            total += file->nbUnknownArticles();
    return total;
}

bool PostingJob::startCompressFiles(const QString &cmdRar,
                                    const QString &tmpFolder,
                                    const QString &archiveName,
                                    const QString &pass,
                                    uint volSize)
{
    if (!_canCompress())
        return false;

    // 1.: create archive temporary folder
    QString archiveTmpFolder = _createArchiveFolder(tmpFolder, archiveName);
    if (archiveTmpFolder.isEmpty())
        return false;

    _prepareLegacyProcess(&PostingJob::onCompressionFinished);

    _use7z = false;
    if (_options.rarTool == QLatin1String("7zip")
        || (_options.rarTool.isEmpty()
            && externaltool::archiverForFile(_rarPath) == QLatin1String("7zip"))) {
        _use7z = true;
        if (_rarArgs.isEmpty())
            _rarArgs = _ngPost->sDefault7zOptions;
    } else {
        if (_rarArgs.isEmpty())
            _rarArgs = _ngPost->sDefaultRarExtraOptions;
    }

    // 2.: create rar args (rar a -v50m -ed -ep1 -m0 -hp"$PASS" "$TMP_FOLDER/$RAR_NAME.rar" "${FILES[@]}")
    // Use QProcess::splitCommand so quoted values (paths, switches like -p"my key")
    // survive intact — plain split(' ') was breaking on any embedded space.
    QStringList args = QProcess::splitCommand(_rarArgs);
    if (!args.contains("a"))
        args.prepend("a");
    if (_use7z)
        askProgress(args); // rar prints it unless told -idp: no longer added
    if (!pass.isEmpty()) {
        if (_use7z) {
            if (!args.contains("-mhe=on"))
                args << "-mhe=on";
            args << QString("-p%1").arg(pass);
        } else
            args << QString("-hp%1").arg(pass);
    }
    if (volSize > 0 || _useRarMax) {
        if (_useRarMax) {
            if (_options.rarMax == 0) {
                _error(tr("RAR_MAX must be greater than zero."));
                return false;
            }
            const uint requestedSize = volSize;
            qint64 postSize = 0;
            for (const QFileInfo &fileInfo : _files) {
                if (fileInfo.isDir())
                    postSize += _dirSize(fileInfo.absoluteFilePath());
                else
                    postSize += fileInfo.size();
            }
            postSize /= qint64(1024) * 1024; // to get it in MB
            if (volSize > 0) {
                if (postSize / volSize > _options.rarMax)
                    volSize = static_cast<uint>(postSize / _options.rarMax) + 1;
            } else
                volSize = static_cast<uint>(postSize / _options.rarMax) + 1;

            if (requestedSize > 0 && volSize > requestedSize)
                _log(tr("Archive volume size increased from %1 MiB to %2 MiB for a limit of %3 volumes.")
                         .arg(requestedSize).arg(volSize).arg(_options.rarMax));
#ifdef __DEBUG__
            qDebug() << tr("postSize: %1 MB => volSize: %2").arg(postSize).arg(volSize);
#endif
            if (_ngPost->debugMode())
                _log(tr("postSize: %1 MB => volSize: %2").arg(postSize).arg(volSize));
        }
        args << QString("-v%1m").arg(volSize);
        _splitArchive = true;
    }

#if defined(Q_OS_WIN)
    if (archiveTmpFolder.startsWith("//"))
        archiveTmpFolder.replace(QRegularExpression("^//"), "\\\\");
#endif
    args << QString("%1/%2.%3").arg(archiveTmpFolder, archiveName, _use7z ? "7z" : "rar");

    if (_obfuscateFileName && !_obfuscateBeforeCompression(tmpFolder, archiveName))
        return false;

    bool hasDir = false;
    if (_files.size()
        == 1) { // Only remove rar root folder if there is only ONE folder AND RAR_NO_ROOT_FOLDER is set
        const QFileInfo &fileInfo = _files.first();
        QString path = fileInfo.absoluteFilePath();
#if defined(Q_OS_WIN)
        if (path.startsWith("//"))
            path.replace(QRegularExpression("^//"), "\\\\");
#endif
        if (fileInfo.isDir()) {
            hasDir = true;
            if (_options.removeRarRootFolder)
                path += "/";
        }
        args << path;
    } else {
        for (const QFileInfo &fileInfo : _files) {
            QString path = fileInfo.absoluteFilePath();
#if defined(Q_OS_WIN)
            if (path.startsWith("//"))
                path.replace(QRegularExpression("^//"), "\\\\");
#endif
            if (fileInfo.isDir())
                hasDir = true;
            args << path;
        }
    }

    if (hasDir && !args.contains("-r"))
        args << "-r";

    // 3.: launch rar
    // SecretMasker, not join(): -p/-hp carry the archive password, and this
    // branch is taken in CLI mode as well as under --debug.
    if (_ngPost->debugMode() || !_postWidget)
        _log(QString("[%1] %2: %3 %4\n")
                 .arg(timestamp())
                 .arg(tr("Compressing files"))
                 .arg(cmdRar)
                 .arg(SecretMasker::maskedArgs(args)));
    else
        _log(QString("%1...\n").arg(tr("Compressing files")));
    _limitProcDisplay = false;
    _toolStarts(false, args);
    if (_queueRuntime)
        return _startSupervisedTool(cmdRar, args);
    _extProc->start(cmdRar, args);

#ifdef __DEBUG__
    _log("[PostingJob::_compressFiles] compression started...");
#endif

    return true;
}

void PostingJob::onCompressionFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    _settleToolOutput();
    if (_preparationStopped || _finishIfCanceled())
        return;
    if (_ngPost->debugMode())
        _log(tr("=> rar exit code: %1\n").arg(exitCode));
    else
        _log("\n");

#ifdef __DEBUG__
    _log("[PostingJob::_compressFiles] compression finished...");
#endif

    // Restore even with --rm_posted: deletion uses the ORIGINAL paths.
    //
    // A failure here does NOT cancel the post. The archive is built and
    // perfectly postable; putting a source file back under its real name is
    // housekeeping, and throwing away what the user actually asked for to
    // punish a failed rename is the wrong trade. The mapping is kept, so the
    // destructor retries once the compressor has released the file.
    if (_obfuscateFileName && !_restoreObfuscatedFileNames())
        _error(tr("Some source files are still under their obfuscated name; ngPost will try "
                  "again when the job ends. The post itself is unaffected."));

    const bool failed = exitCode != 0 || exitStatus != QProcess::NormalExit;
    if (_stepDriven) {
        // The queue decides what comes next: PAR2, collection or a retry.
        QString error;
        if (_moveRecordFailed) {
            // A source is back but the history does not hold it (lot C5.7):
            // that comes first, the archive and the journal stay as they are.
            error = queue::stepError(queue::kStepStoreFailed,
                                     QStringLiteral("source move not recorded"));
        } else if (failed) {
            error = _withToolWords(tr("Error during compression: %1").arg(exitCode));
            _error(error);
            if (const QString full = _outOfSpaceError(); !full.isEmpty())
                error = full; // told before its partial files go (review 66b.1)
            _cleanCompressDir();
        } else
            _compressedThisRun = true;
        _cleanExtProc();
        _finishStep(queue::PrepStep::Compress, error.isEmpty(), error);
        return;
    }
    if (failed) {
        _error(_withToolWords(tr("Error during compression: %1").arg(exitCode)));
        _cleanCompressDir();
        _abortBeforeTransfer();
    } else {
        _compressedThisRun = true;
        if (_doPar2) {
            disconnect(_extProc,
                       static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(
                           &QProcess::finished),
                       this,
                       &PostingJob::onCompressionFinished);
            if (!startGenPar2(_tmpPath, _rarName, _par2Pct)) {
                _cleanCompressDir();
                _abortBeforeTransfer();
            }
        } else {
            _packed = true;
            _cleanExtProc();
            if (this == _ngPost->_activeJob)
                _postFiles();

            emit packingDone();
        }
    }
}

bool PostingJob::startGenPar2(const QString &tmpFolder, const QString &archiveName, uint redundancy)
{
    if (!_canGenPar2())
        return false;

    bool useParPar = (_par2Tool == par2::Tool::ParPar);

    QStringList args = buildPar2Args(_par2Args,
                                     useParPar,
                                     (_par2Tool == par2::Tool::MultiPar),
                                     redundancy);

    QString archiveTmpFolder = _archiveFolder(tmpFolder, archiveName);

    // we've already compressed => we gen par2 for the files in the archive folder
    if (_compressedThisRun) {
        if (useParPar && (args.isEmpty() || args.last().trimmed() != "-o"))
            args << "-o";
        args << QString("%1/%2.par2").arg(archiveTmpFolder, archiveName);
        if (useParPar)
            args << "-R" << archiveTmpFolder;
        else {
            if (_use7z)
                args << QString("%1/%2.7z%3")
                            .arg(archiveTmpFolder, archiveName, _splitArchive ? "*" : "");
            else
                args << QString("%1/%2*rar").arg(archiveTmpFolder, archiveName);

            // -q (quiet) is par2cmdline's (par2j rejects it); never in the queue,
            // whose tab shows the progress of every post, with a tab or without.
            if (!_queueRuntime && !(_par2Tool == par2::Tool::MultiPar) && _par2Args.isEmpty()
                && (_ngPost->debugMode() || !_postWidget))
                args << "-q"; // remove the progressbar bar
        }
    } else { // par2 generation only => can't use folders or files from different drive (Windows)
        QString basePath = _files.first().absolutePath();
        if (useParPar) {
            args << "-f" << "basename";
            if (args.isEmpty() || args.last().trimmed() != "-o")
                args << "-o";
            args << QString("%1/%2.par2").arg(archiveTmpFolder, archiveName);
        } else {
#if defined(Q_OS_WIN)
            QString basePathWin(basePath);
            basePathWin.replace("/", "\\");
            if ((_par2Tool == par2::Tool::MultiPar))
                args << QString("/d%1").arg(basePathWin);
            else
                args << "-B" << basePathWin;
            QString par2File = QString("%1/%2.par2").arg(archiveTmpFolder, archiveName);
            par2File.replace("/", "\\");
            args << par2File;
#else
            args << "-B" << basePath;
            args << QString("%1/%2.par2").arg(archiveTmpFolder, archiveName);
#endif
        }

        for (const QFileInfo &fileInfo : _files) {
            if (fileInfo.isDir()) {
                _error(tr("you can't post folders without compression..."));
                return false;
            }
            QString path = fileInfo.absoluteFilePath();
#if defined(Q_OS_WIN)
            if (!useParPar && basePath != fileInfo.absolutePath()) {
                //                _error(tr("Due to par2 software limitation and to avoid unnecessary copies, all files must be in the same folder..."));
                _error(tr("only ParPar allows to generate par2 for files from different folders... "
                          "you should consider using it ;)"));
                return false;
            }
            path.replace("/", "\\");
#endif
            args << path;
        }

        QString const createdFolder = _createArchiveFolder(tmpFolder, archiveName);
        if (createdFolder.isEmpty())
            return false;
    }

    _prepareLegacyProcess(&PostingJob::onGenPar2Finished);

    if (_ngPost->debugMode() || !_postWidget)
        _log(QString("[%1] %2: %3 %4")
                 .arg(timestamp())
                 .arg(tr("Generating par2"))
                 .arg(_par2Path)
                 .arg(SecretMasker::maskedArgs(args)));
    else
        _log(QString("%1...\n").arg(tr("Generating par2")));
    _limitProcDisplay = true;
    _toolStarts(true, args);
    _nbProcDisp = 0;
    if (_queueRuntime)
        return _startSupervisedTool(_par2Path, args);
    _extProc->start(_par2Path, args);

    return true;
}

void PostingJob::onGenPar2Finished(int exitCode, QProcess::ExitStatus exitStatus)
{
    _settleToolOutput();
    if (_preparationStopped || _finishIfCanceled())
        return;
    if (_ngPost->debugMode())
        _log(tr("=> par2 exit code: %1\n").arg(exitCode));
    else
        _log("\n");

    _cleanExtProc();

    // par2j can print usage and exit 0 on unsupported arguments. Require a
    // recovery file as proof that parity generation actually succeeded.
    bool const wrote = !_compressDir
        || !_compressDir->entryList({ QStringLiteral("*.par2") }, QDir::Files).isEmpty();
    const bool failed = exitCode != 0 || exitStatus != QProcess::NormalExit;
    QString error;
    if (failed)
        error = _withToolWords(tr("Error during par2 generation: %1").arg(exitCode));
    else if (!wrote)
        error = tr("The par2 tool ended without an error but wrote no par2 file, so nothing "
                   "is posted. Its arguments are probably written for another tool: check "
                   "them against PAR2_TOOL.");
    if (!error.isEmpty()) {
        _error(error);
        if (const QString full = _stepDriven && failed ? _outOfSpaceError() : QString();
            !full.isEmpty())
            error = full; // told before its partial files go (review 66b.1)
        _cleanCompressDir();
    }
    if (_stepDriven) {
        _finishStep(queue::PrepStep::Par2, error.isEmpty(), error);
        return;
    }
    if (!error.isEmpty())
        _abortBeforeTransfer();
    else {
        _packed = true;
        if (this == _ngPost->_activeJob)
            _postFiles();

        emit packingDone();
    }
}

//! A new external process whose errors and output reach this job; the caller
//! connects its end.
void PostingJob::_createExtProc()
{
    _extProc = new QProcess(this);
    connect(_extProc,
            &QProcess::errorOccurred,
            this,
            &PostingJob::onExtProcError,
            Qt::QueuedConnection);
    connect(_extProc,
            &QProcess::readyReadStandardOutput,
            this,
            &PostingJob::onExtProcReadyReadStandardOutput,
            Qt::DirectConnection);
    connect(_extProc,
            &QProcess::readyReadStandardError,
            this,
            &PostingJob::onExtProcReadyReadStandardError,
            Qt::DirectConnection);
}

//! Historical jobs: their QProcess (created once, kept from rar to par2), its
//! end handled by @p onEnd. A queue runtime has none: its tool runs
//! supervised (_startSupervisedTool).
void PostingJob::_prepareLegacyProcess(void (PostingJob::*onEnd)(int, QProcess::ExitStatus))
{
    _toolPercent = -1; // a new tool, in a queue runtime too: nothing said yet
    _toolFormat = ProgressFormat::None;
    _toolProgressOnErrors = false;
    _toolCarry.clear();
    _toolPhase = 0;
    _toolErrors.clear();
    _toolOutput.clear();
    _toolErrorsCut = false;
    _toolOutputCut = false;
    _toolArgs.clear();
    _toolSaid.clear();
    if (_queueRuntime)
        return;
    if (!_extProc)
        _createExtProc();
    connect(_extProc,
            static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
            this,
            onEnd,
            Qt::QueuedConnection);
}

QString PostingJob::_withToolWords(const QString &error) const
{
    return _toolSaid.isEmpty() ? error : QStringLiteral("%1 (%2)").arg(error, _toolSaid);
}

void PostingJob::_toolStarts(bool par2, const QStringList &args)
{
    _extProcIsPar2 = par2;
    // A PAR2 tool takes no password: ParPar's -p16 is a slice count, never
    // to be masked in what it prints (review 153.2).
    _toolArgs = par2 ? QStringList() : args;
    const QString tool = par2 ? par2ToolName(_par2Tool)
                              : (_use7z ? QStringLiteral("7zip") : QStringLiteral("rar"));
    std::tie(_toolFormat, _toolProgressOnErrors) = progressSource(tool, args);
}

void PostingJob::_noteProgress(const QByteArray &output, bool errorOutput)
{
    // Each tool prints its progress on one stream only, the one its arguments
    // chose, in its own words: the other may name a "50% off.txt".
    if (errorOutput != _toolProgressOnErrors)
        return;
    if (const int value = readProgress(_toolFormat, _toolCarry, _toolPhase, output); value >= 0)
        _toolPercent = value;
}

void PostingJob::_settleToolOutput()
{
    if (_toolErrors.isEmpty() && _toolOutput.isEmpty())
        return; // told already, or nothing to tell
    // Masked as a whole: a secret a read cut, or a line break inside, is
    // masked all the same (review 151.2).
    const bool parpar = _extProcIsPar2 && _par2Tool == par2::Tool::ParPar;
    const QStringList errors = shownLines(_toolErrors, _toolArgs, parpar);
    _toolSaid = lastWords(errors);
    // ParPar writes its own output there, told in debug mode only.
    if (!errors.isEmpty() && !parpar)
        _error(errors.join(QLatin1Char('\n')));
    else if (!errors.isEmpty() && _ngPost->debugMode())
        _log(errors.join(QLatin1Char('\n')));
    if (_ngPost->debugMode() && !_toolOutput.isEmpty())
        _log(shownLines(_toolOutput, _toolArgs, parpar).join(QLatin1Char('\n')));
    _toolErrors.clear();
    _toolOutput.clear();
    _toolErrorsCut = false;
    _toolOutputCut = false;
}

void PostingJob::_cleanExtProc()
{
    delete _extProc;
    _extProc = nullptr;
    _extProcIsPar2 = false;
    _toolPercent = -1; // over: its last words stay for its failure message
    if (_ngPost->debugFull())
        _log(tr("External process deleted."));
}

// --- supervised tools (queue runtime, plan_queue.md lot C5.6) -------------------------

bool PostingJob::settleSources()
{
    if (hasUnrestoredSources() || !_obfuscationStagingPath.isEmpty())
        _restoreObfuscatedFileNames();
    return !hasUnrestoredSources();
}

bool PostingJob::holdsUnprovenTool() const
{
    return !_toolStopProven();
}

bool PostingJob::_toolStopProven() const
{
    // Exited ("unavailable") says nothing of descendants; Unproven, nothing at all.
    if (_toolEndedUnproven || _toolEndedExited)
        return false;
    if (!_tool || _tool->state() == ToolState::Idle)
        return true;
    // Never told to run, or its exec failed: nothing ran, whatever its
    // supervisor could prove, once that supervisor is over.
    if (!_toolAllowed || !_toolFailure.isEmpty())
        return toolOver(_tool->state());
    // It ran: proven by its supervisor, and that proof held by the history
    // before anything depends on it.
    return _tool->state() == ToolState::StoppedVerified && _toolEndRecorded;
}

bool PostingJob::preparedSetStopProven() const
{
    if (_context.setId.isEmpty())
        return true; // nothing was prepared
    PostHistoryService *history = _ngPost->historyService();
    const auto set = history ? history->artifactSet(_context.setId)
                             : std::optional<PostHistoryStore::ArtifactSetRecord>();
    return set && PostHistoryStore::toolStopProven(*set);
}

bool PostingJob::_startSupervisedTool(const QString &program, const QStringList &args)
{
    // A tool runs only once how it is stopped is recorded with its set; its
    // proof lives outside every archive folder, one file per launch.
    PostHistoryService *history = _ngPost->historyService();
    const QString proofDir = PathHelper::configDir() + QStringLiteral("/tool-proofs");
    QString failure;
    if (!history || _context.setId.isEmpty())
        failure = tr("its supervision cannot be recorded in the history");
    else if (!QDir().mkpath(proofDir))
        failure = tr("the folder %1 cannot be created").arg(proofDir);
    if (failure.isEmpty()) {
        if (_tool)
            _tool->deleteLater(); // over: the flags keep what it proved
        _tool = new ExternalToolProcess(this);
        _toolProgram = program;
        _toolProof = QStringLiteral("%1/%2-%3.proof")
                         .arg(proofDir,
                              _context.setId,
                              QUuid::createUuid().toString(QUuid::WithoutBraces));
        _toolDurable.clear();
        _toolFailure.clear();
        _toolStoreFailed = false;
        _toolAllowed = false;
        _toolEndRecorded = false;
        connect(_tool, &ExternalToolProcess::ready, this, &PostingJob::_onToolReady);
        connect(_tool, &ExternalToolProcess::started, this, &PostingJob::_onToolStarted);
        connect(_tool, &ExternalToolProcess::execFailed, this, [this](int error) {
            _toolFailure = tr("Could not start external tool %1: %2")
                               .arg(_toolProgram, qt_error_string(error));
        });
        connect(_tool, &ExternalToolProcess::standardOutput, this, &PostingJob::_onToolOutput);
        connect(_tool, &ExternalToolProcess::standardError, this, &PostingJob::_onToolErrorOutput);
        connect(_tool, &ExternalToolProcess::stopped, this, &PostingJob::_onToolStopped);
        if (_tool->start(program, args, QString(), _toolProof))
            return true;
        failure = tr("its supervisor did not start");
    }
    _error(tr("Could not start external tool %1: %2").arg(program, failure));
    // Nothing ran: the names go back and the folder goes, as after any failed start.
    if (!_restoreObfuscatedFileNames())
        _error(tr("Some source files are still under their obfuscated name; ngPost will try "
                  "again when the job ends."));
    _cleanCompressDir();
    return false;
}

bool PostingJob::_recordToolState(const QString &state, const QString &capability)
{
    PostHistoryService *history = _ngPost->historyService();
    QString err = QStringLiteral("no history");
    if (history
        && history->recordToolSupervision(_context.postId,
                                          _context.runId,
                                          _context.setId,
                                          capability,
                                          state,
                                          _tool->identityJson(),
                                          &err)) {
        _toolDurable = state;
        return true;
    }
    _toolStoreFailed = true;
    _error(tr("History database error: %1").arg(err));
    return false;
}

void PostingJob::_onToolReady(const QString &capability, const QString & /*identityJson*/)
{
    if (_preparationStopped || _cancelRequested)
        return; // its stop is asked already: it never runs
    // Durable first: a tool whose supervision is not recorded never runs.
    if (!_recordToolState(QStringLiteral("starting"), capability)) {
        _tool->stop();
        return;
    }
    _toolAllowed = true;
    _tool->allowExecution();
}

void PostingJob::_onToolStarted()
{
    if (_toolDurable == QLatin1String("starting") && !_recordToolState(QStringLiteral("running")))
        _stopSupervisedTool();
}

void PostingJob::_stopSupervisedTool()
{
    if (!_tool || toolOver(_tool->state()) || _tool->state() == ToolState::Quiescing)
        return; // over, or its stop under way: the same answer will come
    // "quiescing" is only recorded once "running" is; its failure is no
    // reason to keep the tool running.
    if (_toolDurable == QLatin1String("running"))
        _recordToolState(QStringLiteral("quiescing"));
    _tool->stop();
}

void PostingJob::_onToolStopped()
{
    _settleToolOutput(); // before any end of it is told
    const ToolState state = _tool->state();
    const bool ranNothing = !_toolAllowed || !_toolFailure.isEmpty();
    const bool unproven = state == ToolState::Unproven && !ranNothing;
    const bool exited = state == ToolState::Exited && !ranNothing;
    // Sticky: the guards of an earlier tool of this job stay.
    _toolEndedUnproven = _toolEndedUnproven || unproven;
    _toolEndedExited = _toolEndedExited || exited;
    // Its end is durable before anything depends on it (_toolStopProven()).
    // The proof goes once the history holds the stop; otherwise it stays for
    // the recovery.
    if (!_toolDurable.isEmpty()) {
        const QString end = state == ToolState::StoppedVerified ? QStringLiteral("stopped_verified")
            : exited                                            ? QStringLiteral("exited")
                                                                : QStringLiteral("unproven");
        _toolEndRecorded = _recordToolState(end);
        if (_toolEndRecorded && state == ToolState::StoppedVerified)
            QFile::remove(_toolProof);
    }
    if (_preparationStopped) {
        _answerQuiesce();
        return;
    }
    if (_finishIfCanceled())
        return;
    const queue::PrepStep step = _extProcIsPar2 ? queue::PrepStep::Par2 : queue::PrepStep::Compress;
    if (unproven) {
        const QString error = tr("ngPost could not make sure that %1 and everything it started "
                                 "stopped: its files and the source names are left as they are.")
                                  .arg(_toolProgram);
        _error(error);
        _failToolStep(step, queue::stepError(queue::kStepToolUnproven, error));
        return;
    }
    QString failure = _toolFailure;
    if (_toolStoreFailed)
        failure = queue::stepError(
            queue::kStepStoreFailed,
            tr("the supervision of %1 could not be recorded").arg(_toolProgram));
    if (!failure.isEmpty()) {
        if (!_toolStoreFailed)
            _error(failure);
        if (!_restoreObfuscatedFileNames())
            _error(tr("Some source files are still under their obfuscated name; ngPost will try "
                      "again when the job ends."));
        _cleanCompressDir();
        _failToolStep(step, failure);
        return;
    }
    // The business criteria of the historical end; what they would delete or
    // rename back goes through the guards of an unproven or exited tool.
    if (step == queue::PrepStep::Par2)
        onGenPar2Finished(_tool->toolStatus(), QProcess::NormalExit);
    else
        onCompressionFinished(_tool->toolStatus(), QProcess::NormalExit);
}

void PostingJob::_failToolStep(queue::PrepStep step, const QString &error)
{
    if (_stepDriven)
        _finishStep(step, false, error);
    else
        _abortBeforeTransfer();
}

//! A queued post's set whose folder is gone, proven absent, its sources
//! settled: discarded, and its folder's reservation let go (lot C5.9e). A
//! folder still there (staging left, keepRar) keeps both.
void PostingJob::_discardSetIfGone()
{
    if (!_workspace || _context.setId.isEmpty() || !_unsettledMoves.isEmpty()
        || NativeFileIdentity::probe(_workspace->setDir) != NativeFileIdentity::Presence::Absent)
        return;
    QString err;
    if (_historyPostId && _ngPost->historyService()
        && !_ngPost->historyService()->discardArtifactSet(_historyPostId, _context.setId, &err))
        _log(tr("The temporary files of %1 are gone, but the history still holds their "
                "folder: %2")
                 .arg(_nzbName, err));
}

void PostingJob::_cleanCompressDir()
{
    // Nothing is deleted while a source move is not recorded: its record
    // comes first (lot C5.7).
    if (!_compressDir || _moveRecordFailed)
        return;
    // A queue runtime deletes only its own set, proven by its marker (lot
    // C5.8); keepRar retains it. Without its workspace, nothing at all. Nor a
    // set it took over whose tool the history does not hold proven stopped
    // ("exited": macOS before 2026-12): no tool of its own proves anything of that one.
    if (_queueRuntime) {
        if (!_toolStopProven() || !preparedSetStopProven()) {
            noticeArtifactsKept();
            return;
        }
        QString err;
        if (_workspace && !_workspace->removeArchives(_context.setId, _markerJson, _keepRar, &err)
            && !_keepRar)
            _log(tr("The temporary files of %1 are kept: %2").arg(_nzbName, err));
        else if (_workspace)
            _discardSetIfGone();
        return;
    }
    if (!_toolStopProven()) {
        _log(tr("The temporary files of %1 are kept: their tool may still write in them.")
                 .arg(_nzbName));
        return;
    }
    if (!_keepRar)
        _compressDir->removeRecursively();
    if (_ngPost->debugMode())
        _log(tr("Compressed files deleted."));
}

//! What the tools wrote, durable before it is recorded as verified (lot
//! C5.12): each file of the set's folder, then the folder itself, so that no
//! manifest outlives the contents it describes. A file gone since it was
//! listed is never created again; nothing is written. Windows asks for write
//! access to flush a file, POSIX for none. Test builds only:
//! NGPOST_TEST_FAIL_PREPARED_SYNC, and NGPOST_TEST_REMOVE_BEFORE_SYNC (the name
//! of a file removed once listed).
bool PostingJob::_syncPreparedFiles(QString *failure)
{
    const QString archives = _compressDir ? _compressDir->absolutePath() : QString();
    bool durable = true;
#ifdef NGPOST_TESTING
    durable = !qEnvironmentVariableIsSet("NGPOST_TEST_FAIL_PREPARED_SYNC");
    const QString removedForTest = qEnvironmentVariable("NGPOST_TEST_REMOVE_BEFORE_SYNC");
#endif
    for (const QFileInfo &file : std::as_const(_files)) {
        const QString path = file.absoluteFilePath();
        if (!durable || archives.isEmpty() || !path.startsWith(archives + QLatin1Char('/')))
            continue; // a source a PAR2 alone posts is not ours to write
#ifdef NGPOST_TESTING
        if (!removedForTest.isEmpty() && file.fileName() == removedForTest)
            QFile::remove(path);
#endif
        QFile prepared(path);
#ifdef Q_OS_WIN
        const QIODevice::OpenMode mode = QIODevice::ReadWrite | QIODevice::ExistingOnly;
#else
        const QIODevice::OpenMode mode = QIODevice::ReadOnly | QIODevice::ExistingOnly;
#endif
        durable = prepared.open(mode) && atomicpublish::syncFile(prepared);
    }
    if (durable && !archives.isEmpty())
        durable = noreplace::syncDirectory(archives);
    if (!durable) {
        *failure = tr("The prepared files of %1 could not be made durable: nothing is posted.")
                       .arg(_nzbName);
        _error(*failure);
    }
    return durable;
}

//! Queue runtime (lot C5.8): the explicit list of what the preparation made,
//! in publication order, each file with its role, identity and groups, checked
//! against what was asked, then recorded: the set becomes verified.
bool PostingJob::_recordPreparedSet(QString *failure)
{
    const QString archives = _compressDir ? _compressDir->absolutePath() : QString();
    // The sources admitted with the post, whatever the job keeps of them.
    QSet<QString> originals;
    for (const QFileInfo &file : std::as_const(_options.files))
        originals << file.absoluteFilePath();
    const int nfoAsked = _nfoCopiesAsked; // every copy attempted must be there
    // The volumes the tools are asked for, and nothing else (lot C5.8).
    const QString name = QRegularExpression::escape(_rarName);
    const QRegularExpression volume(
        QStringLiteral("^%1(\\.part\\d+)?\\.rar$|^%1\\.r\\d{2,}$|^%1\\.7z(\\.\\d{3,})?$").arg(name),
        QRegularExpression::CaseInsensitiveOption);
    const QRegularExpression parity(QStringLiteral("^%1(\\..+)?\\.par2$").arg(name),
                                    QRegularExpression::CaseInsensitiveOption);
    QList<PostHistoryStore::ArtifactRecord> records;
    int archiveCount = 0;
    int par2Count = 0;
    int nfoCount = 0;
    const qsizetype nbGroups = _grpList.size();
    for (const QFileInfo &file : std::as_const(_files)) {
        const QString path = file.absoluteFilePath();
        NativeFileIdentity identity;
        if (NativeFileIdentity::probe(path, &identity) != NativeFileIdentity::Presence::Present
            || identity.directory || identity.link) {
            *failure = tr("The prepared file %1 is missing or is not a regular file: nothing is "
                          "posted.")
                           .arg(path);
            _error(*failure);
            return false;
        }
        PostHistoryStore::ArtifactRecord record;
        record.sequence = static_cast<int>(records.size());
        record.path = path;
        record.size = identity.size;
        record.mtime = QString::number(identity.mtimeMs);
        record.identityJson = identity.toJson();
        record.publish = true;
        const bool inside = !archives.isEmpty() && path.startsWith(archives + QLatin1Char('/'));
        if (_copiedNfoPaths.contains(path)) {
            record.role = QStringLiteral("nfo");
            ++nfoCount;
        } else if (inside && parity.match(file.fileName()).hasMatch()) {
            record.role = QStringLiteral("par2");
            ++par2Count;
        } else if (inside && _doCompress && volume.match(file.fileName()).hasMatch()) {
            record.role = QStringLiteral("archive");
            ++archiveCount;
        } else if (!inside && !_doCompress && originals.contains(path)) {
            record.role = QStringLiteral("source"); // an original a PAR2 alone posts
        } else {
            *failure = tr("%1 is not one of the files this preparation made: nothing is posted.")
                           .arg(path);
            _error(*failure);
            return false;
        }
        // Drawn once, here: the transfer posts each file to these groups.
        record.groups = (_obfuscateArticles && _options.groupPolicyPerFile && nbGroups > 1
                             ? QStringList(_grpList.at(
                                   static_cast<qsizetype>(QRandomGenerator::global()->bounded(
                                       static_cast<int>(nbGroups)))))
                             : QStringList(_grpList))
                            .join(QLatin1Char(','));
        records << record;
    }
    if ((_doCompress && archiveCount == 0) || (_doPar2 && par2Count == 0) || nfoCount < nfoAsked) {
        *failure = tr("The preparation of %1 did not make every file it should have (archives, "
                      "PAR2 or NFO): nothing is posted.")
                       .arg(_nzbName);
        _error(*failure);
        return false;
    }
    PostHistoryService *history = _ngPost->historyService();
    QString err = QStringLiteral("no history");
    if (!history
        || !history->recordPreparedArtifacts(_context.postId,
                                             _context.runId,
                                             _context.setId,
                                             records,
                                             &err)) {
        _error(tr("History database error: %1").arg(err));
        *failure = queue::stepError(queue::kStepStoreFailed, err);
        return false;
    }
    _freezeGroups(records);
    return true;
}

void PostingJob::_freezeGroups(const QList<PostHistoryStore::ArtifactRecord> &artifacts)
{
    _frozenGroups.clear();
    for (const PostHistoryStore::ArtifactRecord &artifact : artifacts)
        if (artifact.publish && !artifact.groups.isEmpty())
            _frozenGroups.insert(artifact.path, artifact.groups.split(QLatin1Char(',')));
}

PreparedManifest PostingJob::manifestOf(const PostHistoryStore::ArtifactSetRecord &set)
{
    PreparedManifest manifest;
    manifest.dir = set.plan.archiveDir;
    QList<PostHistoryStore::ArtifactRecord> artifacts = set.artifacts;
    std::sort(artifacts.begin(), artifacts.end(), [](const auto &a, const auto &b) {
        return a.sequence < b.sequence;
    });
    for (const PostHistoryStore::ArtifactRecord &artifact : std::as_const(artifacts)) {
        if (!artifact.publish)
            continue;
        manifest.files << artifact.path;
        if (artifact.role == QLatin1String("nfo"))
            manifest.copiedNfos << artifact.path;
        manifest.compressed = manifest.compressed || artifact.role == QLatin1String("archive");
        manifest.par2 = manifest.par2 || artifact.role == QLatin1String("par2");
    }
    manifest.bytes = set.bytes;
    return manifest;
}

//! A queued resume posts only from a manifest the history holds whole (lot
//! C6.4); the history unreadable, nothing starts and the post waits for it.
bool PostingJob::_resumeManifestIntact()
{
    if (!_activationRefused.isEmpty()) {
        _activationStoreFailed = true;
        _error(tr("History database error: %1").arg(_activationRefused));
        return false;
    }
    if (!_queueRuntime || !_resumeFromHistory)
        return true;
    PostHistoryService *history = _ngPost->historyService();
    QString err;
    const auto intact = history ? history->manifestIntact(_context.postId, &err)
                                : std::optional<bool>();
    if (!intact) {
        _activationStoreFailed = true;
        _error(tr("History database error: %1")
                   .arg(err.isEmpty() ? QStringLiteral("no history") : err));
        return false;
    }
    if (!*intact) {
        _error(
            tr("The history no longer holds every file of %1: nothing is posted.").arg(_nzbName));
        _abortBeforeTransfer(_resumeFromHistory);
        return false;
    }
    return true;
}

//! Queue runtime activated on a prepared set (lot C5.8): its durable manifest
//! only, never a scan, checked in full; any doubt and nothing is posted.
PreparedManifest PostingJob::_loadPreparedSet(QString *failure)
{
    PostHistoryService *history = _ngPost->historyService();
    QString err;
    const auto set = history ? history->artifactSet(_context.setId, &err)
                             : std::optional<PostHistoryStore::ArtifactSetRecord>();
    auto refuse = [failure](const QString &why) {
        *failure = queue::stepError(queue::kPreparedFilesChanged, why);
        return PreparedManifest();
    };
    if (!set && history && err.isEmpty())
        return refuse(QStringLiteral("no such set")); // read, and not there
    if (!set) {
        _activationStoreFailed = true;
        *failure = queue::stepError(queue::kStepStoreFailed,
                                    err.isEmpty() ? QStringLiteral("no history") : err);
        return {};
    }
    if (!_context.setCurrent)
        return refuse(QStringLiteral("no longer the set of its post"));
    // A resume checks only the files it still posts from (lot C6.4): one
    // already posted in full may be gone, its proofs and places stay.
    const auto needed = _resumeFromHistory
        ? std::function<bool(const QString &)>([this](const QString &path) {
        return _resumeFileStatesByPath.contains(QFileInfo(path).absoluteFilePath());
    })
        : std::function<bool(const QString &)>();
    const QString why = preparedset::refusal(*set, _context.postId, needed);
    if (!why.isEmpty())
        return refuse(why);
    if (!_loadWorkspace(&*set) || !_workspace)
        return refuse(QStringLiteral("its folder is no longer provably its own"));
    _freezeGroups(set->artifacts);
    return manifestOf(*set);
}

QString PostingJob::_archiveFolder(const QString &tmpFolder, const QString &archiveName) const
{
    return _workspace ? _workspace->archiveDir : QString("%1/%2").arg(tmpFolder, archiveName);
}

//! Queue runtime (lot C5.8): the folder of its set, in that order: its places
//! recorded, the folders created, the identity of its marker recorded. Any
//! failure stops there; what was created is kept (nothing proves it ours).
bool PostingJob::_openWorkspace()
{
    if (!_queueRuntime || _workspace)
        return true;
    PostHistoryService *history = _ngPost->historyService();
    QString err;
    const auto plan = PreparationWorkspace::plan(_context.setRoot,
                                                 _context.postId,
                                                 _context.setGeneration,
                                                 &err);
    if (!plan || !history || _context.setId.isEmpty()) {
        _stepFailure = tr("No temporary folder can be used for %1: %2")
                           .arg(_nzbName, err.isEmpty() ? QStringLiteral("no set") : err);
        _error(_stepFailure);
        return false;
    }
    const PostHistoryStore::ArtifactSetPlan places{ _context.setId,
                                                    _context.postId,
                                                    _context.runId,
                                                    _context.setGeneration,
                                                    _context.setRecipeRevision,
                                                    plan->root,
                                                    plan->archiveDir,
                                                    plan->stagingDir };
    if (!history->createArtifactSet(places, &err)) {
        _error(tr("History database error: %1").arg(err));
        _stepFailure = queue::stepError(queue::kStepStoreFailed, err);
        return false;
    }
    NativeFileIdentity marker;
    if (!plan->create(_context.setId, &marker, &err)) {
        _stepFailure = tr("Couldn't create the temporary folder '%1': %2").arg(plan->setDir, err);
        _error(_stepFailure);
        return false;
    }
    if (!history->recordArtifactMarker(_context.postId,
                                       _context.runId,
                                       _context.setId,
                                       marker.toJson(),
                                       &err)) {
        _error(tr("History database error: %1").arg(err));
        _stepFailure = queue::stepError(queue::kStepStoreFailed, err);
        return false;
    }
    _workspace = *plan;
    _markerJson = marker.toJson();
    _tmpPath = plan->root;
    return true;
}

//! Queue runtime activated on a prepared set (lot C5.8): its folder and marker
//! as the history holds them, so that its cleanup stays the set's own.
bool PostingJob::_loadWorkspace(const PostHistoryStore::ArtifactSetRecord *known)
{
    if (!_queueRuntime || _workspace || _context.setId.isEmpty())
        return _workspace.has_value();
    // The record just read when there is one: never a second read whose
    // failure would look like a folder that changed.
    PostHistoryService *history = _ngPost->historyService();
    const auto set = known ? std::optional<PostHistoryStore::ArtifactSetRecord>(*known)
        : history          ? history->artifactSet(_context.setId)
                           : std::optional<PostHistoryStore::ArtifactSetRecord>();
    const auto plan = set
        ? PreparationWorkspace::plan(set->plan.root, _context.postId, set->plan.generation)
        : std::nullopt;
    if (!plan || set->markerIdentityJson.isEmpty() || plan->archiveDir != set->plan.archiveDir)
        return false;
    _workspace = *plan;
    _markerJson = set->markerIdentityJson;
    return true;
}

QString PostingJob::_createArchiveFolder(const QString &tmpFolder, const QString &archiveName)
{
    if (_workspace) {
        // Created with its set: the tools write there and nowhere else.
        delete _compressDir;
        _compressDir = new QDir(_workspace->archiveDir);
        return _workspace->archiveDir;
    }
    QString archiveTmpFolder = QString("%1/%2").arg(tmpFolder).arg(archiveName);
    _compressDir = new QDir(archiveTmpFolder);
    if (_compressDir->exists()) {
        _error(tr("The temporary directory '%1' already exists... (either remove it or change the "
                  "archive name)")
                   .arg(archiveTmpFolder));
        delete _compressDir;
        _compressDir = nullptr;
        return QString();
    } else {
        if (!_compressDir->mkpath(".")) {
            _error(tr("Couldn't create the temporary folder: '%1'...").arg(archiveTmpFolder));
            delete _compressDir;
            _compressDir = nullptr;
            return QString();
        }
    }
    return archiveTmpFolder;
}

void PostingJob::onExtProcError(QProcess::ProcessError error)
{
    // FailedToStart does not emit finished(): a missing interpreter or shared
    // library must terminate this job, rather than leaving it packing forever.
    if (error != QProcess::FailedToStart || !_extProc || _preparationStopped)
        return;
    const QString message = tr("Could not start external tool %1: %2")
                                .arg(_extProc->program(), _extProc->errorString());
    _error(message);
    if (!_restoreObfuscatedFileNames())
        _error(tr("Some source files are still under their obfuscated name; ngPost will try "
                  "again when the job ends."));
    const bool par2 = _extProcIsPar2;
    _cleanExtProc();
    if (_compressDir)
        _cleanCompressDir();
    if (_stepDriven) {
        _finishStep(par2 ? queue::PrepStep::Par2 : queue::PrepStep::Compress, false, message);
        return;
    }
    _abortBeforeTransfer();
}

void PostingJob::onExtProcReadyReadStandardOutput()
{
    _onToolOutput(_extProc->readAllStandardOutput());
}

void PostingJob::_onToolOutput(const QByteArray &output)
{
    _noteProgress(output, false);
    if (_ngPost->debugMode()) // told masked once it ends: it may repeat a password
        keepEnd(_toolOutput, _toolOutputCut, output);
    else if (_isActiveJob) {
        if (!_limitProcDisplay || ++_nbProcDisp % 42 == 0)
            _log("*", false);
    }
}

void PostingJob::onExtProcReadyReadStandardError()
{
    _onToolErrorOutput(_extProc->readAllStandardError());
}

void PostingJob::_onToolErrorOutput(const QByteArray &output)
{
    _noteProgress(output, true);                  // where its arguments may send its progress
    keepEnd(_toolErrors, _toolErrorsCut, output); // told masked once it ends: a password?
    const bool parpar = _extProcIsPar2 && (_par2Tool == par2::Tool::ParPar);
    if (parpar && !_ngPost->debugMode() && _isActiveJob
        && (!_limitProcDisplay || ++_nbProcDisp % 42 == 0))
        _log("*", false);
}

bool PostingJob::_checkTmpFolder() const
{
    if (_tmpPath.isEmpty()) {
        _error(tr("NO_POSSIBLE_COMPRESSION: You must define the temporary directory..."));
        return false;
    }

    QFileInfo fi(_tmpPath);
    if (!fi.exists() || !fi.isDir() || !fi.isWritable()) {
        _error(tr("ERROR: the temporary directory must be a WRITABLE directory..."));
        return false;
    }

    return true;
}

qint64 PostingJob::_dirSize(const QString &path)
{
    qint64 size = 0;
    QDir dir(path);
    for (const QFileInfo &fi : dir.entryInfoList(QDir::Files | QDir::Hidden | QDir::System
                                                 | QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (fi.isDir())
            size += _dirSize(fi.absoluteFilePath());
        else
            size += fi.size();
    }
    return size;
}

bool PostingJob::_canCompress(bool checkTemporaryPath) const
{
    //1.: the _tmp_folder must be writable
    if (checkTemporaryPath && !_checkTmpFolder())
        return false;

    //2.: check _rarPath is executable
    QFileInfo fi(_rarPath);
    if (!fi.exists() || !fi.isFile() || !fi.isExecutable()) {
        _error(tr("Compression tool unavailable: %1. Install the selected tool or choose a path in "
                  "Compression Settings.")
                   .arg(_rarPath.isEmpty() ? _options.rarTool : _rarPath));
        return false;
    }

    return true;
}

bool PostingJob::_canGenPar2(bool checkTemporaryPath) const
{
    //1.: the _tmp_folder must be writable
    if (checkTemporaryPath && !_checkTmpFolder())
        return false;

    //2.: check _ is executable
    QFileInfo fi(_par2Path);
    if (!fi.exists() || !fi.isFile() || !fi.isExecutable()) {
        // This aborts the whole post (see the callers), so it has to say which
        // tool was expected and where to fix it, rather than "not available".
        if (_par2Path.isEmpty())
            _error(
                tr("ERROR: no PAR2 tool is available for %1, so this post is stopped before the "
                   "transfer.\nInstall it, select another PAR2_TOOL, or set PAR2_SOURCE = custom "
                   "and PAR2_PATH to its executable in the configuration "
                   "(PAR2 Settings in the GUI).")
                    .arg(par2::toolName(_par2Tool)));
        else
            _error(
                tr("ERROR: the PAR2 tool for %1 is not an executable file, so this post is stopped "
                   "before the transfer:\n    %2\nSet PAR2_SOURCE = custom and fix PAR2_PATH in "
                   "the configuration (PAR2 Settings "
                   "in the GUI).")
                    .arg(par2::toolName(_par2Tool), _par2Path));
        return false;
    }

    return true;
}
