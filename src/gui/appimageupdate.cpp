// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2024 AppImage Manager Contributors
#include "../core/previousversion.h"
#include "zsyncdownloader.h"
#include "appimageupdate.h"
#include "../core/releasechecker.h"
#include "../core/appimageinfo.h"
#include "../core/updatesource.h"
#include "logging.h"

#include <KLocalizedString>
#include <KNotification>

#include <QCryptographicHash>
#include <QFile>
#include <QUrl>
#include <memory>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrent>

// Checks run in parallel, this many at a time (one HTTP request each, plus hashing for
// plain zsync sources).
static constexpr int kMaxParallelChecks = 6;
// Watchdog: fires when no check has finished for this long (each request also has its own
// 10 s transfer timeout, so this only catches something hanging, e.g. hashing a huge file).
static constexpr int kCheckTimeoutMs = 30'000;

AppImageUpdateManager::AppImageUpdateManager(QNetworkAccessManager *nam, QObject *parent)
    : QObject(parent)
    , m_nam(nam)
{
    connect(this, &AppImageUpdateManager::downloadFinished, this,
            [this](const QString &path, bool) { m_replaced.remove(path); });
    m_timeoutTimer.setSingleShot(true);
    m_timeoutTimer.setInterval(kCheckTimeoutMs);
    connect(&m_timeoutTimer, &QTimer::timeout, this, [this]() {
        if (m_pendingChecks == 0) return;
        ++m_batch;              // late results of this batch are ignored
        m_checkQueue.clear();
        m_pendingChecks = 0;
        Q_EMIT checkingChanged();
        Q_EMIT checkFinished(-1, 0); // -1 = timed out
    });
}

void AppImageUpdateManager::checkForUpdates(const QList<CheckItem> &items)
{
    if (m_pendingChecks > 0)
        return; // batch already in progress

    m_checkQueue.clear();
    for (CheckItem item : items) {
        const auto source = loadUpdateSource(item.filePath);
        item.context = updateContext(item.filePath, source);
        const QString info = effectiveUpdateInfo(item.updateInfo, source);
        if (isSupportedUpdateInfo(info) && !isPinned(item.filePath))
            m_checkQueue.enqueue(item);
    }

    m_checkTotal = static_cast<int>(m_checkQueue.size());
    Q_EMIT checkProgress(0, m_checkTotal);
    if (m_checkQueue.isEmpty()) {
        Q_EMIT checkFinished(0, 0);
        return;
    }

    ++m_batch;
    m_pendingChecks   = m_checkQueue.size();
    m_offers.clear();
    m_networkFailures = 0;
    Q_EMIT checkingChanged();

    m_timeoutTimer.start();
    for (int i = 0; i < kMaxParallelChecks && !m_checkQueue.isEmpty(); ++i)
        checkNextItem();
}

void AppImageUpdateManager::checkNextItem()
{
    if (m_checkQueue.isEmpty())
        return;

    CheckItem item = m_checkQueue.dequeue();
    const auto source = loadUpdateSource(item.filePath);
    if (item.context != updateContext(item.filePath, source) || isPinned(item.filePath)) {
        // Avoid recursive dispatch if many queued files changed together.
        QTimer::singleShot(0, this, [this, batch = m_batch]() {
            if (batch == m_batch)
                finishOneCheck();
        });
        return;
    }
    item.updateInfo = effectiveUpdateInfo(item.updateInfo, source);
    const quint64 batch = m_batch;

    if (isReleaseUpdateInfo(item.updateInfo)) {
        const QString filePath = item.filePath;
        auto *checker = new ReleaseChecker(m_nam, this);
        connect(checker, &ReleaseChecker::checkFinished, this,
                [this, filePath, checker, batch, context = item.context](ReleaseChecker::Result result,
                                                                            const QString &ver, const QString &url) {
            checker->deleteLater();
            if (batch != m_batch)
                return;
            if (updateContext(filePath, loadUpdateSource(filePath)) != context || isPinned(filePath)) {
                finishOneCheck(); // the result belongs to the old source
                return;
            }
            const bool networkFailed = (result == ReleaseChecker::Result::NetworkFailed);
            CheckResult checked;
            checked.context = context;
            switch (result) {
            case ReleaseChecker::Result::UpdateAvailable:
                checked.state = UpdateState::UpdateAvailable;
                checked.newVersion = ver;
                checked.url = url;
                break;
            case ReleaseChecker::Result::ReleaseOnly:
                checked.state = UpdateState::ReleaseOnly;
                checked.newVersion = ver;
                break;
            case ReleaseChecker::Result::UpToDate:
                checked.state = UpdateState::UpToDate;
                break;
            case ReleaseChecker::Result::Failed:
            case ReleaseChecker::Result::NetworkFailed:
                checked.state = UpdateState::Failed;
                checked.reason = checker->errorText();
                break;
            }
            if (checked.state == UpdateState::UpdateAvailable)
                m_offers.insert(filePath, context);
            Q_EMIT itemChecked(filePath, checked);
            finishOneCheck(networkFailed);
        });
        checker->check(filePath, item.updateInfo, item.currentVersion);

    } else if (item.updateInfo.startsWith(QLatin1String("zsync|"))) {
        checkZsyncItem(item, batch);
    } else {
        finishOneCheck(); // source cleared while queued
    }
}

