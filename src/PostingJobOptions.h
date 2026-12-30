// Copyright (C) 2024-2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Everything a PostingJob needs to know at construction time.
//
// Passing an immutable bundle instead of 25 positional parameters is not only
// about readability: a job may sit in the pending queue for a long time, and
// the global settings of NgPost can change in between. Freezing the options
// when the job is created is what guarantees that a queued post is sent with
// the settings it was queued with.
//
//========================================================================

#ifndef POSTINGJOBOPTIONS_H
#define POSTINGJOBOPTIONS_H

#include "postinfo/PostInfoData.h"
#include "par2/Par2Settings.h"

#include <QDir>
#include <QFileInfo>
#include <QFileInfoList>
#include <QDateTime>
#include <QList>
#include <QMap>
#include <QSet>
#include <QString>
#include <QStringList>

#include <string>

//! Per file resume state, rebuilt from the history by ResumePlanner.
struct PostingJobResumeFileState
{
    qint64      historyFileId = 0;
    int         ordinal       = 0;
    int         totalFiles    = 0;
    QStringList groups;
    QSet<uint>  postedParts;
    //! Size and modification time the file had when it was first posted. Kept
    //! so the source can be checked again just before it is read: a job may
    //! wait a long time in the queue after its plan was built.
    qint64      sizeBytes  = 0;
    qint64      mtimeEpoch = 0;

    //! The one rule deciding whether a source still matches what was posted.
    //! Re-posting parts of a file that changed meanwhile would produce an nzb
    //! nobody can reassemble.
    bool matches(QFileInfo const &file) const
    {
        return file.exists() && file.size() == sizeBytes
               && (mtimeEpoch == 0 || file.lastModified().toSecsSinceEpoch() == mtimeEpoch);
    }
};

//! Adding a field? Give it a policy in PostingJobOptionsCodec (persisted with
//! its edit class, secret, recomputed by ResumePlanner, or resolved again at
//! restoration) and cover it in tst_PostingJobOptionsCodec. A field without a
//! policy silently vanishes when a queued post is restored.
//! Where the NFO of a post is copied when copyNfoWithNzb is on: next to its
//! NZB, under the same name. Built from the text of the path, never cleaned
//! nor read as a pattern, as the NZB's own place is.
inline QString adjacentNfoPath(const QString &nzbFilePath)
{
    const QString path = QDir::fromNativeSeparators(nzbFilePath);
    const qsizetype slash = path.lastIndexOf(QLatin1Char('/'));
    return path.left(slash + 1) + QFileInfo(path.mid(slash + 1)).completeBaseName()
        + QStringLiteral(".nfo");
}

struct PostingJobOptions
{
    // what to post, and where the nzb goes
    QString       nzbFilePath;
    QFileInfoList files;

    //! Raw input paths, exactly as the user gave them, BEFORE a folder is
    //! expanded into its files. The caller must fill this: by the time the job
    //! exists, the expansion has already happened. Used for __sourcePath__ and
    //! to refuse overwriting a source file.
    QStringList inputPaths;

    QList<QString> grpList;
    std::string    from;

    //! Payload bytes per Usenet article, frozen with the job. This must not be
    //! read back from NgPost's mutable global settings while a queued job is
    //! running. In particular, a resumed post must use the exact value of the
    //! original attempt or its part boundaries no longer match the NZB.
    qint64 articleSizeBytes = 0;

    bool obfuscateArticles = false;
    bool obfuscateFileName = false;

