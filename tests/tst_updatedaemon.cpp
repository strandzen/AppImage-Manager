// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2024 AppImage Manager Contributors
//
// The daemon's check schedule (pure functions, no D-Bus, tray or network) and the
// tray window's model.

#include "../src/core/updatedaemon.h"
#include "../src/gui/traymodel.h"
#include "../src/core/updatesource.h"
#include "../src/gui/appimageupdate.h"
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include "../src/core/checkresults.h"
#include "../src/core/previousversion.h"

#include <KConfigGroup>
#include <KSharedConfig>
#include <QStandardPaths>

#include <future>
#include <QFile>
#include <QTemporaryDir>
#include <QSignalSpy>
#include <QTest>

class TstUpdateDaemon : public QObject
{
    Q_OBJECT

    static TrayModel::Item item(const QString &path, const QString &name, const QString &version)
    {
        TrayModel::Item item;
        item.path = path;
        item.name = name;
        item.version = version;
        return item;
    }

    const QDateTime now = QDateTime(QDate(2026, 11, 15), QTime(12, 0), QTimeZone::UTC);

private Q_SLOTS:
    void batchReload()
    {
        QStandardPaths::setTestModeEnabled(true);
        QTemporaryDir dir;
        const QString key = QStringLiteral("Batch.AppImage");
        const auto path = dir.filePath(key);
        QVERIFY(QFile(path).open(QIODevice::WriteOnly));
        auto source = parseUpdateSourceInput(QStringLiteral("o/r"));
        saveUpdateSource(path, source);
        saveCheckResult(key, {});
        UpdateDaemon daemon;
        auto *tray = daemon.findChild<TrayModel *>();
        auto *manager = daemon.findChild<AppImageUpdateManager *>();
        QVERIFY(tray && manager);
        tray->upsert(item(path, key, QStringLiteral("1")));
        tray->setChecking(true);
        CheckResult result{UpdateState::UpdateAvailable, QStringLiteral("2"), QStringLiteral("https://x/a"),
                           QStringLiteral("1"), {}, updateContext(path, source)};
        manager->itemChecked(path, result);
        daemon.ReloadState(); // unrelated edit, no result on disk yet
        QCOMPARE(tray->updateCount(), 1);
        source.tagPrefix = QStringLiteral("other-");
        saveUpdateSource(path, source);
        manager->checkFinished(0, 0); // completion beats the next ReloadState
        QCOMPARE(tray->updateCount(), 0);
        QVERIFY(tray->item(path)->url.isEmpty());
        QVERIFY(!loadCheckResults().contains(key));

        // A fresh installation can have different embedded version and tag.
        result = {UpdateState::UpToDate, {}, {}, QStringLiteral("other-v2.1"), {}, updateContext(path, source)};
        saveCheckResult(key, result);
        tray->upsert(item(path, key, QStringLiteral("2.1")));
        daemon.ReloadState();
        QCOMPARE(tray->item(path)->state, TrayModel::UpToDate);
        saveCheckResult(key, {});
        saveUpdateSource(path, {});
    }

    void intervals()
    {
        QCOMPARE(UpdateDaemon::intervalDays(0, 7), 0);   // Never
        QCOMPARE(UpdateDaemon::intervalDays(1, 7), 1);   // Daily
        QCOMPARE(UpdateDaemon::intervalDays(2, 7), 7);   // Weekly
        QCOMPARE(UpdateDaemon::intervalDays(3, 7), 30);  // Monthly
        QCOMPARE(UpdateDaemon::intervalDays(4, 45), 45); // Custom
        QCOMPARE(UpdateDaemon::intervalDays(4, 0), 1);   // Custom, never below a day
    }

    void neverChecked_isDueNow()
    {
        QVERIFY(UpdateDaemon::isDue(now, QDateTime(), 1, 7));
        QCOMPARE(UpdateDaemon::nextCheck(now, QDateTime(), 1, 7), now);
    }

