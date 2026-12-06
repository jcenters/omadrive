#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QUrlQuery>
#include <QtTest>

#include "backend.h"
#include "credentials.h"
#include "filepicker.h"
#include "servicemanager.h"
#include "syncengine.h"
#include "syncstore.h"
#include "synologyclient.h"
#include "theme.h"
#include "translator.h"

namespace {

bool write(const QString &path, const QByteArray &contents) {
    const QFileInfo info(path);
    QDir().mkpath(info.absolutePath());
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

int lines(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll().count('\n') : 0;
}

QQuickItem *item(QQuickItem *from, const QString &name) {
    for (auto *child : from->childItems()) {
        if (child->objectName() == name)
            return child;
        if (auto *found = item(child, name))
            return found;
    }
    return nullptr;
}

QString fakeHyprctl(const QString &directory) {
    const QString command = directory + "/hyprctl";
    write(command, "#!/bin/bash\necho >> '" + directory.toUtf8() + "/calls'\ncat '" + directory.toUtf8()
                       + "/response.json'\n");
    QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return command;
}

QString fakeSystemctl(const QString &directory) {
    const QString command = directory + "/systemctl";
    const QByteArray script =
        "#!/bin/bash\n"
        "STATE='" + directory.toUtf8() + "/svc_state'\n"
        "case \"$2\" in\n"
        "  daemon-reload) exit 0 ;;\n"
        "  enable) echo enabled > \"$STATE\"; exit 0 ;;\n"
        "  disable) rm -f \"$STATE\"; exit 0 ;;\n"
        "  is-enabled) if [ -f \"$STATE\" ]; then echo enabled; exit 0; else echo disabled; exit 1; fi ;;\n"
        "  is-active) if [ -f \"$STATE\" ]; then echo active; exit 0; else echo inactive; exit 3; fi ;;\n"
        "esac\n"
        "exit 0\n";
    write(command, script);
    QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return command;
}

QJsonObject readCatalog(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

QStringList placeholders(const QString &text) {
    static const QRegularExpression placeholder("%L?(?:[1-9][0-9]?|n)");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

QMap<QString, bool> translatables(const QString &folder, QStringList *problems) {
    QMap<QString, bool> found;
    for (const QFileInfo &info : QDir(folder).entryInfoList({"*.qml", "*.js", "*.cpp", "*.h"}, QDir::Files)) {
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const QString code = QString::fromUtf8(file.readAll());
        qsizetype i = 0;
        auto literal = [&](QString *text) {
            const QChar quote = code[i++];
            for (; i < code.size() && code[i] != quote; ++i) {
                if (code[i] == '\\' && i + 1 < code.size()) {
                    const QChar escaped = code[++i];
                    const int digits = escaped == 'u' ? 4 : escaped == 'x' ? 2 : 0;
                    bool hex = false;
                    const ushort unit = code.mid(i + 1, digits).toUShort(&hex, 16);
                    if (digits && hex) {
                        *text += QChar(unit);
                        i += digits;
                    } else {
                        *text += escaped == 'n' ? QChar('\n') : escaped == 't' ? QChar('\t') : escaped;
                    }
                } else {
                    *text += code[i];
                }
            }
            ++i;
        };
        auto skipSpace = [&] {
            while (i < code.size() && code[i].isSpace())
                ++i;
        };
        while (i < code.size()) {
            const QChar c = code[i];
            if (code.mid(i, 2) == "//") {
                i = code.indexOf('\n', i);
                if (i < 0)
                    break;
            } else if (code.mid(i, 2) == "/*") {
                i = code.indexOf("*/", i + 2);
                if (i < 0)
                    break;
                i += 2;
            } else if (c == '"' || c == '\'') {
                QString skipped;
                literal(&skipped);
            } else if (c.isLetter() || c == '_') {
                const qsizetype start = i;
                while (i < code.size() && (code[i].isLetterOrNumber() || code[i] == '_'))
                    ++i;
                const QString word = code.mid(start, i - start);
                skipSpace();
                if ((word != "qsTr" && word != "tr") || i >= code.size() || code[i] != '(')
                    continue;
                ++i;
                skipSpace();
                if (i >= code.size() || (code[i] != '"' && code[i] != '\'')) {
                    *problems << info.fileName() + ": not a literal: " + code.mid(start, 40);
                    continue;
                }
                QString text;
                do {
                    literal(&text);
                    skipSpace();
                } while (i < code.size() && code[i] == '"');
                int depth = 0, commas = 0;
                while (i < code.size()) {
                    const QChar d = code[i];
                    if (d == '"' || d == '\'') {
                        QString skipped;
                        literal(&skipped);
                        continue;
                    }
                    if (d == '(' || d == '[' || d == '{')
                        ++depth;
                    else if ((d == ')' || d == ']' || d == '}') && depth-- == 0)
                        break;
                    else if (d == ',' && depth == 0)
                        ++commas;
                    ++i;
                }
                found[text] = found.value(text) || commas >= 2;
            } else {
                ++i;
            }
        }
    }
    return found;
}

class FakeFilePicker : public FilePicker {
public:
    explicit FakeFilePicker(QObject *parent = nullptr) : FilePicker(parent) {}
    QString nextPath;
    void openDirectory(const QString &) override {
        if (!nextPath.isEmpty())
            emit directorySelected(nextPath);
    }
};

class FakeRemoteClient : public RemoteClient {
public:
    struct RemoteFile {
        bool isDir = false;
        QByteArray content;
        qint64 mtime = 1700000000;
    };

    explicit FakeRemoteClient(QObject *parent = nullptr) : RemoteClient(parent) {}

    QHash<QString, RemoteFile> files;
    bool connected = false;
    QString currentHost;
    QString currentUser;

    void configure(const QString &host, const QString &username, const QString &, bool, const QString & = {}) override {
        currentHost = host;
        currentUser = username;
    }
    bool isConnected() const override { return connected; }
    QString host() const override { return currentHost; }
    QString username() const override { return currentUser; }

    void connectServer(const QString &, std::function<void(bool, bool, const QString &)> cb) override {
        connected = true;
        if (cb)
            cb(true, false, {});
    }
    void disconnectServer(std::function<void()> cb) override {
        connected = false;
        if (cb)
            cb();
    }

    void listShares(std::function<void(bool, const QList<RemoteItem> &, const QString &)> cb) override {
        QList<RemoteItem> items{{QStringLiteral("home"), QStringLiteral("/home"), true, 0, 1700000000}};
        if (cb)
            cb(true, items, {});
    }

    void listFolder(const QString &remotePath, std::function<void(bool, const QList<RemoteItem> &, const QString &)> cb) override {
        const QString norm = normalizeRemotePath(remotePath);
        if (norm == QLatin1String("/")) {
            listShares(cb);
            return;
        }
        QList<RemoteItem> items;
        const QString prefix = norm + QLatin1Char('/');
        for (auto it = files.begin(); it != files.end(); ++it) {
            if (!it.key().startsWith(prefix))
                continue;
            const QString rest = it.key().mid(prefix.size());
            if (rest.contains(QLatin1Char('/')))
                continue;
            items.append({rest, it.key(), it.value().isDir, it.value().content.size(), it.value().mtime});
        }
        if (cb)
            cb(true, items, {});
    }

    void listTree(const QString &remotePath, const QStringList &ignorePatterns,
                  std::function<void(bool, const SyncManifest &, const QString &)> cb) override {
        const QString root = normalizeRemotePath(remotePath);
        const QString prefix = root == QLatin1String("/") ? QStringLiteral("/") : root + QLatin1Char('/');
        SyncManifest manifest;
        for (auto it = files.begin(); it != files.end(); ++it) {
            if (!it.key().startsWith(prefix))
                continue;
            const QString rel = it.key().mid(prefix.size());
            if (SyncStore::isIgnored(rel, ignorePatterns))
                continue;
            SyncEntry e;
            e.relativePath = rel;
            e.isDir = it.value().isDir;
            e.size = e.isDir ? 0 : it.value().content.size();
            e.remoteMtime = it.value().mtime;
            e.state = HydrationState::Online;
            manifest.insert(rel, e);
        }
        if (cb)
            cb(true, manifest, {});
    }

    void createFolder(const QString &remotePath, std::function<void(bool, const QString &)> cb) override {
        files.insert(normalizeRemotePath(remotePath), {true, {}, QDateTime::currentSecsSinceEpoch()});
        if (cb)
            cb(true, {});
    }

    void uploadFile(const QString &localPath, const QString &remotePath, qint64 localMtimeSecs,
                    std::function<void(bool, qint64, const QString &)> cb) override {
        QFile f(localPath);
        if (!f.open(QIODevice::ReadOnly)) {
            if (cb)
                cb(false, 0, f.errorString());
            return;
        }
        const qint64 mtime = localMtimeSecs > 0 ? localMtimeSecs : QDateTime::currentSecsSinceEpoch();
        files.insert(normalizeRemotePath(remotePath), {false, f.readAll(), mtime});
        if (cb)
            cb(true, mtime, {});
    }

    void downloadFile(const QString &remotePath, const QString &localPath, qint64 remoteMtimeSecs,
                      std::function<void(bool, const QString &)> cb) override {
        const QString norm = normalizeRemotePath(remotePath);
        if (!files.contains(norm)) {
            if (cb)
                cb(false, QStringLiteral("Missing remote file"));
            return;
        }
        if (!write(localPath, files.value(norm).content)) {
            if (cb)
                cb(false, QStringLiteral("Write failed"));
            return;
        }
        if (remoteMtimeSecs > 0) {
            QFile f(localPath);
            if (f.open(QIODevice::ReadWrite | QIODevice::ExistingOnly)) {
                f.setFileTime(QDateTime::fromSecsSinceEpoch(remoteMtimeSecs), QFileDevice::FileModificationTime);
                f.close();
            }
        }
        if (cb)
            cb(true, {});
    }

    void deletePath(const QString &remotePath, std::function<void(bool, const QString &)> cb) override {
        const QString norm = normalizeRemotePath(remotePath);
        files.remove(norm);
        const QString prefix = norm + QLatin1Char('/');
        for (const QString &key : files.keys()) {
            if (key.startsWith(prefix))
                files.remove(key);
        }
        if (cb)
            cb(true, {});
    }
};

// Minimal loopback HTTP server emulating Synology DSM Web API endpoints.
class MockDsmServer : public QObject {
public:
    explicit MockDsmServer(QObject *parent = nullptr) : QObject(parent) {
        QObject::connect(&server, &QTcpServer::newConnection, this, [this]() {
            while (QTcpSocket *sock = server.nextPendingConnection()) {
                auto buf = std::make_shared<QByteArray>();
                QObject::connect(sock, &QTcpSocket::readyRead, sock, [this, sock, buf]() {
                    buf->append(sock->readAll());
                    const int hdrEnd = buf->indexOf("\r\n\r\n");
                    if (hdrEnd < 0)
                        return;
                    const QByteArray headerPart = buf->left(hdrEnd);
                    int contentLength = 0;
                    for (const QByteArray &line : headerPart.split('\n')) {
                        if (line.toLower().startsWith("content-length:"))
                            contentLength = line.mid(15).trimmed().toInt();
                    }
                    if (buf->size() < hdrEnd + 4 + contentLength)
                        return;
                    handleRequest(sock, headerPart, buf->mid(hdrEnd + 4, contentLength));
                });
            }
        });
    }

    bool start() { return server.listen(QHostAddress::LocalHost, 0); }
    QString url() const { return QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()); }

    QTcpServer server;
    bool requireOtp = false;
    bool injectJsonDownloadError = false;
    bool injectRedirect = false;
    bool injectDirectoryCycle = false;
    QHash<QString, QByteArray> storedFiles{
        {QStringLiteral("/home/Drive/hello.txt"), "hello from nas"},
    };
    QString lastUploadedFile;
    QByteArray lastUploadedBody;
    QStringList deletedPaths;
    bool sawSidInQuery = false;
    bool sawSessionCookie = false;

private:
    void sendResponse(QTcpSocket *sock, const QByteArray &body, const QByteArray &contentType = "application/json",
                      const QByteArray &statusLine = "HTTP/1.1 200 OK", const QByteArray &extraHeaders = {}) {
        QByteArray resp = statusLine + "\r\n"
                          "Content-Type: " + contentType + "\r\n"
                          "Content-Length: " + QByteArray::number(body.size()) + "\r\n"
                          + extraHeaders +
                          "Connection: close\r\n\r\n" + body;
        sock->write(resp);
        sock->flush();
        sock->disconnectFromHost();
    }

    void handleRequest(QTcpSocket *sock, const QByteArray &headerPart, const QByteArray &body) {
        const QList<QByteArray> lines = headerPart.split('\n');
        const QList<QByteArray> parts = lines.first().trimmed().split(' ');
        const QString target = parts.size() >= 2 ? QString::fromUtf8(parts.at(1)) : QString();
        const QUrl reqUrl(QStringLiteral("http://localhost") + target);
        QUrlQuery q(reqUrl);
        if (q.hasQueryItem(QStringLiteral("_sid")))
            sawSidInQuery = true;
        if (headerPart.toLower().contains("cookie: id=sid_test_1"))
            sawSessionCookie = true;
        if (parts.first() == "POST" && !headerPart.toLower().contains("multipart/form-data")) {
            QUrlQuery bodyQuery(QString::fromUtf8(body));
            for (const auto &item : bodyQuery.queryItems(QUrl::FullyDecoded))
                q.addQueryItem(item.first, item.second);
        }

        const QString api = q.queryItemValue(QStringLiteral("api"), QUrl::FullyDecoded);
        const QString method = q.queryItemValue(QStringLiteral("method"), QUrl::FullyDecoded);

        if (api == QLatin1String("SYNO.API.Info")) {
            const QJsonObject data{
                {QStringLiteral("SYNO.API.Auth"), QJsonObject{{QStringLiteral("path"), QStringLiteral("auth.cgi")}, {QStringLiteral("maxVersion"), 6}}},
                {QStringLiteral("SYNO.FileStation.List"), QJsonObject{{QStringLiteral("path"), QStringLiteral("entry.cgi")}, {QStringLiteral("maxVersion"), 2}}},
                {QStringLiteral("SYNO.FileStation.Upload"), QJsonObject{{QStringLiteral("path"), QStringLiteral("entry.cgi")}, {QStringLiteral("maxVersion"), 2}}},
                {QStringLiteral("SYNO.FileStation.Download"), QJsonObject{{QStringLiteral("path"), QStringLiteral("entry.cgi")}, {QStringLiteral("maxVersion"), 2}}},
                {QStringLiteral("SYNO.FileStation.CreateFolder"), QJsonObject{{QStringLiteral("path"), QStringLiteral("entry.cgi")}, {QStringLiteral("maxVersion"), 2}}},
                {QStringLiteral("SYNO.FileStation.Delete"), QJsonObject{{QStringLiteral("path"), QStringLiteral("entry.cgi")}, {QStringLiteral("maxVersion"), 2}}},
            };
            sendResponse(sock, QJsonDocument(QJsonObject{{QStringLiteral("success"), true}, {QStringLiteral("data"), data}}).toJson());
            return;
        }

        if (api == QLatin1String("SYNO.API.Auth") && method == QLatin1String("login")) {
            const QString otp = q.queryItemValue(QStringLiteral("otp_code"), QUrl::FullyDecoded);
            if (requireOtp && otp != QLatin1String("123456")) {
                sendResponse(sock, R"({"success":false,"error":{"code":403}})");
                return;
            }
            sendResponse(sock, R"({"success":true,"data":{"sid":"sid_test_1","synotoken":"tok_1"}})");
            return;
        }

        if (api == QLatin1String("SYNO.API.Auth") && method == QLatin1String("logout")) {
            sendResponse(sock, R"({"success":true})");
            return;
        }

        if (api == QLatin1String("SYNO.FileStation.List") && method == QLatin1String("list_share")) {
            sendResponse(sock, R"({"success":true,"data":{"shares":[{"name":"home","path":"/home","isdir":true}]}})");
            return;
        }

        if (api == QLatin1String("SYNO.FileStation.List") && method == QLatin1String("list")) {
            const QString folder = q.queryItemValue(QStringLiteral("folder_path"), QUrl::FullyDecoded);
            QJsonArray files;
            if (injectDirectoryCycle) {
                files.append(QJsonObject{
                    {QStringLiteral("name"), QStringLiteral("loop")},
                    {QStringLiteral("path"), QStringLiteral("/home/Drive/loop")},
                    {QStringLiteral("isdir"), true},
                });
            }
            const QString prefix = folder + QLatin1Char('/');
            for (auto it = storedFiles.begin(); it != storedFiles.end(); ++it) {
                if (!it.key().startsWith(prefix))
                    continue;
                const QString name = it.key().mid(prefix.size());
                if (name.contains(QLatin1Char('/')))
                    continue;
                files.append(QJsonObject{
                    {QStringLiteral("name"), name},
                    {QStringLiteral("path"), it.key()},
                    {QStringLiteral("isdir"), false},
                    {QStringLiteral("additional"), QJsonObject{
                        {QStringLiteral("size"), it.value().size()},
                        {QStringLiteral("time"), QJsonObject{{QStringLiteral("mtime"), 1700000100}}},
                    }},
                });
            }
            const QJsonObject resp{
                {QStringLiteral("success"), true},
                {QStringLiteral("data"), QJsonObject{{QStringLiteral("total"), files.size()}, {QStringLiteral("files"), files}}},
            };
            sendResponse(sock, QJsonDocument(resp).toJson());
            return;
        }

        if (api == QLatin1String("SYNO.FileStation.Download")) {
            if (injectRedirect) {
                sendResponse(sock, {}, "text/plain", "HTTP/1.1 302 Found", "Location: http://127.0.0.1:9/steal\r\n");
                return;
            }
            if (injectJsonDownloadError) {
                sendResponse(sock, R"({"success":false,"error":{"code":119}})", "application/json");
                return;
            }
            const QString path = q.queryItemValue(QStringLiteral("path"), QUrl::FullyDecoded);
            sendResponse(sock, storedFiles.value(path), "application/octet-stream");
            return;
        }

        if (api == QLatin1String("SYNO.FileStation.Upload")) {
            const QRegularExpression re(QStringLiteral("filename=\"([^\"]+)\""));
            const auto match = re.match(QString::fromUtf8(body));
            lastUploadedFile = match.hasMatch() ? match.captured(1) : QString();
            lastUploadedBody = body;
            sendResponse(sock, R"({"success":true,"data":{"blSkip":false}})");
            return;
        }

        if (api == QLatin1String("SYNO.FileStation.Delete")) {
            deletedPaths.append(q.queryItemValue(QStringLiteral("path"), QUrl::FullyDecoded));
            sendResponse(sock, R"({"success":true})");
            return;
        }

        sendResponse(sock, R"({"success":true})");
    }
};

} // namespace

class OmadriveTests : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void storePersistsConfigManifestAndIgnores() {
        QTemporaryDir dir;
        SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));

