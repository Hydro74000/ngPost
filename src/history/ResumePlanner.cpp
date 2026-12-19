// Copyright (C) 2024-2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Resume candidate classification.
//
//========================================================================

#include "history/ResumePlanner.h"

#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QXmlStreamReader>

namespace
{
QString passwordDeclaredInNzb(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return QString();

    QXmlStreamReader xml(&file);
    while (!xml.atEnd()) {
        xml.readNext();
        if (!xml.isStartElement())
            continue;
        if (xml.name() == QLatin1String("file"))
            break; // the head is over; do not scan a potentially huge NZB
        if (xml.name() == QLatin1String("meta")
            && xml.attributes().value(QLatin1String("type")) == QLatin1String("password"))
            return xml.readElementText();
    }
    return QString();
}
}

ResumePlanner::ResumePlanner(PostHistoryStore *store)
    : _store(store)
{
}

ResumePlanner::Decision ResumePlanner::check(qint64 postId, QString *error)
{
    Decision decision;
    decision.postId = postId;
    if (!_store) {
        if (error)
            *error = tr("history store is not available");
        decision.reason = tr("history store is not available");
        return decision;
    }

    PostHistoryStore::PostDetails details;
    if (!_store->loadPostDetails(postId, &details, error)) {
        decision.reason = error ? *error : tr("cannot load post");
        return decision;
    }
    // Left to the newer ngPost that marked it, or queued it with such a post.
    if (details.post.foreign) {
        decision.reason = tr("managed by a newer ngPost: update ngPost to resume it");
        return decision;
    }

    if (details.files.isEmpty()) {
        decision.state = ResumeState::NotResumable;
        // Said to have ended, or engaged its manifest, with files: it has none
        // left in the history.
        decision.reason = details.post.nbFiles > 0 || details.manifestEngaged
                || details.engagedFiles > 0
            ? tr("the history no longer holds every file of this post")
            : tr("posting never started; nothing to resume");
        return decision;
    }
    // As its admission to the queue checks it (lot C6.4): never a manifest
    // the history no longer holds whole.
    const auto intact = _store->manifestIntact(postId, error);
    if (!intact) {
        decision.reason = error ? *error : tr("cannot load post");
        return decision;
    }
    if (!*intact) {
        decision.state = ResumeState::NotResumable;
        decision.reason = tr("the history no longer holds every file of this post");
        return decision;
    }

    bool missingSource = false;
    for (const PostHistoryStore::FileSummary &file : details.files) {
        const QList<PostHistoryStore::ArticleSummary> articles = details.articlesByFile.value(file.id);
        // Only a file with articles still to send is read again (lot C5.10):
        // the same rule as buildJobPlan().
        bool remaining = file.totalArticles > articles.size();
        if (file.totalArticles > articles.size())
            decision.pendingArticles += file.totalArticles - articles.size();
        for (const PostHistoryStore::ArticleSummary &article : articles) {
            if (article.status == QStringLiteral("posted")) {
                ++decision.postedArticles;
                continue;
            }
            remaining = true;
            if (article.status == QStringLiteral("failed"))
                ++decision.failedArticles;
            else if (article.status == QStringLiteral("unknown"))
                ++decision.unknownArticles;
            else
                ++decision.pendingArticles;
        }
        if (!remaining)
            continue;
        if (file.originalPath.isEmpty())
            missingSource = true;
        else {
            QFileInfo fi(file.originalPath);
            if (!fi.exists() || fi.size() != file.sizeBytes
                || (file.mtimeEpoch && fi.lastModified().toSecsSinceEpoch() != file.mtimeEpoch))
                missingSource = true;
        }
    }

    const int remaining = decision.pendingArticles + decision.failedArticles + decision.unknownArticles;
    if (remaining == 0) {
        _decideFinalizationOnly(details, &decision, error);
    } else if (missingSource) {
        decision.state = ResumeState::NotResumable;
        decision.reason = tr("source files are missing or changed");
    } else if (details.articleSizeBytes <= 0) {
        decision.state = ResumeState::NotResumable;
        decision.reason = tr("the original article size is missing or inconsistent in history; "
                             "resuming with another size would corrupt the post");
    } else if (decision.postedArticles > 0) {
        decision.state = ResumeState::PartiallyResumable;
        decision.reason = tr("some articles are already posted");
    } else {
        decision.state = ResumeState::Resumable;
        decision.reason = tr("post can be resumed");
    }
    return decision;
}

void ResumePlanner::_decideFinalizationOnly(const PostHistoryStore::PostDetails &details,
                                            Decision *decision,
                                            QString *error)
{
    decision->state = ResumeState::NotResumable;
    decision->reason = tr("nothing remains to resume");
    // Its whole is attested by a count (the files its manifest was engaged
    // with, or the file count its post ended with): an engaged manifest whose
    // count an earlier build never wrote attests nothing (C6.5d), as the
    // queue's own guard says. Its geometry known, every article named by its
    // Message-ID.
    if ((details.engagedFiles <= 0 && details.post.nbFiles <= 0) || details.articleSizeBytes <= 0)
        return;
    for (auto it = details.articlesByFile.cbegin(); it != details.articlesByFile.cend(); ++it)
        for (const PostHistoryStore::ArticleSummary &article : it.value())
            if (article.msgId.isEmpty())
                return;
    const auto finalized = _store->hasFinalizedRun(details.post.id, error);
    if (!finalized) {
        decision->reason = error && !error->isEmpty() ? *error : tr("cannot load post");
        return;
    }
    if (*finalized) {
        decision->reason = tr("this post was already finalized");
        return;
    }
    decision->state = ResumeState::FinalizationOnly;
    decision->reason = tr("nothing remains to send: finalization only");
}

