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

#ifndef POSTINGJOB_H
#define POSTINGJOB_H
#include "PostingJobExecution.h"
#include "utils/NativeFileIdentity.h"
#include "PostingJobOptions.h"
#include "history/PostHistoryStore.h"
#include "queue/QueueTypes.h"
#include "tools/PreparationWorkspace.h"
#include "utils/Macros.h"

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QFileInfoList>
#include <QMap>
#include <QMutex>
#include <QProcess>
#include <QQueue>
#include <QSet>
#include <QStringList>
#include <QTextStream>
#include <QThread>

#include <functional>
#include <QTime>
#include <QTimer>
#include <QVector>
class ExternalToolProcess;
class NgPost;
class NntpConnection;
class NntpFile;
class NntpArticle;
class PostHistoryService;
class PostingWidget;
class Poster;

using AtomicBool = QAtomicInteger<unsigned short>; // 16 bit only (faster than using 8 bit variable...)

/*!
 * \brief PostingJob is an active object that will do a posting job
 * it will be possible to move it to a thread to not freeze the HMI
 * it will signal it's progressbarion to PostingWidget
 *
 * NgPost will only have one PostingJob active at a time
 * but it will be able to hold a Pending queue
 */
class PostingJob : public QObject
{
    Q_OBJECT
    friend class Poster;
    friend class ArticleBuilder;
    friend class NgPost;

public:
    //! Kept as a nested name for the existing call sites; the definition lives
    //! in PostingJobOptions.h so that the options can carry it.
    using ResumeFileState = PostingJobResumeFileState;

    enum class PauseReason { None, User, ConnectionBackoff, VpnRecovery };
    //! How a preparation tool prints its progress, in its own words.
    enum class ProgressFormat {
        None,
        Archiver,
        Par2cmdline,
        ParPar,
        MultiPar
    };
    Q_ENUM(PauseReason)

private:
    static PauseReason _mergedPauseReason(PauseReason current, PauseReason incoming);

    NgPost *const _ngPost; //!< handle on the application to access global configs

    //! Frozen at construction: a job may wait in the queue while the global
    //! settings change, and it must be posted with the settings it was queued
    //! with. Also carries the facts (raw input paths, metadata, what the
    //! original post did) that describe the job without driving it.
    const PostingJobOptions _options;

    //! Payload boundary frozen for this job. It is deliberately independent
    //! from NgPost::articleSize(), which may change while the job is queued.
    const qint64 _articleSizeBytes;

    QFileInfoList _files;  //!< populated on constuction using a QStringList of paths

    //! Its tab: set when it is made, or later for a queue runtime whose tab
    //! is opened from the queue while it runs (lot C7a.6).
    PostingWidget *_postWidget;
    bool _reportsToAutoTab; //!< without a tab of its own, at its creation

    QProcess *_extProc;
    //! Queue runtime (lot C5.6): its tool runs under a supervisor that proves
    //! its stop. Kept after its end, until the next tool: what it proved
    //! decides what may be renamed back or deleted.
    ExternalToolProcess *_tool = nullptr;
    QString _toolProgram;
    QString _toolDurable;            //!< tool state the history holds for this launch, "" none
    QString _toolFailure;            //!< why its tool could not run (exec), shown as the step error
    QString _toolProof;              //!< its proof file, removed once the history holds the stop
    bool _toolStoreFailed = false;   //!< a supervision step could not be recorded
    bool _toolAllowed = false;       //!< told to run: without it, the tool never existed
    bool _toolEndRecorded = false;   //!< its end is held by the history
    bool _toolEndedUnproven = false; //!< a tool ended without proof: nothing is touched
    bool _toolEndedExited = false;   //!< a tool only "exited" (macOS): nothing is deleted
    QDir *_compressDir;
    bool _limitProcDisplay;
    bool _extProcIsPar2;
    ushort _nbProcDisp;
    int _toolPercent = -1;   //!< the last percentage its running tool printed; -1 none yet
    ProgressFormat _toolFormat = ProgressFormat::None; //!< how its running tool prints it
    bool _toolProgressOnErrors = false; //!< on its error output, as its arguments chose
    QByteArray _toolCarry;   //!< the end of its tool's last read: a percentage may go on
    int _toolPhase = 0;      //!< MultiPar: the phase its bare percentages are of
    QByteArray _toolErrors;  //!< its tool's error output, whole lines, told once it ends
    QByteArray _toolOutput;  //!< its tool's output, likewise (debug mode only)
    bool _toolErrorsCut = false; //!< cut in a line that goes on: skipped up to its end
    bool _toolOutputCut = false; //!< likewise
    QStringList _toolArgs;   //!< its tool's arguments: their secrets are masked in its words
    QString _toolSaid;       //!< the last words of its ended tool, masked, for its failure

#ifdef __USE_TMP_RAM__
    QString _tmpPath; //!< can be overwritten by _ngPost->_ramPath
#else
    const QString _tmpPath;
#endif
    const QString _rarPath;
    QString _rarArgs;
    const uint _rarSize;
    const bool _useRarMax;
    const uint _par2Pct;
    const QString _par2Path;
    const QString _par2Args;
    const par2::Tool _par2Tool;

    const bool _doCompress;
    const bool _doPar2;
    const QString _rarName;
    const QString _rarPass;
    const bool _keepRar;
    bool _splitArchive;

