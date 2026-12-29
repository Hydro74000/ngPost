// Copyright (C) 2024-2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// tst_PostFlow.cpp — end-to-end posting with the mock NNTP server.
//
// Spawns the built ngPost CLI binary against the Python mock NNTP server
// and verifies:
//   * exit code 0
//   * the output .nzb file is valid XML and references the right number
//     of segments
//   * the mock dumped one .eml per segment with the expected headers
//
// This is the foundation that Phase 5 VPN E2E builds on: same flow, but
// the mock is reached via a WireGuard / OpenVPN tunnel instead of
// loopback, and we additionally assert on the peer IP recorded in the
// server log.
//
//========================================================================

#include <QtTest>
#include <csignal>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QXmlStreamReader>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cwchar>
#else
#include <unistd.h> // setpgid
#endif

#include "Fixtures.h"
#include "history/PostHistoryStore.h"
#include "MockNntpServer.h"
#include "TestEnv.h"

using ngpost::tests::fixturesDir;
using ngpost::tests::HomeSandbox;
using ngpost::tests::MockNntpServer;
using ngpost::tests::locateNgPostBinary;

namespace
{

bool hasPython3()
{
    return !QStandardPaths::findExecutable("python3").isEmpty()
           || !QStandardPaths::findExecutable("python").isEmpty();
}

QString pythonExecutable()
{
    QString python = QStandardPaths::findExecutable(QStringLiteral("python3"));
    if (python.isEmpty())
        python = QStandardPaths::findExecutable(QStringLiteral("python"));
    return python;
}

QString quotedCommandArg(QString arg)
{
    // QProcess::splitCommand uses three quotes for one literal quote.
    arg.replace(QLatin1Char('"'), QStringLiteral("\"\"\""));
    return QLatin1Char('"') + arg + QLatin1Char('"');
}

//! Run ngPost as a subprocess inside the given sandboxed HOME and return its
//! exit code. stdout/stderr are merged and stored in `output`.
int runNgPost(const QString &bin, const QStringList &args,
              const QString &sandboxHome, QString &output, int timeoutMs = 30000)
{
    QProcess p;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert("HOME", sandboxHome);
    env.insert("XDG_CONFIG_HOME", sandboxHome + QStringLiteral("/.config"));
    env.insert("APPDATA", sandboxHome);
    env.insert("USERPROFILE", sandboxHome);
    p.setProcessEnvironment(env);
    p.setProcessChannelMode(QProcess::MergedChannels);
    p.start(bin, args);
    if (!p.waitForStarted(5000))
        return -1;
    if (!p.waitForFinished(timeoutMs)) {
        p.kill();
        p.waitForFinished(2000);
        output = QString::fromLocal8Bit(p.readAll());
        return -2;
    }
    output = QString::fromLocal8Bit(p.readAll());
    // A crash must never look like an exit code: QProcess reports the signal
    // number on Unix, and SIGSEGV is 11 -- exactly ERROR_CODE::ERR_ARTICLE_SIZE.
    if (p.exitStatus() == QProcess::CrashExit) {
        output += QStringLiteral("\n[harness] ngPost died on signal %1 instead of exiting\n")
                          .arg(p.exitCode());
        return -3;
    }
    return p.exitCode();
}

//! Walk the .nzb XML and count <segment> elements (one per article).
int countSegmentsInNzb(const QByteArray &nzbBytes, QString *firstSubject = nullptr)
{
    QXmlStreamReader r(nzbBytes);
    int segments = 0;
    while (!r.atEnd()) {
        r.readNext();
        if (r.isStartElement() && r.name() == QLatin1String("segment"))
            ++segments;
        if (firstSubject && r.isStartElement()
            && r.name() == QLatin1String("file")
            && firstSubject->isEmpty()) {
            *firstSubject = r.attributes().value(QLatin1String("subject")).toString();
        }
    }
    return segments;
}

struct NzbFileEntry
{
    QString subject;
    QStringList segments;
};

QList<NzbFileEntry> collectNzbFiles(const QByteArray &nzbBytes)
{
    QList<NzbFileEntry> files;
    QXmlStreamReader r(nzbBytes);
    int current = -1;
    while (!r.atEnd()) {
        r.readNext();
        if (r.isStartElement() && r.name() == QLatin1String("file")) {
            NzbFileEntry entry;
            entry.subject = r.attributes().value(QLatin1String("subject")).toString();
            files << entry;
            current = files.size() - 1;
        } else if (r.isStartElement() && r.name() == QLatin1String("segment")
                   && current >= 0) {
            files[current].segments << r.readElementText();
        }
    }
    return files;
}

} // namespace

class TestPostFlow : public QObject
{
    Q_OBJECT

private:
    QString _bin;

private slots:
    void initTestCase();

    //! Post a 4-byte file through the mock. Exactly one article should be
    //! created and dumped, and the NZB should reference one <segment>.
    void post_tiny_file_one_segment();

    //! Post a file larger than the article size; the segment count must
    //! match ceil(filesize / articleSize) and every article ends up in the
    //! dump dir.
    void post_split_file_matches_segment_count();

    //! A builder may still be yEnc-encoding a reserved article when another
    //! builder reaches EOF. Connections must wait for that in-flight article,
    //! not close merely because their queue is momentarily empty.
    void multi_poster_waits_for_in_flight_articles_at_eof();

    //! Post over SSL using the mock's TLS port. ngPost rejects the
    //! mock's self-signed cert (no `--insecure-ssl` flag exists yet — this
    //! is current production behaviour). The test asserts the cert rejection
    //! is reported in the output, proving the QSslSocket path is wired up
    //! and the failure mode is what users would see if they pointed ngPost
    //! at a mis-configured NNTP provider.
    void ssl_rejects_self_signed_cert();

    //! With `-x`, the article Subject and From headers must NOT include the
    //! plaintext filename. Posts a file whose name is a fingerprint string
    //! we then grep for.
    void obfuscation_hides_filename_in_article_headers();

    //! With `-x`, the yEnc name of each article is drawn at random. The
    //! draws must stay varied across the articles of one post: the engine
    //! behind them is kept per thread rather than rebuilt per article, and a
    //! degenerate one would hand every article the same name.
    void obfuscation_gives_each_article_its_own_random_name();

    //! The yEnc format calls for eight hex digits in pcrc32. The payload below
    //! is chosen so its CRC32 is 0x051e59f4 -- a zero top nibble, which the
    //! unpadded formatting used to write as seven digits. One article in
    //! sixteen looks like this, so the assertion is deterministic rather than
    //! left to chance.
    void yenc_pcrc32_is_padded_to_eight_digits();

    //! The mock drops the connection after N bytes; ngPost must not crash or
    //! hang regardless of whether retry eventually succeeds.
    void retry_on_dropped_connection();
    void recovered_connection_is_successful_and_timestamped();
    //! Credentials the server refuses are not replayed at once, and three
    //! backoff cycles refused in a row stop the post with an error instead of
    //! retrying forever -- which is what gets a provider account blocked.
    //! Each cycle waits RESUME_WAIT (30 s minimum), so this takes a minute.
    void refused_credentials_stop_after_three_cycles();
    //! A refusal that clears up -- a provider still counting the connections
    //! of a crashed run -- must not stop the post before the third cycle.
    void refused_credentials_recover_before_the_limit();
    //! A server that stops reading mid-article leaves bytes queued: the socket
    //! timeout must drop the transport at once, not wait for a graceful close.
    void stalled_upload_times_out_promptly();
    void missing_parity_tool_stops_before_compression();
    void cli_parity_path_overrides_configured_engine();
    //! PAR2_TOOL names an engine automatic discovery cannot find, so the
    //! configuration falls back to another; --par2_path then points at the
    //! configured engine. That path must run with the configured arguments,
    //! not with the fallback's defaults, which the engine rejects.
    void cli_parity_path_to_the_configured_engine_keeps_its_arguments();
    //! par2j handed switches it does not know prints its usage and exits 0. The
    //! post must stop there, not go out without any recovery file.
    void parity_tool_that_writes_nothing_stops_the_post();
    void unavailable_compressor_stops_and_preserves_input_data();
    void unavailable_compressor_stops_and_preserves_input();
    //! A transport loss after the article body but before 240 is ambiguous,
    //! even when automatic resume is disabled: preserve it as unknown.
    void no_resume_transport_loss_is_unknown_and_nonzero();
    //! --rm_posted deletes the sources of a complete post only: an article the
    //! server refused leaves them in place, the complete control run does not.
    void rm_posted_keeps_sources_of_an_incomplete_post_data();
    void rm_posted_keeps_sources_of_an_incomplete_post();

    //! Resuming only the second file of a multi-file post must preserve the
    //! original history row/ordinal instead of overwriting file #1.
    void resume_history_post_preserves_original_file_ordinals();
    void resume_post_with_nothing_left_is_finalized_by_the_queue_engine_only();

    //! Config values are split on the first '=' only: server passwords,
    //! NZB paths and RAR passwords may legally contain '='.
    void config_values_keep_equals();

    //! End to end record sheet: the "taille post" written in it must be the
    //! bytes of the archive and its parity, WITHOUT the .nfo copied next to
    //! the rar volumes, and the private metadata must not reach the nzb.
    void post_info_file_reports_archive_and_par2_size_only();

    //! An nzb is an untrusted document. A segment whose message-id carries an
    //! XML-encoded CR/LF used to append a second command to an already
    //! authenticated NNTP session; the server must see one STAT, for the one
    //! well-formed segment, and never the injected id.
    void check_hostile_nzb_sends_one_stat_only();

    //! rar takes its password glued to the switch (-hp<pass>), so it is an
    //! ordinary argv entry, and the line that logs the command used to print
    //! it -- in CLI mode, not only under --debug. A job output pasted into a
    //! bug report carried the archive password with it.
    void archive_password_never_reaches_the_output();

    //! The queue engine (NGPOST_QUEUE_ENGINE=1, lot C3) posts a packed post
    //! through the queue: prepared, transferred, retired, and its history row
    //! is the one the admission wrote.
    void queue_engine_posts_a_packed_post_through_the_queue();

    //! SIGINT / SIGTERM, Ctrl+Break on Windows (lots C4.8, C4.9), each in its own process. The first signal
    //! keeps the queue and waits for the post commands; the second, or the
    //! exit watchdog, ends the process at once; the historical engine still
    //! quits at once; a GUI run closes without a dialog.
    void queue_engine_stop_signal_keeps_the_post();
    void queue_engine_stop_signal_waits_for_post_commands();
    //! --queue_restore goes on with a transfer cut short, nothing confirmed
    //! sent again, then ends; what it cannot send is said and kept (lot C8d).
    void queue_restore_goes_on_with_what_was_sent();
    void queue_restore_says_what_it_leaves();
    //! What an earlier run left is said by a classic one, and not touched.
    void a_new_run_says_what_an_earlier_one_left();
    //! QUEUE_KEEP_ON_CLOSE = clear: a stop signal takes the queue out, what
    //! was sent still resumable; never what --queue_restore took over.
    void a_stop_signal_clears_the_queue_when_asked_to();
    //! A daemon whose restored post is blocked still posts what comes in.
    void a_daemon_goes_on_watching_beside_a_blocked_post();
    //! A stop to ngPost's whole process group, as Ctrl+C in a terminal (lot
    //! C5.6): its post commands are out of reach and end their work.
    void stop_to_the_whole_group_spares_the_post_commands();
    void queue_engine_second_stop_signal_forces_the_exit();
    void queue_engine_exit_watchdog_ends_a_stuck_exit();
    void stop_signal_at_start_exits_cleanly();
    void historical_engine_stop_signal_quits_at_once();
    void gui_stop_signal_closes_without_a_dialog();
    //! The same escalation when the output is a full pipe nobody reads: the
    //! main thread is stuck writing, the diagnostic must not stick too.
    void exit_watchdog_ends_a_run_stuck_on_its_output();
    void second_stop_signal_ends_a_run_stuck_on_its_output();
    //! Windows: the end of the session (sent here to the hidden window of a
    //! command line run) keeps the queue like a stop signal; and an NZB
    //! another program holds open is not replaced, the old one stays intact.
    void session_end_keeps_the_queue_of_a_command_line_run();
    void queue_engine_locked_nzb_keeps_the_previous_one();
};

void TestPostFlow::initTestCase()
{
    if (!hasPython3())
        QSKIP("python3 not on PATH; integration tests need it");
    _bin = locateNgPostBinary();
    if (_bin.isEmpty())
        QSKIP("ngPost binary not found. Build it first or set NGPOST_BIN.");
    qInfo() << "Using binary:" << _bin;
}

void TestPostFlow::post_tiny_file_one_segment()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start());

    // Tiny input — 4 bytes, well under the default article size, so exactly
    // one segment is expected.
    const QString inPath = sandbox.rootPath() + QStringLiteral("/tiny.bin");
    {
        QFile in(inPath);
        QVERIFY(in.open(QIODevice::WriteOnly));
        in.write("hey!");
    }
    const QString nzbPath = sandbox.rootPath() + QStringLiteral("/tiny.nzb");

    const QString srv = QStringLiteral("u:p@@@127.0.0.1:%1:1:nossl").arg(mock.port());
    const QStringList args = {
        "-S", srv,
        "-i", inPath,
        "-o", nzbPath,
        "-g", "alt.binaries.test",
        "--quiet",
        "--disp_progress", "none",
    };

    QString out;
    const int exitCode = runNgPost(_bin, args, sandbox.rootPath(), out);
    QVERIFY2(exitCode == 0,
             qPrintable(QStringLiteral("ngPost exit=%1, output:\n%2").arg(exitCode).arg(out)));

    QVERIFY2(QFile::exists(nzbPath),
             qPrintable(QStringLiteral("NZB not written; output:\n%1").arg(out)));

    QFile nzb(nzbPath);
    QVERIFY(nzb.open(QIODevice::ReadOnly));
    const QByteArray nzbContent = nzb.readAll();
    QString subject;
    const int segs = countSegmentsInNzb(nzbContent, &subject);
    QCOMPARE(segs, 1);
    QVERIFY2(subject.contains("tiny.bin"),
             qPrintable(QStringLiteral("NZB <file subject=...> did not mention the input file. Subject was: %1").arg(subject)));

    const QStringList arts = mock.receivedArticles();
    QCOMPARE(arts.size(), 1);
    const QByteArray article = mock.readArticle(arts.first());
    QVERIFY(article.contains("Newsgroups: alt.binaries.test"));
    QVERIFY2(article.contains("ybegin"),
             "article body should contain a yEnc =ybegin header line");
}

