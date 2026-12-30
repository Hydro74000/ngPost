/*
 * Copyright (c) 2020 Matthieu Bruel <Matthieu.Bruel@gmail.com>
 * Copyright (c) 2024-2026 Hydro74000 <acymap@gmail.com>
 * Licensed under the GNU General Public License v3.0
 */


#ifndef NGPOST_H
#define NGPOST_H
#include "PostingJobOptions.h"
#include "history/NzbSecret.h"
#include "PostingJobOptionsCodec.h"
#include "history/PostHistoryStore.h"
#include "queue/ForeignQueues.h"
#include "queue/QueueEdits.h"
#include "queue/QueueTypes.h"
#include "par2/Par2Settings.h"
#include "tools/ExternalToolResolver.h"
#include "utils/LogTimestamp.h"
#include "utils/PathHelper.h"
#include "utils/CmdOrGuiApp.h"
#include "utils/Macros.h"
#include "utils/NativeFileIdentity.h"
#include "utils/RandomToken.h"

#include <atomic>
#include <QCommandLineOption>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QMutex>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QPointer>
#include <QProcess>
#include <QQueue>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSet>
#include <QSettings>
#include <QTextStream>
#include <QTime>
#include <QVector>
class QTranslator;
class NntpConnection;
struct NntpServerParams;
class NntpFile;
class NntpArticle;
class QCoreApplication;
class QCommandLineParser;
class MainWindow;
class PostingJob;
class PostingWidget;
class FoldersMonitorForNewFiles;
#ifdef __USE_TMP_RAM__
class QStorageInfo;
#endif
class NzbCheck;
class UpdateChecker;
class VpnManager;
class PostHistoryService;
class PostCmdRunner;
class PostingJobExecutor;
class ServiceQueueStore;
struct JobExecutionContext;
struct PostInfoData;
namespace queue
{
class OwnerLock;
class PostQueue;
class QueueExecutor;
class QueueScheduler;
struct QueueEntry;
} // namespace queue
namespace orphanclaims
{
struct Result;
} // namespace orphanclaims

#define NB_ARTICLES_TO_PREPARE_PER_CONNECTION 3

#include "history/QueueReconstruction.h"

#include <QTimer>
#include <functional>
#include <optional>
#include <random>
#include <string>
#include <vector>

/*!
 * \brief The NgPost is responsible to manage the posting of all files, know when it is finished and write the nzb
 *
 * 1.: it parses the command line and /or the config file
 * 2.: it creates an NntpFile for each files to post
 * 3.: it creates the upload Threads (at least one)
 * 4.: it creates the NntpConnections and spreads them amongst the upload Threads
 * 5.: it prepares 2 Articles for each NntpConnections (yEnc encoding done)
 * 6.: it updates the progressbar bar when Articles are posted
 * 7.: it writes NntpFile to the nzb file when they are fully posted
 * 8.: it handles properly the shutdown
 *
 */
class NgPost : public QObject, public CmdOrGuiApp
{
    Q_OBJECT

    friend class MainWindow; //!< so it can access all parameters
    friend class PostingWidget;
    friend class AutoPostWidget;
    friend class PackingSettings;
    friend class AfterPostingSettings;
    friend class Par2SettingsDialog;
    friend class QueueSettings;
    friend class SettingsPage;
    friend class WelcomeDialog;
    friend class PostingJob;
    friend class UpdateChecker;

public:
    enum class Opt {
        HELP = 0,
        LANG,
        VERSION,
        CONF,
        SHUTDOWN_CMD,
        CHECK,
        CHECK_JSON,
        CHECK_FULL,
        QUIET,
        PROXY_SOCKS5,
        DISP_PROGRESS,
        DEBUG,
        DEBUG_FULL,
        POST_HISTORY,
        FIELD_SEPARATOR,
        POST_DB,
        HISTORY_STORE_PASSWORDS,
        NZB_RM_ACCENTS,
        RESUME_WAIT,
        NO_RESUME_AUTO,
        SOCK_TIMEOUT,
        PREPARE_PACKING,
        QUEUE_RESTORE,
        QUEUE_PREPARED_MAX,
        QUEUE_TMP_MARGIN,
        QUEUE_KEEP_ON_CLOSE,
        INPUT,
        OUTPUT,
        NZB_PATH,
        THREAD,
        NZB_UPLOAD_URL,
        NZB_POST_CMD,
        POST_INFO_TEMPLATE,
        POST_INFO_OUTPUT,
        POST_INFO_ONLY_ON_SUCCESS,
        POST_CMD_TIMEOUT,
        POST_CMD_FAIL_IS_ERROR,
        POST_CMD_EXPOSE_PASSWORD,
        NZB_UPLOAD_TIMEOUT,
        //! CLI-only negatives, so a boolean set in the configuration file can
        //! be turned off for a single run (same idea as --vpn / --no_vpn).
        NO_POST_INFO_ONLY_ON_SUCCESS,
        NO_POST_CMD_FAIL_IS_ERROR,
        NO_POST_CMD_EXPOSE_PASSWORD,
        NO_POST_INFO,
        MONITOR_FOLDERS,
        MONITOR_EXT,
        MONITOR_IGNORE_DIR,
        MONITOR_SEC_DELAY_SCAN,
        MSG_ID,
        META,
        POST_META,
        ARTICLE_SIZE,
        FROM,
        GROUPS,
        NB_RETRY,
        GEN_FROM,
        OBFUSCATE,
        OBFUSCATE_FILENAME,
        INPUT_DIR,
        AUTO_DIR,
        MONITOR_DIR,
        DEL_AUTO,
        TMP_DIR,
        RAR_PATH,
        RAR_TOOL,
        RAR_SOURCE,
        RAR_EXTRA,
        RAR_SIZE,
        RAR_MAX,
        KEEP_RAR,
#ifdef __USE_TMP_RAM__
        TMP_RAM,
        TMP_RAM_RATIO,
#endif
        PAR2_PCT,
        PAR2_PATH,
        PAR2_SOURCE,
        PAR2_ARGS_CUSTOM,
        PAR2_TOOL,
        PAR2_ARGS,
        PAR2_BLOCK_SIZE,
        PACK,
        COMPRESS,
        GEN_PAR2,
        GEN_NAME,
        GEN_PASS,
        LENGTH_NAME,
        LENGTH_PASS,
        RAR_NAME,
        RAR_PASS,
        AUTO_PASS,
        AUTO_PACK,
        AUTO_LENGTH_NAME,
        AUTO_LENGTH_PASS,
        AUTO_KEEP_RAR,
        AUTO_PAR2_PCT,
        AUTO_OBFUSCATE,
        RAR_NO_ROOT_FOLDER,
        AUTO_CLOSE_TABS,
        KEEP_NFO_EXTENSION,
        NZB_COPY_NFO,
        AUTO_INCLUDE_NFO,
        AUTO_COMPRESS,
        GROUP_POLICY,
        LOG_IN_FILE,
        SERVER,
        HOST,
        PORT,
        SSL,
        USER,
        PASS,
        CONNECTION,
        ENABLED,
        NZBCHECK,
        CHECK_FOR_UPDATES,
        LAST_UPDATE_CHECK,
        UPDATE_CHANNEL,
        UI_ZOOM,
        UI_THEME,
        VPN_AUTO_CONNECT,
        VPN_BACKEND,        //!< legacy, kept for migration only
        VPN_CONFIG_PATH,    //!< legacy, kept for migration only
        VPN_ACTIVE_PROFILE,
        VPN_LEASE_WAIT_MINUTES,
        VPN_RECOVERY_MAX_ATTEMPTS,
        VPN_PROFILE_NAME,        //!< inside [vpn_profile] block
        VPN_PROFILE_BACKEND,
        VPN_PROFILE_CONFIG_FILE,
        VPN_PROFILE_HAS_AUTH,
        SERVER_USE_VPN, //!< per-server useVpn flag inside [server] block
        VPN,            //!< CLI-only: master switch on
        NO_VPN,         //!< CLI-only: master switch off
        VPN_PROFILE,    //!< CLI-only: select active profile by name
        VPN_CLEANUP_UNATTRIBUTED, //!< CLI-only, requires --yes
        HISTORY,
        HISTORY_SHOW,
        HISTORY_IMPORT_CSV,
        REGENERATE_NZB,
        EXPORT_POST_INFO,
        INCLUDE_PASSWORD,
        RESUME_LIST,
        RESUME_CHECK,
        RESUME_POST,
        RESUME_ALL,
        RESUME_ABANDON,
        RESUME_PURGE,
        DRY_RUN,
        YES,
        JSON,
        QUEUE_LIST, //!< CLI-only, lot C8 (QUEUE_RESTORE is both a key and a command)
        QUEUE_DROP,
        QUEUE_MOVE,
        UPGRADE_HISTORY //!< CLI-only: the user's word for a history to upgrade
    };

    //! The password of the archives the GUI's Auto Posting builds (AUTO_PASS).
    //! Unset keeps the rule of the command line: the default password wins,
    //! else GEN_PASS draws one.
    enum class AutoPass {
        Unset,
        None,
        Random,
        Default
    };

    //! What a post hides from its readers (obfuscate, AUTO_OBFUSCATE).
    struct Obfuscation
    {
        bool articles = false; //!< the subjects and the poster
        bool fileName = false;
    };

    //! What the GUI's Auto Posting tab does to every post it makes (AUTO_PACK,
    //! AUTO_LENGTH_NAME, AUTO_LENGTH_PASS, AUTO_KEEP_RAR, AUTO_PAR2_PCT,
    //! AUTO_OBFUSCATE; its password is AUTO_PASS). Edited by that tab only: PACK and the posting
    //! tabs never change it, and it never changes them.
    struct AutoPacking
    {
        bool compress = false;
        bool genName = false;
        bool doPar2 = false;
        uint lengthName = 17;
        uint lengthPass = 13;
        bool keepRar = false;
        int par2Pct = -1; //!< below 0: the PAR2 settings of the configuration
        std::optional<Obfuscation> obfuscation; //!< none: that of the posts (obfuscate)
    };

private:
    enum class GROUP_POLICY { ALL, EACH_POST, EACH_FILE };
    static const QMap<GROUP_POLICY, QString> sGroupPolicies;

    static const QMap<Opt, QString> sOptionNames;

    //! The keys a configuration older than [server] blocks put at the top
    //! level: _parseConfig() still reads them there, so the merge must not move
    //! one back above the sections and create a second server.
    static QStringList const &topLevelServerKeys();
    //! The keys _parseConfig() gives to a [vpn_profile] block rather than to the
    //! settings, when they stand inside one.
    static QStringList const &vpnProfileKeys();

    //! The "key = value" lines _parseConfig() reads as settings, wherever they
    //! stand: above the sections, or among them when the block they sit in does
    //! not own that key. Comments are left out; the last line wins, as in the
    //! parser.
    static QMap<QString, QString> topLevelSettings(QString const &text);
    //! The lines that make the [server] and [vpn_profile] blocks: their headers
    //! and the keys each block owns, in order. Comments, blank lines and the
    //! settings placed among the blocks are left out, since none of them changes
    //! a server or a profile.
    static QString sectionsText(QString const &text);

    //! Whether ngPost knows a setting name at all, to tell a line it does not
    //! use from one it uses but reads only at startup.
    static bool isKnownSetting(QString const &key);

    //! Whether a setting's value can hold a credential. The log panel ends up in
    //! bug reports, so a message about one of these names the key, never the value.
    static bool isSecretSetting(QString const &key);

    //! The four one-shot VPN overrides (--vpn, --no_vpn, --vpn_profile,
    //! --vpn-cleanup-unattributed). Where there is no VPN integration they are
    //! never registered with the parser and never listed by --help, so --vpn
    //! answers "Unknown option" instead of being accepted and then quietly
    //! ignored -- posting in the clear is the one outcome a user who asked for
    //! a tunnel must never silently get.
    static bool _isVpnOverrideOption(QCommandLineOption const &option);

    enum class AppMode { CMD = 0, HMI = 1 }; //!< supposed to be CMD but a simple HMI has been added

