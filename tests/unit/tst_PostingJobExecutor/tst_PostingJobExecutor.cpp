// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// PostingJobExecutor on real PostingJobs, an in-process NgPost, the history
// database and the mock NNTP server (plan_queue.md lot C3): a preparation
// ends without any transfer, an activation posts exactly what was prepared,
// acknowledgements are tied to their run, a run ends once, and a failed
// queue write starts nothing.
//
//========================================================================

#include "FakeTools.h"
#include "MockNntpServer.h"
#include "NgPost.h"
#include "PostingJob.h"
#include "PostingJobExecutor.h"
#include "TestEnv.h"
#include "TestMain.h"
#include "history/HistoryQueueStore.h"
#include "history/NzbSecret.h"
#include "history/OrphanClaims.h"
#include "history/QueueReconstruction.h"
#include "history/PostHistoryService.h"
#include "history/ResumePlanner.h"
#include "queue/OwnerLock.h"
#include "queue/PostQueue.h"
#include "queue/QueueScheduler.h"
#include "tools/ExternalToolProcess.h"
#include "tools/PreparationWorkspace.h"
#include "tools/PreparationRecovery.h"
#include "tools/SourceMoves.h"
#include "tools/ToolProofs.h"
#include "utils/NativeFileIdentity.h"
#include "utils/PathHelper.h"

#include <QProcess>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QTimer>
#include <QUuid>
#include <QThread>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtTest>

#include <algorithm>
#include <tuple>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <thread>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#endif

// Where a supervisor proves the stop of a tool and all its descendants (lot
// C5.6; macOS: all of its session).
#if defined(Q_OS_LINUX) || defined(Q_OS_WIN) || defined(Q_OS_MACOS)
#define PROVEN_SUPERVISION 1
#endif

// A compression with obfuscated names is refused where no stop of its tool can
// be proven (macOS, lot C5.12b): the tests of those renames run elsewhere, and
// anEntryQueuedBeforeIsNeverRenamedWhereNoStopCanBeProven tells the refusal.
#ifdef PROVEN_SUPERVISION
#define SKIP_WITHOUT_SOURCE_MOVES() (void)0
#else
#define SKIP_WITHOUT_SOURCE_MOVES()                                                                \
    QSKIP("a compression with obfuscated names is refused here (lot C5.12b)")
#endif

using namespace queue;
using ngpost::tests::HomeSandbox;
using ngpost::tests::MockNntpServer;

namespace
{

void killPid(qint64 pid)
{
    if (pid <= 0)
        return;
#ifdef Q_OS_WIN
    if (HANDLE process = ::OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid))) {
        ::TerminateProcess(process, 1);
        ::CloseHandle(process);
    }
#else
    ::kill(pid_t(pid), SIGKILL);
#endif
}

//! Ends the process whose pid a fake tool wrote in @p pidFile.
void killWrittenPid(const QString &pidFile)
{
    QFile f(pidFile);
    if (f.open(QIODevice::ReadOnly))
        killPid(f.readAll().trimmed().toLongLong());
}

bool writeFakeTool(const QString &path, const QString &script)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return false;
    f.write(script.toUtf8());
    f.close();
    return f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner
                            | QFileDevice::ExeOwner);
}

//! A real SQLite refusal of the tool supervision steps: every one, or only
//! those recording @p state.
bool refuseToolStates(const QString &dbPath, const QString &state = {})
{
    const QString connection = QUuid::createUuid().toString();
    bool ok = false;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(dbPath);
        QSqlQuery q(db);
        const QString when = state.isEmpty()
            ? QString()
            : QStringLiteral(" WHEN NEW.tool_state='%1'").arg(state);
        ok = db.open()
            && q.exec(QStringLiteral("CREATE TRIGGER refuse_tool_states BEFORE UPDATE OF "
                                     "tool_state ON post_artifact_sets%1 BEGIN SELECT "
                                     "RAISE(ABORT, 'injected'); END")
                          .arg(when));
    }
    QSqlDatabase::removeDatabase(connection);
    return ok;
}

//! One statement on @p dbPath, through a connection of its own.
bool execSql(const QString &dbPath, const QString &sql, const QVariantList &values = {})
{
    const QString connection = QUuid::createUuid().toString();
    bool ok = false;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(dbPath);
        QSqlQuery q(db);
        ok = db.open() && q.prepare(sql);
        for (const QVariant &value : values)
            q.addBindValue(value);
        ok = ok && q.exec();
    }
    QSqlDatabase::removeDatabase(connection);
    return ok;
}

//! What @p path holds now, or a marker when it cannot be read.
QByteArray contentsOf(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("<missing>");
}

//! What @p mock received once nothing more came for @p quietMs: an article
//! already on its way when its poster stopped (or crashed) lands first. -1 if
//! it never settles.
int settledCount(const MockNntpServer &mock, int quietMs = 300)
{
    int count = static_cast<int>(mock.receivedArticles().size());
    for (int tries = 0; tries < 20; ++tries) {
        QTest::qWait(quietMs);
        const int now = static_cast<int>(mock.receivedArticles().size());
        if (now == count)
            return count;
        count = now;
    }
    return -1;
}

//! One NgPost with a server on the mock, its history, a queue on that history
//! and the executor under test.
struct Env
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QString root;
    int argc = 2;
    QByteArray arg0 = QByteArrayLiteral("tst_PostingJobExecutor");
    QByteArray arg1 = QByteArrayLiteral("--queue-test");
    char *argv[3] = { arg0.data(), arg1.data(), nullptr };
    std::unique_ptr<NgPost> ngPost;
    std::unique_ptr<ServiceQueueStore> store;
    std::unique_ptr<PostQueue> queue;
    std::unique_ptr<PostingJobExecutor> executor;
    //! The tool posts run as rar and par2: this binary, as fake tools.
    QString rarProgram = QCoreApplication::applicationFilePath();
    QString par2Program = QCoreApplication::applicationFilePath();
    //! A server already running elsewhere (a crashing controller's, lot C5.12).
    quint16 externalPort = 0;
    //! Extra lines of the configuration.
    QString extraConfig;
    //! The history of another session to start on (a crashed one's, lot C6.4).
    QString dbOverride;
    //! Runtimes as NgPost itself creates them: a resume from its history.
    bool runtimesAsNgPost = false;
    //! The session queue it runs.
    QString queueId = QStringLiteral("session-test");

    ~Env()
    {
        executor.reset(); // before the fake tools' settings go
        qunsetenv("NGPOST_FAKE_TOOLS");
        qunsetenv("NGPOST_FAKE_RAR");
        qunsetenv("NGPOST_FAKE_PAR2");
    }

    //! @p rarScript and @p par2Script: what the fake tools do, see fakeTool().
    bool start(QString *error,
               const QString &rarScript = {},
               const QStringList &mockArgs = {},
               const QString &par2Script = {})
    {
        if (externalPort == 0 && !mock.start(mockArgs)) {
            *error = QStringLiteral("the mock NNTP server did not start");
            return false;
        }
        root = sandbox.rootPath();
        ngPost = std::make_unique<NgPost>(argc, argv);
        QFile conf(PathHelper::configFilePath());
        if (!conf.open(QIODevice::WriteOnly | QIODevice::Text)) {
            *error = QStringLiteral("could not write the test configuration");
            return false;
        }
        QTextStream(&conf) << "GROUPS = alt.binaries.test\nthread = 1\nnzbPath = " << root
                           << "\nPOST_DB = " << dbPath() << "\n"
                           << extraConfig << "[server]\nhost = 127.0.0.1\n"
                           << "port = " << (externalPort ? externalPort : mock.port())
                           << "\nssl = false\nconnection = 1\n";
        conf.close();
        *error = ngPost->parseDefaultConfig();
        if (!error->isEmpty())
            return false;
        if (!ngPost->ensureHistoryStoreForTest()) {
            *error = QStringLiteral("the history database did not open");
            return false;
        }
        // Preparation facts are written for a session only, as in the queue.
        ngPost->historyService()->setOwnerId(QStringLiteral("owner-test"));
        // Stand-ins for rar and par2: CI has neither. Read by the tools at
        // their start, inherited through their supervisor.
        qputenv("NGPOST_FAKE_TOOLS", "1");
        qputenv("NGPOST_FAKE_RAR",
                rarScript.isEmpty() ? QByteArray("write=40000") : rarScript.toLocal8Bit());
        qputenv("NGPOST_FAKE_PAR2",
                par2Script.isEmpty() ? QByteArray("write=4000") : par2Script.toLocal8Bit());
        store = std::make_unique<ServiceQueueStore>(ngPost->historyService());
        queue = std::make_unique<PostQueue>(store.get(), queueId);
        renewExecutor();
        return true;
    }

    //! What the server received once what was on its way has landed (later
    //! on Windows); -1 if it never settles.
    int settledArticles() const { return settledCount(mock); }

    //! A new executor, as after a restart of ngPost: nothing of the last one
    //! is kept but what the history holds (lot C5.8).
    void renewExecutor()
    {
        executor.reset();
        executor = std::make_unique<PostingJobExecutor>(queue.get(),
                                                        [this](const QueueEntry &entry,
                                                               const JobExecutionContext &context) {
            if (runtimesAsNgPost)
                return ngPost->createQueueRuntimeForTest(entry, context);
            return new PostingJob(ngPost.get(), entry.options.job, context);
        },
                                                        QStringLiteral("owner-test"));
    }

    QString dbPath() const
    {
        return dbOverride.isEmpty() ? root + QStringLiteral("/history.sqlite") : dbOverride;
    }

    PersistedQueueOptions post(const QString &name,
                               bool compress = false,
                               bool par2 = false,
                               int bytes = 64000,
                               bool obfuscate = false)
    {
        const QString source = root + QStringLiteral("/%1.bin").arg(name);
        QFile file(source);
        if (file.open(QIODevice::WriteOnly))
            file.write(QByteArray(bytes, 'a'));
        file.close();
        QDir().mkpath(root + QStringLiteral("/tmp"));
        PersistedQueueOptions o;
        o.job.files = { QFileInfo(source) };
        o.job.inputPaths = { source };
        o.job.nzbFilePath = root + QStringLiteral("/%1.nzb").arg(name);
        o.job.grpList = { QStringLiteral("alt.binaries.test") };
        o.job.from = "poster@example.invalid";
        o.job.articleSizeBytes = 16384;
        o.job.doCompress = compress;
        o.job.doPar2 = par2;
        o.job.par2Pct = 10;
        o.job.keepRar = false;
        o.job.obfuscateFileName = obfuscate;
        o.job.tmpPath = root + QStringLiteral("/tmp");
        o.job.rarName = name + QStringLiteral("-arch");
        o.job.rarTool = QStringLiteral("rar");
        o.job.rarPath = rarProgram;
        o.job.par2Tool = par2::Tool::Par2cmdline;
        o.job.par2Path = par2Program;
        o.archiverFamily = compress ? QStringLiteral("rar") : QString();
        o.par2Family = par2 ? par2::toolName(par2::Tool::Par2cmdline) : QString();
        PersistedSource persisted;
        persisted.path = source;
        persisted.sizeBytes = bytes;
        o.sources << persisted;
        return o;
    }

    qint64 submit(const PersistedQueueOptions &options)
    {
        const qint64 id = queue->submit(options, Origin::Cli).postIds.value(0);
        ids.insert(QFileInfo(options.job.nzbFilePath).completeBaseName(), id);
        return id;
    }
    QHash<QString, qint64> ids; //!< post of each name submitted

    //! The artifact set the scheduler opens when a preparation begins.
    QString beginSet(qint64 postId)
    {
        const QueueEntry *entry = queue->find(postId);
        ArtifactSetRef set;
        set.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        set.generation = entry->lastGeneration + 1;
        set.recipeRevision = entry->recipeRevision;
        set.root = tmpRoot();
        return queue->engineBeginPreparation(postId, set) ? set.id : QString();
    }

    //! What the history holds of @p setId's tools.
    PostHistoryStore::ArtifactSetRecord set(const QString &setId) const
    {
        return ngPost->historyService()->artifactSet(setId).value_or(
            PostHistoryStore::ArtifactSetRecord());
    }

    //! Waits for @p setId's tool to be recorded as @p state.
    bool waitToolState(const QString &setId, const QString &state, int ms = 15000) const
    {
        return QTest::qWaitFor([&] { return set(setId).toolState == state; }, ms);
    }

    //! A statement on a connection of its own (a trigger).
    bool exec(const QString &sql) const
    {
        const QString name = QUuid::createUuid().toString();
        bool done = false;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            db.setDatabaseName(dbPath());
            QSqlQuery q(db);
            done = db.open() && q.exec(sql);
        }
        QSqlDatabase::removeDatabase(name);
        return done;
    }
    //! The history refuses to record any source as restored, or accepts again.
    bool refuseReturns(bool refuse) const
    {
        return exec(refuse ? QStringLiteral("CREATE TRIGGER refuse_returns BEFORE UPDATE OF state "
                                            "ON post_source_moves WHEN NEW.state='restored' BEGIN "
                                            "SELECT RAISE(ABORT, 'injected'); END")
                           : QStringLiteral("DROP TRIGGER refuse_returns"));
    }

    //! Where the journaled moves of @p postId put their sources aside.
    QStringList stagedPaths(qint64 postId) const
    {
        QStringList paths;
        const QString name = QUuid::createUuid().toString();
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            db.setDatabaseName(dbPath());
            QSqlQuery q(db);
            if (db.open()
                && q.exec(QStringLiteral("SELECT staged_path FROM post_source_moves WHERE "
                                         "post_id=%1 ORDER BY sequence")
                              .arg(postId)))
                while (q.next())
                    paths << q.value(0).toString();
        }
        QSqlDatabase::removeDatabase(name);
        return paths;
    }

    //! The states of the journaled moves of @p postId, in order (lot C5.7).
    QStringList moveStates(qint64 postId) const
    {
        QStringList states;
        const QString name = QUuid::createUuid().toString();
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            db.setDatabaseName(dbPath());
            QSqlQuery q(db);
            if (db.open()
                && q.exec(QStringLiteral("SELECT state FROM post_source_moves WHERE post_id=%1 "
                                         "ORDER BY sequence")
                              .arg(postId)))
                while (q.next())
                    states << q.value(0).toString();
        }
        QSqlDatabase::removeDatabase(name);
        return states;
    }

    //! The roles of the live path references of @p postId (lot C5.9e).
    QStringList liveRoles(qint64 postId) const
    {
        QStringList roles;
        const QString name = QUuid::createUuid().toString();
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            db.setDatabaseName(dbPath());
            QSqlQuery q(db);
            if (db.open()
                && q.exec(QStringLiteral("SELECT role FROM post_path_refs WHERE post_id=%1 AND "
                                         "released_at IS NULL ORDER BY role")
                              .arg(postId)))
                while (q.next())
                    roles << q.value(0).toString();
        }
        QSqlDatabase::removeDatabase(name);
        return roles;
    }

    //! The pid of the supervisor recorded for @p setId.
    qint64 supervisorPid(const QString &setId) const
    {
        const QJsonObject identity = QJsonDocument::fromJson(set(setId).toolIdentityJson.toUtf8())
                                         .object();
        return identity.value(QStringLiteral("pid")).toString().toLongLong();
    }

    QString source(const QString &name) const { return root + QStringLiteral("/%1.bin").arg(name); }
    //! The canonical temporary root, as NgPost::preparationRoot() gives it.
    QString tmpRoot() const { return QFileInfo(root + QStringLiteral("/tmp")).canonicalFilePath(); }
    //! The folder of generation @p generation of @p name's sets (lot C5.8).
    QString setDir(const QString &name, int generation = 1) const
    {
        return tmpRoot() + QStringLiteral("/ngpost-%1-g%2").arg(ids.value(name)).arg(generation);
    }
    QString archiveDir(const QString &name, int generation = 1) const
    {
        return setDir(name, generation) + QStringLiteral("/archives");
    }

    //! Runs every step of a preparation through the executor alone.
    bool prepare(qint64 postId,
                 const QString &runId,
                 const QString &setId,
                 QString *error,
                 const QList<PrepStep> &all = { PrepStep::Compress,
                                                PrepStep::Par2,
                                                PrepStep::Collect })
    {
        QSignalSpy steps(executor.get(), &QueueExecutor::stepFinished);
        for (int i = 0; i < all.size(); ++i) {
            executor->prepareStep(postId, runId, setId, all[i]);
            if (!QTest::qWaitFor([&] { return steps.size() > i; }, 15000)) {
                *error = QStringLiteral("step %1 never ended").arg(i);
                return false;
            }
            if (!steps.at(i).at(4).toBool()) {
                *error =
                    QStringLiteral("step %1 failed: %2").arg(i).arg(steps.at(i).at(5).toString());
                return false;
            }
        }
        return true;
    }

    QString historyStatus(qint64 postId) const
    {
        PostHistoryStore::PostDetails details;
        if (!ngPost->historyService()->loadPostDetails(postId, &details))
            return QStringLiteral("<unreadable>");
        return details.post.status;
    }
};

qint64 readPid(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll().trimmed().toLongLong() : 0;
}

// Only the tests of a proven stop use them: unused, they fail -Werror on macOS.
#ifdef PROVEN_SUPERVISION
bool alive(qint64 pid)
{
    if (pid <= 0)
        return false;
#ifdef Q_OS_WIN
    HANDLE process = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(pid));
    if (!process)
        return false;
    DWORD code = 0;
    const bool running = ::GetExitCodeProcess(process, &code) && code == STILL_ACTIVE;
    ::CloseHandle(process);
    return running;
#else
    return ::kill(pid_t(pid), 0) == 0 || errno != ESRCH;
#endif
}
#endif // PROVEN_SUPERVISION

//! One value of the database at @p dbPath, through a connection of its own.
QVariant sqlValue(const QString &dbPath, const QString &sql)
{
    const QString name = QUuid::createUuid().toString();
    QVariant value;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        db.setDatabaseName(dbPath);
        QSqlQuery q(db);
        if (db.open() && q.exec(sql) && q.next())
            value = q.value(0);
    }
    QSqlDatabase::removeDatabase(name);
    return value;
}

// --- a controller that crashes (lot C5.12) ----------------------------------------------
//
// --crash-fixture <facts> <port> <mode>: an NgPost of its own, on the mock
// server the test runs at <port>, queues a compressed, obfuscated post and
// prepares it ("prep", "prep-keep": keepRar) until its sources are aside,
// its tool runs and that tool's descendant lives; or prepares it whole and
// posts it ("transfer") until an article is confirmed in the history. Then
// it writes what it knows to <facts>/facts.json and ends at once, no
// destructor run: its tool's supervisor and the history are left as a crash
// leaves them. "switch-before" and "switch-after" (lot C6.12): a scheduler
// sends a long post, then a "post now" of another one is cut before its
// switch is written (the history refusing it), or once the target sends.

constexpr const char *kCrashSwitch = "--crash-fixture";
constexpr const char *kCrashSecret = "crash-secret";

bool crashFactsReady(const Env &env,
                     qint64 id,
                     const QString &set,
                     const QString &facts,
                     bool transfer)
{
    const QString db = env.dbPath();
    if (transfer)
        return sqlValue(db,
                        QStringLiteral("SELECT COUNT(*) FROM post_articles a JOIN post_files f ON "
                                       "f.id=a.file_id WHERE f.post_id=%1 AND a.status='posted'")
                            .arg(id))
                   .toInt()
            > 0;
    return sqlValue(db,
                    QStringLiteral("SELECT COUNT(*) FROM post_source_moves WHERE post_id=%1 AND "
                                   "state='moved'")
                        .arg(id))
               .toInt()
        > 0
        && sqlValue(db,
                    QStringLiteral("SELECT tool_state FROM post_artifact_sets WHERE "
                                   "artifact_set_id='%1'")
                        .arg(set))
               .toString()
        == QLatin1String("running")
        && readPid(facts + QStringLiteral("/descendant.pid")) > 0;
}

//! The Message-IDs of the articles of @p post the history holds as posted.
QStringList confirmedMessageIds(const QString &db, qint64 post)
{
    return sqlValue(db,
                    QStringLiteral("SELECT group_concat(a.msg_id, ' ') FROM post_articles a JOIN "
                                   "post_files f ON f.id=a.file_id WHERE f.post_id=%1 AND "
                                   "a.status='posted'")
                        .arg(post))
        .toString()
        .split(QLatin1Char(' '), Qt::SkipEmptyParts);
}

//! Counts the articles of @p post the history holds as posted.
int postedArticles(const QString &db, qint64 post)
{
    return sqlValue(db,
                    QStringLiteral("SELECT COUNT(*) FROM post_articles a JOIN post_files f ON "
                                   "f.id=a.file_id WHERE f.post_id=%1 AND a.status='posted'")
                        .arg(post))
        .toInt();
}

//! The "post now" switch cut before or after its transaction, see above.
int crashSwitchFixture(Env &env, const QString &facts, bool after)
{
    QueueScheduler::Budget budget;
    budget.rootFor = [&env](const QueueEntry &, qint64) { return env.tmpRoot(); };
    QueueScheduler scheduler(env.queue.get(), env.executor.get(), budget);
    const qint64 active = env.submit(env.post(QStringLiteral("active"), false, false, 2000000));
    const qint64 target = env.submit(env.post(QStringLiteral("target"), false, false, 600000));
    if (!QTest::qWaitFor([&] { return postedArticles(env.dbPath(), active) > 2; }, 30000))
        return 6;
    const QString cut = env.queue->find(active)->runId;
    if (!after
        && !env.exec(QStringLiteral("CREATE TRIGGER refuse_switch BEFORE DELETE ON "
                                    "post_queue_intents BEGIN SELECT RAISE(ABORT, 'injected'); "
                                    "END")))
        return 6;
    if (!env.queue->postNow(target, env.queue->view()).ok())
        return 6;
    const bool reached = QTest::qWaitFor([&] {
        if (!after)
            return scheduler.isTechnicallyPaused();
        return postedArticles(env.dbPath(), target) > 2;
    }, 30000);
    if (!reached)
        return 6;
    if (!after && !env.exec(QStringLiteral("DROP TRIGGER refuse_switch")))
        return 6;
    QFile out(facts + QStringLiteral("/facts.json"));
    if (!out.open(QIODevice::WriteOnly))
        return 7;
    out.write(QJsonDocument(QJsonObject{ { QStringLiteral("root"), env.root },
                                         { QStringLiteral("db"), env.dbPath() },
                                         { QStringLiteral("active"), active },
                                         { QStringLiteral("target"), target },
                                         { QStringLiteral("cut"), cut } })
                  .toJson());
    out.close();
    std::_Exit(9);
}

int crashFixture(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    const QString facts = QString::fromLocal8Bit(argv[2]);
    const QString mode = QString::fromLocal8Bit(argv[4]);
    const bool transfer = mode == QLatin1String("transfer");
    Env env;
    env.externalPort = static_cast<quint16>(QByteArray(argv[3]).toUInt());
    env.extraConfig = QStringLiteral("HISTORY_STORE_PASSWORDS = false\n");
    QString error;
    const QString rarScript = transfer
        ? QString()
        : QStringLiteral("linger=%1/descendant.pid;sleep=60000").arg(facts);
    if (!env.start(&error, rarScript))
        return 3;
    // A real session: its lock, left behind by the crash, tells it is gone.
    auto self = std::make_unique<OwnerLock>(env.ngPost->historyService()->databaseFile());
    if (!self->acquire(&error))
        return 3;
    env.ngPost->historyService()->setOwnerId(self->ownerId());
    if (mode.startsWith(QLatin1String("switch-"))) {
        env.runtimesAsNgPost = true;
        env.renewExecutor();
        return crashSwitchFixture(env, facts, mode == QLatin1String("switch-after"));
    }
    PersistedQueueOptions options = env.post(QStringLiteral("crashed"), true, false, 400000, true);
    options.job.keepRar = mode == QLatin1String("prep-keep");
    options.job.rarPass = QString::fromLatin1(kCrashSecret);
    options.passwordOrigin = PasswordOrigin::Generated;
    const qint64 id = env.submit(options);
    if (!env.queue->find(id))
        return 4;
    const QString run = env.queue->find(id)->runId;
    const QString set = env.beginSet(id);
    if (transfer) {
        if (!env.prepare(id, run, set, &error))
            return 5;
        env.executor->activate(id, run, set);
    } else {
        env.executor->prepareStep(id, run, set, PrepStep::Compress);
    }
    if (!QTest::qWaitFor([&] { return crashFactsReady(env, id, set, facts, transfer); }, 30000))
        return 6;
    QFile out(facts + QStringLiteral("/facts.json"));
    if (!out.open(QIODevice::WriteOnly))
        return 7;
    out.write(QJsonDocument(QJsonObject{ { QStringLiteral("root"), env.root },
                                         { QStringLiteral("owner"), self->ownerId() },
                                         { QStringLiteral("db"), env.dbPath() },
                                         { QStringLiteral("post"), id },
                                         { QStringLiteral("run"), run },
                                         { QStringLiteral("set"), set },
                                         { QStringLiteral("source"),
                                           env.source(QStringLiteral("crashed")) } })
                  .toJson());
    out.close();
    std::_Exit(9);
}

//! A store of another ngPost starting on @p db, its own lock taken, having
//! claimed what owners proven gone left into queue "queue-R".
struct Claimant
{
    PostHistoryStore store;
    std::unique_ptr<OwnerLock> self;
    orphanclaims::Result claimed;
    QString error;

    explicit Claimant(const QString &db)
        : store(db, false)
    {
        if (!store.initialize(&error))
            return;
        self = std::make_unique<OwnerLock>(store.databaseFile());
        if (!self->acquire(&error))
            return;
        store.setOwnerId(self->ownerId());
        claimed = orphanclaims::claim(store,
                                      store.databaseFile(),
                                      QStringLiteral("queue-R"),
                                      Domain::Session);
        error = claimed.error;
    }
    //! Recovery asked again until @p done says it is over, as at each start.
    preparationrecovery::Outcome recoverUntil(
        qint64 post,
        const std::function<bool(const preparationrecovery::Outcome &)> &done)
    {
        preparationrecovery::Outcome out;
        QElapsedTimer waited;
        waited.start();
        do {
            out = preparationrecovery::recover(store, post);
            if (done(out))
                break;
            QTest::qWait(100);
        } while (waited.elapsed() < 20000);
        return out;
    }
};

//! Restored again until its tools' stops are recorded, as at each start, or
//! until @p settled says it is as far as it goes.
queuerestore::EntryReport restoreUntilSettled(
    PostQueue &queue,
    PostHistoryStore &store,
    qint64 post,
    const queuerestore::Hooks &hooks = {},
    const std::function<bool(const queuerestore::EntryReport &)> &settled = {})
{
    queuerestore::EntryReport report;
    QElapsedTimer waited;
    waited.start();
    do {
        report = queuerestore::restore(queue, store, post, hooks);
        if (report.step != RestoreStep::Recover || !report.error.isEmpty()
            || (settled && settled(report)))
            break;
        QTest::qWait(100);
    } while (waited.elapsed() < 20000);
    return report;
}