    QVector<NntpConnection *> _nntpConnections;   //!< the NNTP connections (owning the TCP sockets)
    QVector<NntpConnection *> _closedConnections; //!< the NNTP connections (owning the TCP sockets)

    QString _nzbName;                  //!< name of nzb that we'll write (without the extension)
    QQueue<NntpFile *> _filesToUpload; //!< list of files to upload (that we didn't start)
    QSet<NntpFile *> _filesInProgress; //!< files in queue to be uploaded (Articles have been produced)
    QSet<NntpFile *> _filesFailed;     //!< files that couldn't be read
    uint _nbFiles;                     //!< number of files to post in this iteration
    uint _nbPosted;                    //!< number of files posted

    QString _originalDirectory;

    QString _nzbFilePath;
    QFile *_nzb;            //!< nzb file that will be filled on the fly when a file is fully posted
    QTextStream _nzbStream; //!< txt stream for the nzb file

    NntpFile *_nntpFile; //!< current file that is getting processed
    QFile *_file;        //!< file handler on the file getting processed
    uint _part;          //!< part number (Article) on the current file

    QElapsedTimer _timeStart;  //!< to get some stats (upload time and avg speed)
    quint64 _totalSize;        //!< bytes of the files that went through, legacy value
    //! Bytes of the archive and its parity, copied .nfo excluded, before yEnc
    //! encoding. Unlike _totalSize this is known upfront and does not shrink
    //! when a file fails, so it describes what the post IS.
    quint64 _postSizeBytes;
    //! Absolute paths of the .nfo copied next to the rar volumes (KEEP_NFO_EXTENSION):
    //! posted, but not part of the archive.
    QSet<QString> _copiedNfoPaths;
    QDateTime _startedAtWall;  //!< wall clock, _timeStart is monotonic only
    QDateTime _finishedAtWall;
    QElapsedTimer _pauseTimer; //!< to record the time when ngPost is in pause
    qint64 _pauseDuration;     //!< total duration of all pauses

    int _nbConnections; //!< available number of NntpConnection (we may loose some)
    int _nbThreads;     //!< size of the ThreadPool

    uint _nbArticlesUploaded; //!< number of Articles that have been uploaded (+ failed ones)
    uint _nbArticlesFailed;   //!< number of Articles that failed to be uploaded
    quint64 _uploadedSize;    //!< bytes posted (to compute the avg speed)
    uint _nbArticlesTotal;    //!< number of Articles of all the files to post
    //! A resume: articles earlier runs confirmed, in the files it posts or in
    //! files they posted whole, which are not in _nbArticlesTotal.
    uint _nbArticlesConfirmedBefore = 0;
    uint _nbArticlesOfCompletedFiles = 0;
    void _countArticlesPostedBefore();

    AtomicBool _stopPosting;
    // User/requested cancellation, distinct from normal worker shutdown.
    bool _cancelRequested = false;
    AtomicBool _noMoreFiles;

    bool _postStarted;
    const bool _queueRuntime; //!< built for an executor: see JobExecutionContext
    JobExecutionContext _context;
    bool _preparationStopped = false; //!< quiescePreparation() ran: no tool end counts
    bool _artifactCleanupAllowed = false; //!< see allowArtifactCleanup()
    bool _keptNoticeGiven = false;        //!< see noticeArtifactsKept()
    qint64 _activeMsAtEnd = -1;           //!< transfer time frozen by _stopProducers()
    bool _postActionsQueued = false;
    bool _manifestEngaged = false;   //!< see transferManifestEngaged()
    QString _scratchNzbPath;         //!< queue runtime: where the NZB streams before F2
    bool _stepDriven = false;        //!< see setStepDriven()
    bool _compressedThisRun = false; //!< compression ended well: PAR2 covers the archive
    bool _collected = false;         //!< files to publish already collected
    qint64 _bytesReported = 0;       //!< temporary bytes already reported by steps
    bool _packed;
    bool _postFinished;

    const bool _obfuscateArticles;
    const bool _obfuscateFileName;

    AtomicBool _delFilesAfterPost;
    const QFileInfoList _originalFiles;

    QString _nfoSrcToCopy; //!< absolute path of the .nfo to copy next to the nzb (resolved at job start, copied on success)
    QString _postInfoFilePath; //!< post info file once written, empty otherwise
    std::optional<NativeFileIdentity> _scratchIdentity; //!< the scratch this run created
    QString _postInfoReservedPath;   //!< queued post: where F2 reserved it (lot C5.9d)
    bool _postInfoDecided = false;   //!< F2 settled it for this run: reserved, or not written
    PostInfoData _finalPostInfoData; //!< consolidated description, cached
    bool _finalPostInfoDataReady = false;
    //! The streamed NZB remains authoritative when the history could not be
    //! finalized; regenerating/exporting from stale rows would corrupt facts.
    bool _historyDataUnreliable = false;

    QMutex _secureDiskAccess;

    QVector<Poster *> _posters;

    const bool _overwriteNzb;

