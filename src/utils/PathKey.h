// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The key a path is reserved under (plan_queue.md lot C5.9): two spellings of
// one place give one key. The path is resolved name by name, each link or
// junction followed before a ".." after it is applied, as far as names exist;
// the part that does not exist yet is appended as written. A ".." after a
// missing name, or a name that exists but cannot be followed (a dangling
// link, a refused access), gives no key. For a destination, the last name
// may be taken as the entry a rename replaces (Last::Entry): a link there is
// that entry, not where it leads. Then, whatever the file system, the key is put in one Unicode form
// (NFC), case-folded, and trailing dots and spaces of its names are dropped:
// two names that differ only by case, normalization or such a trailing mark
// are one place for a reservation. On a file system that tells them apart,
// the price is a needless suffix or a refused reservation, never a missed
// alias; the key is only ever compared, never opened.
//
// Not seen: another name of the same file through a hard link or a bind
// mount below a folder (a reservation may also carry the native identity of
// what exists, compared when both sides have one).
//
//========================================================================

#ifndef UTILS_PATHKEY_H
#define UTILS_PATHKEY_H

#include <QString>

#include <optional>

namespace pathkey
{

//! What the last name of a path stands for.
enum class Last {
    Followed, //!< where it leads: a link there is followed (what is read)
    Entry     //!< the name itself: a link there is not (what a rename replaces)
};

//! The key of @p path, absolute or relative to the current folder. None, with
//! the reason in @p error, when it cannot be told where it leads.
std::optional<QString> of(const QString &path,
                          QString *error = nullptr,
                          Last last = Last::Followed);

//! Whether @p key lies under folder key @p tree, component by component (a
//! name sharing a prefix is not under it), the folder itself included.
bool covers(const QString &tree, const QString &key);

} // namespace pathkey

#endif // UTILS_PATHKEY_H