    enum class ERROR_CODE : ushort {
        NONE = 0,
        COMPLETED_WITH_ERRORS,
        ERR_CONF_FILE,
        ERR_WRONG_ARG,
        ERR_NO_INPUT,
        ERR_DEL_AUTO,
        ERR_AUTO_NO_COMPRESS,
        ERR_AUTO_INPUT,
        ERR_MONITOR_NO_COMPRESS,
        ERR_MONITOR_INPUT,
        ERR_NB_THREAD,
        ERR_ARTICLE_SIZE,
        ERR_NB_RETRY,
        ERR_PAR2_ARGS,
        ERR_SERVER_REGEX,
        ERR_SERVER_PORT,
        ERR_SERVER_CONS,
        ERR_INPUT_READ,
        ERR_HISTORY,
        ERR_VPN
    };

private:
    mutable QTextStream _cout; //!< stream for stdout
    mutable QTextStream _cerr; //!< stream for stderr

    ERROR_CODE _err;
    ushort _debug;
    bool _dispProgressBar;
    bool _dispFilesPosting;

    QString _nzbName; //!< name of nzb that we'll write (without the extension)
    int _nbFiles;     //!< number of files to post in this iteration

    QList<NntpServerParams *> _nntpServers; //!< the servers parameters
    std::optional<ushort> _nextNbRetry;     //!< for the transfers after this one
    void _applyNextNbRetry();
    std::optional<QString> _nextMsgIdSuffix; //!< the same
    void _applyNextMsgIdSuffix();
    bool _writeConfig(bool silent);
    //! Replaced or removed while the connections of a post under way may still
    //! read them (each holds its server's parameters): kept until nothing posts.
    QList<NntpServerParams *> _retiredServers;

    bool _obfuscateArticles; //!< shall we obfuscate each Article (subject + from)
    bool _obfuscateFileName; //!< for single file or folder, rename it with a random name prior to compress it

    bool _genFrom;
    bool _saveFrom;
    std::string _from; //!< email of poster (if empty, random one will be used for each file)

    //! User metadata, with the scope deciding whether it may be published in
    //! the nzb header. Stored raw: the XML escaping happens where the nzb is
    //! written, not here, so a template gets the value the user typed.
    QMap<QString, MetaValue> _meta;
    //! Password announced with -m "password=...", kept apart from _meta because
    //! it is a secret and follows the archive password rules.
    QString _declaredPassword;
    QList<QString>
        _grpList; //!< Newsgroup where we're posting in a list format to write in the nzb file
    int _nbGroups;

    int _nbThreads;       //!< size of the ThreadPool
    std::atomic<int> _socketTimeOut; //!< in ms; read by the connections, whatever their thread
    QString _nzbPath;     //!< default path where to write the nzb files
    QString _nzbPathConf; //!< default path where to write the nzb files

    QTimer _progressbarTimer; //!< timer to refresh the upload information (progressbar bar, avg. speed)
    const int _refreshRate; //!< refresh rate

#ifdef __USE_TMP_RAM__
    static constexpr double sRamRatioMin = 1.10;
    static constexpr double sRamRatioMax = 2.;
    QStorageInfo *_storage;
    QString _ramPath;
    double _ramRatio;
#endif
    QString _tmpPath;
    QString _rarPath;
    QString _rarPathConfig;
    QString _rarTool = QStringLiteral("rar");
    externaltool::PathMode _rarPathMode = externaltool::PathMode::Automatic;
    QString _rarArgs;
    uint _rarSize;
    uint _rarMax;
    bool _useRarMax;
    uint _par2Pct;
    uint _par2PctDefault = 0;
    par2::Tool _par2Tool = par2::Tool::Auto;
    QString _par2Path;
    QString _par2Args;
    //! PAR2_ARGS_CUSTOM: the user's own arguments. When this line is present in
    //! the configuration it replaces PAR2_ARGS for every post, and ngPost never
    //! rewrites it -- commenting it out is how you go back to PAR2_ARGS.
    QString _par2ArgsCustom;
    //! The engine this run uses instead of the configured one: the installed
    //! engine when PAR2_TOOL names a missing one, or the engine --par2_path
    //! points at. Never saved -- PAR2_TOOL and PAR2_ARGS keep the user's
    //! choice, which a reinstall or the next run makes valid again.
    //! Tool::Auto when the configured engine is the one running.
    par2::Tool _par2ToolFallback = par2::Tool::Auto;
    //! --par2_path names the executable of this run, and says so itself: the
    //! configuration's own fallback is then neither used nor announced.
    bool _par2PathOnCommandLine = false;
    qint64  _par2BlockSize; //!< PAR2 slice size for --check's recovery analysis; 0 = unknown
    QString _par2PathConfig;
    externaltool::PathMode _par2PathMode = externaltool::PathMode::Automatic;

    bool _doCompress;
    bool _doPar2;
    bool _genName;
    bool _genPass;

    uint _lengthName; //!< what the command line uses; LENGTH_NAME is _lengthNameDefault
    //! What a new posting tab starts with and what LENGTH_NAME holds on disk,
    //! like _lengthPassDefault: no tab writes it, so no save quietly rewrites it.
    uint _lengthNameDefault = sDefaultLengthName;
    uint _lengthPass; //!< what THIS post uses, refreshed from its tab before each job
    //! What a new tab starts with, what the Compression settings dialog edits
    //! and what LENGTH_PASS holds on disk. Kept apart from _lengthPass, as
    //! _keepRarDefault is from _keepRar, so that the tab in front at save time
    //! does not overwrite the length the dialog has just set.
    uint _lengthPassDefault = sDefaultLengthPass;
    QString _rarName;
    QString _rarPass;
    QString _rarPassFixed;
    AutoPass _autoPass = AutoPass::Unset;
    AutoPacking _autoPacking;

    QString _inputDir;

    // Thread safe, only main thread is using this (NgPost or HMI)
    PostingJob *_activeJob;
    QQueue<PostingJob *> _pendingJobs;
    PostingJob *_packingJob;
    bool _queuePaused = false;
    const bool _queueEngine = qEnvironmentVariable("NGPOST_QUEUE_ENGINE") != QLatin1String("0");
    bool _queueLeftBlocked = false; //!< the command line run said it once
    QList<qint64> _restoredLot;     //!< restored at start-up (lot C7a.3)
    bool _restoreBanner = false;    //!< its banner not answered yet
    bool _restoreIntentDropped = false; //!< a "post now" of that lot not replayed
    bool _restoreAsks = false;          //!< QUEUE_RESTORE asks with a banner
    int _queuePreparedMax = -1;     //!< QUEUE_PREPARED_MAX, -1 not set: 2 (lot C6.8)
    qint64 _queueTmpMarginMb = 1024; //!< QUEUE_TMP_MARGIN, in MB
    QString _queueKeepOnClose = QStringLiteral("ask"); //!< QUEUE_KEEP_ON_CLOSE (lot C7a.4)
    QSet<qint64> _resourcesSaid;     //!< posts whose wait for room was said
    bool _queueClosing = false;     //!< closeQueueKeeping() under way
    QString _queueLockSpace;        //!< the database's real path, kept once the queue runs
    QString _historyDbPath() const;
    bool _queueClosed = false;      //!< kept by a close: nothing new until the end
    bool _queueExitRequested = false; //!< a fatal exit already closed the queue
    bool _stopRequested = false;      //!< requestGracefulExit() ran
    void _checkQueueClosed();
    //! A stop asked for under QUEUE_KEEP_ON_CLOSE = clear (lot C8e).
    void _clearQueueThenExit();
    void _connectQueueExecutor(); //!< runtimes and post actions, for _ensureQueueEngine()
    void _connectQueueEvents();   //!< scheduler and queue, for _ensureQueueEngine()
    //! Some queue entry still has a runtime (transfer, preparation, finalization).
    bool _queueHasRuntimes() const;
    bool _startingFromView = false; //!< within startQueuedWork()
    // The queue engine (NgPostQueue.cpp), built by _ensureQueueEngine().
    queue::OwnerLock *_ownerLock = nullptr;
    ServiceQueueStore *_queueStore = nullptr;
    queue::PostQueue *_postQueue = nullptr;
    PostingJobExecutor *_queueExecutor = nullptr;
    queue::QueueScheduler *_queueScheduler = nullptr;
#ifdef __USE_HMI__
    QHash<qint64, QPointer<PostingWidget>> _queueViews; //!< post id -> its tab
    QHash<qint64, QString> _autoRows; //!< Auto post id -> its line in the Auto Posting tab
#endif
    QHash<qint64, QString> _blockShown; //!< post id -> the block its tab and line show
    bool _cancelingAll = false;
    quint64 _postingCancelGeneration = 0;
    bool _resumeActiveJob();
    bool _confirmPostingAdmission();
    void _startNextPostingJob();

    QString _historyFieldSeparator;
    QString _postHistoryFile;
    QString _postDbFile;
    std::optional<QString> _nextPostDbFile;
    bool _historyStorePasswords;
    bool _historyCrashedArticlesChecked;
    PostHistoryService *_historyService;
    QList<QDir> _autoDirs;

    FoldersMonitorForNewFiles *_folderMonitor;
    QThread *_monitorThread;
    bool _delAuto;
    quint64 _delWithdrawals = 0; //!< times "delete once posted" was taken back

    bool _monitor_nzb_folders;
    QStringList _monitorExtensions;
    bool _monitorIgnoreDir;
    ushort _monitorSecDelayScan;

    bool _keepRar;        //!< what THIS post does, refreshed from its tab before each job
    //! What a new tab starts with, and what KEEP_RAR holds on disk. Kept apart
    //! from _keepRar so that a per post choice never rewrites the default.
    bool _keepRarDefault;
    bool _packAuto;
    QStringList _packAutoKeywords;

    QString _lang;
    QMap<QString, QTranslator *> _translators;

    QNetworkAccessManager _netMgr;
    UpdateChecker        *_updateChecker;
    QUrl *_urlNzbUpload;
    QString _urlNzbUploadStr;

    bool _doShutdownWhenDone;
    bool _transferEndedSinceShutdownArmed = false;
    int _shutdownHolds = 0;
    bool _waitingForTransfer = false;
    bool _shutdownRecheckQueued = false;
    void _resetShutdownCompletion();
    void _releaseShutdownHold();
    void _onPostingJobEnded(const PostingJob *job);
    //! The traces a finished transfer leaves: post history file, Auto tab, tab
    //! closing. Shared by the job queue and the queue engine.
    void _recordFinishedJob(PostingJob *job);

    bool _ensureQueueEngine();
    //! The owner lock (kept once taken) and the session queue, its lots
    //! claimed first into @p claimInto at start-up (lot C6.6b), then loaded.
    bool _openQueue(std::optional<queue::Domain> claimInto = std::nullopt,
                    orphanclaims::Result *claimed = nullptr);
    //! The executor and the scheduler of the queue opened.
    bool _startQueue();
    void _connectQueueVpn();
    //! What the sources of @p entry weigh now, 0 when none is there.
    static qint64 _measureSources(const queue::QueueEntry &entry);
    //! The paths of this machine a queued post never records (lot C6.6c):
    //! its frozen archiver and PAR2 families resolved in the configuration of
    //! now, never another family; TMP_DIR as configured now.
    void _localizeTools(const PersistedQueueOptions &recipe, PostingJobOptions &job) const;
    //! The tools a queue runtime runs: see _localizeTools(), the configured
    //! path taking over where it names the post's frozen family (lot F5).
    void _runtimeTools(const PersistedQueueOptions &recipe, PostingJobOptions &job) const;
    //! Its archiver or PAR2 engine still not found here (review 66b.3).
    bool _toolsMissing(const queue::QueueEntry &entry) const;
    //! Its tab and Auto line told whether the queue keeps it blocked (lot F5).
    void _showBlockState(qint64 postId);
    //! A post waiting for room, said once until it goes on.
    void _sayResourcesBlock(const queue::QueueEntry &entry);