    void never_isNeverDue()
    {
        QVERIFY(!UpdateDaemon::isDue(now, QDateTime(), 0, 7));
        QVERIFY(!UpdateDaemon::nextCheck(now, now.addDays(-400), 0, 7).isValid());
    }

    void dueAfterTheInterval()
    {
        // Survives restarts: only the stored last check matters, not the daemon's uptime.
        QVERIFY(!UpdateDaemon::isDue(now, now.addSecs(-3600), 1, 7));
        QVERIFY(UpdateDaemon::isDue(now, now.addDays(-1), 1, 7));
        QVERIFY(!UpdateDaemon::isDue(now, now.addDays(-6), 2, 7));
        QVERIFY(UpdateDaemon::isDue(now, now.addDays(-7), 2, 7));
    }

    void longIntervals()
    {
        // Longer than a QTimer can wait (24.8 days): the schedule is not a timer any more.
        QVERIFY(!UpdateDaemon::isDue(now, now.addDays(-29), 3, 7));
        QVERIFY(UpdateDaemon::isDue(now, now.addDays(-30), 3, 7));
        QCOMPARE(UpdateDaemon::nextCheck(now, now, 4, 90), now.addDays(90));
    }

    void trayModel_sortedCountsAndStates()
    {
        TrayModel model;
        QSignalSpy summary(&model, &TrayModel::summaryChanged);
        model.upsert(item(QStringLiteral("/a/Zed.AppImage"), QStringLiteral("Zed"), QStringLiteral("1.0")));
        model.upsert(item(QStringLiteral("/a/Alpha.AppImage"), QStringLiteral("Alpha"), QStringLiteral("2.0")));
        QCOMPARE(model.items().size(), 2);
        QCOMPARE(model.items().first().name, QStringLiteral("Alpha"));
        QVERIFY(summary.count() >= 2);

        model.setState(QStringLiteral("/a/Zed.AppImage"), TrayModel::UpdateAvailable, QStringLiteral("1.1"), QStringLiteral("https://x/zed"));
        QCOMPARE(model.updateCount(), 1);
        model.setState(QStringLiteral("/a/Zed.AppImage"), TrayModel::Updating, QStringLiteral("1.1"), QStringLiteral("https://x/zed"));
        QCOMPARE(model.updateCount(), 0);
        QCOMPARE(model.updatingCount(), 1);
        model.setProgress(QStringLiteral("/a/Zed.AppImage"), 40);
        QCOMPARE(model.item(QStringLiteral("/a/Zed.AppImage"))->progress, 40);

        model.remove(QStringLiteral("/a/Alpha.AppImage"));
        QCOMPARE(model.items().size(), 1);
        QVERIFY(!model.item(QStringLiteral("/a/Alpha.AppImage")));
    }

    void checkResults_roundTrip()
    {
        QStandardPaths::setTestModeEnabled(true);
        QHash<QString, CheckResult> results;
        results.insert(QStringLiteral("a.AppImage"), { UpdateState::UpdateAvailable, QStringLiteral("2.0"),
                                                       QStringLiteral("https://x/a"), QStringLiteral("1.0"), {} });
        results.insert(QStringLiteral("b.AppImage"), { UpdateState::Failed, {}, {}, QStringLiteral("3.1"),
                                                       QStringLiteral("Repository not found") });
        results.insert(QStringLiteral("c.AppImage"), { UpdateState::NotChecked, {}, {}, QStringLiteral("1"), {} });
        saveCheckResults(results);

        const auto loaded = loadCheckResults();
        QCOMPARE(loaded.size(), 2); // NotChecked is not stored
        QCOMPARE(loaded.value(QStringLiteral("a.AppImage")).url, QStringLiteral("https://x/a"));
        QCOMPARE(loaded.value(QStringLiteral("b.AppImage")).reason, QStringLiteral("Repository not found"));

        // One entry; a state that is not stored removes it.
        saveCheckResult(QStringLiteral("a.AppImage"), {});
        QVERIFY(!loadCheckResults().contains(QStringLiteral("a.AppImage")));

        // 2.1.0 wrote four fields, without the reason.
        KSharedConfig::openStateConfig(QStringLiteral("appimagemanagerstaterc"))->group(QStringLiteral("TrayResults"))
            .writeEntry("old.AppImage", QStringList{ QStringLiteral("1"), {}, {}, QStringLiteral("0.5") });
        QCOMPARE(loadCheckResults().value(QStringLiteral("old.AppImage")).state, UpdateState::UpToDate);

        const QDateTime when = QDateTime::currentDateTimeUtc();
        saveLastCheck(when);
        QCOMPARE(loadLastCheck().toSecsSinceEpoch(), when.toSecsSinceEpoch());
        QVERIFY(!formatCheckTime(when).isEmpty());
        QVERIFY(formatCheckTime(QDateTime()).isEmpty());
    }