void AppImageUpdateManager::checkZsyncItem(const CheckItem &item, quint64 batch)
{
    const QString zsyncUrl = item.updateInfo.mid(6); // strip "zsync|"
    const QString filePath = item.filePath;

    QNetworkRequest request((QUrl(zsyncUrl)));
    request.setRawHeader("User-Agent", "AppImageManager-UpdateCheck/1.0");
    request.setRawHeader("Range", "bytes=0-8191");

    QNetworkReply *reply = m_nam->get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply, zsyncUrl, filePath, batch, context = item.context]() {
        reply->deleteLater();
        if (batch != m_batch)
            return;
        if (updateContext(filePath, loadUpdateSource(filePath)) != context || isPinned(filePath)) {
            finishOneCheck();
            return;
        }

        if (reply->error() != QNetworkReply::NoError) {
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QString reason = status == 404 ? i18n("The zsync file was not found") : reply->errorString();
            Q_EMIT itemChecked(filePath, { UpdateState::Failed, {}, {}, {}, reason, context });
            finishOneCheck(true);
            return;
        }

        QString remoteSha1;
        const QByteArray data = reply->readAll();
        for (const QByteArray &line : data.split('\n')) {
            const QByteArray trimmed = line.trimmed();
            if (trimmed.isEmpty()) break;
            if (trimmed.startsWith("SHA-1: "))
                remoteSha1 = QString::fromLatin1(trimmed.mid(7)).trimmed();
        }

        if (remoteSha1.isEmpty()) {
            const QString ver = i18n("New version available");
            m_offers.insert(filePath, context);
            Q_EMIT itemChecked(filePath, { UpdateState::UpdateAvailable, ver, zsyncUrl, {}, {}, context });
            finishOneCheck();
            return;
        }

        // Calculate local file hash asynchronously off the main GUI thread
        auto *watcher = new QFutureWatcher<QString>(this);
        connect(watcher, &QFutureWatcher<QString>::finished, this, [this, watcher, filePath, zsyncUrl, remoteSha1, batch, context]() {
            watcher->deleteLater();
            if (batch != m_batch)
                return;
            if (updateContext(filePath, loadUpdateSource(filePath)) != context || isPinned(filePath)) {
                finishOneCheck();
                return;
            }
            const QString localSha1 = watcher->result();
            if (localSha1 == remoteSha1) {
                Q_EMIT itemChecked(filePath, { UpdateState::UpToDate, {}, {}, {}, {}, context });
                finishOneCheck();
            } else {
                const QString ver = remoteSha1.left(8);
                m_offers.insert(filePath, context);
                Q_EMIT itemChecked(filePath, { UpdateState::UpdateAvailable, ver, zsyncUrl, {}, {}, context });
                finishOneCheck();
            }
        });

        watcher->setFuture(QtConcurrent::run(&AppImageUpdateManager::calculateFileSha1, filePath));
    });
}