    //! What a start does with the posts an earlier session left queued
    //! (QUEUE_RESTORE, plan_queue.md §7, lot C6.6b).
    enum class QueueRestore {
        Default, //!< not configured: ask with a window, never without
        Ask,     //!< restored, the queue paused (a banner asks, lot C7a)
        Paused,  //!< restored, the queue paused
        Auto,    //!< restored and run
        Never    //!< kept apart (deferred), never run until asked
    };
    QueueRestore _queueRestore = QueueRestore::Default;
    QueueRestore _effectiveQueueRestore(bool gui);
    //! How many posts PREPARE_PACKING and QUEUE_PREPARED_MAX prepare ahead.
    int _preparedAhead() const;
    //! A queue under way takes what the settings say now.
    void _updateQueueRoom();
    QString _queueRestoreLine() const;
    //! The barrier of a start (GUI, or a daemon): claimed, normalized,
    //! recovered and rebuilt before any History snapshot or folder scan.
    void _restorePersistedQueue(bool gui);
    void _claimAtStart(queue::Domain into, orphanclaims::Result *claimed);
    bool _rebuildRestoredQueue();
    //! A restoration not complete is done again before the queue may run.
    bool _completeRestoration();
    //! A command line post or resume: only what nobody holds is normalized.
    void _normalizeLegacyPosts();
    queuerestore::StoreAccess _storeAccess() const;
    queuerestore::Hooks _restoreHooks() const;
    QString _sessionQueueId;                      //!< chosen with the owner lock, kept with it
    bool _queueRestorePaused = false;             //!< paused by a restoration, not by the user
    bool _restoreIncomplete = false;              //!< done again before the queue may run
    std::optional<queue::Domain> _retryClaimInto; //!< a claim to ask again, and where to
    bool _legacyNormalized = false;
    QStringList _monitorFoldersAfterRestore; //!< --monitor, once the restoration is done
    void _stopQueueRuntimes();
    void _releaseQueueOwner();
    PersistedQueueOptions _queueRecipe(const PostingJobOptions &options) const;
    //! Where its password comes from, and its length, as the recipe says now.
    void _settleRecipePassword(PersistedQueueOptions &recipe) const;
    //! Its archiver and PAR2 families, from its options and the configuration.
    void _settleRecipeTools(PersistedQueueOptions &recipe) const;
    void _freezePostInfo(PostingJobOptions &job) const;
    //! @p unread: the history could not say where all of them are.
    QList<nzbsecret::Candidate> _secretFiles(qint64 postId, bool *unread = nullptr) const;
    PostingJob *_createQueueRuntime(const queue::QueueEntry &entry,
                                    const JobExecutionContext &context);
    void _onQueueRuntimeActivated(qint64 postId, PostingJob *job);
    void _onQueueTransferEnded(qint64 postId, PostingJob *job);
    void _onQueueRuntimeKept(qint64 postId, PostingJob *job);
    //! The runtime that finishes the finalization of @p entry from the history,
    //! its transfer's runtime gone (lot C6.5). A password it cannot find
    //! refuses only the publication of an NZB, never the end of a run that
    //! posted nothing.
    PostingJob *_createRepairRuntime(const queue::QueueEntry &entry,
                                     const JobExecutionContext &context,
                                     QString *error);
    //! After a repaired finalization: what is left of it recovered, then the
    //! post is nobody's again (lot C6.3).
    void _recoverRepairedPost(qint64 postId);
    //! The secret of @p postId read from what it proves its own (lot C5.10);
    //! empty, with @p why, when none is found.
    QString _provenSecretOf(qint64 postId, QString *why) const;
    QSet<qint64> _repairedPosts; //!< finalized by a repair runtime, not yet recovered
    //! A post's local work handed over: let go, waiting for its tasks, or
    //! recovered after a repaired finalization.
    void _onQueueLocalWorkQueued(qint64 postId, bool postActionsQueued);
    //! Cancel all: a finalization that failed meanwhile is abandoned too.
    void _abandonFinalizationsForCancel();
    //! A queued entry whose manifest is engaged, with nothing left to send,
    //! goes to its local finalization (lot C6.5), as its restoration would.
    queue::NothingLeft _finalizeIfNothingLeft(const queue::QueueEntry &entry);
    //! @p nzbPath names the NZB @p postId published itself, as it was.
    bool _publishedThere(qint64 postId, const QString &nzbPath) const;
    //! Where a post of the history publishes its NZB, and in which groups.
    QString _historyNzbPath(const PostHistoryStore::PostDetails &details) const;
    QList<QString> _historyGroups(const PostHistoryStore::PostDetails &details) const;
    //! The options resuming what is left of a queued post's transfer manifest;
    //! @p storeFailed tells the history could not be read (lot C6.4).
    bool _queuedResumeOptions(qint64 postId,
                              const PostingJobOptions &original,
                              PostingJobOptions *options,
                              QString *error,
                              bool *storeFailed = nullptr);
    void _onQueueRuntimeEnded(qint64 postId, PostingJob *job);
    //! The local work of a post out of the queue is over: it has no owner.
    void _releaseQueuedPost(qint64 postId, int attempt = 0);
    QSet<qint64> _ownersAwaitingTasks; //!< posts whose post commands still run
    QSet<qint64> _pendingReleases;     //!< posts whose owner release is not written yet
    static constexpr int kMaxReleaseAttempts = 4;
    //! Entries remain in the session queue, whatever their state.
    bool _queueHasWork() const;
    //! Removes, in one command, every entry (or every Auto one) that may be
    //! removed now; false when the queue refused to write it.
    bool _removeQueuedPosts(bool monitoredOnly);
    quint64 _monitorGeneration = 0;        //!< bumped when monitoring stops
    //! Monitored arrival -> its failed admissions: each its own, whatever else
    //! arrives at its path meanwhile (review 74.3).
    QHash<quint64, int> _admissionRetries;
    quint64 _arrivals = 0; //!< monitored files reported so far, each its own number
    static constexpr int kMaxAdmissionRetries = 5;
    int _admissionRetryBaseMs = 1000; //!< doubled at each retry, 30 s at most
    //! A monitored file the queue refused: asked again later, the watcher
    //! having already counted it as seen.
    //! @p seenSize, @p seenModified: the file as it arrived; another one in
    //! its place is never posted for it.
    void _retryMonitoredAdmission(const QFileInfo &fileInfo,
                                  const QString &monitorFolder,
                                  quint64 arrival,
                                  const PathIdentity &arrived,
                                  bool delFiles);
    //! Something will still happen without the user: not only blocked or held.
    bool _queueCanProgress() const;
    //! The arguments parseCommandLine() reads: the process's own.
    QStringList _commandLineArguments() const;
#ifdef NGPOST_TESTING
    //! What is typed when asked to upgrade the history; none: nobody to ask.
    std::optional<QString> _upgradeAnswerForTest;
    QStringList _argumentsForTest; //!< parseCommandLineForTest()'s, while it parses
    bool _queueEngineUnavailableForTest = false;
    bool _failQueueLoadForTest = false;
    std::function<void()> _duringAdmissionQuestionForTest;
    std::function<void()> _beforeQueueCommitForTest; //!< every check of admitPost() made
    int _shutdownStartCount = 0;
    int _exitRequestCount = 0; //!< QCoreApplication::exit() asked by a fatal error
    int _shutdownRecheckCount = 0;
    QString _allowedShutdownCmdForTest;
#endif
    bool _waitingForUnsubmittedPosts = false;
    QProcess *_shutdownProc;
    QString _shutdownCmd;

    bool _removeAccentsOnNzbFileName;
    bool _autoCloseTabs;
    bool _checkForUpdates;
    uint _uiZoom = 100;
    QString _uiTheme = QStringLiteral("auto"); //!< UI_THEME: auto, light or dark
    bool _rarNoRootFolder;
    bool _keepNfoExtension; //!< when obfuscating file names, keep the .nfo extension visible
    bool _copyNfoWithNzb;   //!< copy the .nfo from the original files next to the generated nzb
    bool _autoIncludeNfo;   //!< auto-post: include a sibling .nfo (same base name) in the same post

    bool _tryResumePostWhenConnectionLost;
    ushort _waitDurationBeforeAutoResume;

    QStringList _nzbPostCmd;
    //! Path of the post info template. Empty means the feature is off: no
    //! file, no message, nothing changes for whoever does not want it.
    QString _postInfoTemplate;
    //! True when _postInfoTemplate came from the command line, since a relative
    //! path is then resolved against the current directory instead of the
    //! folder of the configuration file.
    bool _postInfoTemplateFromCli;
    //! Folder of the configuration file actually loaded, which is where a
    //! relative POST_INFO_TEMPLATE is looked up: "next to my conf" is what a
    //! user means, even when the conf was given with -c.
    QString _loadedConfigDir;
    QString _postInfoOutput;
    //! Like the model, a relative output given explicitly on the command line
    //! belongs to the caller's current directory. A value read from ngPost.conf
    //! belongs next to that configuration file.
    bool _postInfoOutputFromCli;
    QStringList _sessionPostInfoTemplates;
    bool _postInfoOnlySuccess;
    //! --no_post_info: this run writes no record sheet, whatever the
    //! configuration says. The counterpart of unticking the box in the GUI.
    bool _noPostInfo;
    int _postCmdTimeoutSec;      //!< per command, 0 = no limit
    bool _postCmdFailIsError;    //!< should a failed post command fail the run?
    bool _postCmdExposePassword; //!< password in the env and the json of a hook
    int _nzbUploadTimeoutSec;    //!< keeps a stalled upload from blocking the exit
    PostCmdRunner *_postCmdRunner;
    bool _waitingForPostCmds;    //!< so the wait is announced only once
    //! Exit code a fatal error asked for, < 0 when none. The post commands of
    //! posts that already succeeded still get to finish first.
    int _pendingExitCode;
    //! Recovery exhaustion must first let the active job close its transports
    //! and persist every ambiguous article as unknown.
    bool _pendingExitWaitsForActiveJob;
    //! True when stdout carries data a caller pipes (an exported record sheet),
    //! so every message goes to stderr instead of corrupting it.
    bool _stdoutIsData;
    QFile *_stdoutRedirect; //!< keeps stderr open while _cout points at it
    bool _preparePacking;

    GROUP_POLICY _groupPolicy;

    NzbCheck *_nzbCheck;
    bool _quiet;

    QNetworkProxy _proxySocks5;
    QString _proxyUrl;

    VpnManager *_vpnManager; //!< app-scoped VPN (OpenVPN / WireGuard), bound to NNTP sockets only
    bool _lastPostingStartCanceled;

    //! Top-level configuration keys as ngPost believes them: what it read at
    //! startup, then what each save wrote. A value that differs from this on
    //! disk was edited behind ngPost's back, and _mergeExternalConfigEdits()
    //! folds it back in. Means nothing until _configRead.
    QMap<QString, QString> _configBelief;
    //! What ngPost itself held at that time, keys the file does not have
    //! included: one that changed since was changed here, not in the file.
    QMap<QString, QString> _configOwn;
    //! Whether the file saveConfig() writes was read or written, were it empty:
    //! never with a -c configuration, where nothing is ever written back.
    bool _configRead = false;
    bool _firstStart = false;
    //! Top-level keys whose edited value ngPost keeps in the file without using
    //! it before the next start, with the value already announced for each: the
    //! saves that follow patch the line again, but say it only once.
    QMap<QString, QString> _configKeptForRestart;
    //! The [server] and [vpn_profile] blocks of the file as ngPost last read or
    //! wrote them (sectionsText()). Never merged: a difference here is an edit,
    //! kept as it is unless ngPost's own changed too, and then asked about.
    QString _configSections;
    QString _ownSections;         //!< what ngPost held itself at that time
    bool _sectionsKept = false;   //!< those of the file are not ngPost's: kept for a restart
    bool _askingSections = false; //!< a save waits for the answer of _askWhichSections()

