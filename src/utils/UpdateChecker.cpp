/*
 * Copyright (c) 2020 Matthieu Bruel <Matthieu.Bruel@gmail.com>
 * Copyright (c) 2024-2026 Hydro74000 <acymap@gmail.com>
 * Licensed under the GNU General Public License v3.0
 */

#include "UpdateChecker.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QStandardPaths>
#include <QTimer>
#include <QRegularExpression>

#include <algorithm>

#include "NgPost.h"
#include "history/PostHistoryStore.h"

const QString UpdateChecker::sRepoOwner     = "Hydro74000";
const QString UpdateChecker::sRepoName      = "ngPost";
const QString UpdateChecker::sReleaseApiUrl =
        QStringLiteral("https://api.github.com/repos/%1/%2/releases/latest")
        .arg(UpdateChecker::sRepoOwner, UpdateChecker::sRepoName);
const QString UpdateChecker::sReleaseByTagApiUrl =
    QStringLiteral("https://api.github.com/repos/%1/%2/releases/tags/")
        .arg(UpdateChecker::sRepoOwner, UpdateChecker::sRepoName);
//! Every version tag in one light reply. The list of releases carries their
//! notes: a page of it is heavy, and could hold only the other channel's.
const QString UpdateChecker::sTagsApiUrl =
    QStringLiteral("https://api.github.com/repos/%1/%2/git/matching-refs/tags/v")
        .arg(UpdateChecker::sRepoOwner, UpdateChecker::sRepoName);

UpdateChecker::UpdateChecker(QNetworkAccessManager *netMgr, QObject *parent)
    : QObject(parent)
    , _netMgr(netMgr)
    , _assetSize(0)
{}

bool UpdateChecker::isAppImage()
{
    return qEnvironmentVariableIsSet("APPIMAGE") || qEnvironmentVariableIsSet("APPDIR");
}

QString UpdateChecker::installationDirectory()
{
    QDir directory(QCoreApplication::applicationDirPath());
#ifdef Q_OS_MACOS
    if (directory.dirName() == QLatin1String("MacOS")) {
        directory.cdUp();
        if (directory.dirName() == QLatin1String("Contents"))
            directory.cdUp();
    }
#endif
    return directory.absolutePath();
}

bool UpdateChecker::isReplaceableInstallation(const QString &directory)
{
    const QFileInfo info(directory);
    const QString path = info.canonicalFilePath();
    const QFileInfo marker(directory + QStringLiteral("/.ngpost-installation"));
    // The legacy updater overlaid ZIP/TAR contents even on source builds.
    // Such a build can carry a copied marker without being a disposable package.
    const QStringList buildFiles{ QStringLiteral("ngPost.pro"),
                                  QStringLiteral("ngPost_core.pri"),
                                  QStringLiteral("Makefile"),
                                  QStringLiteral(".git") };
    for (const auto &name : buildFiles)
        if (QFileInfo::exists(directory + QLatin1Char('/') + name))
            return false;
    // Inno Setup owns its uninstall database and optional components. A ZIP
    // directory swap would discard both; keep these installs on Setup.
    return !info.isSymLink() && !path.isEmpty() && marker.isFile() && !marker.isSymLink()
        && !QDir(path).isRoot() && path != QFileInfo(QDir::homePath()).canonicalFilePath()
        && path != QLatin1String("/usr/bin") && path != QLatin1String("/usr/local/bin")
        && QFileInfo(info.absolutePath()).isWritable()
        && QDir(directory).entryList({ QStringLiteral("unins*.exe") }, QDir::Files).isEmpty();
}

bool UpdateChecker::canInstallAutomatically() const
{
#if defined(Q_PROCESSOR_X86_64) || defined(Q_OS_MACOS)
    return !isAppImage() && isReplaceableInstallation(installationDirectory())
        && isTrustedDownloadUrl(_assetUrl) && _assetSize > 0 && _assetSize <= 1024LL * 1024 * 1024
        && (!QStandardPaths::findExecutable(QStringLiteral("python3")).isEmpty()
            || !QStandardPaths::findExecutable(QStringLiteral("python")).isEmpty());
#else
    return false; // Published Linux/Windows archives target x86_64 only.
#endif
}