    QMap<QString, QString> _obfuscatedFileNames; //!< obfuscated path -> real path, undone after compression
    QString _obfuscationStagingPath;              //!< folder the obfuscated inputs were moved to (empty if none)
    //! Queue runtime (lot C5.7): the journal sequence of each obfuscated path,
    //! and every journaled move not recorded as restored yet (moved, blocked,
    //! or whose outcome the history refused): held until it is.
    QMap<QString, int> _moveSequences;
    QSet<int> _unsettledMoves;
    bool _moveRecordFailed = false; //!< the history refused an outcome: the step fails
    int _nextMoveSequence = 0;
    QString _stepFailure; //!< why the step being started could not start
    //! Queue runtime (lot C5.8): the folder of its artifact set, and the
    //! identity of its marker; nothing else is ever deleted for it.
    std::optional<PreparationWorkspace> _workspace;
    QString _markerJson;
    //! The groups of each file to post, as its manifest froze them (lot C5.8).
    QHash<QString, QStringList> _frozenGroups;
    bool _activationStoreFailed = false; //!< its manifest could not be read
    bool _historyFlushed = true;         //!< its confirmations reached the history
    QString _activationRefused;          //!< why its history could not be read
    bool _finalizationRepair = false;    //!< finishes a finalization, sends nothing
    bool _repairPublished = false;       //!< ...and its F2 published the NZB
    bool _repairSucceeded = false;       //!< ...for a run its history records a success
    bool _repairNeedsSecret = false;     //!< ...whose password is still to be found
    QString _repairSecret;               //!< ...once found
    int _nfoCopiesAsked = 0;             //!< .nfo copies into the archive folder attempted

    const QList<QString>
        _grpList; //!< Newsgroup where we're posting in a list format to write in the nzb file
    const std::string _from; //!< email of poster (if empty, random one will be used for each file)

    bool _use7z;

    //! Read by the NNTP worker threads to stop article admission before the
    //! queued connection-kill events arrive.
    AtomicBool _isPaused;
    PauseReason _pauseReason;
    //! Frozen when the job enters ngPost's queue. `_vpnRetained` prevents a
    //! recovery/user-resume transition from reference-counting it twice.
    bool _vpnRequired;
    bool _vpnRetained;

    QTimer _resumeTimer;
    //! Consecutive backoff cycles in which every connection had its
    //! credentials refused and none reached the posting state.
    ushort _authRejectedCycles;
    //! A provider can refuse good credentials for a while -- connections left
    //! over by a crashed run still count against its limit -- so one refused
    //! cycle is not proof. Three are, and replaying bad credentials forever is
    //! what gets an account or an address blocked.
    static constexpr ushort kMaxAuthRejectedCycles = 3;

    bool _isActiveJob;
    qint64 _historyPostId;
    const bool _resumeFromHistory;
    const QMap<QString, ResumeFileState> _resumeFileStatesByPath;

#ifdef __COMPUTE_IMMEDIATE_SPEED__
    quint64 _immediateSize; //!< bytes posted (to compute the avg speed)
    QTimer _immediateSpeedTimer;
    QString _immediateSpeed;
    const bool _useHMI;
#endif

public:
    PostingJob(NgPost *ngPost,
               const PostingJobOptions &options,
               PostingWidget *postWidget = nullptr,
               QObject *parent = nullptr);
    //! A runtime of the queue (lot C3): it writes no history row of its own and
    //! reports only to its executor, never to NgPost's job coordinator.
    PostingJob(NgPost *ngPost,
               const PostingJobOptions &options,
               const JobExecutionContext &context,
               PostingWidget *postWidget = nullptr,
               QObject *parent = nullptr);
    ~PostingJob() override;

    qint64 articleSizeBytes() const { return _articleSizeBytes; }

    void pause(PauseReason reason = PauseReason::User);
    void resume();
    bool resumeIfPausedFor(PauseReason reason);
    bool waitForVpnAfterUserResume();

#ifdef NGPOST_TESTING
    static PauseReason mergePauseReasonForTest(PauseReason current, PauseReason incoming)
    { return _mergedPauseReason(current, incoming); }
#endif

    inline QString avgSpeed() const;
    //! "<n> <unit>B/s" for @p bytes sent in @p ms; none within the first ms,
    //! never inf or nan (a post stopped as it started).
    inline static QString speedText(double bytes, qint64 ms);
    //! Bytes sent per second over its transfer so far, 0 before it starts.
    inline qint64 bytesPerSecond() const;

    inline void articlePosted(quint64 size);
    inline void articleFailed(quint64 size);

    inline uint nbArticlesTotal() const;
    inline uint nbArticlesUploaded() const;
    //! The whole post, files earlier runs posted whole included.
    uint nbArticlesOfPost() const { return _nbArticlesTotal + _nbArticlesOfCompletedFiles; }
    //! Its progress over the whole post: the articles earlier runs confirmed,
    //! and those this run dealt with, posted or failed (as nbArticlesUploaded).
    uint nbArticlesDone() const
    {
        return qMin(nbArticlesOfPost(), _nbArticlesConfirmedBefore + _nbArticlesUploaded);
    }
    //! Files an earlier run posted whole (path, number of articles).
    const QMap<QString, uint> &filesPostedBefore() const { return _options.resumeCompletedFiles; }
    //! Its line in the Auto Posting tab follows it: the tab's own posts, never
    //! one opened in a tab from the queue (lot C7a.6).
    bool reportsToAutoTab() const { return _reportsToAutoTab; }
    void setReportsToAutoTab(bool reports) { _reportsToAutoTab = reports; }
    inline uint nbArticlesFailed() const;
    uint nbArticlesUnknown() const;
    inline bool hasUploaded() const;

    inline const QString &nzbName() const;
    inline const QString &rarName() const;
    inline const QString &rarPass() const;
    inline QString postSize() const;

