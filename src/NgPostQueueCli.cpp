// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The queue commands of the command line (plan_queue.md §7, lot C8):
// --queue_list, --queue_restore, --queue_drop and --queue_move. Each is read
// and checked whole before the configuration is, or anything else done.
//
//========================================================================

#include "NgPost.h"
#include "PostingJob.h"
#include "history/OrphanClaims.h"
#include "history/PostHistoryService.h"
#include "history/PostHistoryStore.h"
#include "queue/PostQueue.h"
#include "queue/QueueRestore.h"
#include "queue/QueueScheduler.h"
#include "utils/PathHelper.h"

#include <QCommandLineParser>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTextStream>
#include <QTimer>

#include <algorithm>
#include <limits>
#include <optional>
#include <utility>

namespace
{

//! A post id or a position: digits only, from 1 (no sign, no space).
std::optional<qint64> positive(const QString &text)
{
    if (text.isEmpty() || !std::all_of(text.cbegin(), text.cend(), [](QChar c) {
        return c >= QLatin1Char('0') && c <= QLatin1Char('9');
    }))
        return std::nullopt;
    bool ok = false;
    const qint64 value = text.toLongLong(&ok);
    return ok && value > 0 ? std::optional<qint64>(value) : std::nullopt;
}

//! An option as the user wrote it: -c, --conf.
QString written(const QString &name)
{
    return (name.size() == 1 ? QStringLiteral("-") : QStringLiteral("--")) + name;
}

//! The argument QCommandLineParser reads right after --queue_move's id in
//! @p args, walking them as it does: an option's value is never an option
//! (-c --queue_move=1 is -c's file). Empty if none.
QString positionAfterMove(const QStringList &args,
                          const QList<QCommandLineOption> &options,
                          const QString &moveName)
{
    const auto named = [&options](const QString &name) {
        return std::find_if(options.cbegin(), options.cend(), [&name](const auto &option) {
            return option.names().contains(name);
        });
    };
    const auto takesValue = [&](const QString &name) {
        const auto option = named(name);
        return option != options.cend() && !option->valueName().isEmpty();
    };
    for (qsizetype i = 1; i < args.size(); ++i) {
        const QString &arg = args.at(i);
        if (arg == QLatin1String("--"))
            break; // only positional arguments from there
        if (arg.startsWith(QLatin1String("--"))) {
            const QString name = arg.mid(2).section(QLatin1Char('='), 0, 0);
            const bool inlineValue = arg.contains(QLatin1Char('='));
            if (named(name) != options.cend() && named(name)->names().contains(moveName))
                return args.value(i + (inlineValue ? 1 : 2));
            i += (!inlineValue && takesValue(name)) ? 1 : 0;
            continue;
        }
        // Short options, maybe several: the first taking a value takes the
        // rest of the argument, or the next one.
        for (qsizetype pos = 1; arg.startsWith(QLatin1Char('-')) && pos < arg.size(); ++pos) {
            if (takesValue(arg.mid(pos, 1))) {
                i += (pos + 1 == arg.size()) ? 1 : 0;
                break;
            }
            if (arg.mid(pos + 1, 1) == QLatin1String("="))
                break;
        }
    }
    return {};
}

//! The codes of the JSON document: never translated, never renamed within a
//! version of it.
QString ownerCode(queue::ForeignQueue::Owner owner)
{
    switch (owner) {
    case queue::ForeignQueue::Owner::Alive: return QStringLiteral("alive");
    case queue::ForeignQueue::Owner::Ended: return QStringLiteral("ended");
    case queue::ForeignQueue::Owner::Nobody: return QStringLiteral("nobody");
    case queue::ForeignQueue::Owner::Unknown: break;
    }
    return QStringLiteral("unknown");
}

//! Why a post waits. Of what was recorded with the reason, only what is known
//! to be told: a new reason may hold anything.
QJsonValue blockJson(const queue::BlockReason &block)
{
    if (!block.isBlocked())
        return QJsonValue::Null;
    QJsonObject params;
    if (block.code == QLatin1String(queue::kResourcesBlock)) {
        for (const char *bytes : { "required", "free" })
            params[QLatin1String(bytes)] = block.params.value(QLatin1String(bytes)).toLongLong();
        params[QLatin1String("root")] = block.params.value(QStringLiteral("root")).toString();
    }
    return QJsonObject{ { "code", block.code }, { "params", params } };
}

QJsonValue orNull(const QString &text)
{
    return text.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(text);
}

QJsonObject queueListJson(const queue::QueueListing &listing)
{
    QJsonArray lists;
    for (const queue::ForeignQueue &list : listing.lists) {
        QJsonArray entries;
        for (const queue::ForeignRow &row : list.rows)
            entries << QJsonObject{
                { "post_id", row.postId },
                { "position", row.rank },
                { "name", row.name },
                { "size_bytes", row.sourceBytes },
                { "origin", row.origin },
                { "stage", row.stage },
                { "held", row.held },
                { "blocked", blockJson(row.block) },
                { "enqueued_at", row.enqueuedAt.toString(Qt::ISODate) },
            };
        lists << QJsonObject{
            { "queue_id", list.queueId },
            { "domain", list.deferred ? "deferred" : "session" },
            { "owner_id", orNull(list.ownerId) },
            { "owner", ownerCode(list.owner) },
            { "entries", entries },
        };
    }
    return { { "schema", "ngpost.queue_list" },
             { "version", 1 },
             { "generated_at", QDateTime::currentDateTimeUtc().toString(Qt::ISODate) },
             { "database", orNull(listing.database) },
             { "queues", lists } };
}

QString stateText(const queue::ForeignRow &row)
{
    QStringList states;
    if (row.held)
        states << QStringLiteral("held");
    if (row.blocked)
        states << QStringLiteral("blocked:") + row.block.code;
    return states.isEmpty() ? QStringLiteral("-") : states.join(QLatin1Char(','));
}

//! A name on the one line and in the one column it has in a table.
QString oneLine(QString name)
{
    for (QChar &c : name)
        if (c.category() == QChar::Other_Control)
            c = QLatin1Char('?');
    return name;
}

//! "<what>: 3, 4", for the ids there are.
void tellPosts(QTextStream &out, const QString &what, const QList<qint64> &posts)
{
    QStringList ids;
    for (const qint64 id : posts)
        ids << QString::number(id);
    if (!ids.isEmpty())
        out << what.arg(ids.join(QStringLiteral(", "))) << "\n";
}

} // namespace