    //! The blocks of the file, a legacy single server included, and the VPN
    //! profile it names as the active one.
    struct FileSections
    {
        QString blocks;
        QString activeProfile;
    };
    //! Those of the file when they are not what ngPost last read or wrote.
    std::optional<FileSections> _editedSections(const QString &conf) const;
    //! Those to write back as they are, none for ngPost's own.
    std::optional<FileSections> _sectionsToKeep(const QString &conf);
    void _dropDeletedProfiles(FileSections &kept);
    //! What @p line gives to @p key, empty for any other line.
    static QString settingOf(const QString &line, Opt key);
    //! VPN_ACTIVE_PROFILE names a profile of @p written, or none.
    void _settleActiveProfile(const FileSections &written,
                              QString &text,
                              QMap<QString, QString> &belief) const;
    //! Changed on both sides: true for the file's. Asked in the GUI; nothing
    //! written by hand is lost where nobody can answer.
    bool _askWhichSections(const QString &conf);
    QString _ownSectionBlocks();

    //! Fold the edits made in the file since ngPost read it into \a text, and
    //! into memory for the keys that can be applied while it runs. Returns what
    //! ngPost will believe once \a text is written. Sections are left alone.
    QMap<QString, QString> _mergeExternalConfigEdits(QString &text, QMap<QString, QString> *own);
    //! Apply one top-level key to the running state, false when this key needs a
    //! restart (paths and engines are resolved once, at startup).
    bool _adoptConfigValue(QString const &key, QString const &value);
    //! Settle _par2ToolFallback and _par2Path once PAR2_TOOL, its path mode and
    //! _par2Path are known: when the chosen engine is not installed, this run
    //! uses the one that is. \a announce says it in the log.
    void _applyPar2Fallback(bool announce);

    QFile *_logFile;
    QTextStream *_logStream;
    mutable LogTimestamp _logTimestamp{ LogTimestamp::CarriageReturn::RewritesLine };
    mutable bool _logFragmentOpen = false;
    mutable bool _logEntryComplete = true;
    QMap<QString, int> _connectionRetries;

    static constexpr const char *sDefaultShutdownCmdLinux = "sudo -n /sbin/poweroff";
    static constexpr const char *sDefaultShutdownCmdWindows = "shutdown /s /f /t 0";
    static constexpr const char *sDefaultShutdownCmdMacOS = "sudo -n shutdown -h now";

    static std::atomic<qint64> sArticleSize; //!< read by the connections' threads
    static const QString sSpace;

    static const char *sAppName;
    static const QString sVersion;

    static const QList<QCommandLineOption> sCmdOptions;
    static const QStringList sDefaultGroups;

    static const int sDefaultResumeWaitInSec = 30;
    static const int sDefaultNumberOfConnections = 15;
    static const int sDefaultSocketTimeOut = 30000;
    static const int sMinSocketTimeOut = 5000;
    static const int sDefaultArticleSize = 716800;
    static constexpr const char *sDefaultSpace = "  ";
    static constexpr const char *sDefaultMsgIdSignature = "ngPost";
    //! ".info.txt" and not ".txt": with nzbPath pointing at the source folder,
    //! __nzbName__.txt could silently overwrite a source file.
    static constexpr const char *sDefaultPostInfoOutput = "__nzbDir__/__nzbName__.info.txt";
    //! An upload has no reason to take longer, and it is the only thing that
    //! keeps ngPost from quitting or powering off.
    static const int sDefaultNzbUploadTimeoutSec = 300;
#if defined(Q_OS_WIN) || defined(WIN32) || defined(__MINGW64__)
    static constexpr const char *sDefaultNzbPath = ""; //!< local folder
    static constexpr const char *sDefaultConfig = "ngPost.conf";
#else
    static constexpr const char *sDefaultNzbPath = "/tmp";
    static constexpr const char *sDefaultConfig = ".ngPost";
#endif
    static constexpr const char *sDefaultLogFile = "ngPost.log";

    static const int sprogressbarBarWidth = 50;
    static const int sDefaultRefreshRate = 500; //!< how often shall we refresh the progressbar bar?

    static const QString sDonationURL;
    static const QString sDonationBtcURL;
    static const QString sNgPostASCII;

    static const QString sMainThreadName;

    static const uint sDefaultLengthName = 17;
    static const uint sDefaultLengthPass = 13;
    static const uint sDefaultRarMax = 99;
#if defined(__APPLE__) || defined(__MACH__)
    static constexpr const char *sDefaultRarExtraOptions = "-ep1 -m0 -x.DS_Store";
#else
    static constexpr const char *sDefaultRarExtraOptions = "-ep1 -m0";
#endif
    static constexpr const char *sDefault7zOptions = "-mx0 -mhe=on";

    static const char *sFolderMonitoringName;
    static const char *sQuickJobName;

    static const int sNbPreparedArticlePerConnection = NB_ARTICLES_TO_PREPARE_PER_CONNECTION;

    static const char sDefaultFieldSeparator = ';';
    static constexpr const char *sTranslationPath = ":/lang";

    static constexpr const char *sNntpServerStrRegExp
        = "^(([^:]+):([^@]+)@@@)?([\\w\\.\\-_]+):(\\d+):(\\d+):(no)?ssl$";

    static constexpr const char *sProxyStrRegExp = "^(([^:]+):([^@]+)@)?([\\w\\.\\-_]+):(\\d+)$";

    static std::string
        sArticleIdSignature; //!< signature for Article message id (must be as a email address)
    static const std::string sRandomAlphabet;

#ifdef __COMPUTE_IMMEDIATE_SPEED__
    static const int sImmediateSpeedDurationMs = 3000;
#endif

public:
    explicit NgPost(int &argc, char *argv[]);
    ~NgPost() override;

    //! What closing the window does with a queue (QUEUE_KEEP_ON_CLOSE, lot
    //! C7a.4): "ask", "keep" it for the next start, or "clear" it.
    QString queueKeepOnClose() const { return _queueKeepOnClose; }
    //! Where the next post without a folder of its own is prepared, TMP_RAM
    //! first, and what is free there, -1 when that cannot be told.
    QString temporaryRoot() const;
    qint64 temporaryFreeBytes() const;
    //! The queue waits for the history: nothing it was asked can be written.
    bool queueTechnicallyPaused() const;
    //! A global cancel still under way: posts stopping, none refused yet.
    bool isCancelingAll() const { return _cancelingAll; }
    //! What an earlier session left is not all restored yet: Resume tries
    //! again, even with nothing queued (review 66a.4).
    bool restorationIncomplete() const { return _queueEngine && _restoreIncomplete; }

    // pure virtual from CmdOrGuiApp
    bool parseCommandLine(int argc, char *argv[]) override;
    inline const char *appName() override;

    void checkForNewVersion() override;
    bool checkSupportSSL();
    void reportNzbCheckSslUnavailable();
    //! A command line run ended before its first post: never a success.
    void reportNothingSentWithoutSsl();
#ifdef __USE_HMI__
    int startHMI() override;
#endif
    //! Why the history was not upgraded, for the user.
    static QString historyUpgradeFailure(const historyupgrade::Report &report);

    inline int errCode() const;

    QString parseDefaultConfig();
    //! The configuration was made by this start: ngPost was never used here.
    bool isFirstStart() const { return _firstStart; }

#if defined(NGPOST_TESTING) && defined(__USE_HMI__)
    inline MainWindow *mainWindowForTest() const;
#endif
#ifdef NGPOST_TESTING
    bool allowShutdownCommandForTest(const QString &expected)
    {
        if (expected.isEmpty() || _shutdownCmd != expected)
            return false;
        _allowedShutdownCmdForTest = expected;
        return true;
    }
    int shutdownStartCountForTest() const { return _shutdownStartCount; }
    //! parseCommandLine() on these arguments rather than the test binary's own.
    bool parseCommandLineForTest(const QStringList &args)
    {
        _argumentsForTest = args;
        QByteArray name = args.value(0).toLocal8Bit();
        char *argv[] = { name.data(), nullptr };
        const bool parsed = parseCommandLine(1, argv);
        _argumentsForTest.clear();
        return parsed;
    }
    void setUpgradeAnswerForTest(std::optional<QString> answer)
    {
        _upgradeAnswerForTest = std::move(answer);
    }
#ifdef __USE_HMI__
    bool askHistoryUpgradeForTest() { return _askHistoryUpgrade(); }
#endif
    bool isMonitoringForTest() const { return _folderMonitor != nullptr; }
    bool ensureHistoryStoreForTest() { return _ensureHistoryStore(); }
    void restorePersistedQueueForTest(bool gui) { _restorePersistedQueue(gui); }
    bool queueRestorePausedForTest() const { return _queueRestorePaused; }
    void postMonitoredForTest(const QFileInfo &file) { _post(file, QString()); }
    void setAutoDeleteForTest(bool delFiles) { _delAuto = delFiles; }
    //! As the watcher reports @p file, @p identity being what it saw then.
    void reportArrivalForTest(const QFileInfo &file, const PathIdentity &identity)
    {
        onNewFileArrived(file, identity);
    }
    void setAdmissionRetryBaseMsForTest(int ms) { _admissionRetryBaseMs = ms; }
    void setLeftRunWaitMsForTest(int ms) { _leftRunWaitMs = ms; }
    QList<qint64> interruptedLeftPostsForTest() const
    {
        return _leftRun ? _leftRun->interrupted : QList<qint64>();
    }
    int pendingAdmissionRetriesForTest() const { return int(_admissionRetries.size()); }
    bool cancelingAllForTest() const { return _cancelingAll; }
    bool hasPendingReleasesForTest() const { return !_pendingReleases.isEmpty(); }
    //! What a fatal error does: a VPN that cannot come up, for instance.
    void requestExitForTest(bool waitForActiveJob)
    {
        _requestExit(ERROR_CODE::ERR_VPN, waitForActiveJob);
    }
    bool exitPendingForTest() const { return _pendingExitCode >= 0; }
    int exitRequestCountForTest() const { return _exitRequestCount; }
    //! The queue engine cannot be built, as with an unusable database.
    void setQueueEngineUnavailableForTest(bool unavailable)
    {
        _queueEngineUnavailableForTest = unavailable;
    }
    //! The next read of the queue fails, after what it claimed was written.
    void failNextQueueLoadForTest() { _failQueueLoadForTest = true; }
    //! Run while an admission asks its questions, as their event loop would.
    void setDuringAdmissionQuestionForTest(std::function<void()> work)
    {
        _duringAdmissionQuestionForTest = std::move(work);
    }
    void setBeforeQueueCommitForTest(std::function<void()> work)
    {
        _beforeQueueCommitForTest = std::move(work);
    }
    void runtimeToolsForTest(const PersistedQueueOptions &recipe, PostingJobOptions &job) const
    {
        _runtimeTools(recipe, job);
    }
    queue::QueueScheduler *queueSchedulerForTest() const { return _queueScheduler; }
    bool resourcesSaidForTest(qint64 postId) const { return _resourcesSaid.contains(postId); }
    const QList<NntpServerParams *> &nntpServersForTest() const { return _nntpServers; }
    //! The runtime that would repair @p entry's finalization (lot C6.5).
    PostingJob *createRepairRuntimeForTest(const queue::QueueEntry &entry,
                                           const JobExecutionContext &context,
                                           QString *error)
    {
        return _createRepairRuntime(entry, context, error);
    }
    //! The runtime the queue engine would create for @p entry (a resume too).
    PostingJob *createQueueRuntimeForTest(const queue::QueueEntry &entry,
                                          const JobExecutionContext &context)
    {
        return _createQueueRuntime(entry, context);
    }
    //! What a monitored \a file would be posted with, without posting it.
    PostingJobOptions monitoredPostOptionsForTest(const QFileInfo &file);
    int shutdownRecheckCountForTest() const { return _shutdownRecheckCount; }
    bool shutdownInProgressForTest() const { return _shutdownProc != nullptr; }
    //! Read back what the configuration parsing produced, so a test can check
    //! that saveConfig() writes something that parses back to the same thing.
    QString postInfoOutputForTest() const { return _postInfoOutput; }

