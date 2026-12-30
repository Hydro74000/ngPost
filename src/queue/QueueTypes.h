// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Vocabulary of the queue manager (plan_queue.md §3).
//
// The queue holds entries as DATA. Only the entry being transferred and the
// one being prepared ever own a runtime (a PostingJob); every other entry is
// visible, diagnosable and removable without one. Nothing here depends on Qt
// Widgets: the same model runs in the headless build.
//
//========================================================================

#ifndef QUEUE_QUEUETYPES_H
#define QUEUE_QUEUETYPES_H

#include <QHash>
#include <QHashFunctions>
#include <QList>
#include <QMetaType>
#include <QString>
#include <QVariantMap>

namespace queue
{

//! What the history says of a queued entry whose transfer manifest is
//! engaged (lots C6.5, C6.5d): something to send still, the only answer
//! remembered for its run; or nothing, its F1 then written and the entry
//! Finalizing without a slot; or taken out of a transfer's way by what its
//! restoration decides (blocked, recovering, retired); or unreadable, or not
//! the run the queue holds (the queue then waits).
enum class NothingLeft {
    SomethingLeft,
    Finalizing,
    Blocked,
    StoreFailed
};

//! Where an entry came from. Explicit: "no widget" no longer means "Auto".
enum class Origin {
    Quick,
    Auto,
    Cli,
    Resume,
    Drop
};

//! Life cycle of an entry. Held and blocked are orthogonal flags, never states.
enum class Lifecycle {
    Queued,     //!< waiting; may carry an engaged transfer manifest (a resume)
    Preparing,  //!< rar / par2 / collection running in the preparation slot
    Prepared,   //!< verified artifacts wait for the transfer slot
    Posting,    //!< owns the transfer slot
    Quiescing,  //!< being stopped: tools, connections, NNTP barrier, flush
    Finalizing, //!< F1/F2/F3 in progress; cannot be preempted
    Recovering  //!< start-up recovery of sources and artifacts
};

//! Which part of the persisted queues an entry belongs to.
enum class Domain {
    Session,  //!< the queue this process runs
    Deferred, //!< a restored lot set aside ("Non restaurés"); never executed
    Foreign   //!< another live instance's queue; read only
};

//! The four classes of options of plan_queue.md §3.7. They decide what an edit
//! invalidates and what stays editable once a transfer manifest is engaged.
enum class FieldClass {
    ArtifactRecipe,
    TransferGeometry,
    Outputs,
    Operation
};

//! A preparation is a chain of steps the scheduler drives one at a time, so a
//! global pause can fall between rar and par2.
enum class PrepStep {
    Compress,
    Par2,
    Collect
};

//! Codes a failed step's error may start with (lot C5.6), as "<code>: <text>".
//! The tool may still write: its runtime, files and slot stay, the queue waits.
constexpr const char *kStepToolUnproven = "tool_unproven";
//! Its supervision could not be recorded: no tool runs without it.
constexpr const char *kStepStoreFailed = "store_failed";
//! The queue waits for the history to hold what a transfer confirmed (lot
//! C6.5): no failure of the post, it goes on once the history does.
constexpr const char *kHistoryFlushPending = "history_flush_pending";
//! A source is still aside (lot C5.7): nothing is published before it is back.
constexpr const char *kStepSourcesPending = "sources_pending";
//! The prepared files are no longer the ones recorded (lot C5.8): never posted.
constexpr const char *kPreparedFilesChanged = "prepared_files_changed";
//! Block code of a preparation the temporary space cannot hold (lot C6.8):
//! lifted by the scheduler itself once it fits.
constexpr const char *kResourcesBlock = "resources";
//! A tool that ran out of room, measured before its partial files went
//! (review 66b.1): "out_of_space: <bytes it had written>".
constexpr const char *kStepOutOfSpace = "out_of_space";
//! Its archiver or PAR2 engine is not there (review 66b.3): "tool_missing:
//! archiver" or "tool_missing: par2"; blocked, tried again once it is.
constexpr const char *kStepToolMissing = "tool_missing";
QString stepError(const char *code, const QString &text);
bool stepErrorIs(const QString &error, const char *code);

//! What an interruption means for the entry being stopped.
enum class Disposition {
    Keep,   //!< interruption kept: back to Queued, a new run follows
    Stop,   //!< terminal stop: F1/F2/F3, stays resumable from History
    Abandon //!< planning abandoned: facts kept, no deliverable
};

enum class Edge {
    Top,
    Bottom
};

//! How a removal treats prepared archives. keepRar is honoured in every case.
enum class RemovePolicy {
    Default,
    DiscardPreparedArchives
};

//! A technical reason that keeps an entry from running. A stable code is
//! translated by the view; parameters never contain a secret.
struct BlockReason
{
    QString code;
    QVariantMap params;