    //! Bytes of the archive and its parity, copied .nfo excluded, before yEnc.
    //! Known as soon as the upload list is built, so it describes the post even
    //! when some files end up failing.
    inline quint64 postSizeInBytes() const;
    inline QString postSizeHuman() const;
    //! par2 redundancy to DESCRIBE the post: the original one for a resume,
    //! and < 0 when there is no par2 at all.
    inline int describedPar2Pct() const;
    //! Poster written in the nzb. Under article obfuscation the real From: of
    //! each article is random and differs from this one.
    inline QString nzbPoster() const;
    //! First path the user actually gave, before a folder was expanded.
    inline QString sourcePath() const;
    inline QString sourceName() const;
    inline const QStringList &inputPaths() const;
    inline const QMap<QString, MetaValue> &postMeta() const;
    inline qint64 historyPostId() const;
    inline bool isResumeFromHistory() const;

    //! Description of this post, for a post info file or a post command. Once
    //! _buildFinalPostInfoData() has run, this is the consolidated view: for a
    //! resume the live job only knows the leftovers, so both the sheet and the
    //! hooks must read the same finalised description.
    PostInfoData postInfoData() const;
    inline const QDateTime &startedAtWall() const;
    inline const QDateTime &finishedAtWall() const;

    inline bool hasCompressed() const;
    inline bool hasPacking() const;
    inline bool isPacked() const;
    inline bool hasPostStarted() const;
    inline bool hasPostFinished() const;
    inline bool hasPostFinishedSuccessfully() const;
    //! Its post went through: sent whole, or its finalization repaired for a
    //! run its history records a success (review 68.3).
    bool postWentThrough() const
    {
        return _finalizationRepair ? _repairSucceeded : hasPostFinishedSuccessfully();
    }
    //! Stop/Cancel was requested, whether or not the job had already finished.
    inline bool cancelRequested() const;

    //! The success rule itself, so it can be exercised without a live post.
    inline static bool postSucceeded(bool postFinished, uint nbArticlesFailed, bool anyFileFailed);

    inline PostingWidget *widget() const;
    //! A tab opened for it while it runs (lot C7a.6): from now on it follows
    //! this post's progress, as a tab it started with does. Only once.
    void attachWidget(PostingWidget *postWidget);

    inline QString getFirstOriginalFile() const;

    inline void setDelFilesAfterPosted(bool delFiles);

    inline QString groups() const;
    inline QString from() const;

    inline bool isPosting() const;

    inline bool isPaused() const;
    inline PauseReason pauseReason() const { return _pauseReason; }

    inline const QString &nzbFilePath() const;
    inline const QString &originalDirectory() const;
    //! Temporary folder this job created for its archives or parity, empty
    //! when it made none. _createArchiveFolder() refuses an existing one.
    inline QString archiveFolder() const;

    inline static QString humanSize(double size);

#ifdef __COMPUTE_IMMEDIATE_SPEED__
    inline const QString &immediateSpeed() const;
#endif

    static QString sslSupportInfo();
    static bool supportsSsl();

    qint64 registerHistoryFile(int ordinal, const QFileInfo &file, NntpFile *nntpFile);
    void recordHistoryArticlePosting(NntpArticle *article, int attemptNo);
    void recordHistoryArticlePosted(NntpArticle *article);
    void recordHistoryArticleFailed(NntpArticle *article, const QString &reason);
    void recordHistoryArticleUnknown(NntpArticle *article, const QString &reason);

#ifdef NGPOST_TESTING
    //! The percentage @p tool ("rar", "7zip", "par2cmdline", "parpar") last
    //! told in @p reads of the stream it prints its progress on, -1 if none
    //! (tests).
    static int progressForTest(const QString &tool, const QList<QByteArray> &reads);
    //! Where @p tool, given @p args, prints its progress: "out", "err" or
    //! "none" (tests).
    static QString progressStreamForTest(const QString &tool, const QStringList &args);
    //! The last words of a tool that wrote @p errors on its error output, the
    //! secrets of @p args masked, ParPar's progress dropped if @p parpar (tests).
    static QString toolSaidForTest(const QByteArray &errors,
                                   const QStringList &args = {},
                                   bool parpar = false);
    //! What is kept of what a tool wrote in @p reads (tests).
    static QByteArray keptForTest(const QList<QByteArray> &reads);
    static QStringList buildPar2ArgsForTest(const QString &configuredArgs,
                                            bool useParPar,
                                            bool useMultiPar,
                                            uint redundancy);
    static bool restoreObfuscatedPathsForTest(QMap<QString, QString> &paths,
                                              QString &stagingPath);
    static QSet<QString> unrestoredOriginalsForTest(QMap<QString, QString> const &stillObfuscated)
    { return _unrestoredOriginals(stillObfuscated); }
#endif

public:
    //! Queue-driven mode (plan_queue.md §3.4): the scheduler runs each
    //! preparation step and starts the transfer itself, so the end of a step no
    //! longer chains into the next one. Off, the job keeps its historical flow.
    void setStepDriven(bool driven) { _stepDriven = driven; }
    bool isStepDriven() const { return _stepDriven; }
    //! Starts @p step; its end is reported by preparationStepFinished().
    bool runPreparationStep(queue::PrepStep step);
    //! Stops a running preparation tool and puts renamed sources back, with
    //! no post action. preparationQuiesced() answers, once per call: false
    //! when the tool's stop or the names are not proven back.
    void quiescePreparation();
    //! Source files are still under an obfuscated name: the runtime holds the
    //! only map back and must stay alive.
    bool hasUnrestoredSources() const
    {
        return !_obfuscatedFileNames.isEmpty() || !_unsettledMoves.isEmpty();
    }
    //! Tries once more to put its sources back (lot C5.7): true once none is
    //! left to settle, every move recorded as restored.
    bool settleSources();
    //! What its tool started may still write (running, ended without proof,
    //! only "exited", or a proof the history does not hold yet): the runtime
    //! keeps its files, names and slot, after its preparation too.
    bool holdsUnprovenTool() const;
    //! How far the tool of its running preparation step says it is: its last
    //! printed percentage, -1 before any.
    int toolPercent() const { return _toolPercent; }
    //! Starts the transfer of a queued post. A post that packs must give a
    //! valid @p manifest: its original files are never published instead. A
    //! queue runtime reads it from its set in the history (lot C5.8).
    bool activateTransfer(const PreparedManifest &given);
    //! activateTransfer() failed because the history could not be read.
    bool activationStoreFailed() const { return _activationStoreFailed; }
    //! A queue runtime whose options could not be read from the history (lot
    //! C6.4): its activation sends nothing and says the history failed.
    void refuseActivation(const QString &why) { _activationRefused = why; }
    //! What a verified set publishes, from its durable record (lot C5.8).
    static PreparedManifest manifestOf(const PostHistoryStore::ArtifactSetRecord &set);
    //! Why a compression with obfuscated names is refused where no stop of a
    //! tool can be proven (lot C5.12).
    static QString sourceMovesRefusal();
    //! Says where the files of a set stay when no stop can be proven here.
    void noticeArtifactsKept();
    //! A history write of this run failed: its local end is not reliable.
    bool historyDataUnreliable() const { return _historyDataUnreliable; }
    const JobExecutionContext &executionContext() const { return _context; }
    //! Built for the queue's executor, not for the historical job queue.
    bool isQueueRuntime() const { return _queueRuntime; }

