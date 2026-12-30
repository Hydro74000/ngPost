// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// NgPost with its queue engine on (NGPOST_QUEUE_ENGINE=1, plan_queue.md lot
// C3), in process, on the history database and the mock NNTP server: what
// happens when the queue cannot write. A monitored file is admitted later, a
// global cancel that was not written starts nothing, and Resume ends a
// technical pause.
//
//========================================================================

#include "OldHistory.h"
#include "FakeTools.h"
#include "MockNntpServer.h"
#include "NgPost.h"
#include "vpn/VpnManager.h"
#include "PostingJob.h"
#include "PostingJobOptionsCodec.h"
#include "queue/QueueEntry.h"
#include "TestEnv.h"
#include "TestMain.h"
#include "history/PostHistoryService.h"
#include "history/QueueReconstruction.h"
#include "nntp/NntpServerParams.h"
#include "queue/PostQueue.h"
#include "tools/ExternalToolProcess.h"
#include "queue/QueueScheduler.h"
#include "utils/NativeFileIdentity.h"
#include "utils/PathHelper.h"

#include <QDateTime>
#include <QDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QThread>
#include <QUuid>
#include <QtTest>

#include <atomic>
#include <cerrno>
#include <memory>
#include <optional>
#include <thread>

// Where a supervisor proves the stop of a tool and all its descendants (lot
// C5.6; macOS: all of its session).
#if defined(Q_OS_LINUX) || defined(Q_OS_WIN) || defined(Q_OS_MACOS)
#define PROVEN_SUPERVISION 1
#endif

using namespace queue;
using ngpost::tests::HomeSandbox;
using ngpost::tests::MockNntpServer;

namespace
{

struct Env
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QString root;
    QByteArray previousSwitch = qgetenv("NGPOST_QUEUE_ENGINE");
    //! The queue engine on, as everywhere here, or the historical one.
    bool queueEngine = true;
    int argc = 2;
    QByteArray arg0 = QByteArrayLiteral("tst_NgPostQueue");
    QByteArray arg1 = QByteArrayLiteral("--queue-test");
    char *argv[3] = { arg0.data(), arg1.data(), nullptr };
    std::unique_ptr<NgPost> ngPost;

    ~Env()
    {
        ngPost.reset();
        if (previousSwitch.isNull())
            qunsetenv("NGPOST_QUEUE_ENGINE");
        else
            qputenv("NGPOST_QUEUE_ENGINE", previousSwitch);
    }

    bool start(QString *error, const QStringList &mockArgs = {}, const QString &extraConfig = {})
    {
        if (!mock.start(mockArgs)) {
            *error = QStringLiteral("the mock NNTP server did not start");
            return false;
        }
        root = sandbox.rootPath();
        return boot(error, extraConfig);
    }

    //! A new ngPost on the same history, the previous one gone without
    //! closing anything: its queue left as it was, its lock released.
    bool reboot(QString *error, const QString &extraConfig = {})
    {
        ngPost.reset();
        return boot(error, extraConfig);
    }

    //! A new ngPost, nothing of it opened yet, on the history ngPost 5.7 left.
    bool bootOnOlderHistory(int posts)
    {
        ngPost.reset();
        for (const char *suffix : { "", "-wal", "-shm" })
            QFile::remove(dbPath() + QLatin1String(suffix));
        if (!oldhistory::write(dbPath(), 5, posts))
            return false;
        qputenv("NGPOST_QUEUE_ENGINE", queueEngine ? "1" : "0");
        ngPost = std::make_unique<NgPost>(argc, argv);
        return ngPost->parseDefaultConfig().isEmpty();
    }

    bool boot(QString *error, const QString &extraConfig)
    {
        qputenv("NGPOST_QUEUE_ENGINE", queueEngine ? "1" : "0"); // read once, when built
        ngPost = std::make_unique<NgPost>(argc, argv);
        QFile conf(PathHelper::configFilePath());
        if (!conf.open(QIODevice::WriteOnly | QIODevice::Text)) {
            *error = QStringLiteral("could not write the test configuration");
            return false;
        }
        QTextStream(&conf) << "GROUPS = alt.binaries.test\nthread = 1\nnzbPath = " << root
                           << "\nPOST_DB = " << dbPath() << "\n[server]\nhost = 127.0.0.1\n"
                           << "port = " << mock.port() << "\nssl = false\nconnection = 1\n";
        if (!extraConfig.isEmpty()) {
            // Global keys must precede the [server] section: written again, first.
            conf.close();
            QFile again(PathHelper::configFilePath());
            if (!again.open(QIODevice::ReadOnly | QIODevice::Text)) {
                *error = QStringLiteral("could not read the test configuration back");
                return false;
            }
            const QByteArray body = again.readAll();
            again.close();
            if (!again.open(QIODevice::WriteOnly | QIODevice::Text)) {
                *error = QStringLiteral("could not rewrite the test configuration");
                return false;
            }
            again.write(extraConfig.toUtf8() + body);
            again.close();
        }
        conf.close();
        *error = ngPost->parseDefaultConfig();
        if (!error->isEmpty())
            return false;
        if (ngPost->queueEngineEnabled() != queueEngine || !ngPost->ensureHistoryStoreForTest()) {
            *error = QStringLiteral("no queue engine or no history database");
            return false;
        }
        return true;
    }

    QString dbPath() const { return root + QStringLiteral("/history.sqlite"); }

    //! What the mock received once the articles already on their way have
    //! landed: the same count twice, 300 ms apart, or -1. A transfer going on
    //! never settles: its articles keep coming every few milliseconds.
    int settledArticles() const
    {
        int count = static_cast<int>(mock.receivedArticles().size());
        for (int tries = 0; tries < 20; ++tries) {
            QTest::qWait(300);
            const int now = static_cast<int>(mock.receivedArticles().size());
            if (now == count)
                return count;
            count = now;
        }
        return -1;
    }

    QFileInfo source(const QString &name, int bytes = 20000) const
    {
        const QString path = root + QStringLiteral("/%1.bin").arg(name);
        QFile file(path);
        if (file.open(QIODevice::WriteOnly))
            file.write(QByteArray(bytes, 'n'));
        file.close();
        return QFileInfo(path);
    }

    PostingJobOptions post(const QString &name, int bytes = 20000) const
    {
        PostingJobOptions o;
        const QFileInfo file = source(name, bytes);
        o.files = { file };
        o.inputPaths = { file.absoluteFilePath() };
        o.nzbFilePath = root + QStringLiteral("/%1.nzb").arg(name);
        o.grpList = { QStringLiteral("alt.binaries.test") };
        o.from = "poster@example.invalid";
        o.articleSizeBytes = 16384;
        return o;
    }

    //! Runs @p sql on a connection of its own, as another program would.
    bool sql(const QString &statement)
    {
        const QString name = QUuid::createUuid().toString();
        bool ok = false;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            db.setDatabaseName(dbPath());
            if (!db.open()) { // before any query, as Qt requires (reviews 97.1, 98.1)
                qWarning() << db.lastError().text();
            } else {
                QSqlQuery q(db);
                ok = q.exec(statement);
                if (!ok)
                    qWarning() << q.lastError().text();
            }
        }
        QSqlDatabase::removeDatabase(name);
        return ok;
    }

    QVariant scalar(const QString &statement)
    {
        const QString name = QUuid::createUuid().toString();
        QVariant value;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            db.setDatabaseName(dbPath());
            if (db.open()) { // before the query, as Qt requires (review 97.1)
                QSqlQuery q(db);
                if (q.exec(statement) && q.next())
                    value = q.value(0);
            }
        }
        QSqlDatabase::removeDatabase(name);
        return value;
    }
};

// Only the tests of a proven stop use them: unused, they fail -Werror on macOS.
#ifdef PROVEN_SUPERVISION
qint64 readPid(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll().trimmed().toLongLong() : 0;
}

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

void killPid(qint64 pid)
{
    if (pid <= 0)
        return;
#ifdef Q_OS_WIN
    if (HANDLE process = ::OpenProcess(PROCESS_TERMINATE, FALSE, DWORD(pid))) {
        ::TerminateProcess(process, 1);
        ::CloseHandle(process);
    }
#else
    ::kill(pid_t(pid), SIGKILL);
#endif
}
#endif // PROVEN_SUPERVISION

//! The fake tools run as rar (lot C5.12, see FakeTools.h) while it lives.
struct FakeRar
{
    explicit FakeRar(const QString &script)
    {
        qputenv("NGPOST_FAKE_TOOLS", "1");
        qputenv("NGPOST_FAKE_RAR", script.toLocal8Bit());
    }
    ~FakeRar()
    {
        qunsetenv("NGPOST_FAKE_TOOLS");
        qunsetenv("NGPOST_FAKE_RAR");
    }
};

//! A compressed post, its sources renamed aside first, whose rar is this
//! binary as a fake tool.
PostingJobOptions packedPost(const Env &env, const QString &name)
{
    PostingJobOptions options = env.post(name);
    options.doCompress = true;
    options.obfuscateFileName = true;
    options.rarPath = QCoreApplication::applicationFilePath();
    options.rarTool = QStringLiteral("rar");
    options.rarName = name + QStringLiteral("-arch");
    options.tmpPath = env.root + QStringLiteral("/tmp");
    QDir().mkpath(options.tmpPath);
    return options;
}

QByteArray contentsOf(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("<missing>");
}

//! Puts another file at @p path, as a rename over it would: same size, same
//! modification time, but its own identity (review 73.1).
static bool replaceKeepingSizeAndTime(const QString &path)
{
    const QFileInfo before(path);
    const qint64 size = before.size();
    const QDateTime modified = before.lastModified();
    const QString other = path + QStringLiteral(".other");
    QFile file(other);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    file.write(QByteArray(size, 'z'));
    file.flush(); // written before its time is set, not after
    const bool timed = file.setFileTime(modified, QFileDevice::FileModificationTime);
    file.close();
    if (!timed || !QFile::remove(path) || !QFile::rename(other, path))
        return false;
    const QFileInfo now(path);
    return now.size() == size && now.lastModified() == modified;
}

} // namespace