QString UpdateChecker::stripVersionPrefix(const QString &tag)
{
    QString s = tag.trimmed();
    if (s.startsWith('v') || s.startsWith('V'))
        s = s.mid(1);
    return s;
}

namespace
{
//! Splits "5.5-unstable.20260824.107.abc" into "5.5" and
//! "unstable.20260824.107.abc". A tag without a '-' has no suffix.
void splitTag(const QString &tag, QString *numbers, QString *suffix)
{
    const int dash = tag.indexOf(QLatin1Char('-'));
    if (dash < 0)
    {
        *numbers = tag;
        suffix->clear();
        return;
    }
    *numbers = tag.left(dash);
    *suffix  = tag.mid(dash + 1);
}

//! Element-wise comparison of two dotted lists. Numeric elements compare as
//! numbers so 107 sorts after 99; anything else compares as text. Returns
//! -1, 0 or 1.
int compareDotted(const QString &a, const QString &b, bool numericOnly)
{
    const QStringList left  = a.split(QLatin1Char('.'), Qt::SkipEmptyParts);
    const QStringList right = b.split(QLatin1Char('.'), Qt::SkipEmptyParts);
    const int n = qMax(left.size(), right.size());
    for (int i = 0; i < n; ++i)
    {
        const QString l = i < left.size() ? left.at(i) : QString();
        const QString r = i < right.size() ? right.at(i) : QString();

        bool lok = false, rok = false;
        const int li = l.toInt(&lok);
        const int ri = r.toInt(&rok);
        if (numericOnly || (lok && rok))
        {
            // A missing element counts as 0, which is what makes 5.5 and
            // 5.5.0 the same release.
            const int lv = lok ? li : 0;
            const int rv = rok ? ri : 0;
            if (lv != rv)
                return lv < rv ? -1 : 1;
            continue;
        }
        if (l != r)
            return l < r ? -1 : 1;
    }
    return 0;
}
} // namespace

bool UpdateChecker::isPromptDue(qint64 lastPromptEpoch, qint64 nowEpoch)
{
    return lastPromptEpoch <= 0 || lastPromptEpoch > nowEpoch
        || nowEpoch - lastPromptEpoch >= sPromptIntervalSeconds;
}

QString UpdateChecker::releaseNotesMarkdown(const QString &body)
{
    static const QRegularExpression banner(QStringLiteral("^={5,}\\s*$"));
    static const QRegularExpression section(QStringLiteral("^-{3}\\s+(.+?)\\s+-{3}\\s*$"));
    static const QRegularExpression heading(QStringLiteral("^#{1,2}\\s"));
    const QStringList lines = QString(body)
                                  .replace(QStringLiteral("\r\n"), QStringLiteral("\n"))
                                  .split(QLatin1Char('\n'));
    QStringList markdown;
    bool code = false, hashes = false;
    for (int i = 0; i < lines.size(); ++i) {
        const QString &line = lines.at(i);
        const bool fence = line.startsWith(QStringLiteral("```"));
        // The installer checks the SHA-256 section itself, and its long hash
        // lines would scroll the pane sideways: that one stays on GitHub.
        if (!code && heading.match(line).hasMatch())
            hashes = line.startsWith(QStringLiteral("## SHA-256"));
        if (fence || code) {
            code ^= fence;
            if (!hashes)
                markdown << line;
        } else if (hashes || (i == 0 && line.startsWith(QStringLiteral("# ")))) {
            continue; // the release title: the popup's header already names it
        } else if (banner.match(line).hasMatch()) {
            // A title under a banner, closed by a second one or not.
            const QString title = i + 1 < lines.size() ? lines.at(i + 1).trimmed() : QString();
            if (!title.isEmpty() && !banner.match(title).hasMatch()) {
                markdown << QString() << QStringLiteral("### ") + title << QString();
                i += i + 2 < lines.size() && banner.match(lines.at(i + 2)).hasMatch() ? 2 : 1;
            }
        } else if (const auto match = section.match(line); match.hasMatch()) {
            markdown << QString() << QStringLiteral("#### ") + match.captured(1) << QString();
        } else {
            markdown << line;
        }
    }
    return markdown.join(QLatin1Char('\n'));
}