    // packing
    QString tmpPath;
    QString rarPath;
    QString rarTool;
    QString rarArgs;
    uint    rarSize   = 0;
    bool    useRarMax = false;
    uint    rarMax   = 99;
    uint    par2Pct   = 0;
    QString par2Path;
    //! Its rarPath, its par2Path, was the configured one when it was queued:
    //! a queue runtime follows the configuration where it still names the
    //! post's family (lot F5, per tool: review 70.5); a path set otherwise is
    //! kept. Never persisted.
    bool rarPathConfigured = false;
    bool par2PathConfigured = false;
    QString par2Arguments;
    par2::Tool par2Tool = par2::Tool::Auto;
    bool    doCompress = false; //!< an ORDER: true means "run rar now"
    bool    doPar2     = false; //!< an ORDER: true means "run par2 now"
    QString rarName;
    QString rarPass;
    //! rarPass was drawn at random, rather than typed or the default password.
    bool passwordGenerated = false;
    //! rarName was drawn at random, rather than typed or that of the files.
    //! Only told by the window: a post of an older ngPost does not say.
    bool nameGenerated = false;
    //! Length of the random names given to the files when they are obfuscated
    //! (NgPost::sDefaultLengthName unless the post says otherwise).
    uint lengthName = 17;
    bool    keepRar          = false;
    // Lot C5.8: what shapes the prepared or posted files, frozen with the post
    // when its options are built (they were read from the configuration while
    // the job ran, so a later change of it changed a queued post).
    bool removeRarRootFolder =
        false; //!< RAR_NO_ROOT_FOLDER: a single folder archived without itself
    bool keepNfoExtension =
        false;                   //!< KEEP_NFO_EXTENSION: an .nfo keeps it, and goes in the archive
    bool copyNfoWithNzb = false; //!< an .nfo copied next to the NZB
    bool groupPolicyPerFile = false; //!< GROUP_POLICY each file: one group drawn per file
    bool    delFilesAfterPost = false;
    bool    overwriteNzb      = true;

    //! User metadata of this post, frozen with the rest of the options. The
    //! password is never in here: it is a secret, see declaredPassword.
    QMap<QString, MetaValue> meta;

    //! Whether this post writes a record sheet, and with which model. An empty
    //! template means "the one from the configuration": the choice is per post,
    //! the default is global.
    bool    writePostInfoFile = true;
    QString postInfoTemplate;

    //! Where this post writes its sheet, overriding POST_INFO_OUTPUT for this
    //! post only. Empty means "wherever the configuration says", which is the
    //! nzb folder unless that was changed.
    QString postInfoOutput;

    //! A queued post settles its sheet when it is admitted (lot C5.9d): the
    //! model and pattern above become the effective ones, with the folder a
    //! relative pattern is read from and POST_INFO_ONLY_ON_SUCCESS. Once
    //! frozen, an empty model or pattern means none, never the configuration
    //! of the day; a post without it (older snapshot, historical engine)
    //! still falls back on the configuration.
    bool postInfoFrozen = false;
    QString postInfoOutputBaseDir;
    bool postInfoOnlySuccess = false;

    //! Password announced with -m "password=...", when ngPost did not compress
    //! itself and therefore has no rarPass of its own. It is stored, purged and
    //! published exactly like an archive password, never as a metadata.
    QString declaredPassword;

    // resume
    qint64                                       resumeHistoryPostId = 0;
    //! The original NZB advertised a password, but neither the history nor the
    //! existing NZB could provide it. Resuming would silently drop the secret
    //! from the consolidated NZB, so the job must fail closed.
    bool                                         resumePasswordUnavailable = false;
    QMap<QString, PostingJobResumeFileState>      resumeFileStatesByPath;
    //! Files an earlier run posted whole (path, number of articles): not posted
    //! again, but still part of the post its progress and its tab show.
    QMap<QString, uint> resumeCompletedFiles;

    //! Facts about the ORIGINAL post, for a resume. They describe what was done
    //! back then; they must never be fed back into doCompress/doPar2, which
    //! would re-run rar and par2 on the leftovers.
    bool originalDidCompress = false;
    bool originalDidPar2     = false;
    int  originalPar2Pct     = -1; //!< < 0 means no par2 at all

    //! par2 percentage to describe in a post info file: the original one for a
    //! resume, the current one otherwise. Never an order.
    int describedPar2Pct() const
    {
        if (resumeHistoryPostId != 0)
            return originalDidPar2 ? originalPar2Pct : -1;
        return doPar2 ? static_cast<int>(par2Pct) : -1;
    }
};

#endif // POSTINGJOBOPTIONS_H