bool NgPost::_isOneOf(const QString &name, const QList<Opt> &allowed)
{
    // The option found under any of its names (-c and --conf are one).
    for (const QCommandLineOption &option : sCmdOptions) {
        if (!option.names().contains(name))
            continue;
        return std::any_of(allowed.cbegin(), allowed.cend(), [&option](Opt opt) {
            return option.names().contains(sOptionNames[opt]);
        });
    }
    return false;
}

bool NgPost::_parseQueueCommand(const QCommandLineParser &parser,
                                const QStringList &args,
                                QueueCommand *command)
{
    *command = {};
    using Kind = QueueCommand::Kind;
    static const QList<std::pair<Opt, Kind>> kCommands{
        { Opt::QUEUE_LIST, Kind::List },
        { Opt::QUEUE_RESTORE, Kind::Restore },
        { Opt::QUEUE_DROP, Kind::Drop },
        { Opt::QUEUE_MOVE, Kind::Move },
    };
    QStringList given;
    Opt commandOpt = Opt::QUEUE_LIST;
    for (const auto &[opt, kind] : kCommands) {
        if (!parser.isSet(sOptionNames[opt]))
            continue;
        given << written(sOptionNames[opt]);
        command->kind = kind;
        command->name = given.last();
        commandOpt = opt;
    }
    if (given.isEmpty())
        return true;
    QString why = given.size() > 1
        ? tr("Only one queue command at a time: %1.").arg(given.join(", "))
        : _queueOptionsRefusal(parser, *command, commandOpt);
    if (why.isEmpty())
        why = _readQueueValues(parser, args, command);
    // A queue is the queue engine's: what changes one needs it; a list is
    // read whatever runs (review 201.3).
    if (why.isEmpty() && command->kind != Kind::List && !_queueEngine)
        why = tr("%1 needs the queue engine (NGPOST_QUEUE_ENGINE=1).").arg(command->name);
    if (why.isEmpty())
        return true;
    *command = {};
    _error(why, ERROR_CODE::ERR_WRONG_ARG);
    return false;
}

