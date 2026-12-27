// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2024 AppImage Manager Contributors
#include "updatesource.h"
#include "appimageinfo.h"
#include "checkresults.h"
#include "previousversion.h"

#include <KConfigGroup>
#include <KLocalizedString>
#include <KSharedConfig>

#include <QDir>
#include <QLockFile>
#include <QStandardPaths>
#include <QFile>
#include <QFileInfo>
#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QUrl>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <utility>

static KConfigGroup sourceGroup(const QString &filePath)
{
    KSharedConfig::Ptr config = KSharedConfig::openConfig(QStringLiteral("appimagemanagerrc"));
    config->reparseConfiguration();
    return config->group(QStringLiteral("UpdateSources")).group(QFileInfo(filePath).fileName());
}

// A cheap change detector for local Linux files, including same-size replacements.
// Renames and chmod leave these fields unchanged. This is not a content digest.
QString fileIdentity(const QString &filePath)
{
    struct stat st {};
    const auto name = QFile::encodeName(filePath);
    if (::stat(name.constData(), &st) != 0 || !S_ISREG(st.st_mode))
        return {};
    // Device numbers can change on remount. Prefer the filesystem identifier.
    struct statfs fs {};
    QString volume = QString::number(st.st_dev);
    if (::statfs(name.constData(), &fs) == 0 && (fs.f_fsid.__val[0] || fs.f_fsid.__val[1])) {
        volume = QStringLiteral("fs%1.%2").arg(fs.f_fsid.__val[0]).arg(fs.f_fsid.__val[1]);
    }
    return QStringLiteral("%1:%2:%3:%4:%5").arg(volume).arg(st.st_ino).arg(st.st_size)
        .arg(st.st_mtim.tv_sec).arg(st.st_mtim.tv_nsec);
}

bool hasUsableVersion(const QString &version)
{
    const QString value = normalizeVersion(version);
    // A short commit ID can start with digits. Do not treat its leading
    // decimal characters as an installed version and hide manual entry.
    static const QRegularExpression hash(QStringLiteral("^(?=[0-9a-fA-F]*[a-fA-F])[0-9a-fA-F]{6,64}$"));
    return !hash.match(value).hasMatch() && !QVersionNumber::fromString(value).isNull();
}

QString trackedVersion(const QString &version, const UpdateSource &source)
{
    if (hasUsableVersion(version) || source.installedTag.isEmpty()
        || source.type == UpdateSourceType::Url || source.type == UpdateSourceType::Zsync)
        return version;
    return source.installedTag;
}

static QString sourceLockPath()
{
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
    QDir().mkpath(dir);
    return dir + QStringLiteral("/appimagemanager-sources.lock");
}

static void moveBackup(const QDir &dir, const QString &from, const QString &to, KConfig *config)
{
    auto previous = config->group(QStringLiteral("Previous"));
    auto destination = previous.group(to);
    const QString backup = previousFilePath(dir.filePath(from));
    const QString target = previousFilePath(dir.filePath(to));
    if (QFileInfo::exists(target)) {
        // Includes legacy backups without an owner identity.
        destination.writeEntry("Detached", true);
    } else if (QFileInfo::exists(backup) && QFile::rename(backup, target)) {
        destination.deleteGroup();
        previous.group(from).copyTo(&destination);
        previous.group(from).deleteGroup();
    }
}

