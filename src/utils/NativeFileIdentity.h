// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The identity a file keeps through a rename on its file system: (device,
// inode) on POSIX, (volume serial, file index) on Windows, plus its size and
// modification time (plan_queue.md §6.3 "Identité de fichier du journal").
// A recovery trusts a path only when it still names the file it recorded.
//
//========================================================================

#ifndef UTILS_NATIVEFILEIDENTITY_H
#define UTILS_NATIVEFILEIDENTITY_H

#include <QMetaType>
#include <QString>

class QFile;
#include <QtGlobal>

#include <optional>

struct NativeFileIdentity
{
    quint64 device = 0; //!< st_dev, or the volume serial number
    quint64 file = 0;   //!< st_ino, or the file index
    qint64 size = 0;
    qint64 mtimeMs = 0; //!< last modification, ms since the epoch
    bool directory = false;
    bool link = false; //!< a symbolic link, a junction or another reparse point

    //! What a path names (lot C5.7): Absent only when the system says there is
    //! no such file; any other failure (access refused...) is Unknown, never
    //! taken for an absence.
    enum class Presence {
        Absent,
        Present,
        Unknown
    };
    //! The identity of @p path itself, a link never followed, in @p identity.
    static Presence probe(const QString &path, NativeFileIdentity *identity = nullptr);
    //! The identity of @p path itself, a link never followed.
    static std::optional<NativeFileIdentity> of(const QString &path);
    //! The identity of what open @p file reads, whatever its path names now
    //! (lot C5.10): the file actually opened, not the one a path led to before.
    static std::optional<NativeFileIdentity> ofOpen(const QFile &file);
    static std::optional<NativeFileIdentity> fromJson(const QString &json);
    QString toJson() const;

    //! The same file: what a rename on its file system keeps.
    bool sameFile(const NativeFileIdentity &other) const
    {
        return device == other.device && file == other.file;
    }
    //! The same file, not written since: same size and modification time too.
    bool unchanged(const NativeFileIdentity &other) const
    {
        return sameFile(other) && size == other.size && mtimeMs == other.mtimeMs
            && directory == other.directory && link == other.link;
    }
    //! The same entry as @p then: a file not written since, a folder whatever
    //! entries it gained or lost meanwhile (a post takes its content when it is
    //! admitted, review 75.4).
    bool sameEntry(const NativeFileIdentity &then) const
    {
        return directory && then.directory ? sameFile(then) && link == then.link : unchanged(then);
    }
};

//! What a path names now: the entry itself and, a link followed to its end,
//! the file it leads to (review 74.1). For anything but a link, both are the
//! same file.
struct PathIdentity
{
    std::optional<NativeFileIdentity> entry;  //!< the path itself, a link not followed
    std::optional<NativeFileIdentity> target; //!< where it leads, every link followed

    static PathIdentity of(const QString &path);
    //! The same entry leading to the same file, neither written since (a
    //! folder: the same folder, see sameEntry()); what could not be read then
    //! must not be readable now either.
    bool unchanged(const PathIdentity &other) const;
};
Q_DECLARE_METATYPE(PathIdentity)

#endif // UTILS_NATIVEFILEIDENTITY_H