#ifdef PROVEN_SUPERVISION // only its tests use it (-Werror on macOS)
//! The secret a post wrote in its own NZB files, as NgPost reads it back.
RestoreChecks::Secret secretFromItsFiles(PostHistoryStore &store, qint64 post)
{
    QList<nzbsecret::Candidate> candidates;
    for (const PostHistoryStore::RunHeader &header : store.runHeaders(post))
        candidates << nzbsecret::Candidate{ header.headPath, { header.headIdentityJson } };
    return nzbsecret::read(candidates) ? RestoreChecks::Secret::Available
                                       : RestoreChecks::Secret::Missing;
}
#endif

//! Before the test application: the fake tools, or a controller that crashes.
int beforeTests(int argc, char *argv[])
{
    if (argc == 5 && std::strcmp(argv[1], kCrashSwitch) == 0)
        return crashFixture(argc, argv);
    return faketools::main(argc, argv);
}

} // namespace

class tst_PostingJobExecutor : public QObject
{
    Q_OBJECT

private:
    //! A controller run as crashFixture() in @p mode, crashed: what it knew.
    static QJsonObject crashController(const QString &mode, const QString &facts, quint16 port)
    {
        QProcess controller;
        QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
        environment.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
        controller.setProcessEnvironment(environment);
        controller.setProcessChannelMode(QProcess::ForwardedChannels);
        controller.start(QCoreApplication::applicationFilePath(),
                         { QLatin1String(kCrashSwitch), facts, QString::number(port), mode });
        if (!controller.waitForFinished(90000) || controller.exitCode() != 9) {
            qWarning("the controller ended with %d instead of crashing", controller.exitCode());
            return {};
        }
        QFile known(facts + QStringLiteral("/facts.json"));
        return known.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(known.readAll()).object()
                                               : QJsonObject();
    }

    //! @p path written with @p bytes, its modification time @p mtime when valid.
    static bool writeFile(const QString &path, const QByteArray &bytes, const QDateTime &mtime = {})
    {
        QFile f(path);
        return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size()
            && (!mtime.isValid() || f.setFileTime(mtime, QFileDevice::FileModificationTime));
    }

    //! A compressed post of folder show (a.bin, sub/b.bin, sub/c.bin) deleting
    //! it once posted, run through after @p meanwhile changed the disk.
    template <typename Change>
    static void postAndDeleteShow(Env &env, const QString &show, Change meanwhile)
    {
        QString error;
        QVERIFY(QDir(show).mkpath(QStringLiteral("sub")));
        for (const QString &name :
             { QStringLiteral("a.bin"), QStringLiteral("sub/b.bin"), QStringLiteral("sub/c.bin") })
            QVERIFY(writeFile(show + QLatin1Char('/') + name, QByteArray(4000, 'x')));
        PersistedQueueOptions options = env.post(QStringLiteral("show"), true);
        QFile::remove(env.source(QStringLiteral("show")));
        options.job.files = { QFileInfo(show) };
        options.job.inputPaths = { show };
        options.sources.first().path = show;
        options.sources.first().isDir = true;
        options.sources.first().sizeBytes = 0;
        options.job.delFilesAfterPost = true;
        const qint64 id = env.submit(options);
        QVERIFY(env.queue->find(id));
        const QString run = env.queue->find(id)->runId;
        meanwhile();
        const QString set = env.beginSet(id);
        QVERIFY2(env.prepare(id, run, set, &error), qPrintable(error));
        QSignalSpy finished(env.executor.get(), &QueueExecutor::transferFinished);
        QSignalSpy finalized(env.executor.get(), &QueueExecutor::finalized);
        env.executor->activate(id, run, set);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 20000);
        env.executor->finalize(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 1, 10000);
        env.executor->completeLocalWork(id, run);
        QTRY_VERIFY(!env.executor->runtime(id));
    }


private slots:
    //! A post stopped as it started has no speed, never inf or nan (UBSan,
    //! 2026-12-17: a cancel within its first millisecond).
    void aPostStoppedAsItStartedHasNoSpeed()
    {
        QCOMPARE(PostingJob::speedText(4096., 0), QStringLiteral("  0.00  B/s"));
        QCOMPARE(PostingJob::speedText(0., 0), QStringLiteral("  0.00  B/s"));
        QCOMPARE(PostingJob::speedText(2048., 1000), QStringLiteral("  2.00 kB/s"));
        QCOMPARE(PostingJob::speedText(3. * 1024 * 1024, 2000), QStringLiteral("  1.50 MB/s"));
    }

    void preparationEndsWithoutAnyTransfer()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("prepared"), true, true));
        QVERIFY(id > 0);
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QVERIFY2(env.prepare(id, run, set, &error), qPrintable(error));

        const PreparedManifest manifest = PostingJob::manifestOf(env.set(set));
        QVERIFY(manifest.isValid());
        QVERIFY(manifest.compressed);
        QCOMPARE(manifest.files.size(), 2); // the archive and its parity, in order
        QVERIFY(manifest.files.first().endsWith(QStringLiteral(".par2")));
        QVERIFY(manifest.files.last().endsWith(QStringLiteral(".rar")));
        QCOMPARE(manifest.bytes, qint64(44000));
#ifdef PROVEN_SUPERVISION
        QVERIFY(!env.executor->runtime(id)); // no job while the entry waits
#else
        QVERIFY(env.executor->runtime(id)); // only "exited": it keeps its guard
#endif
        QTest::qWait(50);                     // a released job is gone...
        QVERIFY(QDir(manifest.dir).exists()); // ...and its files stay
        QCOMPARE(env.mock.receivedArticles().size(), 0);
    }

    void activationPostsExactlyThePreparedFiles()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("activated"), true, true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QVERIFY2(env.prepare(id, run, set, &error), qPrintable(error));

        QSignalSpy started(env.executor.get(), &QueueExecutor::transferStarted);
        QSignalSpy finished(env.executor.get(), &QueueExecutor::transferFinished);
        QSignalSpy finalized(env.executor.get(), &QueueExecutor::finalized);
        // Its manifest engaged is read from the job itself, before its
        // transferStarted() is delivered, for that run only (review 164.1).
        QVERIFY(!env.executor->transferManifestEngaged(id, run));
        bool engagedWhenBound = true;
        bool engagedWhenStarting = false;
        bool engagedWhenTold = false;
        bool otherRunEngaged = true;
        PostingJobExecutor *executor = env.executor.get();
        connect(executor,
                &PostingJobExecutor::runtimeActivated,
                executor,
                [&, executor](qint64, PostingJob *job) {
            // Bound, not started yet: nothing engaged.
            engagedWhenBound = executor->transferManifestEngaged(id, run);
            connect(job, &PostingJob::postingStarted, executor, [&, executor] {
                engagedWhenStarting = executor->transferManifestEngaged(id, run);
            });
        });
        connect(executor, &QueueExecutor::transferStarted, executor, [&, executor] {
            engagedWhenTold = executor->transferManifestEngaged(id, run);
            otherRunEngaged = executor->transferManifestEngaged(id, QStringLiteral("other"));
        });
        env.executor->activate(id, run, set);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 20000);
        QCOMPARE(started.size(), 1);
        QVERIFY(!engagedWhenBound);
        QVERIFY(engagedWhenStarting);
        QVERIFY(engagedWhenTold);
        QVERIFY(!otherRunEngaged);
        QCOMPARE(finished.first().at(2).value<AttemptResult>().result, QStringLiteral("success"));
        QCOMPARE(finished.first().at(1).toString(), run);
        QVERIFY(!QFileInfo::exists(env.root + QStringLiteral("/activated.nzb"))); // not before F2
        env.executor->finalize(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 1, 10000);
        QVERIFY(finalized.first().at(2).toBool());

        QFile nzb(env.root + QStringLiteral("/activated.nzb"));
        QVERIFY(nzb.open(QIODevice::ReadOnly));
        const QByteArray content = nzb.readAll();
        QVERIFY(content.contains("activated-arch.rar"));
        QVERIFY(content.contains("activated-arch.par2"));
        QVERIFY(!content.contains("activated.bin")); // never the original
        // The streamed copy is gone once the deliverable exists.
        QVERIFY(!QDir(env.root + QStringLiteral("/.ngpost-work")).exists());
    }

    void postWithoutPackingIsActivatedDirectly()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("plain")));
        const QString run = env.queue->find(id)->runId;
        QSignalSpy finished(env.executor.get(), &QueueExecutor::transferFinished);
        env.executor->activate(id, run, {});
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 20000);
        QCOMPARE(finished.first().at(2).value<AttemptResult>().result, QStringLiteral("success"));
        QVERIFY(env.mock.receivedArticles().size() > 0);
        // The runtime waits for its finalization, then goes with its local work.
        QVERIFY(env.executor->runtime(id));
        QSignalSpy local(env.executor.get(), &PostingJobExecutor::localWorkQueued);
        env.executor->completeLocalWork(id, run);
        QCOMPARE(local.size(), 1);
        QTRY_VERIFY(!env.executor->runtime(id));
    }

    void missingManifestPublishesNothing()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("unprepared"), true));
        const QString run = env.queue->find(id)->runId;
        QSignalSpy finished(env.executor.get(), &QueueExecutor::transferFinished);
        env.executor->activate(id, run, QStringLiteral("never-prepared"));
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 10000);
        QCOMPARE(finished.first().at(2).value<AttemptResult>().result, QStringLiteral("failed"));
        QTest::qWait(200);
        QCOMPARE(env.mock.receivedArticles().size(), 0); // the original is not posted
        // No NZB was produced: no post action follows.
        QSignalSpy finalized(env.executor.get(), &QueueExecutor::finalized);
        env.executor->finalize(id, run);
        QTRY_COMPARE(finalized.size(), 1);
        QVERIFY(finalized.first().at(2).toBool()); // nothing to publish is not a failure
        QSignalSpy local(env.executor.get(), &PostingJobExecutor::localWorkQueued);
        env.executor->completeLocalWork(id, run);
        QCOMPARE(local.size(), 1);
        QVERIFY(!local.first().at(2).toBool());
    }

    void aRunEndsOnceAndStaleCallsAreRefused()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("once")));
        const QString run = env.queue->find(id)->runId;
        QSignalSpy finished(env.executor.get(), &QueueExecutor::transferFinished);
        env.executor->activate(id, run, {});
        PostingJob *job = env.executor->runtime(id);
        QVERIFY(job);
        // PostingJob may say both: the second must not end the run again.
        connect(job, &PostingJob::postingFinished, job, [job] {
            emit job->noMoreConnection();
        }, Qt::DirectConnection);
        // A second activation of the same post, under another run, is refused.
        env.executor->activate(id, QStringLiteral("another-run"), {});
        QTRY_VERIFY_WITH_TIMEOUT(finished.size() >= 2, 20000);
        QTest::qWait(200);
        int ofRun = 0;
        for (const QList<QVariant> &end : finished)
            if (end.at(1).toString() == run)
                ++ofRun;
        QCOMPARE(ofRun, 1);
        QCOMPARE(finished.size(), 2); // the refused one says so, under its own run
    }

    // --- supervised tools (lot C5.6) ----------------------------------------------------

    void aRefusedSupervisionRunsNoTool()
    {
        SKIP_WITHOUT_SOURCE_MOVES();
        Env env;
        QString error;
        const QString ran = env.sandbox.rootPath() + QStringLiteral("/rar-ran");
        QVERIFY2(env.start(&error, QStringLiteral("touch=%1;write=40000").arg(ran)),
                 qPrintable(error));
        QVERIFY(refuseToolStates(env.dbPath()));
        const qint64 id = env.submit(env.post(QStringLiteral("refused"), true, false, 64000, true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        env.executor->prepareStep(id, run, set, PrepStep::Compress);
        QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 1, 15000);
        QVERIFY(!steps.first().at(4).toBool());
        const QString stepErr = steps.first().at(5).toString();
        QVERIFY2(stepErrorIs(stepErr, kStepStoreFailed), qPrintable(stepErr));
        QTest::qWait(300);
        QVERIFY(!QFileInfo::exists(ran));                                  // never told to run
        QVERIFY(QFileInfo::exists(env.source(QStringLiteral("refused")))); // its name is back
        QVERIFY(!env.executor->runtime(id));
        QCOMPARE(env.set(set).toolState, QStringLiteral("idle"));
    }

    void toolStatesAreRecordedAndTheirProofsStayOutOfThePost()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("recorded"), true, true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QVERIFY2(env.prepare(id, run, set, &error), qPrintable(error));
        const PostHistoryStore::ArtifactSetRecord record = env.set(set);
        QCOMPARE(record.supervision, ExternalToolProcess::capability());
        QVERIFY(!record.toolIdentityJson.isEmpty());
#ifdef PROVEN_SUPERVISION
        QCOMPARE(record.toolState, QStringLiteral("stopped_verified"));
        // Once the history holds a proven stop, its proof file is not kept.
        QVERIFY(QDir(PathHelper::configDir() + QStringLiteral("/tool-proofs"))
                    .entryList(QDir::Files)
                    .isEmpty());
#else
        QCOMPARE(record.toolState, QStringLiteral("exited")); // nothing proven, never
#endif
        const PreparedManifest manifest = PostingJob::manifestOf(env.set(set));
        QCOMPARE(manifest.files.size(), 2);
        for (const QString &file : manifest.files)
            QVERIFY2(!file.endsWith(QStringLiteral(".proof")), qPrintable(file));
    }

    void aToolThatCannotStartFailsItsStep()
    {
        SKIP_WITHOUT_SOURCE_MOVES();
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
#ifdef Q_OS_WIN
        env.rarProgram = env.root + QStringLiteral("/notanexe.exe");
        QVERIFY(writeFakeTool(env.rarProgram, QStringLiteral("not an executable\n")));
#else
        env.rarProgram = env.root + QStringLiteral("/badinterpreter");
        QVERIFY(writeFakeTool(env.rarProgram, QStringLiteral("#!/nonexistent/interpreter\n")));
#endif
        const qint64 id = env.submit(
            env.post(QStringLiteral("unstarted"), true, false, 64000, true));
        const QString run = env.queue->find(id)->runId;
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        env.executor->prepareStep(id, run, env.beginSet(id), PrepStep::Compress);
        QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 1, 15000);
        QVERIFY(!steps.first().at(4).toBool());
        const QString stepErr = steps.first().at(5).toString();
        QVERIFY2(stepErr.contains(QStringLiteral("Could not start external tool")),
                 qPrintable(stepErr));
        // An exec that failed proves that nothing ran, wherever nothing else can.
        QVERIFY(QFileInfo::exists(env.source(QStringLiteral("unstarted"))));
        QVERIFY(!QDir(env.archiveDir(QStringLiteral("unstarted"))).exists());
        QTRY_VERIFY(!env.executor->runtime(id));
    }

    void aFailingToolFailsItsStep()
    {
        SKIP_WITHOUT_SOURCE_MOVES();
        Env env;
        QString error;
        QVERIFY2(env.start(&error, QStringLiteral("exit=3")), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("failing"), true, false, 64000, true));
        const QString run = env.queue->find(id)->runId;
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        env.executor->prepareStep(id, run, env.beginSet(id), PrepStep::Compress);
        QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 1, 15000);
        QVERIFY(!steps.first().at(4).toBool());
        const QString stepErr = steps.first().at(5).toString();
        QVERIFY2(stepErr.contains(QStringLiteral("compression: 3")), qPrintable(stepErr));
        QVERIFY(!stepErrorIs(stepErr, kStepToolUnproven)); // a failure, not a stuck tool
        QVERIFY(QFileInfo::exists(env.source(QStringLiteral("failing")))); // name back
        QVERIFY(!QDir(env.archiveDir(QStringLiteral("failing"))).exists());
        QTRY_VERIFY(!env.executor->runtime(id));
    }

    void anEmptyPar2FailsItsStep()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, {}, {}, QStringLiteral("exit=0")), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("noparity"), false, true));
        const QString run = env.queue->find(id)->runId;
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        env.executor->prepareStep(id, run, env.beginSet(id), PrepStep::Par2);
        QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 1, 15000);
        QVERIFY(!steps.first().at(4).toBool());
        const QString stepErr = steps.first().at(5).toString();
        QVERIFY2(stepErr.contains(QStringLiteral("wrote no par2 file")), qPrintable(stepErr));
        QVERIFY(QFileInfo::exists(env.source(QStringLiteral("noparity"))));
#ifdef PROVEN_SUPERVISION
        QVERIFY(!QDir(env.archiveDir(QStringLiteral("noparity"))).exists());
#else
        QVERIFY(QDir(env.archiveDir(QStringLiteral("noparity"))).exists());
