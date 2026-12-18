// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Publishing a file we wrote (plan_queue.md lot C5.9c): whole or not at all,
// and what is already there kept unless replacing was asked.
//
//========================================================================

#include "utils/AtomicPublish.h"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

using atomicpublish::Outcome;

class tst_AtomicPublish : public QObject
{
    Q_OBJECT

    //! A temporary file of ours, next to @p destination, holding @p body.
    static QString staged(const QString &destination, const QByteArray &body)
    {
        const QString path = atomicpublish::stagingPath(destination);
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly) || file.write(body) != body.size()
            || !atomicpublish::syncFile(file))
            return {};
        return path;
    }
    static QByteArray contents(const QString &path)
    {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("<missing>");
    }
    //! What @p dir holds, hidden names included.
    static QStringList leftovers(const QTemporaryDir &dir)
    {
        return QDir(dir.path()).entryList(QDir::Files | QDir::Hidden | QDir::System);
    }

private slots:
    void cleanup()
    {
        qunsetenv("NGPOST_TEST_NO_ATOMIC_RENAME");
        qunsetenv("NGPOST_TEST_NO_HARD_LINK");
        qunsetenv("NGPOST_TEST_FAIL_DIR_SYNC");
        qunsetenv("NGPOST_TEST_KEEP_STAGED");
    }

    void aStagingNameIsHiddenUniqueAndBesideItsDestination()
    {
        QTemporaryDir dir;
        const QString destination = dir.filePath(QStringLiteral("post.nzb"));
        const QString first = atomicpublish::stagingPath(destination);
        QCOMPARE(QFileInfo(first).absolutePath(), QFileInfo(destination).absolutePath());
        QVERIFY(QFileInfo(first).fileName().startsWith(QLatin1Char('.')));
        QVERIFY(first != atomicpublish::stagingPath(destination));
        QVERIFY(!QFileInfo::exists(first)); // nothing created
        // Short whatever its destination: a name that fits never gets one that does not.
        const QString longest = dir.filePath(QString(240, QLatin1Char('n'))
                                             + QStringLiteral(".nzb"));
        QVERIFY(QFileInfo(atomicpublish::stagingPath(longest)).fileName().size() < 32);
    }

    void aDotDotAfterALinkIsLeftToTheSystem()
    {
#ifdef Q_OS_WIN
        QSKIP("symbolic links need a privilege the test runners do not have");
#else
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("real/sub")));
        QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("base/out")));
        QVERIFY(QFile::link(dir.filePath(QStringLiteral("real/sub")),
                            dir.filePath(QStringLiteral("base/alias"))));
        // alias/.. is real/, not base/: what a lexical clean would say.
        const QString destination = dir.filePath(QStringLiteral("base/alias/../post.nzb"));
        const QString temporary = staged(destination, "here");
        QVERIFY(!temporary.isEmpty());
        QCOMPARE(QDir(dir.filePath(QStringLiteral("real")))
                     .entryList({ QStringLiteral(".ngpost-*.tmp") }, QDir::Files | QDir::Hidden)
                     .size(),
                 1);
        const auto result = atomicpublish::publish(temporary, destination, false);
        QCOMPARE(result.outcome, Outcome::Published);
        QCOMPARE(contents(dir.filePath(QStringLiteral("real/post.nzb"))), QByteArray("here"));
        QVERIFY(!QFileInfo::exists(dir.filePath(QStringLiteral("base/post.nzb"))));