    bool postInfoOnlyOnSuccessForTest() const { return _postInfoOnlySuccess; }
    bool obfuscateArticlesForTest() const { return _obfuscateArticles; }
    bool obfuscateFileNameForTest() const { return _obfuscateFileName; }
    qint64 par2BlockSizeForTest() const { return _par2BlockSize; }
    //! The executable this run hands the par2 step, fallback included.
    QString par2PathForTest() const { return _par2Path; }
    int postCmdTimeoutSecForTest() const { return _postCmdTimeoutSec; }
    bool postCmdFailIsErrorForTest() const { return _postCmdFailIsError; }
    bool postCmdExposePasswordForTest() const { return _postCmdExposePassword; }
    int nzbUploadTimeoutSecForTest() const { return _nzbUploadTimeoutSec; }
#endif

    bool startPostingJob(PostingJob *job);

    void updateGroups(const QString &groups);

    inline int nbThreads() const;
    inline int getSocketTimeout() const;
    inline QString nzbPath() const;
    void setNzbName(const QFileInfo &fileInfo);
    QString nzbPath(const QString &monitorFolder);

    inline bool removeNntpServer(NntpServerParams *server);
    //! Takes @p servers out of use: freed at once when nothing posts, kept until
    //! then otherwise, the connections of a post reading them (Save Config,
    //! Post or a server removed during a transfer used to free them under them).
    void retireNntpServers(const QList<NntpServerParams *> &servers);
#ifdef NGPOST_TESTING
    int retiredServersForTest() const { return int(_retiredServers.size()); }
    int nntpServerCountForTest() const { return int(_nntpServers.size()); }
    QString nntpServerHostForTest(int index) const;
    bool nntpServerChecksNzbForTest(int index) const;
#endif

    inline QString randomFrom(ushort length = 13) const;
    QString randomPass(uint length = 13) const;
    //! What AUTO_PASS gives while it is not set: the default password when
    //! there is one, else a draw when GEN_PASS asks for it.
    AutoPass implicitAutoPass() const;
    //! Set in the GUI; empty for none.
    void setDefaultArchivePassword(const QString &pass);
    //! HISTORY_STORE_PASSWORDS, for the posts recorded from now on.
    void setHistoryStorePasswords(bool stored);
    //! The password of a new Auto Posting archive, AUTO_PASS applied in the GUI.
    QString autoArchivePassword() const;
    //! AUTO_PASS as a post applies it: a default password that no longer
    //! exists gives a random one, never a password nobody chose.
    AutoPass autoPassChoice() const;
    //! The defaults of a new posting tab, PACK and its switch in the main
    //! window, as the Compression settings dialog sets them.
    void setPackingDefaults(bool enabled, const QStringList &keywords);
    //! What PACK is on a new installation: every option it can hold.
    static QStringList defaultPackKeywords();
    QString randomName(uint length = 13) const { return RandomToken::publicName(length); }

    inline QList<QString> languages() const;

    inline bool isPosting() const;
    inline bool hasPostingJobs() const;
    void closeAllPostingJobs();
    //! Finalize only the active job after a terminal VPN failure. Transport
    //! shutdown preserves ambiguous articles as unknown, leaving the history
    //! row available to Resume; queued GUI jobs remain queued.
    void stopActivePostingForResume();

    bool resumePostGui(qint64 postId, PostingWidget *widget = nullptr, QString *error = nullptr);
    bool regenerateNzbGui(qint64 postId, const QString &outPath, bool includePassword = false);
    //! Renders the post info file of an existing post from the GUI. Sets
    //! \a incomplete when the post predates the facts a record sheet needs.
    bool exportPostInfoGui(qint64 postId,
                           const QString &templatePath,
                           const QString &outPath,
                           bool includePassword,
                           QString *error,
                           bool *incomplete,
                           QStringList *warnings = nullptr);

    bool hasMonitoringPostingJobs() const;
    void closeAllMonitoringJobs();

    inline bool debugMode() const;
    inline bool debugFull() const;
    inline void setDebug(ushort level);
    bool stdoutIsData() const { return _stdoutIsData; }

    inline bool dispPostingFile() const;

    //! \a silent leaves out the line announcing the update, for a window layout
    //! value such as the zoom; errors are reported either way.
    void saveConfig(bool silent = false);
    //! The servers, as the settings show and replace them. A post under way
    //! keeps reading the ones it connected with.
    QList<NntpServerParams> nntpServers() const;
    void setNntpServers(const QList<NntpServerParams> &servers);
    //! How often an article is tried, as configured: read all along a transfer,
    //! a change waits for the one under way to be over.
    ushort nbRetry() const;
    void setNbRetry(ushort nbRetry);
    //! The end of the message ids, by the same rule.
    QString msgIdSuffix() const;
    void setMsgIdSuffix(const QString &suffix);

    //! The log of the window, in a file too (LOG_IN_FILE). False if that file
    //! could not be opened.
    bool logInFile(bool on);
    bool logsInFile() const { return _logStream != nullptr; }
    static QString logFilePath();

    //! "user:password@host:port" or "host:port", nothing for no proxy; false,
    //! and nothing changed, if it is neither.
    bool setProxy(const QString &proxy);
    static QRegularExpressionMatch proxyMatch(const QString &proxy);

    //! Where the NZB files are sent, an empty one for nowhere.
    void setNzbUpload(const QUrl &url);
    static const QStringList &nzbUploadSchemes();

    //! The CSV file of the posts, nothing for none.
    void setPostHistoryFile(const QString &path);
    //! Why \p path cannot be that file, nothing if it can.
    static QString postHistoryProblem(const QString &path);

    //! POST_DB: read once, a change waits for the next start.
    QString postDbAtNextStart() const { return _nextPostDbFile.value_or(_postDbFile); }
    void setPostDbAtNextStart(const QString &path) { _nextPostDbFile = path; }

#ifdef __USE_TMP_RAM__
    //! A folder in memory for the archives (TMP_RAM), nothing for none: it was
    //! checked by the caller.
    void setRamFolder(const QString &path);
#endif

    UpdateChecker *updateChecker() const { return _updateChecker; }

    //! No post under way or waiting deletes its files any more.
    void keepFilesOfCurrentPosts();
    //! Called once the window is ready: what differs later was changed there.
    void rememberOwnConfig();
    static bool isProxyWithoutKey(const QString &line);
    //! One written on several lines, each of them counting: its value is all of
    //! them, one per line, in their order.
    static bool isRepeatedSetting(const QString &key);
    void addMonitoringFolder(const QString &dirPath);

    void changeLanguage(const QString &lang);

    //! Hands the post's commands and upload to the runner; true if it took them.
    bool doNzbPostCMD(PostingJob *job);
    //! Post commands or an NZB upload are configured (what a repaired
    //! finalization never runs again, lot C6.5).
    bool hasPostActionsConfigured() const { return !_nzbPostCmd.isEmpty() || _urlNzbUpload; }

    //! The only place allowed to quit or to power the machine off. Waits for
    //! the posts, the post commands and the nzb uploads.
    void maybeFinishApplication();
    void setShutdownWhenDone(bool enabled);
    //! Re-evaluate an armed shutdown once, after the current UI change settles.
    void requestShutdownRecheck();
    //! Keep shutdown deferred through a dialog and the resulting queue changes.
    auto holdShutdown()
    {
        ++_shutdownHolds;
        return qScopeGuard([this] { _releaseShutdownHold(); });
    }

    //! True when something will actually read the description of a post: a
    //! post info file, a post command, or an upload. Consolidating it costs a
    //! database read, which nobody should pay for when unused.
    bool needsPostInfoData(const PostingJobOptions &options) const
    {
        // Frozen at its admission, a post's own choice is the only one.
        const bool wantsSheet = options.writePostInfoFile
            && !(options.postInfoTemplate.isEmpty()
                 && (options.postInfoFrozen || _postInfoTemplate.isEmpty()));
        return wantsSheet || !_nzbPostCmd.isEmpty() || _urlNzbUpload != nullptr;
    }

    //! Splits a "key=value" metadata pair on the FIRST '=' only, so a value can
    //! itself hold '=' signs (URLs usually do). Returns false when there is no
    //! separator or no name.
    static bool splitMetaPair(const QString &keyValue, QString *key, QString *value);

    //! Absolute path of the post info template, empty when the feature is off.
    //! A relative path is understood from the configuration folder, or from the
    //! current directory when it was given on the command line.
    QString postInfoTemplatePath() const;

    //! Sets the model the configuration offers. An absolute path from the GUI
    //! needs no resolving, so it is stored as given.
    void setPostInfoTemplate(const QString &path)
    {
        _postInfoTemplate        = path;
        _postInfoTemplateFromCli = false;
    }

    //! Where the configuration says a sheet goes. Shown in the GUI as the
    //! default a post follows unless it picks its own.
    QString postInfoOutputPattern() const { return _postInfoOutput; }
    void    setPostInfoOutput(const QString &pattern)
    {
        _postInfoOutput        = pattern;
        _postInfoOutputFromCli = false;
    }

    //! Models opened during this run, offered again to the next posts. Kept in
    //! memory only: a model picked once is convenient to find again, not a
    //! setting worth writing down.
    const QStringList &sessionPostInfoTemplates() const { return _sessionPostInfoTemplates; }
    void setSessionPostInfoTemplates(const QStringList &paths)
    {
        _sessionPostInfoTemplates = paths;
    }

    //! Folder a relative POST_INFO_OUTPUT is understood from, which is what
    //! the configuration file says: its own folder.
    QString postInfoOutputBaseDir() const
    {
        if (_postInfoOutputFromCli)
            return QDir::currentPath();
        return _loadedConfigDir.isEmpty() ? PathHelper::configDir() : _loadedConfigDir;
    }

    inline std::string from() const;

    inline bool removeRarRootFolder() const;

    bool isPaused() const;
    void pause();
    void cancelAllPostingJobs();
    void resume();

    inline bool tryResumePostWhenConnectionLost() const;
    inline ushort waitDurationBeforeAutoResume() const;

    inline QString groups() const;
    inline QStringList getPostingGroups() const;
    inline bool groupPolicyPerFile() const;

#ifdef __USE_TMP_RAM__
    inline bool useTmpRam() const;
    //! Queue engine (lot C5.8): where a preparation of @p entry writes, TMP_RAM
    //! when it fits, TMP_DIR otherwise; canonical. Its set records it. Fits:
    //! @p estimate bytes, TMP_RAM_RATIO applied, and the margin (lot C6.8).
    QString preparationRoot(const queue::QueueEntry &entry, qint64 estimate) const;
    //! Same, its sources measured now.
    QString preparationRoot(const queue::QueueEntry &entry) const;
    inline double ramRatio() const;
    qint64 ramAvailable() const;
    static qint64 recursiveSize(const QFileInfo &fi);
#endif

    inline bool nzbCheck() const;
    int nbMissingArticles() const;
    int nzbCheckExitCode() const;

    //! Tell the folder monitor (if any) that a path about to appear is ngPost's
    //! own doing, so it is not mistaken for a new file to post.
    void ignoreMonitorPath(const QString &absolutePath);
    void stopIgnoringMonitorPath(const QString &absolutePath);

    //! The engine this run really uses: the configured one, or the fallback
    //! picked when it is not installed.
    inline par2::Tool par2ToolInUse() const;
    //! The arguments the configuration holds: PAR2_ARGS_CUSTOM when the user
    //! wrote one, otherwise the PAR2_ARGS line the PAR2 Settings dialog
    //! maintains. This is what that dialog edits and what a save writes.
    inline QString par2ArgsConfigured() const;
    //! The arguments this run really passes to the engine: none when
    //! --par2_path selected another engine, whose switches these are not.
    inline QString par2ArgsInUse() const;
    inline bool useParPar() const;
    inline bool useMultiPar() const;
    uint par2DefaultPercentage() const { return _par2PctDefault; }
    uint uiZoom() const { return _uiZoom; }
    void setUiZoom(uint zoom) { _uiZoom = zoom; }
    //! "auto", "light" or "dark" (hmi/UiTheme): the window's display mode.
    QString uiTheme() const { return _uiTheme; }
    void setUiTheme(const QString &theme) { _uiTheme = theme; }
    inline bool lastPostingStartCanceled() const;

    inline void enableAutoPacking(bool enable = true);