#endif
    }

    //! What a tool prints is read for its progress, in its own words whatever
    //! the reads that bring it, and for the reason it gives when it fails.
    void toolOutputIsReadForProgressAndReasons()
    {
        struct Sample
        {
            const char *tool;
            QByteArray printed;
            int percent;
        };
        const QList<Sample> samples{
            // rar: after its backspaces; a name holds none
            { "rar", "\nAdding    /data/15%        \b\b\b\b  6%\b\b\b\b 57%", 57 },
            { "rar", "\nAdding    /data/15%        ", -1 },
            // 7-Zip: after its backspaces too, before the name it adds
            { "7zip", "\n  0%\b\b\b\b    \b\b\b\b 57% + 15%.bin", 57 },
            // par2cmdline: the next phase's words take nothing from it
            { "par2cmdline",
              "\nProcessing: 33.0%\rProcessing: 57.0%\rWriting recovery packets\r",
              57 },
            { "par2cmdline", "\nOpening: 15%\n", -1 },
            { "parpar", "Calculating       :  57.00%\r", 57 },
            { "parpar", "Calculating       :  57.00%\rFinished          : 100.00%\r", 100 },
            // MultiPar (par2j 1.3.3.5, a Windows 11 user saw 0 % throughout):
            // each phase named as it starts, its bare percentage redrawn
            // after; the whole run's, which never goes back. Its settings'
            // own percentage is no progress.
            { "multipar", "\r\nRedundancy rate\t\t: 9.98%\r\n\r\n", -1 },
            { "multipar", "\r\n  0.0% : Computing file hash\r 23.8%\r 47.8%\r", 23 },
            { "multipar",
              "\r\n  0.0% : Computing file hash\r 47.8%\r100.0%\r\n"
              "  0.0% : Making index file\r100.0%\r\n"
              "  0.0% : Constructing recovery file\r100.0%\r\n"
              "  0.0% : Creating recovery slice\r  9.6%\r 26.9%\r",
              63 },
            // its phase kept past the end of a read the next one reads again
            { "multipar",
              "\r\n  0.0% : Creating recovery slice\r" + QByteArray("  9.6%\r").repeated(20)
                  + " 26.9%\r",
              63 },
            { "multipar",
              "  0.0% : Creating recovery slice\r 99.7%\r100.0%\r\n\r\nCreated successfully\r\n",
              100 },
            // a read cut in a percentage waits for the carriage return after it
            { "multipar", "\r\n  0.0% : Computing file hash\r 47.8", 0 },
            { "rar", "\n150%", -1 },
            { "rar", "\b\b\b\b 99%\b\b\b\b100%", 100 },
            // the names 7-Zip starts a line with, after its progress or on its
            // error output: missing files, listed ones (-bb3), never read; nor
            // the first measure of a line, its next redraw is (7-Zip 26.02,
            // reviews 152-153)
            { "7zip",
              "\b\b\b\b 97%\b\b\b\b    \b\b\b\b\nScan WARNINGS for files and folders:\n\n"
              "100% off.txt : errno=2\n 50% gone.txt : errno=2\n50% off.txt : errno=2\n",
              97 },
            { "7zip", "\nWARNING: errno=2\n100% off.txt\n 50% gone.txt\n\n", -1 },
            { "7zip",
              "\b\b\b\b+ in/ 50% x.bin\n  0%\b\b\b\b    \b\b\b\b+ in/100% off.txt\n  4% 1"
              "\b\b\b\b\b\b      \b\b\b\b\b\b 12% 1",
              12 },
            { "7zip", "\n 57% + a.bin", -1 },
        };
        for (const Sample &sample : samples) {
            const QString tool = QString::fromLatin1(sample.tool);
            const QByteArray &printed = sample.printed;
            QCOMPARE(PostingJob::progressForTest(tool, { printed }), sample.percent);
            // whatever the reads: cut anywhere, or byte by byte
            for (qsizetype cut = 1; cut < printed.size(); ++cut)
                QCOMPARE(PostingJob::progressForTest(tool, { printed.left(cut), printed.mid(cut) }),
                         sample.percent);
            QList<QByteArray> bytes;
            for (const char c : printed)
                bytes << QByteArray(1, c);
            QCOMPARE(PostingJob::progressForTest(tool, bytes), sample.percent);
        }

        // its last words, on its error output, as a terminal shows them
        QCOMPARE(PostingJob::toolSaidForTest("Scanning input file(s)...Unable to obtain OpenCL "
                                             "device info\nEnter `parpar --help` for usage\n"),
                 QStringLiteral("Scanning input file(s)...Unable to obtain OpenCL device info / "
                                "Enter `parpar --help` for usage"));
        QCOMPARE(PostingJob::toolSaidForTest("\nCannot create /x/a.rar\nNo such file or directory"),
                 QStringLiteral("Cannot create /x/a.rar / No such file or directory"));
        // ParPar's progress, on the same stream, is no word; a path's % is one
        QCOMPARE(PostingJob::toolSaidForTest("Calculating       :  40.00%\rERROR: disk full\n",
                                             {},
                                             true),
                 QStringLiteral("ERROR: disk full"));
        // another tool's line in those words is one of its words (review 152.3)
        QCOMPARE(PostingJob::toolSaidForTest("Command Line Error:\nFinished : 57%\n"),
                 QStringLiteral("Command Line Error: / Finished : 57%"));
        QCOMPARE(PostingJob::toolSaidForTest("\nCannot open /data/15%\n"),
                 QStringLiteral("Cannot open /data/15%"));
        // the last line first: a long one before it never pushes it out
        const QByteArray path = "Cannot open /" + QByteArray(320, 'd') + "/a.bin";
        QCOMPARE(PostingJob::toolSaidForTest(path + "\nPermission denied\n"),
                 QStringLiteral("Permission denied"));
        const QString cut = PostingJob::toolSaidForTest(path + ": Permission denied\n");
        QCOMPARE(cut.size(), 300);
        QVERIFY2(cut.startsWith(QStringLiteral("...")) && cut.endsWith(": Permission denied"),
                 qPrintable(cut));
        // never a secret of its arguments, -P as -p, a line break inside it too
        QCOMPARE(PostingJob::toolSaidForTest("\n\nCommand Line Error:\nMultiple instances for "
                                             "switch:\n-PSecondS3cret\n",
                                             { "a", "-pFirstS3cret", "-PSecondS3cret" }),
                 QStringLiteral("Multiple instances for switch: / -P********"));
        QCOMPARE(PostingJob::toolSaidForTest("Multiple instances for switch:\n-pPost\nS3cret\n",
                                             { "a", "-pUser", "-pPost\nS3cret" }),
                 QStringLiteral("Multiple instances for switch: / -p********"));
        // what is kept is its end in whole lines: a line cut short goes, with
        // the piece of a secret it may hold
        const QByteArray stream = "-pPostS3cret" + QByteArray(16373, 'z') + "\nend\n";
        QCOMPARE(PostingJob::keptForTest({ stream }), QByteArray("end\n"));
        QCOMPARE(PostingJob::keptForTest({ stream.left(9000), stream.mid(9000) }),
                 QByteArray("end\n"));
        // the line a cut left goes on in the reads after: skipped up to its
        // end, whatever the reads (review 152.1)
        const QByteArray longLine = "head\n-pPost" + QByteArray(17000, 'z') + "S3cret\nend\n";
        QCOMPARE(PostingJob::keptForTest({ longLine.left(16390), longLine.mid(16390) }),
                 QByteArray("end\n"));
        for (qsizetype at = 1; at < longLine.size(); at += 97) {
            for (const QList<QByteArray> &reads :
                 { QList<QByteArray>{ longLine.left(at), longLine.mid(at) },
                   QList<QByteArray>{ longLine.left(at),
                                      longLine.mid(at, 5),
                                      longLine.mid(at + 5) } }) {
                const QByteArray kept = PostingJob::keptForTest(reads);
                QVERIFY2(!kept.contains("S3cret") && !kept.contains('z') && kept.endsWith("end\n"),
                         qPrintable(QString::number(at)));
            }
        }
        // the stream a tool prints its progress on, as its arguments chose:
        // only that one is read (review 152.2)
        const QList<std::tuple<const char *, QStringList, const char *>> streams{
            { "rar", {}, "out" },
            { "rar", { "a", "-IERR" }, "err" },
            { "7zip", { "a", "-bsp1" }, "out" },
            { "7zip", { "a", "-BSP2" }, "err" },
            { "7zip", { "a", "-bsp2", "-bsp1" }, "out" },
            { "7zip", { "a", "-bsp0" }, "none" },
            { "par2cmdline", { "c", "-r10" }, "out" },
            { "multipar", { "c", "/rr10" }, "out" },
            { "parpar", { "-s1M" }, "err" },
            { "parpar", { "--progress", "stdout" }, "out" },
            { "parpar", { "--progress=stdout" }, "out" },
            { "parpar", { "--progress", "none" }, "none" },
            { "parpar", { "--progress=stdout", "--progress", "stderr" }, "err" },
            { "", {}, "none" },
        };
        for (const auto &[tool, args, printsOn] : streams)
            QCOMPARE(PostingJob::progressStreamForTest(QString::fromLatin1(tool), args),
                     QString::fromLatin1(printsOn));
    }

    //! A preparation tool's progress reaches the queue while it runs, and stops
    //! with it (user test 2026-12-04: the queue tab showed 0 % throughout).
    void aToolsProgressReachesTheQueue_data()
    {
        QTest::addColumn<QString>("tool");
        QTest::addColumn<QString>("extraArgs");
        QTest::addColumn<QString>("script");
        QTest::addColumn<bool>("toldBsp1");
        // %1: where the tool writes its arguments
        QTest::newRow("rar, a percentage cut by a read")
            << "rar" << QString()
            << "args=%1;out=Creating archive;part=Adding    15%.bin    ;part=\\b\\b\\b\\b 12%;"
               "sleep=700;part=\\b\\b\\b\\b 5;sleep=300;part=7%;sleep=700;write=40000"
            << false;
        // what would be read on the other stream: never
        QTest::newRow("7-Zip, told to print it, a percentage in a name")
            << "7zip" << QString()
            << "args=%1;out=Creating archive: a.7z;part=  12% + progress.bin;sleep=700;"
               "errpart=\\b\\b\\b\\b 15%;"
               "part=\\b\\b\\b\\b\\b\\b\\b\\b\\b\\b\\b\\b\\b\\b\\b\\b 57% + 15%.bin;sleep=700;"
               "write=40000"
            << true;
        QTest::newRow("7-Zip, its error output chosen")
            << "7zip" << "-mx0 -BSP2"
            << "args=%1;out=Creating archive: a.7z;part=\\b\\b\\b\\b 15%;"
               "errpart=  12% + progress.bin;sleep=700;"
               "errpart=\\b\\b\\b\\b\\b\\b\\b\\b\\b\\b\\b\\b\\b\\b\\b\\b 57% + 15%.bin;sleep=700;"
               "write=40000"
            << false;
        QTest::newRow("rar, its error output chosen")
            << "rar" << "-ierr"
            << "args=%1;err=Creating archive;errpart=Adding    15%.bin    ;"
               "part=\\b\\b\\b\\b 15%;errpart=\\b\\b\\b\\b 12%;sleep=700;"
               "errpart=\\b\\b\\b\\b 57%;sleep=700;write=40000"
            << false;
        QTest::newRow("par2cmdline, on its output")
            << "par2cmdline" << QString()
            << "out=Processing: 12.0%;sleep=700;out=Processing: 57.0%;sleep=700;write=4000"
            << false;
        QTest::newRow("parpar, on its error output")
            << "parpar" << QString()
            << "err=Calculating       :  12.00%;sleep=700;err=Calculating       :  57.00%;"
               "sleep=700;write=4000"
            << false;
        // 57 = half the run, then half of its 14 % of recovery slices
        QTest::newRow("multipar, on its output")
            << "multipar" << QString()
            << "part=\\r\\n  0.0% : Creating recovery slice\\r;sleep=700;part= 14.0%\\r;"
               "sleep=700;write=4000"
            << false;
    }

    void aToolsProgressReachesTheQueue()
    {
        QFETCH(QString, tool);
        QFETCH(QString, extraArgs);
        QFETCH(QString, script);
        QFETCH(bool, toldBsp1);
        const bool par2 = tool.startsWith(QLatin1String("par"))
            || tool == QLatin1String("multipar");
        Env env;
        QString error;
        const QString arguments = env.sandbox.rootPath() + QStringLiteral("/arguments");
        const QString actions = script.contains(QLatin1String("%1")) ? script.arg(arguments)
                                                                     : script;
        QVERIFY2(par2 ? env.start(&error, {}, {}, actions) : env.start(&error, actions),
                 qPrintable(error));
        PersistedQueueOptions options = env.post(QStringLiteral("progress"), !par2, par2);
        if (tool == QLatin1String("7zip")) {
            options.job.rarTool = tool;
            options.archiverFamily = tool;
        } else if (tool == QLatin1String("parpar")) {
            options.job.par2Tool = par2::Tool::ParPar;
            options.par2Family = par2::toolName(par2::Tool::ParPar);
        } else if (tool == QLatin1String("multipar")) {
            options.job.par2Tool = par2::Tool::MultiPar;
            options.par2Family = par2::toolName(par2::Tool::MultiPar);
        }
        options.job.rarArgs = extraArgs;
        const qint64 id = env.submit(options);
        const QString run = env.queue->find(id)->runId;
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        QSignalSpy progress(env.executor.get(), &QueueExecutor::stepProgress);
        const PrepStep step = par2 ? PrepStep::Par2 : PrepStep::Compress;
        env.executor->prepareStep(id, run, env.beginSet(id), step);
        QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 1, 15000);
        QVERIFY2(steps.first().at(4).toBool(), qPrintable(steps.first().at(5).toString()));
        QList<int> told;
        for (const QList<QVariant> &signal : std::as_const(progress)) {
            QCOMPARE(signal.at(0).toLongLong(), id);
            QCOMPARE(signal.at(1).value<PrepStep>(), step);
            told << signal.at(2).toInt();
        }
        QVERIFY(!told.isEmpty());
        QCOMPARE(told.first(), 0); // announced as it starts, under its own name
        // what it showed, never a piece of it nor a name's
        QVERIFY2(told.contains(57) && !told.contains(5) && !told.contains(7) && !told.contains(15),
                 qPrintable(QString::number(told.size())));
        const qsizetype after = progress.size();
        QTest::qWait(1200); // over: nothing more is told, nothing is watched
        QCOMPARE(progress.size(), after);
        const auto *timer = env.executor->findChild<QTimer *>(QStringLiteral("progressTimer"));
        QVERIFY(timer);
        QVERIFY(!timer->isActive());
        if (par2)
            return;
        QFile args(arguments);
        QVERIFY(args.open(QIODevice::ReadOnly | QIODevice::Text)); // \r\n on Windows
        const QList<QByteArray> passed = args.readAll().split('\n');
        // what makes the real tools print it: 7-Zip told -bsp1 unless it chose
        // its own stream, rar never told -idp
        QCOMPARE(passed.contains("-bsp1"), toldBsp1);
        for (const QString &arg : QProcess::splitCommand(extraArgs))
            QVERIFY2(passed.contains(arg.toUtf8()), qPrintable(arg));
        QVERIFY(!passed.contains("-idp"));
    }

    //! par2cmdline is never told -q in the queue, which shows every post's
    //! progress: a compressed post with no tab of its own (Auto, command line)
    //! showed 0 % throughout its PAR2.
    void aCompressedPostsPar2PrintsItsProgress()
    {
        Env env;
        QString error;
        const QString par2Args = env.sandbox.rootPath() + QStringLiteral("/par2-args");
        QVERIFY2(env.start(&error, {}, {}, QStringLiteral("args=%1;write=4000").arg(par2Args)),
                 qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("untabbed"), true, true));
        const QString run = env.queue->find(id)->runId;
        QVERIFY2(
            env.prepare(id, run, env.beginSet(id), &error, { PrepStep::Compress, PrepStep::Par2 }),
            qPrintable(error));
        QFile args(par2Args);
        QVERIFY(args.open(QIODevice::ReadOnly | QIODevice::Text));
        const QList<QByteArray> given = args.readAll().split('\n');
        QVERIFY(given.contains("c"));
        QVERIFY(!given.contains("-q"));
    }

    //! A tool that fails says why in its step's error, from its error output,
    //! and never with a password it repeats, even one a read cut in two.
    void aFailedToolSaysWhy()
    {
        struct Case
        {
            QString tool;
            QString script;
            QString said;
        };
        const QList<Case> cases{
            { QStringLiteral("par2"),
              QStringLiteral("err=Scanning input file(s)...Unable to obtain OpenCL device "
                             "info\\nEnter `parpar --help` for usage;exit=1"),
              QStringLiteral("par2 generation: 1 (Scanning input file(s)...Unable to obtain "
                             "OpenCL device info / Enter `parpar --help` for usage)") },
            // a PAR2 tool's switch is no password: ParPar's -p16 (review 153.2)
            { QStringLiteral("parpar"),
              QStringLiteral("err=Calculating       :  12.00%\\nERROR: cannot read "
                             "/data/volume-16.bin;exit=1"),
              QStringLiteral("par2 generation: 1 (ERROR: cannot read /data/volume-16.bin)") },
            // its error output only: rar goes on writing its output after
            { QStringLiteral("rar"),
              QStringLiteral("out=Creating archive;err=ERROR: Cannot create the volume;"
                             "out=Adding    a.bin  OK;out=Done;exit=3"),
              QStringLiteral("compression: 3 (ERROR: Cannot create the volume)") },
            { QStringLiteral("7zip"),
              QStringLiteral("err=Multiple instances for switch:\\n-PUserS3cret;errpart=-pPost;"
                             "sleep=300;errpart=S3cret\\n;exit=7"),
              QStringLiteral("compression: 7 (-P******** / -p********)") },
        };
        for (const Case &c : cases) {
            const bool par2 = c.tool.startsWith(QLatin1String("par"));
            Env env;
            QString error;
            QVERIFY2(par2 ? env.start(&error, {}, {}, c.script) : env.start(&error, c.script),
                     qPrintable(error));
            PersistedQueueOptions options = env.post(QStringLiteral("failing"), !par2, par2);
            if (c.tool == QLatin1String("7zip")) {
                options.job.rarTool = c.tool;
                options.archiverFamily = c.tool;
                options.job.rarArgs = QStringLiteral("-mx0 -PUserS3cret");
                options.job.rarPass = QStringLiteral("PostS3cret");
            } else if (c.tool == QLatin1String("parpar")) {
                options.job.par2Tool = par2::Tool::ParPar;
                options.par2Family = par2::toolName(par2::Tool::ParPar);
                options.job.par2Arguments = QStringLiteral("-s1M -p16");
            }
            const qint64 id = env.submit(options);
            const QString run = env.queue->find(id)->runId;
            QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
            QSignalSpy logged(env.ngPost.get(), &NgPost::error);
            env.executor->prepareStep(id,
                                      run,
                                      env.beginSet(id),
                                      par2 ? PrepStep::Par2 : PrepStep::Compress);
            QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 1, 15000);
            QVERIFY(!steps.first().at(4).toBool());
            const QString stepErr = steps.first().at(5).toString();
            QVERIFY2(stepErr.contains(c.said), qPrintable(stepErr));
            QVERIFY2(!stepErr.contains(QLatin1String("S3cret")), qPrintable(stepErr));
            QVERIFY(!logged.isEmpty()); // its error output, once it ended, then its failure
            for (const QList<QVariant> &line : std::as_const(logged))
                QVERIFY2(!line.first().toString().contains(QLatin1String("S3cret")),
                         qPrintable(line.first().toString()));
        }
    }

    void stoppingBeforeTheToolRunsProvesItNeverRan()
    {
        SKIP_WITHOUT_SOURCE_MOVES();
        Env env;
        QString error;
        const QString ran = env.sandbox.rootPath() + QStringLiteral("/rar-ran");
        QVERIFY2(env.start(&error, QStringLiteral("touch=%1;write=40000").arg(ran)),
                 qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("early"), true, false, 64000, true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        QSignalSpy quiesced(env.executor.get(), &QueueExecutor::quiesced);
        env.executor->prepareStep(id, run, set, PrepStep::Compress);
        // Before its supervisor could even say it is ready: never told to run.
        env.executor->interrupt(id, run, Disposition::Keep);
        QTRY_COMPARE_WITH_TIMEOUT(quiesced.size(), 1, 10000);
        QVERIFY(quiesced.first().at(2).toBool()); // proven everywhere: nothing ran
        QVERIFY(!env.executor->runtime(id));
        QTest::qWait(300);
        QCOMPARE(steps.size(), 0);
        QVERIFY(!QFileInfo::exists(ran));
        QVERIFY(QFileInfo::exists(env.source(QStringLiteral("early"))));
        QCOMPARE(env.set(set).toolState, QStringLiteral("idle"));
    }

    //! A tool stopped while it runs: nothing it wrote is told while it runs,
    //! its error output is told once it ended, masked, as when it ends alone.
    void aStoppedToolsWordsAreToldOnceMasked()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("nothing is ever proven here: a stop is no end of its own");
#else
        Env env;
        QString error;
        QVERIFY2(env.start(&error, QStringLiteral("err=WARNING: -pPostS3cret is weak;sleep=30000")),
                 qPrintable(error));
        PersistedQueueOptions options = env.post(QStringLiteral("stopped"), true);
        options.job.rarPass = QStringLiteral("PostS3cret");
        const qint64 id = env.submit(options);
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QSignalSpy quiesced(env.executor.get(), &QueueExecutor::quiesced);
        QSignalSpy logged(env.ngPost.get(), &NgPost::error);
        env.executor->prepareStep(id, run, set, PrepStep::Compress);
        QVERIFY(env.waitToolState(set, QStringLiteral("running")));
        QTest::qWait(500); // its warning written
        QVERIFY(logged.isEmpty());
        env.executor->interrupt(id, run, Disposition::Keep);
        QTRY_COMPARE_WITH_TIMEOUT(quiesced.size(), 1, 10000);
        QStringList told;
        for (const QList<QVariant> &line : std::as_const(logged))
            told << line.first().toString();
        QVERIFY2(told.contains(QStringLiteral("WARNING: -p******** is weak")),
                 qPrintable(told.join(QStringLiteral(" | "))));
        QVERIFY(!told.join(QLatin1Char(' ')).contains(QLatin1String("S3cret")));
#endif
    }

    void stoppingARunningToolStopsItsDescendants()
    {
        SKIP_WITHOUT_SOURCE_MOVES();
        Env env;
        QString error;
        const QString late = env.sandbox.rootPath() + QStringLiteral("/late-write");
        QVERIFY2(env.start(&error, QStringLiteral("late=%1;sleep=30000").arg(late)),
                 qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("stopped"), true, false, 64000, true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        QSignalSpy quiesced(env.executor.get(), &QueueExecutor::quiesced);
        env.executor->prepareStep(id, run, set, PrepStep::Compress);
        QVERIFY(env.waitToolState(set, QStringLiteral("running")));
        env.executor->interrupt(id, run, Disposition::Keep);
        env.executor->interrupt(id, run, Disposition::Keep); // the same stop, under way
        QTRY_COMPARE_WITH_TIMEOUT(quiesced.size(), 1, 10000);
        QVERIFY(quiesced.first().at(2).toBool());
        QVERIFY(!env.executor->runtime(id));
        QVERIFY(QFileInfo::exists(env.source(QStringLiteral("stopped")))); // name back
        QCOMPARE(env.set(set).toolState, QStringLiteral("stopped_verified"));
        QTest::qWait(1500);
        QCOMPARE(quiesced.size(), 1);      // one answer for the stop asked twice
        QCOMPARE(steps.size(), 0);         // the killed tool's end is not a step end
        QVERIFY(!QFileInfo::exists(late)); // its descendant went with it
        QCOMPARE(env.historyStatus(id), QStringLiteral("queued")); // nothing was finalized
    }

    void aStopTheHistoryCannotHoldKeepsEverything()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("nothing is ever proven here: there is no proven stop to record");
#else
        Env env;
        QString error;
        QVERIFY2(env.start(&error, QStringLiteral("sleep=30000")), qPrintable(error));
        QVERIFY(refuseToolStates(env.dbPath(), QStringLiteral("stopped_verified")));
        const qint64 id = env.submit(env.post(QStringLiteral("unheld"), true, false, 64000, true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QSignalSpy quiesced(env.executor.get(), &QueueExecutor::quiesced);
        env.executor->prepareStep(id, run, set, PrepStep::Compress);
        QVERIFY(env.waitToolState(set, QStringLiteral("running")));
        env.executor->interrupt(id, run, Disposition::Keep);
        QTRY_COMPARE_WITH_TIMEOUT(quiesced.size(), 1, 10000);
        // Proven, but not recorded: nothing goes on from a proof only in memory.
        QVERIFY(!quiesced.first().at(2).toBool());
        QVERIFY(env.executor->runtime(id));
        QVERIFY(!QFileInfo::exists(env.source(QStringLiteral("unheld"))));
        QCOMPARE(env.set(set).toolState, QStringLiteral("quiescing"));
        // Its proof stays for the recovery.
        QVERIFY(!QDir(PathHelper::configDir() + QStringLiteral("/tool-proofs"))
                     .entryList(QDir::Files)
                     .isEmpty());
#endif
    }

    void anEndTheHistoryCannotHoldRenewsNothing()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("nothing is ever proven here: there is no proven stop to record");
#else
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QVERIFY(refuseToolStates(env.dbPath(), QStringLiteral("stopped_verified")));
        QueueScheduler::Budget budget;
        budget.rootFor = [&env](const QueueEntry &, qint64) { return env.tmpRoot(); };
        QueueScheduler scheduler(env.queue.get(), env.executor.get(), budget);
        const qint64 id = env.submit(env.post(QStringLiteral("unended"), true, false, 64000, true));
        QTRY_VERIFY_WITH_TIMEOUT(scheduler.isTechnicallyPaused(), 15000);
        QCOMPARE(scheduler.technicalPauseReason(), QLatin1String(kStepStoreFailed));
        // Its sources are still renamed: the runtime keeps them, under its run.
        const QueueEntry *entry = env.queue->find(id);
        QVERIFY(entry);
        QCOMPARE(entry->lifecycle, Lifecycle::Preparing);
        QCOMPARE(entry->blocked.code, QLatin1String(kStepStoreFailed));
        QVERIFY(env.executor->runtime(id));
        QCOMPARE(env.executor->runtime(id)->executionContext().runId, entry->runId);
        QVERIFY(!QFileInfo::exists(env.source(QStringLiteral("unended"))));
#endif
    }

    void aPreparedPostIsReleasedOnlyOnceItsToolsAreProven()
    {
        SKIP_WITHOUT_SOURCE_MOVES();
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("held"), true, true, 64000, true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QVERIFY2(env.prepare(id, run, set, &error), qPrintable(error));
        QSignalSpy quiesced(env.executor.get(), &QueueExecutor::quiesced);
        QTRY_VERIFY(!env.executor->runtime(id));
        QVERIFY(QFileInfo::exists(env.source(QStringLiteral("held")))); // name back
        env.executor->interrupt(id, run, Disposition::Keep);
        QTRY_COMPARE(quiesced.size(), 1);
        QVERIFY(quiesced.first().at(2).toBool());
    }

    void aLostSupervisorLeavesEverythingInPlace()
    {
        SKIP_WITHOUT_SOURCE_MOVES();
        Env env;
        QString error;
        const QString pidFile = env.sandbox.rootPath() + QStringLiteral("/rar-pid");
        QVERIFY2(env.start(&error, QStringLiteral("pid=%1;sleep=30000").arg(pidFile)),
                 qPrintable(error));
        QueueScheduler::Budget budget;
        budget.rootFor = [&env](const QueueEntry &, qint64) { return env.tmpRoot(); };
        QueueScheduler scheduler(env.queue.get(), env.executor.get(), budget);
        const qint64 id = env.submit(env.post(QStringLiteral("lost"), true, false, 64000, true));
        QTRY_VERIFY_WITH_TIMEOUT(!env.queue->find(id)->artifacts.isNull(), 10000);
        const QString set = env.queue->find(id)->artifacts.id;
        QVERIFY(env.waitToolState(set, QStringLiteral("running")));
        const qint64 supervisor = env.supervisorPid(set);
        QVERIFY(supervisor > 0);
        killPid(supervisor); // its proof can never come now
        QTRY_VERIFY_WITH_TIMEOUT(scheduler.isTechnicallyPaused(), 10000);
        QCOMPARE(scheduler.technicalPauseReason(), QLatin1String(kStepToolUnproven));
        const QueueEntry *entry = env.queue->find(id);
        QVERIFY(entry);
        QCOMPARE(entry->blocked.code, QLatin1String(kStepToolUnproven));
        QCOMPARE(entry->lifecycle, Lifecycle::Preparing);
        QCOMPARE(entry->slot, Slot::Preparation);
        QVERIFY(env.executor->runtime(id));                              // and its owner with it
        QVERIFY(!QFileInfo::exists(env.source(QStringLiteral("lost")))); // still renamed
        QVERIFY(QDir(env.archiveDir(QStringLiteral("lost"))).exists());
        QCOMPARE(env.set(set).toolState, QStringLiteral("unproven"));
        killWrittenPid(pidFile);
    }

    void aStopThatCannotBeProvenKeepsEverything()
    {
        SKIP_WITHOUT_SOURCE_MOVES();
#ifdef Q_OS_WIN
        QSKIP("a job object ends its tree at once: no stop can be lost on its way");
#else
        Env env;
        QString error;
        const QString pidFile = env.sandbox.rootPath() + QStringLiteral("/rar-pid");
        // TERM ignored: its supervisor waits before KILL, and is lost meanwhile.
        QVERIFY2(env.start(&error, QStringLiteral("ignoreterm;pid=%1;sleep=30000").arg(pidFile)),
                 qPrintable(error));
        const qint64 id = env.submit(
            env.post(QStringLiteral("unproven"), true, false, 64000, true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QSignalSpy quiesced(env.executor.get(), &QueueExecutor::quiesced);
        env.executor->prepareStep(id, run, set, PrepStep::Compress);
        QVERIFY(env.waitToolState(set, QStringLiteral("running")));
        const qint64 supervisor = env.supervisorPid(set);
        QVERIFY(supervisor > 0);
        env.executor->interrupt(id, run, Disposition::Keep);
        killPid(supervisor);
        QTRY_COMPARE_WITH_TIMEOUT(quiesced.size(), 1, 10000);
        QVERIFY(!quiesced.first().at(2).toBool());
        QVERIFY(env.executor->runtime(id));
        QVERIFY(!QFileInfo::exists(env.source(QStringLiteral("unproven"))));
        QVERIFY(QDir(env.archiveDir(QStringLiteral("unproven"))).exists());
        QCOMPARE(env.set(set).toolState, QStringLiteral("unproven"));
        // Asked again, it answers again: still not proven.
        env.executor->interrupt(id, run, Disposition::Keep);
        QTRY_COMPARE_WITH_TIMEOUT(quiesced.size(), 2, 5000);
        QVERIFY(!quiesced.at(1).at(2).toBool());
        killWrittenPid(pidFile);
#endif
    }

    void destroyingAPreparingRuntimeKeepsItsFiles()
    {
        SKIP_WITHOUT_SOURCE_MOVES();
        Env env;
        QString error;
        const QString late = env.sandbox.rootPath() + QStringLiteral("/late-write");
        QVERIFY2(env.start(&error, QStringLiteral("late=%1;sleep=30000").arg(late)),
                 qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("dropped"), true, false, 64000, true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        env.executor->prepareStep(id, run, set, PrepStep::Compress);
        QVERIFY(env.waitToolState(set, QStringLiteral("running")));
        env.executor.reset(); // its job goes while the tool runs
        // Nothing proves it stopped yet: names and files stay.
        QVERIFY(!QFileInfo::exists(env.source(QStringLiteral("dropped"))));
        QVERIFY(QDir(env.archiveDir(QStringLiteral("dropped"))).exists());
        // The end of its lifeline: the supervisor stops the tree, then proves it.
        const QDir proofs(PathHelper::configDir() + QStringLiteral("/tool-proofs"));
        QTRY_VERIFY_WITH_TIMEOUT(!proofs.entryList(QDir::Files).isEmpty(), 10000);
        QTest::qWait(1500);
        QVERIFY(!QFileInfo::exists(late));
    }

    // --- journaled obfuscation (lot C5.7) -------------------------------------------------

    void obfuscatedSourcesAreJournaled()
    {
        SKIP_WITHOUT_SOURCE_MOVES();
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(
            env.post(QStringLiteral("journaled"), true, false, 64000, true));
        const QString run = env.queue->find(id)->runId;
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        env.executor->prepareStep(id, run, env.beginSet(id), PrepStep::Compress);
        QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 1, 15000);
        QVERIFY(steps.first().at(4).toBool());
        QCOMPARE(env.moveStates(id), QStringList{ QStringLiteral("restored") });
        QVERIFY(QFileInfo::exists(env.source(QStringLiteral("journaled"))));
    }

    void anEntryQueuedBeforeIsNeverRenamedWhereNoStopCanBeProven()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("unmoved"), true, false, 64000, true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        // Queued before; launched where nothing would prove its tool gone.
        qputenv("NGPOST_TEST_UNPROVEN_TOOLS", "1");
        const auto proven = qScopeGuard([] { qunsetenv("NGPOST_TEST_UNPROVEN_TOOLS"); });
        QVERIFY(!env.prepare(id, run, set, &error, { PrepStep::Compress }));
        QVERIFY2(error.contains(PostingJob::sourceMovesRefusal()), qPrintable(error));
        // Not a source renamed, not a folder made, not a tool started.
        QVERIFY(QFileInfo::exists(env.source(QStringLiteral("unmoved"))));
        QCOMPARE(sqlValue(env.dbPath(), QStringLiteral("SELECT COUNT(*) FROM post_source_moves"))
                     .toInt(),
                 0);
        QVERIFY(!QDir(env.setDir(QStringLiteral("unmoved"))).exists());
        QCOMPARE(env.set(set).toolState, QStringLiteral("idle"));
    }

    void aRefusedJournalMovesNoSource()
    {
        SKIP_WITHOUT_SOURCE_MOVES();
        Env env;
        QString error;
        const QString ran = env.sandbox.rootPath() + QStringLiteral("/rar-ran");
        QVERIFY2(env.start(&error, QStringLiteral("touch=%1;write=40000").arg(ran)),
                 qPrintable(error));
        const QString connection = QUuid::createUuid().toString();
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
            db.setDatabaseName(env.dbPath());
            QSqlQuery q(db);
            QVERIFY(db.open()
                    && q.exec(QStringLiteral("CREATE TRIGGER refuse_moves BEFORE INSERT ON "
                                             "post_source_moves BEGIN SELECT RAISE(ABORT, "
                                             "'injected'); END")));
        }
        QSqlDatabase::removeDatabase(connection);
        const qint64 id = env.submit(
            env.post(QStringLiteral("unjournaled"), true, false, 64000, true));
        const QString run = env.queue->find(id)->runId;
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        env.executor->prepareStep(id, run, env.beginSet(id), PrepStep::Compress);
        QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 1, 15000);
        QVERIFY(!steps.first().at(4).toBool());
        const QString stepErr = steps.first().at(5).toString();
        QVERIFY2(stepErrorIs(stepErr, kStepStoreFailed), qPrintable(stepErr));
        QVERIFY(QFileInfo::exists(env.source(QStringLiteral("unjournaled")))); // never moved
        QTest::qWait(300);
        QVERIFY(!QFileInfo::exists(ran)); // nor any tool started
        QTRY_VERIFY(!env.executor->runtime(id));
    }

    void withoutAnAtomicRenameNoSourceIsPostedUnderItsName()
    {
        SKIP_WITHOUT_SOURCE_MOVES();
        Env env;
        QString error;
        const QString ran = env.sandbox.rootPath() + QStringLiteral("/rar-ran");
        QVERIFY2(env.start(&error, QStringLiteral("touch=%1;write=40000").arg(ran)),
                 qPrintable(error));
        const qint64 id = env.submit(
            env.post(QStringLiteral("unrenamed"), true, false, 64000, true));
        const QString run = env.queue->find(id)->runId;
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        qputenv("NGPOST_TEST_NO_ATOMIC_RENAME", "1");
        env.executor->prepareStep(id, run, env.beginSet(id), PrepStep::Compress);
        qunsetenv("NGPOST_TEST_NO_ATOMIC_RENAME");
        QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 1, 15000);
        QVERIFY(!steps.first().at(4).toBool());
        QVERIFY2(steps.first().at(5).toString().contains(QStringLiteral("Couldn't rename file")),
                 qPrintable(steps.first().at(5).toString()));
        // The staging folder, then in place: each attempt with its own intent.
        QCOMPARE(env.moveStates(id),
                 (QStringList{ QStringLiteral("restored"), QStringLiteral("restored") }));
        QVERIFY(QFileInfo::exists(env.source(QStringLiteral("unrenamed"))));
        QTest::qWait(300);
        QVERIFY(!QFileInfo::exists(ran));
    }

    void aRefusedReturnRecordFailsTheStep()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("nothing is ever proven here: sources are never put back");
#else
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QVERIFY(env.refuseReturns(true));
        const qint64 id = env.submit(env.post(QStringLiteral("unheld"), true, false, 64000, true));
        const QString run = env.queue->find(id)->runId;
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        env.executor->prepareStep(id, run, env.beginSet(id), PrepStep::Compress);
        QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 1, 15000);
        // Its name is back, the history does not hold it: the step does not go on.
        QVERIFY(!steps.first().at(4).toBool());
        const QString stepErr = steps.first().at(5).toString();
        QVERIFY2(stepErrorIs(stepErr, kStepStoreFailed), qPrintable(stepErr));
        QVERIFY(QFileInfo::exists(env.source(QStringLiteral("unheld"))));
        QCOMPARE(env.moveStates(id), QStringList{ QStringLiteral("moved") });
        QVERIFY(env.executor->runtime(id)); // the work stays held
        // Once the history accepts again, the next stop settles it.
        QVERIFY(env.refuseReturns(false));
        QSignalSpy quiesced(env.executor.get(), &QueueExecutor::quiesced);
        env.executor->interrupt(id, run, Disposition::Keep);
        QTRY_COMPARE_WITH_TIMEOUT(quiesced.size(), 1, 10000);
        QVERIFY(quiesced.first().at(2).toBool());
        QCOMPARE(env.moveStates(id), QStringList{ QStringLiteral("restored") });
        QVERIFY(
            !QFileInfo::exists(env.setDir(QStringLiteral("unheld")) + QStringLiteral("/staging")));
