// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2024 AppImage Manager Contributors
#include "releasenotes.h"
#include "appimageinfo.h"

#include <algorithm>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>

QUrl releaseListUrl(const QString &updateInfo, bool filtered)
{
    const QStringList parts = updateInfo.split(QLatin1Char('|'));
    const QString kind = parts.value(0);
    if (kind == QLatin1String("gh-releases-zsync") && parts.size() >= 3)
        return QUrl(QStringLiteral("https://api.github.com/repos/%1/%2/releases?per_page=%3").arg(parts.at(1), parts.at(2)).arg(filtered ? 100 : 20));
    if (kind == QLatin1String("forgejo-releases") && parts.size() >= 4)
        return QUrl(QStringLiteral("https://%1/api/v1/repos/%2/%3/releases?limit=20").arg(parts.at(1), parts.at(2), parts.at(3)));
    return {};
}

static QDateTime publishedAt(const QJsonObject &release)
{
    return QDateTime::fromString(release.value(QLatin1String("published_at")).toString(), Qt::ISODate);
}

QList<QJsonObject> filteredReleases(const QJsonArray &entries, const UpdateSource &source)
{
    QList<QJsonObject> releases;
    for (const auto &entry : entries) {
        const auto release = entry.toObject();
        const QString tag = release.value(QLatin1String("tag_name")).toString();
        if (source.filtersReleases()
            && (tag.isEmpty() || !tag.startsWith(source.tagPrefix) || !publishedAt(release).isValid()))
            continue;
        if (release.value(QLatin1String("draft")).toBool()
            || (!source.prerelease && release.value(QLatin1String("prerelease")).toBool()))
            continue;
        releases.append(release);
    }
    if (!source.filtersReleases())
        return releases;
    std::stable_sort(releases.begin(), releases.end(), [](const auto &a, const auto &b) {
        return publishedAt(a) > publishedAt(b);
    });
    return releases;
}

QString cleanReleaseBody(const QString &markdown)
{
    static const QRegularExpression image(QStringLiteral("!\\[[^\\]]*\\]\\([^)]*\\)"));
    static const QRegularExpression htmlImage(QStringLiteral("<img[^>]*>"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression comment(QStringLiteral("<!--.*?-->"), QRegularExpression::DotMatchesEverythingOption);
    static const QRegularExpression blankLines(QStringLiteral("\\n{3,}"));
    QString text = markdown;
    text.remove(QLatin1Char('\r'));
    text.remove(comment);
    text.remove(image);
    text.remove(htmlImage);
    text.replace(blankLines, QStringLiteral("\n\n"));
    return text.trimmed();
}

bool isNewerRelease(const QString &tag, const QString &metadata, const UpdateSource &source)
{
    const QString remote = normalizeVersion(tag);
    const QString local = normalizeVersion(metadata);
    const QString installed = normalizeVersion(source.installedTag);
    if (!source.tagPrefix.isEmpty()) {
        // Publication order distinguishes opaque builds, including same-day builds.
        if (!hasUsableVersion(tag))
            return tag != (source.installedTag.isEmpty() ? metadata : source.installedTag);
        if (hasUsableVersion(metadata))
            return isNewerVersion(remote, local);
    }
    if (!installed.isEmpty() && installed == remote)
        return false;
    if (hasUsableVersion(metadata))
        return isNewerVersion(remote, local);
    // Preserve full tag distinctions (rc1, rc2, final) within a numeric version.
    return !hasUsableVersion(tag) || !hasUsableVersion(source.installedTag)
        || !isNewerVersion(installed, remote);
}

QList<ReleaseNote> pickReleaseNotes(const QByteArray &json, const QString &installedVersion,
                                    const UpdateSource &source)
{
    const auto entries = QJsonDocument::fromJson(json).array();
    QList<ReleaseNote> all;
    for (const auto &release : filteredReleases(entries, source)) {
        const bool pre = release.value(QLatin1String("prerelease")).toBool();
        all.append({ release.value(QLatin1String("tag_name")).toString(),
                     release.value(QLatin1String("name")).toString(),
                     cleanReleaseBody(release.value(QLatin1String("body")).toString()),
                     release.value(QLatin1String("html_url")).toString(),
                     publishedAt(release),
                     pre });
    }
    QList<ReleaseNote> newer;
    for (const ReleaseNote &note : std::as_const(all)) {
        if ((!hasUsableVersion(installedVersion) || (!source.tagPrefix.isEmpty() && !hasUsableVersion(note.tag)))
            && source.installedTag.isEmpty())
            break;
        if (!isNewerRelease(note.tag, installedVersion, source))
            break;
        newer.append(note);
    }
    if (newer.isEmpty() && !all.isEmpty())
        newer.append(all.first());
    return newer;
}