QSet<QString> reconcileUpdateSources(const QSet<QString> &paths)
{
    QSet<QString> changed;
    if (paths.isEmpty())
        return changed;
    const QDir dir = QFileInfo(*paths.cbegin()).dir();
    QHash<QString, QString> current;
    for (const auto &path : paths)
        current.insert(QFileInfo(path).fileName(), fileIdentity(path));

    // A rename followed by a replacement can arrive as a single old-name
    // event. Look for the displaced file before retiring its association.
    auto config = KSharedConfig::openConfig(QStringLiteral("appimagemanagerrc"));
    config->reparseConfiguration();
    auto sources = config->group(QStringLiteral("UpdateSources"));
    bool displaced = false;
    for (auto it = current.cbegin(); it != current.cend(); ++it) {
        const auto saved = sources.group(it.key()).readEntry("FileIdentity", QString());
        if (!saved.isEmpty() && saved != it.value()) {
            displaced = true;
            break;
        }
    }
    if (displaced) {
        for (const auto &name : dir.entryList(kAppImageFilters(), QDir::Files)) {
            if (!current.contains(name))
                current.insert(name, fileIdentity(dir.filePath(name)));
        }
    }

    // Serialize both clients and take a fresh snapshot after the folder scan.
    QLockFile lock(sourceLockPath());
    if (!lock.lock())
        return changed;
    config->reparseConfiguration();
    auto pins = config->group(QStringLiteral("Pinned"));
    QMultiHash<QString, QString> owners;
    for (const auto &name : sources.groupList()) {
        const auto id = sources.group(name).readEntry("FileIdentity", QString());
        if (!id.isEmpty() && QFileInfo(name).fileName() == name)
            owners.insert(id, name);
    }
    QHash<QString, QString> moves;
    QHash<QString, QMap<QString, QString>> settings;
    QSet<QString> pinned;
    QSet<QString> ambiguous;
    for (auto it = current.cbegin(); it != current.cend(); ++it) {
        const auto &id = it.value();
        if (id.isEmpty() || owners.count(id) != 1)
            continue;
        const auto from = owners.value(id);
        if (from == it.key() || fileIdentity(dir.filePath(from)) == id
            || fileIdentity(dir.filePath(it.key())) != id)
            continue;
        if (moves.contains(from))
            ambiguous.insert(from); // multiple hard links
        moves.insert(from, it.key());
        settings.insert(from, sources.group(from).entryMap());
        if (pins.readEntry(from, false))
            pinned.insert(from);
    }
    for (const auto &name : std::as_const(ambiguous))
        moves.remove(name);
    for (auto it = moves.cbegin(); it != moves.cend(); ++it) {
        if (!QFileInfo::exists(dir.filePath(it.key()))) {
            sources.group(it.key()).deleteGroup();
            pins.deleteEntry(it.key());
        }
        changed.insert(it.key());
        changed.insert(it.value());
    }
    for (auto it = moves.cbegin(); it != moves.cend(); ++it) {
        auto destination = sources.group(it.value());
        destination.deleteGroup();
        const auto &entries = settings[it.key()];
        for (auto entry = entries.cbegin(); entry != entries.cend(); ++entry)
            destination.writeEntry(entry.key(), entry.value());
        if (pinned.contains(it.key()))
            pins.writeEntry(it.value(), true);
        else
            pins.deleteEntry(it.value());
        moveBackup(dir, it.key(), it.value(), config.data());
    }
    moveReleaseHistory(moves);

    // A newly occupied old name keeps its source and pin, never its old tag.
    for (auto it = current.cbegin(); it != current.cend(); ++it) {
        auto group = sources.group(it.key());
        const auto saved = group.readEntry("FileIdentity", QString());
        if (!group.exists() || it.value().isEmpty() || saved == it.value()
            || fileIdentity(dir.filePath(it.key())) != it.value())
            continue;
        if (!saved.isEmpty()) {
            group.deleteEntry("InstalledTag");
            changed.insert(it.key());
        }
        if (group.hasKey("Type") || group.hasKey("Repo") || group.hasKey("InstalledTag"))
            group.writeEntry("FileIdentity", it.value());
        else
            group.deleteEntry("FileIdentity");
    }
    config->sync();
    for (const auto &name : std::as_const(changed))
        saveCheckResult(name, {});
    return changed;
}

bool reconcileUpdateSource(const QString &filePath)
{
    return !reconcileUpdateSources({filePath}).isEmpty();
}