void TestPostFlow::post_split_file_matches_segment_count()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start());

    // 8 KiB input + 1 KiB article size → 8 segments.
    const QString inPath = sandbox.rootPath() + QStringLiteral("/split.bin");
    {
        QFile in(inPath);
        QVERIFY(in.open(QIODevice::WriteOnly));
        QByteArray buf(8192, 'x');
        in.write(buf);
    }
    const QString nzbPath = sandbox.rootPath() + QStringLiteral("/split.nzb");

    const QString srv = QStringLiteral("u:p@@@127.0.0.1:%1:2:nossl").arg(mock.port());
    const QStringList args = {
        "-S", srv,
        "-i", inPath,
        "-o", nzbPath,
        "-g", "alt.binaries.test",
        "-a", "1024",
        "--quiet",
        "--disp_progress", "none",
    };

    QString out;
    const int exitCode = runNgPost(_bin, args, sandbox.rootPath(), out);
    QVERIFY2(exitCode == 0,
             qPrintable(QStringLiteral("ngPost exit=%1, output:\n%2").arg(exitCode).arg(out)));

    QFile nzb(nzbPath);
    QVERIFY(nzb.open(QIODevice::ReadOnly));
    const int segs = countSegmentsInNzb(nzb.readAll());
    QCOMPARE(segs, 8);

    const QStringList arts = mock.receivedArticles();
    QCOMPARE(arts.size(), 8);
}

void TestPostFlow::multi_poster_waits_for_in_flight_articles_at_eof()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start());

    // Two posters reserve these two parts concurrently. The second part is
    // deliberately tiny, so its builder can reach EOF while the first one is
    // still encoding. Before the in-flight hand-off was represented in
    // Poster, both connections closed and the process waited forever with the
    // encoded articles stranded in their queues.
    constexpr qint64 articleSize = 2 * 1024 * 1024;
    const QString inPath = sandbox.rootPath() + QStringLiteral("/uneven-split.bin");
    {
        QFile in(inPath);
        QVERIFY(in.open(QIODevice::WriteOnly));
        QVERIFY(in.resize(articleSize + 1));
    }
    const QString nzbPath = sandbox.rootPath() + QStringLiteral("/uneven-split.nzb");

    const QString srv = QStringLiteral("u:p@@@127.0.0.1:%1:2:nossl").arg(mock.port());
    QString out;
    const int exitCode = runNgPost(_bin,
                                   { "-S", srv, "-i", inPath, "-o", nzbPath,
                                     "-g", "alt.binaries.test",
                                     "-a", QString::number(articleSize),
                                     "-t", "4", // two Posters, one connection each
                                     "--quiet", "--disp_progress", "none" },
                                   sandbox.rootPath(), out, 10000);
    QVERIFY2(exitCode == 0,
             qPrintable(QStringLiteral("ngPost exit=%1, output:\n%2").arg(exitCode).arg(out)));

    QCOMPARE(mock.receivedArticles().size(), 2);
    QFile nzb(nzbPath);
    QVERIFY(nzb.open(QIODevice::ReadOnly));
    QCOMPARE(countSegmentsInNzb(nzb.readAll()), 2);
}

void TestPostFlow::ssl_rejects_self_signed_cert()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start({}, /*withTls=*/true));

    const QString inPath = sandbox.rootPath() + QStringLiteral("/tls.bin");
    {
        QFile in(inPath);
        QVERIFY(in.open(QIODevice::WriteOnly));
        in.write("over-tls!");
    }
    const QString nzbPath = sandbox.rootPath() + QStringLiteral("/tls.nzb");

    // ":ssl" suffix in the combined server spec.
    const QString srv = QStringLiteral("u:p@@@127.0.0.1:%1:1:ssl").arg(mock.sslPort());
    const QStringList args = {
        "-S", srv,
        "-i", inPath,
        "-o", nzbPath,
        "-g", "alt.binaries.test",
        "--disp_progress", "none",
    };

    QString out;
    // Cap the run at 8 seconds. ngPost will keep retrying with --no-quiet
    // so we'll see the SSL error within a second or two, then loop.
    const int exitCode = runNgPost(_bin, args, sandbox.rootPath(), out, /*timeoutMs=*/8000);

    // ngPost may either exit non-zero on its own or be killed by our
    // timeout (-2). Both are fine — we just need the SSL error message in
    // the captured output.
    QVERIFY2(out.contains("self-signed", Qt::CaseInsensitive)
                 || out.contains("certificate", Qt::CaseInsensitive),
             qPrintable(QStringLiteral("expected an SSL/cert error in output (exit=%1):\n%2").arg(exitCode).arg(out)));
}

void TestPostFlow::obfuscation_hides_filename_in_article_headers()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start());

    // Distinctive filename we can grep for.
    const QString secret = QStringLiteral("MY-SECRET-FILE-1234.bin");
    const QString inPath = sandbox.rootPath() + "/" + secret;
    {
        QFile in(inPath);
        QVERIFY(in.open(QIODevice::WriteOnly));
        in.write("don't-leak-me");
    }
    const QString nzbPath = sandbox.rootPath() + QStringLiteral("/obf.nzb");

    const QString srv = QStringLiteral("u:p@@@127.0.0.1:%1:1:nossl").arg(mock.port());
    const QStringList args = {
        "-S", srv,
        "-i", inPath,
        "-o", nzbPath,
        "-g", "alt.binaries.test",
        "-x",                // obfuscate article headers
        "--quiet",
        "--disp_progress", "none",
    };

    QString out;
    const int exitCode = runNgPost(_bin, args, sandbox.rootPath(), out);
    QVERIFY2(exitCode == 0,
             qPrintable(QStringLiteral("ngPost exit=%1, output:\n%2").arg(exitCode).arg(out)));

    const QStringList arts = mock.receivedArticles();
    QCOMPARE(arts.size(), 1);
    const QByteArray article = mock.readArticle(arts.first());

    // Look at the headers — the body's =ybegin line legitimately contains the
    // (obfuscated) yEnc name; we care that the original plaintext filename
    // doesn't leak into Subject/From.
    const int blank = article.indexOf("\r\n\r\n");
    const QByteArray headers = blank >= 0 ? article.left(blank) : article;
    QVERIFY2(!headers.contains(secret.toUtf8()),
             qPrintable(QStringLiteral("obfuscation leaked filename into article headers:\n%1")
                            .arg(QString::fromLatin1(headers))));
}

//! The yEnc name of an article, i.e. what follows " name=" on its =ybegin
//! line. Empty if the article carries no such line.
static QByteArray yEncName(const QByteArray &article)
{
    const int begin = article.indexOf("=ybegin ");
    if (begin < 0)
        return {};
    const int name = article.indexOf(" name=", begin);
    if (name < 0)
        return {};
    const int from = name + int(qstrlen(" name="));
    const int eol  = article.indexOf("\r\n", from);
    return eol < 0 ? article.mid(from) : article.mid(from, eol - from);
}

void TestPostFlow::obfuscation_gives_each_article_its_own_random_name()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start());

    // 3 KiB over 1 KiB articles → 3 segments, so the names can be compared.
    const QString inPath = sandbox.rootPath() + QStringLiteral("/obf-split.bin");
    {
        QFile in(inPath);
        QVERIFY(in.open(QIODevice::WriteOnly));
        in.write(QByteArray(3072, 'z'));
    }
    const QString nzbPath = sandbox.rootPath() + QStringLiteral("/obf-split.nzb");

    const QString srv = QStringLiteral("u:p@@@127.0.0.1:%1:2:nossl").arg(mock.port());
    QString out;
    const int exitCode = runNgPost(_bin,
                                   { "-S", srv, "-i", inPath, "-o", nzbPath,
                                     "-g", "alt.binaries.test", "-a", "1024", "-x",
                                     "--quiet", "--disp_progress", "none" },
                                   sandbox.rootPath(), out);
    QVERIFY2(exitCode == 0,
             qPrintable(QStringLiteral("ngPost exit=%1, output:\n%2").arg(exitCode).arg(out)));

    const QStringList arts = mock.receivedArticles();
    QCOMPARE(arts.size(), 3);

    const QRegularExpression randomName(QStringLiteral("\\A[0-9A-Za-z]{32,62}\\z"));
    QSet<QByteArray> names;
    for (const QString &art : arts) {
        const QByteArray name = yEncName(mock.readArticle(art));
        QVERIFY2(randomName.match(QString::fromLatin1(name)).hasMatch(),
                 qPrintable(QStringLiteral("yEnc name is not a 32-62 char random string: '%1'")
                                    .arg(QString::fromLatin1(name))));
        names.insert(name);
    }
    QCOMPARE(names.size(), arts.size()); // one distinct draw per article
}

void TestPostFlow::yenc_pcrc32_is_padded_to_eight_digits()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start());

    // zlib.crc32(b"ngPost pcrc32 padding fixture 10") == 0x051e59f4
    const QByteArray payload("ngPost pcrc32 padding fixture 10");
    const QString inPath = sandbox.rootPath() + QStringLiteral("/pcrc32.bin");
    {
        QFile in(inPath);
        QVERIFY(in.open(QIODevice::WriteOnly));
        QCOMPARE(in.write(payload), qint64(payload.size()));
    }
    const QString nzbPath = sandbox.rootPath() + QStringLiteral("/pcrc32.nzb");

    const QString srv = QStringLiteral("u:p@@@127.0.0.1:%1:1:nossl").arg(mock.port());
    QString out;
    const int exitCode = runNgPost(_bin,
                                   { "-S", srv, "-i", inPath, "-o", nzbPath,
                                     "-g", "alt.binaries.test",
                                     "--quiet", "--disp_progress", "none" },
                                   sandbox.rootPath(), out);
    QVERIFY2(exitCode == 0,
             qPrintable(QStringLiteral("ngPost exit=%1, output:\n%2").arg(exitCode).arg(out)));

    const QStringList arts = mock.receivedArticles();
    QCOMPARE(arts.size(), 1);
    const QByteArray article = mock.readArticle(arts.first());

    const QRegularExpression pcrc(QStringLiteral("pcrc32=([0-9a-f]*)"));
    const QRegularExpressionMatch m = pcrc.match(QString::fromLatin1(article));
    QVERIFY2(m.hasMatch(), "the article body carries no =yend pcrc32 field");
    QCOMPARE(m.captured(1), QStringLiteral("051e59f4"));
}

void TestPostFlow::retry_on_dropped_connection()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    // Drop the first connection after ~80 bytes (enough to greet+auth and
    // start an article transfer, then break). ngPost should reconnect and
    // succeed on retry.
    QVERIFY(mock.start({ "--drop-after-bytes", "80" }));

    const QString inPath = sandbox.rootPath() + QStringLiteral("/retry.bin");
    {
        QFile in(inPath);
        QVERIFY(in.open(QIODevice::WriteOnly));
        in.write("retry-me");
    }
    const QString nzbPath = sandbox.rootPath() + QStringLiteral("/retry.nzb");

    const QString srv = QStringLiteral("u:p@@@127.0.0.1:%1:1:nossl").arg(mock.port());
    QString out;
    const int code = runNgPost(_bin, {
        "-S", srv, "-i", inPath, "-o", nzbPath, "-g", "alt.binaries.test",
        "-r", "5",
        "--quiet", "--disp_progress", "none",
    }, sandbox.rootPath(), out, /*timeoutMs=*/60000);
    // We don't require success — the goal is to demonstrate that ngPost
    // doesn't hang or crash. Acceptable outcomes: (a) ngPost retried enough
    // times to complete (exit 0); (b) it gave up after -r retries with a
    // non-zero exit. Either way we want a NON-hanging finish.
    QVERIFY2(code != -1 && code != -2,
             qPrintable(QStringLiteral("ngPost crashed or timed out (code=%1):\n%2").arg(code).arg(out)));
}

namespace
{
//! One "connect" line per TCP connection the mock accepted.
int mockConnectionCount(const MockNntpServer &mock)
{
    QFile log(mock.logFile());
    if (!log.open(QIODevice::ReadOnly | QIODevice::Text))
        return -1;
    return QString::fromUtf8(log.readAll()).count(QStringLiteral("] connect ("));
}
}

void TestPostFlow::refused_credentials_stop_after_three_cycles()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start({ "--fail-auth" }));

    const QString inPath = sandbox.rootPath() + QStringLiteral("/refused.bin");
    {
        QFile in(inPath);
        QVERIFY(in.open(QIODevice::WriteOnly));
        in.write("refused");
    }
    const QString nzbPath = sandbox.rootPath() + QStringLiteral("/refused.nzb");
    const QString srv = QStringLiteral("u:wrong@@@127.0.0.1:%1:1:nossl").arg(mock.port());

    QString out;
    const int code = runNgPost(_bin,
                               {
                                   "-S",
                                   srv,
                                   "-i",
                                   inPath,
                                   "-o",
                                   nzbPath,
                                   "-g",
                                   "alt.binaries.test",
                                   "--disp_progress",
                                   "none",
                               },
                               sandbox.rootPath(),
                               out,
                               /*timeoutMs=*/150000);

    QVERIFY2(code > 0,
             qPrintable(QStringLiteral("refused credentials must end the run non-zero "
                                       "(code=%1):\n%2")
                            .arg(code)
                            .arg(out)));
    QVERIFY2(out.contains(QStringLiteral("refused the credentials 3 times in a row")),
             qPrintable(out));
    // One attempt per cycle: the old path replayed the credentials
    // nbMaxTrySending() more times on the spot, every cycle, forever.
    QCOMPARE(mockConnectionCount(mock), 3);
    QVERIFY(mock.receivedArticles().isEmpty());
}

void TestPostFlow::refused_credentials_recover_before_the_limit()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start({ "--fail-auth-count", "2" }));

    const QString inPath = sandbox.rootPath() + QStringLiteral("/late.bin");
    {
        QFile in(inPath);
        QVERIFY(in.open(QIODevice::WriteOnly));
        in.write("accepted on the third cycle");
    }
    const QString nzbPath = sandbox.rootPath() + QStringLiteral("/late.nzb");
    const QString srv = QStringLiteral("u:p@@@127.0.0.1:%1:1:nossl").arg(mock.port());

    QString out;
    const int code = runNgPost(_bin,
                               {
                                   "-S",
                                   srv,
                                   "-i",
                                   inPath,
                                   "-o",
                                   nzbPath,
                                   "-g",
                                   "alt.binaries.test",
                                   "--disp_progress",
                                   "none",
                               },
                               sandbox.rootPath(),
                               out,
                               /*timeoutMs=*/150000);

    // COMPLETED_WITH_ERRORS (1), not 0: NgPost::onErrorConnecting has always
    // marked the run as soon as a connection error is reported, even when the
    // post then completes. What this test pins is that it DOES complete.
    QVERIFY2(code == 1,
             qPrintable(QStringLiteral("ngPost exit=%1, output:\n%2").arg(code).arg(out)));
    QVERIFY2(out.contains(QStringLiteral("posted: 1")), qPrintable(out));
    QVERIFY2(out.contains(QStringLiteral("failed: 0")), qPrintable(out));
    QVERIFY2(!out.contains(QStringLiteral("refused the credentials")), qPrintable(out));
    QCOMPARE(mockConnectionCount(mock), 3);
    QCOMPARE(mock.receivedArticles().size(), 1);
    QVERIFY(QFile::exists(nzbPath));
}

