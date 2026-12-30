// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// What the first start on a computer writes, and when a start is the first.
//
//========================================================================

#include "FirstConfig.h"
#include "TestEnv.h"
#include "utils/PathHelper.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTest>

using firstconfig::Computer;
using ngpost::tests::HomeSandbox;

namespace
{
bool put(const QString &path, const QByteArray &content)
{
    QFile file(path);
    return QDir().mkpath(QFileInfo(path).absolutePath()) && file.open(QIODevice::WriteOnly)
        && file.write(content) == content.size();
}

QByteArray read(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}
} // namespace

class TestFirstConfig : public QObject
{
    Q_OBJECT
private slots:
    void only_a_computer_without_ngpost_is_a_first_start();
    void the_protection_is_the_best_this_computer_can_do_data();
    void the_protection_is_the_best_this_computer_can_do();
    void a_file_that_is_there_is_never_written_over();
    void its_folders_are_made();
};

void TestFirstConfig::only_a_computer_without_ngpost_is_a_first_start()
{
    HomeSandbox sandbox;
    QVERIFY(firstconfig::isFirstStart());
    const QString config = PathHelper::configFilePath();
    // Empty or commented out, it is a choice: the defaults of the code.
    for (const QByteArray &content : { QByteArray(), QByteArray("# PAR2_PCT = 10\n") }) {
        QVERIFY(put(config, content));
        QVERIFY(!firstconfig::isFirstStart());
        QVERIFY(QFile::remove(config));
    }
    // A history, were it only what is left of one, or the marker of an adoption.
    const QString folder = PathHelper::configDirPath() + QLatin1Char('/');
    for (const QString &name : { PathHelper::historyDbFileName(),
                                 PathHelper::historyDbFileName() + "-wal",
                                 QString(".ngPost_config_migration") }) {
        QVERIFY(put(folder + name, "posts"));
        QVERIFY2(!firstconfig::isFirstStart(), qPrintable(name));
        QVERIFY(QFile::remove(folder + name));
    }
    QVERIFY(firstconfig::isFirstStart());
#ifndef Q_OS_WIN // a link there needs a privilege
    QVERIFY(QFile::link(sandbox.rootPath() + "/unplugged/ngPost.conf", config));
    QVERIFY(!firstconfig::isFirstStart());
    QVERIFY(QFile::remove(config));
    // Of ngPost 4.16, were it unreadable: there is something to adopt.
    QVERIFY(put(PathHelper::legacyConfigFilePath(), "FROM = me@example.org\n"));
    QVERIFY(!firstconfig::isFirstStart());
#endif
}

void TestFirstConfig::the_protection_is_the_best_this_computer_can_do_data()
{
    QTest::addColumn<QString>("archiver");
    QTest::addColumn<bool>("par2");
    QTest::addColumn<QString>("folder");
    QTest::addColumn<QString>("pack");
    const QString all = "PACK = COMPRESS, GEN_NAME, GEN_PASS, GEN_PAR2";
    QTest::newRow("both") << "rar" << true << "/var/tmp" << all;
    QTest::newRow("7-Zip") << "7zip" << true << "/var/tmp" << all;
    QTest::newRow("no archiver") << "" << true << "/var/tmp" << "PACK = GEN_PAR2";
    QTest::newRow("no PAR2") << "rar" << false << "/var/tmp" << "";
    QTest::newRow("nothing") << "" << false << "/var/tmp" << "";
    QTest::newRow("no folder to prepare in") << "rar" << true << "" << "";
}

void TestFirstConfig::the_protection_is_the_best_this_computer_can_do()
{
    QFETCH(QString, archiver);
    QFETCH(bool, par2);
    QFETCH(QString, folder);
    QFETCH(QString, pack);
    Computer computer;
    computer.archiver = archiver;
    computer.par2 = par2;
    computer.nzbFolder = "/home/me/Documents/NZB";
    computer.tempFolder = folder;
    computer.language = "fr";
    const QStringList lines = firstconfig::text(computer).split('\n');
    QCOMPARE(lines.filter("PACK = C") + lines.filter("PACK = G"),
             pack.isEmpty() ? QStringList() : QStringList(pack));
    QCOMPARE(lines.contains("RAR_TOOL = " + archiver), !archiver.isEmpty());
    QCOMPARE(lines.contains("TMP_DIR = " + folder), !folder.isEmpty());
    QCOMPARE(lines.filter("TMP_DIR").size(), folder.isEmpty() ? 0 : 1);
    for (const QString &line : { QString("lang = fr"),
                                 QString("nzbPath = /home/me/Documents/NZB"),
                                 QString("PAR2_PCT = 10"),
                                 QString("LENGTH_PASS = 16"),
                                 QString("RAR_SIZE = 100"),
                                 QString("RAR_MAX = 99"),
                                 QString("GEN_FROM = true"),
                                 QString("PREPARE_PACKING = true"),
                                 QString("QUEUE_PREPARED_MAX = 2") })
        QVERIFY2(lines.contains(line), qPrintable(line));
}

void TestFirstConfig::a_file_that_is_there_is_never_written_over()
{
    QTemporaryDir folder;
    const QString path = folder.filePath("new/ngPost.conf");
    QVERIFY(firstconfig::write(path, "lang = fr\n"));
    QCOMPARE(read(path), QByteArray("lang = fr\n"));
#ifndef Q_OS_WIN
    QCOMPARE(QFileInfo(path).permissions() & (QFile::ReadGroup | QFile::ReadOther),
             QFile::Permissions());
#endif
    QVERIFY(!firstconfig::write(path, "lang = de\n"));
    QCOMPARE(read(path), QByteArray("lang = fr\n"));
    // Nor is anything left beside it.
    QCOMPARE(QDir(folder.filePath("new")).entryList(QDir::Files | QDir::Hidden).size(), 1);
}

void TestFirstConfig::its_folders_are_made()
{
    HomeSandbox sandbox;
    const Computer computer = firstconfig::lookAround({ "en" });
    QCOMPARE(computer.language, QString("en"));
    QVERIFY(QFileInfo(computer.tempFolder).isDir());
    QVERIFY(QFileInfo(computer.nzbFolder).isDir());
    QCOMPARE(computer.nzbFolder, sandbox.rootPath() + "/Documents/NZB");
    // Nothing of the tries is left.
    QVERIFY(
        QDir(computer.tempFolder).entryList({ ".ngpost-*" }, QDir::Files | QDir::Hidden).isEmpty());
}

QTEST_GUILESS_MAIN(TestFirstConfig)
#include "tst_FirstConfig.moc"
