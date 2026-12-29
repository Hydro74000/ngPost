// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The queue commands of the command line (plan_queue.md §7, lot C8):
// --queue_list, --queue_restore, --queue_drop and --queue_move. Each is read
// and checked whole before the configuration is, or anything else done.
//
//========================================================================

#include "NgPost.h"

#include <QCommandLineParser>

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

bool NgPost::_runQueueCommand()
{
    // Lots C8b to C8d run them; until then, each is refused, as it was read.
    _error(QStringLiteral("%1 is not available yet.").arg(_queueCommand.describe()),
           ERROR_CODE::ERR_WRONG_ARG);
    return false;
}