    void noticeDuringDaemonBatch()
    {
        QStandardPaths::setTestModeEnabled(true);
        QTemporaryDir dir;
        const QString key = QStringLiteral("AlertBatch.AppImage");
        const auto path = dir.filePath(key);
        QVERIFY(QFile(path).open(QIODevice::WriteOnly));
        auto source = parseUpdateSourceInput(QStringLiteral("o/r"));
        saveUpdateSource(path, source);
        saveCheckResult(key, {});
        UpdateDaemon daemon;
        auto *tray = daemon.findChild<TrayModel *>();
        auto *manager = daemon.findChild<AppImageUpdateManager *>();
        QVERIFY(tray && manager);
        tray->upsert(item(path, key, QStringLiteral("1")));
        tray->setChecking(true);
        manager->itemChecked(path, {UpdateState::UpdateAvailable, QStringLiteral("v2"),
                                    QStringLiteral("https://x/a"), {}, {}, updateContext(path, source)});
        source.releaseOnly = true;
        saveUpdateSource(path, source);
        manager->checkFinished(0, 0);
        QCOMPARE(tray->updateCount(), 0);
        QVERIFY(tray->item(path)->url.isEmpty());
        QVERIFY(!loadCheckResults().contains(key));
        tray->setChecking(true);
        manager->itemChecked(path, {UpdateState::ReleaseOnly, QStringLiteral("v2"), {}, {}, {}, updateContext(path, source)});
        daemon.ReloadState();
        QCOMPARE(tray->item(path)->state, TrayModel::ReleaseOnly);
        markReleaseSeen(key, releasePage(source, QStringLiteral("v2")));
        manager->checkFinished(0, 0);
        QCOMPARE(loadCheckResults().value(key).state, UpdateState::ReleaseOnly);
        saveCheckResult(key, {});
        saveUpdateSource(path, {});
    }