#endif
    }

    void anUnrecordedReturnComesBeforeAFailedTool()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("nothing is ever proven here: sources are never put back");
#else
        Env env;
        QString error;
        QVERIFY2(env.start(&error, QStringLiteral("write=40000;exit=3")), qPrintable(error));
        QVERIFY(env.refuseReturns(true));
        const qint64 id = env.submit(env.post(QStringLiteral("twice"), true, false, 64000, true));
        const QString run = env.queue->find(id)->runId;
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        env.executor->prepareStep(id, run, env.beginSet(id), PrepStep::Compress);
        QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 1, 15000);
        const QString stepErr = steps.first().at(5).toString();
        QVERIFY2(stepErrorIs(stepErr, kStepStoreFailed), qPrintable(stepErr));
        QVERIFY(QDir(env.archiveDir(QStringLiteral("twice"))).exists()); // nothing deleted
        QVERIFY(env.executor->runtime(id));
#endif
    }

    void anUnrecordedRollbackComesBeforeAFailedObfuscation()
    {
        SKIP_WITHOUT_SOURCE_MOVES();
#ifdef Q_OS_WIN
        QSKIP("a source that cannot be moved aside is a symbolic link here");
#else
        Env env;
        QString error;
        const QString ran = env.sandbox.rootPath() + QStringLiteral("/rar-ran");
        QVERIFY2(env.start(&error, QStringLiteral("touch=%1;write=40000").arg(ran)),
                 qPrintable(error));
        PersistedQueueOptions options = env.post(QStringLiteral("rolled"),
                                                 true,
                                                 false,
                                                 64000,
                                                 true);
        // A second source that is a link: never moved aside, so the post stops
        // and the first one comes back, whose return the history refuses.
        const QString link = env.root + QStringLiteral("/rolled-link.bin");
        QVERIFY(QFile::link(env.source(QStringLiteral("rolled")), link));
        options.job.files << QFileInfo(link);
        options.job.inputPaths << link;
        QVERIFY(env.refuseReturns(true));
        const qint64 id = env.submit(options);
        const QString run = env.queue->find(id)->runId;
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        env.executor->prepareStep(id, run, env.beginSet(id), PrepStep::Compress);
        QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 1, 15000);
        const QString stepErr = steps.first().at(5).toString();
        QVERIFY2(stepErrorIs(stepErr, kStepStoreFailed), qPrintable(stepErr));
        QVERIFY(QFileInfo::exists(env.source(QStringLiteral("rolled")))); // back, unrecorded
        QCOMPARE(env.moveStates(id).value(0), QStringLiteral("moved"));
        QVERIFY(env.executor->runtime(id));
        QVERIFY(!QFileInfo::exists(ran));
#endif
    }

    void aBlockedReturnIsLookedAtAgain()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("nothing is ever proven here: sources are never put back");
#else
        Env env;
        QString error;
        QVERIFY2(env.start(&error, QStringLiteral("sleep=1500;write=40000")), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("taken"), true, false, 64000, true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        QSignalSpy quiesced(env.executor.get(), &QueueExecutor::quiesced);
        env.executor->prepareStep(id, run, set, PrepStep::Compress);
        QVERIFY(env.waitToolState(set, QStringLiteral("running")));
        // While it runs, another file takes the real name of its source.
        QFile intruder(env.source(QStringLiteral("taken")));
        QVERIFY(intruder.open(QIODevice::WriteOnly));
        intruder.write("not ours");
        intruder.close();
        QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 1, 15000);
        QVERIFY(steps.first().at(4).toBool()); // the archive is fine
        QCOMPARE(env.moveStates(id), QStringList{ QStringLiteral("blocked") });
        QVERIFY(env.executor->runtime(id)); // still holding the way back
        QVERIFY(QFile::remove(env.source(QStringLiteral("taken"))));
        env.executor->interrupt(id, run, Disposition::Keep);
        QTRY_COMPARE_WITH_TIMEOUT(quiesced.size(), 1, 10000);
        QVERIFY(quiesced.first().at(2).toBool());
        QCOMPARE(env.moveStates(id), QStringList{ QStringLiteral("restored") });
        QFile back(env.source(QStringLiteral("taken")));
        QVERIFY(back.open(QIODevice::ReadOnly));
        QCOMPARE(back.readAll(), QByteArray(64000, 'a'));
#endif
    }

    //! Another file takes the real name of a source while its tool runs.
    static bool intrudeWhileRunning(Env &env, const QString &set, const QString &name)
    {
        if (!env.waitToolState(set, QStringLiteral("running")))
            return false;
        QFile intruder(env.source(name));
        if (!intruder.open(QIODevice::WriteOnly))
            return false;
        intruder.write("not ours");
        return true;
    }

    void aBlockedReturnHoldsThePostBeforeItsTransfer()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("nothing is ever proven here: sources are never put back");
#else
        Env env;
        QString error;
        QVERIFY2(env.start(&error, QStringLiteral("sleep=1500;write=40000")), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("carried"), true, true, 64000, true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        env.executor->prepareStep(id, run, set, PrepStep::Compress);
        QVERIFY(intrudeWhileRunning(env, set, QStringLiteral("carried")));
        QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 1, 15000);
        QVERIFY(steps.first().at(4).toBool()); // the archive is fine
        env.executor->prepareStep(id, run, set, PrepStep::Par2);
        QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 2, 15000);
        env.executor->prepareStep(id, run, set, PrepStep::Collect);
        QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 3, 15000);
        // Nothing is published while its source is aside: no transfer follows.
        QVERIFY(!steps.last().at(4).toBool());
        const QString stepErr = steps.last().at(5).toString();
        QVERIFY2(stepErrorIs(stepErr, kStepSourcesPending), qPrintable(stepErr));
        QVERIFY(env.executor->runtime(id));
        QCOMPARE(env.moveStates(id), QStringList{ QStringLiteral("blocked") });
        QVERIFY(!PostingJob::manifestOf(env.set(set)).isValid());
#endif
    }

    void aPostWaitingForItsSourcesStaysInTheQueue_data()
    {
        QTest::addColumn<QString>("rar");
        QTest::newRow("the collection refuses") << QStringLiteral("sleep=1500;write=40000");
        QTest::newRow("the compressor fails") << QStringLiteral("sleep=1500;exit=3");
    }

    void aPostWaitingForItsSourcesStaysInTheQueue()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("nothing is ever proven here: sources are never put back");
#else
        QFETCH(QString, rar);
        Env env;
        QString error;
        QVERIFY2(env.start(&error, rar), qPrintable(error));
        QueueScheduler::Budget budget;
        budget.rootFor = [&env](const QueueEntry &, qint64) { return env.tmpRoot(); };
        QueueScheduler scheduler(env.queue.get(), env.executor.get(), budget);
        // Even where a failed preparation retires its post (the command line).
        scheduler.setPreparationFailurePolicy(QueueScheduler::PreparationFailure::Retire);
        const qint64 id = env.submit(env.post(QStringLiteral("carried"), true, false, 64000, true));
        QTRY_VERIFY_WITH_TIMEOUT(!env.queue->find(id)->artifacts.isNull(), 10000);
        const QString set = env.queue->find(id)->artifacts.id;
        QVERIFY(intrudeWhileRunning(env, set, QStringLiteral("carried")));
        QTRY_VERIFY_WITH_TIMEOUT(scheduler.isTechnicallyPaused(), 20000);
        QCOMPARE(scheduler.technicalPauseReason(), QStringLiteral("sources_pending_recovery"));
        const QueueEntry *entry = env.queue->find(id);
        QVERIFY(entry);
        QCOMPARE(entry->blocked.code, QStringLiteral("sources_pending_recovery"));
        // Held as a stop not proven: its slot, its set and its runtime stay.
        QCOMPARE(entry->lifecycle, Lifecycle::Preparing);
        QCOMPARE(entry->slot, Slot::Preparation);
        QCOMPARE(entry->artifacts.id, set);
        QVERIFY(env.executor->runtime(id));
        // Neither a removal nor a close lets go of it.
        env.queue->remove({ id }, RemovePolicy::Default, env.queue->view());
        scheduler.keepRunningForClose(false);
        QTest::qWait(500);
        QVERIFY(env.queue->find(id));
        QVERIFY(env.executor->runtime(id));
        QCOMPARE(env.mock.receivedArticles().size(), 0);
        // At the exit its last return is refused: the journal still says so,
        // and the post stays this session's (lot C6 takes it from there).
        QVERIFY(QFile::remove(env.source(QStringLiteral("carried"))));
        QVERIFY(env.refuseReturns(true));
        env.executor.reset();
        QVERIFY(QFileInfo::exists(env.source(QStringLiteral("carried")))); // back on disk
        QCOMPARE(env.moveStates(id), QStringList{ QStringLiteral("blocked") });
        QString owner;
        {
            const QString name = QUuid::createUuid().toString();
            {
                QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
                db.setDatabaseName(env.dbPath());
                QSqlQuery q(db);
                if (db.open()
                    && q.exec(QStringLiteral("SELECT owner_id FROM posts WHERE id=%1").arg(id))
                    && q.next())
                    owner = q.value(0).toString();
            }
            QSqlDatabase::removeDatabase(name);
        }
        QCOMPARE(owner, QStringLiteral("owner-test"));
        QVERIFY(env.refuseReturns(false));
#endif
    }

    // --- one folder per set (lot C5.8) -----------------------------------------------------

    void contentSettingsAreTheOnesFrozenWithThePost()
    {
        SKIP_WITHOUT_SOURCE_MOVES();
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        // Two posts with an .nfo, frozen with opposite settings: whatever the
        // configuration says, one of them contradicts it.
        QHash<bool, qint64> ids;
        for (const bool keep : { true, false }) {
            const QString name = keep ? QStringLiteral("keeps") : QStringLiteral("drops");
            PersistedQueueOptions options = env.post(name, true, false, 64000, true);
            const QString nfo = env.root + QStringLiteral("/%1.nfo").arg(name);
            QFile file(nfo);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("nfo");
            file.close();
            options.job.files << QFileInfo(nfo);
            options.job.inputPaths << nfo;
            options.job.keepNfoExtension = keep;
            const qint64 id = env.submit(options);
            ids.insert(keep, id);
            QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
            env.executor->prepareStep(id,
                                      env.queue->find(id)->runId,
                                      env.beginSet(id),
                                      PrepStep::Compress);
            QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 1, 15000);
            QVERIFY2(steps.first().at(4).toBool(), qPrintable(steps.first().at(5).toString()));
        }
        auto keptExtension = [&env](qint64 id) {
            for (const QString &path : env.stagedPaths(id))
                if (path.endsWith(QStringLiteral(".nfo")))
                    return true;
            return false;
        };
        QVERIFY(keptExtension(ids.value(true)));
        QVERIFY(!keptExtension(ids.value(false)));
    }

    void twoGenerationsLiveSideBySide()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("only \"exited\" here: the first runtime keeps its guard");
#else
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        PersistedQueueOptions options = env.post(QStringLiteral("kept"), true, true);
        options.job.keepRar = true;
        const qint64 id = env.submit(options);
        const QString run = env.queue->find(id)->runId;
        QVERIFY2(env.prepare(id, run, env.beginSet(id), &error), qPrintable(error));
        QTRY_VERIFY(!env.executor->runtime(id));
        // The next generation of the same post: its own folder, the first kept.
        QVERIFY2(env.prepare(id, run, env.beginSet(id), &error), qPrintable(error));
        QTRY_VERIFY(!env.executor->runtime(id));
        for (const int generation : { 1, 2 }) {
            QVERIFY(QFileInfo::exists(env.archiveDir(QStringLiteral("kept"), generation)
                                      + QStringLiteral("/kept-arch.rar")));
            QVERIFY(QFileInfo::exists(env.setDir(QStringLiteral("kept"), generation)
                                      + QStringLiteral("/.ngpost-set")));
        }
#endif
    }

    void aReplacedMarkerKeepsTheSetFolder()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("nothing is ever proven here: nothing is deleted anyway");
#else
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("foreign"), true, true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QVERIFY2(env.prepare(id, run, set, &error), qPrintable(error));
        QSignalSpy finished(env.executor.get(), &QueueExecutor::transferFinished);
        QSignalSpy finalized(env.executor.get(), &QueueExecutor::finalized);
        env.executor->activate(id, run, set);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 20000);
        env.executor->finalize(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 1, 10000);
        // Its marker replaced: the folder is no longer provably the set's.
        const QString marker = env.setDir(QStringLiteral("foreign"))
            + QStringLiteral("/.ngpost-set");
        QVERIFY(QFile::remove(marker));
        QFile again(marker);
        QVERIFY(again.open(QIODevice::WriteOnly));
        again.close();
        env.executor->completeLocalWork(id, run);
        QTRY_VERIFY(!env.executor->runtime(id));
        QTest::qWait(300);
        QVERIFY(QFileInfo::exists(env.archiveDir(QStringLiteral("foreign"))
                                  + QStringLiteral("/foreign-arch.rar")));
#endif
    }

    void markersAndStagingAreNeverPosted()
    {
        SKIP_WITHOUT_SOURCE_MOVES();
        Env env;
        QString error;
        const QString par2Args = env.sandbox.rootPath() + QStringLiteral("/par2-args");
        QVERIFY2(env.start(&error, {}, {}, QStringLiteral("args=%1;write=4000").arg(par2Args)),
                 qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("inside"), true, true, 64000, true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        for (const PrepStep step : { PrepStep::Compress, PrepStep::Par2, PrepStep::Collect }) {
            const qsizetype before = steps.size();
            env.executor->prepareStep(id, run, set, step);
            QTRY_VERIFY_WITH_TIMEOUT(steps.size() > before, 15000);
        }
        QFile args(par2Args);
        QVERIFY(args.open(QIODevice::ReadOnly));
        const QByteArray given = args.readAll();
        QVERIFY2(!given.contains(".ngpost-set") && !given.contains("/staging"), given.constData());
        const PreparedManifest manifest = PostingJob::manifestOf(env.set(set));
        QVERIFY(manifest.isValid());
        for (const QString &file : manifest.files) {
            QVERIFY2(file.startsWith(env.archiveDir(QStringLiteral("inside")) + QLatin1Char('/')),
                     qPrintable(file));
            QVERIFY(!file.endsWith(QStringLiteral(".ngpost-set")));
        }
    }

    void aSetFolderAlreadyThereIsNeverTouched()
    {
        Env env;
        QString error;
        const QString ran = env.sandbox.rootPath() + QStringLiteral("/rar-ran");
        QVERIFY2(env.start(&error, QStringLiteral("touch=%1;write=40000").arg(ran)),
                 qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("taken"), true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        // Someone else's folder under the name the set would take.
        QVERIFY(QDir().mkpath(env.setDir(QStringLiteral("taken"))));
        QFile theirs(env.setDir(QStringLiteral("taken")) + QStringLiteral("/theirs.txt"));
        QVERIFY(theirs.open(QIODevice::WriteOnly));
        theirs.write("theirs");
        theirs.close();
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        env.executor->prepareStep(id, run, set, PrepStep::Compress);
        QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 1, 15000);
        QVERIFY(!steps.first().at(4).toBool());
        QVERIFY2(steps.first().at(5).toString().contains(QStringLiteral("temporary folder")),
                 qPrintable(steps.first().at(5).toString()));
        QVERIFY(QFileInfo::exists(theirs.fileName()));
        QVERIFY(!QFileInfo::exists(ran)); // no tool started
        QTRY_VERIFY(!env.executor->runtime(id));
    }

    void aRefusedMarkerRecordStartsNoTool()
    {
        Env env;
        QString error;
        const QString ran = env.sandbox.rootPath() + QStringLiteral("/rar-ran");
        QVERIFY2(env.start(&error, QStringLiteral("touch=%1;write=40000").arg(ran)),
                 qPrintable(error));
        QVERIFY(env.exec(QStringLiteral("CREATE TRIGGER refuse_markers BEFORE UPDATE OF "
                                        "marker_identity_json ON post_artifact_sets BEGIN SELECT "
                                        "RAISE(ABORT, 'injected'); END")));
        const qint64 id = env.submit(env.post(QStringLiteral("unmarked"), true));
        const QString run = env.queue->find(id)->runId;
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        env.executor->prepareStep(id, run, env.beginSet(id), PrepStep::Compress);
        QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 1, 15000);
        QVERIFY(!steps.first().at(4).toBool());
        const QString stepErr = steps.first().at(5).toString();
        QVERIFY2(stepErrorIs(stepErr, kStepStoreFailed), qPrintable(stepErr));
        QVERIFY(QFileInfo::exists(env.setDir(QStringLiteral("unmarked")))); // kept, not deleted
        QVERIFY(!QFileInfo::exists(ran));
    }

    // --- durable manifest (lot C5.8) --------------------------------------------------------

    //! The roles of @p set's files, in order.
    static QStringList roles(const PostHistoryStore::ArtifactSetRecord &set)
    {
        QStringList list;
        for (const auto &artifact : set.artifacts)
            list << artifact.role;
        return list;
    }

    //! Activates @p id on @p set and waits for its end: its result.
    static QString transferResult(Env &env, qint64 id, const QString &run, const QString &set)
    {
        QSignalSpy finished(env.executor.get(), &QueueExecutor::transferFinished);
        env.executor->activate(id, run, set);
        if (!QTest::qWaitFor([&] { return finished.size() == 1; }, 20000))
            return QStringLiteral("<none>");
        return finished.first().at(2).value<AttemptResult>().result;
    }

    void aCompressionIsRecordedAsVerified()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("rar-only"), true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QVERIFY2(env.prepare(id, run, set, &error, { PrepStep::Compress, PrepStep::Collect }),
                 qPrintable(error));
        const PostHistoryStore::ArtifactSetRecord record = env.set(set);
        QCOMPARE(record.state, QStringLiteral("verified"));
        QCOMPARE(roles(record), QStringList{ QStringLiteral("archive") });
        QCOMPARE(record.bytes, qint64(40000));
        const PreparedManifest manifest = PostingJob::manifestOf(record);
        QVERIFY(manifest.isValid() && manifest.compressed && !manifest.par2);
    }

    void aPar2AloneRecordsTheOriginalsItPosts()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("originals"), false, true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QVERIFY2(env.prepare(id, run, set, &error, { PrepStep::Par2, PrepStep::Collect }),
                 qPrintable(error));
        const PostHistoryStore::ArtifactSetRecord record = env.set(set);
        QVERIFY2(roles(record).contains(QStringLiteral("source"))
                     && roles(record).contains(QStringLiteral("par2")),
                 qPrintable(roles(record).join(QLatin1Char(','))));
        QCOMPARE(record.bytes, qint64(4000)); // the original lives elsewhere: not the set's
        QCOMPARE(transferResult(env, id, run, set), QStringLiteral("success"));
        QSignalSpy finalized(env.executor.get(), &QueueExecutor::finalized);
        env.executor->finalize(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 1, 10000);
        QFile nzb(env.root + QStringLiteral("/originals.nzb"));
        QVERIFY(nzb.open(QIODevice::ReadOnly));
        const QByteArray content = nzb.readAll();
        QVERIFY(content.contains("originals.bin") && content.contains(".par2"));
    }

    void aCopiedNfoIsRecordedWithTheArchive()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        PersistedQueueOptions options = env.post(QStringLiteral("withnfo"), true);
        const QString nfo = env.root + QStringLiteral("/withnfo.nfo");
        QFile file(nfo);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("nfo");
        file.close();
        options.job.files << QFileInfo(nfo);
        options.job.inputPaths << nfo;
        options.job.keepNfoExtension = true;
        const qint64 id = env.submit(options);
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QVERIFY2(env.prepare(id, run, set, &error, { PrepStep::Compress, PrepStep::Collect }),
                 qPrintable(error));
        QVERIFY2(roles(env.set(set)).contains(QStringLiteral("nfo")),
                 qPrintable(roles(env.set(set)).join(QLatin1Char(','))));
    }

    void aReadOnlyNfoIsPreparedAllTheSame()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        PersistedQueueOptions options = env.post(QStringLiteral("readonly"), true);
        const QString nfo = env.root + QStringLiteral("/readonly.nfo");
        QFile file(nfo);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("nfo");
        file.close();
        QVERIFY(file.setPermissions(QFileDevice::ReadOwner | QFileDevice::ReadUser));
        const auto writable = qScopeGuard(
            [&file] { file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner); });
        options.job.files << QFileInfo(nfo);
        options.job.inputPaths << nfo;
        options.job.keepNfoExtension = true;
        const qint64 id = env.submit(options);
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        // Its copy is ours: made durable all the same.
        QVERIFY2(env.prepare(id, run, set, &error, { PrepStep::Compress, PrepStep::Collect }),
                 qPrintable(error));
        QVERIFY(roles(env.set(set)).contains(QStringLiteral("nfo")));
    }

    void aVolumeGoneBeforeItsCollectionIsNeverCreatedAgain()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("vanished"), true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        // Listed by the collection, then removed by someone else before it is
        // made durable: refused, never created again empty to be posted.
        qputenv("NGPOST_TEST_REMOVE_BEFORE_SYNC", "vanished-arch.rar");
        const auto unset = qScopeGuard([] { qunsetenv("NGPOST_TEST_REMOVE_BEFORE_SYNC"); });
        QVERIFY(!env.prepare(id, run, set, &error, { PrepStep::Compress, PrepStep::Collect }));
        QVERIFY2(error.contains(QStringLiteral("could not be made durable")), qPrintable(error));
        QVERIFY(!QFileInfo::exists(env.archiveDir(QStringLiteral("vanished"))
                                   + QStringLiteral("/vanished-arch.rar")));
        QVERIFY(env.set(set).state != QStringLiteral("verified"));
        QVERIFY(env.set(set).artifacts.isEmpty());
    }

    void aPreparationWithoutVolumesFailsItsCollection()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, QStringLiteral("exit=0")), qPrintable(error)); // writes nothing
        const qint64 id = env.submit(env.post(QStringLiteral("empty"), true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QVERIFY(!env.prepare(id, run, set, &error, { PrepStep::Compress, PrepStep::Collect }));
        QVERIFY2(error.contains(QStringLiteral("did not make every file"))
                     && !error.contains(QLatin1String(kStepStoreFailed)),
                 qPrintable(error));
        QVERIFY(env.set(set).state != QStringLiteral("verified")); // never verified
#ifdef PROVEN_SUPERVISION
        QVERIFY(!QDir(env.setDir(QStringLiteral("empty"))).exists()); // its tool proven stopped
#endif
    }

    void anOutputNobodyAskedForIsNeverPosted()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, QStringLiteral("write=40000;extra=debug.log")),
                 qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("stray"), true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QVERIFY(!env.prepare(id, run, set, &error, { PrepStep::Compress, PrepStep::Collect }));
        QVERIFY2(error.contains(QStringLiteral("debug.log")), qPrintable(error));
        QVERIFY(env.set(set).state != QStringLiteral("verified"));
#ifdef PROVEN_SUPERVISION
        QVERIFY(!QFileInfo::exists(env.archiveDir(QStringLiteral("stray"))
                                   + QStringLiteral("/debug.log"))); // ours: gone with the set