    //! What one attempt did, for F1 (plan_queue.md §6.2).
    struct TransferOutcome
    {
        QString result;   //!< success, partial, failed or cancelled
        QString endCause; //!< normal or user_stop
        QString avgSpeed;
        qint64 activeMs = 0;
        bool transferred = false; //!< the transfer started
        //! What its transfer confirmed is in the history (lot C6.5): neither
        //! its result nor a kept interruption stands on less.
        bool flushed = true;
    };
    TransferOutcome transferOutcome() const;
    //! Queue runtime: stops the transfer (producers stopped and joined, history
    //! flushed, streamed NZB closed) and describes it. Records no result,
    //! publishes nothing, runs no post action. Idempotent.
    TransferOutcome finishTransfer();
    //! Its confirmations flushed again, without waiting (lot C6.5): @p done
    //! says whether the history now holds them.
    void flushHistoryLater(const std::function<void(bool flushed)> &done);
    //! F2: the NZB rebuilt from the history at its destination.
    bool publishDeliverable(QString *error);
    //! A runtime made only to finish a post whose transfer ended in an earlier
    //! session (lot C6.5): F2 from the history, then its post info sheet, never
    //! replaced; no transfer, post command, upload nor deletion of sources.
    //! @p needsSecret: its password is announced but not known here, read
    //! again before each publication; a run that posted nothing needs none.
    void enterFinalizationRepair(bool needsSecret)
    {
        _finalizationRepair = true;
        _repairNeedsSecret = needsSecret;
    }
    bool isFinalizationRepair() const { return _finalizationRepair; }
    //! Its F2 published an NZB (a repaired finalization).
    bool repairPublished() const { return _repairPublished; }
    //! After F3: post info file, post commands, .nfo copy and source deletion.
    void runPostFinalizationWork(bool nzbReady);
    //! Its post commands or upload were handed to the runner, which will say
    //! when they are over (PostCmdRunner::taskFinished).
    bool postActionsQueued() const { return _postActionsQueued; }
    //! The transfer started: articles may have been sent.
    bool hasTransferStarted() const { return _timeStart.isValid(); }
    //! Queue runtime: its complete transfer manifest is recorded.
    bool transferManifestEngaged() const { return _manifestEngaged; }
    //! Queue runtime: whether its temporary archives may go with it (keepRar
    //! still applies). Never decided by the runtime alone.
    void allowArtifactCleanup(bool allowed) { _artifactCleanupAllowed = allowed; }
    //! Queue runtime: the history says the tools of its artifact set are proven
    //! stopped (or none ran). Unreadable, or only "exited", it is not.
    bool preparedSetStopProven() const;

signals:
    void pauseChanged();
    void startPosting(
        bool isActiveJob); //!< connected to onStartPosting (to be able to run on a different Thread)
    void stopPosting();

    void postingStarted(); //!< emitted at the end of onStartPosting
    void noMoreConnection();
    void postingFinished();

    void archiveFileNames(QStringList paths);
    void articlesNumber(uint nbArticles);

    void filePosted(QString filePath, uint nbArticles, uint nbFailed);

