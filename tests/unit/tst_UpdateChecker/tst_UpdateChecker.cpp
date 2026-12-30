// Copyright (C) 2024-2026 Hydro74000 <acymap@gmail.com>
//
// Ordering of release tags. A build must be offered what supersedes it and
// nothing else -- in particular an unstable build must be offered the stable
// it leads to, which a plain numeric comparison can never do because both
// read 5.5.

#include "utils/UpdateChecker.h"

#include <QRegularExpression>
#include <QtTest>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>

namespace {
class FakeUpdateReply : public QNetworkReply {
public:
    explicit FakeUpdateReply(QObject *parent) : QNetworkReply(parent) {
        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, 200);
        open(QIODevice::ReadOnly);
    }
    QByteArray body;
    bool aborted = false;
    void abort() override {
        aborted = true;
        setError(OperationCanceledError, "canceled");
        emit finished(); // deliberate synchronous cancellation callback
    }
    qint64 bytesAvailable() const override { return body.size() + QNetworkReply::bytesAvailable(); }
    qint64 readData(char *data, qint64 maximum) override {
        qint64 size = qMin(maximum, qint64(body.size()));
        memcpy(data, body.constData(), size_t(size));
        body.remove(0, size);
        return size;
    }
    void deliver(QByteArray bytes) { body = bytes; emit readyRead(); }
    void finish() { emit finished(); }
    void notFound() { setError(ContentNotFoundError, "not found"); }
};
class FakeUpdateNetwork : public QNetworkAccessManager {
public:
    FakeUpdateReply *last = nullptr;
    QHash<QString, QByteArray> responses;
    QStringList missing; //!< answered with a 404
    QStringList asked;
    QNetworkReply *createRequest(Operation, const QNetworkRequest &request, QIODevice *) override
    {
        last = new FakeUpdateReply(this);
        asked << request.url().toString();
        if (!responses.isEmpty()) {
            auto reply = last;
            const auto bytes = responses.value(request.url().toString());
            const bool gone = missing.contains(request.url().toString());
            QTimer::singleShot(0, reply, [reply, bytes, gone] {
                if (gone)
                    reply->notFound();
                reply->deliver(bytes);
                reply->finish();
            });
        }
        return last;
    }
};
//! What GitHub answers to matching-refs.
QByteArray refs(const QStringList &tags)
{
    QJsonArray list;
    for (const QString &tag : tags)
        list << QJsonObject{ { "ref", "refs/tags/" + tag }, { "node_id", "x" } };
    return QJsonDocument(list).toJson();
}
}