class tst_NgPostQueue : public QObject
{
    Q_OBJECT

private slots:
    void aWatchedFileReportedAgainIsPostedOnce()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") }),
                 qPrintable(error));
        env.ngPost->setAdmissionRetryBaseMsForTest(100);
        const QFileInfo file = env.source(QStringLiteral("twice"), 1024 * 1024);
        env.ngPost->postMonitoredForTest(file);
        // Reported again while its post lives (put back after a rename, say):
        // already stood for, neither queued again nor retried.
        env.ngPost->postMonitoredForTest(file);
        QCOMPARE(env.ngPost->pendingAdmissionRetriesForTest(), 0);
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM posts")).toInt(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(env.scalar(QStringLiteral("SELECT status FROM posts")).toString(),
                                  QStringLiteral("success"),
                                  30000);
    }

    void aRefusedMonitoredFileIsAdmittedLater()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QVERIFY(env.sql(QStringLiteral("CREATE TRIGGER refuse_posts BEFORE INSERT ON posts "
                                       "BEGIN SELECT RAISE(ABORT, 'injected'); END")));
        env.ngPost->setAdmissionRetryBaseMsForTest(100);
        env.ngPost->postMonitoredForTest(env.source(QStringLiteral("watched")));
        QCOMPARE(env.ngPost->pendingAdmissionRetriesForTest(), 1);
        QVERIFY(env.sql(QStringLiteral("DROP TRIGGER refuse_posts")));
        // Without any new event from the watcher.
        QTRY_COMPARE_WITH_TIMEOUT(env.scalar(QStringLiteral("SELECT status FROM posts")).toString(),
                                  QStringLiteral("success"),
                                  20000);
        QCOMPARE(env.ngPost->pendingAdmissionRetriesForTest(), 0);
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM posts")).toInt(), 1);
    }

    void aRetriedFileIsDeletedOnlyIfAskedWhenItArrived_data()
    {
        QTest::addColumn<bool>("onArrival");
        QTest::addColumn<bool>("takenBack"); // then asked again, for the next files
        QTest::newRow("asked since") << false << false;
        QTest::newRow("taken back since") << true << true;
        QTest::newRow("asked all along") << true << false;
    }

    void aRetriedFileIsDeletedOnlyIfAskedWhenItArrived()
    {
        QFETCH(bool, onArrival);
        QFETCH(bool, takenBack);
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QVERIFY(env.sql(QStringLiteral("CREATE TRIGGER refuse_posts BEFORE INSERT ON posts "
                                       "BEGIN SELECT RAISE(ABORT, 'injected'); END")));
        env.ngPost->setAdmissionRetryBaseMsForTest(100);
        const QFileInfo file = env.source(QStringLiteral("watched"));
        env.ngPost->setAutoDeleteForTest(onArrival);
        env.ngPost->postMonitoredForTest(file);
        QCOMPARE(env.ngPost->pendingAdmissionRetriesForTest(), 1);
        if (takenBack)
            env.ngPost->keepFilesOfCurrentPosts();
        env.ngPost->setAutoDeleteForTest(true);
        QVERIFY(env.sql(QStringLiteral("DROP TRIGGER refuse_posts")));
        QTRY_COMPARE_WITH_TIMEOUT(env.scalar(QStringLiteral("SELECT status FROM posts")).toString(),
                                  QStringLiteral("success"),
                                  20000);
        QTRY_VERIFY_WITH_TIMEOUT(!env.ngPost->hasPostingJobs(), 10000);
        QTest::qWait(300);
        QCOMPARE(QFileInfo::exists(file.absoluteFilePath()), !onArrival || takenBack);
    }

    //! "Delete once posted" taken back is for the posts still in the queue too,
    //! and for the next start (review 259.1).
    void aQueuedPostKeepsItsSourcesOnceTheDeletionIsTakenBack()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const QFileInfo file = env.source(QStringLiteral("watched"));
        env.ngPost->setAutoDeleteForTest(true);
        env.ngPost->postMonitoredForTest(file);
        env.ngPost->postQueue()->setPaused(true); // before the scheduler looks at it
        const auto stored = [&env] {
            const QString json = env.scalar(QStringLiteral("SELECT options_json FROM post_queue"))
                                     .toString();
            return optionscodec::decode(QJsonDocument::fromJson(json.toUtf8()).object())
                .options.job.delFilesAfterPost;
        };
        QVERIFY(stored());
        const QString access = QStringLiteral(
            "SELECT access FROM post_path_refs WHERE role='source' AND released_at IS NULL");
        const QString listed = QStringLiteral("SELECT COUNT(*) FROM post_source_inventory");
        QCOMPARE(env.scalar(access).toString(), QStringLiteral("destructive"));
        QCOMPARE(env.scalar(listed).toInt(), 1);
        env.ngPost->keepFilesOfCurrentPosts();
        QVERIFY(!stored());
        // Only read from now on: nothing of it is listed to be deleted.
        QCOMPARE(env.scalar(access).toString(), QStringLiteral("read"));
        QCOMPARE(env.scalar(listed).toInt(), 0);
        env.ngPost->postQueue()->setPaused(false);
        QTRY_COMPARE_WITH_TIMEOUT(env.scalar(QStringLiteral("SELECT status FROM posts")).toString(),
                                  QStringLiteral("success"),
                                  20000);
        QTRY_VERIFY_WITH_TIMEOUT(!env.ngPost->hasPostingJobs(), 10000);
        QVERIFY(QFileInfo::exists(file.absoluteFilePath()));
    }

    //! A monitored file replaced while it waited for another attempt, even by
    //! one of the same size and time, is not what its line stands for: never
    //! posted for it (review 73.1).
    void aMonitoredFileReplacedBeforeItsRetryIsNotPostedForIt()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QVERIFY(env.sql(QStringLiteral("CREATE TRIGGER refuse_posts BEFORE INSERT ON posts "
                                       "BEGIN SELECT RAISE(ABORT, 'injected'); END")));
        env.ngPost->setAdmissionRetryBaseMsForTest(100);
        const QFileInfo file = env.source(QStringLiteral("swapped"));
        env.ngPost->postMonitoredForTest(file);
        QCOMPARE(env.ngPost->pendingAdmissionRetriesForTest(), 1);
        QVERIFY(replaceKeepingSizeAndTime(file.absoluteFilePath()));
        QVERIFY(env.sql(QStringLiteral("DROP TRIGGER refuse_posts")));
        // Given up: an attempt made would have written its post by then.
        QTRY_COMPARE_WITH_TIMEOUT(env.ngPost->pendingAdmissionRetriesForTest(), 0, 5000);
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM posts")).toInt(), 0);
    }

    //! A file replaced between the watcher's report and its handling is not
    //! the one reported: never posted for it (review 74.2).
    void aFileReplacedBeforeItsReportIsHandledIsNotPostedForIt()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const QFileInfo file = env.source(QStringLiteral("reported"));
        const PathIdentity reported = PathIdentity::of(file.absoluteFilePath());
        QVERIFY(replaceKeepingSizeAndTime(file.absoluteFilePath()));
        env.ngPost->reportArrivalForTest(file, reported);
        QCOMPARE(env.ngPost->pendingAdmissionRetriesForTest(), 0);
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM posts")).toInt(), 0);
    }

    void aFileGoneBeforeItWasReadIsNotQueued_data()
    {
        QTest::addColumn<bool>("reported");
        QTest::newRow("reported unread by the watcher") << true;
        QTest::newRow("gone before the scan at startup reads it") << false;
    }

    //! A file gone before anything could read it is not queued: nothing to
    //! compare it to, nothing to post (review 76.2).
    void aFileGoneBeforeItWasReadIsNotQueued()
    {
        QFETCH(bool, reported);
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const QFileInfo file = env.source(QStringLiteral("unread"));
        QVERIFY(QFile::remove(file.absoluteFilePath()));
        if (reported)
            env.ngPost->reportArrivalForTest(file, PathIdentity{});
        else
            env.ngPost->postMonitoredForTest(file);
        QCOMPARE(env.ngPost->pendingAdmissionRetriesForTest(), 0);
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM posts")).toInt(), 0);
    }

    //! A file gone between the watcher's report and its handling is not
    //! queued, nor waited for (review 75.2).
    void aFileGoneBeforeItsReportIsHandledIsNotQueued()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const QFileInfo file = env.source(QStringLiteral("gone"));
        const PathIdentity reported = PathIdentity::of(file.absoluteFilePath());
        QVERIFY(QFile::remove(file.absoluteFilePath()));
        env.ngPost->reportArrivalForTest(file, reported);
        QCOMPARE(env.ngPost->pendingAdmissionRetriesForTest(), 0);
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM posts")).toInt(), 0);
    }

    //! A .nfo waiting for another attempt whose sibling arrives meanwhile is
    //! bundled with it: no longer waited for (review 75.3).
    void aRetriedNfoBundledSinceIsNoLongerWaitedFor()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, {}, QStringLiteral("AUTO_INCLUDE_NFO = true\n")),
                 qPrintable(error));
        QVERIFY(env.sql(QStringLiteral("CREATE TRIGGER refuse_posts BEFORE INSERT ON posts "
                                       "BEGIN SELECT RAISE(ABORT, 'injected'); END")));
        env.ngPost->setAdmissionRetryBaseMsForTest(100);
        const QString nfo = env.root + QStringLiteral("/film.nfo");
        {
            QFile file(nfo);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("about the film");
        }
        env.ngPost->postMonitoredForTest(QFileInfo(nfo)); // alone so far: posted on its own
        QCOMPARE(env.ngPost->pendingAdmissionRetriesForTest(), 1);
        env.source(QStringLiteral("film")); // film.bin, its sibling, arrives
        QTRY_COMPARE_WITH_TIMEOUT(env.ngPost->pendingAdmissionRetriesForTest(), 0, 3000);
        QVERIFY(!env.ngPost->hasPostingJobs());
    }

    //! Two arrivals at one path, the first replaced by the second: each keeps
    //! its own attempts; the first giving up ends nothing of the second's
    //! (review 74.3).
    void twoArrivalsAtOnePathKeepTheirOwnAttempts()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QVERIFY(env.sql(QStringLiteral("CREATE TRIGGER refuse_posts BEFORE INSERT ON posts "
                                       "BEGIN SELECT RAISE(ABORT, 'injected'); END")));
        env.ngPost->setAdmissionRetryBaseMsForTest(100);
        const QFileInfo file = env.source(QStringLiteral("arrived-twice"));
        env.ngPost->postMonitoredForTest(file); // the first
        QCOMPARE(env.ngPost->pendingAdmissionRetriesForTest(), 1);
        QVERIFY(replaceKeepingSizeAndTime(file.absoluteFilePath()));
        env.ngPost->setAdmissionRetryBaseMsForTest(1500);
        env.ngPost->postMonitoredForTest(file); // the second, as it is now
        QCOMPARE(env.ngPost->pendingAdmissionRetriesForTest(), 2);
        QVERIFY(env.sql(QStringLiteral("DROP TRIGGER refuse_posts")));
        // The first meets another file and gives up; the second still waits.
        QTRY_COMPARE_WITH_TIMEOUT(env.ngPost->pendingAdmissionRetriesForTest(), 1, 1000);
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM posts")).toInt(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(env.scalar(QStringLiteral("SELECT COUNT(*) FROM posts")).toInt(),
                                  1,
                                  10000);
        QCOMPARE(env.ngPost->pendingAdmissionRetriesForTest(), 0);
    }

    void aCancelThatCannotBeWrittenStartsNothing()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const NgPost::QueueAdmission first = env.ngPost->admitPost(env.post(QStringLiteral("one")),
                                                                   Origin::Cli);
        QVERIFY(first.accepted);
        env.ngPost->postQueue()->setPaused(true); // before the scheduler looks at it
        QVERIFY(env.ngPost->admitPost(env.post(QStringLiteral("two")), Origin::Cli).accepted);
        QVERIFY(env.sql(QStringLiteral("CREATE TRIGGER refuse_removal BEFORE DELETE ON post_queue "
                                       "BEGIN SELECT RAISE(ABORT, 'injected'); END")));
        env.ngPost->cancelAllPostingJobs();
        QTest::qWait(300);
        QCOMPARE(env.ngPost->postQueue()->order().size(), 2);
        QVERIFY(env.ngPost->postQueue()->isPaused()); // nothing started against the request
        QVERIFY(env.ngPost->isPaused());
        QVERIFY(!env.ngPost->cancelingAllForTest()); // it may be asked again
        QCOMPARE(env.mock.receivedArticles().size(), 0);

        QVERIFY(env.sql(QStringLiteral("DROP TRIGGER refuse_removal")));
        env.ngPost->cancelAllPostingJobs();
        QTRY_VERIFY_WITH_TIMEOUT(env.ngPost->postQueue()->order().isEmpty(), 5000);
        QVERIFY(!env.ngPost->postQueue()->isPaused());
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM posts WHERE status='cancelled'"))
                     .toInt(),
                 2);
        QCOMPARE(env.mock.receivedArticles().size(), 0);
    }

    void aCancelWhoseStopIsNotWrittenCanBeAskedAgain()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, { QStringLiteral("--slow-mode-ms"), QStringLiteral("30") }),
                 qPrintable(error));
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(
            env.post(QStringLiteral("long"), 2 * 1024 * 1024),
            Origin::Cli);
        QVERIFY(admission.accepted);
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 0, 15000);
        QVERIFY(env.sql(
            QStringLiteral("CREATE TRIGGER refuse_stop BEFORE UPDATE OF stage ON post_queue WHEN "
                           "NEW.stage='quiescing' BEGIN SELECT RAISE(ABORT, 'injected'); END")));
        env.ngPost->cancelAllPostingJobs();
        QTRY_VERIFY_WITH_TIMEOUT(env.ngPost->queueSchedulerForTest()->isTechnicallyPaused(), 5000);
        QVERIFY(!env.ngPost->cancelingAllForTest()); // Cancel is not stuck
        QVERIFY(env.ngPost->postQueue()->find(admission.postId));
        env.ngPost->cancelAllPostingJobs(); // refused a second time, before any repair
        QTest::qWait(100);
        QVERIFY(!env.ngPost->cancelingAllForTest());
        QVERIFY(env.ngPost->isPaused()); // the transfer is held meanwhile

        QVERIFY(env.sql(QStringLiteral("DROP TRIGGER refuse_stop")));
        env.ngPost->cancelAllPostingJobs(); // asked again: written this time
        QTRY_VERIFY_WITH_TIMEOUT(!env.ngPost->postQueue()->find(admission.postId), 20000);
        QVERIFY(env.scalar(QStringLiteral("SELECT status FROM posts")).toString()
                != QLatin1String("success"));
    }

    void aMonitorStopThatCannotBeWrittenHoldsAutoPosts()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(env.post(
                                                                           QStringLiteral("auto")),
                                                                       Origin::Auto);
        QVERIFY(admission.accepted);
        env.ngPost->postQueue()->setPaused(true); // before the scheduler looks at it
        QVERIFY(env.sql(QStringLiteral("CREATE TRIGGER refuse_removal BEFORE DELETE ON post_queue "
                                       "BEGIN SELECT RAISE(ABORT, 'injected'); END")));
        env.ngPost->closeAllMonitoringJobs();
        env.ngPost->postQueue()->setPaused(false); // what an unrelated resume would do...
        env.ngPost->closeAllMonitoringJobs();      // ...is caught by the next refusal
        QTest::qWait(500);
        QVERIFY(env.ngPost->postQueue()->find(admission.postId));
        QVERIFY(env.ngPost->postQueue()->isPaused());
        QVERIFY(env.ngPost->isPaused());
        QCOMPARE(env.mock.receivedArticles().size(), 0);
    }

    void aMonitorStopHoldsAnAutoTransferItCouldNotStop()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, { QStringLiteral("--slow-mode-ms"), QStringLiteral("30") }),
                 qPrintable(error));
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(
            env.post(QStringLiteral("watched"), 2 * 1024 * 1024),
            Origin::Auto);
        QVERIFY(admission.accepted);
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 0, 15000);
        QVERIFY(env.sql(
            QStringLiteral("CREATE TRIGGER refuse_stop BEFORE UPDATE OF stage ON post_queue WHEN "
                           "NEW.stage='quiescing' BEGIN SELECT RAISE(ABORT, 'injected'); END")));
        env.ngPost->closeAllMonitoringJobs();
        QVERIFY(env.ngPost->postQueue()->isPaused());
        QTest::qWait(500); // what was in flight lands
        const int received = env.settledArticles(); // what was on its way has landed
        QVERIFY(received >= 0);
        QTest::qWait(1000);
        QCOMPARE(env.mock.receivedArticles().size(), received); // held, not going on

        QVERIFY(env.sql(QStringLiteral("DROP TRIGGER refuse_stop")));
        env.ngPost->closeAllMonitoringJobs();
        QTRY_VERIFY_WITH_TIMEOUT(!env.ngPost->postQueue()->find(admission.postId), 20000);
    }

    void aGlobalCancelDropsRefusedAdmissions()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QVERIFY(env.sql(QStringLiteral("CREATE TRIGGER refuse_posts BEFORE INSERT ON posts "
                                       "BEGIN SELECT RAISE(ABORT, 'injected'); END")));
        env.ngPost->setAdmissionRetryBaseMsForTest(200);
        env.ngPost->postMonitoredForTest(env.source(QStringLiteral("refused")));
        QCOMPARE(env.ngPost->pendingAdmissionRetriesForTest(), 1);
        QVERIFY(env.ngPost->hasPostingJobs());
        env.ngPost->cancelAllPostingJobs();
        QCOMPARE(env.ngPost->pendingAdmissionRetriesForTest(), 0);
        QVERIFY(!env.ngPost->cancelingAllForTest());
        QVERIFY(!env.ngPost->hasPostingJobs());
        QVERIFY(!env.ngPost->postQueue()->isPaused());
        QVERIFY(env.sql(QStringLiteral("DROP TRIGGER refuse_posts")));
        QTest::qWait(800); // past the retry it would have made
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM posts")).toInt(), 0);
    }

    void aGlobalCancelDropsRetriesOfAnEngineNeverBuilt()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        env.ngPost->setQueueEngineUnavailableForTest(true);
        env.ngPost->setAdmissionRetryBaseMsForTest(200);
        env.ngPost->postMonitoredForTest(env.source(QStringLiteral("early")));
        QVERIFY(!env.ngPost->postQueue());
        QCOMPARE(env.ngPost->pendingAdmissionRetriesForTest(), 1);
        env.ngPost->cancelAllPostingJobs();
        QCOMPARE(env.ngPost->pendingAdmissionRetriesForTest(), 0);
        QVERIFY(!env.ngPost->cancelingAllForTest());
        QVERIFY(!env.ngPost->hasPostingJobs());
        env.ngPost->setQueueEngineUnavailableForTest(false); // repaired
        QTest::qWait(800);                                   // past the retry it would have made
        QVERIFY(!env.ngPost->postQueue());
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM posts")).toInt(), 0);
        QCOMPARE(env.mock.receivedArticles().size(), 0);
    }

    void anOwnerReleaseIsRetriedUntilWritten()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QVERIFY(env.sql(QStringLiteral(
            "CREATE TRIGGER refuse_release BEFORE UPDATE OF owner_id ON posts WHEN NEW.owner_id "
            "IS NULL BEGIN SELECT RAISE(ABORT, 'injected'); END")));
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(env.post(
                                                                           QStringLiteral("owned")),
                                                                       Origin::Cli);
        QVERIFY(admission.accepted);
        QTRY_VERIFY_WITH_TIMEOUT(!env.ngPost->postQueue()->find(admission.postId), 20000);
        QTest::qWait(300);
        QVERIFY(!env.scalar(QStringLiteral("SELECT owner_id FROM posts")).isNull());
        QVERIFY(env.ngPost->hasPendingReleasesForTest()); // the end waits for it
        QVERIFY(env.sql(QStringLiteral("DROP TRIGGER refuse_release")));
        QTRY_VERIFY_WITH_TIMEOUT(env.scalar(QStringLiteral("SELECT owner_id FROM posts")).isNull(),
                                 10000);
        QVERIFY(!env.ngPost->hasPendingReleasesForTest());
    }

    void aHeldTransferResumesWithoutResending()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") }),
                 qPrintable(error));
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(
            env.post(QStringLiteral("held"), 2 * 1024 * 1024),
            Origin::Cli);
        QVERIFY(admission.accepted);
        const qint64 id = admission.postId;
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 20, 20000);
        queue::PostQueue *queue = env.ngPost->postQueue();
        QVERIFY(queue->setHeld({ id }, true, queue->view()).ok());
        QTRY_VERIFY_WITH_TIMEOUT(queue->find(id) && queue->find(id)->lifecycle == Lifecycle::Queued,
                                 10000);
        QVERIFY(queue->find(id)->held);
        QVERIFY(queue->find(id)->transferManifestEngaged);
        const int beforeResume = env.settledArticles(); // what was on its way has landed
        QVERIFY(beforeResume >= 0);
        QTest::qWait(300);
        QCOMPARE(env.mock.receivedArticles().size(), beforeResume); // held: nothing goes
        QCOMPARE(
            env.scalar(QStringLiteral("SELECT state FROM post_runs WHERE run_no=1")).toString(),
            QStringLiteral("interrupted"));

        QVERIFY(queue->setHeld({ id }, false, queue->view()).ok());
        QTRY_VERIFY_WITH_TIMEOUT(!queue->find(id), 30000);
        QCOMPARE(env.scalar(QStringLiteral("SELECT status FROM posts")).toString(),
                 QStringLiteral("success"));
        const int total = env.scalar(QStringLiteral("SELECT SUM(total_articles) FROM post_files"))
                              .toInt();
        QVERIFY(total > 20);
        // What was confirmed before the hold is not sent again: at most the
        // article in flight at that moment is.
        QVERIFY2(env.mock.receivedArticles().size() <= total + 1,
                 qPrintable(QStringLiteral("%1 received for %2 articles")
                                .arg(env.mock.receivedArticles().size())
                                .arg(total)));
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_runs")).toInt(), 2);
    }

    void aResumedPostKeepsWhatItFroze()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") }),
                 qPrintable(error));
        PostingJobOptions options = env.post(QStringLiteral("frozen"), 2 * 1024 * 1024);
        QVERIFY(QDir().mkpath(env.root + QStringLiteral("/src")));
        const QString nfo = env.root + QStringLiteral("/src/info.nfo");
        QFile file(nfo);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("nfo");
        file.close();
        options.files << QFileInfo(nfo);
        options.inputPaths << nfo;
        options.copyNfoWithNzb = true; // frozen with the post; the configuration says no
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(options, Origin::Cli);
        QVERIFY(admission.accepted);
        const qint64 id = admission.postId;
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 20, 20000);
        queue::PostQueue *queue = env.ngPost->postQueue();
        QVERIFY(queue->setHeld({ id }, true, queue->view()).ok());
        QTRY_VERIFY_WITH_TIMEOUT(queue->find(id) && queue->find(id)->lifecycle == Lifecycle::Queued,
                                 10000);
        // Resumed from what it froze, not from the configuration of the moment.
        QVERIFY(queue->setHeld({ id }, false, queue->view()).ok());
        QTRY_VERIFY_WITH_TIMEOUT(!queue->find(id), 30000);
        QCOMPARE(env.scalar(QStringLiteral("SELECT status FROM posts")).toString(),
                 QStringLiteral("success"));
        QTRY_VERIFY(QFileInfo::exists(env.root + QStringLiteral("/frozen.nfo")));
    }

    void aResumeOfAPreparedSetChecksItsFilesAgain()
    {
#ifdef Q_OS_WIN
        QSKIP("the fake rar tool is a shell script");
#else
        Env env;
        QString error;
        QVERIFY2(env.start(&error, { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") }),
                 qPrintable(error));
        const QString rar = env.root + QStringLiteral("/fakerar");
        {
            QFile script(rar);
            QVERIFY(script.open(QIODevice::WriteOnly));
            script.write("#!/bin/sh\nfor a in \"$@\"; do case \"$a\" in *.rar) t=\"$a\";; esac; "
                         "done\nhead -c 2000000 /dev/zero > \"$t\"\n");
            script.close();
            QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                          | QFileDevice::ExeOwner));
        }
        QVERIFY(QDir().mkpath(env.root + QStringLiteral("/tmp")));
        PostingJobOptions options = env.post(QStringLiteral("rechecked"));
        options.doCompress = true;
        options.rarPath = rar;
        options.rarTool = QStringLiteral("rar");
        options.rarName = QStringLiteral("rechecked-arch");
        options.tmpPath = env.root + QStringLiteral("/tmp");
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(options, Origin::Cli);
        QVERIFY(admission.accepted);
        const qint64 id = admission.postId;
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 20, 30000);
        queue::PostQueue *queue = env.ngPost->postQueue();
        QVERIFY(queue->setHeld({ id }, true, queue->view()).ok());
        QTRY_VERIFY_WITH_TIMEOUT(queue->find(id) && queue->find(id)->lifecycle == Lifecycle::Queued,
                                 10000);
        QVERIFY(queue->find(id)->transferManifestEngaged);
        // Replaced meanwhile by a file of the same size and date: another file.
        const QString archive = QFileInfo(env.root + QStringLiteral("/tmp")).canonicalFilePath()
            + QStringLiteral("/ngpost-%1-g1/archives/rechecked-arch.rar").arg(id);
        const QDateTime mtime = QFileInfo(archive).lastModified();
        // Written before the old one goes, or ext4 can hand it the inode just
        // freed, and it would be the same file again.
        const QString replacement = archive + QStringLiteral(".new");
        {
            QFile again(replacement);
            QVERIFY(again.open(QIODevice::WriteOnly));
            again.write(QByteArray(2000000, '\0'));
            QVERIFY(again.setFileTime(mtime, QFileDevice::FileModificationTime));
        }
        QVERIFY(QFile::remove(archive));
        QVERIFY(QFile::rename(replacement, archive));
        const int before = env.settledArticles(); // what was on its way has landed
        QVERIFY(before >= 0);
        // First the history cannot be read at its activation: a technical
        // pause, its set kept for the next attempt (lot C5.8).
        qputenv("NGPOST_TEST_ARTIFACTS_UNREADABLE", "1");
        // Never left set for the tests that follow, whatever fails here.
        const auto readable = qScopeGuard([] { qunsetenv("NGPOST_TEST_ARTIFACTS_UNREADABLE"); });
        QVERIFY(queue->setHeld({ id }, false, queue->view()).ok());
        QTRY_VERIFY_WITH_TIMEOUT(env.ngPost->queueSchedulerForTest()->isTechnicallyPaused(), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(queue->find(id) && queue->find(id)->lifecycle == Lifecycle::Queued,
                                 10000);
        QVERIFY(!queue->find(id)->artifacts.isNull());
        qunsetenv("NGPOST_TEST_ARTIFACTS_UNREADABLE");
        env.ngPost->resume();
        QTest::qWait(3000);
        // The resume read its set again and refused it: nothing more was sent.
        QVERIFY2(env.mock.receivedArticles().size() <= before + 1,
                 qPrintable(QStringLiteral("%1 sent after the resume")
                                .arg(env.mock.receivedArticles().size() - before)));
        QVERIFY(env.scalar(QStringLiteral("SELECT status FROM posts")).toString()
                != QStringLiteral("success"));
#endif
    }

    void aHeldPostResumesWithAPasswordTheHistoryDoesNotKeep()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error,
                           { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") },
                           QStringLiteral("HISTORY_STORE_PASSWORDS = false\n")),
                 qPrintable(error));
        PostingJobOptions options = env.post(QStringLiteral("secret"), 1024 * 1024);
        options.declaredPassword = QStringLiteral("only-in-memory-77");
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(options, Origin::Cli);
        QVERIFY(admission.accepted);
        const qint64 id = admission.postId;
        QVERIFY(env.scalar(QStringLiteral("SELECT rar_pass FROM posts")).toString().isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 5, 20000);
        queue::PostQueue *queue = env.ngPost->postQueue();
        QVERIFY(queue->setHeld({ id }, true, queue->view()).ok());
        QTRY_VERIFY_WITH_TIMEOUT(queue->find(id) && queue->find(id)->lifecycle == Lifecycle::Queued,
                                 10000);
        QVERIFY(queue->setHeld({ id }, false, queue->view()).ok());
        QTRY_VERIFY_WITH_TIMEOUT(!queue->find(id), 30000);
        QCOMPARE(env.scalar(QStringLiteral("SELECT status FROM posts")).toString(),
                 QStringLiteral("success"));
    }

    void aCloseKeepsTheQueueForARestart()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") }),
                 qPrintable(error));
        const NgPost::QueueAdmission first = env.ngPost->admitPost(env.post(QStringLiteral("first"),
                                                                            2 * 1024 * 1024),
                                                                   Origin::Cli);
        QVERIFY(first.accepted);
        const NgPost::QueueAdmission second = env.ngPost->admitPost(env.post(
                                                                        QStringLiteral("second")),
                                                                    Origin::Cli);
        QVERIFY(second.accepted);
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 5, 20000);
        QSignalSpy closed(env.ngPost.get(), &NgPost::queueClosed);
        env.ngPost->closeQueueKeeping();
        // Nothing is admitted from now on, not even before the close is over.
        QVERIFY(!env.ngPost->admitPost(env.post(QStringLiteral("late")), Origin::Cli).accepted);
        env.ngPost->resume(); // nor started again
        QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 20000);
        QVERIFY(closed.at(0).at(0).toBool());

        PostQueue *queue = env.ngPost->postQueue();
        QCOMPARE(queue->order(), (QList<qint64>{ first.postId, second.postId }));
        QCOMPARE(queue->find(first.postId)->lifecycle, Lifecycle::Queued);
        QVERIFY(queue->find(first.postId)->transferManifestEngaged);
        QVERIFY(!queue->find(first.postId)->held);
        QCOMPARE(env.scalar(QStringLiteral("SELECT state FROM post_runs WHERE post_id=%1 AND "
                                           "run_no=1")
                                .arg(first.postId))
                     .toString(),
                 QStringLiteral("interrupted"));
        QCOMPARE(queue->find(second.postId)->lifecycle, Lifecycle::Queued);
        const int received = env.settledArticles(); // what was on its way has landed
        QVERIFY(received >= 0);
        QTest::qWait(500);
        QCOMPARE(env.mock.receivedArticles().size(), received); // nothing goes on or starts
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM posts")).toInt(), 2);
    }

    void aCloseBeforeTheTransferStartsSendsNothing()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(env.post(QStringLiteral(
                                                                           "unsent")),
                                                                       Origin::Cli);
        QVERIFY(admission.accepted);
        env.ngPost->startQueuedWork(); // activated; its start waits for the event loop
        QCOMPARE(env.ngPost->postQueue()->find(admission.postId)->lifecycle, Lifecycle::Posting);
        QSignalSpy closed(env.ngPost.get(), &NgPost::queueClosed);
        env.ngPost->closeQueueKeeping(); // before that turn
        QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 10000);
        QVERIFY(closed.at(0).at(0).toBool());
        QTest::qWait(500);
        QCOMPARE(env.mock.receivedArticles().size(), 0);
        const QueueEntry *entry = env.ngPost->postQueue()->find(admission.postId);
        QVERIFY(entry);
        QCOMPARE(entry->lifecycle, Lifecycle::Queued);
        QVERIFY(!entry->transferManifestEngaged);
        // The kept runtime never started: no file was registered for a transfer.
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_files")).toInt(), 0);
        QCOMPARE(
            env.scalar(QStringLiteral("SELECT transfer_manifest_complete FROM post_info")).toInt(),
            0);
    }

    void aCloseThatCannotBeWrittenSaysSo()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, { QStringLiteral("--slow-mode-ms"), QStringLiteral("30") }),
                 qPrintable(error));
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(
            env.post(QStringLiteral("kept"), 2 * 1024 * 1024),
            Origin::Cli);
        QVERIFY(admission.accepted);
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 0, 15000);
        QVERIFY(env.sql(
            QStringLiteral("CREATE TRIGGER refuse_stop BEFORE UPDATE OF stage ON post_queue WHEN "
                           "NEW.stage='quiescing' BEGIN SELECT RAISE(ABORT, 'injected'); END")));
        QSignalSpy closed(env.ngPost.get(), &NgPost::queueClosed);
        env.ngPost->closeQueueKeeping();
        QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 5000);
        QVERIFY(!closed.at(0).at(0).toBool()); // never announced as saved
        QVERIFY(env.ngPost->postQueue()->find(admission.postId));
        QVERIFY(env.ngPost->isPaused()); // held; Resume is the way out
        QVERIFY(!env.ngPost->isClosingQueue());

        QVERIFY(env.sql(QStringLiteral("DROP TRIGGER refuse_stop")));
        env.ngPost->closeQueueKeeping(); // asked again: written this time
        QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 2, 20000);
        QVERIFY(closed.at(1).at(0).toBool());
        QCOMPARE(env.ngPost->postQueue()->find(admission.postId)->lifecycle, Lifecycle::Queued);
    }

    void obfuscatedCompressionIsRefusedWhereNoStopCanBeProven()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        // As on macOS: nothing would ever prove its tool gone.
        qputenv("NGPOST_TEST_UNPROVEN_TOOLS", "1");
        const auto proven = qScopeGuard([] { qunsetenv("NGPOST_TEST_UNPROVEN_TOOLS"); });
        const PostingJobOptions options = packedPost(env, QStringLiteral("refused"));
        const QString source = options.files.first().absoluteFilePath();
        const QByteArray before = contentsOf(source);
        const NgPost::QueueAdmission refused = env.ngPost->admitPost(options, Origin::Cli);
        QVERIFY(!refused.accepted);
        QCOMPARE(refused.outcome, NgPost::QueueAdmission::Outcome::Refused);
        QCOMPARE(refused.error, PostingJob::sourceMovesRefusal());
        // Nothing written, nothing reserved, the source as it was.
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM posts")).toInt(), 0);
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_path_refs")).toInt(), 0);
        QCOMPARE(contentsOf(source), before);
        // Compression alone, or obfuscation alone, is still posted.
        PostingJobOptions compressed = options;
        compressed.obfuscateFileName = false;
        compressed.nzbFilePath = env.root + QStringLiteral("/compressed.nzb");
        const NgPost::QueueAdmission accepted = env.ngPost->admitPost(compressed, Origin::Cli);
        QVERIFY2(accepted.accepted, qPrintable(accepted.error));
        env.ngPost->postQueue()->setHeld({ accepted.postId },
                                         true,
                                         env.ngPost->postQueue()->view());
    }

    void aCloseDuringAToolStopsItsTreeAndBringsTheSourcesBack()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("nothing proves the stop of a tool here (lot C5.12b)");