void TestPostFlow::no_resume_transport_loss_is_unknown_and_nonzero()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start({ "--drop-before-post-reply" }));

    const QString inPath = sandbox.rootPath() + QStringLiteral("/ambiguous.bin");
    QFile input(inPath);
    QVERIFY(input.open(QIODevice::WriteOnly));
    input.write("ambiguous");
    input.close();

    const QString nzbPath = sandbox.rootPath() + QStringLiteral("/ambiguous.nzb");
    const QString dbPath = sandbox.rootPath() + QStringLiteral("/history.sqlite");
    const QString confPath = sandbox.rootPath() + QStringLiteral("/ngPost.conf");
    QFile conf(confPath);
    QVERIFY(conf.open(QIODevice::WriteOnly | QIODevice::Text));
    conf.write("NO_RESUME_AUTO = true\n");
    conf.close();

    const QString srv = QStringLiteral("u:p@@@127.0.0.1:%1:1:nossl").arg(mock.port());
    QString out;
    const int code = runNgPost(_bin, {
        "-c", confPath, "--post_db", dbPath,
        "-S", srv, "-i", inPath, "-o", nzbPath,
        "-g", "alt.binaries.test", "-r", "0", "--disp_progress", "none",
    }, sandbox.rootPath(), out, 30000);
    QVERIFY2(code > 0,
             qPrintable(QStringLiteral("ambiguous post must fail non-zero (code=%1):\n%2")
                            .arg(code).arg(out)));
    QVERIFY2(out.contains(QStringLiteral("unknown: 1")), qPrintable(out));
    QVERIFY2(out.contains(QStringLiteral("failed: 0")), qPrintable(out));

    PostHistoryStore store(dbPath, true);
    QString error;
    QVERIFY2(store.initialize(&error), qPrintable(error));
    QList<PostHistoryStore::PostSummary> const posts =
        store.listPosts(PostHistoryStore::ListFilter(), &error);
    QVERIFY2(!posts.isEmpty(), qPrintable(error));
    PostHistoryStore::PostDetails details;
    QVERIFY2(store.loadPostDetails(posts.first().id, &details, &error), qPrintable(error));
    QCOMPARE(details.files.size(), 1);
    QList<PostHistoryStore::ArticleSummary> const articles =
        details.articlesByFile.value(details.files.first().id);
    QCOMPARE(articles.size(), 1);
    QCOMPARE(articles.first().status, QStringLiteral("unknown"));
    QVERIFY(!articles.first().msgId.isEmpty());
    const QString ambiguousMsgId = articles.first().msgId;
    QVERIFY(posts.first().resumable);

    // A later explicit resume must never reuse the Message-ID whose first
    // server outcome was ambiguous. That is the externally observable part
    // of genNewId(): duplicate prevention must survive the process boundary.
    MockNntpServer resumeMock;
    QVERIFY(resumeMock.start());
    const QString resumeSrv = QStringLiteral("u:p@@@127.0.0.1:%1:1:nossl")
                                  .arg(resumeMock.port());
    QString resumeOut;
    const int resumeCode = runNgPost(_bin, {
        "-S", resumeSrv,
        "--resume-post", QString::number(posts.first().id),
        "--yes", "--post_db", dbPath,
        "--quiet", "--disp_progress", "none",
    }, sandbox.rootPath(), resumeOut, 30000);
    QVERIFY2(resumeCode == 0,
             qPrintable(QStringLiteral("resume exit=%1, output:\n%2")
                            .arg(resumeCode).arg(resumeOut)));
    QCOMPARE(resumeMock.receivedArticles().size(), 1);
    const QByteArray resumedBody =
        resumeMock.readArticle(resumeMock.receivedArticles().first());
    const QRegularExpression idPattern(
        QStringLiteral("(?im)^Message-ID:[ \\t]*<([^>]+)>") );
    const QRegularExpressionMatch idMatch =
        idPattern.match(QString::fromLatin1(resumedBody));
    QVERIFY2(idMatch.hasMatch(), resumedBody.constData());
    QVERIFY2(idMatch.captured(1) != ambiguousMsgId,
             "resume reused the Message-ID of an ambiguous upload");
}

void TestPostFlow::resume_post_with_nothing_left_is_finalized_by_the_queue_engine_only()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start());
    // Everything posted, never finalized, no NZB: as an earlier engine cut
    // short leaves it (lot C6.5).
    const QString dbPath = sandbox.rootPath() + QStringLiteral("/history.sqlite");
    const QString nzbPath = sandbox.rootPath() + QStringLiteral("/sent.nzb");
    qint64 postId = 0;
    {
        PostHistoryStore store(dbPath, true);
        QString err;
        QVERIFY2(store.initialize(&err), qPrintable(err));
        PostHistoryStore::PostRecord post;
        post.nzbName = QStringLiteral("sent");
        post.nzbPath = nzbPath;
        post.from = QStringLiteral("poster@example.invalid");
        post.groups = { QStringLiteral("alt.binaries.test") };
        PostHistoryStore::PostInfo info;
        info.articleSizeBytes = 16384;
        postId = store.createPost(post, info, {}, &err);
        QVERIFY2(postId > 0, qPrintable(err));
        PostHistoryStore::FileRecord file;
        file.postId = postId;
        file.ordinal = 1;
        file.postedName = QStringLiteral("sent.bin");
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
                                                    QStringLiteral("s%1@x").arg(part),
                                                    &err),
                     qPrintable(err));
        }
        QVERIFY2(
            store.updatePostStatus(postId, QStringLiteral("partial"), 1, 2, 0, 20000, {}, &err),
            qPrintable(err));
    }
    const bool queueEngine = qgetenv("NGPOST_QUEUE_ENGINE") != "0";
    const QString srv = QStringLiteral("u:p@@@127.0.0.1:%1:1:nossl").arg(mock.port());
    QString checkOut;
    QCOMPARE(runNgPost(_bin,
                       { "--resume-check", QString::number(postId), "--post_db", dbPath },
                       sandbox.rootPath(),
                       checkOut,
                       30000),
             0);
    QVERIFY2(checkOut.contains(QStringLiteral("state: finalization_only")), qPrintable(checkOut));
    QString out;
    const int code = runNgPost(_bin,
                               { "-S",
                                 srv,
                                 "--resume-post",
                                 QString::number(postId),
                                 "--yes",
                                 "--post_db",
                                 dbPath,
                                 "--disp_progress",
                                 "none" },
                               sandbox.rootPath(),
                               out,
                               60000);
    QCOMPARE(mock.receivedArticles().size(), 0);
    if (!queueEngine) {
        // The historical engine never resumes what has nothing left.
        QVERIFY2(code != 0, qPrintable(out));
        QVERIFY2(out.contains(QStringLiteral("nothing remains to resume")), qPrintable(out));
        QVERIFY(!QFileInfo::exists(nzbPath));
        // Nor does --resume-all take it up, nor fail on it (C6.5d).
        QString all;
        QCOMPARE(runNgPost(_bin,
                           { "-S",
                             srv,
                             "--resume-all",
                             "--yes",
                             "--post_db",
                             dbPath,
                             "--disp_progress",
                             "none" },
                           sandbox.rootPath(),
                           all,
                           60000),
                 0);
        QVERIFY2(!all.contains(QStringLiteral("cannot be resumed")), qPrintable(all));
        QVERIFY(!QFileInfo::exists(nzbPath));
        QCOMPARE(mock.receivedArticles().size(), 0);
        return;
    }
    // The queue engine publishes its NZB from the history, nothing sent.
    QVERIFY2(code == 0, qPrintable(QStringLiteral("exit=%1:\n%2").arg(code).arg(out)));
    QFile nzb(nzbPath);
    QVERIFY2(nzb.open(QIODevice::ReadOnly), qPrintable(out));
    const QByteArray body = nzb.readAll();
    QCOMPARE(body.count("<segment "), 2);
    QVERIFY(body.contains("s2@x"));
}

void TestPostFlow::resume_history_post_preserves_original_file_ordinals()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start());

    const QString firstPath = sandbox.rootPath() + QStringLiteral("/first.bin");
    const QString secondPath = sandbox.rootPath() + QStringLiteral("/second.bin");
    for (const QString &path : { firstPath, secondPath }) {
        QFile source(path);
        QVERIFY(source.open(QIODevice::WriteOnly));
        source.write(QByteArray(8, 'x'));
    }

    const QString dbPath = sandbox.rootPath() + QStringLiteral("/history.sqlite");
    const QString nzbPath = sandbox.rootPath() + QStringLiteral("/resume.nzb");
    PostHistoryStore store(dbPath, true);
    QString err;
    QVERIFY2(store.initialize(&err), qPrintable(err));

    PostHistoryStore::PostRecord post;
    post.nzbName = QStringLiteral("resume.nzb");
    post.nzbPath = nzbPath;
    post.from = QStringLiteral("poster@example.invalid");
    post.groups = { QStringLiteral("alt.binaries.test") };
    PostHistoryStore::PostInfo info;
    // Deliberately different from the upload-volume directory: a resumed job
    // only sees first.bin/second.bin below, but the sheet must keep this
    // original source location from history.
    info.sourcePath = sandbox.rootPath()
                      + QStringLiteral("/historic-source/original-collection.bin");
    info.originalName = QStringLiteral("original-collection.bin");
    const qint64 postId = store.createPost(post, info, {}, &err);
    QVERIFY2(postId > 0, qPrintable(err));

    auto addFile = [&](int ordinal, const QString &path) {
        const QFileInfo sourceInfo(path);
        PostHistoryStore::FileRecord file;
        file.postId = postId;
        file.ordinal = ordinal;
        file.originalPath = sourceInfo.absoluteFilePath();
        file.postedName = sourceInfo.fileName();
        file.sizeBytes = sourceInfo.size();
        file.mtimeEpoch = sourceInfo.lastModified().toSecsSinceEpoch();
        file.totalArticles = 2;
        file.groups = post.groups;
        return store.upsertFile(file, &err);
    };
    const qint64 firstId = addFile(1, firstPath);
    const qint64 secondId = addFile(2, secondPath);
    QVERIFY2(firstId > 0, qPrintable(err));
    QVERIFY2(secondId > 0, qPrintable(err));

    auto addArticle = [&](qint64 fileId, int part, qint64 pos, const QString &msgId,
                          bool posted) {
        PostHistoryStore::ArticleRecord article;
        article.fileId = fileId;
        article.part = part;
        article.pos = pos;
        article.bytes = 4;
        QVERIFY2(store.upsertArticle(article, &err), qPrintable(err));
        QVERIFY2(store.markArticlePosting(fileId, part, msgId, 1, &err), qPrintable(err));
        if (posted)
            QVERIFY2(store.markArticlePosted(fileId, part, msgId, &err), qPrintable(err));
        else
            QVERIFY2(store.markArticleFailed(fileId, part, msgId,
                                             QStringLiteral("server rejected"), &err),
                     qPrintable(err));
    };
    addArticle(firstId, 1, 0, QStringLiteral("first-1@ngpost"), true);
    addArticle(firstId, 2, 4, QStringLiteral("first-2@ngpost"), true);
    addArticle(secondId, 1, 0, QStringLiteral("second-1@ngpost"), true);
    addArticle(secondId, 2, 4, QStringLiteral("second-old@ngpost"), false);
    QVERIFY2(store.updateFileStatus(firstId, QStringLiteral("posted"), &err), qPrintable(err));
    QVERIFY2(store.updateFileStatus(secondId, QStringLiteral("partial"), &err), qPrintable(err));
    QVERIFY2(store.updatePostStatus(postId, QStringLiteral("partial"), 2, 4, 1, 16,
                                    QStringLiteral("1 KB/s"), &err),
             qPrintable(err));

    const QString infoTemplate = sandbox.rootPath() + QStringLiteral("/resume-info.tpl");
    const QString infoOutput   = sandbox.rootPath() + QStringLiteral("/resume-info.txt");
    {
        QFile tmpl(infoTemplate);
        QVERIFY(tmpl.open(QIODevice::WriteOnly));
        tmpl.write("original=__originalPath__\nsource=__sourcePath__\n");
    }

    // Capture the exact JSON handed to post-actions. Before this regression
    // fix, the final merge replaced the complete historical size and file list
    // with second.bin alone, because it was the only source left to retry.
    const QString capturedJson = sandbox.rootPath() + QStringLiteral("/resume-post.json");
    const QString captureScript = sandbox.rootPath() + QStringLiteral("/capture-post-json.py");
    {
        QFile script(captureScript);
        QVERIFY(script.open(QIODevice::WriteOnly | QIODevice::Text));
        script.write("import json, os, sys\n"
                     "with open(os.environ['NGPOST_JSON'], encoding='utf-8') as src:\n"
                     "    data = json.load(src)\n"
                     "with open(sys.argv[1], 'w', encoding='utf-8') as dst:\n"
                     "    json.dump(data, dst)\n");
    }
    const QString captureCommand = QStringLiteral("%1 %2 %3")
                                       .arg(quotedCommandArg(pythonExecutable()),
                                            quotedCommandArg(captureScript),
                                            quotedCommandArg(capturedJson));

    const QString srv = QStringLiteral("u:p@@@127.0.0.1:%1:1:nossl").arg(mock.port());
    QString out;
    const int code = runNgPost(_bin, {
        "-S", srv,
        "--resume-post", QString::number(postId),
        "--yes",
        "--post_db", dbPath,
        "--post_info_template", infoTemplate,
        "--post_info_output", infoOutput,
        "--nzb-post-cmd", captureCommand,
        "-a", "4",
        "--quiet",
        "--disp_progress", "none",
    }, sandbox.rootPath(), out, /*timeoutMs=*/60000);
    QVERIFY2(code == 0,
             qPrintable(QStringLiteral("ngPost exit=%1, output:\n%2").arg(code).arg(out)));

    QCOMPARE(mock.receivedArticles().size(), 1);

    QFile nzb(nzbPath);
    QVERIFY2(nzb.open(QIODevice::ReadOnly),
             qPrintable(QStringLiteral("NZB was not regenerated at %1").arg(nzbPath)));
    const QList<NzbFileEntry> files = collectNzbFiles(nzb.readAll());
    QCOMPARE(files.size(), 2);
    QVERIFY2(files.at(0).subject.contains(QStringLiteral("[1/2]")),
             qPrintable(files.at(0).subject));
    QVERIFY2(files.at(1).subject.contains(QStringLiteral("[2/2]")),
             qPrintable(files.at(1).subject));
    QCOMPARE(files.at(0).segments.size(), 2);
    QCOMPARE(files.at(1).segments.size(), 2);
    QVERIFY(files.at(0).segments.contains(QStringLiteral("first-1@ngpost")));
    QVERIFY(files.at(0).segments.contains(QStringLiteral("first-2@ngpost")));
    QVERIFY(files.at(1).segments.contains(QStringLiteral("second-1@ngpost")));
    QVERIFY(!files.at(1).segments.contains(QStringLiteral("second-old@ngpost")));

    QFile sheet(infoOutput);
    QVERIFY2(sheet.open(QIODevice::ReadOnly), qPrintable(out));
    const QString sheetText = QString::fromUtf8(sheet.readAll());
    // A sheet writes paths with the separators of the platform, while Qt hands
    // them back with '/' everywhere. Comparing the two raw made this pass on
    // Linux and macOS and fail on Windows only.
    QVERIFY2(sheetText.contains(
                 QStringLiteral("original=%1")
                     .arg(QDir::toNativeSeparators(QFileInfo(info.sourcePath).absolutePath()))),
             qPrintable(sheetText));
    QVERIFY2(sheetText.contains(
                 QStringLiteral("source=%1").arg(QDir::toNativeSeparators(info.sourcePath))),
             qPrintable(sheetText));

    QFile jsonFile(capturedJson);
    QVERIFY2(jsonFile.open(QIODevice::ReadOnly), qPrintable(out));
    QJsonParseError parseError;
    const QJsonDocument json = QJsonDocument::fromJson(jsonFile.readAll(), &parseError);
    QCOMPARE(parseError.error, QJsonParseError::NoError);
    QVERIFY(json.isObject());
    const QJsonObject postData = json.object();
    QCOMPARE(postData.value(QStringLiteral("sizeInByte")).toString(), QStringLiteral("16"));
    const QJsonArray inputPaths = postData.value(QStringLiteral("inputPaths")).toArray();
    QCOMPARE(inputPaths.size(), 2);
    QCOMPARE(inputPaths.at(0).toString(), QFileInfo(firstPath).absoluteFilePath());
    QCOMPARE(inputPaths.at(1).toString(), QFileInfo(secondPath).absoluteFilePath());
}