bool UpdateChecker::isPreRelease(const QString &tag)
{
    return stripVersionPrefix(tag).contains(QLatin1Char('-'));
}

QString UpdateChecker::buildTag()
{
#ifdef NGPOST_BUILD_TAG
    return QStringLiteral(NGPOST_BUILD_TAG);
#else
    return NgPost::sVersion;
#endif
}

bool UpdateChecker::isVersionNewer(const QString &candidate, const QString &current)
{
    QString candidateNumbers, candidateSuffix, currentNumbers, currentSuffix;
    splitTag(stripVersionPrefix(candidate), &candidateNumbers, &candidateSuffix);
    splitTag(stripVersionPrefix(current), &currentNumbers, &currentSuffix);

    const int byNumber = compareDotted(candidateNumbers, currentNumbers, true);
    if (byNumber != 0)
        return byNumber > 0;

    // Same numbers. Semver's rule: the stable release supersedes any
    // pre-release that led to it, and never the other way round.
    if (candidateSuffix.isEmpty() != currentSuffix.isEmpty())
        return currentSuffix.isEmpty() ? false : true;

    // Two pre-releases of the same number, or two identical stables. The
    // ordinal the release workflow builds -- date, run number -- orders them.
    return compareDotted(candidateSuffix, currentSuffix, false) > 0;
}

UpdateChecker::Channel UpdateChecker::channelOf(const QString &tag)
{
    QString numbers, suffix;
    splitTag(stripVersionPrefix(tag), &numbers, &suffix);
    if (suffix.isEmpty())
        return Channel::Stable;
    // "preview_": the builds older than the channels, which offer any
    // pre-release of a higher number, do not read a tag with an underscore.
    static const QRegularExpression preview(QStringLiteral("^preview(?:[._]|$)"));
    return preview.match(suffix).hasMatch() ? Channel::Preview : Channel::Unstable;
}

QString UpdateChecker::channelName(Channel channel)
{
    switch (channel) {
    case Channel::Unstable: return QStringLiteral("unstable");
    case Channel::Preview: return QStringLiteral("preview");
    case Channel::Stable: break;
    }
    return QStringLiteral("stable");
}

std::optional<UpdateChecker::Channel> UpdateChecker::channelFromName(const QString &name)
{
    const QString wanted = name.trimmed().toLower();
    for (const Channel channel : { Channel::Stable, Channel::Unstable, Channel::Preview })
        if (wanted == channelName(channel))
            return channel;
    return std::nullopt;
}

bool UpdateChecker::isOlderVersion(const QString &tag, const QString &current)
{
    QString numbers, currentNumbers, suffix;
    splitTag(stripVersionPrefix(tag), &numbers, &suffix);
    splitTag(stripVersionPrefix(current), &currentNumbers, &suffix);
    return compareDotted(numbers, currentNumbers, true) < 0;
}

UpdateChecker::Offer UpdateChecker::offerFor(const QString &tag,
                                             const QString &current,
                                             Channel channel)
{
    const Channel published = channelOf(tag), running = channelOf(current);
    if (published != channel && published != Channel::Stable)
        return Offer::None;
    if (stripVersionPrefix(tag) == stripVersionPrefix(current))
        return Offer::None;
    // The build ordinals of two channels say nothing about each other: between
    // an unstable and a preview, only the choice of the user decides.
    if ((published == running || published == Channel::Stable) && isVersionNewer(tag, current))
        return Offer::Update;
    return channel == running ? Offer::None : Offer::ChannelSwitch;
}

int UpdateChecker::historyFormat(const QString &tag, const QString &notes)
{
    static const QRegularExpression line(QStringLiteral("^- History format: ([0-9]{1,6})\\s*$"),
                                         QRegularExpression::MultilineOption);
    if (const auto match = line.match(notes); match.hasMatch())
        return match.captured(1).toInt();
    return isOlderVersion(tag, QStringLiteral("5.8")) ? 5 : 6;
}