#else
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const QString pidFile = env.root + QStringLiteral("/descendant.pid");
        FakeRar rar(QStringLiteral("linger=%1;sleep=60000").arg(pidFile));
        const PostingJobOptions options = packedPost(env, QStringLiteral("packed"));
        const QString source = options.files.first().absoluteFilePath();
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(options, Origin::Cli);
        QVERIFY(admission.accepted);
        // Its sources aside, its tool running, a descendant of that tool alive.
        QTRY_VERIFY_WITH_TIMEOUT(readPid(pidFile) > 0, 20000);
        const qint64 descendant = readPid(pidFile);
        QVERIFY(!QFileInfo::exists(source));
        QSignalSpy closed(env.ngPost.get(), &NgPost::queueClosed);
        env.ngPost->closeQueueKeeping();
        QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 20000);
        QVERIFY(closed.at(0).at(0).toBool());
        QTRY_VERIFY(!alive(descendant));
        // Back under its name, and recorded so; the stop is the history's.
        QVERIFY(QFileInfo::exists(source));
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_source_moves WHERE "
                                           "state<>'restored'"))
                     .toInt(),
                 0);
        QCOMPARE(env.scalar(QStringLiteral("SELECT tool_state FROM post_artifact_sets")).toString(),
                 QStringLiteral("stopped_verified"));
        const QueueEntry *entry = env.ngPost->postQueue()->find(admission.postId);
        QVERIFY(entry);
        QCOMPARE(entry->lifecycle, Lifecycle::Queued);
        QCOMPARE(env.mock.receivedArticles().size(), 0);
#endif
    }

    void aCloseWhoseToolStopIsNotRecordedReleasesNothing()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("nothing proves the stop of a tool here (lot C5.12b)");
#else
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const QString pidFile = env.root + QStringLiteral("/descendant.pid");
        FakeRar rar(QStringLiteral("linger=%1;sleep=60000").arg(pidFile));
        const PostingJobOptions options = packedPost(env, QStringLiteral("unrecorded"));
        const QString source = options.files.first().absoluteFilePath();
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(options, Origin::Cli);
        QVERIFY(admission.accepted);
        QTRY_VERIFY_WITH_TIMEOUT(readPid(pidFile) > 0, 20000);
        const qint64 descendant = readPid(pidFile);
        // Its proof comes, the history refuses to hold it.
        QVERIFY(env.sql(QStringLiteral(
            "CREATE TRIGGER refuse_proof BEFORE UPDATE OF tool_state ON post_artifact_sets WHEN "
            "NEW.tool_state='stopped_verified' BEGIN SELECT RAISE(ABORT, 'injected'); END")));
        QSignalSpy closed(env.ngPost.get(), &NgPost::queueClosed);
        env.ngPost->closeQueueKeeping();
        QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 20000);
        QVERIFY(!closed.at(0).at(0).toBool()); // never announced as kept
        QTRY_VERIFY(!alive(descendant));
        // Nothing comes back nor goes on a stop the history does not hold.
        QVERIFY(!QFileInfo::exists(source));
        QVERIFY(QDir(QFileInfo(env.root + QStringLiteral("/tmp")).canonicalFilePath()
                     + QStringLiteral("/ngpost-%1-g1").arg(admission.postId))
                    .exists());
        QVERIFY(env.ngPost->postQueue()->find(admission.postId));
        QCOMPARE(env.mock.receivedArticles().size(), 0);
#endif
    }

    void aCloseAfterAnUnprovenStopReleasesNothing()
    {
#ifndef PROVEN_SUPERVISION
        QSKIP("nothing proves the stop of a tool here (lot C5.12b)");
#else
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const QString pidFile = env.root + QStringLiteral("/descendant.pid");
        FakeRar rar(QStringLiteral("linger=%1;sleep=60000").arg(pidFile));
        const PostingJobOptions options = packedPost(env, QStringLiteral("unproven"));
        const QString source = options.files.first().absoluteFilePath();
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(options, Origin::Cli);
        QVERIFY(admission.accepted);
        QTRY_VERIFY_WITH_TIMEOUT(readPid(pidFile) > 0, 20000);
        const qint64 descendant = readPid(pidFile);
        const auto leftBehind = qScopeGuard([descendant] { killPid(descendant); });
        // Its supervisor killed: nothing can prove its tree stopped any more.
        const qint64 supervisor = QJsonDocument::fromJson(
                                      env
                                          .scalar(QStringLiteral(
                                              "SELECT tool_identity_json FROM post_artifact_sets"))
                                          .toString()
                                          .toUtf8())
                                      .object()
                                      .value(QStringLiteral("pid"))
                                      .toString()
                                      .toLongLong();
        QVERIFY(supervisor > 0);
        killPid(supervisor);
        QTRY_COMPARE_WITH_TIMEOUT(
            env.scalar(QStringLiteral("SELECT tool_state FROM post_artifact_sets")).toString(),
            QStringLiteral("unproven"),
            20000);
        QSignalSpy closed(env.ngPost.get(), &NgPost::queueClosed);
        env.ngPost->closeQueueKeeping();
        // Never announced as kept; nothing renamed back nor deleted.
        QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 20000);
        QVERIFY(!closed.at(0).at(0).toBool());
        QVERIFY(!QFileInfo::exists(source));
        QVERIFY(QDir(QFileInfo(env.root + QStringLiteral("/tmp")).canonicalFilePath()
                     + QStringLiteral("/ngpost-%1-g1").arg(admission.postId))
                    .exists());
        QVERIFY(env.ngPost->postQueue()->find(admission.postId));
        QCOMPARE(env.mock.receivedArticles().size(), 0);
