// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "FirstConfig.h"

#include "tools/ExternalToolResolver.h"
#include "utils/AtomicPublish.h"
#include "utils/PathHelper.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLocale>
#include <QStandardPaths>
#include <QTemporaryFile>

#include <algorithm>

namespace
{
constexpr int kPar2Percentage = 10;
constexpr int kVolumeSizeMb = 100;
constexpr int kVolumes = 99;
constexpr int kPasswordLength = 16;
constexpr int kPreparedPosts = 2;

bool isThere(const QString &path)
{
    const QFileInfo file(path);
    return file.exists() || file.isSymLink(); // a link leading nowhere is someone's too
}

//! A line of the configuration gives it back as it is.
bool fitsALine(const QString &path)
{
    return path == path.trimmed() && std::none_of(path.cbegin(), path.cend(), [](QChar c) {
        return c.category() == QChar::Other_Control;
    });
}

//! @p folder, made if needed, once a file could be written there; else empty.
QString usable(const QString &folder)
{
    if (folder.isEmpty() || !fitsALine(folder) || !QDir().mkpath(folder))
        return {};
    QTemporaryFile probe(QDir(folder).filePath(QStringLiteral(".ngpost-XXXXXX")));
    return probe.open() ? QDir::cleanPath(folder) : QString();
}

//! Where this account keeps its files. The tests have a home of their own,
//! which the system knows nothing of (Windows gives the one of the account,
//! whatever the environment says); without it they get none.
QString standardFolder(QStandardPaths::StandardLocation place, const char *ofTests)
{
#ifdef NGPOST_TESTING
    Q_UNUSED(place)
    const QString home = qEnvironmentVariable("NGPOST_TEST_HOME");
    return home.isEmpty() ? QString() : home + QLatin1String(ofTests);
#else
    Q_UNUSED(ofTests)
    return QStandardPaths::writableLocation(place);
#endif
}

//! On a disk: the one of the system is often in memory, which a post fills.
QString tempFolder()
{
#ifdef Q_OS_WIN
    const QString own = usable(PathHelper::configDirPath() + QStringLiteral("/tmp"));
#else
    const QString cache = standardFolder(QStandardPaths::GenericCacheLocation, "/.cache");
    const QString own = cache.isEmpty() ? QString() : usable(cache + QStringLiteral("/ngPost"));
#endif
    return own.isEmpty() ? usable(QDir::tempPath()) : own;
}

QString languageOf(const QStringList &languages)
{
    for (const QString &wanted : QLocale::system().uiLanguages()) {
        const QString language = wanted.section(QLatin1Char('-'), 0, 0).toLower();
        if (languages.contains(language))
            return language;
    }
    return QStringLiteral("en");
}
} // namespace

bool firstconfig::isFirstStart()
{
    return !isThere(PathHelper::configFilePath()) && !PathHelper::configDirWasUsed()
        && PathHelper::configDirMigrationResult().status
        == PathHelper::ConfigDirMigrationStatus::NotNeeded
        && !isThere(PathHelper::legacyConfigFilePath());
}

firstconfig::Computer firstconfig::lookAround(const QStringList &languages)
{
    Computer computer;
    for (const char *tool : { "rar", "7zip" })
        if (computer.archiver.isEmpty() && externaltool::resolve(QLatin1String(tool)).available())
            computer.archiver = QLatin1String(tool);
    computer.par2 = externaltool::resolve(QStringLiteral("auto")).available();
    const QString documents = standardFolder(QStandardPaths::DocumentsLocation, "/Documents");
    const QString home = standardFolder(QStandardPaths::HomeLocation, "");
    for (const QString &folder : { documents, home })
        if (computer.nzbFolder.isEmpty() && !folder.isEmpty())
            computer.nzbFolder = usable(folder + QStringLiteral("/NZB"));
    computer.tempFolder = tempFolder();
    computer.language = languageOf(languages);
    return computer;
}

QString firstconfig::text(const Computer &computer)
{
    QStringList lines{ QStringLiteral("lang = %1").arg(computer.language),
                       QStringLiteral("GEN_FROM = true"),
                       QStringLiteral("PREPARE_PACKING = true"),
                       QStringLiteral("QUEUE_PREPARED_MAX = %1").arg(kPreparedPosts),
                       QStringLiteral("LENGTH_PASS = %1").arg(kPasswordLength),
                       QStringLiteral("RAR_SIZE = %1").arg(kVolumeSizeMb),
                       QStringLiteral("RAR_MAX = %1").arg(kVolumes),
                       QStringLiteral("PAR2_PCT = %1").arg(kPar2Percentage) };
    // Not found, the defaults of the code.
    if (!computer.nzbFolder.isEmpty())
        lines << QStringLiteral("nzbPath = %1").arg(computer.nzbFolder);
    if (!computer.tempFolder.isEmpty())
        lines << QStringLiteral("TMP_DIR = %1").arg(computer.tempFolder);
    if (!computer.archiver.isEmpty())
        lines << QStringLiteral("RAR_TOOL = %1").arg(computer.archiver);
    // The best this computer can do; nothing can be prepared without a folder.
    if (computer.par2 && !computer.tempFolder.isEmpty())
        lines << (computer.archiver.isEmpty()
                      ? QStringLiteral("PACK = GEN_PAR2")
                      : QStringLiteral("PACK = COMPRESS, GEN_NAME, GEN_PASS, GEN_PAR2"));
    return lines.join(QLatin1Char('\n')) + QLatin1Char('\n');
}

bool firstconfig::write(const QString &path, const QString &text)
{
    if (!QDir().mkpath(QFileInfo(path).absolutePath()))
        return false;
    const QString staged = atomicpublish::stagingPath(path);
    QFile file(staged);
    if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly))
        return false;
    PathHelper::restrictToOwner(staged); // it will hold passwords
    const QByteArray bytes = text.toUtf8();
    const bool written = file.write(bytes) == bytes.size() && atomicpublish::syncFile(file);
    file.close();
    if (!written) {
        file.remove();
        return false;
    }
    return atomicpublish::publish(staged, path, false).published();
}