QStringList UpdateChecker::offeredTags(const QStringList &published,
                                       const QString &current,
                                       Channel channel)
{
    static const QRegularExpression validTag(
        QStringLiteral("^[vV]?[0-9]+(?:[.][0-9]+)+(?:-[A-Za-z0-9._-]+)?$"));
    QStringList tags;
    for (const QString &tag : published) {
        const Channel from = channelOf(tag);
        if (validTag.match(tag).hasMatch() && (from == channel || from == Channel::Stable))
            tags << tag;
    }
    std::sort(tags.begin(), tags.end(), &UpdateChecker::isVersionNewer);
    // Nothing under the running version: a stable release supersedes the builds
    // that led to it, even when a newer tag turns out to have no release.
    const auto running = std::find_if(tags.cbegin(), tags.cend(), [&current](const QString &tag) {
        return stripVersionPrefix(tag) == stripVersionPrefix(current);
    });
    tags.erase(running, tags.cend());
    tags.removeIf([&current, channel](const QString &tag) {
        return offerFor(tag, current, channel) == Offer::None;
    });
    return tags;
}

void UpdateChecker::chooseChannel(std::optional<Channel> chosen)
{
    const Channel previous = channel();
    _chosenChannel = chosen;
    const bool moved = channel() != previous;
    if (!moved || _busy)
        return;
    _dropCheck(); // asked for the previous channel: its answer means nothing now
    _latestTag.clear();
    _assetUrl.clear();
    _assetSize = 0;
    emit channelChanged();
}

void UpdateChecker::_dropCheck()
{
    _candidates.clear();
    if (!_reply)
        return;
    QNetworkReply *reply = _reply;
    _reply = nullptr;
    disconnect(reply, nullptr, this, nullptr);
    reply->abort();
    reply->deleteLater();
}

void UpdateChecker::checkLatestRelease()
{
    if (_reply || _busy)
        return;

    // The stable channel asks GitHub for "the latest release", which by
    // definition ignores pre-releases. The two others look for the newest tag
    // they may offer, then for its release.
    if (channel() != Channel::Stable) {
        _request(QUrl(sTagsApiUrl), [this](const QJsonDocument &tags) { _takeTags(tags); });
        return;
    }
    _request(QUrl(sReleaseApiUrl), [this](const QJsonDocument &document) {
        const QString tag = document.object().value("tag_name").toString();
        if (offeredTags({ tag }, buildTag(), channel()).isEmpty()
            || !_offerRelease(document.object()))
            emit nothingOffered(NoOffer::UpToDate, QString());
    });
}

void UpdateChecker::_takeTags(const QJsonDocument &document)
{
    QStringList published;
    const auto refs = document.array();
    for (const auto &ref : refs)
        published << ref.toObject().value("ref").toString().section(QLatin1Char('/'), 2);
    _candidates = offeredTags(published, buildTag(), channel()).mid(0, sMaxCandidates);
    const bool ownRelease = std::any_of(published.cbegin(),
                                        published.cend(),
                                        [this](const auto &tag) {
        return channelOf(tag) == channel();
    });
    // A channel nobody published on yet: the stable releases older than this
    // build are no reason to go back.
    if (!ownRelease)
        _candidates.removeIf([](const QString &tag) { return !isVersionNewer(tag, buildTag()); });
    if (_candidates.isEmpty())
        emit nothingOffered(ownRelease ? NoOffer::UpToDate : NoOffer::NothingPublished, QString());
    else
        _requestCandidate();
}

void UpdateChecker::_requestCandidate()
{
    if (_candidates.isEmpty()) {
        emit nothingOffered(NoOffer::UpToDate, QString());
        return;
    }
    const QString tag = _candidates.takeFirst();
    _request(QUrl(sReleaseByTagApiUrl + tag), [this, tag](const QJsonDocument &document) {
        const QJsonObject release = document.object();
        if (release.value("tag_name").toString() != tag || !_offerRelease(release))
            _requestCandidate();
    }, [this] { _requestCandidate(); });
}