class TestUpdateChecker : public QObject
{
    Q_OBJECT

private slots:
    void the_channel_decides_what_is_offered_data()
    {
        QTest::addColumn<QString>("current");
        QTest::addColumn<QString>("channel");
        QTest::addColumn<QString>("expected");
        const QString unstable("v5.8-unstable.20261221.208.a495395");
        const QString preview("v6.0-preview_20261230.300.abcdef0");
        // The channel of the build itself: forward only.
        QTest::newRow("stable-to-stable") << QString("v5.6") << "stable" << "v5.7";
        QTest::newRow("stable-current") << QString("v5.7") << "stable" << QString();
        QTest::newRow("stable-never-back") << QString("v6.0") << "stable" << QString();
        QTest::newRow("unstable-to-unstable")
            << QString("v5.8-unstable.20261220.99.a") << "unstable" << unstable;
        QTest::newRow("unstable-current") << unstable << "unstable" << QString();
        QTest::newRow("unstable-never-back")
            << QString("v5.8-unstable.20270101.400.a") << "unstable" << QString();
        QTest::newRow("preview-to-preview")
            << QString("v6.0-preview_20261229.299.a") << "preview" << preview;
        QTest::newRow("preview-current") << preview << "preview" << QString();
        QTest::newRow("unstable-to-its-stable")
            << QString("v5.6-unstable.1.1.a") << "stable" << QString("v5.7");
        // A chosen channel leads to its newest version, older or not.
        QTest::newRow("unstable-to-preview") << unstable << "preview" << preview;
        QTest::newRow("newer-unstable-to-preview")
            << QString("v5.8-unstable.20270101.400.a") << "preview" << preview;
        QTest::newRow("preview-to-unstable") << preview << "unstable" << unstable;
        QTest::newRow("next-preview-to-unstable")
            << QString("v6.1-preview_20270101.400.a") << "unstable" << unstable;
        QTest::newRow("unstable-to-stable") << unstable << "stable" << QString("v5.7");
        QTest::newRow("stable-to-unstable") << QString("v5.7") << "unstable" << unstable;
        QTest::newRow("stable-to-preview") << QString("v5.7") << "preview" << preview;
    }
    void the_channel_decides_what_is_offered()
    {
        QFETCH(QString, current);
        QFETCH(QString, channel);
        QFETCH(QString, expected);
        // As GitHub lists tags: in no order worth anything, with others in between.
        const QStringList published{ "v5.7",
                                     "v6.0-preview_20261230.300.abcdef0",
                                     "v6.0-preview_20261229.299.a",
                                     "v5.7-unstable.20261220.207.ccb37ca",
                                     "v5.8-unstable.20261221.208.a495395",
                                     "v5.8-unstable.20261220.99.a",
                                     "v99.0/bad",
                                     "vpn-test",
                                     "v5.6" };
        const auto wanted = UpdateChecker::channelFromName(channel);
        QVERIFY(wanted.has_value());
        QCOMPARE(UpdateChecker::offeredTags(published, current, *wanted).value(0), expected);
    }
    //! The stable release of a number supersedes the builds that led to it.
    void a_stable_release_closes_the_builds_of_its_number()
    {
        using Channel = UpdateChecker::Channel;
        const QStringList published{ "v5.8-unstable.1.1.a", "v5.8-preview.1.2.a", "v5.8" };
        for (const Channel channel : { Channel::Stable, Channel::Unstable, Channel::Preview })
            for (const QString &build : { published[0], published[1] })
                QCOMPARE(UpdateChecker::offeredTags(published, build, channel).value(0),
                         QString("v5.8"));
        // Running it already, no channel leads back to them.
        QCOMPARE(UpdateChecker::offeredTags(published, "v5.8", Channel::Preview), QStringList());
        // Not even when the next preview has a tag and no release.
        QCOMPARE(UpdateChecker::offeredTags(published + QStringList{ "v5.9-preview.1.3.a" },
                                            "v5.8",
                                            Channel::Preview),
                 QStringList("v5.9-preview.1.3.a"));
        // Between two builds of one number, an update is never offered unasked.
        QCOMPARE(UpdateChecker::offerFor(published[0], published[1], Channel::Preview),
                 UpdateChecker::Offer::None);
        QCOMPARE(UpdateChecker::offerFor(published[0], published[1], Channel::Unstable),
                 UpdateChecker::Offer::ChannelSwitch);
        QCOMPARE(UpdateChecker::offerFor("v5.8", published[1], Channel::Preview),
                 UpdateChecker::Offer::Update);
    }
    //! What an unstable build older than the channels reads of a tag: a preview,
    //! of a higher number, must stay out of its sight.
    void the_builds_older_than_the_channels_never_see_a_preview()
    {
        const QRegularExpression readThen("^[vV]?[0-9]+(?:[.][0-9]+)+(?:-[A-Za-z0-9.-]+)?$");
        QVERIFY(readThen.match("v5.8-unstable.20261221.208.a495395").hasMatch());
        QVERIFY(!readThen.match("v6.0-preview_20261230.300.abcdef0").hasMatch());
    }
    void channels_have_stable_names()
    {
        using Channel = UpdateChecker::Channel;
        for (const Channel channel : { Channel::Stable, Channel::Unstable, Channel::Preview })
            QCOMPARE(UpdateChecker::channelFromName(UpdateChecker::channelName(channel)),
                     std::optional<Channel>(channel));
        QCOMPARE(UpdateChecker::channelFromName(" Preview "),
                 std::optional<Channel>(Channel::Preview));
        QVERIFY(!UpdateChecker::channelFromName("beta").has_value());
        QCOMPARE(UpdateChecker::channelOf("v5.8"), Channel::Stable);
        QCOMPARE(UpdateChecker::channelOf("v5.8-preview.1.2.a"), Channel::Preview);
        QCOMPARE(UpdateChecker::channelOf("v6.0-preview_1.2.a"), Channel::Preview);
        QCOMPARE(UpdateChecker::channelOf("v5.8-previews.1"), Channel::Unstable);
        QCOMPARE(UpdateChecker::channelOf("v5.8-rc.1"), Channel::Unstable);
    }
    void the_history_a_release_reads_comes_from_its_notes()
    {
        const QString notes("# Preview v5.9\r\n\r\n- Channel: preview\r\n- History format: 7\r\n"
                            "- Previous release: none found\r\n");
        QCOMPARE(UpdateChecker::historyFormat("v5.9-preview.1.1.a", notes), 7);
        QCOMPARE(UpdateChecker::historyFormat("v5.7", "no such line"), 5);
        QCOMPARE(UpdateChecker::historyFormat("v5.7-unstable.1.1.a", QString()), 5);
        QCOMPARE(UpdateChecker::historyFormat("v5.8-unstable.20261221.208.a495395", QString()), 6);
        QCOMPARE(UpdateChecker::historyFormat("v5.8", "the - History format: 3 changed"), 6);
    }
    //! The tags first, then the release of the newest one of the channel; one
    //! whose release was deleted leaves its place to the one before it.
    void a_chosen_channel_is_looked_up_by_its_tags()
    {
        FakeUpdateNetwork network;
        const QString api = "https://api.github.com/repos/Hydro74000/ngPost/";
        const QString gone = "v99.0-preview.2.2.b", kept = "v99.0-preview.1.1.a";
        network.responses[api + "git/matching-refs/tags/v"] = refs(
            { kept, "v99.1-unstable.3.3.c", gone, "v5.7" });
        network.responses[api + "releases/tags/" + kept] =
            QJsonDocument(QJsonObject{ { "tag_name", kept }, { "prerelease", true } }).toJson();
        network.missing << api + "releases/tags/" + gone;
        UpdateChecker checker(&network);
        QCOMPARE(checker.channel(), UpdateChecker::channelOf(UpdateChecker::buildTag()));
        QVERIFY(!checker.isChannelChosen());
        checker.chooseChannel(UpdateChecker::Channel::Preview);
        QVERIFY(checker.isChannelChosen());
        QSignalSpy available(&checker, &UpdateChecker::newVersionAvailable);
        QSignalSpy failed(&checker, &UpdateChecker::checkFailed);
        checker.checkLatestRelease();
        QTRY_COMPARE(available.size(), 1);
        QCOMPARE(available.first().first().toString(), kept);
        QCOMPARE(failed.size(), 0);
        QCOMPARE(network.asked.size(), 3);
    }
    void a_check_that_offers_nothing_says_why_data()
    {
        QTest::addColumn<QString>("channel");
        QTest::addColumn<QStringList>("tags");
        QTest::addColumn<QString>("release");
        QTest::addColumn<int>("reason");
        QTest::addColumn<QString>("named");
        const int current = int(UpdateChecker::NoOffer::UpToDate);
        const int empty = int(UpdateChecker::NoOffer::NothingPublished);
        const int refused = int(UpdateChecker::NoOffer::HistoryTooNew);
        QTest::newRow("no-preview-yet")
            << "preview" << QStringList{ "v5.7", "v5.8-unstable.1.1.a" } << "" << empty << "";
        QTest::newRow("no-tag-at-all") << "unstable" << QStringList() << "" << empty << "";
        QTest::newRow("release-deleted")
            << "preview" << QStringList{ "v5.8-preview.1.1.a" } << "" << current << "";
        QTest::newRow("history-too-new")
            << "unstable" << QStringList{ "v5.7-unstable.1.1.a" } << "v5.7-unstable.1.1.a"
            << refused << "v5.7-unstable.1.1.a";
    }
    //! And never by itself goes back to a version that could not open the history.
    void a_check_that_offers_nothing_says_why()
    {
        QFETCH(QString, channel);
        QFETCH(QStringList, tags);
        QFETCH(QString, release);
        QFETCH(int, reason);
        QFETCH(QString, named);
        FakeUpdateNetwork network;
        const QString api = "https://api.github.com/repos/Hydro74000/ngPost/";
        network.responses[api + "git/matching-refs/tags/v"] = refs(tags);
        for (const QString &tag : tags)
            if (tag == release)
                network.responses[api + "releases/tags/" + tag] =
                    QJsonDocument(QJsonObject{ { "tag_name", tag }, { "prerelease", true } })
                        .toJson();
            else
                network.missing << api + "releases/tags/" + tag;
        UpdateChecker checker(&network);
        checker.chooseChannel(UpdateChecker::channelFromName(channel));
        QSignalSpy available(&checker, &UpdateChecker::newVersionAvailable);
        QSignalSpy nothing(&checker, &UpdateChecker::nothingOffered);
        checker.checkLatestRelease();
        QTRY_COMPARE(nothing.size(), 1);
        QCOMPARE(int(nothing.first().at(0).value<UpdateChecker::NoOffer>()), reason);
        QCOMPARE(nothing.first().at(1).toString(), named);
        QCOMPARE(available.size(), 0);
    }
    //! Accepted while another check runs: its answer must not replace the
    //! offer being downloaded.
    void an_installation_drops_the_check_under_way()
    {
        FakeUpdateNetwork network;
        UpdateChecker checker(&network);
        checker.checkLatestRelease();
        QPointer<FakeUpdateReply> check = network.last;
        checker.startDownloadAndInstall(); // no asset here: refused, but settled
        QVERIFY(check && check->aborted);
    }
    //! Another channel chosen while a check is under way: the answer to the
    //! first one must not come back as an offer.
    void a_new_channel_drops_the_check_under_way()
    {
        FakeUpdateNetwork network;
        UpdateChecker checker(&network);
        checker.chooseChannel(UpdateChecker::Channel::Stable);
        QSignalSpy available(&checker, &UpdateChecker::newVersionAvailable);
        QSignalSpy failed(&checker, &UpdateChecker::checkFailed);
        checker.checkLatestRelease();
        QPointer<FakeUpdateReply> first = network.last;
        QSignalSpy changed(&checker, &UpdateChecker::channelChanged);
        checker.chooseChannel(UpdateChecker::Channel::Preview);
        QCOMPARE(changed.size(), 1);
        QVERIFY(first && first->aborted);
        checker.checkLatestRelease();
        QVERIFY(network.last != first);
        QVERIFY(network.asked.last().endsWith("matching-refs/tags/v"));
        QCOMPARE(available.size(), 0);
        QCOMPARE(failed.size(), 0);
        // The same channel again changes nothing, and lets the check go on.
        const auto *second = network.last;
        checker.chooseChannel(UpdateChecker::Channel::Preview);
        QVERIFY(!second->aborted);
        QCOMPARE(changed.size(), 1);
    }
    void release_notification_data()
    {
        QTest::addColumn<QString>("tag");
        QTest::addColumn<bool>("draft");
        QTest::addColumn<bool>("prerelease");
        QTest::addColumn<bool>("offered");
        QTest::newRow("upgrade") << QString("v99.0") << false << false << true;
        QTest::newRow("same-version") << UpdateChecker::buildTag() << false << false << false;
        QTest::newRow("downgrade") << QString("v1.0") << false << false << false;
        QTest::newRow("draft") << QString("v99.0") << true << false << false;
        QTest::newRow("prerelease-flag") << QString("v99.0") << false << true << false;
        QTest::newRow("prerelease-tag") << QString("v99.0-rc.1") << false << true << false;
        QTest::newRow("bad-tag") << QString("../99.0") << false << false << false;
    }
    void release_notification()
    {
        QFETCH(QString, tag);
        QFETCH(bool, draft);
        QFETCH(bool, prerelease);
        QFETCH(bool, offered);
        FakeUpdateNetwork network;
        UpdateChecker checker(&network);
        QSignalSpy available(&checker, &UpdateChecker::newVersionAvailable);
        const auto name = checker.assetNameForCurrentOS(tag);
        const QString url = "https://github.com/Hydro74000/ngPost/releases/download/" + tag + "/"
            + name;
        QJsonObject release{ { "tag_name", tag },
                             { "draft", draft },
                             { "prerelease", prerelease },
                             { "assets",
                               QJsonArray{ QJsonObject{ { "name", name },
                                                        { "browser_download_url", url },
                                                        { "size", 123 } } } } };
        checker.checkLatestRelease();
        QVERIFY(network.last);
        network.last->deliver(QJsonDocument(release).toJson());
        network.last->finish();
        QCOMPARE(available.size(), offered ? 1 : 0);
        if (offered) {
            QCOMPARE(checker._assetFileName, name);
            QCOMPARE(checker._assetUrl, QUrl(url));
            QCOMPARE(checker._assetSize, 123);
        }
    }
    //! Release notes and assets may weigh over 1 MB: the first bound dropped
    //! such a reply on the floor, and unstable builds never saw a successor.
    void a_reply_over_one_megabyte_is_read()
    {
        FakeUpdateNetwork network;
        UpdateChecker checker(&network);
        QSignalSpy available(&checker, &UpdateChecker::newVersionAvailable);
        QSignalSpy failed(&checker, &UpdateChecker::checkFailed);
        const QByteArray release = QJsonDocument(
                                       QJsonObject{ { "tag_name", "v99.20" },
                                                    { "body", QString(1400 * 1024, QChar('n')) } })
                                       .toJson(QJsonDocument::Compact);
        QVERIFY(release.size() > 1024 * 1024);
        checker.checkLatestRelease();
        QVERIFY(network.last);
        for (qsizetype at = 0; at < release.size(); at += 65536)
            network.last->deliver(release.mid(at, 65536));
        network.last->finish();
        QCOMPARE(failed.size(), 0);
        QCOMPARE(available.size(), 1);
        QCOMPARE(available.first().first().toString(), QString("v99.20"));
    }
    //! A check that fails says so, rather than returning without a word.
    void an_oversized_or_invalid_reply_is_reported()
    {
        FakeUpdateNetwork network;
        UpdateChecker checker(&network);
        QSignalSpy available(&checker, &UpdateChecker::newVersionAvailable);
        QSignalSpy failed(&checker, &UpdateChecker::checkFailed);
        checker.checkLatestRelease();
        QVERIFY(network.last);
        auto *oversized = network.last;
        for (int i = 0; i < 200 && !oversized->aborted; ++i)
            oversized->deliver(QByteArray(65536, ' '));
        QVERIFY(oversized->aborted);
        QCOMPARE(failed.size(), 1);
        QVERIFY2(failed.first().first().toString().contains("bytes"),
                 qPrintable(failed.first().first().toString()));

        checker.checkLatestRelease();
        QVERIFY(network.last != oversized);
        network.last->deliver("not json");
        network.last->finish();
        QCOMPARE(failed.size(), 2);
        QVERIFY(failed.last().first().toString().contains("JSON"));
        QCOMPARE(available.size(), 0);
    }
    void missing_or_untrusted_asset_keeps_manual_notification_data()
    {
        QTest::addColumn<QString>("url");
        QTest::newRow("missing") << QString();
        QTest::newRow("foreign-host") << QString("https://example.org/archive");
        QTest::newRow("other-repository")
            << QString("https://github.com/other/repo/releases/download/v99.0/archive");
    }
    void missing_or_untrusted_asset_keeps_manual_notification()
    {
        QFETCH(QString, url);
        FakeUpdateNetwork network;
        UpdateChecker checker(&network);
        QSignalSpy available(&checker, &UpdateChecker::newVersionAvailable);
        QJsonObject release{ { "tag_name", "v99.0" },
                             { "assets",
                               QJsonArray{
                                   QJsonObject{ { "name", checker.assetNameForCurrentOS("v99.0") },
                                                { "browser_download_url", url },
                                                { "size", 123 } } } } };
        checker.checkLatestRelease();
        network.last->deliver(QJsonDocument(release).toJson());
        network.last->finish();
        QCOMPARE(available.size(), 1);
        QVERIFY(checker._assetUrl.isEmpty());
        QVERIFY(!checker.canInstallAutomatically());
    }
    void appimage_still_checks_for_updates()
    {
        const auto previous = qgetenv("APPIMAGE");
        qputenv("APPIMAGE", "/tmp/ngPost.AppImage");
        FakeUpdateNetwork network;
        UpdateChecker checker(&network);
        checker.checkLatestRelease();
        const bool requested = network.last != nullptr;
        const bool automatic = checker.canInstallAutomatically();
        if (previous.isNull())
            qunsetenv("APPIMAGE");
        else
            qputenv("APPIMAGE", previous);
        QVERIFY(requested);
        QVERIFY(!automatic);
    }
    void only_owned_portable_installations_are_replaceable()
    {
        QTemporaryDir root;
        const auto directory = root.path() + "/installation with spaces";
        QVERIFY(QDir().mkpath(directory));
        QVERIFY(!UpdateChecker::isReplaceableInstallation(directory)); // sources / distro packages
        QFile marker(directory + "/.ngpost-installation");
        QVERIFY(marker.open(QIODevice::WriteOnly));
        marker.close();
        QVERIFY(UpdateChecker::isReplaceableInstallation(directory));
        QFile uninstall(directory + "/unins000.exe");
        QVERIFY(uninstall.open(QIODevice::WriteOnly));
        uninstall.close();
        QVERIFY(
            !UpdateChecker::isReplaceableInstallation(directory)); // Inno Setup owns this directory
        QVERIFY(uninstall.remove());
        for (const auto &name : { "ngPost.pro", "ngPost_core.pri", "Makefile", ".git" }) {
            QFile source(directory + "/" + name);
            QVERIFY(source.open(QIODevice::WriteOnly));
            source.close();
            QVERIFY(!UpdateChecker::isReplaceableInstallation(directory));
            QVERIFY(source.remove());
        }
    }
    void checksum_verifier_is_embedded_in_every_build() {
        QFile file(QStringLiteral(":/update/install_update.py"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QByteArray const verifier = file.readAll();
        QVERIFY(verifier.contains("hashlib.sha256()"));
        QVERIFY(!verifier.contains("manifest.sig"));
    }
    void canceled_download_cannot_corrupt_a_retry() {
        FakeUpdateNetwork network;
        UpdateChecker checker(&network);
        checker._work.reset(new QTemporaryDir);
        QVERIFY(checker._work->isValid());
        QSignalSpy errors(&checker, &UpdateChecker::downloadFailed);
        bool completed = false;
        checker.downloadFile(QUrl("https://github.com/a"), "first", 8, [&] { completed = true; });
        auto stale = network.last;
        stale->deliver("part");
        checker.cancelDownload();
        QVERIFY(stale->aborted);
        QVERIFY(!completed);
        QCOMPARE(errors.size(), 0);
        checker._cancelled = false;
        checker.downloadFile(QUrl("https://github.com/b"), "second", 8, [&] { completed = true; });
        stale->finish(); // late signal must not clear the new reply or its file
        network.last->deliver("new data");
        network.last->finish();
        QVERIFY(completed);
        QCOMPARE(errors.size(), 0);
        QFile output(checker._work->filePath("second"));
        QVERIFY(output.open(QIODevice::ReadOnly));
        QCOMPARE(output.readAll(), QByteArray("new data"));
    }
    void download_limit_aborts_without_completing() {
        FakeUpdateNetwork network;
        UpdateChecker checker(&network);
        checker._work.reset(new QTemporaryDir);
        bool completed = false;
        QSignalSpy errors(&checker, &UpdateChecker::downloadFailed);
        checker.downloadFile(QUrl("https://github.com/a"), "archive", 3, [&] { completed = true; });
        network.last->deliver("too long");
        QVERIFY(network.last->aborted);
        QVERIFY(!completed);
        QCOMPARE(errors.size(), 1);
    }
    void teardown_preserves_successful_handoff() {
        QTemporaryDir work;
        const QString path = work.path();
        {
            UpdateChecker checker(nullptr);
            checker._work.reset(new QTemporaryDir(path + "/transaction-XXXXXX"));
            checker._work->setAutoRemove(false);
            checker._handoff = true;
        }
        QDir directory(path);
        const auto transactions = directory.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        QCOMPARE(transactions.size(), 1);
        QVERIFY(!QFileInfo::exists(path + "/" + transactions.first() + "/cancelled"));
    }
    //! The marker is how a cancellation reaches the detached installer, which
    //! polls for it (install_update.py). Dropping it is the whole job of
    //! cancelDownload(); nothing is reported because nothing went wrong.
    void cancel_writes_the_marker_the_detached_installer_polls_for() {
        UpdateChecker checker(nullptr);
        checker._work.reset(new QTemporaryDir);
        QVERIFY(checker._work->isValid());
        QSignalSpy errors(&checker, &UpdateChecker::downloadFailed);

        checker.cancelDownload();

        QVERIFY(QFileInfo::exists(checker._work->filePath("cancelled")));
        QCOMPARE(errors.size(), 0);
    }

    //! open() used to be called for its side effect alone, so a marker that
    //! could not be written left the user believing the update was called off
    //! while the detached installer went on to replace the installation.
    //! Removing the work folder is what makes the write fail on every
    //! platform, and as any user -- a chmod would not stop root.
    void unwritable_marker_is_reported_once_the_installer_is_detached() {
        UpdateChecker checker(nullptr);
        checker._work.reset(new QTemporaryDir);
        QVERIFY(checker._work->isValid());
        QVERIFY(QDir().rmdir(checker._work->path()));
        checker._detached = true;
        QSignalSpy errors(&checker, &UpdateChecker::downloadFailed);

        checker.cancelDownload();

        QVERIFY(!QFileInfo::exists(checker._work->filePath("cancelled")));
        QCOMPARE(errors.size(), 1);
    }

    //! Before startDetached() there is no process to call off, so the same
    //! failed write is not worth a word: the download was aborted in-process.
    void unwritable_marker_is_silent_while_nothing_is_detached() {
        UpdateChecker checker(nullptr);
        checker._work.reset(new QTemporaryDir);
        QVERIFY(QDir().rmdir(checker._work->path()));
        QSignalSpy errors(&checker, &UpdateChecker::downloadFailed);

        checker.cancelDownload();

        QCOMPARE(errors.size(), 0);
    }

    //! _detached says "a detached installer is running and only the marker can
    //! stop it". A previous attempt that reached startDetached() and then failed
    //! its readiness wait leaves it set; carrying that into a retry made a
    //! failed marker write warn about an installer that is not running, which
    //! is how a warning the user must trust becomes one they learn to ignore.
    void a_retry_does_not_inherit_the_previous_detached_state() {
        UpdateChecker checker(nullptr);
        checker._work.reset(new QTemporaryDir);
        QVERIFY(checker._work->isValid());
        QVERIFY(QDir().rmdir(checker._work->path())); // the marker write will fail
        checker._detached = true;                     // as a failed handoff would leave it
        QSignalSpy errors(&checker, &UpdateChecker::downloadFailed);

        // No trusted asset, so this fails immediately through failDownload().
        checker.startDownloadAndInstall();

        QVERIFY(!checker._detached);
        QCOMPARE(errors.size(), 1);
        QString const message = errors.first().first().toString();
        QVERIFY2(!message.contains(QStringLiteral("already running")), qPrintable(message));
    }

    void trusted_urls() {
        QVERIFY(UpdateChecker::isTrustedDownloadUrl(QUrl("https://github.com/a")));
        QVERIFY(UpdateChecker::isTrustedDownloadUrl(QUrl("https://release-assets.githubusercontent.com/a")));
        for (const char *url : { "http://github.com/a",
                                 "https://evilgithub.com/a",
                                 "https://github.com.attacker.test/a",
                                 "https://user:pass@github.com/a",
                                 "https://github.com:444/a",
                                 "file:///tmp/archive" })
            QVERIFY2(!UpdateChecker::isTrustedDownloadUrl(QUrl(QString::fromLatin1(url))), url);
    }
    //! Plain releases order by their numbers, and equal numbers are not newer.
    void stable_releases_order_by_number();

    //! A pre-release suffix is recognised, a plain version is not.
    void a_suffix_marks_a_pre_release();

    //! The stable supersedes the pre-releases that led to it, never the other
    //! way round. This is the case that left an unstable build stranded.
    void stable_supersedes_the_pre_release_of_the_same_number();

    //! Two unstable builds of one version order by the ordinal the release
    //! workflow puts in the tag: date, then run number.
    void two_pre_releases_order_by_build_ordinal();

    //! A pre-release of a higher number still wins over a lower stable, and a
    //! lower pre-release never displaces a higher stable.
    void numbers_decide_before_the_suffix();

    //! A stable install gets exactly the verdict the previous implementation
    //! gave, over every plausible pair of released versions.
    void a_stable_install_keeps_the_answers_it_had();

    //! Every start checks, but the install popup comes back once a day at
    //! most: the status-bar link covers the starts in between.
    void install_popup_comes_back_once_a_day_data();
    void install_popup_comes_back_once_a_day();

    //! The plain-text release notes read as Markdown with real headings.
    void release_notes_titles_become_headings();
    void release_notes_code_blocks_stay_verbatim();
    void release_notes_leave_the_title_and_hashes_to_github();
};

void TestUpdateChecker::stable_releases_order_by_number()
{
    QVERIFY(UpdateChecker::isVersionNewer(QStringLiteral("v5.5"), QStringLiteral("5.4.2")));
    QVERIFY(UpdateChecker::isVersionNewer(QStringLiteral("v5.4.3"), QStringLiteral("v5.4.2")));
    QVERIFY(!UpdateChecker::isVersionNewer(QStringLiteral("v5.4.2"), QStringLiteral("v5.5")));

    // Same release, spelled two ways and with or without the v.
    QVERIFY(!UpdateChecker::isVersionNewer(QStringLiteral("v5.5"), QStringLiteral("5.5")));
    QVERIFY(!UpdateChecker::isVersionNewer(QStringLiteral("v5.5"), QStringLiteral("5.5.0")));
    QVERIFY(!UpdateChecker::isVersionNewer(QStringLiteral("5.5.0"), QStringLiteral("v5.5")));

    // 10 is after 9, not before it as a text comparison would have it.
    QVERIFY(UpdateChecker::isVersionNewer(QStringLiteral("v5.10"), QStringLiteral("v5.9")));
}

void TestUpdateChecker::a_suffix_marks_a_pre_release()
{
    QVERIFY(UpdateChecker::isPreRelease(
        QStringLiteral("v5.5-unstable.20260824.107.ac4bf63")));
    QVERIFY(!UpdateChecker::isPreRelease(QStringLiteral("v5.5")));
    QVERIFY(!UpdateChecker::isPreRelease(QStringLiteral("5.4.2")));
}

void TestUpdateChecker::stable_supersedes_the_pre_release_of_the_same_number()
{
    const QString unstable = QStringLiteral("v5.5-unstable.20260824.107.ac4bf63");

    QVERIFY2(UpdateChecker::isVersionNewer(QStringLiteral("v5.5"), unstable),
             "an unstable build must be offered the stable of the same number");
    QVERIFY2(!UpdateChecker::isVersionNewer(unstable, QStringLiteral("v5.5")),
             "a stable install must never be offered a pre-release");
}

void TestUpdateChecker::two_pre_releases_order_by_build_ordinal()
{
    const QString older = QStringLiteral("v5.5-unstable.20260824.107.ac4bf63");
    const QString newer = QStringLiteral("v5.5-unstable.20260824.108.deadbee");
    const QString nextDay = QStringLiteral("v5.5-unstable.20260825.3.cafe123");

    QVERIFY(UpdateChecker::isVersionNewer(newer, older));
    QVERIFY(!UpdateChecker::isVersionNewer(older, newer));
    QVERIFY(!UpdateChecker::isVersionNewer(older, older));

    // A later date wins even though its run number is smaller.
    QVERIFY(UpdateChecker::isVersionNewer(nextDay, newer));
}

void TestUpdateChecker::numbers_decide_before_the_suffix()
{
    QVERIFY(UpdateChecker::isVersionNewer(
        QStringLiteral("v5.6-unstable.20260901.1.abc"), QStringLiteral("v5.5")));
    QVERIFY(!UpdateChecker::isVersionNewer(
        QStringLiteral("v5.4-unstable.20260901.1.abc"), QStringLiteral("v5.5")));
}

void TestUpdateChecker::a_stable_install_keeps_the_answers_it_had()
{
    // Regression guard for the users who matter most: someone on a released
    // stable must get exactly the verdict the previous implementation gave.
    // Every pair below was checked against it.
    const QStringList stables{ QStringLiteral("4.16"),  QStringLiteral("5.0"),
                               QStringLiteral("5.0.1"), QStringLiteral("5.4"),
                               QStringLiteral("5.4.2"), QStringLiteral("5.4.3"),
                               QStringLiteral("5.5"),   QStringLiteral("5.5.0"),
                               QStringLiteral("5.6"),   QStringLiteral("5.9"),
                               QStringLiteral("5.10"),  QStringLiteral("6.0") };

    auto numeric = [](const QString &t) {
        QList<int> parts;
        for (const QString &p : t.split(QLatin1Char('.')))
            parts << p.toInt();
        return parts;
    };
    auto expected = [&](const QString &a, const QString &b) {
        const QList<int> l = numeric(a), c = numeric(b);
        for (int i = 0; i < qMax(l.size(), c.size()); ++i) {
            const int lv = i < l.size() ? l.at(i) : 0;
            const int cv = i < c.size() ? c.at(i) : 0;
            if (lv != cv)
                return lv > cv;
        }
        return false;
    };

    for (const QString &a : stables) {
        for (const QString &b : stables) {
            for (const QString &pa : { QString(), QStringLiteral("v") }) {
                for (const QString &pb : { QString(), QStringLiteral("v") }) {
                    QVERIFY2(UpdateChecker::isVersionNewer(pa + a, pb + b) == expected(a, b),
                             qPrintable(pa + a + " vs " + pb + b));
                }
            }
        }
    }
}

void TestUpdateChecker::install_popup_comes_back_once_a_day_data()
{
    QTest::addColumn<qint64>("secondsSincePrompt");
    QTest::addColumn<bool>("due");
    QTest::newRow("never-prompted") << qint64(-1) << true;
    QTest::newRow("a-minute-ago") << qint64(60) << false;
    QTest::newRow("almost-a-day-ago") << qint64(24 * 3600 - 1) << false;
    QTest::newRow("a-day-ago") << qint64(24 * 3600) << true;
    QTest::newRow("days-ago") << qint64(3 * 24 * 3600) << true;
    QTest::newRow("clock-set-back") << qint64(-3600) << true;
}

void TestUpdateChecker::install_popup_comes_back_once_a_day()
{
    QFETCH(qint64, secondsSincePrompt);
    QFETCH(bool, due);
    const qint64 now = 1790240360;
    // -1 stands for the key missing from ngPost_gui.ini, which reads as 0.
    const qint64 last = secondsSincePrompt == -1 ? 0 : now - secondsSincePrompt;
    QCOMPARE(UpdateChecker::isPromptDue(last, now), due);
}

void TestUpdateChecker::release_notes_titles_become_headings()
{
    // The shape the release workflow publishes: Markdown around release_notes.txt.
    const QString body = QStringLiteral("## Detailed release notes\r\n\r\n"
                                        "Intro.\r\n\r\n"
                                        "=====================\r\n"
                                        "1. FUNCTIONAL CHANGES\r\n"
                                        "=====================\r\n\r\n"
                                        "--- Bug Fixes (Corrections) ---\r\n\r\n"
                                        "- Item:\r\n"
                                        "  * detail\r\n\r\n"
                                        "=====================\r\n"
                                        "Notes de version :\r\n");
    QCOMPARE(UpdateChecker::releaseNotesMarkdown(body).split(QLatin1Char('\n')),
             QStringList({ "## Detailed release notes",
                           "",
                           "Intro.",
                           "",
                           "",
                           "### 1. FUNCTIONAL CHANGES",
                           "",
                           "",
                           "",
                           "#### Bug Fixes (Corrections)",
                           "",
                           "",
                           "- Item:",
                           "  * detail",
                           "",
                           "",
                           "### Notes de version :",
                           "",
                           "" })); // the blank after the title, then the final line break
}

void TestUpdateChecker::release_notes_code_blocks_stay_verbatim()
{
    const QString body = QStringLiteral("```text\n=====\nTITLE\n=====\n--- x ---\n```\n"
                                        "--- After ---");
    QCOMPARE(UpdateChecker::releaseNotesMarkdown(body),
             QStringLiteral("```text\n=====\nTITLE\n=====\n--- x ---\n```\n"
                            "\n#### After\n"));
}

void TestUpdateChecker::release_notes_leave_the_title_and_hashes_to_github()
{
    const QString body = QStringLiteral("# Release v1.1\n## Commits since v1\n\n- fix (abc)\n"
                                        "## SHA-256 integrity checks\n\nPackages...\n\n"
                                        "```text\n## not a heading  ngPost.tar.gz\n```\n"
                                        "## After\n\nkept");
    QCOMPARE(UpdateChecker::releaseNotesMarkdown(body),
             QStringLiteral("## Commits since v1\n\n- fix (abc)\n## After\n\nkept"));
}

// Run the real C++ download / Python preparation / detached handoff in a
// disposable installation. Only the HTTP transport is substituted; trusted
// production URLs, payload limits, resources and installer processes are real.
int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (app.arguments().contains(QStringLiteral("--update-handoff"))) {
        FakeUpdateNetwork network;
        QFile scenario(qEnvironmentVariable("NGPOST_UPDATE_SCENARIO"));
        if (!scenario.open(QIODevice::ReadOnly))
            return 2;
        const auto object = QJsonDocument::fromJson(scenario.readAll()).object();
        for (auto it = object.begin(); it != object.end(); ++it) {
            QFile payload(it.value().toString());
            if (!payload.open(QIODevice::ReadOnly))
                return 3;
            network.responses.insert(it.key(), payload.readAll());
        }
        UpdateChecker checker(&network);
        QObject::connect(&checker,
                         &UpdateChecker::newVersionAvailable,
                         &checker,
                         &UpdateChecker::startDownloadAndInstall);
        QObject::connect(&checker,
                         &UpdateChecker::downloadFailed,
                         &app,
                         [&app](const QString &error) {
            qWarning().noquote() << error;
            app.exit(4);
        });
        QTimer::singleShot(30000, &app, [&app] { app.exit(5); });
        checker.checkLatestRelease();
        return app.exec();
    }
    TestUpdateChecker tests;
    return QTest::qExec(&tests, argc, argv);
}
#include "tst_UpdateChecker.moc"
