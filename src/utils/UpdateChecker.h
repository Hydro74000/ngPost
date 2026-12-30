/*
 * Copyright (c) 2020 Matthieu Bruel <Matthieu.Bruel@gmail.com>
 * Copyright (c) 2024-2026 Hydro74000 <acymap@gmail.com>
 * Licensed under the GNU General Public License v3.0
 */

#ifndef UPDATECHECKER_H
#define UPDATECHECKER_H

#include <QObject>
#include <QString>
#include <QUrl>
#include <QPointer>
#include <QTemporaryDir>
#include <QFile>
#include <memory>
#include <functional>
#include <optional>
#include <QStringList>

class QNetworkAccessManager;
class QNetworkReply;
class QProcess;
class QJsonObject;
class QJsonDocument;

class UpdateChecker : public QObject
{
    Q_OBJECT
public:
    //! Where updates come from: the releases of master, the builds of devel, or
    //! those of devel-preview, which show what is ahead of devel. The two last
    //! also get the stable releases that supersede them.
    enum class Channel {
        Stable,
        Unstable,
        Preview
    };
    //! What a release is to the running build. A build never goes back to an
    //! older one by itself: only a channel its user chose may lead there.
    enum class Offer {
        None,
        Update,
        ChannelSwitch
    };
    //! Why a check that went through offers nothing.
    enum class NoOffer {
        UpToDate,
        NothingPublished, //!< the chosen channel has no release yet
        HistoryTooNew     //!< the release could not open this version's history
    };

    explicit UpdateChecker(QNetworkAccessManager *netMgr, QObject *parent = nullptr);
    ~UpdateChecker() override;

    void checkLatestRelease();

    //! The chosen channel, else the one this build came from.
    Channel channel() const { return _chosenChannel.value_or(channelOf(buildTag())); }
    bool isChannelChosen() const { return _chosenChannel.has_value(); }
    //! None: back to the channel of this build. Forgets what the previous
    //! channel was asked or offered.
    void chooseChannel(std::optional<Channel> chosen);
    //! The channel that publishes such a tag. Any pre-release that does not say
    //! "preview" is an unstable one, as it was before there were two kinds.
    static Channel channelOf(const QString &tag);
    //! UPDATE_CHANNEL: stable, unstable or preview.
    static QString channelName(Channel channel);
    static std::optional<Channel> channelFromName(const QString &name);
    static Offer offerFor(const QString &tag, const QString &current, Channel channel);
    //! The newest history schema a release reads, from its notes; without the
    //! line, from its number: 5.8 was the first to read the current one.
    static int historyFormat(const QString &tag, const QString &notes);
    //! True when \a tag carries a smaller version number than \a current.
    static bool isOlderVersion(const QString &tag, const QString &current);

    static bool isAppImage();
    static QString installationDirectory();
    static bool isReplaceableInstallation(const QString &directory);
    bool canInstallAutomatically() const;
    static bool isTrustedDownloadUrl(const QUrl &url);

    //! The install popup interrupts, so it comes back once a day at most; in
    //! between, the status-bar link keeps the update visible. A last prompt in
    //! the future (the clock was set back) never silences it.
    static bool isPromptDue(qint64 lastPromptEpoch, qint64 nowEpoch);

    //! A release body as Markdown fit for display. Its release notes are
    //! release_notes.txt, plain text: "=====" banners around section titles and
    //! "--- Title ---" subsections, which Markdown would render as stray "="
    //! runs and titles lost in the text. Both become headings. The leading
    //! title and the SHA-256 section are left to the release page.
    static QString releaseNotesMarkdown(const QString &body);

    //! True when \a candidate supersedes \a current, both given as release
    //! tags. Numbers first; on a tie a stable release beats a pre-release of
    //! the same number ("v5.5" over "v5.5-unstable.20260824.107.abc"), and two
    //! pre-releases of one number are ordered by their build ordinal. Without
    //! that last part a build could never be offered the stable it leads to,
    //! since both read 5.5.
    static bool isVersionNewer(const QString &candidate, const QString &current);

    //! A tag carrying a pre-release suffix, i.e. anything after the numbers.
    static bool isPreRelease(const QString &tag);

    //! The release this binary was built as. The full tag when the release
    //! workflow provided one, the plain version otherwise (a local build).
    static QString buildTag();

    static QString stripVersionPrefix(const QString &tag);