QString NgPost::_queueOptionsRefusal(const QCommandLineParser &parser,
                                     const QueueCommand &command,
                                     Opt commandOpt)
{
    // What each command takes, and nothing else: an option it would not use
    // is refused, never ignored (plan_queue.md §7).
    QList<Opt> allowed{ commandOpt, Opt::CONF,       Opt::LANG,   Opt::QUIET,
                        Opt::DEBUG, Opt::DEBUG_FULL, Opt::POST_DB };
    if (command.kind == QueueCommand::Kind::List)
        allowed << Opt::JSON;
    else if (command.kind == QueueCommand::Kind::Restore)
        allowed << Opt::DISP_PROGRESS;
    else if (command.kind == QueueCommand::Kind::Drop)
        allowed << Opt::YES;
    const QStringList found = parser.optionNames();
    for (const QString &name : found)
        if (!_isOneOf(name, allowed))
            return tr("%1 does not take %2.").arg(command.name, written(name));
    const auto times = std::count_if(found.cbegin(),
                                     found.cend(),
                                     [commandOpt](const QString &name) {
        return _isOneOf(name, { commandOpt });
    });
    return times > 1 ? tr("%1 is given more than once.").arg(command.name) : QString();
}

QString NgPost::_readQueueMove(const QCommandLineParser &parser,
                               const QStringList &args,
                               QueueCommand *command)
{
    // Its two values: the post, then where it goes, right after it (plan_queue.md
    // §7): 3 --queue_move 12 is no position.
    const QStringList extra = parser.positionalArguments();
    const std::optional<qint64> id = positive(parser.value(sOptionNames[Opt::QUEUE_MOVE]));
    const bool next = extra.size() == 1
        && positionAfterMove(args, sCmdOptions, sOptionNames[Opt::QUEUE_MOVE]) == extra.first();
    const std::optional<qint64> position = next ? positive(extra.first()) : std::nullopt;
    if (!id || !position || *position > std::numeric_limits<int>::max())
        return tr("%1 takes a post id, then a position from 1: %1 12 3.").arg(command->name);
    command->ids = { *id };
    command->position = static_cast<int>(*position);
    return {};
}

QString NgPost::_readQueueValues(const QCommandLineParser &parser,
                                 const QStringList &args,
                                 QueueCommand *command)
{
    if (command->kind == QueueCommand::Kind::Move)
        return _readQueueMove(parser, args, command);
    const QStringList extra = parser.positionalArguments();
    if (!extra.isEmpty())
        return tr("%1 takes no other argument: %2.").arg(command->name, extra.join(' '));
    if (command->kind != QueueCommand::Kind::Drop)
        return {}; // --queue_list and --queue_restore have no value to read
    const QString value = parser.value(sOptionNames[Opt::QUEUE_DROP]);
    command->all = value == QLatin1String("all");
    for (const QString &item : value.split(QLatin1Char(','))) {
        const std::optional<qint64> id = command->all ? std::nullopt : positive(item);
        if (!command->all && !id)
            return tr("%1 takes post ids separated by commas, or all: %2.")
                .arg(command->name, value);
        if (id && !command->ids.contains(*id))
            command->ids << *id;
    }
    if (!parser.isSet(sOptionNames[Opt::YES]))
        return tr("%1 removes posts from their queue: add --yes to confirm.").arg(command->name);
    return {};
}