#endif
    }

    void aCloseNeverStopsAPostWhoseResultWaits()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QVERIFY(env.sql(QStringLiteral(
            "CREATE TRIGGER refuse_f1 BEFORE UPDATE OF finalization_state ON post_runs WHEN "
            "NEW.finalization_state='nzb_pending' BEGIN SELECT RAISE(ABORT, 'injected'); END")));
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(env.post(
                                                                           QStringLiteral("ended")),
                                                                       Origin::Cli);
        QVERIFY(admission.accepted);
        QTRY_VERIFY_WITH_TIMEOUT(env.ngPost->queueSchedulerForTest()->isTechnicallyPaused(), 15000);
        QSignalSpy closed(env.ngPost.get(), &NgPost::queueClosed);
        env.ngPost->closeQueueKeeping(); // the retry of F1 fails again
        QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 5000);
        QVERIFY(!closed.at(0).at(0).toBool());
        QVERIFY(env.ngPost->postQueue()->find(admission.postId));
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_runs")).toInt(), 1);

        QVERIFY(env.sql(QStringLiteral("DROP TRIGGER refuse_f1")));
        env.ngPost->closeQueueKeeping(); // F1 written: the post ends, it is not kept
        QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 2, 20000);
        QVERIFY(closed.at(1).at(0).toBool());
        QVERIFY(!env.ngPost->postQueue()->find(admission.postId));
        QCOMPARE(env.scalar(QStringLiteral("SELECT status FROM posts")).toString(),
                 QStringLiteral("success"));
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_runs")).toInt(), 1);
    }

    //! A post queued in @p env, posted in full by an earlier session that
    //! ended before its result, its source gone since, restored Finalizing
    //! without any runtime (lot C6.5); the queue left paused.
    //! A post queued in @p env and paused, activated, whose transfer manifest
    //! an earlier attempt engaged and sent in full, its source gone since.
    static void sentInFull(Env &env, const QString &name, qint64 *id)
    {
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(env.post(name), Origin::Cli);
        QVERIFY(admission.accepted);
        *id = admission.postId;
        env.ngPost->pause(); // nothing starts before its restoration
        queue::PostQueue *queue = env.ngPost->postQueue();
        QVERIFY(queue->engineActivate(*id));
        // An earlier session posted all of it, its source gone since, and
        // ended before its result.
        QVERIFY(QFile::remove(env.root + QStringLiteral("/%1.bin").arg(name)));
        QVERIFY(env.sql(QStringLiteral("INSERT INTO post_files(post_id, ordinal, original_path, "
                                       "size_bytes, total_articles, status) VALUES(%1, 1, '%2', "
                                       "20000, 2, 'posted')")
                            .arg(*id)
                            .arg(env.root + QStringLiteral("/%1.bin").arg(name))));
        QVERIFY(env.sql(QStringLiteral("INSERT INTO post_articles(file_id, part, status, msg_id) "
                                       "SELECT id, p.n, 'posted', 'w' || p.n || '@x' FROM "
                                       "post_files, (SELECT 1 AS n UNION SELECT 2) p WHERE "
                                       "post_id=%1")
                            .arg(*id)));
        QVERIFY(env.sql(QStringLiteral("INSERT INTO post_info(post_id, article_size_bytes, "
                                       "transfer_manifest_complete, transfer_manifest_files) "
                                       "VALUES(%1, 16384, 1, 1) ON CONFLICT(post_id) DO UPDATE SET "
                                       "article_size_bytes=16384, transfer_manifest_complete=1, "
                                       "transfer_manifest_files=1")
                            .arg(*id)));
    }

    //! The same, left by an earlier session that ended before its result,
    //! restored Finalizing without any runtime (lot C6.5).
    static void leaveFinalizing(Env &env, const QString &name, qint64 *id)
    {
        QString error;
        sentInFull(env, name, id);
        if (QTest::currentTestFailed())
            return;
        queue::PostQueue *queue = env.ngPost->postQueue();
        PostHistoryStore store(env.dbPath(), false);
        QVERIFY2(store.initialize(&error), qPrintable(error));
        store.setOwnerId(
            env.scalar(QStringLiteral("SELECT owner_id FROM posts WHERE id=%1").arg(*id))
                .toString());
        const auto report = queuerestore::restore(*queue, store, *id);
        QVERIFY2(report.error.isEmpty(), qPrintable(report.error));
        QCOMPARE(report.step, RestoreStep::Finalize);
        QCOMPARE(queue->find(*id)->slot, Slot::None);
    }

    void aKeptPostWithNothingLeftIsFinishedWithoutATransfer()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        qint64 id = 0;
        sentInFull(env, QStringLiteral("kept"), &id);
        if (QTest::currentTestFailed())
            return;
        // Kept as its last confirmations were written: its successor has
        // nothing left to send.
        queue::PostQueue *queue = env.ngPost->postQueue();
        const QString first = queue->find(id)->runId;
        QVERIFY(queue->engineKeepForRestart(id, first, 0, true, false, false));
        const QString successor = queue->find(id)->runId;
        QVERIFY(successor != first);
        QVERIFY(queue->find(id)->transferManifestEngaged);
        // Taken up: never activated, finalized from its history (lot C6.5).
        env.ngPost->resume();
        QTRY_VERIFY_WITH_TIMEOUT(!queue->find(id), 20000);
        const QByteArray nzb = contentsOf(env.root + QStringLiteral("/kept.nzb"));
        QCOMPARE(nzb.count("<segment "), 2);
        QCOMPARE(env.mock.receivedArticles().size(), 0);
        QCOMPARE(env.scalar(QStringLiteral("SELECT result || '/' || end_cause FROM post_runs "
                                           "WHERE run_id='%1'")
                                .arg(successor))
                     .toString(),
                 QStringLiteral("success/normal"));
        QTRY_VERIFY_WITH_TIMEOUT(
            env.scalar(QStringLiteral("SELECT owner_id IS NULL FROM posts WHERE id=%1").arg(id))
                .toBool(),
            10000);
    }

    //! Kept with nothing left to send, but a source of it still away: its
    //! restoration says recover first; never activated, never remembered as
    //! having something left (lot C6.5d).
    void aKeptPostWithASourceAwayIsRecoveredNeverActivated()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        qint64 id = 0;
        sentInFull(env, QStringLiteral("away"), &id);
        if (QTest::currentTestFailed())
            return;
        queue::PostQueue *queue = env.ngPost->postQueue();
        const QString first = queue->find(id)->runId;
        QVERIFY(queue->engineKeepForRestart(id, first, 0, true, false, false));
        const QString successor = queue->find(id)->runId;
        env.scalar(QStringLiteral("INSERT INTO post_source_moves(post_id, run_id, sequence, "
                                  "source_path, staged_path, native_identity_json, state) "
                                  "VALUES(%1, '%2', 0, '/away/s', '/away/s2', '{}', 'moved')")
                       .arg(id)
                       .arg(successor));
        env.ngPost->resume();
        QTRY_COMPARE_WITH_TIMEOUT(queue->find(id) ? queue->find(id)->lifecycle
                                                  : Lifecycle::Finalizing,
                                  Lifecycle::Recovering,
                                  10000);
        QTest::qWait(500);
        QVERIFY(queue->find(id));
        QCOMPARE(queue->find(id)->lifecycle, Lifecycle::Recovering);
        QCOMPARE(env.mock.receivedArticles().size(), 0);
        QVERIFY(!QFileInfo::exists(env.root + QStringLiteral("/away.nzb")));
    }

    // --- start-up restoration (lot C6.6b) --------------------------------------------------

    //! Posts a session queued, nothing sent, then that session gone without
    //! closing anything (a crash): its queue left as it was, its lock released.
    static void queuedThenGone(Env &env, const QStringList &names, QList<qint64> *ids)
    {
        for (const QString &name : names) {
            const NgPost::QueueAdmission admission = env.ngPost->admitPost(env.post(name),
                                                                           Origin::Quick);
            QVERIFY2(admission.accepted, qPrintable(admission.error));
            *ids << admission.postId;
            env.ngPost->pause(); // nothing starts
        }
    }

    static QList<qint64> orderOf(Env &env, Domain domain)
    {
        queue::PostQueue *queue = env.ngPost->postQueue();
        return queue ? queue->order(domain) : QList<qint64>();
    }

    void aRestartRestoresTheQueuePausedWhenAWindowAsks()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QList<qint64> ids;
        queuedThenGone(env, { QStringLiteral("r1"), QStringLiteral("r2") }, &ids);
        if (QTest::currentTestFailed())
            return;
        QVERIFY2(env.reboot(&error), qPrintable(error));
        env.ngPost->restorePersistedQueueForTest(true);
        // The same posts, in their order, paused by the restoration: nothing
        // is sent before the user says so.
        QCOMPARE(orderOf(env, Domain::Session), ids);
        QVERIFY(env.ngPost->queueRestorePausedForTest());
        QVERIFY(env.ngPost->isPaused());
        QCOMPARE(env.settledArticles(), 0);
        env.ngPost->resume();
        QTRY_VERIFY_WITH_TIMEOUT(orderOf(env, Domain::Session).isEmpty(), 30000);
        QVERIFY(QFileInfo::exists(env.root + QStringLiteral("/r1.nzb")));
        QVERIFY(QFileInfo::exists(env.root + QStringLiteral("/r2.nzb")));
    }

    void aDaemonRestartRunsTheQueueUnderAuto()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QList<qint64> ids;
        queuedThenGone(env, { QStringLiteral("a1"), QStringLiteral("a2") }, &ids);
        if (QTest::currentTestFailed())
            return;
        QVERIFY2(env.reboot(&error, QStringLiteral("QUEUE_RESTORE = auto\n")), qPrintable(error));
        env.ngPost->restorePersistedQueueForTest(false);
        QVERIFY(!env.ngPost->queueRestorePausedForTest());
        QTRY_VERIFY_WITH_TIMEOUT(orderOf(env, Domain::Session).isEmpty(), 30000);
        QVERIFY(QFileInfo::exists(env.root + QStringLiteral("/a1.nzb")));
        QVERIFY(QFileInfo::exists(env.root + QStringLiteral("/a2.nzb")));
    }

    //! Without a window, by default, an earlier session's lot is kept apart:
    //! never run, new posts run; once kept apart, it stays so even under
    //! QUEUE_RESTORE = auto at the next start.
    void aDaemonRestartKeepsAnEarlierLotApartByDefault()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QList<qint64> ids;
        queuedThenGone(env, { QStringLiteral("d1"), QStringLiteral("d2") }, &ids);
        if (QTest::currentTestFailed())
            return;
        QVERIFY2(env.reboot(&error, QStringLiteral("QUEUE_RESTORE = paused\n")), qPrintable(error));
        env.ngPost->restorePersistedQueueForTest(false); // paused needs a window: never
        QVERIFY(orderOf(env, Domain::Session).isEmpty());
        QCOMPARE(orderOf(env, Domain::Deferred), ids);
        QVERIFY(!env.ngPost->queueRestorePausedForTest());
        const NgPost::QueueAdmission fresh = env.ngPost->admitPost(env.post(QStringLiteral("d3")),
                                                                   Origin::Cli);
        QVERIFY2(fresh.accepted, qPrintable(fresh.error));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(env.root + QStringLiteral("/d3.nzb")), 30000);
        QTRY_VERIFY_WITH_TIMEOUT(orderOf(env, Domain::Session).isEmpty(), 10000);
        QVERIFY(!QFileInfo::exists(env.root + QStringLiteral("/d1.nzb")));

        QVERIFY2(env.reboot(&error, QStringLiteral("QUEUE_RESTORE = auto\n")), qPrintable(error));
        env.ngPost->restorePersistedQueueForTest(false);
        QVERIFY(orderOf(env, Domain::Session).isEmpty());
        QCOMPARE(orderOf(env, Domain::Deferred), ids);
        QTest::qWait(1000);
        QVERIFY(!QFileInfo::exists(env.root + QStringLiteral("/d1.nzb")));
        QVERIFY(!QFileInfo::exists(env.root + QStringLiteral("/d2.nzb")));
    }

    //! A classic command line run claims nothing: an earlier session's lot
    //! stays in its own queue, with its owner, for a window or a daemon.
    void aClassicRunNeverClaimsAnEarlierLot()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QList<qint64> ids;
        queuedThenGone(env, { QStringLiteral("c1") }, &ids);
        if (QTest::currentTestFailed())
            return;
        const QString earlier = env.scalar(QStringLiteral(
                                               "SELECT queue_id FROM post_queue WHERE post_id=%1")
                                               .arg(ids.first()))
                                    .toString();
        const QString owner = env.scalar(QStringLiteral("SELECT owner_id FROM posts WHERE id=%1")
                                             .arg(ids.first()))
                                  .toString();
        QVERIFY2(env.reboot(&error), qPrintable(error));
        const NgPost::QueueAdmission fresh = env.ngPost->admitPost(env.post(QStringLiteral("c2")),
                                                                   Origin::Cli);
        QVERIFY2(fresh.accepted, qPrintable(fresh.error));
        QCOMPARE(orderOf(env, Domain::Session), QList<qint64>{ fresh.postId });
        QCOMPARE(env.scalar(QStringLiteral("SELECT queue_id FROM post_queue WHERE post_id=%1")
                                .arg(ids.first()))
                     .toString(),
                 earlier);
        QCOMPARE(env.scalar(
                        QStringLiteral("SELECT owner_id FROM posts WHERE id=%1").arg(ids.first()))
                     .toString(),
                 owner);
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(env.root + QStringLiteral("/c2.nzb")), 30000);
        QVERIFY(!QFileInfo::exists(env.root + QStringLiteral("/c1.nzb")));
    }

    //! An inspection of the history with --auto changes nothing of what an
    //! earlier session left: it answers before any restoration (66a.2).
    void anInspectionWithAutoClaimsNothing()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QList<qint64> ids;
        queuedThenGone(env, { QStringLiteral("i1") }, &ids);
        if (QTest::currentTestFailed())
            return;
        const QString sql = QStringLiteral("SELECT queue_id || '/' || COALESCE(owner_id, '') FROM "
                                           "post_queue q JOIN posts p ON p.id=q.post_id WHERE "
                                           "q.post_id=%1")
                                .arg(ids.first());
        const QString before = env.scalar(sql).toString();
        QVERIFY2(env.reboot(&error), qPrintable(error));
        const QString watched = env.root + QStringLiteral("/watched");
        QVERIFY(QDir().mkpath(watched));
        for (const QStringList &command :
             { QStringList{ QStringLiteral("--resume-list") },
               QStringList{ QStringLiteral("--resume-all"), QStringLiteral("--dry-run") } }) {
            // A valid --auto run otherwise: the inspection is what answers.
            const QStringList args = QStringList{ QStringLiteral("tst_NgPostQueue") } + command
                + QStringList{ QStringLiteral("--auto"),
                               watched,
                               QStringLiteral("--gen_par2"),
                               QStringLiteral("--par2_pct"),
                               QStringLiteral("10") };
            QVERIFY(!env.ngPost->parseCommandLineForTest(args));
            QCOMPARE(env.ngPost->errCode(), 0);
            QCOMPARE(env.scalar(sql).toString(), before);
            QVERIFY(!env.ngPost->postQueue());
        }
    }

    //! A resume refused for want of --yes changes nothing in the history: an
    //! earlier build's post stays as it was (66a.8).
    void aResumeRefusedForWantOfYesNormalizesNothing()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const NgPost::QueueAdmission legacy = env.ngPost->admitPost(env.post(QStringLiteral("y1")),
                                                                    Origin::Cli);
        QVERIFY2(legacy.accepted, qPrintable(legacy.error));
        queue::PostQueue *queue = env.ngPost->postQueue();
        QVERIFY(queue->remove({ legacy.postId }, RemovePolicy::Default, queue->view()).ok());
        QVERIFY(env.sql(QStringLiteral("UPDATE posts SET status='posting', owner_id=NULL WHERE "
                                       "id=%1")
                            .arg(legacy.postId)));
        QVERIFY2(env.reboot(&error), qPrintable(error));
        // With --auto too: refused before any restoration (review 68.2).
        const QString watched = env.root + QStringLiteral("/watched-yes");
        QVERIFY(QDir().mkpath(watched));
        QVERIFY(!env.ngPost->parseCommandLineForTest({ QStringLiteral("tst_NgPostQueue"),
                                                       QStringLiteral("--resume-all"),
                                                       QStringLiteral("--auto"),
                                                       watched,
                                                       QStringLiteral("--gen_par2"),
                                                       QStringLiteral("--par2_pct"),
                                                       QStringLiteral("10") }));
        constexpr int kErrHistory = 18; // refused for want of --yes, nothing else
        QCOMPARE(env.ngPost->errCode(), kErrHistory);
        QCOMPARE(env.scalar(
                        QStringLiteral("SELECT status FROM posts WHERE id=%1").arg(legacy.postId))
                     .toString(),
                 QStringLiteral("posting"));
        QVERIFY(!env.ngPost->postQueue()); // nothing taken over
    }

    //! Restarted twice without ever resuming: the same posts, once each; a
    //! post nobody holds, cut while posting, normalized only by a start that
    //! acquires it, never by a read of the history.
    void aRepeatedRestartNeverDuplicatesAndNormalizesOnlyWhatItAcquires()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QList<qint64> ids;
        queuedThenGone(env, { QStringLiteral("t1"), QStringLiteral("t2") }, &ids);
        if (QTest::currentTestFailed())
            return;
        // An earlier build's post cut while posting, nobody's, out of any queue.
        const NgPost::QueueAdmission legacy = env.ngPost->admitPost(env.post(
                                                                        QStringLiteral("legacy")),
                                                                    Origin::Cli);
        QVERIFY2(legacy.accepted, qPrintable(legacy.error));
        queue::PostQueue *queue = env.ngPost->postQueue();
        QVERIFY(queue->remove({ legacy.postId }, RemovePolicy::Default, queue->view()).ok());
        QVERIFY(env.sql(QStringLiteral("UPDATE posts SET status='posting', owner_id=NULL WHERE "
                                       "id=%1")
                            .arg(legacy.postId)));
        for (int start = 0; start < 2; ++start) {
            QVERIFY2(env.reboot(&error), qPrintable(error));
            // A read of the history normalizes nothing (lot C6.6b).
            if (start == 0)
                QCOMPARE(env.scalar(QStringLiteral("SELECT status FROM posts WHERE id=%1")
                                        .arg(legacy.postId))
                             .toString(),
                         QStringLiteral("posting"));
            env.ngPost->restorePersistedQueueForTest(true);
            QCOMPARE(orderOf(env, Domain::Session), ids);
            QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_queue")).toInt(), 2);
        }
        QCOMPARE(env.scalar(
                        QStringLiteral("SELECT status FROM posts WHERE id=%1").arg(legacy.postId))
                     .toString(),
                 QStringLiteral("cancelled"));
        QCOMPARE(env.settledArticles(), 0);
    }

    //! A post finished and let go of before a restart: nothing of it is taken
    //! up again, its NZB the same, nothing sent.
    void aRestartAfterAFinishedPostTouchesNothing()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const NgPost::QueueAdmission done = env.ngPost->admitPost(env.post(QStringLiteral("f1")),
                                                                  Origin::Cli);
        QVERIFY2(done.accepted, qPrintable(done.error));
        const QString nzbPath = env.root + QStringLiteral("/f1.nzb");
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(nzbPath)
                                     && orderOf(env, Domain::Session).isEmpty(),
                                 30000);
        QTRY_VERIFY_WITH_TIMEOUT(env.scalar(QStringLiteral(
                                                "SELECT owner_id IS NULL FROM posts WHERE id=%1")
                                                .arg(done.postId))
                                     .toBool(),
                                 10000);
        const QByteArray nzb = contentsOf(nzbPath);
        const int sent = env.settledArticles();
        QVERIFY2(env.reboot(&error), qPrintable(error));
        env.ngPost->restorePersistedQueueForTest(true);
        QVERIFY(orderOf(env, Domain::Session).isEmpty());
        QVERIFY(!env.ngPost->queueRestorePausedForTest());
        QCOMPARE(contentsOf(nzbPath), nzb);
        QCOMPARE(env.settledArticles(), sent);
        QVERIFY(env.scalar(QStringLiteral("SELECT owner_id IS NULL FROM posts WHERE id=%1")
                               .arg(done.postId))
                    .toBool());
    }

    //! The history refused to hand an earlier lot over: the queue stays paused,
    //! and resuming it asks again, with the same owner and queue.
    void aClaimRefusedIsAskedAgainWhenTheQueueResumes()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QList<qint64> ids;
        queuedThenGone(env, { QStringLiteral("g1") }, &ids);
        if (QTest::currentTestFailed())
            return;
        QVERIFY2(env.reboot(&error), qPrintable(error));
        QVERIFY(env.sql(QStringLiteral("CREATE TRIGGER refuse_claim BEFORE UPDATE ON post_queue "
                                       "BEGIN SELECT RAISE(ABORT, 'injected'); END")));
        env.ngPost->restorePersistedQueueForTest(true);
        QVERIFY(orderOf(env, Domain::Session).isEmpty());
        QVERIFY(env.ngPost->queueRestorePausedForTest());
        // Still refused: resuming leaves it paused.
        env.ngPost->resume();
        QVERIFY(env.ngPost->queueRestorePausedForTest());
        QVERIFY(orderOf(env, Domain::Session).isEmpty());
        QVERIFY(env.sql(QStringLiteral("DROP TRIGGER refuse_claim")));
        env.ngPost->resume();
        QVERIFY(!env.ngPost->queueRestorePausedForTest());
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(env.root + QStringLiteral("/g1.nzb")), 30000);
    }

    //! The lot was taken over, then the queue could not be read: nothing it
    //! holds starts at the next admission; restored, it waits for the user,
    //! and Resume is there even before anything was queued (66a.1, 66a.4).
    void aRestorationThatCouldNotLoadNeverRunsTheLotUnasked()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QList<qint64> ids;
        queuedThenGone(env, { QStringLiteral("l1") }, &ids);
        if (QTest::currentTestFailed())
            return;
        QVERIFY2(env.reboot(&error), qPrintable(error));
        env.ngPost->failNextQueueLoadForTest();
        env.ngPost->restorePersistedQueueForTest(true);
        QVERIFY(!env.ngPost->postQueue());
        QVERIFY(env.ngPost->restorationIncomplete());
        QVERIFY(env.ngPost->isPaused());
        // A new post: the queue is built, the earlier lot with it, all paused.
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(env.post(
                                                                           QStringLiteral("l2")),
                                                                       Origin::Quick);
        QVERIFY2(admission.accepted, qPrintable(admission.error));
        QVERIFY(!env.ngPost->restorationIncomplete());
        QCOMPARE(orderOf(env, Domain::Session), (QList<qint64>{ ids.first(), admission.postId }));
        // Its banner as a start would show it (review 68.5).
        QCOMPARE(env.ngPost->restoredLot(), QList<qint64>{ ids.first() });
        QVERIFY(env.ngPost->restoreBannerWanted());
        QTest::qWait(500);
        QCOMPARE(env.settledArticles(), 0);
        env.ngPost->resume();
        QTRY_VERIFY_WITH_TIMEOUT(orderOf(env, Domain::Session).isEmpty(), 30000);
        QVERIFY(QFileInfo::exists(env.root + QStringLiteral("/l1.nzb")));
    }

    //! A "post now" an earlier session asked is never replayed as its lot
    //! comes back, and the restoration says so (66c.7).
    void aPostNowOfAnEarlierSessionIsSaidNotReplayed()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QList<qint64> ids;
        queuedThenGone(env, { QStringLiteral("p1"), QStringLiteral("p2") }, &ids);
        if (QTest::currentTestFailed())
            return;
        QVERIFY(env.sql(QStringLiteral("INSERT INTO post_queue_intents(intent_id, queue_id, "
                                       "target_post_id, target_recipe_revision, active_run_id, "
                                       "state, created_at) SELECT 'gone-intent', queue_id, %2, 0, "
                                       "run_id, 'pending', '2026-12-01T00:00:00' FROM post_queue "
                                       "WHERE post_id=%1")
                            .arg(ids.first())
                            .arg(ids.last())));
        QVERIFY2(env.reboot(&error), qPrintable(error));
        env.ngPost->restorePersistedQueueForTest(true);
        QVERIFY(env.ngPost->restoreIntentDropped());
        QCOMPARE(orderOf(env, Domain::Session), ids); // their order, not the intent's
        QVERIFY(env.ngPost->postQueue()->intent().isNull());
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_queue_intents")).toInt(), 0);
        env.ngPost->dismissRestoreBanner();
        QVERIFY(!env.ngPost->restoreIntentDropped());
    }

    //! A restored lot is set aside whole or not at all: one post whose
    //! settings cannot be read keeps it in the queue, paused, said (66d.6).
    void aRestoredLotIsSetAsideWholeOrNotAtAll()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QList<qint64> ids;
        queuedThenGone(env, { QStringLiteral("d1"), QStringLiteral("d2") }, &ids);
        if (QTest::currentTestFailed())
            return;
        QVERIFY2(env.reboot(&error), qPrintable(error));
        QVERIFY(env.sql(QStringLiteral("UPDATE post_queue SET options_json='{' WHERE post_id=%1")
                            .arg(ids.last())));
        env.ngPost->restorePersistedQueueForTest(true);
        QCOMPARE(env.ngPost->postQueue()->find(ids.last())->blocked.code,
                 QStringLiteral("options_unreadable"));
        // Tried again, it stays so: the defaults never written in their place.
        QCOMPARE(env.ngPost->postQueue()
                     ->revalidate(ids.last(), env.ngPost->postQueue()->view())
                     .errorCode,
                 QStringLiteral("options_unreadable"));
        QCOMPARE(env.scalar(QStringLiteral("SELECT options_json FROM post_queue WHERE post_id=%1")
                                .arg(ids.last()))
                     .toString(),
                 QStringLiteral("{"));
        QString why;
        QVERIFY(!env.ngPost->deferRestoredLot(&why));
        QVERIFY2(why.contains(QStringLiteral("cannot be read")), qPrintable(why));
        QCOMPARE(orderOf(env, Domain::Session), ids); // nothing moved
        QVERIFY(orderOf(env, Domain::Deferred).isEmpty());
        QVERIFY(env.ngPost->queueRestorePausedForTest());
        // Taken out, the rest goes aside.
        QVERIFY(env.ngPost->postQueue()
                    ->remove({ ids.last() }, RemovePolicy::Default, env.ngPost->postQueue()->view())
                    .ok());
        QVERIFY2(env.ngPost->deferRestoredLot(&why), qPrintable(why));
        QCOMPARE(orderOf(env, Domain::Deferred), QList<qint64>{ ids.first() });
    }

    //! The PAR2 engine a queued post runs: a wrapper with a name that says
    //! nothing, chosen by the configuration, is kept for its family; a file
    //! named after another engine never runs a frozen family (69.4, 71.1).
    void aQueuedPostRunsThePar2EngineOfItsFamily()
    {
        Env env;
        const QString root = env.sandbox.rootPath();
#ifdef Q_OS_WIN
        const QString suffix = QStringLiteral(".exe");
#else
        const QString suffix;
#endif
        const auto executable = [](const QString &path) {
            QFile file(path);
            if (!file.open(QIODevice::WriteOnly))
                return false;
            file.write("#!/bin/sh\nexit 0\n");
            file.close();
            return file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                       | QFileDevice::ExeOwner);
        };
        const QString wrapper = root + QStringLiteral("/par2-wrapper") + suffix;
        const QString parpar = root + QStringLiteral("/parpar") + suffix;
        QVERIFY(executable(wrapper) && executable(parpar));
        QString error;
        QVERIFY2(env.start(&error,
                           {},
                           QStringLiteral(
                               "PAR2_TOOL = parpar\nPAR2_SOURCE = custom\nPAR2_PATH = %1\n")
                               .arg(wrapper)),
                 qPrintable(error));
        PersistedQueueOptions recipe;
        recipe.par2Family = QStringLiteral("parpar");
        PostingJobOptions job;
        job.doPar2 = true;
        job.par2Tool = par2::Tool::ParPar;
        job.par2Path = wrapper;
        job.par2PathConfigured = true;
        env.ngPost->runtimeToolsForTest(recipe, job);
        QCOMPARE(job.par2Path, wrapper);
        // ParPar by its name, for a recipe frozen on par2cmdline: never run.
        recipe.par2Family = QStringLiteral("par2cmdline");
        PostingJobOptions other;
        other.doPar2 = true;
        other.par2Tool = par2::Tool::Par2cmdline;
        other.par2Path = parpar;
        env.ngPost->runtimeToolsForTest(recipe, other);
        QVERIFY(other.par2Path != parpar);
    }

    void aFileReplacedWhileAskedIsNotQueuedForIt_data()
    {
        QTest::addColumn<QString>("how");
        QTest::newRow("rewritten") << QStringLiteral("rewritten");
        QTest::newRow("renamed over, same size and time") << QStringLiteral("renamed");
        QTest::newRow("behind its link, same size and time") << QStringLiteral("link"); // 74.1
    }

    //! A file replaced while its admission asked is another post, even one of
    //! the same size and time, or behind the same link: never queued in its
    //! place (reviews 73.1, 74.1).
    void aFileReplacedWhileAskedIsNotQueuedForIt()
    {
        QFETCH(QString, how);
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        PostingJobOptions options = env.post(QStringLiteral("replaced"));
        const QString path = options.files.first().absoluteFilePath();
        if (how == QLatin1String("link")) {
#ifdef Q_OS_WIN
            QSKIP("a symbolic link needs a privilege Windows rarely grants");
#else
            const QString link = env.root + QStringLiteral("/replaced-link.bin");
            QVERIFY(QFile::link(path, link));
            options.files = { QFileInfo(link) };
            options.inputPaths = { link };
#endif
        }
        bool replaced = false;
        env.ngPost->setDuringAdmissionQuestionForTest([&path, &replaced, &how] {
            if (how != QLatin1String("rewritten")) {
                replaced = replaceKeepingSizeAndTime(path); // the link's target, for a link
                return;
            }
            QFile again(path);
            if (again.open(QIODevice::WriteOnly)) {
                replaced = again.write(QByteArray(12345, 'b')) == 12345; // another size
                again.close();
            }
        });
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(options, Origin::Cli);
        env.ngPost->setDuringAdmissionQuestionForTest({});
        QVERIFY(replaced);
        QVERIFY(!admission.accepted);
        QVERIFY2(admission.error.contains(QStringLiteral("changed while")),
                 qPrintable(admission.error));
        QVERIFY(!env.ngPost->postQueue() || env.ngPost->postQueue()->order().isEmpty());
    }

    void aSourceReplacedWhileTheHistoryIsBusyIsNotRecordedForIt_data()
    {
        QTest::addColumn<bool>("folderOverItsLink");
        QTest::newRow("a file, same size and time") << false;
        QTest::newRow("a folder moved over the link to it") << true; // 77.1
    }

    //! A source replaced while its admission waited for the history, another
    //! process holding it, after every check ngPost makes itself: never
    //! recorded for this post, even the very folder a link led to, moved over
    //! that link (reviews 75.1, 76.5, 77.1).
    void aSourceReplacedWhileTheHistoryIsBusyIsNotRecordedForIt()
    {
        QFETCH(bool, folderOverItsLink);
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        PostingJobOptions options = env.post(QStringLiteral("busy"));
        const QString path = options.files.first().absoluteFilePath();
        const QString folder = env.root + QStringLiteral("/real-folder");
        const QString link = env.root + QStringLiteral("/linked-folder");
        std::function<bool()> replace = [path] { return replaceKeepingSizeAndTime(path); };
        if (folderOverItsLink) {
#ifdef Q_OS_WIN
            QSKIP("a symbolic link needs a privilege Windows rarely grants");
#else
            QVERIFY(QDir().mkpath(folder));
            QVERIFY(QFile::copy(path, folder + QStringLiteral("/inside.bin")));
            QVERIFY(QFile::link(folder, link));
            options.files = { QFileInfo(link) };
            options.inputPaths = { link };
            replace = [folder, link] { return QFile::remove(link) && QDir().rename(folder, link); };
#endif
        }
        const QString database = env.dbPath();
        std::atomic<int> held{ 0 };         // 1 held, -1 could not
        std::atomic<bool> checked{ false }; // the admission made its own checks
        bool replaced = false;
        std::thread other([&] {
            const QString name = QUuid::createUuid().toString();
            {
                QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
                db.setDatabaseName(database);
                // Opened before any query, as Qt requires (reviews 97.1, 98.1).
                std::optional<QSqlQuery> q;
                if (db.open())
                    q.emplace(db);
                if (!q || !q->exec(QStringLiteral("BEGIN IMMEDIATE"))) {
                    held = -1;
                } else {
                    held = 1;
                    for (int waited = 0; !checked && waited < 3000; waited += 5)
                        QThread::msleep(5);
                    replaced = checked && replace();
                    q->exec(QStringLiteral("COMMIT"));
                }
            }
            QSqlDatabase::removeDatabase(name);
        });
        while (held == 0)
            QThread::msleep(5);
        env.ngPost->setBeforeQueueCommitForTest([&checked] { checked = true; });
        const NgPost::QueueAdmission admission = held == 1
            ? env.ngPost->admitPost(options, Origin::Cli)
            : NgPost::QueueAdmission{};
        env.ngPost->setBeforeQueueCommitForTest({});
        other.join();
        QCOMPARE(held.load(), 1);
        QVERIFY(replaced);
        QVERIFY(!admission.accepted);
        // Refused by the check made under the history's lock, nothing before.
        QVERIFY2(admission.error.contains(QStringLiteral("changed while ngPost was queuing it")),
                 qPrintable(admission.error));
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM posts")).toInt(), 0);
    }

    //! A monitored file is checked against what arrived, not against what its
    //! path names when its admission starts (review 76.1).
    void anAdmissionComparesToWhatArrived()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const PostingJobOptions options = env.post(QStringLiteral("arrived"));
        const QString path = options.files.first().absoluteFilePath();
        const PathIdentity arrived = PathIdentity::of(path);
        QVERIFY(replaceKeepingSizeAndTime(path)); // before the admission reads anything
        const QHash<QString, PathIdentity> arrivedAs{ { path, arrived } };
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(options,
                                                                       Origin::Auto,
                                                                       0,
                                                                       nullptr,
                                                                       0,
                                                                       &arrivedAs);
        QVERIFY(!admission.accepted);
        QVERIFY2(admission.error.contains(QStringLiteral("changed while")),
                 qPrintable(admission.error));
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM posts")).toInt(), 0);
    }

    //! A folder that gains an entry while its admission asks is still the same
    //! folder: its content is the one it has when it is queued (review 75.4).
    void aFolderGainingAnEntryWhileAskedIsStillQueued()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const QString folder = env.root + QStringLiteral("/growing");
        QVERIFY(QDir().mkpath(folder));
        {
            QFile first(folder + QStringLiteral("/first.bin"));
            QVERIFY(first.open(QIODevice::WriteOnly));
            first.write(QByteArray(20000, 'f'));
        }
        PostingJobOptions options = env.post(QStringLiteral("growing-unused"));
        options.files = { QFileInfo(folder) };
        options.inputPaths = { folder };
        options.nzbFilePath = env.root + QStringLiteral("/growing.nzb");
        bool added = false;
        env.ngPost->setDuringAdmissionQuestionForTest([&folder, &added] {
            QFile second(folder + QStringLiteral("/second.bin"));
            added = second.open(QIODevice::WriteOnly) && second.write("2") == 1;
        });
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(options, Origin::Cli);
        env.ngPost->setDuringAdmissionQuestionForTest({});
        QVERIFY(added);
        QVERIFY2(admission.accepted, qPrintable(admission.error));
    }

    void aCommandLinePostNotAdmittedNeverSucceeds_data()
    {
        QTest::addColumn<bool>("changed");
        QTest::addColumn<int>("code");
        QTest::newRow("its file changed while asked") << true << 17; // ERR_INPUT_READ
        QTest::newRow("its history unavailable") << false << 18;     // ERR_HISTORY
    }

    //! A command line post that is not queued never exits with success,
    //! whatever refused it (review 74.4).
    void aCommandLinePostNotAdmittedNeverSucceeds()
    {
        QFETCH(bool, changed);
        QFETCH(int, code);
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const QFileInfo file = env.source(QStringLiteral("cli-refused"));
        const QString path = file.absoluteFilePath();
        const QString nzb = env.root + QStringLiteral("/cli-refused.nzb");
        bool replaced = false;
        if (changed)
            env.ngPost->setDuringAdmissionQuestionForTest(
                [&path, &replaced] { replaced = replaceKeepingSizeAndTime(path); });
        else
            env.ngPost->setQueueEngineUnavailableForTest(true);
        QCOMPARE(env.ngPost->errCode(), 0);
        QVERIFY(!env.ngPost->parseCommandLineForTest({ QStringLiteral("tst_NgPostQueue"),
                                                       QStringLiteral("--input"),
                                                       path,
                                                       QStringLiteral("--output"),
                                                       nzb }));
        env.ngPost->setDuringAdmissionQuestionForTest({});
        env.ngPost->setQueueEngineUnavailableForTest(false);
        QCOMPARE(replaced, changed);
        QCOMPARE(env.ngPost->errCode(), code);
        QVERIFY(!QFileInfo::exists(nzb));
    }

    void anOlderHistoryIsUpgradedOnTheCommandLineWithTheUsersWordOnly_data()
    {
        QTest::addColumn<QStringList>("options");
        QTest::addColumn<QString>("typed"); // null: nobody to ask
        QTest::addColumn<bool>("upgraded");
        QTest::addColumn<int>("backups");
        const int refused = 18; // ERR_HISTORY
        QTest::addColumn<int>("code");
        const QStringList post{ QStringLiteral("--input"), QStringLiteral("@file") };
        const QStringList backup{ QStringLiteral("--upgrade_history"), QStringLiteral("backup") };
        QTest::newRow("nobody to ask") << post << QString() << false << 0 << refused;
        QTest::newRow("history, nobody to ask")
            << QStringList{ QStringLiteral("--history") } << QString() << false << 0 << refused;
        QTest::newRow("typed no") << post << QStringLiteral("no") << false << 0 << refused;
        QTest::newRow("nothing typed") << post << QStringLiteral("") << false << 0 << refused;
        QTest::newRow("typed yes")
            << QStringList{ QStringLiteral("--history") } << QStringLiteral("y") << true << 1 << 0;
        QTest::newRow("agreed beforehand") << post + backup << QString() << true << 1 << 0;
        QTest::newRow("upgrade alone") << backup << QString() << true << 1 << 0;
        QTest::newRow("without a backup")
            << QStringList{ QStringLiteral("--upgrade-history"), QStringLiteral("no_backup") }
            << QString() << true << 0 << 0;
        QTest::newRow("not a choice")
            << post + QStringList{ QStringLiteral("--upgrade_history"), QStringLiteral("maybe") }
            << QStringLiteral("y") << false << 0 << 3; // ERR_WRONG_ARG
    }
    void anOlderHistoryIsUpgradedOnTheCommandLineWithTheUsersWordOnly()
    {
        QFETCH(QStringList, options);
        QFETCH(QString, typed);
        QFETCH(bool, upgraded);
        QFETCH(int, backups);
        QFETCH(int, code);
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        const QString history = env.dbPath();
        QVERIFY(env.bootOnOlderHistory(3));
        const QFileInfo file = env.source(QStringLiteral("old-history"));
        options.replaceInStrings(QStringLiteral("@file"), file.absoluteFilePath());
        const bool posts = options.contains(QStringLiteral("--input"));
        if (posts)
            options << QStringLiteral("--output") << env.root + QStringLiteral("/old-history.nzb");
        env.ngPost->setUpgradeAnswerForTest(typed.isNull() ? std::nullopt
                                                           : std::optional<QString>(typed));
        const bool runs = env.ngPost->parseCommandLineForTest(
            QStringList{ QStringLiteral("tst_NgPostQueue") } + options);
        QCOMPARE(runs, posts && upgraded);
        QCOMPARE(env.ngPost->errCode(), code);
        const QFileInfo place(history);
        QCOMPARE(place.dir().entryList({ place.fileName() + QStringLiteral(".v5-backup*") }).size(),
                 backups);
        if (runs)
            QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 0, 20000);
        env.ngPost.reset();
        const auto value = [&history](const char *sql) {
            return oldhistory::value(history, QLatin1String(sql)).toString();
        };
        QCOMPARE(value("SELECT value FROM schema_meta WHERE key='version'"),
                 upgraded ? QString::number(PostHistoryStore::kSchemaVersion)
                          : QStringLiteral("5"));
        QCOMPARE(value("SELECT COUNT(*) FROM posts WHERE rar_pass='secret-' || id"),
                 QStringLiteral("3"));
        if (!upgraded)
            QCOMPARE(env.mock.receivedArticles().size(), 0);
    }

    void anUnreadableHistoryIsNoSuccessOfItsUpgrade()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QVERIFY(env.bootOnOlderHistory(1));
        const QString broken = env.root + QStringLiteral("/broken.db");
        QFile file(broken);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArray(4096, 'x'));
        file.close();
        QVERIFY(!env.ngPost->parseCommandLineForTest({ QStringLiteral("tst_NgPostQueue"),
                                                       QStringLiteral("--upgrade_history"),
                                                       QStringLiteral("backup"),
                                                       QStringLiteral("--post_db"),
                                                       broken }));
        QCOMPARE(env.ngPost->errCode(), 18); // ERR_HISTORY
    }

    //! In the folder of --auto --rm_posted, they were posted, then deleted.
    void theHistoryAndItsBackupAreNeverPicked()
    {
        for (const bool engine : { true, false }) {
            Env env;
            env.queueEngine = engine;
            QString error;
            QVERIFY2(env.start(&error), qPrintable(error));
            QVERIFY(env.bootOnOlderHistory(2));
            const QString folder = env.root + QStringLiteral("/auto");
            QVERIFY(QDir().mkpath(folder));
            const QString history = folder + QStringLiteral("/h.db");
            QVERIFY(oldhistory::write(history, 5, 2));
            env.ngPost->parseCommandLineForTest({ QStringLiteral("tst_NgPostQueue"),
                                                  QStringLiteral("--post_db"),
                                                  history,
                                                  QStringLiteral("--upgrade_history"),
                                                  QStringLiteral("backup"),
                                                  QStringLiteral("--auto"),
                                                  folder,
                                                  QStringLiteral("--compress"),
                                                  QStringLiteral("--rm_posted") });
            QVERIFY(QFile::exists(history + QStringLiteral(".v5-backup")));
            QVERIFY(!env.ngPost->hasPostingJobs());
        }
    }

    //! The historical engine watched its folders before the question.
    void nothingIsWatchedBeforeTheHistoryIsAgreedUpon()
    {
        for (const bool engine : { true, false }) {
            Env env;
            env.queueEngine = engine;
            QString error;
            QVERIFY2(env.start(&error), qPrintable(error));
            QVERIFY(env.bootOnOlderHistory(2));
            const QString folder = env.root + QStringLiteral("/watched");
            QVERIFY(QDir().mkpath(folder));
            env.ngPost->setUpgradeAnswerForTest(QStringLiteral("no"));
            QVERIFY(!env.ngPost->parseCommandLineForTest({ QStringLiteral("tst_NgPostQueue"),
                                                           QStringLiteral("--monitor"),
                                                           folder,
                                                           QStringLiteral("--compress") }));
            QCOMPARE(env.ngPost->errCode(), 18); // ERR_HISTORY
            QVERIFY(!env.ngPost->isMonitoringForTest());
        }
    }

    //! Whatever asks for the history without the question before it: refused.
    void noWayRoundTheQuestionConvertsAnOlderHistory()
    {
        for (const bool engine : { true, false }) {
            Env env;
            env.queueEngine = engine;
            QString error;
            QVERIFY2(env.start(&error), qPrintable(error));
            QVERIFY(env.bootOnOlderHistory(2));
            QVERIFY(!env.ngPost->ensureHistoryStoreForTest());
            env.ngPost->restorePersistedQueueForTest(false);
            const QString history = env.dbPath();
            env.ngPost.reset();
            QCOMPARE(oldhistory::value(history,
                                       QStringLiteral("SELECT value FROM schema_meta WHERE "
                                                      "key='version'"))
                         .toString(),
                     QStringLiteral("5"));
        }
    }

    void aConfiguredPar2WrapperRunsWithItsEngineArguments_data()
    {
        QTest::addColumn<bool>("throughCli");
        QTest::newRow("PAR2_PATH") << false;
        QTest::newRow("--par2_path") << true; // review 73.3
    }

    //! End to end, from the configuration or from --par2_path: a wrapper with
    //! a neutral name chosen for ParPar is what a queued post runs, with
    //! ParPar's arguments (reviews 72.2, 73.3).
    void aConfiguredPar2WrapperRunsWithItsEngineArguments()
    {
        QFETCH(bool, throughCli);
        Env env;
        const QString root = env.sandbox.rootPath();
#ifdef Q_OS_WIN
        const QString wrapper = root + QStringLiteral("/par2-wrapper.exe");
#else
        const QString wrapper = root + QStringLiteral("/par2-wrapper");
#endif
        QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), wrapper));
        const QString argsFile = root + QStringLiteral("/wrapper.args");
        qputenv("NGPOST_FAKE_TOOLS", "1");
        qputenv("NGPOST_FAKE_PAR2",
                QStringLiteral("args=%1;write=4000").arg(argsFile).toLocal8Bit());
        const auto unset = qScopeGuard([] {
            qunsetenv("NGPOST_FAKE_TOOLS");
            qunsetenv("NGPOST_FAKE_PAR2");
        });
        QVERIFY(QDir().mkpath(root + QStringLiteral("/tmp")));
        QString error;
        const QString tmp = QStringLiteral("TMP_DIR = %1\n").arg(root + QStringLiteral("/tmp"));
        QVERIFY2(env.start(&error,
                           {},
                           throughCli ? QStringLiteral("PAR2_TOOL = parpar\n") + tmp
                                      : QStringLiteral("PAR2_TOOL = parpar\nPAR2_SOURCE = custom\n"
                                                       "PAR2_PATH = %1\n")
                                            .arg(wrapper)
                                   + tmp),
                 qPrintable(error));
        const QFileInfo file = env.source(QStringLiteral("wrapped"));
        const QString nzb = root + QStringLiteral("/wrapped.nzb");
        if (throughCli) {
            // A command line run, the wrapper given by its option only.
            QVERIFY(env.ngPost->parseCommandLineForTest({ QStringLiteral("tst_NgPostQueue"),
                                                          QStringLiteral("--input"),
                                                          file.absoluteFilePath(),
                                                          QStringLiteral("--output"),
                                                          nzb,
                                                          QStringLiteral("--gen_par2"),
                                                          QStringLiteral("--par2_pct"),
                                                          QStringLiteral("10"),
                                                          QStringLiteral("--par2_path"),
                                                          wrapper }));
        } else {
            PostingJobOptions options = env.ngPost->monitoredPostOptionsForTest(file);
            options.doCompress = false;
            options.doPar2 = true;
            options.files = { file };
            options.inputPaths = { file.absoluteFilePath() };
            options.nzbFilePath = nzb;
            QCOMPARE(options.par2Path, wrapper);
            const NgPost::QueueAdmission admission = env.ngPost->admitPost(options, Origin::Cli);
            QVERIFY2(admission.accepted, qPrintable(admission.error));
        }
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(nzb), 30000);
        QFile recorded(argsFile);
        QVERIFY(recorded.open(QIODevice::ReadOnly | QIODevice::Text)); // \r\n on Windows (73.2)
        const QStringList lines = QString::fromLocal8Bit(recorded.readAll())
                                      .split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        // ParPar's "-r<n>%" and "-o", never par2cmdline's "c" verb.
        QVERIFY2(!lines.filter(QRegularExpression(QStringLiteral("^-r\\d+%$"))).isEmpty()
                     && lines.contains(QStringLiteral("-o")),
                 qPrintable(lines.join(QLatin1Char(' '))));
        QVERIFY(!lines.contains(QStringLiteral("c")));
    }

    //! An edit of a prepared post asks to make its archives again only when
    //! what they are made of changes: not for its NZB, nor for keeping them
    //! (lot C7a.7a, arbitrage 79.2).
    void anEditRedoesAPreparedSetOnlyWhenItsArchivesChange()
    {
#ifdef Q_OS_WIN
        QSKIP("the fake archiver here is a shell script");
#else
        Env env;
        QString error;
        QVERIFY2(env.start(&error,
                           { QStringLiteral("--slow-mode-ms"), QStringLiteral("40") },
                           QStringLiteral("PREPARE_PACKING = true\n")),
                 qPrintable(error));
        const QString rar = env.root + QStringLiteral("/fakerar");
        {
            QFile script(rar);
            QVERIFY(script.open(QIODevice::WriteOnly));
            script.write("#!/bin/sh\nfor a in \"$@\"; do case \"$a\" in *.rar) t=\"$a\";; esac; "
                         "done\nhead -c 200000 /dev/zero > \"$t\"\n");
            script.close();
            QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                          | QFileDevice::ExeOwner));
        }
        QVERIFY(QDir().mkpath(env.root + QStringLiteral("/tmp")));
        QVERIFY(
            env.ngPost->admitPost(env.post(QStringLiteral("long"), 2000000), Origin::Cli).accepted);
        PostingJobOptions options = env.post(QStringLiteral("edited"));
        options.doCompress = true;
        options.rarPath = rar;
        options.rarTool = QStringLiteral("rar");
        options.rarName = QStringLiteral("edited-arch");
        options.tmpPath = env.root + QStringLiteral("/tmp");
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(options, Origin::Cli);
        QVERIFY2(admission.accepted, qPrintable(admission.error));
        queue::PostQueue *queue = env.ngPost->postQueue();
        const qint64 id = admission.postId;
        QTRY_VERIFY_WITH_TIMEOUT(queue->find(id)
                                     && queue->find(id)->lifecycle == Lifecycle::Prepared,
                                 30000);
        PostingJobOptions fromTab = queue->find(id)->options.job;
        bool redoes = true;
        fromTab.nzbFilePath = env.root + QStringLiteral("/renamed.nzb");
        fromTab.keepRar = !fromTab.keepRar;
        QVERIFY2(env.ngPost->queueEditRecipe(id, fromTab, &redoes, &error), qPrintable(error));
        QVERIFY(!redoes);
        fromTab.rarName = QStringLiteral("other-arch");
        QVERIFY2(env.ngPost->queueEditRecipe(id, fromTab, &redoes, &error), qPrintable(error));
        QVERIFY(redoes);
        queue->setPaused(true);