void TestPostFlow::config_values_keep_equals()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start({ "--require-auth", "cfg-user:p=a=s=s" }));

    const QString inPath = sandbox.rootPath() + QStringLiteral("/cfg.bin");
    {
        QFile in(inPath);
        QVERIFY(in.open(QIODevice::WriteOnly));
        in.write("config-equals");
    }

    const QString nzbDir = sandbox.rootPath() + QStringLiteral("/nzb=out");
    QVERIFY(QDir().mkpath(nzbDir));
    const QString confPath = sandbox.rootPath() + QStringLiteral("/ngpost=cfg.conf");
    {
        QFile conf(confPath);
        QVERIFY(conf.open(QIODevice::WriteOnly | QIODevice::Text));
        QTextStream s(&conf);
        s << "nzbPath = " << nzbDir << "\n"
          << "RAR_PATH = " << sandbox.rootPath() << "/rar=tool\n"
          << "RAR_PASS = pass=with=equals\n"
          << "PACK = compress,gen_pass\n"
          << "LENGTH_PASS = 19\n"
          << "[server]\n"
          << "host = 127.0.0.1\n"
          << "port = " << mock.port() << "\n"
          << "ssl = false\n"
          << "user = cfg-user\n"
          << "pass = p=a=s=s\n"
          << "connection = 1\n"
          << "enabled = true\n"
          << "nzbcheck = false\n";
    }

    QString out;
    const int code = runNgPost(_bin, {
        "-c", confPath,
        "-i", inPath,
        "-g", "alt.binaries.test",
        "--quiet",
        "--disp_progress", "none",
    }, sandbox.rootPath(), out);
    QVERIFY2(code == 0,
             qPrintable(QStringLiteral("ngPost exit=%1, output:\n%2").arg(code).arg(out)));

    const QString nzbPath = nzbDir + QStringLiteral("/cfg.nzb");
    QVERIFY2(QFile::exists(nzbPath),
             qPrintable(QStringLiteral("NZB not written at expected config path: %1\n%2").arg(nzbPath, out)));

    QFile nzb(nzbPath);
    QVERIFY(nzb.open(QIODevice::ReadOnly));
    const QByteArray nzbContent = nzb.readAll();
    QVERIFY2(nzbContent.contains("<meta type=\"password\">pass=with=equals</meta>"),
             qPrintable(QStringLiteral("RAR_PASS with '=' was not preserved in NZB:\n%1")
                            .arg(QString::fromUtf8(nzbContent))));
    QCOMPARE(mock.receivedArticles().size(), 1);
}

namespace
{
//! Deterministic stand-ins for rar and par2: CI has neither (and rar is not
//! free software), yet the size contract of a record sheet is exactly what
//! needs testing. Each writes files of a known size where ngPost expects them.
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
} // namespace

void TestPostFlow::post_info_file_reports_archive_and_par2_size_only()
{
#ifndef Q_OS_UNIX
    QSKIP("the fake rar/par2 tools are shell scripts");
#else
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start());

    const QString root = sandbox.rootPath();

    // 120000 bytes of archive...
    QVERIFY(writeFakeTool(root + "/fakerar",
                          QStringLiteral("#!/bin/sh\n"
                                         "for a in \"$@\"; do case \"$a\" in *.rar) t=\"$a\";; esac; done\n"
                                         "head -c 120000 /dev/zero > \"$t\"\n"
                                         "exit 0\n")));
    // ...and 30000 bytes of parity
    QVERIFY(writeFakeTool(root + "/fakepar2",
                          QStringLiteral("#!/bin/sh\n"
                                         "for a in \"$@\"; do case \"$a\" in *.par2) t=\"$a\";; esac; done\n"
                                         "head -c 30000 /dev/zero > \"$t\"\n"
                                         "exit 0\n")));

    const QString inPath = root + QStringLiteral("/Photos-2026.bin");
    {
        QFile in(inPath);
        QVERIFY(in.open(QIODevice::WriteOnly));
        in.write(QByteArray(5000, 'x'));
    }
    // the .nfo is posted too, but it is not part of the archive
    const QString nfoPath = root + QStringLiteral("/Photos-2026.nfo");
    {
        QFile nfo(nfoPath);
        QVERIFY(nfo.open(QIODevice::WriteOnly));
        nfo.write(QByteArray(7777, 'n'));
    }

    const QString tmplPath = root + QStringLiteral("/sheet.tpl");
    {
        QFile tmpl(tmplPath);
        QVERIFY(tmpl.open(QIODevice::WriteOnly));
        tmpl.write("taille post =__postSize__\n"
                   "titre =__meta:titre__\n"
                   "prive =__meta:portail1__\n");
    }

    const QString nzbDir = root + QStringLiteral("/nzb");
    QVERIFY(QDir().mkpath(nzbDir));
    const QString confPath = root + QStringLiteral("/ngPost.conf");
    {
        QFile conf(confPath);
        QVERIFY(conf.open(QIODevice::WriteOnly | QIODevice::Text));
        QTextStream s(&conf);
        s << "nzbPath = " << nzbDir << "\n"
          << "TMP_DIR = " << root << "\n"
          << "RAR_PATH = " << root << "/fakerar\n"
          << "PAR2_PATH = " << root << "/fakepar2\n"
          << "PAR2_PCT = 8\n"
          << "PACK = compress,gen_par2\n"
          << "KEEP_NFO_EXTENSION = true\n"
          << "POST_INFO_TEMPLATE = " << tmplPath << "\n"
          << "POST_INFO_OUTPUT = " << nzbDir << "/sheet.txt\n"
          << "[server]\n"
          << "host = 127.0.0.1\n"
          << "port = " << mock.port() << "\n"
          << "ssl = false\n"
          << "connection = 1\n"
          << "enabled = true\n"
          << "nzbcheck = false\n";
    }

    QString out;
    const int code = runNgPost(_bin,
                               { "-c", confPath, "-i", inPath, "-i", nfoPath,
                                 "-g", "alt.binaries.test", "--quiet",
                                 "--pack", // the config PACK line only defines the set
                                 "--disp_progress", "none",
                                 "--meta", QString::fromUtf8("titre=Mon \xC3\x89t\xC3\xA9"),
                                 "--post_meta", "portail1=https://x.fr/f=326598.html" },
                               sandbox.rootPath(), out);
    QVERIFY2(code == 0, qPrintable(QStringLiteral("ngPost exit=%1, output:\n%2").arg(code).arg(out)));

    QFile sheet(nzbDir + QStringLiteral("/sheet.txt"));
    QVERIFY2(sheet.open(QIODevice::ReadOnly), qPrintable(out));
    const QString content = QString::fromUtf8(sheet.readAll());

    // 120000 (rar) + 30000 (par2), and NOT the 7777 bytes of the copied .nfo
    QVERIFY2(content.contains(QStringLiteral("taille post =150000")), qPrintable(content));
    // macOS may pass process arguments in decomposed Unicode form (NFD).
    // The post must preserve what it received, while this assertion only
    // cares that the two canonically equivalent spellings match.
    const QString normalizedContent = content.normalized(QString::NormalizationForm_C);
    const QString normalizedTitle =
        QString::fromUtf8("titre =Mon \xC3\x89t\xC3\xA9").normalized(QString::NormalizationForm_C);
    QVERIFY2(normalizedContent.contains(normalizedTitle), qPrintable(content));
    QVERIFY2(content.contains(QStringLiteral("prive =https://x.fr/f=326598.html")),
             qPrintable(content));

    // the published metadata reaches the nzb, the private one never does
    QDir dir(nzbDir);
    const QStringList nzbs = dir.entryList(QStringList{ QStringLiteral("*.nzb") }, QDir::Files);
    QCOMPARE(nzbs.size(), 1);
    QFile nzb(dir.filePath(nzbs.first()));
    QVERIFY(nzb.open(QIODevice::ReadOnly));
    const QString nzbContent = QString::fromUtf8(nzb.readAll());
    QVERIFY2(nzbContent.contains(QStringLiteral("<meta type=\"titre\">")), qPrintable(nzbContent));
    QVERIFY2(!nzbContent.contains(QStringLiteral("326598")), "private metadata leaked into the nzb");
#endif
}

void TestPostFlow::check_hostile_nzb_sends_one_stat_only()
{
    HomeSandbox    sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start());

    const QString hostile = fixturesDir() + QStringLiteral("/nzb/hostile_crlf_segment.nzb");
    QVERIFY2(QFile::exists(hostile), qPrintable(hostile));

    // A config file rather than -S: checking needs a server with nzbcheck on,
    // which the shorthand cannot express.
    const QString confPath = sandbox.rootPath() + QStringLiteral("/ngPost.conf");
    {
        QFile conf(confPath);
        QVERIFY(conf.open(QIODevice::WriteOnly | QIODevice::Text));
        QTextStream s(&conf);
        s << "[server]\n"
          << "host = 127.0.0.1\n"
          << "port = " << mock.port() << "\n"
          << "ssl = false\n"
          << "connection = 1\n"
          << "enabled = true\n"
          << "nzbcheck = true\n";
    }

    const QStringList args = {
        "-c", confPath,
        "--check", hostile,
        // The refused segment counts as missing, and with no PAR2 in this nzb
        // the check would otherwise stop right there -- correctly, since
        // nothing could repair it -- and never reach the well-formed segment
        // this test is about.
        "--check_full",
        "--disp_progress", "none",
    };

    QString   out;
    const int exitCode = runNgPost(_bin, args, sandbox.rootPath(), out);
    // 0 = all present, 1 = something missing, 2 = missing beyond repair. The
    // refused segment makes it one of the last two; what the test is really
    // asserting is what reached the socket.
    QVERIFY2(exitCode >= 0 && exitCode <= 2,
             qPrintable(QStringLiteral("ngPost exit=%1, output:\n%2").arg(exitCode).arg(out)));

    QFile log(mock.logFile());
    QVERIFY(log.open(QIODevice::ReadOnly));
    const QString serverLog = QString::fromUtf8(log.readAll());

    const QStringList statLines = serverLog.split(QLatin1Char('\n')).filter(
            QStringLiteral("STAT <"));
    QVERIFY2(statLines.size() == 1,
             qPrintable(QStringLiteral("expected exactly one STAT, got %1:\n%2")
                                .arg(statLines.size())
                                .arg(serverLog)));
    QVERIFY2(statLines.first().contains(QStringLiteral("legit-segment@ngpost.test")),
             qPrintable(statLines.first()));
    QVERIFY2(!serverLog.contains(QStringLiteral("injected@ngpost.test")),
             qPrintable(QStringLiteral("the injected command reached the server:\n%1")
                                .arg(serverLog)));
    // A 500 would mean the extra line was written and merely not understood.
    QVERIFY2(!serverLog.contains(QStringLiteral("unknown command")),
             qPrintable(serverLog));
    QVERIFY2(out.contains(QStringLiteral("malformed article id")),
             qPrintable(QStringLiteral("the rejection was not reported to the user:\n%1").arg(out)));
}

void TestPostFlow::archive_password_never_reaches_the_output()
{
#ifndef Q_OS_UNIX
    QSKIP("the fake rar tool is a shell script");
#else
    HomeSandbox    sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start());

    const QString root = sandbox.rootPath();

    // The stand-in records the arguments it was handed, so the test can prove
    // the password really was passed to the archiver and is therefore missing
    // from the output because it was masked, not because it was never used.
    const QString argsDump = root + QStringLiteral("/rar-args.txt");
    QVERIFY(writeFakeTool(root + "/fakerar",
                          QStringLiteral("#!/bin/sh\n"
                                         "printf '%s\\n' \"$@\" > '%1'\n"
                                         "for a in \"$@\"; do case \"$a\" in *.rar) t=\"$a\";; esac; done\n"
                                         "head -c 4096 /dev/zero > \"$t\"\n"
                                         "exit 0\n")
                                  .arg(argsDump)));

    const QString inPath = root + QStringLiteral("/secret-payload.bin");
    {
        QFile in(inPath);
        QVERIFY(in.open(QIODevice::WriteOnly));
        in.write(QByteArray(2048, 'x'));
    }

    const QString nzbDir = root + QStringLiteral("/nzb");
    QVERIFY(QDir().mkpath(nzbDir));

    // Distinctive enough that finding it anywhere in the output is unambiguous.
    const QString secret   = QStringLiteral("Zq7-CANARY-passphrase-9xK");
    const QString confPath = root + QStringLiteral("/ngPost.conf");
    {
        QFile conf(confPath);
        QVERIFY(conf.open(QIODevice::WriteOnly | QIODevice::Text));
        QTextStream s(&conf);
        s << "nzbPath = " << nzbDir << "\n"
          << "TMP_DIR = " << root << "\n"
          << "RAR_PATH = " << root << "/fakerar\n"
          << "RAR_PASS = " << secret << "\n"
          << "PACK = compress\n"
          << "[server]\n"
          << "host = 127.0.0.1\n"
          << "port = " << mock.port() << "\n"
          << "ssl = false\n"
          << "connection = 1\n"
          << "enabled = true\n"
          << "nzbcheck = false\n";
    }

    // No --quiet and no --debug: the plain CLI run, which is the branch that
    // used to print the whole argument list because _postWidget is null.
    QString   out;
    const int code = runNgPost(_bin,
                               { "-c", confPath, "-i", inPath,
                                 "-g", "alt.binaries.test",
                                 "--pack",
                                 "--disp_progress", "none" },
                               sandbox.rootPath(), out);
    QVERIFY2(code == 0, qPrintable(QStringLiteral("ngPost exit=%1, output:\n%2").arg(code).arg(out)));

    QFile dump(argsDump);
    QVERIFY2(dump.open(QIODevice::ReadOnly), qPrintable(out));
    const QString rarArgs = QString::fromUtf8(dump.readAll());
    QVERIFY2(rarArgs.contains(QStringLiteral("-hp") + secret),
             qPrintable(QStringLiteral("the password never reached rar, so this test proves "
                                       "nothing. Args were:\n%1").arg(rarArgs)));

    QVERIFY2(!out.contains(secret),
             qPrintable(QStringLiteral("the archive password reached the CLI output:\n%1").arg(out)));
    QVERIFY2(out.contains(QStringLiteral("-hp********")),
             qPrintable(QStringLiteral("the command line was logged without the mask, so this "
                                       "test is not looking at the line it thinks:\n%1").arg(out)));