void UpdateChecker::_request(const QUrl &url,
                             const ReplyHandler &done,
                             const std::function<void()> &missing)
{
    QNetworkRequest req(url);
    req.setRawHeader("User-Agent", "ngPost C++ app");
    req.setRawHeader("Accept",     "application/vnd.github+json");
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::SameOriginRedirectPolicy);
    req.setTransferTimeout(30000);

    QNetworkReply *reply = _netMgr->get(req);
    _reply = reply;
    reply->setReadBufferSize(65536);
    connect(reply, &QIODevice::readyRead, this, [reply] {
        QByteArray body = reply->property("boundedBody").toByteArray();
        const QByteArray chunk = reply->read(65536);
        if (body.size() + chunk.size() > sMaxReleaseInfoBytes) {
            reply->setProperty("oversized", true);
            reply->abort();
            return;
        }
        body += chunk;
        reply->setProperty("boundedBody", body);
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, done, missing] {
        _takeReply(reply, done, missing);
    });
}

void UpdateChecker::_takeReply(QNetworkReply *reply,
                               const ReplyHandler &done,
                               const std::function<void()> &missing)
{
    reply->deleteLater();
    if (_reply != reply)
        return;
    _reply = nullptr;

    const QByteArray body = reply->property("boundedBody").toByteArray() + reply->readAll();
    if (reply->property("oversized").toBool() || body.size() > sMaxReleaseInfoBytes) {
        _failCheck(QStringLiteral("reply over %1 bytes").arg(sMaxReleaseInfoBytes));
        return;
    }
    if (missing && reply->error() == QNetworkReply::ContentNotFoundError) {
        missing();
        return;
    }
    if (reply->error() != QNetworkReply::NoError) {
        _failCheck(reply->errorString());
        return;
    }
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(body, &err);
    if (err.error != QJsonParseError::NoError || (!doc.isObject() && !doc.isArray()))
    {
        _failCheck(QStringLiteral("invalid JSON from GitHub: %1").arg(err.errorString()));
        return;
    }
    done(doc);
}

bool UpdateChecker::_offerRelease(const QJsonObject &root)
{
    const QString tag = root.value("tag_name").toString();
    // A tag without a suffix that GitHub calls a pre-release is no stable one.
    if (root.value("draft").toBool()
        || (root.value("prerelease").toBool() && channelOf(tag) == Channel::Stable))
        return false;
    // This version opens no history that asks for more than its own schema
    // (docs/history-schema-evolution.md): a release that reads as much opens it.
    if (historyFormat(tag, root.value("body").toString()) < PostHistoryStore::kSchemaVersion) {
        emit nothingOffered(NoOffer::HistoryTooNew, tag);
        return true;
    }
    _latestTag = tag;
    _releaseNotes     = root.value("body").toString();
    _releasePageUrl   = QUrl(root.value("html_url").toString());
    _assetUrl         = QUrl();
    _assetFileName.clear();
    _assetSize = 0;

    _releasePageUrl = QUrl(QStringLiteral("https://github.com/Hydro74000/ngPost/releases/tag/") + _latestTag);

    const QString wantedName = assetNameForCurrentOS(_latestTag);
    const QJsonArray assets  = root.value("assets").toArray();
    for (const auto &v : assets) {
        const QJsonObject a = v.toObject();
        if (a.value("name").toString() == wantedName)
        {
            _assetUrl      = QUrl(a.value("browser_download_url").toString());
            _assetFileName = wantedName;
            _assetSize     = static_cast<qint64>(a.value("size").toDouble());
            break;
        }
    }

    // Defence in depth: only accept GitHub-hosted asset URLs.
    if (!isTrustedDownloadUrl(_assetUrl) || _assetUrl != QUrl(
            QStringLiteral("https://github.com/Hydro74000/ngPost/releases/download/")
            + _latestTag + QLatin1Char('/') + wantedName))
    {
        qDebug() << "[UpdateChecker] no usable asset for OS, falling back to release page";
        _assetUrl.clear();
    }

    emit newVersionAvailable(_latestTag, _releaseNotes, _releasePageUrl);
    return true;
}