#endif
    }

    void aFreePlaceIsPublished()
    {
        QTemporaryDir dir;
        const QString destination = dir.filePath(QStringLiteral("post.nzb"));
        const auto result = atomicpublish::publish(staged(destination, "new"), destination, false);
        QCOMPARE(result.outcome, Outcome::Published);
        QCOMPARE(contents(destination), QByteArray("new"));
        QCOMPARE(leftovers(dir), QStringList{ QStringLiteral("post.nzb") });
    }

    void anOccupiedPlaceIsLeftAsItWas()
    {
        QTemporaryDir dir;
        const QString destination = dir.filePath(QStringLiteral("post.nzb"));
        QFile old(destination);
        QVERIFY(old.open(QIODevice::WriteOnly) && old.write("theirs") == 6);
        old.close();
        const auto result = atomicpublish::publish(staged(destination, "ours"), destination, false);
        QCOMPARE(result.outcome, Outcome::Exists);
        QVERIFY(!result.published());
        QCOMPARE(contents(destination), QByteArray("theirs"));
        QCOMPARE(leftovers(dir), QStringList{ QStringLiteral("post.nzb") });
    }

    void replacingIsWholeAndOnlyWhenAsked()
    {
        QTemporaryDir dir;
        const QString destination = dir.filePath(QStringLiteral("post.nzb"));
        QFile old(destination);
        QVERIFY(old.open(QIODevice::WriteOnly) && old.write("before") == 6);
        old.close();
        const auto result = atomicpublish::publish(staged(destination, "after"), destination, true);
        QCOMPARE(result.outcome, Outcome::Published);
        QCOMPARE(contents(destination), QByteArray("after"));
        QCOMPARE(leftovers(dir), QStringList{ QStringLiteral("post.nzb") });
    }

    void withoutAnAtomicRenameAHardLinkStandsIn()
    {
#ifdef Q_OS_WIN
        QSKIP("MoveFileExW never replaces: no other way is needed");
#else
        qputenv("NGPOST_TEST_NO_ATOMIC_RENAME", "1");
        QTemporaryDir dir;
        const QString destination = dir.filePath(QStringLiteral("post.nzb"));
        auto result = atomicpublish::publish(staged(destination, "linked"), destination, false);
        QCOMPARE(result.outcome, Outcome::Published);
        QCOMPARE(contents(destination), QByteArray("linked"));
        QCOMPARE(leftovers(dir), QStringList{ QStringLiteral("post.nzb") });
        // Still never over what is there.
        result = atomicpublish::publish(staged(destination, "again"), destination, false);
        QCOMPARE(result.outcome, Outcome::Exists);
        QCOMPARE(contents(destination), QByteArray("linked"));
        QCOMPARE(leftovers(dir), QStringList{ QStringLiteral("post.nzb") });
#endif
    }

    void withNeitherNothingIsPublished()
    {
        qputenv("NGPOST_TEST_NO_ATOMIC_RENAME", "1");
        qputenv("NGPOST_TEST_NO_HARD_LINK", "1");
        QTemporaryDir dir;
        const QString destination = dir.filePath(QStringLiteral("post.nzb"));
        const auto result = atomicpublish::publish(staged(destination, "x"), destination, false);
        QCOMPARE(result.outcome, Outcome::Unsupported);
        QVERIFY(leftovers(dir).isEmpty());
    }

    void aLinkedNameWhoseStagingStaysIsStillPublished()
    {
#ifdef Q_OS_WIN
        QSKIP("no hard link step on Windows");
#else
        qputenv("NGPOST_TEST_NO_ATOMIC_RENAME", "1");
        qputenv("NGPOST_TEST_KEEP_STAGED", "1");
        QTemporaryDir dir;
        const QString destination = dir.filePath(QStringLiteral("post.nzb"));
        const QString temporary = staged(destination, "both");
        const auto result = atomicpublish::publish(temporary, destination, false);
        QCOMPARE(result.outcome, Outcome::Published);
        QVERIFY(result.stagedLeft); // said, never taken for a failure
        QCOMPARE(contents(destination), QByteArray("both"));
#endif
    }

    void aFolderThatCannotBeMadeDurableIsSaid()
    {
        qputenv("NGPOST_TEST_FAIL_DIR_SYNC", "1");
        QTemporaryDir dir;
        const QString destination = dir.filePath(QStringLiteral("post.nzb"));
        const auto result = atomicpublish::publish(staged(destination, "x"), destination, false);
        QCOMPARE(result.outcome, Outcome::PublishedUnsynced);
        QVERIFY(result.published());
        QCOMPARE(contents(destination), QByteArray("x")); // there, and left there
    }
};

QTEST_GUILESS_MAIN(tst_AtomicPublish)
#include "tst_AtomicPublish.moc"