#endif
}

void TestPostFlow::queue_engine_posts_a_packed_post_through_the_queue()
{
#ifndef Q_OS_UNIX
    QSKIP("the fake rar/par2 tools are shell scripts");
#else
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start());
    const QString root = sandbox.rootPath();
    QVERIFY(writeFakeTool(root + "/fakerar",
                          QStringLiteral(
                              "#!/bin/sh\n"
                              "for a in \"$@\"; do case \"$a\" in *.rar) t=\"$a\";; esac; done\n"
                              "head -c 50000 /dev/zero > \"$t\"\n"
                              "exit 0\n")));
    QVERIFY(writeFakeTool(root + "/fakepar2",
                          QStringLiteral(
                              "#!/bin/sh\n"
                              "for a in \"$@\"; do case \"$a\" in *.par2) t=\"$a\";; esac; done\n"
                              "head -c 5000 /dev/zero > \"$t\"\n"
                              "exit 0\n")));
    const QString inPath = root + QStringLiteral("/queued.bin");
    {
        QFile in(inPath);
        QVERIFY(in.open(QIODevice::WriteOnly));
        in.write(QByteArray(5000, 'q'));
    }
    const QString nzbDir = root + QStringLiteral("/nzb");
    QVERIFY(QDir().mkpath(nzbDir));
    const QString dbPath = root + QStringLiteral("/history.sqlite");
    const QString confPath = root + QStringLiteral("/ngPost.conf");
    {
        QFile conf(confPath);
        QVERIFY(conf.open(QIODevice::WriteOnly | QIODevice::Text));
        QTextStream s(&conf);
        s << "nzbPath = " << nzbDir << "\n"
          << "TMP_DIR = " << root << "\n"
          << "POST_DB = " << dbPath << "\n"
          << "NZB_POST_CMD = /bin/true\n" // the owner goes once it reported its end
          << "RAR_PATH = " << root << "/fakerar\n"
          << "PAR2_PATH = " << root << "/fakepar2\n"
          << "PAR2_PCT = 8\n"
          << "PACK = compress,gen_par2\n"
          << "[server]\n"
          << "host = 127.0.0.1\n"
          << "port = " << mock.port() << "\n"
          << "ssl = false\n"
          << "connection = 1\n"
          << "enabled = true\n"
          << "nzbcheck = false\n";
    }

    const QByteArray previous = qgetenv("NGPOST_QUEUE_ENGINE");
    qputenv("NGPOST_QUEUE_ENGINE", "1");
    QString out;
    const int code = runNgPost(_bin,
                               { "-c",
                                 confPath,
                                 "-i",
                                 inPath,
                                 "-g",
                                 "alt.binaries.test",
                                 "--quiet",
                                 "--pack",
                                 "--disp_progress",
                                 "none" },
                               sandbox.rootPath(),
                               out);
    if (previous.isNull())
        qunsetenv("NGPOST_QUEUE_ENGINE");
    else
        qputenv("NGPOST_QUEUE_ENGINE", previous);
    QVERIFY2(code == 0,
             qPrintable(QStringLiteral("ngPost exit=%1, output:\n%2").arg(code).arg(out)));

    const QStringList nzbs = QDir(nzbDir).entryList({ QStringLiteral("*.nzb") }, QDir::Files);
    QCOMPARE(nzbs.size(), 1);
    QFile nzb(nzbDir + QLatin1Char('/') + nzbs.first());
    QVERIFY(nzb.open(QIODevice::ReadOnly));
    const QByteArray xml = nzb.readAll();
    QVERIFY2(xml.contains(".rar") && xml.contains(".par2"), xml.constData());
    QVERIFY2(!xml.contains("queued.bin"), "the original file was posted instead of its archive");

    const QString connection = QStringLiteral("queue-engine-probe");
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(dbPath);
        QVERIFY(db.open());
        auto scalar = [&db](const QString &sql) {
            QSqlQuery q(db);
            return q.exec(sql) && q.next() ? q.value(0) : QVariant();
        };
        QCOMPARE(scalar(QStringLiteral("SELECT COUNT(*) FROM posts")).toInt(), 1);
        QCOMPARE(scalar(QStringLiteral("SELECT status FROM posts")).toString(),
                 QStringLiteral("success"));
        QVERIFY(scalar(QStringLiteral("SELECT owner_id FROM posts")).isNull());
        QCOMPARE(scalar(QStringLiteral("SELECT COUNT(*) FROM post_runs")).toInt(), 1);
        QCOMPARE(scalar(QStringLiteral("SELECT result FROM post_runs")).toString(),
                 QStringLiteral("success"));
        QCOMPARE(scalar(QStringLiteral("SELECT COUNT(*) FROM post_queue")).toInt(), 0);
    }
    QSqlDatabase::removeDatabase(connection);
#endif
}

QTEST_MAIN(TestPostFlow)
namespace
{

//! Writes the configuration of a signal test: history and NZB in @p root.
bool writeSignalConfig(const QString &root, quint16 port, const QString &extra)
{
    QFile conf(root + QStringLiteral("/ngPost.conf"));
    if (!conf.open(QIODevice::WriteOnly | QIODevice::Text) || !QDir().mkpath(root + "/nzb"))
        return false;
    QTextStream s(&conf);
    s << "nzbPath = " << root << "/nzb\n"
      << "TMP_DIR = " << root << "\n"
      << "POST_DB = " << root << "/history.sqlite\n"
      << extra << "[server]\nhost = 127.0.0.1\nport = " << port
      << "\nssl = false\nconnection = 1\nenabled = true\nnzbcheck = false\n";
    return true;
}

#ifdef Q_OS_WIN
//! Ctrl+Break reaches a process group attached to the console of the sender.
//! A console without a window (CI runners) is one too: GetConsoleWindow() alone
//! would take it for none, and AllocConsole() refuses a second one.
bool ensureConsole()
{
    if (::GetConsoleCP() != 0 || ::AllocConsole() != 0)
        return true;
    qWarning("No console for the stop signal (error %lu)", ::GetLastError());
    return false;
}
#endif

//! Starts @p program and leaves it running, to be stopped by stopProcess().
//! On Windows it gets a process group of its own on the console of the test.
bool startForSignal(QProcess &p,
                    const QString &program,
                    const QString &root,
                    const QStringList &args,
                    bool queueEngine,
                    const QString &watchdogSeconds = {})
{
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert("HOME", root);
    env.insert("XDG_CONFIG_HOME", root + QStringLiteral("/.config"));
    env.insert("APPDATA", root);
    env.insert("LOCALAPPDATA", root);
    env.insert("USERPROFILE", root);
    env.insert("NGPOST_QUEUE_ENGINE", queueEngine ? "1" : "0");
    env.insert("QT_QPA_PLATFORM", "offscreen");
    if (!watchdogSeconds.isEmpty())
        env.insert("NGPOST_EXIT_WATCHDOG_SECONDS", watchdogSeconds);
    p.setProcessEnvironment(env);
    p.setProcessChannelMode(QProcess::MergedChannels);
#ifdef Q_OS_WIN
    if (!ensureConsole())
        return false;
    p.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *a) {
        a->flags |= CREATE_NEW_PROCESS_GROUP;
        a->flags &= ~DWORD(CREATE_NO_WINDOW);
    });
#else
    // Its own process group, as a terminal's foreground job: a stop to the
    // whole group does not reach this test.
    p.setChildProcessModifier([] { ::setpgid(0, 0); });
#endif
    p.start(program, args);
    if (p.waitForStarted(5000))
        return true;
    qWarning("%s did not start: %s", qPrintable(program), qPrintable(p.errorString()));
    return false;
}

//! SIGTERM, or Ctrl+Break to its process group on Windows.
bool stopProcess(qint64 pid)
{
#ifdef Q_OS_WIN
    return ::GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, static_cast<DWORD>(pid)) != 0;
#else
    return ::kill(pid_t(pid), SIGTERM) == 0;
#endif
}

//! Ctrl+C in a terminal: SIGINT to the whole process group of @p pid (its
//! leader). Windows: Ctrl+Break to its process group, the same as stopProcess().
bool stopProcessGroup(qint64 pid)
{
#ifdef Q_OS_WIN
    return ::GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, static_cast<DWORD>(pid)) != 0;
#else
    return ::kill(-pid_t(pid), SIGINT) == 0;
#endif
}

void killProcess(qint64 pid)
{
#ifdef Q_OS_WIN
    if (HANDLE process = ::OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid))) {
        ::TerminateProcess(process, 1);
        ::CloseHandle(process);
    }
#else
    ::kill(pid_t(pid), SIGKILL);
#endif
}

//! The code of the exit a second stop request forces.
qint64 forcedExitCode()
{
#ifdef Q_OS_WIN
    return 130;
#else
    return 128 + SIGTERM;
#endif
}

constexpr qint64 kWatchdogExitCode = 142; // 128 + SIGALRM; the same on Windows

//! Created by the post command of sleepingPostCommand() once it runs: only
//! then may a test interrupt ngPost.
QString postCommandStarted(const QString &root)
{
    return root + QStringLiteral("/postcmd-started");
}

//! The NZB_POST_CMD of a command that sleeps @p seconds, then creates
//! @p marker if one is given. It does not protect itself: Ctrl+C or
//! Ctrl+Break would end it, were ngPost's post commands not out of their reach.
QString sleepingPostCommand(const QString &root, int seconds, const QString &marker = {})
{
    const QString script = root + QStringLiteral("/postcmd.py");
    QFile f(script);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text))
        return QString();
    QTextStream s(&f);
    s << "import pathlib, time\n"
      << "pathlib.Path(r'" << postCommandStarted(root) << "').touch()\n"
      << "time.sleep(" << seconds << ")\n";
    if (!marker.isEmpty())
        s << "pathlib.Path(r'" << marker << "').touch()\n";
    return quotedCommandArg(pythonExecutable()) + QLatin1Char(' ') + quotedCommandArg(script);
}

QStringList postArgs(const QString &root, const QString &input)
{
    return { "-c",
             root + QStringLiteral("/ngPost.conf"),
             "-i",
             input,
             "-g",
             "alt.binaries.test",
             "--disp_progress",
             "none" };
}

QString writeInput(const QString &root, const QString &name, int bytes)
{
    const QString path = root + QLatin1Char('/') + name;
    QFile in(path);
    if (in.open(QIODevice::WriteOnly))
        in.write(QByteArray(bytes, 's'));
    return path;
}

QVariant dbScalar(const QString &dbPath, const QString &sql)
{
    const QString name = QStringLiteral("signal-probe");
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

bool nzbPublished(const QString &root)
{
    return !QDir(root + "/nzb").entryList({ QStringLiteral("*.nzb") }, QDir::Files).isEmpty();
}

QString finishedOutput(QProcess &p)
{
    return QStringLiteral("exit status %1, code %2, output:\n%3")
        .arg(int(p.exitStatus()))
        .arg(p.exitCode())
        .arg(QString::fromLocal8Bit(p.readAll()));
}

//! ngPost writing into a pipe that nobody reads and that is filled first: its
//! first output blocks the main thread for good, so only the native
//! escalation (second stop request, watchdog) can end it. A Python wrapper
//! holds the pipe and reports ngPost's pid and exit code in files.
class StuckOutputRun
{
public:
    explicit StuckOutputRun(const QString &root)
        : _pid(root + "/ngpost.pid")
        , _code(root + "/ngpost.code")
        , _script(root + "/stuck.py")
    {
    }
    ~StuckOutputRun()
    {
        if (exitCode() < 0 && pid() > 0)
            killProcess(pid());
        if (!_wrapper.waitForFinished(5000)) {
            _wrapper.kill();
            _wrapper.waitForFinished(2000);
        }
    }
    bool start(const QString &bin, const QString &root, const QStringList &args)
    {
        QFile f(_script);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Text))
            return false;
        f.write("import os, subprocess, sys, threading, time\n"
                "pid_file, code_file, command = sys.argv[1], sys.argv[2], sys.argv[3:]\n"
                "read_end, write_end = os.pipe()\n"
                "def fill():\n"
                "    try:\n"
                "        os.write(write_end, b'0' * (1 << 20))\n"
                "    except OSError:\n"
                "        pass\n"
                "threading.Thread(target=fill, daemon=True).start()\n"
                "time.sleep(0.3)\n"
                "flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == 'nt' else 0\n"
                "child = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=write_end,\n"
                "                         stderr=write_end, creationflags=flags)\n"
                "def publish(path, text):\n"
                "    with open(path + '.tmp', 'w') as out:\n"
                "        out.write(text)\n"
                "    os.replace(path + '.tmp', path)\n"
                "publish(pid_file, str(child.pid))\n"
                "code = child.wait()\n"
                "publish(code_file, str(code if code >= 0 else 128 - code))\n"
                "os._exit(0)\n");
        f.close();
        return startForSignal(_wrapper,
                              pythonExecutable(),
                              root,
                              QStringList{ _script, _pid, _code, bin } + args,
                              true,
                              QStringLiteral("2"));
    }
    qint64 pid() const { return readNumber(_pid); }
    //! ngPost's exit code once it ended, -1 before.
    qint64 exitCode() const { return QFile::exists(_code) ? readNumber(_code) : -1; }

private:
    static qint64 readNumber(const QString &path)
    {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly))
            return -1;
        bool ok = false;
        const qint64 value = f.readAll().trimmed().toLongLong(&ok);
        return ok ? value : -1;
    }
    QProcess _wrapper;
    QString _pid, _code, _script;
};

