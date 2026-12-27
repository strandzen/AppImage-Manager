// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2024 AppImage Manager Contributors
#pragma once

#include "../core/checkresults.h"
#include "../core/updatesource.h"
#include "appimagemanager_qml_export.h"
#include <QHash>
#include <QObject>
#include <QTimer>
#include <QUrl>
#include <QQueue>

class QNetworkAccessManager;

// Handles update checking (release sources via ReleaseChecker — GitHub, Forgejo/Codeberg, direct
// URL — and plain zsync|, after applying the user's per-AppImage source from updatesource.h) and
// in-place downloading: .zsync URLs with the built-in zsync (ZsyncDownloader: only the blocks the
// installed file lacks; a full download if that fails), anything else as a plain HTTP download that is refused when the server sends a web
// page instead of a file.
//
// Lifecycle:
//   1. Call checkForUpdates(items) to start a batch check.
//      Up to 6 items are checked at once.
//      checkFinished is emitted when all checks resolve, or with -1 when none finished for 30 s.
//   2. Call downloadUpdate(...) per file to start a zsync or plain HTTP download.
//      downloadProgress emits as bytes arrive; downloadFinished on exit.
//
// Thread: all signals are emitted on the main thread.
class APPIMAGEMANAGER_EXPORT AppImageUpdateManager : public QObject
{
    Q_OBJECT
public:
    struct CheckItem {
        QString filePath;
        QString updateInfo;
        QString currentVersion;
        QString displayName;
        QString appIconId;
        QString context = {};
    };

    explicit AppImageUpdateManager(QNetworkAccessManager *nam, QObject *parent = nullptr);

    bool isChecking() const { return m_pendingChecks > 0; }
    // "Update Completed" notification per AppImage (on by default; the daemon sends one summary).
    void setCompletionNotifications(bool enabled) { m_completionNotifications = enabled; }

    void checkForUpdates(const QList<CheckItem> &items);
    // url: a .zsync control file or a direct .AppImage download.
    // currentVersion: the version being replaced; the replaced file is kept (previousversion.h).
    void downloadUpdate(const QString &filePath,
                        const QString &url,
                        const QString &displayName,
                        const QString &appIconId,
                        const QString &currentVersion,
                        const QString &context);

Q_SIGNALS:
    void checkingChanged();
    // done = items of the current batch finished so far, total = items with an update source.
    void checkProgress(int done, int total);
    // updatesFound >= 0: batch complete. -1: timed out.
    void checkFinished(int updatesFound, int networkFailures);
    // Once per checked item. Only UpdateAvailable carries a download URL.
    void itemChecked(const QString &filePath, const CheckResult &result);
    void downloadProgress(const QString &filePath, int percent);
    // success=true: new file is in place; success=false: old file preserved.
    // Superseded offers must be discarded, even when a retry would otherwise be possible.
    void downloadFinished(const QString &filePath, bool success, bool superseded);

private:
    void checkZsyncItem(const CheckItem &item, quint64 batch);
    void finishOneCheck(bool networkFailed = false);
    void startFullHttpDownload(const QString &filePath,
                               const QString &zsyncUrl,
                               const QString &displayName,
                               const QString &appIconId);
    void downloadBinary(const QString &filePath,
                        const QUrl &binaryUrl,
                        const QString &remoteSha1,
                        const QString &displayName,
                        const QString &appIconId);
    static QString calculateFileSha1(const QString &filePath);
    void swapAndFinalizeDownload(const QString &filePath,
                                 const QString &newFile,
                                 const QString &displayName,
                                 const QString &appIconId);

    void checkNextItem();
    bool downloadCurrent(const QString &filePath) const;
    void downloadFailed(const QString &filePath);

    struct InstalledFile {
        QString version;
        QString context;
        UpdateSource source;
        QUrl control = {};
    };
    QHash<QString, InstalledFile> m_replaced;

    QNetworkAccessManager *m_nam;
    int m_pendingChecks    = 0;
    QHash<QString, QString> m_offers; // path -> context at check time
    int m_networkFailures  = 0;
    int m_checkTotal       = 0;
    QTimer m_timeoutTimer;
    bool m_completionNotifications = true;
    quint64 m_batch = 0; // bumped per batch and on timeout; stale replies compare against it
    QQueue<CheckItem> m_checkQueue;
};