QString NgPost::QueueCommand::describe() const
{
    QStringList values;
    for (const qint64 id : ids)
        values << QString::number(id);
    if (kind == Kind::Drop)
        return name + QLatin1Char(' ') + (all ? QStringLiteral("all") : values.join(','));
    if (kind == Kind::Move)
        return name + QLatin1Char(' ') + values.join(',') + QLatin1Char(' ')
            + QString::number(position);
    return name;
}

bool NgPost::_readQueueConfig(const QCommandLineParser &parser)
{
    // Parsing the configuration as a post does has effects (a folder adopted,
    // the csv history given its header): only two lines of it are read here.
    // A folder still to adopt is not looked for: a queue on disk was left by
    // an ngPost that adopted it first.
    const bool given = parser.isSet(sOptionNames[Opt::CONF]);
    const QString path = given ? parser.value(sOptionNames[Opt::CONF])
                               : PathHelper::configDirPath() + QStringLiteral("/ngPost.conf");
    QMap<QString, QString> settings;
    QFile file(path);
    if (file.open(QIODevice::ReadOnly)) {
        settings = topLevelSettings(QTextStream(&file).readAll());
        file.seek(0);
        _scanConfigLanguage(file); // the first LANG, where the settings keep the last
    }
    if (parser.isSet(sOptionNames[Opt::LANG]))
        changeLanguage(parser.value(sOptionNames[Opt::LANG]).toLower());
    // Without a configuration, the default history; one asked for has to be
    // there, and to be read whole.
    const bool unread = file.error() != QFileDevice::NoError;
    if (unread && (given || file.exists())) {
        _error(tr("The configuration %1 cannot be read: %2").arg(path, file.errorString()),
               ERROR_CODE::ERR_CONF_FILE);
        return false;
    }
    if (parser.isSet(sOptionNames[Opt::POST_DB]))
        _postDbFile = parser.value(sOptionNames[Opt::POST_DB]);
    else if (settings.contains(sOptionNames[Opt::POST_DB]))
        _postDbFile = settings.value(sOptionNames[Opt::POST_DB]);
    return true;
}

void NgPost::_listQueues(const QCommandLineParser &parser)
{
    if (!_readQueueConfig(parser))
        return;
    QString error;
    const auto listing = PostHistoryStore::readAllQueues(_postDbFile, &error);
    if (!listing) {
        _error(tr("History database error: %1").arg(error), ERROR_CODE::ERR_HISTORY);
        return;
    }
    // Data: stdout alone, whatever --quiet silences and _cout is pointed at.
    QTextStream out(stdout);
    if (parser.isSet(sOptionNames[Opt::JSON]))
        out << QJsonDocument(queueListJson(*listing)).toJson(QJsonDocument::Compact) << "\n";
    else if (listing->lists.isEmpty())
        out << tr("No post is queued.") << "\n";
    else
        for (const queue::ForeignQueue &list : listing->lists) {
            out << (list.deferred ? tr("Queue %1, set aside: %2") : tr("Queue %1: %2"))
                       .arg(list.queueId, _ownerText(list.owner))
                << "\n";
            out << "position\tid\tstage\tstate\torigin\tsize\tname\n";
            for (const queue::ForeignRow &row : list.rows)
                out << row.rank << '\t' << row.postId << '\t' << row.stage << '\t' << stateText(row)
                    << '\t' << row.origin << '\t'
                    << PostingJob::humanSize(static_cast<double>(row.sourceBytes)) << '\t'
                    << oneLine(row.name) << "\n";
        }
}

QString NgPost::_ownerText(queue::ForeignQueue::Owner owner)
{
    switch (owner) {
    case queue::ForeignQueue::Owner::Alive: return tr("its ngPost is running");
    case queue::ForeignQueue::Owner::Ended: return tr("its ngPost has ended");
    case queue::ForeignQueue::Owner::Nobody: return tr("no ngPost holds it");
    case queue::ForeignQueue::Owner::Unknown: break;
    }
    return tr("whether its ngPost still runs is unknown");
}