#ifdef Q_OS_WIN
//! The hidden window through which a command line run hears the end of the
//! session (main.cpp).
HWND sessionEndWindowOf(qint64 pid)
{
    struct Search
    {
        DWORD pid;
        HWND found;
    } search{ static_cast<DWORD>(pid), nullptr };
    ::EnumWindows([](HWND window, LPARAM data) -> BOOL {
        auto *s = reinterpret_cast<Search *>(data);
        DWORD owner = 0;
        ::GetWindowThreadProcessId(window, &owner);
        wchar_t name[64] = {};
        if (owner == s->pid && ::GetClassNameW(window, name, 64) > 0
            && std::wcscmp(name, L"ngPostSessionEnd") == 0) {
            s->found = window;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&search));
    return search.found;
}
#endif

} // namespace

void TestPostFlow::queue_engine_stop_signal_keeps_the_post()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "20" }));
    const QString root = sandbox.rootPath();
    // ARTICLE_SIZE is the process's own here: many small articles, a long post.
    QVERIFY(writeSignalConfig(root, mock.port(), "ARTICLE_SIZE = 16384\n"));
    QProcess p;
    QVERIFY(startForSignal(p,
                           _bin,
                           root,
                           postArgs(root, writeInput(root, "long.bin", 2 * 1024 * 1024)),
                           true));
    QTRY_VERIFY_WITH_TIMEOUT(mock.receivedArticles().size() > 5, 20000);
    QVERIFY(stopProcess(p.processId()));
    QVERIFY2(p.waitForFinished(15000), "the stop request did not end the run");
    // Not completed: the run says so, and what it leaves behind.
    const QString out = finishedOutput(p);
    QVERIFY2(p.exitStatus() == QProcess::NormalExit && p.exitCode() == 1, qPrintable(out));
    QVERIFY2(out.contains("remain in the queue"), qPrintable(out));
    // Ended, it sends nothing more: what the server got by now is all of it,
    // once the server has recorded the last article it was reading.
    QTest::qWait(500);
    const int received = mock.receivedArticles().size();

    const QString db = root + QStringLiteral("/history.sqlite");
    // Kept for a restart: still queued, its attempt ended interrupted, a new
    // one waiting, every confirmed article recorded, no NZB published.
    QCOMPARE(dbScalar(db, "SELECT COUNT(*) FROM post_queue").toInt(), 1);
    QCOMPARE(dbScalar(db, "SELECT state FROM post_runs WHERE run_no=1").toString(),
             QStringLiteral("interrupted"));
    QCOMPARE(dbScalar(db, "SELECT COUNT(*) FROM post_runs").toInt(), 2);
    const int posted = dbScalar(db, "SELECT COUNT(*) FROM post_articles WHERE status='posted'")
                           .toInt();
    QVERIFY2(posted >= received - 1 && posted <= received,
             qPrintable(QStringLiteral("%1 recorded for %2 received").arg(posted).arg(received)));
    QVERIFY(!nzbPublished(root));
}

namespace
{
QStringList restoreArgs(const QString &root)
{
    return { "--queue_restore", "-c", root + QStringLiteral("/ngPost.conf"), "-l", "en" };
}
} // namespace

void TestPostFlow::queue_restore_goes_on_with_what_was_sent()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "20" }));
    const QString root = sandbox.rootPath();
    const QString db = root + QStringLiteral("/history.sqlite");
    QVERIFY(writeSignalConfig(root, mock.port(), "ARTICLE_SIZE = 16384\n"));
    QProcess cut;
    QVERIFY(startForSignal(cut,
                           _bin,
                           root,
                           postArgs(root, writeInput(root, "long.bin", 1024 * 1024)),
                           true));
    QTRY_VERIFY_WITH_TIMEOUT(mock.receivedArticles().size() > 5, 20000);
    QVERIFY(stopProcess(cut.processId()) && cut.waitForFinished(15000));
    QTest::qWait(500);
    const int before = mock.receivedArticles().size();
    const int posted = dbScalar(db, "SELECT COUNT(*) FROM post_articles WHERE status='posted'")
                           .toInt();
    const int total = dbScalar(db, "SELECT SUM(total_articles) FROM post_files").toInt();
    QVERIFY(posted > 0 && posted < total);

    QProcess p;
    QVERIFY(startForSignal(p, _bin, root, restoreArgs(root), true));
    QVERIFY2(p.waitForFinished(60000), "the restoration did not end");
    const QString out = finishedOutput(p);
    QVERIFY2(p.exitCode() == 0, qPrintable(out));
    QVERIFY2(out.contains("Taken over from the queue: 1") && out.contains("Sent: 1"),
             qPrintable(out));
    QCOMPARE(mock.receivedArticles().size() - before, total - posted);
    QVERIFY(nzbPublished(root));
    QCOMPARE(dbScalar(db, "SELECT COUNT(*) FROM post_queue").toInt(), 0);
    QCOMPARE(dbScalar(db, "SELECT status FROM posts").toString(), QStringLiteral("success"));
}

void TestPostFlow::queue_restore_says_what_it_leaves()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start());
    const QString root = sandbox.rootPath();
    const QString db = root + QStringLiteral("/history.sqlite");
    const auto ngPost = [&](const QStringList &args, int *code) {
        QProcess p;
        if (!startForSignal(p, _bin, root, args, true) || !p.waitForFinished(30000))
            return QStringLiteral("did not run, or did not end");
        *code = p.exitCode();
        return finishedOutput(p);
    };
    // Queued, never sent: the server they need goes through a VPN there is none of.
    QVERIFY(writeSignalConfig(root, mock.port(), {}));
    QFile conf(root + QStringLiteral("/ngPost.conf"));
    QVERIFY(conf.open(QIODevice::Append | QIODevice::Text) && conf.write("useVpn = true\n") > 0);
    conf.close();
    int code = -1;
    for (const char *name : { "one.bin", "two.bin", "three.bin", "four.bin" })
        ngPost(postArgs(root, writeInput(root, QLatin1String(name), 5000)), &code);
    QCOMPARE(dbScalar(db, "SELECT COUNT(*) FROM post_queue").toInt(), 4);
    QVERIFY(mock.receivedArticles().isEmpty());
    QCOMPARE(dbScalar(db, "SELECT COUNT(*) FROM post_queue WHERE blocked_reason='vpn_unavailable'")
                 .toInt(),
             4);
    // Queued in turn, even when all within one second.
    dbScalar(db, "UPDATE post_queue SET enqueued_at='2026-01-01T00:00:0' || post_id || 'Z'");
    // Held by the user; its source gone; its owner nobody can tell.
    dbScalar(db, "UPDATE post_queue SET held=1 WHERE post_id=2");
    QVERIFY(QFile::remove(root + "/three.bin"));
    dbScalar(db, "UPDATE posts SET owner_id='' WHERE id=4");

    QVERIFY(writeSignalConfig(root, mock.port(), {}));
    QString out = ngPost(restoreArgs(root), &code);
    QVERIFY2(code == 1, qPrintable(out));
    for (const char *said : { "Taken over from the queue: 1, 2, 3",
                              "is left as it is: whether its ngPost still runs is unknown",
                              "Sent: 1",
                              "Held, still in the queue: 2",
                              "Post 3 stays in the queue, blocked: sources_changed" })
        QVERIFY2(out.contains(QLatin1String(said)), qPrintable(out));
    QCOMPARE(mock.receivedArticles().size(), 1);
    QCOMPARE(dbScalar(db,
                      "SELECT group_concat(post_id) FROM (SELECT post_id FROM post_queue "
                      "ORDER BY post_id)")
                 .toString(),
             QStringLiteral("2,3,4"));

    // All it took is sent, one nobody can tell stays: no success yet.
    dbScalar(db, "UPDATE post_queue SET held=0");
    ngPost({ "--queue_drop", "3", "--yes", "-c", root + "/ngPost.conf" }, &code);
    QCOMPARE(code, 0);
    out = ngPost(restoreArgs(root), &code);
    QVERIFY2(code == 1 && out.contains("Sent: 2"), qPrintable(out));
    // All it could take, but held: no success either.
    dbScalar(db, "UPDATE posts SET owner_id=NULL WHERE id=4");
    dbScalar(db, "UPDATE post_queue SET held=1");
    out = ngPost(restoreArgs(root), &code);
    QVERIFY2(code == 1 && out.contains("Held, still in the queue: 4"), qPrintable(out));
    QCOMPARE(mock.receivedArticles().size(), 2);
    // Nothing keeps anything any more: a success.
    dbScalar(db, "UPDATE post_queue SET held=0");
    out = ngPost(restoreArgs(root), &code);
    QVERIFY2(code == 0 && out.contains("Sent: 4"), qPrintable(out));
    QCOMPARE(mock.receivedArticles().size(), 3);
    out = ngPost(restoreArgs(root), &code);
    QVERIFY2(code == 0 && out.contains("No post is queued."), qPrintable(out));
}

void TestPostFlow::a_new_run_says_what_an_earlier_one_left()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "20" }));
    const QString root = sandbox.rootPath();
    const QString db = root + QStringLiteral("/history.sqlite");
    QVERIFY(writeSignalConfig(root, mock.port(), "ARTICLE_SIZE = 16384\n"));
    const QString said = QStringLiteral("not sent by this run: 1 ");
    QProcess cut;
    QVERIFY(startForSignal(cut,
                           _bin,
                           root,
                           postArgs(root, writeInput(root, "long.bin", 8 * 1024 * 1024)),
                           true));
    QTRY_VERIFY_WITH_TIMEOUT(mock.receivedArticles().size() > 5, 20000);
    // A session still at work left nothing.
    QProcess beside;
    const QString other = writeInput(root, "beside.bin", 5000);
    QVERIFY(startForSignal(beside, _bin, root, postArgs(root, other), true));
    QVERIFY(beside.waitForFinished(30000));
    const QString quiet = finishedOutput(beside);
    QCOMPARE(cut.state(), QProcess::Running);
    QVERIFY2(beside.exitCode() == 0 && !quiet.contains("not sent by this run"), qPrintable(quiet));
    QVERIFY(stopProcess(cut.processId()) && cut.waitForFinished(15000));
    QVERIFY(!finishedOutput(cut).contains(said));
    const QString owner = QStringLiteral("SELECT owner_id FROM posts WHERE id=1");
    const QVariant before = dbScalar(db, owner);

    QProcess p;
    QVERIFY(
        startForSignal(p, _bin, root, postArgs(root, writeInput(root, "small.bin", 5000)), true));
    QVERIFY(p.waitForFinished(30000));
    const QString out = finishedOutput(p);
    QVERIFY2(p.exitCode() == 0 && out.contains(said), qPrintable(out));
    QCOMPARE(dbScalar(db, "SELECT group_concat(post_id) FROM post_queue").toString(),
             QStringLiteral("1"));
    QCOMPARE(dbScalar(db, owner), before);
}

void TestPostFlow::a_stop_signal_clears_the_queue_when_asked_to()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "20" }));
    const QString root = sandbox.rootPath();
    const QString db = root + QStringLiteral("/history.sqlite");
    const QString file = writeInput(root, "long.bin", 1024 * 1024);
    // Left by a run that keeps its queue, then taken over by one that would
    // clear its own.
    const auto cutShort = [&](const QStringList &args, QString *out) {
        const int before = mock.receivedArticles().size();
        QProcess p;
        if (!startForSignal(p, _bin, root, args, true)
            || !QTest::qWaitFor([&] { return mock.receivedArticles().size() > before + 5; }, 20000)
            || !stopProcess(p.processId()) || !p.waitForFinished(15000))
            return -1;
        *out = finishedOutput(p);
        return p.exitCode();
    };
    QString out;
    QVERIFY(writeSignalConfig(root, mock.port(), "ARTICLE_SIZE = 16384\n"));
    QCOMPARE(cutShort(postArgs(root, file), &out), 1);
    QVERIFY(writeSignalConfig(root,
                              mock.port(),
                              "ARTICLE_SIZE = 16384\nQUEUE_KEEP_ON_CLOSE = clear\n"));
    QVERIFY2(cutShort(restoreArgs(root), &out) == 1, qPrintable(out));
    QVERIFY2(out.contains("Interrupted, still in the queue: 1"), qPrintable(out));
    QCOMPARE(dbScalar(db, "SELECT COUNT(*) FROM post_queue").toInt(), 1);

    // Its own queue, cleared: post 2 leaves it, post 1 is not its own.
    QStringList args = postArgs(root, writeInput(root, "other.bin", 1024 * 1024));
    QVERIFY2(cutShort(args, &out) == 1, qPrintable(out));
    QVERIFY2(out.contains("the queue is cleared before exiting"), qPrintable(out));
    QCOMPARE(dbScalar(db, "SELECT group_concat(post_id) FROM post_queue").toString(),
             QStringLiteral("1"));
    QVERIFY(dbScalar(db,
                     "SELECT COUNT(*) FROM post_articles a JOIN post_files f ON f.id=a.file_id "
                     "WHERE f.post_id=2 AND a.status='posted'")
                .toInt()
            > 0);
    QVERIFY(dbScalar(db, "SELECT status FROM posts WHERE id=2").toString()
            != QLatin1String("success"));
}

void TestPostFlow::a_daemon_goes_on_watching_beside_a_blocked_post()
{
#ifndef Q_OS_UNIX
    QSKIP("the fake rar is a shell script");
#else
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "20" }));
    const QString root = sandbox.rootPath();
    const QString db = root + QStringLiteral("/history.sqlite");
    QVERIFY(QDir().mkpath(root + "/watch"));
    QVERIFY(writeFakeTool(root + "/fakerar",
                          QStringLiteral(
                              "#!/bin/sh\n"
                              "for a in \"$@\"; do case \"$a\" in *.rar) t=\"$a\";; esac; done\n"
                              "head -c 5000 /dev/zero > \"$t\"\n")));
    QVERIFY(writeSignalConfig(root,
                              mock.port(),
                              "ARTICLE_SIZE = 16384\nQUEUE_RESTORE = auto\nRAR_TOOL = rar\n"
                              "RAR_SOURCE = custom\nRAR_PATH = "
                                  + root + "/fakerar\n"));
    const QString gone = writeInput(root, "long.bin", 1024 * 1024);
    QProcess cut;
    QVERIFY(startForSignal(cut, _bin, root, postArgs(root, gone), true));
    QTRY_VERIFY_WITH_TIMEOUT(mock.receivedArticles().size() > 5, 20000);
    QVERIFY(stopProcess(cut.processId()) && cut.waitForFinished(15000));
    QVERIFY(QFile::remove(gone));

    QProcess daemon;
    QVERIFY(
        startForSignal(daemon,
                       _bin,
                       root,
                       { "--monitor", root + "/watch", "--compress", "-c", root + "/ngPost.conf" },
                       true));
    const QString blocked = QStringLiteral("SELECT blocked_reason FROM post_queue WHERE post_id=1");
    QTRY_COMPARE_WITH_TIMEOUT(dbScalar(db, blocked).toString(),
                              QStringLiteral("sources_changed"),
                              20000);
    writeInput(root + "/watch", "dropped.bin", 5000);
    QTRY_COMPARE_WITH_TIMEOUT(dbScalar(db, "SELECT status FROM posts WHERE id=2").toString(),
                              QStringLiteral("success"),
                              30000);
    QCOMPARE(daemon.state(), QProcess::Running);
    QVERIFY(stopProcess(daemon.processId()));
    QVERIFY2(daemon.waitForFinished(15000), "the stop request did not end the daemon");
    QCOMPARE(dbScalar(db, blocked).toString(), QStringLiteral("sources_changed"));