    void releaseAlerts()
    {
        QStandardPaths::setTestModeEnabled(true);
        QTemporaryDir dir;
        const auto path = dir.filePath(QStringLiteral("Notice.AppImage"));
        QVERIFY(QFile(path).open(QIODevice::WriteOnly));
        const QString key = QStringLiteral("Notice.AppImage");
        const QString tag = QStringLiteral("v3");
        auto source = parseUpdateSourceInput(QStringLiteral("o/r"));
        source.releaseOnly = true;
        saveUpdateSource(path, source);
        const auto page = releasePage(source, tag);
        auto seen = KSharedConfig::openStateConfig(QStringLiteral("appimagemanagerstaterc"))
                        ->group(QStringLiteral("ReleaseAnnouncements"));
        seen.deleteEntry(key);
        seen.sync();
        QVERIFY(markReleaseSeen(key, page));
        QVERIFY(!markReleaseSeen(key, page));
        QVERIFY(markReleaseSeen(key, releasePage(source, QStringLiteral("v4"))));
        QVERIFY(!markReleaseSeen(key, page));
        QVERIFY(!markReleaseSeen(key, releasePage(source, QStringLiteral("v4"))));

        UpdateDaemon daemon;
        auto *model = daemon.findChild<TrayModel *>();
        auto *manager = daemon.findChild<AppImageUpdateManager *>();
        QVERIFY(model && manager);
        model->upsert(item(path, QStringLiteral("Notice"), QStringLiteral("1")));
        saveCheckResult(key, { UpdateState::UpToDate, {}, {}, QStringLiteral("1"), {} });
        daemon.ReloadState();
        QCOMPARE(model->item(path)->state, TrayModel::NotChecked);
        saveCheckResult(key, { UpdateState::ReleaseOnly, tag, {}, QStringLiteral("1"), {} });
        daemon.ReloadState();
        QCOMPARE(model->item(path)->state, TrayModel::NotChecked);
        saveCheckResult(key, { UpdateState::ReleaseOnly, tag, {}, QStringLiteral("1"), {}, updateContext(path, source) });
        daemon.ReloadState();
        QCOMPARE(model->item(path)->state, TrayModel::ReleaseOnly);
        QCOMPARE(model->updateCount(), 0);
        QVERIFY(!markReleaseSeen(key, page));
        const auto row = QJsonDocument::fromJson(daemon.State().toUtf8()).object()
                             .value(QStringLiteral("items")).toArray().first().toObject();
        QCOMPARE(row.value(QStringLiteral("releasePage")).toString(), page);
        QCOMPARE(row.value(QStringLiteral("newVersion")).toString(), tag);
        QSignalSpy downloads(manager, &AppImageUpdateManager::downloadFinished);
        daemon.updateAll();
        QCOMPARE(model->updatingCount(), 0);
        model->setState(path, TrayModel::UpdateAvailable, tag, QStringLiteral("https://x/stale"));
        daemon.updateAll();
        QCOMPARE(model->updatingCount(), 0);
        QCOMPARE(downloads.size(), 0);
        QCOMPARE(model->updateCount(), 0);
        saveCheckResult(key, {});
        daemon.ReloadState();
        QCOMPARE(model->item(path)->state, TrayModel::NotChecked);
        saveUpdateSource(path, {});
    }

    void renameKeepsAnnouncement()
    {
        QStandardPaths::setTestModeEnabled(true);
        QTemporaryDir dir;
        const QString from = QStringLiteral("NoticeBefore.AppImage");
        const QString to = QStringLiteral("NoticeAfter.AppImage");
        auto source = parseUpdateSourceInput(QStringLiteral("o/r"));
        source.releaseOnly = true;
        const QString page = releasePage(source, QStringLiteral("v2"));
        QVERIFY(QFile(dir.filePath(from)).open(QIODevice::WriteOnly));
        saveUpdateSource(dir.filePath(from), source);
        const auto previousPage = releasePage(source, QStringLiteral("v1"));
        markReleaseSeen(from, previousPage);
        markReleaseSeen(from, page);
        QVERIFY(QFile::rename(dir.filePath(from), dir.filePath(to)));
        const auto reconcile = [path = dir.filePath(to)]() { return reconcileUpdateSource(path); };
        auto dashboard = std::async(std::launch::async, reconcile);
        auto daemon = std::async(std::launch::async, reconcile);
        QVERIFY(dashboard.get() != daemon.get()); // exactly one client moves the history
        QVERIFY(!markReleaseSeen(to, page));
        QVERIFY(!markReleaseSeen(to, previousPage));
        QVERIFY(markReleaseSeen(to, releasePage(source, QStringLiteral("v3"))));
        saveUpdateSource(dir.filePath(to), {});
    }