#endif
    }

    //! Replacing an NZB is agreed for the name asked: taken by another post,
    //! the name tried next is never replaced, even with that agreement (81.1).
    void aSuffixedNzbIsNeverReplacedUnasked()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, { QStringLiteral("--slow-mode-ms"), QStringLiteral("40") }),
                 qPrintable(error));
        PostingJobOptions first = env.post(QStringLiteral("named"), 2000000);
        QVERIFY(env.ngPost->admitPost(first, Origin::Cli).accepted); // holds named.nzb
        QFile other(env.root + QStringLiteral("/named_1.nzb"));
        QVERIFY(other.open(QIODevice::WriteOnly));
        other.write("<nzb>someone else's</nzb>");
        other.close();
        PostingJobOptions second = env.post(QStringLiteral("second"));
        second.nzbFilePath = first.nzbFilePath;
        second.overwriteNzb = true; // agreed for named.nzb only
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(second, Origin::Cli);
        QVERIFY2(admission.accepted, qPrintable(admission.error));
        QCOMPARE(QFileInfo(env.ngPost->postQueue()->find(admission.postId)->options.job.nzbFilePath)
                     .fileName(),
                 QStringLiteral("named_2.nzb"));
        // Nor that one, should a file come there later: the agreement is gone,
        // in the queue and in its saved recipe (82.1).
        QVERIFY(!env.ngPost->postQueue()->find(admission.postId)->options.job.overwriteNzb);
        const QJsonObject saved =
            QJsonDocument::fromJson(
                env.scalar(QStringLiteral("SELECT options_json FROM post_queue WHERE post_id=%1")
                               .arg(admission.postId))
                    .toString()
                    .toUtf8())
                .object();
        QVERIFY2(!saved.isEmpty(), "no saved recipe");
        // Saved as such: a missing field would read back as true (83.4).
        std::function<QJsonValue(const QJsonObject &)> find = [&find](const QJsonObject &o) {
            if (o.contains(QStringLiteral("overwriteNzb")))
                return o.value(QStringLiteral("overwriteNzb"));
            for (const QJsonValue &v : o)
                if (v.isObject())
                    if (const QJsonValue found = find(v.toObject()); !found.isUndefined())
                        return found;
            return QJsonValue(QJsonValue::Undefined);
        };
        const QJsonValue overwrite = find(saved);
        QVERIFY2(overwrite.isBool() && !overwrite.toBool(),
                 QJsonDocument(saved).toJson().constData());
        env.ngPost->postQueue()->setPaused(true);
    }

    //! An edit naming other sources checks them as an admission does, once
    //! the history is held: one replaced meanwhile is refused; read again, the
    //! same edit goes through (lot C7a.7a, arbitrage 79.3).
    void anEditWhoseNewSourceIsReplacedIsRefused()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, { QStringLiteral("--slow-mode-ms"), QStringLiteral("40") }),
                 qPrintable(error));
        QVERIFY(
            env.ngPost->admitPost(env.post(QStringLiteral("long"), 2000000), Origin::Cli).accepted);
        const NgPost::QueueAdmission waiting = env.ngPost->admitPost(env.post(
                                                                         QStringLiteral("waiting")),
                                                                     Origin::Cli);
        QVERIFY2(waiting.accepted, qPrintable(waiting.error));
        queue::PostQueue *queue = env.ngPost->postQueue();
        const qint64 id = waiting.postId;
        const QFileInfo added = env.source(QStringLiteral("added"));
        PostingJobOptions fromTab = queue->find(id)->options.job;
        fromTab.files = { added };
        fromTab.inputPaths = { added.absoluteFilePath() };
        bool redoes = false;
        auto recipe = env.ngPost->queueEditRecipe(id, fromTab, &redoes, &error);
        QVERIFY2(recipe, qPrintable(error));
        QVERIFY(replaceKeepingSizeAndTime(added.absoluteFilePath()));
        QCOMPARE(queue->edit(id, *recipe, queue->view()).errorCode,
                 QStringLiteral("source_changed"));
        recipe = env.ngPost->queueEditRecipe(id, fromTab, &redoes, &error);
        QVERIFY2(recipe, qPrintable(error));
        QVERIFY(queue->edit(id, *recipe, queue->view()).ok());
        QCOMPARE(queue->find(id)->options.job.files.value(0).absoluteFilePath(),
                 added.absoluteFilePath());
        QVERIFY(queue->find(id)->options.admittedSources.isEmpty());
        queue->setPaused(true);
    }

    //! Prepared, then taken out before any transfer: its archives go at once,
    //! proven its own, and the post is let go (review 66d.5).
    void aPreparedPostTakenOutLeavesNothingBehind()
    {
#ifdef Q_OS_WIN
        QSKIP("the fake archiver here is a shell script");
#else
        Env env;
        QString error;
        QVERIFY2(env.start(&error,
                           { QStringLiteral("--slow-mode-ms"), QStringLiteral("40") },
                           QStringLiteral("PREPARE_PACKING = true\n")),
                 qPrintable(error));
        const QString rar = env.root + QStringLiteral("/fakerar");
        {
            QFile script(rar);
            QVERIFY(script.open(QIODevice::WriteOnly));
            script.write("#!/bin/sh\nfor a in \"$@\"; do case \"$a\" in *.rar) t=\"$a\";; esac; "
                         "done\nhead -c 200000 /dev/zero > \"$t\"\n");
            script.close();
            QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                          | QFileDevice::ExeOwner));
        }
        QVERIFY(QDir().mkpath(env.root + QStringLiteral("/tmp")));
        // A long post sent first, the second prepared ahead meanwhile.
        QVERIFY(
            env.ngPost->admitPost(env.post(QStringLiteral("long"), 2000000), Origin::Cli).accepted);
        PostingJobOptions options = env.post(QStringLiteral("dropped"));
        options.doCompress = true;
        options.rarPath = rar;
        options.rarTool = QStringLiteral("rar");
        options.rarName = QStringLiteral("dropped-arch");
        options.tmpPath = env.root + QStringLiteral("/tmp");
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(options, Origin::Cli);
        QVERIFY2(admission.accepted, qPrintable(admission.error));
        const qint64 id = admission.postId;
        queue::PostQueue *queue = env.ngPost->postQueue();
        QTRY_VERIFY_WITH_TIMEOUT(queue->find(id)
                                     && queue->find(id)->lifecycle == Lifecycle::Prepared,
                                 30000);
        const QString setDir = QFileInfo(env.root + QStringLiteral("/tmp")).canonicalFilePath()
            + QStringLiteral("/ngpost-%1-g1").arg(id);
        QVERIFY(QFileInfo::exists(setDir));
        QVERIFY(queue->remove({ id }, RemovePolicy::Default, queue->view()).ok());
        const auto ownerless = [&env, id] {
            return env
                .scalar(QStringLiteral("SELECT owner_id IS NULL FROM posts WHERE id=%1").arg(id))
                .toBool();
        };
        if (!ExternalToolProcess::provesStops()) {
            // Where no stop of its tool can be proven (macOS), nothing of it is
            // deleted (review 70.1). Out of the queue the post is nobody's, but
            // what its tool may still read stays reserved (lot C5.9e).
            QTRY_VERIFY_WITH_TIMEOUT(ownerless(), 10000);
            QTest::qWait(500);
            QVERIFY(!QDir(setDir + QStringLiteral("/archives"))
                         .entryList({ QStringLiteral("*.rar") }, QDir::Files)
                         .isEmpty());
            QVERIFY(
                env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_path_refs WHERE "
                                          "post_id=%1 AND role='source' AND released_at IS NULL")
                               .arg(id))
                    .toInt()
                > 0);
            env.ngPost->pause();
            return;
        }
        QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(setDir), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(env.scalar(QStringLiteral("SELECT state FROM post_artifact_sets "
                                                            "WHERE post_id=%1")
                                                 .arg(id))
                                      .toString(),
                                  QStringLiteral("discarded"),
                                  10000);
        QTRY_VERIFY_WITH_TIMEOUT(ownerless(), 10000);
        env.ngPost->pause(); // nothing more sent before the end