QString AppImageUpdateManager::calculateFileSha1(const QString &filePath)
{
    QFile f(filePath);
    if (f.open(QIODevice::ReadOnly)) {
        QCryptographicHash hash(QCryptographicHash::Sha1);
        char buffer[4096];
        while (!f.atEnd()) {
            const qint64 read = f.read(buffer, sizeof(buffer));
            if (read > 0)
                hash.addData(QByteArrayView(buffer, read));
        }
        return QString::fromLatin1(hash.result().toHex());
    }
    qCWarning(AIM_LOG) << "calculateFileSha1: cannot open" << filePath << "-" << f.errorString();
    return QString();
}

void AppImageUpdateManager::finishOneCheck(bool networkFailed)
{
    if (networkFailed)  ++m_networkFailures;
    Q_EMIT checkProgress(m_checkTotal - m_pendingChecks + 1, m_checkTotal);
    if (--m_pendingChecks == 0) {
        m_timeoutTimer.stop();
        // A source can change after its check finishes but before the batch ends.
        int found = 0;
        const auto contexts = currentUpdateContexts(m_offers.keys());
        for (auto it = m_offers.cbegin(); it != m_offers.cend(); ++it) {
            if (!it.value().isEmpty() && it.value() == contexts.value(it.key()))
                ++found;
        }
        Q_EMIT checkingChanged();
        Q_EMIT checkFinished(found, m_networkFailures);
    } else {
        m_timeoutTimer.start(); // progress: the watchdog starts over
        checkNextItem();        // keeps kMaxParallelChecks running while the queue lasts
    }
}

void AppImageUpdateManager::downloadUpdate(const QString &filePath,
                                           const QString &url,
                                           const QString &displayName,
                                           const QString &appIconId,
                                           const QString &currentVersion,
                                           const QString &context)
{
    const auto source = loadUpdateSource(filePath);
    if (url.isEmpty() || context.isEmpty() || context != updateContext(filePath, source)
        || isPinned(filePath) || source.releaseOnly) {
        Q_EMIT downloadFinished(filePath, false, true);
        return;
    }
    m_replaced.insert(filePath, { currentVersion, context, source });
    if (!QUrl(url).path().endsWith(QLatin1String(".zsync"), Qt::CaseInsensitive)) {
        // Direct .AppImage download (release asset without a .zsync file, or a direct URL source).
        downloadBinary(filePath, QUrl(url), {}, displayName, appIconId);
        return;
    }
    m_replaced[filePath].control = QUrl(url);
    // zsync: reuse the blocks the installed file already has, download the rest.
    const QString newFile = filePath + QStringLiteral(".new");
    auto *zsync = new ZsyncDownloader(m_nam, filePath, QUrl(url), newFile, this);
    if (source.filtersReleases())
        zsync->requireSiblingTarget();
    zsync->setRequestGuard([this, filePath]() { return downloadCurrent(filePath); });
    connect(zsync, &ZsyncDownloader::progress, this, [this, filePath](int percent) {
        Q_EMIT downloadProgress(filePath, percent);
    });
    connect(zsync, &ZsyncDownloader::finished, this, [this, zsync, filePath, newFile, url, displayName, appIconId](bool ok) {
        zsync->deleteLater();
        if (ok) {
            swapAndFinalizeDownload(filePath, newFile, displayName, appIconId);
        } else if (!downloadCurrent(filePath)) {
            Q_EMIT downloadFinished(filePath, false, true);
        } else if (zsync->targetUrl().isValid()) {
            // Ranges not served, or the result didn't check out: the whole file instead.
            downloadBinary(filePath, zsync->targetUrl(), zsync->sha1(), displayName, appIconId);
        } else {
            startFullHttpDownload(filePath, url, displayName, appIconId);
        }
    });
    zsync->start();
}