    QString latestTag()      const { return _latestTag; }
    QString releaseNotes()   const { return _releaseNotes; }
    QUrl    releasePageUrl() const { return _releasePageUrl; }

signals:
    void newVersionAvailable(const QString &tag, const QString &notes, const QUrl &releasePage);
    void downloadProgress(qint64 received, qint64 total);
    void downloadFailed(const QString &msg);
    void installStarting();
    //! The release check did not complete (network, oversized or invalid reply).
    void checkFailed(const QString &reason);
    //! The check went through and offers nothing; \a tag names the refused
    //! release of HistoryTooNew.
    void nothingOffered(UpdateChecker::NoOffer reason, const QString &tag);
    //! Another channel: what was offered so far no longer is.
    void channelChanged();

public slots:
    void startDownloadAndInstall();
    void cancelDownload();

private:
#ifdef NGPOST_TESTING
    friend class TestUpdateChecker;

public:
    void setNetworkForTest(QNetworkAccessManager *network) { _netMgr = network; }

private:
#endif
    //! Among the \a published tags, the ones \a channel may offer to
    //! \a current, newest first.
    static QStringList offeredTags(const QStringList &published,
                                   const QString &current,
                                   Channel channel);
    using ReplyHandler = std::function<void(const QJsonDocument &)>;
    //! A bounded GitHub API request. \a missing, when given, takes a 404.
    void _request(const QUrl &url,
                  const ReplyHandler &done,
                  const std::function<void()> &missing = {});
    void _takeReply(QNetworkReply *reply,
                    const ReplyHandler &done,
                    const std::function<void()> &missing);
    void _takeTags(const QJsonDocument &document);
    //! Asks for the next release of _candidates, a tag whose release is gone
    //! leaving its place to the one before it.
    void _requestCandidate();
    //! Forgets the check under way, without a word.
    void _dropCheck();
    //! False when \a release is not one to offer.
    bool _offerRelease(const QJsonObject &release);
    QString assetNameForCurrentOS(const QString &tag) const;
    void downloadFile(const QUrl &url,
                      const QString &name,
                      qint64 cap,
                      const std::function<void()> &done);
    void _drainDownload(QNetworkReply *reply, qint64 cap, qint64 *written, QString *error);
    void _completeDownload(QNetworkReply *reply,
                           const QString &name,
                           qint64 written,
                           qint64 cap,
                           const QString &error,
                           const std::function<void()> &done);
    void prepareInstall();
    void failDownload(const QString &message);
    void _failCheck(const QString &reason);

    //! Drops the "cancelled" marker the detached installer polls for. False
    //! when it could not be written, which is the only case where a cancelled
    //! update can still install itself; a warning names the path either way.
    //! True when nothing is staged -- there is then nothing to call off.
    bool _markCancelledForInstaller();

    static const QString sReleaseApiUrl;
    static const QString sReleaseByTagApiUrl;
    static const QString sTagsApiUrl;
    static const QString sRepoOwner;
    static const QString sRepoName;
    static constexpr qint64 sPromptIntervalSeconds = qint64(24) * 3600;
    //! Bound on a release check reply. A release weighs ~70 KB of JSON, its
    //! notes and assets; 1 MB no longer held a list of 20 and every unstable
    //! build stopped seeing its successors, silently. The list is gone, the
    //! room stays.
    //! Tags whose release may be missing before a check gives up.
    static constexpr int sMaxCandidates = 5;
    static constexpr qint64 sMaxReleaseInfoBytes = qint64(8) * 1024 * 1024;

    QNetworkAccessManager *_netMgr;
    QPointer<QNetworkReply> _reply; //!< the check under way
    std::optional<Channel> _chosenChannel;
    QStringList _candidates;
    QPointer<QNetworkReply> _downloadReply;
    QPointer<QProcess> _installer;
    std::unique_ptr<QTemporaryDir> _work;
    std::unique_ptr<QFile> _downloadFile;
    QString _installDir, _python;
    bool _busy = false;
    bool _cancelled = false;
    bool _handoff = false;
    //! A detached installer has been started and is polling the work folder.
    //! Until then a failed "cancelled" marker costs nothing; after it, that
    //! marker is the only thing standing between a cancellation and an install.
    bool _detached = false;
    //! Set by the destructor so nothing emits from a half-destroyed object.
    bool _destructing = false;
    quint64 _generation = 0;

    QString _latestTag;
    QString _releaseNotes;
    QUrl    _assetUrl;
    QUrl    _releasePageUrl;
    QString _assetFileName;
    qint64  _assetSize;
};

#endif // UPDATECHECKER_H