    VpnManager *vpnManager() const { return _vpnManager; }
    PostHistoryService *historyService() const { return _historyService; }
    //! The queue engine, on unless NGPOST_QUEUE_ENGINE=0 (read once per instance).
    //! Off, posts follow the historical job queue.
    bool queueEngineEnabled() const { return _queueEngine; }
    //! What the VPN does to a "post now": read before its switch (lot C6.10)
    //! and said by its question (review 158 Q3). Changes nothing.
    struct PostNowVpn
    {
        enum class Effect {
            None,         //!< no VPN needed, and none can be without a setting changed
            StartsTunnel, //!< started once the post being sent is set aside
            Waits,        //!< neither off nor ready: coming up, recovering or stopping
            Blocked,      //!< unavailable: the switch is refused
            Ready,        //!< needed, and the tunnel is up and healthy
            NotRequired   //!< not needed now, but switched on for every post (177.1)
        };
        Effect effect = Effect::None;
        QString why; //!< when Blocked
    };
    PostNowVpn postNowVpn() const;

    //! Answer of a queue admission: refused, or the post id it now has.
    struct QueueAdmission
    {
        //! What an admission came to (lot C5.11), for the watcher above all.
        enum class Outcome {
            Accepted,
            AlreadyRepresented, //!< a live post already stands for it: nothing new
            RetryableFailure,   //!< the history could not take it now
            Refused             //!< it never will, as it is
        };
        Outcome outcome = Outcome::Refused;
        bool accepted = false; //!< outcome == Accepted
        qint64 postId = 0;
        QString error;
    };
    //! A new post enters the queue (queue engine only); @p view follows it.
    //! @p autoArrival: the Auto Posting line of a monitored file (72.1).
    //! The recipe of queued post @p postId once the fields a Quick Post tab
    //! edits are taken from @p fromTab, everything else as it was admitted
    //! (lot C7a.7a); @p redoesItsSet: its prepared set would be made again.
    std::optional<PersistedQueueOptions> queueEditRecipe(qint64 postId,
                                                         const PostingJobOptions &fromTab,
                                                         bool *redoesItsSet,
                                                         QString *error) const;
    //! @p arrived: what its files named when they arrived (reported by the
    //! watcher, dropped on the queue), the one every check compares to (review
    //! 76.1, lot C7a.7b); a file not in it is read now.
    QueueAdmission admitPost(const PostingJobOptions &options,
                             queue::Origin origin,
                             int tabNumber = 0,
                             PostingWidget *view = nullptr,
                             quint64 autoArrival = 0,
                             const QHash<QString, PathIdentity> *arrived = nullptr);
    //! A post of the history enters the queue again to be resumed.
    //! A post of the history everything was posted for, never finalized: queued
    //! for its finalization alone, nothing sent (lot C6.5).
    QueueAdmission admitFinalizationOnly(qint64 postId,
                                         const PostHistoryStore::PostDetails &details,
                                         const QString &nzbPath,
                                         const QList<QString> &groups,
                                         PostingWidget *view = nullptr);
    //! @p recorded: the sources its history recorded, for a resume with
    //! nothing left to read again (lot C6.5).
    QueueAdmission admitResume(qint64 postId,
                               const PostingJobOptions &options,
                               queue::Origin origin,
                               PostingWidget *view = nullptr,
                               const QList<PersistedSource> &recorded = {},
                               bool finalizationOnly = false);
    queue::PostQueue *postQueue() const { return _postQueue; }
    //! The posts an earlier session left, restored into this one and still
    //! there (lot C7a.3).
    QList<qint64> restoredLot() const;
    //! The restoration banner: a lot restored paused, as QUEUE_RESTORE = ask
    //! does with a window, not answered yet.
    bool restoreBannerWanted() const;
    //! Paused by a restoration, not by the user: only the user takes it up,
    //! banner shown or not (QUEUE_RESTORE = paused has none; lot C7a.7c).
    bool queuePausedByRestoration() const { return _queueRestorePaused; }
    //! A "post now" an earlier session asked was dropped as its lot came
    //! back: the banner says so (review 66c.7).
    bool restoreIntentDropped() const { return _restoreIntentDropped; }
    void dismissRestoreBanner();
    //! The restored lot set aside ("not restored", kept, never run), then the
    //! queue goes on; false and @p why when it could not be written.
    bool deferRestoredLot(QString *why = nullptr);
    //! The restored lot taken out of the queue (its sources never touched; its
    //! prepared archives as keepRar says, or discarded), then the queue goes on.
    bool clearRestoredLot(bool discardArchives, QString *why = nullptr);
    //! The executor of the running queue, null until it starts.
    queue::QueueExecutor *queueExecutor() const;
    //! The tab that follows a queued post, in the bar or out of it (lot C7a.6).
    PostingWidget *queueViewOf(qint64 postId) const;
    //! @p view follows @p postId from now on: its next run, and the one under
    //! way if any (a tab opened from the queue while the post runs).
    void followQueuedPost(qint64 postId, PostingWidget *view);
    //! Queue engine: closes the session keeping its queue (plan_queue.md §6.2):
    //! no admission, no new start, running transfers and preparations kept for
    //! a restart, engaged finalizations finished. queueClosed() tells the end.
    //! With @p letTransferFinish the transfer under way ends on its own.
    void closeQueueKeeping(bool letTransferFinish = false);
    //! The first SIGINT / SIGTERM (main.cpp), never a dialog: the historical
    //! engine quits at once as it always did; with a queue, it is kept first
    //! (closeQueueKeeping()), then the post actions end, as for a fatal exit.
    void requestGracefulExit();
    //! A stop signal, a session end or a fatal error is ending the run.
    bool isExiting() const { return _pendingExitCode >= 0 || _stopRequested; }
    bool isClosingQueue() const { return _queueClosing; }
    //! The session queue holds some entry: a close has something to keep.
    bool queueHasEntries() const;
    //! Lets the scheduler start at once what may start, once the view that
    //! submitted a post has taken its state (a tab's click reads as before).
    void startQueuedWork();

private:
    QueueAdmission _queueAdmitted(const queue::QueueCommandResult &result, PostingWidget *view);
    bool _queueAdmissionConfirmed(QueueAdmission *admission);


signals:
    //! The configuration file was written, or could not be.
    void configSaved(bool written);
    //! closeQueueKeeping() is over: @p ok when everything was kept durably.
    void queueClosed(bool ok);
    //! The queue engine runs: its queue and executor can be shown (lot C7a).
    void queueStarted();
    void postingStateChanged();
    void par2DefaultsChanged();
    //! "Delete once posted" was taken back: no post deletes its sources any more.
    void sourcesKept();
    void log(QString msg, bool newline); //!< in case we signal from another thread
    void error(QString msg);             //!< in case we signal from another thread

public slots:
    void onPostingJobStarted();
    void onPackingDone();
    void onPostingJobFinished();

    void onShutdownProcReadyReadStandardOutput();
    void onShutdownProcReadyReadStandardError();
    void onShutdownProcFinished(int exitCode, QProcess::ExitStatus exitStatus);
    //    void onShutdownProcStarted();
    //    void onShutdownProcStateChanged(QProcess::ProcessState newState);
    void onShutdownProcError(QProcess::ProcessError error);

#if QT_VERSION < QT_VERSION_CHECK(5, 15, 0)
    void onNetworkAccessibleChanged(QNetworkAccessManager::NetworkAccessibility accessible);
#endif

private slots:
    void onLog(const QString &msg, bool newline);
    void onConnectionRetry(const QString &server, const QString &detail);
    void flushConnectionRetries();
    void onError(const QString &msg);
    void onErrorConnecting(const QString &err);
    void onRefreshprogressbarBar();

    //! A monitored file, as its path is now.
    void onNewFileToProcess(const QFileInfo &fileInfo);
    //! A monitored file, as the watcher saw it when it reported it.
    void onNewFileArrived(const QFileInfo &fileInfo, const PathIdentity &identity);

private:
    void _loadTanslators();

    //! @p arrival: its line in the Auto Posting tab, 0 when it has none.
    //! Posts a monitored file; @p arrived is what its path named when it was
    //! reported (now when not given). Another attempt gives @p delFiles, what
    //! was asked when it arrived.
    void _post(const QFileInfo &fileInfo,
               const QString &monitorFolder = "",
               quint64 arrival = 0,
               const std::optional<PathIdentity> &arrived = std::nullopt,
               std::optional<bool> delFiles = std::nullopt);
    //! The packing of a monitored post: the Auto Posting tab's in the GUI, the
    //! command line's otherwise.
    void _setMonitorDelay(ushort seconds);
    void _packMonitoredPost(PostingJobOptions &options);
    void _finishPosting();
    void _discardUnstartedJob(PostingJob *job);
    void _retainVpnForJob(PostingJob *job);
    void _releaseVpnForJob(PostingJob *job);

    //! Parses one key=value metadata. Returns false (and reports) on a malformed
    //! pair or on a key claimed by both --meta and --post_meta.
    bool _addMeta(const QString &keyValue, MetaScope scope);

    //! Validate and apply the two settings that need checking, shared by the
    //! configuration file and the command line so the rules cannot diverge.
    //! They append to \a error rather than reporting, since the config parser
    //! accumulates its errors.
    void _setNzbUploadUrl(const QString &url, QString &error);
    void _setPostHistoryFile(const QString &path, QString &error);
    void _ensurePostHistoryHeader();
    QStringList _exportProtectedPaths(const PostHistoryStore::PostInfoRecord &record,
                                      const QString &templatePath) const;

    //! Snapshot of the current global settings, frozen into a new job so that a
    //! queued post is sent with the settings it was queued with. Callers still
    //! have to fill nzbFilePath, files and inputPaths.
    PostingJobOptions _baseJobOptions() const;

    void _startShutdown();
    void _requestExit(ERROR_CODE code, bool waitForActiveJob = false);

    //! True when the command line asks for a history command rather than a
    //! post: it both dispatches and tells that no input file is needed.
    bool _isHistoryCommand(QCommandLineParser &parser) const;
    //! Renders the post info file of an existing post. Writes to outPath, or
    //! to stdout when it is empty.
    bool _exportPostInfo(qint64 postId,
                         const QString &templatePath,
                         const QString &outPath,
                         bool includePassword);

    //!< auto-post nfo bundling (cf AUTO_INCLUDE_NFO):
    //!< return the sibling <completeBaseName>.nfo of a non-nfo file, or an invalid QFileInfo
    QFileInfo _autoSiblingNfo(const QFileInfo &fileInfo) const;
    //!< true when fileInfo is a .nfo that has a non-nfo sibling sharing its base name
    //!< (such a .nfo must not be posted on its own: it is bundled with its sibling)
    bool _autoIsBundledNfo(const QFileInfo &fileInfo) const;
    //! The history, its files and backups: never picked up from a folder.
    bool _isOfTheHistory(const QFileInfo &fileInfo);

    void _prepareNextPacking();

    void _initVpnManager();
    void _connectVpnRecoverySignals();
    void _startMonitoring(const QString &folderPath);
    void _stopMonitoring();

    void _log(const QString &aMsg, bool newline = true) const; //!< log function for QString
    void _error(const QString &error) const;
    void _error(const QString &error, ERROR_CODE code);
    bool _confirmMasterSwitchWithoutVpnProfileIfNeeded();

    void _syntax(char *appName);
    void _writeConfigKeys(QTextStream &stream); //!< all of it but its sections
    void _writeConfigGeneral(QTextStream &stream);
    void _writeConfigPostCommands(QTextStream &stream);
    void _writeConfigPostInfo(QTextStream &stream);
    void _writeConfigMonitoring(QTextStream &stream);
    void _writeConfigPosting(QTextStream &stream);
    void _writeConfigVpn(QTextStream &stream);
    void _writeConfigTransfer(QTextStream &stream);
    void _writeConfigPacking(QTextStream &stream);
    void _writeConfigAutoPosting(QTextStream &stream);
    void _writeConfigArchive(QTextStream &stream);
    void _writeConfigPar2(QTextStream &stream);
    void _writeServerBlocks(QTextStream &stream) const;
    //! @p kept: the blocks of the file, none for ngPost's own.
    void _writeConfigSections(QTextStream &stream, const std::optional<FileSections> &kept);
    void _writeConfigVpnProfiles(QTextStream &stream);

