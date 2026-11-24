// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The key a path is reserved under (plan_queue.md lot C5.9): two spellings of
// one place give one key, whatever links or case say.
//
//========================================================================

#include "utils/PathKey.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QtTest>

class tst_PathKey : public QObject
{
    Q_OBJECT

private slots:
    void aMissingPartIsKeptAsWritten()
    {
        QTemporaryDir dir;
        const auto key = pathkey::of(dir.filePath(QStringLiteral("not/yet/there.nzb")));
        QVERIFY(key);
        const QString base = QFileInfo(dir.path()).canonicalFilePath();
        QCOMPARE(*key, (base + QStringLiteral("/not/yet/there.nzb")).toCaseFolded());
    }

    void dotsAndRelativePartsAreResolved()
    {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("a/b")));
        QCOMPARE(pathkey::of(dir.filePath(QStringLiteral("a/b/../b/./f.nzb"))),
                 pathkey::of(dir.filePath(QStringLiteral("a/b/f.nzb"))));
    }

    void aLinkNamesTheSamePlace()
    {
#ifdef Q_OS_WIN
        QSKIP("symbolic links need a privilege the test runners do not have");
#else
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("real")));
        QVERIFY(QFile::link(dir.filePath(QStringLiteral("real")),
                            dir.filePath(QStringLiteral("alias"))));
        QCOMPARE(pathkey::of(dir.filePath(QStringLiteral("alias/out.nzb"))),
                 pathkey::of(dir.filePath(QStringLiteral("real/out.nzb"))));
#endif
    }

    void aDotDotAfterALinkLeavesWhereTheLinkLeads()
    {
#ifdef Q_OS_WIN
        QSKIP("symbolic links need a privilege the test runners do not have");
#else
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("real/sub")));
        QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("base")));
        QVERIFY(QFile::link(dir.filePath(QStringLiteral("real/sub")),
                            dir.filePath(QStringLiteral("base/alias"))));
        const auto key = pathkey::of(dir.filePath(QStringLiteral("base/alias/../out.nzb")));
        QVERIFY(key);
        QCOMPARE(key, pathkey::of(dir.filePath(QStringLiteral("real/out.nzb"))));
        QVERIFY(key != pathkey::of(dir.filePath(QStringLiteral("base/out.nzb"))));
#endif
    }

    void aLinkAsTheLastEntryIsThatEntry()
    {
#ifdef Q_OS_WIN
        QSKIP("symbolic links need a privilege the test runners do not have");
#else
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("out")));
        QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("other")));
        QFile target(dir.filePath(QStringLiteral("other/target.nzb")));
        QVERIFY(target.open(QIODevice::WriteOnly));
        target.close();
        QVERIFY(QFile::link(dir.filePath(QStringLiteral("other/target.nzb")),
                            dir.filePath(QStringLiteral("out/post.nzb"))));
        const QString link = dir.filePath(QStringLiteral("out/post.nzb"));
        // Read through, it is where it leads; replaced by a rename, it is itself.
        QCOMPARE(pathkey::of(link), pathkey::of(dir.filePath(QStringLiteral("other/target.nzb"))));
        const auto entry = pathkey::of(link, nullptr, pathkey::Last::Entry);
        QVERIFY(entry);
        QCOMPARE(*entry,
                 (QFileInfo(dir.path()).canonicalFilePath() + QStringLiteral("/out/post.nzb"))
                     .toCaseFolded());
        // A dangling one too: the entry exists, whatever it names.
        QVERIFY(QFile::link(dir.filePath(QStringLiteral("nowhere")),
                            dir.filePath(QStringLiteral("out/gone.nzb"))));
        QVERIFY(pathkey::of(dir.filePath(QStringLiteral("out/gone.nzb")),
                            nullptr,
                            pathkey::Last::Entry));
        // A plain file is the same either way.
        QCOMPARE(pathkey::of(dir.filePath(QStringLiteral("other/target.nzb")),
                             nullptr,
                             pathkey::Last::Entry),
                 pathkey::of(dir.filePath(QStringLiteral("other/target.nzb"))));
#endif
    }

    void aDotDotAfterAMissingFolderGivesNoKey()
    {
        QTemporaryDir dir;
        QString error;
        QVERIFY(!pathkey::of(dir.filePath(QStringLiteral("new/../out.nzb")), &error));
        QVERIFY2(error.startsWith(QStringLiteral("path_ambiguous")), qPrintable(error));
    }

    void aDanglingLinkGivesNoKey()
    {
#ifdef Q_OS_WIN
        QSKIP("symbolic links need a privilege the test runners do not have");
#else
        QTemporaryDir dir;
        QVERIFY(QFile::link(dir.filePath(QStringLiteral("nowhere")),
                            dir.filePath(QStringLiteral("dangling"))));
        QString error;
        QVERIFY(!pathkey::of(dir.filePath(QStringLiteral("dangling/out.nzb")), &error));
        QVERIFY2(error.startsWith(QStringLiteral("path_unresolved")), qPrintable(error));
        QVERIFY(!pathkey::of(dir.filePath(QStringLiteral("dangling"))));
#endif
    }

    void caseNormalizationAndTrailingMarksNameOnePlace()
    {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("Folder")));
        const auto key = pathkey::of(dir.filePath(QStringLiteral("Folder/Post.nzb")));
        QVERIFY(key);
        // Whatever this file system says: a reservation never misses such an alias.
        QCOMPARE(pathkey::of(dir.filePath(QStringLiteral("folder/POST.nzb"))), key);
        QCOMPARE(pathkey::of(dir.filePath(QStringLiteral("Folder/Post.nzb. "))), key);
        const QString nfc = QStringLiteral("Folder/caf\u00e9.nzb");
        const QString nfd = QStringLiteral("Folder/cafe\u0301.nzb");
        QCOMPARE(pathkey::of(dir.filePath(nfd)), pathkey::of(dir.filePath(nfc)));
        QVERIFY(pathkey::of(dir.filePath(QStringLiteral("Folder/Post2.nzb"))) != key);
    }

    void aFolderCoversWhatItHoldsAndNothingElse()
    {
        QVERIFY(pathkey::covers(QStringLiteral("/x/w"), QStringLiteral("/x/w")));
        QVERIFY(pathkey::covers(QStringLiteral("/x/w"), QStringLiteral("/x/w/f")));
        QVERIFY(!pathkey::covers(QStringLiteral("/x/w"), QStringLiteral("/x/w2/f")));
        QVERIFY(!pathkey::covers(QStringLiteral("/x/w/f"), QStringLiteral("/x/w")));
        QVERIFY(pathkey::covers(QStringLiteral("/"), QStringLiteral("/anything")));
    }
};

QTEST_GUILESS_MAIN(tst_PathKey)
#include "tst_PathKey.moc"