    void packingDone();
    //! Queue-driven mode: one preparation step ended. @p bytes is what this
    //! step added to the temporary folder, not the folder's total.
    void preparationStepFinished(queue::PrepStep step, bool ok, const QString &error, qint64 bytes);
    //! Answer to quiescePreparation(): @p proven when nothing it started can
    //! still write and its sources have their names back.
    void preparationQuiesced(bool proven);

public slots:
    void onStopPosting(); //!< for HMI

private slots:
    void onStartPosting(bool isActiveJob);
    void onDisconnectedConnection(NntpConnection *con);

    void onNntpFileStartPosting();
    void onNntpFilePosted();
    void onNntpErrorReading();

    void onExtProcReadyReadStandardOutput();
    void onExtProcReadyReadStandardError();
    void onExtProcError(QProcess::ProcessError error);

    void onCompressionFinished(int exitCode, QProcess::ExitStatus exitStatus);
    void onGenPar2Finished(int exitCode, QProcess::ExitStatus exitStatus);

    void onResumeTriggered();

#ifdef __COMPUTE_IMMEDIATE_SPEED__
    void onImmediateSpeedComputation();
#endif

private:
    //! TMP_RAM when the post fits in it, for an archive or a parity-only post.
    void _chooseTmpPath(bool par2Only);
    bool _refuseUnprovableMoves(queue::PrepStep step);
    //! Reports the end of a preparation step, queued so the caller's decision
    //! is never re-entered.
    void _finishStep(queue::PrepStep step, bool ok, const QString &reported);
    qint64 _compressDirBytes() const;
    //! "out_of_space: <bytes written>" when its tool failed on a full file
    //! system, empty otherwise (review 66b.1).
    QString _outOfSpaceError() const;
    qint64 _stepStartBytes = 0; //!< what its set's folder held as this step began
    void _log(const QString &aMsg, bool newline = true) const; //!< log function for QString
    void _error(const QString &error) const;
    //! What this job alone knows, before the history consolidates it.
    PostInfoData _livePostInfoData() const;
    //! Merges the history into the live view and caches the result, so the
    //! sheet and the post commands describe the same thing. Returns false when
    //! the post cannot be described at all (a resume whose history is
    //! unreadable).
    bool _buildFinalPostInfoData();
    //! Writes the post info file if one was asked for. Never fails a post:
    //! every problem is reported as a warning.
    void _writePostInfoFile();
    QStringList _protectedPaths() const;

    //! Visible in the log, but does NOT mark the run as failed. _error() sets
    //! COMPLETED_WITH_ERRORS, which would be wrong for something that did not
    //! harm the post itself, such as a post info file that could not be
    //! written.
    void _warn(const QString &warning) const;

    int _createNntpConnections();
    void _preparePostersArticles();

    NntpArticle *_readNextArticleIntoBufferPtr(const QString &threadName, char **bufferPtr);

    void _delOriginalFiles();
    bool _neededByNewerPost(const QString &path, bool folder);
    //! _delOriginalFiles() once every article is confirmed, a refusal otherwise.
    void _delOriginalFilesOfCompletePost();

    //! Original paths whose obfuscated source never made it back to its real
    //! name, and which _delOriginalFiles() must therefore leave alone.
    static QSet<QString> _unrestoredOriginals(QMap<QString, QString> const &stillObfuscated);

    //! Empty, or why the queue runtime's sources could not all be moved aside.
    QString _obfuscateInputFileNames(QString const &tmpFolder, QString const &archiveName);
    QString _obfuscateQueuedSource(const QFileInfo &fileInfo, const QString &randomBase);
    bool _obfuscateBeforeCompression(QString const &tmpFolder, QString const &archiveName);
    bool _openWorkspace();
    bool _loadWorkspace(const PostHistoryStore::ArtifactSetRecord *known = nullptr);
    bool _syncPreparedFiles(QString *failure);
    bool _recordPreparedSet(QString *failure);
    bool _resumeManifestIntact();
    PreparedManifest _loadPreparedSet(QString *failure);
    void _freezeGroups(const QList<PostHistoryStore::ArtifactRecord> &artifacts);
    QString _archiveFolder(const QString &tmpFolder, const QString &archiveName) const;
    bool _restoreQueuedSources();
    bool _restoreObfuscatedFileNames();

    void _resolveNfoSource();
    void _copyNfoNextToNzb();
    void _publishNfoNextToNzb();
    void _deleteInventoriedSources();
    bool _recordOutputIdentity(const QString &role,
                               const QString &path,
                               const std::optional<NativeFileIdentity> &identity);
    bool _recordRunHeader(QString *error);
    void _dropRunHeaders();
    void _writeNzbHeaderTo(QTextStream &stream) const;
    void _discardSetIfGone();
    QString _postInfoTemplatePath() const;
    QString _postInfoOutputPattern() const;
    QString _postInfoBaseDir() const;
    bool _postInfoWanted() const;
    void _reservePostInfo();
    void _publishPostInfo();
    static void _postInfoParentSwapForTest(const QString &path);
    bool _stagePostInfo(const QString &staged,
                        const QString &body,
                        bool secret,
                        std::optional<NativeFileIdentity> *identity,
                        QString *error) const;
    void _dropStagedPostInfo(const QString &staged,
                             const std::optional<NativeFileIdentity> &identity) const;
    static bool _stageCopy(const QString &source, const QString &staged);

    inline NntpFile *_getNextFile();