    void _prepareCliOutput(const QCommandLineParser &parser);
    bool _loadCliConfig(const QCommandLineParser &parser);
    void _applyCliConfigOverrides(const QCommandLineParser &parser);
    void _parseCliDisplayOptions(const QCommandLineParser &parser);
    bool _startCliNzbCheck(const QCommandLineParser &parser);
    bool _parseCliInputMode(const QCommandLineParser &parser, bool hasHistoryCommand);
    bool _parseCliVpnOptions(const QCommandLineParser &parser);
    bool _parseCliPackingOptions(const QCommandLineParser &parser);
    bool _parseCliMonitorOptions(const QCommandLineParser &parser, bool &isMonitoring);
    bool _parseCliArticleOptions(const QCommandLineParser &parser);
    bool _parseCliPostInfoOptions(const QCommandLineParser &parser);
    bool _parseCliPostCommandOptions(const QCommandLineParser &parser);
    bool _parseCliMetadataOptions(const QCommandLineParser &parser);
    bool _parseCliArticleSizeOptions(const QCommandLineParser &parser);
    bool _parseCliArchiveOptions(const QCommandLineParser &parser);
    bool _parseCliPar2Options(const QCommandLineParser &parser);
    void _parseCliArchiveNameOptions(const QCommandLineParser &parser);
    bool _parseCliServerList(const QCommandLineParser &parser);
    bool _parseCliSingleServer(const QCommandLineParser &parser);
    bool _collectCliInputFiles(const QCommandLineParser &parser,
                               QList<QFileInfo> &filesToUpload,
                               QStringList &rawInputPaths);
    bool _startCliPosting(const QCommandLineParser &parser,
                          bool isMonitoring,
                          const QList<QFileInfo> &filesToUpload,
                          const QStringList &rawInputPaths);

    struct ConfigParseState;
    bool _parseConfigTransferKey(const QString &opt, QString val, QString &err);
    bool _parseConfigDisplayKey(const QString &opt, QString val);
    bool _parseConfigVpnKey(const QString &opt, QString val, ConfigParseState &state);
    bool _parseVpnProfileKey(const QString &opt, QString val, ConfigParseState &state);
    bool _parseConfigNfoKey(const QString &opt, QString val);
    bool _parseConfigArticleKey(const QString &opt, QString val);
    bool _parseConfigIdentityKey(const QString &opt, QString val, QString &err);
    bool _parseConfigPostInfoKey(const QString &opt, const QString &val, QString &err);
    bool _parseConfigHistoryKey(const QString &opt, const QString &val, QString &err);
#ifdef __USE_TMP_RAM__
    bool _parseConfigRamKey(const QString &opt, const QString &val, QString &err);
#endif
    bool _parseConfigArchiveKey(const QString &opt,
                                QString val,
                                ConfigParseState &state,
                                QString &err);
    //! What parseDefaultConfig() reads once the migrations are over.
    QString _readDefaultConfig(const QString &conf);
    bool _parseConfigPackingKey(const QString &opt,
                                QString val,
                                ConfigParseState &state,
                                QString &err);
    bool _parseConfigAutoPostKey(const QString &opt,
                                 const QString &val,
                                 ConfigParseState &state,
                                 QString &err);
    //! The archive tool, as the user knows it.
    QString archiverName() const
    {
        return _rarTool == QLatin1String("7zip") ? QStringLiteral("7-Zip") : QStringLiteral("RAR");
    }
    //! AUTO_OBFUSCATE, or what every post does while it is not set.
    Obfuscation _autoObfuscation() const;
    //! Before ngPost changes obfuscate: the Auto Posting keeps what it had.
    void _keepAutoObfuscation() { _autoPacking.obfuscation = _autoObfuscation(); }
    //! Gives the Auto Posting tab what the configuration left unsaid: what it
    //! did before it had settings of its own, so an upgrade changes nothing.
    void _settleAutoPacking(const ConfigParseState &state);
    bool _parseConfigPar2Key(const QString &opt,
                             const QString &val,
                             ConfigParseState &state,
                             QString &err);
    bool _parseServerKey(const QString &opt, QString val, ConfigParseState &state);
    void _parseConfigKey(const QString &opt,
                         const QString &val,
                         ConfigParseState &state,
                         QString &err);
    void _readConfigToolPath(const QString &key,
                             const QString &sourceKey,
                             const QStringList &kinds,
                             QString &tool,
                             externaltool::PathMode &mode,
                             QString &path,
                             bool explicitMode,
                             const QString &toolArgs,
                             bool requested);
    void _scanConfigLanguage(QFile &file);
    void _readConfigFile(const QFileInfo &fileInfo, ConfigParseState &state, QString &err);
    void _settleConfigToolNames(ConfigParseState &state);
    bool _resolveConfigTools(const ConfigParseState &state);
    void _validateConfigPar2Args(bool par2Requested);
    void _applyConfigVpnProfiles(ConfigParseState &state);
    //! \a isDefaultConfig tells the file saveConfig() writes from a -c one:
    //! only the former is remembered for the merge, and asking
    //! PathHelper::configFilePath() here would create the folder a read-only
    //! invocation must leave alone.
    QString _parseConfig(const QString &configPath, bool isDefaultConfig = false);
    //! @p hidden as `obfuscate` and AUTO_OBFUSCATE write it.
    static QString _obfuscationKinds(const Obfuscation &hidden);
    static Obfuscation _parseObfuscation(const QString &kinds);

    //! Tell the user about the config directory adopted at startup by
    //! PathHelper::migrateAppNamedConfigDirIfNeeded(). The GUI adoption happens
    //! before MainWindow; CLI adoption happens after argument validation and
    //! before the default config is parsed. This method only reports it.
    //! Called from every entry point and self-guarded, so it speaks once.
    void _reportConfigDirMigration();

    //! Says out loud that a "-c" pointing at the folder a previous run adopted
    //! writes its history somewhere else than the adopted configuration does.
    //! Silent for every other path, and for a config that sets POST_DB itself.
    void _warnIfConfigWasAdoptedFrom(const QString &confPath);
    bool _configDirMigrationReported = false;


#ifdef __DEBUG__
    void _dumpParams() const;
#endif

    void _showVersionASCII() const;
    bool _ensureHistoryStore();
    //! --resume-all or --resume-post for real, confirmed: posts are queued,
    //! after the restoration of what an earlier session left.
    bool _historyCommandQueuesPosts(const QCommandLineParser &parser) const;
    bool _handleHistoryCommand(QCommandLineParser &parser, bool *startEventLoop = nullptr);
    //! The upgrade of a history an older ngPost wrote (NgPostHistoryUpgrade.cpp).
    bool _parseUpgradeOption(const QCommandLineParser &parser);
    //! Whether the user agrees; false when nobody can be asked either.
    bool _askHistoryUpgradeOnTerminal(const historyupgrade::Facts &facts,
                                      const historyupgrade::Room &room);
    //! False when it is still to be upgraded: nothing may go on.
    bool _settleHistoryUpgrade(const QCommandLineParser &parser);
#ifdef __USE_HMI__
    //! The same with a dialog; false when the user closes ngPost.
    bool _askHistoryUpgrade();
#endif
    void _tellHistoryUpgraded(const historyupgrade::Report &report);
    //! A queue command of the command line (plan_queue.md §7, lot C8).
    struct QueueCommand
    {
        enum class Kind {
            None,
            List,
            Restore,
            Drop,
            Move
        };
        Kind kind = Kind::None;
        QString name;      //!< "--queue_drop", for what is said
        bool all = false;  //!< --queue_drop all
        QList<qint64> ids; //!< --queue_drop's, or --queue_move's one
        int position = 0;  //!< --queue_move's, from 1
        //! As read: "--queue_drop 3,1", "--queue_move 12 3".
        QString describe() const;
    };
    //! Reads and checks a queue command before anything else is done: no
    //! configuration read, no database opened (lot C8a). @p args are the
    //! arguments as given, for the order of --queue_move's values. False,
    //! said, when it is wrong; none on the command line is Kind::None.
    bool _parseQueueCommand(const QCommandLineParser &parser,
                            const QStringList &args,
                            QueueCommand *command);
    //! Whether @p name, as QCommandLineParser found it, is one of @p allowed.
    static bool _isOneOf(const QString &name, const QList<Opt> &allowed);
    //! Why @p command cannot run with the options given: one it does not
    //! take, or itself twice. Empty when none.
    static QString _queueOptionsRefusal(const QCommandLineParser &parser,
                                        const QueueCommand &command,
                                        Opt commandOpt);
    //! Its values read into @p command: --queue_move's post and position,
    //! --queue_drop's posts and --yes, no other argument. Why not, or empty.
    static QString _readQueueValues(const QCommandLineParser &parser,
                                    const QStringList &args,
                                    QueueCommand *command);
    //! --queue_move's post, then its position right after it in @p args
    //! (plan_queue.md §7): why not, or empty.
    static QString _readQueueMove(const QCommandLineParser &parser,
                                  const QStringList &args,
                                  QueueCommand *command);
    //! Runs the command _parseQueueCommand() read; what parseCommandLine()
    //! returns (lots C8b to C8d).
    bool _runQueueCommand(const QCommandLineParser &parser);
    //! --queue_list: every queue of the history, as a table or as one JSON
    //! document. Reads the configuration for POST_DB and LANG alone, and
    //! writes nothing, whatever runs meanwhile (lot C8b).
    void _listQueues(const QCommandLineParser &parser);
    static QString _ownerText(queue::ForeignQueue::Owner owner);
    //! POST_DB, and the language to say things in, as the configuration file
    //! or the command line give them. False, said, when -c names no such file.
    bool _readQueueConfig(const QCommandLineParser &parser);
    //! --queue_drop and --queue_move, on the queues other ngPost left (lot
    //! C8c): nothing posted, nothing changed when anything asked cannot be.
    void _editQueues(const QCommandLineParser &parser);
    //! Why @p report changed nothing, as it is said; empty when it did.
    QString _queueEditRefusal(const queue::QueueEditReport &report) const;
    void _tellQueueEdit(const queue::QueueEditReport &report) const;
    static QString _leftText(queue::QueueEditReport::Reason reason);
    //! --queue_restore (lot C8d): every queue other ngPost left, what they set
    //! aside too, taken over at once, then sent as this run's. True when there
    //! is something to run. What appears in the history later is not its own.
    bool _restoreLeftQueues();
    //! What blocked them before is looked at again; false when the history fails.
    bool _retryLeftBlocks();
    //! What became of each post it took, said once, and the exit code with it.
    void _endLeftRun();
    //! What --queue_restore took, as it took it, and what it left to others.
    struct LeftRun
    {
        QList<qint64> posts;
        QList<queue::QueueEditReport::Left> left;
        bool ended = false;
        QList<qint64> interrupted; //!< told as such when it ended
        int waits = 0;             //!< the queue's waits on its history, begun and over
    };
    std::optional<LeftRun> _leftRun;
    //! A one-shot run never waits for good on a history that refuses what was
    //! sent: past this, it ends as a stop signal would.
    int _leftRunWaitMs = 60 * 1000;
    void _limitLeftRunWait(bool waiting);
    //! A classic command line run says what it leaves alone (lot C8e).
    void _tellLeftPosts();
    void _historyFailedLeftRun(); //!< the exit code of a history that failed it
    QueueCommand _queueCommand;   //!< of the command line, if any (lot C8)
    void _printHistory(bool jsonOutput = false);
    void _printHistoryShow(qint64 postId, bool includePassword);
    bool _newerHistoryAllows(qint64 postId, const QString &outPath, QString *error);
    bool _placeFreeOfNewer(const QString &path, QString *error);
    bool _exportPlaceFree(const QString &outPath, const PostInfoData &data, QString *error);
    bool _regenerateNzbFromHistory(qint64 postId, const QString &outPath, bool includePassword);
    void _printResumeList(bool jsonOutput);
    void _printResumeCheck(qint64 postId);
    bool _resumePostFromHistory(const QString &ids, bool dryRun, bool assumeYes);