QString updateContext(const QString &path, const UpdateSource &source)
{
    const QString identity = fileIdentity(path);
    if (identity.isEmpty())
        return {};
    // Avoid copying source URLs (which may contain credentials) into the state file.
    const QJsonArray fields{identity, updateSourceTypeName(source.type), source.value,
                            source.prerelease, source.tagPrefix, source.assetPattern, source.installedTag,
                            source.releaseOnly};
    const auto data = QJsonDocument(fields).toJson(QJsonDocument::Compact);
    return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
}

QString updateSourceTypeName(UpdateSourceType type)
{
    switch (type) {
    case UpdateSourceType::GitHub:  return QStringLiteral("github");
    case UpdateSourceType::Forgejo: return QStringLiteral("forgejo");
    case UpdateSourceType::Zsync:   return QStringLiteral("zsync");
    case UpdateSourceType::Url:     return QStringLiteral("url");
    case UpdateSourceType::None:    break;
    }
    return {};
}

UpdateSourceType updateSourceTypeFromName(const QString &name)
{
    for (UpdateSourceType type : { UpdateSourceType::GitHub, UpdateSourceType::Forgejo,
                                   UpdateSourceType::Zsync, UpdateSourceType::Url }) {
        if (name == updateSourceTypeName(type))
            return type;
    }
    return UpdateSourceType::None;
}

static UpdateSource readSource(const KConfigGroup &group, const QString &filePath)
{
    UpdateSource source;
    source.type = updateSourceTypeFromName(group.readEntry("Type", QString()));
    source.value = group.readEntry("Value", QString());
    // Sources saved before the Type key existed were GitHub repositories.
    const QString legacyRepo = group.readEntry("Repo", QString());
    if (source.type == UpdateSourceType::None && !legacyRepo.isEmpty()) {
        source.type = UpdateSourceType::GitHub;
        source.value = legacyRepo;
    }
    if (source.value.isEmpty())
        source.type = UpdateSourceType::None;
    source.prerelease = group.readEntry("Prerelease", false);
    if (source.type == UpdateSourceType::GitHub) {
        source.tagPrefix = group.readEntry("TagPrefix", QString());
        source.assetPattern = group.readEntry("AssetPattern", QString());
        source.releaseOnly = group.readEntry("ReleaseOnly", false);
    }
    const QString id = group.readEntry("FileIdentity", QString());
    if (id.isEmpty() || id == fileIdentity(filePath))
        source.installedTag = group.readEntry("InstalledTag", QString());
    return source;
}

UpdateSource loadUpdateSource(const QString &filePath)
{
    return readSource(sourceGroup(filePath), filePath);
}

QHash<QString, QString> currentUpdateContexts(const QStringList &paths)
{
    QHash<QString, QString> contexts;
    if (paths.isEmpty())
        return contexts;
    auto config = KSharedConfig::openConfig(QStringLiteral("appimagemanagerrc"));
    config->reparseConfiguration();
    const auto sources = config->group(QStringLiteral("UpdateSources"));
    const auto pins = config->group(QStringLiteral("Pinned"));
    for (const QString &path : paths) {
        const QString name = QFileInfo(path).fileName();
        if (!pins.readEntry(name, false))
            contexts.insert(path, updateContext(path, readSource(sources.group(name), path)));
    }
    return contexts;
}