QString NgPost::_leftText(queue::QueueEditReport::Reason reason)
{
    switch (reason) {
    case queue::QueueEditReport::Reason::Alive:
        return _ownerText(queue::ForeignQueue::Owner::Alive);
    case queue::QueueEditReport::Reason::Newer: return tr("a newer ngPost left it");
    case queue::QueueEditReport::Reason::Unknown: break;
    }
    return _ownerText(queue::ForeignQueue::Owner::Unknown);
}

QString NgPost::_queueEditRefusal(const queue::QueueEditReport &report) const
{
    using Refusal = queue::QueueEditReport::Refusal;
    const QString asked = _queueCommand.describe();
    switch (report.refusal) {
    case Refusal::None: break;
    case Refusal::UnknownPost: return tr("%1: post %2 is in no queue.").arg(asked).arg(report.post);
    case Refusal::NoSuchPlace:
        return tr("%1: the list of post %2 ends at position %3.")
            .arg(asked)
            .arg(report.post)
            .arg(report.listSize);
    case Refusal::QueueLeft:
        return tr("%1: post %2 is left as it is: %3.")
            .arg(asked)
            .arg(report.post)
            .arg(_leftText(report.left.value(0).reason));
    case Refusal::History: return tr("History database error: %1").arg(report.error);
    }
    return {};
}

void NgPost::_tellQueueEdit(const queue::QueueEditReport &report) const
{
    if (_quiet)
        return;
    QTextStream out(stdout);
    if (_queueCommand.kind == QueueCommand::Kind::Move) {
        const QString said = report.from == _queueCommand.position
            ? tr("Post %1 is already at position %2.").arg(report.post)
            : tr("Post %1 goes to position %2.").arg(report.post);
        out << said.arg(_queueCommand.position) << "\n";
        return;
    }
    if (report.removed.isEmpty() && report.left.isEmpty())
        out << tr("No post is queued.") << "\n";
    tellPosts(out, tr("Removed from the queue: %1"), report.removed);
    tellPosts(out, tr("Can be resumed from the history: %1"), report.resumable);
    tellPosts(out, tr("Posted, their NZB may be missing: %1"), report.withoutNzb);
    tellPosts(out,
              tr("Files left to put back or clean at the next start of ngPost: %1"),
              report.recovering);
    for (const queue::QueueEditReport::Left &left : report.left)
        out << tr("Queue %1 is left as it is: %2").arg(left.queueId, _leftText(left.reason))
            << "\n";
}

void NgPost::_editQueues(const QCommandLineParser &parser)
{
    if (!_readQueueConfig(parser))
        return;
    // Read first, writing nothing: without a queue, the history is not even
    // opened to be written.
    queue::QueueEditReport report;
    const auto listing = PostHistoryStore::readAllQueues(_postDbFile, &report.error);
    if (!listing) {
        report.refusal = queue::QueueEditReport::Refusal::History;
    } else if (!listing->lists.isEmpty()) {
        report = orphanclaims::edit(listing->database,
                                    { _queueCommand.kind == QueueCommand::Kind::Move,
                                      _queueCommand.all,
                                      _queueCommand.ids,
                                      _queueCommand.position });
    } else if (!_queueCommand.all) {
        report.refusal = queue::QueueEditReport::Refusal::UnknownPost;
        report.post = _queueCommand.ids.first();
    }
    using Refusal = queue::QueueEditReport::Refusal;
    if (report.refusal == Refusal::None) {
        _tellQueueEdit(report);
        return;
    }
    const bool asked = report.refusal == Refusal::UnknownPost
        || report.refusal == Refusal::NoSuchPlace;
    _error(_queueEditRefusal(report), asked ? ERROR_CODE::ERR_WRONG_ARG : ERROR_CODE::ERR_HISTORY);
}