        ServerConfig cfg;
        cfg.host = QStringLiteral("https://nas.local:5001");
        cfg.username = QStringLiteral("alex");
        cfg.verifyTls = false;

        SyncTask task;
        task.id = QStringLiteral("t1");
        task.name = QStringLiteral("My Drive");
        task.localPath = dir.filePath("local");
        task.remotePath = QStringLiteral("/home/Drive");
        task.smartSync = true;
        task.offloadAfterDays = 14;
        task.cacheQuotaMB = 512;
        task.ignorePatterns = SyncTask::defaultIgnorePatterns();

        QVERIFY(store.saveConfig(cfg, {task}));

        ServerConfig loadedCfg;
        QList<SyncTask> loadedTasks;
        QVERIFY(store.loadConfig(&loadedCfg, &loadedTasks));
        QCOMPARE(loadedCfg.host, cfg.host);
        QCOMPARE(loadedCfg.username, cfg.username);
        QCOMPARE(loadedCfg.verifyTls, false);
        QCOMPARE(loadedTasks.size(), 1);
        QCOMPARE(loadedTasks.first().smartSync, true);
        QCOMPARE(loadedTasks.first().offloadAfterDays, 14);
        QCOMPARE(loadedTasks.first().cacheQuotaMB, 512);

        SyncManifest manifest;
        manifest.insert("a.pdf", {"a.pdf", false, 1000, 0, 100, HydrationState::Online, 0});
        manifest.insert("b.pdf", {"b.pdf", false, 400, 100, 100, HydrationState::Hydrated, 100});
        manifest.insert("c.pdf", {"c.pdf", false, 600, 100, 100, HydrationState::Pinned, 100});
        QVERIFY(store.saveManifest("t1", manifest));

