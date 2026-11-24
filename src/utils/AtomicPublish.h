// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Publishing a file we wrote (plan_queue.md lot C5.9c): it is written whole
// under a temporary name of its destination folder, made durable, then given
// its name in one step, replacing what is there only when asked to. Without
// replacement the step is an atomic no-replace rename (utils/NoReplaceRename)
// or, where the file system has none (NFS, FUSE...), a hard link that fails
// atomically on a name already there, then the temporary name removed: fit
// for a temporary file of ours only, never for a user's file. No fallback to
// a copy or to writing in place.
//
//========================================================================

#ifndef UTILS_ATOMICPUBLISH_H
#define UTILS_ATOMICPUBLISH_H

#include <QString>

class QFile;

namespace atomicpublish
{

enum class Outcome {
    Published,         //!< at its destination, its folder durable
    PublishedUnsynced, //!< at its destination, but its folder could not be made durable
    Exists,            //!< something is already there: nothing published
    Unsupported,       //!< no way to publish without replacing here: nothing published
    Failed             //!< any other refusal: nothing published
};

struct Result
{
    Outcome outcome = Outcome::Failed;
    int error = 0;           //!< errno, or the Win32 error
    bool stagedLeft = false; //!< the temporary name could not be removed

    bool published() const
    {
        return outcome == Outcome::Published || outcome == Outcome::PublishedUnsynced;
    }
};

//! The folder holding @p destination as written: a ".." in it applies after the
//! links before it, as the system does, never cleaned away lexically.
QString folderOf(const QString &destination);

//! A new temporary name in the folder of @p destination (same volume), hidden,
//! unique and short (".ngpost-<12 hex>.tmp"); nothing is created.
QString stagingPath(const QString &destination);

//! Makes what was written to open @p file durable (fsync, FlushFileBuffers).
bool syncFile(QFile &file);

//! Gives temporary file @p staged the name @p destination, replacing what is
//! there only if @p replace. Whatever is not published, the temporary name is
//! removed (see Result::stagedLeft); what is published is never removed.
Result publish(const QString &staged, const QString &destination, bool replace);

} // namespace atomicpublish

#endif // UTILS_ATOMICPUBLISH_H