    // Static functions
public:
    inline static const QString &space();

    inline static qint64 articleSize();
    inline static const std::string &aticleSignature();

    inline static const QString &donationURL();
    inline static const QString &asciiArt();
    inline static QString asciiArtWithVersion();
    inline static QString desc(bool useHTML = false);

    inline static QString quickJobName();
    inline static QString folderMonitoringName();

    inline static std::string randomStdFrom(ushort length = 13);

#if QT_VERSION < QT_VERSION_CHECK(5, 15, 0)
    inline static QStringList parseCombinedArgString(const QString &program);
#endif

#ifdef __COMPUTE_IMMEDIATE_SPEED__
    inline static int immediateSpeedDuration();
    inline static int immediateSpeedDurationMs();
#endif

    inline static QString optionName(Opt key);
};

QString NgPost::quickJobName()
{
    return tr(sQuickJobName);
}
QString NgPost::folderMonitoringName()
{
    return tr(sFolderMonitoringName);
}

std::string NgPost::from() const
{
    if (_genFrom || _from.empty())
        return randomStdFrom();
    else
        return _from;
}

bool NgPost::removeRarRootFolder() const
{
    return _rarNoRootFolder;
}
bool NgPost::tryResumePostWhenConnectionLost() const
{
    return _tryResumePostWhenConnectionLost;
}
ushort NgPost::waitDurationBeforeAutoResume() const
{
    return _waitDurationBeforeAutoResume;
}

QString NgPost::groups() const
{
    return _grpList.join(",");
}

QStringList NgPost::getPostingGroups() const
{
    if (_groupPolicy == GROUP_POLICY::EACH_POST && _nbGroups > 1)
        return QStringList(_grpList.at(QRandomGenerator::global()->bounded(_nbGroups)));
    else
        return _grpList;
}

bool NgPost::groupPolicyPerFile() const
{
    return _groupPolicy == GROUP_POLICY::EACH_FILE;
}

#ifdef __USE_TMP_RAM__
bool NgPost::useTmpRam() const
{
    return _storage != nullptr;
}
double NgPost::ramRatio() const
{
    return _ramRatio;
}
#endif

bool NgPost::nzbCheck() const
{
    return _nzbCheck != nullptr;
}

inline par2::Tool NgPost::par2ToolInUse() const
{
    if (_par2ToolFallback != par2::Tool::Auto)
        return _par2ToolFallback;
    return _par2Tool == par2::Tool::Auto ? par2::detectTool(_par2Path) : _par2Tool;
}
inline QString NgPost::par2ArgsConfigured() const
{
    return _par2ArgsCustom.isEmpty() ? _par2Args : _par2ArgsCustom;
}
inline QString NgPost::par2ArgsInUse() const
{
    // An engine other than the configured one cannot be given the configured
    // switches: par2j reads /switches where the other two read -switches.
    return _par2ToolFallback == par2::Tool::Auto ? par2ArgsConfigured() : QString();
}
inline bool NgPost::useParPar() const
{
    return par2ToolInUse() == par2::Tool::ParPar;
}
inline bool NgPost::useMultiPar() const
{
    return par2ToolInUse() == par2::Tool::MultiPar;
}

inline bool NgPost::lastPostingStartCanceled() const
{
    return _lastPostingStartCanceled;
}

const std::string &NgPost::aticleSignature()
{
    return sArticleIdSignature;
}
const char *NgPost::appName()
{
    return sAppName;
}

int NgPost::errCode() const
{
    return static_cast<int>(_err);
}

#if defined(NGPOST_TESTING) && defined(__USE_HMI__)
MainWindow *NgPost::mainWindowForTest() const
{
    return _hmi;
}
#endif

int NgPost::nbThreads() const
{
    return _nbThreads;
}
int NgPost::getSocketTimeout() const
{
    return _socketTimeOut;
}
QString NgPost::nzbPath() const
{
#if defined(Q_OS_WIN) || defined(WIN32) || defined(__MINGW64__)
    if (_nzbPath.isEmpty())
        return _nzbName;
    else
        return QString("%1\\%2").arg(_nzbPath, _nzbName);
#else
    return QString("%1/%2").arg(_nzbPath, _nzbName);
#endif
}

bool NgPost::removeNntpServer(NntpServerParams *server)
{
    return _nntpServers.removeOne(server);
}

const QString &NgPost::donationURL()
{
    return sDonationURL;
}
const QString &NgPost::asciiArt()
{
    return sNgPostASCII;
}

QString NgPost::asciiArtWithVersion()
{
    return QString("%1                          v%2\n").arg(sNgPostASCII).arg(sVersion);
}

QList<QString> NgPost::languages() const
{
    return _translators.keys();
}

bool NgPost::isPosting() const
{
    return _activeJob != nullptr;
}
bool NgPost::hasPostingJobs() const
{
    return _activeJob || !_pendingJobs.isEmpty() || _queueHasWork() || !_admissionRetries.isEmpty();
}

bool NgPost::debugMode() const
{
    return _debug != 0;
}
bool NgPost::debugFull() const
{
    return _debug == 2;
}
void NgPost::setDebug(ushort level)
{
    _debug = level;
}

bool NgPost::dispPostingFile() const
{
    return _dispFilesPosting;
}

qint64 NgPost::articleSize()
{
    return sArticleSize;
}
const QString &NgPost::space()
{
    return sSpace;
}

QString NgPost::randomFrom(ushort length) const
{
    return QString::fromStdString(randomStdFrom(length));
}

std::string NgPost::randomStdFrom(ushort length)
{
    const std::string lowercaseAlphabet = "abcdefghijklmnopqrstuvwxyz";
    const std::vector<std::string> tlds = {
        ".com", ".net", ".org", ".io", ".us", ".uk", ".de", ".jp", ".fr", ".au",
        ".ca", ".cn", ".es", ".it", ".nl", ".ru", ".ch", ".se", ".no", ".in",
        ".br", ".za", ".kr", ".mx", ".tr", ".be", ".pl", ".gr", ".fi", ".dk",
        ".tw", ".id", ".hk", ".sg", ".my", ".nz", ".ar", ".cl", ".pt", ".cz",
        ".ro", ".hu", ".ie", ".il", ".th", ".sa", ".ae", ".is", ".pk", ".vn"
    };

    size_t nbLetters = lowercaseAlphabet.length();

    std::random_device rd;
    std::mt19937 engine(rd());
    std::uniform_int_distribution<size_t> distAlphabet(0, nbLetters - 1);
    std::uniform_int_distribution<size_t> distTLDs(0, tlds.size() - 1);

    std::string randomFrom;
    std::string signature;

    for (size_t i = 0; i < length; ++i)
        randomFrom.push_back(lowercaseAlphabet[distAlphabet(engine)]);

    randomFrom.push_back('@');

    for (size_t i = 0; i < length; ++i)
        signature.push_back(lowercaseAlphabet[distAlphabet(engine)]);

    randomFrom.append(signature);

    randomFrom.append(tlds[distTLDs(engine)]);

    return randomFrom;
}

#if QT_VERSION < QT_VERSION_CHECK(5, 15, 0)
QStringList NgPost::parseCombinedArgString(const QString &program)
{
    // from Qt old code (https://code.woboq.org/qt5/qtbase/src/corelib/io/qprocess.cpp.html#_ZL22parseCombinedArgStringRK7QString)
    // cf https://forum.qt.io/topic/116527/deprecation-of-qprocess-start-and-execute-without-argument-list
    QStringList args;
    QString tmp;
    int quoteCount = 0;
    bool inQuote = false;
    // handle quoting. tokens can be surrounded by double quotes
    // "hello world". three consecutive double quotes represent
    // the quote character itself.
    for (int i = 0; i < program.size(); ++i) {
        if (program.at(i) == QLatin1Char('"')) {
            ++quoteCount;
            if (quoteCount == 3) {
                // third consecutive quote
                quoteCount = 0;
                tmp += program.at(i);
            }
            continue;
        }
        if (quoteCount) {
            if (quoteCount == 1)
                inQuote = !inQuote;
            quoteCount = 0;
        }
        if (!inQuote && program.at(i).isSpace()) {
            if (!tmp.isEmpty()) {
                args += tmp;
                tmp.clear();
            }
        } else {
            tmp += program.at(i);
        }
    }
    if (!tmp.isEmpty())
        args += tmp;
    return args;
}
#endif

void NgPost::enableAutoPacking(bool enable)
{
    _packAuto = enable;
    _doCompress = false;
    _genName = false;
    _genPass = false;
    _doPar2 = false;
    if (enable) {
        if (_packAutoKeywords.isEmpty())
            _packAutoKeywords = defaultPackKeywords();

        for (auto it = _packAutoKeywords.cbegin(), itEnd = _packAutoKeywords.cend(); it != itEnd;
             ++it) {
            QString keyWord = (*it).toLower();
            if (keyWord == sOptionNames[Opt::COMPRESS])
                _doCompress = true;
            else if (keyWord == sOptionNames[Opt::GEN_NAME])
                _genName = true;
            else if (keyWord == sOptionNames[Opt::GEN_PASS])
                _genPass = true;
            else if (keyWord == sOptionNames[Opt::GEN_PAR2])
                _doPar2 = true;
        }

#ifdef __USE_HMI__
        if (!_hmi && !_quiet)
#else
        if (!_quiet)
#endif
            _log(tr("PACKing auto using: %1").arg(_packAutoKeywords.join(", ").toUpper()));
    }
}

#ifdef __COMPUTE_IMMEDIATE_SPEED__
int NgPost::immediateSpeedDuration()
{
    return sImmediateSpeedDurationMs / 1000;
}
int NgPost::immediateSpeedDurationMs()
{
    return sImmediateSpeedDurationMs;
}
#endif

QString NgPost::optionName(NgPost::Opt key)
{
    return sOptionNames.value(key, "");
}

inline QStringList NgPost::defaultPackKeywords()
{
    return {
        sOptionNames[Opt::COMPRESS],
        sOptionNames[Opt::GEN_NAME],
        sOptionNames[Opt::GEN_PASS],
        sOptionNames[Opt::GEN_PAR2]
    };
}

QString NgPost::desc(bool useHTML)
{
    QString desc;
    if (useHTML)
        desc = QString("%1 "
                       "%2<br/>%3<br/><br/>%4<ul><li>%5</li><li>%6</li><li>%7</li><li>%8</"
                       "li><li>%9</li><li>%10</li><li>%11</li></ul>%12<br/><br/>%13<br/>");
    else
        desc = QString("%1 %2\n%3\n\n%4\n    - %5\n    - %6\n    - %7\n    - %8\n    - %9\n    - "
                       "%10\n    - %11\n%12\n\n%13\n");
    return desc.arg(sAppName)
        .arg(tr("is a CMD/GUI Usenet binary poster developped in C++11/Qt5:"))
        .arg(tr("It is designed to be as fast as possible and offer all the main features to post "
                "data easily and safely."))
        .arg(tr("Here are the main features and advantages of ngPost:"))
        .arg(tr("compress (using your external rar binary) and generate the par2 before posting!"))
        .arg(tr(
            "scan folder(s) and post each file/folder individually after having them compressed"))
        .arg(tr("monitor folder(s) to post each new file/folder individually after having them "
                "compressed"))
        .arg(tr("auto delete files/folders once posted (only in command line with --auto or "
                "--monitor)"))
        .arg(tr("generate the nzb"))
        .arg(tr("invisible mode: full article obfuscation, unique feature making all Articles "
                "completely unrecognizable without the nzb"))
        .arg("...")
        .arg(tr("for more details, cf %1")
                 .arg(useHTML ? "<a "
                                "href=\"https://github.com/Hydro74000/ngPost/\">https://github.com/"
                                "Hydro74000/ngPost</a>"
                              : "https://github.com/Hydro74000/ngPost"))
        .arg(tr("If you'd like to translate ngPost in your language, it's easy, please contact me "
                "at Matthieu.Bruel@gmail.com"));
}

#endif // NGPOST_H