static void writeUpdateSource(const QString &filePath, const UpdateSource &source, const QString &embedded)
{
    KConfigGroup group = sourceGroup(filePath);
    const UpdateSource old = loadUpdateSource(filePath);
    // Enabling prereleases can turn a built-in repository into an explicit
    // override of the same repository. That alone does not change the installed file.
    const auto repository = [&embedded](const UpdateSource &value) {
        if (value.type == UpdateSourceType::None && embedded.startsWith(QLatin1String("gh-releases-zsync|")))
            return embedded.section(QLatin1Char('|'), 1, 2).replace(QLatin1Char('|'), QLatin1Char('/'));
        return value.type == UpdateSourceType::GitHub ? value.value : QString();
    };
    const bool sameRepository = !repository(old).isEmpty() && repository(old) == repository(source);
    if ((!sameRepository && (old.type != source.type || old.value != source.value))
        || old.tagPrefix != source.tagPrefix || old.assetPattern != source.assetPattern) {
        group.deleteEntry("InstalledTag");
        // A rollback can restore the file, but a tag from another channel is no longer meaningful.
        group.config()->group(QStringLiteral("Previous")).group(QFileInfo(filePath).fileName()).deleteEntry("Tag");
    }
    group.deleteEntry("Repo");
    if (source.filtersReleases()) {
        group.writeEntry("TagPrefix", source.tagPrefix);
        group.writeEntry("AssetPattern", source.assetPattern);
        group.writeEntry("ReleaseOnly", source.releaseOnly);
    } else {
        group.deleteEntry("TagPrefix");
        group.deleteEntry("AssetPattern");
        group.deleteEntry("ReleaseOnly");
    }
    if (source.type == UpdateSourceType::None || source.value.isEmpty()) {
        group.deleteEntry("Type");
        group.deleteEntry("Value");
        group.deleteEntry("Prerelease");
        if (!group.hasKey("InstalledTag"))
            group.deleteEntry("FileIdentity");
    } else {
        group.writeEntry("Type", updateSourceTypeName(source.type));
        group.writeEntry("Value", source.value);
        group.writeEntry("Prerelease", source.prerelease);
        const auto id = fileIdentity(filePath);
        if (group.readEntry("FileIdentity", id) != id)
            group.deleteEntry("InstalledTag");
        group.writeEntry("FileIdentity", id);
    }
    group.sync();
}

static void writeInstalledTag(const QString &filePath, const QString &tag)
{
    KConfigGroup group = sourceGroup(filePath);
    if (tag.isEmpty()) {
        group.deleteEntry("InstalledTag");
        if (!group.hasKey("Type") && !group.hasKey("Repo"))
            group.deleteEntry("FileIdentity");
        else
            group.writeEntry("FileIdentity", fileIdentity(filePath));
    } else {
        group.writeEntry("InstalledTag", tag);
        group.writeEntry("FileIdentity", fileIdentity(filePath));
    }
    group.sync();
}

void saveUpdateSource(const QString &filePath, const UpdateSource &source, const QString &embedded)
{
    QLockFile lock(sourceLockPath());
    if (lock.lock())
        writeUpdateSource(filePath, source, embedded);
}

void saveInstalledTag(const QString &filePath, const QString &tag)
{
    QLockFile lock(sourceLockPath());
    if (lock.lock())
        writeInstalledTag(filePath, tag);
}

bool saveSourceEdit(const QString &path, const QString &identity, const UpdateSource &source,
                    const QString &embedded, const QString *tag)
{
    QLockFile lock(sourceLockPath());
    if (!lock.tryLock() || identity.isEmpty() || identity != fileIdentity(path))
        return false;
    writeUpdateSource(path, source, embedded);
    if (tag)
        writeInstalledTag(path, *tag);
    return true;
}

bool replaceUpdateSource(const QString &oldPath, const QString &newPath, const QString &expectedIdentity)
{
    QLockFile lock(sourceLockPath());
    if (!lock.lock() || (!expectedIdentity.isEmpty() && expectedIdentity != fileIdentity(oldPath)))
        return false;
    const QString oldName = QFileInfo(oldPath).fileName();
    const QString newName = QFileInfo(newPath).fileName();
    if (oldName != newName) {
        writeUpdateSource(newPath, loadUpdateSource(oldPath), {});
        auto old = sourceGroup(oldPath);
        if (QFileInfo::exists(previousFilePath(newPath)))
            old.config()->group(QStringLiteral("Previous")).group(newName).writeEntry("Detached", true);
        old.deleteGroup(); // includes tag-only entries for embedded repositories
        auto pins = old.config()->group(QStringLiteral("Pinned"));
        if (pins.readEntry(oldName, false))
            pins.writeEntry(newName, true);
        else
            pins.deleteEntry(newName);
        pins.deleteEntry(oldName);
        moveReleaseHistory({{oldName, newName}});
        saveCheckResult(oldName, {});
        saveCheckResult(newName, {});
        old.sync();
    } else {
        saveCheckResult(oldName, {});
    }
    // Even if the destination previously used the very same repository.
    writeInstalledTag(newPath, {});
    return true;
}