#endif
    }

    void everyNfoAskedForMustBeCopied()
    {
#ifdef Q_OS_WIN
        QSKIP("an unreadable file needs POSIX permissions");
#else
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        PersistedQueueOptions options = env.post(QStringLiteral("twonfo"), true);
        for (const QString &name : { QStringLiteral("a.nfo"), QStringLiteral("b.nfo") }) {
            QFile nfo(env.root + QLatin1Char('/') + name);
            QVERIFY(nfo.open(QIODevice::WriteOnly));
            nfo.write("nfo");
            nfo.close();
            options.job.files << QFileInfo(nfo.fileName());
            options.job.inputPaths << nfo.fileName();
        }
        // The second cannot be copied into the archive folder.
        QVERIFY(QFile::setPermissions(env.root + QStringLiteral("/b.nfo"), {}));
        options.job.keepNfoExtension = true;
        const qint64 id = env.submit(options);
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QVERIFY(!env.prepare(id, run, set, &error, { PrepStep::Compress, PrepStep::Collect }));
        QVERIFY2(error.contains(QStringLiteral("did not make every file")), qPrintable(error));
        QFile::setPermissions(env.root + QStringLiteral("/b.nfo"),
                              QFileDevice::ReadOwner | QFileDevice::WriteOwner);
#endif
    }

    void aRefusedManifestFailsTheCollection()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QVERIFY(env.exec(QStringLiteral("CREATE TRIGGER refuse_manifests BEFORE INSERT ON "
                                        "post_run_artifacts BEGIN SELECT RAISE(ABORT, "
                                        "'injected'); END")));
        const qint64 id = env.submit(env.post(QStringLiteral("unrecorded"), true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QVERIFY(!env.prepare(id, run, set, &error, { PrepStep::Compress, PrepStep::Collect }));
        QVERIFY2(error.contains(QLatin1String(kStepStoreFailed)), qPrintable(error));
        QCOMPARE(env.set(set).state, QStringLiteral("preparing"));
    }

    void changedPreparedFilesAreNeverPosted_data()
    {
        QTest::addColumn<QString>("change");
        QTest::newRow("replaced") << QStringLiteral("replaced");
        QTest::newRow("grown") << QStringLiteral("grown");
        QTest::newRow("recipe edited") << QStringLiteral("recipe");
        QTest::newRow("another set") << QStringLiteral("set");
    }

    void changedPreparedFilesAreNeverPosted()
    {
        QFETCH(QString, change);
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("changed"), true, true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QVERIFY2(env.prepare(id, run, set, &error), qPrintable(error));
        const QString archive = env.archiveDir(QStringLiteral("changed"))
            + QStringLiteral("/changed-arch.rar");
        if (change == QLatin1String("replaced")) {
            // Same size, another file: written before the old one goes, or
            // ext4 can hand it the inode just freed.
            const QString replacement = archive + QStringLiteral(".new");
            QFile again(replacement);
            QVERIFY(again.open(QIODevice::WriteOnly));
            again.write(QByteArray(40000, '\0'));
            again.close();
            QVERIFY(QFile::remove(archive));
            QVERIFY(QFile::rename(replacement, archive));
        } else if (change == QLatin1String("grown")) {
            QFile grown(archive);
            QVERIFY(grown.open(QIODevice::Append));
            grown.write("more");
        } else if (change == QLatin1String("recipe")) {
            // Prepared, then its archive name edited: the set is let go of.
            QVERIFY(env.queue->engineRecordPrepared(id, env.queue->find(id)->artifacts));
            PersistedQueueOptions edited = env.queue->find(id)->options;
            edited.job.rarName = QStringLiteral("renamed");
            QVERIFY(env.queue->edit(id, edited, env.queue->view()).ok());
        } else {
            QVERIFY(!env.beginSet(id).isEmpty()); // the entry moved on: the first is let go
        }
        env.renewExecutor(); // the job of the new recipe, from the history alone
        QCOMPARE(transferResult(env, id, run, set), QStringLiteral("failed"));
        QTest::qWait(200);
        QCOMPARE(env.mock.receivedArticles().size(), 0); // never the originals either
    }

    void anUnreadableManifestStartsNothingAndRecordsNoResult()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("unread"), true, true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QVERIFY2(env.prepare(id, run, set, &error), qPrintable(error));
        env.renewExecutor();
        // The history cannot be read: a storage failure, not changed files.
        QVERIFY(env.exec(QStringLiteral("ALTER TABLE post_run_artifacts RENAME TO hidden")));
        QSignalSpy finished(env.executor.get(), &QueueExecutor::transferFinished);
        env.executor->activate(id, run, set);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 20000);
        const AttemptResult attempt = finished.first().at(2).value<AttemptResult>();
        QVERIFY(attempt.storeFailed);
        QVERIFY(!attempt.transferred);
        QTRY_VERIFY(!env.executor->runtime(id));
        QCOMPARE(env.mock.receivedArticles().size(), 0);
        QVERIFY(env.exec(QStringLiteral("ALTER TABLE hidden RENAME TO post_run_artifacts")));
    }

    void anActivationNeedsOnlyTheHistory()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("restarted"), true, true));
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QVERIFY2(env.prepare(id, run, set, &error), qPrintable(error));
        env.renewExecutor(); // its preparing runtime gone, as after a restart
        QCOMPARE(transferResult(env, id, run, set), QStringLiteral("success"));
        QVERIFY(env.mock.receivedArticles().size() > 0);
    }

    void groupsArePostedAsTheManifestFroze()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        PersistedQueueOptions options = env.post(QStringLiteral("spread"), true, true);
        options.job.grpList = { QStringLiteral("alt.binaries.a"),
                                QStringLiteral("alt.binaries.b"),
                                QStringLiteral("alt.binaries.c") };
        options.job.obfuscateArticles = true;
        options.job.groupPolicyPerFile = true;
        const qint64 id = env.submit(options);
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QVERIFY2(env.prepare(id, run, set, &error), qPrintable(error));
        QHash<QString, QString> frozen;
        for (const auto &artifact : env.set(set).artifacts) {
            QVERIFY2(!artifact.groups.contains(QLatin1Char(',')), qPrintable(artifact.groups));
            frozen.insert(artifact.path, artifact.groups);
        }
        QCOMPARE(transferResult(env, id, run, set), QStringLiteral("success"));
        QVERIFY(env.ngPost->historyService()->flush(&error));
        const QString name = QUuid::createUuid().toString();
        int compared = 0;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            db.setDatabaseName(env.dbPath());
            QSqlQuery q(db);
            QVERIFY(db.open());
            QVERIFY(q.exec(QStringLiteral("SELECT original_path, groups_text FROM post_files "
                                          "WHERE post_id=%1")
                               .arg(id)));
            while (q.next()) {
                QVERIFY2(frozen.contains(q.value(0).toString()), qPrintable(q.value(0).toString()));
                QCOMPARE(q.value(1).toString(), frozen.value(q.value(0).toString()));
                ++compared;
            }
        }
        QSqlDatabase::removeDatabase(name);
        QCOMPARE(compared, frozen.size());
    }

    void editedGroupsOfAPreparedPostAreTheOnesPosted()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        PersistedQueueOptions options = env.post(QStringLiteral("regrouped"), true, true);
        options.job.grpList = { QStringLiteral("alt.binaries.before") };
        const qint64 id = env.submit(options);
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QVERIFY2(env.prepare(id, run, set, &error), qPrintable(error));
        QVERIFY(env.queue->engineRecordPrepared(id, env.queue->find(id)->artifacts));
        // Its groups edited once prepared: the set is kept, its drawing forgotten.
        PersistedQueueOptions edited = env.queue->find(id)->options;
        edited.job.grpList = { QStringLiteral("alt.binaries.after") };
        QVERIFY(env.queue->edit(id, edited, env.queue->view()).ok());
        QCOMPARE(env.queue->find(id)->artifacts.id, set);
        for (const auto &artifact : env.set(set).artifacts)
            QVERIFY2(artifact.groups.isEmpty(), qPrintable(artifact.groups));
        env.renewExecutor(); // a job of the edited options
        QCOMPARE(transferResult(env, id, run, set), QStringLiteral("success"));
        QVERIFY(env.ngPost->historyService()->flush(&error));
        const QString name = QUuid::createUuid().toString();
        QStringList groups;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            db.setDatabaseName(env.dbPath());
            QSqlQuery q(db);
            QVERIFY(db.open());
            QVERIFY(q.exec(
                QStringLiteral("SELECT groups_text FROM post_files WHERE post_id=%1").arg(id)));
            while (q.next())
                groups << q.value(0).toString();
        }
        QSqlDatabase::removeDatabase(name);
        QVERIFY(!groups.isEmpty());
        for (const QString &posted : std::as_const(groups))
            QCOMPARE(posted, QStringLiteral("alt.binaries.after"));
    }

    void archivesAndSourcesGoOnlyOnceTheirToolIsProvenStopped()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        PersistedQueueOptions options = env.post(QStringLiteral("cleaned"), true, true);
        options.job.delFilesAfterPost = true; // --rm_posted
        const qint64 id = env.submit(options);
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        QVERIFY2(env.prepare(id, run, set, &error), qPrintable(error));
        QSignalSpy finished(env.executor.get(), &QueueExecutor::transferFinished);
        QSignalSpy finalized(env.executor.get(), &QueueExecutor::finalized);
        env.executor->activate(id, run, set);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 20000);
        env.executor->finalize(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 1, 10000);
        env.executor->completeLocalWork(id, run);
        QTRY_VERIFY(!env.executor->runtime(id));
        QVERIFY(env.liveRoles(id).contains(QStringLiteral("workspace")));
#ifdef PROVEN_SUPERVISION
        QTRY_VERIFY(!QDir(env.archiveDir(QStringLiteral("cleaned"))).exists());
        QVERIFY(!QFileInfo::exists(env.source(QStringLiteral("cleaned")))); // posted, then gone
        // Its folder gone, the set is discarded and its folder's reservation goes too.
        QTRY_COMPARE(env.set(set).state, QStringLiteral("discarded"));
        QVERIFY(!env.liveRoles(id).contains(QStringLiteral("workspace")));
#else
        // Only "exited": nothing proves no descendant still uses them.
        QTest::qWait(500);
        QVERIFY(QDir(env.archiveDir(QStringLiteral("cleaned"))).exists());
        QVERIFY(QFileInfo::exists(env.source(QStringLiteral("cleaned"))));
        QVERIFY(env.liveRoles(id).contains(QStringLiteral("workspace"))); // kept with its set
#endif
    }

    void onlyWhatWasQueuedAndIsUnchangedIsDeleted()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("sources go only once their tool is proven stopped");
#else
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const QString show = env.root + QStringLiteral("/show");
        const QString b = show + QStringLiteral("/sub/b.bin");
        postAndDeleteShow(env, show, [&] {
            // A file added: never listed. A file replaced by another of the same
            // size and time (the old one kept aside, so its number is not reused).
            QVERIFY(writeFile(show + QStringLiteral("/added.bin"), "new"));
            const QDateTime mtime = QFileInfo(b).lastModified();
            QVERIFY(QFile::rename(b, env.root + QStringLiteral("/b.old")));
            QVERIFY(writeFile(b, QByteArray(4000, 'x'), mtime));
        });
        if (QTest::currentTestFailed())
            return;
        QVERIFY(!QFileInfo::exists(show + QStringLiteral("/a.bin")));
        QVERIFY(!QFileInfo::exists(show + QStringLiteral("/sub/c.bin")));
        QVERIFY(QFileInfo::exists(show + QStringLiteral("/added.bin")));
        QVERIFY(QFileInfo::exists(b));
        QVERIFY(QFileInfo(show + QStringLiteral("/sub")).isDir()); // not empty: kept
#endif
    }

    void nothingUnderAFolderReplacedByALinkIsDeleted()
    {
#if !defined(PROVEN_SUPERVISION) || defined(Q_OS_WIN)
        QSKIP("needs proven supervision and links the test runners may create");
#else
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const QString show = env.root + QStringLiteral("/show");
        const QString elsewhere = env.root + QStringLiteral("/elsewhere");
        postAndDeleteShow(env, show, [&] {
            // The very same files, reached now through a link: still not theirs to delete.
            QVERIFY(QDir().rename(show + QStringLiteral("/sub"), elsewhere));
            QVERIFY(QFile::link(elsewhere, show + QStringLiteral("/sub")));
        });
        if (QTest::currentTestFailed())
            return;
        QVERIFY(!QFileInfo::exists(show + QStringLiteral("/a.bin")));
        QVERIFY(QFileInfo::exists(elsewhere + QStringLiteral("/b.bin")));
        QVERIFY(QFileInfo::exists(elsewhere + QStringLiteral("/c.bin")));
        QVERIFY(QFileInfo(show + QStringLiteral("/sub")).isSymLink());
#endif
    }

    void aPostQueuedWithoutAnInventoryKeepsItsSources()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("sources go only once their tool is proven stopped");
#else
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const QString show = env.root + QStringLiteral("/show");
        postAndDeleteShow(env, show, [&] {
            // Queued by an ngPost that recorded nothing of what it would delete.
            const QString name = QUuid::createUuid().toString();
            {
                QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
                db.setDatabaseName(env.dbPath());
                QVERIFY(db.open());
                QSqlQuery q(db);
                QVERIFY(q.exec(QStringLiteral("DELETE FROM post_source_inventory")));
                QVERIFY(q.numRowsAffected() > 0);
            }
            QSqlDatabase::removeDatabase(name);
        });
        if (QTest::currentTestFailed())
            return;
        QVERIFY(QFileInfo::exists(show + QStringLiteral("/a.bin")));
        QVERIFY(QFileInfo::exists(show + QStringLiteral("/sub/c.bin")));
#endif
    }

    void aWholePostedFolderGoesBottomUp()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("sources go only once their tool is proven stopped");
#else
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const QString show = env.root + QStringLiteral("/show");
        postAndDeleteShow(env, show, [] {});
        if (QTest::currentTestFailed())
            return;
        QVERIFY(!QFileInfo::exists(show));
#endif
    }

    void preparedFilesThatCannotBeMadeDurableAreNeverPosted_data()
    {
        QTest::addColumn<bool>("keepRar");
        QTest::newRow("archives deleted") << false;
        QTest::newRow("archives kept") << true;
    }

    void preparedFilesThatCannotBeMadeDurableAreNeverPosted()
    {
        QFETCH(bool, keepRar);
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        PersistedQueueOptions options = env.post(QStringLiteral("undurable"), true);
        options.job.keepRar = keepRar;
        const qint64 id = env.submit(options);
        const QString run = env.queue->find(id)->runId;
        const QString set = env.beginSet(id);
        // What the tool wrote cannot be flushed: the manifest is never recorded.
        qputenv("NGPOST_TEST_FAIL_PREPARED_SYNC", "1");
        const auto unset = qScopeGuard([] { qunsetenv("NGPOST_TEST_FAIL_PREPARED_SYNC"); });
        QVERIFY(!env.prepare(id, run, set, &error));
        QVERIFY2(error.contains(QStringLiteral("could not be made durable")), qPrintable(error));
        QVERIFY(env.set(set).state != QStringLiteral("verified"));
        QVERIFY(env.set(set).artifacts.isEmpty());
        QTest::qWait(300);
        QCOMPARE(env.mock.receivedArticles().size(), 0);
#ifdef PROVEN_SUPERVISION
        // Its tool proven stopped: its archives go, unless keepRar keeps them.
        QTRY_VERIFY(!env.executor->runtime(id));
        if (keepRar)
            QVERIFY(QDir(env.archiveDir(QStringLiteral("undurable"))).exists());
        else
            QTRY_VERIFY(!QDir(env.archiveDir(QStringLiteral("undurable"))).exists());
#else
        // Nothing proves its tool gone: everything stays.
        QVERIFY(QDir(env.archiveDir(QStringLiteral("undurable"))).exists());
#endif
    }

    void aCrashedPreparationGoesBackOnlyOnItsRecordedProof_data()
    {
        QTest::addColumn<bool>("keepRar");
        QTest::newRow("archives deleted") << false;
        QTest::newRow("archives kept") << true;
    }

    void aCrashedPreparationGoesBackOnlyOnItsRecordedProof()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("nothing proves the stop of a tool here (lot C5.12b)");
#else
        QFETCH(bool, keepRar);
        MockNntpServer mock;
        QVERIFY(mock.start());
        QTemporaryDir facts;
        const QJsonObject known = crashController(keepRar ? QStringLiteral("prep-keep")
                                                          : QStringLiteral("prep"),
                                                  facts.path(),
                                                  mock.port());
        QVERIFY(!known.isEmpty());
        const QString root = known.value(QStringLiteral("root")).toString();
        const auto removeRoot = qScopeGuard([&root] { QDir(root).removeRecursively(); });
        const qint64 post = known.value(QStringLiteral("post")).toInteger();
        const QString setId = known.value(QStringLiteral("set")).toString();
        const QString source = known.value(QStringLiteral("source")).toString();
        // Reopened for the session that crashed, as its claim will (lot C6).
        PostHistoryStore store(known.value(QStringLiteral("db")).toString(), false);
        store.setOwnerId(known.value(QStringLiteral("owner")).toString());
        QString error;
        const auto set = store.artifactSet(setId, &error);
        QVERIFY2(set, qPrintable(error));
        QCOMPARE(set->state, QStringLiteral("preparing"));
        QCOMPARE(set->toolState, QStringLiteral("running"));
        const auto moves = store.unsettledSourceMoves(post, &error);
        QVERIFY(!moves.isEmpty());
        for (const PostHistoryStore::SourceMove &move : moves)
            QCOMPARE(move.state, QStringLiteral("moved"));
        QVERIFY(!QFileInfo::exists(source));
        // The lifeline ended: its supervisor stopped the whole tree and proved it.
        const qint64 descendant = readPid(facts.filePath(QStringLiteral("descendant.pid")));
        QVERIFY(descendant > 0);
        QTRY_COMPARE_WITH_TIMEOUT(ExternalToolProcess::proofState(set->toolIdentityJson),
                                  ExternalToolProcess::State::StoppedVerified,
                                  20000);
        QTRY_VERIFY(!alive(descendant));
        // Proven on disk, not yet in the history: nothing goes back nor away.
        QCOMPARE(sourcemoves::settle(store, post, &error).restored, 0);
        QVERIFY(!QFileInfo::exists(source));
        QVERIFY(QDir(set->plan.archiveDir).exists());
        // Read back for that very supervision, and recorded, once.
        QCOMPARE(toolproofs::settle(store, post, &error).proven, 1);
        QCOMPARE(store.artifactSet(setId)->toolState, QStringLiteral("stopped_verified"));
        QCOMPARE(toolproofs::settle(store, post, &error).proven, 0);
        // Then its sources come back, once.
        QCOMPARE(sourcemoves::settle(store, post, &error).restored, static_cast<int>(moves.size()));
        QVERIFY(QFileInfo::exists(source));
        QCOMPARE(sourcemoves::settle(store, post, &error).restored, 0);
        QVERIFY(store.unsettledSourceMoves(post).isEmpty());
        // Its folder goes only as proven ours, and as keepRar says.
        const auto workspace = PreparationWorkspace::plan(set->plan.root,
                                                          post,
                                                          set->plan.generation);
        QVERIFY(workspace);
        QCOMPARE(workspace->verify(setId, set->markerIdentityJson),
                 PreparationWorkspace::Status::Ours);
        if (keepRar) {
            QVERIFY(!workspace->removeArchives(setId, set->markerIdentityJson, true, &error));
            QVERIFY(QDir(set->plan.archiveDir).exists());
        } else {
            QVERIFY2(workspace->removeArchives(setId, set->markerIdentityJson, false, &error),
                     qPrintable(error));
            QVERIFY(!QDir(workspace->setDir).exists());
            QVERIFY2(store.discardArtifactSet(post, setId, &error), qPrintable(error));
        }
#endif
    }

    void aClaimedCrashedPreparationIsRecovered_data()
    {
        QTest::addColumn<bool>("keepRar");
        QTest::newRow("archives deleted") << false;
        QTest::newRow("archives kept") << true;
    }

    void aClaimedCrashedPreparationIsRecovered()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("nothing proves the stop of a tool here (lot C5.12b)");
#else
        QFETCH(bool, keepRar);
        MockNntpServer mock;
        QVERIFY(mock.start());
        QTemporaryDir facts;
        const QJsonObject known = crashController(keepRar ? QStringLiteral("prep-keep")
                                                          : QStringLiteral("prep"),
                                                  facts.path(),
                                                  mock.port());
        QVERIFY(!known.isEmpty());
        const QString root = known.value(QStringLiteral("root")).toString();
        const auto removeRoot = qScopeGuard([&root] { QDir(root).removeRecursively(); });
        const qint64 post = known.value(QStringLiteral("post")).toInteger();
        const QString setId = known.value(QStringLiteral("set")).toString();
        const QString source = known.value(QStringLiteral("source")).toString();
        // Another ngPost starts on that history: the crashed session's lot is its.
        Claimant next(known.value(QStringLiteral("db")).toString());
        QVERIFY2(next.error.isEmpty(), qPrintable(next.error));
        QCOMPARE(next.claimed.entries, 1);
        QVERIFY(!QFileInfo::exists(source));
        // Asked until the supervisor's proof is recorded: then its sources come back.
        auto out = next.recoverUntil(post, [](const auto &o) { return o.proofsRecorded > 0; });
        QCOMPARE(out.proofsRecorded, 1);
        QVERIFY(out.sourcesRestored > 0);
        QVERIFY2(out.done(), qPrintable(out.blocked.join(QLatin1Char(','))));
        QVERIFY(QFileInfo::exists(source));
        // The set its queued entry stands on stays for that entry (lot C6.4)...
        const auto set = next.store.artifactSet(setId);
        QVERIFY(set && set->state != QStringLiteral("discarded"));
        QVERIFY(QDir(set->plan.archiveDir).exists());
        // ...until the entry lets it go: then cleaned as keepRar says, and the
        // post, with nothing left to recover, is nobody's again.
        HistoryQueueStore adapter(&next.store);
        PostQueue queue(&adapter, QStringLiteral("queue-R"));
        QVERIFY(queue.load());
        // (C6.4's decision for a preparation a crash cut: here, it fails and leaves.)
        QVERIFY(queue.engineFailPreparation(post, PrepStep::Compress, QStringLiteral("crashed")));
        // Its set still to go keeps it this session's (review 66d.5): never
        // nobody's for another session to claim; kept by keepRar, let go.
        QCOMPARE(next.store.claimOwnerlessPosts(next.self->ownerId()), 0);
        if (!keepRar) {
            out = preparationrecovery::recover(next.store, post);
            QVERIFY2(out.done(), qPrintable(out.blocked.join(QLatin1Char(','))));
            QCOMPARE(out.setsCleaned, 1);
            QVERIFY(out.released);
            QVERIFY(!QDir(set->plan.archiveDir).exists());
        } else {
            QVERIFY(QDir(set->plan.archiveDir).exists()); // keepRar keeps them
        }
        // Asked again: nothing more to do.
        out = preparationrecovery::recover(next.store, post);
        QCOMPARE(out.proofsRecorded + out.sourcesRestored + out.setsCleaned, 0);
#endif
    }

    void aRecoveryTouchesNothingWhileItsProofCannotBeRecorded()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("nothing proves the stop of a tool here (lot C5.12b)");
#else
        MockNntpServer mock;
        QVERIFY(mock.start());
        QTemporaryDir facts;
        const QJsonObject known = crashController(QStringLiteral("prep"),
                                                  facts.path(),
                                                  mock.port());
        QVERIFY(!known.isEmpty());
        const QString root = known.value(QStringLiteral("root")).toString();
        const auto removeRoot = qScopeGuard([&root] { QDir(root).removeRecursively(); });
        const qint64 post = known.value(QStringLiteral("post")).toInteger();
        const QString source = known.value(QStringLiteral("source")).toString();
        const QString db = known.value(QStringLiteral("db")).toString();
        QVERIFY(refuseToolStates(db, QStringLiteral("stopped_verified")));
        Claimant next(db);
        QVERIFY2(next.error.isEmpty(), qPrintable(next.error));
        // Proven on disk, refused by the history: said, and nothing comes back.
        auto out = next.recoverUntil(post, [](const auto &o) {
            return o.blocked.contains(QStringLiteral("store_failed"));
        });
        QVERIFY(out.blocked.contains(QStringLiteral("store_failed")));
        QCOMPARE(out.sourcesRestored, 0);
        QVERIFY(!QFileInfo::exists(source));
        // The history holds it again: asked again, all of it.
        const QString name = QUuid::createUuid().toString();
        {
            QSqlDatabase lift = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            lift.setDatabaseName(db);
            QVERIFY(lift.open());
            QSqlQuery q(lift);
            QVERIFY(q.exec(QStringLiteral("DROP TRIGGER refuse_tool_states")));
        }
        QSqlDatabase::removeDatabase(name);
        out = preparationrecovery::recover(next.store, post);
        QCOMPARE(out.proofsRecorded, 1);
        QVERIFY2(out.done(), qPrintable(out.blocked.join(QLatin1Char(','))));
        QVERIFY(QFileInfo::exists(source));
#endif
    }

    void aSourceInTheWayIsNeverOverwrittenByRecovery()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("nothing proves the stop of a tool here (lot C5.12b)");
#else
        MockNntpServer mock;
        QVERIFY(mock.start());
        QTemporaryDir facts;
        const QJsonObject known = crashController(QStringLiteral("prep"),
                                                  facts.path(),
                                                  mock.port());
        QVERIFY(!known.isEmpty());
        const QString root = known.value(QStringLiteral("root")).toString();
        const auto removeRoot = qScopeGuard([&root] { QDir(root).removeRecursively(); });
        const qint64 post = known.value(QStringLiteral("post")).toInteger();
        const QString source = known.value(QStringLiteral("source")).toString();
        // Something else took the source's name meanwhile.
        QVERIFY(writeFile(source, "someone else's"));
        Claimant next(known.value(QStringLiteral("db")).toString());
        QVERIFY2(next.error.isEmpty(), qPrintable(next.error));
        const auto out = next.recoverUntil(post,
                                           [](const auto &o) { return o.proofsRecorded > 0; });
        QCOMPARE(out.proofsRecorded, 1);
        QVERIFY(out.blocked.contains(QStringLiteral("source_blocked")));
        QCOMPARE(out.sourcesRestored, 0);
        QFile there(source);
        QVERIFY(there.open(QIODevice::ReadOnly));
        QCOMPARE(there.readAll(), QByteArray("someone else's")); // never overwritten
        QVERIFY(!out.released); // something is left to recover: it stays this session's