#endif
}

void TestPostFlow::queue_engine_stop_signal_waits_for_post_commands()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start());
    const QString root = sandbox.rootPath();
    const QString marker = root + QStringLiteral("/post-command-done");
    QVERIFY(writeSignalConfig(root,
                              mock.port(),
                              "NZB_POST_CMD = " + sleepingPostCommand(root, 1, marker) + "\n"));
    QProcess p;
    QVERIFY(
        startForSignal(p, _bin, root, postArgs(root, writeInput(root, "small.bin", 5000)), true));
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(postCommandStarted(root)), 20000);
    QVERIFY(stopProcess(p.processId()));
    QVERIFY2(p.waitForFinished(15000), "the stop request did not end the run");
    QVERIFY2(p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0,
             qPrintable(finishedOutput(p)));
    QVERIFY2(QFile::exists(marker), "the exit cut the post command short");
    QCOMPARE(dbScalar(root + "/history.sqlite", "SELECT COUNT(*) FROM post_queue").toInt(), 0);
}

void TestPostFlow::stop_to_the_whole_group_spares_the_post_commands()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start());
    const QString root = sandbox.rootPath();
    const QString marker = root + QStringLiteral("/post-command-done");
    QVERIFY(writeSignalConfig(root,
                              mock.port(),
                              "NZB_POST_CMD = " + sleepingPostCommand(root, 1, marker) + "\n"));
    QProcess p;
    QVERIFY(
        startForSignal(p, _bin, root, postArgs(root, writeInput(root, "small.bin", 5000)), true));
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(postCommandStarted(root)), 20000);
    QVERIFY(stopProcessGroup(p.processId()));
    QVERIFY2(p.waitForFinished(15000), "the stop request did not end the run");
    QVERIFY2(p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0,
             qPrintable(finishedOutput(p)));
    QVERIFY2(QFile::exists(marker), "the stop reached the post command");
}

void TestPostFlow::queue_engine_second_stop_signal_forces_the_exit()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start());
    const QString root = sandbox.rootPath();
    QVERIFY(writeSignalConfig(root,
                              mock.port(),
                              "NZB_POST_CMD = " + sleepingPostCommand(root, 5) + "\n"));
    QProcess p;
    QVERIFY(
        startForSignal(p, _bin, root, postArgs(root, writeInput(root, "small.bin", 5000)), true));
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(postCommandStarted(root)), 20000);
    QVERIFY(stopProcess(p.processId()));
    QVERIFY2(!p.waitForFinished(800), "the exit did not wait for the post command");
    QElapsedTimer forced;
    forced.start();
    QVERIFY(stopProcess(p.processId()));
    QVERIFY2(p.waitForFinished(3000), "the second stop request did not end the run");
    QVERIFY(forced.elapsed() < 2500);
    const QString out = finishedOutput(p);
    QVERIFY2(p.exitStatus() == QProcess::NormalExit && p.exitCode() == forcedExitCode(),
             qPrintable(out));
    QVERIFY2(out.contains("second stop signal"), qPrintable(out));
}

void TestPostFlow::queue_engine_exit_watchdog_ends_a_stuck_exit()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start());
    const QString root = sandbox.rootPath();
    QVERIFY(writeSignalConfig(root,
                              mock.port(),
                              "NZB_POST_CMD = " + sleepingPostCommand(root, 8) + "\n"));
    QProcess p;
    QVERIFY(startForSignal(p,
                           _bin,
                           root,
                           postArgs(root, writeInput(root, "small.bin", 5000)),
                           true,
                           QStringLiteral("2")));
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(postCommandStarted(root)), 20000);
    QElapsedTimer budget;
    budget.start();
    QVERIFY(stopProcess(p.processId()));
    QVERIFY2(p.waitForFinished(6000), "the watchdog did not end the run");
    QVERIFY(budget.elapsed() >= 1500);
    const QString out = finishedOutput(p);
    QVERIFY2(p.exitStatus() == QProcess::NormalExit && p.exitCode() == kWatchdogExitCode,
             qPrintable(out));
    QVERIFY2(out.contains("not stopped in time"), qPrintable(out));
}

void TestPostFlow::stop_signal_at_start_exits_cleanly()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "200" }));
    const QString root = sandbox.rootPath();
    QVERIFY(writeSignalConfig(root, mock.port(), QString()));
    QProcess p;
    QVERIFY(
        startForSignal(p, _bin, root, postArgs(root, writeInput(root, "early.bin", 5000)), true));
    // Admitted, before the slow server even greets.
    const QString db = root + QStringLiteral("/history.sqlite");
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(db)
                                 && dbScalar(db, "SELECT COUNT(*) FROM post_queue").toInt() == 1,
                             10000);
    QVERIFY(stopProcess(p.processId()));
    QVERIFY2(p.waitForFinished(15000), "the stop request did not end the run");
    const QString out = finishedOutput(p);
    QVERIFY2(p.exitStatus() == QProcess::NormalExit && p.exitCode() == 1, qPrintable(out));
    QVERIFY(!nzbPublished(root));
    QCOMPARE(mock.receivedArticles().size(), 0);
    // Kept for the next start, nothing sent.
    QCOMPARE(dbScalar(db, "SELECT COUNT(*) FROM post_queue").toInt(), 1);
}

void TestPostFlow::historical_engine_stop_signal_quits_at_once()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "20" }));
    const QString root = sandbox.rootPath();
    QVERIFY(writeSignalConfig(root, mock.port(), "ARTICLE_SIZE = 16384\n"));
    QProcess p;
    QVERIFY(startForSignal(p,
                           _bin,
                           root,
                           postArgs(root, writeInput(root, "long.bin", 2 * 1024 * 1024)),
                           false));
    QTRY_VERIFY_WITH_TIMEOUT(mock.receivedArticles().size() > 5, 20000);
    QElapsedTimer stop;
    stop.start();
    QVERIFY(stopProcess(p.processId()));
    QVERIFY2(p.waitForFinished(10000), "the stop request did not end the run");
    QVERIFY(stop.elapsed() < 5000);
    QVERIFY2(p.exitStatus() == QProcess::NormalExit, qPrintable(finishedOutput(p)));
}

void TestPostFlow::gui_stop_signal_closes_without_a_dialog()
{
    HomeSandbox sandbox;
    const QString root = sandbox.rootPath();
    QProcess p;
    QVERIFY(startForSignal(p, _bin, root, {}, true));
    if (p.waitForFinished(2000))
        QSKIP("this build has no GUI: without arguments it only prints its help");
    QVERIFY(stopProcess(p.processId()));
    QVERIFY2(p.waitForFinished(15000), "the GUI did not close on the stop request");
    QVERIFY2(p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0,
             qPrintable(finishedOutput(p)));
}

void TestPostFlow::exit_watchdog_ends_a_run_stuck_on_its_output()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start());
    const QString root = sandbox.rootPath();
    QVERIFY(writeSignalConfig(root, mock.port(), QString()));
    StuckOutputRun run(root);
    QVERIFY(run.start(_bin, root, postArgs(root, writeInput(root, "stuck.bin", 5000))));
    QTRY_VERIFY_WITH_TIMEOUT(run.pid() > 0, 10000);
    QTest::qWait(1000); // its output is blocked by now
    QElapsedTimer budget;
    budget.start();
    QVERIFY(stopProcess(run.pid()));
    QTRY_VERIFY_WITH_TIMEOUT(run.exitCode() >= 0, 6000);
    QVERIFY(budget.elapsed() >= 1500);
    QCOMPARE(run.exitCode(), kWatchdogExitCode);
}

void TestPostFlow::second_stop_signal_ends_a_run_stuck_on_its_output()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start());
    const QString root = sandbox.rootPath();
    QVERIFY(writeSignalConfig(root, mock.port(), QString()));
    StuckOutputRun run(root);
    QVERIFY(run.start(_bin, root, postArgs(root, writeInput(root, "stuck.bin", 5000))));
    QTRY_VERIFY_WITH_TIMEOUT(run.pid() > 0, 10000);
    QTest::qWait(1000);
    QVERIFY(stopProcess(run.pid()));
    QTest::qWait(200);
    QCOMPARE(run.exitCode(), qint64(-1)); // the first request cannot run: stuck
    QVERIFY(stopProcess(run.pid()));
    QTRY_VERIFY_WITH_TIMEOUT(run.exitCode() >= 0, 1500);
    QCOMPARE(run.exitCode(), forcedExitCode());
}

void TestPostFlow::session_end_keeps_the_queue_of_a_command_line_run()
{
#ifndef Q_OS_WIN
    QSKIP("Windows tells the end of the session to top-level windows");
#else
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "20" }));
    const QString root = sandbox.rootPath();
    QVERIFY(writeSignalConfig(root, mock.port(), "ARTICLE_SIZE = 16384\n"));
    QProcess p;
    QVERIFY(startForSignal(p,
                           _bin,
                           root,
                           postArgs(root, writeInput(root, "long.bin", 2 * 1024 * 1024)),
                           true));
    QTRY_VERIFY_WITH_TIMEOUT(mock.receivedArticles().size() > 5, 20000);
    HWND window = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT((window = sessionEndWindowOf(p.processId())) != nullptr, 5000);
    // What Windows sends at log off, in order.
    DWORD_PTR answer = 0;
    QVERIFY(::SendMessageTimeoutW(window,
                                  WM_QUERYENDSESSION,
                                  0,
                                  ENDSESSION_LOGOFF,
                                  SMTO_ABORTIFHUNG,
                                  2000,
                                  &answer));
    QCOMPARE(answer, DWORD_PTR(TRUE));
    ::SendMessageTimeoutW(window,
                          WM_ENDSESSION,
                          TRUE,
                          ENDSESSION_LOGOFF,
                          SMTO_ABORTIFHUNG,
                          8000,
                          &answer);
    QVERIFY2(p.waitForFinished(15000), "the end of the session did not end the run");
    const QString out = finishedOutput(p);
    QVERIFY2(p.exitStatus() == QProcess::NormalExit && p.exitCode() == 1, qPrintable(out));
    const QString db = root + QStringLiteral("/history.sqlite");
    QCOMPARE(dbScalar(db, "SELECT COUNT(*) FROM post_queue").toInt(), 1);
    QCOMPARE(dbScalar(db, "SELECT state FROM post_runs WHERE run_no=1").toString(),
             QStringLiteral("interrupted"));
#endif
}

void TestPostFlow::queue_engine_locked_nzb_keeps_the_previous_one()
{
#ifndef Q_OS_WIN
    QSKIP("only Windows refuses to replace a file another program holds open");
#else
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start({ "--slow-mode-ms", "20" }));
    const QString root = sandbox.rootPath();
    QVERIFY(writeSignalConfig(root, mock.port(), "ARTICLE_SIZE = 16384\n"));
    QProcess p;
    QVERIFY(startForSignal(p,
                           _bin,
                           root,
                           postArgs(root, writeInput(root, "locked.bin", 1024 * 1024)),
                           true));
    // While it is sent, another program creates its NZB and keeps it open
    // without delete sharing (QFile would share it): the NZB is published
    // over it at the end, and must not be.
    QTRY_VERIFY_WITH_TIMEOUT(mock.receivedArticles().size() > 2, 20000);
    const QString target = root + QStringLiteral("/nzb/locked.nzb");
    const HANDLE held = ::CreateFileW(reinterpret_cast<const wchar_t *>(
                                          QDir::toNativeSeparators(target).utf16()),
                                      GENERIC_READ | GENERIC_WRITE,
                                      FILE_SHARE_READ,
                                      nullptr,
                                      CREATE_NEW,
                                      FILE_ATTRIBUTE_NORMAL,
                                      nullptr);
    QVERIFY(held != INVALID_HANDLE_VALUE);
    DWORD written = 0;
    QVERIFY(::WriteFile(held, "previous nzb", 12, &written, nullptr));
    QVERIFY2(p.waitForFinished(30000), "the run did not end");
    const QString out = finishedOutput(p);
    ::CloseHandle(held);
    // The NZB could not replace the old one: the old one is intact, the
    // result is kept and the post stays queued, blocked until repaired.
    QVERIFY2(p.exitStatus() == QProcess::NormalExit && p.exitCode() == 1, qPrintable(out));
    QVERIFY2(out.contains("remain in the queue"), qPrintable(out));
    QFile previous(target);
    QVERIFY(previous.open(QIODevice::ReadOnly));
    QCOMPARE(previous.readAll(), QByteArray("previous nzb"));
    const QString db = root + QStringLiteral("/history.sqlite");
    QCOMPARE(dbScalar(db, "SELECT finalization_state FROM post_runs").toString(),
             QStringLiteral("nzb_pending"));
    QCOMPARE(dbScalar(db, "SELECT COUNT(*) FROM post_queue").toInt(), 1);
#endif
}

#include "tst_PostFlow.moc"

void TestPostFlow::recovered_connection_is_successful_and_timestamped()
{
    HomeSandbox sandbox;
    const QString source = sandbox.rootPath() + "/retry.bin";
    QFile input(source);
    QVERIFY(input.open(QIODevice::WriteOnly));
    input.write(QByteArray(160000, 'r'));
    input.close();
    for (const bool debug : { false, true }) {
        // A fresh server gives each log mode its own recoverable interruption.
        MockNntpServer mock;
        QVERIFY(mock.start({ "--drop-before-post-reply-count", "1" }));
        const QString nzb = sandbox.rootPath() + (debug ? "/debug.nzb" : "/normal.nzb");
        QStringList args{ "-S",
                          QString("u:p@@@127.0.0.1:%1:1:nossl").arg(mock.port()),
                          "-i",
                          source,
                          "-o",
                          nzb,
                          "-g",
                          "alt.binaries.test",
                          "-r",
                          "3",
                          "--disp_progress",
                          "none" };
        if (debug)
            args << "-d";
        QString out;
        const int code = runNgPost(_bin, args, sandbox.rootPath(), out);
        QVERIFY2(code == 0, qPrintable(QString("exit=%1\n%2").arg(code).arg(out)));
        QFile result(nzb);
        QVERIFY(result.open(QIODevice::ReadOnly));
        QCOMPARE(countSegmentsInNzb(result.readAll()), 1);
        QVERIFY2(out.contains(debug ? "Connection lost, trying to reconnect"
                                    : "automatic reconnection attempted"),
                 qPrintable(out));
        const QRegularExpression timestamp("^\\[\\d{2}:\\d{2}:\\d{2}\\.\\d{3}\\] ");
        for (const auto &line : out.split('\n'))
            if (line.contains("reconnect") || line.contains("Error Socket"))
                QVERIFY2(timestamp.match(line).hasMatch(), qPrintable(line));
    }
}