static bool validRepoPart(const QString &part)
{
    static const QRegularExpression valid(QStringLiteral("^[A-Za-z0-9_.-]+$"));
    return valid.match(part).hasMatch() && part != QLatin1String(".") && part != QLatin1String("..");
}

// "owner/repo" from the first two parts of a path, or empty.
static QString repoFromParts(const QStringList &parts)
{
    if (parts.size() < 2)
        return {};
    QString repo = parts.at(1);
    if (repo.endsWith(QLatin1String(".git")))
        repo.chop(4);
    if (!validRepoPart(parts.at(0)) || !validRepoPart(repo))
        return {};
    return parts.at(0) + QLatin1Char('/') + repo;
}

QString parseGitHubRepo(const QString &input)
{
    QString path = input.trimmed();
    if (path.contains(QLatin1String("://"))) {
        const QUrl url(path);
        const QString host = url.host().toLower();
        if (host != QLatin1String("github.com") && host != QLatin1String("www.github.com"))
            return {};
        path = url.path();
    }
    const QStringList parts = path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    // A bare "owner/repo" must be exactly two parts; a URL may continue
    // (e.g. /owner/repo/releases), so only its first two parts count.
    if (!input.contains(QLatin1String("://")) && parts.size() != 2)
        return {};
    return repoFromParts(parts);
}

UpdateSource parseUpdateSourceInput(const QString &input, UpdateSourceType forced)
{
    UpdateSource result;
    const QString text = input.trimmed();
    if (text.isEmpty())
        return result;

    auto make = [&result](UpdateSourceType type, const QString &value) {
        if (!value.isEmpty()) {
            result.type = type;
            result.value = value;
        }
        return result;
    };

    if (!text.contains(QLatin1String("://"))) {
        // Only a GitHub repository can be given without a host.
        if (forced == UpdateSourceType::None || forced == UpdateSourceType::GitHub)
            return make(UpdateSourceType::GitHub, parseGitHubRepo(text));
        return result;
    }

    const QUrl url(text);
    const QString scheme = url.scheme().toLower();
    if (!url.isValid() || url.host().isEmpty()
        || (scheme != QLatin1String("https") && scheme != QLatin1String("http")))
        return result;

    const QString host = url.host().toLower();
    const QString path = url.path();
    const QStringList parts = path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    const QString forgejoRepo = repoFromParts(parts);
    const QString forgejoValue = forgejoRepo.isEmpty() ? QString() : host + QLatin1Char('/') + forgejoRepo;

    switch (forced) {
    case UpdateSourceType::GitHub:  return make(UpdateSourceType::GitHub, parseGitHubRepo(text));
    case UpdateSourceType::Forgejo: return make(UpdateSourceType::Forgejo, forgejoValue);
    case UpdateSourceType::Zsync:   return make(UpdateSourceType::Zsync, text);
    case UpdateSourceType::Url:     return make(UpdateSourceType::Url, text);
    case UpdateSourceType::None:    break;
    }

    if (path.endsWith(QLatin1String(".zsync"), Qt::CaseInsensitive))
        return make(UpdateSourceType::Zsync, text);
    if (path.endsWith(QLatin1String(".appimage"), Qt::CaseInsensitive))
        return make(UpdateSourceType::Url, text);
    if (host == QLatin1String("github.com") || host == QLatin1String("www.github.com"))
        return make(UpdateSourceType::GitHub, parseGitHubRepo(text));
    if (!url.hasQuery() && !forgejoValue.isEmpty())
        return make(UpdateSourceType::Forgejo, forgejoValue);
    return make(UpdateSourceType::Url, text);
}