    void successfulImportedUpdate()
    {
        QStandardPaths::setTestModeEnabled(true);
        QTemporaryDir dir;
        const QString key = QStringLiteral("TraySuccess.AppImage");
        const QString path = dir.filePath(key);
        QVERIFY(QFile(path).open(QIODevice::WriteOnly));
        QFile binary(dir.filePath(QStringLiteral("Download.AppImage")));
        QVERIFY(binary.open(QIODevice::WriteOnly));
        binary.write(QByteArray::fromHex("7f454c4602010100414902"));
        binary.close();
        auto source = parseUpdateSourceInput(QStringLiteral("o/r"));
        source.tagPrefix = QStringLiteral("daily-");
        saveUpdateSource(path, source);
        saveInstalledTag(path, QStringLiteral("daily-1"));
        UpdateDaemon daemon;
        auto *model = daemon.findChild<TrayModel *>();
        auto *manager = daemon.findChild<AppImageUpdateManager *>();
        QVERIFY(model && manager);
        auto row = item(path, QStringLiteral("Before reread"), QStringLiteral("daily-1"));
        row.state = TrayModel::UpdateAvailable;
        row.newVersion = QStringLiteral("daily-2");
        row.metadataVersion = QStringLiteral("Unknown");
        row.url = QUrl::fromLocalFile(binary.fileName()).toString();
        row.context = updateContext(path, loadUpdateSource(path));
        model->upsert(row);
        QSignalSpy done(manager, &AppImageUpdateManager::downloadFinished);
        daemon.updateAll();
        QTRY_COMPARE(done.size(), 1);
        QVERIFY(done.first().at(1).toBool());
        QTRY_VERIFY(model->item(path)->name != row.name);
        const auto saved = loadCheckResults().value(key);
        QCOMPARE(saved.versionAtCheck, row.newVersion);
        QCOMPARE(saved.context, updateContext(path, loadUpdateSource(path)));
        QCOMPARE(model->item(path)->state, TrayModel::UpToDate);
        QCOMPARE(model->item(path)->version, row.newVersion);
        QVERIFY(restorePrevious(path, row.newVersion));
        QCOMPARE(loadUpdateSource(path).installedTag, row.version);
        forgetPrevious(path);
        saveUpdateSource(path, {});
        saveCheckResult(key, {});
    }

    void trayTracksManualTag()
    {
        QStandardPaths::setTestModeEnabled(true);
        const QString path = QStringLiteral("/apps/Tagged.AppImage");
        auto row = item(path, QStringLiteral("Tagged"), QStringLiteral("Unknown"));
        row.metadataVersion = row.version;
        UpdateDaemon daemon;
        auto *model = daemon.findChild<TrayModel *>();
        QVERIFY(model);
        model->upsert(row);
        saveUpdateSource(path, parseUpdateSourceInput(QStringLiteral("o/r")));
        saveInstalledTag(path, QStringLiteral("dev-9"));
        daemon.ReloadState();
        QCOMPARE(model->item(path)->version, QStringLiteral("dev-9"));
        saveUpdateSource(path, {});
        daemon.ReloadState();
        QCOMPARE(model->item(path)->version, row.metadataVersion);
    }

    void supersededDownload_data()
    {
        QTest::addColumn<QString>("change");
        QTest::newRow("channel") << QStringLiteral("channel");
        QTest::newRow("file") << QStringLiteral("file");
        QTest::newRow("retryable error") << QStringLiteral("retry");
        QTest::newRow("notices only") << QStringLiteral("notices");
    }