#endif
    }

    //! A post of the history everything was posted for, never finalized and
    //! with no NZB: as an earlier engine cut short, or a lost NZB, leaves it.
    static void postedNeverFinalized(Env &env, const QString &name, qint64 *id)
    {
        PostHistoryStore store(env.dbPath(), false);
        QString err;
        QVERIFY2(store.initialize(&err), qPrintable(err));
        PostHistoryStore::PostRecord post;
        post.nzbName = name;
        post.nzbPath = env.root + QStringLiteral("/%1.nzb").arg(name);
        post.from = QStringLiteral("poster@example.invalid");
        post.groups = { QStringLiteral("alt.binaries.test") };
        PostHistoryStore::PostInfo info;
        info.articleSizeBytes = 16384;
        *id = store.createPost(post, info, {}, &err);
        QVERIFY2(*id > 0, qPrintable(err));
        PostHistoryStore::FileRecord file;
        file.postId = *id;
        file.ordinal = 1;
        file.postedName = name + QStringLiteral(".bin");
        file.sizeBytes = 20000;
        file.totalArticles = 2;
        file.groups = post.groups;
        const qint64 fileId = store.upsertFile(file, &err);
        QVERIFY2(fileId > 0, qPrintable(err));
        for (int part = 1; part <= 2; ++part) {
            PostHistoryStore::ArticleRecord article;
            article.fileId = fileId;
            article.part = part;
            article.pos = (part - 1) * 16384;
            article.bytes = part == 1 ? 16384 : 20000 - 16384;
            QVERIFY2(store.upsertArticle(article, &err)
                         && store.markArticlePosted(fileId,
                                                    part,
                                                    QStringLiteral("f%1@x").arg(part),
                                                    &err),
                     qPrintable(err));
        }
        QVERIFY2(store.updatePostStatus(*id, QStringLiteral("partial"), 1, 2, 0, 20000, {}, &err),
                 qPrintable(err));
    }

    void aPostEverythingWasSentForIsFinalizedOnRequest()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        qint64 id = 0;
        postedNeverFinalized(env, QStringLiteral("sent"), &id);
        if (QTest::currentTestFailed())
            return;
        PostHistoryService::ResumeRow row;
        env.ngPost->historyService()->checkResume(id, &row, &error);
        QCOMPARE(row.state, QStringLiteral("finalization_only"));
        // Asked again: queued for its finalization alone, nothing sent (lot C6.5).
        QVERIFY2(env.ngPost->resumePostGui(id, nullptr, &error), qPrintable(error));
        QTRY_VERIFY_WITH_TIMEOUT(!env.ngPost->postQueue()->find(id), 20000);
        const QByteArray nzb = contentsOf(env.root + QStringLiteral("/sent.nzb"));
        QCOMPARE(nzb.count("<segment "), 2);
        QVERIFY(nzb.contains("f2@x"));
        QCOMPARE(env.mock.receivedArticles().size(), 0);
        // Finalized: never again.
        env.ngPost->historyService()->checkResume(id, &row, &error);
        QCOMPARE(row.state, QStringLiteral("not_resumable"));
        QVERIFY(!env.ngPost->resumePostGui(id, nullptr, &error));
    }

    void aFinalizationOnlyNeverGoesOverWhatIsAtItsDestination()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        qint64 id = 0;
        postedNeverFinalized(env, QStringLiteral("there"), &id);
        if (QTest::currentTestFailed())
            return;
        const QString nzb = env.root + QStringLiteral("/there.nzb");
        QFile theirs(nzb);
        QVERIFY(theirs.open(QIODevice::WriteOnly));
        theirs.write("theirs");
        theirs.close();
        QVERIFY(!env.ngPost->resumePostGui(id, nullptr, &error));
        QVERIFY2(error.contains(QStringLiteral("already there")), qPrintable(error));
        QVERIFY(!env.ngPost->postQueue() || !env.ngPost->postQueue()->find(id));
        QCOMPARE(contentsOf(nzb), QByteArray("theirs"));
    }

    void theHistoricalEngineNeverResumesWhatHasNothingLeft()
    {
        Env env;
        env.queueEngine = false;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        qint64 id = 0;
        postedNeverFinalized(env, QStringLiteral("legacy"), &id);
        if (QTest::currentTestFailed())
            return;
        QVERIFY(!env.ngPost->resumePostGui(id, nullptr, &error));
        QCOMPARE(error, QStringLiteral("nothing remains to resume"));
        QVERIFY(!QFileInfo::exists(env.root + QStringLiteral("/legacy.nzb")));
    }

    void aFinalizationWithoutItsTransferIsFinishedByTheQueueAlone()
    {
        Env env;
        QString error;
        const QString dir = QDir::tempPath() + QStringLiteral("/ngpost-c65b-")
            + QUuid::createUuid().toString(QUuid::Id128).left(8);
        QVERIFY(QDir().mkpath(dir));
        const auto removeDir = qScopeGuard([&dir] { QDir(dir).removeRecursively(); });
        // Its sheet written only on success, the default: its history's.
        QVERIFY2(env.start(&error,
                           {},
                           postInfoConfig(dir, dir + QStringLiteral("/__nzbName__.info"))
                               + QStringLiteral("POST_INFO_ONLY_ON_SUCCESS = true\n")),
                 qPrintable(error));
        qint64 id = 0;
        leaveFinalizing(env, QStringLiteral("whole"), &id);
        if (QTest::currentTestFailed())
            return;
        queue::PostQueue *queue = env.ngPost->postQueue();
        // Taken up: finalized with no transfer, its NZB rebuilt from the
        // history, the post nobody's again.
        env.ngPost->resume();
        QTRY_VERIFY_WITH_TIMEOUT(!queue->find(id), 20000);
        QTRY_VERIFY_WITH_TIMEOUT(
            env.scalar(QStringLiteral("SELECT owner_id IS NULL FROM posts WHERE id=%1").arg(id))
                .toBool(),
            10000);
        const QByteArray nzb = contentsOf(env.root + QStringLiteral("/whole.nzb"));
        QCOMPARE(nzb.count("<segment "), 2);
        QVERIFY(nzb.contains("w2@x"));
        QCOMPARE(env.mock.receivedArticles().size(), 0);
        QCOMPARE(
            env.scalar(QStringLiteral("SELECT status FROM posts WHERE id=%1").arg(id)).toString(),
            QStringLiteral("success"));
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_runs")).toInt(), 1);
        QCOMPARE(contentsOf(dir + QStringLiteral("/whole.info")), QByteArray("post whole\n"));
    }

    void aCloseWaitsForAFinalizationWithoutTransfer()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        qint64 id = 0;
        leaveFinalizing(env, QStringLiteral("closing"), &id);
        if (QTest::currentTestFailed())
            return;
        QSignalSpy closed(env.ngPost.get(), &NgPost::queueClosed);
        env.ngPost->resume(); // its finalization starts at once
        QVERIFY(env.ngPost->queueSchedulerForTest()->hasLocalFinalization());
        env.ngPost->closeQueueKeeping();
        // The close waits for it, then ends: nothing kept, nothing sent.
        QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 20000);
        QVERIFY(closed.at(0).at(0).toBool());
        QVERIFY(!env.ngPost->postQueue()->find(id));
        QCOMPARE(contentsOf(env.root + QStringLiteral("/closing.nzb")).count("<segment "), 2);
        QCOMPARE(env.mock.receivedArticles().size(), 0);
    }

    void aCancelAllEndsAFinalizationThatNeverStarted()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        qint64 id = 0;
        leaveFinalizing(env, QStringLiteral("cancelled"), &id); // the queue paused
        if (QTest::currentTestFailed())
            return;
        QVERIFY(!env.ngPost->queueSchedulerForTest()->hasLocalFinalization());
        // Cancel all while it waits to start: abandoned, never stuck (lot C6.5).
        env.ngPost->cancelAllPostingJobs();
        QTRY_VERIFY_WITH_TIMEOUT(!env.ngPost->postQueue()->find(id), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(!env.ngPost->cancelingAllForTest(), 10000);
        QVERIFY(!env.ngPost->hasPostingJobs());
        QVERIFY(!QFileInfo::exists(env.root + QStringLiteral("/cancelled.nzb")));
        QCOMPARE(env.mock.receivedArticles().size(), 0);
    }

    void aCancelAllEndsAFinalizationRestoredMeanwhile()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") }),
                 qPrintable(error));
        qint64 id = 0;
        leaveFinalizing(env, QStringLiteral("restored"), &id); // the queue paused
        if (QTest::currentTestFailed())
            return;
        PostQueue *queue = env.ngPost->postQueue();
        // Not restored, while another post goes.
        QVERIFY(queue->deferEntries({ id }).ok());
        const NgPost::QueueAdmission other = env.ngPost->admitPost(env.post(QStringLiteral("other"),
                                                                            2 * 1024 * 1024),
                                                                   Origin::Cli);
        QVERIFY(other.accepted);
        env.ngPost->resume();
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 3, 20000);
        // Cancel all, then its lot restored while that transfer stops: its
        // finalization is abandoned too, and the cancel ends (review 130.2).
        env.ngPost->cancelAllPostingJobs();
        QVERIFY(env.ngPost->cancelingAllForTest());
        QVERIFY(queue->restoreDeferred({ id }, queue->view(Domain::Deferred)).ok());
        QTRY_VERIFY_WITH_TIMEOUT(!queue->find(id), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(!env.ngPost->cancelingAllForTest(), 10000);
        QVERIFY(!env.ngPost->hasPostingJobs());
        QVERIFY(!QFileInfo::exists(env.root + QStringLiteral("/restored.nzb")));
    }

    void aCancelAllEndsAFinalizationWhoseF2FailsMeanwhile()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        qint64 id = 0;
        leaveFinalizing(env, QStringLiteral("taken"), &id);
        if (QTest::currentTestFailed())
            return;
        // A folder where its NZB goes: its F2 fails, whatever may be replaced.
        const QString nzb = env.root + QStringLiteral("/taken.nzb");
        QVERIFY(QDir().mkpath(nzb));
        env.ngPost->resume(); // its F2 under way, answered on the next turn
        QVERIFY(env.ngPost->queueSchedulerForTest()->hasLocalFinalization());
        env.ngPost->cancelAllPostingJobs();
        // Its F2 failed meanwhile: abandoned too, the cancel ends (lot C6.5).
        QTRY_VERIFY_WITH_TIMEOUT(!env.ngPost->postQueue()->find(id), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(!env.ngPost->cancelingAllForTest(), 10000);
        QVERIFY(!env.ngPost->hasPostingJobs());
        QVERIFY(QFileInfo(nzb).isDir());
        QCOMPARE(env.mock.receivedArticles().size(), 0);
    }

    void aCancelAllDuringATechnicalPauseCanBeRetried()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        qint64 id = 0;
        leaveFinalizing(env, QStringLiteral("refused"), &id);
        if (QTest::currentTestFailed())
            return;
        // Its NZB published, its F3 refused by the history: the queue waits.
        QVERIFY(env.sql(QStringLiteral("CREATE TRIGGER refuse_f3 BEFORE UPDATE OF "
                                       "finalization_state ON post_runs WHEN "
                                       "NEW.finalization_state='complete' BEGIN SELECT "
                                       "RAISE(ABORT, 'injected'); END")));
        env.ngPost->resume();
        QTRY_VERIFY_WITH_TIMEOUT(env.ngPost->queueSchedulerForTest()->isTechnicallyPaused(), 10000);
        // Cancel all meanwhile: never left stuck, Resume and Cancel still
        // there (lot C6.5).
        env.ngPost->cancelAllPostingJobs();
        QVERIFY(!env.ngPost->cancelingAllForTest());
        QVERIFY(env.sql(QStringLiteral("DROP TRIGGER refuse_f3")));
        env.ngPost->resume(); // the waiting F3 written
        QTRY_VERIFY_WITH_TIMEOUT(!env.ngPost->postQueue()->find(id), 10000);
        QVERIFY(QFileInfo::exists(env.root + QStringLiteral("/refused.nzb")));
        QCOMPARE(env.mock.receivedArticles().size(), 0);
    }

    void aCloseWaitingForAMootFinalizationStillEnds()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        qint64 id = 0;
        leaveFinalizing(env, QStringLiteral("moot"), &id);
        if (QTest::currentTestFailed())
            return;
        queue::PostQueue *queue = env.ngPost->postQueue();
        const QString run = queue->find(id)->runId;
        QSignalSpy closed(env.ngPost.get(), &NgPost::queueClosed);
        env.ngPost->resume(); // its F2 answered on the next turn
        QVERIFY(env.ngPost->queueSchedulerForTest()->hasLocalFinalization());
        env.ngPost->closeQueueKeeping();
        // Its entry ended by the engine before that answer: the answer is
        // moot, no F3; the close it held ends, the post recovered.
        QVERIFY(queue->engineFinishFinalization(id, run, FinalizationStep::Kind::Abandon));
        // The checks that removal asked for run first, the answer still on
        // its way: the close still waits for it.
        QCoreApplication::sendPostedEvents(env.ngPost.get(), QEvent::MetaCall);
        QCOMPARE(closed.count(), 0);
        QVERIFY(env.ngPost->queueSchedulerForTest()->hasLocalFinalization());
        // Then only that answer, and the check its local work asks for, end it.
        QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 20000);
        QVERIFY(closed.at(0).at(0).toBool());
        QVERIFY(!env.ngPost->queueSchedulerForTest()->hasLocalFinalization());
        QTRY_VERIFY_WITH_TIMEOUT(
            env.scalar(QStringLiteral("SELECT owner_id IS NULL FROM posts WHERE id=%1").arg(id))
                .toBool(),
            10000);
        QCOMPARE(env.mock.receivedArticles().size(), 0);
    }

    void aFatalExitKeepsTheTransferForARestart()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") }),
                 qPrintable(error));
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(
            env.post(QStringLiteral("cut"), 2 * 1024 * 1024),
            Origin::Cli);
        QVERIFY(admission.accepted);
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 5, 20000);
        QSignalSpy closed(env.ngPost.get(), &NgPost::queueClosed);
        env.ngPost->requestExitForTest(false);
        QVERIFY(env.ngPost->exitPendingForTest());
        QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 20000);
        QVERIFY(closed.at(0).at(0).toBool());
        const QueueEntry *entry = env.ngPost->postQueue()->find(admission.postId);
        QVERIFY(entry);
        QCOMPARE(entry->lifecycle, Lifecycle::Queued);
        QVERIFY(entry->transferManifestEngaged);
        QVERIFY(env.scalar(QStringLiteral("SELECT status FROM posts")).toString()
                != QLatin1String("success"));
    }

    void aFatalExitWhoseCloseFailsStillStopsTheTransfer()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") }),
                 qPrintable(error));
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(
            env.post(QStringLiteral("cut"), 2 * 1024 * 1024),
            Origin::Cli);
        QVERIFY(admission.accepted);
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 5, 20000);
        QVERIFY(env.sql(
            QStringLiteral("CREATE TRIGGER refuse_stop BEFORE UPDATE OF stage ON post_queue WHEN "
                           "NEW.stage='quiescing' BEGIN SELECT RAISE(ABORT, 'injected'); END")));
        QSignalSpy closed(env.ngPost.get(), &NgPost::queueClosed);
        env.ngPost->requestExitForTest(false);
        QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 5000);
        QVERIFY(!closed.at(0).at(0).toBool());
        QTRY_COMPARE_WITH_TIMEOUT(env.ngPost->exitRequestCountForTest(), 1, 5000);
        // What the exit tears down: the transfer stops first, its confirmed
        // articles recorded, and nothing is sent after.
        env.ngPost.reset();
        const int received = env.settledArticles(); // what was on its way has landed
        QVERIFY(received >= 0);
        QTest::qWait(500);
        QCOMPARE(env.mock.receivedArticles().size(), received);
        const int posted = env
                               .scalar(QStringLiteral(
                                   "SELECT COUNT(*) FROM post_articles WHERE status='posted'"))
                               .toInt();
        QVERIFY2(posted >= received - 1 && posted <= received,
                 qPrintable(
                     QStringLiteral("%1 recorded for %2 received").arg(posted).arg(received)));
    }

    //! A stop under QUEUE_KEEP_ON_CLOSE = clear, a window up: a lot restored
    //! while the queue is cleared would go with it (review 227.3).
    void aStopThatClearsTheQueueLeavesWhatWasSetAside()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error,
                           { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") },
                           QStringLiteral("QUEUE_KEEP_ON_CLOSE = clear\n")),
                 qPrintable(error));
        const NgPost::QueueAdmission sending = env.ngPost->admitPost(
            env.post(QStringLiteral("sending"), 512 * 1024),
            Origin::Cli);
        const NgPost::QueueAdmission aside = env.ngPost->admitPost(env.post(
                                                                       QStringLiteral("aside")),
                                                                   Origin::Cli);
        QVERIFY(sending.accepted && aside.accepted);
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 0, 20000);
        queue::PostQueue *queue = env.ngPost->postQueue();
        QVERIFY(queue->deferEntries({ aside.postId }).ok());
        QSignalSpy closed(env.ngPost.get(), &NgPost::queueClosed);
        env.ngPost->requestGracefulExit();
        QVERIFY(!queue->restoreDeferred({ aside.postId }, queue->view(Domain::Deferred)).ok());
        QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 20000);
        QVERIFY(orderOf(env, Domain::Session).isEmpty());
        QCOMPARE(orderOf(env, Domain::Deferred), QList<qint64>{ aside.postId });
    }

    void aStopSignalWhileTheHistoryCannotHoldWhatWasSentFails()
    {
        qputenv("NGPOST_TEST_FLUSH_WAIT_MS", "300");
        const auto unset = qScopeGuard([] { qunsetenv("NGPOST_TEST_FLUSH_WAIT_MS"); });
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        // The history refuses what is confirmed, from before anything is sent.
        for (const char *when : { "INSERT", "UPDATE" })
            QVERIFY(env.sql(QStringLiteral("CREATE TRIGGER refuse_posted_%1 BEFORE %1 ON "
                                           "post_articles WHEN NEW.status='posted' BEGIN SELECT "
                                           "RAISE(ABORT, 'injected'); END")
                                .arg(QLatin1String(when))));
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(
            env.post(QStringLiteral("refused"), 64 * 1024),
            Origin::Cli);
        QVERIFY(admission.accepted);
        // Sent in full, its end waits for the history, and the queue with it.
        queue::QueueScheduler *scheduler = env.ngPost->queueSchedulerForTest();
        QTRY_VERIFY_WITH_TIMEOUT(scheduler->isTechnicallyPaused()
                                     && scheduler->technicalPauseReason()
                                         == QLatin1String(queue::kHistoryFlushPending),
                                 20000);
        // A stop signal: the queue cannot be saved, and the exit code says so.
        QSignalSpy closed(env.ngPost.get(), &NgPost::queueClosed);
        env.ngPost->requestGracefulExit();
        QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 10000);
        QVERIFY(!closed.at(0).at(0).toBool());
        // NgPost::ERROR_CODE::ERR_HISTORY (private), the exit code of a history failure.
        constexpr int kErrHistory = 18;
        QCOMPARE(env.ngPost->errCode(), kErrHistory);
    }

    //! --queue_restore, whose history then refuses what was sent: it ends on
    //! its own, its error said, never waiting for good (review 223.1).
    void aRestorationEndsWhenTheHistoryCannotHoldWhatWasSent()
    {
        qputenv("NGPOST_TEST_FLUSH_WAIT_MS", "300");
        const auto unset = qScopeGuard([] { qunsetenv("NGPOST_TEST_FLUSH_WAIT_MS"); });
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QList<qint64> ids;
        queuedThenGone(env, { QStringLiteral("w0"), QStringLiteral("w1") }, &ids);
        if (QTest::currentTestFailed())
            return;
        // A first post sent, its command failed: the history failing the
        // second outweighs that (review 225.1).
        QVERIFY2(env.reboot(&error,
                            QStringLiteral("NZB_POST_CMD = \"%1\" --no-such-option\n"
                                           "POST_CMD_FAIL_IS_ERROR = true\n")
                                .arg(QCoreApplication::applicationFilePath())),
                 qPrintable(error));
        for (const char *when : { "INSERT", "UPDATE" })
            QVERIFY(env.sql(QStringLiteral("CREATE TRIGGER refuse_posted_%1 BEFORE %1 ON "
                                           "post_articles WHEN NEW.status='posted' AND (SELECT "
                                           "post_id FROM post_files WHERE id=NEW.file_id)=%2 "
                                           "BEGIN SELECT RAISE(ABORT, 'injected'); END")
                                .arg(QLatin1String(when))
                                .arg(ids.last())));
        env.ngPost->setLeftRunWaitMsForTest(3000);
        QVERIFY(env.ngPost->parseCommandLineForTest({ QStringLiteral("tst_NgPostQueue"),
                                                      QStringLiteral("--queue_restore"),
                                                      QStringLiteral("--conf"),
                                                      PathHelper::configFilePath() }));
        QSignalSpy closed(env.ngPost.get(), &NgPost::queueClosed);
        QTRY_COMPARE_WITH_TIMEOUT(env.ngPost->errCode(), 1, 20000); // the command
        QCOMPARE(closed.count(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 20000);
        QVERIFY(!closed.at(0).at(0).toBool());
        constexpr int kErrHistory = 18; // NgPost::ERROR_CODE::ERR_HISTORY (private)
        QCOMPARE(env.ngPost->errCode(), kErrHistory);
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_queue")).toInt(), 1);
    }

    //! Two posts blocked before, the history refusing to have them tried
    //! again: said, nothing runs, both stay as they were (review 223.2).
    void aRestorationStopsAtTheFirstRetryTheHistoryRefuses()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QList<qint64> ids;
        queuedThenGone(env, { QStringLiteral("b1"), QStringLiteral("b2") }, &ids);
        if (QTest::currentTestFailed())
            return;
        QVERIFY2(env.reboot(&error), qPrintable(error));
        QVERIFY(env.sql(QStringLiteral("UPDATE post_queue SET blocked_reason='vpn_unavailable'")));
        QVERIFY(
            env.sql(QStringLiteral("CREATE TRIGGER refuse_retry BEFORE UPDATE OF blocked_reason "
                                   "ON post_queue WHEN NEW.blocked_reason IS NULL AND "
                                   "OLD.blocked_reason IS NOT NULL BEGIN SELECT RAISE(ABORT, "
                                   "'injected'); END")));
        QVERIFY(!env.ngPost->parseCommandLineForTest({ QStringLiteral("tst_NgPostQueue"),
                                                       QStringLiteral("--queue_restore"),
                                                       QStringLiteral("--conf"),
                                                       PathHelper::configFilePath() }));
        constexpr int kErrHistory = 18; // NgPost::ERROR_CODE::ERR_HISTORY (private)
        QCOMPARE(env.ngPost->errCode(), kErrHistory);
        QCOMPARE(orderOf(env, Domain::Session), ids);
        for (const qint64 id : std::as_const(ids))
            QVERIFY(env.ngPost->postQueue()->find(id)->blocked.isBlocked());
        QCOMPARE(env.settledArticles(), 0);
    }

    //! A preparation that fails under --queue_restore leaves its post in the
    //! queue, for the next one (lot C8d).
    void aRestorationKeepsAPostItCannotPrepare()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        env.ngPost->pause();
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(
            packedPost(env, QStringLiteral("unprepared")),
            Origin::Cli);
        QVERIFY2(admission.accepted, qPrintable(admission.error));
        env.ngPost->pause(); // nothing starts
        const FakeRar rar(QStringLiteral("exit=3"));
        QVERIFY2(env.reboot(&error,
                            QStringLiteral("RAR_TOOL = rar\nRAR_SOURCE = custom\nRAR_PATH = %1\n")
                                .arg(QCoreApplication::applicationFilePath())),
                 qPrintable(error));
        QVERIFY(env.ngPost->parseCommandLineForTest({ QStringLiteral("tst_NgPostQueue"),
                                                      QStringLiteral("--queue_restore"),
                                                      QStringLiteral("--conf"),
                                                      PathHelper::configFilePath() }));
        QTRY_COMPARE_WITH_TIMEOUT(env.ngPost->errCode(), 1, 20000);
        const queue::QueueEntry *entry = env.ngPost->postQueue()->find(admission.postId);
        QVERIFY(entry && entry->blocked.isBlocked());
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_queue")).toInt(), 1);
    }

    //! Taken over, then not read back: said and left queued, whole (225.3).
    void aRestorationThatCannotReadItsQueueSaysWhatItTook()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QList<qint64> ids;
        queuedThenGone(env, { QStringLiteral("t1"), QStringLiteral("t2") }, &ids);
        if (QTest::currentTestFailed())
            return;
        QVERIFY2(env.reboot(&error), qPrintable(error));
        env.ngPost->failNextQueueLoadForTest();
        QVERIFY(!env.ngPost->parseCommandLineForTest({ QStringLiteral("tst_NgPostQueue"),
                                                       QStringLiteral("--queue_restore"),
                                                       QStringLiteral("--conf"),
                                                       PathHelper::configFilePath() }));
        constexpr int kErrHistory = 18; // NgPost::ERROR_CODE::ERR_HISTORY (private)
        QCOMPARE(env.ngPost->errCode(), kErrHistory);
        QCOMPARE(env.ngPost->interruptedLeftPostsForTest(), ids);
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_queue")).toInt(), 2);
        QCOMPARE(env.settledArticles(), 0);
    }

    void aFatalExitLetsTheTransferItWaitsForEnd()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") }),
                 qPrintable(error));
        const NgPost::QueueAdmission first = env.ngPost->admitPost(
            env.post(QStringLiteral("direct"), 512 * 1024),
            Origin::Cli);
        QVERIFY(first.accepted);
        const NgPost::QueueAdmission second = env.ngPost->admitPost(env.post(
                                                                        QStringLiteral("next")),
                                                                    Origin::Cli);
        QVERIFY(second.accepted);
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 0, 20000);
        QSignalSpy closed(env.ngPost.get(), &NgPost::queueClosed);
        env.ngPost->requestExitForTest(true);
        QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 20000);
        QVERIFY(closed.at(0).at(0).toBool());
        QVERIFY(!env.ngPost->postQueue()->find(first.postId)); // ended on its own
        QCOMPARE(env.scalar(
                        QStringLiteral("SELECT status FROM posts WHERE id=%1").arg(first.postId))
                     .toString(),
                 QStringLiteral("success"));
        QCOMPARE(env.ngPost->postQueue()->find(second.postId)->lifecycle, Lifecycle::Queued);
    }

    //! A "post now" left by a session that stopped short is never replayed:
    //! the next start finds no intent, and takes the queue up in the order it
    //! had, as QUEUE_RESTORE says (lot C6.11).
    void aPostNowLeftByAnEarlierSessionIsNeverReplayed()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") }),
                 qPrintable(error));
        const NgPost::QueueAdmission first = env.ngPost->admitPost(env.post(QStringLiteral("first"),
                                                                            2000000),
                                                                   Origin::Cli);
        const NgPost::QueueAdmission target = env.ngPost->admitPost(env.post(
                                                                        QStringLiteral("target")),
                                                                    Origin::Cli);
        QVERIFY(first.accepted && target.accepted);
        queue::PostQueue *queue = env.ngPost->postQueue();
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 5, 20000);
        // Paused, the switch waits: the intent is all there is when it stops.
        queue->setPaused(true);
        QVERIFY(queue->postNow(target.postId, queue->view()).ok());
        QTest::qWait(300);
        QVERIFY(!queue->intent().isNull());
        QCOMPARE(queue->find(first.postId)->lifecycle, Lifecycle::Posting);
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_queue_intents")).toInt(), 1);

        QVERIFY2(env.reboot(&error, QStringLiteral("QUEUE_RESTORE = auto\n")), qPrintable(error));
        env.ngPost->restorePersistedQueueForTest(false);
        queue = env.ngPost->postQueue();
        QVERIFY(queue);
        QVERIFY(queue->intent().isNull());
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_queue_intents")).toInt(), 0);
        QCOMPARE(orderOf(env, Domain::Session).value(0), first.postId); // never preempted
        QTRY_VERIFY_WITH_TIMEOUT(orderOf(env, Domain::Session).isEmpty(), 60000);
        for (qint64 id : { first.postId, target.postId })
            QCOMPARE(env.scalar(QStringLiteral("SELECT status FROM posts WHERE id=%1").arg(id))
                         .toString(),
                     QStringLiteral("success"));
    }

    //! "Post now" towards a post whose VPN cannot be had: said, and dropped
    //! before anything is interrupted; the post being sent goes on, and the
    //! target is never sent without its VPN (lot C6.10).
    void aPostNowWhoseVpnCannotBeHadInterruptsNothing()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") }),
                 qPrintable(error));
        const int bytes = 2000000;
        const NgPost::QueueAdmission sending = env.ngPost->admitPost(
            env.post(QStringLiteral("sending"), bytes),
            Origin::Cli);
        const NgPost::QueueAdmission target = env.ngPost->admitPost(env.post(
                                                                        QStringLiteral("target")),
                                                                    Origin::Cli);
        QVERIFY(sending.accepted && target.accepted);
        queue::PostQueue *queue = env.ngPost->postQueue();
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 5, 20000);
        // No VPN needed: nothing said of it (175.1).
        QCOMPARE(env.ngPost->postNowVpn().effect, NgPost::PostNowVpn::Effect::None);
        // Switched on for every post, but unusable here: not required now,
        // and said as such (177.1).
        env.ngPost->vpnManager()->setAutoConnect(true);
        QCOMPARE(env.ngPost->postNowVpn().effect, NgPost::PostNowVpn::Effect::NotRequired);
        env.ngPost->vpnManager()->setAutoConnect(false);
        QCOMPARE(env.ngPost->postNowVpn().effect, NgPost::PostNowVpn::Effect::None);
        // Its server now asks for a VPN this machine cannot give.
        QVERIFY(!env.ngPost->nntpServersForTest().isEmpty());
        env.ngPost->nntpServersForTest().first()->useVpn = true;
        QCOMPARE(env.ngPost->postNowVpn().effect, NgPost::PostNowVpn::Effect::Blocked);
        QSignalSpy dropped(queue, &PostQueue::intentDropped);
        QVERIFY(queue->postNow(target.postId, queue->view()).ok());
        QTRY_COMPARE_WITH_TIMEOUT(dropped.size(), 1, 10000);
        QCOMPARE(dropped.first().at(1).toString(), QStringLiteral("vpn_unavailable"));
        QCOMPARE(queue->find(sending.postId)->lifecycle, Lifecycle::Posting); // not interrupted
        QVERIFY(queue->intent().isNull());
        // At its turn its admission refuses it: nothing sent in the clear.
        QTRY_VERIFY_WITH_TIMEOUT(!queue->find(sending.postId), 60000);
        QTRY_COMPARE_WITH_TIMEOUT(queue->find(target.postId)
                                      ? queue->find(target.postId)->blocked.code
                                      : QString(),
                                  QStringLiteral("vpn_unavailable"),
                                  20000);
        QCOMPARE(env.scalar(
                        QStringLiteral("SELECT status FROM posts WHERE id=%1").arg(sending.postId))
                     .toString(),
                 QStringLiteral("success"));
        QCOMPARE(env.settledArticles(), (bytes + 16383) / 16384); // the first post's only
    }

    //! A line of the file under the name of a queue command is no setting:
    //! a save keeps it, as any line ngPost does not use. QUEUE_RESTORE is
    //! both, and stays a setting (lot C8a, review 204.1).
    void aQueueCommandNameIsNoSetting()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error,
                           {},
                           QStringLiteral("QUEUE_LIST = mine\nQUEUE_DROP = 1\nQUEUE_MOVE = 2 3\n"
                                          "QUEUE_RESTORE = auto\n")),
                 qPrintable(error));
        env.ngPost->saveConfig(true);
        const QByteArray saved =
            contentsOf(PathHelper::configFilePath()).replace("\r\n", "\n").toLower();
        QVERIFY2(saved.contains("\nqueue_list = mine\n"), saved.constData());
        QVERIFY2(saved.contains("\nqueue_drop = 1\n"), saved.constData());
        QVERIFY2(saved.contains("\nqueue_move = 2 3\n"), saved.constData());
        QCOMPARE(saved.count("\nqueue_restore = auto\n"), 1);
    }

    //! QUEUE_PREPARED_MAX and QUEUE_TMP_MARGIN as read, kept by a save. Not
    //! set, 2 posts are prepared ahead and 1 GiB is kept free; PREPARE_PACKING
    //! off, none is prepared ahead (lot C6.8, arbitrage 43); a value that
    //! means nothing is read as absent.
    void theTemporarySpaceKeysAreReadAndKept()
    {
        Env env;
        QString error;
        const auto budgetOf = [&env](const QString &name) {
            const bool admitted = env.ngPost->admitPost(env.post(name), Origin::Cli).accepted;
            QueueScheduler *scheduler = env.ngPost->queueSchedulerForTest();
            return admitted && scheduler ? scheduler->budget() : QueueScheduler::Budget{};
        };
        QVERIFY2(env.start(&error,
                           {},
                           QStringLiteral("PREPARE_PACKING = true\nQUEUE_PREPARED_MAX = 3\n"
                                          "QUEUE_TMP_MARGIN = 10\n")),
                 qPrintable(error));
        QueueScheduler::Budget budget = budgetOf(QStringLiteral("keys"));
        QCOMPARE(budget.preparedMax, 3);
        QCOMPARE(budget.marginBytes, qint64(10) * 1024 * 1024);
        env.ngPost->saveConfig(true);
        // Written as text: CRLF under Windows.
        const QByteArray saved = contentsOf(PathHelper::configFilePath()).replace("\r\n", "\n");
        QVERIFY(saved.contains("\nQUEUE_PREPARED_MAX = 3\n"));
        QVERIFY(saved.contains("\nQUEUE_TMP_MARGIN = 10\n"));
        QTRY_VERIFY_WITH_TIMEOUT(orderOf(env, Domain::Session).isEmpty(), 20000);

        QVERIFY2(env.reboot(&error, QStringLiteral("PREPARE_PACKING = true\n")), qPrintable(error));
        budget = budgetOf(QStringLiteral("defaults"));
        QCOMPARE(budget.preparedMax, 2);
        QCOMPARE(budget.marginBytes, qint64(1024) * 1024 * 1024);
        env.ngPost->saveConfig(true);
        const QByteArray defaults = contentsOf(PathHelper::configFilePath()).replace("\r\n", "\n");
        QVERIFY(defaults.contains("\n#QUEUE_PREPARED_MAX = 2\n"));
        QVERIFY(defaults.contains("\n#QUEUE_TMP_MARGIN = 1024\n"));
        QTRY_VERIFY_WITH_TIMEOUT(orderOf(env, Domain::Session).isEmpty(), 20000);

        QVERIFY2(env.reboot(&error, QStringLiteral("QUEUE_PREPARED_MAX = 3\n")), qPrintable(error));
        QCOMPARE(budgetOf(QStringLiteral("unpacked")).preparedMax, 0);
        QTRY_VERIFY_WITH_TIMEOUT(orderOf(env, Domain::Session).isEmpty(), 20000);

        QVERIFY2(env.reboot(&error,
                            QStringLiteral("PREPARE_PACKING = true\nQUEUE_PREPARED_MAX = many\n")),
                 qPrintable(error));
        QCOMPARE(budgetOf(QStringLiteral("absent")).preparedMax, 2);
        QTRY_VERIFY_WITH_TIMEOUT(orderOf(env, Domain::Session).isEmpty(), 20000);
    }

    //! A post short of temporary room waits, said once, nothing written for
    //! it nor deleted to make room (lot C6.8).
    void aPostShortOfTemporaryRoomWaits()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, {}, QStringLiteral("QUEUE_TMP_MARGIN = 1000000000\n")),
                 qPrintable(error));
        FakeRar rar(QStringLiteral("write=40000"));
        PostingJobOptions options = packedPost(env, QStringLiteral("roomless"));
        options.obfuscateFileName = false;
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(options, Origin::Cli);
        QVERIFY(admission.accepted);
        const qint64 id = admission.postId;
        queue::PostQueue *queue = env.ngPost->postQueue();
        QTRY_COMPARE_WITH_TIMEOUT(queue->find(id) ? queue->find(id)->blocked.code : QString(),
                                  QStringLiteral("resources"),
                                  10000);
        QVERIFY(env.ngPost->resourcesSaidForTest(id));
        const QVariantMap params = queue->find(id)->blocked.params;
        QCOMPARE(params.value(QStringLiteral("root")).toString(),
                 QFileInfo(options.tmpPath).canonicalFilePath());
        QVERIFY(params.value(QStringLiteral("free")).toLongLong() >= 0);
        QVERIFY(params.value(QStringLiteral("required")).toLongLong()
                > params.value(QStringLiteral("free")).toLongLong());
        QVERIFY(QDir(options.tmpPath)
                    .entryList({ QStringLiteral("ngpost-*") }, QDir::Dirs | QDir::Hidden)
                    .isEmpty());
        QVERIFY(QFileInfo::exists(options.files.first().absoluteFilePath()));
        QCOMPARE(env.mock.receivedArticles().size(), 0);
        QCOMPARE(queue->find(id)->lifecycle, Lifecycle::Queued);
    }

    //! A post an earlier session left queued records no path of its machine:
    //! restored, its archiver and its PAR2 engine are found here as the
    //! families it froze, and it is prepared and sent (lot C6.6c). Its wait
    //! for room is lifted once there is room (lot C6.8).
    void aRestoredPostPreparesWithItsOwnToolsHere()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error, {}, QStringLiteral("QUEUE_TMP_MARGIN = 1000000000\n")),
                 qPrintable(error));
        FakeRar rar(QStringLiteral("write=40000"));
        PostingJobOptions options = packedPost(env, QStringLiteral("restored"));
        options.obfuscateFileName = false;
        options.doPar2 = true;
        options.par2Pct = 10;
        options.par2Tool = par2::Tool::Par2cmdline;
        options.par2Path = QCoreApplication::applicationFilePath();
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(options, Origin::Cli);
        QVERIFY(admission.accepted);
        const qint64 id = admission.postId;
        QTRY_COMPARE_WITH_TIMEOUT(env.ngPost->postQueue()->find(id)
                                      ? env.ngPost->postQueue()->find(id)->blocked.code
                                      : QString(),
                                  QStringLiteral("resources"),
                                  10000);
        // This binary under the names of the tools the configuration gives.
        const QString exe = QCoreApplication::applicationFilePath();
