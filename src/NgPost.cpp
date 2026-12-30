#include <climits>
#include <type_traits>
/*
 * Copyright (c) 2020 Matthieu Bruel <Matthieu.Bruel@gmail.com>
 * Copyright (c) 2024-2026 Hydro74000 <acymap@gmail.com>
 * Licensed under the GNU General Public License v3.0
 */


#include "NgPost.h"
#include "PostCmdRunner.h"
#include "PostingJob.h"
#include "FoldersMonitorForNewFiles.h"
#include "nntp/NntpArticle.h"
#include "nntp/NntpServerParams.h"
#include "FileUploader.h"
#include "FirstConfig.h"
#include "NzbCheck.h"
#include "history/PostHistoryService.h"
#include "history/PostHistoryStore.h"
#include "history/ResumePlanner.h"
#include "postinfo/PostInfoTemplate.h"
#include "queue/PostQueue.h"
#include "queue/QueueScheduler.h"
#include "utils/PathHelper.h"
#include "utils/UpdateChecker.h"
#include "vpn/VpnManager.h"
#include "vpn/VpnProfile.h"
#ifdef __USE_HMI__
  #include "hmi/MainWindow.h"
  #include "hmi/PostingWidget.h"
  #include "hmi/AutoPostWidget.h"
#endif

#include <cmath>
#ifdef __USE_HMI__
  #include <QApplication>
  #include <QMessageBox>
  #include <QPushButton>
#include <QScopedValueRollback>
#else
  #include <QCoreApplication>
#endif
#include <QThread>
#include <QTextStream>
#include <QCommandLineParser>
#include <QDebug>
#include <iostream>
#include <QDateTime>
#include <QFile>
#include <QSaveFile>
#include <QScopeGuard>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QDir>
#include <QNetworkProxy>
#include <QStandardPaths>
#include <limits>
#include <optional>
#include <utility>

#include "nntp/NntpFile.h"
#ifdef __USE_TMP_RAM__
  #include <QStorageInfo>
#endif

namespace
{
//! UI_THEME's values, those hmi/UiTheme knows, in any case.
bool isUiTheme(const QString &value)
{
    const QString theme = value.trimmed().toLower();
    return theme == QLatin1String("auto") || theme == QLatin1String("light")
        || theme == QLatin1String("dark");
}

//! A folder of the configuration deleted since, a cache emptied for instance,
//! must not keep ngPost from starting. Not a whole path: a disk may be away.
void remakeFolder(const QString &path)
{
    const QFileInfo folder(path);
    if (!folder.exists() && QFileInfo(folder.absolutePath()).isDir())
        QDir().mkdir(folder.absoluteFilePath());
}
} // namespace

const char *NgPost::sAppName          = "ngPost";
#ifndef APP_VERSION
#  define APP_VERSION "0.0.0"
#endif
const QString NgPost::sVersion        = APP_VERSION;

const QString NgPost::sMainThreadName     = "MainThread";
const char *NgPost::sFolderMonitoringName = QT_TRANSLATE_NOOP("NgPost", "Auto Posting");
const char *NgPost::sQuickJobName         = QT_TRANSLATE_NOOP("NgPost", "Quick Post");

std::string NgPost::sArticleIdSignature   = sDefaultMsgIdSignature;
const std::string NgPost::sRandomAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";

const QStringList NgPost::sDefaultGroups  = {"alt.binaries.test", "alt.binaries.misc" };

std::atomic<qint64> NgPost::sArticleSize{ sDefaultArticleSize };
const QString NgPost::sSpace       = sDefaultSpace;

// clang-format off
const QMap<NgPost::Opt, QString> NgPost::sOptionNames =
{
    {Opt::PROXY_SOCKS5,   "proxy_socks5"},
    {Opt::HELP,           "help"},
    {Opt::LANG,           "lang"},
    {Opt::VERSION,        "version"},
    {Opt::CONF,           "conf"},
    {Opt::SHUTDOWN_CMD,   "shutdown_cmd"},
    {Opt::DISP_PROGRESS,  "disp_progress"},
    {Opt::DEBUG,          "debug"},
    {Opt::DEBUG_FULL,     "fulldebug"},
    {Opt::POST_HISTORY,   "post_history"},
    {Opt::FIELD_SEPARATOR,"field_separator"},
    {Opt::POST_DB,        "post_db"},
    {Opt::HISTORY_STORE_PASSWORDS, "history_store_passwords"},
    {Opt::NZB_UPLOAD_URL, "nzb_upload_url"},
    {Opt::NZB_POST_CMD,   "nzb_post_cmd"},
    {Opt::POST_INFO_TEMPLATE, "post_info_template"},
    {Opt::POST_INFO_OUTPUT,   "post_info_output"},
    {Opt::POST_INFO_ONLY_ON_SUCCESS, "post_info_only_on_success"},
    {Opt::POST_CMD_TIMEOUT,     "post_cmd_timeout"},
    {Opt::POST_CMD_FAIL_IS_ERROR, "post_cmd_fail_is_error"},
    {Opt::POST_CMD_EXPOSE_PASSWORD, "post_cmd_expose_password"},
    {Opt::NZB_UPLOAD_TIMEOUT,   "nzb_upload_timeout"},
    {Opt::NO_POST_INFO_ONLY_ON_SUCCESS, "no_post_info_only_on_success"},
    {Opt::NO_POST_CMD_FAIL_IS_ERROR,    "no_post_cmd_fail_is_error"},
    {Opt::NO_POST_CMD_EXPOSE_PASSWORD,  "no_post_cmd_expose_password"},
    {Opt::NO_POST_INFO,                 "no_post_info"},
    {Opt::NZB_RM_ACCENTS, "nzb_rm_accents"},
    {Opt::AUTO_CLOSE_TABS,"auto_close_tabs"},
    {Opt::KEEP_NFO_EXTENSION, "keep_nfo_extension"},
    {Opt::NZB_COPY_NFO,   "nzb_copy_nfo"},
    {Opt::AUTO_INCLUDE_NFO, "auto_include_nfo"},
    {Opt::RAR_NO_ROOT_FOLDER, "rar_no_root_folder"},
    {Opt::LOG_IN_FILE,     "log_in_file"},

    {Opt::NO_RESUME_AUTO,  "no_resume_auto"},
    {Opt::RESUME_WAIT,     "resume_wait"},
    {Opt::SOCK_TIMEOUT,    "sock_timeout"},
    {Opt::PREPARE_PACKING, "prepare_packing"},
    {Opt::QUEUE_RESTORE,   "queue_restore"},
    {Opt::QUEUE_PREPARED_MAX, "queue_prepared_max"},
    {Opt::QUEUE_TMP_MARGIN, "queue_tmp_margin"},
    {Opt::QUEUE_KEEP_ON_CLOSE, "queue_keep_on_close"},
    {Opt::CHECK,           "check"},
    {Opt::CHECK_JSON,      "check_json"},
    {Opt::CHECK_FULL,      "check_full"},
    {Opt::QUIET,           "quiet"},


    {Opt::INPUT,        "input"},
    {Opt::AUTO_DIR,     "auto"},
    {Opt::MONITOR_DIR,  "monitor"},
    {Opt::DEL_AUTO,     "rm_posted"},
    {Opt::OUTPUT,       "output"},
    {Opt::NZB_PATH,     "nzbpath"},
    {Opt::THREAD,       "thread"},

    {Opt::MONITOR_FOLDERS,    "monitor_nzb_folders"},
    {Opt::MONITOR_EXT,        "monitor_extensions"},
    {Opt::MONITOR_IGNORE_DIR, "monitor_ignore_dir"},
    {Opt::MONITOR_SEC_DELAY_SCAN, "monitor_sec_delay_scan"},

    {Opt::MSG_ID,       "msg_id"},
    {Opt::META,         "meta"},
    {Opt::POST_META,    "post_meta"},
    {Opt::ARTICLE_SIZE, "article_size"},
    {Opt::FROM,         "from"},
    {Opt::GROUPS,       "groups"},
    {Opt::NB_RETRY,     "retry"},
    {Opt::GEN_FROM,     "gen_from"},

    {Opt::OBFUSCATE,    "obfuscate"},
    {Opt::OBFUSCATE_FILENAME, "obfuscate_filename"},
    {Opt::INPUT_DIR,    "inputdir"},
    {Opt::GROUP_POLICY, "group_policy"},

    {Opt::TMP_DIR,      "tmp_dir"},
    {Opt::RAR_PATH,     "rar_path"},
    {Opt::RAR_TOOL,     "rar_tool"},
    {Opt::RAR_SOURCE,   "rar_source"},
    {Opt::RAR_EXTRA,    "rar_extra"},
    {Opt::RAR_SIZE,     "rar_size"},
    {Opt::RAR_MAX,      "rar_max"},
    {Opt::KEEP_RAR,     "keep_rar"},
  #ifdef __USE_TMP_RAM__
    {Opt::TMP_RAM,      "tmp_ram"},
    {Opt::TMP_RAM_RATIO,"tmp_ram_ratio"},
  #endif

    {Opt::PAR2_PCT,     "par2_pct"},
    {Opt::PAR2_PATH,    "par2_path"},
    {Opt::PAR2_SOURCE,  "par2_source"},
    {Opt::PAR2_ARGS_CUSTOM, "par2_args_custom"},
    {Opt::PAR2_TOOL,    "par2_tool"},
    {Opt::PAR2_ARGS,    "par2_args"},
    {Opt::PAR2_BLOCK_SIZE, "par2_block_size"},

    {Opt::AUTO_COMPRESS,"auto_compress"},
    {Opt::PACK,         "pack"},
    {Opt::COMPRESS,     "compress"},
    {Opt::GEN_PAR2,     "gen_par2"},
    {Opt::GEN_NAME,     "gen_name"},
    {Opt::GEN_PASS,     "gen_pass"},
    {Opt::RAR_NAME,     "rar_name"},
    {Opt::RAR_PASS,     "rar_pass"},
    {Opt::AUTO_PASS,    "auto_pass"},
    {Opt::AUTO_PACK,    "auto_pack"},
    {Opt::AUTO_LENGTH_NAME, "auto_length_name"},
    {Opt::AUTO_LENGTH_PASS, "auto_length_pass"},
    {Opt::AUTO_KEEP_RAR,    "auto_keep_rar"},
    {Opt::AUTO_PAR2_PCT,    "auto_par2_pct"},
    {Opt::AUTO_OBFUSCATE,   "auto_obfuscate"},
    {Opt::LENGTH_NAME,  "length_name"},
    {Opt::LENGTH_PASS,  "length_pass"},

    {Opt::SERVER,       "server"},
    {Opt::HOST,         "host"},
    {Opt::PORT,         "port"},
    {Opt::SSL,          "ssl"},
    {Opt::USER,         "user"},
    {Opt::PASS,         "pass"},
    {Opt::CONNECTION,   "connection"},
    {Opt::ENABLED,      "enabled"},
    {Opt::NZBCHECK,     "nzbcheck"},

    {Opt::CHECK_FOR_UPDATES, "check_for_updates"},
    {Opt::LAST_UPDATE_CHECK, "last_update_check"},
    {Opt::UPDATE_CHANNEL, "update_channel"},
    {Opt::UI_ZOOM, "ui_zoom"},
    {Opt::UI_THEME, "ui_theme"},

    {Opt::VPN_AUTO_CONNECT,        "vpn_auto_connect"},
    {Opt::VPN_BACKEND,             "vpn_backend"},
    {Opt::VPN_CONFIG_PATH,         "vpn_config_path"},
    {Opt::VPN_ACTIVE_PROFILE,      "vpn_active_profile"},
    {Opt::VPN_LEASE_WAIT_MINUTES,  "vpn_lease_wait_minutes"},
    {Opt::VPN_RECOVERY_MAX_ATTEMPTS, "vpn_recovery_max_attempts"},
    {Opt::VPN_PROFILE_NAME,        "name"},
    {Opt::VPN_PROFILE_BACKEND,     "backend"},
    {Opt::VPN_PROFILE_CONFIG_FILE, "config_file"},
    {Opt::VPN_PROFILE_HAS_AUTH,    "has_auth"},
    {Opt::SERVER_USE_VPN,          "useVpn"},

    {Opt::VPN,                     "vpn"},
    {Opt::NO_VPN,                  "no_vpn"},
    {Opt::VPN_PROFILE,             "vpn_profile"},
    {Opt::VPN_CLEANUP_UNATTRIBUTED,"vpn-cleanup-unattributed"},
    {Opt::HISTORY,                 "history"},
    {Opt::HISTORY_SHOW,            "history_show"},
    {Opt::HISTORY_IMPORT_CSV,      "history_import_csv"},
    {Opt::REGENERATE_NZB,          "regenerate_nzb"},
    {Opt::EXPORT_POST_INFO,        "export_post_info"},
    {Opt::INCLUDE_PASSWORD,        "include_password"},
    {Opt::RESUME_LIST,             "resume_list"},
    {Opt::RESUME_CHECK,            "resume_check"},
    {Opt::RESUME_POST,             "resume_post"},
    {Opt::RESUME_ALL,              "resume_all"},
    {Opt::RESUME_ABANDON,          "resume_abandon"},
    {Opt::RESUME_PURGE,            "resume_purge"},
    {Opt::DRY_RUN,                 "dry_run"},
    {Opt::YES,                     "yes"},
    {Opt::JSON,                    "json"},
    {Opt::QUEUE_LIST,              "queue_list"},
    {Opt::QUEUE_DROP,              "queue_drop"},
    {Opt::QUEUE_MOVE,              "queue_move"},
    {Opt::UPGRADE_HISTORY,         "upgrade_history"},
};
// clang-format on

// Predates .clang-format, which would rewrap the whole list around any edit.
// clang-format off
const QList<QCommandLineOption> NgPost::sCmdOptions = {
    { sOptionNames[Opt::HELP],                tr("Help: display syntax")},
    {{"v", sOptionNames[Opt::VERSION]},       tr( "app version")},
    {{"c", sOptionNames[Opt::CONF]},          tr( "use configuration file (default: the per-user ngPost configuration folder)"), sOptionNames[Opt::CONF]},
    { sOptionNames[Opt::DISP_PROGRESS],       tr( "display cmd progressbar: NONE (default), BAR or FILES"), sOptionNames[Opt::DISP_PROGRESS]},
    {{"d", sOptionNames[Opt::DEBUG]},         tr( "display extra information")},
    { sOptionNames[Opt::DEBUG_FULL],          tr( "display full debug information")},
    {{"l", sOptionNames[Opt::LANG]},          tr( "application language"), sOptionNames[Opt::LANG]},

    { sOptionNames[Opt::CHECK],               tr( "check nzb file (if articles are available on Usenet). Exit code: 0 = every article is there, 1 = articles are missing, see the report for whether they can be repaired, 2 = missing beyond any repair, 3 = no verdict (nzb unreadable, no server enabled for checking, or connections failed)"), sOptionNames[Opt::CHECK]},
    { sOptionNames[Opt::CHECK_JSON],          tr( "with --check: print a single machine readable JSON report on stdout instead of the human one")},
    { sOptionNames[Opt::CHECK_FULL],          tr( "with --check: verify every article even once the post is provably beyond repair")},
    { sOptionNames[Opt::PAR2_BLOCK_SIZE],     tr( "with --check: PAR2 slice size in bytes used to create the post, for the recovery analysis (default: derived from the nzb)"), sOptionNames[Opt::PAR2_BLOCK_SIZE]},
    { {"q", sOptionNames[Opt::QUIET]},        tr( "quiet mode (no output on stdout)")},

    { QStringList{sOptionNames[Opt::HISTORY]}, tr("list structured post history")},
    { QStringList{sOptionNames[Opt::HISTORY_SHOW], "history-show"}, tr("show one history post"), sOptionNames[Opt::HISTORY_SHOW]},
    { QStringList{sOptionNames[Opt::HISTORY_IMPORT_CSV], "history-import-csv"}, tr("import a legacy POST_HISTORY csv"), sOptionNames[Opt::HISTORY_IMPORT_CSV]},
    { QStringList{sOptionNames[Opt::REGENERATE_NZB], "regenerate-nzb"}, tr("regenerate an nzb from history"), sOptionNames[Opt::REGENERATE_NZB]},
    { QStringList{sOptionNames[Opt::EXPORT_POST_INFO], "export-post-info"}, tr("write the post info file of a post from history (-o file, or stdout)"), sOptionNames[Opt::EXPORT_POST_INFO]},
    { QStringList{sOptionNames[Opt::INCLUDE_PASSWORD], "include-password"}, tr("include stored archive password in generated output")},
    { QStringList{sOptionNames[Opt::RESUME_LIST], "resume-list"}, tr("list resumable or partial posts")},
    { QStringList{sOptionNames[Opt::RESUME_CHECK], "resume-check"}, tr("show resume status for one post"), sOptionNames[Opt::RESUME_CHECK]},
    { QStringList{sOptionNames[Opt::RESUME_POST], "resume-post"}, tr("resume one or several post ids"), sOptionNames[Opt::RESUME_POST]},
    { QStringList{sOptionNames[Opt::RESUME_ALL], "resume-all"}, tr("resume all resumable posts")},
    { QStringList{sOptionNames[Opt::RESUME_ABANDON], "resume-abandon"}, tr("mark an incomplete post as abandoned"), sOptionNames[Opt::RESUME_ABANDON]},
    { QStringList{sOptionNames[Opt::RESUME_PURGE], "resume-purge"}, tr("purge technical resume data for a post"), sOptionNames[Opt::RESUME_PURGE]},
    { QStringList{sOptionNames[Opt::DRY_RUN], "dry-run"}, tr("simulate a resume command without posting")},
    { QStringList{sOptionNames[Opt::YES]}, tr("assume yes for non-interactive destructive commands")},
    { QStringList{sOptionNames[Opt::JSON]}, tr("emit JSON output for script usage")},
    // Queue commands (lot C8): shown in the help as each one comes to run.
    { QStringList{sOptionNames[Opt::QUEUE_LIST], "queue-list"}, tr("list the posts queued in this database, with their owner and state (--json: a machine readable document)")},
    { QStringList{sOptionNames[Opt::QUEUE_RESTORE], "queue-restore"}, tr("take up the queues ended ngPost sessions left, post what can be posted, then report and exit")},
    { QStringList{sOptionNames[Opt::QUEUE_DROP], "queue-drop"}, tr("remove posts from the queues ended sessions left: post ids separated by commas, or all; needs --yes"), QStringLiteral("ids|all")},
    { QStringList{sOptionNames[Opt::QUEUE_MOVE], "queue-move"}, tr("move a post of a queue an ended session left to a position of its list: --queue_move <id> <position>"), QStringLiteral("id")},
    { sOptionNames[Opt::POST_DB],            tr("structured SQLite history database path"), sOptionNames[Opt::POST_DB]},
    { QStringList{sOptionNames[Opt::UPGRADE_HISTORY], "upgrade-history"}, tr("agree beforehand to upgrade a history an older ngPost wrote, which ngPost 5.7 and older then cannot open: backup (keep a backup next to it) or no_backup (keep none, article records of no file are lost)"), QStringLiteral("backup|no_backup")},

// automated posting (scanning and/or monitoring)
    { sOptionNames[Opt::AUTO_DIR],            tr("parse directory and post every file/folder separately. You must use --compress, should add --gen_par2, --gen_name and --gen_pass"), sOptionNames[Opt::AUTO_DIR]},
    { sOptionNames[Opt::MONITOR_DIR],         tr("monitor directory and post every new file/folder. You must use --compress, should add --gen_par2, --gen_name and --gen_pass"), sOptionNames[Opt::MONITOR_DIR]},
    { sOptionNames[Opt::DEL_AUTO],            tr("delete file/folder once posted. You must use --auto or --monitor with this option.")},

// quick posting (several files/folders)
    {{"i", sOptionNames[Opt::INPUT]},         tr("input file to upload (single file or directory), you can use it multiple times"), sOptionNames[Opt::INPUT]},
    {{"o", sOptionNames[Opt::OUTPUT]},        tr("output file path (nzb)"), sOptionNames[Opt::OUTPUT]},   

// general options
    {{"x", sOptionNames[Opt::OBFUSCATE]},     tr("obfuscate the subjects of the articles (CAREFUL you won't find your post if you lose the nzb file)")},
    {QStringList{sOptionNames[Opt::OBFUSCATE_FILENAME], "obfuscate-filename"}, tr("rename the input files with a random name before compressing them, so the archive does not carry the original name (to be used with --compress)")},
    {{"g", sOptionNames[Opt::GROUPS]},        tr("newsgroups where to post the files (coma separated without space)"), sOptionNames[Opt::GROUPS]},
    {{"m", sOptionNames[Opt::META]},          tr("one of your fields, written in the post info file AND published in the nzb header (typically \"password=qwerty42\")"), sOptionNames[Opt::META]},
    {QStringList{sOptionNames[Opt::POST_META], "post-meta"}, tr("one of your fields, written in the post info file only, never published in the nzb (ex: \"title=Photo backup 2026\")"), sOptionNames[Opt::POST_META]},
    {QStringList{sOptionNames[Opt::POST_INFO_TEMPLATE], "post-info-template"}, tr("template file used to write a post info file next to the nzb"), sOptionNames[Opt::POST_INFO_TEMPLATE]},
    {QStringList{sOptionNames[Opt::POST_INFO_OUTPUT], "post-info-output"}, tr("where to write the post info file (non-secret variables allowed)"), sOptionNames[Opt::POST_INFO_OUTPUT]},
    {QStringList{sOptionNames[Opt::NO_POST_INFO], "no-post-info"}, tr("write no post info file for this run, whatever the config says (your --meta fields are still published in the nzb)")},
    {QStringList{sOptionNames[Opt::POST_INFO_ONLY_ON_SUCCESS], "post-info-only-on-success"}, tr("only write the post info file when the post fully succeeded (default)")},
    {QStringList{sOptionNames[Opt::NO_POST_INFO_ONLY_ON_SUCCESS], "no-post-info-only-on-success"}, tr("write the post info file even for a failed or partial post")},
    {QStringList{sOptionNames[Opt::NZB_POST_CMD], "nzb-post-cmd"}, tr("command to run at the end of each post, repeatable; replaces the ones from the config file"), sOptionNames[Opt::NZB_POST_CMD]},
    {QStringList{sOptionNames[Opt::POST_CMD_TIMEOUT], "post-cmd-timeout"}, tr("seconds before a stuck post command is killed (0: no limit)"), sOptionNames[Opt::POST_CMD_TIMEOUT]},
    {QStringList{sOptionNames[Opt::POST_CMD_FAIL_IS_ERROR], "post-cmd-fail-is-error"}, tr("a failed post command makes ngPost exit with an error")},
    {QStringList{sOptionNames[Opt::NO_POST_CMD_FAIL_IS_ERROR], "no-post-cmd-fail-is-error"}, tr("a failed post command is only reported (default)")},
    {QStringList{sOptionNames[Opt::POST_CMD_EXPOSE_PASSWORD], "post-cmd-expose-password"}, tr("put the archive password in the environment and json given to post commands")},
    {QStringList{sOptionNames[Opt::NO_POST_CMD_EXPOSE_PASSWORD], "no-post-cmd-expose-password"}, tr("keep the archive password out of them (default)")},
    {QStringList{sOptionNames[Opt::NZB_UPLOAD_URL], "nzb-upload-url"}, tr("upload the nzb to this URL (ftp, http or https)"), sOptionNames[Opt::NZB_UPLOAD_URL]},
    {QStringList{sOptionNames[Opt::NZB_UPLOAD_TIMEOUT], "nzb-upload-timeout"}, tr("seconds before a stuck nzb upload is given up (0: no limit)"), sOptionNames[Opt::NZB_UPLOAD_TIMEOUT]},
    {QStringList{sOptionNames[Opt::POST_HISTORY], "post-history"}, tr("legacy csv history file, one line appended per post"), sOptionNames[Opt::POST_HISTORY]},
    {{"f", sOptionNames[Opt::FROM]},          tr("poster email (random one if not provided)"), sOptionNames[Opt::FROM]},
    {{"a", sOptionNames[Opt::ARTICLE_SIZE]},  tr("article size (default one: %1)").arg(sDefaultArticleSize), sOptionNames[Opt::ARTICLE_SIZE]},
    {{"z", sOptionNames[Opt::MSG_ID]},        tr("msg id signature, after the @ (default one: %1)").arg(sDefaultMsgIdSignature), sOptionNames[Opt::MSG_ID]},
    {{"r", sOptionNames[Opt::NB_RETRY]},      tr("number of time we retry to an Article that failed (default: %1)").arg(NntpArticle::nbMaxTrySending()), sOptionNames[Opt::NB_RETRY]},
    {{"t", sOptionNames[Opt::THREAD]},        tr("number of Threads (the connections will be distributed amongs them)"), sOptionNames[Opt::THREAD]},
    { sOptionNames[Opt::GEN_FROM],            tr("generate a new random email for each Post (--auto or --monitor)")},


// for compression and par2 support
    { sOptionNames[Opt::TMP_DIR],             tr( "temporary folder where the compressed files and par2 will be stored"), sOptionNames[Opt::TMP_DIR]},
    { sOptionNames[Opt::RAR_PATH],            tr( "RAR absolute file path (external application)"), sOptionNames[Opt::RAR_PATH]},
    { sOptionNames[Opt::RAR_SIZE],            tr( "size in MB of the RAR volumes (0 by default meaning NO split)"), sOptionNames[Opt::RAR_SIZE]},
    { sOptionNames[Opt::RAR_MAX],             tr( "maximum number of archive volumes"), sOptionNames[Opt::RAR_MAX]},
    { sOptionNames[Opt::PAR2_PCT],            tr( "par2 redundancy percentage (0 by default meaning NO par2 generation)"), sOptionNames[Opt::PAR2_PCT]},
    { sOptionNames[Opt::PAR2_PATH],           tr( "par2 absolute file path (in case of self compilation of ngPost)"), sOptionNames[Opt::PAR2_PATH]},

    { sOptionNames[Opt::PACK],                tr( "Pack posts using config PACK definition with a subset of (COMPRESS, GEN_NAME, GEN_PASS, GEN_PAR2)")},
    { sOptionNames[Opt::AUTO_COMPRESS],       tr( "alias of --pack: enable auto-packing using the config PACK definition")},
    { sOptionNames[Opt::COMPRESS],            tr( "compress inputs using RAR or 7z")},
    { sOptionNames[Opt::GEN_PAR2],            tr( "generate par2 (to be used with --compress)")},
    { sOptionNames[Opt::RAR_NAME],            tr( "provide the RAR file name (to be used with --compress)"), sOptionNames[Opt::RAR_NAME]},
    { sOptionNames[Opt::RAR_PASS],            tr( "provide the RAR password (to be used with --compress)"), sOptionNames[Opt::RAR_PASS]},
    { sOptionNames[Opt::GEN_NAME],            tr( "generate random RAR name (to be used with --compress)")},
    { sOptionNames[Opt::GEN_PASS],            tr( "generate random RAR password (to be used with --compress)")},
    { sOptionNames[Opt::LENGTH_NAME],         tr( "length of the random RAR name (to be used with --gen_name), default: %1").arg(sDefaultLengthName), sOptionNames[Opt::LENGTH_NAME]},
    { sOptionNames[Opt::LENGTH_PASS],         tr( "length of the random RAR password (to be used with --gen_pass), default: %1").arg(sDefaultLengthPass), sOptionNames[Opt::LENGTH_PASS]},
    { sOptionNames[Opt::RAR_NO_ROOT_FOLDER],  tr( "Remove root (parent) folder when compressing Folders using RAR")},


    {{"S", sOptionNames[Opt::SERVER]},        tr("NNTP server following the format (<user>:<pass>@@@)?<host>:<port>:<nbCons>:(no)?ssl"), sOptionNames[Opt::SERVER]},
// without config file, you can provide all the parameters to connect to ONE SINGLE server
    {{"h", sOptionNames[Opt::HOST]},          tr("NNTP server hostname (or IP)"), sOptionNames[Opt::HOST]},
    {{"P", sOptionNames[Opt::PORT]},          tr("NNTP server port"), sOptionNames[Opt::PORT]},
    {{"s", sOptionNames[Opt::SSL]},           tr("use SSL")},
    {{"u", sOptionNames[Opt::USER]},          tr("NNTP server username"), sOptionNames[Opt::USER]},
    {{"p", sOptionNames[Opt::PASS]},          tr("NNTP server password"), sOptionNames[Opt::PASS]},
    {{"n", sOptionNames[Opt::CONNECTION]},    tr("number of NNTP connections"), sOptionNames[Opt::CONNECTION]},

// NFO options
    { sOptionNames[Opt::KEEP_NFO_EXTENSION],  tr("when obfuscating file names, keep the .nfo extension visible")},
    { sOptionNames[Opt::NZB_COPY_NFO],        tr("copy the .nfo from the original files next to the generated nzb")},
    { sOptionNames[Opt::AUTO_INCLUDE_NFO],    tr("auto-post: include a sibling .nfo (same name, different extension) in the same post")},

// VPN options (override the configured VPN behaviour for this run)
    { sOptionNames[Opt::VPN],                 tr("force all NNTP connections through the configured VPN (master switch ON)")},
    { sOptionNames[Opt::NO_VPN],              tr("disable VPN for this run (master switch OFF, per-server useVpn ignored too)")},
    { sOptionNames[Opt::VPN_PROFILE],         tr("select the active VPN profile by name (must already exist in the config)"), sOptionNames[Opt::VPN_PROFILE]},
    { sOptionNames[Opt::VPN_CLEANUP_UNATTRIBUTED],
      tr("remove unowned ngPost VPN resources after rechecking them (requires --yes)")},
};
// clang-format on

bool NgPost::_isVpnOverrideOption(QCommandLineOption const &option)
{
    static const QSet<QString> vpnOptionNames = {
        sOptionNames[Opt::VPN],
        sOptionNames[Opt::NO_VPN],
        sOptionNames[Opt::VPN_PROFILE],
        sOptionNames[Opt::VPN_CLEANUP_UNATTRIBUTED],
    };
    for (QString const &name : option.names())
        if (vpnOptionNames.contains(name))
            return true;
    return false;
}

const QMap<NgPost::GROUP_POLICY, QString> NgPost::sGroupPolicies = {
    {GROUP_POLICY::ALL,       "all"},
    {GROUP_POLICY::EACH_POST, "each_post"},
    {GROUP_POLICY::EACH_FILE, "each_file"}
};

#if __DEBUG__ && QT_VERSION < QT_VERSION_CHECK(5, 15, 0)
#include <QNetworkConfigurationManager>
#endif
// Predates .clang-format, which would rewrap the whole list around any edit.
// clang-format off
NgPost::NgPost(int &argc, char *argv[]):
    QObject (), CmdOrGuiApp(argc, argv),
    _cout(stdout),
    _cerr(stderr),
    _err(ERROR_CODE::NONE),
#ifdef __DEBUG__
    _debug(2),
#else
    _debug(0),
#endif
    _dispProgressBar(false),
    _dispFilesPosting(false),
    _nzbName(),
    _nbFiles(0),
    _nntpServers(),
    _obfuscateArticles(false), _obfuscateFileName(false),
    _genFrom(false), _saveFrom(false), _from(),
    _meta(), _grpList(sDefaultGroups), _nbGroups(sDefaultGroups.size()),
    _nbThreads(QThread::idealThreadCount()),
    _socketTimeOut(sDefaultSocketTimeOut), _nzbPath(sDefaultNzbPath), _nzbPathConf(sDefaultNzbPath),
    _progressbarTimer(), _refreshRate(sDefaultRefreshRate),
  #ifdef __USE_TMP_RAM__
    _storage(nullptr), _ramPath(), _ramRatio(sRamRatioMin),
  #endif
    _tmpPath(), _rarPath(), _rarArgs(), _rarSize(0), _rarMax(sDefaultRarMax), _useRarMax(false),
    _par2Pct(0), _par2Path(), _par2Args(), _par2BlockSize(0), _par2PathConfig(),
    _doCompress(false), _doPar2(false), _genName(), _genPass(),
    _lengthName(sDefaultLengthName), _lengthPass(sDefaultLengthPass),
    _rarName(), _rarPass(), _rarPassFixed(),
    _inputDir(),
    _activeJob(nullptr), _pendingJobs(), _packingJob(nullptr),
    _historyFieldSeparator(sDefaultFieldSeparator),
    _postHistoryFile(),
    // Do not create the config directory merely by constructing ngPost:
    // --help, --version and invalid syntax are inspection-only commands.
    _postDbFile(PathHelper::configDirPath() + QLatin1Char('/') + PathHelper::historyDbFileName()),
    _historyStorePasswords(true),
    _historyCrashedArticlesChecked(false),
    _historyService(nullptr),
    _autoDirs(),
    _folderMonitor(nullptr), _monitorThread(nullptr),
    _delAuto(false),
    _monitor_nzb_folders(false), _monitorExtensions(), _monitorIgnoreDir(false), _monitorSecDelayScan(1),
    _keepRar(false), _keepRarDefault(false), _packAuto(false), _packAutoKeywords(),
    _lang("en"), _translators(),
    _netMgr(), _updateChecker(nullptr), _urlNzbUpload(nullptr), _urlNzbUploadStr(),
    _doShutdownWhenDone(false), _shutdownProc(nullptr),
#if defined(Q_OS_WIN) || defined(WIN32) || defined(__MINGW64__)
    _shutdownCmd(sDefaultShutdownCmdWindows),
#elif defined(__APPLE__)|| defined(__MACH__)
    _shutdownCmd(sDefaultShutdownCmdMacOS),
#else
    _shutdownCmd(sDefaultShutdownCmdLinux),
#endif
    _removeAccentsOnNzbFileName(false),
    _autoCloseTabs(false),
    _checkForUpdates(true),
    _rarNoRootFolder(false),
    _keepNfoExtension(false),
    _copyNfoWithNzb(false),
    _autoIncludeNfo(false),
    _tryResumePostWhenConnectionLost(true),
    _waitDurationBeforeAutoResume(sDefaultResumeWaitInSec),
    _nzbPostCmd(), _postInfoTemplate(), _postInfoTemplateFromCli(false),
    _loadedConfigDir(),
    _postInfoOutput(NgPost::sDefaultPostInfoOutput), _postInfoOutputFromCli(false),
    _postInfoOnlySuccess(true),
    _noPostInfo(false),
    _postCmdTimeoutSec(0), _postCmdFailIsError(false), _postCmdExposePassword(false),
    _nzbUploadTimeoutSec(sDefaultNzbUploadTimeoutSec), _postCmdRunner(nullptr),
    _waitingForPostCmds(false), _pendingExitCode(-1),
    _pendingExitWaitsForActiveJob(false), _stdoutIsData(false),
    _stdoutRedirect(nullptr),
    _preparePacking(false),
    _groupPolicy(GROUP_POLICY::ALL),
    _nzbCheck(nullptr), _quiet(false),
    _proxySocks5(QNetworkProxy::NoProxy), _proxyUrl(),
    _vpnManager(nullptr),
    _lastPostingStartCanceled(false),
    _logFile(nullptr), _logStream(nullptr)
// clang-format on
{
    QThread::currentThread()->setObjectName(sMainThreadName);

#ifdef __USE_HMI__
    if (_hmi)
        _hmi->setWindowTitle(QString("%1_v%2").arg(sAppName).arg(sVersion));
#endif

    _par2Path = externaltool::resolve(QStringLiteral("auto")).path;
    _rarPath = externaltool::resolve(_rarTool).path;

    connect(this, &NgPost::log,   this, &NgPost::onLog,   Qt::QueuedConnection);
    connect(this, &NgPost::error, this, &NgPost::onError, Qt::QueuedConnection);

    _updateChecker = new UpdateChecker(&_netMgr, this);

    _postCmdRunner = new PostCmdRunner(_netMgr, this);
    connect(_postCmdRunner,
            &PostCmdRunner::log,
            this,
            [this](QString const &msg) { onLog(msg, true); },
            Qt::QueuedConnection);
    connect(_postCmdRunner, &PostCmdRunner::error, this, &NgPost::onError, Qt::QueuedConnection);
    // The last post command of the last post is what finally releases the exit.
    connect(_postCmdRunner,
            &PostCmdRunner::idle,
            this,
            &NgPost::maybeFinishApplication,
            Qt::QueuedConnection);

    _initVpnManager();
    _connectVpnRecoverySignals();

    _loadTanslators();
    _historyService = new PostHistoryService(_postDbFile, _historyStorePasswords, this);
    connect(_historyService, &PostHistoryService::error, this, [this](const QString &msg) {
        _error(msg);
    }, Qt::QueuedConnection);
    connect(_historyService, &PostHistoryService::prepared, this, [this](bool ok) {
        _historyCrashedArticlesChecked = ok;
    }, Qt::QueuedConnection);

#if defined(__DEBUG__) && QT_VERSION < QT_VERSION_CHECK(5, 15, 0)
    QNetworkConfigurationManager netConfMgr;
    for (const QNetworkConfiguration &conf : netConfMgr.allConfigurations()) {
        qDebug() << "net conf: " << conf.name() << ", bearerType: " << conf.bearerTypeName()
#if QT_VERSION >= QT_VERSION_CHECK(5, 9, 0)
                 << ", timeout: " << conf.connectTimeout()
#endif
                 << ", isValid: " << conf.isValid() << ", state: " << conf.state();
    }

    QNetworkConfiguration conf = netConfMgr.defaultConfiguration();
    qDebug() << "DEFAULT conf: " << conf.name() << ", bearerType: " << conf.bearerTypeName()
#if QT_VERSION >= QT_VERSION_CHECK(5, 9, 0)
             << ", timeout: " << conf.connectTimeout()
#endif
             << ", isValid: " << conf.isValid() << ", state: " << conf.state();
#endif

#if QT_VERSION < QT_VERSION_CHECK(5, 15, 0)
    connect(&_netMgr,
            &QNetworkAccessManager::networkAccessibleChanged,
            this,
            &NgPost::onNetworkAccessibleChanged);
#endif
}

void NgPost::_initVpnManager()
{
    _vpnManager    = new VpnManager(this);
    _vpnManager->setCliMode(!useHMI());
    // Best-effort sweep of any stale VPN state from a previous crashed run.
    // No-op (and no prompt) if the VPN helper hasn't been installed yet. The
    // command line sweeps once its line is checked: a refused or read-only
    // command (--help, a queue command) leaves it all as it was (lot C8a).
    if (useHMI())
        _vpnManager->runStartupStaleCleanup();
    // Phase 3 — auto-persist VPN preferences as they change so the user
    // doesn't have to click "Save Config" after every tweak.
    connect(_vpnManager, &VpnManager::configChanged,
            this, [this]() { saveConfig(); });
    // Phase 3 — mirror VPN status events into the main post log so the user
    // sees the headline tunnel events (init, connected, disconnected, failed)
    // alongside upload activity. The full openvpn/wireguard verbosity stays
    // routed only to the dedicated VPN log panel via logLine().
    connect(_vpnManager, &VpnManager::statusLine,
            this, [this](QString const &line) {
        emit log(QStringLiteral("[VPN] ") + line, true);
    });
    // Phase 3 — when the VPN reaches Connected, flush any job that was
    // parked waiting for the tunnel. On Failed, abort any waiting jobs and
    // — in CLI mode — terminate the process. The GUI keeps the queue so the
    // user can retry after fixing the VPN; in CLI there's no one to retry,
    // so hanging on a pending job is the wrong default.
    connect(_vpnManager, &VpnManager::stateChanged,
            this, [this](VpnManager::State s) {
        if (s == VpnManager::State::Connected) {
            if (_queuePaused || _cancelingAll)
                return;
            if (_activeJob) {
                if (_activeJob->resumeIfPausedFor(PostingJob::PauseReason::VpnRecovery)) {
                    _progressbarTimer.start(_refreshRate);
                }
                // A "post now" that waited for its target's tunnel goes on
                // beside the active post (review 66c.1).
                if (_queueScheduler)
                    QMetaObject::invokeMethod(_queueScheduler,
                                              &queue::QueueScheduler::reevaluate,
                                              Qt::QueuedConnection);
                return;
            }
            if (_queueScheduler)
                _queueScheduler->reevaluate(); // the head waited for the tunnel
            else
                _startNextPostingJob();
            emit postingStateChanged();
            return;
        }
        if (_activeJob
            && (s == VpnManager::State::Disabled
                || ((s == VpnManager::State::Failed
                     || s == VpnManager::State::LeaseBusy)
                    && !_vpnManager->hasActiveVpnJobs())))
            // RequestedStop and a failure before READY reset the manager's
            // count. Keep the job's local association in sync so a later user
            // retry retains it once. RecoveryExhausted deliberately keeps the
            // manager count and therefore does not enter this branch.
            _activeJob->_vpnRetained = false;
    });
}

void NgPost::_connectVpnRecoverySignals()
{
    // Blocked admission also needs CLI handling: the GUI shows a popup, but
    // there's no popup in CLI, so without this hook the binary hangs forever
    // until the parent times it out. Surface the reason and exit non-zero.
    connect(_vpnManager, &VpnManager::vpnRequiredButUnavailable,
            this, [this](VpnManager::JobBlockReason, QString const &detail) {
        if (useHMI()) return;
        while (!_pendingJobs.isEmpty())
            _discardUnstartedJob(_pendingJobs.dequeue());
        _error(tr("VPN required but unavailable: %1").arg(detail),
               ERROR_CODE::ERR_VPN);
        if (_activeJob) {
            // A second, VPN-requiring queued job can fail admission while a
            // direct job is still running. Never kill that successful work.
            // Conversely, an active VPN job whose backend became terminal has
            // to close now so its ambiguous articles are flushed as unknown.
            bool const stopForPreservation = _activeJob->_vpnRequired;
            if (stopForPreservation)
                _activeJob->pause(PostingJob::PauseReason::VpnRecovery);
            if (_activeJob->isQueueRuntime()) {
                // The queue keeps a stopped transfer for a restart.
                _requestExit(ERROR_CODE::ERR_VPN, !stopForPreservation);
                return;
            }
            _requestExit(ERROR_CODE::ERR_VPN, true);
            if (stopForPreservation)
                emit _activeJob->stopPosting();
        } else {
            _requestExit(ERROR_CODE::ERR_VPN);
        }
    });
    connect(_vpnManager, &VpnManager::vpnInterrupted,
            this, [this](VpnManager::FailureKind) {
        if (_activeJob)
            _activeJob->pause(PostingJob::PauseReason::VpnRecovery);
    });
    connect(_vpnManager, &VpnManager::manualDisconnectRequested,
            this, [this]() {
        if (_activeJob)
            _activeJob->pause(PostingJob::PauseReason::User);
    });
    connect(_vpnManager, &VpnManager::recoveryExhausted, this, [this](VpnManager::FailureKind) {
        if (!useHMI()) {
            _error(tr("VPN recovery exhausted; the post was preserved for resume."),
                   ERROR_CODE::ERR_VPN);
            while (!_pendingJobs.isEmpty())
                _discardUnstartedJob(_pendingJobs.dequeue());
        }
        if (_activeJob) {
            _activeJob->pause(PostingJob::PauseReason::VpnRecovery);
            if (!useHMI() && _activeJob->isQueueRuntime()) {
                _requestExit(ERROR_CODE::ERR_VPN); // kept for a restart by the queue
            } else if (!useHMI()) {
                // Let PostingJob close every connection and flush the unknown
                // article states before the normal no-jobs barrier exits with
                // ERR_VPN. Exiting immediately here would recreate the crash
                // window this recovery path is meant to close.
                _requestExit(ERROR_CODE::ERR_VPN, true);
                emit _activeJob->stopPosting();
            }
        } else if (!useHMI()) {
            _requestExit(ERROR_CODE::ERR_VPN);
        }
    });
}

void NgPost::_startMonitoring(const QString &folderPath)
{
    qDebug() << "Start Monitoring " << folderPath
             << " (delay scan: " << FoldersMonitorForNewFiles::sMSleep.load() << "ms)";
    _monitorThread = new QThread();
    _monitorThread->setObjectName("Monitoring");
    _folderMonitor = new FoldersMonitorForNewFiles(folderPath);
    _folderMonitor->moveToThread(_monitorThread);
    // One reported before the monitoring stopped, delivered after: not posted.
    connect(_folderMonitor,
            &FoldersMonitorForNewFiles::newFileToProcess,
            this,
            [this,
             monitor = QPointer<FoldersMonitorForNewFiles>(
                 _folderMonitor)](const QFileInfo &fileInfo, const PathIdentity &identity) {
        if (monitor)
            onNewFileArrived(fileInfo, identity);
    },
            Qt::QueuedConnection);
    _monitorThread->start();
}

void NgPost::_stopMonitoring()
{
    ++_monitorGeneration;
    if (_folderMonitor)
    {
        _folderMonitor->stopListening();
        _monitorThread->quit();
        _monitorThread->wait();
        delete _folderMonitor;
        delete _monitorThread;
        _folderMonitor = nullptr;
        _monitorThread = nullptr;
    }
}

NgPost::~NgPost()
{
#ifdef __DEBUG__
    _log("Destuction NgPost...");
#endif

    // Queue engine: monitor and runtimes before the history they write to,
    // the owner lock after it (plan_queue.md §3.6).
    if (_queueEngine) {
        _stopMonitoring();
        _stopQueueRuntimes();
    }

    if (_logStream){
        delete _logStream;
        delete _logFile;
    }

    if (_nzbCheck)
        delete _nzbCheck;

    delete _historyService;
    _historyService = nullptr;
    _releaseQueueOwner();

    _stopMonitoring();

//    _finishPosting();

    _progressbarTimer.stop();

    closeAllPostingJobs();

    if (_activeJob)
        delete _activeJob;
    qDeleteAll(_pendingJobs);

    qDeleteAll(_nntpServers);
    qDeleteAll(_retiredServers); // every connection is gone by now

    // Each ~QTranslator() takes itself off the application's list, installed
    // or not. "en" maps to nullptr, and deleting that is a no-op.
    qDeleteAll(_translators);
    _translators.clear();

    if (_urlNzbUpload)
        delete _urlNzbUpload;

#ifdef __USE_TMP_RAM__
    if (_storage)
        delete _storage;
#endif

    if (_stdoutRedirect) {
        _cout.flush();
        _cout.setDevice(nullptr);
        _stdoutRedirect->close();
        delete _stdoutRedirect;
        _stdoutRedirect = nullptr;
    }
}

void NgPost::ignoreMonitorPath(const QString &absolutePath)
{
    if (_folderMonitor)
        _folderMonitor->ignoreNextAppearance(absolutePath);
}

void NgPost::stopIgnoringMonitorPath(const QString &absolutePath)
{
    if (_folderMonitor)
        _folderMonitor->stopIgnoringMonitorPath(absolutePath);
}

int NgPost::nzbCheckExitCode() const
{
    return _nzbCheck ? _nzbCheck->exitCode() : 0;
}

int NgPost::nbMissingArticles() const
{
    return _nzbCheck->nbMissingArticles();
}

void NgPost::_finishPosting()
{
#ifdef __USE_HMI__
    if (_hmi || _dispProgressBar)
#else
    if (_dispProgressBar)
#endif
        disconnect(&_progressbarTimer, &QTimer::timeout, this, &NgPost::onRefreshprogressbarBar);

    if (_activeJob && _activeJob->hasUploaded())
    {
#ifdef __USE_HMI__
        if (_hmi || _dispProgressBar)
#else
        if (_dispProgressBar)
#endif
        {
            onRefreshprogressbarBar();
#ifdef __USE_HMI__
            if (!_hmi)
#endif
                std::cout << '\n';
        }
    }
}

QString NgPost::_historyDbPath() const
{
    // Once the queue engine holds its lock space, the history keeps that
    // database for the rest of the session, whatever POST_DB says (lot C6.2).
    return _queueLockSpace.isEmpty() ? _postDbFile : _queueLockSpace;
}

void NgPost::setHistoryStorePasswords(bool stored)
{
    _historyStorePasswords = stored;
    if (_historyService)
        _historyService->configure(_historyDbPath(), stored);
}

bool NgPost::_ensureHistoryStore()
{
    const QString dbPath = _historyDbPath();
    if (!_historyService) {
        _historyService = new PostHistoryService(dbPath, _historyStorePasswords, this);
        connect(_historyService,
                &PostHistoryService::error,
                this,
                [this](const QString &msg) { _error(msg); },
                Qt::QueuedConnection);
        connect(_historyService,
                &PostHistoryService::prepared,
                this,
                [this](bool ok) { _historyCrashedArticlesChecked = ok; },
                Qt::QueuedConnection);
    } else {
        _historyService->configure(dbPath, _historyStorePasswords);
    }

    QString err;
    if (!_historyService->initialize(&err)) {
        _error(tr("History database error: %1").arg(err), ERROR_CODE::ERR_HISTORY);
        return false;
    }
    // The queue engine normalizes only what its start acquires, never on a
    // read (lot C6.6b); the historical engine keeps its global clean-up.
    if (!_historyCrashedArticlesChecked && !_queueEngine) {
        err.clear();
        if (!_historyService->markPostCrashedArticlesUnknown(&err)) {
            _error(tr("History cleanup failed: %1").arg(err), ERROR_CODE::ERR_HISTORY);
            return false;
        }
        err.clear();
        if (!_historyService->cleanupInvalidResumePosts(&err)) {
            _error(tr("History cleanup failed: %1").arg(err), ERROR_CODE::ERR_HISTORY);
            return false;
        }
        _historyCrashedArticlesChecked = true;
    }
    return true;
}

//! Whether the command line asks for a history command rather than a post.
//! Used twice: to dispatch, and to know that no input file is required. The
//! two used to be copy pasted, and forgetting one gave "Nothing to do...".
bool NgPost::_isHistoryCommand(QCommandLineParser &parser) const
{
    static const QList<Opt> sHistoryOpts = { Opt::HISTORY,        Opt::HISTORY_SHOW,
                                             Opt::HISTORY_IMPORT_CSV, Opt::REGENERATE_NZB,
                                             Opt::EXPORT_POST_INFO,   Opt::RESUME_LIST,
                                             Opt::RESUME_CHECK,   Opt::RESUME_POST,
                                             Opt::RESUME_ALL,     Opt::RESUME_ABANDON,
                                             Opt::RESUME_PURGE };
    for (Opt opt : sHistoryOpts) {
        const QString name = sOptionNames[opt];
        // both spellings: the options are declared with an underscore name and
        // a dashed alias
        if (parser.isSet(name) || parser.isSet(QString(name).replace('_', '-')))
            return true;
    }
    return false;
}

bool NgPost::_historyCommandQueuesPosts(const QCommandLineParser &parser) const
{
    const bool dryRun = parser.isSet(sOptionNames[Opt::DRY_RUN])
        || parser.isSet(QStringLiteral("dry-run"));
    const bool resume = parser.isSet(sOptionNames[Opt::RESUME_ALL])
        || parser.isSet(QStringLiteral("resume-all"))
        || parser.isSet(sOptionNames[Opt::RESUME_POST])
        || parser.isSet(QStringLiteral("resume-post"));
    // Without --yes it is refused before anything is queued (review 68.2).
    return resume && !dryRun && parser.isSet(sOptionNames[Opt::YES]);
}

bool NgPost::_handleHistoryCommand(QCommandLineParser &parser, bool *startEventLoop)
{
    if (startEventLoop)
        *startEventLoop = false;

    const bool hasHistoryCommand = _isHistoryCommand(parser);
    if (!hasHistoryCommand)
        return false;

    if (!_ensureHistoryStore())
        return true;

    const bool jsonOutput = parser.isSet(sOptionNames[Opt::JSON]);
    const bool includePassword = parser.isSet(sOptionNames[Opt::INCLUDE_PASSWORD])
                                 || parser.isSet(QStringLiteral("include-password"));
    const bool dryRun = parser.isSet(sOptionNames[Opt::DRY_RUN])
                        || parser.isSet(QStringLiteral("dry-run"));
    const bool yes = parser.isSet(sOptionNames[Opt::YES]);

    if (parser.isSet(sOptionNames[Opt::HISTORY_IMPORT_CSV])
        || parser.isSet(QStringLiteral("history-import-csv"))) {
        QString err;
        const QString path = parser.value(sOptionNames[Opt::HISTORY_IMPORT_CSV]);
        if (!_historyService->importLegacyCsv(path, &err))
            _error(tr("History CSV import failed: %1").arg(err), ERROR_CODE::ERR_HISTORY);
        else
            _cout << tr("History CSV imported: %1").arg(path) << "\n";
        return true;
    }

    if (parser.isSet(sOptionNames[Opt::HISTORY])) {
        _printHistory(jsonOutput);
        return true;
    }

    if (parser.isSet(sOptionNames[Opt::HISTORY_SHOW])
        || parser.isSet(QStringLiteral("history-show"))) {
        _printHistoryShow(parser.value(sOptionNames[Opt::HISTORY_SHOW]).toLongLong(), includePassword);
        return true;
    }

    if (parser.isSet(sOptionNames[Opt::REGENERATE_NZB])
        || parser.isSet(QStringLiteral("regenerate-nzb"))) {
        const qint64 postId = parser.value(sOptionNames[Opt::REGENERATE_NZB]).toLongLong();
        const QString outPath = parser.isSet(sOptionNames[Opt::OUTPUT])
                                    ? parser.value(sOptionNames[Opt::OUTPUT])
                                    : QString();
        _regenerateNzbFromHistory(postId, outPath, includePassword);
        return true;
    }

    if (parser.isSet(sOptionNames[Opt::EXPORT_POST_INFO])
        || parser.isSet(QStringLiteral("export-post-info"))) {
        const qint64 postId = parser.value(sOptionNames[Opt::EXPORT_POST_INFO]).toLongLong();
        const QString outPath = parser.isSet(sOptionNames[Opt::OUTPUT])
                                    ? parser.value(sOptionNames[Opt::OUTPUT])
                                    : QString();
        const QString templatePath = postInfoTemplatePath();
        if (templatePath.isEmpty()) {
            _error(tr("No template: give one with --post_info_template, or set "
                      "POST_INFO_TEMPLATE in your configuration."),
                   ERROR_CODE::ERR_WRONG_ARG);
            return true;
        }
        _exportPostInfo(postId, templatePath, outPath, includePassword);
        return true;
    }

    if (parser.isSet(sOptionNames[Opt::RESUME_LIST])
        || parser.isSet(QStringLiteral("resume-list"))) {
        _printResumeList(jsonOutput);
        return true;
    }

    if (parser.isSet(sOptionNames[Opt::RESUME_ALL])
        || parser.isSet(QStringLiteral("resume-all"))) {
        // A real resume, confirmed: what nobody holds normalized first, then
        // selected; nothing changed for one refused (review 66a.8).
        if (!dryRun && yes)
            _normalizeLegacyPosts();
        QString err;
        const QList<PostHistoryStore::PostSummary> posts = _historyService->resumeCandidates(&err);
        if (!err.isEmpty()) {
            _error(tr("Resume query failed: %1").arg(err), ERROR_CODE::ERR_HISTORY);
            return true;
        }
        // What each can be resumed for, now: never a post asked for that this
        // engine cannot resume (C6.5d), nor one that has become impossible.
        QStringList ids;
        for (const PostHistoryStore::PostSummary &post : posts) {
            PostHistoryService::ResumeRow decision;
            QString checkErr;
            if (!_historyService->checkResume(post.id, &decision, &checkErr)
                && !checkErr.isEmpty()) {
                // Unread is not ineligible: said, and the command fails (66a.6).
                _error(tr("Post %1 could not be checked: %2").arg(post.id).arg(checkErr),
                       ERROR_CODE::ERR_HISTORY);
                continue;
            }
            const bool finalizationOnly = decision.state == QLatin1String("finalization_only");
            if (decision.state == QLatin1String("resumable")
                || decision.state == QLatin1String("partial_resumable")
                || (finalizationOnly && _queueEngine))
                ids << QString::number(post.id);
        }
        const bool started = _resumePostFromHistory(ids.join(','), dryRun, yes);
        if (startEventLoop)
            *startEventLoop = started && !dryRun && hasPostingJobs();
        return true;
    }

    if (parser.isSet(sOptionNames[Opt::RESUME_CHECK])
        || parser.isSet(QStringLiteral("resume-check"))) {
        _printResumeCheck(parser.value(sOptionNames[Opt::RESUME_CHECK]).toLongLong());
        return true;
    }

    if (parser.isSet(sOptionNames[Opt::RESUME_POST])
        || parser.isSet(QStringLiteral("resume-post"))) {
        if (!dryRun && yes)
            _normalizeLegacyPosts();
        const bool started = _resumePostFromHistory(parser.value(sOptionNames[Opt::RESUME_POST]), dryRun, yes);
        if (startEventLoop)
            *startEventLoop = started && !dryRun && hasPostingJobs();
        return true;
    }

    if (parser.isSet(sOptionNames[Opt::RESUME_ABANDON])
        || parser.isSet(QStringLiteral("resume-abandon"))) {
        if (!yes) {
            _error(tr("Confirmation required. Re-run with --yes to abandon resume data."),
                   ERROR_CODE::ERR_HISTORY);
            return true;
        }
        QString err;
        const qint64 postId = parser.value(sOptionNames[Opt::RESUME_ABANDON]).toLongLong();
        if (!_historyService->setPostAbandoned(postId, &err))
            _error(tr("Could not abandon post %1: %2").arg(postId).arg(err), ERROR_CODE::ERR_HISTORY);
        else
            _cout << tr("Post %1 marked as abandoned").arg(postId) << "\n";
        return true;
    }

    if (parser.isSet(sOptionNames[Opt::RESUME_PURGE])
        || parser.isSet(QStringLiteral("resume-purge"))) {
        if (!yes) {
            _error(tr("Confirmation required. Re-run with --yes to purge resume data."),
                   ERROR_CODE::ERR_HISTORY);
            return true;
        }
        QString err;
        const qint64 postId = parser.value(sOptionNames[Opt::RESUME_PURGE]).toLongLong();
        if (!_historyService->purgeResumeData(postId, &err))
            _error(tr("Could not purge resume data for post %1: %2").arg(postId).arg(err), ERROR_CODE::ERR_HISTORY);
        else
            _cout << tr("Resume data purged for post %1").arg(postId) << "\n";
        return true;
    }

    return true;
}

void NgPost::_printHistory(bool jsonOutput)
{
    QString err;
    const QList<PostHistoryStore::PostSummary> posts =
        _historyService->listPosts(PostHistoryStore::ListFilter(), &err);
    if (!err.isEmpty()) {
        _error(tr("History query failed: %1").arg(err), ERROR_CODE::ERR_HISTORY);
        return;
    }
    if (jsonOutput) {
        QJsonArray arr;
        for (const PostHistoryStore::PostSummary &p : posts) {
            QJsonObject obj;
            obj["id"] = static_cast<qint64>(p.id);
            obj["name"] = p.nzbName;
            obj["status"] = p.status;
            obj["groups"] = p.groups;
            obj["created_at"] = p.createdAt;
            obj["has_password"] = p.hasPassword;
            obj["password_stored"] = p.passwordStored;
            arr.append(obj);
        }
        // _cout is redirected to stderr while stdout carries machine data.
        QTextStream out(stdout);
        out << QJsonDocument(arr).toJson(QJsonDocument::Compact) << "\n";
        out.flush();
        return;
    }
    _cout << "id\tstatus\tcreated\tname\tgroups\tpassword\n";
    for (const PostHistoryStore::PostSummary &p : posts)
        _cout << p.id << "\t" << p.status << "\t" << p.createdAt << "\t"
              << p.nzbName << "\t" << p.groups << "\t"
              << (p.hasPassword ? (p.passwordStored ? "***" : "not stored") : "") << "\n";
}

void NgPost::_printHistoryShow(qint64 postId, bool includePassword)
{
    PostHistoryStore::PostDetails details;
    QString err;
    if (!_historyService->loadPostDetails(postId, &details, &err)) {
        _error(tr("History post %1 not found: %2").arg(postId).arg(err), ERROR_CODE::ERR_HISTORY);
        return;
    }
    _cout << "Post #" << details.post.id << "\n"
          << "name: " << details.post.nzbName << "\n"
          << "status: " << details.post.status << "\n"
          << "created: " << details.post.createdAt << "\n"
          << "groups: " << details.post.groups << "\n"
          << "nzb: " << details.nzbPath << "\n"
          << "archive: " << details.rarName << "\n"
          << "password: "
          << (includePassword ? details.rarPass : (details.post.hasPassword ? "***" : ""))
          << "\n"
          << "files: " << details.files.size() << "\n";
    for (const PostHistoryStore::FileSummary &file : details.files)
        _cout << "  [" << file.ordinal << "] " << file.status << " "
              << file.postedName << " articles=" << file.totalArticles << "\n";
}

//! A post a newer ngPost left (posts.min_schema) is never regenerated or
//! exported here, nor is a file written where such a post holds its place.
bool NgPost::_newerHistoryAllows(qint64 postId, const QString &outPath, QString *error)
{
    return _historyService->refuseForeignPost(postId, error)
        && (outPath.isEmpty() || _placeFreeOfNewer(outPath, error));
}

//! No post a newer ngPost left holds @p path, the file written there.
bool NgPost::_placeFreeOfNewer(const QString &path, QString *error)
{
    const std::optional<qint64> held = _historyService->placeHeldByNewer(path, false, false, error);
    if (held && *held && error)
        *error = tr("%1 is reserved by post %2, managed by a newer ngPost").arg(path).arg(*held);
    return held && !*held;
}

//! The same for the file an export of @p data to @p outPath writes, its name
//! expanded. A pattern naming no file fails in renderToFile(), with why.
bool NgPost::_exportPlaceFree(const QString &outPath, const PostInfoData &data, QString *error)
{
    QString destination;
    QString unnamed;
    return !PostInfoTemplate::destinationPath(outPath, data, QString(), &destination, &unnamed)
        || _placeFreeOfNewer(destination, error);
}

bool NgPost::_regenerateNzbFromHistory(qint64 postId, const QString &outPath, bool includePassword)
{
    QStringList warnings;
    QString err;
    bool ok = false;
    if (!_newerHistoryAllows(postId, outPath, &err)) {
        _error(tr("Could not regenerate NZB: %1").arg(err), ERROR_CODE::ERR_HISTORY);
        return false;
    }
    if (!outPath.isEmpty() && (!_postDbFile.isEmpty() || !_postHistoryFile.isEmpty())) {
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
        constexpr Qt::CaseSensitivity pathCase = Qt::CaseInsensitive;
#else
        constexpr Qt::CaseSensitivity pathCase = Qt::CaseSensitive;
#endif
        auto normalized = [](const QString &path) {
            const QFileInfo info(path);
            const QString canonical = info.canonicalFilePath();
            return canonical.isEmpty() ? info.absoluteFilePath() : canonical;
        };
        const QString destination = normalized(outPath);
        QStringList historyFiles;
        if (!_postDbFile.isEmpty())
            historyFiles << _postDbFile << (_postDbFile + QStringLiteral("-wal"))
                         << (_postDbFile + QStringLiteral("-shm"));
        if (!_postHistoryFile.isEmpty())
            historyFiles << _postHistoryFile;
        for (const QString &historyFile : historyFiles) {
            if (destination.compare(normalized(historyFile), pathCase) == 0) {
                _error(tr("Refusing to overwrite the post history: %1").arg(outPath),
                       ERROR_CODE::ERR_HISTORY);
                return false;
            }
        }
    }
    if (outPath.isEmpty()) {
        QTextStream out(stdout);
        ok = _historyService->regenerateNzb(postId, out, includePassword, &warnings, &err);
        out.flush();
    } else {
        ok = _historyService->regenerateNzbToFile(postId, outPath, includePassword, &warnings, &err);
        if (ok)
            _cout << tr("NZB written: %1").arg(outPath) << "\n";
    }
    if (!ok) {
        _error(tr("Could not regenerate NZB: %1").arg(err), ERROR_CODE::ERR_HISTORY);
        return false;
    }
    for (const QString &warning : warnings)
        _cerr << tr("Warning: %1").arg(warning) << "\n";
    return true;
}

void NgPost::_printResumeList(bool jsonOutput)
{
    QString err;
    const QList<PostHistoryStore::PostSummary> posts = _historyService->resumeCandidates(&err);
    if (!err.isEmpty()) {
        _error(tr("Resume query failed: %1").arg(err), ERROR_CODE::ERR_HISTORY);
        return;
    }
    if (jsonOutput) {
        QJsonArray arr;
        for (const PostHistoryStore::PostSummary &p : posts) {
            PostHistoryService::ResumeRow d;
            QString checkErr;
            if (!_historyService->checkResume(p.id, &d, &checkErr))
                continue;
            QJsonObject obj;
            obj["id"] = static_cast<qint64>(p.id);
            obj["name"] = p.nzbName;
            obj["status"] = p.status;
            obj["state"] = d.state;
            obj["reason"] = d.reason;
            obj["posted"] = d.postedArticles;
            obj["pending"] = d.pendingArticles;
            obj["failed"] = d.failedArticles;
            obj["unknown"] = d.unknownArticles;
            arr.append(obj);
        }
        QTextStream out(stdout);
        out << QJsonDocument(arr).toJson(QJsonDocument::Compact) << "\n";
        out.flush();
        return;
    }
    _cout << "id\tstate\tposted\tpending\tfailed\tunknown\tname\treason\n";
    for (const PostHistoryStore::PostSummary &p : posts) {
        PostHistoryService::ResumeRow d;
        QString checkErr;
        if (!_historyService->checkResume(p.id, &d, &checkErr))
            continue;
        _cout << p.id << "\t" << d.state << "\t"
              << d.postedArticles << "\t" << d.pendingArticles << "\t"
              << d.failedArticles << "\t" << d.unknownArticles << "\t"
              << p.nzbName << "\t" << d.reason << "\n";
    }
}

void NgPost::_printResumeCheck(qint64 postId)
{
    PostHistoryService::ResumeRow d;
    QString err;
    _historyService->checkResume(postId, &d, &err);
    if (d.state.isEmpty())
        d.state = QStringLiteral("not_resumable");
    _cout << "post_id: " << postId << "\n"
          << "state: " << d.state << "\n"
          << "reason: " << d.reason << "\n"
          << "posted: " << d.postedArticles << "\n"
          << "pending: " << d.pendingArticles << "\n"
          << "failed: " << d.failedArticles << "\n"
          << "unknown: " << d.unknownArticles << "\n";
}

bool NgPost::_resumePostFromHistory(const QString &ids, bool dryRun, bool assumeYes)
{
    if (!dryRun && !assumeYes) {
        _error(tr("Confirmation required. Re-run with --yes to resume posting."),
               ERROR_CODE::ERR_HISTORY);
        return false;
    }

    bool scheduled = false;
    for (const QString &idText : ids.split(',', Qt::SkipEmptyParts)) {
        const qint64 postId = idText.trimmed().toLongLong();
        if (!postId)
            continue;

        PostHistoryService::ResumeRow decision;
        QString err;
        _historyService->checkResume(postId, &decision, &err);
        if (decision.state.isEmpty())
            decision.state = QStringLiteral("not_resumable");

        _cout << "post_id: " << postId << "\n"
              << "state: " << decision.state << "\n"
              << "reason: " << decision.reason << "\n"
              << "posted: " << decision.postedArticles << "\n"
              << "pending: " << decision.pendingArticles << "\n"
              << "failed: " << decision.failedArticles << "\n"
              << "unknown: " << decision.unknownArticles << "\n";

        // Only its finalization left: the queue engine's alone (lot C6.5).
        const bool finalizationOnly = decision.state == QStringLiteral("finalization_only");
        if (decision.state == QStringLiteral("not_resumable")
            || (finalizationOnly && !_queueEngine)) {
            _error(tr("Post %1 cannot be resumed: %2")
                       .arg(postId)
                       .arg(finalizationOnly ? tr("nothing remains to resume") : decision.reason),
                   ERROR_CODE::ERR_HISTORY);
            continue;
        }
        if (dryRun)
            continue;

        PostHistoryStore::PostDetails details;
        if (!_historyService->loadPostDetails(postId, &details, &err)) {
            _error(tr("Could not load history post %1: %2").arg(postId).arg(err),
                   ERROR_CODE::ERR_HISTORY);
            continue;
        }
        if (finalizationOnly) {
            scheduled = admitFinalizationOnly(postId,
                                              details,
                                              _historyNzbPath(details),
                                              _historyGroups(details))
                            .accepted
                || scheduled;
            continue;
        }

        const ResumePlanner::JobPlan resumePlan = ResumePlanner::buildJobPlan(details);
        for (const QString &source : resumePlan.unavailableSources) {
            _error(tr("Source missing or changed for post %1: %2").arg(postId).arg(source),
                   ERROR_CODE::ERR_HISTORY);
        }
        if (!resumePlan.unavailableSources.isEmpty())
            continue;

        if (resumePlan.files.isEmpty()) {
            _cout << tr("Post %1 has no article left to resume").arg(postId) << "\n";
            continue;
        }

        QString nzbPath = details.nzbPath;
        if (nzbPath.isEmpty()) {
            nzbPath = _nzbPath + QDir::separator() + details.post.nzbName;
            if (!nzbPath.endsWith(QStringLiteral(".nzb")))
                nzbPath += QStringLiteral(".nzb");
        }
        QList<QString> groups = details.post.groups.split(',', Qt::SkipEmptyParts);
        if (groups.isEmpty())
            groups = getPostingGroups();

        // Queued, its unstored secret only from what provably is its own (lot
        // C5.10), never from whatever NZB sits at its path.
        const PostingJobOptions options = _queueEngine
            ? ResumePlanner::queuedJobOptions(_baseJobOptions(),
                                              details,
                                              nzbPath,
                                              groups,
                                              resumePlan,
                                              from(),
                                              _secretFiles(postId))
            : ResumePlanner::jobOptions(_baseJobOptions(),
                                        details,
                                        nzbPath,
                                        groups,
                                        resumePlan,
                                        from());
        if (_queueEngine) {
            if (!admitResume(postId, options, queue::Origin::Resume).accepted)
                continue;
        } else
            startPostingJob(new PostingJob(this, options));
        scheduled = true;
    }
    return scheduled;
}

QString NgPost::_historyNzbPath(const PostHistoryStore::PostDetails &details) const
{
    QString nzbPath = details.nzbPath;
    if (nzbPath.isEmpty()) {
        nzbPath = _nzbPath + QDir::separator() + details.post.nzbName;
        if (!nzbPath.endsWith(QStringLiteral(".nzb")))
            nzbPath += QStringLiteral(".nzb");
    }
    return nzbPath;
}

QList<QString> NgPost::_historyGroups(const PostHistoryStore::PostDetails &details) const
{
    QList<QString> groups = details.post.groups.split(',', Qt::SkipEmptyParts);
    return groups.isEmpty() ? getPostingGroups() : groups;
}

bool NgPost::resumePostGui(qint64 postId, PostingWidget *widget, QString *error)
{
    if (!_ensureHistoryStore()) {
        if (error)
            *error = tr("history store is not available");
        return false;
    }

    PostHistoryService::ResumeRow decision;
    QString err;
    _historyService->checkResume(postId, &decision, &err);
    // Only its finalization left: the queue engine's alone (lot C6.5).
    const bool finalizationOnly = decision.state == QStringLiteral("finalization_only");
    if (decision.state.isEmpty() || decision.state == QStringLiteral("not_resumable")
        || (finalizationOnly && !_queueEngine)) {
        if (error)
            *error = finalizationOnly       ? tr("nothing remains to resume")
                : decision.reason.isEmpty() ? err
                                            : decision.reason;
        return false;
    }

    PostHistoryStore::PostDetails details;
    if (!_historyService->loadPostDetails(postId, &details, &err)) {
        if (error)
            *error = err;
        return false;
    }
    if (finalizationOnly) {
        const QueueAdmission admission = admitFinalizationOnly(postId,
                                                               details,
                                                               _historyNzbPath(details),
                                                               _historyGroups(details),
                                                               widget);
        if (!admission.accepted && error)
            *error = admission.error;
#ifdef __USE_HMI__
        if (admission.accepted && widget)
            widget->attachQueuedResume(admission.postId, _historyNzbPath(details), {});
#endif
        return admission.accepted;
    }

    const ResumePlanner::JobPlan resumePlan = ResumePlanner::buildJobPlan(details);
    if (!resumePlan.unavailableSources.isEmpty()) {
        if (error)
            *error = tr("source files are missing or changed");
        return false;
    }
    if (resumePlan.files.isEmpty()) {
        if (error)
            *error = tr("no source file remains available to resume");
        return false;
    }

    QString nzbPath = details.nzbPath;
    if (nzbPath.isEmpty()) {
        nzbPath = _nzbPath + QDir::separator() + details.post.nzbName;
        if (!nzbPath.endsWith(QStringLiteral(".nzb")))
            nzbPath += QStringLiteral(".nzb");
    }
    QList<QString> groups = details.post.groups.split(',', Qt::SkipEmptyParts);
    if (groups.isEmpty())
        groups = getPostingGroups();

    if (_queueEngine) {
        // Its unstored secret only from what provably is its own, as at its
        // activation (lot C5.10): never from whatever NZB sits at its path.
        const QueueAdmission admission = admitResume(
            postId,
            ResumePlanner::queuedJobOptions(_baseJobOptions(),
                                            details,
                                            nzbPath,
                                            groups,
                                            resumePlan,
                                            from(),
                                            _secretFiles(postId)),
            queue::Origin::Resume,
            widget);
        if (!admission.accepted) {
            if (error)
                *error = admission.error;
            return false;
        }
#ifdef __USE_HMI__
        if (widget)
            widget->attachQueuedResume(admission.postId, nzbPath, resumePlan.files);
#endif
        return true;
    }

    PostingJob *job = new PostingJob(
        this,
        ResumePlanner::jobOptions(_baseJobOptions(), details, nzbPath, groups, resumePlan, from()),
        widget);
#ifdef __USE_HMI__
    const bool hasStarted = startPostingJob(job);
    if (lastPostingStartCanceled()) {
        if (error)
            *error = tr("Posting canceled by user.");
        return false;
    }
    if (widget)
        widget->attachResumeJob(job, resumePlan.files, hasStarted);
#else
    startPostingJob(job);
#endif
    return true;
}

bool NgPost::regenerateNzbGui(qint64 postId, const QString &outPath, bool includePassword)
{
    if (!_ensureHistoryStore())
        return false;
    return _regenerateNzbFromHistory(postId, outPath, includePassword);
}

//! What an exported record sheet must never overwrite: the model it is made
//! from, the nzb of that post, and the source it was made of.
QStringList NgPost::_exportProtectedPaths(const PostHistoryStore::PostInfoRecord &record,
                                          const QString &templatePath) const
{
    QStringList paths{ templatePath, record.nzbPath, record.info.sourcePath };
    paths << record.filePaths;
    if (!_postDbFile.isEmpty())
        paths << _postDbFile << (_postDbFile + QStringLiteral("-wal"))
              << (_postDbFile + QStringLiteral("-shm"));
    if (!_postHistoryFile.isEmpty())
        paths << _postHistoryFile;
    paths.removeAll(QString());
    paths.removeDuplicates();
    return paths;
}

//! Shared by the GUI and the command line. \a outPath empty means stdout, so
//! only the record sheet goes there: everything else is a diagnostic and
//! belongs on stderr.
bool NgPost::_exportPostInfo(qint64 postId,
                             const QString &templatePath,
                             const QString &outPath,
                             bool includePassword)
{
    if (!_ensureHistoryStore())
        return false;

    PostHistoryStore::PostInfoRecord record;
    QString err;
    if (!_newerHistoryAllows(postId, QString(), &err)) {
        _error(tr("Could not export post %1: %2").arg(postId).arg(err), ERROR_CODE::ERR_HISTORY);
        return false;
    }
    if (!_historyService->loadPostInfoRecord(postId, &record, &err)) {
        _error(tr("Could not load post %1: %2").arg(postId).arg(err), ERROR_CODE::ERR_HISTORY);
        return false;
    }

    PostInfoData data = record.toPostInfoData();
    if (!includePassword)
        data.rarPass.clear();
    if (!outPath.isEmpty() && !_exportPlaceFree(outPath, data, &err)) {
        _error(tr("Could not export post %1: %2").arg(postId).arg(err), ERROR_CODE::ERR_HISTORY);
        return false;
    }

    if (data.partial) {
        _cerr << tr("Warning: post %1 was made before ngPost recorded these facts; "
                    "the par2 percentage, the source name and the metadata are empty.")
                     .arg(postId)
              << "\n"
              << MB_FLUSH;
    }

    if (outPath.isEmpty()) {
        // stdout is another destination for the exact same record sheet, not a
        // shortcut around the model pipeline: comments/directives disappear and
        // JSON/XML values receive the same escaping as file output.
        const PostInfoTemplate::RenderResult rendered =
            PostInfoTemplate::renderTemplateFile(templatePath, data);
        for (const QString &warning : rendered.warnings)
            _cerr << tr("Warning: %1").arg(warning) << "\n" << MB_FLUSH;
        if (!rendered.ok) {
            _error(rendered.error, ERROR_CODE::ERR_WRONG_ARG);
            return false;
        }
        // Named explicitly: _cout may have been pointed at stderr precisely so
        // that this is the only thing standing on stdout.
        QTextStream out(stdout);
        out << rendered.text << MB_FLUSH;
        return true;
    }

    const PostInfoTemplate::Result result =
        PostInfoTemplate::renderToFile(templatePath,
                                       outPath,
                                       data,
                                       _exportProtectedPaths(record, templatePath));
    for (const QString &warning : result.warnings)
        _cerr << tr("Warning: %1").arg(warning) << "\n" << MB_FLUSH;
    if (!result.ok) {
        _error(result.error, ERROR_CODE::ERR_WRONG_ARG);
        return false;
    }
    _cerr << tr("Post info file written: %1").arg(result.outPath) << "\n" << MB_FLUSH;
    return true;
}

bool NgPost::exportPostInfoGui(qint64 postId,
                               const QString &templatePath,
                               const QString &outPath,
                               bool includePassword,
                               QString *error,
                               bool *incomplete,
                               QStringList *warnings)
{
    if (!_ensureHistoryStore())
        return false;

    PostHistoryStore::PostInfoRecord record;
    QString err;
    if (!_newerHistoryAllows(postId, QString(), &err)
        || !_historyService->loadPostInfoRecord(postId, &record, &err)) {
        if (error)
            *error = err;
        return false;
    }

    PostInfoData data = record.toPostInfoData();
    if (!includePassword)
        data.rarPass.clear();
    if (!_exportPlaceFree(outPath, data, &err)) {
        if (error)
            *error = err;
        return false;
    }
    if (incomplete)
        *incomplete = data.partial;

    const PostInfoTemplate::Result result =
        PostInfoTemplate::renderToFile(templatePath,
                                       outPath,
                                       data,
                                       _exportProtectedPaths(record, templatePath));
    // Warnings matter even when it worked: the permissions of a file holding
    // the password are told this way.
    if (warnings)
        *warnings = result.warnings;
    if (!result.ok && error)
        *error = result.error;
    return result.ok;
}

void NgPost::updateGroups(const QString &groups)
{
    _grpList.clear();
    for (const QString &grp : groups.split(","))
        _grpList << grp;
    _nbGroups = _grpList.size();
}


#ifdef __USE_HMI__
int NgPost::startHMI()
{
    // A failed adoption is deliberately retried on the next launch. Do not
    // continue far enough to create a default history database in the target:
    // that would make the next launch classify the target as configured and
    // permanently hide the older configuration which failed to migrate.
    const PathHelper::ConfigDirMigrationResult &migration =
        PathHelper::configDirMigrationResult();
    if (migration.status == PathHelper::ConfigDirMigrationStatus::Failed) {
        _reportConfigDirMigration();
        _error(tr("Configuration-folder adoption failed; ngPost stopped before using the new folder so it can retry safely next time."),
               ERROR_CODE::ERR_CONF_FILE);
        return static_cast<int>(ERROR_CODE::ERR_CONF_FILE);
    }

    QString err = parseDefaultConfig();
    if (!err.isEmpty()) {
        _reportConfigDirMigration();
        _error(err, ERROR_CODE::ERR_CONF_FILE);
        return static_cast<int>(ERROR_CODE::ERR_CONF_FILE);
    }
    // Before anything opens the history: one an older ngPost wrote is only
    // upgraded with the user's word, and ngPost closes without it.
    changeLanguage(_lang);
    if (!_askHistoryUpgrade())
        return 0;
    // The history service is constructed before ngPost.conf is parsed. Apply
    // POST_DB now, then queue crash cleanup before MainWindow queues its first
    // snapshot. Both operations run in FIFO order on the history worker, so a
    // large database never blocks the GUI thread during startup.
    if (_historyService) {
        _historyService->configure(_historyDbPath(), _historyStorePasswords);
        if (!_queueEngine)
            _historyService->prepareForUse();
    }
    // The queue engine: what an earlier session left is taken over, normalized
    // and rebuilt before the first History snapshot (lot C6.6b).
    _restorePersistedQueue(true);
    _reportConfigDirMigration();

    if (_from.empty())
            _from = randomStdFrom();
#ifdef __DEBUG__
    _dumpParams();
#endif
    _hmi->init(this);
    _hmi->show();
    changeLanguage(_lang); // reforce lang set up...

    connect(_updateChecker, &UpdateChecker::newVersionAvailable,
            _hmi,           &MainWindow::onNewVersionAvailable);
    // In the log pane only when debugging: an offline start is not worth a line.
    connect(_updateChecker, &UpdateChecker::checkFailed, this, [this](const QString &reason) {
        if (debugMode())
            _log(tr("Update check failed: %1").arg(reason));
    });

    // run after parseDefaultConfig so CHECK_FOR_UPDATES is loaded
    QTimer::singleShot(0, this, [this] {
        if (_firstStart)
            _hmi->welcome();
        checkForNewVersion();
    });

    return _app->exec();
}
#endif


void NgPost::onLog(const QString &msg, bool newline)
{
    _log(msg, newline);
}

void NgPost::onConnectionRetry(const QString &server, const QString &detail)
{
    if (debugMode()) {
        _log(detail);
        return;
    }
    if (_connectionRetries.isEmpty())
        QTimer::singleShot(1000, this, &NgPost::flushConnectionRetries);
    ++_connectionRetries[server];
}

void NgPost::flushConnectionRetries()
{
    const auto retries = _connectionRetries;
    _connectionRetries.clear();
    for (auto it = retries.cbegin(); it != retries.cend(); ++it)
        _log(tr("%1: %2 connection interruption(s); automatic reconnection attempted. See Debug "
                "for details.")
                 .arg(it.key())
                 .arg(it.value()));
}

void NgPost::onError(const QString &msg)
{
    // Worker diagnostics are intentionally generic.  They may arrive after a
    // typed terminal decision (for example ERR_VPN followed by the final
    // unknown-article flush); never let that queued diagnostic erase the
    // actionable CLI exit code.
    if (_err == ERROR_CODE::NONE)
        _err = ERROR_CODE::COMPLETED_WITH_ERRORS;
    _error(msg);
}


void NgPost::onErrorConnecting(const QString &err)
{
    if (_err == ERROR_CODE::NONE)
        _err = ERROR_CODE::COMPLETED_WITH_ERRORS;
    _error(err);
}


void NgPost::onRefreshprogressbarBar()
{
    if (_activeJob && _activeJob->isPaused())
        return;

    uint nbArticlesUploaded = 0,  nbArticlesTotal = 0;
    QString avgSpeed("0 B/s");
#ifdef __COMPUTE_IMMEDIATE_SPEED__
    QString immediateSpeed("0 B/s");
#endif
    if (_activeJob)
    {
        nbArticlesTotal = _activeJob->nbArticlesOfPost();
        nbArticlesUploaded = _activeJob->nbArticlesDone();
        avgSpeed           = _activeJob->avgSpeed();
#ifdef __COMPUTE_IMMEDIATE_SPEED__
        immediateSpeed     = _activeJob->immediateSpeed();
#endif
    }
#ifdef __USE_HMI__
    if (_hmi)
#ifdef __COMPUTE_IMMEDIATE_SPEED__
        _hmi->updateProgressBar(nbArticlesTotal, nbArticlesUploaded, avgSpeed, immediateSpeed);
#else
        _hmi->updateProgressBar(nbArticlesTotal, nbArticlesUploaded, avgSpeed);
#endif
    else
#endif
    {
        float progressbar = static_cast<float>(nbArticlesUploaded);
        progressbar /= nbArticlesTotal;

//        qDebug() << "[NgPost::onRefreshprogressbarBar] uploaded: " << nbArticlesUploaded
//                 << " / " << nbArticlesTotal
//                 << " => progressbar: " << progressbar << "\n";

        std::cout << "\r[";
        int pos = static_cast<int>(std::floor(progressbar * sprogressbarBarWidth));
        for (int i = 0; i < sprogressbarBarWidth; ++i) {
            if (i < pos) std::cout << "=";
            else if (i == pos) std::cout << ">";
            else std::cout << " ";
        }
        std::cout << "] " << int(progressbar * 100) << " %"
                  << " (" << nbArticlesUploaded << " / " << nbArticlesTotal << ")"
                  << " avg. speed: " << avgSpeed.toStdString();
        std::cout.flush();
    }
    if (nbArticlesUploaded < nbArticlesTotal)
        _progressbarTimer.start(_refreshRate);
}

void NgPost::onNewFileToProcess(const QFileInfo &fileInfo)
{
    onNewFileArrived(fileInfo, PathIdentity::of(fileInfo.absoluteFilePath()));
}

void NgPost::onNewFileArrived(const QFileInfo &fileInfo, const PathIdentity &identity)
{
    if (fileInfo.isDir())
    {
        if (_monitorIgnoreDir)
        {
            if (_debug)
                _log(tr("MONITOR_IGNORE_DIR ON => Ignoring new incoming folder %1").arg(fileInfo.absoluteFilePath()));
            return;
        }
    }
    else if (!_monitorExtensions.isEmpty() && !_monitorExtensions.contains(fileInfo.suffix()))
    {
#ifdef __DEBUG__
        qDebug() << "MONITOR_EXTENSIONS ON => Ignoring new incoming file: " << fileInfo.absoluteFilePath()
                 << ", _monitorExtensions: " << _monitorExtensions
                 << ", size: " << _monitorExtensions.size()
                 << ", suffix: " << fileInfo.suffix();
#endif
        if (_debug)
            _log(tr("MONITOR_EXTENSIONS ON => Ignoring new incoming file %1").arg(fileInfo.absoluteFilePath()));
        return;
    }

#ifdef __USE_HMI__
    if (_hmi)
        _delAuto = _hmi->autoWidget()->deleteFilesOncePosted();
#endif

    if (_isOfTheHistory(fileInfo))
        return;
    // AUTO_INCLUDE_NFO: a .nfo bundled with a sibling must not be listed/posted on its own
    if (_autoIsBundledNfo(fileInfo))
    {
        if (_debug)
            _log(tr("AUTO_INCLUDE_NFO ON => %1 will be bundled with its sibling, not posted alone")
                     .arg(fileInfo.absoluteFilePath()));
        return;
    }

    const quint64 arrival = ++_arrivals;
#ifdef __USE_HMI__
    if (_hmi)
        _hmi->autoWidget()->newFileToProcess(fileInfo, arrival);
#endif
    _log(tr("Processing new incoming file: %1").arg(fileInfo.absoluteFilePath()));
    _post(fileInfo,
          _monitor_nzb_folders ? QDir(fileInfo.absolutePath()).dirName() : QString(),
          arrival,
          identity);
}

#include <QTranslator>
void NgPost::_loadTanslators()
{
    QDir dir(sTranslationPath);
    for (const QFileInfo &qmFile : dir.entryInfoList(QStringList("ngPost_*.qm")))
    {
        QTranslator *translator = new QTranslator();
        QString lang = qmFile.completeBaseName(); // ngPost_en
        lang.remove(0, lang.indexOf('_') + 1); // en

        if (translator->load(qmFile.absoluteFilePath()))
            _translators.insert(lang, translator);
        else
        {
            if (lang == "en")
                _translators.insert(lang, nullptr);
            else
                _cerr << tr("error loading translator %1").arg(qmFile.absoluteFilePath()) << "\n" << MB_FLUSH;
            delete translator;
        }
    }
#ifdef __DEBUG__
    qDebug() << "available translators: " << _translators.keys().join(", ");
#endif
    if (_lang != "en"){
        if (_translators.contains(_lang))
            _app->installTranslator(_translators[_lang]);
        else
        {
            _cerr << tr("ERROR: couldn't find translator for lang %1").arg(_lang) << "\n" << MB_FLUSH;
            _lang = "en";
        }
    }
}

void NgPost::changeLanguage(const QString &lang)
{
    _app->removeTranslator(_translators[_lang]);
    _lang = lang;

    if (_translators[_lang])
        _app->installTranslator(_translators[_lang]);
}

void NgPost::checkForNewVersion()
{
    if (!_checkForUpdates)
        return;
    // Every GUI start, asynchronously. A daily cadence missed any release
    // published after the last check, and forgot the one it had announced on
    // the next start. GitHub's anonymous quota is per client IP, not per app.
    _updateChecker->checkLatestRelease();
}

bool NgPost::checkSupportSSL()
{
    if (!PostingJob::supportsSsl())
    {
        _log(tr("SSL issue on your system..."));
        _log(PostingJob::sslSupportInfo());
        return false;
    }
    return true;
}

void NgPost::reportNzbCheckSslUnavailable()
{
    if (_nzbCheck)
        _nzbCheck->reportUnusable(tr("SSL support is unavailable"));
}

void NgPost::reportNothingSentWithoutSsl()
{
    _endLeftRun();
    if (_err == ERROR_CODE::NONE)
        _err = ERROR_CODE::COMPLETED_WITH_ERRORS;
}

bool NgPost::doNzbPostCMD(PostingJob *job)
{
    if (!_postCmdRunner)
        return false;

    PostCmdRunner::Settings settings;
    settings.cmdTimeoutSec    = _postCmdTimeoutSec;
    settings.uploadTimeoutSec = _nzbUploadTimeoutSec;
    settings.failIsError      = _postCmdFailIsError;
    settings.exposeSecrets    = _postCmdExposePassword;
    _postCmdRunner->setSettings(settings);

    // A copy of everything the commands may need: the job is deleted long
    // before they are done.
    _postCmdRunner->enqueue(job->postInfoData(),
                            _nzbPostCmd,
                            _urlNzbUpload ? *_urlNzbUpload : QUrl(),
                            job->isQueueRuntime() ? job->executionContext().runId : QString());
    return true; // reported by PostCmdRunner::taskFinished, even when empty
}

//! The only place allowed to end the run. It waits for the posts, for the
//! commands that follow them and for the nzb uploads, because quitting or
//! powering off in the middle of those used to kill them silently.
//! A fatal error asked us to stop. Only one thing may still delay it: post
//! commands of posts that already went out. Killing those would throw away
//! work that succeeded, just because a later job could not start.
void NgPost::_requestExit(ERROR_CODE code, bool waitForActiveJob)
{
    _pendingExitCode = static_cast<int>(code);
    _pendingExitWaitsForActiveJob = _pendingExitWaitsForActiveJob || waitForActiveJob;
    // Queue engine: what runs is kept for a restart, not cut by the exit; a
    // transfer the caller waits for ends on its own.
    if (_postQueue && !_queueExitRequested) {
        _queueExitRequested = true;
        closeQueueKeeping(waitForActiveJob);
    }
    // A VPN admission failure can be emitted synchronously while CLI parsing
    // is still running, before exec(). Qt ignores exit() in that window.
    QTimer::singleShot(0, this, [this]() { maybeFinishApplication(); });
}

void NgPost::setShutdownWhenDone(bool enabled)
{
    _doShutdownWhenDone = enabled;
    _resetShutdownCompletion();
}

void NgPost::_resetShutdownCompletion()
{
    _transferEndedSinceShutdownArmed = false;
    _waitingForUnsubmittedPosts = false;
    _waitingForTransfer = false;
}

void NgPost::_releaseShutdownHold()
{
    --_shutdownHolds;
    requestShutdownRecheck();
}

void NgPost::requestShutdownRecheck()
{
    // Only an armed shutdown needs UI changes re-evaluated, and a burst of them
    // (a dropped folder adds one row at a time) needs a single check.
    if (!_doShutdownWhenDone || _shutdownRecheckQueued)
        return;
    _shutdownRecheckQueued = true;
    QTimer::singleShot(0, this, [this] {
        _shutdownRecheckQueued = false;
#ifdef NGPOST_TESTING
        ++_shutdownRecheckCount;
#endif
        maybeFinishApplication();
    });
}

void NgPost::_onPostingJobEnded(const PostingJob *job)
{
    // Called synchronously when the job ends, so re-arming shutdown before the
    // queued onPostingJobFinished() cannot be satisfied by this job. A terminal
    // connection loss counts if some articles were confirmed; an explicit
    // Stop/Cancel (even preserved for resume) withdraws any earlier completion.
    if (job->cancelRequested())
        _resetShutdownCompletion();
    else if (_doShutdownWhenDone && job->nbArticlesUploaded() > job->nbArticlesFailed())
        _transferEndedSinceShutdownArmed = true;
}

void NgPost::maybeFinishApplication()
{
#ifdef __USE_HMI__
    // Set only while shutdown is armed: scan the tabs only to end that episode.
    if (_waitingForUnsubmittedPosts && !(_hmi && _hmi->hasUnsubmittedPosts()))
        _waitingForUnsubmittedPosts = false;
#endif
    if (_pendingExitCode >= 0) {
        if (_pendingExitWaitsForActiveJob && _activeJob && !_activeJob->isQueueRuntime())
            return;
        // Queue engine: the stops and finalizations, then what follows a post.
        if (_queueClosing || !_ownersAwaitingTasks.isEmpty() || !_pendingReleases.isEmpty())
            return;
        if (_postCmdRunner && !_postCmdRunner->isIdle()) {
            if (!_waitingForPostCmds) {
                _waitingForPostCmds = true;
                _log(tr("Waiting for the post commands to finish before exiting..."));
            }
            return;
        }
#ifdef NGPOST_TESTING
        ++_exitRequestCount;
#endif
        _endLeftRun();
        QCoreApplication::exit(_pendingExitCode);
        return;
    }

    if (_shutdownHolds || _activeJob || !_pendingJobs.isEmpty() || _queueCanProgress()
        || !_admissionRetries.isEmpty() || !_ownersAwaitingTasks.isEmpty()
        || !_pendingReleases.isEmpty())
        return;
    if (_queueHasWork()) {
        // Only blocked or held posts are left: the GUI keeps them for the user;
        // a command line run ends in error and leaves them in the queue.
        if (useHMI())
            return;
        if (!_queueLeftBlocked && !_leftRun) {
            _queueLeftBlocked = true;
            if (_err == ERROR_CODE::NONE)
                _err = ERROR_CODE::COMPLETED_WITH_ERRORS;
            _error(tr("Some posts could not be sent and remain in the queue."));
        }
    }
    if (_postCmdRunner && !_postCmdRunner->isIdle()) {
        if (!_waitingForPostCmds) {
            _waitingForPostCmds = true;
            _log(tr("Waiting for the post commands to finish..."));
        }
        return;
    }
    _waitingForPostCmds = false;
    if (_leftRun) {
        // --queue_restore: a one-shot run, that says what became of each post
        // and never powers off on one left behind.
        _endLeftRun();
        if (_err != ERROR_CODE::NONE || !_transferEndedSinceShutdownArmed) {
            QCoreApplication::quit();
            return;
        }
    }

    if (_doShutdownWhenDone && !_shutdownCmd.isEmpty()) {
        // UI changes only re-evaluate an already eligible shutdown. Arming
        // while idle must not turn clearing old tabs into a power-off action.
        if (!_transferEndedSinceShutdownArmed) {
            if (!_waitingForTransfer) {
                _waitingForTransfer = true;
                _log(tr("Shutdown postponed: waiting for a completed post with at least one "
                        "successfully sent article (manual cancellations do not count)."));
            }
            return;
        }
        _waitingForTransfer = false;
#ifdef __USE_HMI__
        // Prepared tabs do not enter _pendingJobs until Post Files is clicked.
        // They must also finish (or be removed) before the computer can stop.
        if (_hmi && _hmi->hasUnsubmittedPosts()) {
            if (!_waitingForUnsubmittedPosts) {
                _waitingForUnsubmittedPosts = true;
                _log(tr("Shutdown postponed: some posting tabs have not been submitted. "
                        "Post them, clear them or close them to allow shutdown."));
            }
            return;
        }
#endif
        _startShutdown();
        return;
    }

#ifdef __USE_HMI__
    if (!_folderMonitor && !_hmi)
#else
    if (!_folderMonitor)
#endif
    {
        if (debugFull())
            _error(tr(" => closing application"));
        QCoreApplication::quit();
    }
}

bool NgPost::isPaused() const
{
    if (_queuePaused || (_activeJob && _activeJob->isPaused()))
        return true;
    // A queue write failed: Resume is what tries it again.
    return _queueScheduler && _queueScheduler->isTechnicallyPaused();
}

void NgPost::pause()
{
    if (!hasPostingJobs() || _cancelingAll)
        return;
    _queuePaused = true;
    const auto notify = qScopeGuard([this] { emit postingStateChanged(); });
    if (_postQueue)
        _postQueue->setPaused(true); // nothing new starts, not even a preparation
    if (_activeJob)
    {
        _activeJob->pause(PostingJob::PauseReason::User);
    }
}

void NgPost::resume()
{
    if (_cancelingAll || _queueClosing || _queueClosed)
        return; // a close keeping the queue holds it
    const auto notify = qScopeGuard([this] { emit postingStateChanged(); });
    if (_queueScheduler && _queueScheduler->isTechnicallyPaused())
        _queueScheduler->retryAfterTechnicalPause();
    // A restoration not complete is done first: never a queue run on part of
    // what the history holds (lot C6.6b).
    if (!_completeRestoration()) {
        _error(tr("The queue stays paused: what an earlier session left could not all be "
                  "restored yet."),
               ERROR_CODE::ERR_HISTORY);
        return;
    }
    if (!_resumeActiveJob())
        return;
    _queuePaused = false;
    _queueRestorePaused = false;
    if (_postQueue)
        _postQueue->setPaused(false);
    if (_queueScheduler)
        _queueScheduler->reevaluate(); // the next post starts now, as it always did
    _startNextPostingJob();
    if (_preparePacking && !_packingJob && _activeJob && _activeJob->isPacked())
        _prepareNextPacking();
}

bool NgPost::_resumeActiveJob()
{
    if (_activeJob && _activeJob->isPaused())
    {
        if (_activeJob->pauseReason() == PostingJob::PauseReason::User
            && _vpnManager && _activeJob->_vpnRequired
            && (_vpnManager->state() != VpnManager::State::Connected
                || _vpnManager->health() != VpnManager::VpnHealth::Healthy)) {
            if (_vpnManager->state() == VpnManager::State::Stopping) {
                _log(tr("The post remains paused until the requested VPN stop completes."));
                return false;
            }
            VpnManager::Admission const admission =
                _vpnManager->admitJob(_nntpServers, _activeJob->_vpnRequired);
            if (admission != VpnManager::Admission::Proceed) {
                if (admission == VpnManager::Admission::Wait
                    && _activeJob->waitForVpnAfterUserResume()) {
                    _queuePaused = false;
                    _retainVpnForJob(_activeJob);
                }
                return false;
            }
        }
        if (_activeJob->pauseReason() == PostingJob::PauseReason::VpnRecovery
            && _vpnManager
            && (_vpnManager->state() != VpnManager::State::Connected
                || _vpnManager->health() != VpnManager::VpnHealth::Healthy)) {
            _log(tr("The post remains paused until VPN recovery completes."));
            return false;
        }
        _activeJob->resume();
        _progressbarTimer.start(_refreshRate);
    }
    return true;
}



#ifdef __USE_TMP_RAM__
qint64 NgPost::ramAvailable() const { return _storage->bytesAvailable(); }

qint64 NgPost::recursiveSize(const QFileInfo &fi)
{
    if (fi.isDir())
    {
        // What an archiver given the folder reads: hidden and system files
        // too (review 66b.6); a sum that cannot grow past the largest size.
        const auto add = [](qint64 a, qint64 b) {
            return a > std::numeric_limits<qint64>::max() - b ? std::numeric_limits<qint64>::max()
                                                              : a + b;
        };
        qint64 size = 4096; // size of a dir on Unix
        QDir dir(fi.absoluteFilePath());
        for (const QFileInfo &subFi : dir.entryInfoList(QDir::NoDotAndDotDot | QDir::AllEntries
                                                            | QDir::Hidden | QDir::System,
                                                        QDir::Name | QDir::DirsLast)) {
            if (subFi.isDir())
                size = add(size, recursiveSize(subFi));
            else
                size = add(size, qMax<qint64>(0, subFi.size()));
        }
        return size;
    }
    else if (fi.isFile())
        return fi.size();
    else
        return 0;
}
#endif


void NgPost::_post(const QFileInfo &fileInfo,
                   const QString &monitorFolder,
                   quint64 arrival,
                   const std::optional<PathIdentity> &arrived,
                   std::optional<bool> delFiles)
{
    if (!arrival)
        arrival = ++_arrivals; // a scan at startup: its attempts are its own too
    // However it ends but by another attempt, this arrival is no longer waited
    // for: a .nfo bundled since included (review 75.3).
    bool retrying = false;
    const auto settle = qScopeGuard([this, arrival, &retrying] {
        if (!retrying && _admissionRetries.remove(arrival))
            QMetaObject::invokeMethod(this, &NgPost::maybeFinishApplication, Qt::QueuedConnection);
    });
    // What arrived: another file put at this path since is not it.
    const PathIdentity seen = arrived ? *arrived : PathIdentity::of(fileInfo.absoluteFilePath());
    if (_isOfTheHistory(fileInfo))
        return;
    // AUTO_INCLUDE_NFO: a .nfo that belongs to a sibling file is not posted on its
    // own, it is bundled with that sibling (see the QFileInfoList built below).
    if (_autoIsBundledNfo(fileInfo))
    {
        if (_debug)
            _log(tr("AUTO_INCLUDE_NFO ON => %1 will be bundled with its sibling, not posted alone")
                     .arg(fileInfo.absoluteFilePath()));
        return;
    }

    setNzbName(fileInfo);
    QString nzbFilePath = nzbPath(monitorFolder);
    if (!nzbFilePath.endsWith(".nzb"))
        nzbFilePath += ".nzb";

    PostingJobOptions options = _baseJobOptions();
    _packMonitoredPost(options);
    options.delFilesAfterPost = delFiles.value_or(_delAuto);

    qDebug() << "Start posting job for " << _nzbName << " with rar_name: " << options.rarName
             << " and archive password set: " << !options.rarPass.isEmpty()
             << " (auto delete: " << options.delFilesAfterPost << ")";

    QFileInfoList postFiles{fileInfo};
    QFileInfo nfo = _autoSiblingNfo(fileInfo);
    if (nfo.isFile())
    {
        postFiles << nfo;
        _log(tr("AUTO_INCLUDE_NFO ON => bundling %1 in the post of %2")
                 .arg(nfo.fileName(), fileInfo.fileName()));
    }

    options.nzbFilePath       = nzbFilePath;
    options.files             = postFiles;
    options.inputPaths        = QStringList{ fileInfo.absoluteFilePath() };
    if (!_queueEngine) {
        startPostingJob(new PostingJob(this, options));
        return;
    }
    const QString path = fileInfo.absoluteFilePath();
    // Replaced or written since it was reported, even by a file of the same
    // size and time: not what this line stands for, and the watcher knows its
    // name already (reviews 73.1, 74.2). Gone, then or now: nothing to post
    // (75.2, 76.2). Every later check compares to what arrived too (76.1).
    const PathIdentity now = PathIdentity::of(path);
    if (!seen.target || !now.target) {
        _log(tr("%1 left before it was queued: nothing to post").arg(path));
        return;
    }
    if (!now.unchanged(seen)) {
        _error(tr("%1 changed while it waited to be queued: drop it again to post it").arg(path));
        return;
    }
    const QHash<QString, PathIdentity> arrivedAs{ { path, seen } };
    switch (admitPost(options, queue::Origin::Auto, 0, nullptr, arrival, &arrivedAs).outcome) {
    case QueueAdmission::Outcome::RetryableFailure:
        if (!_lastPostingStartCanceled) {
            // The watcher will not report it again; its line goes on with it.
            retrying = true;
            _retryMonitoredAdmission(fileInfo,
                                     monitorFolder,
                                     arrival,
                                     seen,
                                     options.delFilesAfterPost);
            return;
        }
        break;
    case QueueAdmission::Outcome::AlreadyRepresented:
        // Ours already (a source put back, an output of a post): never posted twice.
        if (_debug)
            _log(tr("%1 is already being posted: not queued again").arg(path));
        break;
    case QueueAdmission::Outcome::Accepted:
    case QueueAdmission::Outcome::Refused: // said already
        break;
    }
}

#ifdef NGPOST_TESTING
PostingJobOptions NgPost::monitoredPostOptionsForTest(const QFileInfo &file)
{
    setNzbName(file);
    PostingJobOptions options = _baseJobOptions();
    _packMonitoredPost(options);
    return options;
}
#endif

void NgPost::_setMonitorDelay(ushort seconds)
{
    _monitorSecDelayScan = seconds;
    FoldersMonitorForNewFiles::sMSleep = static_cast<ulong>(seconds) * 1000;
}

void NgPost::_packMonitoredPost(PostingJobOptions &options)
{
    bool genName = _genName;
    if (useHMI()) {
        // The Auto Posting tab's own settings: what a posting tab or PACK left
        // in the shared ones is none of this post's business.
        options.doCompress = _autoPacking.compress;
        options.doPar2 = _autoPacking.doPar2;
        options.keepRar = _autoPacking.keepRar;
        options.par2Pct = _autoPacking.par2Pct < 0 ? _par2PctDefault
                                                   : static_cast<uint>(_autoPacking.par2Pct);
        options.lengthName = _autoPacking.lengthName;
        genName = _autoPacking.genName;
        const Obfuscation hidden = _autoObfuscation();
        options.obfuscateArticles = hidden.articles;
        options.obfuscateFileName = hidden.fileName;
#ifdef __USE_HMI__
        _hmi->autoWidget()->fillPostInfo(options);
#endif
    }
    options.rarName = _nzbName;
    options.nameGenerated = options.doCompress && genName;
    options.rarPass.clear();
    options.passwordGenerated = false;
    if (!options.doCompress)
        return;
    if (genName)
        options.rarName = randomName(options.lengthName);
    options.rarPass = autoArchivePassword();
    options.passwordGenerated = autoPassChoice() == AutoPass::Random;
    if (!options.rarPass.isEmpty()) {
        _declaredPassword.clear(); // the real archive password wins
        options.declaredPassword.clear();
    }
}

bool NgPost::splitMetaPair(const QString &keyValue, QString *key, QString *value)
{
    // Split on the FIRST '=' only: a value is very often a URL, and
    // "portail1=https://x.fr/fichefilm_gen_cfilm=326598.html" used to be
    // dropped without a word because it holds two of them.
    const int sep = keyValue.indexOf(QLatin1Char('='));
    if (sep < 0)
        return false;

    const QString parsedKey = keyValue.left(sep).trimmed();
    if (parsedKey.isEmpty())
        return false;

    if (key)
        *key = parsedKey;
    if (value)
        *value = keyValue.mid(sep + 1);
    return true;
}

const QStringList &NgPost::nzbUploadSchemes()
{
    static const QStringList schemes = { "ftp", "http", "https" };
    return schemes;
}

void NgPost::setNzbUpload(const QUrl &url)
{
    delete std::exchange(_urlNzbUpload, url.isEmpty() ? nullptr : new QUrl(url));
    // As it is read again: a space at its end would be lost otherwise.
    _urlNzbUploadStr = url.url(QUrl::FullyEncoded);
}

void NgPost::_setNzbUploadUrl(const QString &url, QString &error)
{
    setNzbUpload(QUrl(url));
    _urlNzbUploadStr = url; // as it is written, were it not one
    if (_urlNzbUpload && nzbUploadSchemes().contains(_urlNzbUpload->scheme()))
        return;
    error += tr("Unsupported protocol for NZB_UPLOAD_URL (%1). You can only use: %2\n")
                 .arg(QUrl(url).toString(QUrl::RemoveUserInfo))
                 .arg(nzbUploadSchemes().join(", "));
    delete std::exchange(_urlNzbUpload, nullptr);
}

QString NgPost::postHistoryProblem(const QString &path)
{
    const QFileInfo fi(path);
    if (fi.isDir())
        return tr("the post history '%1' can't be a directory...\n").arg(path);
    if (fi.exists() ? !fi.isWritable() : !QFileInfo(fi.absolutePath()).isWritable())
        return tr("the post history file '%1' is not writable...\n").arg(path);
    return {};
}

void NgPost::_setPostHistoryFile(const QString &path, QString &error)
{
    _postHistoryFile = path;
    error += postHistoryProblem(path);
}

void NgPost::setPostHistoryFile(const QString &path)
{
    _postHistoryFile = path;
    _ensurePostHistoryHeader();
}

//! Creates the legacy csv with its column names, once every setting is known.
//! Deliberately not done while parsing: FIELD_SEPARATOR may well be read after
//! POST_HISTORY, and the header must use the same separator as the rows.
void NgPost::_ensurePostHistoryHeader()
{
    if (_postHistoryFile.isEmpty())
        return;

    QFile file(_postHistoryFile);
    if (file.exists() || !file.open(QIODevice::WriteOnly | QIODevice::Text))
        return;

    QTextStream stream(&file);
    stream << tr("date")
           << _historyFieldSeparator << tr("nzb name")
           << _historyFieldSeparator << tr("size")
           << _historyFieldSeparator << tr("avg. speed")
           << _historyFieldSeparator << tr("archive name")
           << _historyFieldSeparator << tr("archive pass")
           << _historyFieldSeparator << tr("groups")
           << _historyFieldSeparator << tr("from") << "\n";
    file.close();
}

QString NgPost::postInfoTemplatePath() const
{
    if (_postInfoTemplate.isEmpty())
        return QString();

    // Two bases, no ambiguous fallback: what the configuration file says is
    // relative to the configuration, what the command line says is relative to
    // where the user stands.
    const QString baseDir = _postInfoTemplateFromCli
                                ? QDir::currentPath()
                                : (_loadedConfigDir.isEmpty() ? PathHelper::configDir()
                                                              : _loadedConfigDir);
    return PostInfoTemplate::resolveTemplatePath(_postInfoTemplate, baseDir);
}

bool NgPost::_addMeta(const QString &keyValue, MetaScope scope)
{
    QString key, value;
    if (!splitMetaPair(keyValue, &key, &value)) {
        _error(tr("Error: metadata must be given as key=value, got '%1'").arg(keyValue),
               ERROR_CODE::ERR_WRONG_ARG);
        return false;
    }

    // "password" is not a metadata: it announces the archive password, so it
    // follows the password rules (stored, purged and published as such).
    if (key.compare(QStringLiteral("password"), Qt::CaseInsensitive) == 0) {
        _declaredPassword = value;
        return true;
    }

    auto const existing = _meta.constFind(key);
    if (existing != _meta.cend() && existing->scope != scope) {
        _error(tr("Error: metadata '%1' is given both as public (--meta) and private "
                  "(--post_meta); choose one.")
                   .arg(key),
               ERROR_CODE::ERR_WRONG_ARG);
        return false;
    }

    _meta.insert(key, MetaValue(value, scope));
    return true;
}

//! When nothing is enabled the line is written commented out, so it still has
//! to name something the user can uncomment.
QString NgPost::_obfuscationKinds(const Obfuscation &hidden)
{
    QStringList kinds;
    if (hidden.articles)
        kinds << QStringLiteral("article");
    if (hidden.fileName)
        kinds << QStringLiteral("filename");
    return kinds.isEmpty() ? QStringLiteral("article") : kinds.join(QStringLiteral(", "));
}

NgPost::Obfuscation NgPost::_parseObfuscation(const QString &kinds)
{
    Obfuscation hidden;
    for (QString const &kind : kinds.toLower().split(QLatin1Char(','))) {
        QString const what = kind.trimmed();
        if (what.startsWith(QLatin1String("article")))
            hidden.articles = true;
        else if (what.startsWith(QLatin1String("filename"))
                 || what.startsWith(QLatin1String("file_name"))
                 || what.startsWith(QLatin1String("file name")))
            hidden.fileName = true;
    }
    return hidden;
}

NgPost::Obfuscation NgPost::_autoObfuscation() const
{
    return _autoPacking.obfuscation.value_or(Obfuscation{ _obfuscateArticles, _obfuscateFileName });
}

PostingJobOptions NgPost::_baseJobOptions() const
{
    PostingJobOptions opt;
    opt.grpList           = getPostingGroups();
    opt.from              = from();
    opt.articleSizeBytes  = articleSize();
    opt.obfuscateArticles = _obfuscateArticles;
    opt.obfuscateFileName = _obfuscateFileName;
    opt.tmpPath           = _tmpPath;
    opt.rarPath           = _rarPath;
    opt.rarArgs           = _rarArgs;
    opt.rarSize           = _rarSize;
    opt.useRarMax         = _useRarMax;
    opt.rarMax            = _rarMax;
    opt.par2Pct           = _par2Pct;
    opt.par2Path          = _par2Path;
    // par2ArgsInUse() is already empty when another engine had to be picked:
    // its switches are not the ones the configuration holds.
    opt.par2Arguments = par2ArgsInUse();
    opt.par2Tool = par2ToolInUse();
    opt.doCompress        = _doCompress;
    opt.doPar2            = _doPar2;
    opt.rarName           = _rarName;
    opt.rarPass           = _rarPass;
    opt.passwordGenerated = _genPass;
    opt.lengthName = _lengthName;
    opt.keepRar           = _keepRar;
    opt.removeRarRootFolder = removeRarRootFolder();
    opt.keepNfoExtension = _keepNfoExtension;
    opt.copyNfoWithNzb = _copyNfoWithNzb;
    opt.groupPolicyPerFile = groupPolicyPerFile();
    opt.delFilesAfterPost = _delAuto;
    opt.overwriteNzb      = false;
    opt.meta              = _meta;
    opt.declaredPassword  = _declaredPassword;
    opt.writePostInfoFile = !_noPostInfo;

    // Which archiver rarPath runs: the switches of one fail on the other.
    opt.rarTool = _rarTool;
    return opt;
}

bool NgPost::_isOfTheHistory(const QFileInfo &fileInfo)
{
    if (!historyupgrade::belongsTo(fileInfo.absoluteFilePath(), _historyDbPath()))
        return false;
    _log(tr("%1 is the history or holds it: it is not posted.").arg(fileInfo.absoluteFilePath()));
    return true;
}

QFileInfo NgPost::_autoSiblingNfo(const QFileInfo &fileInfo) const
{
    // only when enabled, and never for the .nfo itself
    if (!_autoIncludeNfo || fileInfo.suffix().compare("nfo", Qt::CaseInsensitive) == 0)
        return QFileInfo();

    // look for <completeBaseName>.nfo next to fileInfo (try lower/upper case so it
    // also works on case sensitive file systems)
    const QDir dir = fileInfo.absoluteDir();
    const QString base = fileInfo.completeBaseName();
    for (const QString &ext : {QStringLiteral("nfo"), QStringLiteral("NFO")})
    {
        QFileInfo nfo(dir.absoluteFilePath(QStringLiteral("%1.%2").arg(base, ext)));
        if (nfo.isFile() && !historyupgrade::belongsTo(nfo.absoluteFilePath(), _historyDbPath()))
            return nfo;
    }
    return QFileInfo();
}

bool NgPost::_autoIsBundledNfo(const QFileInfo &fileInfo) const
{
    if (!_autoIncludeNfo || fileInfo.suffix().compare("nfo", Qt::CaseInsensitive) != 0)
        return false;

    // the .nfo is bundled (and thus not posted alone) only if a sibling sharing its
    // base name but with a different extension sits next to it
    const QDir dir = fileInfo.absoluteDir();
    const QString base = fileInfo.completeBaseName();
    for (const QFileInfo &fi :
         dir.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot))
    {
        if (fi.suffix().compare("nfo", Qt::CaseInsensitive) == 0)
            continue;
        if (fi.completeBaseName().compare(base, Qt::CaseSensitive) == 0)
            return true;
    }
    return false;
}



void NgPost::onPostingJobStarted()
{
#ifdef __USE_HMI__
    if (_hmi || _dispProgressBar)
#else
    if (_dispProgressBar)
#endif
    {
        connect(&_progressbarTimer, &QTimer::timeout, this, &NgPost::onRefreshprogressbarBar, Qt::DirectConnection);
        _progressbarTimer.start(_refreshRate);
    }
}

void NgPost::onPackingDone()
{
    if (_preparePacking)
    {
        PostingJob *job = static_cast<PostingJob*>(sender());
#ifdef __DEBUG__
qDebug() << "[MB_TRACE][Issue#82][NgPost::onPackingDone] job: " << job
         << ", file: " << job->nzbName();
#endif
        if (job == _activeJob)
        {
#ifdef __DEBUG__
            _log("[NgPost::onPackingDone] Active Job packed :)");
#endif
            // The previous active Job finished posting before the packing of the next one
            if (_packingJob == nullptr)
            {
                if (!job->hasPostStarted())
                {
#ifdef __DEBUG__
            _log("[NgPost::onPackingDone] Active Job didn't start posting...");
#endif
                    job->_postFiles();
                }
                _prepareNextPacking();
            }
        }
        else if (job != _packingJob)
            _error("unexpected job finished packing..."); // should never happen...
#ifdef __DEBUG__
        else
            _log("[NgPost::onPackingDone] Packing Job done :)");
#endif
    }
}

void NgPost::_prepareNextPacking()
{
    if (!_queuePaused && !_cancelingAll && !_pendingJobs.isEmpty()) {
        _packingJob = _pendingJobs.first();
        if (_packingJob->hasPacking())
            emit _packingJob->startPosting(false);
        else if (debugFull())
            _log(tr("no packing needed for next pending job %1").arg(_packingJob->nzbName()));
    }
}

void NgPost::onPostingJobFinished()
{
    const auto notify = qScopeGuard([this] {
        if (!hasPostingJobs()) {
            _queuePaused = false;
            _cancelingAll = false;
        }
        emit postingStateChanged();
    });
    PostingJob *job = static_cast<PostingJob*>(sender());
#ifdef __DEBUG__
qDebug() << "[MB_TRACE][Issue#82][NgPost::onPostingJobFinished] job: " << job
         << ", file: " << job->nzbName();
#endif
    if (job == _activeJob)
    {
        _recordFinishedJob(job);

        PostingJob *finishedJob = _activeJob;
        _activeJob = nullptr;
        _releaseVpnForJob(finishedJob);
        finishedJob->deleteLater();

        if (!_pendingJobs.isEmpty())
            _startNextPostingJob();
        else
            maybeFinishApplication();
    }
    else if (_preparePacking && job ==_packingJob)
    {
        _packingJob = nullptr;
        _pendingJobs.dequeue(); // remove the packingJob
        job->deleteLater();
        if (!job->cancelRequested())
            _error(tr("packing job finished unexpectedly..."));
        _prepareNextPacking();
    }
    else
    {
        // it was a Pending job that has been cancelled
        if (debugFull())
            _log(tr("Cancelled pending job?"));
        _pendingJobs.removeOne(job);
        job->deleteLater();
    }
}

void NgPost::_recordFinishedJob(PostingJob *job)
{
#ifdef __USE_HMI__
    if (_hmi && job->reportsToAutoTab())
        _hmi->autoWidget()->updateFinishedJob(job->getFirstOriginalFile(),
                                              job->nbArticlesTotal(),
                                              job->nbArticlesUploaded(),
                                              job->nbArticlesFailed(),
                                              job->isQueueRuntime() ? job->historyPostId() : 0);
#endif

    if (job->hasPostFinished() && !_postHistoryFile.isEmpty()) {
        QFile hist(_postHistoryFile);
        if (hist.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
            QTextStream stream(&hist);
            stream << QDateTime::currentDateTime().toString("yyyy/MM/dd hh:mm:ss")
                   << _historyFieldSeparator << job->nzbName() << _historyFieldSeparator
                   << job->postSize() << _historyFieldSeparator << job->avgSpeed();
            if (job->hasCompressed())
                stream << _historyFieldSeparator << job->rarName() << _historyFieldSeparator
                       << job->rarPass();
            else
                stream << _historyFieldSeparator << _historyFieldSeparator;

            stream << _historyFieldSeparator << job->groups() << _historyFieldSeparator
                   << job->from() << "\n"
                   << MB_FLUSH;
            hist.close();
        }
    }

#ifdef __USE_HMI__
    if (_hmi && _autoCloseTabs && job->hasPostFinishedSuccessfully())
        _hmi->closeTab(job->widget());
#endif
}

void NgPost::_startNextPostingJob()
{
    if (_activeJob || _queuePaused || _cancelingAll || _pendingJobs.isEmpty())
        return;
    // The next job may itself need (or not) the VPN. Re-admit it so
    // we either dequeue normally, defer (Wait), or refuse to activate
    // it now if the VPN can't come up.
    VpnManager::Admission nextAdm = VpnManager::Admission::Proceed;
    if (_vpnManager)
        nextAdm = _vpnManager->admitJob(_nntpServers, _pendingJobs.head()->_vpnRequired);
    if (nextAdm != VpnManager::Admission::Proceed) {
        // Leave it in pending; the stateChanged(Connected) hook (or
        // a Blocked->fixed user action) will eventually flush.
        return;
    }
    _applyNextNbRetry();
    _applyNextMsgIdSuffix();
    _activeJob = _pendingJobs.dequeue();
    _retainVpnForJob(_activeJob);

#ifdef __USE_HMI__
    if (_hmi)
        _hmi->setTab(_activeJob->widget());
#endif
    if (_preparePacking) {
        if (_packingJob == _activeJob) {
            _packingJob = nullptr;
            if (_activeJob->isPacked()) {
                _activeJob->_postFiles();
                _prepareNextPacking();
            } else if (!_activeJob->hasPacking()) {
                if (debugFull())
                    _log(tr("start non packing job..."));
                emit _activeJob->startPosting(true);
                _prepareNextPacking();
            }
            // otherwise it will be triggered automatically when the packing is finished
            // as it is now the active job ;)
        } else if (_packingJob == nullptr) {
            // Nothing was pre-packed: the previous active job was cancelled
            // mid-packing, or the queue waited for the VPN or a resume.
            // Start normally; a job that packs pre-packs the next one from
            // onPackingDone(): two packings must never run at once.
            if (debugFull())
                _log(tr("Recovering: starting next job that wasn't pre-packed"));
            emit _activeJob->startPosting(true);
            if (!_activeJob->hasPacking())
                _prepareNextPacking();
        } else
            _error("next active job different to the packing one..."); // should never happen...
    } else
        emit _activeJob->startPosting(true);
}

void NgPost::_startShutdown()
{
    if (_shutdownProc)
        return;

#ifdef NGPOST_TESTING
    // Fail closed even if a test forgets to check its config, or parsing regresses.
    if (_allowedShutdownCmdForTest.isEmpty() || _shutdownCmd != _allowedShutdownCmdForTest)
        qFatal("Refusing an unverified shutdown command in a test build");
#endif

    // This is a one-shot action. If the configured command merely notifies
    // another service, or fails to power the machine off, completing it must
    // release the normal CLI exit path instead of starting it over forever.
    setShutdownWhenDone(false);
#ifdef __USE_HMI__
    if (_hmi)
        _hmi->forgetShutdown();
#endif
#ifdef NGPOST_TESTING
    ++_shutdownStartCount;
#endif

    //cf https://forum.qt.io/topic/111602/qprocess-signals-not-received-in-slots-except-in-debug-with-breakpoints/
//    int exitCode = QProcess::execute("echo \\\"toto\\\" | /usr/bin/sudo -S /bin/ls -al");
//    qDebug() << QString("Shutdown exit code: %1").arg(exitCode);
    _shutdownProc = new QProcess();
    connect(_shutdownProc, &QProcess::readyReadStandardOutput, this, &NgPost::onShutdownProcReadyReadStandardOutput, Qt::DirectConnection);
    connect(_shutdownProc, &QProcess::readyReadStandardError,  this, &NgPost::onShutdownProcReadyReadStandardError,  Qt::DirectConnection);
    connect(_shutdownProc, static_cast<void(QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished), this, &NgPost::onShutdownProcFinished, Qt::QueuedConnection);
//    connect(_shutdownProc, &QProcess::started, this, &NgPost::onShutdownProcStarted, Qt::DirectConnection);
//    connect(_shutdownProc, &QProcess::stateChanged,  this, &NgPost::onShutdownProcStateChanged,  Qt::DirectConnection);
#if QT_VERSION >= QT_VERSION_CHECK(5, 6, 0)
    connect(_shutdownProc, &QProcess::errorOccurred,  this, &NgPost::onShutdownProcError, Qt::DirectConnection);
#endif
//    _shutdownProc->start("/bin/ls", QStringList() << "-al");
//    _shutdownProc->start("/usr/bin/sudo", QStringList() << "-n" << "/sbin/poweroff");

//    qDebug() << " cmd: " << _shutdownCmd;

//    QStringList args = _shutdownCmd.split(QRegularExpression("\\s+"));
#if QT_VERSION < QT_VERSION_CHECK(5, 15, 0)
    QStringList args = parseCombinedArgString(_shutdownCmd);
#else
    QStringList args = QProcess::splitCommand(_shutdownCmd);
#endif
    QString     cmd  = args.takeFirst();
    qDebug() << "cmd: " << cmd; // its arguments may hold a password
    _shutdownProc->start(cmd, args);
}

void NgPost::onShutdownProcReadyReadStandardOutput()
{
    QString line(_shutdownProc->readAllStandardOutput());
//    _cout << "Shutdown out: " << line << "\n" << MB_FLUSH;
    _log(QString("Shutdown out: %1").arg(QString(line)));
}

void NgPost::onShutdownProcReadyReadStandardError()
{
    QString line(_shutdownProc->readAllStandardError());
//    _cout << "Shutdown ERROR: " << line << "\n" << MB_FLUSH;
    _error(QString("Shutdown ERROR: %1").arg(line));
}

void NgPost::onShutdownProcFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    if (_debug)
        _log(QStringLiteral("Shutdown proc exitCode: %1").arg(exitCode));
    if (exitStatus == QProcess::CrashExit || exitCode != 0)
        _error(tr("Shutdown process failed (exit code %1).").arg(exitCode),
               ERROR_CODE::COMPLETED_WITH_ERRORS);
    if (_shutdownProc) {
        _shutdownProc->deleteLater();
        _shutdownProc = nullptr;
    }
    maybeFinishApplication();
}

//void NgPost::onShutdownProcStarted()
//{
//    qDebug() << "Shutdown proc Started";
//}

//void NgPost::onShutdownProcStateChanged(QProcess::ProcessState newState)
//{
//    qDebug() << "Shutdown proc new State: " << newState;
//}

void NgPost::onShutdownProcError(QProcess::ProcessError error)
{
    _error(tr("Shutdown process error: %1").arg(error),
           ERROR_CODE::COMPLETED_WITH_ERRORS);
    // FailedToStart does not reliably emit finished() on every supported Qt
    // version. Finish asynchronously so a queued finished() remains harmless.
    if (error == QProcess::FailedToStart) {
        QTimer::singleShot(0, this, [this]() {
            if (_shutdownProc && _shutdownProc->state() == QProcess::NotRunning) {
                _shutdownProc->deleteLater();
                _shutdownProc = nullptr;
            }
            maybeFinishApplication();
        });
    }
}

#if QT_VERSION < QT_VERSION_CHECK(5, 15, 0)
void NgPost::onNetworkAccessibleChanged(QNetworkAccessManager::NetworkAccessibility accessible)
{
    qDebug() << "[NgPost::onNetworkAccessibleChanged] accessible: " << accessible;
    QString msg(tr("Network access changed: %1"));
    if (accessible == QNetworkAccessManager::NetworkAccessibility::Accessible)
    {
        _log(msg.arg("ON"));
#ifndef __USE_CONNECTION_TIMEOUT__
        if (_activeJob && _activeJob->isPaused())
            _activeJob->resume();
#endif
    }
    else
    {
        _error(msg.arg("OFF"));
#ifndef __USE_CONNECTION_TIMEOUT__
        if (_activeJob)
            _activeJob->pause();
#endif
    }
}
#endif

void NgPost::_log(const QString &aMsg, bool newline) const
{
    const QString text = _logTimestamp.format(aMsg, newline || _logEntryComplete);
    const QString separator = newline && _logFragmentOpen ? QStringLiteral("\n") : QString();
#ifdef __USE_HMI__
    if (_hmi) {
        _hmi->log(text, newline);
        // Include debug process output and progress fragments in the file too.
        if (_logStream)
            *_logStream << separator << text << (newline ? "\n" : "") << MB_FLUSH;
    } else
#endif
        _cout << separator << text << (newline ? "\n" : "") << MB_FLUSH;
    if (newline || !text.isEmpty())
        _logFragmentOpen = !newline && !text.endsWith(QLatin1Char('\n'));
    if (newline || !aMsg.isEmpty())
        _logEntryComplete = newline;
}

void NgPost::_error(const QString &error) const
{
    const QString text = _logTimestamp.format(error, true);
#ifdef __USE_HMI__
    if (_hmi) {
        _hmi->logError(text);
        if (_logStream)
            *_logStream << (_logFragmentOpen ? "\n" : "")
                        << _logTimestamp.format(QStringLiteral("ERR: ") + error, true) << "\n"
                        << MB_FLUSH;
    } else
#endif
    {
        if (_logFragmentOpen)
            _cout << "\n" << MB_FLUSH;
        _cerr << text << "\n" << MB_FLUSH;
    }
    _logFragmentOpen = false;
    _logEntryComplete = true;
}

void NgPost::_error(const QString &error, NgPost::ERROR_CODE code)
{
    _err = code;
    _error(error);
}


QString NgPost::randomPass(uint length) const
{
    return RandomToken::secret(length);
}

NgPost::AutoPass NgPost::implicitAutoPass() const
{
    if (!_rarPassFixed.isEmpty())
        return AutoPass::Default;
    return _genPass ? AutoPass::Random : AutoPass::None;
}

NgPost::AutoPass NgPost::autoPassChoice() const
{
    // AUTO_PASS is the choice of the Auto Posting tab: the command line keeps
    // --gen_pass and --rar_pass, whose rule is the implicit one.
    if (!useHMI() || _autoPass == AutoPass::Unset)
        return implicitAutoPass();
    // The tab asked for a protected archive and the default password is gone
    // since: a random one keeps it protected, PACK has no say in it any more.
    if (_autoPass == AutoPass::Default && _rarPassFixed.isEmpty())
        return AutoPass::Random;
    return _autoPass;
}

void NgPost::setDefaultArchivePassword(const QString &pass)
{
    // Auto Posting asks for the default password and there is none, now or
    // until now: what its tab shows, a random one, is its choice.
    if (_autoPass == AutoPass::Default && (_rarPassFixed.isEmpty() || pass.isEmpty()))
        _autoPass = AutoPass::Random;
    _rarPassFixed = pass;
}

QString NgPost::autoArchivePassword() const
{
    AutoPass const choice = autoPassChoice();
    if (choice == AutoPass::Default)
        return _rarPassFixed;
    if (choice != AutoPass::Random)
        return QString();
    return randomPass(useHMI() ? _autoPacking.lengthPass : _lengthPass);
}

void NgPost::setPackingDefaults(bool enabled, const QStringList &keywords)
{
    // Applying them resets the boxes of the tabs in front: only when they
    // change, or saving a volume size would undo what a post had ticked.
    auto const asSet = [](QStringList const &list) {
        return QSet<QString>(list.cbegin(), list.cend());
    };
    bool const changed = enabled != _packAuto
        || (enabled && asSet(keywords) != asSet(_packAutoKeywords));
    _packAutoKeywords = keywords;
    if (!changed)
        return;
#ifdef __USE_HMI__
    // The switch of the main window is what every save reads PACK's state from.
    if (_hmi) {
        _hmi->setPackingDefaultsEnabled(enabled);
        return;
    }
#endif
    enableAutoPacking(enabled);
}

void NgPost::closeAllPostingJobs()
{
    // Deleted pending jobs never report their end; the active one does.
    _resetShutdownCompletion();
    qDeleteAll(_pendingJobs);
    _pendingJobs.clear();
    if (_activeJob)
        _activeJob->onStopPosting();
}

void NgPost::cancelAllPostingJobs()
{
    if (!hasPostingJobs() || _cancelingAll)
        return;
    _cancelingAll = true;
    ++_postingCancelGeneration;
    _queuePaused = false;
    _resetShutdownCompletion();
    // Mark every job before queued completion callbacks can advance the queue.
    for (PostingJob *job : _pendingJobs)
        if (!job->cancelRequested())
            emit job->stopPosting();
    // A job of the historical coordinator stops directly; a queue runtime
    // stops through its queue below.
    if (_activeJob && !_activeJob->isQueueRuntime() && !_activeJob->cancelRequested())
        emit _activeJob->stopPosting();
    if (_queueEngine) {
        // Refused admissions waiting for a retry are cancelled too, even
        // when the queue itself could not be built.
        _admissionRetries.clear();
        ++_monitorGeneration;
    }
    if (_queueEngine && !_postQueue && !hasPostingJobs()) {
        _cancelingAll = false; // nothing was admitted: nothing else to stop
        emit postingStateChanged();
        return;
    }
    if (_postQueue) {
        // Paused first (the active transfer with it), then by id in one
        // command: nothing starts in between. The queue is resumed once it is
        // empty (_ensureQueueEngine()).
        _postQueue->setPaused(true);
        // A finalization still waiting to start (no runtime of its own, the
        // queue paused) is abandoned, its facts kept; one under way ends on
        // its own (lot C6.5).
        if (!_removeQueuedPosts(false)
            || (_queueScheduler && !_queueScheduler->abandonWaitingFinalizations())
            || (_queueScheduler && _queueScheduler->isTechnicallyPaused())) {
            // Not all written, or a write still waits for the history (a
            // technical pause, lot C6.5): nothing may start or go on against
            // the request, and Resume (which retries) and Cancel stay asked.
            _cancelingAll = false;
            _queuePaused = true;
        } else if (!hasPostingJobs()) {
            _cancelingAll = false; // nothing was left to stop
            _queuePaused = false;
            _postQueue->setPaused(false);
        }
        emit postingStateChanged();
        return; // the active entry stops through the queue
    }
    if (_activeJob && !_activeJob->cancelRequested())
        emit _activeJob->stopPosting();
    emit postingStateChanged();
}

void NgPost::stopActivePostingForResume()
{
    if (_activeJob)
        emit _activeJob->stopPosting();
}

void NgPost::closeAllMonitoringJobs()
{
    if (_queueEngine) {
        ++_monitorGeneration; // admissions still waiting to be retried are dropped
        _admissionRetries.clear();
    }
    if (_postQueue && !_removeQueuedPosts(true)) {
        // Not all written: no Auto post may run, or go on transferring, once
        // monitoring is stopped. The pause holds the active one too.
        _postQueue->setPaused(true);
        _queuePaused = true;
    }
    // Jobs of the historical coordinator; a queue runtime stops through its queue.
    auto it = _pendingJobs.begin();
    while (it != _pendingJobs.end())
    {
        PostingJob *job = *it;
        if (!job->widget())
        {
            _resetShutdownCompletion(); // deleted below without reporting its end
            it = _pendingJobs.erase(it);
            if (_debug)
                _error(tr("Cancelling monitoring job: %1").arg(job->getFirstOriginalFile()));
            delete  job;
        }
        else
            ++it;
    }
    if (_activeJob && !_activeJob->isQueueRuntime() && !_activeJob->widget()) {
        emit _activeJob->stopPosting();
        if (_debug)
            _error(tr("Stopping monitoring job: %1").arg(_activeJob->getFirstOriginalFile()));
    }
}

bool NgPost::hasMonitoringPostingJobs() const
{
    if (_postQueue)
        for (const queue::QueueEntry &entry : _postQueue->snapshot(queue::Domain::Session))
            if (entry.origin == queue::Origin::Auto)
                return true;
    if (_activeJob)
    {
        if (!_activeJob->widget())
            return true;
    }
    else if (_pendingJobs.size())
    {
        for (PostingJob *job : _pendingJobs)
        {
            if (!job->widget())
                return true;
        }
    }
    return false;
}


#ifdef NGPOST_TESTING
QString NgPost::nntpServerHostForTest(int index) const
{
    return _nntpServers.at(index)->host;
}

bool NgPost::nntpServerChecksNzbForTest(int index) const
{
    return _nntpServers.at(index)->nzbCheck;
}
#endif

void NgPost::retireNntpServers(const QList<NntpServerParams *> &servers)
{
    _retiredServers << servers;
    if (hasPostingJobs())
        return;
    qDeleteAll(_retiredServers);
    _retiredServers.clear();
}

QList<NntpServerParams> NgPost::nntpServers() const
{
    QList<NntpServerParams> servers;
    for (const NntpServerParams *server : _nntpServers)
        servers << *server;
    return servers;
}

void NgPost::setNntpServers(const QList<NntpServerParams> &servers)
{
    retireNntpServers(std::exchange(_nntpServers, {}));
    for (const NntpServerParams &server : servers)
        _nntpServers << new NntpServerParams(server);
}

ushort NgPost::nbRetry() const
{
    return _nextNbRetry.value_or(NntpArticle::nbMaxTrySending());
}

void NgPost::setNbRetry(ushort nbRetry)
{
    _nextNbRetry = nbRetry;
    if (!_activeJob)
        _applyNextNbRetry();
}

void NgPost::_applyNextNbRetry()
{
    NntpArticle::setNbMaxRetry(nbRetry());
    _nextNbRetry.reset();
}

QString NgPost::msgIdSuffix() const
{
    return _nextMsgIdSuffix.value_or(QString::fromStdString(sArticleIdSignature));
}

void NgPost::setMsgIdSuffix(const QString &suffix)
{
    _nextMsgIdSuffix = suffix;
    if (!_activeJob)
        _applyNextMsgIdSuffix();
}

void NgPost::_applyNextMsgIdSuffix()
{
    if (_nextMsgIdSuffix)
        sArticleIdSignature = _nextMsgIdSuffix->toStdString();
    _nextMsgIdSuffix.reset();
}

QStringList NgPost::_commandLineArguments() const
{
#ifdef NGPOST_TESTING
    if (!_argumentsForTest.isEmpty())
        return _argumentsForTest;
#endif
    return QCoreApplication::arguments();
}

bool NgPost::parseCommandLine(int argc, char *argv[])
{
    Q_UNUSED(argc)
    QString appVersion = QString("%1_v%2").arg(sAppName, sVersion);
    QCommandLineParser parser;
    parser.setApplicationDescription(appVersion);
    if (VpnManager::vpnPlatformSupported()) {
        parser.addOptions(sCmdOptions);
    } else {
        QList<QCommandLineOption> options;
        for (QCommandLineOption const &option : sCmdOptions)
            if (!_isVpnOverrideOption(option))
                options << option;
        parser.addOptions(options);
    }

    // Process the actual command line arguments given by the user
    QStringList args = _commandLineArguments();
    if (!parser.parse(args))
    {
#ifdef __DEBUG__
        qDebug() << "cmd args: " << args;
#endif
        _error(tr("Error syntax: %1\nTo list the available options use: %2 --help\n").arg(parser.errorText(), sAppName),
                ERROR_CODE::ERR_WRONG_ARG);
        return false;
    }

    if (parser.isSet(sOptionNames[Opt::QUIET]))
        _quiet = true;
    // Known before the configuration is read: an explicit executable makes the
    // engine fallback of PAR2_TOOL moot, and its announcement wrong.
    _par2PathOnCommandLine = parser.isSet(sOptionNames[Opt::PAR2_PATH]);

    _prepareCliOutput(parser);

    // Checked whole before anything else is done, --help included (lot C8a).
    if (!_parseQueueCommand(parser, args, &_queueCommand) || !_parseUpgradeOption(parser))
        return false;
    // --queue_restore posts: with the whole configuration, further down.
    if (_queueCommand.kind != QueueCommand::Kind::None
        && _queueCommand.kind != QueueCommand::Kind::Restore)
        return _runQueueCommand(parser);

    // Inspection commands must stay read-only. In particular, a renamed
    // AppImage invoked only for --help/--version must not adopt configuration
    // files as a side effect. Honor an explicit language for their output,
    // but do not parse or migrate any configuration.
    if (parser.isSet(sOptionNames[Opt::HELP]) || parser.isSet(sOptionNames[Opt::VERSION])) {
        if (parser.isSet(sOptionNames[Opt::LANG]))
            changeLanguage(parser.value(sOptionNames[Opt::LANG]).toLower());
        _showVersionASCII();
        if (parser.isSet(sOptionNames[Opt::HELP]))
            _syntax(argv[0]);
        return false;
    }

    if (_vpnManager)
        _vpnManager->runStartupStaleCleanup();
    if (!_loadCliConfig(parser))
        return false;

    _applyCliConfigOverrides(parser);

    // Not an option where there is no VPN integration (_isVpnOverrideOption).
    if (VpnManager::vpnPlatformSupported()
        && parser.isSet(sOptionNames[Opt::VPN_CLEANUP_UNATTRIBUTED])) {
        if (!parser.isSet(sOptionNames[Opt::YES])) {
            _error(tr("Error: --vpn-cleanup-unattributed requires --yes because it can interrupt "
                      "another ngPost tunnel."),
                   ERROR_CODE::ERR_WRONG_ARG);
            return false;
        }
        if (!_vpnManager || !_vpnManager->cleanupUnattributed(true))
            _error(tr("VPN resources were not removed."), ERROR_CODE::ERR_VPN);
        return false;
    }

    const bool hasHistoryCommand = _isHistoryCommand(parser);

    _parseCliDisplayOptions(parser);

    if (_queueCommand.kind == QueueCommand::Kind::Restore)
        return _restoreLeftQueues();
    if (parser.isSet(sOptionNames[Opt::CHECK]))
        return _startCliNzbCheck(parser);

    if (!_parseCliInputMode(parser, hasHistoryCommand))
        return false;

    if (!_parseCliVpnOptions(parser))
        return false;

    if (!_parseCliPackingOptions(parser))
        return false;

    bool isMonitoring = false;
    if (!_parseCliMonitorOptions(parser, isMonitoring))
        return false;

    if (!_parseCliArticleOptions(parser))
        return false;

    if (!_parseCliPostInfoOptions(parser))
        return false;

    if (!_parseCliPostCommandOptions(parser))
        return false;

    if (!_parseCliMetadataOptions(parser))
        return false;

    if (!_parseCliArticleSizeOptions(parser))
        return false;

    if (!_parseCliArchiveOptions(parser))
        return false;

    if (!_parseCliPar2Options(parser))
        return false;

    _parseCliArchiveNameOptions(parser);

    if (!_parseCliServerList(parser))
        return false;

    if (!_parseCliSingleServer(parser))
        return false;

    // Every option read, nothing opened nor posted yet.
    if (!_settleHistoryUpgrade(parser))
        return false;
    if (parser.isSet(sOptionNames[Opt::UPGRADE_HISTORY]) && !hasHistoryCommand
        && !parser.isSet(sOptionNames[Opt::INPUT]) && !parser.isSet(sOptionNames[Opt::AUTO_DIR])
        && !parser.isSet(sOptionNames[Opt::MONITOR_DIR]))
        return false; // that alone was asked for

    // A history command that queues nothing answers first: an inspection
    // changes nothing, not even what an earlier session left (review 66a.2).
    if (!_historyCommandQueuesPosts(parser)) {
        bool startEventLoopFromHistory = false;
        if (_handleHistoryCommand(parser, &startEventLoopFromHistory))
            return startEventLoopFromHistory;
    }

    // A daemon of the queue engine: what an earlier session left is restored,
    // as QUEUE_RESTORE says, before its first scan or watch; a classic command
    // line run claims nothing (lot C6.6b), and says so (lot C8e).
    if (_queueEngine && (isMonitoring || !_autoDirs.isEmpty()))
        _restorePersistedQueue(false);
    else if (_queueEngine && !_quiet)
        _tellLeftPosts();
    for (const QString &folder : std::exchange(_monitorFoldersAfterRestore, {})) {
        if (_folderMonitor)
            _folderMonitor->addFolder(folder);
        else
            _startMonitoring(folder);
    }

    bool startEventLoopFromHistory = false;
    if (_handleHistoryCommand(parser, &startEventLoopFromHistory))
        return startEventLoopFromHistory;

    QList<QFileInfo> filesToUpload;
    QStringList rawInputPaths;
    if (!_collectCliInputFiles(parser, filesToUpload, rawInputPaths))
        return false;

    return _startCliPosting(parser, isMonitoring, filesToUpload, rawInputPaths);
}

void NgPost::_prepareCliOutput(const QCommandLineParser &parser)
{
    // Decided before the configuration is even read, because loading it
    // already has things to say (a migrated config, for one) and stdout is
    // about to carry a record sheet someone will pipe.
    const bool jsonStdout = parser.isSet(sOptionNames[Opt::JSON])
        && (parser.isSet(sOptionNames[Opt::HISTORY]) || parser.isSet(sOptionNames[Opt::RESUME_LIST])
            || parser.isSet(QStringLiteral("resume-list")));
    const bool regeneratedNzbStdout =
        (parser.isSet(sOptionNames[Opt::REGENERATE_NZB])
         || parser.isSet(QStringLiteral("regenerate-nzb")))
        && !parser.isSet(sOptionNames[Opt::OUTPUT]);
    const bool postInfoStdout =
        (parser.isSet(sOptionNames[Opt::EXPORT_POST_INFO])
         || parser.isSet(QStringLiteral("export-post-info")))
        && !parser.isSet(sOptionNames[Opt::OUTPUT]);
    const bool checkJsonStdout = parser.isSet(sOptionNames[Opt::CHECK])
                                 && parser.isSet(sOptionNames[Opt::CHECK_JSON]);
    // --queue_list's table is data as well as its JSON.
    const bool queueStdout = parser.isSet(sOptionNames[Opt::QUEUE_LIST]);
    _stdoutIsData = queueStdout || jsonStdout || regeneratedNzbStdout || postInfoStdout
        || checkJsonStdout;
    if (_stdoutIsData)
    {
        // Everything ngPost says normally goes to _cout, from 40-odd places.
        // Rather than chase them all, the stream itself is pointed at stderr:
        // stdout is then free for the record sheet, which names it explicitly.
        _stdoutRedirect = new QFile();
        if (_stdoutRedirect->open(stderr, QIODevice::WriteOnly | QIODevice::Text))
            _cout.setDevice(_stdoutRedirect);
        else
        {
            delete _stdoutRedirect;
            _stdoutRedirect = nullptr;
        }
    }
}

bool NgPost::_loadCliConfig(const QCommandLineParser &parser)
{
    if (parser.isSet(sOptionNames[Opt::CONF]))
    {
        const QString confPath = parser.value(sOptionNames[Opt::CONF]);
        QString       err      = _parseConfig(confPath);
        if (!err.isEmpty())
        {
            _error(err, ERROR_CODE::ERR_CONF_FILE);
            return false;
        }
        _warnIfConfigWasAdoptedFrom(confPath);
    }
    else
    {
        // CLI mutation is deliberately deferred until after syntax/help and
        // version were handled. An explicit -c remains fully explicit and is
        // never used as a trigger to reorganise the default configuration.
        const PathHelper::ConfigDirMigrationResult &migration =
            PathHelper::migrateAppNamedConfigDirIfNeeded(_derivedApplicationName);
        if (migration.status == PathHelper::ConfigDirMigrationStatus::Failed)
        {
            if (parser.isSet(sOptionNames[Opt::LANG]))
                changeLanguage(parser.value(sOptionNames[Opt::LANG]).toLower());
            _reportConfigDirMigration();
            _error(tr("Configuration-folder adoption failed; ngPost stopped before using the new folder so it can retry safely next time."),
                   ERROR_CODE::ERR_CONF_FILE);
            return false;
        }
        QString err = parseDefaultConfig();
        if (!err.isEmpty())
        {
            if (parser.isSet(sOptionNames[Opt::LANG]))
                changeLanguage(parser.value(sOptionNames[Opt::LANG]).toLower());
            // A successful adoption is one-shot. Report it even if the copied
            // configuration then proves invalid, otherwise the user would
            // never learn which folder became authoritative.
            _reportConfigDirMigration();
            _error(err, ERROR_CODE::ERR_CONF_FILE);
            return false;
        }
    }

    return true;
}

void NgPost::_applyCliConfigOverrides(const QCommandLineParser &parser)
{
    // Command-line language has higher precedence than the adopted/default
    // config and must already be active for the one-time migration report.
    if (parser.isSet(sOptionNames[Opt::LANG]))
    {
        QString lang = parser.value(sOptionNames[Opt::LANG]).toLower();
        changeLanguage(lang);
    }

    // Report a default-folder adoption now that both its configuration and
    // --quiet are known. With -c the migration was deliberately not run, so
    // the cached result is simply NotNeeded.
    _reportConfigDirMigration();

    if (_quiet)
    {
        _debug = 0;
        _dispProgressBar  = false;
        _dispFilesPosting = false;
    }

    if (parser.isSet(sOptionNames[Opt::POST_DB]))
        _postDbFile = parser.value(sOptionNames[Opt::POST_DB]);

    if (_historyService)
        _historyService->configure(_historyDbPath(), _historyStorePasswords);
}

void NgPost::_parseCliDisplayOptions(const QCommandLineParser &parser)
{
    if (parser.isSet(sOptionNames[Opt::DEBUG]))
    {
        _debug = 1;
        _log(tr("Extra logs are ON\n").trimmed());
    }
    if (parser.isSet(sOptionNames[Opt::DEBUG_FULL]))
    {
        _debug = 2;
        _log(tr("Full debug logs are ON\n").trimmed());
    }

    if (parser.isSet(sOptionNames[Opt::DISP_PROGRESS]))
    {
        QString val = parser.value(sOptionNames[Opt::DISP_PROGRESS]);
        val = val.trimmed().toLower();
        if (val == "bar")
        {
            _dispProgressBar  = true;
            _dispFilesPosting = false;
            qDebug() << "Display progressbar bar\n";
        }
        else if (val == "files")
        {
            _dispProgressBar  = false;
            _dispFilesPosting = true;
            qDebug() << "Display Files when start posting\n";
        }
        else if (val == "none")
        { // force it in case in the config file something was on
            _dispProgressBar  = false;
            _dispFilesPosting = false;
        }
    }
}

bool NgPost::_startCliNzbCheck(const QCommandLineParser &parser)
{
    if (parser.isSet(sOptionNames[Opt::CHECK]))
    {
        bool const jsonReport = parser.isSet(sOptionNames[Opt::CHECK_JSON]);

        _nzbCheck = new NzbCheck();
        // NzbCheck owns a separate stdout stream for its report. Its verbose
        // traces must therefore be disabled while that stream carries JSON.
        _nzbCheck->setDebug(jsonReport ? 0 : _debug);
        // A JSON report is meant to be piped into something: keep stdout to
        // that one object, progress bar and running commentary included.
        _nzbCheck->setDispProgressBar(!jsonReport && (_dispProgressBar || _dispFilesPosting));
        _nzbCheck->setQuiet(_quiet || jsonReport);
        _nzbCheck->setJsonOutput(jsonReport);
        _nzbCheck->setCheckFull(parser.isSet(sOptionNames[Opt::CHECK_FULL]));

        // Block size, most specific source first. Anything below these is a
        // guess NzbCheck makes from the nzb itself, and says so in its report.
        _nzbCheck->setArticleSize(sArticleSize);
        _nzbCheck->setSocketTimeOut(_socketTimeOut);
        _nzbCheck->setMaxRetries(NntpArticle::nbMaxTrySending());
        if (parser.isSet(sOptionNames[Opt::PAR2_BLOCK_SIZE]))
        {
            bool     ok        = false;
            qint64 const bytes = parser.value(sOptionNames[Opt::PAR2_BLOCK_SIZE]).toLongLong(&ok);
            if (!ok || bytes <= 0)
            {
                _error(tr("Error: --%1 expects a positive number of bytes")
                               .arg(sOptionNames[Opt::PAR2_BLOCK_SIZE]),
                       ERROR_CODE::ERR_WRONG_ARG);
                return false;
            }
            _nzbCheck->setPar2BlockSize(bytes, tr("given on the command line"));
        }
        else if (_par2BlockSize > 0)
            _nzbCheck->setPar2BlockSize(_par2BlockSize, tr("from the configuration"));
        int nbArticles = _nzbCheck->parseNzb(parser.value(sOptionNames[Opt::CHECK]));
        if (nbArticles <= 0)
        {
            // parseNzb() has already said what went wrong; what matters here is
            // that the caller gets a verdict instead of a silent exit 0.
            _nzbCheck->reportUnusable(tr("the nzb file could not be read"));
            return false;
        }

        // checkPost() only ever opens connections to servers flagged for
        // checking. With none of them flagged it opens nothing, no connection
        // ever reports itself finished, and the event loop used to run forever.
        int nbCheckServers = 0;
        int nbCheckConnections = 0;
        for (NntpServerParams *srvParam : _nntpServers)
        {
            if (srvParam->nzbCheck) {
                ++nbCheckServers;
                if (srvParam->nbCons > 0)
                    nbCheckConnections += srvParam->nbCons;
            }
        }
        if (nbCheckServers == 0)
        {
            _nzbCheck->reportUnusable(
                    tr("no server is enabled for nzb checking: set 'nzbCheck = true' on at least "
                       "one [server] of your configuration"));
            return false;
        }
        if (nbCheckConnections == 0)
        {
            _nzbCheck->reportUnusable(
                    tr("the servers enabled for nzb checking have no positive connection count"));
            return false;
        }

        _nzbCheck->checkPost(_nntpServers);
        return true;
    }

    return false;
}

bool NgPost::_parseCliInputMode(const QCommandLineParser &parser, bool hasHistoryCommand)
{
    if (!hasHistoryCommand && !parser.isSet(sOptionNames[Opt::UPGRADE_HISTORY])
        && !parser.isSet(sOptionNames[Opt::INPUT]) && !parser.isSet(sOptionNames[Opt::AUTO_DIR])
        && !parser.isSet(sOptionNames[Opt::MONITOR_DIR])) {
        _error(tr("Error syntax: you should provide at least one input file or directory using the option -i, --auto or --monitor"),
               ERROR_CODE::ERR_NO_INPUT);
        return false;
    }
    if (parser.isSet(sOptionNames[Opt::DEL_AUTO]))
    {
        if ( !parser.isSet(sOptionNames[Opt::AUTO_DIR]) && !parser.isSet(sOptionNames[Opt::MONITOR_DIR]))
        {
            _error(tr("Error syntax: --rm_posted option is only available with --auto or --monitor"),
                   ERROR_CODE::ERR_DEL_AUTO);
            return false;
        }
        else
            _delAuto = true;
    }

    if (parser.isSet(sOptionNames[Opt::PACK]) || parser.isSet(sOptionNames[Opt::AUTO_COMPRESS]))
        enableAutoPacking();

    if (parser.isSet(sOptionNames[Opt::KEEP_NFO_EXTENSION]))
        _keepNfoExtension = true;
    if (parser.isSet(sOptionNames[Opt::NZB_COPY_NFO]))
        _copyNfoWithNzb = true;
    if (parser.isSet(sOptionNames[Opt::AUTO_INCLUDE_NFO]))
        _autoIncludeNfo = true;

    return true;
}

bool NgPost::_parseCliVpnOptions(const QCommandLineParser &parser)
{
    // Not options where there is no VPN integration (_isVpnOverrideOption).
    if (!VpnManager::vpnPlatformSupported())
        return true;
    if (parser.isSet(sOptionNames[Opt::VPN]) && parser.isSet(sOptionNames[Opt::NO_VPN]))
    {
        _error(tr("Error syntax: --vpn and --no_vpn are mutually exclusive"),
               ERROR_CODE::ERR_WRONG_ARG);
        return false;
    }
    if (_vpnManager
        && (parser.isSet(sOptionNames[Opt::VPN])
            || parser.isSet(sOptionNames[Opt::NO_VPN])
            || parser.isSet(sOptionNames[Opt::VPN_PROFILE])))
    {
        // Apply VPN overrides without triggering saveConfig(): the CLI is a
        // one-shot override for this run, not a config edit.
        bool vpnSignalsWereBlocked = _vpnManager->blockSignals(true);
        if (parser.isSet(sOptionNames[Opt::VPN_PROFILE]))
        {
            QString name = parser.value(sOptionNames[Opt::VPN_PROFILE]);
            if (_vpnManager->findProfileIndex(name) < 0)
            {
                _vpnManager->blockSignals(vpnSignalsWereBlocked);
                _error(tr("Error syntax: --vpn_profile '%1' does not match any profile defined in the config").arg(name),
                       ERROR_CODE::ERR_WRONG_ARG);
                return false;
            }
            _vpnManager->setActiveProfileName(name);
        }
        if (parser.isSet(sOptionNames[Opt::VPN]))
            _vpnManager->setAutoConnect(true);
        else if (parser.isSet(sOptionNames[Opt::NO_VPN]))
            _vpnManager->setAutoConnect(false);
        _vpnManager->blockSignals(vpnSignalsWereBlocked);
    }

    return true;
}

bool NgPost::_parseCliPackingOptions(const QCommandLineParser &parser)
{
    if (parser.isSet(sOptionNames[Opt::COMPRESS]))
        _doCompress = true;
    if (parser.isSet(sOptionNames[Opt::GEN_PAR2]))
        _doPar2 = true;
    if (parser.isSet(sOptionNames[Opt::GEN_NAME]))
        _genName = true;
    if (parser.isSet(sOptionNames[Opt::GEN_PASS]))
        _genPass = true;
    if (parser.isSet(sOptionNames[Opt::RAR_NO_ROOT_FOLDER]))
        _rarNoRootFolder = true;

    if (parser.isSet(sOptionNames[Opt::AUTO_DIR]))
    {
        if (!_doCompress && !_doPar2)
        {
            _error(tr("Error syntax: --auto only works with --compress or --gen_par2 or --pack with at least the keywords COMPRESS or GEN_PAR2 in PACK config"),
                   ERROR_CODE::ERR_AUTO_NO_COMPRESS);
            return false;
        }
        for (const QString &filePath : parser.values(sOptionNames[Opt::AUTO_DIR]))
        {
            QFileInfo fi(filePath);
            if (!fi.exists() || !fi.isDir())
            {
                _error(tr("Error syntax: --auto only uses folders as argument..."),
                       ERROR_CODE::ERR_AUTO_INPUT);
                return false;
            }
            else
            {
                _autoDirs << QDir(fi.absoluteFilePath());
                if (!_doCompress) {
                    // only genPar2 => only accept files
                    QStringList subFolders = _autoDirs.last().entryList(QDir::Dirs|QDir::NoDotAndDotDot);
                    if (subFolders.size())
                        _error(tr("Error: you can only --auto without compression on folders that DON'T have any subfolders.\nThat's not the case for '%1' which contains folders: %2").arg(
                                   fi.fileName(), subFolders.join(", ")));
                }
            }
        }
    }

    return true;
}

bool NgPost::_parseCliMonitorOptions(const QCommandLineParser &parser, bool &isMonitoring)
{
    if (parser.isSet(sOptionNames[Opt::MONITOR_DIR]))
    {
        if (!_doCompress && (!_doPar2 || !_monitorIgnoreDir))
        {
            _error(tr("Error syntax: --monitor only works with --compress or with --gen_par2 ONLY IF MONITOR_IGNORE_DIR is enabled in config (--pack can be used)"),
                   ERROR_CODE::ERR_MONITOR_NO_COMPRESS);
            return false;
        }
        for (const QString &filePath : parser.values(sOptionNames[Opt::MONITOR_DIR]))
        {
            QFileInfo fi(filePath);
            if (!fi.exists() || !fi.isDir())
            {
                _error(tr("Error syntax: --monitor only uses folders as argument..."),
                       ERROR_CODE::ERR_MONITOR_INPUT);
                return false;
            }
            else
            {
                _cout << "[FolderMonitor] " << tr("start monitoring: ") << fi.absoluteFilePath()
                      << " (delay: " << FoldersMonitorForNewFiles::sMSleep.load() << "ms)\n"
                      << MB_FLUSH;
                isMonitoring = true;
                // Watched only once the options are all valid, the history is
                // agreed upon and the start-up restoration done (lot C6.6b).
                _monitorFoldersAfterRestore << fi.absoluteFilePath();
            }
        }
    }

    return true;
}

bool NgPost::_parseCliArticleOptions(const QCommandLineParser &parser)
{
    if (parser.isSet(sOptionNames[Opt::OBFUSCATE]))
    {
        _obfuscateArticles = true;
        _cout << tr("Do article obfuscation (the subject of each Article will be a UUID)\n") << MB_FLUSH;
    }

    if (parser.isSet(sOptionNames[Opt::OBFUSCATE_FILENAME])
        || parser.isSet(QStringLiteral("obfuscate-filename")))
    {
        _obfuscateFileName = true;
        _cout << tr("Do file name obfuscation (the input files are renamed before compression)\n")
              << MB_FLUSH;
    }


    if (parser.isSet(sOptionNames[Opt::THREAD]))
    {
        bool ok;
        _nbThreads = parser.value(sOptionNames[Opt::THREAD]).toInt(&ok);
        if (_nbThreads < 1)
            _nbThreads = 1;
        if (!ok)
        {
            _error(tr("You should give an integer for the number of threads (option -t)"),
                   ERROR_CODE::ERR_NB_THREAD);
            return false;
        }
    }

    return true;
}

bool NgPost::_parseCliPostInfoOptions(const QCommandLineParser &parser)
{
    if (parser.isSet(sOptionNames[Opt::POST_INFO_TEMPLATE]))
    {
        // From the command line a relative path is relative to where the user
        // stands, not to the configuration folder.
        _postInfoTemplate        = parser.value(sOptionNames[Opt::POST_INFO_TEMPLATE]);
        _postInfoTemplateFromCli = true;
    }
    if (parser.isSet(sOptionNames[Opt::POST_INFO_OUTPUT]))
    {
        const QString val = parser.value(sOptionNames[Opt::POST_INFO_OUTPUT]);
        if (val.trimmed().isEmpty())
        {
            _error(tr("Error: --post_info_output can't be empty"), ERROR_CODE::ERR_WRONG_ARG);
            return false;
        }
        _postInfoOutput = val;
        _postInfoOutputFromCli = true;
    }

    if (parser.isSet(sOptionNames[Opt::NO_POST_INFO])
        || parser.isSet(QStringLiteral("no-post-info")))
        _noPostInfo = true;

    if (parser.isSet(sOptionNames[Opt::POST_INFO_ONLY_ON_SUCCESS]))
        _postInfoOnlySuccess = true;
    if (parser.isSet(sOptionNames[Opt::NO_POST_INFO_ONLY_ON_SUCCESS]))
        _postInfoOnlySuccess = false;

    return true;
}

bool NgPost::_parseCliPostCommandOptions(const QCommandLineParser &parser)
{
    if (parser.isSet(sOptionNames[Opt::NZB_POST_CMD]))
    {
        // Replace rather than append: the command line overrides the
        // configuration file, it does not add to it.
        _nzbPostCmd = parser.values(sOptionNames[Opt::NZB_POST_CMD]);
    }

    if (parser.isSet(sOptionNames[Opt::POST_CMD_TIMEOUT]))
    {
        bool ok = false;
        int nb = parser.value(sOptionNames[Opt::POST_CMD_TIMEOUT]).toInt(&ok);
        if (!ok || nb < 0)
        {
            _error(tr("Error: --post_cmd_timeout expects a number of seconds (0 = no limit)"),
                   ERROR_CODE::ERR_WRONG_ARG);
            return false;
        }
        _postCmdTimeoutSec = nb;
    }

    if (parser.isSet(sOptionNames[Opt::POST_CMD_FAIL_IS_ERROR]))
        _postCmdFailIsError = true;
    if (parser.isSet(sOptionNames[Opt::NO_POST_CMD_FAIL_IS_ERROR]))
        _postCmdFailIsError = false;

    if (parser.isSet(sOptionNames[Opt::POST_CMD_EXPOSE_PASSWORD]))
        _postCmdExposePassword = true;
    if (parser.isSet(sOptionNames[Opt::NO_POST_CMD_EXPOSE_PASSWORD]))
        _postCmdExposePassword = false;

    if (parser.isSet(sOptionNames[Opt::NZB_UPLOAD_TIMEOUT]))
    {
        bool ok = false;
        int nb = parser.value(sOptionNames[Opt::NZB_UPLOAD_TIMEOUT]).toInt(&ok);
        if (!ok || nb < 0)
        {
            _error(tr("Error: --nzb_upload_timeout expects a number of seconds (0 = no limit)"),
                   ERROR_CODE::ERR_WRONG_ARG);
            return false;
        }
        _nzbUploadTimeoutSec = nb;
    }

    if (parser.isSet(sOptionNames[Opt::NZB_UPLOAD_URL]))
    {
        QString urlError;
        _setNzbUploadUrl(parser.value(sOptionNames[Opt::NZB_UPLOAD_URL]), urlError);
        if (!urlError.isEmpty())
        {
            _error(urlError.trimmed(), ERROR_CODE::ERR_WRONG_ARG);
            return false;
        }
    }

    if (parser.isSet(sOptionNames[Opt::POST_HISTORY]))
    {
        QString histError;
        _setPostHistoryFile(parser.value(sOptionNames[Opt::POST_HISTORY]), histError);
        if (!histError.isEmpty())
        {
            _error(histError.trimmed(), ERROR_CODE::ERR_WRONG_ARG);
            return false;
        }
    }

    // Both paths converge here: the separator is final by now.
    _ensurePostHistoryHeader();

    return true;
}

bool NgPost::_parseCliMetadataOptions(const QCommandLineParser &parser)
{
    if (parser.isSet(sOptionNames[Opt::META]))
    {
        for (const QString &meta : parser.values(sOptionNames[Opt::META]))
        {
            if (!_addMeta(meta, MetaScope::Nzb))
                return false;
        }
    }

    if (parser.isSet(sOptionNames[Opt::POST_META]))
    {
        for (const QString &meta : parser.values(sOptionNames[Opt::POST_META]))
        {
            if (!_addMeta(meta, MetaScope::Local))
                return false;
        }
    }


    if (parser.isSet(sOptionNames[Opt::GROUPS]))
        updateGroups(parser.value(sOptionNames[Opt::GROUPS]));

    if (parser.isSet(sOptionNames[Opt::FROM]))
    {
        QString val = parser.value(sOptionNames[Opt::FROM]);
        QRegularExpression email("\\w+@\\w+\\.\\w+");
        if (!email.match(val).hasMatch())
            val += "@ngPost.com";
        val = escapeXML(val);
        _from = val.toStdString();
    }


    if (parser.isSet(sOptionNames[Opt::GEN_FROM]))
    {
        _genFrom = true;
        if (_debug)
            _cout << tr("Generate new random poster for each post") << "\n" << MB_FLUSH;
    }
    else if (_from.empty())
        _from = randomStdFrom();


    return true;
}

bool NgPost::_parseCliArticleSizeOptions(const QCommandLineParser &parser)
{
    if (parser.isSet(sOptionNames[Opt::MSG_ID]))
        sArticleIdSignature = escapeXML(parser.value(sOptionNames[Opt::MSG_ID])).toStdString();

    if (parser.isSet(sOptionNames[Opt::ARTICLE_SIZE]))
    {
        bool ok;
        int size = parser.value(sOptionNames[Opt::ARTICLE_SIZE]).toInt(&ok);
        if (ok && size > 0)
            sArticleSize = size;
        else
        {
            _error(tr("ARTICLE_SIZE must be a positive integer"),
                   ERROR_CODE::ERR_ARTICLE_SIZE);
            return false;
        }
    }

    if (parser.isSet(sOptionNames[Opt::NB_RETRY]))
    {
        bool ok;
        ushort nbRetry = parser.value(sOptionNames[Opt::NB_RETRY]).toUShort(&ok);
        if (ok)
            NntpArticle::setNbMaxRetry(nbRetry);
        else
        {
            _error(tr("You should give an unisgned integer for the number of retry for posting an Article (option -r)"),
                   ERROR_CODE::ERR_NB_RETRY);
            return false;
        }
    }


    return true;
}

bool NgPost::_parseCliArchiveOptions(const QCommandLineParser &parser)
{
    // compression section
    if (parser.isSet(sOptionNames[Opt::TMP_DIR]))
        _tmpPath = parser.value(sOptionNames[Opt::TMP_DIR]);
    if (parser.isSet(sOptionNames[Opt::RAR_PATH])) {
        _rarPath = parser.value(sOptionNames[Opt::RAR_PATH]);
        // The executable's name tells its engine; a name that says neither keeps RAR_TOOL.
        const QString archiver = externaltool::archiverForFile(_rarPath);
        if (!archiver.isEmpty())
            _rarTool = archiver;
    }
    if (parser.isSet(sOptionNames[Opt::RAR_SIZE]))
    {
        bool ok;
        uint nb = parser.value(sOptionNames[Opt::RAR_SIZE]).toUInt(&ok);
        if (ok)
            _rarSize = nb;
    }
    if (parser.isSet(sOptionNames[Opt::RAR_MAX]))
    {
        _useRarMax = true;
        bool ok;
        uint nb = parser.value(sOptionNames[Opt::RAR_MAX]).toUInt(&ok);
        if (!ok || nb == 0 || nb > uint(INT_MAX))
        {
            _error(tr("RAR_MAX must be a positive integer no greater than 2147483647."), ERROR_CODE::ERR_WRONG_ARG);
            return false;
        }
        _rarMax = nb;
    }
    return true;
}

bool NgPost::_parseCliPar2Options(const QCommandLineParser &parser)
{
    if (parser.isSet(sOptionNames[Opt::PAR2_PCT]))
    {
        bool ok;
        uint nb = parser.value(sOptionNames[Opt::PAR2_PCT]).toUInt(&ok);
        if (ok)
        {
            _par2Pct = nb;
            _par2PctDefault = nb;
            if (nb > 0)
                _doPar2 = true;
        }
    }
    if (parser.isSet(sOptionNames[Opt::PAR2_PATH]))
    {
        QString val = parser.value(sOptionNames[Opt::PAR2_PATH]);
        // An explicit CLI path must fail clearly if missing, never execute an
        // unrelated auto-detected binary. A recognizable executable also
        // overrides the configured engine; unnamed wrappers keep PAR2_TOOL.
        // Either way it replaces the engine the configuration fell back to: the
        // path of the configured engine, found elsewhere, runs with its own
        // arguments again.
        _par2ToolFallback = par2::Tool::Auto;
        par2::Tool tool;
        if (par2::parseTool(externaltool::toolForFile(val), tool)) {
            const auto previous = _par2Tool == par2::Tool::Auto ? par2::detectTool(_par2Path)
                                                                : _par2Tool;
            if (tool != previous) {
                // One-shot option: PAR2_TOOL, PAR2_ARGS and PAR2_BLOCK_SIZE
                // belong to the other engine and stay as they are -- a save
                // that follows must not write this run's choice into the file.
                // Only the run changes engine, and its switches with it.
                if (!par2ArgsConfigured().isEmpty())
                    _error(tr("--par2_path selects %1 instead of %2, so the par2 arguments of your "
                              "configuration are ignored for this run and %1 runs with its own "
                              "defaults. The configuration is left as it is.")
                               .arg(par2::toolName(tool), par2::toolName(previous)));
                _par2ToolFallback = tool;
            }
        }
        _par2Path = val;
    }

    if (_doPar2 && _par2Pct == 0 && par2ArgsInUse().isEmpty()) {
        _error(tr("Error: can't generate par2 if the redundancy percentage is null or PAR2_ARGS is not provided...\nEither use --par2_pct or set PAR2_PCT or PAR2_ARGS in the config file."),
               ERROR_CODE::ERR_PAR2_ARGS);
        return false;
    }

    return true;
}

void NgPost::_parseCliArchiveNameOptions(const QCommandLineParser &parser)
{
    if (parser.isSet(sOptionNames[Opt::RAR_NAME]))
        _rarName = parser.value(sOptionNames[Opt::RAR_NAME]);
    if (parser.isSet(sOptionNames[Opt::RAR_PASS]))
    {
        _rarPass      = parser.value(sOptionNames[Opt::RAR_PASS]);
        _rarPassFixed = _rarPass;
    }

    if (parser.isSet(sOptionNames[Opt::LENGTH_NAME]))
    {
        bool ok;
        uint nb = parser.value(sOptionNames[Opt::LENGTH_NAME]).toUInt(&ok);
        if (ok)
            _lengthName = nb;
    }
    if (parser.isSet(sOptionNames[Opt::LENGTH_PASS]))
    {
        bool ok;
        uint nb = parser.value(sOptionNames[Opt::LENGTH_PASS]).toUInt(&ok);
        if (ok)
            _lengthPass = nb;
    }
}

bool NgPost::_parseCliServerList(const QCommandLineParser &parser)
{
    if (parser.isSet(sOptionNames[Opt::SERVER]))
    {
        qDeleteAll(_nntpServers);
        _nntpServers.clear();
        QRegularExpression regExp(sNntpServerStrRegExp,  QRegularExpression::CaseInsensitiveOption);
        for (const QString &serverParam : parser.values(sOptionNames[Opt::SERVER]))
        {
            QRegularExpressionMatch match = regExp.match(serverParam);
            if (match.hasMatch() && match.captured(5).toUShort() > 0) // 0 above 65535 too
            {
                bool    auth  = !match.captured(1).isEmpty();
                QString user  = match.captured(2);
                QString pass  = match.captured(3);
                QString host  = match.captured(4);
                ushort  port  = match.captured(5).toUShort();
                int     nbCon = match.captured(6).toInt();
                bool    ssl   = match.captured(7).isEmpty();
#ifdef __DEBUG__
                qDebug() << "NNTP Server:" << host << ":" << port
                         << ", connections:" << nbCon << ", ssl:" << ssl
                         << ", authentication set:" << auth;
#endif
                NntpServerParams *server = new NntpServerParams(host,
                                                                port,
                                                                auth,
                                                                user.toStdString(),
                                                                pass.toStdString(),
                                                                nbCon,
                                                                ssl);
                _nntpServers << server;
            } else {
                // Its rank, not its text: that may hold a password.
                _error(tr("Syntax error on server details for %1, the format should be: %2")
                           .arg(QStringLiteral("#%1").arg(_nntpServers.size() + 1),
                                "(<user>:<pass>@@@)?<host>:<port>:<nbCons>:(no)?ssl"),
                       ERROR_CODE::ERR_SERVER_REGEX);
                return false;
            }
        }
    }

    return true;
}

bool NgPost::_parseCliSingleServer(const QCommandLineParser &parser)
{
    // Server Section under
    // check if the server params are given in the command line
    if (parser.isSet(sOptionNames[Opt::HOST]))
    {
        QString host = parser.value(sOptionNames[Opt::HOST]);


        if (!parser.isSet(sOptionNames[Opt::SERVER])) {
            qDeleteAll(_nntpServers);
            _nntpServers.clear();
        }
        NntpServerParams *server = new NntpServerParams(host);
        _nntpServers << server;

        if (parser.isSet(sOptionNames[Opt::SSL]))
        {
            server->useSSL = true;
            server->port = NntpServerParams::sDefaultSslPort;
        }

        if (parser.isSet(sOptionNames[Opt::PORT]))
        {
            bool ok;
            ushort port = parser.value(sOptionNames[Opt::PORT]).toUShort(&ok);
            if (ok)
                server->port = port;
            else
            {
                _error(tr("You should give an integer for the port (option -P)"),
                       ERROR_CODE::ERR_SERVER_PORT);
                return false;
            }
        }

        if (parser.isSet(sOptionNames[Opt::USER]))
        {
            server->auth = true;
            server->user = parser.value(sOptionNames[Opt::USER]).toStdString();

            if (parser.isSet(sOptionNames[Opt::PASS]))
                server->pass = parser.value(sOptionNames[Opt::PASS]).toStdString();

        }

        if (parser.isSet(sOptionNames[Opt::CONNECTION]))
        {
            bool ok;
            int nbCons = parser.value(sOptionNames[Opt::CONNECTION]).toInt(&ok);
            if (ok)
                server->nbCons = nbCons;
            else
            {
                _error(tr("You should give an integer for the number of connections (option -n)"),
                       ERROR_CODE::ERR_SERVER_CONS);
                return false;
            }
        }
    }


    return true;
}

bool NgPost::_collectCliInputFiles(const QCommandLineParser &parser,
                                   QList<QFileInfo> &filesToUpload,
                                   QStringList &rawInputPaths)
{
    QStringList filesPath;
    // The raw -i values, before a folder is expanded into its files: this is
    // what the user actually asked to post, and the only thing that can feed
    // __sourcePath__ or protect a source file from being overwritten.
    for (const QString &filePath : parser.values(sOptionNames[Opt::INPUT]))
    {
        rawInputPaths << QFileInfo(filePath).absoluteFilePath();
        QFileInfo fileInfo(filePath);
        if (!fileInfo.exists() || !fileInfo.isReadable())
        {
            _error(tr("Error: the input file '%1' is not readable...").arg(filePath),
                   ERROR_CODE::ERR_INPUT_READ);
            return false;
        }
        else
        {
            if (_nzbName.isEmpty())
                setNzbName(fileInfo); // The first file will be used
            if (fileInfo.isFile())
            {
                filesToUpload << fileInfo;
                filesPath     << fileInfo.absoluteFilePath();
                if (_debug)
                    _log(tr("+ File to %2: %1").arg(fileInfo.fileName()).arg(_doCompress?tr("compress"):tr("post")));
            }
            else
            {
                if (_doCompress)
                {
                    if (_debug)
                        _log(tr("+ Adding folder to Compress: %1").arg(fileInfo.absoluteFilePath()));
                    filesToUpload << fileInfo;
                    filesPath     << fileInfo.absoluteFilePath();
                }
                else {
                    QDir dir(fileInfo.absoluteFilePath());
                    for (const QFileInfo &subFile : dir.entryInfoList(QDir::Files, QDir::Name))
                    {
                        if (subFile.isReadable())
                        {
                            filesToUpload << subFile;
                            filesPath     << subFile.absoluteFilePath();
                            if (_debug)
                                _log(tr("+ subFile to post: %1").arg(subFile.fileName()));
                        }
                        else
                        {
                            _error(tr("Error: the input file '%1' is not readable...").arg(subFile.absoluteFilePath()),
                                   ERROR_CODE::ERR_INPUT_READ);
                            return false;
                        }
                    }

                    if (filesToUpload.isEmpty())
                    {
                        _error(tr("Error: the input folder '%1' has no files... (no recursivity without --compress)").arg(fileInfo.absoluteFilePath()),
                               ERROR_CODE::ERR_INPUT_READ);
                        return false;
                    }
                }
            }
        }
    }


    return true;
}

bool NgPost::_startCliPosting(const QCommandLineParser &parser,
                              bool isMonitoring,
                              const QList<QFileInfo> &filesToUpload,
                              const QStringList &rawInputPaths)
{
    if (parser.isSet("o"))
    {
        QFileInfo nzb(parser.value(sOptionNames[Opt::OUTPUT]));
        setNzbName(nzb);
        _nzbPath = nzb.absolutePath();
    }

    if (_rarName.isEmpty())
        _rarName = _nzbName;

    if (_doCompress)
    {
        if (_genName)
            _rarName = randomName(_lengthName);

        if (_genPass)
        {
            _rarPass = randomPass(_lengthPass);
            _declaredPassword.clear(); // the real archive password wins
        }
    }

#ifdef __DEBUG__
    _dumpParams();
#endif


    if (filesToUpload.isEmpty() && _autoDirs.isEmpty() && !isMonitoring)
    {
        _error(tr("Nothing to do..."));
        return false;
    }

    if (filesToUpload.size())
    { // input files provided with -i
        QString nzbFilePath = nzbPath();
        if (!nzbFilePath.endsWith(".nzb"))
            nzbFilePath += ".nzb";
        PostingJobOptions options = _baseJobOptions();
        options.nzbFilePath       = nzbFilePath;
        options.files             = filesToUpload;
        options.inputPaths        = rawInputPaths;
        if (_queueEngine) {
            _normalizeLegacyPosts(); // a classic run: only what nobody holds
            if (!admitPost(options, queue::Origin::Cli).accepted) {
                // Not posted: never a success, whatever the reason (74.4).
                if (_err == ERROR_CODE::NONE)
                    _err = ERROR_CODE::ERR_HISTORY;
                // Nothing would ever end the event loop of this run.
                if (_autoDirs.isEmpty() && !isMonitoring)
                    return false;
            }
        } else
            startPostingJob(new PostingJob(this, options));
    }

    if (_autoDirs.size())
    {
        for (const QDir &dir : _autoDirs)
        {
            _cout << "===> Auto dir: " << dir.absolutePath() << "\n" << MB_FLUSH;
            for (const QFileInfo & fileInfo : dir.entryInfoList(QDir::Files|QDir::Dirs|QDir::NoDotAndDotDot, QDir::Name))
                _post(fileInfo, _monitor_nzb_folders ? QDir(fileInfo.absolutePath()).dirName() : QString());
        }
    }

    // Whatever was refused, the event loop that starts now looks once at what
    // is left: nothing means the end of the run, with its error code.
    if (_queueEngine)
        QMetaObject::invokeMethod(this, &NgPost::maybeFinishApplication, Qt::QueuedConnection);
    return true;
}

void NgPost::setNzbName(const QFileInfo &fileInfo)
{
    _nzbName = fileInfo.isDir() ? QDir(fileInfo.absoluteFilePath()).dirName() : fileInfo.completeBaseName();
    if (_removeAccentsOnNzbFileName)
    {
        _nzbName.replace(QRegularExpression("[ÀÁÂÃÄÅ]"), "A");
        _nzbName.replace(QRegularExpression("[àáâãäå]"), "a");
        _nzbName.replace("Ç","C");
        _nzbName.replace("ç","c");
        _nzbName.replace(QRegularExpression("[ÈÉÊË]"),   "E");
        _nzbName.replace(QRegularExpression("[èéêë]"),   "e");
        _nzbName.replace(QRegularExpression("[ÌÍÎÏ]"),   "I");
        _nzbName.replace(QRegularExpression("[ìíîï]"),   "i");
        _nzbName.replace("Ñ","N");
        _nzbName.replace("ñ","n");
        _nzbName.replace(QRegularExpression("[ÒÓÔÕÖØ]"), "O");
        _nzbName.replace(QRegularExpression("[òóôõöø]"), "o");
        _nzbName.replace(QRegularExpression("[ÙÚÛÜ]"),   "U");
        _nzbName.replace(QRegularExpression("[ùúûü]"),   "u");
        _nzbName.replace(QRegularExpression("[ÿý]"),     "y");
        _nzbName.replace(QRegularExpression("[^A-Za-z0-9\\.,_\\-\\(\\)\\[\\]\\{\\}!#&'\\+ ]"), "");
    }
}

QString NgPost::nzbPath(const QString &monitorFolder)
{
    if (monitorFolder.isEmpty())
        return nzbPath();
    else
    {
        QString path;
        if (_nzbPath.isEmpty())
            path = monitorFolder;
        else
            path = QString("%1/%2").arg(_nzbPath, monitorFolder);
        QDir dir(path);
        if (!dir.exists())
            QDir().mkdir(path);

        return QString("%1/%2").arg(path, _nzbName);
    }
}


//! Before "[server]" blocks existed, a configuration put its single server's
//! keys at the top level, and _parseConfig() still reads them that way. The
//! merge needs the same list: writing such a key above the sections again would
//! add a second server on the next start.
//! Every key of the server section of _parseConfig(), and only those: that
//! function creates the server a top-level key implies before writing into it,
//! so a key missing here would be written through a null pointer.
QStringList const &NgPost::topLevelServerKeys()
{
    static QStringList const keys{
        sOptionNames[Opt::HOST],      sOptionNames[Opt::PORT],
        sOptionNames[Opt::SSL],       sOptionNames[Opt::ENABLED],
        sOptionNames[Opt::NZBCHECK],  sOptionNames[Opt::SERVER_USE_VPN].toLower(),
        sOptionNames[Opt::USER],      sOptionNames[Opt::PASS],
        sOptionNames[Opt::CONNECTION]
    };
    return keys;
}

QString NgPost::_queueRestoreLine() const
{
    switch (_queueRestore) {
    case QueueRestore::Ask: return QStringLiteral("QUEUE_RESTORE = ask");
    case QueueRestore::Paused: return QStringLiteral("QUEUE_RESTORE = paused");
    case QueueRestore::Auto: return QStringLiteral("QUEUE_RESTORE = auto");
    case QueueRestore::Never: return QStringLiteral("QUEUE_RESTORE = never");
    case QueueRestore::Default: break;
    }
    return QStringLiteral("#QUEUE_RESTORE = ask");
}

bool NgPost::isKnownSetting(QString const &key)
{
    // These commands are the command line's only (lot C8): a line of the
    // file under one of their names is the user's, kept as any other.
    static QSet<QString> const names = [] {
        QSet<QString> all(sOptionNames.cbegin(), sOptionNames.cend());
        for (const Opt command :
             { Opt::QUEUE_LIST, Opt::QUEUE_DROP, Opt::QUEUE_MOVE, Opt::UPGRADE_HISTORY })
            all.remove(sOptionNames[command]);
        return all;
    }();
    return names.contains(key);
}

bool NgPost::isRepeatedSetting(const QString &key)
{
    return key == sOptionNames[Opt::NZB_POST_CMD] || key == sOptionNames[Opt::DISP_PROGRESS];
}

bool NgPost::isSecretSetting(QString const &key)
{
    // RAR_EXTRA carries -hp<password> as well as it carries -m0: SecretMasker
    // hides it on the archiver's command line, so the merge must not print it
    // either. A command line, SHUTDOWN_CMD as NZB_POST_CMD, can hold any token.
    static QStringList const secrets{
        sOptionNames[Opt::RAR_PASS],       sOptionNames[Opt::PASS],
        sOptionNames[Opt::USER],           sOptionNames[Opt::PROXY_SOCKS5],
        sOptionNames[Opt::NZB_UPLOAD_URL], sOptionNames[Opt::NZB_POST_CMD],
        sOptionNames[Opt::RAR_EXTRA],      sOptionNames[Opt::SHUTDOWN_CMD]
    };
    return secrets.contains(key);
}

QStringList const &NgPost::vpnProfileKeys()
{
    static QStringList const keys{ sOptionNames[Opt::VPN_PROFILE_NAME],
                                   sOptionNames[Opt::VPN_PROFILE_BACKEND],
                                   sOptionNames[Opt::VPN_PROFILE_CONFIG_FILE],
                                   sOptionNames[Opt::VPN_PROFILE_HAS_AUTH] };
    return keys;
}

//! The values of AUTO_PASS. Unset has none: it is the absent line.
static QMap<NgPost::AutoPass, QString> const &autoPassNames()
{
    static QMap<NgPost::AutoPass, QString> const names{
        { NgPost::AutoPass::None, QStringLiteral("none") },
        { NgPost::AutoPass::Random, QStringLiteral("random") },
        { NgPost::AutoPass::Default, QStringLiteral("default") }
    };
    return names;
}

static NgPost::AutoPass autoPassFromName(QString const &name)
{
    return autoPassNames().key(name.trimmed().toLower(), NgPost::AutoPass::Unset);
}

//! Walk a configuration text the way _parseConfig() reads it, and sort each
//! "key = value" line: a setting, or a line of the block it stands in. Blocks do
//! not end: a [server] block owns the server keys that follow it, a
//! [vpn_profile] block those and its own four, and any other key is a setting
//! wherever it is -- appended at the end of the file, for one. Server keys above
//! the first block are the legacy single server: they stay with the settings,
//! where the merge recognises them.
static void splitConfigText(QString const &text,
                            QStringList const &serverKeys,
                            QStringList const &profileKeys,
                            QMap<QString, QString> *settings,
                            QStringList *sections,
                            QStringList *legacyServer = nullptr)
{
    enum class Area {
        Settings,
        Server,
        VpnProfile
    } area = Area::Settings;
    for (QString const &raw : text.split(QLatin1Char('\n'))) {
        QString const line = raw.trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#'))
            || line.startsWith(QLatin1Char('/')))
            continue;
        // Only the two headers the parser knows. Any other [name] line has no
        // '=' and is dropped below, as the parser drops it.
        bool const server = line == QLatin1String("[server]");
        if (server || line == QLatin1String("[vpn_profile]")) {
            area = server ? Area::Server : Area::VpnProfile;
            if (sections)
                *sections << line;
            continue;
        }
        int const equal = line.indexOf(QLatin1Char('='));
        // A proxy without its key is no setting to keep, nor to name in the
        // log: read as the proxy, it is written back with it.
        if (equal <= 0 || NgPost::isProxyWithoutKey(line))
            continue;
        QString const key = line.left(equal).trimmed().toLower();
        bool const owned = (area != Area::Settings && serverKeys.contains(key))
            || (area == Area::VpnProfile && profileKeys.contains(key));
        if (owned) {
            if (sections)
                *sections << line;
        } else if (settings) {
            // One line per command: all of them are the setting, in their order.
            const QString value = line.mid(equal + 1).trimmed();
            const auto known = settings->find(key);
            if (known != settings->end() && NgPost::isRepeatedSetting(key))
                *known += QLatin1Char('\n') + value;
            else
                settings->insert(key, value);
        }
        if (legacyServer && area == Area::Settings && serverKeys.contains(key))
            // In their order: "ssl" sets a port that "port" may change.
            *legacyServer << key + QStringLiteral(" = ") + line.mid(equal + 1).trimmed();
    }
}

//! Sections are deliberately not merged: two [server] blocks have no identity a
//! merge could rely on. The settings among them are, like any other.
QMap<QString, QString> NgPost::topLevelSettings(QString const &text)
{
    QMap<QString, QString> settings;
    splitConfigText(text, topLevelServerKeys(), vpnProfileKeys(), &settings, nullptr);
    return settings;
}

QString NgPost::sectionsText(QString const &text)
{
    QStringList sections;
    // The single server of a file older than [server] blocks is one of them.
    QStringList legacy;
    splitConfigText(text, topLevelServerKeys(), vpnProfileKeys(), nullptr, &sections, &legacy);
    if (!legacy.isEmpty())
        sections = QStringList(QStringLiteral("[server]")) + legacy + sections;
    return sections.join(QLatin1Char('\n'));
}

//! Put \a value on the line of \a key, above the first section: on its own
//! line when it has one, just under the commented example the writer leaves
//! when the setting is empty (so the explanation above still applies), else on
//! a line inserted before the sections, with the other settings -- wherever the
//! user wrote it, since \a text is the file as ngPost writes it.
static void removeTopLevelLine(QString &text, QString const &key);
static void setTopLevelValue(QString &text,
                             QString const &key,
                             QString const &value,
                             QString const &insertedHeader)
{
    // Several lines are placed as one: the last one first, each of the others
    // over it by the same rule.
    if (NgPost::isRepeatedSetting(key))
        removeTopLevelLine(text, key);
    QStringList lines = text.split(QLatin1Char('\n'));
    int sections = lines.size(), commented = -1;
    for (int i = 0; i < lines.size(); ++i) {
        QString const line = lines.at(i).trimmed();
        // The commented [server] and [vpn_profile] examples end the settings
        // area just as a real block does: a line added under them reads as
        // belonging to whatever section the user uncomments there next.
        if (line.startsWith(QLatin1Char('[')) || line.startsWith(QLatin1String("#["))) {
            sections = i;
            break;
        }
        int const equal = lines.at(i).indexOf(QLatin1Char('='));
        if (equal <= 0)
            continue;
        QString const name = lines.at(i).left(equal).trimmed();
        if (name.compare(key, Qt::CaseInsensitive) == 0) {
            lines[i] = lines.at(i).left(equal + 1) + QLatin1Char(' ') + value;
            text = lines.join(QLatin1Char('\n'));
            return;
        }
        if (name.startsWith(QLatin1Char('#'))
            && name.mid(1).trimmed().compare(key, Qt::CaseInsensitive) == 0)
            commented = i; // the last example wins: that is where the writer puts the real line
    }
    const QString name = key.toUpper() + QLatin1String(" = ");
    const QString line = name + QString(value).replace(QLatin1Char('\n'), QLatin1Char('\n') + name);
    int header = -1;
    for (int i = 0; i < sections && header < 0; ++i)
        if (lines.at(i) == insertedHeader)
            header = i;
    if (commented >= 0)
        lines.insert(commented + 1, line);
    else if (header >= 0) {
        // One header for every line kept this way, the new one at the end.
        int end = header + 1;
        while (end < sections && !lines.at(end).trimmed().isEmpty())
            ++end;
        lines.insert(end, line);
    } else
        for (QString const &added : QStringList{ QString(), insertedHeader, line })
            lines.insert(sections++, added);
    text = lines.join(QLatin1Char('\n'));
}

//! Drop the line of \a key from the settings area: a line the user commented
//! out or deleted must not come back active on the next save.
static void removeTopLevelLine(QString &text, QString const &key)
{
    QStringList lines = text.split(QLatin1Char('\n'));
    // Every occurrence: the parser keeps the last line of a repeated key, so
    // leaving one behind would bring the setting back on the next start.
    for (int i = 0; i < lines.size();) {
        QString const line = lines.at(i).trimmed();
        if (line.startsWith(QLatin1Char('[')) || line.startsWith(QLatin1String("#[")))
            break;
        int const equal = lines.at(i).indexOf(QLatin1Char('='));
        if (equal > 0 && lines.at(i).left(equal).trimmed().compare(key, Qt::CaseInsensitive) == 0)
            lines.removeAt(i);
        else
            ++i;
    }
    text = lines.join(QLatin1Char('\n'));
}

//! UPDATE_CHANNEL edited in the file; no value once its line is commented out.
static bool adoptUpdateChannel(UpdateChecker *checker, const QString &value)
{
    const auto channel = UpdateChecker::channelFromName(value);
    if (!channel && !value.isEmpty())
        return false;
    checker->chooseChannel(channel);
    return true;
}

static bool adoptUiTheme(QString &theme, const QString &value)
{
    if (!isUiTheme(value))
        return false;
    theme = value.trimmed().toLower();
    return true;
}

bool NgPost::_adoptConfigValue(QString const &key, QString const &value)
{
    // Only the settings that are nothing but a value in memory. A path, an
    // engine or a VPN profile is resolved once, at startup: taking one here
    // would leave _par2Path, the engine fallback or the tunnel pointing at the
    // previous choice, which is worse than waiting for the next start.
    // Nor a value a window owns, which the next save would read back from it and
    // quietly revert the file with: the Auto Posting tab's AUTO_* lines.
    // LENGTH_NAME and LENGTH_PASS are defaults, which no tab writes.
    // Read exactly as _parseConfig() reads it, so adopting a line and restarting
    // on it give the same state: 0 is a value (no par2, no split), and what the
    // parser refuses -- a word, a number too large for the type -- is refused
    // here too rather than silently truncated.
    auto const number = [&value](auto &target) {
        using Target = std::remove_reference_t<decltype(target)>;
        bool ok = false;
        if constexpr (std::is_same_v<Target, qint64>) {
            qint64 const parsed = value.toLongLong(&ok);
            if (!ok || parsed <= 0)
                return false;
            target = parsed;
        } else {
            uint const parsed = value.toUInt(&ok);
            if (!ok)
                return false;
            target = static_cast<Target>(parsed);
        }
        return true;
    };
    if (key == sOptionNames[Opt::PAR2_ARGS_CUSTOM])
        _par2ArgsCustom = value;
    else if (key == sOptionNames[Opt::PAR2_ARGS])
        _par2Args = value;
    else if (key == sOptionNames[Opt::RAR_EXTRA])
        _rarArgs = value;
    else if (key == sOptionNames[Opt::TMP_DIR])
        _tmpPath = value;
    else if (key == sOptionNames[Opt::PAR2_BLOCK_SIZE])
        return number(_par2BlockSize);
    else if (key == sOptionNames[Opt::RAR_SIZE])
        return number(_rarSize);
    else if (key == sOptionNames[Opt::LENGTH_PASS])
        return number(_lengthPassDefault);
    else if (key == sOptionNames[Opt::LENGTH_NAME]) {
        if (!number(_lengthNameDefault))
            return false;
        _lengthName = _lengthNameDefault;
    } else if (key == sOptionNames[Opt::UI_ZOOM])
        return number(_uiZoom);
    else if (key == sOptionNames[Opt::UI_THEME])
        return adoptUiTheme(_uiTheme, value);
    else if (key == sOptionNames[Opt::NZB_POST_CMD])
        _nzbPostCmd = value.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    else if (key == sOptionNames[Opt::UPDATE_CHANNEL])
        return adoptUpdateChannel(_updateChecker, value);
    else if (key == sOptionNames[Opt::PAR2_PCT]) {
        uint percentage = 0;
        if (!number(percentage))
            return false;
        _par2Pct = _par2PctDefault = percentage;
    } else
        return false;
    return true;
}

QMap<QString, QString> NgPost::_mergeExternalConfigEdits(QString &text, QMap<QString, QString> *own)
{
    QMap<QString, QString> mine = topLevelSettings(text);
    *own = mine;
    QString const conf = PathHelper::configFilePath();
    QFile file(conf);
    // Nothing read from this file yet (first run, or a -c configuration): there
    // is no baseline that could tell an edit from ngPost's own state.
    if (!_configRead || !file.open(QIODevice::ReadOnly | QIODevice::Text))
        return mine;
    QString const diskText = QString::fromUtf8(file.readAll());
    file.close();
    QMap<QString, QString> const theirs = topLevelSettings(diskText);

    QString const header = tr("## Added to your configuration file, kept here");
    QMap<QString, QString> belief = mine;
    QStringList adopted, afterRestart, kept, cleared, refused, dropped;
    for (auto it = theirs.cbegin(); it != theirs.cend(); ++it) {
        QString const &key = it.key();
        QString const &onDisk = it.value();
        // ngPostWrites: the line is in the text just built, so ngPost has a
        // value for it. diskChanged: the file no longer says what ngPost read.
        bool const ngPostWrites = mine.contains(key);
        bool const diskChanged = !_configBelief.contains(key) || onDisk != _configBelief.value(key);

        // A configuration older than [server] blocks put its single server at
        // the top level. The parser gives those keys the server they imply, and
        // this save writes it as a [server] block: the top-level line goes, and
        // that is worth saying once, because the file visibly changes shape.
        if (topLevelServerKeys().contains(key)) {
            if (!ngPostWrites)
                dropped << key;
            continue;
        }

        if (!diskChanged) {
            // ngPost's own line, or a setting it has just cleared and therefore
            // stops writing: either way the text already says what it holds.
            if (ngPostWrites || isKnownSetting(key))
                continue;
            // A line ngPost does not use: put it back where it was, without
            // saying again what was said the save it appeared.
            setTopLevelValue(text, key, onDisk, header);
            belief.insert(key, onDisk);
            continue;
        }

        // Changed on both sides -- an empty mine.value() means the window
        // cleared it -- so the window the user just validated wins.
        // One the file did not have is compared to what ngPost held then.
        const QMap<QString, QString> &before = _configBelief.contains(key) ? _configBelief
                                                                           : _configOwn;
        const bool compared = _configBelief.contains(key) || !_configOwn.isEmpty();
        if (compared && mine.value(key) != before.value(key) && mine.value(key) != onDisk) {
            refused << (isSecretSetting(key) ? key : QString("%1 = %2").arg(key, onDisk));
            _configKeptForRestart.remove(key);
            continue;
        }

        setTopLevelValue(text, key, onDisk, header);
        if (!isKnownSetting(key)) {
            kept << key; // nothing to adopt: ngPost never reads it
            belief.insert(key, onDisk);
        } else if (_adoptConfigValue(key, onDisk)) {
            adopted << key;
            belief.insert(key, onDisk);
            own->insert(key, onDisk);
            _configKeptForRestart.remove(key);
        } else {
            // The file keeps their value while ngPost keeps believing its own,
            // so every save preserves the line until a start really loads it --
            // announced the first time, then patched in silence.
            if (_configKeptForRestart.value(key) != onDisk)
                afterRestart << key;
            _configKeptForRestart.insert(key, onDisk);
        }
    }
    for (QString const &key : _configKeptForRestart.keys())
        if (!theirs.contains(key))
            _configKeptForRestart.remove(key);

    // Commenting a line out is how the configuration turns a setting off, and
    // that is an edit like any other. Only where an empty value means something
    // on its own: _adoptConfigValue() refuses a number, whose absence would
    // mean its default rather than what the file used to say.
    for (auto it = _configBelief.cbegin(); it != _configBelief.cend(); ++it) {
        QString const &key = it.key();
        if (theirs.contains(key) || !mine.contains(key))
            continue; // still in the file, or ngPost no longer writes it either
        if (mine.value(key) != it.value())
            continue; // also changed in the GUI, which wins as everywhere else
        if (_adoptConfigValue(key, QString())) {
            removeTopLevelLine(text, key);
            belief.remove(key);
            own->remove(key);
            cleared << key;
        }
    }

    // The posting tabs show the default redundancy and the arguments a post
    // runs with: they must follow a value taken from the file, as they follow
    // the PAR2 Settings window.
    for (QString const &key : adopted + cleared)
        if (key.startsWith(QLatin1String("par2_"))) {
            emit par2DefaultsChanged();
            break;
        }

    if (!adopted.isEmpty())
        _log(tr("'%1' was edited while ngPost was running; taken from your file: %2.")
                 .arg(conf, adopted.join(QStringLiteral(", "))));
    if (!afterRestart.isEmpty())
        _log(tr("Also edited in '%1' and kept there, but used only after a restart: %2.")
                 .arg(conf, afterRestart.join(QStringLiteral(", "))));
    if (!cleared.isEmpty())
        _log(tr("Commented out or deleted in '%1' while ngPost was running, so it stops using "
                "them: %2.")
                 .arg(conf, cleared.join(QStringLiteral(", "))));
    if (!kept.isEmpty())
        _log(tr("Kept in '%1' as they are, unused by ngPost: %2.")
                 .arg(conf, kept.join(QStringLiteral(", "))));
    if (!refused.isEmpty())
        _error(
            tr("Edited both in '%1' and in ngPost, which keeps its own value and drops yours: %2.")
                .arg(conf, refused.join(QStringLiteral(" ; "))));
    if (!dropped.isEmpty())
        _error(tr("Dropped by this save of '%1', because a [server] section holds them now: %2.")
                   .arg(conf, dropped.join(QStringLiteral(", "))));
    return belief;
}

void NgPost::_applyPar2Fallback(bool announce)
{
    _par2ToolFallback = par2::Tool::Auto;
    if (_par2Tool == par2::Tool::Auto || _par2PathMode != externaltool::PathMode::Automatic
        || !_par2Path.isEmpty())
        return;
    // The chosen engine is not installed here. Running whatever is beats
    // stopping every post that generates par2 -- but the fallback stays in
    // memory: PAR2_TOOL keeps the user's choice, which a reinstall (or the
    // optional ParPar of the Windows installer) makes valid again. An explicit
    // PAR2_PATH is excluded on purpose: a custom path never falls back, and its
    // own message already says so.
    QString const par2Tool = par2::toolName(_par2Tool);
    const auto fallback = externaltool::resolve(QStringLiteral("auto"));
    par2::Tool fallbackTool = par2::Tool::Auto;
    if (fallback.available() && par2::parseTool(fallback.tool, fallbackTool)) {
        _par2ToolFallback = fallbackTool;
        _par2Path = fallback.path;
        if (announce) {
            _error(tr("Configuration: PAR2_TOOL = %1 is not installed here; ngPost uses %2 for "
                      "this run: %3. The configuration keeps PAR2_TOOL = %1.")
                       .arg(par2Tool, par2::toolName(fallbackTool), fallback.path));
            // Engine-specific switches: par2j rejects ParPar's, and the reverse.
            // The line stays in the configuration for the day the chosen engine
            // is back; this run uses the defaults instead. What the file holds,
            // not what this run uses: the fallback is already in effect above, so
            // par2ArgsInUse() is empty by now.
            if (!par2ArgsConfigured().isEmpty())
                _error(tr("The par2 arguments of your configuration are written for %1, so %2 "
                          "runs with its default arguments this time. The line is left in the "
                          "configuration.")
                           .arg(par2Tool, par2::toolName(fallbackTool)));
        }
    } else if (announce)
        _error(tr("Configuration: PAR2_TOOL = %1: no executable was found. Install %1, select "
                  "another PAR2_TOOL, or set PAR2_SOURCE = custom and PAR2_PATH to its executable "
                  "(PAR2 Settings in the GUI).")
                   .arg(par2Tool));
}

struct NgPost::ConfigParseState
{
    QList<VpnProfile> parsedVpnProfiles;
    QString parsedActiveVpnProfile;
    QString legacyVpnConfigPath;
    QString legacyVpnBackend;
    bool parsedPack = false;
    bool legacyAutoCompress = false;
    // The Auto Posting settings the file has; the others are settled after it.
    bool parsedAutoPack = false;
    bool parsedAutoLengthName = false;
    bool parsedAutoLengthPass = false;
    bool parsedAutoKeepRar = false;
    std::optional<QString> rarToolLine;
    std::optional<QString> rarSourceLine;
    std::optional<QString> par2ToolLine;
    std::optional<QString> par2SourceLine;
    NntpServerParams *serverParams = nullptr;
    VpnProfile currentVpn;
    bool inVpnProfile = false;
};

bool NgPost::_parseConfigTransferKey(const QString &opt, QString val, QString &err)
{
    bool ok = false;
    if (opt == sOptionNames[Opt::THREAD]) {
        int nb = val.toInt(&ok);
        if (ok) {
            if (nb < 1)
                _nbThreads = 1;
            else
                _nbThreads = nb;
        }
    } else if (opt == sOptionNames[Opt::NZB_PATH]) {
        if (val.isEmpty()) {
            // Unset NZB_PATH: legitimate (use default current dir at post time)
            _nzbPath.clear();
            _nzbPathConf.clear();
        } else {
            remakeFolder(val);
            QFileInfo nzbFI(val);
            if (nzbFI.exists() && nzbFI.isDir() && nzbFI.isWritable()) {
                _nzbPath = val;
                _nzbPathConf = val;
            } else
                err += tr("the nzbPath '%1' is not writable...\n").arg(val);
        }
    } else if (opt == sOptionNames[Opt::NZB_UPLOAD_URL])
        _setNzbUploadUrl(val, err);
    else if (opt == sOptionNames[Opt::RESUME_WAIT]) {
        ushort nb = val.toUShort(&ok);
        if (ok && nb > sDefaultResumeWaitInSec)
            _waitDurationBeforeAutoResume = nb;
    } else if (opt == sOptionNames[Opt::NO_RESUME_AUTO]) {
        val = val.toLower();
        if (val == "true" || val == "on" || val == "1")
            _tryResumePostWhenConnectionLost = false;
    } else if (opt == sOptionNames[Opt::PREPARE_PACKING]) {
        val = val.toLower();
        if (val == "true" || val == "on" || val == "1")
            _preparePacking = true;
    } else if (opt == sOptionNames[Opt::QUEUE_RESTORE]) {
        // A value that means nothing is said, and read as absent (lot C6.6b).
        static const QHash<QString, QueueRestore> policies{
            { QStringLiteral("ask"), QueueRestore::Ask },
            { QStringLiteral("paused"), QueueRestore::Paused },
            { QStringLiteral("auto"), QueueRestore::Auto },
            { QStringLiteral("never"), QueueRestore::Never }
        };
        const QString policy = val.trimmed().toLower();
        if (policies.contains(policy)) {
            _queueRestore = policies.value(policy);
        } else {
            // Never what an earlier line said: the default, which runs
            // nothing on its own (review 66a.9).
            _queueRestore = QueueRestore::Default;
            _error(tr("QUEUE_RESTORE must be ask, paused, auto or never."));
        }
    } else if (opt == sOptionNames[Opt::QUEUE_PREPARED_MAX]) {
        const int count = val.trimmed().toInt(&ok);
        if (ok && count >= 0)
            _queuePreparedMax = count;
        else
            _error(tr("QUEUE_PREPARED_MAX must be a whole number, 0 or more."));
    } else if (opt == sOptionNames[Opt::QUEUE_TMP_MARGIN]) {
        const qint64 mb = val.trimmed().toLongLong(&ok);
        if (ok && mb >= 0 && mb <= (std::numeric_limits<qint64>::max() >> 20))
            _queueTmpMarginMb = mb;
        else
            _error(tr("QUEUE_TMP_MARGIN must be a number of MB, 0 or more."));
    } else if (opt == sOptionNames[Opt::QUEUE_KEEP_ON_CLOSE]) {
        const QString policy = val.trimmed().toLower();
        if (policy == QLatin1String("ask") || policy == QLatin1String("keep")
            || policy == QLatin1String("clear"))
            _queueKeepOnClose = policy;
        else
            _error(tr("QUEUE_KEEP_ON_CLOSE must be ask, keep or clear."));
    } else if (opt == sOptionNames[Opt::SOCK_TIMEOUT]) {
        int nb = val.toInt(&ok);
        if (ok) {
            int timeout = nb * 1000;
            if (timeout > sMinSocketTimeOut)
                _socketTimeOut = timeout;
        }
    } else
        return false;
    return true;
}

bool NgPost::_parseConfigDisplayKey(const QString &opt, QString val)
{
    bool ok = false;
    if (opt == sOptionNames[Opt::MONITOR_FOLDERS]) {
        val = val.toLower();
        if (val == "true" || val == "on" || val == "1")
            _monitor_nzb_folders = true;
    } else if (opt == sOptionNames[Opt::MONITOR_IGNORE_DIR]) {
        val = val.toLower();
        if (val == "true" || val == "on" || val == "1")
            _monitorIgnoreDir = true;
    } else if (opt == sOptionNames[Opt::MONITOR_SEC_DELAY_SCAN]) {
        int nb = val.toInt(&ok);
        if (ok && nb > 1 && nb <= 120) {
            _setMonitorDelay(static_cast<ushort>(nb));
        }
    } else if (opt == sOptionNames[Opt::NZB_RM_ACCENTS]) {
        val = val.toLower();
        if (val == "true" || val == "on" || val == "1")
            _removeAccentsOnNzbFileName = true;
    } else if (opt == sOptionNames[Opt::AUTO_CLOSE_TABS]) {
        val = val.toLower();
        if (val == "true" || val == "on" || val == "1")
            _autoCloseTabs = true;
    } else if (opt == sOptionNames[Opt::CHECK_FOR_UPDATES]) {
        val = val.toLower();
        _checkForUpdates = (val == "true" || val == "on" || val == "1");
    } else if (opt == sOptionNames[Opt::LAST_UPDATE_CHECK]) {
        // Retired with the daily check; known, so the next save drops the line.
    } else if (opt == sOptionNames[Opt::UPDATE_CHANNEL]) {
        const auto channel = UpdateChecker::channelFromName(val);
        if (channel)
            _updateChecker->chooseChannel(channel);
        else
            _error(tr("UPDATE_CHANNEL must be stable, unstable or preview."));
    } else if (opt == sOptionNames[Opt::UI_ZOOM]) {
        int const nb = val.toInt(&ok);
        if (ok && nb >= 80 && nb <= 150) // the range the zoom slider offers
            _uiZoom = static_cast<uint>(nb);
    } else if (opt == sOptionNames[Opt::UI_THEME]) {
        if (isUiTheme(val))
            _uiTheme = val.trimmed().toLower();
        else
            _error(tr("UI_THEME must be auto, light or dark."));
    } else
        return false;
    return true;
}

bool NgPost::_parseConfigVpnKey(const QString &opt, QString val, ConfigParseState &state)
{
    bool ok = false;
    if (opt == sOptionNames[Opt::VPN_AUTO_CONNECT]) {
        val = val.toLower();
        _vpnManager->setAutoConnect(val == "true" || val == "on" || val == "1");
    } else if (opt == sOptionNames[Opt::VPN_ACTIVE_PROFILE]) {
        state.parsedActiveVpnProfile = val;
    } else if (opt == sOptionNames[Opt::VPN_LEASE_WAIT_MINUTES]) {
        int minutes = val.toInt(&ok);
        if (ok && minutes >= 0 && minutes <= 1440)
            _vpnManager->setLeaseWaitMinutes(minutes);
        else {
            _vpnManager->setLeaseWaitMinutes(5);
            _log(tr("Warning: VPN_LEASE_WAIT_MINUTES must be in 0..1440; using 5."));
        }
    } else if (opt == sOptionNames[Opt::VPN_RECOVERY_MAX_ATTEMPTS]) {
        int attempts = val.toInt(&ok);
        if (ok && attempts >= 0 && attempts <= 1000)
            _vpnManager->setRecoveryMaxAttempts(attempts);
        else {
            _vpnManager->setRecoveryMaxAttempts(0);
            _log(tr("Warning: VPN_RECOVERY_MAX_ATTEMPTS must be in 0..1000; using 0 (unlimited)."));
        }
    }
    // Legacy single-profile keys (kept for migration only).
    else if (opt == sOptionNames[Opt::VPN_BACKEND]) {
        state.legacyVpnBackend = val;
    } else if (opt == sOptionNames[Opt::VPN_CONFIG_PATH]) {
        state.legacyVpnConfigPath = val;
    } else
        return false;
    return true;
}

bool NgPost::_parseVpnProfileKey(const QString &opt, QString val, ConfigParseState &state)
{
    // Inside [vpn_profile] block — these key names collide with
    // server fields but we know we're in a vpn_profile context.
    if (state.inVpnProfile && opt == sOptionNames[Opt::VPN_PROFILE_NAME]) {
        state.currentVpn.name = val;
    } else if (state.inVpnProfile && opt == sOptionNames[Opt::VPN_PROFILE_BACKEND]) {
        bool backendOk = false;
        VpnManager::Backend b = VpnManager::backendFromString(val, &backendOk);
        if (backendOk)
            state.currentVpn.backend = b;
    } else if (state.inVpnProfile && opt == sOptionNames[Opt::VPN_PROFILE_CONFIG_FILE]) {
        state.currentVpn.configFileName = val;
    } else if (state.inVpnProfile && opt == sOptionNames[Opt::VPN_PROFILE_HAS_AUTH]) {
        val = val.toLower();
        state.currentVpn.hasAuth = (val == "true" || val == "on" || val == "1");
    } else
        return false;
    return true;
}

bool NgPost::_parseConfigNfoKey(const QString &opt, QString val)
{
    if (opt == sOptionNames[Opt::KEEP_NFO_EXTENSION]) {
        val = val.toLower();
        if (val == "true" || val == "on" || val == "1")
            _keepNfoExtension = true;
    } else if (opt == sOptionNames[Opt::NZB_COPY_NFO]) {
        val = val.toLower();
        if (val == "true" || val == "on" || val == "1")
            _copyNfoWithNzb = true;
    } else if (opt == sOptionNames[Opt::AUTO_INCLUDE_NFO]) {
        val = val.toLower();
        if (val == "true" || val == "on" || val == "1")
            _autoIncludeNfo = true;
    } else if (opt == sOptionNames[Opt::LOG_IN_FILE] && useHMI()) {
        val = val.toLower();
        if (val == "true" || val == "on" || val == "1")
            logInFile(true);
    } else if (opt == sOptionNames[Opt::MONITOR_EXT]) {
        for (const QString &extension : val.split(","))
            _monitorExtensions << extension.trimmed();
    } else
        return false;
    return true;
}

bool NgPost::logInFile(bool on)
{
    if (on == logsInFile())
        return true;
    if (!on) {
        _log(tr("ngPost stops logging in %1").arg(QDir::toNativeSeparators(_logFile->fileName())));
        delete std::exchange(_logStream, nullptr);
        delete std::exchange(_logFile, nullptr);
        return true;
    }
    auto file = std::make_unique<QFile>(logFilePath());
    if (!file->open(QIODevice::WriteOnly | QIODevice::Text)) {
        _error(tr("Error opening log file: '%1'").arg(QDir::toNativeSeparators(file->fileName())));
        return false;
    }
    _logFile = file.release();
    _logStream = new QTextStream(_logFile);
    _log(tr("ngPost starts logging: %1")
             .arg(QDateTime::currentDateTime().toString("yyyy/MM/dd hh:mm:ss")));
    return true;
}

QString NgPost::logFilePath()
{
    // The configuration folder, on every platform. $HOME may be unset (a
    // service, a container), which put the log at /ngPost.log, and the working
    // directory of a GUI started from a shortcut is wherever the shortcut says.
    return PathHelper::configDir() + QLatin1Char('/') + sDefaultLogFile;
}

bool NgPost::_parseConfigArticleKey(const QString &opt, QString val)
{
    if (opt == sOptionNames[Opt::OBFUSCATE]) {
        // Historically a single word, and "article" was the only
        // one understood. It is a list now, so that file name
        // obfuscation -- until 5.6 reachable only from the GUI
        // checkbox, and lost on every restart -- can be asked
        // for in the configuration like everything else.
        const Obfuscation hidden = _parseObfuscation(val);
        _obfuscateArticles = _obfuscateArticles || hidden.articles;
        _obfuscateFileName = _obfuscateFileName || hidden.fileName;
    } else if (opt == sOptionNames[Opt::GROUP_POLICY]) {
        val = val.toLower();
        if (val == sGroupPolicies[GROUP_POLICY::EACH_POST]) {
            _groupPolicy = GROUP_POLICY::EACH_POST;
            if (_debug)
                _log(tr("Group Policy: one group per Post"));
        } else if (val == sGroupPolicies[GROUP_POLICY::EACH_FILE]) {
            _groupPolicy = GROUP_POLICY::EACH_FILE;
            if (_debug)
                _log(tr("Group Policy: one group per File"));
        }
    } else if (opt == sOptionNames[Opt::DISP_PROGRESS]) {
        val = val.toLower();
        if (val == "bar") {
            _dispProgressBar = true;
            qDebug() << "Display progressbar bar\n";
        } else if (val == "files") {
            _dispFilesPosting = true;
            qDebug() << "Display Files when start posting\n";
        }
    } else
        return false;
    return true;
}

bool NgPost::_parseConfigIdentityKey(const QString &opt, QString val, QString &err)
{
    bool ok = false;
    if (opt == sOptionNames[Opt::MSG_ID]) {
        sArticleIdSignature = val.toStdString();
    } else if (opt == sOptionNames[Opt::ARTICLE_SIZE]) {
        int nb = val.toInt(&ok);
        if (ok && nb > 0)
            sArticleSize = nb;
        else
            err += tr("ARTICLE_SIZE must be a positive integer") + QLatin1Char('\n');
    } else if (opt == sOptionNames[Opt::NB_RETRY]) {
        ushort nb = val.toUShort(&ok);
        if (ok)
            NntpArticle::setNbMaxRetry(nb);
    } else if (opt == sOptionNames[Opt::FROM]) {
        QRegularExpression email("\\w+@\\w+\\.\\w+");
        if (!email.match(val).hasMatch())
            val += "@ngPost.com";
        // Files written until 5.8 hold it escaped: once more at each reading.
        _from = escapeXML(xml2txt(val)).toStdString();
        _saveFrom = true;
    } else if (opt == sOptionNames[Opt::GEN_FROM]) {
        val = val.toLower();
        if (val == "true" || val == "on" || val == "1") {
            _genFrom = true;
            if (_debug)
                _cout << tr("Generate new random poster for each post") << "\n" << MB_FLUSH;
        }
    } else if (opt == sOptionNames[Opt::GROUPS])
        updateGroups(val);

    else if (opt == sOptionNames[Opt::LANG])
        changeLanguage(val.toLower());

    else if (opt == sOptionNames[Opt::SHUTDOWN_CMD])
        _shutdownCmd = val;

    else if (opt == sOptionNames[Opt::PROXY_SOCKS5]) {
        if (!setProxy(val))
            err += tr("Error parsing Proxy Socks5 parameters. The syntax should be: %1")
                       .arg(sProxyStrRegExp);

    } else
        return false;
    return true;
}

bool NgPost::setProxy(const QString &proxy)
{
    if (proxy.isEmpty()) {
        _proxyUrl.clear();
        _proxySocks5 = QNetworkProxy(QNetworkProxy::DefaultProxy); // none
        QNetworkProxy::setApplicationProxy(_proxySocks5);
        return true;
    }
    const QRegularExpressionMatch match = proxyMatch(proxy);
    if (!match.hasMatch())
        return false;
    _proxyUrl = proxy;
    _proxySocks5 = QNetworkProxy(QNetworkProxy::Socks5Proxy,
                                 match.captured(4),
                                 match.captured(5).toUShort(),
                                 match.captured(2),
                                 match.captured(3));
    QNetworkProxy::setApplicationProxy(_proxySocks5);
    return true;
}

QRegularExpressionMatch NgPost::proxyMatch(const QString &proxy)
{
    static const QRegularExpression syntax(sProxyStrRegExp,
                                           QRegularExpression::CaseInsensitiveOption);
    return syntax.match(proxy);
}

bool NgPost::_parseConfigPostInfoKey(const QString &opt, const QString &val, QString &err)
{
    if (opt == sOptionNames[Opt::NZB_POST_CMD])
        _nzbPostCmd << val;

    else if (opt == sOptionNames[Opt::POST_INFO_TEMPLATE]) {
        _postInfoTemplate = val;
        _postInfoTemplateFromCli = false;
    } else if (opt == sOptionNames[Opt::POST_INFO_OUTPUT]) {
        if (val.trimmed().isEmpty())
            err += tr("POST_INFO_OUTPUT can't be empty\n");
        else {
            _postInfoOutput = val;
            _postInfoOutputFromCli = false;
        }
    } else if (opt == sOptionNames[Opt::POST_INFO_ONLY_ON_SUCCESS])
        _postInfoOnlySuccess = (val.toLower() == "true");
    else if (opt == sOptionNames[Opt::POST_CMD_TIMEOUT]) {
        bool timeoutOk = false;
        int nb = val.toInt(&timeoutOk);
        if (timeoutOk && nb >= 0)
            _postCmdTimeoutSec = nb;
        else
            err += tr("POST_CMD_TIMEOUT must be a number of seconds (0 = no limit)\n");
    } else if (opt == sOptionNames[Opt::POST_CMD_FAIL_IS_ERROR])
        _postCmdFailIsError = (val.toLower() == "true");
    else if (opt == sOptionNames[Opt::POST_CMD_EXPOSE_PASSWORD])
        _postCmdExposePassword = (val.toLower() == "true");
    else if (opt == sOptionNames[Opt::NZB_UPLOAD_TIMEOUT]) {
        bool timeoutOk = false;
        int nb = val.toInt(&timeoutOk);
        if (timeoutOk && nb >= 0)
            _nzbUploadTimeoutSec = nb;
        else
            err += tr("NZB_UPLOAD_TIMEOUT must be a number of seconds (0 = no limit)\n");
    } else
        return false;
    return true;
}

bool NgPost::_parseConfigHistoryKey(const QString &opt, const QString &val, QString &err)
{
    if (opt == sOptionNames[Opt::INPUT_DIR])
        _inputDir = val;

    else if (opt == sOptionNames[Opt::POST_HISTORY])
        _setPostHistoryFile(val, err);

    else if (opt == sOptionNames[Opt::FIELD_SEPARATOR])
        _historyFieldSeparator = val;

    else if (opt == sOptionNames[Opt::POST_DB])
        _postDbFile = val;

    else if (opt == sOptionNames[Opt::HISTORY_STORE_PASSWORDS])
        _historyStorePasswords = val.toLower() == "true";
    else
        return false;
    return true;
}

#ifdef __USE_TMP_RAM__
void NgPost::setRamFolder(const QString &path)
{
    delete std::exchange(_storage, nullptr);
    _ramPath = path;
    if (path.isEmpty())
        return;
    _storage = new QStorageInfo(path);
    if (useHMI() || !_quiet)
        _log(tr("Using RAM Storage %1, root: %2, type: %3, size: %4, available: %5")
                 .arg(_ramPath)
                 .arg(_storage->rootPath())
                 .arg(QString(_storage->fileSystemType()))
                 .arg(PostingJob::humanSize(static_cast<double>(_storage->bytesTotal())))
                 .arg(PostingJob::humanSize(static_cast<double>(_storage->bytesAvailable()))));
}

bool NgPost::_parseConfigRamKey(const QString &opt, const QString &val, QString &err)
{
    bool ok = false;
    // compression section

    if (opt == sOptionNames[Opt::TMP_RAM]) {
        _ramPath = val;
        QFileInfo fi(_ramPath);
        if (!fi.isDir())
            err += QString("%1 %2\n")
                       .arg(sOptionNames[Opt::TMP_RAM].toUpper())
                       .arg(tr("should be a directory!..."));
        else if (!fi.isWritable())
            err += QString("%1 %2\n")
                       .arg(sOptionNames[Opt::TMP_RAM].toUpper())
                       .arg(tr("should be writable!..."));
        else
            setRamFolder(val);
    } else if (opt == sOptionNames[Opt::TMP_RAM_RATIO]) {
        double ratio = val.toDouble(&ok);
        if (!ok || ratio < sRamRatioMin || ratio > sRamRatioMax)
            err += QString("%1 %2\n")
                       .arg(sOptionNames[Opt::TMP_RAM_RATIO].toUpper())
                       .arg(tr("should be a ratio between %1 and %2")
                                .arg(sRamRatioMin)
                                .arg(sRamRatioMax));
        else
            _ramRatio = ratio;
    } else
        return false;
    return true;
}
#endif

bool NgPost::_parseConfigArchiveKey(const QString &opt,
                                    QString val,
                                    ConfigParseState &state,
                                    QString &err)
{
    bool ok = false;
    if (opt == sOptionNames[Opt::TMP_DIR]) {
        _tmpPath = val;
        if (!val.isEmpty())
            remakeFolder(val);
    } else if (opt == sOptionNames[Opt::RAR_PATH])
        _rarPathConfig = val;
    else if (opt == sOptionNames[Opt::RAR_TOOL])
        state.rarToolLine = val;
    else if (opt == sOptionNames[Opt::RAR_SOURCE])
        state.rarSourceLine = val;
    else if (opt == sOptionNames[Opt::RAR_PASS]) {
        _rarPassFixed = val;
        _rarPass = val;
    } else if (opt == sOptionNames[Opt::AUTO_PASS]) {
        AutoPass const choice = autoPassFromName(val);
        if (choice == AutoPass::Unset)
            err += tr("AUTO_PASS must be none, random or default.") + QLatin1Char('\n');
        else
            _autoPass = choice;
    } else if (opt == sOptionNames[Opt::RAR_EXTRA])
        _rarArgs = val;
    else if (opt == sOptionNames[Opt::RAR_SIZE]) {
        uint nb = val.toUInt(&ok);
        if (ok)
            _rarSize = nb;
    } else if (opt == sOptionNames[Opt::RAR_MAX]) {
        uint nb = val.toUInt(&ok);
        if (!ok || nb == 0 || nb > uint(INT_MAX))
            err += tr("RAR_MAX must be a positive integer no greater than 2147483647.")
                + QLatin1Char('\n');
        else {
            _useRarMax = true;
            _rarMax = nb;
        }
    } else if (opt == sOptionNames[Opt::KEEP_RAR]) {
        val = val.toLower();
        if (val == "true" || val == "on" || val == "1") {
            _keepRar = true;
            _keepRarDefault = true;
        }
    } else
        return false;
    return true;
}

bool NgPost::_parseConfigPackingKey(const QString &opt,
                                    QString val,
                                    ConfigParseState &state,
                                    QString &err)
{
    if (opt == sOptionNames[Opt::AUTO_COMPRESS]) {
        val = val.toLower();
        if (val == "true" || val == "on" || val == "1")
            state.legacyAutoCompress = true;
        if (useHMI())
            _log(tr("obsolete keyword AUTO_COMPRESS, you should use PACK instead, please click "
                    "SAVE to update your conf and then go check it."));
        else if (!_quiet)
            _log(tr("obsolete keyword AUTO_COMPRESS, you should use PACK instead, please refer to "
                    "the conf example: %1")
                     .arg("https://github.com/Hydro74000/ngPost/blob/master/"
                          "ngPost.conf.example#L140"));
    } else if (opt == sOptionNames[Opt::PACK]) {
        val = val.toLower();
        state.parsedPack = true;
        QStringList packKeywords = val.split(","), wrongKeywords, parsedKeywords,
                    allowedKeywords = defaultPackKeywords();
        for (auto it = packKeywords.cbegin(), itEnd = packKeywords.cend(); it != itEnd; ++it) {
            QString keyWord = (*it).trimmed();
            if (allowedKeywords.contains(keyWord))
                parsedKeywords << keyWord;
            else
                wrongKeywords << keyWord.toUpper();
        }

        if (wrongKeywords.size())
            err += tr("Wrong keywords for PACK: %1. It should be a subset of (%2)")
                       .arg(wrongKeywords.join(", "), allowedKeywords.join(", ").toUpper());
        else {
            _packAutoKeywords = parsedKeywords;
            if (useHMI())
                enableAutoPacking();
        }
    } else if (opt == sOptionNames[Opt::RAR_NO_ROOT_FOLDER]) {
        val = val.toLower();
        if (val == "true" || val == "on" || val == "1")
            _rarNoRootFolder = true;
    } else
        return false;
    return true;
}

bool NgPost::_parseConfigAutoPostKey(const QString &opt,
                                     const QString &val,
                                     ConfigParseState &state,
                                     QString &err)
{
    bool ok = false;
    if (opt == sOptionNames[Opt::AUTO_PACK]) {
        // PACK's keywords but GEN_PASS: AUTO_PASS is the password of the tab,
        // and a second setting could only disagree with it.
        bool compress = false, genName = false, doPar2 = false;
        QStringList wrongKeywords;
        for (QString const &key : val.toLower().split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            QString const keyWord = key.trimmed();
            if (keyWord == sOptionNames[Opt::COMPRESS])
                compress = true;
            else if (keyWord == sOptionNames[Opt::GEN_NAME])
                genName = true;
            else if (keyWord == sOptionNames[Opt::GEN_PAR2])
                doPar2 = true;
            else if (!keyWord.isEmpty())
                wrongKeywords << keyWord.toUpper();
        }
        if (!wrongKeywords.isEmpty()) {
            err += tr("Wrong keywords for AUTO_PACK: %1. It should be a subset of (COMPRESS, "
                      "GEN_NAME, GEN_PAR2); the password of the Auto Posting is AUTO_PASS.")
                       .arg(wrongKeywords.join(", "))
                + QLatin1Char('\n');
            return true;
        }
        _autoPacking.compress = compress;
        _autoPacking.genName = genName;
        _autoPacking.doPar2 = doPar2;
        state.parsedAutoPack = true;
    } else if (opt == sOptionNames[Opt::AUTO_LENGTH_NAME]) {
        uint const nb = val.toUInt(&ok);
        if (ok) {
            _autoPacking.lengthName = nb;
            state.parsedAutoLengthName = true;
        }
    } else if (opt == sOptionNames[Opt::AUTO_LENGTH_PASS]) {
        uint const nb = val.toUInt(&ok);
        if (ok) {
            _autoPacking.lengthPass = nb;
            state.parsedAutoLengthPass = true;
        }
    } else if (opt == sOptionNames[Opt::AUTO_KEEP_RAR]) {
        QString const keep = val.toLower();
        _autoPacking.keepRar = keep == "true" || keep == "on" || keep == "1";
        state.parsedAutoKeepRar = true;
    } else if (opt == sOptionNames[Opt::AUTO_PAR2_PCT]) {
        uint const nb = val.toUInt(&ok);
        if (ok && nb <= 100)
            _autoPacking.par2Pct = static_cast<int>(nb);
    } else if (opt == sOptionNames[Opt::AUTO_OBFUSCATE]) {
        _autoPacking.obfuscation = _parseObfuscation(val); // none, or nothing known: neither
    } else
        return false;
    return true;
}

void NgPost::_settleAutoPacking(const ConfigParseState &state)
{
    // Before AUTO_PACK the tab started from the PACK line, which turns its
    // switch on in the GUI. Read from the line rather than from that switch,
    // which the command line leaves off, so that both settle the same values.
    bool const packLine = state.parsedPack || state.legacyAutoCompress;
    auto const packs = [this, packLine](Opt keyword) {
        return packLine && _packAutoKeywords.contains(sOptionNames[keyword]);
    };
    if (!state.parsedAutoPack) {
        _autoPacking.compress = packs(Opt::COMPRESS);
        _autoPacking.genName = packs(Opt::GEN_NAME);
        _autoPacking.doPar2 = packs(Opt::GEN_PAR2);
    }
    // The tab never posts files that are neither compressed nor given par2.
    if (!_autoPacking.compress && !_autoPacking.doPar2)
        _autoPacking.doPar2 = true;
    if (!state.parsedAutoLengthName)
        _autoPacking.lengthName = _lengthNameDefault;
    if (!state.parsedAutoLengthPass)
        _autoPacking.lengthPass = _lengthPassDefault;
    if (!state.parsedAutoKeepRar)
        _autoPacking.keepRar = _keepRarDefault;
    // Written at the next save with the rest, so PACK stops deciding it.
    if (_autoPass == AutoPass::Unset)
        _autoPass = !_rarPassFixed.isEmpty() ? AutoPass::Default
            : packs(Opt::GEN_PASS)           ? AutoPass::Random
                                             : AutoPass::None;
}

bool NgPost::_parseConfigPar2Key(const QString &opt,
                                 const QString &val,
                                 ConfigParseState &state,
                                 QString &err)
{
    bool ok = false;
    if (opt == sOptionNames[Opt::PAR2_PCT]) {
        uint nb = val.toUInt(&ok);
        if (ok) {
            _par2Pct = nb;
            _par2PctDefault = nb;
        }
    } else if (opt == sOptionNames[Opt::PAR2_TOOL])
        state.par2ToolLine = val;
    else if (opt == sOptionNames[Opt::PAR2_PATH])
        _par2PathConfig = val;
    else if (opt == sOptionNames[Opt::PAR2_SOURCE])
        state.par2SourceLine = val;
    else if (opt == sOptionNames[Opt::PAR2_ARGS_CUSTOM])
        _par2ArgsCustom = val;
    else if (opt == sOptionNames[Opt::PAR2_ARGS])
        _par2Args = val;
    else if (opt == sOptionNames[Opt::PAR2_BLOCK_SIZE]) {
        qint64 nb = val.toLongLong(&ok);
        if (ok && nb > 0)
            _par2BlockSize = nb;
        else
            err += QString("%1 %2\n")
                       .arg(sOptionNames[Opt::PAR2_BLOCK_SIZE].toUpper())
                       .arg(tr("should be a positive number of bytes!..."));
    } else if (opt == sOptionNames[Opt::LENGTH_NAME]) {
        uint nb = val.toUInt(&ok);
        if (ok)
            _lengthName = _lengthNameDefault = nb;
    } else if (opt == sOptionNames[Opt::LENGTH_PASS]) {
        uint nb = val.toUInt(&ok);
        if (ok)
            _lengthPass = _lengthPassDefault = nb;
    } else
        return false;
    return true;
}

bool NgPost::_parseServerKey(const QString &opt, QString val, ConfigParseState &state)
{
    bool ok = false;

    // Server Section under
    // state.serverParams is set for each of these keys: the block
    // in _readConfigFile creates it for any key of topLevelServerKeys(),
    // which lists exactly this section.
    // NOLINTBEGIN(clang-analyzer-core.NullDereference,clang-analyzer-core.CallAndMessage)
    if (opt == sOptionNames[Opt::HOST]) {
        state.serverParams->host = val;
    } else if (opt == sOptionNames[Opt::PORT]) {
        ushort nb = val.toUShort(&ok);
        if (ok)
            state.serverParams->port = nb;

    } else if (opt == sOptionNames[Opt::SSL]) {
        val = val.toLower();
        if (val == "true" || val == "on" || val == "1") {
            state.serverParams->useSSL = true;
            if (state.serverParams->port == NntpServerParams::sDefaultPort)
                state.serverParams->port = NntpServerParams::sDefaultSslPort;
        }
    } else if (opt == sOptionNames[Opt::ENABLED]) {
        val = val.toLower();
        if (val == "true" || val == "on" || val == "1")
            state.serverParams->enabled = true;
        else
            state.serverParams->enabled = false;
    } else if (opt == sOptionNames[Opt::NZBCHECK]) {
        val = val.toLower();
        if (val == "true" || val == "on" || val == "1")
            state.serverParams->nzbCheck = true;
        else
            state.serverParams->nzbCheck = false;
    } else if (opt == sOptionNames[Opt::SERVER_USE_VPN].toLower()) {
        val = val.toLower();
        state.serverParams->useVpn = (val == "true" || val == "on" || val == "1");
    } else if (opt == sOptionNames[Opt::USER]) {
        state.serverParams->user = val.toStdString();
        state.serverParams->auth = !val.isEmpty();
    } else if (opt == sOptionNames[Opt::PASS]) {
        // Without a user it is only kept: there is nobody to sign in.
        state.serverParams->pass = val.toStdString();
    } else if (opt == sOptionNames[Opt::CONNECTION]) {
        int nb = val.toInt(&ok);
        if (ok)
            state.serverParams->nbCons = nb;
    }
    // NOLINTEND(clang-analyzer-core.NullDereference,clang-analyzer-core.CallAndMessage)
    else
        return false;
    return true;
}

void NgPost::_parseConfigKey(const QString &opt,
                             const QString &val,
                             ConfigParseState &state,
                             QString &err)
{
    if (_parseConfigTransferKey(opt, val, err))
        return;
    if (_parseConfigDisplayKey(opt, val))
        return;
    if (_parseConfigVpnKey(opt, val, state))
        return;
    if (_parseVpnProfileKey(opt, val, state))
        return;
    if (_parseConfigNfoKey(opt, val))
        return;
    if (_parseConfigArticleKey(opt, val))
        return;
    if (_parseConfigIdentityKey(opt, val, err))
        return;
    if (_parseConfigPostInfoKey(opt, val, err))
        return;
    if (_parseConfigHistoryKey(opt, val, err))
        return;
#ifdef __USE_TMP_RAM__
    if (_parseConfigRamKey(opt, val, err))
        return;
#endif
    if (_parseConfigArchiveKey(opt, val, state, err))
        return;
    if (_parseConfigPackingKey(opt, val, state, err))
        return;
    if (_parseConfigAutoPostKey(opt, val, state, err))
        return;
    if (_parseConfigPar2Key(opt, val, state, err))
        return;
    if (_parseServerKey(opt, val, state))
        return;
}

void NgPost::_scanConfigLanguage(QFile &file)
{
    // Settle the language before the main loop emits anything. Parsing is
    // single pass, so a LANG line placed low in the file used to leave
    // every diagnostic above it in English -- which is exactly the file
    // layout a translated user ends up with. One cheap scan, then rewind.
    {
        QTextStream langScan(&file);
        while (!langScan.atEnd()) {
            QString const scanned = langScan.readLine().trimmed();
            if (scanned.isEmpty() || scanned.startsWith('#') || scanned.startsWith('/'))
                continue;
            int const eq = scanned.indexOf('=');
            if (eq < 0)
                continue;
            if (scanned.left(eq).trimmed().toLower() == sOptionNames[Opt::LANG]) {
                changeLanguage(scanned.mid(eq + 1).trimmed().toLower());
                break;
            }
        }
        file.seek(0);
    }
}


//! A proxy as saveConfig() wrote it up to 5.7: its value alone, without the
//! "PROXY_SOCKS5 = " that names it, so the next start went without the proxy.
//! The key of a "key = value" line holds no ':', which tells it from a value
//! whose password has a '='.
bool NgPost::isProxyWithoutKey(const QString &line)
{
    const qsizetype equal = line.indexOf('='), colon = line.indexOf(':');
    return (equal < 0 || (colon >= 0 && colon < equal))
        && QRegularExpression(sProxyStrRegExp).match(line).hasMatch();
}

void NgPost::_readConfigFile(const QFileInfo &fileInfo, ConfigParseState &state, QString &err)
{
    QFile file(fileInfo.absoluteFilePath());
    if (file.open(QIODevice::ReadOnly)) {
        state.currentVpn.configBaseDir = _loadedConfigDir;
        auto flushVpnProfile = [&]() {
            if (state.inVpnProfile && state.currentVpn.isValid())
                state.parsedVpnProfiles << state.currentVpn;
            state.currentVpn = VpnProfile();
            state.currentVpn.configBaseDir = _loadedConfigDir;
            state.inVpnProfile = false;
        };
        _scanConfigLanguage(file);

        QTextStream stream(&file);
        while (!stream.atEnd()) {
            QString line = stream.readLine().trimmed();
            // saveConfig keeps the inactive GUI limit as #RAR_MAX = N. Read
            // that preference without enabling it; an active key always wins.
            if (!_useRarMax && line.startsWith(QStringLiteral("#RAR_MAX"), Qt::CaseInsensitive)) {
                const int equal = line.indexOf('=');
                if (equal > 0
                    && line.left(equal).trimmed().compare(QStringLiteral("#RAR_MAX"),
                                                          Qt::CaseInsensitive)
                        == 0) {
                    bool ok = false;
                    const uint maximum = line.mid(equal + 1).trimmed().toUInt(&ok);
                    if (ok && maximum > 0 && maximum <= uint(INT_MAX))
                        _rarMax = maximum;
                }
            }
            if (line.isEmpty() || line.startsWith('#') || line.startsWith('/'))
                continue;
            else if (line == "[server]") {
                flushVpnProfile();
                state.serverParams = new NntpServerParams();
                _nntpServers << state.serverParams;
            } else if (line == "[vpn_profile]") {
                flushVpnProfile();
                state.serverParams = nullptr;
                state.inVpnProfile = true;
                state.currentVpn = VpnProfile();
                state.currentVpn.configBaseDir = _loadedConfigDir;
            } else if (_proxyUrl.isEmpty() && !state.serverParams && !state.inVpnProfile
                       && isProxyWithoutKey(line)) {
                _parseConfigKey(sOptionNames[Opt::PROXY_SOCKS5], line, state, err);
            } else {
                const int equalIdx = line.indexOf('=');
                if (equalIdx > 0) {
                    QString opt = line.left(equalIdx).trimmed().toLower(),
                            val = line.mid(equalIdx + 1).trimmed();

                    // Those keys still parse, but no block ever created the
                    // object they write into -- so a file written that way used
                    // to crash here on a null pointer. Give them the server
                    // they imply.
                    if (!state.serverParams && topLevelServerKeys().contains(opt)) {
                        state.serverParams = new NntpServerParams();
                        _nntpServers << state.serverParams;
                    }

                    _parseConfigKey(opt, val, state, err);
                }
            }
        }
        // Flush any trailing [vpn_profile] block (no [section] header after it).
        flushVpnProfile();
        file.close();
    }
}


void NgPost::_readConfigToolPath(const QString &key,
                                 const QString &sourceKey,
                                 const QStringList &kinds,
                                 QString &tool,
                                 externaltool::PathMode &mode,
                                 QString &path,
                                 bool explicitMode,
                                 const QString &toolArgs,
                                 bool requested)
{
    if (path.isEmpty())
        return;
    if (explicitMode) {
        if (mode == externaltool::PathMode::Automatic) {
            _error(tr("Configuration: %1 is ignored because %2 = auto. Set %2 = custom to use "
                      "this path.")
                       .arg(key, sourceKey));
            path.clear();
        } else if (requested && !externaltool::executable(path))
            _error(tr("Configuration: %1 = %2 is not an executable file. Posts that need this "
                      "tool will stop before the transfer.")
                       .arg(key, path));
        return;
    }
    // The file name says which engine the line meant. It only matters when
    // that engine can run the configured arguments: adopt it when they were
    // written for it, or when it is installed. Otherwise auto detection
    // stays, and builds the arguments for whichever engine it finds -- the
    // bundle may well have lost that engine (ParPar is optional on Windows).
    const auto adoptNamedEngine = [&](const QString &named) {
        if (tool == QLatin1String("auto") && kinds.contains(named)
            && (!toolArgs.isEmpty() || externaltool::resolve(named).available()))
            tool = named;
    };
    const QString bundled = externaltool::bundledTool(path);
    if (kinds.contains(bundled) && (tool == QLatin1String("auto") || tool == bundled)) {
        adoptNamedEngine(bundled);
        mode = externaltool::PathMode::Automatic;
        path.clear();
        return;
    }
    if (externaltool::executable(path)) {
        mode = externaltool::PathMode::Custom;
        return;
    }
    adoptNamedEngine(externaltool::toolForFile(path));
    mode = externaltool::PathMode::Automatic;
    if (requested) {
        const QString found = externaltool::resolve(tool).path;
        if (found.isEmpty())
            _error(tr("Configuration: %1 = %2 is not an executable file. Posts that need this "
                      "tool will stop before the transfer.")
                       .arg(key, path));
        else
            _error(tr("Configuration: %1 = %2 is not an executable file; ngPost uses %3, found "
                      "automatically, instead.")
                       .arg(key, path, found));
    }
    // Keep legacy user paths, even when unavailable. Save them without a
    // *_SOURCE line so a reload retains this fallback and can use the
    // original executable again if it becomes available.
}

void NgPost::_settleConfigToolNames(ConfigParseState &state)
{
    // Checked once the whole file is read, like the paths they qualify: as for
    // every key, the last line wins. A value that means nothing is reported and
    // read as if the line were absent, but not in err (see _readConfigToolPath()).
    if (state.rarToolLine) {
        const QString rarTool = state.rarToolLine->trimmed().toLower();
        if (rarTool == QLatin1String("rar") || rarTool == QLatin1String("7zip"))
            _rarTool = rarTool;
        else {
            _error(tr("RAR_TOOL must be rar or 7zip."));
            state.rarToolLine.reset();
        }
    }
    if (state.par2ToolLine && !par2::parseTool(*state.par2ToolLine, _par2Tool))
        _error(tr("PAR2_TOOL must be auto, parpar, par2cmdline or multipar."));
    if (state.rarSourceLine && !externaltool::parseMode(*state.rarSourceLine, _rarPathMode)) {
        _error(tr("RAR_SOURCE must be auto or custom."));
        state.rarSourceLine.reset();
    }
    if (state.par2SourceLine && !externaltool::parseMode(*state.par2SourceLine, _par2PathMode)) {
        _error(tr("PAR2_SOURCE must be auto or custom."));
        state.par2SourceLine.reset();
    }
}


bool NgPost::_resolveConfigTools(const ConfigParseState &state)
{
    // A missing tool is only worth saying when this configuration can use it:
    // an install that never compresses or generates par2 would otherwise be
    // told at every start about a tool it does not use. A post that asks for
    // it later (the GUI boxes, --compress, --gen_par2) still gets the explicit
    // message from PostingJob::_canCompress() and _canGenPar2().
    bool const legacyPacking = state.legacyAutoCompress && !state.parsedPack;
    bool const par2Requested = _par2Pct > 0 || _doPar2 || legacyPacking
        || _packAutoKeywords.contains(sOptionNames[Opt::GEN_PAR2]);
    bool const compressRequested = _doCompress || legacyPacking
        || _packAutoKeywords.contains(sOptionNames[Opt::COMPRESS]);

    // How a *_PATH line is read. With an explicit *_SOURCE, as written: a custom
    // path never falls back to another executable. Without one, the configuration
    // predates *_SOURCE: a bundled path (even of an old AppImage mount) becomes
    // automatic discovery of that tool, an executable path stays custom, and a
    // path that no longer exists falls back to automatic discovery, as PAR2_PATH
    // always did. A line that does not do what it says is reported, but not in
    // err: that stops ngPost, the very place where the settings get fixed.
    QString par2Tool = par2::toolName(_par2Tool);
    _readConfigToolPath(QStringLiteral("PAR2_PATH"),
                        QStringLiteral("PAR2_SOURCE"),
                        { QStringLiteral("parpar"),
                          QStringLiteral("par2cmdline"),
                          QStringLiteral("multipar") },
                        par2Tool,
                        _par2PathMode,
                        _par2PathConfig,
                        state.par2SourceLine.has_value(),
                        par2ArgsInUse(),
                        par2Requested);
    par2::parseTool(par2Tool, _par2Tool);
    const QString rarNamed = externaltool::archiverForFile(_rarPathConfig);
    if (!state.rarToolLine && !rarNamed.isEmpty()
        && (!state.rarSourceLine || _rarPathMode == externaltool::PathMode::Custom))
        _rarTool = rarNamed;
    _readConfigToolPath(QStringLiteral("RAR_PATH"),
                        QStringLiteral("RAR_SOURCE"),
                        { QStringLiteral("rar"), QStringLiteral("7zip") },
                        _rarTool,
                        _rarPathMode,
                        _rarPathConfig,
                        state.rarSourceLine.has_value(),
                        _rarArgs,
                        compressRequested);
    // The example configuration sets RAR_TOOL = rar next to a commented
    // RAR_PATH = /usr/bin/7z: rar's switches would make 7-Zip fail every time.
    if (_rarPathMode == externaltool::PathMode::Custom && !rarNamed.isEmpty()
        && rarNamed != _rarTool) {
        _error(tr("Configuration: RAR_TOOL = %1 does not match RAR_PATH = %2; %3 is used.")
                   .arg(_rarTool, _rarPathConfig, rarNamed));
        _rarTool = rarNamed;
    }
    _par2Path = externaltool::resolve(par2Tool, _par2PathMode, _par2PathConfig).path;
    _rarPath = externaltool::resolve(_rarTool, _rarPathMode, _rarPathConfig).path;

    return par2Requested;
}


void NgPost::_validateConfigPar2Args(bool par2Requested)
{
    // A custom line written for another engine cannot run: par2j reads
    // /switches where the other two read -switches. Said here rather than at the
    // par2 step, after the compression, with only the tool's own error to show.
    if (par2Requested && !_par2ArgsCustom.isEmpty()) {
        bool multiParStyle = false, otherStyle = false;
        for (QString const &token : QProcess::splitCommand(_par2ArgsCustom)) {
            multiParStyle = multiParStyle || token.startsWith(QLatin1Char('/'));
            otherStyle = otherStyle || token.startsWith(QLatin1Char('-'));
        }
        bool const multiPar = par2ToolInUse() == par2::Tool::MultiPar;
        if ((multiPar && otherStyle && !multiParStyle)
            || (!multiPar && multiParStyle && !otherStyle))
            _error(tr("Configuration: PAR2_ARGS_CUSTOM is written for another tool than %1, so the "
                      "par2 step would fail. Comment that line out, or write it for %1.")
                       .arg(par2::toolName(par2ToolInUse())));
    }
}


void NgPost::_applyConfigVpnProfiles(ConfigParseState &state)
{
    // Phase 4 — legacy single-profile config (VPN_BACKEND + VPN_CONFIG_PATH).
    // Migrate it into a "Default" profile by copying the .ovpn/.conf into
    // <configDir>/vpn/ if no [vpn_profile] block was found.
    if (state.parsedVpnProfiles.isEmpty() && !state.legacyVpnConfigPath.isEmpty()) {
        QFileInfo legacy(state.legacyVpnConfigPath);
        if (legacy.exists() && legacy.isFile()) {
            const QString vpnBase = QDir(_loadedConfigDir.isEmpty() ? PathHelper::configDir()
                                                                    : _loadedConfigDir)
                                        .filePath(QStringLiteral("vpn"));
            QDir().mkpath(vpnBase);
            QString destName = legacy.fileName();
            QString destPath = QDir(vpnBase).filePath(destName);
            if (!QFile::exists(destPath))
                QFile::copy(state.legacyVpnConfigPath, destPath);
            VpnProfile p;
            p.name = QStringLiteral("Default");
            bool ok = false;
            VpnManager::Backend b = VpnManager::backendFromString(state.legacyVpnBackend, &ok);
            p.backend = ok ? b : VpnManager::Backend::OpenVPN;
            p.configFileName = destName;
            p.configBaseDir = _loadedConfigDir;
            p.hasAuth = false; // legacy didn't track creds
            state.parsedVpnProfiles << p;
            state.parsedActiveVpnProfile = p.name;
            if (useHMI() || !_quiet)
                _log(tr("VPN: migrated legacy VPN_CONFIG_PATH into profile 'Default'"));
        }
    }

    if (_vpnManager)
        _vpnManager->setProfilesFromConfig(state.parsedVpnProfiles, state.parsedActiveVpnProfile);
}

QString NgPost::_parseConfig(const QString &configPath, bool isDefaultConfig)
{
    QString err;
    QFileInfo fileInfo(configPath);
    if (!fileInfo.exists() || !fileInfo.isFile() || !fileInfo.isReadable())
        err = tr("The config file '%1' is not readable...").arg(configPath);
    else
        _loadedConfigDir = fileInfo.absolutePath();

    // CRITICAL: while we are LOADING a config, the VpnManager setters
    // (setConfigPath / setAutoConnect / setBackend) would emit configChanged,
    // and our NgPost handler connects that to saveConfig(). If we let those
    // fire during parse, saveConfig() writes the in-memory state mid-parse
    // — *before* the [server] blocks have been loaded — and silently wipes
    // the user's servers from the file on disk.
    // Block VpnManager signals only for the duration of the parse.
    bool vpnSignalsWereBlocked = false;
    if (_vpnManager)
        vpnSignalsWereBlocked = _vpnManager->blockSignals(true);

    ConfigParseState state;

    _autoPacking = AutoPacking();
    _par2ArgsCustom.clear();
    _par2ToolFallback = par2::Tool::Auto;
    _par2PathConfig.clear();
    _rarPathConfig.clear();
    _rarTool = QStringLiteral("rar");
    _par2Tool = par2::Tool::Auto;
    _par2PathMode = _rarPathMode = externaltool::PathMode::Automatic;

    // Only the file saveConfig() writes can be merged with it later: a -c
    // configuration is read, never written back.
    _configRead = false;
    _configBelief.clear();
    _configKeptForRestart.clear();
    _configSections.clear();
    _ownSections.clear();
    _sectionsKept = false;
    if (isDefaultConfig) {
        QFile snapshot(fileInfo.absoluteFilePath());
        if (snapshot.open(QIODevice::ReadOnly | QIODevice::Text)) {
            QString const text = QString::fromUtf8(snapshot.readAll());
            _configRead = true; // even empty: what is added to it later is an edit
            _configBelief = topLevelSettings(text);
            _configSections = sectionsText(text);
        }
    }

    _readConfigFile(fileInfo, state, err);

    _settleConfigToolNames(state);

    const bool par2Requested = _resolveConfigTools(state);

    _validateConfigPar2Args(par2Requested);

    // --par2_path replaces this choice for the run, and says so itself.
    _applyPar2Fallback(par2Requested && !_par2PathOnCommandLine);

    if (state.legacyAutoCompress && !state.parsedPack) {
        _packAutoKeywords = defaultPackKeywords();
        enableAutoPacking();
    }
    _settleAutoPacking(state);

    _applyConfigVpnProfiles(state);

    _ownSections = sectionsText(_ownSectionBlocks());

    if (err.isEmpty())
        _ensurePostHistoryHeader();

    // Restore VpnManager signal emission. From here on, setters can validly
    // notify NgPost::saveConfig().
    if (_vpnManager)
        _vpnManager->blockSignals(vpnSignalsWereBlocked);

    return err;
}

void NgPost::_syntax(char *appName)
{
    QString app = QFileInfo(appName).fileName();
    const QString configExample =
        QDir::toNativeSeparators(PathHelper::configDirPath()
                                 + QStringLiteral("/ngPost.conf"));
    _cout << desc() << "\n"
          << tr("Syntax: ") << app << " (options)* (-i <file or folder> | --auto <folder> | --monitor <folder>)+\n";
    for (const QCommandLineOption & opt : sCmdOptions)
    {
        if (!VpnManager::vpnPlatformSupported() && _isVpnOverrideOption(opt))
            continue;
        if (opt.valueName() == sOptionNames[Opt::SERVER])
            _cout << "\n// " << tr("you can provide servers in one string using -S and/or split the parameters for ONE SINGLE server (this will overwrite the configuration file)") << "\n";
        else if (opt.valueName() == sOptionNames[Opt::TMP_DIR])
            _cout << "\n// " << tr("for compression and par2 support") << "\n";
        else if (opt.valueName() == sOptionNames[Opt::AUTO_DIR])
            _cout << "\n// " << tr("automated posting (scanning and/or monitoring)") << "\n";
        else if (opt.valueName() == sOptionNames[Opt::INPUT])
            _cout << "\n// " << tr("quick posting (several files/folders)") << "\n";
        else if (opt.valueName() == sOptionNames[Opt::OBFUSCATE])
            _cout << "\n// " << tr("general options") << "\n";
        else if (opt.names().first() == sOptionNames[Opt::KEEP_NFO_EXTENSION])
            _cout << "\n// " << tr("NFO options") << "\n";
        else if (opt.names().first() == sOptionNames[Opt::VPN])
            _cout << "\n// " << tr("VPN overrides (one-shot, not saved to config)") << "\n";

        QStringList optionNames;
        for (const QString &name : opt.names())
            optionNames << QStringLiteral("%1%2").arg(name.size() == 1 ? QStringLiteral("-") : QStringLiteral("--"), name);
        _cout << QString("\t%1: %2\n").arg(optionNames.join(QStringLiteral(" or ")), -22)
                                      .arg(tr(opt.description().toLocal8Bit().constData()));
    }

    _cout << "\n" << tr("Examples:") << "\n"
          << "  - " << tr("with monitoring") << ": " << app << " --monitor /data/folder1 --monitor /data/folder2 --auto_compress --rm_posted --disp_progress files\n"
          << "  - " << tr("with auto post")  << ": " << app << " --auto /data/folder1 --auto /data/folder2 --compress --gen_par2 --gen_name --gen_pass --rar_size 42 --disp_progress files\n"
          << "  - " << tr("with compression, filename obfuscation, random password and par2") << ": " << app << " -i /tmp/file1 -i /tmp/folder1 -o /nzb/myPost.nzb --compress --gen_name --gen_pass --gen_par2\n"
          << "  - " << tr("with config file") << ": " << app << " -c \""
          << configExample
          << "\" -m \"password=qwerty42\" -f ngPost@nowhere.com -i /tmp/file1 -i /tmp/file2 -i /tmp/folderToPost1 -i /tmp/folderToPost2\n"
          << "  - " << tr("with all params") << ":  " << app << " -t 1 -m \"password=qwerty42\" -m \"metaKey=someValue\" -h news.newshosting.com -P 443 -s -u user -p pass -n 30 -f ngPost@nowhere.com \
 -g \"alt.binaries.test,alt.binaries.test2\" -a 64000 -i /tmp/folderToPost -o /tmp/folderToPost.nzb\n"
          << "\n"
          << tr("If you don't provide the output file (nzb file), we will create it in the nzbPath with the name of the first file or folder given in the command line.") << "\n"
          << tr("so in the second example above, the nzb would be: /tmp/file1.nzb") << "\n"
          << MB_FLUSH;
}

//! A script that kept pointing at the folder adoption came from reads settings
//! that never had a POST_DB line, so its posts go to the database of the new
//! folder while the adopted configuration still uses the old one. Nothing is
//! lost either way, but the history quietly ends up in two files -- which is
//! the very split the folder change exists to remove.
void NgPost::_warnIfConfigWasAdoptedFrom(const QString &confPath)
{
    const QString legacyDir = PathHelper::adoptedLegacyConfigDir();
    if (legacyDir.isEmpty())
        return;

    const QString givenDir =
        QDir::cleanPath(QFileInfo(confPath).absoluteDir().absolutePath());
    if (givenDir != legacyDir)
        return;

    const QString retained = PathHelper::adoptedLegacyHistoryPath();
    // Nothing was retained, or this configuration already selects it: the two
    // agree, so there is nothing to warn about.
    if (retained.isEmpty() || QDir::cleanPath(_postDbFile) == retained)
        return;

    _cerr << tr("Warning: this configuration file is the one ngPost adopted when it moved "
                "your settings to \"%1\".\n"
                "It has no POST_DB line, so this run records its posts in\n    %2\n"
                "while the adopted configuration uses\n    %3\n"
                "Point this command at \"%1/ngPost.conf\", or add \"POST_DB = %3\" to "
                "this file, to keep a single history.")
                 .arg(PathHelper::configDirPath(), _postDbFile, retained)
          << "\n"
          << MB_FLUSH;
}

void NgPost::_reportConfigDirMigration()
{
    // Reached from several entry points on purpose — the GUI, the CLI with a
    // default config, and the CLI with -c, which never goes through
    // parseDefaultConfig() at all. Saying it once is the point.
    if (_configDirMigrationReported)
        return;
    _configDirMigrationReported = true;

    const PathHelper::ConfigDirMigrationResult &m = PathHelper::configDirMigrationResult();

    switch (m.status)
    {
    case PathHelper::ConfigDirMigrationStatus::Migrated:
    {
        QString msg = tr(
            "ngPost used to keep your settings in a folder named after the program "
            "file, so renaming or updating the application (an AppImage is renamed "
            "on install and on every update) silently started ngPost with an empty "
            "configuration and an empty post history.\n\n"
            "The folder is now always called \"ngPost\", and your settings have been "
            "brought over to it:\n"
            "    from: %1\n"
            "    to:   %2\n\n"
            "Brought over: %3")
            .arg(m.legacyDir, m.targetDir, m.adopted.join(QStringLiteral(", ")));
        msg += tr("\n\nThe old folder was left as it was — configuration assets were "
                  "copied, not moved, so a script or a cron job passing "
                  "\"-c %1/ngPost.conf\" still reads the same settings. SQLite history "
                  "files were not copied or moved: this makes the operation immediate "
                  "and avoids touching a live database and its WAL files.")
                   .arg(m.legacyDir);
        if (!m.retainedHistoryPath.isEmpty())
            msg += tr("\n\nOne thing does change for such a script: the old "
                      "configuration file has no POST_DB line, so it now records its "
                      "posts in the database of the new folder rather than in the one "
                      "below. Point the script at \"%1/ngPost.conf\" — or add "
                      "\"POST_DB = %2\" to the old file — to keep a single history. "
                      "ngPost says so again if it sees that file used.")
                       .arg(m.targetDir, m.retainedHistoryPath);
        if (!m.retainedHistoryPath.isEmpty())
            msg += tr("\n\nYour existing post history remains available at:\n    %1\n"
                      "The adopted configuration continues to use that exact database.")
                       .arg(m.retainedHistoryPath);
        if (!m.savedConfigPath.isEmpty())
            msg += tr("\n\nA snapshot of your previous configuration was saved as:\n    %1")
                       .arg(m.savedConfigPath);
        if (!m.skipped.isEmpty())
            msg += tr("\n\nLeft behind in the old folder:\n    %1")
                       .arg(m.skipped.join(QStringLiteral("\n    ")));
        if (!m.otherLegacyDirs.isEmpty())
            msg += tr("\n\nOther ngPost configuration folders were found and left untouched — "
                      "only one install can be adopted:\n    %1")
                       .arg(m.otherLegacyDirs.join(QStringLiteral("\n    ")));
        msg += tr("\n\nThis version is already running on the new folder: "
                  "there is nothing to restart and nothing else to do.");

        // Always surfaced, --quiet included: it happens once in the lifetime
        // of an install, and a script that logs nothing else should still
        // record where its configuration went.
#ifdef __USE_HMI__
        if (useHMI())
            QMessageBox::information(nullptr, tr("Configuration folder updated"), msg);
        else
#endif
            _cerr << msg << "\n" << MB_FLUSH;
        break;
    }
    case PathHelper::ConfigDirMigrationStatus::SkippedTargetConfigured:
    {
        // Several configured folders: whoever hand-edits an old one is wasting
        // their time, so name them all. Informational, so --quiet silences it.
        QStringList others = m.otherLegacyDirs;
        others.prepend(m.legacyDir);
        if (useHMI() || !_quiet) {
            const QString msg =
                tr("Other ngPost configuration folders were found and left untouched:\n    %1\n"
                   "The folder in use is %2; it already contains configuration or history data.")
                    .arg(others.join(QStringLiteral("\n    ")), m.targetDir);
#ifdef __USE_HMI__
            if (useHMI())
                _log(msg);
            else
#endif
                _cerr << msg << "\n" << MB_FLUSH;
        }
        break;
    }
    case PathHelper::ConfigDirMigrationStatus::Failed:
    {
        const QString warning =
            tr("ngPost could not adopt the configuration found in:\n%1\n\n(%2)\n\n"
               "No existing source file was modified or deleted. Safe, non-conflicting "
               "files may already have been copied to %3. ngPost will stop before "
               "using that folder and retry the adoption on the next start. Fix the "
               "reported cause or copy ngPost.conf over by hand.")
                .arg(m.legacyDir, m.error, m.targetDir);
#ifdef __USE_HMI__
        if (useHMI())
            QMessageBox::warning(nullptr, tr("Configuration folder"), warning);
        else
#endif
            _cerr << tr("WARNING: ") << warning << "\n" << MB_FLUSH;
        break;
    }
    case PathHelper::ConfigDirMigrationStatus::NotNeeded:
        break;
    }
}

QString NgPost::parseDefaultConfig()
{
    // Cross-platform config dir migration. This is intentionally non
    // destructive: the ngPost 4.16 config remains available at its legacy path.
    auto migration = PathHelper::migrateLegacyConfigIfNeeded();
    if (migration.status == PathHelper::ConfigMigrationStatus::NeedsOverwriteConfirmation)
    {
        bool confirmed = false;
#ifdef __USE_HMI__
        if (useHMI())
        {
            const int answer = QMessageBox::question(
                nullptr,
                tr("Config migration"),
                tr("The legacy config and the new config resolve to the same file:\n%1\n\n"
                   "ngPost must create a backup before this file can be reused by the new config layout.\n"
                   "Create a .bak backup and continue?")
                    .arg(migration.newPath),
                QMessageBox::Yes | QMessageBox::No,
                QMessageBox::No);
            confirmed = (answer == QMessageBox::Yes);
        }
        else
#endif
        {
            const QString yesArg = QStringLiteral("--") + sOptionNames[Opt::YES];
            confirmed = QCoreApplication::arguments().contains(yesArg);
        }

        if (!confirmed)
        {
            return tr("Config migration requires confirmation because legacy and new config paths are the same: %1\n"
                      "No file was overwritten. Re-run with --yes in CLI mode to create a .bak backup and continue.")
                .arg(migration.newPath);
        }

        migration = PathHelper::migrateLegacyConfigIfNeeded(true);
    }

    switch (migration.status)
    {
    case PathHelper::ConfigMigrationStatus::CopiedAndKeptLegacy:
        if (useHMI())
            _log(tr("Migrated legacy config to: %1\nLegacy config kept at: %2")
                     .arg(migration.newPath, migration.legacyPath));
        else if (!_quiet)
            _cerr << tr("Migrated legacy config to: %1\nLegacy config kept at: %2")
                         .arg(migration.newPath, migration.legacyPath)
                  << "\n" << MB_FLUSH;
        break;
    case PathHelper::ConfigMigrationStatus::SkippedNewExists:
        if (useHMI())
            _log(tr("New config already exists: %1\nLegacy config kept at: %2")
                     .arg(migration.newPath, migration.legacyPath));
        else if (!_quiet)
            _cerr << tr("New config already exists: %1\nLegacy config kept at: %2")
                         .arg(migration.newPath, migration.legacyPath)
                  << "\n" << MB_FLUSH;
        if (migration.legacyModifiedAfterMigration)
        {
            // The legacy file (e.g. ngPost.conf next to ngPost.exe) was
            // touched after we stopped reading it: whoever is editing it by
            // hand is silently wasting their time. Always surface this,
            // regardless of --quiet, since it points at a real user mistake.
            const QString warning = tr(
                "A configuration file was found next to the application:\n%1\n\n"
                "It was modified after ngPost switched to a per-user configuration "
                "folder, but it is no longer read — your changes there are being "
                "ignored.\n\nYour active configuration file is:\n%2")
                .arg(migration.legacyPath, migration.newPath);
#ifdef __USE_HMI__
            if (useHMI())
                QMessageBox::warning(nullptr, tr("Ignored configuration file"), warning);
            else
#endif
                _cerr << tr("WARNING: ") << warning << "\n" << MB_FLUSH;
        }
        break;
    case PathHelper::ConfigMigrationStatus::AlreadyMigrated:
        if (!migration.backupPath.isEmpty()) {
            if (useHMI())
                _log(tr("Config backup created before migration: %1")
                         .arg(migration.backupPath));
            else if (!_quiet)
                _cerr << tr("Config backup created before migration: %1")
                             .arg(migration.backupPath)
                      << "\n" << MB_FLUSH;
        }
        break;
    case PathHelper::ConfigMigrationStatus::BackupFailed:
        return tr("Config migration failed: could not create backup '%1'.")
            .arg(migration.backupPath);
    case PathHelper::ConfigMigrationStatus::CopyFailed:
        return tr("Config migration failed: could not copy legacy config '%1' to '%2'.")
            .arg(migration.legacyPath, migration.newPath);
    case PathHelper::ConfigMigrationStatus::NoLegacy:
    case PathHelper::ConfigMigrationStatus::NeedsOverwriteConfirmation:
        break;
    }

    QString conf = PathHelper::configFilePath();

    // After the migrations, so the copies they just made are covered too, and
    // before anything reads the credentials out of the file. An installation
    // predating this is left at whatever mode it was first written with --
    // 0644 under a standard umask, and there are 0777 ones in the wild.
    PathHelper::SecretsHardeningResult const hardening = PathHelper::hardenConfigSecrets();
    for (QString const &path : hardening.repaired)
        _log(tr("Restricted '%1' to your account: it holds your credentials and was "
                "readable by other users of this machine")
                     .arg(path));
    for (QString const &problem : hardening.unrepairable)
        _error(tr("Warning: %1").arg(problem));

#ifdef __USE_HMI__
    if (useHMI() && firstconfig::isFirstStart())
        _firstStart = firstconfig::write(conf,
                                         firstconfig::text(
                                             firstconfig::lookAround(_translators.keys())));
#endif
    return _readDefaultConfig(conf);
}

QString NgPost::_readDefaultConfig(const QString &conf)
{
    QString err;
    QFileInfo defaultConf(conf);
    if (defaultConf.exists() && defaultConf.isFile())
    {
        if (!_quiet)
            _cout << tr("Using default config file: %1").arg(conf) << "\n" << MB_FLUSH;
        err = _parseConfig(conf, true);
    }
    else
        qCritical() << "The default config file doesn't exist: " << conf;
    return err;
}

bool NgPost::_confirmMasterSwitchWithoutVpnProfileIfNeeded()
{
#ifdef __USE_HMI__
    if (!useHMI() || !_vpnManager)
        return true;

    QString detail;
    if (!_vpnManager->shouldConfirmMasterSwitchWithoutProfile(&detail)
        || _vpnManager->jobNeedsVpn(_nntpServers))
        return true;

    QMessageBox msgBox(_hmi);
    msgBox.setIcon(QMessageBox::Warning);
    msgBox.setWindowTitle(tr("VPN warning"));
    msgBox.setText(tr("VPN is enabled globally, but no VPN profile is configured or selected."));
    msgBox.setInformativeText(
        tr("%1\n\nIf you continue, this post will run without VPN.\n\n"
           "Setting: Button 'VPN...' -> 'Profiles' & "
           "'Route all ngPost connections through the VPN'")
            .arg(detail));
    QPushButton *continueButton = msgBox.addButton(tr("Continue"), QMessageBox::AcceptRole);
    QPushButton *cancelButton = msgBox.addButton(tr("Cancel"), QMessageBox::RejectRole);
    msgBox.setDefaultButton(cancelButton);
    msgBox.exec();

    return msgBox.clickedButton() == continueButton;
#else
    return true;
#endif
}

bool NgPost::_confirmPostingAdmission()
{
    const quint64 generation = _postingCancelGeneration;
    // Admission can run a nested event loop. A stop remains binding even if
    // every canceled job has finished before the user answers the dialog.
    return !_cancelingAll && _confirmMasterSwitchWithoutVpnProfileIfNeeded()
        && generation == _postingCancelGeneration;
}

bool NgPost::startPostingJob(PostingJob *job)
{
    const auto notify = qScopeGuard([this] { emit postingStateChanged(); });
    // Admission may open a VPN dialog before this job enters _pendingJobs or
    // _activeJob. Its nested event loop must not allow shutdown in that gap.
    const auto admission = holdShutdown();
    _lastPostingStartCanceled = false;
#ifdef __DEBUG__
qDebug() << "[MB_TRACE][Issue#82][NgPost::startPostingJob] job: " << job
         << ", file: " << job->nzbName();
#endif
#ifdef __USE_HMI__
    if (_hmi)
    {
        connect(job, &PostingJob::articlesNumber, _hmi, &MainWindow::onSetProgressBarRange,  Qt::QueuedConnection);
        if (!job->widget())
            connect(job, &PostingJob::postingStarted,  _hmi->autoWidget(), &AutoPostWidget::onMonitorJobStart);
    }
#endif

    if (!_confirmPostingAdmission()) {
        _lastPostingStartCanceled = true;
        _discardUnstartedJob(job);
        return false;
    }

    // VPN gate (Phase 3): ask the VpnManager whether this job can run NOW.
    //   Proceed: the job activates (or queues behind another active job)
    //   Wait   : the VPN is being brought up; we queue the job, retain a
    //            slot in the VpnManager, and the Connected signal will
    //            flush the queue below
    //   Blocked: cannot start the VPN; queue the job, popup shown. Activation
    //            will only happen after the user fixes the situation AND
    //            another action re-triggers a queue advance (typically the
    //            stateChanged(Connected) listener).
    VpnManager::Admission adm = VpnManager::Admission::Proceed;
    if (_vpnManager) {
        job->_vpnRequired = _vpnManager->jobNeedsVpn(_nntpServers);
        adm = _vpnManager->admitJob(_nntpServers, job->_vpnRequired);
    }

    if (adm == VpnManager::Admission::Blocked
        || adm == VpnManager::Admission::Wait) {
        if (adm == VpnManager::Admission::Blocked && !useHMI()) {
            _discardUnstartedJob(job);
            return false;
        }
        // Job parked in the queue. retainForJob is deferred to the moment
        // the job actually activates (via the stateChanged(Connected) flush
        // or a subsequent startPostingJob attempt).
        _pendingJobs << job;
        return false;
    }

    if (_activeJob || _queuePaused) {
        _pendingJobs << job;
        if (_preparePacking)
        {
            if (_activeJob && _activeJob->isPacked() && !_packingJob)
                _prepareNextPacking();
        }
        return false;
    } else {
        _applyNextNbRetry();
        _applyNextMsgIdSuffix();
        _activeJob = job;
        _retainVpnForJob(_activeJob);
        emit job->startPosting(true);
        return true;
    }
}

void NgPost::_discardUnstartedJob(PostingJob *job)
{
    if (!job)
        return;
    // Fresh jobs snapshot their history row in the constructor. A job refused
    // before activation never became a post, so remove that row. A resume
    // points at an existing post and must keep it.
    if (!job->isResumeFromHistory() && job->historyPostId() > 0 && _historyService) {
        QString historyError;
        if (!_historyService->deletePost(job->historyPostId(), &historyError))
            _error(tr("History: could not remove the canceled post %1: %2")
                       .arg(job->historyPostId())
                       .arg(historyError),
                   ERROR_CODE::ERR_HISTORY);
    }
    job->deleteLater();
}

void NgPost::_retainVpnForJob(PostingJob *job)
{
    if (!job || !_vpnManager || !job->_vpnRequired || job->_vpnRetained)
        return;
    _vpnManager->retainForJob();
    job->_vpnRetained = true;
}

void NgPost::_releaseVpnForJob(PostingJob *job)
{
    if (!job || !_vpnManager || !job->_vpnRetained)
        return;
    job->_vpnRetained = false;
    _vpnManager->releaseForJob();
}

#ifdef __DEBUG__
void NgPost::_dumpParams() const
{
    QString servers;
    for (NntpServerParams *srv : _nntpServers)
        servers += srv->str() + " ";
    qDebug() << "[NgPost::_dumpParams]>>>>>>>>>>>>>>>>>>\n"
             << "nb Servers: " << _nntpServers.size() << ": " << servers

             << "\n\nnbThreads: " << _nbThreads << " nb Inputs: " << _nbFiles
             << ", nzbPath: " << _nzbPath << ", nzbName" << _nzbName

             << "\ninputDir: " << _inputDir << ", autoDelete: " << _delAuto
             << ", packAutoKeywords:" << _packAutoKeywords << ", autoClose: " << _autoCloseTabs
             << "\n, monitor delay: " << _monitorSecDelayScan
             << " ignore dir: " << _monitorIgnoreDir << " ext: " << _monitorExtensions
             << "\n\nfrom: " << _from.c_str() << ", genFrom: " << _genFrom
             << ", saveFrom: " << _saveFrom << ", groups: " << _grpList.join(",")
             << " policy: " << sGroupPolicies[_groupPolicy].toUpper()
             << "\narticleSize: " << sArticleSize << ", obfuscate articles: " << _obfuscateArticles
             << ", obfuscate file name: " << _obfuscateFileName
             << ", disp progress bar: " << _dispProgressBar
             << ", disp posting files: " << _dispFilesPosting
             << ", logInFile (GUI only): " << (_logFile == nullptr ? "NO" : "YES")
             << "\n\ncompression settings: <tmp_path: " << _tmpPath << ">"
#ifdef __USE_TMP_RAM__
             << " <ram_path: " << _ramPath << " ratio: " << _ramRatio << ">"
#endif
             << ", <rar_path: " << _rarPath << ">"
             << ", <rar_size: " << _rarSize << ">"
             << "\n<par2_pct: " << _par2Pct << ">"
             << ", <par2_path: " << _par2Path << ">"
             << ", <par2_pathCfg: " << _par2PathConfig << ">"
             << ", <par2_args: " << _par2Args << ">"
             << "\n\ncompress: " << _doCompress << ", doPar2: " << _doPar2
             << ", gen_name: " << _genName << ", genPass: " << _genPass << "\nrarName: " << _rarName
             << ", rarPass set: " << !_rarPass.isEmpty() << ", lengthName: " << _lengthName
             << ", lengthPass: " << _lengthPass << "\n[NgPost::_dumpParams]<<<<<<<<<<<<<<<<<<\n";
}
#endif


void NgPost::_showVersionASCII() const
{
    _cout << sNgPostASCII << "                          v" << sVersion << "\n\n"
          << PostingJob::sslSupportInfo() << "\n"
          << MB_FLUSH;
}

void NgPost::rememberOwnConfig()
{
    QString text;
    QTextStream stream(&text);
    _writeConfigKeys(stream);
    stream.flush();
    _configOwn = topLevelSettings(text);
}

void NgPost::_writeConfigKeys(QTextStream &stream)
{
    _writeConfigGeneral(stream);
    _writeConfigPostCommands(stream);
    _writeConfigPostInfo(stream);
    _writeConfigMonitoring(stream);
    _writeConfigPosting(stream);
    _writeConfigVpn(stream);
    _writeConfigTransfer(stream);
    _writeConfigPacking(stream);
    _writeConfigArchive(stream);
    _writeConfigPar2(stream);
}

void NgPost::_writeConfigGeneral(QTextStream &stream)
{
    // clang-format off
    // One stream line per line of the file: the layout mirrors what is written.
    stream << tr("# ngPost configuration file") << "\n"
           << "#\n"
           << "#\n"
           << "\n"
           << tr("## Lang for the app. Currently supported: EN, FR, ES, DE, NL, PT, ZH") << "\n"
           << "lang = " << _lang.toUpper() << "\n"
           << "\n"
           << tr("## use Proxy (only Socks5 type!)") << "\n"
           << (_proxyUrl.isEmpty() ? QStringLiteral("#PROXY_SOCKS5 = user:pass@192.168.1.1:5555") : "PROXY_SOCKS5 = " + _proxyUrl) << "\n"
           << "\n"
           << tr("## destination folder for all your nzb") << "\n"
           << tr("## if you don't put anything, the nzb will be generated in the folder of ngPost on Windows and in /tmp on Linux") << "\n"
           << tr("## this will be overwritten if you use the option -o with the full path of the nzb") << "\n"
           << "nzbPath  = " << (_nzbPath.isEmpty() ? _nzbPathConf : _nzbPath) << "\n"
           << "\n"
           << tr("## Shutdown command to switch off the computer when ngPost is done with all its queued posting") << "\n"
           << tr("## this should mainly used with the auto posting") << "\n"
           << tr("## you could use whatever script instead (like to send a mail...)") << "\n"
           << tr("## the three lines below are for Windows, Linux and macOS, in that order;")
           << "\n"
           << tr("## the last two need sudo rights without a password. Uncomment one as it is:")
           << "\n"
           << tr("## anything after the = is the command, including a note in parentheses.")
           << "\n"
           << "#SHUTDOWN_CMD = shutdown /s /f /t 0\n"
           << "#SHUTDOWN_CMD = sudo -n /sbin/poweroff\n"
           << "#SHUTDOWN_CMD = sudo -n shutdown -h now\n"
           << "SHUTDOWN_CMD = " << _shutdownCmd << "\n"
           << "\n"
           << tr("## upload the nzb to a specific URL") << "\n"
           << tr("## only http, https or ftp (neither ftps or sftp are supported)") << "\n"
           << tr("#NZB_UPLOAD_URL = ftp://user:pass@url_or_ip:21") << "\n"
           << (_urlNzbUploadStr.isEmpty() ? QString() : QString("NZB_UPLOAD_URL = %1\n").arg(_urlNzbUploadStr))
           << "\n";
    // clang-format on
}

void NgPost::_writeConfigPostCommands(QTextStream &stream)
{
    // clang-format off
    stream << tr("## execute a command or script at the end of each post (see examples)") << "\n"
           << tr("## you can use several post commands by defining several NZB_POST_CMD") << "\n"
           << tr("## here is the list of the available variables") << "\n"
           << "" ;
    for (PostInfoTemplate::FieldDoc const &field : PostInfoTemplate::fields())
        stream << "##   " << QString::fromLatin1(field.placeholder).leftJustified(22)
               << ": "
               << QCoreApplication::translate("PostInfoTemplate", field.description)
               << "\n";
    stream << "##   " << QString(QStringLiteral("__date:<format>__")).leftJustified(22)
           << ": " << tr("date of the post, ex: __date:dd/MM/yyyy__") << "\n"
           << "##   " << QString(QStringLiteral("__meta:<name>__")).leftJustified(22)
           << ": " << tr("one of your own fields (--post_meta, or --meta to publish it too)")
           << "\n"
           << "#\n"
           << "#NZB_POST_CMD = scp \"__nzbPath__\" myBox.com:~/nzbs/\n"
           << "#NZB_POST_CMD = zip \"__nzbPath__.zip\" \"__nzbPath__\"\n"
           << "#NZB_POST_CMD = ~/scripts/postNZB.sh \"__nzbPath__\" \"__groups__\" __rarName__ __rarPass__ __sizeInByte__ __nbFiles__ __nbArticles__ __nbArticlesFailed__\n"
           << "#NZB_POST_CMD = mysql -h localhost -D myDB -u myUser -pmyPass-e \"INSERT INTO POST (release, rarName, rarPass, size) VALUES('__nzbName__', '__rarName__', '__rarPass__', '__sizeInByte__')\"\n"
           << "#NZB_POST_CMD = cmd.exe /C move \"__nzbPath__\" \"C:\\ngPost\\nzb\\__nzbName__{{__rarPass__}}.nzb\"\n"
           << "#NZB_POST_CMD = curl -X POST -F \"file=@__nzbPath__\" -F \"api=12345\" -F \"cat=45\" -F \"private=no\" https://usenet.com/post-api\n"
           << "" ;
    for (const QString &nzbPostCmd : _nzbPostCmd)
        stream << "NZB_POST_CMD = " << nzbPostCmd << "\n";
    stream << "\n"
           << "\n";
    // clang-format on
}

void NgPost::_writeConfigPostInfo(QTextStream &stream)
{
    // clang-format off
    stream << tr("## write a post info file next to the nzb after each post") << "\n"
           << tr("## you give the model, ngPost fills in the blanks: it knows no index format") << "\n"
           << tr("## the model can live anywhere you can read, the file anywhere you can write") << "\n"
           << tr("## a bare file name means \"next to this file\"; write the full path otherwise") << "\n"
           << "#POST_INFO_TEMPLATE = my_record_sheet.txt\n"
           << (_postInfoTemplate.isEmpty()
                   ? QString()
                   : QString("POST_INFO_TEMPLATE = %1\n").arg(_postInfoTemplate))
           << "\n"
           << tr("## where to write it (the variables above work here too)") << "\n"
           << (_postInfoOutput == QString(sDefaultPostInfoOutput) ? "#" : "")
           << "POST_INFO_OUTPUT = " << _postInfoOutput << "\n"
           << "\n"
           << tr("## by default no post info file is written for a failed or partial post,") << "\n"
           << tr("## which is what you want when an index imports them automatically") << "\n"
           << (_postInfoOnlySuccess ? "#" : "") << "POST_INFO_ONLY_ON_SUCCESS = "
           << (_postInfoOnlySuccess ? "true" : "false") << "\n"
           << "\n"
           << tr("## kill a post command that hangs, in seconds (0 = wait forever)") << "\n"
           << tr("## ngPost waits for its post commands before quitting, so a stuck one") << "\n"
           << tr("## keeps it alive; Ctrl+C always interrupts") << "\n"
           << (_postCmdTimeoutSec == 0 ? "#" : "") << "POST_CMD_TIMEOUT = "
           << (_postCmdTimeoutSec == 0 ? 300 : _postCmdTimeoutSec) << "\n"
           << "\n"
           << tr("## same for the nzb upload, which would otherwise block the exit") << "\n"
           << (_nzbUploadTimeoutSec == sDefaultNzbUploadTimeoutSec ? "#" : "")
           << "NZB_UPLOAD_TIMEOUT = " << _nzbUploadTimeoutSec << "\n"
           << "\n"
           << tr("## a post command that fails is reported but does not fail the run;") << "\n"
           << tr("## set this to true if you automate and want a non zero exit code") << "\n"
           << (_postCmdFailIsError ? "" : "#") << "POST_CMD_FAIL_IS_ERROR = true\n"
           << "\n"
           << tr("## the archive password is never put in the environment nor in the json") << "\n"
           << tr("## given to a post command; __rarPass__ in the arguments still works") << "\n"
           << (_postCmdExposePassword ? "" : "#") << "POST_CMD_EXPOSE_PASSWORD = true\n"
           << "\n";
    // clang-format on
}

void NgPost::_writeConfigMonitoring(QTextStream &stream)
{
    // clang-format off
    stream << tr("## nzb files are normally all created in nzbPath") << "\n"
           << tr("## but using this option, the nzb of each monitoring folder will be stored in their own folder (created in nzbPath)") << "\n"
           << (_monitor_nzb_folders  ? "" : "#") << "MONITOR_NZB_FOLDERS = true\n"
           << "\n"
           << tr("## for monitoring, extension file filter for new incoming files (coma separated, no dot)") << "\n"
           << (_monitorExtensions.isEmpty()  ? "#" : "") << "MONITOR_EXTENSIONS = "
           << (_monitorExtensions.isEmpty() ? "mkv,mp4,avi,zip,tar,gz,iso" : _monitorExtensions.join(",")) << "\n"
           << "\n"
           << tr("## for monitoring, ignore new incoming folders") << "\n"
           << (_monitorIgnoreDir  ? "" : "#") << "MONITOR_IGNORE_DIR = true\n"
           << tr("## for monitoring, delay to check the size of an incoming file/folder to make sure it is fully arrived before posting it") << "\n"
           << tr("## must be between 1sec and 120sec (otherwise default: 1sec)") << "\n"
           << "MONITOR_SEC_DELAY_SCAN = "  << _monitorSecDelayScan << "\n"
           << "\n\n"
           << tr("## Default folder to open to select files from the HMI") << "\n"
           << "inputDir = " << _inputDir << "\n"
           << "\n"
           << tr("## History posting file") << "\n"
           << tr("## each succesful post will append a line with the date, the file name, the archive name, the password...") << "\n"
           << (_postHistoryFile.isEmpty()  ? "#" : "") <<"POST_HISTORY = "
           << (_postHistoryFile.isEmpty()  ? "/nzb/ngPost_history.csv" : _postHistoryFile) << "\n"
           << "\n"
           << tr("## Character used to separate fields in the history posting file") << "\n"
           << (_historyFieldSeparator == QString(sDefaultFieldSeparator) ? "#" : "") << "FIELD_SEPARATOR = " << _historyFieldSeparator << "\n"
           << "\n"
           << tr("## Structured SQLite history database") << "\n"
           << "POST_DB = " << postDbAtNextStart() << "\n"
           << tr("## Store archive passwords in the structured history database") << "\n"
           << "HISTORY_STORE_PASSWORDS = " << (_historyStorePasswords ? "true" : "false") << "\n"
           << "\n";
    // clang-format on
}

void NgPost::_writeConfigPosting(QTextStream &stream)
{
    // clang-format off
    stream << "GROUPS   = " << _grpList.join(",") << "\n"
           << "\n"
           << tr("## If you give several Groups (comma separated) you've 3 policies for posting:") << "\n"
           << tr("##    ALL       : everything is posted on ALL the Groups") << "\n"
           << tr("##    EACH_POST : each Post will be posted on a random Group from the list") << "\n"
           << tr("##    EACH_FILE : each File will be posted on a random Group from the list") << "\n"
           << "GROUP_POLICY = " << sGroupPolicies[_groupPolicy].toUpper()
           << "\n"
           << "\n"
           << tr("## uncomment the next line if you want a fixed uploader email (in the nzb and in the header of each articles)") << "\n"
           << tr("## if you let it commented, we'll generate ONE random email for all the posts of the session") << "\n"
           << (_saveFrom  ? "" : "#") << "FROM = " << xml2txt(_from.c_str()) << "\n"
           << "\n"
           << tr("## Generate new random poster for each post (--auto or --monitor)") << "\n"
           << tr("## if this option is set the FROM email just above will be ignored") << "\n"
           << (_genFrom  ? "" : "#") << "GEN_FROM = true" << "\n"
           << "\n"
           << "\n"
           << tr("## uncomment the next line to limit the number of threads,  (by default it'll use the number of cores)") << "\n"
           << tr("## all the connections are spread equally on those posting threads") << "\n"
           << "thread  =  " << _nbThreads << "\n"
           << "\n"
           << "\n"
           << tr("## How to display progressbar in command line: NONE, BAR, FILES") << "\n"
           << (_dispProgressBar  ? "" : "#") << "DISP_Progress = BAR\n"
           << (_dispFilesPosting ? "" : "#") << "DISP_Progress = FILES\n"
           << "\n"
           << "\n"
           << tr("## suffix of the msg_id for all the articles (cf nzb file)") << "\n"
           << (msgIdSuffix() == QLatin1String("ngPost") ? QStringLiteral("#msg_id  =  ngPost\n") : QString("msg_id  =  %1\n").arg(msgIdSuffix()))
           << "\n"
           << tr("## article size (default 700k)") << "\n"
           << "article_size = " << sArticleSize << "\n"
           << "\n"
           << tr("## number of retry to post an Article in case of failure (probably due to an already existing msg-id)") << "\n"
           << "retry = " << nbRetry() << "\n"
           << "\n"
           << "\n"
           << tr("## uncomment the following line to obfuscate the subjects of each Article") << "\n"
           << tr("## /!\\ CAREFUL you won't find your post if you lose the nzb file /!\\") << "\n"
           << tr("## 'filename' renames the input files with a random name before compressing") << "\n"
           << tr("## them, so the archive carries no original name. Both can be asked at once.") << "\n"
           << (_obfuscateArticles || _obfuscateFileName ? "" : "#") << "obfuscate = "
           << _obfuscationKinds({ _obfuscateArticles, _obfuscateFileName }) << "\n"
           << "\n"
           << tr("## remove accents and special characters from the nzb file names") << "\n"
           << (_removeAccentsOnNzbFileName  ? "" : "#") << "NZB_RM_ACCENTS = true\n"
           << "\n"
           << tr("## close Quick Post Tabs when posted successfully (for the GUI)") << "\n"
           << (_autoCloseTabs  ? "" : "#") << "AUTO_CLOSE_TABS = true\n"
           << "\n"
           << tr("## check GitHub (Hydro74000/ngPost) for a new ngPost release at each GUI start") << "\n"
           << "CHECK_FOR_UPDATES = " << (_checkForUpdates ? "true" : "false") << "\n"
           << tr("## where the updates come from: stable, unstable or preview (default: where this ngPost came from)") << "\n"
           << (_updateChecker->isChannelChosen() ? "" : "#") << "UPDATE_CHANNEL = "
           << UpdateChecker::channelName(_updateChecker->channel()) << "\n"
           << "\n"
           << tr("## User interface zoom percentage (80 to 150, default 100)") << "\n"
           << "UI_ZOOM = " << _uiZoom << "\n"
           << "\n"
           << tr("## User interface theme: auto (follows the system, default), light or dark") << "\n"
           << "UI_THEME = " << _uiTheme << "\n"
           << "\n";
    // clang-format on
}

void NgPost::_writeConfigVpn(QTextStream &stream)
{
    // clang-format off
    stream << tr("## tunnel selected ngPost connections through an embedded VPN") << "\n"
           << tr("## the VPN affects ngPost only; the rest of the system is unchanged") << "\n"
           << "VPN_AUTO_CONNECT = " << (_vpnManager && _vpnManager->autoConnect() ? "true" : "false") << "\n"
           << "VPN_ACTIVE_PROFILE = " << (_vpnManager ? _vpnManager->activeProfileName() : QString()) << "\n"
           << tr("## CLI only: wait for the machine-wide VPN lease (0 fails immediately; range 0..1440)") << "\n"
           << "VPN_LEASE_WAIT_MINUTES = " << (_vpnManager ? _vpnManager->leaseWaitMinutes() : 5) << "\n"
           << tr("## VPN recovery attempts (0 = unlimited; range 0..1000)") << "\n"
           << "VPN_RECOVERY_MAX_ATTEMPTS = " << (_vpnManager ? _vpnManager->recoveryMaxAttempts() : 0) << "\n"
           << "\n";
    // clang-format on
}

void NgPost::_writeConfigTransfer(QTextStream &stream)
{
    // clang-format off
    stream << tr("## when obfuscating file names, keep the .nfo extension visible") << "\n"
           << (_keepNfoExtension ? "" : "#") << "KEEP_NFO_EXTENSION = true\n"
           << "\n"
           << tr("## copy the .nfo file (if present in the original files) next to the generated nzb") << "\n"
           << (_copyNfoWithNzb ? "" : "#") << "NZB_COPY_NFO = true\n"
           << "\n"
           << tr("## auto-post (--auto / --monitor): if a posted file has a sibling .nfo") << "\n"
           << tr("## (same name, different extension) next to it, include that .nfo in the same post") << "\n"
           << (_autoIncludeNfo ? "" : "#") << "AUTO_INCLUDE_NFO = true\n"
           << "\n"
           << "\n"
           << tr("## Time to wait (seconds) before trying to resume a Post automatically in case of loss of Network (min: %1)").arg(
                  sDefaultResumeWaitInSec) << "\n"
           << "RESUME_WAIT = " << _waitDurationBeforeAutoResume << "\n"
           << "\n"
           << tr("## By default, ngPost tries to resume a Post if the network is down.") << "\n"
           << tr("## it won't stop trying until the network is back and the post is finished properly") << "\n"
           << tr("## disabling auto-resume still preserves unconfirmed articles as unknown") << "\n"
           << (_tryResumePostWhenConnectionLost  ? "#" : "") << "NO_RESUME_AUTO = true\n"
           << "\n"
           << tr("## if there is no activity on a connection it will be closed and restarted") << "\n"
           << tr("## The duration is in second, default: %1, min: %2)").arg(sDefaultSocketTimeOut/1000).arg(sMinSocketTimeOut/1000) << "\n"
           << "SOCK_TIMEOUT = " << _socketTimeOut / 1000 << "\n"
           << "\n"
           << tr("## when several Posts are queued, prepare the packing of the next Post while uploading the current one") << "\n"
           << (_preparePacking ? "" : "#") << "PREPARE_PACKING = true" << "\n"
           << "\n"
           << tr("## What a start does with the posts an earlier session left queued: ask, paused, auto or never") << "\n"
           << tr("## (with a window: ask by default, restored and paused; without one: never, kept apart and not run)") << "\n"
           << _queueRestoreLine() << "\n"
           << "\n"
           << tr("## Queue: with PREPARE_PACKING, how many posts are prepared ahead while another one is posted (default: 2)") << "\n"
           << (_queuePreparedMax >= 0 ? "" : "#") << "QUEUE_PREPARED_MAX = "
           << (_queuePreparedMax >= 0 ? _queuePreparedMax : 2) << "\n"
           << tr("## Queue: free space (MB) kept on the temporary folder; a post that would take it waits") << "\n"
           << (_queueTmpMarginMb == 1024 ? "#" : "") << "QUEUE_TMP_MARGIN = " << _queueTmpMarginMb << "\n"
           << tr("## Queue: closing the window with posts queued: ask, keep them for the next start, or clear them") << "\n"
           << (_queueKeepOnClose == QLatin1String("ask") ? "#" : "") << "QUEUE_KEEP_ON_CLOSE = " << _queueKeepOnClose << "\n"
           << "\n"
           << tr("## For GUI ONLY, save the logs in a file (to debug potential crashes)") << "\n"
           << tr("## ngPost.log is written in the ngPost configuration folder") << "\n"
           << tr("## The log is overwritten each time ngPost is launched") << "\n"
           << tr("## => after a crash, please SAVE the log before relaunching ngPost") << "\n"
           << (_logStream != nullptr ? "" : "#") << "LOG_IN_FILE = true" << "\n"
           << "\n"
           << "\n"
           << "\n"
           << "\n";
    // clang-format on
}

void NgPost::_writeConfigPacking(QTextStream &stream)
{
    // clang-format off
    stream << "##############################################################\n"
           << "##           Compression and par2 section                   ##\n"
           << "##############################################################\n"
           << "\n"
           << tr("## Shortcut for automatic packing for both GUI and CMD using --pack") << "\n"
           << tr("## (in the GUI: the posting tabs, the Auto Posting tab has its own AUTO_PACK)") << "\n"
           << tr("## coma separated list using the keywords COMPRESS, GEN_NAME, GEN_PASS and GEN_PAR2") << "\n"
           << tr("## For Auto posting and Monitoring if you don't use COMPRESS you need GEN_PA2") << "\n"
           << tr("#PACK = COMPRESS, GEN_NAME, GEN_PASS, GEN_PAR2") << "\n"
           << tr("#PACK = GEN_PAR2") << "\n";
    // PACK is what the Compression settings dialog and the switch of the main
    // window say, never what the post in front happens to tick: that used to
    // rewrite it with the choices of one post, or of the Auto Posting tab.
    stream << (_packAuto && _packAutoKeywords.size() ? QString("PACK = %1\n").arg(_packAutoKeywords.join(", ").toUpper()) : "")
           << "\n"
           << tr("## use the same Password for all your Posts using compression") << "\n"
      #ifdef __USE_HMI__
           << (_rarPassFixed.isEmpty()  ? "#" : "")
      #else
           << (_rarPassFixed.isEmpty()  ? "#" : "")
      #endif
           << "RAR_PASS = " << (_rarPassFixed.isEmpty()  ? "yourPassword" : _rarPassFixed) << "\n"
           << "\n"
           << tr("## password of the archives of the GUI's Auto Posting: none, random or default") << "\n"
           << tr("## (not set: the default password above, else a random one if PACK has GEN_PASS)") << "\n"
           << "AUTO_PASS = "
           << autoPassNames().value(_autoPass == AutoPass::Unset ? implicitAutoPass() : _autoPass)
           << "\n"
           << "\n";
    _writeConfigAutoPosting(stream);
    stream << tr("## temporary folder where the compressed files and par2 will be stored") << "\n"
           << tr("## so we can post directly a compressed (obfuscated or not) archive of the selected files") << "\n"
           << tr("## /!\\ The directory MUST HAVE WRITE PERMISSION /!\\") << "\n"
           << tr("## this is set for Linux environment, Windows users MUST change it") << "\n"
           << "TMP_DIR = " << _tmpPath << "\n"
           << "\n";
#ifdef __USE_TMP_RAM__
    stream << tr("## temporary folder with size constraint, typically a tmpfs partition") << "\n"
           << tr("## the size of a post multiply by TMP_RAM_RATIO must available on the disk") << "\n"
           << tr("## otherwise ngPost will use TMP_DIR (with no check there)") << "\n"
           << tr("## (uncomment and define TMP_RAM to activate the feature, make sure the path is writable)") << "\n"
           << (_ramPath.isEmpty() ? "#" : "") << "TMP_RAM = " << (_ramPath.isEmpty() ? "/mnt/ngPost_tmpfs" : _ramPath) << "\n"
           << "\n"
           << tr("## Ratio used on the source files size to compensate the par2 generation") << "\n"
           << tr("## min is 10% to be sure (so 1.1), max 2.0") << "\n"
           << "TMP_RAM_RATIO = " << _ramRatio << "\n"
           << "\n";
#endif
    // clang-format on
}

void NgPost::_writeConfigAutoPosting(QTextStream &stream)
{
    // Always written: the tab keeps what it was given, whatever PACK, LENGTH_*,
    // KEEP_RAR or the default password become afterwards.
    QStringList pack;
    if (_autoPacking.compress)
        pack << sOptionNames[Opt::COMPRESS];
    if (_autoPacking.genName)
        pack << sOptionNames[Opt::GEN_NAME];
    if (_autoPacking.doPar2)
        pack << sOptionNames[Opt::GEN_PAR2];
    bool const par2Default = _autoPacking.par2Pct < 0;
    Obfuscation const hidden = _autoObfuscation();
    // clang-format off
    stream << tr("## packing of the GUI's Auto Posting, apart from PACK: COMPRESS, GEN_NAME and GEN_PAR2") << "\n"
           << tr("## (at least COMPRESS or GEN_PAR2; its password is AUTO_PASS above)") << "\n"
           << "AUTO_PACK = " << pack.join(", ").toUpper() << "\n"
           << tr("## length of its random archive names and passwords") << "\n"
           << "AUTO_LENGTH_NAME = " << _autoPacking.lengthName << "\n"
           << "AUTO_LENGTH_PASS = " << _autoPacking.lengthPass << "\n"
           << tr("## keep its archives and par2 files after a successful post") << "\n"
           << "AUTO_KEEP_RAR = " << (_autoPacking.keepRar ? "true" : "false") << "\n"
           << tr("## its par2 redundancy percentage (not set: the PAR2 settings below)") << "\n"
           << (par2Default ? "#" : "") << "AUTO_PAR2_PCT = "
           << (par2Default ? _par2PctDefault : static_cast<uint>(_autoPacking.par2Pct)) << "\n"
           << tr("## what its posts hide: none, article, filename or both (not set: obfuscate above)") << "\n"
           << (_autoPacking.obfuscation ? "" : "#") << "AUTO_OBFUSCATE = "
           << (hidden.articles || hidden.fileName ? _obfuscationKinds(hidden) : QStringLiteral("none")) << "\n"
           << "\n";
    // clang-format on
}

void NgPost::_writeConfigArchive(QTextStream &stream)
{
    // clang-format off
    stream << "RAR_TOOL = " << _rarTool << "\n"
           << (_rarPathMode == externaltool::PathMode::Automatic && !_rarPathConfig.isEmpty()
                   ? QString() : QString("RAR_SOURCE = %1\n").arg(externaltool::modeName(_rarPathMode)))
           << tr("## Automatic paths use the selected tool from the current bundle or the system. Custom paths must point to an executable.") << "\n"
           << (!_rarPathConfig.isEmpty() ? QString("RAR_PATH = %1\n").arg(_rarPathConfig) : QString())
           << "\n"
           << tr("## RAR EXTRA options (the first 'a' will be added automatically)") << "\n"
           << tr("## -hp will be added if you use a password with --gen_pass, --rar_pass or using the HMI") << "\n"
           << tr("## -v42m will be added with --rar_size or using the HMI") << "\n"
           << tr("## you could change the compression level, lock the archive, add redundancy...") << "\n"
           << tr("## the first line below is for rar, the second for 7-zip:") << "\n"
           << "#RAR_EXTRA = -ep1 -m0 -k -rr5p\n"
           << "#RAR_EXTRA = -mx0 -mhe=on\n"
           << (_rarArgs.isEmpty() ? "" : QString("RAR_EXTRA = %1\n").arg(_rarArgs) )
           << "\n"
           << tr("## RAR volume size in MiB (1 MiB = 1048576 bytes; 0 means no split without RAR_MAX)") << "\n"
           << tr("## feel free to change the value or to comment the next line if you don't want to split the archive") << "\n"
           << "RAR_SIZE = " << _rarSize << "\n"
           << "\n"
           << tr("## Optional maximum number of archive volumes; commented means no limit.") << "\n"
           << tr("## When enabled, this limit takes priority over RAR_SIZE if a larger volume size is needed.") << "\n"
           << tr("## The size is calculated from the source size with rounding; RAR_SIZE in this file is not rewritten.") << "\n"
           << (_useRarMax ? "" : "#") << "RAR_MAX = " << _rarMax << "\n"
           << "\n"
           << tr("##  keep rar folder after posting (otherwise it is automatically deleted uppon successful post)") << "\n"
           << (_keepRarDefault ? "" : "#") << "KEEP_RAR = true\n"
           << "\n"
           << "## " << tr("Remove root (parent) folder when compressing Folders using RAR") << "\n"
           << (_rarNoRootFolder  ? "" : "#") << "RAR_NO_ROOT_FOLDER = true\n"
           << "\n";
    // clang-format on
}

void NgPost::_writeConfigPar2(QTextStream &stream)
{
    // clang-format off
    stream << tr("## par2 redundancy percentage (0 by default meaning NO par2 generation)") << "\n"
           << "PAR2_PCT = " << _par2PctDefault << "\n"
           << "PAR2_TOOL = " << par2::toolName(_par2Tool) << "\n"
           << (_par2PathMode == externaltool::PathMode::Automatic && !_par2PathConfig.isEmpty()
                   ? QString() : QString("PAR2_SOURCE = %1\n").arg(externaltool::modeName(_par2PathMode)))
           << "\n"
           << tr("## Automatic paths use the selected tool from the current bundle or the system. Custom paths must point to an executable.") << "\n";
    if (!_par2PathConfig.isEmpty())
        stream << "PAR2_PATH = " << _par2PathConfig << "\n";
#if defined(Q_OS_WIN) || defined(WIN32) || defined(__MINGW64__)
    stream << "#PAR2_PATH = <your_path>parpar.exe\n"
           << "#PAR2_PATH = <your_path>par2j64.exe\n";
#else
    stream << "#PAR2_PATH = /usr/bin/par2\n"
           << "#PAR2_PATH = <your_path>/parpar\n";
#endif
    stream << "\n"
           << tr("## fixed parameters for the par2 (or alternative) command") << "\n"
           << tr("## The PAR2 Settings window of the GUI owns this line and rewrites it from its "
                 "fields, so editing it here does not last.")
           << "\n"
           << (_par2Args.isEmpty() ? "" : QString("PAR2_ARGS = %1\n").arg(_par2Args))
           << "\n"
           << tr("## Your own arguments: uncomment one line below and ngPost runs it instead of")
           << "\n"
           << tr("## PAR2_ARGS, without ever rewriting it. Only the redundancy of each post is")
           << "\n"
           << tr("## replaced. Comment it again to go back to the PAR2 Settings fields.") << "\n"
           << tr("## Write it for the tool PAR2_TOOL selects: one rejects the switches of another.")
           << "\n"
           << tr("## the three lines below are for ParPar, par2cmdline and MultiPar, in that")
           << "\n"
           << tr("## order. Uncomment one as it is: everything after the = is passed to the")
           << "\n"
           << tr("## tool, a note in parentheses included.") << "\n"
           << "#PAR2_ARGS_CUSTOM = -s1M --auto-slice-size -r1n*0.6 -m2048M -p1l --progress stdout -q\n"
           << "#PAR2_ARGS_CUSTOM = c -l -m1024 -r8 -s768000\n"
           << "#PAR2_ARGS_CUSTOM = c /rr8 /sn3000 /rd3 /ls2 /lr260000000\n"
           << (_par2ArgsCustom.isEmpty()
                   ? ""
                   : QString("PAR2_ARGS_CUSTOM = %1\n").arg(_par2ArgsCustom))
           << "\n"
           << tr("## PAR2 slice size in bytes, used by --check to weigh a loss against the")
           << "\n"
           << tr("## recovery blocks. Without it the check infers one and refuses to declare")
           << "\n"
           << tr("## a post beyond repair.") << "\n"
           << "#PAR2_BLOCK_SIZE = 768000\n"
           << (_par2BlockSize > 0 ? QString("PAR2_BLOCK_SIZE = %1\n").arg(_par2BlockSize) : "")
           << "\n"
           << "\n"
           << tr("## length of the random generated archive's file name") << "\n"
           << "LENGTH_NAME = " << _lengthNameDefault << "\n"
           << "\n"
           << tr("## length of the random archive's passsword") << "\n"
           << "LENGTH_PASS = "<< _lengthPassDefault << "\n"
           << "\n"
           << "\n"
           << "\n"
           << "\n"
           << "##############################################################\n"
           << "##                   servers section                        ##\n"
           << "##############################################################\n"
           << "\n";
    // clang-format on
}

QString NgPost::_ownSectionBlocks()
{
    QString text;
    QTextStream stream(&text);
    _writeServerBlocks(stream);
    _writeConfigVpnProfiles(stream);
    return text;
}

void NgPost::_writeServerBlocks(QTextStream &stream) const
{
    // clang-format off
    for (NntpServerParams *param : _nntpServers)
    {
        stream << "[server]\n"
               << "host = " << param->host << "\n"
               << "port = " << param->port << "\n"
               << "ssl  = " << (param->useSSL ? "true" : "false") << "\n"
               << "user = " << param->user.c_str() << "\n"
               << "pass = " << param->pass.c_str() << "\n"
               << "connection = " << param->nbCons << "\n"
               << "enabled = " << (param->enabled ? "true":"false") << "\n"
               << "nzbCheck = " << (param->nzbCheck ? "true":"false") << "\n"
               << "useVpn = " << (param->useVpn ? "true":"false") << "\n"
               << "\n\n";
    }
    // clang-format on
}

void NgPost::_writeConfigSections(QTextStream &stream, const std::optional<FileSections> &kept)
{
    if (!kept)
        _writeServerBlocks(stream);
    // The file's own, a blank line before each block.
    else if (!kept->blocks.isEmpty())
        stream << QString(kept->blocks)
                      .replace(QLatin1String("\n[server]\n"), QLatin1String("\n\n[server]\n"))
                      .replace(QLatin1String("\n[vpn_profile]\n"),
                               QLatin1String("\n\n[vpn_profile]\n"))
               << "\n\n\n";
    // clang-format off
    stream << tr("## You can add as many server if you have several providers by adding other \"server\" sections") << "\n"
           << "#[server]\n"
           << "#host = news.otherprovider.com\n"
           << "#port = 563\n"
           << "#ssl  = true\n"
           << "#user = myOtherUser\n"
           << "#pass = myOtherPass\n"
           << "#connection = 15\n"
           << "#enabled = false\n"
           << "#nzbCheck = false\n"
           << "\n";
    // clang-format on
    if (!kept)
        _writeConfigVpnProfiles(stream);
}

void NgPost::_writeConfigVpnProfiles(QTextStream &stream)
{
    // clang-format off
    // Phase 4 — VPN profiles. The config files themselves live under
    // <configDir>/vpn/; we only persist metadata here. Credentials are
    // never saved in this file (keychain or inline-in-ovpn only).
    if (_vpnManager) {
        for (VpnProfile const &p : _vpnManager->profiles()) {
            stream << "[vpn_profile]\n"
                   << "name        = " << p.name << "\n"
                   << "backend     = " << VpnManager::backendToString(p.backend) << "\n"
                   << "config_file = " << p.configFileName << "\n"
                   << "has_auth    = " << (p.hasAuth ? "true" : "false") << "\n"
                   << "\n";
        }
    }
    // clang-format on
}

QString NgPost::settingOf(const QString &line, Opt key)
{
    const int equal = line.indexOf(QLatin1Char('='));
    return equal > 0 && line.left(equal).trimmed().toLower() == sOptionNames[key]
        ? line.mid(equal + 1).trimmed()
        : QString();
}

std::optional<NgPost::FileSections> NgPost::_editedSections(const QString &conf) const
{
    QFile file(conf);
    if (!_configRead || !file.open(QIODevice::ReadOnly | QIODevice::Text))
        return std::nullopt; // nothing tells an edit from ngPost's own state
    const QString text = QString::fromUtf8(file.readAll());
    FileSections theirs{ sectionsText(text),
                         topLevelSettings(text).value(
                             sOptionNames[Opt::VPN_ACTIVE_PROFILE].toLower()) };
    // Emptied, or cut short: no edit of its blocks.
    if (text.trimmed().isEmpty() || (theirs.blocks == _configSections && !_sectionsKept))
        return std::nullopt;
    return theirs;
}

std::optional<NgPost::FileSections> NgPost::_sectionsToKeep(const QString &conf)
{
    std::optional<FileSections> theirs = _editedSections(conf);
    // Two blocks have no identity a merge could rely on: one side or the other.
    // ngPost's own unchanged, there is nothing of it to lose.
    const QString own = sectionsText(_ownSectionBlocks());
    while (theirs && own != _ownSections) {
        if (theirs->blocks == own)
            return std::nullopt; // the same change on both sides
        const bool keep = _askWhichSections(conf);
        std::optional<FileSections> now = _editedSections(conf);
        if (!now)
            return std::nullopt; // back to what ngPost knows: nothing to choose
        // Edited again meanwhile: the answer was not about that.
        const bool same = now->blocks == theirs->blocks;
        theirs = std::move(now);
        if (!same && useHMI() && !isExiting())
            continue;
        if (keep)
            break;
        _error(
            tr("The [server] and [vpn_profile] blocks of '%1' were edited by hand, and this save "
               "writes the ones ngPost holds instead: those changes are lost. Change servers and "
               "VPN profiles in the GUI, or with ngPost closed.")
                .arg(conf));
        return std::nullopt;
    }
    if (theirs && theirs->blocks != _configSections)
        _log(tr("The servers or VPN profiles of '%1' were changed in the file while ngPost was "
                "running: they are kept there, and used after a restart.")
                 .arg(conf));
    if (theirs)
        _dropDeletedProfiles(*theirs);
    return theirs;
}

void NgPost::_dropDeletedProfiles(FileSections &kept)
{
    // Deleted in ngPost, its tunnel file went with it: brought back by the
    // file, it would be a VPN that cannot start, and posts that go without.
    const auto namesOf = [](const QString &blocks) {
        QStringList names;
        for (const QString &line : blocks.split(QLatin1Char('\n')))
            names << settingOf(line, Opt::VPN_PROFILE_NAME);
        return names;
    };
    const QStringList known = namesOf(_ownSections);
    const QStringList own = namesOf(sectionsText(_ownSectionBlocks()));
    QStringList lines, block;
    QString name;
    VpnProfile profile;
    const auto endBlock = [&] {
        const bool deleted = !name.isEmpty() && known.contains(name) && !own.contains(name);
        if (!deleted || QFileInfo::exists(profile.absoluteConfigPath()))
            lines << block;
        block.clear();
        name.clear();
        profile.configFileName.clear();
    };
    for (const QString &line : kept.blocks.split(QLatin1Char('\n'))) {
        if (line.startsWith(QLatin1Char('[')))
            endBlock();
        block << line;
        if (const QString value = settingOf(line, Opt::VPN_PROFILE_NAME); !value.isEmpty())
            name = value;
        if (const QString value = settingOf(line, Opt::VPN_PROFILE_CONFIG_FILE); !value.isEmpty())
            profile.configFileName = value;
    }
    endBlock();
    kept.blocks = lines.join(QLatin1Char('\n'));
}

void NgPost::_settleActiveProfile(const FileSections &written,
                                  QString &text,
                                  QMap<QString, QString> &belief) const
{
    // The one the merge settled on, else ngPost's, else the file's, as long as
    // the blocks written hold it: one renamed or deleted in ngPost is not there.
    const QString key = sOptionNames[Opt::VPN_ACTIVE_PROFILE].toLower();
    const QStringList lines = written.blocks.split(QLatin1Char('\n'));
    const auto held = [&lines](const QString &name) {
        return std::any_of(lines.cbegin(), lines.cend(), [&name](const QString &line) {
            return !name.isEmpty() && settingOf(line, Opt::VPN_PROFILE_NAME) == name;
        });
    };
    const QString merged = topLevelSettings(text).value(key);
    QString active;
    for (const QString &name : { merged,
                                 _vpnManager ? _vpnManager->activeProfileName() : QString(),
                                 written.activeProfile })
        if (active.isEmpty() && held(name))
            active = name;
    if (active == merged)
        return;
    setTopLevelValue(text, key, active, QString());
    belief.insert(key, active);
}

bool NgPost::_askWhichSections(const QString &conf)
{
#ifdef __USE_HMI__
    if (!_hmi || isExiting())
        return true;
    const auto shutdownHold = holdShutdown();
    const QScopedValueRollback<bool> asking(_askingSections, true);
    QMessageBox box(QMessageBox::Question,
                    tr("Servers changed in two places"),
                    tr("The servers or VPN profiles were changed in ngPost, and also in its "
                       "configuration file:\n%1\n\nWhich ones do you want to keep?")
                        .arg(QDir::toNativeSeparators(conf)),
                    QMessageBox::NoButton,
                    _hmi);
    box.setObjectName(QStringLiteral("whichServersBox"));
    box.setInformativeText(tr("Those of the file are used after a restart."));
    QPushButton *theirs = box.addButton(tr("Keep those of the file"), QMessageBox::RejectRole);
    QPushButton *mine = box.addButton(tr("Keep those of ngPost"), QMessageBox::AcceptRole);
    box.setDefaultButton(theirs);
    box.setEscapeButton(theirs);
    box.exec();
    return box.clickedButton() != mine;
#else
    Q_UNUSED(conf)
    return true;
#endif
}

void NgPost::saveConfig(bool silent)
{
    // What the windows show is not read here: a field reaches NgPost once it is
    // validated, and only then the file.
    if (_askingSections)
        return; // a save under way waits for an answer, then writes all this too
    emit configSaved(_writeConfig(silent));
}

bool NgPost::_writeConfig(bool silent)
{
    QString conf = PathHelper::configFilePath();

    // Opened before the text is built, as it always was: when the folder refuses a
    // new file, the configuration is left alone and the writer does not run.
    QSaveFile file(conf);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        _error(tr("Error: Couldn't write default configuration file: %1").arg(conf));
        return false;
    }

    const std::optional<FileSections> kept = _sectionsToKeep(conf);

    // Built in memory: this text is what ngPost holds, and the file may have
    // been edited since it was read. _mergeExternalConfigEdits() folds those
    // edits into it, so nothing needs to be copied aside.
    QString text;
    {
        QTextStream stream(&text);
        _writeConfigKeys(stream);
        _writeConfigSections(stream, kept);
        stream.flush();
        if (stream.status() != QTextStream::Ok) {
            _error(tr("Error: Couldn't write default configuration file: %1").arg(conf));
            return false;
        }
    }

    QMap<QString, QString> own;
    QMap<QString, QString> belief = _mergeExternalConfigEdits(text, &own);
    _settleActiveProfile(kept.value_or(FileSections{ sectionsText(_ownSectionBlocks()), {} }),
                         text,
                         belief);
    {
        QTextStream out(&file);
        out << text;
        out.flush();
        if (out.status() != QTextStream::Ok) {
            file.cancelWriting();
            _error(tr("Error: Couldn't write default configuration file: %1").arg(conf));
            return false;
        }
    }
    if (!file.commit()) {
        _error(tr("Error: Couldn't write default configuration file: %1").arg(conf));
        return false;
    }
    // QSaveFile keeps the permissions of the file it replaced, and gives a
    // brand new one 0666 minus the umask. Either way it is the NNTP and
    // proxy credentials plus the fixed archive password sitting in a file
    // every other account on this machine can read.
    if (!PathHelper::restrictToOwner(conf))
        _error(tr("Warning: '%1' holds your credentials but could not be restricted to "
                  "you; anyone with an account on this machine may be able to read it")
                   .arg(conf));
    _configBelief = belief;
    if (!_configOwn.isEmpty() && !own.isEmpty())
        _configOwn = own;
    _configRead = true;
    _configSections = sectionsText(text);
    _ownSections = sectionsText(_ownSectionBlocks());
    _sectionsKept = kept.has_value();
    if (!silent)
        _log(tr("the config '%1' file has been updated").arg(conf));
    return true;
}

void NgPost::keepFilesOfCurrentPosts()
{
    ++_delWithdrawals; // nor a file still waiting for another attempt to queue it
    // Thread safe, only main thread is using this (NgPost or HMI)
    if (_activeJob)
        _activeJob->setDelFilesAfterPosted(false);
    for (PostingJob *job : _pendingJobs)
        job->setDelFilesAfterPosted(false);
    // Those the queue made already, then the ones it still holds.
    emit sourcesKept();
    QString err;
    if (_postQueue && !_postQueue->keepSources(&err))
        _error(tr("History database error: %1").arg(err), ERROR_CODE::ERR_HISTORY);
}

void NgPost::addMonitoringFolder(const QString &dirPath)
{
    if (_folderMonitor)
        _folderMonitor->addFolder(dirPath);
}

const QString NgPost::sNgPostASCII = QString(
    "                   __________               __\n"
    "       ____    ____\\______   \\____  _______/  |_\n"
    "      /    \\  / ___\\|     ___/  _ \\/  ___/\\   __\\\n"
    "     |   |  \\/ /_/  >    |  (  <_> )___ \\  |  |\n"
    "     |___|  /\\___  /|____|   \\____/____  > |__|\n"
    "          \\//_____/                    \\/\n"
    "             ---   b y   H y d r o   ---\n");