    void supersededDownload()
    {
        QFETCH(QString, change);
        QStandardPaths::setTestModeEnabled(true);
        QTemporaryDir dir;
        const QString key = QStringLiteral("During.AppImage");
        const QString path = dir.filePath(key);
        QFile installed(path);
        QVERIFY(installed.open(QIODevice::WriteOnly));
        installed.write("original");
        installed.close();
        QFile asset(dir.filePath(QStringLiteral("Asset.AppImage")));
        const bool retry = change == QLatin1String("retry");
        if (!retry) {
            QVERIFY(asset.open(QIODevice::WriteOnly));
            asset.write("old channel");
            asset.close();
        }
        auto source = parseUpdateSourceInput(QStringLiteral("o/r"));
        source.tagPrefix = QStringLiteral("beta-");
        saveUpdateSource(path, source);
        UpdateDaemon daemon;
        auto *model = daemon.findChild<TrayModel *>();
        auto *manager = daemon.findChild<AppImageUpdateManager *>();
        QVERIFY(model && manager);
        model->upsert(item(path, key, QStringLiteral("1")));
        saveCheckResult(key, { UpdateState::UpdateAvailable, QStringLiteral("beta-2"),
                              QUrl::fromLocalFile(asset.fileName()).toString(), QStringLiteral("1"), {},
                              updateContext(path, source) });
        daemon.ReloadState();
        QCOMPARE(model->updateCount(), 1);
        QSignalSpy done(manager, &AppImageUpdateManager::downloadFinished);
        daemon.updateAll();
        QCOMPARE(model->updatingCount(), 1);
        if (change == QLatin1String("file")) {
            QVERIFY(installed.open(QIODevice::WriteOnly));
            installed.write("replacement");
            installed.close();
        } else if (!retry) {
            if (change == QLatin1String("notices"))
                source.releaseOnly = true;
            else
                source.tagPrefix = QStringLiteral("stable-");
            saveUpdateSource(path, source);
            saveCheckResult(key, {});
            daemon.ReloadState();
        }
        QTRY_COMPARE(done.size(), 1);
        QVERIFY(!done.first().at(1).toBool());
        QCOMPARE(done.first().at(2).toBool(), !retry);
        QCOMPARE(model->updateCount(), retry ? 1 : 0);
        QCOMPARE(model->item(path)->url.isEmpty(), !retry);
        QCOMPARE(loadCheckResults().contains(key), retry);
        if (!retry) {
            daemon.ReloadState();
            daemon.updateAll();
            QCOMPARE(model->updatingCount(), 0);
            QCOMPARE(done.size(), 1);
        }
        QVERIFY(installed.open(QIODevice::ReadOnly));
        QCOMPARE(installed.readAll(), change == QLatin1String("file") ? QByteArray("replacement") : QByteArray("original"));
        QVERIFY(loadUpdateSource(path).installedTag.isEmpty());
        saveCheckResult(key, {});
        saveUpdateSource(path, {});
    }

    void trayModel_updatesFirst()
    {
        TrayModel model;
        model.upsert(item(QStringLiteral("/a/A.AppImage"), QStringLiteral("A"), QStringLiteral("1")));
        model.upsert(item(QStringLiteral("/a/B.AppImage"), QStringLiteral("B"), QStringLiteral("1")));
        model.upsert(item(QStringLiteral("/a/C.AppImage"), QStringLiteral("C"), QStringLiteral("1")));
        model.setState(QStringLiteral("/a/A.AppImage"), TrayModel::NoSource);
        model.setState(QStringLiteral("/a/C.AppImage"), TrayModel::UpdateAvailable, QStringLiteral("2"), QStringLiteral("u"));
        QCOMPARE(model.items().at(0).name, QStringLiteral("C")); // update first
        QCOMPARE(model.items().at(2).name, QStringLiteral("A")); // no source last
    }

    void trayModel_scheduleText()
    {
        TrayModel model;
        QVERIFY(model.scheduleText().contains(QStringLiteral("Not checked")));
        model.setSchedule(QDateTime::currentDateTimeUtc(), QDateTime::currentDateTimeUtc().addDays(1));
        QVERIFY(model.scheduleText().contains(QStringLiteral("Checked")));
        QVERIFY(model.scheduleText().contains(QStringLiteral("tomorrow")));
    }
};

QTEST_GUILESS_MAIN(TstUpdateDaemon)
#include "tst_updatedaemon.moc"