#ifdef Q_OS_WIN
        const QString rarNamed = env.root + QStringLiteral("/rar.exe");
        const QString par2Named = env.root + QStringLiteral("/par2.exe");
        QVERIFY(QFile::copy(exe, rarNamed) && QFile::copy(exe, par2Named));
#else
        const QString rarNamed = env.root + QStringLiteral("/rar");
        const QString par2Named = env.root + QStringLiteral("/par2");
        QVERIFY(QFile::link(exe, rarNamed) && QFile::link(exe, par2Named));
#endif
        // Its folder here too, in the sandbox: where no stop is proven (macOS)
        // it stays after the post, and never in the system's temporary folder.
        QVERIFY2(env.reboot(&error,
                            QStringLiteral("QUEUE_RESTORE = auto\nRAR_PATH = %1\nPAR2_PATH = %2\n"
                                           "TMP_DIR = %3\n")
                                .arg(rarNamed, par2Named, env.root + QStringLiteral("/tmp"))),
                 qPrintable(error));
        env.ngPost->restorePersistedQueueForTest(false);
        QTRY_VERIFY_WITH_TIMEOUT(!env.ngPost->postQueue()->find(id), 30000);
        QCOMPARE(
            env.scalar(QStringLiteral("SELECT status FROM posts WHERE id=%1").arg(id)).toString(),
            QStringLiteral("success"));
        const QByteArray nzb = contentsOf(env.root + QStringLiteral("/restored.nzb"));
        QVERIFY(nzb.contains(".rar"));
        QVERIFY(nzb.contains(".par2"));
    }

    void aPreparationRootIsChosenBeforeItsSet()
    {
        Env env;
        QString error;
        const QString ram = env.sandbox.rootPath() + QStringLiteral("/ram");
        const QString disk = env.sandbox.rootPath() + QStringLiteral("/disk");
        QVERIFY(QDir().mkpath(ram) && QDir().mkpath(disk));
        QVERIFY2(env.start(&error,
                           {},
                           QStringLiteral("TMP_RAM = %1\nTMP_RAM_RATIO = 1.1\n").arg(ram)),
                 qPrintable(error));
        QueueEntry entry;
        entry.options.job = env.post(QStringLiteral("rooted"));
        entry.options.job.tmpPath = disk;
        entry.options.job.doCompress = true;
        // It fits in TMP_RAM: there, canonical, before any set records it (lot C5.8).
        QCOMPARE(env.ngPost->preparationRoot(entry), QFileInfo(ram).canonicalFilePath());
        PersistedSource huge;
        huge.sizeBytes = Q_INT64_C(1) << 60;
        entry.options.sources = { huge };
        entry.sourceBytes = huge.sizeBytes; // as its admission records it
        QCOMPARE(env.ngPost->preparationRoot(entry), QFileInfo(disk).canonicalFilePath());
        entry.options.sources.clear();
        entry.sourceBytes = 0;
        entry.options.job.doCompress = false; // nothing prepared: TMP_DIR as before
        QCOMPARE(env.ngPost->preparationRoot(entry), QFileInfo(disk).canonicalFilePath());
    }

    void aTakenDestinationIsNeverReplacedAndItsPublicationWaits()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        PostingJobOptions o = env.post(QStringLiteral("taken"));
        o.overwriteNzb = false;
        // Someone else's file comes at the destination right before F2 publishes.
        qputenv("NGPOST_TEST_OCCUPY_BEFORE_PUBLISH", "1");
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(o, Origin::Cli);
        QVERIFY(admission.accepted);
        queue::PostQueue *queue = env.ngPost->postQueue();
        const qint64 id = admission.postId;
        QTRY_VERIFY_WITH_TIMEOUT(queue->find(id)
                                     && queue->find(id)->blocked.code
                                         == QStringLiteral("finalization_failed"),
                                 20000);
        qunsetenv("NGPOST_TEST_OCCUPY_BEFORE_PUBLISH");
        const QString nzb = queue->find(id)->options.job.nzbFilePath;
        QCOMPARE(contentsOf(nzb), QByteArray("theirs")); // never replaced, never renamed
        QVERIFY(QFile::remove(nzb));
        QVERIFY(queue->retryFinalization(id, queue->view()).status
                != QueueCommandResult::Status::Rejected);
        QTRY_VERIFY_WITH_TIMEOUT(!queue->find(id), 20000);
        QVERIFY(contentsOf(nzb).contains("<nzb"));
        QCOMPARE(env.scalar(QStringLiteral("SELECT status FROM posts")).toString(),
                 QStringLiteral("success"));
    }

    void anNfoAlreadyNextToTheNzbIsLeftAsItIs()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        PostingJobOptions o = env.post(QStringLiteral("described"));
        const QString nfoSource = env.root + QStringLiteral("/described-source.nfo");
        QFile source(nfoSource);
        QVERIFY(source.open(QIODevice::WriteOnly) && source.write("ours") == 4);
        source.close();
        o.files << QFileInfo(nfoSource);
        o.inputPaths << nfoSource;
        o.copyNfoWithNzb = true;
        o.overwriteNzb = false;
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(o, Origin::Cli);
        QVERIFY(admission.accepted);
        queue::PostQueue *queue = env.ngPost->postQueue();
        const QString nfo = adjacentNfoPath(queue->find(admission.postId)->options.job.nzbFilePath);
        // Comes there after the admission chose the place, before the copy.
        QFile theirs(nfo);
        QVERIFY(theirs.open(QIODevice::WriteOnly) && theirs.write("theirs") == 6);
        theirs.close();
        QTRY_VERIFY_WITH_TIMEOUT(!queue->find(admission.postId), 20000);
        QCOMPARE(env.scalar(QStringLiteral("SELECT status FROM posts")).toString(),
                 QStringLiteral("success")); // the NFO is not the post
        QCOMPARE(contentsOf(nfo), QByteArray("theirs"));
    }

    void anNfoIsKnownAsOursBeforeItIsPublished()
    {
        for (const bool refused : { false, true }) {
            Env env;
            QString error;
            QVERIFY2(env.start(&error), qPrintable(error));
            if (refused)
                QVERIFY(env.sql(QStringLiteral(
                    "CREATE TRIGGER refuse_identity BEFORE UPDATE OF native_identity_json ON "
                    "post_path_refs WHEN NEW.role='metadata' BEGIN SELECT RAISE(ABORT, "
                    "'injected'); END")));
            PostingJobOptions o = env.post(QStringLiteral("known"));
            const QString nfoSource = env.root + QStringLiteral("/known-source.nfo");
            QFile source(nfoSource);
            QVERIFY(source.open(QIODevice::WriteOnly) && source.write("nfo") == 3);
            source.close();
            o.files << QFileInfo(nfoSource);
            o.inputPaths << nfoSource;
            o.copyNfoWithNzb = true;
            const NgPost::QueueAdmission admission = env.ngPost->admitPost(o, Origin::Cli);
            QVERIFY(admission.accepted);
            const QString nfo = adjacentNfoPath(
                env.ngPost->postQueue()->find(admission.postId)->options.job.nzbFilePath);
            QTRY_VERIFY_WITH_TIMEOUT(!env.ngPost->postQueue()->find(admission.postId), 20000);
            QTRY_COMPARE_WITH_TIMEOUT(env.scalar(
                                             QStringLiteral("SELECT COUNT(*) FROM post_path_refs "
                                                            "WHERE released_at IS NULL"))
                                          .toInt(),
                                      0,
                                      20000);
            if (refused) {
                // Its history could not tell it as its own: never published.
                QVERIFY(!QFileInfo::exists(nfo));
                continue;
            }
            QVERIFY(QFileInfo::exists(nfo));
            const auto recorded = NativeFileIdentity::fromJson(
                env.scalar(QStringLiteral("SELECT native_identity_json FROM post_path_refs WHERE "
                                          "role='metadata'"))
                    .toString());
            QVERIFY(recorded && recorded->sameFile(*NativeFileIdentity::of(nfo)));
        }
    }

    void aReadOnlyNfoIsCopiedAllTheSame()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        PostingJobOptions o = env.post(QStringLiteral("readonly"));
        const QString nfoSource = env.root + QStringLiteral("/readonly-source.nfo");
        QFile source(nfoSource);
        QVERIFY(source.open(QIODevice::WriteOnly) && source.write("kept") == 4);
        source.close();
        QVERIFY(QFile::setPermissions(nfoSource,
                                      QFileDevice::ReadOwner | QFileDevice::ReadGroup
                                          | QFileDevice::ReadOther));
        o.files << QFileInfo(nfoSource);
        o.inputPaths << nfoSource;
        o.copyNfoWithNzb = true;
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(o, Origin::Cli);
        QVERIFY(admission.accepted);
        queue::PostQueue *queue = env.ngPost->postQueue();
        const QString nfo = adjacentNfoPath(queue->find(admission.postId)->options.job.nzbFilePath);
        QTRY_VERIFY_WITH_TIMEOUT(!queue->find(admission.postId), 20000);
        QFile::setPermissions(nfoSource, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        QCOMPARE(contentsOf(nfo), QByteArray("kept"));
    }

    //! A model and a pattern for post info files, as POST_INFO_* would set them.
    static QString postInfoConfig(const QString &dir, const QString &pattern)
    {
        const QString model = dir + QStringLiteral("/sheet-model.txt");
        QFile file(model);
        if (file.open(QIODevice::WriteOnly))
            file.write("post __nzbName__\n");
        return QStringLiteral("POST_INFO_TEMPLATE = %1\nPOST_INFO_OUTPUT = %2\n")
            .arg(model, pattern);
    }

    void aPostInfoGoesWhereItsAdmissionSaid()
    {
        Env env;
        QString error;
        const QString dir = QDir::tempPath() + QStringLiteral("/ngpost-c59d-")
            + QUuid::createUuid().toString(QUuid::Id128).left(8);
        QVERIFY(QDir().mkpath(dir));
        QVERIFY2(env.start(&error,
                           {},
                           postInfoConfig(dir, dir + QStringLiteral("/__nzbName__.info"))),
                 qPrintable(error));
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(env.post(QStringLiteral(
                                                                           "frozen")),
                                                                       Origin::Cli);
        QVERIFY(admission.accepted);
        // Changed once the post is queued: not for it.
        env.ngPost->setPostInfoOutput(dir + QStringLiteral("/elsewhere-__nzbName__.info"));
        queue::PostQueue *queue = env.ngPost->postQueue();
        QTRY_VERIFY_WITH_TIMEOUT(!queue->find(admission.postId), 20000);
        QCOMPARE(contentsOf(dir + QStringLiteral("/frozen.info")), QByteArray("post frozen\n"));
        QVERIFY(!QFileInfo::exists(dir + QStringLiteral("/elsewhere-frozen.info")));
        // Its place, reserved at F2, went with the post.
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_path_refs WHERE "
                                           "role='postinfo'"))
                     .toInt(),
                 1);
        // Let go once its local work is over, on its own time on a slow machine.
        QTRY_COMPARE_WITH_TIMEOUT(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_path_refs "
                                                            "WHERE released_at IS NULL"))
                                      .toInt(),
                                  0,
                                  10000);
        QDir(dir).removeRecursively();
    }

    void aPostInfoNeverTakesTheNfoOfItsPost()
    {
        Env env;
        QString error;
        // The sheet asked right where the NFO of the post goes.
        QVERIFY2(env.start(&error,
                           {},
                           postInfoConfig(QDir::tempPath(),
                                          QStringLiteral("__nzbDir__/__nzbName__.nfo"))),
                 qPrintable(error));
        PostingJobOptions o = env.post(QStringLiteral("clash"));
        const QString nfoSource = env.root + QStringLiteral("/clash-source.nfo");
        QFile source(nfoSource);
        QVERIFY(source.open(QIODevice::WriteOnly) && source.write("the nfo") == 7);
        source.close();
        o.files << QFileInfo(nfoSource);
        o.inputPaths << nfoSource;
        o.copyNfoWithNzb = true;
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(o, Origin::Cli);
        QVERIFY(admission.accepted);
        queue::PostQueue *queue = env.ngPost->postQueue();
        const QString nfo = adjacentNfoPath(queue->find(admission.postId)->options.job.nzbFilePath);
        QTRY_VERIFY_WITH_TIMEOUT(!queue->find(admission.postId), 20000);
        QCOMPARE(env.scalar(QStringLiteral("SELECT status FROM posts")).toString(),
                 QStringLiteral("success"));
        QCOMPARE(contentsOf(nfo), QByteArray("the nfo")); // the sheet never went there
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_path_refs WHERE "
                                           "role='postinfo'"))
                     .toInt(),
                 0);
    }

    void aPostInfoNeverReplacesAFileItDidNotWrite()
    {
        Env env;
        QString error;
        const QString dir = QDir::tempPath() + QStringLiteral("/ngpost-c59d-")
            + QUuid::createUuid().toString(QUuid::Id128).left(8);
        QVERIFY(QDir().mkpath(dir));
        QVERIFY2(env.start(&error, {}, postInfoConfig(dir, dir + QStringLiteral("/sheet.txt"))),
                 qPrintable(error));
        PostingJobOptions o = env.post(QStringLiteral("late"));
        o.overwriteNzb = false;
        // Someone else's F2 runs first: the NZB publication fails, then is retried.
        qputenv("NGPOST_TEST_OCCUPY_BEFORE_PUBLISH", "1");
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(o, Origin::Cli);
        QVERIFY(admission.accepted);
        queue::PostQueue *queue = env.ngPost->postQueue();
        const qint64 id = admission.postId;
        QTRY_VERIFY_WITH_TIMEOUT(queue->find(id)
                                     && queue->find(id)->blocked.code
                                         == QStringLiteral("finalization_failed"),
                                 20000);
        qunsetenv("NGPOST_TEST_OCCUPY_BEFORE_PUBLISH");
        QVERIFY(QFile::remove(queue->find(id)->options.job.nzbFilePath));
        // A file comes at the sheet's place before it is written.
        QFile theirs(dir + QStringLiteral("/sheet.txt"));
        QVERIFY(theirs.open(QIODevice::WriteOnly) && theirs.write("theirs") == 6);
        theirs.close();
        QVERIFY(queue->retryFinalization(id, queue->view()).status
                != QueueCommandResult::Status::Rejected);
        QTRY_VERIFY_WITH_TIMEOUT(!queue->find(id), 20000);
        // Its local work over (the sheet tried), its places go.
        QTRY_COMPARE_WITH_TIMEOUT(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_path_refs "
                                                            "WHERE released_at IS NULL"))
                                      .toInt(),
                                  0,
                                  20000);
        QCOMPARE(contentsOf(dir + QStringLiteral("/sheet.txt")), QByteArray("theirs"));
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_path_refs WHERE "
                                           "role='postinfo'"))
                     .toInt(),
                 1); // reserved once, whatever the retries
        QDir(dir).removeRecursively();
    }

    void aPostInfoWhoseFolderTurnsIntoALinkIsNotWritten()
    {
#ifdef Q_OS_WIN
        QSKIP("symbolic links need a privilege the test runners do not have");
#else
        Env env;
        QString error;
        const QString dir = QDir::tempPath() + QStringLiteral("/ngpost-c59d-")
            + QUuid::createUuid().toString(QUuid::Id128).left(8);
        QVERIFY(QDir().mkpath(dir + QStringLiteral("/sheets")));
        QVERIFY2(env.start(&error,
                           {},
                           postInfoConfig(dir, dir + QStringLiteral("/sheets/__nzbName__.txt"))),
                 qPrintable(error));
        // Right before the sheet takes its name, its folder becomes a link.
        qputenv("NGPOST_TEST_SWAP_PARENT_BEFORE_PUBLISH", "link");
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(env.post(QStringLiteral(
                                                                           "swapped")),
                                                                       Origin::Cli);
        QVERIFY(admission.accepted);
        QTRY_VERIFY_WITH_TIMEOUT(!env.ngPost->postQueue()->find(admission.postId), 20000);
        QTRY_COMPARE_WITH_TIMEOUT(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_path_refs "
                                                            "WHERE released_at IS NULL"))
                                      .toInt(),
                                  0,
                                  20000);
        qunsetenv("NGPOST_TEST_SWAP_PARENT_BEFORE_PUBLISH");
        QVERIFY(QFileInfo(dir + QStringLiteral("/sheets")).isSymLink());
        // Nothing went through the link, and nothing of ours was left behind.
        QVERIFY(!QFileInfo::exists(dir + QStringLiteral("/sheets.moved/swapped.txt")));
        QVERIFY(QDir(dir + QStringLiteral("/sheets.moved"))
                    .entryList({ QStringLiteral(".ngpost-*.tmp") }, QDir::Files | QDir::Hidden)
                    .isEmpty());
        QDir(dir).removeRecursively();