#endif
    }

    void aToolNothingProvesStoppedKeepsItsPostToRecover_data()
    {
        QTest::addColumn<QString>("toolState");
        QTest::addColumn<QString>("blocked");
        QTest::addColumn<QString>("kept");
        // Ended on its own where no stop is proven (macOS): nothing to wait for,
        // nothing ever cleaned, the post kept with its files.
        QTest::newRow("exited, as where no stop is proven")
            << QStringLiteral("exited") << QString() << QStringLiteral("tool_exited");
        QTest::newRow("running, its supervision never recorded")
            << QStringLiteral("running") << QStringLiteral("tool_unproven") << QString();
    }

    void aToolNothingProvesStoppedKeepsItsPostToRecover()
    {
        QFETCH(QString, toolState);
        QFETCH(QString, blocked);
        QFETCH(QString, kept);
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("unproven"), true));
        const QString set = env.beginSet(id);
        QVERIFY(!set.isEmpty());
        // Left so by a session gone: no proof can ever be read for it.
        QVERIFY(execSql(env.dbPath(),
                        QStringLiteral("UPDATE post_artifact_sets SET tool_state=?, "
                                       "tool_identity_json=NULL WHERE artifact_set_id=?"),
                        { toolState, set }));
        PostHistoryStore store(env.dbPath(), false);
        store.setOwnerId(QStringLiteral("owner-test"));
        const auto out = preparationrecovery::recover(store, id);
        if (blocked.isEmpty())
            QVERIFY2(out.blocked.isEmpty(), qPrintable(out.blocked.join(QLatin1Char(','))));
        else
            QVERIFY2(out.blocked.contains(blocked), qPrintable(out.blocked.join(QLatin1Char(','))));
        QCOMPARE(out.kept.contains(QStringLiteral("tool_exited")), !kept.isEmpty());
        QCOMPARE(out.done(), blocked.isEmpty());
        QCOMPARE(out.setsCleaned, 0);
        QVERIFY(!out.released); // its files stay this session's
    }

    void aResumeNeedsOnlyTheFilesItStillPosts()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("partial")));
        QVERIFY(env.queue->engineActivate(id));
        // Its manifest: one file posted in full and gone since, one with an
        // article still to post.
        const QString gone = env.root + QStringLiteral("/gone.bin");
        const QString left = env.root + QStringLiteral("/left.bin");
        // Two articles of 16384 bytes, as its recipe cuts them.
        QVERIFY(writeFile(left, QByteArray(20000, 'l')));
        const qint64 mtime = QFileInfo(left).lastModified().toSecsSinceEpoch();
        const QString db = env.dbPath();
        QVERIFY(execSql(db,
                        QStringLiteral("INSERT INTO post_files(post_id, ordinal, original_path, "
                                       "size_bytes, mtime_epoch, total_articles, status) VALUES(?, "
                                       "1, ?, 10, 1, 1, 'posted'), (?, 2, ?, 20000, ?, 2, "
                                       "'posting')"),
                        { id, gone, id, left, mtime }));
        QVERIFY(execSql(db,
                        QStringLiteral("INSERT INTO post_articles(file_id, part, status, msg_id) "
                                       "SELECT id, 1, 'posted', 'p' || ordinal || '@x' FROM "
                                       "post_files WHERE post_id=?"),
                        { id }));
        QVERIFY(execSql(db,
                        QStringLiteral("INSERT INTO post_info(post_id, transfer_manifest_complete, "
                                       "transfer_manifest_files) VALUES(?, 1, 2) ON CONFLICT("
                                       "post_id) DO UPDATE SET transfer_manifest_complete=1, "
                                       "transfer_manifest_files=2"),
                        { id }));
        PostHistoryStore store(db, false);
        store.setOwnerId(QStringLiteral("owner-test"));
        auto report = queuerestore::restore(*env.queue, store, id);
        QVERIFY2(report.error.isEmpty(), qPrintable(report.error));
        QCOMPARE(report.step, RestoreStep::Resume);
        // What it still posts from gone: it waits, blocked.
        QVERIFY(QFile::remove(left));
        report = queuerestore::restore(*env.queue, store, id);
        QVERIFY2(report.error.isEmpty(), qPrintable(report.error));
        QCOMPARE(report.step, RestoreStep::Block);
        QCOMPARE(report.reason, QStringLiteral("sources_changed"));
        // Back, and revalidated: the restoration replayed, it resumes.
        QVERIFY(writeFile(left, QByteArray(20000, 'l'), QDateTime::fromSecsSinceEpoch(mtime)));
        env.queue->setRestoreFunction([&env, &store](qint64 post) {
            return queuerestore::restore(*env.queue, store, post).error.isEmpty();
        });
        QVERIFY(env.queue->revalidate(id, env.queue->view()).ok());
        QVERIFY(!env.queue->find(id)->blocked.isBlocked());
        QVERIFY(env.queue->find(id)->transferManifestEngaged);
    }

    void aResumeWhoseManifestWentShortIsNeverPosted()
    {
        Env env;
        env.runtimesAsNgPost = true;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("shortened")));
        QVERIFY(env.queue->engineActivate(id));
        // Two files engaged, the first one posted in full, the second with an
        // article left.
        const QString first = env.root + QStringLiteral("/first.bin");
        const QString second = env.root + QStringLiteral("/second.bin");
        QVERIFY(writeFile(first, QByteArray(10, 'f')));
        QVERIFY(writeFile(second, QByteArray(20000, 's')));
        const QString db = env.dbPath();
        QVERIFY(execSql(db,
                        QStringLiteral("INSERT INTO post_files(post_id, ordinal, original_path, "
                                       "size_bytes, mtime_epoch, total_articles, status) VALUES(?, "
                                       "1, ?, 10, 0, 1, 'posted'), (?, 2, ?, 20000, 0, 2, "
                                       "'posting')"),
                        { id, first, id, second }));
        QVERIFY(execSql(db,
                        QStringLiteral("INSERT INTO post_articles(file_id, part, status, msg_id) "
                                       "SELECT id, 1, 'posted', 'p' || ordinal || '@x' FROM "
                                       "post_files WHERE post_id=?"),
                        { id }));
        QVERIFY(execSql(db,
                        QStringLiteral("INSERT INTO post_info(post_id, transfer_manifest_complete, "
                                       "transfer_manifest_files) VALUES(?, 1, 2) ON CONFLICT("
                                       "post_id) DO UPDATE SET transfer_manifest_complete=1, "
                                       "transfer_manifest_files=2"),
                        { id }));
        PostHistoryStore store(db, false);
        store.setOwnerId(QStringLiteral("owner-test"));
        QCOMPARE(queuerestore::restore(*env.queue, store, id).step, RestoreStep::Resume);
        // Its first file gone from the history since: nothing is posted.
        QVERIFY(execSql(db,
                        QStringLiteral("DELETE FROM post_articles WHERE file_id IN (SELECT id FROM "
                                       "post_files WHERE post_id=? AND ordinal=1)"),
                        { id }));
        QVERIFY(execSql(db,
                        QStringLiteral("DELETE FROM post_files WHERE post_id=? AND ordinal=1"),
                        { id }));
        const qsizetype before = env.mock.receivedArticles().size();
        QVERIFY(env.queue->engineActivate(id));
        QSignalSpy finished(env.executor.get(), &QueueExecutor::transferFinished);
        env.executor->activate(id, env.queue->find(id)->runId, {});
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 10000);
        QTest::qWait(300);
        QCOMPARE(env.mock.receivedArticles().size(), before);
        QVERIFY(!finished.at(0).at(2).value<AttemptResult>().storeFailed);
    }

    void aResumeWhoseHistoryCannotBeReadIsKept()
    {
        Env env;
        env.runtimesAsNgPost = true;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("unreadable")));
        QVERIFY(env.queue->engineActivate(id));
        const QString only = env.root + QStringLiteral("/only.bin");
        QVERIFY(writeFile(only, QByteArray(20000, 'o')));
        const QString db = env.dbPath();
        QVERIFY(execSql(db,
                        QStringLiteral("INSERT INTO post_files(post_id, ordinal, original_path, "
                                       "size_bytes, mtime_epoch, total_articles, status) VALUES(?, "
                                       "1, ?, 20000, 0, 2, 'posting')"),
                        { id, only }));
        QVERIFY(execSql(db,
                        QStringLiteral("INSERT INTO post_articles(file_id, part, status, msg_id) "
                                       "SELECT id, 1, 'posted', 'u1@x' FROM post_files WHERE "
                                       "post_id=?"),
                        { id }));
        QVERIFY(execSql(db,
                        QStringLiteral("INSERT INTO post_info(post_id, transfer_manifest_complete, "
                                       "transfer_manifest_files) VALUES(?, 1, 1) ON CONFLICT("
                                       "post_id) DO UPDATE SET transfer_manifest_complete=1, "
                                       "transfer_manifest_files=1"),
                        { id }));
        PostHistoryStore store(db, false);
        store.setOwnerId(QStringLiteral("owner-test"));
        QCOMPARE(queuerestore::restore(*env.queue, store, id).step, RestoreStep::Resume);
        // Its articles can no longer be read when it is to start: nothing is
        // sent, and the attempt is kept for the history to come back.
        QVERIFY(execSql(db, QStringLiteral("ALTER TABLE post_articles RENAME TO real_articles")));
        QVERIFY(execSql(db,
                        QStringLiteral("CREATE VIEW post_articles AS SELECT file_id, part, "
                                       "abs(-9223372036854775808) AS pos, bytes, body_bytes, "
                                       "status, msg_id, error, updated_at FROM real_articles")));
        const qsizetype before = env.mock.receivedArticles().size();
        QVERIFY(env.queue->engineActivate(id));
        QSignalSpy finished(env.executor.get(), &QueueExecutor::transferFinished);
        env.executor->activate(id, env.queue->find(id)->runId, {});
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 10000);
        const auto attempt = finished.at(0).at(2).value<AttemptResult>();
        QVERIFY(attempt.storeFailed);
        QVERIFY(!attempt.transferred);
        QTest::qWait(300);
        QCOMPARE(env.mock.receivedArticles().size(), before);
    }

    void aSourceGoneSinceItWasQueuedIsNeverPreparedFrom()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("vanished"), true));
        PostHistoryStore store(env.dbPath(), false);
        store.setOwnerId(QStringLiteral("owner-test"));
        QCOMPARE(queuerestore::restore(*env.queue, store, id).step, RestoreStep::Keep);
        QVERIFY(QFile::remove(env.source(QStringLiteral("vanished"))));
        const auto report = queuerestore::restore(*env.queue, store, id);
        QVERIFY2(report.error.isEmpty(), qPrintable(report.error));
        QCOMPARE(report.step, RestoreStep::Block);
        QCOMPARE(report.reason, QStringLiteral("sources_changed"));
    }

    void aFolderChangedSinceItWasQueuedIsNeverPreparedFrom()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const QString folder = env.root + QStringLiteral("/show");
        QVERIFY(QDir().mkpath(folder));
        const QString episode = folder + QStringLiteral("/e01.mkv");
        const QDateTime before = QDateTime::currentDateTimeUtc().addSecs(-3600);
        QVERIFY(writeFile(episode, "first cut", before));
#ifndef Q_OS_WIN
        // A link in it, never listed: no change for all that.
        QVERIFY(QFile::link(episode, folder + QStringLiteral("/latest.mkv")));
#endif
        PersistedQueueOptions options = env.post(QStringLiteral("show"), true);
        options.job.files = { QFileInfo(folder) };
        options.job.inputPaths = { folder };
        PersistedSource source;
        source.path = folder;
        source.isDir = true;
        source.sizeBytes = 4096 + 9;
        options.sources = { source };
        const qint64 id = env.submit(options);
        QVERIFY(id > 0);
        PostHistoryStore store(env.dbPath(), false);
        store.setOwnerId(QStringLiteral("owner-test"));
        QCOMPARE(queuerestore::restore(*env.queue, store, id).step, RestoreStep::Keep);
        // Rewritten since, the same size: its inventory tells.
        QVERIFY(writeFile(episode, "other cut", before.addSecs(60)));
        const auto report = queuerestore::restore(*env.queue, store, id);
        QVERIFY2(report.error.isEmpty(), qPrintable(report.error));
        QCOMPARE(report.step, RestoreStep::Block);
        QCOMPARE(report.reason, QStringLiteral("sources_changed"));
    }

    void aCrashedPreparationTakenUpAgainIsPreparedAnew()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("nothing proves the stop of a tool here (lot C5.12b)");
#else
        MockNntpServer mock;
        QVERIFY(mock.start());
        QTemporaryDir facts;
        const QJsonObject known = crashController(QStringLiteral("prep"),
                                                  facts.path(),
                                                  mock.port());
        QVERIFY(!known.isEmpty());
        const QString root = known.value(QStringLiteral("root")).toString();
        const auto removeRoot = qScopeGuard([&root] { QDir(root).removeRecursively(); });
        const qint64 post = known.value(QStringLiteral("post")).toInteger();
        const QString setId = known.value(QStringLiteral("set")).toString();
        const QString source = known.value(QStringLiteral("source")).toString();
        const QString db = known.value(QStringLiteral("db")).toString();
        Claimant next(db);
        QVERIFY2(next.error.isEmpty(), qPrintable(next.error));
        HistoryQueueStore adapter(&next.store);
        PostQueue queue(&adapter, QStringLiteral("queue-R"));
        QVERIFY(queue.load());
        // Its generated password, never kept by the history, is drawn again.
        const auto reroll = [](PersistedQueueOptions &o) {
            o.job.rarPass = QStringLiteral("drawn-again");
        };
        queue.setRerollFunction(reroll);
        const QString cut = queue.find(post)->runId;
        const QString folder = next.store.artifactSet(setId)->plan.archiveDir;
        // Something not provably its own in its old folder: let go of, the
        // set is not settled, and the entry never runs meanwhile.
        const auto old = next.store.artifactSet(setId);
        const auto oldPlaces = PreparationWorkspace::plan(old->plan.root,
                                                          post,
                                                          old->plan.generation);
        QVERIFY(oldPlaces);
        const QString stranger = oldPlaces->setDir + QStringLiteral("/stranger.bin");
        QVERIFY(writeFile(stranger, "not ours"));
        auto report = restoreUntilSettled(queue,
                                          next.store,
                                          post,
                                          {},
                                          [](const queuerestore::EntryReport &r) {
            return r.recovery.contains(QStringLiteral("workspace_kept"));
        });
        QVERIFY2(report.error.isEmpty(), qPrintable(report.error));
        QCOMPARE(report.step, RestoreStep::Recover);
        QCOMPARE(queue.find(post)->lifecycle, Lifecycle::Recovering);
        QVERIFY(!queue.find(post)->isEligible());
        QVERIFY(report.recovery.contains(QStringLiteral("workspace_kept")));
        // Gone, and asked again: settled, then prepared anew.
        QVERIFY(QFile::remove(stranger));
        queue.setRestoreFunction([&queue, &next](qint64 id) {
            return queuerestore::restore(queue, next.store, id).error.isEmpty();
        });
        QVERIFY(queue.revalidate(post, queue.view()).ok());
        report = queuerestore::restore(queue, next.store, post);
        QCOMPARE(report.step, RestoreStep::Keep);
        const QueueEntry *e = queue.find(post);
        QCOMPARE(e->lifecycle, Lifecycle::Queued);
        QVERIFY(e->artifacts.isNull());
        QVERIFY(e->runId != cut);
        QCOMPARE(e->options.job.rarPass, QStringLiteral("drawn-again"));
        QVERIFY(QFileInfo::exists(source));
        QCOMPARE(
            sqlValue(db,
                     QStringLiteral("SELECT end_cause FROM post_runs WHERE run_id='%1'").arg(cut))
                .toString(),
            QStringLiteral("technical"));
        // Its old set, let go of, settled with it as keepRar says.
        QVERIFY(!QDir(folder).exists());
        QVERIFY(!QDir(oldPlaces->setDir).exists());
        QCOMPARE(sqlValue(db,
                          QStringLiteral("SELECT state FROM post_artifact_sets WHERE "
                                         "artifact_set_id='%1'")
                              .arg(setId))
                     .toString(),
                 QStringLiteral("discarded"));
        // Its next preparation is a new generation, in folders of its own.
        QCOMPARE(e->lastGeneration, 1);
        const ArtifactSetRef nextSet{ QStringLiteral("set-next"),
                                      2,
                                      e->recipeRevision,
                                      0,
                                      next.store.artifactSet(setId)->plan.root };
        QVERIFY(queue.engineBeginPreparation(post, nextSet));
        const auto places = PreparationWorkspace::plan(nextSet.root, post, 2);
        QVERIFY(places && places->archiveDir != folder);
        QString error;
        QVERIFY2(next.store.createArtifactSet({ nextSet.id,
                                                post,
                                                queue.find(post)->runId,
                                                2,
                                                nextSet.recipeRevision,
                                                places->root,
                                                places->archiveDir,
                                                places->stagingDir },
                                              &error),
                 qPrintable(error));
        // Taken up again, its new preparation cut too: ended once more, the
        // successor of the first never interrupted twice.
        const QString second = queue.find(post)->runId;
        PostQueue again(&adapter, QStringLiteral("queue-R"));
        QVERIFY(again.load());
        again.setRerollFunction(reroll);
        QCOMPARE(again.find(post)->lastGeneration, 2);
        QCOMPARE(queuerestore::restore(again, next.store, post).step, RestoreStep::Requeue);
        QVERIFY(again.find(post)->runId != second);
        QCOMPARE(sqlValue(db,
                          QStringLiteral("SELECT COUNT(*) FROM post_runs WHERE post_id=%1 AND "
                                         "end_cause='technical'")
                              .arg(post))
                     .toInt(),
                 2);
#endif
    }

    void aCrashedTransferTakenUpAgainPostsOnlyWhatIsLeft()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("nothing proves the stop of a tool here (lot C5.12b)");
#else
        MockNntpServer mock;
        QVERIFY(mock.start({ QStringLiteral("--slow-mode-ms"), QStringLiteral("400") }));
        QTemporaryDir facts;
        const QJsonObject known = crashController(QStringLiteral("transfer"),
                                                  facts.path(),
                                                  mock.port());
        QVERIFY(!known.isEmpty());
        const QString root = known.value(QStringLiteral("root")).toString();
        const auto removeRoot = qScopeGuard([&root] { QDir(root).removeRecursively(); });
        const qint64 post = known.value(QStringLiteral("post")).toInteger();
        const QString db = known.value(QStringLiteral("db")).toString();
        const int total = sqlValue(db,
                                   QStringLiteral("SELECT SUM(total_articles) FROM post_files "
                                                  "WHERE post_id=%1")
                                       .arg(post))
                              .toInt();
        const int confirmed = sqlValue(db,
                                       QStringLiteral("SELECT COUNT(*) FROM post_articles a JOIN "
                                                      "post_files f ON f.id=a.file_id WHERE "
                                                      "f.post_id=%1 AND a.status='posted'")
                                           .arg(post))
                                  .toInt();
        QVERIFY(total > confirmed);
        // Another ngPost starting on that history takes the crashed queue over.
        Env env;
        env.externalPort = mock.port();
        env.dbOverride = db;
        env.runtimesAsNgPost = true;
        env.queueId = QStringLiteral("session-next");
        env.extraConfig = QStringLiteral("HISTORY_STORE_PASSWORDS = false\n");
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        PostHistoryStore store(db, false);
        QVERIFY2(store.initialize(&error), qPrintable(error));
        store.setOwnerId(QStringLiteral("owner-test"));
        const orphanclaims::Result claimed = orphanclaims::claim(store,
                                                                 store.databaseFile(),
                                                                 env.queueId,
                                                                 Domain::Session);
        QVERIFY2(claimed.error.isEmpty(), qPrintable(claimed.error));
        QCOMPARE(claimed.entries, 1);
        QVERIFY(env.queue->load());
        const QString cut = env.queue->find(post)->runId;
        // Its secret was never kept by the history: once a transfer began, no
        // new one is drawn, the resume waits.
        auto report = restoreUntilSettled(*env.queue, store, post);
        QVERIFY2(report.error.isEmpty(), qPrintable(report.error));
        QCOMPARE(report.step, RestoreStep::Block);
        QCOMPARE(report.reason, QStringLiteral("password_required"));
        // Its cut attempt ended there and then, once.
        const QString successor = env.queue->find(post)->runId;
        QVERIFY(successor != cut);
        // Read back from what it wrote: the resume goes on, never interrupted
        // a second time.
        queuerestore::Hooks hooks;
        hooks.secret = [&store, post](const QueueEntry &, bool) {
            return secretFromItsFiles(store, post);
        };
        report = queuerestore::restore(*env.queue, store, post, hooks);
        QVERIFY2(report.error.isEmpty(), qPrintable(report.error));
        QCOMPARE(report.step, RestoreStep::Resume);
        const QueueEntry *e = env.queue->find(post);
        QVERIFY(e->transferManifestEngaged);
        QCOMPARE(e->runId, successor);
        QCOMPARE(
            sqlValue(db,
                     QStringLiteral("SELECT end_cause FROM post_runs WHERE run_id='%1'").arg(cut))
                .toString(),
            QStringLiteral("technical"));
        // Only what was not confirmed is posted again, none of those twice.
        // An article the crashed ngPost had on its way may land late: the
        // server is slow (400 ms an article), so it is let in first.
        const qsizetype before = settledCount(mock, 1000);
        QVERIFY(before >= 0);
        const QStringList confirmedIds = confirmedMessageIds(db, post);
        QVERIFY(env.queue->engineActivate(post));
        QSignalSpy finished(env.executor.get(), &QueueExecutor::transferFinished);
        env.executor->activate(post, e->runId, e->artifacts.id);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 30000);
        QCOMPARE(mock.receivedArticles().size() - before,
                 static_cast<qsizetype>(total - confirmed));
        QCOMPARE(mock.resent(confirmedIds), QStringList());
#endif
    }

    void aCrashedTransferKeepsWhatItsResumeNeeds()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("nothing proves the stop of a tool here (lot C5.12b)");
#else
        MockNntpServer mock;
        QVERIFY(mock.start({ QStringLiteral("--slow-mode-ms"), QStringLiteral("400") }));
        QTemporaryDir facts;
        const QJsonObject known = crashController(QStringLiteral("transfer"),
                                                  facts.path(),
                                                  mock.port());
        QVERIFY(!known.isEmpty());
        const QString root = known.value(QStringLiteral("root")).toString();
        const auto removeRoot = qScopeGuard([&root] { QDir(root).removeRecursively(); });
        const qint64 post = known.value(QStringLiteral("post")).toInteger();
        const QString db = known.value(QStringLiteral("db")).toString();
        const QString articles = QStringLiteral(
                                     "SELECT COUNT(*) FROM post_articles a JOIN post_files f ON "
                                     "f.id=a.file_id WHERE f.post_id=%1")
                                     .arg(post);
        const int confirmed = sqlValue(db, articles + QStringLiteral(" AND a.status='posted'"))
                                  .toInt();
        QVERIFY(confirmed > 0);
        // Its manifest, more than what was confirmed, and the Message-ID of
        // every article it recorded.
        QVERIFY(sqlValue(db,
                         QStringLiteral("SELECT SUM(total_articles) FROM post_files WHERE "
                                        "post_id=%1")
                             .arg(post))
                    .toInt()
                > confirmed);
        QCOMPARE(sqlValue(db, articles + QStringLiteral(" AND (a.msg_id IS NULL OR a.msg_id='')"))
                     .toInt(),
                 0);
        PostHistoryStore store(db, false);
        store.setOwnerId(known.value(QStringLiteral("owner")).toString());
        QString error;
        // Its archives, each still the very file the manifest recorded.
        const auto set = store.artifactSet(known.value(QStringLiteral("set")).toString(), &error);
        QVERIFY2(set, qPrintable(error));
        QCOMPARE(set->state, QStringLiteral("verified"));
        QVERIFY(!set->artifacts.isEmpty());
        for (const PostHistoryStore::ArtifactRecord &artifact : set->artifacts) {
            const auto recorded = NativeFileIdentity::fromJson(artifact.identityJson);
            const auto now = NativeFileIdentity::of(artifact.path);
            QVERIFY2(recorded && now && recorded->unchanged(*now), qPrintable(artifact.path));
        }
        // Its secret, never kept by the history, read back from what it wrote.
        QList<nzbsecret::Candidate> candidates;
        const auto headers = store.runHeaders(post, &error);
        for (const PostHistoryStore::RunHeader &header : headers)
            candidates << nzbsecret::Candidate{ header.headPath, { header.headIdentityJson } };
        QCOMPARE(nzbsecret::read(candidates).value_or(QString()), QLatin1String(kCrashSecret));
        // A resume posts again only what was not confirmed.
        ResumePlanner planner(&store);
        const ResumePlanner::Decision decision = planner.check(post, &error);
        QVERIFY2(decision.state != ResumePlanner::ResumeState::NotResumable,
                 qPrintable(decision.reason));
        QCOMPARE(decision.postedArticles, confirmed);
        QVERIFY(decision.pendingArticles + decision.unknownArticles > 0);