//! qWarning, not qDebug: release builds define QT_NO_DEBUG_OUTPUT, and a check
//! that fails on every start must leave a trace somewhere.
void UpdateChecker::_failCheck(const QString &reason)
{
    qWarning().noquote() << QStringLiteral("[UpdateChecker] release check failed: %1").arg(reason);
    emit checkFailed(reason);
}

QString UpdateChecker::assetNameForCurrentOS(const QString &tag) const
{
#if defined(Q_OS_WIN)
    return QString("ngPost-%1-windows-x86_64.zip").arg(tag);
#elif defined(Q_OS_MACOS)
    return QString("ngPost-%1-macos.zip").arg(tag);
#else
    return QString("ngPost-%1-linux-x86_64.tar.gz").arg(tag);
#endif
}

bool UpdateChecker::isTrustedDownloadUrl(const QUrl &url)
{
    return url.isValid() && url.scheme() == QLatin1String("https")
        && url.userInfo().isEmpty() && url.port(443) == 443
        && (url.host() == QLatin1String("github.com")
            || url.host() == QLatin1String("release-assets.githubusercontent.com")
            || url.host() == QLatin1String("objects.githubusercontent.com"));
}

UpdateChecker::~UpdateChecker()
{
    // No signal may leave the object from here on: a slot reacting to one
    // would run against a half-destroyed UpdateChecker.
    _destructing = true;
    // The detached installer must survive application teardown after handoff.
    if (!_handoff) cancelDownload();
}

bool UpdateChecker::_markCancelledForInstaller()
{
    // The detached installer polls for this file and aborts when it appears
    // (install_update.py, "cancelled"). It is the ONLY channel we have once
    // startDetached() has returned, so a silent failure here means a cancelled
    // update installs itself anyway -- after ngPost has already exited.
    if (!_work)
        return true; // nothing staged, nothing to call off

    QString const path = _work->filePath(QStringLiteral("cancelled"));
    QFile         cancelled(path);
    if (cancelled.open(QIODevice::WriteOnly)) {
        cancelled.close();
        return true;
    }

    // qWarning, not qDebug: release builds define QT_NO_DEBUG_OUTPUT, and this
    // is the one trace left when the GUI is already gone.
    qWarning().noquote() << QStringLiteral(
                                "[UpdateChecker] could not write '%1' (%2); a detached update "
                                "installer cannot be called off")
                                .arg(path, cancelled.errorString());
    return false;
}

void UpdateChecker::cancelDownload()
{
    ++_generation;
    _cancelled = true;
    bool const calledOff = _markCancelledForInstaller();
    if (_downloadReply) {
        auto reply = _downloadReply.data();
        _downloadReply = nullptr;
        disconnect(reply, nullptr, this, nullptr);
        reply->abort();
        reply->deleteLater();
    }
    _downloadFile.reset();
    if (_installer) {
        auto process = _installer.data();
        _installer = nullptr;
        disconnect(process, nullptr, this, nullptr);
        process->kill();
        process->waitForFinished(3000);
        process->deleteLater();
    }
    _busy = false;

    // Killing our own child says nothing about the detached installer: once
    // _detached is set, that process owns the install directory and only the
    // marker stops it. Telling the user the cancellation did not take is the
    // whole point -- silently returning would leave them believing it did.
    if (!calledOff && _detached && !_destructing)
        emit downloadFailed(tr("Could not cancel the update: ngPost failed to signal the installer "
                               "already running, and it may replace this installation. Check the "
                               "version after the next start."));
}

void UpdateChecker::failDownload(const QString &message)
{
    // Invalidate detached-readiness timers before a retry can create new work.
    ++_generation;
    bool const calledOff = _markCancelledForInstaller();
    _busy = false;
    _downloadFile.reset();
    if (_cancelled)
        return;

    QString reported = message;
    if (!calledOff && _detached) {
        reported += QLatin1Char(' ')
                  + tr("The installer already running could not be stopped either, and it may "
                       "replace this installation.");
    }
    emit downloadFailed(reported);
}