    bool isBlocked() const { return !code.isEmpty(); }
    bool operator==(const BlockReason &other) const
    {
        return code == other.code && params == other.params;
    }
};

//! One set of prepared archives. A set belongs to a post, has a generation
//! number of its own and is only usable while its recipe is still current.
struct ArtifactSetRef
{
    QString id;
    int generation = 0;
    quint64 recipeRevision = 0;
    qint64 bytes = 0;
    QString root; //!< effective TMP_DIR or TMP_RAM recorded at creation

    bool isNull() const { return id.isEmpty(); }
};

//! "Post now": a durable intent, at most one per queue (plan_queue.md §3.5).
struct PostNowIntent
{
    enum class State {
        Pending,
        Switching
    };

    QString intentId;
    QString queueId;
    qint64 targetPostId = 0;
    quint64 targetRecipeRevision = 0;
    QString activeRunId;
    State state = State::Pending;

    bool isNull() const { return intentId.isEmpty(); }
};

//! What a view displayed when it issued a command. A command whose view is
//! stale is rejected rather than applied to an order the user never saw.
struct QueueView
{
    QString queueId;
    Domain domain = Domain::Session;
    quint64 orderRevision = 0;
    QHash<qint64, quint64> recipeRevisions; //!< post id -> recipe revision seen
};

//! An entry whose recipe this build cannot read: its options in memory are
//! only defaults, never to be written, copied or run in place of its own.
inline constexpr char kOptionsUnreadable[] = "options_unreadable";

struct QueueCommandResult
{
    enum class Status {
        Done,
        InProgress,
        Rejected
    };

    Status status = Status::Rejected;
    QList<qint64> postIds;
    QString errorCode; //!< stable code, e.g. "stale_view", "store_failed"
    QString message;

    bool ok() const { return status != Status::Rejected; }

    static QueueCommandResult done(QList<qint64> ids = {})
    {
        return { Status::Done, std::move(ids), {}, {} };
    }
    static QueueCommandResult inProgress(QList<qint64> ids)
    {
        return { Status::InProgress, std::move(ids), {}, {} };
    }
    static QueueCommandResult rejected(const QString &code, const QString &msg = {})
    {
        return { Status::Rejected, {}, code, msg };
    }
};

inline size_t qHash(Domain value, size_t seed = 0) noexcept
{
    return ::qHash(static_cast<int>(value), seed);
}

inline size_t qHash(FieldClass value, size_t seed = 0) noexcept
{
    return ::qHash(static_cast<int>(value), seed);
}

QString originName(Origin origin);
bool parseOrigin(const QString &text, Origin &origin);
QString lifecycleName(Lifecycle lifecycle);
bool parseLifecycle(const QString &text, Lifecycle &lifecycle);

//! Why a queue transaction failed, when that is known (lot C5.11): what a
//! caller may do next depends on it, never on the text of the error.
enum class CommitRefusal {
    Other,       //!< anything else: a technical failure
    Busy,        //!< another process held the history past every attempt
    Conflict,    //!< a place another live post holds, for now
    Represented, //!< an Auto admission whose source a live post already stands for
    Ineligible,  //!< a finalization only its history no longer allows (lot C6.5d)
    SourceChanged //!< a source no longer what its admission saw there (review 75.1)
};

} // namespace queue

Q_DECLARE_METATYPE(queue::Domain)
Q_DECLARE_METATYPE(queue::PrepStep)

#endif // QUEUE_QUEUETYPES_H