        const SyncManifest loaded = store.loadManifest("t1");
        QCOMPARE(loaded.size(), 3);
        const SyncStats stats = SyncStore::computeStats(loaded);
        QCOMPARE(stats.totalFiles, 3);
        QCOMPARE(stats.onlineFiles, 1);
        QCOMPARE(stats.hydratedFiles, 1);
        QCOMPARE(stats.pinnedFiles, 1);
        QCOMPARE(stats.totalRemoteBytes, 2000);
        QCOMPARE(stats.localCachedBytes, 1000);

        QVERIFY(SyncStore::isIgnored("docs/.DS_Store", task.ignorePatterns));
        QVERIFY(SyncStore::isIgnored("@eaDir/thumb.jpg", task.ignorePatterns));
        QVERIFY(SyncStore::isIgnored("notes.tmp", task.ignorePatterns));
        QVERIFY(!SyncStore::isIgnored("docs/report.pdf", task.ignorePatterns));
    }

    void plannerRespectsSmartSyncAndOnlinePlaceholders() {
        SyncTask task;
        task.id = "t1";
        task.smartSync = true;
        task.direction = SyncDirection::TwoWay;
        task.ignorePatterns = SyncTask::defaultIgnorePatterns();

        SyncManifest baseline;
        // Already online-only on NAS: absent locally MUST NOT delete remote.
        baseline.insert("cloud-old.mov", {"cloud-old.mov", false, 5000, 0, 100, HydrationState::Online, 0});
        // Online-only whose remote size changed: update metadata, do not download.
        baseline.insert("cloud-updated.mov", {"cloud-updated.mov", false, 5000, 0, 100, HydrationState::Online, 0});
        // Online-only deleted remotely: forget from baseline.
        baseline.insert("cloud-gone.mov", {"cloud-gone.mov", false, 5000, 0, 100, HydrationState::Online, 0});
        // Hydrated file deleted locally: delete remote.
        baseline.insert("local-del.txt", {"local-del.txt", false, 10, 100, 100, HydrationState::Hydrated, 100});

        SyncManifest local;
        local.insert("new-local.txt", {"new-local.txt", false, 20, 200, 0, HydrationState::Hydrated, 200});

        SyncManifest remote;
        remote.insert("cloud-old.mov", {"cloud-old.mov", false, 5000, 0, 100, HydrationState::Online, 0});
        remote.insert("cloud-updated.mov", {"cloud-updated.mov", false, 6000, 0, 250, HydrationState::Online, 0});
        remote.insert("local-del.txt", {"local-del.txt", false, 10, 0, 100, HydrationState::Online, 0});
        remote.insert("brand-new-nas.iso", {"brand-new-nas.iso", false, 9999, 0, 300, HydrationState::Online, 0});

        const QList<SyncAction> actions = SyncEngine::plan(task, baseline, local, remote);
        QHash<QString, SyncAction::Kind> byPath;
        for (const SyncAction &a : actions)
            byPath.insert(a.relativePath, a.kind);

        QVERIFY(!byPath.contains("cloud-old.mov"));
        QCOMPARE(byPath.value("cloud-updated.mov"), SyncAction::Kind::UpdateOnlineMeta);
        QCOMPARE(byPath.value("cloud-gone.mov"), SyncAction::Kind::ForgetBaseline);
        QCOMPARE(byPath.value("local-del.txt"), SyncAction::Kind::DeleteRemote);
        QCOMPARE(byPath.value("new-local.txt"), SyncAction::Kind::UploadFile);
        QCOMPARE(byPath.value("brand-new-nas.iso"), SyncAction::Kind::TrackOnlineFile);
    }

    void autoOffloadEvictsUnusedAndEnforcesQuotaSafely() {
        SyncTask task;
        task.smartSync = true;
        task.offloadAfterDays = 30;
        task.cacheQuotaMB = 1; // 1 MB quota

        const qint64 now = 1700000000 + 60 * 86400;
        const qint64 oldAccess = now - 45 * 86400;
        const qint64 midAccess = now - 10 * 86400;
        const qint64 recentAccess = now - 1 * 86400;

        SyncManifest manifest;
        // Clean, old -> evicted by age.
        manifest.insert("old.bin", {"old.bin", false, 200000, 100, 100, HydrationState::Hydrated, oldAccess});
        // Pinned, old -> NEVER evicted.
        manifest.insert("pinned.bin", {"pinned.bin", false, 600000, 100, 100, HydrationState::Pinned, oldAccess});
        // Dirty (local modified), old -> NEVER evicted.
        manifest.insert("dirty.bin", {"dirty.bin", false, 200000, 100, 100, HydrationState::Hydrated, oldAccess});
        // Clean, medium age -> evicted by 1 MB quota (pinned 600k + dirty 200k + recent 500k + mid 500k > 1 MB).
        manifest.insert("mid.bin", {"mid.bin", false, 500000, 100, 100, HydrationState::Hydrated, midAccess});
        // Clean, recent -> kept after mid is evicted (600k + 200k + 500k still > 1MB so recent may also evict if needed; let's size so recent stays!).
        manifest.insert("recent.bin", {"recent.bin", false, 150000, 100, 100, HydrationState::Hydrated, recentAccess});

        SyncManifest local = manifest;
        local["dirty.bin"].localMtime = 999; // Unuploaded local edit!

        const QStringList evicted = SyncEngine::planOffloads(task, manifest, local, now);
        QVERIFY(evicted.contains("old.bin"));
        QVERIFY(evicted.contains("mid.bin"));
        QVERIFY(!evicted.contains("pinned.bin"));
        QVERIFY(!evicted.contains("dirty.bin"));
        QVERIFY(!evicted.contains("recent.bin"));
    }

    void endToEndSmartSyncHydratePinOffloadAndConflict() {
        QTemporaryDir dir;
        SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
        FakeRemoteClient client;
        client.connected = true;
        client.files.insert("/home/Drive/remote-big.bin", {false, QByteArray(4096, 'R'), 1700000100});
        client.files.insert("/home/Drive/shared.txt", {false, "nas-v1", 1700000100});

        SyncTask task;
        task.id = "drive";
        task.name = "My Drive";
        task.localPath = dir.filePath("local");
        task.remotePath = "/home/Drive";
        task.smartSync = true;
        task.offloadAfterDays = 7;
        task.ignorePatterns = SyncTask::defaultIgnorePatterns();

        QVERIFY(write(dir.filePath("local/note.txt"), "hello local"));

        SyncEngine engine(&store, &client);

        // 1. Initial Smart Sync: uploads note.txt, indexes remote files as Online (not downloaded!).
        bool done = false;
        SyncSummary sum;
        engine.syncTask(task, false, [&](bool ok, const SyncSummary &s, const QString &) {
            QVERIFY(ok);
            sum = s;
            done = true;
        });
        QTRY_VERIFY(done);
        QCOMPARE(sum.uploaded, 1);
        QCOMPARE(sum.trackedOnline, 2);
        QVERIFY(client.files.contains("/home/Drive/note.txt"));
        QVERIFY(!QFile::exists(dir.filePath("local/remote-big.bin")));

        // 2. On-demand hydrate downloads remote-big.bin.
        done = false;
        engine.hydrateFile(task, "remote-big.bin", [&](bool ok, const QString &path, const QString &) {
            QVERIFY(ok);
            QVERIFY(QFile::exists(path));
            done = true;
        });
        QTRY_VERIFY(done);
        QCOMPARE(store.loadManifest("drive").value("remote-big.bin").state, HydrationState::Hydrated);

        // 3. Pin shared.txt: auto-hydrates and marks Pinned.
        done = false;
        engine.pinFile(task, "shared.txt", true, [&](bool ok, const QString &) {
            QVERIFY(ok);
            done = true;
        });
        QTRY_VERIFY(done);
        QVERIFY(QFile::exists(dir.filePath("local/shared.txt")));
        QCOMPARE(store.loadManifest("drive").value("shared.txt").state, HydrationState::Pinned);

        // 4. Auto-offload 30 days later evicts unpinned remote-big.bin & note.txt, keeps pinned shared.txt!
        const qint64 future = QDateTime::currentSecsSinceEpoch() + 30 * 86400;
        const int offloaded = engine.runAutoOffload(task, future);
        QCOMPARE(offloaded, 2);
        QVERIFY(!QFile::exists(dir.filePath("local/remote-big.bin")));
        QVERIFY(QFile::exists(dir.filePath("local/shared.txt")));

        // 5. Modify shared.txt locally AND on NAS -> keep-both conflict preserves local copy!
        QVERIFY(write(dir.filePath("local/shared.txt"), "local-edit-v2"));
        client.files["/home/Drive/shared.txt"] = {false, "nas-edit-v2", 1700000900};
        done = false;
        engine.syncTask(task, false, [&](bool ok, const SyncSummary &s, const QString &) {
            QVERIFY(ok);
            sum = s;
            done = true;
        });
        QTRY_VERIFY(done);
        QCOMPARE(sum.conflicts, 1);

        QFile mainFile(dir.filePath("local/shared.txt"));
        QVERIFY(mainFile.open(QIODevice::ReadOnly));
        QCOMPARE(mainFile.readAll(), QByteArray("nas-edit-v2"));
        const QStringList conflictFiles = QDir(dir.filePath("local")).entryList({"shared (conflict *).txt"});
        QCOMPARE(conflictFiles.size(), 1);
    }

    void synologyClientTalksToDsmHttpApi() {
        MockDsmServer dsm;
        QVERIFY(dsm.start());

        SynologyClient client;
        client.configure(dsm.url(), "alex", "secret", true);

        // OTP required check.
        dsm.requireOtp = true;
        bool gotOtpFlag = false;
        bool done = false;
        client.connectServer({}, [&](bool ok, bool otpReq, const QString &) {
            QVERIFY(!ok);
            gotOtpFlag = otpReq;
            done = true;
        });
        QTRY_VERIFY(done);
        QVERIFY(gotOtpFlag);

        // Login with valid OTP succeeds.
        done = false;
        client.connectServer("123456", [&](bool ok, bool, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            done = true;
        });
        QTRY_VERIFY(done);
        QVERIFY(client.isConnected());

        // List folder and download file.
        done = false;
        SyncManifest remoteTree;
        client.listTree("/home/Drive", SyncTask::defaultIgnorePatterns(), [&](bool ok, const SyncManifest &m, const QString &) {
            QVERIFY(ok);
            remoteTree = m;
            done = true;
        });
        QTRY_VERIFY(done);
        QVERIFY(remoteTree.contains("hello.txt"));

        QTemporaryDir dir;
        done = false;
        client.downloadFile("/home/Drive/hello.txt", dir.filePath("hello.txt"), 1700000100, [&](bool ok, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            done = true;
        });
        QTRY_VERIFY(done);
        QFile dl(dir.filePath("hello.txt"));
        QVERIFY(dl.open(QIODevice::ReadOnly));
        QCOMPARE(dl.readAll(), QByteArray("hello from nas"));

        // Upload file.
        QVERIFY(write(dir.filePath("up.txt"), "payload-up"));
        done = false;
        client.uploadFile(dir.filePath("up.txt"), "/home/Drive/up.txt", 1700000200, [&](bool ok, qint64, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            done = true;
        });
        QTRY_VERIFY(done);
        QCOMPARE(dsm.lastUploadedFile, QString("up.txt"));
        QVERIFY(dsm.lastUploadedBody.contains("payload-up"));

        // Delete remote file.
        done = false;
        client.deletePath("/home/Drive/hello.txt", [&](bool ok, const QString &) {
            QVERIFY(ok);
            done = true;
        });
        QTRY_VERIFY(done);
        QVERIFY(dsm.deletedPaths.contains("/home/Drive/hello.txt"));
        QVERIFY2(!dsm.sawSidInQuery, "Session ID must not be sent in URL query string");
        QVERIFY2(dsm.sawSessionCookie, "Session ID must be sent via Cookie header");
    }

    void securityRejectsPathTraversalAndSymlinkEscape() {
        QVERIFY(!SyncStore::isSafeRelativePath(""));
        QVERIFY(!SyncStore::isSafeRelativePath("../.bashrc"));
        QVERIFY(!SyncStore::isSafeRelativePath("a/../../escape.txt"));
        QVERIFY(!SyncStore::isSafeRelativePath("/etc/passwd"));
        QVERIFY(!SyncStore::isSafeRelativePath("dir\\file.txt"));
        QVERIFY(!SyncStore::isSafeRelativePath(QStringLiteral("a\0b")));
        QVERIFY(SyncStore::isSafeRelativePath("Projects/Q4/report.pdf"));

        QTemporaryDir root, outside;
        QVERIFY(write(outside.filePath("secret.txt"), "top-secret"));
        QVERIFY(QFile::link(outside.path(), root.filePath("escape_link")));

        QVERIFY(SyncStore::resolveContainedPath(root.path(), "../outside.txt").isEmpty());
        QVERIFY(SyncStore::resolveContainedPath(root.path(), "escape_link/secret.txt").isEmpty());
        QVERIFY(!SyncStore::resolveContainedPath(root.path(), "safe/doc.txt").isEmpty());

        SyncTask task;
        task.smartSync = false;
        task.ignorePatterns = SyncTask::defaultIgnorePatterns();
        SyncManifest remote;
        remote.insert("../.bashrc", {"../.bashrc", false, 50, 0, 100, HydrationState::Online, 0});
        remote.insert("ok.txt", {"ok.txt", false, 10, 0, 100, HydrationState::Online, 0});
        const QList<SyncAction> actions = SyncEngine::plan(task, {}, {}, remote);
        QCOMPARE(actions.size(), 1);
        QCOMPARE(actions.first().relativePath, QString("ok.txt"));
    }

    void securityValidatesApiPathsHeadersAndTlsPin() {
        QVERIFY(SynologyClient::isValidApiPath("auth.cgi"));
        QVERIFY(SynologyClient::isValidApiPath("entry.cgi"));
        QVERIFY(SynologyClient::isValidApiPath("FileStation/info.cgi"));
        QVERIFY(!SynologyClient::isValidApiPath("../../etc/passwd"));
        QVERIFY(!SynologyClient::isValidApiPath("/abs/path.cgi"));
        QVERIFY(!SynologyClient::isValidApiPath("https://evil.example/a"));
        QVERIFY(!SynologyClient::isValidApiPath("user@evil.example/a"));

        const QString sanitized = SynologyClient::sanitizeHeaderFilename("bad\"\r\nX-Inject: 1.txt");
        QVERIFY(!sanitized.contains('\r'));
        QVERIFY(!sanitized.contains('\n'));
        QVERIFY(sanitized.contains("\\\""));

        QVERIFY(SynologyClient::matchesPinnedFingerprint("aaBBcc", "aabbcc"));
        QVERIFY(!SynologyClient::matchesPinnedFingerprint("aabbcc", "112233"));
        QVERIFY(!SynologyClient::matchesPinnedFingerprint("", "aabbcc"));
    }

    void securityRefusesSilentPlaintextCredentialFallback() {
        QTemporaryDir dir;
        SystemCredentialStore store(dir.filePath("creds"), false, false);
        bool saved = true;
        QString err;
        store.savePassword("https://nas.local:5001", "alex", "super-secret", [&](bool ok, const QString &e) {
            saved = ok;
            err = e;
        });
        QVERIFY(!saved);
        QVERIFY(!err.isEmpty());
        QVERIFY(!QFile::exists(dir.filePath("creds/credentials.json")));
    }

    void securityBlocksDownloadJsonOverwriteRedirectsCyclesAndBadRoots() {
        MockDsmServer dsm;
        QVERIFY(dsm.start());

        SynologyClient client;
        client.configure(dsm.url(), "alex", "secret", true);
        bool done = false;
        client.connectServer({}, [&](bool ok, bool, const QString &) {
            QVERIFY(ok);
            done = true;
        });
        QTRY_VERIFY(done);

        // 1. DSM HTTP 200 JSON error on download must NOT overwrite local file.
        QTemporaryDir dir;
        const QString target = dir.filePath("important.txt");
        QVERIFY(write(target, "original user content"));
        dsm.injectJsonDownloadError = true;
        done = false;
        bool dlOk = true;
        client.downloadFile("/home/Drive/hello.txt", target, 0, [&](bool ok, const QString &) {
            dlOk = ok;
            done = true;
        });
        QTRY_VERIFY(done);
        QVERIFY(!dlOk);
        QFile f(target);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("original user content"));
        dsm.injectJsonDownloadError = false;

        // 2. HTTP 302 redirect must NOT be followed silently.
        dsm.injectRedirect = true;
        done = false;
        dlOk = true;
        client.downloadFile("/home/Drive/hello.txt", dir.filePath("redir.txt"), 0, [&](bool ok, const QString &) {
            dlOk = ok;
            done = true;
        });
        QTRY_VERIFY(done);
        QVERIFY(!dlOk);
        QVERIFY(!QFile::exists(dir.filePath("redir.txt")));
        dsm.injectRedirect = false;

        // 3. Directory cycle returned by NAS must terminate cleanly.
        dsm.injectDirectoryCycle = true;
        done = false;
        SyncManifest tree;
        client.listTree("/home/Drive", SyncTask::defaultIgnorePatterns(), [&](bool ok, const SyncManifest &m, const QString &) {
            QVERIFY(ok);
            tree = m;
            done = true;
        });
        QTRY_VERIFY(done);
        QVERIFY(tree.contains("loop"));
        dsm.injectDirectoryCycle = false;

        // 4. Task ID traversal rejected on load and store calls.
        QVERIFY(!SyncStore::isSafeTaskId("../../evil"));
        QVERIFY(!SyncStore::isSafeTaskId("bad/id"));
        QVERIFY(SyncStore::isSafeTaskId("task_1-ok"));
        const SyncTask sanitized = SyncTask::fromJson(QJsonObject{{QStringLiteral("id"), QStringLiteral("../../evil")}});
        QVERIFY(SyncStore::isSafeTaskId(sanitized.id));
        SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
        QVERIFY(store.cacheDirForTask("../../evil").isEmpty());

        // 5. Dangerous local sync roots rejected (including indirect symlinks).
        QVERIFY(!SyncStore::isSafeLocalSyncRoot("/"));
        QVERIFY(!SyncStore::isSafeLocalSyncRoot(QDir::homePath()));
        QVERIFY(!SyncStore::isSafeLocalSyncRoot(QDir::homePath() + "/.ssh"));
        QVERIFY(!SyncStore::isSafeLocalSyncRoot(QDir::homePath() + "/.gnupg"));
        QVERIFY(!SyncStore::isSafeLocalSyncRoot(QDir::homePath() + "/.config/omarchy"));
        const QString cfgLink = dir.filePath("cfg_alias");
        if (QFileInfo::exists(QDir::homePath() + "/.config") && QFile::link(QDir::homePath() + "/.config", cfgLink))
            QVERIFY(!SyncStore::isSafeLocalSyncRoot(cfgLink + "/sub"));
        QVERIFY(SyncStore::isSafeLocalSyncRoot(dir.filePath("SynologyDrive")));

        // 6. Non-HTTP(S) schemes rejected in normalizeHost.
        QVERIFY(SynologyClient::normalizeHost("file:///etc/passwd").isEmpty());
        QVERIFY(SynologyClient::normalizeHost("ftp://nas.local").isEmpty());
        QVERIFY(SynologyClient::normalizeHost("javascript:alert(1)").isEmpty());
        QCOMPARE(SynologyClient::normalizeHost("nas.local:5001/"), QString("https://nas.local:5001"));
        QCOMPARE(SynologyClient::normalizeHost("http://192.168.1.50:5000"), QString("http://192.168.1.50:5000"));

        // 7. SyncEngine refuses a tampered config task targeting $HOME directly.
        SyncEngine engine(&store, &client);
        SyncTask badTask;
        badTask.id = "bad1";
        badTask.localPath = QDir::homePath();
        badTask.remotePath = "/home/Drive";
        bool syncOk = true;
        done = false;
        engine.syncTask(badTask, false, [&](bool ok, const SyncSummary &, const QString &) {
            syncOk = ok;
            done = true;
        });
        QTRY_VERIFY(done);
        QVERIFY(!syncOk);
    }

    void serviceManagerWritesUnitAndToggles() {
        QTemporaryDir dir;
        const QString fakeBin = fakeSystemctl(dir.path());
        ServiceManager svc(dir.filePath("systemd/user"), fakeBin, "/opt/my apps/omadrive");
        QVERIFY(svc.available());

        bool done = false;
        svc.setEnabled(true, [&](bool ok, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            done = true;
        });
        QTRY_VERIFY(done);
        QVERIFY(svc.enabled());
        QVERIFY(svc.active());

        QFile unit(svc.unitFilePath());
        QVERIFY(unit.open(QIODevice::ReadOnly));
        const QByteArray unitData = unit.readAll();
        QVERIFY(unitData.contains("ExecStart=\"/opt/my apps/omadrive\" daemon"));
        QVERIFY(unitData.contains("UMask=0077"));

        done = false;
        svc.setEnabled(false, [&](bool ok, const QString &) {
            QVERIFY(ok);
            done = true;
        });
        QTRY_VERIFY(done);
        QVERIFY(!svc.enabled());
        QVERIFY(!QFile::exists(svc.unitFilePath()));
    }

    void cliStatusReturnsJsonWithoutDisplay() {
        QTemporaryDir dir;
        const QString bin = QCoreApplication::applicationDirPath() + "/omadrive";
        if (!QFile::exists(bin))
            QFAIL("omadrive binary not found beside test binary");

        QProcess proc;
        proc.start(bin, {"status", "--json", "--config", dir.path()});
        QVERIFY(proc.waitForFinished(5000));
        QCOMPARE(proc.exitCode(), 0);

        const QJsonObject obj = QJsonDocument::fromJson(proc.readAllStandardOutput()).object();
        QCOMPARE(obj.value("version").toString(), QString("0.1.0"));
        QVERIFY(!obj.value("architecture").toString().isEmpty());
        QVERIFY(obj.contains("fuseAvailable"));
        QVERIFY(obj.value("tasks").isArray());
    }

    void themeFallsBack() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#FFD60A"));
        QCOMPARE(theme.accentForeground(), QColor("black"));
        QVERIFY(!theme.light());
        QCOMPARE(theme.radius(), 0);
    }

    void themeReadsThePalette() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"light\"\n"
                                                         "theme_type = \"dark\"\n"
                                                         "accent = \"#112233\"\n"
                                                         "bg = #fafafa # paper\n"
                                                         "foreground = '#202020'\n"
                                                         "color1 = \"#aa0000\"\n"));

        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#112233"));
        QCOMPARE(theme.accentForeground(), QColor("white"));
        QCOMPARE(theme.background(), QColor("#fafafa"));
        QCOMPARE(theme.foreground(), QColor("#202020"));
        QCOMPARE(theme.colors().value("red").value<QColor>(), QColor("#aa0000"));
        QVERIFY(theme.light());
    }

    void themeAsksHyprlandAgainOnlyWhenItReloads() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));

        Theme theme(dir.path(), nullptr, command, events.fullServerName());
        QTRY_VERIFY(events.hasPendingConnections());
        QLocalSocket *hyprland = events.nextPendingConnection();
        QTRY_COMPARE(lines(hypr.filePath("calls")), 2);
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":10}"));
        QTest::qWait(300);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("activewindow>>kitty,~\nconfigrel");
        hyprland->flush();
        QTest::qWait(100);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("oaded>>\n");
        QTRY_COMPARE(theme.radius(), 10);
        QCOMPARE(lines(hypr.filePath("calls")), 3);
    }

    void themeReachesHyprlandOnceItListens() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        Theme theme(dir.path(), nullptr, command, hypr.filePath("events.sock"));
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":8}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));
        QTRY_VERIFY_WITH_TIMEOUT(events.hasPendingConnections(), 5000);
        QTRY_COMPARE(theme.radius(), 8);
    }

    void translatorFallsBackToEnglish() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Save").isNull());
    }

    void translatorFollowsTheLanguageFile() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "pt-BR\n"));
        QVERIFY(write(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open": "Abrir"})"));
        QVERIFY(write(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("pt-BR"));
        QCOMPARE(translator.translate("Main", "Save"), QString("Salvar"));
        QCOMPARE(translator.translate("Main", "Open"), QString("Abrir"));
        QVERIFY(translator.translate("Main", "Quit").isNull());
    }

    void translatorSeesAFirstPick() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/da.json", R"({"Save": "Gem"})"));
        Translator translator(dir.path() + "/omarchy/language", dir.path());
        QVERIFY(QDir(dir.path()).mkpath("omarchy"));
        QVERIFY(write(dir.path() + "/omarchy/language", "da\n"));
        QTRY_COMPARE(translator.translate("Main", "Save"), QString("Gem"));
    }

    void translatorPicksPluralForms() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "ru\n"));
        QVERIFY(write(dir.path() + "/en.json", R"({"%n clips": {"one": "%n clip", "other": "%n clips"},
                                                   "%n files": {"one": "%n file", "other": "%n files"}})"));
        QVERIFY(write(dir.path() + "/ru.json", R"({"%n clips": {"one": "%n клип", "few": "%n клипа", "many": "%n клипов", "other": "%n клипа"}})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 21), QString("%n клип"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 22), QString("%n клипа"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 25), QString("%n клипов"));
        QCOMPARE(translator.translate("Main", "%n files", nullptr, 21), QString("%n files"));
    }

    void englishCatalogListsEveryString() {
        const QString sources = QFileInfo(QFINDTESTDATA("../src/Main.qml")).absolutePath();
        QStringList problems;
        const QMap<QString, bool> used = translatables(sources, &problems);
        const QJsonObject english = readCatalog(sources + "/i18n/en.json");
        for (auto it = used.begin(); it != used.end(); ++it) {
            const QJsonValue value = english.value(it.key());
            if (value.isUndefined())
                problems << "missing from en.json: " + it.key();
            else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"}
                                    || value.toObject().value("other").toString() != it.key()))
                problems << "counted, so needs its one and other forms: " + it.key();
            else if (!it.value() && value.toString() != it.key())
                problems << "should be itself: " + it.key();
        }
        for (const QString &key : english.keys())
            if (!used.contains(key))
                problems << "in en.json but no source translates it: " + key;
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogsMatchTheEnglishOne() {
        const QString folder = QFileInfo(QFINDTESTDATA("../src/i18n/en.json")).absolutePath();
        const QJsonObject english = readCatalog(folder + "/en.json");
        QStringList problems;
        for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
            const QString code = file.completeBaseName();
            const QJsonObject catalog = readCatalog(file.filePath());
            if (catalog.isEmpty())
                problems << code + ": not a JSON object, or empty";
            QSet<QString> categories{"other", Translator::pluralCategory(code, 1000000)};
            for (long long n = 0; n <= 1000; ++n)
                categories << Translator::pluralCategory(code, n);
            for (auto it = catalog.begin(); it != catalog.end(); ++it) {
                const QString where = code + ": " + it.key() + ": ";
                const QJsonValue source = english.value(it.key());
                if (source.isUndefined()) {
                    problems << where + "not in en.json";
                } else if (source.isString()) {
                    if (!it.value().isString() || it.value().toString().isEmpty())
                        problems << where + "needs a translation";
                    else if (placeholders(it.value().toString()) != placeholders(it.key()))
                        problems << where + "has other placeholders than the English";
                } else {
                    const QJsonObject forms = it.value().toObject();
                    const QStringList wanted = placeholders(source.toObject().value("other").toString());
                    for (const QString &category : categories)
                        if (forms.value(category).toString().isEmpty())
                            problems << where + "needs its " + category + " form";
                    for (auto form = forms.begin(); form != forms.end(); ++form) {
                        const QStringList has = placeholders(form.value().toString());
                        QStringList needed = wanted;
                        if (form.key() != "other")
                            needed.removeIf([&](const QString &p) { return p.endsWith('n') && !has.contains(p); });
                        if (has != needed)
                            problems << where + form.key() + " has other placeholders than the English";
                    }
                }
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void windowLoadsAndAnswersTheKeyboard() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());

        auto *client = new FakeRemoteClient();
        client->files.insert("/home/Drive/proposal.pdf", {false, QByteArray(2048, 'P'), 1700000100});
        auto *creds = new MemoryCredentialStore();
        auto *picker = new FakeFilePicker();
        auto *svc = new ServiceManager(dir.filePath("systemd"), fakeSystemctl(dir.path()), "/usr/bin/omadrive");

        Backend backend(dir.filePath("cfg"), dir.filePath("cache"), client, creds, picker, svc, false);
        client->setParent(&backend);
        creds->setParent(&backend);
        picker->setParent(&backend);
        svc->setParent(&backend);

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        // Welcome highlighted button uses accentForeground for contrast.
        auto *welcomeBtn = item(window->contentItem(), "welcomeConnectButton");
        QVERIFY(welcomeBtn);
        QCOMPARE(welcomeBtn->property("contentItem").value<QQuickItem *>()->property("color").value<QColor>(),
                 theme.accentForeground());

        // Press C to open Connect NAS dialog.
        auto *connectDlg = window->findChild<QObject *>("connectDialog");
        QVERIFY(connectDlg);
        QTest::keyClick(window, 'c');
        QTRY_VERIFY(connectDlg->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!connectDlg->property("visible").toBool());

        // Connect and add a Smart Sync task, then trigger Space to sync.
        backend.connectNas("https://nas.local:5001", "alex", "pw", "", true);
        QTRY_VERIFY(backend.connected());
        backend.addOrUpdateTask("", "My Drive", dir.filePath("local"), "/home/Drive",
                                "two-way", "keep-both", true, false, 30, 0, "");
        QTRY_COMPARE(backend.selectedFiles().size(), 1);
        QCOMPARE(backend.selectedFiles().first().toMap().value("state").toString(), QString("online"));

        auto *detailTitle = item(window->contentItem(), "detailTaskName");
        QVERIFY(detailTitle);
        QCOMPARE(detailTitle->property("text").toString(), QString("My Drive"));

        // Press ? to open shortcuts popup, Escape to close.
        auto *help = window->findChild<QObject *>("help");
        QVERIFY(help);
        QTest::keyClick(window, '?');
        QTRY_VERIFY(help->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }
};

QTEST_MAIN(OmadriveTests)
#include "omadrive_tests.moc"