namespace
{
QStringList splitStoredGroups(const QString &groups)
{
    return groups.split(',', Qt::SkipEmptyParts);
}
} // namespace

ResumePlanner::JobPlan ResumePlanner::buildJobPlan(const PostHistoryStore::PostDetails &details)
{
    JobPlan plan;
    const int fileRows = static_cast<int>(details.files.size());
    const int originalTotalFiles = details.post.nbFiles > fileRows
        ? details.post.nbFiles
        : fileRows;
    const QStringList postGroups = splitStoredGroups(details.post.groups);

    for (const PostHistoryStore::FileSummary &file : details.files) {
        QSet<uint> postedParts;
        bool hasRemaining = false;
        const QList<PostHistoryStore::ArticleSummary> articles =
            details.articlesByFile.value(file.id);
        for (const PostHistoryStore::ArticleSummary &article : articles) {
            if (article.status == QStringLiteral("posted"))
                postedParts.insert(static_cast<uint>(article.part));
            else
                hasRemaining = true;
        }
        if (file.totalArticles > articles.size())
            hasRemaining = true;
        if (!hasRemaining) {
            const QString path = file.originalPath.isEmpty() ? file.postedName : file.originalPath;
            plan.completedFiles.insert(path, static_cast<uint>(articles.size()));
            continue;
        }

        PostingJobResumeFileState state;
        state.sizeBytes  = file.sizeBytes;
        state.mtimeEpoch = file.mtimeEpoch;

        QFileInfo source(file.originalPath);
        if (!state.matches(source)) {
            plan.unavailableSources << file.originalPath;
            continue;
        }

        state.historyFileId = file.id;
        state.ordinal = file.ordinal;
        state.totalFiles = originalTotalFiles;
        state.groups = splitStoredGroups(file.groups);
        if (state.groups.isEmpty())
            state.groups = postGroups;
        state.postedParts = postedParts;

        plan.files << source;
        plan.statesByPath.insert(source.absoluteFilePath(), state);
    }

    return plan;
}

PostingJobOptions ResumePlanner::jobOptions(PostingJobOptions base,
                                            const PostHistoryStore::PostDetails &details,
                                            const QString &nzbPath,
                                            const QList<QString> &groups,
                                            const JobPlan &plan,
                                            const std::string &fallbackFrom)
{
    return _jobOptions(std::move(base), details, nzbPath, groups, plan, fallbackFrom, nullptr);
}

PostingJobOptions ResumePlanner::queuedJobOptions(PostingJobOptions base,
                                                  const PostHistoryStore::PostDetails &details,
                                                  const QString &nzbPath,
                                                  const QList<QString> &groups,
                                                  const JobPlan &plan,
                                                  const std::string &fallbackFrom,
                                                  const QList<nzbsecret::Candidate> &secretFiles)
{
    return _jobOptions(std::move(base), details, nzbPath, groups, plan, fallbackFrom, &secretFiles);
}

PostingJobOptions ResumePlanner::_jobOptions(PostingJobOptions base,
                                             const PostHistoryStore::PostDetails &details,
                                             const QString &nzbPath,
                                             const QList<QString> &groups,
                                             const JobPlan &plan,
                                             const std::string &fallbackFrom,
                                             const QList<nzbsecret::Candidate> *secretFiles)
{
    base.nzbFilePath = nzbPath;
    base.files       = plan.files;
    base.grpList     = groups;
    base.from        = details.from.isEmpty() ? fallbackFrom : details.from.toStdString();
    // Never inherit the current global ARTICLE_SIZE. loadPostDetails() either
    // loaded the original value or proved it from legacy article boundaries.
    // A non-positive value stays non-positive so PostingJob also fails closed
    // if a caller bypasses check().
    base.articleSizeBytes = details.articleSizeBytes;

    // settings of the original post, not the current globals
    base.obfuscateArticles = details.obfuscateArticles;
    base.obfuscateFileName = details.obfuscateFileName;

    // orders: the archive and the par2 volumes are already on disk
    base.doCompress = false;
    base.doPar2     = false;
    base.rarName    = details.rarName;
    base.rarPass    = details.rarPass;
    if (base.rarPass.isEmpty() && details.post.hasPassword
        && !details.post.passwordStored)
        base.rarPass = secretFiles ? nzbsecret::read(*secretFiles).value_or(QString())
                                   : passwordDeclaredInNzb(nzbPath);
    base.resumePasswordUnavailable = details.post.hasPassword && base.rarPass.isEmpty();
    base.keepRar    = false;

    base.delFilesAfterPost = false;
    base.overwriteNzb      = true;

    base.resumeHistoryPostId    = details.post.id;
    base.resumeFileStatesByPath = plan.statesByPath;
    base.resumeCompletedFiles = plan.completedFiles;

    // The sources of this attempt, so a generated file cannot overwrite one of
    // them: the original input paths were never recorded.
    base.inputPaths.clear();
    for (QFileInfo const &file : plan.files)
        base.inputPaths << file.absoluteFilePath();

    // Whatever the current run was configured with belongs to another context.
    // The metadata of the post live in the history and are read from there when
    // it is described; the password comes from the post itself, above.
    base.meta.clear();
    base.declaredPassword.clear();

    // facts about what the original post did, to describe it later
    base.originalDidCompress = details.doCompress;
    base.originalDidPar2     = details.doPar2;
    base.originalPar2Pct     = details.par2Pct;

    return base;
}