    //! Builds the upload queue. Returns false when the job must not start at
    //! all, which a resume does when one of its sources no longer matches.
    bool _initPosting();
    //! Ends a job that failed before any article could be transferred. Normal
    //! jobs are finalized as failed in history; a refused resume keeps the
    //! original post resumable.
    void _abortBeforeTransfer(bool keepResumeResumable = false);
    PostingJob(NgPost *ngPost,
               const PostingJobOptions &options,
               PostingWidget *postWidget,
               QObject *parent,
               const JobExecutionContext *context);
    void _connectJobSignals();
    void _connectRuntimeSignals();
    void _logStart();
#ifdef __USE_HMI__
    void _connectWidgetSignals();
#endif
    void _createHistoryRecord();
    void _copyNfoToArchive();
    void _collectPackedFiles();
    void _writeNzbHeader();
    void _startPosterThreads(int nbPosters, int nbCon);
    void _postFiles();
    void _finishPosting();

    bool _flushHistoryService();

    void _closeNzb();
    void _stopProducers();
    qint64 _activeMs() const;
    void _recordHistoricalResult();
    void _reportUnpostedFiles();
    void _afterCompletePost();
    void _closeNzbStream();
    bool _publishNzb(QString *error);
    //! F2 of a repaired finalization: published only if the history holds
    //! something posted; a history it cannot read is a store failure (lot C6.5).
    bool _publishRepairedDeliverable(QString *error);
    //! F2 itself: the NZB rebuilt from the history at its destination, its
    //! pending confirmations written first when @p flushFirst.
    bool _publishFromHistory(QString *error, bool flushFirst = true);
    //! The password its NZB and post info sheet announce, if any.
    QString _livePassword() const;
    void _runPostActions(bool nzbReady);
    void _printStats() const;

    bool startCompressFiles(const QString &cmdRar,
                            const QString &tmpFolder,
                            const QString &archiveName,
                            const QString &pass,
                            uint volSize = 0);
    bool startGenPar2(const QString &tmpFolder, const QString &archiveName, uint redundancy = 0);

    bool _canCompress(bool checkTemporaryPath = true) const;
    bool _canGenPar2(bool checkTemporaryPath = true) const;

    bool _finishIfCanceled();
    //! Supervised tools (queue runtime, lot C5.6): see ExternalToolProcess.
    bool _startSupervisedTool(const QString &program, const QStringList &args);
    bool _recordToolState(const QString &state, const QString &capability = {});
    void _onToolReady(const QString &capability, const QString &identityJson);
    void _onToolStarted();
    void _onToolStopped();
    void _stopSupervisedTool();
    void _answerQuiesce();
    //! Nothing this job started can still write: no tool, or its stop proven.
    bool _toolStopProven() const;
    void _failToolStep(queue::PrepStep step, const QString &error);
    void _onToolOutput(const QByteArray &output);
    void _onToolErrorOutput(const QByteArray &output);
    void _terminateExternalProcess();
    void _cleanExtProc();
    //! @p error, with what its tool last said when it said something.
    QString _withToolWords(const QString &error) const;
    //! Its tool, rar or 7-Zip or else its PAR2 tool if @p par2, starts with
    //! @p args: an archiver's secrets are masked in what it prints, and its
    //! progress is read on the stream they send it to.
    void _toolStarts(bool par2, const QStringList &args);
    //! A read of its running tool's output or error output, for its progress.
    void _noteProgress(const QByteArray &output, bool errorOutput);
    //! Once its tool ended: what it wrote, masked as a whole, to the log; its
    //! last words for its failure message. Nothing of it is told before.
    void _settleToolOutput();
    void _createExtProc();
    void _prepareLegacyProcess(void (PostingJob::*onEnd)(int, QProcess::ExitStatus));
    PostHistoryService *_recordHistoryArticleEnd(NntpArticle *article,
                                                 const QString &reason,
                                                 bool unknown);
    void _cleanCompressDir();

    QString _createArchiveFolder(const QString &tmpFolder, const QString &archiveName);

    bool _checkTmpFolder() const;

    qint64 _dirSize(const QString &path);

    inline QString timestamp() const;
};

QString PostingJob::avgSpeed() const
{
    if (!_timeStart.isValid())
        return speedText(0., 0);
    // Over its transfer, the time it lasted then: never what came after (C6.5).
    return speedText(static_cast<double>(_uploadedSize),
                     _activeMsAtEnd >= 0 ? _activeMsAtEnd : _timeStart.elapsed() - _pauseDuration);
}

QString PostingJob::speedText(double bytes, qint64 ms)
{
    QString power = " ";
    double bandwidth = ms > 0 ? bytes / (static_cast<double>(ms) / 1000.) : 0.;
    if (bandwidth > 1024) {
        bandwidth /= 1024;
        power = "k";
    }
    if (bandwidth > 1024) {
        bandwidth /= 1024;
        power = "M";
    }
    return QString("%1 %2B/s").arg(bandwidth, 6, 'f', 2).arg(power);
}

qint64 PostingJob::bytesPerSecond() const
{
    if (!_timeStart.isValid())
        return 0;
    const qint64 ms = _activeMsAtEnd >= 0 ? _activeMsAtEnd : _timeStart.elapsed() - _pauseDuration;
    return ms > 0 ? static_cast<qint64>(_uploadedSize) * 1000 / ms : 0;
}

NntpFile *PostingJob::_getNextFile()
{
    if (_filesToUpload.size()) {
        NntpFile *file = _filesToUpload.dequeue();
        _filesInProgress.insert(file);
        return file;
    } else
        return nullptr;
}

