// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2024 AppImage Manager Contributors
#include "previousversion.h"
#include "updatesource.h"

#include <KConfigGroup>
#include <KSharedConfig>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QUuid>

static KConfigGroup previousGroup(const QString &filePath)
{
    KSharedConfig::Ptr config = KSharedConfig::openConfig(QStringLiteral("appimagemanagerrc"));
    config->reparseConfiguration(); // the dashboard and the daemon both update
    return config->group(QStringLiteral("Previous")).group(QFileInfo(filePath).fileName());
}

static void makeExecutable(const QString &path)
{
    QFile file(path);
    file.setPermissions(file.permissions() | QFileDevice::ExeUser | QFileDevice::ExeGroup | QFileDevice::ExeOther);
}

QString previousFilePath(const QString &filePath)
{
    const QFileInfo info(filePath);
    return info.absolutePath() + QStringLiteral("/.previous/") + info.fileName();
}

// An old filename can be reused. Check both sides of the rollback pair.
static bool belongsTo(const QString &kept, const QString &active, const KConfigGroup &group)
{
    if (group.readEntry("Detached", false))
        return false;
    const QString owner = group.readEntry("OwnerIdentity", QString());
    const QString backup = group.readEntry("FileIdentity", QString());
    // Existing installations can have backups from before identities were recorded.
    return (owner.isEmpty() || owner == fileIdentity(active))
        && (backup.isEmpty() || backup == fileIdentity(kept));
}

bool hasPrevious(const QString &filePath)
{
    const auto kept = previousFilePath(filePath);
    return QFileInfo::exists(kept) && belongsTo(kept, filePath, previousGroup(filePath));
}

QString previousVersion(const QString &filePath)
{
    if (!hasPrevious(filePath))
        return {};
    return previousGroup(filePath).readEntry("Version", QString());
}

bool keepPrevious(const QString &filePath, const QString &oldFile, const QString &version,
                  const QString &installedTag)
{
    const QString kept = previousFilePath(filePath);
    QDir().mkpath(QFileInfo(kept).absolutePath());
    KConfigGroup group = previousGroup(filePath);
    if (QFileInfo::exists(kept)) {
        if (belongsTo(kept, oldFile, group)) {
            QFile::remove(kept); // one backup per AppImage
        } else {
            // Preserve an unrelated backup without offering it to the new owner.
            const auto aside = kept + QLatin1Char('.') + QUuid::createUuid().toString(QUuid::WithoutBraces);
            if (!QFile::rename(kept, aside))
                return false;
        }
    }
    if (!QFile::rename(oldFile, kept))
        return false;
    group.deleteEntry("Detached");
    group.writeEntry("OwnerIdentity", fileIdentity(filePath));
    group.writeEntry("Version", version);
    group.writeEntry("Tag", installedTag);
    group.writeEntry("FileIdentity", fileIdentity(kept));
    group.sync();
    return true;
}

bool restorePrevious(const QString &filePath, const QString &currentVersion)
{
    const QString kept = previousFilePath(filePath);
    const QString aside = kept + QStringLiteral(".swap");
    if (!hasPrevious(filePath))
        return false;
    const QString currentTag = loadUpdateSource(filePath).installedTag;
    const QString keptId = fileIdentity(kept);
    QFile::remove(aside);
    if (!QFile::rename(filePath, aside))
        return false;
    if (!QFile::rename(kept, filePath)) {
        QFile::rename(aside, filePath);
        return false;
    }
    if (!QFile::rename(aside, kept)) {
        QFile::rename(filePath, kept);
        QFile::rename(aside, filePath);
        return false;
    }
    makeExecutable(filePath);

    KConfigGroup group = previousGroup(filePath);
    const QString keptTag = group.readEntry("FileIdentity", keptId) == keptId
        ? group.readEntry("Tag", QString()) : QString();
    group.writeEntry("FileIdentity", fileIdentity(kept));
    group.writeEntry("OwnerIdentity", fileIdentity(filePath));
    group.writeEntry("Version", currentVersion);
    group.writeEntry("Tag", currentTag);
    group.sync();
    saveInstalledTag(filePath, keptTag);
    return true;
}

void forgetPrevious(const QString &filePath)
{
    KConfigGroup group = previousGroup(filePath);
    group.deleteGroup();
    // Removal can leave a detached file behind, or the trash job can fail.
    // Never let the absence of metadata turn it into a trusted legacy backup.
    if (QFileInfo::exists(previousFilePath(filePath)))
        group.writeEntry("Detached", true);
    group.sync();
}