void AppImageUpdateManager::startFullHttpDownload(const QString &filePath,
                                                  const QString &zsyncUrl,
                                                  const QString &displayName,
                                                  const QString &appIconId)
{
    // Step 1: Download the .zsync control metadata file to extract the target URL
    QNetworkRequest request((QUrl(zsyncUrl)));
    request.setRawHeader("User-Agent", "AppImageManager-UpdateCheck/1.0");
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);

    QNetworkReply *reply = m_nam->get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply, filePath, zsyncUrl, displayName, appIconId]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            qCWarning(AIM_LOG) << "Fallback: Failed to fetch .zsync control file:" << reply->errorString();
            downloadFailed(filePath);
            return;
        }

        const QByteArray data = reply->readAll();
        QString binaryUrlStr;
        QString remoteSha1;
        for (const QByteArray &line : data.split('\n')) {
            const QByteArray trimmed = line.trimmed();
            if (trimmed.isEmpty()) break; // headers end on first empty line
            if (trimmed.startsWith("URL:")) {
                binaryUrlStr = QString::fromUtf8(trimmed.mid(4)).trimmed();
                if (binaryUrlStr.startsWith(QLatin1Char(' ')))
                    binaryUrlStr = binaryUrlStr.mid(1).trimmed();
            } else if (trimmed.startsWith("SHA-1:")) {
                remoteSha1 = QString::fromLatin1(trimmed.mid(6)).trimmed();
            }
        }

        if (binaryUrlStr.isEmpty()) {
            qCWarning(AIM_LOG) << "Fallback: Could not find URL header in .zsync control file";
            downloadFailed(filePath);
            return;
        }

        // Resolve absolute URL
        const QUrl binaryUrl = QUrl(zsyncUrl).resolved(QUrl(binaryUrlStr));
        qCDebug(AIM_LOG) << "Fallback: resolved binary URL to" << binaryUrl.toString();

        if (!downloadCurrent(filePath)) {
            Q_EMIT downloadFinished(filePath, false, true);
            return;
        }
        downloadBinary(filePath, binaryUrl, remoteSha1, displayName, appIconId);
    });
}

void AppImageUpdateManager::downloadBinary(const QString &filePath,
                                           const QUrl &binaryUrl,
                                           const QString &remoteSha1,
                                           const QString &displayName,
                                           const QString &appIconId)
{
    // Both control-file fallback paths must enforce the same selection as delta.
    const auto &transfer = m_replaced.value(filePath);
    if (transfer.source.filtersReleases() && !transfer.control.isEmpty()
        && !ZsyncDownloader::isSiblingTarget(transfer.control, binaryUrl)) {
        downloadFailed(filePath);
        return;
    }
    // Stream the AppImage to <file>.new, verify SHA-1 when known, then swap.
    const QString newFile = filePath + QStringLiteral(".new");
    auto *file = new QFile(newFile, this);
    if (!file->open(QIODevice::WriteOnly)) {
        qCWarning(AIM_LOG) << "Fallback: Failed to open temp file for writing:" << newFile;
        file->deleteLater();
        downloadFailed(filePath);
        return;
    }

    QNetworkRequest binRequest(binaryUrl);
    binRequest.setRawHeader("User-Agent", "AppImageManager-UpdateCheck/1.0");
    binRequest.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);

    QNetworkReply *binReply = m_nam->get(binRequest);
    // Set when the server answers with a web page (login, error or landing page) instead of a
    // file, so it never replaces a working AppImage.
    auto notAnAppImage = std::make_shared<bool>(false);

    // Write chunks sequentially as they arrive to keep RAM footprint low
    connect(binReply, &QNetworkReply::readyRead, this, [binReply, file, notAnAppImage]() {
        if (file->pos() == 0 && ReleaseChecker::isNonBinaryContentType(
                binReply->header(QNetworkRequest::ContentTypeHeader).toString())) {
            *notAnAppImage = true;
            binReply->abort();
            return;
        }
        if (file->write(binReply->readAll()) < 0)
            binReply->abort(); // disk full or I/O error — abort early; finished() checks file->error()
    });

    connect(binReply, &QNetworkReply::downloadProgress, this, [this, filePath](qint64 bytesReceived, qint64 bytesTotal) {
        if (bytesTotal > 0) {
            int percent = static_cast<int>((bytesReceived * 100) / bytesTotal);
            Q_EMIT downloadProgress(filePath, percent);
        }
    });

    connect(binReply, &QNetworkReply::finished, this, [this, binReply, file, filePath, newFile, displayName, appIconId, remoteSha1, notAnAppImage]() {
        binReply->deleteLater();
        file->close();
        const bool fileWriteOk = (file->error() == QFile::NoError);
        file->deleteLater();

        if (*notAnAppImage) {
            qCWarning(AIM_LOG) << "Download for" << filePath << "returned"
                               << binReply->header(QNetworkRequest::ContentTypeHeader).toString()
                               << "instead of an AppImage; keeping the installed file.";
            QFile::remove(newFile);
            downloadFailed(filePath);
            return;
        }

        if (binReply->error() != QNetworkReply::NoError || !fileWriteOk) {
            qCWarning(AIM_LOG) << "Fallback: Binary download failed or write error:" << binReply->errorString();
            QFile::remove(newFile);
            downloadFailed(filePath);
            return;
        }

        // Verify SHA-1 hash if available in .zsync
        if (!remoteSha1.isEmpty()) {
            auto *watcher = new QFutureWatcher<QString>(this);
            connect(watcher, &QFutureWatcher<QString>::finished, this, [this, watcher, filePath, newFile, displayName, appIconId, remoteSha1]() {
                watcher->deleteLater();
                const QString localSha1 = watcher->result();
                if (localSha1 != remoteSha1) {
                    qCWarning(AIM_LOG) << "Fallback: Hash mismatch on downloaded file. Expected:" << remoteSha1 << "Got:" << localSha1;
                    QFile::remove(newFile);
                    downloadFailed(filePath);
                    return;
                }
                swapAndFinalizeDownload(filePath, newFile, displayName, appIconId);
            });
            watcher->setFuture(QtConcurrent::run(&AppImageUpdateManager::calculateFileSha1, newFile));
        } else {
            swapAndFinalizeDownload(filePath, newFile, displayName, appIconId);
        }
    });
}