#endif
    }

    void aPostInfoWhoseFolderIsReplacedIsNotWritten()
    {
#ifdef Q_OS_WIN
        QSKIP("a folder holding an open handle cannot be moved away on Windows");
#else
        Env env;
        QString error;
        const QString dir = QDir::tempPath() + QStringLiteral("/ngpost-c59d-")
            + QUuid::createUuid().toString(QUuid::Id128).left(8);
        QVERIFY(QDir().mkpath(dir + QStringLiteral("/sheets")));
        QVERIFY2(env.start(&error,
                           {},
                           postInfoConfig(dir, dir + QStringLiteral("/sheets/__nzbName__.txt"))),
                 qPrintable(error));
        // Right before the sheet takes its name, its folder goes away and
        // another one comes under the same name: the same key, not the place.
        qputenv("NGPOST_TEST_SWAP_PARENT_BEFORE_PUBLISH", "replaced");
        QSignalSpy logged(env.ngPost.get(), &NgPost::log);
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(env.post(QStringLiteral(
                                                                           "replaced")),
                                                                       Origin::Cli);
        QVERIFY(admission.accepted);
        QTRY_VERIFY_WITH_TIMEOUT(!env.ngPost->postQueue()->find(admission.postId), 20000);
        QTRY_COMPARE_WITH_TIMEOUT(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_path_refs "
                                                            "WHERE released_at IS NULL"))
                                      .toInt(),
                                  0,
                                  20000);
        qunsetenv("NGPOST_TEST_SWAP_PARENT_BEFORE_PUBLISH");
        QVERIFY(!QFileInfo::exists(dir + QStringLiteral("/sheets/replaced.txt")));
        QVERIFY(!QFileInfo::exists(dir + QStringLiteral("/sheets.moved/replaced.txt")));
        // Its temporary went with the folder: left there, never looked for elsewhere.
        QCOMPARE(QDir(dir + QStringLiteral("/sheets.moved"))
                     .entryList({ QStringLiteral(".ngpost-*.tmp") }, QDir::Files | QDir::Hidden)
                     .size(),
                 1);
        QVERIFY(QDir(dir + QStringLiteral("/sheets"))
                    .isEmpty(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot));
        bool said = false;
        for (const QList<QVariant> &line : std::as_const(logged))
            said = said
                || line.value(0).toString().contains(
                    QStringLiteral("a temporary file could not be removed"));
        QVERIFY(said);
        QDir(dir).removeRecursively();
#endif
    }

    void aResumeFindsItsSecretOnlyInWhatItWrote()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error,
                           { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") },
                           QStringLiteral("HISTORY_STORE_PASSWORDS = false\n")),
                 qPrintable(error));
        PostingJobOptions options = env.post(QStringLiteral("witnessed"), 1024 * 1024);
        options.declaredPassword = QStringLiteral("witnessed-42");
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(options, Origin::Cli);
        QVERIFY(admission.accepted);
        const qint64 id = admission.postId;
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 5, 20000);
        // Before its first article: its header witnessed, owner only, recorded.
        const QString head = env.scalar(QStringLiteral("SELECT head_path FROM post_runs WHERE "
                                                       "run_no=1"))
                                 .toString();
        QVERIFY(!head.isEmpty());
        QVERIFY(contentsOf(head).contains("witnessed-42"));
#ifndef Q_OS_WIN
        QCOMPARE(QFileInfo(head).permissions() & (QFileDevice::ReadGroup | QFileDevice::ReadOther),
                 QFileDevice::Permissions());
#endif
        queue::PostQueue *queue = env.ngPost->postQueue();
        QVERIFY(queue->setHeld({ id }, true, queue->view()).ok());
        QTRY_VERIFY_WITH_TIMEOUT(queue->find(id) && queue->find(id)->lifecycle == Lifecycle::Queued,
                                 10000);
        QVERIFY(QFileInfo::exists(head)); // kept with its run
        // As after a restart: nothing of the secret is known but what it wrote.
        qputenv("NGPOST_TEST_FORGET_SESSION_SECRETS", "1");
        QVERIFY(queue->setHeld({ id }, false, queue->view()).ok());
        QTRY_VERIFY_WITH_TIMEOUT(!queue->find(id), 30000);
        qunsetenv("NGPOST_TEST_FORGET_SESSION_SECRETS");
        QCOMPARE(env.scalar(QStringLiteral("SELECT status FROM posts")).toString(),
                 QStringLiteral("success"));
        const QString nzb = env.root + QStringLiteral("/witnessed.nzb");
        QVERIFY(contentsOf(nzb).contains("witnessed-42"));
        // Published and confirmed: its witnesses served their purpose.
        QTRY_VERIFY(!QFileInfo::exists(head));
    }

    void aResumeWhoseWitnessChangedIsLeftWithoutItsSecret()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error,
                           { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") },
                           QStringLiteral("HISTORY_STORE_PASSWORDS = false\n")),
                 qPrintable(error));
        PostingJobOptions options = env.post(QStringLiteral("tampered"), 1024 * 1024);
        options.declaredPassword = QStringLiteral("tampered-42");
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(options, Origin::Cli);
        QVERIFY(admission.accepted);
        const qint64 id = admission.postId;
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 5, 20000);
        queue::PostQueue *queue = env.ngPost->postQueue();
        QVERIFY(queue->setHeld({ id }, true, queue->view()).ok());
        QTRY_VERIFY_WITH_TIMEOUT(queue->find(id) && queue->find(id)->lifecycle == Lifecycle::Queued,
                                 10000);
        const QString head = env.scalar(QStringLiteral("SELECT head_path FROM post_runs WHERE "
                                                       "run_no=1"))
                                 .toString();
        // Someone writes another secret into it.
        QTest::qWait(20);
        QFile witness(head);
        QVERIFY(witness.open(QIODevice::ReadWrite));
        QByteArray body = witness.readAll();
        body.replace("tampered-42", "forged--42!");
        QVERIFY(witness.seek(0) && witness.write(body) == body.size());
        witness.close();
        const int before = env.settledArticles(); // what was on its way has landed
        QVERIFY(before >= 0);
        qputenv("NGPOST_TEST_FORGET_SESSION_SECRETS", "1");
        QVERIFY(queue->setHeld({ id }, false, queue->view()).ok());
        QTest::qWait(1500);
        qunsetenv("NGPOST_TEST_FORGET_SESSION_SECRETS");
        // Never resumed under another secret: nothing more is sent.
        QCOMPARE(env.mock.receivedArticles().size(), before);
        QVERIFY(env.scalar(QStringLiteral("SELECT status FROM posts")).toString()
                != QStringLiteral("success"));
    }

    void aGeneratedSecretSurvivesItsRunsBeingRenewed()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error,
                           { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") },
                           QStringLiteral("HISTORY_STORE_PASSWORDS = false\n")),
                 qPrintable(error));
        PostingJobOptions options = env.post(QStringLiteral("generated"), 2 * 1024 * 1024);
        options.rarPass = QStringLiteral("generated-7f3");
        options.passwordGenerated = true;
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(options, Origin::Cli);
        QVERIFY(admission.accepted);
        const qint64 id = admission.postId;
        queue::PostQueue *queue = env.ngPost->postQueue();
        // Held twice: three runs, the last one with nothing known but what they wrote.
        for (int hold = 0; hold < 2; ++hold) {
            const int before = env.mock.receivedArticles().size();
            QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > before + 5, 20000);
            QVERIFY(queue->setHeld({ id }, true, queue->view()).ok());
            QTRY_VERIFY_WITH_TIMEOUT(queue->find(id)
                                         && queue->find(id)->lifecycle == Lifecycle::Queued,
                                     10000);
            qputenv("NGPOST_TEST_FORGET_SESSION_SECRETS", "1");
            QVERIFY(queue->setHeld({ id }, false, queue->view()).ok());
        }
        QTRY_VERIFY_WITH_TIMEOUT(!queue->find(id), 40000);
        qunsetenv("NGPOST_TEST_FORGET_SESSION_SECRETS");
        QCOMPARE(env.scalar(QStringLiteral("SELECT status FROM posts")).toString(),
                 QStringLiteral("success"));
        QCOMPARE(env.scalar(QStringLiteral("SELECT COUNT(*) FROM post_runs")).toInt(), 3);
        QVERIFY(contentsOf(env.root + QStringLiteral("/generated.nzb")).contains("generated-7f3"));
    }

    void aScratchSomeoneReplacedIsNeverRemoved()
    {
#ifdef Q_OS_WIN
        QSKIP("a file open for writing cannot be renamed away on Windows");
#endif
        Env env;
        QString error;
        QVERIFY2(env.start(&error, { QStringLiteral("--slow-mode-ms"), QStringLiteral("20") }),
                 qPrintable(error));
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(
            env.post(QStringLiteral("swapped"), 1024 * 1024),
            Origin::Cli);
        QVERIFY(admission.accepted);
        QTRY_VERIFY_WITH_TIMEOUT(env.mock.receivedArticles().size() > 5, 20000);
        const QString scratch = env.scalar(QStringLiteral("SELECT scratch_nzb_path FROM post_runs"))
                                    .toString();
        QVERIFY(!scratch.isEmpty());
        // Its scratch moved away, another file put at its name while it streams.
        QVERIFY(QFile::rename(scratch, scratch + QStringLiteral(".aside")));
        QFile foreign(scratch);
        QVERIFY(foreign.open(QIODevice::WriteOnly) && foreign.write("foreign") == 7);
        foreign.close();
        QTRY_VERIFY_WITH_TIMEOUT(!env.ngPost->postQueue()->find(admission.postId), 30000);
        QCOMPARE(env.scalar(QStringLiteral("SELECT status FROM posts")).toString(),
                 QStringLiteral("success"));
        QCOMPARE(contentsOf(scratch), QByteArray("foreign"));
    }

    void aWitnessNameTakenSendsNothing()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        PostingJobOptions options = env.post(QStringLiteral("blocked"));
        options.declaredPassword = QStringLiteral("blocked-1");
        qputenv("NGPOST_TEST_OCCUPY_HEAD", "1");
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(options, Origin::Cli);
        QVERIFY(admission.accepted);
        QTest::qWait(1500);
        qunsetenv("NGPOST_TEST_OCCUPY_HEAD");
        QCOMPARE(env.mock.receivedArticles().size(), 0); // never without its witness
        const QStringList heads = QDir(env.root + QStringLiteral("/.ngpost-work"))
                                      .entryList({ QStringLiteral("*.head") }, QDir::Files);
        QCOMPARE(heads.size(), 1);
        QCOMPARE(contentsOf(env.root + QStringLiteral("/.ngpost-work/") + heads.first()),
                 QByteArray("theirs")); // left as it was
    }

    void resumeEndsATechnicalPause()
    {
        Env env;
        QString error;
        QVERIFY2(env.start(&error), qPrintable(error));
        QVERIFY(env.sql(QStringLiteral(
            "CREATE TRIGGER refuse_stage BEFORE UPDATE OF stage ON post_queue WHEN NEW.stage <> "
            "OLD.stage BEGIN SELECT RAISE(ABORT, 'injected'); END")));
        const NgPost::QueueAdmission admission = env.ngPost->admitPost(env.post(QStringLiteral(
                                                                           "paused")),
                                                                       Origin::Cli);
        QVERIFY(admission.accepted);
        QTRY_VERIFY_WITH_TIMEOUT(env.ngPost->queueSchedulerForTest()->isTechnicallyPaused(), 5000);
        QVERIFY(env.ngPost->isPaused()); // shown as paused: Resume is the way out
        QCOMPARE(env.mock.receivedArticles().size(), 0);

        QVERIFY(env.sql(QStringLiteral("DROP TRIGGER refuse_stage")));
        env.ngPost->resume();
        QTRY_VERIFY_WITH_TIMEOUT(!env.ngPost->postQueue()->find(admission.postId), 20000);
        QVERIFY(!env.ngPost->isPaused());
        QCOMPARE(env.scalar(QStringLiteral("SELECT status FROM posts")).toString(),
                 QStringLiteral("success"));
        QVERIFY(env.mock.receivedArticles().size() > 0);
    }
};

NGPOST_TEST_MAIN_WITH(tst_NgPostQueue, faketools::main)
#include "tst_NgPostQueue.moc"