void UpdateChecker::startDownloadAndInstall()
{
    if (_busy || isAppImage()) return;
    // The accepted offer stays as it is until its installation ends.
    _dropCheck();
    ++_generation;
    _cancelled = false;
    // A previous attempt that reached startDetached() and then failed its
    // readiness wait leaves _detached set. Carrying that into a retry makes a
    // failed marker write claim an installer is running when none is, which
    // turns a warning the user must trust into one they learn to ignore.
    _detached = false;
    if (!isTrustedDownloadUrl(_assetUrl) || _assetSize <= 0 || _assetSize > 1024LL * 1024 * 1024) {
        failDownload(tr("No bounded, trusted update asset is available."));
        return;
    }
    _python = QStandardPaths::findExecutable(QStringLiteral("python3"));
    if (_python.isEmpty()) _python = QStandardPaths::findExecutable(QStringLiteral("python"));
    if (_python.isEmpty()) {
        failDownload(tr("Automatic updates require Python 3.9+. Install this release manually after checking its published SHA-256 hash."));
        return;
    }
    _installDir = installationDirectory();
    if (!QFileInfo::exists(_installDir + QStringLiteral("/.ngpost-installation"))) {
        failDownload(tr("This installation has no package ownership marker. Install a package manually after checking its SHA-256 hash before enabling automatic replacement."));
        return;
    }
    // Stage on the same filesystem. Replacing /usr/bin or another shared
    // directory is never an allowed updater operation.
    if (!canInstallAutomatically()) {
        failDownload(tr("This installation cannot be replaced safely; use its package installer."));
        return;
    }
    _work.reset(new QTemporaryDir(QFileInfo(_installDir).absolutePath() + QStringLiteral("/.ngpost-update-XXXXXX")));
    if (!_work->isValid() || !PathHelper::restrictToOwner(_work->path())) {
        failDownload(tr("Cannot create a private update directory."));
        return;
    }
    for (const QString &name : {QStringLiteral("install_update.py")}) {
        const QString target = _work->filePath(name);
        if (!QFile::copy(QStringLiteral(":/update/") + name, target)
            || !PathHelper::restrictToOwner(target)) {
            failDownload(tr("Cannot stage update verifier."));
            return;
        }
    }
    _busy = true;
    QUrl manifest = _assetUrl;
    manifest.setPath(_assetUrl.path().left(_assetUrl.path().lastIndexOf('/') + 1) + QStringLiteral("manifest.json"));
    manifest.setQuery(QString());
    downloadFile(manifest, QStringLiteral("manifest.json"), qint64(1024) * 1024, [this] {
        downloadFile(_assetUrl, QStringLiteral("archive"), _assetSize, [this] { prepareInstall(); });
    });
}

void UpdateChecker::downloadFile(const QUrl &url,
                                 const QString &name,
                                 qint64 cap,
                                 const std::function<void()> &done)
{
    if (_cancelled) return;
    _downloadFile.reset(new QFile(_work->filePath(name)));
    if (!_downloadFile->open(QIODevice::WriteOnly | QIODevice::NewOnly)
        || !PathHelper::restrictToOwner(_downloadFile->fileName())) {
        failDownload(tr("Cannot write update file."));
        return;
    }
    QNetworkRequest req(url);
    req.setTransferTimeout(30000);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::UserVerifiedRedirectPolicy);
    auto *reply = _netMgr->get(req);
    _downloadReply = reply;
    reply->setReadBufferSize(65536);
    connect(reply, &QNetworkReply::redirected, reply, [reply](const QUrl &redirect) {
        if (isTrustedDownloadUrl(redirect)) reply->redirectAllowed();
        else reply->abort();
    });
    auto written = std::make_shared<qint64>(0);
    auto error = std::make_shared<QString>();
    auto drain = [this, reply, cap, written, error] {
        _drainDownload(reply, cap, written.get(), error.get());
    };
    connect(reply, &QIODevice::readyRead, this, drain);
    connect(reply, &QNetworkReply::downloadProgress, this, &UpdateChecker::downloadProgress);
    connect(reply,
            &QNetworkReply::finished,
            this,
            [this, reply, drain, written, error, name, cap, done] {
        if (_downloadReply != reply) {
            reply->deleteLater();
            return;
        }
        drain();
        _downloadReply = nullptr;
        reply->deleteLater();
        _completeDownload(reply, name, *written, cap, *error, done);
    });
}

