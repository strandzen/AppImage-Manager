// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2024 AppImage Manager Contributors

#include "../src/gui/appimageupdate.h"
#include "../src/core/releasechecker.h"
#include "../src/core/launchenvironment.h"
#include "../src/core/previousversion.h"
#include "../src/core/sandbox.h"
#include "../src/core/releasenotes.h"
#include "../src/core/updatesource.h"

#include <KConfigGroup>
#include <KSharedConfig>

#include <QJsonObject>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTest>
#include <QDir>
#include <QProcess>
#include <QFileInfo>
#include <QFile>
#include <QTemporaryDir>

static QJsonArray assets(std::initializer_list<const char *> names)
{
    QJsonArray array;
    for (const char *raw : names) {
        const QString name = QString::fromLatin1(raw);
        array.append(QJsonObject{ { QStringLiteral("name"), name },
                                  { QStringLiteral("browser_download_url"), QString(QStringLiteral("https://x/") + name) } });
    }
    return array;
}

// Exercise real asynchronous replies without contacting GitHub.
class ReleaseNetwork : public QNetworkAccessManager
{
public:
    QByteArray json;
    QByteArray feed;
    QList<QUrl> requests;

    QNetworkReply *createRequest(Operation op, const QNetworkRequest &request, QIODevice *data) override
    {
        requests.append(request.url());
        if (!feed.isEmpty() && request.url().path().endsWith(QLatin1String(".atom"))) {
            const QUrl feedUrl = QUrl::fromEncoded(QByteArray("data:application/xml;base64,").append(feed.toBase64()));
            return QNetworkAccessManager::createRequest(op, QNetworkRequest(feedUrl), data);
        }
        const auto url = json.isNull() ? QUrl(QStringLiteral("missing-protocol://failure"))
            : QUrl::fromEncoded(QByteArray("data:application/json;base64,").append(json.toBase64()));
        return QNetworkAccessManager::createRequest(op, QNetworkRequest(url), data);
    }
};

static QByteArray mixedReleases();