bool NgPost::_restoreLeftQueues()
{
    using Reason = queue::QueueEditReport::Reason;
    // Read first, writing nothing: without a queue, the history is not even
    // opened to be written.
    QString error;
    const auto listing = PostHistoryStore::readAllQueues(_historyDbPath(), &error);
    if (!listing) {
        _error(tr("History database error: %1").arg(error), ERROR_CODE::ERR_HISTORY);
        return false;
    }
    if (listing->lists.isEmpty()) {
        if (!_quiet)
            QTextStream(stdout) << tr("No post is queued.") << "\n";
        return false;
    }
    orphanclaims::Result claimed;
    const bool opened = _openQueue(queue::Domain::Session, &claimed); // said if not
    // What it took is told, and what becomes of it, even where it stops here.
    _leftRun.emplace();
    _leftRun->posts = claimed.posts;
    _leftRun->left = claimed.left;
    if (!_quiet) {
        QTextStream out(stdout);
        tellPosts(out, tr("Taken over from the queue: %1"), claimed.posts);
        for (const auto &left : std::as_const(claimed.left))
            out << tr("Queue %1 is left as it is: %2").arg(left.queueId, _leftText(left.reason))
                << "\n";
    }
    if (!claimed.error.isEmpty())
        _error(tr("The posts an earlier session left could not all be taken over: %1")
                   .arg(claimed.error),
               ERROR_CODE::ERR_HISTORY);
    // Said once all of it is done, never halfway (a write refused meanwhile
    // asks whether this run is over). Never run on part of the history: what
    // was taken is left behind again as this run ends.
    const auto ending = holdShutdown();
    if (!opened || !claimed.error.isEmpty() || !_rebuildRestoredQueue() || !_startQueue()
        || !_retryLeftBlocks()) {
        _endLeftRun();
        return false;
    }
    if (claimed.posts.isEmpty()) {
        const bool untold = std::any_of(claimed.left.cbegin(),
                                        claimed.left.cend(),
                                        [](const auto &l) { return l.reason != Reason::Alive; });
        if (untold)
            _err = ERROR_CODE::COMPLETED_WITH_ERRORS;
        return false;
    }
    QMetaObject::invokeMethod(_queueScheduler,
                              &queue::QueueScheduler::reevaluate,
                              Qt::QueuedConnection);
    QMetaObject::invokeMethod(this, &NgPost::maybeFinishApplication, Qt::QueuedConnection);
    return true;
}

bool NgPost::_retryLeftBlocks()
{
    using queue::Action;
    if (!_leftRun)
        return false;
    // Asked for by name, like "Try again" on each: a VPN that was down, room
    // that was missing... are looked at now. What the restoration itself just
    // blocked is not asked twice, and a post held by the user stays held.
    for (const qint64 id : std::as_const(_leftRun->posts)) {
        const queue::QueueEntry *entry = _postQueue->find(id);
        if (!entry || !entry->blocked.isBlocked() || queue::isRestoreBlock(entry->blocked.code)
            || entry->lifecycle == queue::Lifecycle::Recovering)
            continue;
        const queue::QueueView seen = _postQueue->view(entry->domain);
        queue::QueueCommandResult result;
        if (_postQueue->capabilityOf(Action::RetryFinalization, id).allowed)
            result = _postQueue->retryFinalization(id, seen);
        else if (_postQueue->capabilityOf(Action::Revalidate, id).allowed)
            result = _postQueue->revalidate(id, seen);
        else
            continue; // told as blocked when this run ends
        if (result.errorCode == QLatin1String("store_failed"))
            _error(tr("History database error: %1").arg(result.message), ERROR_CODE::ERR_HISTORY);
        // Refused by the scheduler's own write, it is said there.
        if (result.errorCode == QLatin1String("store_failed") || queueTechnicallyPaused())
            return false;
    }
    return true;
}

void NgPost::_historyFailedLeftRun()
{
    // It outweighs posts left behind, no other error.
    if (_err == ERROR_CODE::NONE || _err == ERROR_CODE::COMPLETED_WITH_ERRORS)
        _err = ERROR_CODE::ERR_HISTORY;
}