bool AppImageUpdateManager::downloadCurrent(const QString &filePath) const
{
    const auto it = m_replaced.constFind(filePath);
    return it != m_replaced.cend() && it->context == updateContext(filePath, loadUpdateSource(filePath))
        && !isPinned(filePath);
}

void AppImageUpdateManager::downloadFailed(const QString &filePath)
{
    Q_EMIT downloadFinished(filePath, false, !downloadCurrent(filePath));
}

void AppImageUpdateManager::swapAndFinalizeDownload(const QString &filePath,
                                                   const QString &newFile,
                                                   const QString &displayName,
                                                   const QString &appIconId)
{
    // Successfully downloaded — rename old → .bak before swap so it
    // can be recovered if the process is killed between the two renames.
    const auto installed = m_replaced.value(filePath);
    if (!downloadCurrent(filePath)) {
        // A replacement or source edit during the download supersedes this update.
        QFile::remove(newFile);
        Q_EMIT downloadFinished(filePath, false, true);
        return;
    }
    if (installed.source.filtersReleases()) {
        // A matching name or sidecar is not proof that the server sent an AppImage.
        QFile payload(newFile);
        const QByteArray header = payload.open(QIODevice::ReadOnly) ? payload.read(11) : QByteArray();
        if (!header.startsWith("\x7f" "ELF") || (header.mid(8) != "AI\x01" && header.mid(8) != "AI\x02")) {
            payload.close();
            QFile::remove(newFile);
            downloadFailed(filePath);
            return;
        }
    }
    const QString bakFile = filePath + QStringLiteral(".bak");
    QFile::remove(bakFile); // remove stale bak from a previous crashed update
    if (!QFile::rename(filePath, bakFile) || !QFile::rename(newFile, filePath)) {
        QFile::rename(bakFile, filePath); // restore original if possible
        QFile::remove(newFile);
        qCWarning(AIM_LOG) << "Failed to swap updated AppImage:" << filePath;
        downloadFailed(filePath);
        return;
    }
    // Kept for "Restore Previous Version"; if it can't be kept, it goes as before.
    if (!keepPrevious(filePath, bakFile, installed.version, installed.source.installedTag))
        QFile::remove(bakFile);

    QFile fileObj(filePath);
    fileObj.setPermissions(fileObj.permissions()
        | QFileDevice::ExeUser | QFileDevice::ExeGroup | QFileDevice::ExeOther);

    if (m_completionNotifications) {
        auto *n = new KNotification(QStringLiteral("updateDownloaded"),
                                    KNotification::CloseOnTimeout, this);
        n->setTitle(i18n("Update Completed"));
        n->setText(i18n("%1 has been updated successfully.", displayName));
        n->setIconName(appIconId.isEmpty() ? QStringLiteral("application-x-executable") : appIconId);
        n->sendEvent();
    }

    Q_EMIT downloadFinished(filePath, true, false);
}