QString effectiveUpdateInfo(const QString &embedded, const UpdateSource &source)
{
    switch (source.type) {
    case UpdateSourceType::GitHub:
        return QStringLiteral("gh-releases-zsync|%1|%2|latest|")
            .arg(source.value.section(QLatin1Char('/'), 0, 0), source.value.section(QLatin1Char('/'), 1, 1));
    case UpdateSourceType::Forgejo:
        return QStringLiteral("forgejo-releases|%1|%2|%3")
            .arg(source.value.section(QLatin1Char('/'), 0, 0), source.value.section(QLatin1Char('/'), 1, 1),
                 source.value.section(QLatin1Char('/'), 2, 2));
    case UpdateSourceType::Zsync:
        return QStringLiteral("zsync|") + source.value;
    case UpdateSourceType::Url:
        return QStringLiteral("direct|") + source.value;
    case UpdateSourceType::None:
        break;
    }
    return embedded;
}

bool isReleaseUpdateInfo(const QString &updateInfo)
{
    return updateInfo.startsWith(QLatin1String("gh-releases-zsync|"))
        || updateInfo.startsWith(QLatin1String("forgejo-releases|"))
        || updateInfo.startsWith(QLatin1String("direct|"));
}

bool isSupportedUpdateInfo(const QString &updateInfo)
{
    return isReleaseUpdateInfo(updateInfo) || updateInfo.startsWith(QLatin1String("zsync|"));
}

QString describeUpdateInfo(const QString &updateInfo)
{
    const QStringList parts = updateInfo.split(QLatin1Char('|'));
    const QString kind = parts.value(0);
    if (kind == QLatin1String("gh-releases-zsync") && parts.size() >= 3)
        return i18nc("update source", "GitHub · %1/%2", parts.at(1), parts.at(2));
    if (kind == QLatin1String("forgejo-releases") && parts.size() >= 4) {
        if (parts.at(1) == QLatin1String("codeberg.org"))
            return i18nc("update source", "Codeberg · %1/%2", parts.at(2), parts.at(3));
        return i18nc("update source", "Forgejo · %1/%2/%3", parts.at(1), parts.at(2), parts.at(3));
    }
    const QString host = QUrl(updateInfo.section(QLatin1Char('|'), 1)).host();
    if (kind == QLatin1String("zsync") && !host.isEmpty())
        return i18nc("update source", "zsync · %1", host);
    if (kind == QLatin1String("direct") && !host.isEmpty())
        return i18nc("update source", "Direct download · %1", host);
    return {};
}

QString updateSourceWebUrl(const QString &updateInfo)
{
    const QStringList parts = updateInfo.split(QLatin1Char('|'));
    const QString kind = parts.value(0);
    if (kind == QLatin1String("gh-releases-zsync") && parts.size() >= 3)
        return QStringLiteral("https://github.com/%1/%2").arg(parts.at(1), parts.at(2));
    if (kind == QLatin1String("forgejo-releases") && parts.size() >= 4)
        return QStringLiteral("https://%1/%2/%3").arg(parts.at(1), parts.at(2), parts.at(3));
    return {};
}

QString releasePage(const UpdateSource &source, const QString &tag)
{
    if (source.type != UpdateSourceType::GitHub || !source.releaseOnly || tag.isEmpty()
        || source.value.isEmpty() || parseGitHubRepo(source.value) != source.value)
        return {};
    return QStringLiteral("https://github.com/%1/releases/tag/%2")
        .arg(source.value, QString::fromLatin1(QUrl::toPercentEncoding(tag)));
}

bool isPinned(const QString &filePath)
{
    KSharedConfig::Ptr config = KSharedConfig::openConfig(QStringLiteral("appimagemanagerrc"));
    config->reparseConfiguration();
    return config->group(QStringLiteral("Pinned")).readEntry(QFileInfo(filePath).fileName(), false);
}

void setPinned(const QString &filePath, bool pinned)
{
    KSharedConfig::Ptr config = KSharedConfig::openConfig(QStringLiteral("appimagemanagerrc"));
    KConfigGroup group = config->group(QStringLiteral("Pinned"));
    if (pinned)
        group.writeEntry(QFileInfo(filePath).fileName(), true);
    else
        group.deleteEntry(QFileInfo(filePath).fileName());
    config->sync();
}
