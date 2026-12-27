// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2024 AppImage Manager Contributors

#include "../src/core/appsettings.h"
#include "../src/gui/appimageupdate.h"
#include "../src/gui/appimageiconprovider.h"
#include "../src/gui/appimagelistmodel.h"
#include "../src/gui/appimagesortfiltermodel.h"

#include <QDir>
#include <QFile>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>

namespace {
// Drop a stub *.AppImage of the requested size into `dir`.
QString writeStub(const QString &dir, const QString &name, qint64 bytes)
{
    const QString path = dir + QLatin1Char('/') + name;
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        qFatal("writeStub: cannot create %s", qPrintable(path));
    if (bytes > 0)
        f.resize(bytes);
    f.close();
    return path;
}
}

class TstAppImageListModel : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_tmp;
    AppImageIconProvider *m_provider = nullptr;
    AppImageListModel *m_model = nullptr;
    AppImageSortFilterModel *m_proxy = nullptr;

private Q_SLOTS:
    void initTestCase()
    {
        QStandardPaths::setTestModeEnabled(true);
        QVERIFY(m_tmp.isValid());
    }

    void init()
    {
        // Fresh tempdir per test so writes from earlier tests don't leak.
        QDir(m_tmp.path()).removeRecursively();
        QDir().mkpath(m_tmp.path());

        AppSettings::instance()->setApplicationsPath(m_tmp.path());

        m_provider = new AppImageIconProvider;
        m_model = new AppImageListModel(m_provider);
        m_proxy = new AppImageSortFilterModel;
        m_proxy->setSourceModel(m_model);
    }

    void cleanup()
    {
        delete m_proxy;
        delete m_model;
        delete m_provider;
        m_proxy = nullptr;
        m_model = nullptr;
        m_provider = nullptr;
    }

    // ── Scan + scanning state ────────────────────────────────────────────────

    void scan_emitsInsertsAndSettlesScanning()
    {
        writeStub(m_tmp.path(), QStringLiteral("Alpha-1.0.AppImage"), 100);
        writeStub(m_tmp.path(), QStringLiteral("Beta-2.0.AppImage"), 200);
        writeStub(m_tmp.path(), QStringLiteral("Gamma-3.0.AppImage"), 50);

        QSignalSpy insertSpy(m_model, &AppImageListModel::rowsInserted);
        QSignalSpy scanningSpy(m_model, &AppImageListModel::scanningChanged);

        m_model->scan();

        QCOMPARE(m_model->rowCount(), 3);
        QVERIFY(insertSpy.count() >= 1);

        // Reader on zero-byte stubs returns invalid AppImageInfo; metadataLoaded
        // still flips to true via the worker path. Wait for scanning → false.
        QTRY_VERIFY_WITH_TIMEOUT(!m_model->isScanning(), 5000);
        QVERIFY(scanningSpy.count() >= 1);
    }

    void githubOptionsRoundTrip()
    {
        writeStub(m_tmp.path(), QStringLiteral("Options.AppImage"), 100);
        m_model->scan();
        QTRY_VERIFY(!m_model->isScanning());
        const QVariantMap options{
            { QStringLiteral("tagPrefix"), QStringLiteral("dev-") },
            { QStringLiteral("assetPattern"), QStringLiteral("Editor-*.AppImage") },
        };
        QVERIFY(m_proxy->setUpdateSource(0, QStringLiteral("o/r"), {}, true, options));
        const auto saved = m_proxy->updateSource(0);
        for (auto it = options.begin(); it != options.end(); ++it)
            QCOMPARE(saved.value(it.key()), it.value());
        QVERIFY(m_proxy->setUpdateSource(0, {}, {}, false));
        QVERIFY(m_proxy->updateSource(0).value(QStringLiteral("tagPrefix")).toString().isEmpty());
    }

    void importedTagRoundTrip()
    {
        const QString path = writeStub(m_tmp.path(), QStringLiteral("Imported.AppImage"), 100);
        m_model->scan();
        QTRY_VERIFY(!m_model->isScanning());
        const auto initial = m_proxy->updateSource(0);
        QVERIFY(initial.value(QStringLiteral("canSetTag")).toBool());
        const QString tag = QStringLiteral("daily-42");
        QVariantMap options{
            { QStringLiteral("tagPrefix"), QStringLiteral("daily-") },
            { QStringLiteral("installedTag"), tag },
            { QStringLiteral("fileIdentity"), initial.value(QStringLiteral("fileIdentity")) },
        };
        const QString repo = QStringLiteral("o/r");
        QVERIFY(m_proxy->setUpdateSource(0, repo, {}, false, options));
        QCOMPARE(m_proxy->itemData(0).value(QStringLiteral("version")).toString(), tag);
        QCOMPARE(m_proxy->updateSource(0).value(QStringLiteral("installedTag")).toString(), tag);
        options[QStringLiteral("installedTag")] = QStringLiteral("wrong-1");
        QVERIFY(!m_proxy->setUpdateSource(0, repo, {}, false, options));
        QCOMPARE(m_proxy->itemData(0).value(QStringLiteral("version")).toString(), tag);
        options[QStringLiteral("installedTag")] = QString();
        QVERIFY(m_proxy->setUpdateSource(0, repo, {}, false, options));
        QVERIFY(m_proxy->itemData(0).value(QStringLiteral("version")).toString() != tag);
        QVERIFY(QFile::resize(path, 150));
        options[QStringLiteral("installedTag")] = tag;
        QVERIFY(!m_proxy->setUpdateSource(0, repo, {}, false, options)); // dialog for the old file
        QVERIFY(m_proxy->setUpdateSource(0, {}, {}, false));
    }

    void supersededOfferCannotBeRetried()
    {
        const auto path = writeStub(m_tmp.path(), QStringLiteral("Changed.AppImage"), 100);
        m_model->scan();
        QTRY_VERIFY(!m_model->isScanning());
        QVERIFY(m_proxy->setUpdateSource(0, QStringLiteral("o/r"), {}, false));
        auto *manager = m_model->findChild<AppImageUpdateManager *>();
        QVERIFY(manager);
        QTemporaryDir downloads;
        const auto asset = writeStub(downloads.path(), QStringLiteral("Other.AppImage"), 200);
        manager->itemChecked(path, { UpdateState::UpdateAvailable, QStringLiteral("v2"),
            QUrl::fromLocalFile(asset).toString(), {}, {}, updateContext(path, loadUpdateSource(path)) });
        QSignalSpy done(manager, &AppImageUpdateManager::downloadFinished);
        m_model->downloadUpdate(0);
        QVERIFY(QFile::resize(path, 150));
        QTRY_COMPARE(done.size(), 1);
        QVERIFY(done.first().at(2).toBool());
        QCOMPARE(m_model->updateCount(), 0);
        QVERIFY(!m_model->hasPendingUpdate(0));
        m_model->downloadUpdate(0);
        QCOMPARE(done.size(), 1);
        QCOMPARE(QFileInfo(path).size(), 150);
        QVERIFY(m_proxy->setUpdateSource(0, {}, {}, false));
    }

    void notificationIsNotAnUpdate()
    {
        const auto path = writeStub(m_tmp.path(), QStringLiteral("Alert.AppImage"), 100);
        m_model->scan();
        QTRY_VERIFY(!m_model->isScanning());
        QVERIFY(m_proxy->setUpdateSource(0, QStringLiteral("o/r"), {}, false,
                                         { { QStringLiteral("releaseOnly"), true } }));
        QVERIFY(m_proxy->updateSource(0).value(QStringLiteral("releaseOnly")).toBool());
        auto *manager = m_model->findChild<AppImageUpdateManager *>();
        QVERIFY(manager);
        manager->itemChecked(path, { UpdateState::ReleaseOnly, QStringLiteral("v2"), {}, {}, {} });
        QCOMPARE(m_model->releaseOnlyCount(), 1);
        QCOMPARE(m_model->updateCount(), 0);
        QVERIFY(!m_model->hasPendingUpdate(0));
        const auto item = m_model->itemData(0);
        QVERIFY(!item.value(QStringLiteral("updateAvailable")).toBool());
        QCOMPARE(item.value(QStringLiteral("releasePage")).toString(), QStringLiteral("https://github.com/o/r/releases/tag/v2"));
        QSignalSpy downloads(manager, &AppImageUpdateManager::downloadFinished);
        m_model->downloadUpdate(0);
        QCOMPARE(downloads.size(), 0);
        QVERIFY(m_proxy->setUpdateSource(0, {}, {}, false));
    }

    void disappearedFile_emitsRowsRemoved()
    {
        const QString gone = writeStub(m_tmp.path(), QStringLiteral("ToRemove.AppImage"), 100);
        m_model->scan();
        QTRY_VERIFY_WITH_TIMEOUT(!m_model->isScanning(), 5000);
        QCOMPARE(m_model->rowCount(), 1);

        QSignalSpy removeSpy(m_model, &AppImageListModel::rowsRemoved);
        QVERIFY(QFile::remove(gone));
        m_model->refresh();
        QCOMPARE(m_model->rowCount(), 0);
        QCOMPARE(removeSpy.count(), 1);
    }

    // ── Sort filter ──────────────────────────────────────────────────────────

    void filter_caseInsensitiveMatch()
    {
        writeStub(m_tmp.path(), QStringLiteral("KritaApp.AppImage"), 10);
        writeStub(m_tmp.path(), QStringLiteral("ProtonUp.AppImage"), 10);
        m_model->scan();
        QTRY_VERIFY_WITH_TIMEOUT(!m_model->isScanning(), 5000);
        QCOMPARE(m_proxy->rowCount(), 2);

        m_proxy->setFilterText(QStringLiteral("KRITA"));
        QCOMPARE(m_proxy->rowCount(), 1);
        QCOMPARE(m_proxy->data(m_proxy->index(0, 0), AppImageListModel::FilePathRole)
                     .toString().endsWith(QStringLiteral("KritaApp.AppImage")), true);

        m_proxy->setFilterText(QString());
        QCOMPARE(m_proxy->rowCount(), 2);
    }

    void sort_byName_alphabetical()
    {
        writeStub(m_tmp.path(), QStringLiteral("Charlie.AppImage"), 10);
        writeStub(m_tmp.path(), QStringLiteral("Alpha.AppImage"),   10);
        writeStub(m_tmp.path(), QStringLiteral("Bravo.AppImage"),   10);
        m_model->scan();
        QTRY_VERIFY_WITH_TIMEOUT(!m_model->isScanning(), 5000);

        m_proxy->setSortField(AppImageSortFilterModel::SortByName);
        QCOMPARE(m_proxy->rowCount(), 3);
        const auto name = [&](int r) {
            return m_proxy->data(m_proxy->index(r, 0), AppImageListModel::CleanNameRole).toString();
        };
        QVERIFY(name(0) < name(1));
        QVERIFY(name(1) < name(2));
    }

    void sort_bySize_largestFirst()
    {
        writeStub(m_tmp.path(), QStringLiteral("Small.AppImage"),  50);
        writeStub(m_tmp.path(), QStringLiteral("Medium.AppImage"), 150);
        writeStub(m_tmp.path(), QStringLiteral("Large.AppImage"),  300);
        m_model->scan();
        QTRY_VERIFY_WITH_TIMEOUT(!m_model->isScanning(), 5000);

        m_proxy->setSortField(AppImageSortFilterModel::SortBySize);
        const auto size = [&](int r) {
            return m_proxy->data(m_proxy->index(r, 0), AppImageListModel::AppSizeRole).toLongLong();
        };
        QCOMPARE(size(0), 300LL);
        QCOMPARE(size(1), 150LL);
        QCOMPARE(size(2), 50LL);
    }

    void sort_tieBreakByName()
    {
        // Two equally-sized files; size sort must tie-break alphabetically.
        writeStub(m_tmp.path(), QStringLiteral("Zeta.AppImage"),  100);
        writeStub(m_tmp.path(), QStringLiteral("Alpha.AppImage"), 100);
        m_model->scan();
        QTRY_VERIFY_WITH_TIMEOUT(!m_model->isScanning(), 5000);

        m_proxy->setSortField(AppImageSortFilterModel::SortBySize);
        const auto name = [&](int r) {
            return m_proxy->data(m_proxy->index(r, 0), AppImageListModel::CleanNameRole).toString();
        };
        QVERIFY(name(0).startsWith(QStringLiteral("Alpha")));
        QVERIFY(name(1).startsWith(QStringLiteral("Zeta")));
    }

    // ── itemData bulk fetch ──────────────────────────────────────────────────

    void itemData_returnsAllRoles()
    {
        writeStub(m_tmp.path(), QStringLiteral("Solo.AppImage"), 42);
        m_model->scan();
        QTRY_VERIFY_WITH_TIMEOUT(!m_model->isScanning(), 5000);

        const QVariantMap data = m_proxy->itemData(0);
        QVERIFY(!data.isEmpty());
        QVERIFY(data.contains(QStringLiteral("filePath")));
        QVERIFY(data.contains(QStringLiteral("displayName")));
        QVERIFY(data.contains(QStringLiteral("appSize")));
        QCOMPARE(data.value(QStringLiteral("appSize")).toLongLong(), 42LL);
    }
};

QTEST_MAIN(TstAppImageListModel)
#include "tst_appimagelistmodel.moc"