#endif
    }

    void aFinalizationLeftByAnEarlierSessionIsPublishedFromItsHistory()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("repaired")));
        const QString run = env.queue->find(id)->runId;
        QVERIFY(env.queue->engineActivate(id));
        QSignalSpy finished(env.executor.get(), &QueueExecutor::transferFinished);
        env.executor->activate(id, run, {});
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 20000);
        const qsizetype sent = env.mock.receivedArticles().size();
        QVERIFY(sent > 0);
        // ngPost gone before its result: the next one finds everything posted,
        // and the scratch NZB that run streamed, its password or not.
        env.renewExecutor();
        const QString scratch = sqlValue(env.dbPath(),
                                         QStringLiteral("SELECT scratch_nzb_path FROM post_runs "
                                                        "WHERE run_id='%1'")
                                             .arg(run))
                                    .toString();
        QVERIFY(!scratch.isEmpty());
        QVERIFY(QFileInfo::exists(scratch));
        QString refused;
        env.executor->setRepairFactory([&env, &refused](const QueueEntry &entry,
                                                        const JobExecutionContext &context,
                                                        QString *why) -> PostingJob * {
            if (!refused.isEmpty()) {
                *why = refused;
                return nullptr;
            }
            return env.ngPost->createRepairRuntimeForTest(entry, context, why);
        });
        PostHistoryStore store(env.dbPath(), false);
        store.setOwnerId(QStringLiteral("owner-test"));
        const auto report = queuerestore::restore(*env.queue, store, id);
        QVERIFY2(report.error.isEmpty(), qPrintable(report.error));
        QCOMPARE(report.step, RestoreStep::Finalize);
        QCOMPARE(env.queue->find(id)->lifecycle, Lifecycle::Finalizing);
        QCOMPARE(env.queue->find(id)->runId, run);
        // No runtime it can be repaired with: never taken for published.
        const QString nzb = env.root + QStringLiteral("/repaired.nzb");
        QVERIFY(!QFileInfo::exists(nzb));
        refused = QStringLiteral("its password cannot be found");
        QSignalSpy finalized(env.executor.get(), &QueueExecutor::finalized);
        env.executor->finalize(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 1, 10000);
        QVERIFY(!finalized.at(0).at(2).toBool());
        QCOMPARE(finalized.at(0).at(3).toString(), refused);
        QVERIFY(!QFileInfo::exists(nzb));
        // One confirmation of its successful run lost, its post said partial:
        // never published short of it, its destination left empty.
        refused.clear();
        const QString ofIt = QStringLiteral("SELECT id FROM post_files WHERE post_id=%1").arg(id);
        QVERIFY(execSql(env.dbPath(),
                        QStringLiteral("CREATE TABLE kept_part AS SELECT * FROM post_articles "
                                       "WHERE part=2 AND file_id IN (%1)")
                            .arg(ofIt)));
        QVERIFY(execSql(env.dbPath(),
                        QStringLiteral("DELETE FROM post_articles WHERE part=2 AND file_id IN (%1)")
                            .arg(ofIt)));
        QVERIFY(execSql(env.dbPath(),
                        QStringLiteral("UPDATE posts SET status='partial' WHERE id=?"),
                        { id }));
        env.executor->retryFinalization(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 2, 10000);
        QVERIFY(!finalized.at(1).at(2).toBool());
        QVERIFY(!QFileInfo::exists(nzb));
        QVERIFY(execSql(env.dbPath(),
                        QStringLiteral("INSERT INTO post_articles SELECT * FROM kept_part")));
        QVERIFY(execSql(env.dbPath(), QStringLiteral("DROP TABLE kept_part")));
        QVERIFY(execSql(env.dbPath(),
                        QStringLiteral("UPDATE posts SET status='success' WHERE id=?"),
                        { id }));
        // The history refusing what it is about to publish: a store failure,
        // for the queue to wait and ask again, nothing published.
        QVERIFY(execSql(env.dbPath(),
                        QStringLiteral("CREATE TRIGGER refuse_publication BEFORE UPDATE OF "
                                       "nzb_publication_json ON post_info BEGIN SELECT "
                                       "RAISE(ABORT, 'injected'); END")));
        env.executor->retryFinalization(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 3, 10000);
        QVERIFY(!finalized.at(2).at(2).toBool());
        QVERIFY2(queue::stepErrorIs(finalized.at(2).at(3).toString(), queue::kStepStoreFailed),
                 qPrintable(finalized.at(2).at(3).toString()));
        QVERIFY(!QFileInfo::exists(nzb));
        QVERIFY(execSql(env.dbPath(), QStringLiteral("DROP TRIGGER refuse_publication")));
        // Its reserved place refusing the identity of what it is about to
        // publish: nothing published, and nothing left pending in its name.
        QVERIFY(execSql(env.dbPath(),
                        QStringLiteral("CREATE TRIGGER refuse_output BEFORE UPDATE OF "
                                       "native_identity_json ON post_path_refs BEGIN SELECT "
                                       "RAISE(ABORT, 'injected'); END")));
        env.executor->retryFinalization(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 4, 10000);
        QVERIFY(!finalized.at(3).at(2).toBool());
        QVERIFY(!QFileInfo::exists(nzb));
        QCOMPARE(sqlValue(env.dbPath(),
                          QStringLiteral("SELECT COALESCE(json_extract(nzb_publication_json, "
                                         "'$.pending'), '') FROM post_info WHERE post_id=%1")
                              .arg(id))
                     .toString(),
                 QString());
        QVERIFY(execSql(env.dbPath(), QStringLiteral("DROP TRIGGER refuse_output")));
        // Repaired: F2 from the history alone, every article in its NZB, none
        // sent again.
        env.executor->retryFinalization(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 5, 10000);
        QVERIFY2(finalized.at(4).at(2).toBool(), qPrintable(finalized.at(4).at(3).toString()));
        QFile published(nzb);
        QVERIFY(published.open(QIODevice::ReadOnly));
        QCOMPARE(published.readAll().count("<segment "), sent);
        QVERIFY(!QFileInfo::exists(scratch)); // its purpose served
        // F3, then its local work: nothing is run again, nothing is sent.
        QVERIFY(env.queue->engineFinishFinalization(id, run, FinalizationStep::Kind::Complete));
        QSignalSpy local(env.executor.get(), &QueueExecutor::localWorkQueued);
        env.executor->completeLocalWork(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(local.size(), 1, 10000);
        QVERIFY(!local.at(0).at(2).toBool());
        QVERIFY(!env.executor->runtime(id));
        QCOMPARE(env.mock.receivedArticles().size(), sent);
    }

    //! @p body published at @p path as @p id's own NZB, as F2 records it.
    static bool publishAsOwn(Env &env, qint64 id, const QString &path, const QByteArray &body)
    {
        QFile::remove(path);
        if (!writeFile(path, body))
            return false;
        const auto identity = NativeFileIdentity::of(path);
        if (!identity)
            return false;
        const QJsonObject publication{ { QStringLiteral("path"), path },
                                       { QStringLiteral("identity"), identity->toJson() },
                                       { QStringLiteral("pending"), QString() } };
        return execSql(
            env.dbPath(),
            QStringLiteral("UPDATE post_info SET nzb_publication_json=? WHERE post_id=?"),
            { QString::fromUtf8(QJsonDocument(publication).toJson(QJsonDocument::Compact)), id });
    }

    void aStoppedTransferThatPublishedAnEmptyNzbStillEnds()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("empty")));
        const QString run = env.queue->find(id)->runId;
        QVERIFY(env.queue->engineActivate(id));
        // Its manifest engaged, nothing confirmed, an NZB listing no segment
        // published: a transfer stopped before its first confirmation, then
        // ngPost gone before F3.
        QVERIFY(execSql(env.dbPath(),
                        QStringLiteral("INSERT INTO post_files(post_id, ordinal, original_path, "
                                       "size_bytes, total_articles, status) VALUES(?, 1, ?, 64000, "
                                       "4, 'posting')"),
                        { id, env.root + QStringLiteral("/empty.bin") }));
        QVERIFY(execSql(env.dbPath(),
                        QStringLiteral("INSERT INTO post_info(post_id, article_size_bytes, "
                                       "transfer_manifest_complete, transfer_manifest_files) "
                                       "VALUES(?, 16384, 1, 1) ON CONFLICT(post_id) DO UPDATE SET "
                                       "article_size_bytes=16384, transfer_manifest_complete=1, "
                                       "transfer_manifest_files=1"),
                        { id }));
        const QString nzb = env.root + QStringLiteral("/empty.nzb");
        const QByteArray empty = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<nzb "
                                 "xmlns=\"http://www.newzbin.com/DTD/2003/nzb\">\n</nzb>\n";
        QVERIFY(publishAsOwn(env, id, nzb, empty));
        AttemptResult stopped;
        stopped.postId = id;
        stopped.runId = run;
        stopped.result = QStringLiteral("cancelled");
        stopped.endCause = QStringLiteral("user_stop");
        stopped.transferred = true;
        QVERIFY(env.queue->engineRecordResult(stopped));
        env.executor->setRepairFactory(
            [&env](const QueueEntry &entry, const JobExecutionContext &context, QString *why) {
            return env.ngPost->createRepairRuntimeForTest(entry, context, why);
        });
        // Consistent with its history: it ends, its NZB as it is (lot C6.5).
        QSignalSpy finalized(env.executor.get(), &QueueExecutor::finalized);
        env.executor->finalize(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 1, 10000);
        QVERIFY2(finalized.at(0).at(2).toBool(), qPrintable(finalized.at(0).at(3).toString()));
        QCOMPARE(contentsOf(nzb), empty);
        // Cut before its rename instead: only a pending identity, nothing at
        // its destination; it still ends, nothing published.
        QVERIFY(QFile::remove(nzb));
        QVERIFY(execSql(env.dbPath(),
                        QStringLiteral("UPDATE post_info SET nzb_publication_json=json_set("
                                       "nzb_publication_json, '$.pending', json_extract("
                                       "nzb_publication_json, '$.identity'), '$.identity', '') "
                                       "WHERE post_id=?"),
                        { id }));
        env.executor->retryFinalization(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 2, 10000);
        QVERIFY2(finalized.at(1).at(2).toBool(), qPrintable(finalized.at(1).at(3).toString()));
        QVERIFY(!QFileInfo::exists(nzb));
    }

    void aRepairedFinalizationNeverPublishesWhatWasNeverPosted()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        // Its password announced, never kept, never found.
        PersistedQueueOptions unsent = env.post(QStringLiteral("unsent"));
        unsent.passwordOrigin = PasswordOrigin::Declared;
        const qint64 id = env.submit(unsent);
        const QString run = env.queue->find(id)->runId;
        QVERIFY(env.queue->engineActivate(id));
        // Stopped by hand before anything was confirmed, ngPost gone since:
        // it ends all the same, with no NZB to publish.
        AttemptResult stopped;
        stopped.postId = id;
        stopped.runId = run;
        stopped.result = QStringLiteral("cancelled");
        stopped.endCause = QStringLiteral("user_stop");
        QVERIFY(env.queue->engineRecordResult(stopped));
        env.executor->setRepairFactory(
            [&env](const QueueEntry &entry, const JobExecutionContext &context, QString *why) {
            return env.ngPost->createRepairRuntimeForTest(entry, context, why);
        });
        // A file of somebody else's already where its NZB goes: left as it is.
        const QString nzb = env.root + QStringLiteral("/unsent.nzb");
        QVERIFY(writeFile(nzb, QByteArray("not ours")));
        QSignalSpy finalized(env.executor.get(), &QueueExecutor::finalized);
        env.executor->finalize(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 1, 10000);
        QVERIFY2(finalized.at(0).at(2).toBool(), qPrintable(finalized.at(0).at(3).toString()));
        QFile there(nzb);
        QVERIFY(there.open(QIODevice::ReadOnly));
        QCOMPARE(there.readAll(), QByteArray("not ours"));
        // The history unreadable: the queue is told it is a store failure.
        env.renewExecutor();
        env.executor->setRepairFactory(
            [&env](const QueueEntry &entry, const JobExecutionContext &context, QString *why) {
            return env.ngPost->createRepairRuntimeForTest(entry, context, why);
        });
        QVERIFY(execSql(env.dbPath(), QStringLiteral("ALTER TABLE post_articles RENAME TO gone")));
        QSignalSpy unread(env.executor.get(), &QueueExecutor::finalized);
        env.executor->finalize(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(unread.size(), 1, 10000);
        QVERIFY(!unread.at(0).at(2).toBool());
        QVERIFY2(queue::stepErrorIs(unread.at(0).at(3).toString(), queue::kStepStoreFailed),
                 qPrintable(unread.at(0).at(3).toString()));
        QVERIFY(execSql(env.dbPath(), QStringLiteral("ALTER TABLE gone RENAME TO post_articles")));
    }

    //! A post published by its F2, then ngPost gone before its F3: the next
    //! session's queue, read back from the history, holds it Finalizing; its
    //! password was never kept, its witnesses are gone: only its NZB has it.
    static void publishThenCut(Env &env, qint64 *id, QString *run, QByteArray *nzb)
    {
        PersistedQueueOptions options = env.post(QStringLiteral("cut"));
        options.job.declaredPassword = QStringLiteral("only-in-its-nzb");
        options.passwordOrigin = PasswordOrigin::Declared;
        *id = env.submit(options);
        *run = env.queue->find(*id)->runId;
        QVERIFY(env.queue->engineActivate(*id));
        QSignalSpy finished(env.executor.get(), &QueueExecutor::transferFinished);
        env.executor->activate(*id, *run, {});
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 20000);
        AttemptResult ended;
        ended.postId = *id;
        ended.runId = *run;
        ended.result = QStringLiteral("success");
        ended.endCause = QStringLiteral("normal");
        ended.transferred = true;
        QVERIFY(env.queue->engineRecordResult(ended));
        QSignalSpy finalized(env.executor.get(), &QueueExecutor::finalized);
        env.executor->finalize(*id, *run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 1, 10000);
        QVERIFY2(finalized.at(0).at(2).toBool(), qPrintable(finalized.at(0).at(3).toString()));
        QFile published(env.root + QStringLiteral("/cut.nzb"));
        QVERIFY(published.open(QIODevice::ReadOnly));
        *nzb = published.readAll();
        QVERIFY(nzb->contains("only-in-its-nzb"));
        // Published and confirmed: its witnesses are gone.
        const auto headers = env.ngPost->historyService()->runHeaders(*id);
        QVERIFY(!headers.isEmpty());
        for (const PostHistoryStore::RunHeader &header : headers)
            QVERIFY2(!QFileInfo::exists(header.headPath), qPrintable(header.headPath));
        env.executor.reset();
        env.queue = std::make_unique<PostQueue>(env.store.get(), env.queueId);
        QVERIFY(env.queue->load());
        env.renewExecutor();
        QCOMPARE(env.queue->find(*id)->lifecycle, Lifecycle::Finalizing);
        QVERIFY(env.queue->find(*id)->options.job.declaredPassword.isEmpty());
    }

    void aFinalizationCutAfterItsPublicationEndsWithTheSameNzb()
    {
        Env env;
        env.extraConfig = QStringLiteral("HISTORY_STORE_PASSWORDS = false\n"
                                         "NZB_POST_CMD = never-run-again\n");
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        qint64 id = 0;
        QString run;
        QByteArray nzb;
        publishThenCut(env, &id, &run, &nzb);
        if (QTest::currentTestFailed())
            return;
        const qsizetype sent = env.mock.receivedArticles().size();
        env.executor->setRepairFactory(
            [&env](const QueueEntry &entry, const JobExecutionContext &context, QString *why) {
            return env.ngPost->createRepairRuntimeForTest(entry, context, why);
        });
        PostHistoryStore store(env.dbPath(), false);
        store.setOwnerId(QStringLiteral("owner-test"));
        const auto report = queuerestore::restore(*env.queue, store, id);
        QVERIFY2(report.error.isEmpty(), qPrintable(report.error));
        QCOMPARE(report.step, RestoreStep::Finalize);
        QCOMPARE(env.queue->find(id)->runId, run);
        // Its NZB away for a moment: its password cannot be found, nothing is
        // published, and it is looked for again at the next attempt.
        const QString path = env.root + QStringLiteral("/cut.nzb");
        const QString aside = env.root + QStringLiteral("/cut.aside");
        QVERIFY(QFile::rename(path, aside));
        QSignalSpy finalized(env.executor.get(), &QueueExecutor::finalized);
        env.executor->finalize(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 1, 10000);
        QVERIFY(!finalized.at(0).at(2).toBool());
        QVERIFY(!QFileInfo::exists(path));
        QVERIFY(QFile::rename(aside, path));
        // Its own NZB, its password read back from it: published again as it was.
        env.executor->retryFinalization(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 2, 10000);
        QVERIFY2(finalized.at(1).at(2).toBool(), qPrintable(finalized.at(1).at(3).toString()));
        QCOMPARE(contentsOf(path), nzb);
        // F3, then its local work: its post command is never run again.
        QVERIFY(env.queue->engineFinishFinalization(id, run, FinalizationStep::Kind::Complete));
        QVERIFY(!env.queue->find(id));
        QSignalSpy local(env.executor.get(), &QueueExecutor::localWorkQueued);
        env.executor->completeLocalWork(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(local.size(), 1, 10000);
        QVERIFY(!local.at(0).at(2).toBool());
        QCOMPARE(env.mock.receivedArticles().size(), sent);
    }

    void aRepairedFinalizationNeverRebuildsFromAManifestCutShort()
    {
        Env env;
        env.extraConfig = QStringLiteral("HISTORY_STORE_PASSWORDS = false\n");
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        qint64 id = 0;
        QString run;
        QByteArray nzb;
        publishThenCut(env, &id, &run, &nzb);
        if (QTest::currentTestFailed())
            return;
        env.executor->setRepairFactory(
            [&env](const QueueEntry &entry, const JobExecutionContext &context, QString *why) {
            return env.ngPost->createRepairRuntimeForTest(entry, context, why);
        });
        PostHistoryStore store(env.dbPath(), false);
        store.setOwnerId(QStringLiteral("owner-test"));
        const auto report = queuerestore::restore(*env.queue, store, id);
        QVERIFY2(report.error.isEmpty(), qPrintable(report.error));
        QCOMPARE(report.step, RestoreStep::Finalize);
        // One confirmation lost since, the post said partial: its run
        // succeeded, an NZB missing that segment is never published.
        QVERIFY(execSql(env.dbPath(),
                        QStringLiteral("DELETE FROM post_articles WHERE part=2 AND file_id IN "
                                       "(SELECT id FROM post_files WHERE post_id=?)"),
                        { id }));
        QVERIFY(execSql(env.dbPath(),
                        QStringLiteral("UPDATE posts SET status='partial' WHERE id=?"),
                        { id }));
        QSignalSpy finalized(env.executor.get(), &QueueExecutor::finalized);
        env.executor->finalize(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 1, 10000);
        QVERIFY(!finalized.at(0).at(2).toBool());
        QCOMPARE(contentsOf(env.root + QStringLiteral("/cut.nzb")), nzb);
        // Its file and every confirmation gone from the history since; its
        // result, recorded, is kept. Never an NZB rebuilt from what is left,
        // nor nothing taken for done: the one published stays, the post
        // waits in the queue.
        QVERIFY(execSql(env.dbPath(),
                        QStringLiteral("DELETE FROM post_articles WHERE file_id IN (SELECT id FROM "
                                       "post_files WHERE post_id=?)"),
                        { id }));
        QVERIFY(execSql(env.dbPath(),
                        QStringLiteral("DELETE FROM post_files WHERE post_id=?"),
                        { id }));
        QVERIFY(execSql(env.dbPath(),
                        QStringLiteral("UPDATE posts SET status='success' WHERE id=?"),
                        { id }));
        env.executor->retryFinalization(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 2, 10000);
        QVERIFY(!finalized.at(1).at(2).toBool());
        QVERIFY(!queue::stepErrorIs(finalized.at(1).at(3).toString(), queue::kStepStoreFailed));
        QCOMPARE(contentsOf(env.root + QStringLiteral("/cut.nzb")), nzb);
        QVERIFY(env.queue->find(id));
        QCOMPARE(sqlValue(env.dbPath(),
                          QStringLiteral("SELECT result FROM post_runs WHERE run_id='%1'").arg(run))
                     .toString(),
                 QStringLiteral("success"));
        // The post's status says partial: its run's result, success, still
        // rules, never taken for done with nothing posted.
        QVERIFY(execSql(env.dbPath(),
                        QStringLiteral("UPDATE posts SET status='partial' WHERE id=?"),
                        { id }));
        env.executor->retryFinalization(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 3, 10000);
        QVERIFY(!finalized.at(2).at(2).toBool());
        // Its run partial, its manifest mark gone too: nothing posted and no
        // success, nothing to publish; the NZB there is never touched.
        QVERIFY(execSql(env.dbPath(),
                        QStringLiteral("UPDATE post_info SET transfer_manifest_complete=0 WHERE "
                                       "post_id=?"),
                        { id }));
        QVERIFY(execSql(env.dbPath(),
                        QStringLiteral("UPDATE post_runs SET result='partial' WHERE run_id=?"),
                        { run }));
        env.executor->retryFinalization(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 4, 10000);
        QVERIFY2(finalized.at(3).at(2).toBool(), qPrintable(finalized.at(3).at(3).toString()));
        QCOMPARE(contentsOf(env.root + QStringLiteral("/cut.nzb")), nzb);
    }

    void aFinalizationCutAfterItsF3IsOnlyRecovered()
    {
        Env env;
        env.extraConfig = QStringLiteral("HISTORY_STORE_PASSWORDS = false\n"
                                         "NZB_POST_CMD = never-run-again\n");
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        qint64 id = 0;
        QString run;
        QByteArray nzb;
        publishThenCut(env, &id, &run, &nzb);
        if (QTest::currentTestFailed())
            return;
        const qsizetype sent = env.mock.receivedArticles().size();
        // Its F3 written, ngPost gone again before its local work: the entry
        // is out of the queue, only its recovery is left, nothing run again.
        QVERIFY(env.queue->engineFinishFinalization(id, run, FinalizationStep::Kind::Complete));
        env.renewExecutor();
        PostHistoryStore store(env.dbPath(), false);
        store.setOwnerId(QStringLiteral("owner-test"));
        const preparationrecovery::Outcome recovered = preparationrecovery::recover(store, id);
        QVERIFY2(recovered.error.isEmpty(), qPrintable(recovered.error));
        QVERIFY(recovered.released);
        QCOMPARE(contentsOf(env.root + QStringLiteral("/cut.nzb")), nzb);
        QCOMPARE(env.mock.receivedArticles().size(), sent);
    }

    void aKeepAskedAsTheTransferEndsLeavesItsRuntimeForF2()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("ending")));
        const QString run = env.queue->find(id)->runId;
        QSignalSpy finished(env.executor.get(), &QueueExecutor::transferFinished);
        QSignalSpy quiesced(env.executor.get(), &QueueExecutor::quiesced);
        int finishedWhenQuiesced = -1;
        connect(env.executor.get(), &QueueExecutor::quiesced, this, [&] {
            finishedWhenQuiesced = static_cast<int>(finished.size());
        });
        // A keep asked from inside the end of its transfer (re-entrant).
        connect(env.executor.get(), &PostingJobExecutor::transferEnded, this, [&](qint64 post) {
            if (post == id)
                env.executor->interrupt(id, run, Disposition::Keep);
        });
        env.executor->activate(id, run, {});
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 20000);
        QTRY_COMPARE_WITH_TIMEOUT(quiesced.size(), 1, 5000);
        // Answered after the result, the runtime kept: F2 still publishes.
        QCOMPARE(finishedWhenQuiesced, 1);
        QVERIFY(env.executor->runtime(id));
        QSignalSpy finalized(env.executor.get(), &QueueExecutor::finalized);
        env.executor->finalize(id, run);
        QTRY_COMPARE_WITH_TIMEOUT(finalized.size(), 1, 10000);
        QVERIFY(finalized.at(0).at(2).toBool());
        QVERIFY(QFileInfo::exists(env.root + QStringLiteral("/ending.nzb")));
    }

    void anEndTheHistoryCannotHoldYetIsReportedOnceItDoes_data()
    {
        QTest::addColumn<int>("how"); //!< 0 its own end, 1 kept, 2 stopped by the user
        QTest::newRow("its own end") << 0;
        QTest::newRow("kept for a restart") << 1;
        QTest::newRow("stopped by the user") << 2;
    }

    void anEndTheHistoryCannotHoldYetIsReportedOnceItDoes()
    {
        QFETCH(int, how);
        qputenv("NGPOST_TEST_FLUSH_WAIT_MS", "300");
        const auto unset = qScopeGuard([] { qunsetenv("NGPOST_TEST_FLUSH_WAIT_MS"); });
        Env env;
        QString error;
        QVERIFY2(env.start(&error, {}, { QStringLiteral("--slow-mode-ms"), QStringLiteral("150") }),
                 qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("refused"), false, false, 200000));
        const QString run = env.queue->find(id)->runId;
        QSignalSpy started(env.executor.get(), &QueueExecutor::transferStarted);
        QSignalSpy finished(env.executor.get(), &QueueExecutor::transferFinished);
        QSignalSpy quiesced(env.executor.get(), &QueueExecutor::quiesced);
        QSignalSpy refused(env.executor.get(), &QueueExecutor::historyRefused);
        env.executor->activate(id, run, {});
        QTRY_COMPARE_WITH_TIMEOUT(started.size(), 1, 10000);
        // From now on the history refuses what is confirmed.
        const QString db = env.dbPath();
        for (const char *when : { "INSERT", "UPDATE" })
            QVERIFY(execSql(db,
                            QStringLiteral("CREATE TRIGGER refuse_posted_%1 BEFORE %1 ON "
                                           "post_articles WHEN NEW.status='posted' BEGIN SELECT "
                                           "RAISE(ABORT, 'injected'); END")
                                .arg(QLatin1String(when))));
        if (how == 0) {
            QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() >= 13, 20000);
        } else {
            QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() >= 3, 20000);
            env.executor->interrupt(id, run, how == 1 ? Disposition::Keep : Disposition::Stop);
        }
        // Its outcome waits for the history, kept, and says so; nothing is reported.
        QTRY_VERIFY_WITH_TIMEOUT(refused.size() >= 1, 10000);
        QTest::qWait(1500);
        QCOMPARE(finished.size() + quiesced.size(), 0);
        QVERIFY(env.executor->runtime(id));
        for (const char *when : { "INSERT", "UPDATE" })
            QVERIFY(
                execSql(db,
                        QStringLiteral("DROP TRIGGER refuse_posted_%1").arg(QLatin1String(when))));
        // The history holds them again: the outcome reported as it was decided.
        if (how == 1) {
            QTRY_COMPARE_WITH_TIMEOUT(quiesced.size(), 1, 10000);
            QVERIFY(quiesced.at(0).at(2).toBool());
            QCOMPARE(finished.size(), 0);
            return;
        }
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 10000);
        const auto attempt = finished.at(0).at(2).value<AttemptResult>();
        QVERIFY(!attempt.storeFailed);
        if (how == 2) {
            QCOMPARE(attempt.endCause, QStringLiteral("user_stop"));
            return;
        }
        QCOMPARE(attempt.result, QStringLiteral("success"));
        QCOMPARE(sqlValue(db,
                          QStringLiteral(
                              "SELECT COUNT(*) FROM post_articles a JOIN post_files f ON "
                              "f.id=a.file_id WHERE f.post_id=%1 AND a.status<>'posted'")
                              .arg(id))
                     .toInt(),
                 0);
        // Recovered in full: no error is left for its exit code.
        QCOMPARE(env.ngPost->errCode(), 0);
    }

    void aRetriedFlushNeverHoldsTheHistoryWorker()
    {
        qputenv("NGPOST_TEST_FLUSH_WAIT_MS", "300");
        const auto unset = qScopeGuard([] { qunsetenv("NGPOST_TEST_FLUSH_WAIT_MS"); });
        Env env;
        QString error;
        QVERIFY2(env.start(&error, {}, { QStringLiteral("--slow-mode-ms"), QStringLiteral("150") }),
                 qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("locked"), false, false, 200000));
        const QString run = env.queue->find(id)->runId;
        QSignalSpy started(env.executor.get(), &QueueExecutor::transferStarted);
        QSignalSpy finished(env.executor.get(), &QueueExecutor::transferFinished);
        QSignalSpy refused(env.executor.get(), &QueueExecutor::historyRefused);
        env.executor->activate(id, run, {});
        QTRY_COMPARE_WITH_TIMEOUT(started.size(), 1, 10000);
        // Another process holds the history: its writes wait, its reads do not.
        const QString name = QUuid::createUuid().toString();
        {
            QSqlDatabase other = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            other.setDatabaseName(env.dbPath());
            QVERIFY(other.open());
            QSqlQuery lock(other);
            QVERIFY(lock.exec(QStringLiteral("BEGIN IMMEDIATE")));
            QTRY_VERIFY_WITH_TIMEOUT(refused.size() >= 1, 30000);
            // Meanwhile the worker the queue's commands wait for answers at once.
            qint64 slowest = 0;
            for (int i = 0; i < 6; ++i) {
                QElapsedTimer waited;
                waited.start();
                env.ngPost->historyService()->artifactSet(QStringLiteral("none"));
                slowest = std::max(slowest, waited.elapsed());
                QTest::qWait(400);
            }
            // Well under the 5 s a try waiting the usual busy timeout would hold
            // it; the macOS runners take up to about 1.6 s.
            QVERIFY2(slowest < 2500, qPrintable(QString::number(slowest)));
            QCOMPARE(finished.size(), 0);
            QVERIFY(lock.exec(QStringLiteral("ROLLBACK")));
        }
        QSqlDatabase::removeDatabase(name);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 15000);
        QVERIFY(!finished.at(0).at(2).value<AttemptResult>().storeFailed);
    }

    void aConfirmedArticleIsRecordedBeforeTheUiHearsOfIt()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, {}, { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") }),
                 qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("captured"), false, false, 3000000));
        const QString run = env.queue->find(id)->runId;
        QSignalSpy started(env.executor.get(), &QueueExecutor::transferStarted);
        env.executor->activate(id, run, {});
        QTRY_COMPARE_WITH_TIMEOUT(started.size(), 1, 10000);
        const int before = env.mock.receivedArticles().size();
        // From here on the UI thread runs no event: only the connections work.
        QElapsedTimer wait;
        wait.start();
        while (wait.elapsed() < 2000)
            QThread::msleep(20);
        const int received = env.mock.receivedArticles().size();
        QVERIFY2(received > before + 5, "the connections did not post on their own");
        QVERIFY2(env.ngPost->historyService()->flush(&error), qPrintable(error));
        const QString name = QUuid::createUuid().toString();
        int recorded = 0;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            db.setDatabaseName(env.dbPath());
            QVERIFY(db.open());
            QSqlQuery q(db);
            q.prepare(QStringLiteral("SELECT COUNT(*) FROM post_articles a JOIN post_files f ON "
                                     "f.id = a.file_id WHERE f.post_id=? AND a.status='posted'"));
            q.addBindValue(id);
            QVERIFY(q.exec() && q.next());
            recorded = q.value(0).toInt();
        }
        QSqlDatabase::removeDatabase(name);
        // At most the article whose reply was in flight when the count was taken.
        QVERIFY2(recorded >= received - 1,
                 qPrintable(QStringLiteral("%1 confirmed by the server, %2 recorded")
                                .arg(received)
                                .arg(recorded)));
        QSignalSpy finished(env.executor.get(), &QueueExecutor::transferFinished);
        env.executor->interrupt(id, run, Disposition::Stop);
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 20000);
        QCOMPARE(finished.first().at(2).value<AttemptResult>().result, QStringLiteral("failed"));
    }

    void finishingATransferRecordsNoResult()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, {}, { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") }),
                 qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("finished"), false, false, 2000000));
        const QString run = env.queue->find(id)->runId;
        QSignalSpy started(env.executor.get(), &QueueExecutor::transferStarted);
        env.executor->activate(id, run, {});
        QTRY_COMPARE_WITH_TIMEOUT(started.size(), 1, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 2, 10000);
        PostingJob *job = env.executor->runtime(id);
        QVERIFY(job);
        const PostingJob::TransferOutcome first = job->finishTransfer();
        QCOMPARE(first.result, QStringLiteral("failed")); // stopped before its end
        QVERIFY(first.activeMs > 0);
        const int received = env.mock.receivedArticles().size();
        // At most the article in flight lands, then nothing produces any more.
        const int landed = env.settledArticles();
        QVERIFY2(landed >= received && landed <= received + 1,
                 qPrintable(QStringLiteral("%1 more after the end").arg(landed - received)));
        QTest::qWait(300);
        QCOMPARE(env.mock.receivedArticles().size(), landed);
        const PostingJob::TransferOutcome again = job->finishTransfer();
        QCOMPARE(again.activeMs, first.activeMs); // frozen, once
        // The result belongs to the controller (F1): nothing was recorded.
        QCOMPARE(env.historyStatus(id), QStringLiteral("posting"));
    }

    void keepingATransferStopsItWithoutAResult()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, {}, { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") }),
                 qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("kept"), false, false, 2000000));
        const QString run = env.queue->find(id)->runId;
        QSignalSpy started(env.executor.get(), &QueueExecutor::transferStarted);
        QSignalSpy quiesced(env.executor.get(), &QueueExecutor::quiesced);
        QSignalSpy finished(env.executor.get(), &QueueExecutor::transferFinished);
        env.executor->activate(id, run, {});
        QTRY_COMPARE_WITH_TIMEOUT(started.size(), 1, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 2, 10000);
        env.executor->interrupt(id, run, Disposition::Keep);
        QTRY_COMPARE_WITH_TIMEOUT(quiesced.size(), 1, 10000);
        QVERIFY(quiesced.first().at(2).toBool()); // stop proven
        QVERIFY(quiesced.first().at(3).toBool()); // its transfer manifest is engaged
        QVERIFY(quiesced.first().at(4).toLongLong() > 0);
        QVERIFY(!env.executor->runtime(id));
        const int received = env.mock.receivedArticles().size();
        // At most the article in flight lands, then nothing is sent any more.
        const int landed = env.settledArticles();
        QVERIFY2(landed >= received && landed <= received + 1,
                 qPrintable(QStringLiteral("%1 more after the stop").arg(landed - received)));
        QTest::qWait(300);
        QCOMPARE(env.mock.receivedArticles().size(), landed);
        QCOMPARE(finished.size(), 0);                               // no result...
        QCOMPARE(env.historyStatus(id), QStringLiteral("posting")); // ...recorded
        const QString name = QUuid::createUuid().toString();
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            db.setDatabaseName(env.dbPath());
            QVERIFY(db.open());
            QSqlQuery q(db);
            q.prepare(
                QStringLiteral("SELECT transfer_manifest_complete FROM post_info WHERE post_id=?"));
            q.addBindValue(id);
            QVERIFY(q.exec() && q.next());
            QCOMPARE(q.value(0).toInt(), 1);
        }
        QSqlDatabase::removeDatabase(name);
    }

    void anUnrecordedFileSendsNothing()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const qint64 id = env.submit(env.post(QStringLiteral("unrecorded")));
        const QString run = env.queue->find(id)->runId;
        const QString name = QUuid::createUuid().toString();
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            db.setDatabaseName(env.dbPath());
            QVERIFY(db.open());
            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral("CREATE TRIGGER refuse_files BEFORE INSERT ON post_files "
                                          "BEGIN SELECT RAISE(ABORT, 'injected'); END")));
        }
        QSqlDatabase::removeDatabase(name);
        QSignalSpy finished(env.executor.get(), &QueueExecutor::transferFinished);
        env.executor->activate(id, run, {});
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 10000);
        QVERIFY(!finished.first().at(2).value<AttemptResult>().transferred);
        QTest::qWait(300);
        QCOMPARE(env.mock.receivedArticles().size(), 0); // a manifest missing a file: nothing goes
    }

    void failedQueueWriteStartsNoTransfer()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        // A real SQLite refusal: no queue row may change stage, so the
        // activation cannot be written (the admission itself goes through).
        const QString connection = QUuid::createUuid().toString();
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
            db.setDatabaseName(env.dbPath());
            QVERIFY(db.open());
            QSqlQuery q(db);
            QVERIFY2(q.exec(QStringLiteral("CREATE TRIGGER refuse_queue_updates BEFORE UPDATE OF "
                                           "stage ON post_queue WHEN NEW.stage <> OLD.stage "
                                           "BEGIN SELECT RAISE(ABORT, 'injected'); END")),
                     qPrintable(q.lastError().text()));
        }
        QueueScheduler scheduler(env.queue.get(), env.executor.get(), {});
        const qint64 id = env.submit(env.post(QStringLiteral("frozen")));
        QVERIFY(id > 0); // an admission is an insert
        QTRY_VERIFY_WITH_TIMEOUT(scheduler.isTechnicallyPaused(), 5000);
        QTest::qWait(300);
        QVERIFY(!env.executor->runtime(id));
        QCOMPARE(env.mock.receivedArticles().size(), 0);
        QCOMPARE(env.queue->find(id)->lifecycle, Lifecycle::Queued);

        {
            QSqlDatabase db = QSqlDatabase::database(connection);
            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral("DROP TRIGGER refuse_queue_updates")));
            db.close();
        }
        QSqlDatabase::removeDatabase(connection);
        scheduler.retryAfterTechnicalPause();
        QTRY_VERIFY_WITH_TIMEOUT(!env.queue->find(id), 20000); // posted, then retired
        QVERIFY(env.mock.receivedArticles().size() > 0);
        QCOMPARE(env.historyStatus(id), QStringLiteral("success"));
    }

    // --- two slots and holds, really run (lot C6.9) ------------------------------------------

    //! The scheduler as NgPost runs it, on the executor under test.
    static QueueScheduler::Budget realBudget(Env &env)
    {
        QueueScheduler::Budget budget;
        budget.preparedMax = 2;
        budget.rootFor = [&env](const QueueEntry &, qint64) { return env.tmpRoot(); };
        return budget;
    }
    static int runsOf(Env &env, qint64 id)
    {
        return sqlValue(env.dbPath(),
                        QStringLiteral("SELECT COUNT(*) FROM post_runs WHERE post_id=%1").arg(id))
            .toInt();
    }
    static QList<qint64> startOrder(const QSignalSpy &started)
    {
        QList<qint64> ids;
        for (const QList<QVariant> &call : started)
            ids << call.at(0).toLongLong();
        return ids;
    }

    //! An overtaken preparation ends as it would, never stopped nor sent out of
    //! its turn; posts go in the order asked.
    void anOvertakenPreparationEndsAndWaitsItsTurn()
    {
        Env env;
        env.runtimesAsNgPost = true; // as NgPost runs them: a kept transfer resumes
        QString error;
        QVERIFY2(env.start(&error,
                           QStringLiteral("sleep=800;write=40000"),
                           { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") }),
                 qPrintable(error));
        QueueScheduler scheduler(env.queue.get(), env.executor.get(), realBudget(env));
        QSignalSpy started(env.executor.get(), &QueueExecutor::transferStarted);
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        // In the order they happen: the overtaken tool's steps, the first
        // post's end of transfer (review 68.9).
        QStringList events;
        connect(env.executor.get(), &QueueExecutor::stepFinished, this, [&events](qint64 id) {
            events << QStringLiteral("step %1").arg(id);
        });
        connect(env.executor.get(), &QueueExecutor::transferFinished, this, [&events](qint64 id) {
            events << QStringLiteral("sent %1").arg(id);
        });
        const auto stepsOf = [&steps](qint64 id) {
            return std::count_if(steps.cbegin(), steps.cend(), [id](const QList<QVariant> &step) {
                return step.at(0).toLongLong() == id;
            });
        };
        const qint64 a = env.submit(env.post(QStringLiteral("first"), false, false, 1500000));
        const qint64 b = env.submit(env.post(QStringLiteral("overtaken"), true));
        const qint64 c = env.submit(env.post(QStringLiteral("overtaking"), true));
        QTRY_COMPARE_WITH_TIMEOUT(env.queue->find(b)->lifecycle, Lifecycle::Preparing, 10000);
        // Overtaken while its tool runs (review 66c.6): no step of it over yet.
        QCOMPARE(stepsOf(b), 0);
        QVERIFY(env.queue->postNext({ c }, env.queue->view()).ok());
        QCOMPARE(env.queue->order(), (QList<qint64>{ a, c, b }));
        QTRY_VERIFY_WITH_TIMEOUT(!env.queue->find(a) && !env.queue->find(b) && !env.queue->find(c),
                                 60000);
        QCOMPARE(startOrder(started), (QList<qint64>{ a, c, b }));
        QVERIFY(stepsOf(b) > 0); // its tool went on to its end
        // ...while the first post was being sent: preparation and transfer side by side.
        const qsizetype firstStep = events.indexOf(QStringLiteral("step %1").arg(b));
        const qsizetype firstSent = events.indexOf(QStringLiteral("sent %1").arg(a));
        QVERIFY2(firstStep >= 0 && firstSent > firstStep,
                 qPrintable(events.join(QLatin1Char(','))));
        QCOMPARE(runsOf(env, b), 1); // never interrupted
        for (qint64 id : { a, b, c })
            QCOMPARE(env.historyStatus(id), QStringLiteral("success"));
    }

    //! Held while its tool runs: the tool stopped and proven, the post kept
    //! under one new run; released, it is prepared anew and sent.
    void aHeldPreparationIsPreparedAnewUnderOneNewRun()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("nothing proves the stop of a tool here (lot C5.12b)");
#else
        Env env;
        env.runtimesAsNgPost = true; // as NgPost runs them: a kept transfer resumes
        QString error;
        QVERIFY2(env.start(&error, QStringLiteral("sleep=60000;write=40000")), qPrintable(error));
        QueueScheduler scheduler(env.queue.get(), env.executor.get(), realBudget(env));
        const qint64 id = env.submit(env.post(QStringLiteral("held"), true, true));
        QTRY_VERIFY_WITH_TIMEOUT(!env.queue->find(id)->artifacts.isNull(), 10000);
        const QString set = env.queue->find(id)->artifacts.id;
        QVERIFY(env.waitToolState(set, QStringLiteral("running")));
        QCOMPARE(env.queue->setHeld({ id }, true, env.queue->view()).status,
                 QueueCommandResult::Status::InProgress);
        QTRY_VERIFY_WITH_TIMEOUT(env.queue->find(id)->slot == Slot::None, 15000);
        QCOMPARE(env.queue->find(id)->lifecycle, Lifecycle::Queued);
        QVERIFY(env.queue->find(id)->held);
        QCOMPARE(runsOf(env, id), 2);
        QTest::qWait(300);
        QVERIFY(!env.executor->runtime(id)); // nothing starts while held
        // Released, with a tool that ends at once this time.
        qputenv("NGPOST_FAKE_RAR", "write=40000");
        QVERIFY(env.queue->setHeld({ id }, false, env.queue->view()).ok());
        QTRY_VERIFY_WITH_TIMEOUT(!env.queue->find(id), 30000);
        QCOMPARE(env.historyStatus(id), QStringLiteral("success"));
        QCOMPARE(runsOf(env, id), 2);
        QVERIFY(!scheduler.isTechnicallyPaused());
#endif
    }

    //! Held once prepared: nothing runs to stop, its set and its run stay;
    //! released, it is sent from that set.
    void aHeldPreparedPostKeepsItsSetAndItsRun()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("a prepared runtime is kept until its tool is proven stopped (lot C5.12b)");
#else
        Env env;
        env.runtimesAsNgPost = true; // as NgPost runs them: a kept transfer resumes
        QString error;
        QVERIFY2(env.start(&error, {}, { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") }),
                 qPrintable(error));
        QueueScheduler scheduler(env.queue.get(), env.executor.get(), realBudget(env));
        const qint64 a = env.submit(env.post(QStringLiteral("long"), false, false, 4000000));
        const qint64 b = env.submit(env.post(QStringLiteral("ready"), true));
        QTRY_COMPARE_WITH_TIMEOUT(env.queue->find(b)->lifecycle, Lifecycle::Prepared, 15000);
        QVERIFY(env.queue->find(a)); // still sending
        const QString run = env.queue->find(b)->runId;
        const QString set = env.queue->find(b)->artifacts.id;
        QCOMPARE(env.queue->setHeld({ b }, true, env.queue->view()).status,
                 QueueCommandResult::Status::Done);
        QTRY_VERIFY_WITH_TIMEOUT(!env.queue->find(a), 60000);
        QTest::qWait(300);
        QCOMPARE(env.queue->find(b)->lifecycle, Lifecycle::Prepared); // never sent while held
        QCOMPARE(env.queue->find(b)->runId, run);
        QVERIFY(env.queue->setHeld({ b }, false, env.queue->view()).ok());
        QTRY_VERIFY_WITH_TIMEOUT(!env.queue->find(b), 30000);
        QCOMPARE(env.historyStatus(b), QStringLiteral("success"));
        QCOMPARE(runsOf(env, b), 1);
        QCOMPARE(env.set(set).state, QStringLiteral("discarded")); // posted, then gone
#endif
    }

    //! Held while it sends: stopped and kept, its manifest engaged, under one
    //! new run; released, only what is left is sent.
    void aHeldTransferSendsOnlyWhatIsLeftUnderOneNewRun()
    {
        Env env;
        env.runtimesAsNgPost = true; // as NgPost runs them: a kept transfer resumes
        QString error;
        QVERIFY2(env.start(&error, {}, { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") }),
                 qPrintable(error));
        QueueScheduler scheduler(env.queue.get(), env.executor.get(), realBudget(env));
        const int bytes = 2000000;
        const int articles = (bytes + 16383) / 16384;
        const qint64 id = env.submit(env.post(QStringLiteral("cut"), false, false, bytes));
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 20, 20000);
        QCOMPARE(env.queue->setHeld({ id }, true, env.queue->view()).status,
                 QueueCommandResult::Status::InProgress);
        QTRY_VERIFY_WITH_TIMEOUT(env.queue->find(id)->slot == Slot::None, 15000);
        QCOMPARE(env.queue->find(id)->lifecycle, Lifecycle::Queued);
        QVERIFY(env.queue->find(id)->held);
        QVERIFY(env.queue->find(id)->transferManifestEngaged);
        QCOMPARE(runsOf(env, id), 2);
        QTest::qWait(500); // what was on its way has landed
        const qsizetype atHold = env.mock.receivedArticles().size();
        const QStringList confirmedIds = confirmedMessageIds(env.dbPath(), id);
        const int confirmed = sqlValue(env.dbPath(),
                                       QStringLiteral("SELECT COUNT(*) FROM post_articles a JOIN "
                                                      "post_files f ON f.id=a.file_id WHERE "
                                                      "f.post_id=%1 AND a.status='posted'")
                                           .arg(id))
                                  .toInt();
        QSignalSpy progress(env.executor.get(), &QueueExecutor::progress);
        QVERIFY(env.queue->setHeld({ id }, false, env.queue->view()).ok());
        QTRY_VERIFY_WITH_TIMEOUT(!env.queue->find(id), 60000);
        QCOMPARE(env.historyStatus(id), QStringLiteral("success"));
        QCOMPARE(runsOf(env, id), 2);
        // Its progress goes on from what was confirmed, never from 0 %.
        QVERIFY(!progress.isEmpty());
        QCOMPARE(progress.first().at(0).toLongLong(), id);
        QVERIFY2(progress.first().at(1).toInt() >= confirmed * 100 / articles,
                 qPrintable(QStringLiteral("%1 % shown, %2 of %3 articles confirmed")
                                .arg(progress.first().at(1).toInt())
                                .arg(confirmed)
                                .arg(articles)));
        // What is left is told from what was not confirmed (lot C7b.7).
        const qint64 left = progress.first().at(3).toLongLong();
        QVERIFY2(left > 0 && left <= qint64(articles - confirmed) * 16384,
                 qPrintable(QStringLiteral("%1 bytes left, %2 of %3 articles confirmed")
                                .arg(left)
                                .arg(confirmed)
                                .arg(articles)));
        // Only what was not confirmed is sent again, never one of those twice.
        QCOMPARE(env.mock.receivedArticles().size() - atHold,
                 static_cast<qsizetype>(articles - confirmed));
        QCOMPARE(env.mock.resent(confirmedIds), QStringList());
    }

    //! The global pause falls between two steps: the one under way ends, the
    //! next waits for the resume.
    void aGlobalPauseLetsTheStepUnderWayEnd()
    {
        Env env;
        env.runtimesAsNgPost = true; // as NgPost runs them: a kept transfer resumes
        QString error;
        QVERIFY2(env.start(&error, QStringLiteral("sleep=1000;write=40000")), qPrintable(error));
        QueueScheduler scheduler(env.queue.get(), env.executor.get(), realBudget(env));
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        const qint64 id = env.submit(env.post(QStringLiteral("paused"), true, true));
        QTRY_VERIFY_WITH_TIMEOUT(!env.queue->find(id)->artifacts.isNull(), 10000);
        env.queue->setPaused(true);
        QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 1, 15000); // its compression ends
        QVERIFY(steps.first().at(4).toBool());
        QTest::qWait(1500);
        QCOMPARE(steps.size(), 1); // no PAR2 while paused
        QCOMPARE(env.queue->find(id)->lifecycle, Lifecycle::Preparing);
        QCOMPARE(env.mock.receivedArticles().size(), 0);
        env.queue->setPaused(false);
        QTRY_VERIFY_WITH_TIMEOUT(!env.queue->find(id), 30000);
        QCOMPARE(env.historyStatus(id), QStringLiteral("success"));
        QCOMPARE(runsOf(env, id), 1);
    }

    void aReadyPostOvertakesAPreparationWithoutStoppingIt_data()
    {
        QTest::addColumn<bool>("duringPar2");
        QTest::newRow("compression") << false;
        QTest::newRow("par2") << true;
    }

    //! A ready post moved before one being prepared, while its archiver or its
    //! PAR2 engine runs, is sent beside that preparation, which goes on untouched.
    void aReadyPostOvertakesAPreparationWithoutStoppingIt()
    {
        QFETCH(bool, duringPar2);
        Env env;
        env.runtimesAsNgPost = true; // as NgPost runs them: a kept transfer resumes
        QString error;
        const QString slow = QStringLiteral("sleep=1500;write=40000");
        QVERIFY2(env.start(&error,
                           duringPar2 ? QStringLiteral("write=40000") : slow,
                           {},
                           duringPar2 ? QStringLiteral("sleep=1500;write=4000") : QString()),
                 qPrintable(error));
        QueueScheduler scheduler(env.queue.get(), env.executor.get(), realBudget(env));
        QSignalSpy started(env.executor.get(), &QueueExecutor::transferStarted);
        QSignalSpy steps(env.executor.get(), &QueueExecutor::stepFinished);
        // In the order they happen: transfers started, steps over (review 69.6).
        QStringList events;
        connect(env.executor.get(), &QueueExecutor::transferStarted, this, [&events](qint64 id) {
            events << QStringLiteral("start %1").arg(id);
        });
        connect(env.executor.get(), &QueueExecutor::stepFinished, this, [&events](qint64 id) {
            events << QStringLiteral("step %1").arg(id);
        });
        const qint64 a = env.submit(env.post(QStringLiteral("packed"), true, true));
        const qint64 b = env.submit(env.post(QStringLiteral("plain")));
        QTRY_VERIFY_WITH_TIMEOUT(!env.queue->find(a)->artifacts.isNull(), 10000);
        if (duringPar2)
            QTRY_COMPARE_WITH_TIMEOUT(steps.size(), 1, 15000); // compressed, PAR2 under way
        QVERIFY(env.queue->moveToEdge({ b }, Edge::Top, env.queue->view()).ok());
        QTRY_VERIFY_WITH_TIMEOUT(!env.queue->find(b), 30000);
        QVERIFY(env.queue->find(a)); // still being prepared when b was sent
        QTRY_VERIFY_WITH_TIMEOUT(!env.queue->find(a), 30000);
        QCOMPARE(startOrder(started), (QList<qint64>{ b, a }));
        // b went while the step it overtook still ran: its archiver, or its
        // PAR2 engine once the archive was made.
        const qsizetype bStarted = events.indexOf(QStringLiteral("start %1").arg(b));
        qsizetype overtakenDone = -1;
        for (qsizetype i = 0, seen = 0; i < events.size() && overtakenDone < 0; ++i)
            if (events.at(i) == QStringLiteral("step %1").arg(a) && ++seen == (duringPar2 ? 2 : 1))
                overtakenDone = i;
        QVERIFY2(bStarted >= 0 && overtakenDone > bStarted,
                 qPrintable(events.join(QLatin1Char(','))));
        QCOMPARE(runsOf(env, a), 1);
        QCOMPARE(env.historyStatus(a), QStringLiteral("success"));
        QCOMPARE(env.historyStatus(b), QStringLiteral("success"));
    }

    // --- "post now", really run (lot C6.11) ------------------------------------------------------

    void aPostNowSwitchesAndTheOldActiveSendsOnlyWhatIsLeft_data()
    {
        QTest::addColumn<bool>("refusedOnce");
        QTest::newRow("written at once") << false;
        QTest::newRow("refused once by the history") << true;
    }

    //! "Post now": the target is prepared while the active keeps sending, then
    //! the active is interrupted and kept, with its time, the target sent, and
    //! the old active sends only what is left. A switch the history refuses
    //! pauses the queue and goes through once it can be written.
    void aPostNowSwitchesAndTheOldActiveSendsOnlyWhatIsLeft()
    {
        QFETCH(bool, refusedOnce);
        Env env;
        env.runtimesAsNgPost = true;
        QString error;
        QVERIFY2(env.start(&error,
                           QStringLiteral("sleep=500;write=40000"),
                           { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") }),
                 qPrintable(error));
        QueueScheduler scheduler(env.queue.get(), env.executor.get(), realBudget(env));
        QSignalSpy started(env.executor.get(), &QueueExecutor::transferStarted);
        const int bytes = 3000000;
        const int articles = (bytes + 16383) / 16384;
        const qint64 a = env.submit(env.post(QStringLiteral("active"), false, false, bytes));
        const qint64 b = env.submit(env.post(QStringLiteral("urgent"), true));
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 10, 20000);
        const QString oldRun = env.queue->find(a)->runId;
        if (refusedOnce)
            QVERIFY(env.exec(QStringLiteral("CREATE TRIGGER refuse_switch BEFORE DELETE ON "
                                            "post_queue_intents BEGIN SELECT RAISE(ABORT, "
                                            "'injected'); END")));
        QVERIFY(env.queue->postNow(b, env.queue->view()).ok());
        if (refusedOnce) {
            QTRY_VERIFY_WITH_TIMEOUT(scheduler.isTechnicallyPaused(), 30000);
            QCOMPARE(env.queue->order(), (QList<qint64>{ a, b })); // nothing switched yet
            QVERIFY(env.exec(QStringLiteral("DROP TRIGGER refuse_switch")));
            scheduler.retryAfterTechnicalPause();
        }
        // What the old active had confirmed as the target starts (review 68.9).
        QTRY_VERIFY_WITH_TIMEOUT(started.size() >= 2, 30000);
        const QStringList confirmedAtSwitch = confirmedMessageIds(env.dbPath(), a);
        QVERIFY(!confirmedAtSwitch.isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(!env.queue->find(b), 30000);
        QTRY_VERIFY_WITH_TIMEOUT(!env.queue->find(a), 60000);
        QVERIFY(!scheduler.isTechnicallyPaused());
        QCOMPARE(startOrder(started), (QList<qint64>{ a, b, a }));
        QCOMPARE(env.historyStatus(a), QStringLiteral("success"));
        QCOMPARE(env.historyStatus(b), QStringLiteral("success"));
        QCOMPARE(runsOf(env, a), 2);
        QCOMPARE(
            sqlValue(env.dbPath(),
                     QStringLiteral("SELECT result FROM post_runs WHERE run_id='%1'").arg(oldRun))
                .toString(),
            QStringLiteral("interrupted"));
        QVERIFY(sqlValue(
                    env.dbPath(),
                    QStringLiteral("SELECT active_ms FROM post_runs WHERE run_id='%1'").arg(oldRun))
                    .toLongLong()
                > 0);
        // The old active's articles: each once, but the few on their way at its stop.
        const int sentOfA = static_cast<int>(env.mock.receivedArticles().size())
            - sqlValue(env.dbPath(),
                       QStringLiteral("SELECT SUM(total_articles) FROM post_files WHERE post_id=%1")
                           .arg(b))
                  .toInt();
        QVERIFY2(sentOfA >= articles && sentOfA <= articles + 2,
                 qPrintable(QStringLiteral("%1 sent for %2").arg(sentOfA).arg(articles)));
        QCOMPARE(env.mock.resent(confirmedAtSwitch), QStringList()); // none confirmed sent twice
        QCOMPARE(sqlValue(env.dbPath(), QStringLiteral("SELECT COUNT(*) FROM post_queue_intents"))
                     .toInt(),
                 0);
    }

    // --- a "post now" cut by a crash, taken up by another ngPost (lot C6.12) ---------------------

    void aSwitchCutByACrashIsNeverReplayed_data()
    {
        QTest::addColumn<bool>("after");
        QTest::newRow("before its transaction") << false;
        QTest::newRow("after its transaction") << true;
    }

    //! A controller crashes during a "post now" switch, before its transaction
    //! is written or once the target sends. Another ngPost takes the queue up:
    //! no intent is left nor replayed, the order is the last one written, and
    //! each post sends only what the history does not hold as sent.
    void aSwitchCutByACrashIsNeverReplayed()
    {
        QFETCH(bool, after);
        MockNntpServer mock;
        QVERIFY(mock.start({ QStringLiteral("--slow-mode-ms"), QStringLiteral("30") }));
        QTemporaryDir facts;
        const QJsonObject known = crashController(after ? QStringLiteral("switch-after")
                                                        : QStringLiteral("switch-before"),
                                                  facts.path(),
                                                  mock.port());
        QVERIFY(!known.isEmpty());
        const QString root = known.value(QStringLiteral("root")).toString();
        const auto removeRoot = qScopeGuard([&root] { QDir(root).removeRecursively(); });
        const QString db = known.value(QStringLiteral("db")).toString();
        const qint64 active = known.value(QStringLiteral("active")).toInteger();
        const qint64 target = known.value(QStringLiteral("target")).toInteger();
        QCOMPARE(sqlValue(db, QStringLiteral("SELECT COUNT(*) FROM post_queue_intents")).toInt(),
                 after ? 0 : 1);
        // Another ngPost starting on that history takes the crashed queue over.
        Env env;
        env.externalPort = mock.port();
        env.dbOverride = db;
        env.runtimesAsNgPost = true;
        env.queueId = QStringLiteral("session-next");
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        PostHistoryStore store(db, false);
        QVERIFY2(store.initialize(&error), qPrintable(error));
        store.setOwnerId(QStringLiteral("owner-test"));
        const orphanclaims::Result claimed = orphanclaims::claim(store,
                                                                 store.databaseFile(),
                                                                 env.queueId,
                                                                 Domain::Session);
        QVERIFY2(claimed.error.isEmpty(), qPrintable(claimed.error));
        QCOMPARE(claimed.entries, 2);
        QVERIFY(env.queue->load());
        QVERIFY(env.queue->intent().isNull());
        QCOMPARE(sqlValue(db, QStringLiteral("SELECT COUNT(*) FROM post_queue_intents")).toInt(),
                 0);
        const QList<qint64> order = after ? QList<qint64>{ target, active }
                                          : QList<qint64>{ active, target };
        QCOMPARE(env.queue->order(), order);
        for (qint64 id : order) {
            const queuerestore::EntryReport report = restoreUntilSettled(*env.queue, store, id);
            QVERIFY2(report.error.isEmpty(), qPrintable(report.error));
            QVERIFY(report.step != RestoreStep::Block);
        }
        QCOMPARE(env.queue->order(), order);
        // The queue goes on: each post sends only what is left of it.
        // One file each, of 16 KiB articles: 2 000 000 and 600 000 bytes (the
        // target may have no file in the history yet).
        const int total = (2000000 + 16383) / 16384 + (600000 + 16383) / 16384;
        const int confirmed = postedArticles(db, active) + postedArticles(db, target);
        const qsizetype before = mock.receivedArticles().size();
        const QStringList confirmedIds = confirmedMessageIds(db, active)
            + confirmedMessageIds(db, target);
        QueueScheduler scheduler(env.queue.get(), env.executor.get(), realBudget(env));
        QSignalSpy started(env.executor.get(), &QueueExecutor::transferStarted);
        scheduler.reevaluate(); // a queue taken up, as NgPost starts it
        QTRY_VERIFY_WITH_TIMEOUT(env.queue->order().isEmpty(), 60000);
        QCOMPARE(startOrder(started), order);
        QCOMPARE(mock.receivedArticles().size() - before,
                 static_cast<qsizetype>(total - confirmed));
        QCOMPARE(mock.resent(confirmedIds), QStringList()); // none of them twice
        QCOMPARE(env.historyStatus(active), QStringLiteral("success"));
        QCOMPARE(env.historyStatus(target), QStringLiteral("success"));
    }
};

NGPOST_TEST_MAIN_WITH(tst_PostingJobExecutor, beforeTests)
#include "tst_PostingJobExecutor.moc"