void TestPostFlow::stalled_upload_times_out_promptly()
{
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start({ "--stall-article" }));

    // Larger than the loopback socket buffers on both ends, so most of the
    // article is still in Qt's write buffer when the timeout fires.
    const int articleSize = 16 * 1024 * 1024;
    const QString source = sandbox.rootPath() + "/stall.bin";
    QFile input(source);
    QVERIFY(input.open(QIODevice::WriteOnly));
    input.write(QByteArray(articleSize, 's'));
    input.close();

    const QString config = sandbox.rootPath() + "/stall.conf";
    QFile conf(config);
    QVERIFY(conf.open(QIODevice::WriteOnly | QIODevice::Text));
    conf.write("NO_RESUME_AUTO = true\nSOCK_TIMEOUT = 6\n");
    conf.close();

    QString out;
    const int code = runNgPost(_bin,
                               { "-c",
                                 config,
                                 "-S",
                                 QString("u:p@@@127.0.0.1:%1:1:nossl").arg(mock.port()),
                                 "-i",
                                 source,
                                 "-o",
                                 sandbox.rootPath() + "/stall.nzb",
                                 "-g",
                                 "alt.binaries.test",
                                 "-a",
                                 QString::number(articleSize),
                                 "-r",
                                 "0",
                                 "--disp_progress",
                                 "none" },
                               sandbox.rootPath(),
                               out,
                               25000);
    QVERIFY2(code != -2, qPrintable("ngPost hung on the stalled connection:\n" + out));
    QVERIFY2(code > 0, qPrintable(QString("exit=%1\n%2").arg(code).arg(out)));
    QVERIFY2(out.contains("Socket Timeout (6000 ms)"), qPrintable(out));
}

void TestPostFlow::missing_parity_tool_stops_before_compression()
{
    HomeSandbox sandbox;
    const QString source = sandbox.rootPath() + "/source.bin";
    QFile input(source);
    QVERIFY(input.open(QIODevice::WriteOnly));
    input.write("test");
    input.close();
    const QString config = sandbox.rootPath() + "/missing.conf";
    QFile file(config);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(QString("GROUPS = alt.binaries.test\nTMP_DIR = %1\nRAR_PATH = %2\n"
                       "PAR2_SOURCE = custom\nPAR2_TOOL = parpar\nPAR2_PATH = "
                       "%1/missing-parpar\nPAR2_PCT = 10\n")
                   .arg(sandbox.rootPath(), _bin)
                   .toUtf8());
    file.close();
    QString out;
    const int code = runNgPost(_bin,
                               { "-c",
                                 config,
                                 "-S",
                                 "u:p@@@127.0.0.1:1:1:nossl",
                                 "-i",
                                 source,
                                 "-o",
                                 sandbox.rootPath() + "/missing.nzb",
                                 "--compress",
                                 "--gen_par2" },
                               sandbox.rootPath(),
                               out);
    QVERIFY2(code > 0, qPrintable(out));
    QVERIFY2(out.contains("PAR2 tool") && out.contains("missing-parpar"), qPrintable(out));
    QVERIFY(!out.contains("Compressing files"));
    QVERIFY(!out.contains("Configured NNTP"));
}

void TestPostFlow::unavailable_compressor_stops_and_preserves_input_data()
{
    QTest::addColumn<bool>("brokenInterpreter");
    QTest::newRow("missing executable") << false;
#ifdef Q_OS_UNIX
    QTest::newRow("missing interpreter") << true;
#endif
}

void TestPostFlow::unavailable_compressor_stops_and_preserves_input()
{
    QFETCH(bool, brokenInterpreter);
    HomeSandbox sandbox;
    const QString source = sandbox.rootPath() + "/original.bin";
    QFile input(source);
    QVERIFY(input.open(QIODevice::WriteOnly));
    input.write("original contents");
    input.close();
    const QString compressor = sandbox.rootPath() + "/fakerar";
    if (brokenInterpreter) {
        QFile script(compressor);
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write("#!/ngpost-test/missing-interpreter\n");
        script.close();
        QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                      | QFileDevice::ExeOwner));
    }
    const QString config = sandbox.rootPath() + "/compression.conf";
    QFile file(config);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(QString("TMP_DIR = %1\nRAR_SOURCE = custom\nRAR_TOOL = rar\nRAR_PATH = %2\n")
                   .arg(sandbox.rootPath(), compressor)
                   .toUtf8());
    file.close();
    QString out;
    const int code = runNgPost(_bin,
                               { "-c",
                                 config,
                                 "-S",
                                 "u:p@@@127.0.0.1:1:1:nossl",
                                 "-i",
                                 source,
                                 "-o",
                                 sandbox.rootPath() + "/unavailable.nzb",
                                 "-g",
                                 "alt.binaries.test",
                                 "--compress",
                                 "--obfuscate-filename",
                                 "--debug" },
                               sandbox.rootPath(),
                               out);
    QVERIFY2(code > 0, qPrintable(out));
    QVERIFY2(out.contains(brokenInterpreter ? "Could not start external tool"
                                            : "Compression tool unavailable"),
             qPrintable(out));
    QVERIFY(!out.contains("Configured NNTP"));
    QVERIFY(input.open(QIODevice::ReadOnly));
    QCOMPARE(input.readAll(), QByteArray("original contents"));
}

void TestPostFlow::cli_parity_path_overrides_configured_engine()
{
#ifndef Q_OS_UNIX
    QSKIP("Uses a shell script to capture tool arguments");
#else
    HomeSandbox sandbox;
    const auto root = sandbox.rootPath();
    const auto captured = root + "/arguments";
    QVERIFY(writeFakeTool(
        root + "/par2",
        "#!/bin/sh\nprintf '%s\\n' \"$@\" > '" + captured
            + "'\necho 'Processing: 40.0%'\necho 'Could not read source.bin' >&2\nexit 9\n"));
    QFile input(root + "/source.bin");
    QVERIFY(input.open(QIODevice::WriteOnly));
    input.write("payload");
    input.close();
    QFile config(root + "/tools.conf");
    QVERIFY(config.open(QIODevice::WriteOnly));
    config.write(("TMP_DIR = " + root
                  + "\nPAR2_TOOL = parpar\nPAR2_SOURCE = auto\n"
                    "PAR2_ARGS = -s1M --auto-slice-size -r1n*0.6 -q\nPAR2_PCT = 10\n")
                     .toUtf8());
    config.close();
    QString out;
    const int code = runNgPost(_bin,
                               { "-c",
                                 config.fileName(),
                                 "-S",
                                 "u:p@@@127.0.0.1:1:1:nossl",
                                 "-i",
                                 input.fileName(),
                                 "-o",
                                 root + "/test.nzb",
                                 "-g",
                                 "alt.binaries.test",
                                 "--gen_par2",
                                 "--par2_path",
                                 root + "/par2" },
                               root,
                               out);
    QVERIFY2(code > 0, qPrintable(out));
    QVERIFY2(out.contains("ignored for this run"), qPrintable(out));
    // its failure says what the tool said, not only its exit code
    QVERIFY2(out.contains("par2 generation: 9 (Could not read source.bin)"), qPrintable(out));
    QFile args(captured);
    QVERIFY2(args.open(QIODevice::ReadOnly), qPrintable(out));
    const auto text = args.readAll();
    QVERIFY2(text.startsWith("c\n"), text.constData());
    QVERIFY(!text.contains("--auto-slice-size"));
    QVERIFY(text.contains("-r10\n"));
#endif
}

void TestPostFlow::cli_parity_path_to_the_configured_engine_keeps_its_arguments()
{
#ifndef Q_OS_UNIX
    QSKIP("Uses shell scripts, and PATH, to stand in for the engines");
#else
    if (QFileInfo::exists(QFileInfo(_bin).absolutePath() + "/parpar"))
        QSKIP("A ParPar bundled next to ngPost leaves nothing to fall back from");
    HomeSandbox sandbox;
    const auto root = sandbox.rootPath();
    // par2cmdline is the only engine on PATH; ParPar lives where automatic
    // discovery does not look, so PAR2_TOOL = parpar falls back to par2cmdline.
    QVERIFY(QDir().mkpath(root + "/bin"));
    QVERIFY(QDir().mkpath(root + "/opt"));
    const auto captured = root + "/arguments";
    QVERIFY(writeFakeTool(root + "/bin/par2", "#!/bin/sh\nexit 0\n"));
    QVERIFY(writeFakeTool(root + "/opt/parpar",
                          "#!/bin/sh\nprintf '%s\\n' \"$@\" > '" + captured + "'\nexit 9\n"));
    const QByteArray savedPath = qgetenv("PATH");
    qputenv("PATH", QString(root + "/bin").toLocal8Bit());
    const auto restorePath = qScopeGuard([&] { qputenv("PATH", savedPath); });

    QFile input(root + "/source.bin");
    QVERIFY(input.open(QIODevice::WriteOnly));
    input.write("payload");
    input.close();
    QFile config(root + "/tools.conf");
    QVERIFY(config.open(QIODevice::WriteOnly));
    config.write(("TMP_DIR = " + root
                  + "\nPAR2_TOOL = parpar\nPAR2_SOURCE = auto\n"
                    "PAR2_ARGS = -s1M --auto-slice-size -r1n*0.6 -q\nPAR2_PCT = 10\n")
                     .toUtf8());
    config.close();
    QString out;
    const int code = runNgPost(_bin,
                               { "-c",
                                 config.fileName(),
                                 "-S",
                                 "u:p@@@127.0.0.1:1:1:nossl",
                                 "-i",
                                 input.fileName(),
                                 "-o",
                                 root + "/test.nzb",
                                 "-g",
                                 "alt.binaries.test",
                                 "--gen_par2",
                                 "--par2_path",
                                 root + "/opt/parpar" },
                               root,
                               out);
    QVERIFY2(code > 0, qPrintable(out));
    // Nothing to announce: the path names the engine the configuration chose.
    QVERIFY2(!out.contains("is not installed here"), qPrintable(out));
    QVERIFY2(!out.contains("ignored for this run"), qPrintable(out));
    QFile args(captured);
    QVERIFY2(args.open(QIODevice::ReadOnly), qPrintable(out));
    const auto text = args.readAll();
    QVERIFY2(!text.startsWith("c\n"), text.constData());
    QVERIFY2(text.contains("--auto-slice-size\n"), text.constData());
    QVERIFY2(text.contains("-r10%\n"), text.constData());
#endif
}

void TestPostFlow::parity_tool_that_writes_nothing_stops_the_post()
{
#ifndef Q_OS_UNIX
    QSKIP("Uses a shell script to stand in for the engine");
#else
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start());
    const auto root = sandbox.rootPath();
    // What par2j does with ParPar's switches: its usage on stdout, exit code 0,
    // and not a single file written.
    QVERIFY(writeFakeTool(root + "/par2", "#!/bin/sh\necho Usage\nexit 0\n"));
    QFile input(root + "/source.bin");
    QVERIFY(input.open(QIODevice::WriteOnly));
    input.write(QByteArray(4096, 'x'));
    input.close();
    QFile config(root + "/tools.conf");
    QVERIFY(config.open(QIODevice::WriteOnly));
    config.write(("TMP_DIR = " + root
                  + "\nPAR2_TOOL = par2cmdline\nPAR2_SOURCE = custom\nPAR2_PATH = " + root
                  + "/par2\nPAR2_PCT = 10\nNO_RESUME_AUTO = true\n")
                     .toUtf8());
    config.close();
    QString out;
    const int code = runNgPost(_bin,
                               { "-c",
                                 config.fileName(),
                                 "-S",
                                 QString("u:p@@@127.0.0.1:%1:1:nossl").arg(mock.port()),
                                 "-i",
                                 input.fileName(),
                                 "-o",
                                 root + "/test.nzb",
                                 "-g",
                                 "alt.binaries.test",
                                 "--gen_par2" },
                               root,
                               out);
    QVERIFY2(code > 0, qPrintable(out));
    QVERIFY2(out.contains("wrote no par2 file"), qPrintable(out));
    QVERIFY2(mock.receivedArticles().isEmpty(), "nothing may be posted without its par2");
    QVERIFY(input.exists());
#endif
}

void TestPostFlow::rm_posted_keeps_sources_of_an_incomplete_post_data()
{
    QTest::addColumn<bool>("refused");
    QTest::newRow("article refused") << true;
    QTest::newRow("complete post") << false;
}

void TestPostFlow::rm_posted_keeps_sources_of_an_incomplete_post()
{
#ifndef Q_OS_UNIX
    QSKIP("Uses a shell script to stand in for the parity engine");
#else
    QFETCH(bool, refused);
    HomeSandbox sandbox;
    MockNntpServer mock;
    QVERIFY(mock.start(refused ? QStringList{ "--reject-part", "2" } : QStringList{}));
    const auto root = sandbox.rootPath();
    QVERIFY(writeFakeTool(root + "/par2",
                          "#!/bin/sh\n"
                          "for a in \"$@\"; do case \"$a\" in *.par2) t=\"$a\";; esac; done\n"
                          "head -c 100 /dev/zero > \"$t\"\n"
                          "exit 0\n"));

    // --auto with parity only posts each file of the folder as it is: the file
    // --rm_posted deletes is then the user's only copy.
    const QString watched = root + QStringLiteral("/watched");
    QVERIFY(QDir().mkpath(watched));
    QFile input(watched + QStringLiteral("/source.bin"));
    QVERIFY(input.open(QIODevice::WriteOnly));
    QCOMPARE(input.write(QByteArray(4096, 's')), qint64(4096));
    input.close();

    QFile config(root + "/rm_posted.conf");
    QVERIFY(config.open(QIODevice::WriteOnly));
    config.write(("TMP_DIR = " + root + "\nnzbPath = " + root
                  + "\nPAR2_TOOL = par2cmdline\nPAR2_SOURCE = custom\nPAR2_PATH = " + root
                  + "/par2\nPAR2_PCT = 10\n")
                     .toUtf8());
    config.close();
    QString out;
    const int code = runNgPost(_bin,
                               { "-c",
                                 config.fileName(),
                                 "--post_db",
                                 root + "/history.sqlite",
                                 "-S",
                                 QString("u:p@@@127.0.0.1:%1:1:nossl").arg(mock.port()),
                                 "--auto",
                                 watched,
                                 "--gen_par2",
                                 "--rm_posted",
                                 "-a",
                                 "1024",
                                 "-r",
                                 "0",
                                 "-g",
                                 "alt.binaries.test" },
                               root,
                               out,
                               30000);
    if (refused) {
        QVERIFY2(code > 0, qPrintable(out));
        QVERIFY2(out.contains("Not deleting the posted files"), qPrintable(out));
        QVERIFY2(input.exists(), qPrintable(out));
    } else {
        QVERIFY2(code == 0, qPrintable(out));
        QVERIFY2(!input.exists(), qPrintable(out));
    }
#endif
}