void NgPost::_tellLeftPosts()
{
    // Only read, like --queue_list; a history that cannot be is said by the
    // post itself.
    const auto listing = PostHistoryStore::readAllQueues(_historyDbPath());
    qsizetype left = 0;
    for (const queue::ForeignQueue &list : listing ? listing->lists : QList<queue::ForeignQueue>())
        if (list.owner != queue::ForeignQueue::Owner::Alive)
            left += list.rows.size();
    if (left > 0)
        _log(tr("Posts an earlier session left in the queue, not sent by this run: %1 (see "
                "--queue_list and --queue_restore).")
                 .arg(left));
}

void NgPost::_limitLeftRunWait(bool waiting)
{
    if (!_leftRun)
        return;
    const int wait = ++_leftRun->waits;
    if (waiting)
        QTimer::singleShot(_leftRunWaitMs, this, [this, wait] {
            if (!_leftRun || _leftRun->waits != wait || isExiting())
                return;
            _historyFailedLeftRun();
            _requestExit(ERROR_CODE::ERR_HISTORY);
        });
}

void NgPost::_endLeftRun()
{
    if (!_leftRun || _leftRun->ended)
        return;
    _leftRun->ended = true;
    QString error;
    std::optional<QHash<qint64, QString>> statuses;
    const bool read = _historyService && _historyService->runOnStore([&](PostHistoryStore &store) {
        statuses = store.postStatuses(_leftRun->posts, &error);
    });
    if (!read && error.isEmpty())
        error = QStringLiteral("history store is not available");
    QList<qint64> sent;
    QList<qint64> failed;
    QList<qint64> held;
    QList<qint64> interrupted;
    QStringList waiting;
    for (const qint64 id : std::as_const(_leftRun->posts)) {
        const queue::QueueEntry *entry = _postQueue ? _postQueue->find(id) : nullptr;
        if (_postQueue && !entry) {
            const QString status = statuses ? statuses->value(id) : QString();
            if (!status.isEmpty())
                (status == QLatin1String("success") ? sent : failed) << id;
            else if (error.isEmpty()) // what became of it cannot be told
                error = QStringLiteral("post %1 is not in the history any more").arg(id);
        } else if (entry && entry->blocked.isBlocked()) {
            waiting
                << tr("Post %1 stays in the queue, blocked: %2").arg(id).arg(entry->blocked.code);
        } else if (entry && entry->held) {
            held << id;
        } else if (entry && entry->lifecycle == queue::Lifecycle::Recovering) {
            waiting << tr("Post %1 stays in the queue, blocked: %2")
                           .arg(id)
                           .arg(QStringLiteral("recovering"));
        } else {
            interrupted << id; // or taken over, its queue not even read
        }
    }
    const bool leftOut = std::any_of(_leftRun->left.cbegin(),
                                     _leftRun->left.cend(),
                                     [](const queue::QueueEditReport::Left &left) {
        return left.reason != queue::QueueEditReport::Reason::Alive;
    });
    const bool incomplete = leftOut || sent.size() < _leftRun->posts.size();
    _leftRun->interrupted = interrupted;
    if (!error.isEmpty())
        _error(tr("History database error: %1").arg(error));
    if (!error.isEmpty())
        _historyFailedLeftRun();
    else if (_err == ERROR_CODE::NONE && incomplete)
        _err = ERROR_CODE::COMPLETED_WITH_ERRORS;
    if (_quiet)
        return;
    QTextStream out(stdout);
    if (statuses) {
        tellPosts(out, tr("Sent: %1"), sent);
        tellPosts(out, tr("Not sent whole: %1"), failed);
    }
    tellPosts(out, tr("Held, still in the queue: %1"), held);
    tellPosts(out, tr("Interrupted, still in the queue: %1"), interrupted);
    for (const QString &line : std::as_const(waiting))
        out << line << "\n";
}

bool NgPost::_runQueueCommand(const QCommandLineParser &parser)
{
    if (_queueCommand.kind == QueueCommand::Kind::List)
        _listQueues(parser);
    else
        _editQueues(parser);
    return false; // nothing to post: main() returns the code of what was said
}