QString PostingJob::timestamp() const
{
    return QTime::currentTime().toString("hh:mm:ss.zzz");
}

void PostingJob::articlePosted(quint64 size)
{
    _uploadedSize += size;
    ++_nbArticlesUploaded;
#ifdef __COMPUTE_IMMEDIATE_SPEED__
    if (_useHMI)
        _immediateSize += size;
#endif
}

void PostingJob::articleFailed(quint64 size)
{
    _uploadedSize += size;
    ++_nbArticlesUploaded;
    ++_nbArticlesFailed;
#ifdef __COMPUTE_IMMEDIATE_SPEED__
    if (_useHMI)
        _immediateSize += size;
#endif
}

uint PostingJob::nbArticlesTotal() const
{
    return _nbArticlesTotal;
}
uint PostingJob::nbArticlesUploaded() const
{
    return _nbArticlesUploaded;
}
uint PostingJob::nbArticlesFailed() const
{
    return _nbArticlesFailed;
}
bool PostingJob::hasUploaded() const
{
    return _nbArticlesTotal > 0;
}

const QString &PostingJob::nzbName() const
{
    return _nzbName;
}
const QString &PostingJob::rarName() const
{
    return _rarName;
}
const QString &PostingJob::rarPass() const
{
    return _rarPass;
}
QString PostingJob::postSize() const
{
    return humanSize(static_cast<double>(_totalSize));
}

quint64 PostingJob::postSizeInBytes() const
{
    return _postSizeBytes;
}
QString PostingJob::postSizeHuman() const
{
    return humanSize(static_cast<double>(_postSizeBytes));
}
int PostingJob::describedPar2Pct() const
{
    return _options.describedPar2Pct();
}
QString PostingJob::nzbPoster() const
{
    return QString::fromStdString(_from);
}
QString PostingJob::sourcePath() const
{
    return _options.inputPaths.isEmpty() ? QString() : _options.inputPaths.first();
}
QString PostingJob::sourceName() const
{
    QString const path = sourcePath();
    return path.isEmpty() ? QString() : QFileInfo(path).fileName();
}
const QStringList &PostingJob::inputPaths() const
{
    return _options.inputPaths;
}
const QMap<QString, MetaValue> &PostingJob::postMeta() const
{
    return _options.meta;
}
qint64 PostingJob::historyPostId() const
{
    return _historyPostId;
}
bool PostingJob::isResumeFromHistory() const
{
    return _resumeFromHistory;
}
const QDateTime &PostingJob::startedAtWall() const
{
    return _startedAtWall;
}
const QDateTime &PostingJob::finishedAtWall() const
{
    return _finishedAtWall;
}

QString PostingJob::humanSize(double size)
{
    QString unit = "B";
    if (size > 1024) {
        size /= 1024;
        unit = "kB";
    }
    if (size > 1024) {
        size /= 1024;
        unit = "MB";
    }
    if (size > 1024) {
        size /= 1024;
        unit = "GB";
    }
    return QString("%1 %2").arg(size, 0, 'f', 2).arg(unit);
}

bool PostingJob::hasCompressed() const
{
    return _doCompress;
}
inline bool PostingJob::hasPacking() const
{
    return _doCompress || _doPar2;
}
bool PostingJob::isPacked() const
{
    return _packed;
}
bool PostingJob::hasPostStarted() const
{
    return _postStarted;
}
bool PostingJob::hasPostFinished() const
{
    return _postFinished;
}
bool PostingJob::cancelRequested() const
{
    return _cancelRequested;
}
bool PostingJob::hasPostFinishedSuccessfully() const
{
    return postSucceeded(_postFinished, _nbArticlesFailed, !_filesFailed.isEmpty());
}
bool PostingJob::postSucceeded(bool postFinished, uint nbArticlesFailed, bool anyFileFailed)
{
    // A file that could not be read never produces a failed ARTICLE: it is put
    // aside in _filesFailed and its articles are simply never built. Looking at
    // nbArticlesFailed alone therefore called a post with a whole missing file
    // a success.
    return postFinished && !nbArticlesFailed && !anyFileFailed;
}

PostingWidget *PostingJob::widget() const
{
    return _postWidget;
}

QString PostingJob::getFirstOriginalFile() const
{
    if (_originalFiles.isEmpty())
        return QString();
    else
        return _originalFiles.first().absoluteFilePath();
}

void PostingJob::setDelFilesAfterPosted(bool delFiles)
{
    _delFilesAfterPost = delFiles ? 0x1 : 0x0;
}

QString PostingJob::groups() const
{
    return _grpList.join(",");
}
QString PostingJob::from() const
{
    return _obfuscateArticles ? QString() : QString::fromStdString(_from);
}

bool PostingJob::isPosting() const
{
    return MB_LoadAtomic(_stopPosting) == 0x0;
}
bool PostingJob::isPaused() const
{
    return MB_LoadAtomic(_isPaused) != 0x0;
}

const QString &PostingJob::nzbFilePath() const
{
    return _nzbFilePath;
}

QString PostingJob::archiveFolder() const
{
    return _compressDir ? _compressDir->absolutePath() : QString();
}

const QString& PostingJob::originalDirectory() const
{
    return _originalDirectory;
}

#ifdef __COMPUTE_IMMEDIATE_SPEED__
const QString &PostingJob::immediateSpeed() const
{
    return _immediateSpeed;
}
#endif

#endif // POSTINGJOB_H