//! Moves what \a reply holds into the download file, \a cap bytes at most.
void UpdateChecker::_drainDownload(QNetworkReply *reply,
                                   qint64 cap,
                                   qint64 *written,
                                   QString *error)
{
    if (_downloadReply != reply || !_downloadFile)
        return;
    while (reply->bytesAvailable() && error->isEmpty() && !_cancelled) {
        const QByteArray data = reply->read(65536);
        if (data.isEmpty())
            break;
        if (*written + data.size() > cap || _downloadFile->write(data) != data.size()) {
            *error = tr("Update exceeds its size limit or could not be written.");
            reply->abort();
            return;
        }
        *written += data.size();
    }
}

//! Once \a reply has finished: keeps the file and calls \a done when it is
//! complete, fails the update otherwise. The archive must be exactly \a cap long.
void UpdateChecker::_completeDownload(QNetworkReply *reply,
                                      const QString &name,
                                      qint64 written,
                                      qint64 cap,
                                      const QString &error,
                                      const std::function<void()> &done)
{
    const bool ok = !_cancelled && error.isEmpty() && reply->error() == QNetworkReply::NoError
        && reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200
        && (name != QLatin1String("archive") || written == cap) && _downloadFile
        && _downloadFile->flush();
    _downloadFile.reset();
    if (!ok) {
        failDownload(error.isEmpty() ? tr("Update canceled, truncated or refused by the server.")
                                     : error);
        return;
    }
    done();
}

void UpdateChecker::prepareInstall()
{
    auto *process = new QProcess(this);
    _installer = process;
    QTimer::singleShot(120000, process, [process] {
        if (process->state() != QProcess::NotRunning) process->kill();
    });
    process->setProcessChannelMode(QProcess::MergedChannels);
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart && _installer == process) {
            _installer = nullptr;
            process->deleteLater();
            failDownload(tr("Cannot start update verifier."));
        }
    });
    connect(process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this,
            [this, process](int code, QProcess::ExitStatus status) {
        process->deleteLater();
        if (_installer != process) return;
        _installer = nullptr;
        if (_cancelled) return;
        if (status != QProcess::NormalExit || code != 0) {
            failDownload(tr("SHA-256, extraction or package validation failed: %1")
                         .arg(QString::fromUtf8(process->readAll()).left(2048)));
            return;
        }
        const QString work = _work->path();
        if (!QProcess::startDetached(_python, {QStringLiteral("-I"), _work->filePath(QStringLiteral("install_update.py")),
            QStringLiteral("commit"), work, QStringLiteral("--pid"), QString::number(QCoreApplication::applicationPid())})) {
            failDownload(tr("Cannot start update transaction."));
            return;
        }
        // From here the installer is out of our process tree: the "cancelled"
        // marker is the only way left to stop it.
        _detached = true;
        // Keep files alive until the detached installer acknowledges readiness.
        _work->setAutoRemove(false);
        auto *timer = new QTimer(this);
        auto elapsed = std::make_shared<int>(0);
        const quint64 generation = _generation;
        connect(timer, &QTimer::timeout, this, [this, timer, work, elapsed, generation] {
            if (_cancelled || generation != _generation) { timer->stop(); timer->deleteLater(); return; }
            if (QFileInfo::exists(work + QStringLiteral("/ready"))) {
                timer->stop(); timer->deleteLater();
                _handoff = true;
                emit installStarting();
                QCoreApplication::quit();
            } else if (++*elapsed > 100 || QFileInfo::exists(work + QStringLiteral("/error.txt"))) {
                timer->stop(); timer->deleteLater();
                failDownload(tr("Update installer did not become ready. Previous installation retained."));
            }
        });
        timer->start(100);
    });
    process->start(_python, {QStringLiteral("-I"), _work->filePath(QStringLiteral("install_update.py")),
        QStringLiteral("prepare"), _work->path(), QStringLiteral("--tag"), _latestTag,
        QStringLiteral("--asset"), _assetFileName, QStringLiteral("--install"), _installDir});
}