class TstUpdateSource : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QStandardPaths::setTestModeEnabled(true); // keep the user's appimagemanagerrc untouched
    }

    void parseGitHubRepo_data()
    {
        QTest::addColumn<QString>("input");
        QTest::addColumn<QString>("expected");
        QTest::newRow("plain") << QStringLiteral("owner/repo") << QStringLiteral("owner/repo");
        QTest::newRow("spaces") << QStringLiteral("  owner/repo ") << QStringLiteral("owner/repo");
        QTest::newRow("url") << QStringLiteral("https://github.com/owner/repo") << QStringLiteral("owner/repo");
        QTest::newRow("url-releases") << QStringLiteral("https://github.com/owner/repo/releases/latest") << QStringLiteral("owner/repo");
        QTest::newRow("url-git") << QStringLiteral("https://github.com/owner/repo.git") << QStringLiteral("owner/repo");
        QTest::newRow("other-host") << QStringLiteral("https://gitlab.com/owner/repo") << QStringLiteral("");
        QTest::newRow("one-part") << QStringLiteral("owner") << QStringLiteral("");
        QTest::newRow("three-parts") << QStringLiteral("a/b/c") << QStringLiteral("");
        QTest::newRow("bad-chars") << QStringLiteral("own er/repo") << QStringLiteral("");
        QTest::newRow("empty") << QStringLiteral("") << QStringLiteral("");
    }

    void parseGitHubRepo()
    {
        QFETCH(QString, input);
        QFETCH(QString, expected);
        QCOMPARE(::parseGitHubRepo(input), expected);
    }

    void effectiveInfo()
    {
        const QString embedded = QStringLiteral("zsync|https://x/a.zsync");
        QCOMPARE(effectiveUpdateInfo(embedded, {}), embedded);
        auto source = [](UpdateSourceType type, const char *value) {
            UpdateSource s;
            s.type = type;
            s.value = QString::fromLatin1(value);
            return s;
        };
        QCOMPARE(effectiveUpdateInfo(embedded, source(UpdateSourceType::GitHub, "o/r")),
                 QStringLiteral("gh-releases-zsync|o|r|latest|"));
        QCOMPARE(effectiveUpdateInfo(embedded, source(UpdateSourceType::Forgejo, "codeberg.org/o/r")),
                 QStringLiteral("forgejo-releases|codeberg.org|o|r"));
        QCOMPARE(effectiveUpdateInfo(embedded, source(UpdateSourceType::Zsync, "https://h/a.zsync")),
                 QStringLiteral("zsync|https://h/a.zsync"));
        QCOMPARE(effectiveUpdateInfo(embedded, source(UpdateSourceType::Url, "https://h/a.AppImage")),
                 QStringLiteral("direct|https://h/a.AppImage"));
    }

    void parseInput_data()
    {
        QTest::addColumn<QString>("input");
        QTest::addColumn<QString>("forced");
        QTest::addColumn<QString>("type");
        QTest::addColumn<QString>("value");
        QTest::newRow("bare-github") << "owner/repo" << "" << "github" << "owner/repo";
        QTest::newRow("github-url") << "https://github.com/o/r/releases" << "" << "github" << "o/r";
        QTest::newRow("codeberg") << "https://codeberg.org/o/r" << "" << "forgejo" << "codeberg.org/o/r";
        QTest::newRow("forgejo-git") << "https://git.example.com/o/r.git" << "" << "forgejo" << "git.example.com/o/r";
        QTest::newRow("zsync") << "https://h/x/App.AppImage.zsync" << "" << "zsync" << "https://h/x/App.AppImage.zsync";
        QTest::newRow("appimage-url") << "https://h/dl/App-x86_64.AppImage" << "" << "url" << "https://h/dl/App-x86_64.AppImage";
        QTest::newRow("query-url") << "https://h/download?os=linux" << "" << "url" << "https://h/download?os=linux";
        QTest::newRow("forced-url") << "https://h/o/r" << "url" << "url" << "https://h/o/r";
        QTest::newRow("forced-forgejo-bare") << "o/r" << "forgejo" << "" << "";
        QTest::newRow("ftp") << "ftp://h/a.AppImage" << "" << "" << "";
        QTest::newRow("junk") << "foo" << "" << "" << "";
        QTest::newRow("empty") << "" << "" << "" << "";
    }

    void parseInput()
    {
        QFETCH(QString, input);
        QFETCH(QString, forced);
        QFETCH(QString, type);
        QFETCH(QString, value);
        const UpdateSource s = parseUpdateSourceInput(input, updateSourceTypeFromName(forced));
        QCOMPARE(updateSourceTypeName(s.type), type);
        QCOMPARE(s.value, value);
    }

    void describe()
    {
        QCOMPARE(describeUpdateInfo(QStringLiteral("gh-releases-zsync|o|r|latest|")), QStringLiteral("GitHub · o/r"));
        QCOMPARE(describeUpdateInfo(QStringLiteral("forgejo-releases|codeberg.org|o|r")), QStringLiteral("Codeberg · o/r"));
        QCOMPARE(describeUpdateInfo(QStringLiteral("direct|https://dl.example.com/a.AppImage")),
                 QStringLiteral("Direct download · dl.example.com"));
        QVERIFY(describeUpdateInfo(QString()).isEmpty());
        QVERIFY(isReleaseUpdateInfo(QStringLiteral("direct|https://h/a")));
        QVERIFY(!isReleaseUpdateInfo(QStringLiteral("zsync|https://h/a.zsync")));
        QVERIFY(isSupportedUpdateInfo(QStringLiteral("zsync|https://h/a.zsync")));
    }

    void configRoundTrip()
    {
        const QString path = QStringLiteral("/apps/Foo-1.0-x86_64.AppImage");
        UpdateSource source = parseUpdateSourceInput(QStringLiteral("o/r"));
        source.prerelease = true;
        saveUpdateSource(path, source);
        saveInstalledTag(path, QStringLiteral("v1.1"));
        UpdateSource s = loadUpdateSource(QStringLiteral("/elsewhere/Foo-1.0-x86_64.AppImage"));
        QCOMPARE(s.type, UpdateSourceType::GitHub);
        QCOMPARE(s.value, QStringLiteral("o/r"));
        QVERIFY(s.prerelease);
        QCOMPARE(s.installedTag, QStringLiteral("v1.1"));

        // Same source keeps the tag; a new one forgets it; None clears.
        source.prerelease = false;
        saveUpdateSource(path, source);
        QCOMPARE(loadUpdateSource(path).installedTag, QStringLiteral("v1.1"));
        saveUpdateSource(path, parseUpdateSourceInput(QStringLiteral("https://codeberg.org/o/r")));
        QVERIFY(loadUpdateSource(path).installedTag.isEmpty());
        QCOMPARE(loadUpdateSource(path).type, UpdateSourceType::Forgejo);
        saveUpdateSource(path, UpdateSource{});
        QCOMPARE(loadUpdateSource(path).type, UpdateSourceType::None);
    }

    void filteredChecks()
    {
        const QString path = QStringLiteral("Filter.AppImage");
        UpdateSource source = parseUpdateSourceInput(QStringLiteral("o/r"));
        source.tagPrefix = QStringLiteral("daily.");
        source.assetPattern = QStringLiteral("To?l*.AppImage");
        saveUpdateSource(path, source);
        QCOMPARE(loadUpdateSource(path).tagPrefix, source.tagPrefix);
        QCOMPARE(loadUpdateSource(path).assetPattern, source.assetPattern);

        ReleaseNetwork network;
        network.json = mixedReleases();
        auto check = [&](ReleaseChecker::Result expected, const QString &tag = {}, const QString &url = {}) {
            network.requests.clear();
            ReleaseChecker checker(&network);
            QSignalSpy spy(&checker, &ReleaseChecker::checkFinished);
            checker.check(path, {}, QStringLiteral("2.0"));
            QTRY_COMPARE(spy.size(), 1);
            QCOMPARE(network.requests, QList<QUrl>{ releaseListUrl(effectiveUpdateInfo({}, source), true) });
            QCOMPARE(spy.first().at(0).value<ReleaseChecker::Result>(), expected);
            QCOMPARE(spy.first().at(1).toString(), tag);
            QCOMPARE(spy.first().at(2).toString(), url);
        };
        check(ReleaseChecker::Result::UpdateAvailable, QStringLiteral("daily.1"), QStringLiteral("https://x/new"));
        const auto notes = pickReleaseNotes(network.json, {}, source);
        QCOMPARE(notes.first().tag, QStringLiteral("daily.1"));
        saveInstalledTag(path, QStringLiteral("daily.1"));
        check(ReleaseChecker::Result::UpToDate);

        source.assetPattern = QStringLiteral("Tool.AppImage");
        saveUpdateSource(path, source);
        QVERIFY(loadUpdateSource(path).installedTag.isEmpty());
        check(ReleaseChecker::Result::UpdateAvailable, QStringLiteral("daily.1"), QStringLiteral("https://x/new"));
        source.prerelease = true;
        saveUpdateSource(path, source);
        QCOMPARE(pickReleaseNotes(network.json, {}, source).first().tag, QStringLiteral("daily.pre"));
        check(ReleaseChecker::Result::Failed); // latest has no asset, older release does
        source.prerelease = false;
        for (const QString &pattern : { QStringLiteral("tool.AppImage"), QStringLiteral("Tool.AppImage.zsync"),
                                        QStringLiteral("Missing.AppImage") }) {
            source.assetPattern = pattern;
            saveUpdateSource(path, source);
            check(ReleaseChecker::Result::Failed);
        }
        source.tagPrefix.clear();
        source.assetPattern = QStringLiteral("Tool.AppImage");
        saveUpdateSource(path, source);
        network.json = mixedReleases().replace("daily.1", "v5");
        check(ReleaseChecker::Result::Failed); // latest publication is v4, not v5
        network.json.replace("2026-02-02T18", "2026-02-03T18");
        check(ReleaseChecker::Result::UpdateAvailable, QStringLiteral("v5"), QStringLiteral("https://x/new"));
        const auto otherArch = QSysInfo::currentCpuArchitecture() == QLatin1String("arm64") ? "x86_64" : "arm64";
        network.json.replace("Tool.AppImage", QByteArray("Tool-").append(otherArch).append(".AppImage"));
        source.assetPattern = QStringLiteral("Tool-*.AppImage");
        saveUpdateSource(path, source);
        check(ReleaseChecker::Result::Failed);
        source.tagPrefix = QStringLiteral("absent-");
        source.assetPattern.clear();
        saveUpdateSource(path, source);
        check(ReleaseChecker::Result::Failed);
        network.json = "invalid";
        check(ReleaseChecker::Result::Failed);
        network.json = {};
        check(ReleaseChecker::Result::NetworkFailed);
        saveUpdateSource(path, {});
        QVERIFY(!loadUpdateSource(path).filtersReleases());
    }

    void releaseOnlyCheck()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("Notify.AppImage"));
        QVERIFY(QFile(path).open(QIODevice::WriteOnly));
        UpdateSource source = parseUpdateSourceInput(QStringLiteral("o/r"));
        source.releaseOnly = true;
        source.tagPrefix = QStringLiteral("daily.");
        source.assetPattern = QStringLiteral("Missing.AppImage");
        source.prerelease = true;
        saveUpdateSource(path, source);
        QCOMPARE(loadUpdateSource(path), source);
        QCOMPARE(releasePage(source, QStringLiteral("channel/v1#1")),
                 QStringLiteral("https://github.com/o/r/releases/tag/channel%2Fv1%231"));

        const auto markup = QStringLiteral("<b>v2</b>");
        QCOMPARE(releasePage(source, markup), QStringLiteral("https://github.com/o/r/releases/tag/%3Cb%3Ev2%3C%2Fb%3E"));
        auto invalid = source;
        invalid.type = UpdateSourceType::Forgejo;
        QVERIFY(releasePage(invalid, markup).isEmpty());
        invalid = source;
        invalid.value = QStringLiteral("../r");
        QVERIFY(releasePage(invalid, markup).isEmpty());

        ReleaseNetwork network;
        network.json = mixedReleases();
        AppImageUpdateManager manager(&network);
        QSignalSpy items(&manager, &AppImageUpdateManager::itemChecked);
        QSignalSpy done(&manager, &AppImageUpdateManager::checkFinished);
        manager.checkForUpdates({ { path, {}, {}, {}, {} } });
        QTRY_COMPARE(done.size(), 1);
        QCOMPARE(done.first().first().toInt(), 0);
        QCOMPARE(items.size(), 1);
        const auto result = items.first().at(1).value<CheckResult>();
        QCOMPARE(result.state, UpdateState::ReleaseOnly);
        QCOMPARE(result.newVersion, QStringLiteral("daily.pre"));
        QVERIFY(result.url.isEmpty());
        QVERIFY(result.reason.isEmpty());

        // A stale caller cannot start a download after the user switches modes.
        QSignalSpy downloads(&manager, &AppImageUpdateManager::downloadFinished);
        manager.downloadUpdate(path, QStringLiteral("https://x/file.AppImage"), {}, {}, {}, updateContext(path, source));
        QCOMPARE(downloads.size(), 1);
        QVERIFY(!downloads.first().at(1).toBool());
        QCOMPARE(network.requests.size(), 1);
        saveUpdateSource(path, {});
        QVERIFY(!loadUpdateSource(path).releaseOnly);
    }

    void noticeDuringFallback()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("Notice.AppImage"));
        QVERIFY(QFile(path).open(QIODevice::WriteOnly));
        for (int switchAt : {1, 2}) {
            auto source = parseUpdateSourceInput(QStringLiteral("o/r"));
            saveUpdateSource(path, source);
            ReleaseNetwork network;
            network.json = "URL: Tool.AppImage\n\n";
            AppImageUpdateManager manager(&network);
            QSignalSpy done(&manager, &AppImageUpdateManager::downloadFinished);
            // Change the setting before either the initial or the retried control reply.
            connect(&network, &QNetworkAccessManager::finished, &manager, [&]() {
                if (network.requests.size() == switchAt) {
                    source.releaseOnly = true;
                    saveUpdateSource(path, source);
                }
            });
            manager.downloadUpdate(path, QStringLiteral("https://x/Tool.AppImage.zsync"), {}, {}, {},
                                   updateContext(path, source));
            QTRY_COMPARE(done.size(), 1);
            QCOMPARE(network.requests.size(), switchAt);
            QVERIFY(done.first().at(2).toBool());
            QVERIFY(!QFileInfo::exists(path + QStringLiteral(".new")));
        }
        saveUpdateSource(path, {});
    }

    void noticeDuringBatch()
    {
        QTemporaryDir dir;
        auto source = parseUpdateSourceInput(QStringLiteral("o/r"));
        source.tagPrefix = QStringLiteral("daily.");
        source.assetPattern = QStringLiteral("Tool.AppImage");
        QList<AppImageUpdateManager::CheckItem> batch;
        for (const QString &name : {QStringLiteral("A.AppImage"), QStringLiteral("B.AppImage")}) {
            const auto path = dir.filePath(name);
            QVERIFY(QFile(path).open(QIODevice::WriteOnly));
            saveUpdateSource(path, source);
            batch.append({path, {}, {}, {}, {}});
        }
        ReleaseNetwork network;
        network.json = mixedReleases();
        AppImageUpdateManager manager(&network);
        QSignalSpy done(&manager, &AppImageUpdateManager::checkFinished);
        QSignalSpy checked(&manager, &AppImageUpdateManager::itemChecked);
        connect(&manager, &AppImageUpdateManager::checkProgress, &manager, [&](int count, int) {
            if (count == 1) {
                source.releaseOnly = true;
                saveUpdateSource(checked.first().first().toString(), source);
            }
        });
        manager.checkForUpdates(batch);
        QTRY_COMPARE(done.size(), 1);
        QCOMPARE(checked.size(), 2);
        for (const auto &result : std::as_const(checked))
            QCOMPARE(result.at(1).value<CheckResult>().state, UpdateState::UpdateAvailable);
        QCOMPARE(done.first().first().toInt(), 1); // only the second offer remains
        for (const auto &item : std::as_const(batch))
            saveUpdateSource(item.filePath, {});
    }

    void filteredBuildSelection()
    {
        const QString path = QStringLiteral("Tool.AppImage");
        auto source = parseUpdateSourceInput(QStringLiteral("o/r"));
        source.tagPrefix = QStringLiteral("v");
        ReleaseNetwork network;
        auto check = [&](const QJsonArray &files, const QString &tag, ReleaseChecker::Result expected,
                         const QString &url = {}) {
            saveUpdateSource(path, source);
            saveInstalledTag(path, QStringLiteral("v3.0"));
            network.json = QJsonDocument(QJsonArray{QJsonObject{
                { QStringLiteral("tag_name"), tag }, { QStringLiteral("assets"), files },
                { QStringLiteral("published_at"), QStringLiteral("2026-01-01T12:00:00Z") } }}).toJson();
            ReleaseChecker checker(&network);
            QSignalSpy spy(&checker, &ReleaseChecker::checkFinished);
            checker.check(path, {}, QStringLiteral("3.0"));
            QTRY_COMPARE(spy.size(), 1);
            QCOMPARE(spy.first().at(0).value<ReleaseChecker::Result>(), expected);
            QCOMPARE(spy.first().at(2).toString(), url);
        };
        check({}, QStringLiteral("v3.0"), ReleaseChecker::Result::Failed);
        check(assets({"Tool.AppImage"}), QStringLiteral("v2.0"), ReleaseChecker::Result::UpToDate);
        source.assetPattern = QStringLiteral("Tool*");
        check(assets({"Tool.tar.gz.zsync"}), QStringLiteral("v4.0"), ReleaseChecker::Result::Failed);
        check(assets({"Tool.tar.gz.zsync", "Tool.AppImage"}), QStringLiteral("v4.0"),
              ReleaseChecker::Result::UpdateAvailable, QStringLiteral("https://x/Tool.AppImage"));
        check(assets({"Tool.AppImage", "Tool-debug.AppImage", "Tool-debug.AppImage.zsync"}),
              QStringLiteral("v4.0"), ReleaseChecker::Result::Failed);
        check(assets({"Tool-debug.AppImage.zsync", "Tool.AppImage"}),
              QStringLiteral("v4.0"), ReleaseChecker::Result::Failed);
        check(assets({"Tool.AppImage.zsync", "Tool.AppImage"}), QStringLiteral("v4.0"),
              ReleaseChecker::Result::UpdateAvailable, QStringLiteral("https://x/Tool.AppImage.zsync"));
        source.assetPattern = QStringLiteral("Tool.AppImage");
        check(assets({"Tool.AppImage.zsync", "Tool.AppImage"}), QStringLiteral("v4.0"),
              ReleaseChecker::Result::UpdateAvailable, QStringLiteral("https://x/Tool.AppImage"));
        source.tagPrefix.clear();
        source.assetPattern.clear();
        saveUpdateSource(path, source);
        QVERIFY(!loadUpdateSource(path).filtersReleases());
        saveUpdateSource(path, {});
    }

    void prefixedVersions()
    {
        auto source = parseUpdateSourceInput(QStringLiteral("o/r"));
        source.tagPrefix = QStringLiteral("v");
        source.installedTag = QStringLiteral("v2.0");
        QVERIFY(!isNewerRelease(QStringLiteral("v2.0"), QStringLiteral("1.0"), source));
        QVERIFY(!isNewerRelease(QStringLiteral("v2.0-rc1"), {}, source));
        source.installedTag = QStringLiteral("v2.0-rc2");
        QVERIFY(!isNewerRelease(QStringLiteral("v2.0-rc1"), {}, source));
        QVERIFY(isNewerRelease(QStringLiteral("v2.0-rc3"), {}, source));
        QVERIFY(isNewerRelease(QStringLiteral("v2.0"), {}, source));
        source.tagPrefix = QStringLiteral("desktop-v");
        source.installedTag.clear();
        QVERIFY(!isNewerRelease(QStringLiteral("desktop-v1.9.4"), QStringLiteral("2.0"), source));
        QVERIFY(isNewerRelease(QStringLiteral("desktop-v2.1"), QStringLiteral("2.0"), source));
        source.tagPrefix = QStringLiteral("daily.");
        QVERIFY(isNewerRelease(QStringLiteral("daily.1"), QStringLiteral("2.0"), source));
    }

    void channelVersions()
    {
        auto source = parseUpdateSourceInput(QStringLiteral("o/r"));
        source.tagPrefix = QStringLiteral("2026-v");
        QVERIFY(!isNewerRelease(QStringLiteral("2026-v1.2"), QStringLiteral("2.0"), source));
        source.tagPrefix = QStringLiteral("desktop-2.");
        QVERIFY(isNewerRelease(QStringLiteral("desktop-2.1.0"), QStringLiteral("2.0.1"), source));
        QVERIFY(!isNewerRelease(QStringLiteral("desktop-2.5.1"), QStringLiteral("2.5.1"), source));
        source.tagPrefix.clear();
        source.assetPattern = QStringLiteral("Tool.AppImage");
        QVERIFY(isNewerRelease(QStringLiteral("nightly-42"), QStringLiteral("2.0"), source));
    }

    void filteredSidecar_data()
    {
        QTest::addColumn<QByteArray>("control");
        QTest::addColumn<int>("requests");
        QTest::newRow("different build") << (QByteArray("Blocksize: 16\nLength: 16\nURL: Other-arm64.AppImage\n\n")
                                             + QByteArray(20, 'x')) << 1;
        QTest::newRow("control retry") << QByteArray("URL: Other-arm64.AppImage\n\n") << 2;
        QTest::newRow("different release") << QByteArray("URL: ../v1/Tool.AppImage\n\n") << 2;
        QTest::newRow("same release") << QByteArray("URL: Tool.AppImage\n\n") << 3;
    }

    void filteredSidecar()
    {
        QFETCH(QByteArray, control);
        QFETCH(int, requests);
        QTemporaryDir dir;
        const auto path = dir.filePath(QStringLiteral("Tool.AppImage"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("installed");
        file.close();
        auto source = parseUpdateSourceInput(QStringLiteral("o/r"));
        source.assetPattern = QStringLiteral("Tool.AppImage*");
        saveUpdateSource(path, source);
        ReleaseNetwork network;
        network.json = control;
        AppImageUpdateManager manager(&network);
        QSignalSpy done(&manager, &AppImageUpdateManager::downloadFinished);
        manager.downloadUpdate(path, QStringLiteral("https://x/v2/Tool.AppImage.zsync"), {}, {}, {},
                               updateContext(path, source));
        QTRY_COMPARE(done.size(), 1);
        QVERIFY(!done.first().at(1).toBool()); // even the valid URL serves test control bytes
        QCOMPARE(network.requests.size(), requests);
        if (requests == 3)
            QCOMPARE(network.requests.last(), QUrl(QStringLiteral("https://x/v2/Tool.AppImage")));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArray("installed"));
        saveUpdateSource(path, {});
    }

    void fallbackAfterEdit_data()
    {
        QTest::addColumn<QByteArray>("control");
        QTest::newRow("retry control") << QByteArray("URL: Tool.AppImage\n\n");
        QTest::newRow("known target") << (QByteArray("Blocksize: 16\nLength: 16\nURL: Tool.AppImage\n\n")
                                          + QByteArray(20, 'x'));
    }

    void fallbackAfterEdit()
    {
        QFETCH(QByteArray, control);
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("Fallback.AppImage"));
        QVERIFY(QFile(path).open(QIODevice::WriteOnly));
        auto source = parseUpdateSourceInput(QStringLiteral("o/r"));
        source.tagPrefix = QStringLiteral("beta-");
        saveUpdateSource(path, source);
        ReleaseNetwork network;
        network.json = control;
        AppImageUpdateManager manager(&network);
        QSignalSpy done(&manager, &AppImageUpdateManager::downloadFinished);
        manager.downloadUpdate(path, QStringLiteral("https://x/Tool.AppImage.zsync"), {}, {}, {},
                               updateContext(path, source));
        source.tagPrefix = QStringLiteral("stable-");
        saveUpdateSource(path, source);
        QTRY_COMPARE(done.size(), 1);
        QVERIFY(!done.first().at(1).toBool());
        QVERIFY(done.first().at(2).toBool());
        QCOMPARE(network.requests.size(), 1);
        QVERIFY(!QFileInfo::exists(path + QStringLiteral(".new")));
        saveUpdateSource(path, {});
    }

    void filteredPayload()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("Payload.AppImage"));
        QFile installed(path);
        QVERIFY(installed.open(QIODevice::WriteOnly));
        installed.write("original");
        installed.close();
        auto source = parseUpdateSourceInput(QStringLiteral("o/r"));
        source.assetPattern = QStringLiteral("Tool*");
        saveUpdateSource(path, source);
        QNetworkAccessManager network;
        AppImageUpdateManager manager(&network);
        manager.setCompletionNotifications(false);
        QSignalSpy done(&manager, &AppImageUpdateManager::downloadFinished);
        QFile binary(dir.filePath(QStringLiteral("Tool.AppImage")));
        for (bool valid : {false, true}) {
            const QByteArray bytes = valid ? QByteArray::fromHex("7f454c4602010100414902") : QByteArray("archive");
            QVERIFY(binary.open(QIODevice::WriteOnly));
            binary.write(bytes);
            binary.close();
            manager.downloadUpdate(path, QUrl::fromLocalFile(binary.fileName()).toString(), {}, {}, {},
                                   updateContext(path, source));
            QTRY_COMPARE(done.size(), 1);
            QCOMPARE(done.takeFirst().at(1).toBool(), valid);
            QVERIFY(installed.open(QIODevice::ReadOnly));
            QCOMPARE(installed.readAll(), valid ? bytes : QByteArray("original"));
            installed.close();
            QCOMPARE(hasPrevious(path), valid);
        }
        forgetPrevious(path);
        saveUpdateSource(path, {});
    }

    void changedWhileQueued()
    {
        QTemporaryDir dir;
        auto source = parseUpdateSourceInput(QStringLiteral("o/r"));
        source.tagPrefix = QStringLiteral("daily.");
        QList<AppImageUpdateManager::CheckItem> items;
        for (int i = 0; i < 7; ++i) {
            const QString path = dir.filePath(QString::number(i) + QStringLiteral(".AppImage"));
            QVERIFY(QFile(path).open(QIODevice::WriteOnly));
            saveUpdateSource(path, source);
            items.append({path, {}, {}, {}, {}});
        }
        ReleaseNetwork network;
        network.json = mixedReleases();
        AppImageUpdateManager manager(&network);
        QSignalSpy checked(&manager, &AppImageUpdateManager::itemChecked);
        QSignalSpy done(&manager, &AppImageUpdateManager::checkFinished);
        manager.checkForUpdates(items);
        QCOMPARE(network.requests.size(), 6);
        saveUpdateSource(items.last().filePath, {});
        QFile replaced(items.first().filePath);
        QVERIFY(replaced.open(QIODevice::WriteOnly));
        replaced.write("replacement");
        replaced.close();
        QTRY_COMPARE(done.size(), 1);
        QCOMPARE(network.requests.size(), 6);
        QCOMPARE(checked.size(), 5);
        for (const auto &item : std::as_const(items))
            saveUpdateSource(item.filePath, {});
    }

    void legacyRepoKey()
    {
        // Sources saved by the first version only had a Repo key.
        KConfigGroup group = KSharedConfig::openConfig(QStringLiteral("appimagemanagerrc"))
                                 ->group(QStringLiteral("UpdateSources")).group(QStringLiteral("Old.AppImage"));
        group.writeEntry("Repo", QStringLiteral("o/old"));
        group.sync();
        const UpdateSource s = loadUpdateSource(QStringLiteral("/x/Old.AppImage"));
        QCOMPARE(s.type, UpdateSourceType::GitHub);
        QCOMPARE(s.value, QStringLiteral("o/old"));
    }

    void environment()
    {
        const EnvironmentParse ok = parseEnvironment(QStringLiteral(
            "WEBKIT_DISABLE_DMABUF_RENDERER=1\n\n# comment\nQT_SCALE_FACTOR=1.25\nEMPTY="));
        QVERIFY(ok.invalidLines.isEmpty());
        QCOMPARE(ok.variables, QStringList({ QStringLiteral("WEBKIT_DISABLE_DMABUF_RENDERER=1"),
                                             QStringLiteral("QT_SCALE_FACTOR=1.25"), QStringLiteral("EMPTY=") }));

        const EnvironmentParse bad = parseEnvironment(QStringLiteral("A=1\nnot a var\n1A=2\nA=3\n=x"));
        QCOMPARE(bad.invalidLines, QList<int>({ 2, 3, 4, 5 }));

        const QString path = QStringLiteral("/apps/Env.AppImage");
        saveEnvironment(path, ok.variables);
        QCOMPARE(loadEnvironment(QStringLiteral("/other/Env.AppImage")), ok.variables);
        QCOMPARE(environmentExecPrefix({ QStringLiteral("A=1"), QStringLiteral("B=two words") }),
                 QStringLiteral("env A=1 'B=two words' "));
        QVERIFY(environmentExecPrefix({}).isEmpty());
        saveEnvironment(path, {});
        QVERIFY(loadEnvironment(path).isEmpty());
    }

    void releaseNotes_pick()
    {
        const auto release = [](const char *tag, const QString &body, bool pre, bool draft = false) {
            return QJsonObject{ { QStringLiteral("tag_name"), QString::fromLatin1(tag) }, { QStringLiteral("body"), body },
                                { QStringLiteral("prerelease"), pre }, { QStringLiteral("draft"), draft } };
        };
        QJsonObject first = release("v2.1.0", QStringLiteral("## New\r\n- a ![shot](https://x/s.png)\n<!-- template -->\n<img src=\"x\">"), false);
        first.insert(QStringLiteral("name"), QStringLiteral("Big one"));
        first.insert(QStringLiteral("html_url"), QStringLiteral("https://g/r/2.1.0"));
        first.insert(QStringLiteral("published_at"), QStringLiteral("2026-11-10T10:00:00Z"));
        const QByteArray json = QJsonDocument(QJsonArray{
            first, release("v2.1.0-rc1", QStringLiteral("rc"), true), release("v2.0.1", QStringLiteral("fix"), false),
            release("v2.0.0", QStringLiteral("old"), false), release("v3.0.0", QStringLiteral("draft"), false, true),
        }).toJson();
        // Everything newer than 2.0.0, newest first; drafts and pre-releases out.
        UpdateSource source;
        const QList<ReleaseNote> newer = pickReleaseNotes(json, QStringLiteral("2.0.0"), source);
        QCOMPARE(newer.size(), 2);
        QCOMPARE(newer.at(0).tag, QStringLiteral("v2.1.0"));
        QCOMPARE(newer.at(0).body, QStringLiteral("## New\n- a"));  // image, comment, <img> gone
        QVERIFY(newer.at(0).published.isValid());
        QCOMPARE(newer.at(1).tag, QStringLiteral("v2.0.1"));
        // Pre-releases when the source allows them.
        source.prerelease = true;
        QCOMPARE(pickReleaseNotes(json, QStringLiteral("2.0.0"), source).size(), 3);
        source.prerelease = false;
        // Up to date, or the version unknown: the newest only.
        QCOMPARE(pickReleaseNotes(json, QStringLiteral("2.1.0"), source).size(), 1);
        QCOMPARE(pickReleaseNotes(json, {}, source).size(), 1);
        // Stops at the installed tag (version-less AppImages).
        source.installedTag = QStringLiteral("v2.0.1");
        QCOMPARE(pickReleaseNotes(json, QStringLiteral("1.0"), source).size(), 1);
        QVERIFY(pickReleaseNotes("not json", QStringLiteral("1"), source).isEmpty());

        QCOMPARE(releaseListUrl(QStringLiteral("gh-releases-zsync|o|r|latest|*.zsync")).toString(),
                 QStringLiteral("https://api.github.com/repos/o/r/releases?per_page=20"));
        QVERIFY(!releaseListUrl(QStringLiteral("zsync|https://x/a.zsync")).isValid());
    }

    void webUrl()
    {
        QCOMPARE(updateSourceWebUrl(QStringLiteral("gh-releases-zsync|owner|repo|latest|*.zsync")),
                 QStringLiteral("https://github.com/owner/repo"));
        QCOMPARE(updateSourceWebUrl(QStringLiteral("forgejo-releases|codeberg.org|o|r")),
                 QStringLiteral("https://codeberg.org/o/r"));
        QVERIFY(updateSourceWebUrl(QStringLiteral("zsync|https://x/a.zsync")).isEmpty());
        QVERIFY(updateSourceWebUrl(QStringLiteral("direct|https://x/a.AppImage")).isEmpty());
    }

    void configFolder()
    {
        QCOMPARE(defaultConfigFolderName(QStringLiteral("/apps/mailcraft-0.13.0-linux-x86_64.AppImage")),
                 QStringLiteral("mailcraft"));
        QCOMPARE(defaultConfigFolderName(QStringLiteral("/apps/ProtonUp-Qt-2.9.1-x86_64.AppImage")),
                 QStringLiteral("protonup-qt"));
        QCOMPARE(defaultConfigFolderName(QStringLiteral("/a/serein-v1.0.0-nightly.57-Linux-X64.AppImage")), QStringLiteral("serein"));
        QCOMPARE(defaultConfigFolderName(QStringLiteral("/a/kensaku_1.0.17_amd64.AppImage")), QStringLiteral("kensaku"));
        QCOMPARE(defaultConfigFolderName(QStringLiteral("/a/Feishin-linux-x86_64.AppImage")), QStringLiteral("feishin"));

        const QString path = QStringLiteral("/tmp/aim-test-apps/Cfg-1.0-x86_64.AppImage");
        QVERIFY(configFolderPath(path).isEmpty());
        QVERIFY(!launchVariables(path).join(QLatin1Char(' ')).contains(QStringLiteral("XDG_CONFIG_HOME")));

        setConfigFolderName(path, QStringLiteral("cfg"));
        QCOMPARE(configFolderPath(path), QStringLiteral("/tmp/aim-test-apps/.config/cfg"));
        const QStringList vars = launchVariables(path);
        QVERIFY(vars.contains(QStringLiteral("XDG_CONFIG_HOME=/tmp/aim-test-apps/.config/cfg")));
        QVERIFY(std::any_of(vars.cbegin(), vars.cend(), [](const QString &v) { return v.startsWith(QStringLiteral("XDG_CONFIG_DIRS=")); }));

        // The user's own XDG_CONFIG_HOME wins.
        saveEnvironment(path, { QStringLiteral("XDG_CONFIG_HOME=/mine") });
        QCOMPARE(launchVariables(path).filter(QStringLiteral("XDG_CONFIG_HOME=")),
                 QStringList{ QStringLiteral("XDG_CONFIG_HOME=/mine") });

        saveEnvironment(path, {});
        setConfigFolderName(path, {});
        QVERIFY(configFolderPath(path).isEmpty());
        QDir(QStringLiteral("/tmp/aim-test-apps")).removeRecursively();
    }

    void replacementDuringDownload()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("During.AppImage"));
        const QString update = dir.filePath(QStringLiteral("Update.AppImage"));
        QFile current(path);
        QVERIFY(current.open(QIODevice::WriteOnly));
        current.write("original");
        current.close();
        QFile binary(update);
        QVERIFY(binary.open(QIODevice::WriteOnly));
        binary.write("update");
        binary.close();
        saveUpdateSource(path, parseUpdateSourceInput(QStringLiteral("o/r")));
        saveInstalledTag(path, QStringLiteral("v1"));
        QNetworkAccessManager network;
        AppImageUpdateManager manager(&network);
        manager.setCompletionNotifications(false);
        QSignalSpy done(&manager, &AppImageUpdateManager::downloadFinished);
        manager.downloadUpdate(path, QUrl::fromLocalFile(update).toString(), {}, {}, QStringLiteral("v1"),
                               updateContext(path, loadUpdateSource(path)));
        QVERIFY(current.open(QIODevice::WriteOnly));
        current.write("replacement");
        current.close();
        QTRY_COMPARE(done.size(), 1);
        QVERIFY(!done.first().at(1).toBool());
        QVERIFY(current.open(QIODevice::ReadOnly));
        QCOMPARE(current.readAll(), QByteArray("replacement"));
        current.close();
        QVERIFY(loadUpdateSource(path).installedTag.isEmpty());
        QVERIFY(!hasPrevious(path));
        saveUpdateSource(path, {});
    }

    void comparableVersion()
    {
        QVERIFY(!hasUsableVersion(QStringLiteral("8a1c2d")));
        QVERIFY(!hasUsableVersion(QStringLiteral("Unknown")));
        QVERIFY(hasUsableVersion(QStringLiteral("v2")));
        QVERIFY(hasUsableVersion(QStringLiteral("1.0-rc1")));
    }

    void importedTagLifetime()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto oldPath = dir.filePath(QStringLiteral("Import.AppImage"));
        const auto renamed = dir.filePath(QStringLiteral("Renamed.AppImage"));
        const auto replacement = dir.filePath(QStringLiteral("Replacement.AppImage"));
        const auto write = [](const QString &path, const QByteArray &data) {
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write(data), data.size());
        };
        write(oldPath, "first");
        auto source = parseUpdateSourceInput(QStringLiteral("o/r"));
        source.prerelease = true;
        source.tagPrefix = QStringLiteral("dev-");
        source.assetPattern = QStringLiteral("Dev-*.AppImage");
        saveUpdateSource(oldPath, source);
        saveInstalledTag(oldPath, QStringLiteral("dev-1"));
        const auto tagged = loadUpdateSource(oldPath);
        QCOMPARE(trackedVersion(QStringLiteral("Unknown"), tagged), QStringLiteral("dev-1"));
        QCOMPARE(trackedVersion(QStringLiteral("2.0"), tagged), QStringLiteral("2.0"));

        QVERIFY(QFile::copy(oldPath, replacement));
        reconcileUpdateSource(replacement);
        QCOMPARE(loadUpdateSource(replacement).type, UpdateSourceType::None);
        QVERIFY(QFile::rename(oldPath, renamed));
        reconcileUpdateSource(renamed);
        QCOMPARE(loadUpdateSource(renamed), tagged);
        QCOMPARE(loadUpdateSource(oldPath).type, UpdateSourceType::None);

        // A different file even if its name and size are unchanged.
        QVERIFY(QFile::rename(renamed, oldPath));
        QVERIFY(QFile::rename(replacement, renamed));
        QVERIFY(loadUpdateSource(renamed).installedTag.isEmpty());
        reconcileUpdateSource(renamed);
        QCOMPARE(loadUpdateSource(renamed), source);
        saveInstalledTag(renamed, QStringLiteral("dev-2"));
        replaceUpdateSource(renamed, renamed);
        QCOMPARE(loadUpdateSource(renamed), source);

        // Replacement under a new name. The destination may already have stale settings.
        write(replacement, "other");
        source.releaseOnly = true;
        saveUpdateSource(renamed, source);
        saveUpdateSource(replacement, source);
        saveInstalledTag(replacement, QStringLiteral("stale"));
        replaceUpdateSource(renamed, replacement);
        QCOMPARE(loadUpdateSource(replacement), source);
        QCOMPARE(loadUpdateSource(renamed).type, UpdateSourceType::None);
        saveUpdateSource(replacement, {});
    }

    void versionlessReleaseOrder()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("Versionless.AppImage"));
        QVERIFY(QFile(path).open(QIODevice::WriteOnly));
        auto source = parseUpdateSourceInput(QStringLiteral("o/r"));
        source.prerelease = true;
        saveUpdateSource(path, source);
        saveInstalledTag(path, QStringLiteral("v1.0-rc1"));
        ReleaseNetwork network;
        auto check = [&](const QByteArray &tag, bool newer) {
            network.requests.clear();
            network.feed = "<feed><entry><link href='https://github.com/o/r/releases/tag/" + tag + "'/></entry></feed>";
            network.json = QJsonDocument(QJsonObject{
                { QStringLiteral("tag_name"), QString::fromLatin1(tag) },
                { QStringLiteral("assets"), assets({"Tool.AppImage"}) }}).toJson();
            ReleaseChecker checker(&network);
            QSignalSpy spy(&checker, &ReleaseChecker::checkFinished);
            checker.check(path, {}, QStringLiteral("Unknown"));
            QTRY_COMPARE(spy.size(), 1);
            QCOMPARE(network.requests.size(), newer ? 2 : 1);
            QCOMPARE(spy.first().at(0).value<ReleaseChecker::Result>(),
                     newer ? ReleaseChecker::Result::UpdateAvailable : ReleaseChecker::Result::UpToDate);
        };
        check("v1.0-rc1", false);
        check("v1.0-rc2", true);
        check("v1.0", true);
        check("v0.9", false);
        saveUpdateSource(path, {});
    }

    void renameWithStaleDestination()
    {
        QTemporaryDir dir;
        const auto old = dir.filePath(QStringLiteral("Before.AppImage"));
        const auto path = dir.filePath(QStringLiteral("After.AppImage"));
        const auto backup = dir.filePath(QStringLiteral("previous"));
        for (const auto &file : {old, path, backup})
            QVERIFY(QFile(file).open(QIODevice::WriteOnly));
        auto source = parseUpdateSourceInput(QStringLiteral("o/right"));
        source.tagPrefix = QStringLiteral("daily-");
        saveUpdateSource(old, source);
        saveInstalledTag(old, QStringLiteral("daily-2"));
        setPinned(old, true);
        QVERIFY(keepPrevious(old, backup, QStringLiteral("Unknown"), QStringLiteral("daily-1")));
        saveUpdateSource(path, parseUpdateSourceInput(QStringLiteral("o/wrong")));
        saveInstalledTag(path, QStringLiteral("stale"));
        QVERIFY(QFile::remove(path));
        QVERIFY(QFile::rename(old, path));
        QVERIFY(reconcileUpdateSource(path));
        QCOMPARE(loadUpdateSource(path).value, source.value);
        QCOMPARE(loadUpdateSource(path).tagPrefix, source.tagPrefix);
        QCOMPARE(loadUpdateSource(path).installedTag, QStringLiteral("daily-2"));
        QVERIFY(isPinned(path));
        QVERIFY(!isPinned(old));
        QVERIFY(!hasPrevious(old));
        QVERIFY(restorePrevious(path, QStringLiteral("daily-2")));
        QCOMPARE(loadUpdateSource(path).installedTag, QStringLiteral("daily-1"));
        setPinned(path, false);
        saveUpdateSource(path, {});
        forgetPrevious(path);
    }

    void conflictingRollback_data()
    {
        QTest::addColumn<bool>("ownBackup");
        QTest::newRow("both backups") << true;
        QTest::newRow("destination only") << false;
    }

    void conflictingRollback()
    {
        QFETCH(bool, ownBackup);
        QTemporaryDir dir;
        const auto a = dir.filePath(QStringLiteral("Source.AppImage"));
        const auto b = dir.filePath(QStringLiteral("Vacant.AppImage"));
        const auto temp = dir.filePath(QStringLiteral("backup"));
        const auto write = [](const QString &path, const QByteArray &bytes) {
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write(bytes), bytes.size());
        };
        const auto read = [](const QString &path) {
            QFile file(path);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        write(a, "active");
        write(b, "unrelated");
        saveUpdateSource(a, parseUpdateSourceInput(QStringLiteral("o/right")));
        saveInstalledTag(a, QStringLiteral("daily-2"));
        saveUpdateSource(b, parseUpdateSourceInput(QStringLiteral("o/wrong")));
        if (ownBackup) {
            write(temp, "right");
            QVERIFY(keepPrevious(a, temp, {}, QStringLiteral("daily-1")));
        }
        write(temp, "wrong");
        QVERIFY(keepPrevious(b, temp, {}, QStringLiteral("other-1")));
        QVERIFY(QFile::remove(b));
        QVERIFY(QFile::rename(a, b));
        QVERIFY(reconcileUpdateSource(b));
        QVERIFY(!hasPrevious(b));
        QVERIFY(!restorePrevious(b, QStringLiteral("daily-2")));
        QCOMPARE(read(b), QByteArray("active"));
        QCOMPARE(loadUpdateSource(b).value, QStringLiteral("o/right"));
        QCOMPARE(loadUpdateSource(b).installedTag, QStringLiteral("daily-2"));
        QCOMPARE(read(previousFilePath(b)), QByteArray("wrong"));
        if (ownBackup)
            QCOMPARE(read(previousFilePath(a)), QByteArray("right"));
        const auto c = dir.filePath(QStringLiteral("New.AppImage"));
        write(c, "replacement");
        QVERIFY(replaceUpdateSource(b, c, fileIdentity(b)));
        forgetPrevious(b); // even cleanup after replacement cannot orphan the backup
        QVERIFY(QFile::remove(b));
        write(b, "reused");
        saveUpdateSource(b, parseUpdateSourceInput(QStringLiteral("new/project")));
        QVERIFY(!hasPrevious(b));
        QVERIFY(!restorePrevious(b, {}));
        QCOMPARE(read(b), QByteArray("reused"));
        QCOMPARE(read(previousFilePath(b)), QByteArray("wrong"));
        saveUpdateSource(b, {});
        saveUpdateSource(c, {});
        forgetPrevious(a);
        forgetPrevious(b);
    }

    void movedAndRefilled()
    {
        QTemporaryDir dir;
        const auto a = dir.filePath(QStringLiteral("A.AppImage"));
        const auto b = dir.filePath(QStringLiteral("B.AppImage"));
        const auto tmp = dir.filePath(QStringLiteral("hold"));
        QVERIFY(QFile(a).open(QIODevice::WriteOnly));
        saveUpdateSource(a, parseUpdateSourceInput(QStringLiteral("o/a")));
        saveInstalledTag(a, QStringLiteral("v2"));
        setPinned(a, true);
        const auto before = fileIdentity(a);
        QVERIFY(QFile::rename(a, b));
        QVERIFY(QFile(a).open(QIODevice::WriteOnly));
        QVERIFY(!replaceUpdateSource(a, b, before)); // occupant changed during copy
        QVERIFY(reconcileUpdateSource(a)); // old-name event arrives first
        QCOMPARE(loadUpdateSource(b).installedTag, QStringLiteral("v2"));
        QCOMPARE(loadUpdateSource(b).value, QStringLiteral("o/a"));
        QVERIFY(isPinned(b));
        QCOMPARE(loadUpdateSource(a).value, QStringLiteral("o/a"));
        QVERIFY(loadUpdateSource(a).installedTag.isEmpty());
        setPinned(a, false);
        saveUpdateSource(a, parseUpdateSourceInput(QStringLiteral("o/new")));
        saveInstalledTag(a, QStringLiteral("v3"));
        QVERIFY(QFile::rename(a, tmp));
        QVERIFY(QFile::rename(b, a));
        QVERIFY(QFile::rename(tmp, b));
        QVERIFY(reconcileUpdateSource(b));
        QCOMPARE(loadUpdateSource(b).value, QStringLiteral("o/new"));
        QCOMPARE(loadUpdateSource(b).installedTag, QStringLiteral("v3"));
        QCOMPARE(loadUpdateSource(a).installedTag, QStringLiteral("v2"));
        QVERIFY(isPinned(a));
        QVERIFY(!isPinned(b));
        setPinned(a, false);
        saveUpdateSource(a, {});
        saveUpdateSource(b, {});
    }

    void embeddedTagChanges()
    {
        QTemporaryDir dir;
        const auto path = dir.filePath(QStringLiteral("Embedded.AppImage"));
        const auto other = dir.filePath(QStringLiteral("New.AppImage"));
        QVERIFY(QFile(path).open(QIODevice::WriteOnly));
        QVERIFY(QFile(other).open(QIODevice::WriteOnly));
        const QString embedded = QStringLiteral("gh-releases-zsync|o|r|latest|Tool*");
        const QString tag = QStringLiteral("v2");
        saveInstalledTag(path, tag);
        auto source = parseUpdateSourceInput(QStringLiteral("o/r"));
        source.prerelease = true;
        saveUpdateSource(path, source, embedded);
        QCOMPARE(loadUpdateSource(path).installedTag, tag);
        saveUpdateSource(path, {}, embedded);
        QCOMPARE(loadUpdateSource(path).installedTag, tag);
        replaceUpdateSource(path, other);
        QVERIFY(loadUpdateSource(path).installedTag.isEmpty());
        QVERIFY(loadUpdateSource(other).installedTag.isEmpty());
    }

    void githubDigest()
    {
        QTemporaryDir dir;
        const auto path = dir.filePath(QStringLiteral("Digest.AppImage"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("abc"), 3);
        file.close();
        auto source = parseUpdateSourceInput(QStringLiteral("o/r"));
        source.tagPrefix = QStringLiteral("daily.");
        source.assetPattern = QStringLiteral("Tool*.AppImage");
        QByteArray json = mixedReleases();
        const QByteArray digest = "sha256:ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
        QVERIFY(ReleaseChecker::matchInstalledTag(path, json, source).isEmpty());
        json.replace("\"https://x/new\"", QByteArray("\"https://x/new\",\"size\":3,\"digest\":\"").append(digest).append('"'));
        QCOMPARE(ReleaseChecker::matchInstalledTag(path, json, source), QStringLiteral("daily.1"));
        std::stop_source stop;
        stop.request_stop();
        QVERIFY(ReleaseChecker::matchInstalledTag(path, json, source, stop.get_token()).isEmpty());
        auto foreign = json;
        const auto arch = QSysInfo::currentCpuArchitecture();
        foreign.replace("Tool.AppImage", arch == QLatin1String("aarch64") || arch == QLatin1String("arm64")
                                             ? "Tool-x86_64.AppImage" : "Tool-arm64.AppImage");
        QVERIFY(ReleaseChecker::matchInstalledTag(path, foreign, source).isEmpty());
        const auto release = QJsonDocument::fromJson(json).array();
        for (const QString &field : {QStringLiteral("draft"), QStringLiteral("prerelease"),
                                     QStringLiteral("published_at")}) {
            QJsonArray excluded;
            for (const auto &entry : release) {
                auto object = entry.toObject();
                object.insert(field, true); // invalid timestamp, draft or prerelease
                excluded.append(object);
            }
            QVERIFY(ReleaseChecker::matchInstalledTag(path, QJsonDocument(excluded).toJson(), source).isEmpty());
        }
        auto changed = json;
        changed.replace("ba7816", "aa7816");
        QVERIFY(ReleaseChecker::matchInstalledTag(path, changed, source).isEmpty());
        changed = json;
        changed.replace("sha256:", "md5:");
        QVERIFY(ReleaseChecker::matchInstalledTag(path, changed, source).isEmpty());
        changed = json;
        changed.replace("\"size\":3", "\"size\":4");
        QVERIFY(ReleaseChecker::matchInstalledTag(path, changed, source).isEmpty());
        source.assetPattern = QStringLiteral("Other.AppImage");
        QVERIFY(ReleaseChecker::matchInstalledTag(path, json, source).isEmpty());
        source.assetPattern.clear();
        json.replace("\"https://x/old\"", QByteArray("\"https://x/old\",\"size\":3,\"digest\":\"").append(digest).append('"'));
        QVERIFY(ReleaseChecker::matchInstalledTag(path, json, source).isEmpty()); // two tags
    }

    void previousVersion_keepAndRestore()
    {
        QTemporaryDir dir;
        const QString app = dir.filePath(QStringLiteral("App.AppImage"));
        const auto write = [](const QString &path, const QByteArray &data) {
            QFile f(path);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(data);
        };
        const auto read = [](const QString &path) {
            QFile f(path);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        };
        QVERIFY(!hasPrevious(app));

        // An update: the old file (renamed aside by the swap) is kept.
        write(app, "old");
        saveInstalledTag(app, QStringLiteral("v1"));
        const auto oldTag = loadUpdateSource(app).installedTag;
        QVERIFY(QFile::rename(app, app + QStringLiteral(".bak")));
        write(app, "new");
        QVERIFY(keepPrevious(app, app + QStringLiteral(".bak"), QStringLiteral("1.0"), oldTag));
        QVERIFY(!QFile::exists(app + QStringLiteral(".bak")));
        QCOMPARE(read(previousFilePath(app)), QByteArray("old"));
        QCOMPARE(::previousVersion(app), QStringLiteral("1.0"));
        saveInstalledTag(app, QStringLiteral("v2")); // what the update installed

        // Restore swaps the files, versions and installed tags; again swaps back.
        QVERIFY(restorePrevious(app, QStringLiteral("2.0")));
        QCOMPARE(read(app), QByteArray("old"));
        QCOMPARE(read(previousFilePath(app)), QByteArray("new"));
        QCOMPARE(::previousVersion(app), QStringLiteral("2.0"));
        QCOMPARE(loadUpdateSource(app).installedTag, QStringLiteral("v1"));
        QVERIFY(QFileInfo(app).isExecutable());
        QVERIFY(restorePrevious(app, QStringLiteral("1.0")));
        QCOMPARE(read(app), QByteArray("new"));
        QCOMPARE(loadUpdateSource(app).installedTag, QStringLiteral("v2"));

        // A source change must not resurrect a previous repository's installed tag.
        saveUpdateSource(app, parseUpdateSourceInput(QStringLiteral("new/repo")));
        QVERIFY(restorePrevious(app, QStringLiteral("2.0")));
        QVERIFY(loadUpdateSource(app).installedTag.isEmpty());
        saveUpdateSource(app, {});

        forgetPrevious(app);
        saveInstalledTag(app, {});
    }

    void sandbox_settingsAndCommand()
    {
        const QString path = QStringLiteral("/apps/Box-1.0.AppImage");
        QVERIFY(!loadSandbox(path).enabled);
        QCOMPARE(launchCommand(path), QStringList{ path });
        saveSandbox(path, { true, { QStringLiteral("/home/u/Music") } });
        QVERIFY(loadSandbox(path).enabled);
        QCOMPARE(loadSandbox(path).folders, QStringList{ QStringLiteral("/home/u/Music") });
        const QStringList command = launchCommand(path);
        QCOMPARE(command.size(), 3);
        QCOMPARE(command.at(1), QStringLiteral("--run"));
        QCOMPARE(command.at(2), path);
        saveSandbox(path, {});
        QVERIFY(!loadSandbox(path).enabled);
    }

    void sandbox_followsSandboxAll()
    {
        if (!sandboxAvailable())
            QSKIP("Sandbox all needs bwrap");
        KConfigGroup security = KSharedConfig::openConfig(QStringLiteral("appimagemanagerrc"))->group(QStringLiteral("Security"));
        security.writeEntry("sandboxAll", true);
        security.writeEntry("sandboxFolders", QStringList{ QStringLiteral("/home/u/Downloads") });
        security.sync();
        const QString path = QStringLiteral("/apps/All-1.0.AppImage");
        QVERIFY(sandboxAllEnabled());
        QVERIFY(loadSandbox(path).enabled);                 // follows Sandbox all
        QCOMPARE(sharedSandboxFolders(), QStringList{ QStringLiteral("/home/u/Downloads") });

        saveSandbox(path, { false, {} });                   // left out: stored
        QVERIFY(!loadSandbox(path).enabled);
        saveSandbox(path, { true, {} });                    // same as Sandbox all: follows again
        QVERIFY(!KSharedConfig::openConfig(QStringLiteral("appimagemanagerrc"))->group(QStringLiteral("Sandbox"))
                     .group(QStringLiteral("All-1.0.AppImage")).exists());
        security.deleteEntry("sandboxAll");
        security.deleteEntry("sandboxFolders");
        security.sync();
        QVERIFY(!loadSandbox(path).enabled);
    }

    // Runs bwrap with the real arguments, a fake mount and an AppRun script that reports
    // what it sees. Skipped without bwrap (or where user namespaces are off).
    void sandbox_isolatesHome()
    {
        if (!sandboxAvailable())
            QSKIP("bwrap not installed");
        QTemporaryDir root;
        const QString home = root.filePath(QStringLiteral("home"));
        const QString settings = home + QStringLiteral("/Applications/.config/box");
        const QString given = home + QStringLiteral("/Music");
        const QString mount = root.filePath(QStringLiteral("mnt"));
        for (const QString &dir : QStringList{ settings, given, mount, home + QStringLiteral("/Secret") })
            QVERIFY(QDir().mkpath(dir));
        const QString appImage = home + QStringLiteral("/Applications/Box.AppImage");
        QFile(appImage).open(QIODevice::WriteOnly);
        QFile run(mount + QStringLiteral("/AppRun"));
        QVERIFY(run.open(QIODevice::WriteOnly));
        run.write("#!/bin/sh\nout=\"$1/report\"\nls -A \"$2\" > \"$out\"\n"
                  "touch \"$3/written\" && echo music-ok >> \"$out\"\n"
                  "touch \"$2/escape\" 2>/dev/null && echo home-writable >> \"$out\"\n"
                  "test -e /mnt/Storage && echo mnt-visible >> \"$out\"\nexit 0\n");
        run.close();
        run.setPermissions(run.permissions() | QFileDevice::ExeOwner);

        QProcess bwrap;
        bwrap.setProgram(QStandardPaths::findExecutable(QStringLiteral("bwrap")));
        bwrap.setArguments(sandboxArguments(appImage, mount, settings, { given }, home,
                                            qEnvironmentVariable("XDG_RUNTIME_DIR", QStringLiteral("/tmp")),
                                            { settings, home, given }));
        bwrap.start();
        QVERIFY(bwrap.waitForFinished(20000));
        if (bwrap.exitCode() != 0 && !QFile::exists(settings + QStringLiteral("/report")))
            QSKIP(qPrintable(QStringLiteral("bwrap could not run here: ") + QString::fromLocal8Bit(bwrap.readAllStandardError())));

        QFile report(settings + QStringLiteral("/report"));
        QVERIFY(report.open(QIODevice::ReadOnly));
        const QString seen = QString::fromUtf8(report.readAll());
        QVERIFY2(!seen.contains(QStringLiteral("Secret")), qPrintable(seen));      // the rest of home is hidden
        QVERIFY2(seen.contains(QStringLiteral("music-ok")), qPrintable(seen));      // a given folder is writable
        QVERIFY(QFile::exists(given + QStringLiteral("/written")));
        QVERIFY2(!seen.contains(QStringLiteral("mnt-visible")), qPrintable(seen));  // other drives hidden
        QVERIFY(!QFile::exists(home + QStringLiteral("/escape")));                  // writes to home vanish
    }

    // Network off: the app's own network namespace has only loopback; on: the host's interfaces.
    void sandbox_network()
    {
        if (!sandboxAvailable())
            QSKIP("bwrap not installed");
        // Saved only when off; absent means allowed.
        const QString file = QStringLiteral("/x/NetBox.AppImage");
        saveSandbox(file, { true, {}, false });
        QVERIFY(!loadSandbox(file).network);
        saveSandbox(file, { true, {}, true });
        QVERIFY(loadSandbox(file).network);

        QTemporaryDir root;
        const QString home = root.filePath(QStringLiteral("home"));
        const QString settings = home + QStringLiteral("/Applications/.config/net");
        const QString mount = root.filePath(QStringLiteral("mnt"));
        QVERIFY(QDir().mkpath(settings) && QDir().mkpath(mount));
        const QString appImage = home + QStringLiteral("/Applications/Net.AppImage");
        QFile(appImage).open(QIODevice::WriteOnly);
        QFile run(mount + QStringLiteral("/AppRun"));
        QVERIFY(run.open(QIODevice::WriteOnly));
        // Interface names from the sandbox's own /proc (not /sys, which is the host's).
        run.write("#!/bin/sh\ntail -n +3 /proc/net/dev | cut -d: -f1 | tr -d ' ' > \"$1/$2\"\n");
        run.close();
        run.setPermissions(run.permissions() | QFileDevice::ExeOwner);

        auto interfaces = [&](bool network, const QString &name) {
            QProcess bwrap;
            bwrap.setProgram(QStandardPaths::findExecutable(QStringLiteral("bwrap")));
            bwrap.setArguments(sandboxArguments(appImage, mount, settings, {}, home,
                                                qEnvironmentVariable("XDG_RUNTIME_DIR", QStringLiteral("/tmp")),
                                                { settings, name }, network));
            bwrap.start();
            bwrap.waitForFinished(20000);
            QFile out(settings + QLatin1Char('/') + name);
            return out.open(QIODevice::ReadOnly) ? QString::fromUtf8(out.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts)
                                                 : QStringList{ QStringLiteral("<no report>") };
        };
        const QStringList offline = interfaces(false, QStringLiteral("off"));
        if (offline == QStringList{ QStringLiteral("<no report>") })
            QSKIP("bwrap could not run here");
        QCOMPARE(offline, QStringList{ QStringLiteral("lo") });
        QVERIFY2(interfaces(true, QStringLiteral("on")).size() > 1, "the host's interfaces with network on");
    }

    // "Don't Update": keyed by file name, independent of the update source.
    void pinned()
    {
        const QString path = QStringLiteral("/somewhere/Pinned-1.0-x86_64.AppImage");
        QVERIFY(!isPinned(path));
        setPinned(path, true);
        QVERIFY(isPinned(path));
        QVERIFY(isPinned(QStringLiteral("/elsewhere/Pinned-1.0-x86_64.AppImage")));
        // Clearing the update source keeps the pin.
        saveUpdateSource(path, {});
        QVERIFY(isPinned(path));
        setPinned(path, false);
        QVERIFY(!isPinned(path));
    }

    // GitHub's releases.atom: the tag comes from the entry link (titles are release names).
    void feedNewestTag()
    {
        const QByteArray head = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<feed xmlns=\"http://www.w3.org/2005/Atom\">\n"
            "  <id>tag:github.com,2008:https://github.com/o/r/releases</id>\n"
            "  <link type=\"text/html\" rel=\"alternate\" href=\"https://github.com/o/r/releases\"/>\n"
            "  <title>Release notes from r</title>\n";
        const QByteArray full = head +
            "  <entry>\n"
            "    <id>tag:github.com,2008:Repository/1/v1.18.2</id>\n"
            "    <link rel=\"alternate\" type=\"text/html\" href=\"https://github.com/o/r/releases/tag/v1.18.2\"/>\n"
            "    <title>LocalSend 1.18.2 &amp; fixes</title>\n"
            "    <content type=\"html\">&lt;p&gt;notes&lt;/p&gt;</content>\n"
            "  </entry>\n"
            "  <entry><id>tag:github.com,2008:Repository/1/v1.18.1</id><title>v1.18.1</title></entry>\n"
            "</feed>\n";
        QCOMPARE(ReleaseChecker::feedNewestTag(full), QStringLiteral("v1.18.2"));
        // Percent-encoded tag in the link.
        QCOMPARE(ReleaseChecker::feedNewestTag(head + "<entry><link href=\"https://github.com/o/r/releases/tag/release%2F2.0\"/>"
                                                      "</entry></feed>"),
                 QStringLiteral("release/2.0"));
        // No link: the id's last part, then the title.
        QCOMPARE(ReleaseChecker::feedNewestTag(head + "<entry><id>tag:github.com,2008:Repository/1/2.0</id></entry></feed>"),
                 QStringLiteral("2.0"));
        QCOMPARE(ReleaseChecker::feedNewestTag(head + "<entry><title>3.0</title></entry></feed>"), QStringLiteral("3.0"));
        QVERIFY(ReleaseChecker::feedNewestTag(head + "</feed>").isEmpty());
        QVERIFY(ReleaseChecker::feedNewestTag("not xml").isEmpty());
    }

    void contentType()
    {
        QVERIFY(ReleaseChecker::isNonBinaryContentType(QStringLiteral("text/html; charset=utf-8")));
        QVERIFY(ReleaseChecker::isNonBinaryContentType(QStringLiteral("application/json")));
        QVERIFY(!ReleaseChecker::isNonBinaryContentType(QStringLiteral("application/octet-stream")));
        QVERIFY(!ReleaseChecker::isNonBinaryContentType(QStringLiteral("application/vnd.appimage")));
        QVERIFY(!ReleaseChecker::isNonBinaryContentType(QString()));
    }

    void architecture()
    {
        const QString x64 = QStringLiteral("x86_64");
        const QString arm = QStringLiteral("arm64");
        QVERIFY(ReleaseChecker::matchesArchitecture(QStringLiteral("Foo-x86_64.AppImage"), x64));
        QVERIFY(ReleaseChecker::matchesArchitecture(QStringLiteral("Foo-amd64.AppImage"), x64));
        QVERIFY(ReleaseChecker::matchesArchitecture(QStringLiteral("Foo.AppImage"), x64));
        QVERIFY(!ReleaseChecker::matchesArchitecture(QStringLiteral("Foo-aarch64.AppImage"), x64));
        QVERIFY(ReleaseChecker::matchesArchitecture(QStringLiteral("Foo-aarch64.AppImage"), arm));
        QVERIFY(!ReleaseChecker::matchesArchitecture(QStringLiteral("Foo-x86_64.AppImage"), arm));
        // Aliases count only as whole tokens.
        QVERIFY(ReleaseChecker::matchesArchitecture(QStringLiteral("Swarm-1.0.AppImage"), x64));
        QVERIFY(ReleaseChecker::matchesArchitecture(QStringLiteral("Foo_x86_64.AppImage"), x64));
        QVERIFY(!ReleaseChecker::matchesArchitecture(QStringLiteral("Foo-arm64.AppImage"), x64));
        QVERIFY(!ReleaseChecker::matchesArchitecture(QStringLiteral("Foo-x86_64.AppImage"), QStringLiteral("i686")));
    }

    void pickAsset()
    {
        const QString x64 = QStringLiteral("x86_64");
        const QString local = QStringLiteral("Foo-1.0-x86_64.AppImage");

        // .zsync wins over .AppImage; other architectures are skipped.
        QCOMPARE(ReleaseChecker::pickAsset(
                     assets({ "Foo-2.0-x86_64.AppImage", "Foo-2.0-x86_64.AppImage.zsync", "Foo-2.0-aarch64.AppImage" }),
                     {}, local, x64),
                 QStringLiteral("https://x/Foo-2.0-x86_64.AppImage.zsync"));

        // No .zsync: the single fitting AppImage.
        QCOMPARE(ReleaseChecker::pickAsset(
                     assets({ "Foo-2.0-x86_64.AppImage", "Foo-2.0-aarch64.AppImage", "Foo-2.0.tar.gz" }),
                     {}, local, x64),
                 QStringLiteral("https://x/Foo-2.0-x86_64.AppImage"));

        // Several fitting builds: the one named like the installed file.
        QCOMPARE(ReleaseChecker::pickAsset(
                     assets({ "Foo-Qt5-2.0-x86_64.AppImage", "Foo-2.0-x86_64.AppImage" }), {}, local, x64),
                 QStringLiteral("https://x/Foo-2.0-x86_64.AppImage"));

        // Several fitting builds and none named like ours: ambiguous.
        QVERIFY(ReleaseChecker::pickAsset(
                    assets({ "Foo-Qt5-2.0-x86_64.AppImage", "Foo-Qt6-2.0-x86_64.AppImage" }), {}, local, x64)
                    .isEmpty());

        // A gh-releases-zsync pattern selects among them (and matches the .AppImage sibling).
        QCOMPARE(ReleaseChecker::pickAsset(
                     assets({ "Foo-Qt5-2.0-x86_64.AppImage", "Foo-Qt6-2.0-x86_64.AppImage" }),
                     QStringLiteral("Foo-Qt6-*-x86_64.AppImage.zsync"), local, x64),
                 QStringLiteral("https://x/Foo-Qt6-2.0-x86_64.AppImage"));
    }
};

static QByteArray mixedReleases()
{
    return R"([
        {"tag_name":"daily.2","published_at":"2026-02-02T08:00:00Z","assets":[
            {"name":"Tool.AppImage","browser_download_url":"https://x/old"}]},
        {"tag_name":"daily.1","published_at":"2026-02-02T18:00:00Z","assets":[
            {"name":"Tool.AppImage","browser_download_url":"https://x/new"},
            {"name":"Other.AppImage","browser_download_url":"https://x/other"}]},
        {"tag_name":"v4","published_at":"2026-02-03T08:00:00Z"},
        {"tag_name":"daily.pre","prerelease":true,"published_at":"2026-02-04T08:00:00Z"},
        {"tag_name":"daily.draft","draft":true,"published_at":"2026-02-05T08:00:00Z"},
        {"tag_name":"daily.unpublished","published_at":null}
    ])";
}

QTEST_GUILESS_MAIN(TstUpdateSource)
#include "tst_updatesource.moc"
