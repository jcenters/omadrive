#include <QCryptographicHash>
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
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslKey>
#include <QSslSocket>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QUrlQuery>
#include <QtTest>
#include <atomic>
#include <cerrno>
#include <fcntl.h>
#include <random>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

#include "backend.h"
#include "credentials.h"
#include "filepicker.h"
#include "servicemanager.h"
#include "smartmount.h"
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
        QString fileId = {};
        QString versionId = {};
        qint64 syncId = 0;
        QString remoteHash = {};
    };

    explicit FakeRemoteClient(QObject *parent = nullptr) : RemoteClient(parent) {}

    QHash<QString, RemoteFile> files;
    bool connected = false;
    QString currentHost;
    QString currentUser;
    QString activeSessionHost;
    QString activeSessionUser;
    bool holdNextListTree = false;
    std::function<void()> heldListTree;
    bool holdNextDownload = false;
    std::function<void()> heldDownload;
    bool holdNextConnect = false;
    QList<std::function<void()>> heldConnects;
    std::function<void(const QString &remotePath)> onBeforeStat;
    bool legacyNoRevisionIds = false;
    bool asyncCallbacks = false;
    double faultRate = 0.0;
    std::mt19937 *faultRng = nullptr;

    QString effectiveRemoteHash(const RemoteFile &rf) const {
        if (legacyNoRevisionIds || rf.isDir)
            return {};
        if (!rf.remoteHash.isEmpty())
            return rf.remoteHash;
        return QString::fromLatin1(QCryptographicHash::hash(rf.content, QCryptographicHash::Sha256).toHex()).toLower();
    }

    QString effectiveFileId(const QString &path, const RemoteFile &rf) const {
        if (legacyNoRevisionIds)
            return {};
        return !rf.fileId.isEmpty() ? rf.fileId : (QStringLiteral("fid:") + path);
    }

    bool shouldInjectFault() {
        if (!faultRng || faultRate <= 0.0)
            return false;
        std::uniform_real_distribution<double> dist(0.0, 1.0);
        return dist(*faultRng) < faultRate;
    }

    void dispatch(std::function<void()> fn) {
        if (!fn)
            return;
        if (asyncCallbacks)
            QTimer::singleShot(0, this, std::move(fn));
        else
            fn();
    }

    void releaseHeldListTree() {
        if (heldListTree) {
            auto fn = std::move(heldListTree);
            heldListTree = nullptr;
            fn();
        }
    }

    void releaseHeldDownload() {
        if (heldDownload) {
            auto fn = std::move(heldDownload);
            heldDownload = nullptr;
            fn();
        }
    }

    void configure(const QString &host, const QString &username, const QString &, bool,
                   const QString & = {}, const QString & = {}, const QString & = {}) override {
        currentHost = host;
        currentUser = username;
    }
    bool isConnected() const override { return connected; }
    QString host() const override { return currentHost; }
    QString username() const override { return currentUser; }

    void connectServer(const QString &, std::function<void(bool, bool, const QString &)> cb) override {
        const QString h = currentHost;
        const QString u = currentUser;
        auto finish = [this, h, u, cb]() {
            connected = true;
            activeSessionHost = h;
            activeSessionUser = u;
            if (cb)
                cb(true, false, {});
        };
        if (holdNextConnect) {
            holdNextConnect = false;
            heldConnects.append(std::move(finish));
            return;
        }
        finish();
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
            items.append({rest, it.key(), it.value().isDir, it.value().content.size(), it.value().mtime,
                          it.value().fileId, it.value().syncId, it.value().versionId, it.value().remoteHash});
        }
        if (cb)
            cb(true, items, {});
    }

    void statRemoteItem(const QString &remotePath,
                        std::function<void(bool ok, bool exists, const RemoteItem &item, const QString &error)> cb) override {
        const QString norm = normalizeRemotePath(remotePath);
        if (onBeforeStat)
            onBeforeStat(norm);
        if (shouldInjectFault()) {
            dispatch([cb]() { if (cb) cb(false, false, {}, QStringLiteral("Injected stat fault")); });
            return;
        }
        if (!files.contains(norm)) {
            dispatch([cb]() { if (cb) cb(true, false, {}, {}); });
            return;
        }
        const RemoteFile rf = files.value(norm);
        const int slash = norm.lastIndexOf(QLatin1Char('/'));
        const QString name = slash >= 0 ? norm.mid(slash + 1) : norm;
        RemoteItem item{name, norm, rf.isDir, rf.isDir ? 0 : rf.content.size(), rf.mtime,
                        effectiveFileId(norm, rf), rf.syncId, rf.versionId, effectiveRemoteHash(rf)};
        dispatch([cb, item]() { if (cb) cb(true, true, item, {}); });
    }

    void listTree(const QString &remotePath, const QStringList &ignorePatterns,
                  std::function<void(bool, const SyncManifest &, const QString &)> cb) override {
        auto run = [this, remotePath, ignorePatterns, cb]() {
            if (shouldInjectFault()) {
                dispatch([cb]() { if (cb) cb(false, {}, QStringLiteral("Injected listTree fault")); });
                return;
            }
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
                e.remoteFileId = effectiveFileId(it.key(), it.value());
                e.remoteSyncId = it.value().syncId;
                e.remoteVersionId = it.value().versionId;
                e.remoteHash = effectiveRemoteHash(it.value());
                manifest.insert(rel, e);
            }
            dispatch([cb, manifest]() { if (cb) cb(true, manifest, {}); });
        };
        if (holdNextListTree) {
            holdNextListTree = false;
            heldListTree = std::move(run);
            return;
        }
        run();
    }

    void createFolder(const QString &remotePath, std::function<void(bool, const QString &)> cb) override {
        if (shouldInjectFault()) {
            dispatch([cb]() { if (cb) cb(false, QStringLiteral("Injected createFolder fault")); });
            return;
        }
        files.insert(normalizeRemotePath(remotePath), {true, {}, QDateTime::currentSecsSinceEpoch()});
        dispatch([cb]() { if (cb) cb(true, {}); });
    }

    using RemoteClient::uploadFile;
    void uploadFile(const QString &localRootPath, const QString &relativePath, const QString &remotePath,
                    qint64 localMtimeSecs, bool allowOverwrite,
                    std::function<void(const UploadResult &)> cb) override {
        if (shouldInjectFault()) {
            dispatch([cb]() { if (cb) cb({false, 0, 0, {}, QStringLiteral("Injected upload fault"), {}, 0, {}, {}}); });
            return;
        }
        const QString norm = normalizeRemotePath(remotePath);
        if (!allowOverwrite && files.contains(norm)) {
            dispatch([cb]() { if (cb) cb({false, 0, 0, {}, QStringLiteral("Remote file already exists"), {}, 0, {}, {}}); });
            return;
        }
        QString err;
        const int fd = SyncStore::openContainedReadOnly(localRootPath, relativePath, &err);
        if (fd < 0) {
            dispatch([cb, err]() { if (cb) cb({false, 0, 0, {}, err, {}, 0, {}, {}}); });
            return;
        }
        QFile f;
        if (!f.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
            const QString ferr = f.errorString();
            dispatch([cb, ferr]() { if (cb) cb({false, 0, 0, {}, ferr, {}, 0, {}, {}}); });
            return;
        }
        const QByteArray bytes = f.readAll();
        const QString sha = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()).toLower();
        const qint64 mtime = localMtimeSecs > 0 ? localMtimeSecs : QDateTime::currentSecsSinceEpoch();
        RemoteFile stored{false, bytes, mtime,
                          legacyNoRevisionIds ? QString() : (QStringLiteral("fid:") + norm),
                          {}, 0,
                          legacyNoRevisionIds ? QString() : sha};
        files.insert(norm, stored);
        dispatch([cb, mtime, bytes, sha, stored]() {
            if (cb)
                cb({true, mtime, bytes.size(), sha, {}, stored.fileId, stored.syncId, stored.versionId, stored.remoteHash});
        });
    }

    using RemoteClient::downloadFile;
    void downloadFile(const QString &remotePath, const QString &localRootPath, const QString &relativePath,
                      qint64 remoteMtimeSecs, bool noOverwrite, const DownloadPrecondition &precondition,
                      std::function<void(const DownloadResult &)> cb) override {
        const QString norm = normalizeRemotePath(remotePath);
        auto finish = [this, norm, localRootPath, relativePath, remoteMtimeSecs, noOverwrite, precondition, cb]() {
            if (shouldInjectFault()) {
                dispatch([cb]() { if (cb) cb({false, 0, {}, QStringLiteral("Injected download fault")}); });
                return;
            }
            if (!files.contains(norm) || files.value(norm).isDir) {
                dispatch([cb]() { if (cb) cb({false, 0, {}, QStringLiteral("Missing remote file")}); });
                return;
            }
            const QString localPath = SyncStore::resolveContainedPath(localRootPath, relativePath);
            if (localPath.isEmpty()) {
                dispatch([cb]() { if (cb) cb({false, 0, {}, QStringLiteral("Rejected unsafe path.")}); });
                return;
            }
            if (noOverwrite && QFileInfo::exists(localPath)) {
                dispatch([cb]() { if (cb) cb({false, 0, {}, QStringLiteral("File already exists"), {}, true}); });
                return;
            }
            QString preservedConflictRel;
            if (!noOverwrite && precondition.checkExisting && QFileInfo::exists(localPath)) {
                quint64 curInode = 0;
                qint64 curCtimeNs = 0;
                qint64 curSize = -1;
                if (SyncStore::statContainedFile(localRootPath, relativePath, nullptr, &curInode, &curCtimeNs, &curSize)
                    && (curInode != precondition.expectedInode
                        || curCtimeNs != precondition.expectedCtimeNs
                        || curSize != precondition.expectedSize)) {
                    const QDateTime now = QDateTime::currentDateTimeUtc();
                    bool saved = false;
                    QString copyErr;
                    for (int attempt = 0; attempt < 64; ++attempt) {
                        const QString cand = SyncStore::conflictCopyPath(relativePath, now, attempt);
                        int copyErrno = 0;
                        if (SyncStore::copyContainedFileAtomically(localRootPath, relativePath, cand,
                                                                   &copyErr, true, &copyErrno)) {
                            preservedConflictRel = cand;
                            saved = true;
                            break;
                        }
                        if (copyErrno != EEXIST)
                            break;
                    }
                    if (!saved) {
                        dispatch([cb, copyErr]() { if (cb) cb({false, 0, {}, copyErr}); });
                        return;
                    }
                }
            }
            const QByteArray bytes = files.value(norm).content;
            if (!write(localPath, bytes)) {
                dispatch([cb]() { if (cb) cb({false, 0, {}, QStringLiteral("Write failed")}); });
                return;
            }
            if (remoteMtimeSecs > 0) {
                QFile f(localPath);
                if (f.open(QIODevice::ReadWrite | QIODevice::ExistingOnly)) {
                    f.setFileTime(QDateTime::fromSecsSinceEpoch(remoteMtimeSecs), QFileDevice::FileModificationTime);
                    f.close();
                }
            }
            const QString sha = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()).toLower();
            dispatch([cb, bytes, sha, preservedConflictRel]() {
                if (cb)
                    cb({true, bytes.size(), sha, {}, preservedConflictRel, false});
            });
        };
        if (holdNextDownload) {
            holdNextDownload = false;
            heldDownload = std::move(finish);
            return;
        }
        finish();
    }

    using RemoteClient::deletePath;
    void deletePath(const QString &remotePath, bool isDir, std::function<void(const DeleteResult &)> cb) override {
        if (shouldInjectFault()) {
            dispatch([cb]() { if (cb) cb({false, false, false, QStringLiteral("Injected delete fault")}); });
            return;
        }
        const QString norm = normalizeRemotePath(remotePath);
        if (isDir) {
            const QString prefix = norm + QLatin1Char('/');
            for (const QString &key : files.keys()) {
                if (key.startsWith(prefix)) {
                    dispatch([cb]() { if (cb) cb({true, false, true, {}}); });
                    return;
                }
            }
        }
        files.remove(norm);
        dispatch([cb]() { if (cb) cb({true, true, false, {}}); });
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
    bool driveApiMode = false;
    bool omitDriveRevisionIds = false;
    bool requireOtp = false;
    bool injectJsonDownloadError = false;
    bool injectRedirect = false;
    bool injectDirectoryCycle = false;
    bool injectIncompletePage = false;
    QByteArray rawListResponseOverride;
    QString injectAsyncDeleteTaskId;
    bool abortTaskStatusConnection = false;
    bool keepTaskStatusRunning = false;
    int injectCreateFolderErrorCode = 0;
    int injectDeleteErrorCode = 0;
    bool expireNextSessionOnce = false;
    bool holdNextLogin = false;
    std::function<void()> heldLogin;
    QString loginSid = QStringLiteral("sid_test_1");
    QString loginToken = QStringLiteral("tok_1");
    QString loginDid;
    QString lastCookieHeader;
    QString lastSynoTokenHeader;
    int loginCount = 0;
    bool lastDeleteRecursive = true;
    bool lastUploadOverwrite = true;
    QHash<QString, QByteArray> storedFiles{
        {QStringLiteral("/home/Drive/hello.txt"), "hello from nas"},
    };
    QHash<QString, qint64> storedMtimes;
    QString lastUploadedFile;
    QByteArray lastUploadedBody;
    QStringList deletedPaths;
    bool sawSidInQuery = false;
    bool sawSessionCookie = false;

    void releaseHeldLogin() {
        if (heldLogin) {
            auto fn = std::move(heldLogin);
            heldLogin = nullptr;
            fn();
        }
    }

private:
    static QHash<QString, QString> parseFormEncoded(const QByteArray &raw, bool plusAsSpace) {
        QHash<QString, QString> out;
        for (const QByteArray &part : raw.split('&')) {
            if (part.isEmpty())
                continue;
            const int eq = part.indexOf('=');
            QByteArray rawK = eq >= 0 ? part.left(eq) : part;
            QByteArray rawV = eq >= 0 ? part.mid(eq + 1) : QByteArray();
            if (plusAsSpace) {
                rawK.replace('+', ' ');
                rawV.replace('+', ' ');
            }
            const QString k = QString::fromUtf8(QByteArray::fromPercentEncoding(rawK));
            const QString v = QString::fromUtf8(QByteArray::fromPercentEncoding(rawV));
            out.insert(k, v);
        }
        return out;
    }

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
        const QByteArray target = parts.size() >= 2 ? parts.at(1) : QByteArray();
        QHash<QString, QString> params;
        const int qMark = target.indexOf('?');
        if (qMark >= 0) {
            const auto qp = parseFormEncoded(target.mid(qMark + 1), false);
            for (auto it = qp.begin(); it != qp.end(); ++it)
                params.insert(it.key(), it.value());
        }
        if (params.contains(QStringLiteral("_sid")))
            sawSidInQuery = true;
        for (const QByteArray &line : lines) {
            const QByteArray lower = line.toLower();
            if (lower.startsWith("cookie:"))
                lastCookieHeader = QString::fromUtf8(line.mid(7).trimmed());
            if (lower.startsWith("x-syno-token:"))
                lastSynoTokenHeader = QString::fromUtf8(line.mid(13).trimmed());
        }
        if (headerPart.toLower().contains("cookie: id=" + loginSid.toUtf8().toLower()))
            sawSessionCookie = true;
        if (parts.first() == "POST" && !headerPart.toLower().contains("multipart/form-data")) {
            // Standard application/x-www-form-urlencoded decoding: '+' -> ' ', then %XX once.
            const auto bp = parseFormEncoded(body, true);
            for (auto it = bp.begin(); it != bp.end(); ++it)
                params.insert(it.key(), it.value());
        }

        const QString api = params.value(QStringLiteral("api"));
        const QString method = params.value(QStringLiteral("method"));

        if (api == QLatin1String("SYNO.API.Info")) {
            QJsonObject data{
                {QStringLiteral("SYNO.API.Auth"), QJsonObject{{QStringLiteral("path"), QStringLiteral("auth.cgi")}, {QStringLiteral("maxVersion"), 6}}},
                {QStringLiteral("SYNO.FileStation.List"), QJsonObject{{QStringLiteral("path"), QStringLiteral("entry.cgi")}, {QStringLiteral("maxVersion"), 2}}},
                {QStringLiteral("SYNO.FileStation.Upload"), QJsonObject{{QStringLiteral("path"), QStringLiteral("entry.cgi")}, {QStringLiteral("maxVersion"), 2}}},
                {QStringLiteral("SYNO.FileStation.Download"), QJsonObject{{QStringLiteral("path"), QStringLiteral("entry.cgi")}, {QStringLiteral("maxVersion"), 2}}},
                {QStringLiteral("SYNO.FileStation.CreateFolder"), QJsonObject{{QStringLiteral("path"), QStringLiteral("entry.cgi")}, {QStringLiteral("maxVersion"), 2}}},
                {QStringLiteral("SYNO.FileStation.Delete"), QJsonObject{{QStringLiteral("path"), QStringLiteral("entry.cgi")}, {QStringLiteral("maxVersion"), 2}}},
            };
            if (driveApiMode) {
                data.insert(QStringLiteral("SYNO.SynologyDrive.TeamFolders"),
                            QJsonObject{{QStringLiteral("path"), QStringLiteral("entry.cgi")}, {QStringLiteral("maxVersion"), 1}});
                data.insert(QStringLiteral("SYNO.SynologyDrive.Files"),
                            QJsonObject{{QStringLiteral("path"), QStringLiteral("entry.cgi")}, {QStringLiteral("maxVersion"), 2}});
                data.insert(QStringLiteral("SYNO.SynologyDrive.Tasks"),
                            QJsonObject{{QStringLiteral("path"), QStringLiteral("entry.cgi")}, {QStringLiteral("maxVersion"), 1}});
            }
            sendResponse(sock, QJsonDocument(QJsonObject{{QStringLiteral("success"), true}, {QStringLiteral("data"), data}}).toJson());
            return;
        }

        if (api == QLatin1String("SYNO.API.Auth") && method == QLatin1String("login")) {
            const QString otp = params.value(QStringLiteral("otp_code"));
            auto sendLogin = [this, sock, otp]() {
                if (!sock || sock->state() != QAbstractSocket::ConnectedState)
                    return;
                if (requireOtp && otp != QLatin1String("123456")) {
                    sendResponse(sock, R"({"success":false,"error":{"code":403}})");
                    return;
                }
                ++loginCount;
                QJsonObject data{
                    {QStringLiteral("sid"), loginSid},
                    {QStringLiteral("synotoken"), loginToken},
                };
                if (!loginDid.isEmpty())
                    data.insert(QStringLiteral("did"), loginDid);
                sendResponse(sock, QJsonDocument(QJsonObject{{QStringLiteral("success"), true}, {QStringLiteral("data"), data}}).toJson());
            };
            if (holdNextLogin) {
                holdNextLogin = false;
                QPointer<QTcpSocket> sockPtr(sock);
                heldLogin = [sendLogin = std::move(sendLogin), sockPtr]() {
                    if (sockPtr)
                        sendLogin();
                };
                return;
            }
            sendLogin();
            return;
        }

        if (api == QLatin1String("SYNO.API.Auth") && method == QLatin1String("logout")) {
            sendResponse(sock, R"({"success":true})");
            return;
        }

        if (expireNextSessionOnce) {
            expireNextSessionOnce = false;
            sendResponse(sock, R"({"success":false,"error":{"code":119}})", "application/json");
            return;
        }

        if (api == QLatin1String("SYNO.SynologyDrive.TeamFolders") && method == QLatin1String("list")) {
            sendResponse(sock, R"({"success":true,"data":{"items":[{"name":"TeamFolder","file_id":"10"}]}})");
            return;
        }

        if (api == QLatin1String("SYNO.SynologyDrive.Files")) {
            auto unquoteJsonStr = [](const QString &s) {
                const QJsonArray arr = QJsonDocument::fromJson((QStringLiteral("[") + s + QStringLiteral("]")).toUtf8()).array();
                return arr.isEmpty() ? s : arr.first().toString();
            };
            if (method == QLatin1String("list")) {
                if (!rawListResponseOverride.isEmpty()) {
                    sendResponse(sock, rawListResponseOverride);
                    return;
                }
                const QString folder = unquoteJsonStr(params.value(QStringLiteral("path")));
                QJsonArray items;
                const QString prefix = folder + QLatin1Char('/');
                for (auto it = storedFiles.begin(); it != storedFiles.end(); ++it) {
                    if (!it.key().startsWith(prefix))
                        continue;
                    const QString name = it.key().mid(prefix.size());
                    if (name.contains(QLatin1Char('/')))
                        continue;
                    const qint64 mt = storedMtimes.value(it.key(), 1700000100);
                    QJsonObject obj{
                        {QStringLiteral("name"), name},
                        {QStringLiteral("display_path"), it.key()},
                        {QStringLiteral("type"), QStringLiteral("file")},
                        {QStringLiteral("size"), it.value().size()},
                        {QStringLiteral("modified_time"), mt},
                        {QStringLiteral("file_id"), QStringLiteral("fid_") + name},
                    };
                    if (!omitDriveRevisionIds) {
                        obj.insert(QStringLiteral("hash"),
                                   QString::fromLatin1(QCryptographicHash::hash(it.value(), QCryptographicHash::Md5).toHex()));
                    }
                    items.append(obj);
                }
                const QJsonObject resp{
                    {QStringLiteral("success"), true},
                    {QStringLiteral("data"), QJsonObject{
                        {QStringLiteral("total"), injectIncompletePage ? 10 : items.size()},
                        {QStringLiteral("items"), injectIncompletePage ? QJsonArray{} : items},
                    }},
                };
                sendResponse(sock, QJsonDocument(resp).toJson());
                return;
            }
            if (method == QLatin1String("get")) {
                const QString path = unquoteJsonStr(params.value(QStringLiteral("path")));
                if (!storedFiles.contains(path)) {
                    sendResponse(sock, R"({"success":false,"error":{"code":1002}})");
                    return;
                }
                const int slash = path.lastIndexOf(QLatin1Char('/'));
                const QString name = slash >= 0 ? path.mid(slash + 1) : path;
                const qint64 mt = storedMtimes.value(path, 1700000100);
                QJsonObject data{
                    {QStringLiteral("name"), name},
                    {QStringLiteral("display_path"), path},
                    {QStringLiteral("type"), QStringLiteral("file")},
                    {QStringLiteral("size"), storedFiles.value(path).size()},
                    {QStringLiteral("modified_time"), mt},
                    {QStringLiteral("file_id"), QStringLiteral("fid_") + name},
                };
                if (!omitDriveRevisionIds) {
                    data.insert(QStringLiteral("hash"),
                                QString::fromLatin1(QCryptographicHash::hash(storedFiles.value(path), QCryptographicHash::Md5).toHex()));
                }
                sendResponse(sock, QJsonDocument(QJsonObject{{QStringLiteral("success"), true}, {QStringLiteral("data"), data}}).toJson());
                return;
            }
            if (method == QLatin1String("download")) {
                const QJsonArray filesArr = QJsonDocument::fromJson(params.value(QStringLiteral("files")).toUtf8()).array();
                const QString path = filesArr.isEmpty() ? QString() : filesArr.first().toString();
                if (!storedFiles.contains(path)) {
                    sendResponse(sock, R"({"success":false,"error":{"code":1002}})", "application/json");
                    return;
                }
                sendResponse(sock, storedFiles.value(path), "application/octet-stream");
                return;
            }
            if (method == QLatin1String("delete")) {
                const QJsonArray filesArr = QJsonDocument::fromJson(params.value(QStringLiteral("files")).toUtf8()).array();
                if (!injectAsyncDeleteTaskId.isEmpty()) {
                    sendResponse(sock, QJsonDocument(QJsonObject{
                        {QStringLiteral("success"), true},
                        {QStringLiteral("data"), QJsonObject{{QStringLiteral("async_task_id"), injectAsyncDeleteTaskId}}},
                    }).toJson());
                    return;
                }
                for (const QJsonValue &v : filesArr) {
                    const QString p = v.toString();
                    deletedPaths.append(p);
                    storedFiles.remove(p);
                }
                sendResponse(sock, R"({"success":true,"data":{}})");
                return;
            }
        }

        if (api == QLatin1String("SYNO.SynologyDrive.Tasks") && method == QLatin1String("get")) {
            if (abortTaskStatusConnection) {
                sock->abort();
                return;
            }
            if (keepTaskStatusRunning) {
                sendResponse(sock, R"({"success":true,"data":{"status":"running","has_more":true}})");
                return;
            }
            sendResponse(sock, R"({"success":true,"data":{"status":"finished","has_more":false}})");
            return;
        }

        if (api == QLatin1String("SYNO.FileStation.List") && method == QLatin1String("list_share")) {
            sendResponse(sock, R"({"success":true,"data":{"shares":[{"name":"home","path":"/home","isdir":true}]}})");
            return;
        }

        if (api == QLatin1String("SYNO.FileStation.List") && method == QLatin1String("list")) {
            if (!rawListResponseOverride.isEmpty()) {
                sendResponse(sock, rawListResponseOverride);
                return;
            }
            const QString folder = params.value(QStringLiteral("folder_path"));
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
                const qint64 mt = storedMtimes.value(it.key(), 1700000100);
                files.append(QJsonObject{
                    {QStringLiteral("name"), name},
                    {QStringLiteral("path"), it.key()},
                    {QStringLiteral("isdir"), false},
                    {QStringLiteral("additional"), QJsonObject{
                        {QStringLiteral("size"), it.value().size()},
                        {QStringLiteral("time"), QJsonObject{{QStringLiteral("mtime"), mt}}},
                    }},
                });
            }
            const QJsonObject resp{
                {QStringLiteral("success"), true},
                {QStringLiteral("data"), QJsonObject{
                    {QStringLiteral("total"), injectIncompletePage ? 10 : files.size()},
                    {QStringLiteral("files"), injectIncompletePage ? QJsonArray{} : files},
                }},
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
            const QString path = params.value(QStringLiteral("path"));
            if (!storedFiles.contains(path)) {
                sendResponse(sock, R"({"success":false,"error":{"code":408}})", "application/json");
                return;
            }
            sendResponse(sock, storedFiles.value(path), "application/octet-stream");
            return;
        }

        if (api == QLatin1String("SYNO.FileStation.Upload")) {
            const QRegularExpression re(QStringLiteral("filename=\"([^\"]+)\""));
            const auto match = re.match(QString::fromUtf8(body));
            lastUploadedFile = match.hasMatch() ? match.captured(1) : QString();
            lastUploadedBody = body;
            lastUploadOverwrite = !body.contains("name=\"overwrite\"\r\n\r\nfalse");
            sendResponse(sock, R"({"success":true,"data":{"blSkip":false}})");
            return;
        }

        if (api == QLatin1String("SYNO.FileStation.CreateFolder")) {
            if (injectCreateFolderErrorCode != 0) {
                sendResponse(sock, QStringLiteral(R"({"success":false,"error":{"code":%1}})")
                                       .arg(injectCreateFolderErrorCode)
                                       .toUtf8());
                return;
            }
            sendResponse(sock, R"({"success":true})");
            return;
        }

        if (api == QLatin1String("SYNO.FileStation.Delete")) {
            lastDeleteRecursive = (params.value(QStringLiteral("recursive")) == QLatin1String("true"));
            if (injectDeleteErrorCode != 0) {
                sendResponse(sock, QStringLiteral(R"({"success":false,"error":{"code":%1}})")
                                       .arg(injectDeleteErrorCode)
                                       .toUtf8());
                return;
            }
            const QString p = params.value(QStringLiteral("path"));
            deletedPaths.append(p);
            storedFiles.remove(p);
            sendResponse(sock, R"({"success":true})");
            return;
        }

        sendResponse(sock, R"({"success":true})");
    }
};

// Minimal loopback HTTPS server for real QSslSocket TLS pinning tests.
class MockTlsDsmServer : public QTcpServer {
public:
    explicit MockTlsDsmServer(QObject *parent = nullptr) : QTcpServer(parent) {}

    bool loadCert(const QString &certPath, const QString &keyPath) {
        QFile cf(certPath), kf(keyPath);
        if (!cf.open(QIODevice::ReadOnly) || !kf.open(QIODevice::ReadOnly))
            return false;
        cert = QSslCertificate(&cf, QSsl::Pem);
        key = QSslKey(&kf, QSsl::Rsa, QSsl::Pem);
        return !cert.isNull() && !key.isNull();
    }

    QString certSha256() const {
        return QString::fromLatin1(cert.digest(QCryptographicHash::Sha256).toHex()).toLower();
    }

    QString url() const { return QStringLiteral("https://127.0.0.1:%1").arg(serverPort()); }

    QSslCertificate cert;
    QList<QSslCertificate> extraChain;
    QSslKey key;
    bool sawLoginRequest = false;
    QByteArray receivedPlaintext;

protected:
    void incomingConnection(qintptr handle) override {
        auto *sock = new QSslSocket(this);
        if (!sock->setSocketDescriptor(handle)) {
            sock->deleteLater();
            return;
        }
        QSslConfiguration cfg = QSslConfiguration::defaultConfiguration();
        if (!extraChain.isEmpty()) {
            QList<QSslCertificate> chain;
            chain.append(cert);
            chain.append(extraChain);
            cfg.setLocalCertificateChain(chain);
        } else {
            cfg.setLocalCertificate(cert);
        }
        cfg.setPrivateKey(key);
        sock->setSslConfiguration(cfg);

        auto buf = std::make_shared<QByteArray>();
        QObject::connect(sock, &QSslSocket::readyRead, sock, [this, sock, buf]() {
            const QByteArray chunk = sock->readAll();
            receivedPlaintext.append(chunk);
            buf->append(chunk);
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
            const QByteArray body = buf->mid(hdrEnd + 4, contentLength);
            const QList<QByteArray> lines = headerPart.split('\n');
            const QList<QByteArray> parts = lines.first().trimmed().split(' ');
            const QString target = parts.size() >= 2 ? QString::fromUtf8(parts.at(1)) : QString();
            QUrlQuery q(QUrl(QStringLiteral("https://localhost") + target));
            if (parts.first() == "POST") {
                QUrlQuery bq(QString::fromUtf8(body));
                for (const auto &item : bq.queryItems(QUrl::FullyDecoded))
                    q.addQueryItem(item.first, item.second);
            }
            const QString api = q.queryItemValue(QStringLiteral("api"), QUrl::FullyDecoded);
            QByteArray respBody = R"({"success":true})";
            if (api == QLatin1String("SYNO.API.Info")) {
                respBody = R"({"success":true,"data":{"SYNO.API.Auth":{"path":"auth.cgi","maxVersion":6}}})";
            } else if (api == QLatin1String("SYNO.API.Auth")) {
                sawLoginRequest = true;
                respBody = R"({"success":true,"data":{"sid":"tls_sid_1","synotoken":"tok_tls"}})";
            }
            const QByteArray resp =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: application/json\r\n"
                "Content-Length: " + QByteArray::number(respBody.size()) + "\r\n"
                "Connection: close\r\n\r\n" + respBody;
            sock->write(resp);
            sock->flush();
            sock->disconnectFromHost();
        });
        QObject::connect(sock, &QSslSocket::disconnected, sock, &QObject::deleteLater);
        sock->startServerEncryption();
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
        manifest.insert("a.pdf", {"a.pdf", false, 1000, 0, 100, HydrationState::Online, 0, {}});
        manifest.insert("b.pdf", {"b.pdf", false, 400, 100, 100, HydrationState::Hydrated, 100, {}});
        manifest.insert("c.pdf", {"c.pdf", false, 600, 100, 100, HydrationState::Pinned, 100, {}});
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
        baseline.insert("cloud-old.mov", {"cloud-old.mov", false, 5000, 0, 100, HydrationState::Online, 0, {}});
        // Online-only whose remote size changed: update metadata, do not download.
        baseline.insert("cloud-updated.mov", {"cloud-updated.mov", false, 5000, 0, 100, HydrationState::Online, 0, {}});
        // Online-only deleted remotely: forget from baseline.
        baseline.insert("cloud-gone.mov", {"cloud-gone.mov", false, 5000, 0, 100, HydrationState::Online, 0, {}});
        // Hydrated file deleted locally: delete remote.
        baseline.insert("local-del.txt", {"local-del.txt", false, 10, 100, 100, HydrationState::Hydrated, 100, {}});

        SyncManifest local;
        local.insert("new-local.txt", {"new-local.txt", false, 20, 200, 0, HydrationState::Hydrated, 200, {}});

        SyncManifest remote;
        remote.insert("cloud-old.mov", {"cloud-old.mov", false, 5000, 0, 100, HydrationState::Online, 0, {}});
        remote.insert("cloud-updated.mov", {"cloud-updated.mov", false, 6000, 0, 250, HydrationState::Online, 0, {}});
        remote.insert("local-del.txt", {"local-del.txt", false, 10, 0, 100, HydrationState::Online, 0, {}});
        remote.insert("brand-new-nas.iso", {"brand-new-nas.iso", false, 9999, 0, 300, HydrationState::Online, 0, {}});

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

        const QString verifiedSha(64, QLatin1Char('a'));
        SyncManifest manifest;
        // Clean, old, verified -> evicted by age.
        manifest.insert("old.bin", {"old.bin", false, 200000, 100, 100, HydrationState::Hydrated, oldAccess, verifiedSha});
        // Pinned, old -> NEVER evicted.
        manifest.insert("pinned.bin", {"pinned.bin", false, 600000, 100, 100, HydrationState::Pinned, oldAccess, verifiedSha});
        // Dirty (local modified), old -> NEVER evicted.
        manifest.insert("dirty.bin", {"dirty.bin", false, 200000, 100, 100, HydrationState::Hydrated, oldAccess, verifiedSha});
        // Unverified (empty SHA-256, e.g. adopted entry), old -> NEVER evicted.
        manifest.insert("adopted.bin", {"adopted.bin", false, 10000, 100, 100, HydrationState::Hydrated, oldAccess, {}});
        // Clean, medium age, verified -> evicted by 1 MB quota.
        manifest.insert("mid.bin", {"mid.bin", false, 500000, 100, 100, HydrationState::Hydrated, midAccess, verifiedSha});
        // Clean, recent, verified -> kept after mid is evicted.
        manifest.insert("recent.bin", {"recent.bin", false, 150000, 100, 100, HydrationState::Hydrated, recentAccess, verifiedSha});

        SyncManifest local = manifest;
        local["dirty.bin"].localMtime = 999; // Unuploaded local edit!

        const QStringList evicted = SyncEngine::planOffloads(task, manifest, local, now);
        QVERIFY(evicted.contains("old.bin"));
        QVERIFY(evicted.contains("mid.bin"));
        QVERIFY(!evicted.contains("pinned.bin"));
        QVERIFY(!evicted.contains("dirty.bin"));
        QVERIFY(!evicted.contains("adopted.bin"));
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
        client.downloadFile("/home/Drive/hello.txt", dir.path(), "hello.txt", 1700000100, false, [&](const DownloadResult &res) {
            QVERIFY2(res.ok, qPrintable(res.error));
            QCOMPARE(res.size, 14);
            QVERIFY(!res.sha256.isEmpty());
            done = true;
        });
        QTRY_VERIFY(done);
        QFile dl(dir.filePath("hello.txt"));
        QVERIFY(dl.open(QIODevice::ReadOnly));
        QCOMPARE(dl.readAll(), QByteArray("hello from nas"));

        // Upload file via descriptor-anchored openat.
        QVERIFY(write(dir.filePath("up.txt"), "payload-up"));
        done = false;
        client.uploadFile(dir.path(), "up.txt", "/home/Drive/up.txt", 1700000200, [&](const UploadResult &res) {
            QVERIFY2(res.ok, qPrintable(res.error));
            QCOMPARE(res.size, 10);
            QVERIFY(!res.sha256.isEmpty());
            done = true;
        });
        QTRY_VERIFY(done);
        QCOMPARE(dsm.lastUploadedFile, QString("up.txt"));
        QVERIFY(dsm.lastUploadedBody.contains("payload-up"));

        // Delete remote file (must be non-recursive).
        done = false;
        client.deletePath("/home/Drive/hello.txt", false, [&](bool ok, const QString &) {
            QVERIFY(ok);
            done = true;
        });
        QTRY_VERIFY(done);
        QVERIFY(dsm.deletedPaths.contains("/home/Drive/hello.txt"));
        QVERIFY(!dsm.lastDeleteRecursive);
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
        remote.insert("../.bashrc", {"../.bashrc", false, 50, 0, 100, HydrationState::Online, 0, {}});
        remote.insert("ok.txt", {"ok.txt", false, 10, 0, 100, HydrationState::Online, 0, {}});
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
        client.downloadFile("/home/Drive/hello.txt", dir.path(), "important.txt", 0, false, [&](const DownloadResult &res) {
            dlOk = res.ok;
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
        client.downloadFile("/home/Drive/hello.txt", dir.path(), "redir.txt", 0, false, [&](const DownloadResult &res) {
            dlOk = res.ok;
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

    void securityFixesFromSecondOpinions() {
        // 1. Strict one-way sync enforcement (never cross direction on edits/deletions/conflicts).
        {
            SyncTask dlTask;
            dlTask.direction = SyncDirection::DownloadOnly;
            dlTask.conflictPolicy = ConflictPolicy::PreferLocal;
            dlTask.smartSync = false;
            dlTask.ignorePatterns = SyncTask::defaultIgnorePatterns();

            SyncManifest base, loc, rem;
            base.insert("private.txt", {"private.txt", false, 10, 100, 100, HydrationState::Hydrated, 100, {}});
            loc.insert("private.txt", {"private.txt", false, 12, 200, 0, HydrationState::Hydrated, 200, {}});
            // Remote deleted while local modified: DownloadOnly MUST NOT upload.
            const auto dlActions = SyncEngine::plan(dlTask, base, loc, rem);
            for (const SyncAction &a : dlActions)
                QVERIFY(a.kind != SyncAction::Kind::UploadFile && a.kind != SyncAction::Kind::DeleteRemote);

            SyncTask ulTask = dlTask;
            ulTask.direction = SyncDirection::UploadOnly;
            ulTask.conflictPolicy = ConflictPolicy::PreferRemote;
            SyncManifest loc2, rem2;
            rem2.insert("private.txt", {"private.txt", false, 15, 0, 300, HydrationState::Online, 0, {}});
            // Local deleted while remote modified: UploadOnly MUST NOT download.
            const auto ulActions = SyncEngine::plan(ulTask, base, loc2, rem2);
            for (const SyncAction &a : ulActions)
                QVERIFY(a.kind != SyncAction::Kind::DownloadFile && a.kind != SyncAction::Kind::DeleteLocal);
        }

        // 2. Same-length edit within 2s is detected via SHA-256 and NEVER offloaded.
        {
            QTemporaryDir dir;
            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            FakeRemoteClient client;
            client.connected = true;
            client.currentHost = "https://nas.local:5001";
            client.currentUser = "alex";

            SyncTask task;
            task.id = "sha_task";
            task.name = "SHA Test";
            task.localPath = dir.filePath("local");
            task.remotePath = "/home/Drive";
            task.smartSync = true;
            task.offloadAfterDays = 1;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();

            QVERIFY(write(dir.filePath("local/secret.txt"), "AAAA"));
            SyncEngine engine(&store, &client);
            bool done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &) {
                QVERIFY(ok);
                done = true;
            });
            QTRY_VERIFY(done);

            // Overwrite with same length ("BBBB") keeping identical mtime!
            const QDateTime origMtime = QFileInfo(dir.filePath("local/secret.txt")).lastModified();
            QVERIFY(write(dir.filePath("local/secret.txt"), "BBBB"));
            QFile f(dir.filePath("local/secret.txt"));
            QVERIFY(f.open(QIODevice::ReadWrite));
            f.setFileTime(origMtime, QFileDevice::FileModificationTime);
            f.close();

            QString err;
            QVERIFY(!engine.offloadFile(task, "secret.txt", &err));
            QVERIFY(QFile::exists(dir.filePath("local/secret.txt")));
            QCOMPARE(engine.runAutoOffload(task, QDateTime::currentSecsSinceEpoch() + 10 * 86400), 0);
            QVERIFY(QFile::exists(dir.filePath("local/secret.txt")));
        }

        // 3. Missing local root on established task aborts instead of deleting NAS files.
        {
            QTemporaryDir dir;
            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            FakeRemoteClient client;
            client.connected = true;
            client.currentHost = "https://nas.local:5001";
            client.currentUser = "alex";
            client.files.insert("/home/Drive/keep.txt", {false, "important", 1700000100});

            SyncTask task;
            task.id = "unmounted";
            task.localPath = dir.filePath("external_drive");
            task.remotePath = "/home/Drive";
            task.smartSync = false;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();

            SyncManifest baseline;
            baseline.insert("keep.txt", {"keep.txt", false, 9, 1700000100, 1700000100, HydrationState::Hydrated, 1700000100, {}});
            QVERIFY(store.saveManifest(task.id, baseline, {"https://nas.local:5001", "alex", task.localPath, task.remotePath, 0}));

            SyncEngine engine(&store, &client);
            bool syncOk = true;
            bool done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &) {
                syncOk = ok;
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(!syncOk);
            QVERIFY(client.files.contains("/home/Drive/keep.txt"));
        }

        // 4. Incomplete pagination page fails instead of returning partial snapshot.
        {
            MockDsmServer dsm;
            QVERIFY(dsm.start());
            dsm.injectIncompletePage = true;
            SynologyClient client;
            client.configure(dsm.url(), "alex", "secret", true);
            bool done = false;
            client.connectServer({}, [&](bool ok, bool, const QString &) { QVERIFY(ok); done = true; });
            QTRY_VERIFY(done);

            bool listOk = true;
            done = false;
            client.listFolder("/home/Drive", [&](bool ok, const QList<RemoteItem> &, const QString &) {
                listOk = ok;
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(!listOk);
        }

        // 5. Deleting a synced directory preserves ignored local children (non-recursive rmdir).
        {
            QTemporaryDir dir;
            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            FakeRemoteClient client;
            client.connected = true;
            client.currentHost = "https://nas.local:5001";
            client.currentUser = "alex";

            SyncTask task;
            task.id = "dir_keep";
            task.localPath = dir.filePath("local");
            task.remotePath = "/home/Drive";
            task.smartSync = false;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();

            QVERIFY(write(dir.filePath("local/sub/ignored.tmp"), "keep-me"));
            SyncManifest baseline;
            baseline.insert("sub", {"sub", true, 0, 100, 100, HydrationState::Hydrated, 100, {}});
            QVERIFY(store.saveManifest(task.id, baseline, {"https://nas.local:5001", "alex", task.localPath, task.remotePath, 0}));

            SyncEngine engine(&store, &client);
            bool done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &) {
                QVERIFY(ok);
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(QFile::exists(dir.filePath("local/sub/ignored.tmp")));
        }

        // 6. Canonical normalizeHost rejects deceptive '@' / userinfo / paths / backslashes.
        {
            QVERIFY(SynologyClient::normalizeHost("https://nas.local:5001@evil.example/").isEmpty());
            QVERIFY(SynologyClient::normalizeHost("https://nas.local:5001\\@evil.example").isEmpty());
            QVERIFY(SynologyClient::normalizeHost("https://user:secret@nas.local:5001").isEmpty());
            QVERIFY(SynologyClient::normalizeHost("https://nas.local:5001/extra").isEmpty());
            QCOMPARE(SynologyClient::normalizeHost("https://NAS.Local:5001/"), QString("https://nas.local:5001"));

            QVERIFY(SynologyClient::isAllowedPinnedSslError(QSslError::SelfSignedCertificate));
            QVERIFY(SynologyClient::isAllowedPinnedSslError(QSslError::HostNameMismatch));
            QVERIFY(!SynologyClient::isAllowedPinnedSslError(QSslError::CertificateRevoked));
            QVERIFY(!SynologyClient::isAllowedPinnedSslError(QSslError::CertificateExpired));
            QCOMPARE(SynologyClient::formatFingerprint("aabbcc"), QString("AA:BB:CC"));
        }

        // 7. Descriptor-anchored openContainedReadOnly rejects symlinks; expanded denylist works.
        {
            QTemporaryDir root, outside;
            QVERIFY(write(outside.filePath("priv.key"), "key"));
            QVERIFY(write(root.filePath("ok.txt"), "data"));
            QVERIFY(QFile::link(outside.filePath("priv.key"), root.filePath("link.key")));
            const int okFd = SyncStore::openContainedReadOnly(root.path(), "ok.txt");
            QVERIFY(okFd >= 0);
            ::close(okFd);
            QCOMPARE(SyncStore::openContainedReadOnly(root.path(), "link.key"), -1);

            QVERIFY(!SyncStore::isSafeLocalSyncRoot(QDir::homePath() + "/.aws"));
            QVERIFY(!SyncStore::isSafeLocalSyncRoot(QDir::homePath() + "/.password-store"));
            QVERIFY(!SyncStore::isSafeLocalSyncRoot(QDir::homePath() + "/.mozilla"));
            QVERIFY(!SyncStore::isSafeLocalSyncRoot(QDir::homePath() + "/.kube"));
            QVERIFY(!SyncStore::isSafeLocalSyncRoot(QDir::homePath() + "/.local/share/kwalletd"));
        }

        // 8. Large Smart Sync initial index (2,500 files) runs iteratively without stack overflow.
        {
            QTemporaryDir dir;
            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            FakeRemoteClient client;
            client.connected = true;
            client.currentHost = "https://nas.local:5001";
            client.currentUser = "alex";
            for (int i = 0; i < 2500; ++i) {
                client.files.insert(QStringLiteral("/home/Drive/f_%1.bin").arg(i), {false, "x", 1700000100});
            }

            SyncTask task;
            task.id = "big_smart";
            task.localPath = dir.filePath("local");
            task.remotePath = "/home/Drive";
            task.smartSync = true;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();

            SyncEngine engine(&store, &client);
            bool done = false;
            SyncSummary sum;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &s, const QString &) {
                QVERIFY(ok);
                sum = s;
                done = true;
            });
            QTRY_VERIFY(done);
            QCOMPARE(sum.trackedOnline, 2500);
        }

        // 9. Changing NAS account pauses existing tasks & clears stale manifests; relink clears manifest.
        {
            QTemporaryDir dir;
            auto *client = new FakeRemoteClient();
            auto *creds = new MemoryCredentialStore();
            auto *picker = new FakeFilePicker();
            auto *svc = new ServiceManager(dir.filePath("systemd"), fakeSystemctl(dir.path()), "/usr/bin/omadrive");
            Backend backend(dir.filePath("cfg"), dir.filePath("cache"), client, creds, picker, svc, false);
            client->setParent(&backend);
            creds->setParent(&backend);
            picker->setParent(&backend);
            svc->setParent(&backend);

            backend.connectNas("https://nas1.local:5001", "alex", "pw", "", true);
            QTRY_VERIFY(backend.connected());
            backend.addOrUpdateTask("", "Docs", dir.filePath("docs1"), "/home/Drive",
                                    "two-way", "keep-both", true, false, 30, 0, "");
            QTRY_COMPARE(backend.taskList().size(), 1);
            const QString taskId = backend.taskList().first().id;
            QVERIFY(backend.store()->saveManifest(taskId, {{"a.txt", {"a.txt", false, 1, 1, 1, HydrationState::Online, 1, {}}}}));

            // Relinking to a different remote path clears old manifest.
            backend.addOrUpdateTask(taskId, "Docs", dir.filePath("docs1"), "/Team/Other",
                                    "two-way", "keep-both", true, false, 30, 0, "");
            QVERIFY(backend.store()->loadManifest(taskId).isEmpty());

            // Switching NAS pauses existing tasks and clears stale manifest.
            QVERIFY(backend.store()->saveManifest(taskId, {{"b.txt", {"b.txt", false, 1, 1, 1, HydrationState::Online, 1, {}}}}));
            backend.connectNas("https://nas2.local:5001", "alex", "pw", "", true);
            QTRY_COMPARE(backend.serverHost(), QString("https://nas2.local:5001"));
            QVERIFY(backend.taskList().first().paused);
            QVERIFY(backend.store()->loadManifest(taskId).isEmpty());
        }

        // 10. Systemd unit escapes '%' specifiers and rejects newlines.
        {
            QTemporaryDir dir;
            const QString fakeBin = fakeSystemctl(dir.path());
            ServiceManager badSvc(dir.filePath("s1"), fakeBin, "/opt/bad\nExecStart=/bin/evil");
            bool ok = true;
            bool done = false;
            badSvc.setEnabled(true, [&](bool r, const QString &) { ok = r; done = true; });
            QTRY_VERIFY(done);
            QVERIFY(!ok);

            ServiceManager pctSvc(dir.filePath("s2"), fakeBin, "/opt/100%/omadrive");
            done = false;
            pctSvc.setEnabled(true, [&](bool r, const QString &) { QVERIFY(r); done = true; });
            QTRY_VERIFY(done);
            QFile unit(pctSvc.unitFilePath());
            QVERIFY(unit.open(QIODevice::ReadOnly));
            QVERIFY(unit.readAll().contains("ExecStart=\"/opt/100%%/omadrive\" daemon"));
        }
    }

    void securityFixesFromRoundThreeAndTlsPinning() {
        // 1. Non-destructive retireTaskCache rescues unuploaded cache files and cleans verified ones.
        {
            QTemporaryDir dir;
            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            const QString cacheA = store.cacheDirForTask("task_dirty");
            QVERIFY(write(cacheA + "/draft.txt", "unsynced fuse edit"));
            const QString rescued = store.retireTaskCache("task_dirty", {});
            QVERIFY2(!rescued.isEmpty(), "Dirty cache must be moved to recovery instead of deleted");
            QVERIFY(!QFileInfo::exists(cacheA));
            QFile rf(rescued + "/draft.txt");
            QVERIFY(rf.open(QIODevice::ReadOnly));
            QCOMPARE(rf.readAll(), QByteArray("unsynced fuse edit"));

            const QString cacheB = store.cacheDirForTask("task_clean");
            QVERIFY(write(cacheB + "/synced.txt", "verified-bytes"));
            const QString sha = QString::fromLatin1(
                QCryptographicHash::hash("verified-bytes", QCryptographicHash::Sha256).toHex()).toLower();
            SyncManifest cleanManifest;
            cleanManifest.insert("synced.txt", {"synced.txt", false, 14, 100, 100, HydrationState::Hydrated, 100, sha});
            const QString cleanRescued = store.retireTaskCache("task_clean", cleanManifest);
            QVERIFY(cleanRescued.isEmpty());
            QVERIFY(!QFileInfo::exists(cacheB));
        }

        // 2. Backend refuses mid-sync task edit, task removal, and NAS switch.
        {
            QTemporaryDir dir;
            auto *client = new FakeRemoteClient();
            auto *creds = new MemoryCredentialStore();
            auto *picker = new FakeFilePicker();
            auto *svc = new ServiceManager(dir.filePath("systemd"), fakeSystemctl(dir.path()), "/usr/bin/omadrive");
            Backend backend(dir.filePath("cfg"), dir.filePath("cache"), client, creds, picker, svc, false);
            client->setParent(&backend);
            creds->setParent(&backend);
            picker->setParent(&backend);
            svc->setParent(&backend);

            backend.connectNas("https://nas1.local:5001", "alex", "pw", "", true);
            QTRY_VERIFY(backend.connected());
            backend.addOrUpdateTask("", "Docs", dir.filePath("docs1"), "/home/Drive",
                                    "two-way", "keep-both", true, false, 30, 0, "");
            QTRY_VERIFY(!backend.syncing());
            const QString taskId = backend.taskList().first().id;

            client->holdNextListTree = true;
            backend.syncTaskById(taskId);
            QTRY_VERIFY(backend.syncing());

            backend.addOrUpdateTask(taskId, "Docs", dir.filePath("docs2"), "/Team/Other",
                                    "two-way", "keep-both", true, false, 30, 0, "");
            QCOMPARE(backend.taskList().first().remotePath, QString("/home/Drive"));
            QVERIFY(!backend.errorMessage().isEmpty());

            backend.removeTask(taskId);
            QCOMPARE(backend.taskList().size(), 1);

            backend.connectNas("https://nas2.local:5001", "alex", "pw", "", true);
            QCOMPARE(backend.serverHost(), QString("https://nas1.local:5001"));
            QVERIFY(!backend.connectionError().isEmpty());

            client->releaseHeldListTree();
            QTRY_VERIFY(!backend.syncing());
        }

        // 3. Unreadable subdirectory aborts local scan and prevents remote deletions.
        if (::geteuid() != 0) {
            QTemporaryDir dir;
            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            FakeRemoteClient client;
            client.connected = true;
            client.currentHost = "https://nas.local:5001";
            client.currentUser = "alex";

            SyncTask task;
            task.id = "perm_scan";
            task.localPath = dir.filePath("local");
            task.remotePath = "/home/Drive";
            task.smartSync = false;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();

            QVERIFY(write(dir.filePath("local/private/secret.txt"), "keep-me"));
            SyncEngine engine(&store, &client);
            bool done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &) {
                QVERIFY(ok);
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(client.files.contains("/home/Drive/private/secret.txt"));

            const QByteArray privDir = dir.filePath("local/private").toUtf8();
            QCOMPARE(::chmod(privDir.constData(), 0000), 0);
            struct ChmodGuard {
                QByteArray path;
                ~ChmodGuard() { ::chmod(path.constData(), 0700); }
            } guard{privDir};

            const LocalScanResult scan = SyncStore::scanLocalDirectory(task.localPath, task.ignorePatterns);
            QVERIFY(!scan.complete);
            QVERIFY(!scan.error.isEmpty());

            bool syncOk = true;
            done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &) {
                syncOk = ok;
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(!syncOk);
            QVERIFY(client.files.contains("/home/Drive/private/secret.txt"));
        }

        // 4. Mountpoint device-ID change aborts sync instead of wiping NAS.
        {
            QTemporaryDir dir;
            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            FakeRemoteClient client;
            client.connected = true;
            client.currentHost = "https://nas.local:5001";
            client.currentUser = "alex";
            client.files.insert("/home/Drive/keep.txt", {false, "nas-data", 1700000100});

            SyncTask task;
            task.id = "dev_mismatch";
            task.localPath = dir.filePath("mnt");
            task.remotePath = "/home/Drive";
            task.smartSync = false;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();
            QVERIFY(QDir().mkpath(task.localPath));

            const quint64 realDev = SyncStore::deviceIdForPath(task.localPath);
            QVERIFY(realDev != 0);
            SyncManifest baseline;
            baseline.insert("keep.txt", {"keep.txt", false, 8, 1700000100, 1700000100, HydrationState::Hydrated, 1700000100, {}});
            QVERIFY(store.saveManifest(task.id, baseline,
                                       {"https://nas.local:5001", "alex", task.localPath, task.remotePath, realDev + 99}));

            SyncEngine engine(&store, &client);
            bool syncOk = true;
            bool done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &) {
                syncOk = ok;
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(!syncOk);
            QVERIFY(client.files.contains("/home/Drive/keep.txt"));
        }

        // 5. hydrateFile refuses to overwrite an unsynced local file at an Online path,
        //    and SynologyClient::downloadFile(..., noOverwrite=true) rejects overwrite atomically.
        {
            QTemporaryDir dir;
            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            FakeRemoteClient client;
            client.connected = true;
            client.currentHost = "https://nas.local:5001";
            client.currentUser = "alex";
            client.files.insert("/home/Drive/report.txt", {false, "remote-version", 1700000100});

            SyncTask task;
            task.id = "hydrate_guard";
            task.localPath = dir.filePath("local");
            task.remotePath = "/home/Drive";
            task.smartSync = true;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();

            SyncEngine engine(&store, &client);
            bool done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &) {
                QVERIFY(ok);
                done = true;
            });
            QTRY_VERIFY(done);

            // User creates a brand-new local file at the Online path before syncing.
            QVERIFY(write(dir.filePath("local/report.txt"), "unsynced local draft"));
            bool hydrateOk = true;
            done = false;
            engine.hydrateFile(task, "report.txt", [&](bool ok, const QString &, const QString &) {
                hydrateOk = ok;
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(!hydrateOk);
            QFile f(dir.filePath("local/report.txt"));
            QVERIFY(f.open(QIODevice::ReadOnly));
            QCOMPARE(f.readAll(), QByteArray("unsynced local draft"));

            // Also verify SynologyClient atomic noOverwrite (renameat2 RENAME_NOREPLACE).
            MockDsmServer dsm;
            QVERIFY(dsm.start());
            SynologyClient realClient;
            realClient.configure(dsm.url(), "alex", "secret", true);
            done = false;
            realClient.connectServer({}, [&](bool ok, bool, const QString &) { QVERIFY(ok); done = true; });
            QTRY_VERIFY(done);

            QVERIFY(write(dir.filePath("atomic/hello.txt"), "do-not-clobber"));
            bool dlOk = true;
            done = false;
            realClient.downloadFile("/home/Drive/hello.txt", dir.filePath("atomic"), "hello.txt", 0, true,
                                    [&](const DownloadResult &res) { dlOk = res.ok; done = true; });
            QTRY_VERIFY(done);
            QVERIFY(!dlOk);
            QFile af(dir.filePath("atomic/hello.txt"));
            QVERIFY(af.open(QIODevice::ReadOnly));
            QCOMPARE(af.readAll(), QByteArray("do-not-clobber"));
        }

        // 6. Divergent equal-size/same-mtime files under KeepBoth are never silently adopted,
        //    and legacy entries without contentSha256 are never auto-evicted.
        {
            QTemporaryDir dir;
            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            FakeRemoteClient client;
            client.connected = true;
            client.currentHost = "https://nas.local:5001";
            client.currentUser = "alex";
            client.files.insert("/home/Drive/same.txt", {false, "AAAA", 1700000100});

            SyncTask task;
            task.id = "adopt_test";
            task.localPath = dir.filePath("local");
            task.remotePath = "/home/Drive";
            task.smartSync = true;
            task.conflictPolicy = ConflictPolicy::KeepBoth;
            task.offloadAfterDays = 1;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();

            QVERIFY(write(dir.filePath("local/same.txt"), "BBBB")); // Same size (4), different bytes!
            QFile lf(dir.filePath("local/same.txt"));
            QVERIFY(lf.open(QIODevice::ReadWrite));
            lf.setFileTime(QDateTime::fromSecsSinceEpoch(1700000100), QFileDevice::FileModificationTime);
            lf.close();

            SyncEngine engine(&store, &client);
            bool done = false;
            SyncSummary sum;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &s, const QString &) {
                QVERIFY(ok);
                sum = s;
                done = true;
            });
            QTRY_VERIFY(done);

            // Must preserve BOTH versions via conflict copy rather than silently adopting.
            QCOMPARE(sum.conflicts, 1);
            QFile mainFile(dir.filePath("local/same.txt"));
            QVERIFY(mainFile.open(QIODevice::ReadOnly));
            QCOMPARE(mainFile.readAll(), QByteArray("AAAA"));
            const QStringList conflictFiles = QDir(dir.filePath("local")).entryList({"same (conflict*"}, QDir::Files);
            QCOMPARE(conflictFiles.size(), 1);
            QFile cf(dir.filePath("local/" + conflictFiles.first()));
            QVERIFY(cf.open(QIODevice::ReadOnly));
            QCOMPARE(cf.readAll(), QByteArray("BBBB"));

            // A legacy manifest entry missing contentSha256 must still never be evicted.
            SyncManifest m = store.loadManifest(task.id);
            m["same.txt"].contentSha256.clear();
            QVERIFY(store.saveManifest(task.id, m));
            QString err;
            QVERIFY(!engine.offloadFile(task, "same.txt", &err));
            QCOMPARE(engine.runAutoOffload(task, QDateTime::currentSecsSinceEpoch() + 30 * 86400), 0);
            QVERIFY(QFile::exists(dir.filePath("local/same.txt")));
        }

        // 7. Same-size edit within 2s is protected from DeleteLocal and DownloadFile overwrite.
        {
            QTemporaryDir dir;
            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            FakeRemoteClient client;
            client.connected = true;
            client.currentHost = "https://nas.local:5001";
            client.currentUser = "alex";

            SyncTask task;
            task.id = "sha_protect";
            task.localPath = dir.filePath("local");
            task.remotePath = "/home/Drive";
            task.smartSync = false;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();

            QVERIFY(write(dir.filePath("local/del.txt"), "AAAA"));
            QVERIFY(write(dir.filePath("local/upd.txt"), "CCCC"));
            SyncEngine engine(&store, &client);
            bool done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &) {
                QVERIFY(ok);
                done = true;
            });
            QTRY_VERIFY(done);

            // Edit both locally with same size and identical mtime.
            const QDateTime delMtime = QFileInfo(dir.filePath("local/del.txt")).lastModified();
            const QDateTime updMtime = QFileInfo(dir.filePath("local/upd.txt")).lastModified();
            QVERIFY(write(dir.filePath("local/del.txt"), "BBBB"));
            QVERIFY(write(dir.filePath("local/upd.txt"), "DDDD"));
            {
                QFile f(dir.filePath("local/del.txt"));
                QVERIFY(f.open(QIODevice::ReadWrite));
                f.setFileTime(delMtime, QFileDevice::FileModificationTime);
            }
            {
                QFile f(dir.filePath("local/upd.txt"));
                QVERIFY(f.open(QIODevice::ReadWrite));
                f.setFileTime(updMtime, QFileDevice::FileModificationTime);
            }

            // Remote deletes del.txt and updates upd.txt.
            client.files.remove("/home/Drive/del.txt");
            client.files["/home/Drive/upd.txt"] = {false, "REMOTE-NEW", 1700000999};

            done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &) {
                QVERIFY(ok);
                done = true;
            });
            QTRY_VERIFY(done);

            // del.txt must survive intact (not deleted!).
            QFile df(dir.filePath("local/del.txt"));
            QVERIFY(df.open(QIODevice::ReadOnly));
            QCOMPARE(df.readAll(), QByteArray("BBBB"));

            // upd.txt has remote version AND a conflict copy preserving "DDDD"!
            QFile uf(dir.filePath("local/upd.txt"));
            QVERIFY(uf.open(QIODevice::ReadOnly));
            QCOMPARE(uf.readAll(), QByteArray("REMOTE-NEW"));
            const QStringList conflicts = QDir(dir.filePath("local")).entryList({"upd (conflict *).txt"});
            QCOMPARE(conflicts.size(), 1);
            QFile cf(dir.filePath("local/" + conflicts.first()));
            QVERIFY(cf.open(QIODevice::ReadOnly));
            QCOMPARE(cf.readAll(), QByteArray("DDDD"));
        }

        // 8. Protected-dir ancestors rejected, DSM error codes not swallowed, trailing spaces preserved,
        //    file-vs-dir collisions non-destructive, and in-sync auto-offload has no 5s lock deadlock.
        {
            QVERIFY(!SyncStore::isSafeLocalSyncRoot(QDir::homePath() + "/.local"));
            QVERIFY(!SyncStore::isSafeLocalSyncRoot(QDir::homePath() + "/.local/share"));

            QCOMPARE(normalizeRemotePath("/home/Drive/note "), QString("/home/Drive/note "));
            QVERIFY(normalizeRemotePath("/home/Drive/note ") != normalizeRemotePath("/home/Drive/note"));

            // File vs directory type collision produces no destructive action.
            SyncTask collisionTask;
            collisionTask.smartSync = false;
            collisionTask.ignorePatterns = SyncTask::defaultIgnorePatterns();
            SyncManifest locCol, remCol;
            locCol.insert("item", {"item", false, 5, 100, 0, HydrationState::Hydrated, 100, {}});
            remCol.insert("item", {"item", true, 0, 0, 200, HydrationState::Online, 0, {}});
            QVERIFY(SyncEngine::plan(collisionTask, {}, locCol, remCol).isEmpty());

            // DSM CreateFolder error 1100 and Delete error 900 must return ok == false.
            MockDsmServer dsm;
            QVERIFY(dsm.start());
            SynologyClient client;
            client.configure(dsm.url(), "alex", "secret", true);
            bool done = false;
            client.connectServer({}, [&](bool ok, bool, const QString &) { QVERIFY(ok); done = true; });
            QTRY_VERIFY(done);

            dsm.injectCreateFolderErrorCode = 1100;
            bool cfOk = true;
            done = false;
            client.createFolder("/home/Drive/newdir", [&](bool ok, const QString &) { cfOk = ok; done = true; });
            QTRY_VERIFY(done);
            QVERIFY(!cfOk);
            dsm.injectCreateFolderErrorCode = 0;

            dsm.injectDeleteErrorCode = 900;
            bool delOk = true;
            done = false;
            client.deletePath("/home/Drive/hello.txt", false, [&](bool ok, const QString &) { delOk = ok; done = true; });
            QTRY_VERIFY(done);
            QVERIFY(!delOk);
            dsm.injectDeleteErrorCode = 0;

            // In-sync auto-offload reuses taskLock without a 5-second self-deadlock.
            QTemporaryDir dir;
            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            FakeRemoteClient fake;
            fake.connected = true;
            fake.currentHost = "https://nas.local:5001";
            fake.currentUser = "alex";
            SyncTask fastTask;
            fastTask.id = "no_deadlock";
            fastTask.localPath = dir.filePath("local");
            fastTask.remotePath = "/home/Drive";
            fastTask.smartSync = true;
            fastTask.offloadAfterDays = 7;
            fastTask.cacheQuotaMB = 1;
            fastTask.ignorePatterns = SyncTask::defaultIgnorePatterns();
            QVERIFY(write(dir.filePath("local/small.txt"), "hello"));

            SyncEngine engine(&store, &fake);
            QElapsedTimer timer;
            timer.start();
            done = false;
            engine.syncTask(fastTask, false, [&](bool ok, const SyncSummary &, const QString &) {
                QVERIFY(ok);
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY2(timer.elapsed() < 2000, "In-sync auto-offload stalled on taskLock");
        }

        // 9. Real local TLS handshake test: TOFU confirmation, pinned success, and cert-swap rejection.
        if (!QStandardPaths::findExecutable(QStringLiteral("openssl")).isEmpty()) {
            QTemporaryDir dir;
            auto genCert = [&](const QString &prefix) -> bool {
                QProcess p;
                p.start(QStringLiteral("openssl"), {
                    QStringLiteral("req"), QStringLiteral("-x509"),
                    QStringLiteral("-newkey"), QStringLiteral("rsa:2048"),
                    QStringLiteral("-keyout"), dir.filePath(prefix + ".key"),
                    QStringLiteral("-out"), dir.filePath(prefix + ".crt"),
                    QStringLiteral("-days"), QStringLiteral("1"),
                    QStringLiteral("-nodes"),
                    QStringLiteral("-subj"), QStringLiteral("/CN=127.0.0.1"),
                });
                return p.waitForFinished(10000) && p.exitCode() == 0;
            };
            QVERIFY(genCert("certA"));
            QVERIFY(genCert("certB"));

            MockTlsDsmServer tlsServer;
            QVERIFY(tlsServer.loadCert(dir.filePath("certA.crt"), dir.filePath("certA.key")));
            QVERIFY(tlsServer.listen(QHostAddress::LocalHost, 0));
            const QString shaA = tlsServer.certSha256();
            QVERIFY(!shaA.isEmpty());

            // (a) Unpinned self-signed TLS connection MUST abort before login and expose pendingCertSha256.
            SynologyClient client;
            client.configure(tlsServer.url(), "alex", "secret", false, {});
            bool done = false;
            bool ok = true;
            client.connectServer({}, [&](bool r, bool, const QString &) {
                ok = r;
                done = true;
            });
            QTRY_VERIFY_WITH_TIMEOUT(done, 5000);
            QVERIFY(!ok);
            QVERIFY2(!tlsServer.sawLoginRequest, "Credentials must never be sent before TLS pin confirmation");
            QCOMPARE(client.pendingCertSha256(), shaA);

            // (b) Explicit pin matching certA succeeds.
            client.configure(tlsServer.url(), "alex", "secret", false, shaA);
            done = false;
            ok = false;
            QString connectErr;
            client.connectServer({}, [&](bool r, bool, const QString &err) {
                ok = r;
                connectErr = err;
                done = true;
            });
            QTRY_VERIFY_WITH_TIMEOUT(done, 5000);
            QVERIFY2(ok, qPrintable(connectErr));
            QVERIFY(client.isConnected());
            QVERIFY(tlsServer.sawLoginRequest);

            // (c) Server swaps to certB while client still pins certA -> MUST abort handshake!
            QVERIFY(tlsServer.loadCert(dir.filePath("certB.crt"), dir.filePath("certB.key")));
            QVERIFY(tlsServer.certSha256() != shaA);
            tlsServer.sawLoginRequest = false;

            client.configure(tlsServer.url(), "alex", "secret", false, shaA);
            done = false;
            ok = true;
            client.connectServer({}, [&](bool r, bool, const QString &err) {
                ok = r;
                connectErr = err;
                done = true;
            });
            QTRY_VERIFY_WITH_TIMEOUT(done, 5000);
            QVERIFY(!ok);
            QVERIFY2(!tlsServer.sawLoginRequest, "Credentials must never be sent after TLS certificate swap");
            QVERIFY(connectErr.contains("fingerprint", Qt::CaseInsensitive));
        }
    }

    void randomizedSyncInvariantsFuzz() {
        const int stepsPerScenario = qMax(20, qEnvironmentVariableIntValue("OMADRIVE_FUZZ_STEPS") > 0
                                                  ? qEnvironmentVariableIntValue("OMADRIVE_FUZZ_STEPS")
                                                  : 80);

        struct Scenario {
            const char *name;
            uint32_t seed;
            SyncDirection direction;
            bool smartSync;
            bool asyncCallbacks;
            double faultRate;
        };

        const QList<Scenario> scenarios{
            {"two-way-smart-sync", 1001, SyncDirection::TwoWay, true, false, 0.0},
            {"two-way-smart-async-chaos", 2002, SyncDirection::TwoWay, true, true, 0.25},
            {"two-way-full-sync", 3003, SyncDirection::TwoWay, false, false, 0.0},
            {"two-way-full-async-chaos", 4004, SyncDirection::TwoWay, false, true, 0.25},
            {"download-only-smart-isolation", 5005, SyncDirection::DownloadOnly, true, true, 0.15},
            {"upload-only-isolation", 6006, SyncDirection::UploadOnly, false, true, 0.15},
        };

        const QStringList pathPool{
            QStringLiteral("alpha.txt"),
            QStringLiteral("beta.bin"),
            QStringLiteral("docs/report.md"),
            QStringLiteral("docs/notes.txt"),
            QStringLiteral("deep/sub/data.json"),
            QStringLiteral("deep/sub/pic.dat"),
            QStringLiteral("trailing space .txt"),
        };

        auto readAllLocalRegularFiles = [](const QString &root) -> QHash<QString, QByteArray> {
            QHash<QString, QByteArray> out;
            std::function<void(const QString &, const QString &)> walk = [&](const QString &dirPath, const QString &prefix) {
                QDir d(dirPath);
                for (const QFileInfo &fi : d.entryInfoList(QDir::Files | QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot)) {
                    if (fi.isSymLink())
                        continue;
                    const QString rel = prefix.isEmpty() ? fi.fileName() : prefix + QLatin1Char('/') + fi.fileName();
                    if (fi.isDir()) {
                        walk(fi.absoluteFilePath(), rel);
                    } else if (fi.isFile()) {
                        QFile f(fi.absoluteFilePath());
                        if (f.open(QIODevice::ReadOnly))
                            out.insert(rel, f.readAll());
                    }
                }
            };
            walk(root, {});
            return out;
        };

        for (const Scenario &sc : scenarios) {
            std::mt19937 rng(sc.seed);
            QTemporaryDir dir, outsideSentinel;
            const QString sentinelFile = outsideSentinel.filePath("secret.txt");
            QVERIFY(write(sentinelFile, "OUTSIDE-SENTINEL-DO-NOT-TOUCH"));

            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            FakeRemoteClient client;
            client.connected = true;
            client.currentHost = QStringLiteral("https://nas.local:5001");
            client.currentUser = QStringLiteral("alex");
            client.asyncCallbacks = sc.asyncCallbacks;
            client.faultRate = sc.faultRate;
            client.faultRng = &rng;

            SyncTask task;
            task.id = QStringLiteral("fuzz_%1").arg(sc.seed);
            task.name = QString::fromLatin1(sc.name);
            task.localPath = dir.filePath("local");
            task.remotePath = QStringLiteral("/home/Drive");
            task.direction = sc.direction;
            task.conflictPolicy = ConflictPolicy::KeepBoth;
            task.smartSync = sc.smartSync;
            task.offloadAfterDays = 1;
            task.cacheQuotaMB = 0;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();
            QVERIFY(QDir().mkpath(task.localPath));

            // Plant hostile symlinks (file + directory) inside local sync root.
            QVERIFY(QFile::link(sentinelFile, dir.filePath("local/evil_link.txt")));
            QVERIFY(QFile::link(outsideSentinel.path(), dir.filePath("local/evil_dir")));

            SyncEngine engine(&store, &client);

            // Ground-truth oracle:
            // - unackedLocalEdits: unuploaded local user edits that MUST NEVER be silently lost.
            // - everSyncedOnNas: exact file payloads confirmed to have existed on the NAS for each path.
            QHash<QString, QByteArray> unackedLocalEdits;
            QHash<QString, QSet<QByteArray>> everSyncedOnNas;
            qint64 fakeClock = 1700001000;
            QStringList trace;

            auto tailTrace = [&]() -> QString {
                const qsizetype start = qMax<qsizetype>(0, trace.size() - 35);
                return trace.mid(start).join(QLatin1Char('\n'));
            };

            auto checkSentinel = [&](const QString &ctx) {
                QFile sf(sentinelFile);
                QVERIFY2(sf.open(QIODevice::ReadOnly), qPrintable(ctx + ": sentinel missing"));
                QVERIFY2(sf.readAll() == QByteArray("OUTSIDE-SENTINEL-DO-NOT-TOUCH"),
                         qPrintable(ctx + ": sentinel modified"));
                for (auto it = client.files.begin(); it != client.files.end(); ++it) {
                    QVERIFY2(it.value().content != QByteArray("OUTSIDE-SENTINEL-DO-NOT-TOUCH"),
                             qPrintable(ctx + ": sentinel leaked to NAS at " + it.key()));
                }
            };

            auto recordNasState = [&]() {
                for (auto it = client.files.begin(); it != client.files.end(); ++it) {
                    if (!it.value().isDir && it.key().startsWith(QLatin1String("/home/Drive/")))
                        everSyncedOnNas[it.key().mid(12)].insert(it.value().content);
                }
            };

            auto checkUnackedLocalEditsPreserved = [&](const QString &ctx) {
                recordNasState();
                const QHash<QString, QByteArray> diskFiles = readAllLocalRegularFiles(task.localPath);
                QStringList syncedKeys;
                for (auto it = unackedLocalEdits.begin(); it != unackedLocalEdits.end(); ++it) {
                    const QString &rel = it.key();
                    const QByteArray &want = it.value();
                    const QString remKey = QStringLiteral("/home/Drive/") + rel;
                    bool syncedToNas = client.files.contains(remKey) && !client.files.value(remKey).isDir
                        && client.files.value(remKey).content == want;
                    if (!syncedToNas) {
                        for (auto rit = client.files.begin(); rit != client.files.end(); ++rit) {
                            if (!rit.value().isDir && rit.key().contains(QLatin1String(" (conflict "))
                                && rit.value().content == want) {
                                syncedToNas = true;
                                break;
                            }
                        }
                    }
                    if (syncedToNas) {
                        syncedKeys.append(rel);
                        continue;
                    }
                    bool foundLocally = (diskFiles.value(rel) == want);
                    if (!foundLocally) {
                        for (auto dit = diskFiles.begin(); dit != diskFiles.end(); ++dit) {
                            if (dit.key().contains(QLatin1String(" (conflict ")) && dit.value() == want) {
                                foundLocally = true;
                                break;
                            }
                        }
                    }
                    QVERIFY2(foundLocally,
                             qPrintable(QStringLiteral("[%1] LOST LOCAL EDIT for %2 (want=%3)\nTrace:\n%4")
                                            .arg(ctx, rel, QString::fromLatin1(want), tailTrace())));
                }
                for (const QString &k : syncedKeys)
                    unackedLocalEdits.remove(k);
            };

            auto checkLockReleased = [&](const QString &ctx) {
                auto lk = store.lockTask(task.id);
                QVERIFY2(lk != nullptr, qPrintable(ctx + ": task lock still held!"));
            };

            auto runSync = [&](bool dryRun, bool *outOk = nullptr) {
                bool done = false;
                bool ok = false;
                engine.syncTask(task, dryRun, [&](bool r, const SyncSummary &, const QString &) {
                    ok = r;
                    done = true;
                }, /*allowMassDelete=*/true);
                QTRY_VERIFY_WITH_TIMEOUT(done, 10000);
                if (outOk)
                    *outOk = ok;
            };

            for (int step = 0; step < stepsPerScenario; ++step) {
                fakeClock += 10;
                const QString rel = pathPool.at(rng() % static_cast<size_t>(pathPool.size()));
                const QString localPath = dir.filePath(QStringLiteral("local/") + rel);
                const QString remPath = QStringLiteral("/home/Drive/") + rel;
                const QString ctx = QStringLiteral("%1 seed=%2 step=%3").arg(sc.name).arg(sc.seed).arg(step);

                const int op = static_cast<int>(rng() % 100);
                if (op < 20) {
                    // Local create or edit (half the time: adversarial same-size + identical-mtime rewrite!).
                    const bool exists = QFileInfo::exists(localPath) && QFileInfo(localPath).isFile();
                    const bool sameSizeSameMtime = exists && ((rng() % 2) == 0);
                    QByteArray payload;
                    QDateTime preservedMtime;
                    if (sameSizeSameMtime) {
                        const QFileInfo fi(localPath);
                        const qint64 oldSize = fi.size();
                        preservedMtime = fi.lastModified();
                        payload = QByteArray::number(step).rightJustified(qMax<qint64>(1, oldSize), 'E');
                        if (payload.size() > oldSize)
                            payload = payload.right(oldSize);
                        trace.append(QStringLiteral("step %1: local SAME-SIZE/MTIME edit %2 (%3 bytes)").arg(step).arg(rel).arg(payload.size()));
                    } else {
                        payload = QStringLiteral("L-%1-%2-%3").arg(sc.seed).arg(step).arg(rng() % 10000).toUtf8();
                        trace.append(QStringLiteral("step %1: local edit %2").arg(step).arg(rel));
                    }
                    QVERIFY(write(localPath, payload));
                    if (sameSizeSameMtime && preservedMtime.isValid()) {
                        QFile f(localPath);
                        QVERIFY(f.open(QIODevice::ReadWrite));
                        f.setFileTime(preservedMtime, QFileDevice::FileModificationTime);
                    }
                    unackedLocalEdits.insert(rel, payload);
                } else if (op < 36) {
                    // Remote create or edit.
                    const QByteArray payload = QStringLiteral("R-%1-%2-%3").arg(sc.seed).arg(step).arg(rng() % 10000).toUtf8();
                    // Ensure parent dirs exist on remote.
                    const int slash = rel.lastIndexOf(QLatin1Char('/'));
                    if (slash > 0) {
                        const QStringList segs = rel.left(slash).split(QLatin1Char('/'));
                        QString cur = QStringLiteral("/home/Drive");
                        for (const QString &seg : segs) {
                            cur += QLatin1Char('/') + seg;
                            if (!client.files.contains(cur))
                                client.files.insert(cur, {true, {}, fakeClock});
                        }
                    }
                    client.files.insert(remPath, {false, payload, fakeClock});
                    trace.append(QStringLiteral("step %1: remote edit %2").arg(step).arg(rel));
                } else if (op < 44) {
                    // Local explicit user delete.
                    if (QFileInfo::exists(localPath) && QFileInfo(localPath).isFile()) {
                        QFile::remove(localPath);
                        unackedLocalEdits.remove(rel);
                        trace.append(QStringLiteral("step %1: local delete %2").arg(step).arg(rel));
                    }
                } else if (op < 52) {
                    // Remote delete.
                    if (client.files.contains(remPath) && !client.files.value(remPath).isDir) {
                        client.files.remove(remPath);
                        trace.append(QStringLiteral("step %1: remote delete %2").arg(step).arg(rel));
                    }
                } else if (op < 74) {
                    // Sync (with one-way isolation assertions!).
                    const bool dryRun = ((rng() % 8) == 0);
                    const auto remoteBefore = client.files;
                    const auto localBefore = readAllLocalRegularFiles(task.localPath);
                    trace.append(QStringLiteral("step %1: sync(dryRun=%2)").arg(step).arg(dryRun));
                    runSync(dryRun);
                    checkLockReleased(ctx);

                    if (dryRun) {
                        QVERIFY2(readAllLocalRegularFiles(task.localPath) == localBefore,
                                 qPrintable(ctx + ": dryRun mutated local files!"));
                        QVERIFY2(client.files.keys() == remoteBefore.keys(),
                                 qPrintable(ctx + ": dryRun mutated remote files!"));
                    }
                    if (sc.direction == SyncDirection::DownloadOnly) {
                        QVERIFY2(client.files.size() == remoteBefore.size(),
                                 qPrintable(ctx + ": DownloadOnly mutated NAS file count!"));
                        for (auto it = remoteBefore.begin(); it != remoteBefore.end(); ++it) {
                            QVERIFY2(client.files.contains(it.key())
                                         && client.files.value(it.key()).content == it.value().content,
                                     qPrintable(ctx + ": DownloadOnly mutated NAS file " + it.key()));
                        }
                    }
                    if (sc.direction == SyncDirection::UploadOnly) {
                        QVERIFY2(readAllLocalRegularFiles(task.localPath) == localBefore,
                                 qPrintable(ctx + ": UploadOnly mutated local files!"));
                    }
                } else if (op < 82) {
                    // On-demand hydrate (adversarially even if a local file exists!).
                    trace.append(QStringLiteral("step %1: hydrate %2").arg(step).arg(rel));
                    bool done = false;
                    engine.hydrateFile(task, rel, [&](bool, const QString &, const QString &) { done = true; });
                    QTRY_VERIFY_WITH_TIMEOUT(done, 10000);
                    checkLockReleased(ctx);
                } else if (op < 88) {
                    // Pin / Unpin.
                    const bool pin = ((rng() % 2) == 0);
                    trace.append(QStringLiteral("step %1: pin(%2) %3").arg(step).arg(pin).arg(rel));
                    bool done = false;
                    engine.pinFile(task, rel, pin, [&](bool, const QString &) { done = true; });
                    QTRY_VERIFY_WITH_TIMEOUT(done, 10000);
                    checkLockReleased(ctx);
                } else if (op < 94) {
                    // Manual offload: if file removed locally, exact bytes MUST exist on NAS!
                    const auto localBefore = readAllLocalRegularFiles(task.localPath);
                    trace.append(QStringLiteral("step %1: offload %2").arg(step).arg(rel));
                    QString err;
                    engine.offloadFile(task, rel, &err);
                    checkLockReleased(ctx);
                    if (localBefore.contains(rel) && !QFileInfo::exists(localPath)) {
                        const QByteArray evicted = localBefore.value(rel);
                        QVERIFY2(!(unackedLocalEdits.contains(rel) && unackedLocalEdits.value(rel) == evicted)
                                     && everSyncedOnNas.value(rel).contains(evicted),
                                 qPrintable(ctx + ": offloadFile evicted " + rel + " without verified NAS copy!\nTrace:\n" + tailTrace()));
                        QCOMPARE(store.loadManifest(task.id).value(rel).state, HydrationState::Online);
                    }
                } else if (op < 98) {
                    // Auto-offload in the future: pinned files NEVER evicted, evicted files MUST match verified NAS copy!
                    const auto localBefore = readAllLocalRegularFiles(task.localPath);
                    const SyncManifest manifestBefore = store.loadManifest(task.id);
                    trace.append(QStringLiteral("step %1: runAutoOffload").arg(step));
                    engine.runAutoOffload(task, QDateTime::currentSecsSinceEpoch() + 30 * 86400);
                    checkLockReleased(ctx);
                    const auto localAfter = readAllLocalRegularFiles(task.localPath);
                    const SyncManifest manifestAfter = store.loadManifest(task.id);
                    for (auto it = localBefore.begin(); it != localBefore.end(); ++it) {
                        if (!localAfter.contains(it.key())) {
                            QVERIFY2(manifestBefore.value(it.key()).state != HydrationState::Pinned,
                                     qPrintable(ctx + ": runAutoOffload evicted pinned file " + it.key()));
                            QVERIFY2(!(unackedLocalEdits.contains(it.key()) && unackedLocalEdits.value(it.key()) == it.value())
                                         && everSyncedOnNas.value(it.key()).contains(it.value()),
                                     qPrintable(ctx + ": runAutoOffload evicted " + it.key() + " without verified NAS copy!\nTrace:\n" + tailTrace()));
                            QCOMPARE(manifestAfter.value(it.key()).state, HydrationState::Online);
                        }
                    }
                } else if (::geteuid() != 0 && QFileInfo::exists(dir.filePath("local/docs"))) {
                    // Temporarily chmod 000 docs subdir -> sync MUST fail and delete ZERO remote files!
                    const QByteArray docsDir = dir.filePath("local/docs").toUtf8();
                    const auto remoteBefore = client.files;
                    if (::chmod(docsDir.constData(), 0000) == 0) {
                        struct ChmodRestore {
                            QByteArray p;
                            ~ChmodRestore() { ::chmod(p.constData(), 0700); }
                        } restore{docsDir};
                        trace.append(QStringLiteral("step %1: chmod 000 docs + sync").arg(step));
                        bool ok = true;
                        runSync(false, &ok);
                        QVERIFY2(!ok, qPrintable(ctx + ": sync succeeded despite unreadable docs/"));
                        QVERIFY2(client.files.size() == remoteBefore.size(),
                                 qPrintable(ctx + ": unreadable dir caused remote deletions!"));
                    }
                }

                // Assert invariants after EVERY single step!
                checkSentinel(ctx);
                checkUnackedLocalEditsPreserved(ctx);
                if (QTest::currentTestFailed())
                    return;
            }

            // Disable chaos faults and run a final clean convergence sync.
            client.faultRate = 0.0;
            client.connected = true;
            bool finalOk = false;
            runSync(false, &finalOk);
            const QString finalCtx = QStringLiteral("%1 seed=%2 final").arg(sc.name).arg(sc.seed);
            QVERIFY2(finalOk, qPrintable(finalCtx + ": final clean sync failed!\nTrace:\n" + trace.join('\n')));
            checkLockReleased(finalCtx);
            checkSentinel(finalCtx);
            checkUnackedLocalEditsPreserved(finalCtx);

            // Verify zero leftover temp files and manifest/disk SHA-256 consistency.
            const auto finalDisk = readAllLocalRegularFiles(task.localPath);
            for (const QString &rel : finalDisk.keys())
                QVERIFY2(!rel.contains(QLatin1String(".omadrive-tmp-")), qPrintable(finalCtx + ": leftover temp file " + rel));

            const SyncManifest finalManifest = store.loadManifest(task.id);
            for (auto it = finalManifest.begin(); it != finalManifest.end(); ++it) {
                const SyncEntry &e = it.value();
                if (e.isDir)
                    continue;
                if (e.state == HydrationState::Online) {
                    const QString rk = QStringLiteral("/home/Drive/") + e.relativePath;
                    if (sc.direction == SyncDirection::TwoWay)
                        QVERIFY2(client.files.contains(rk), qPrintable(finalCtx + ": Online entry missing on NAS: " + e.relativePath));
                } else if (finalDisk.contains(e.relativePath) && !e.contentSha256.isEmpty()) {
                    const QString diskSha = QString::fromLatin1(
                        QCryptographicHash::hash(finalDisk.value(e.relativePath), QCryptographicHash::Sha256).toHex()).toLower();
                    // In DownloadOnly/UploadOnly a locally modified file may legitimately differ from baseline;
                    // in TwoWay after a clean sync, every manifested local file must match its recorded SHA-256.
                    if (sc.direction == SyncDirection::TwoWay)
                        QCOMPARE(diskSha, e.contentSha256);
                }
            }
        }
    }

    void liveFuse3SmartMountIntegration() {
        if (!SmartMount::isAvailable())
            QSKIP("FUSE3 /dev/fuse or fusermount3 is unavailable in this environment");

        QTemporaryDir dir;
        SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
        FakeRemoteClient client;
        client.connected = true;
        client.currentHost = QStringLiteral("https://nas.local:5001");
        client.currentUser = QStringLiteral("alex");
        client.files.insert(QStringLiteral("/home/Drive/remote.txt"), {false, "hello-from-nas-fuse", 1700000100});
        client.files.insert(QStringLiteral("/home/Drive/docs/nested.txt"), {false, "nested-content", 1700000100});

        SyncTask task;
        task.id = QStringLiteral("fuse_live");
        task.name = QStringLiteral("Live FUSE");
        task.localPath = dir.filePath("mnt");
        task.remotePath = QStringLiteral("/home/Drive");
        task.smartSync = true;
        task.mountOnDemand = true;
        task.offloadAfterDays = 30;
        task.ignorePatterns = SyncTask::defaultIgnorePatterns();

        SyncEngine engine(&store, &client);
        bool syncDone = false;
        engine.syncTask(task, false, [&](bool ok, const SyncSummary &s, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            QCOMPARE(s.trackedOnline, 2);
            syncDone = true;
        });
        QTRY_VERIFY(syncDone);

        SmartMount mount(&store, &engine);
        QString mountErr;
        QVERIFY2(mount.mountTask(task, &mountErr), qPrintable(mountErr));
        QVERIFY(mount.isMounted(task.id));
        struct UnmountGuard {
            SmartMount *m;
            QString id;
            ~UnmountGuard() { m->unmountTask(id); }
        } unmountGuard{&mount, task.id};

        bool sawLocalChange = false;
        connect(&engine, &SyncEngine::localChangeDetected, this, [&](const QString &tid) {
            if (tid == task.id)
                sawLocalChange = true;
        });

        // Run real POSIX filesystem operations from a worker thread so the Qt main
        // thread stays free to service queued hydrateBlocking() callbacks.
        std::atomic<bool> workerDone{false};
        QString workerError;
        const QString mnt = task.localPath;
        std::thread worker([&]() {
            auto fail = [&](const QString &msg) {
                workerError = msg;
                workerDone = true;
            };

            // 1. readdir lists online-only files and synthesized intermediate dirs.
            const QStringList rootEntries = QDir(mnt).entryList(QDir::AllEntries | QDir::NoDotAndDotDot);
            if (!rootEntries.contains(QStringLiteral("remote.txt")) || !rootEntries.contains(QStringLiteral("docs"))) {
                fail(QStringLiteral("Missing expected root entries: %1").arg(rootEntries.join(", ")));
                return;
            }
            const QStringList docsEntries = QDir(mnt + QStringLiteral("/docs")).entryList(QDir::AllEntries | QDir::NoDotAndDotDot);
            if (!docsEntries.contains(QStringLiteral("nested.txt"))) {
                fail(QStringLiteral("Missing nested.txt in docs/: %1").arg(docsEntries.join(", ")));
                return;
            }

            // 2. Synthesized intermediate directory has mode 0700; online file has mode 0600 + remote size.
            struct stat st{};
            if (::lstat((mnt + QStringLiteral("/docs")).toUtf8().constData(), &st) != 0) {
                fail(QStringLiteral("lstat docs failed: errno=%1").arg(errno));
                return;
            }
            if ((st.st_mode & 0777) != 0700) {
                fail(QStringLiteral("Expected synthesized docs mode 0700, got %1").arg(st.st_mode & 0777, 0, 8));
                return;
            }
            if (::lstat((mnt + QStringLiteral("/remote.txt")).toUtf8().constData(), &st) != 0) {
                fail(QStringLiteral("lstat remote.txt failed: errno=%1").arg(errno));
                return;
            }
            if ((st.st_mode & 0777) != 0600 || st.st_size != 19) {
                fail(QStringLiteral("Unexpected remote.txt stat: mode=%1 size=%2").arg(st.st_mode & 0777, 0, 8).arg(st.st_size));
                return;
            }

            // 3. Unlinking an unmaterialized Online file must return EOPNOTSUPP (not pretend success!).
            if (::unlink((mnt + QStringLiteral("/remote.txt")).toUtf8().constData()) == 0 || errno != EOPNOTSUPP) {
                fail(QStringLiteral("unlink on online file did not fail with EOPNOTSUPP (errno=%1)").arg(errno));
                return;
            }

            // 4. Opening & reading remote.txt triggers on-demand hydration through the Qt main thread.
            {
                QFile rf(mnt + QStringLiteral("/remote.txt"));
                if (!rf.open(QIODevice::ReadOnly)) {
                    fail(QStringLiteral("open remote.txt failed: %1").arg(rf.errorString()));
                    return;
                }
                const QByteArray data = rf.readAll();
                if (data != QByteArray("hello-from-nas-fuse")) {
                    fail(QStringLiteral("Unexpected hydrated data: %1").arg(QString::fromUtf8(data)));
                    return;
                }
            }

            // 5. Creating & writing a brand-new local file through the FUSE mount.
            {
                const QByteArray p = (mnt + QStringLiteral("/local-draft.txt")).toUtf8();
                const int fd = ::open(p.constData(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
                if (fd < 0) {
                    fail(QStringLiteral("create local-draft.txt failed: errno=%1").arg(errno));
                    return;
                }
                const QByteArray body("written-through-fuse");
                const ssize_t w = ::write(fd, body.constData(), static_cast<size_t>(body.size()));
                ::close(fd);
                if (w != body.size()) {
                    fail(QStringLiteral("short write on local-draft.txt"));
                    return;
                }
            }

            // 6. Renaming an unmaterialized Online file hydrates it first and preserves exact content!
            const QByteArray oldNested = (mnt + QStringLiteral("/docs/nested.txt")).toUtf8();
            const QByteArray newNested = (mnt + QStringLiteral("/docs/renamed.txt")).toUtf8();
            if (::rename(oldNested.constData(), newNested.constData()) != 0) {
                fail(QStringLiteral("rename online nested.txt failed: errno=%1").arg(errno));
                return;
            }
            {
                QFile nf(QString::fromUtf8(newNested));
                if (!nf.open(QIODevice::ReadOnly) || nf.readAll() != QByteArray("nested-content")) {
                    fail(QStringLiteral("renamed online file content mismatch"));
                    return;
                }
            }

            // 7. Editor-style atomic save: write temp file and rename over remote.txt.
            const QByteArray tmpPath = (mnt + QStringLiteral("/remote.txt.save")).toUtf8();
            const QByteArray targetPath = (mnt + QStringLiteral("/remote.txt")).toUtf8();
            {
                const int fd = ::open(tmpPath.constData(), O_CREAT | O_WRONLY | O_TRUNC, 0600);
                if (fd < 0) {
                    fail(QStringLiteral("create remote.txt.save failed: errno=%1").arg(errno));
                    return;
                }
                const QByteArray updated("updated-via-atomic-rename");
                const ssize_t w = ::write(fd, updated.constData(), static_cast<size_t>(updated.size()));
                ::close(fd);
                if (w != updated.size()) {
                    fail(QStringLiteral("short write on atomic save temp"));
                    return;
                }
            }
            if (::rename(tmpPath.constData(), targetPath.constData()) != 0) {
                fail(QStringLiteral("atomic rename over remote.txt failed: errno=%1").arg(errno));
                return;
            }

            // 8. Truncate local-draft.txt to 7 bytes ("written").
            if (::truncate((mnt + QStringLiteral("/local-draft.txt")).toUtf8().constData(), 7) != 0) {
                fail(QStringLiteral("truncate local-draft.txt failed: errno=%1").arg(errno));
                return;
            }

            workerDone = true;
        });

        QTRY_VERIFY_WITH_TIMEOUT(workerDone.load(), 15000);
        worker.join();
        QVERIFY2(workerError.isEmpty(), qPrintable(workerError));
        QTRY_VERIFY(sawLocalChange);

        // Unmount cleanly and verify a follow-up sync uploads every FUSE edit to the NAS.
        mount.unmountTask(task.id);
        QVERIFY(!mount.isMounted(task.id));

        syncDone = false;
        engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            syncDone = true;
        });
        QTRY_VERIFY(syncDone);

        QCOMPARE(client.files.value(QStringLiteral("/home/Drive/remote.txt")).content, QByteArray("updated-via-atomic-rename"));
        QCOMPARE(client.files.value(QStringLiteral("/home/Drive/local-draft.txt")).content, QByteArray("written"));
        QCOMPARE(client.files.value(QStringLiteral("/home/Drive/docs/renamed.txt")).content, QByteArray("nested-content"));
        QVERIFY(!client.files.contains(QStringLiteral("/home/Drive/docs/nested.txt")));

        // 9. Live FUSE3 active-writer guard: an open writable handle prevents offloadFile
        //    from unlinking the backing inode so subsequent writes are never lost.
        engine.setActiveWriterChecker([&mount](const QString &tid, const QString &rel) {
            return mount.hasActiveWriter(tid, rel);
        });
        QVERIFY2(mount.mountTask(task, &mountErr), qPrintable(mountErr));
        std::atomic<bool> writerOpened{false};
        std::atomic<bool> allowClose{false};
        std::atomic<bool> writerFinished{false};
        QString writerErr;
        std::thread writerThread([&]() {
            const QByteArray p = (mnt + QStringLiteral("/local-draft.txt")).toUtf8();
            const int fd = ::open(p.constData(), O_RDWR);
            if (fd < 0) {
                writerErr = QStringLiteral("open O_RDWR failed: errno=%1").arg(errno);
                writerFinished = true;
                return;
            }
            writerOpened = true;
            while (!allowClose.load())
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            const QByteArray appended("-saved");
            const ssize_t w = ::pwrite(fd, appended.constData(), static_cast<size_t>(appended.size()), 7);
            ::close(fd);
            if (w != appended.size())
                writerErr = QStringLiteral("pwrite on open handle failed");
            writerFinished = true;
        });

        QTRY_VERIFY_WITH_TIMEOUT(writerOpened.load() || writerFinished.load(), 10000);
        QVERIFY(writerErr.isEmpty());
        QVERIFY(mount.hasActiveWriter(task.id, QStringLiteral("local-draft.txt")));
        QString offloadErr;
        QVERIFY(!engine.offloadFile(task, QStringLiteral("local-draft.txt"), &offloadErr));
        allowClose = true;
        QTRY_VERIFY_WITH_TIMEOUT(writerFinished.load(), 10000);
        writerThread.join();
        QVERIFY2(writerErr.isEmpty(), qPrintable(writerErr));
        QTRY_VERIFY(!mount.hasActiveWriter(task.id, QStringLiteral("local-draft.txt")));

        mount.unmountTask(task.id);
        QFile finalDraft(store.cacheDirForTask(task.id) + QStringLiteral("/local-draft.txt"));
        QVERIFY(finalDraft.open(QIODevice::ReadOnly));
        QCOMPARE(finalDraft.readAll(), QByteArray("written-saved"));
    }

    void multiProcessTaskLockContention() {
        const QString bin = QCoreApplication::applicationDirPath() + "/omadrive";
        if (!QFile::exists(bin))
            QFAIL("omadrive binary not found beside test binary");

        QTemporaryDir dir;
        MockDsmServer dsm;
        QVERIFY(dsm.start());

        // Fake secret-tool in a private PATH dir so child CLI connects to MockDsmServer.
        const QString fakeBin = dir.filePath("bin");
        QDir().mkpath(fakeBin);
        const QString fakeSecret = fakeBin + "/secret-tool";
        QVERIFY(write(fakeSecret, "#!/bin/bash\nif [ \"$1\" = lookup ]; then\n  case \"$*\" in\n    *did:*) exit 1 ;;\n    *) printf 'secret-pw'; exit 0 ;;\n  esac\nfi\nexit 0\n"));
        QFile::setPermissions(fakeSecret, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);

        SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));

        ServerConfig cfg;
        cfg.host = dsm.url();
        cfg.username = QStringLiteral("alex");
        cfg.verifyTls = false;

        SyncTask task;
        task.id = QStringLiteral("locktest");
        task.name = QStringLiteral("LockTest");
        task.localPath = dir.filePath("local");
        task.remotePath = QStringLiteral("/home/Drive");
        task.smartSync = true;
        task.ignorePatterns = SyncTask::defaultIgnorePatterns();
        QVERIFY(store.saveConfig(cfg, {task}));

        const QByteArray payload("shared-file-payload");
        const QString localFile = dir.filePath("local/item.txt");
        QVERIFY(write(localFile, payload));
        const qint64 mtime = QFileInfo(localFile).lastModified().toSecsSinceEpoch();
        dsm.storedFiles.insert(QStringLiteral("/home/Drive/item.txt"), payload);
        dsm.storedMtimes.insert(QStringLiteral("/home/Drive/item.txt"), mtime);
        const QString sha = QString::fromLatin1(
            QCryptographicHash::hash(payload, QCryptographicHash::Sha256).toHex()).toLower();

        SyncManifest manifest;
        SyncEntry entry;
        entry.relativePath = QStringLiteral("item.txt");
        entry.isDir = false;
        entry.size = payload.size();
        entry.localMtime = mtime;
        entry.remoteMtime = mtime;
        entry.state = HydrationState::Hydrated;
        entry.lastAccessedAt = mtime;
        entry.contentSha256 = sha;
        manifest.insert(entry.relativePath, entry);
        QVERIFY(store.saveManifest(task.id, manifest,
                                   {cfg.host, cfg.username, task.localPath, task.remotePath,
                                    SyncStore::deviceIdForPath(task.localPath)}));

        QProcessEnvironment childEnv = QProcessEnvironment::systemEnvironment();
        childEnv.insert(QStringLiteral("PATH"), fakeBin + QLatin1Char(':') + childEnv.value(QStringLiteral("PATH")));

        // 1. Hold the cross-process lock in parent; real child CLI process MUST fail cleanly and leave disk untouched.
        {
            auto parentLock = store.lockTask(task.id);
            QVERIFY(parentLock != nullptr);

            QProcess child;
            child.setProcessEnvironment(childEnv);
            child.start(bin, {QStringLiteral("offload"), QStringLiteral("locktest"),
                              QStringLiteral("item.txt"), QStringLiteral("--json"),
                              QStringLiteral("--config"), dir.filePath("cfg")});
            QVERIFY(child.waitForStarted(5000));
            QTRY_COMPARE_WITH_TIMEOUT(child.state(), QProcess::NotRunning, 15000);
            QVERIFY(child.exitCode() != 0);
            const QJsonObject obj = QJsonDocument::fromJson(child.readAllStandardOutput()).object();
            QCOMPARE(obj.value(QStringLiteral("ok")).toBool(), false);
            QVERIFY(obj.value(QStringLiteral("error")).toString().contains(QStringLiteral("syncing"), Qt::CaseInsensitive));
            QVERIFY(QFile::exists(localFile));
        }

        // 2. Once parent releases lock, real child CLI process connects to MockDsmServer, verifies NAS copy, and offloads.
        {
            QProcess child;
            child.setProcessEnvironment(childEnv);
            child.start(bin, {QStringLiteral("offload"), QStringLiteral("locktest"),
                              QStringLiteral("item.txt"), QStringLiteral("--json"),
                              QStringLiteral("--config"), dir.filePath("cfg")});
            QVERIFY(child.waitForStarted(5000));
            QTRY_COMPARE_WITH_TIMEOUT(child.state(), QProcess::NotRunning, 15000);
            QCOMPARE(child.exitCode(), 0);
            const QJsonObject obj = QJsonDocument::fromJson(child.readAllStandardOutput()).object();
            QCOMPARE(obj.value(QStringLiteral("ok")).toBool(), true);
            QVERIFY(!QFile::exists(localFile));
            QCOMPARE(store.loadManifest(task.id).value(QStringLiteral("item.txt")).state, HydrationState::Online);
        }
    }

    void massDeleteCircuitBreakerAndRemoteHashDetection() {
        // 1. Circuit breaker unit checks: >10 deletes or >25% of >=4 tracked files trips.
        {
            SyncManifest base;
            for (int i = 0; i < 4; ++i) {
                SyncEntry e;
                e.relativePath = QStringLiteral("f%1.txt").arg(i);
                base.insert(e.relativePath, e);
            }
            QList<SyncAction> oneDel{{SyncAction::Kind::DeleteRemote, QStringLiteral("f0.txt"), false, 1, 0, 0, HydrationState::Hydrated}};
            QVERIFY(!SyncEngine::checkMassDeleteBreaker(base, oneDel, 10)); // 1/4 = 25% allowed

            QList<SyncAction> twoDel = oneDel;
            twoDel.append({SyncAction::Kind::DeleteRemote, QStringLiteral("f1.txt"), false, 1, 0, 0, HydrationState::Hydrated});
            QVERIFY(SyncEngine::checkMassDeleteBreaker(base, twoDel, 10)); // 2/4 = 50% > 25% trips!

            SyncManifest largeBase;
            for (int i = 0; i < 100; ++i) {
                SyncEntry e;
                e.relativePath = QStringLiteral("item%1.txt").arg(i);
                largeBase.insert(e.relativePath, e);
            }
            QList<SyncAction> elevenDel;
            for (int i = 0; i < 11; ++i)
                elevenDel.append({SyncAction::Kind::DeleteLocal, QStringLiteral("item%1.txt").arg(i), false, 1, 0, 0, HydrationState::Hydrated});
            QVERIFY(SyncEngine::checkMassDeleteBreaker(largeBase, elevenDel, 10)); // 11 > 10 trips!
        }

        // 2. End-to-end circuit breaker aborts before deleting, then succeeds with allowMassDelete=true.
        {
            QTemporaryDir dir;
            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            FakeRemoteClient client;
            client.connected = true;
            client.currentHost = QStringLiteral("https://nas.local:5001");
            client.currentUser = QStringLiteral("alex");

            SyncTask task;
            task.id = QStringLiteral("breaker");
            task.name = QStringLiteral("Breaker");
            task.localPath = dir.filePath("local");
            task.remotePath = QStringLiteral("/home/Drive");
            task.smartSync = false;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();

            for (int i = 0; i < 4; ++i)
                QVERIFY(write(dir.filePath(QStringLiteral("local/f%1.txt").arg(i)), QByteArray("data") + QByteArray::number(i)));

            SyncEngine engine(&store, &client);
            bool done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &) { QVERIFY(ok); done = true; });
            QTRY_VERIFY(done);
            QCOMPARE(client.files.size(), 4);

            // Delete 2 of 4 local files (50% > 25%) -> circuit breaker MUST abort and keep all 4 on NAS!
            QFile::remove(dir.filePath("local/f0.txt"));
            QFile::remove(dir.filePath("local/f1.txt"));
            bool ok = true;
            QString err;
            done = false;
            engine.syncTask(task, false, [&](bool r, const SyncSummary &, const QString &e) { ok = r; err = e; done = true; });
            QTRY_VERIFY(done);
            QVERIFY(!ok);
            QVERIFY(err.contains(QStringLiteral("circuit breaker"), Qt::CaseInsensitive));
            QCOMPARE(client.files.size(), 4);

            // Explicit override proceeds.
            done = false;
            engine.syncTask(task, false, [&](bool r, const SyncSummary &s, const QString &e) {
                QVERIFY2(r, qPrintable(e));
                QCOMPARE(s.deletedRemote, 2);
                done = true;
            }, /*allowMassDelete=*/true);
            QTRY_VERIFY(done);
            QCOMPARE(client.files.size(), 2);
        }

        // 3. Remote change detected via remoteHash/remoteVersionId even when size & mtime are identical.
        {
            SyncTask task;
            task.smartSync = false;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();
            SyncEntry base;
            base.relativePath = QStringLiteral("doc.txt");
            base.size = 10;
            base.localMtime = 1700000100;
            base.remoteMtime = 1700000100;
            base.remoteHash = QStringLiteral("hash_v1");
            base.remoteVersionId = QStringLiteral("1");
            SyncEntry loc = base;
            SyncEntry rem = base;
            rem.remoteHash = QStringLiteral("hash_v2");
            rem.remoteVersionId = QStringLiteral("2");

            const auto actions = SyncEngine::plan(task, {{"doc.txt", base}}, {{"doc.txt", loc}}, {{"doc.txt", rem}});
            QCOMPARE(actions.size(), 1);
            QCOMPARE(actions.first().kind, SyncAction::Kind::DownloadFile);
        }
    }

    void sessionExpiryAutoReauthAcrossOperations() {
        MockDsmServer dsm;
        QVERIFY(dsm.start());

        SynologyClient client;
        client.configure(dsm.url(), "alex", "secret", true);
        bool done = false;
        client.connectServer({}, [&](bool ok, bool, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            done = true;
        });
        QTRY_VERIFY(done);
        QCOMPARE(dsm.loginCount, 1);

        // 1. listShares recovers transparently from code 119.
        dsm.expireNextSessionOnce = true;
        done = false;
        client.listShares([&](bool ok, const QList<RemoteItem> &items, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            QVERIFY(!items.isEmpty());
            done = true;
        });
        QTRY_VERIFY(done);
        QCOMPARE(dsm.loginCount, 2);

        // 2. listFolder recovers transparently from code 119.
        dsm.expireNextSessionOnce = true;
        done = false;
        client.listFolder("/home/Drive", [&](bool ok, const QList<RemoteItem> &items, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            QVERIFY(!items.isEmpty());
            done = true;
        });
        QTRY_VERIFY(done);
        QCOMPARE(dsm.loginCount, 3);

        // 3. createFolder recovers transparently from code 119.
        dsm.expireNextSessionOnce = true;
        done = false;
        client.createFolder("/home/Drive/reauth_dir", [&](bool ok, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            done = true;
        });
        QTRY_VERIFY(done);
        QCOMPARE(dsm.loginCount, 4);

        // 4. uploadFile recovers transparently from code 119.
        QTemporaryDir dir;
        QVERIFY(write(dir.filePath("up.txt"), "reauth-upload-payload"));
        dsm.expireNextSessionOnce = true;
        done = false;
        client.uploadFile(dir.path(), "up.txt", "/home/Drive/up.txt", 1700000300, [&](const UploadResult &res) {
            QVERIFY2(res.ok, qPrintable(res.error));
            QCOMPARE(res.size, 21);
            done = true;
        });
        QTRY_VERIFY(done);
        QCOMPARE(dsm.loginCount, 5);
        QVERIFY(dsm.lastUploadedBody.contains("reauth-upload-payload"));

        // 5. downloadFile recovers transparently from code 119.
        dsm.expireNextSessionOnce = true;
        done = false;
        client.downloadFile("/home/Drive/hello.txt", dir.path(), "dl.txt", 1700000100, false, [&](const DownloadResult &res) {
            QVERIFY2(res.ok, qPrintable(res.error));
            QCOMPARE(res.size, 14);
            done = true;
        });
        QTRY_VERIFY(done);
        QCOMPARE(dsm.loginCount, 6);
        QFile dl(dir.filePath("dl.txt"));
        QVERIFY(dl.open(QIODevice::ReadOnly));
        QCOMPARE(dl.readAll(), QByteArray("hello from nas"));

        // 6. deletePath recovers transparently from code 119.
        dsm.expireNextSessionOnce = true;
        done = false;
        client.deletePath("/home/Drive/hello.txt", false, [&](bool ok, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            done = true;
        });
        QTRY_VERIFY(done);
        QCOMPARE(dsm.loginCount, 7);
    }

    void liveSynologyDrivePhasedVerification() {
        const QString envPath = qEnvironmentVariable("OMADRIVE_LIVE_ENV");
        if (envPath.isEmpty() || !QFileInfo::exists(envPath))
            QSKIP("Set OMADRIVE_LIVE_ENV to a local .env file to run live DSM 7.4 Drive verification");

        QHash<QString, QString> env;
        {
            QFile ef(envPath);
            QVERIFY(ef.open(QIODevice::ReadOnly));
            while (!ef.atEnd()) {
                const QString line = QString::fromUtf8(ef.readLine()).trimmed();
                if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
                    continue;
                const int eq = line.indexOf(QLatin1Char('='));
                if (eq <= 0)
                    continue;
                QString val = line.mid(eq + 1).trimmed();
                if ((val.startsWith(QLatin1Char('"')) && val.endsWith(QLatin1Char('"')))
                    || (val.startsWith(QLatin1Char('\'')) && val.endsWith(QLatin1Char('\'')))) {
                    val = val.mid(1, val.size() - 2);
                }
                env.insert(line.left(eq).trimmed(), val);
            }
        }

        const QString synoUrl = env.value(QStringLiteral("SYNO_URL"));
        const QString synoUser = env.value(QStringLiteral("SYNO_USER"));
        const QString synoPass = env.value(QStringLiteral("SYNO_PASS"));
        const QString synoDid = env.value(QStringLiteral("SYNO_DEVICE_ID"));
        const QString synoDevName = env.value(QStringLiteral("SYNO_DEVICE_NAME"), QStringLiteral("omadrive"));
        const QString testRoot = normalizeRemotePath(env.value(QStringLiteral("SYNO_TEST_PATH")));
        QVERIFY(!synoUrl.isEmpty() && !synoUser.isEmpty() && !synoPass.isEmpty() && !testRoot.isEmpty());

        SynologyClient client;
        client.configure(synoUrl, synoUser, synoPass, true, {}, synoDid, synoDevName);

        bool done = false;
        client.connectServer({}, [&](bool ok, bool otpReq, const QString &err) {
            QVERIFY2(!otpReq, "Expected unattended login via saved did");
            QVERIFY2(ok, qPrintable(err));
            done = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 45000);
        QVERIFY(client.isConnected());
        QVERIFY2(client.usesDriveApi(), "Expected native SYNO.SynologyDrive API on DSM 7.4");

        struct LogoutGuard {
            SynologyClient *c;
            ~LogoutGuard() {
                if (c && c->isConnected()) {
                    QEventLoop loop;
                    c->disconnectServer([&loop]() { loop.quit(); });
                    QTimer::singleShot(10000, &loop, &QEventLoop::quit);
                    loop.exec();
                }
            }
        } logoutGuard{&client};

        // --- PHASE 1: Read-only verification against SYNO_TEST_PATH ---
        done = false;
        QList<RemoteItem> shares;
        client.listShares([&](bool ok, const QList<RemoteItem> &items, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            shares = items;
            done = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 30000);
        bool sawTestShare = false;
        for (const RemoteItem &s : shares) {
            if (s.path == testRoot)
                sawTestShare = true;
        }
        QVERIFY2(sawTestShare, "Expected SYNO_TEST_PATH team folder in listShares");

        QTemporaryDir p1Dir;
        SyncStore p1Store(p1Dir.filePath("cfg"), p1Dir.filePath("cache"));
        SyncTask p1Task;
        p1Task.id = QStringLiteral("phase1_ro");
        p1Task.name = QStringLiteral("Phase1RO");
        p1Task.localPath = p1Dir.filePath("local");
        p1Task.remotePath = testRoot;
        p1Task.direction = SyncDirection::DownloadOnly;
        p1Task.smartSync = false;
        p1Task.ignorePatterns = SyncTask::defaultIgnorePatterns();

        SyncEngine p1Engine(&p1Store, &client);

        // Dry-run must plan downloads without writing local files.
        done = false;
        SyncSummary drySum;
        p1Engine.syncTask(p1Task, true, [&](bool ok, const SyncSummary &s, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            drySum = s;
            done = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 30000);
        QVERIFY(drySum.downloaded >= 2);
        QVERIFY(!QFile::exists(p1Dir.filePath("local/hello.txt")));

        // Real read-only download into temp folder.
        done = false;
        p1Engine.syncTask(p1Task, false, [&](bool ok, const SyncSummary &, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            done = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 45000);
        QVERIFY(QFile::exists(p1Dir.filePath("local/hello.txt")));
        QVERIFY(QFile::exists(p1Dir.filePath("local/notes/test-note.md")));
        const SyncManifest p1Manifest = p1Store.loadManifest(p1Task.id);
        QVERIFY(!p1Manifest.value(QStringLiteral("hello.txt")).remoteFileId.isEmpty());
        QVERIFY(!p1Manifest.value(QStringLiteral("hello.txt")).remoteHash.isEmpty());
        QVERIFY(!p1Manifest.value(QStringLiteral("hello.txt")).contentSha256.isEmpty());

        // --- PHASE 2: Write, conflict, dry-run, circuit breaker, Smart Sync strictly inside agent-test/ ---
        const QString agentTestRemote = testRoot + QStringLiteral("/agent-test");
        done = false;
        client.createFolder(agentTestRemote, [&](bool ok, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            done = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 30000);

        // Always clean up agent-test/ on the NAS when done.
        struct RemoteCleanupGuard {
            SynologyClient *c;
            QString path;
            ~RemoteCleanupGuard() {
                if (c && c->isConnected()) {
                    QEventLoop loop;
                    c->deletePath(path, false, [&loop](bool, const QString &) { loop.quit(); });
                    QTimer::singleShot(15000, &loop, &QEventLoop::quit);
                    loop.exec();
                }
            }
        } cleanupGuard{&client, agentTestRemote};

        QTemporaryDir p2Dir;
        SyncStore p2Store(p2Dir.filePath("cfg"), p2Dir.filePath("cache"));
        SyncTask p2Task;
        p2Task.id = QStringLiteral("phase2_rw");
        p2Task.name = QStringLiteral("Phase2RW");
        p2Task.localPath = p2Dir.filePath("local");
        p2Task.remotePath = agentTestRemote;
        p2Task.direction = SyncDirection::TwoWay;
        p2Task.conflictPolicy = ConflictPolicy::KeepBoth;
        p2Task.smartSync = false;
        p2Task.ignorePatterns = SyncTask::defaultIgnorePatterns();

        QVERIFY(write(p2Dir.filePath("local/a.txt"), "alpha-v1"));
        QVERIFY(write(p2Dir.filePath("local/b.txt"), "bravo-v1"));
        QVERIFY(write(p2Dir.filePath("local/c.txt"), "charlie-v1"));
        QVERIFY(write(p2Dir.filePath("local/d.txt"), "delta-v1"));
        QVERIFY(write(p2Dir.filePath("local/sub/nested.txt"), "nested-v1"));

        SyncEngine p2Engine(&p2Store, &client);
        QStringList p2Errors;
        connect(&p2Engine, &SyncEngine::activityLogged, this, [&](const ActivityEvent &ev) {
            if (ev.isError)
                p2Errors.append(ev.relativePath + QStringLiteral(": ") + ev.detail);
        });
        done = false;
        p2Engine.syncTask(p2Task, false, [&](bool ok, const SyncSummary &s, const QString &err) {
            QVERIFY2(ok, qPrintable(err + QStringLiteral(" | ") + p2Errors.join(QStringLiteral("; "))));
            QCOMPARE(s.uploaded, 6); // 1 dir + 5 files
            done = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 60000);

        // Same-size + identical-mtime edit on a.txt MUST upload cleanly!
        const QDateTime aOrigMtime = QFileInfo(p2Dir.filePath("local/a.txt")).lastModified();
        QVERIFY(write(p2Dir.filePath("local/a.txt"), "alpha-v2"));
        {
            QFile af(p2Dir.filePath("local/a.txt"));
            QVERIFY(af.open(QIODevice::ReadWrite));
            af.setFileTime(aOrigMtime, QFileDevice::FileModificationTime);
        }
        done = false;
        p2Engine.syncTask(p2Task, false, [&](bool ok, const SyncSummary &s, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            QCOMPARE(s.uploaded, 1);
            done = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 45000);

        // Verify downloaded a.txt from NAS equals "alpha-v2".
        QVERIFY(QDir().mkpath(p2Dir.filePath("verify")));
        done = false;
        client.downloadFile(agentTestRemote + QStringLiteral("/a.txt"), p2Dir.filePath("verify"), QStringLiteral("a.txt"),
                            0, false, [&](const DownloadResult &res) {
            QVERIFY2(res.ok, qPrintable(res.error));
            done = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 30000);
        {
            QFile vf(p2Dir.filePath("verify/a.txt"));
            QVERIFY(vf.open(QIODevice::ReadOnly));
            QCOMPARE(vf.readAll(), QByteArray("alpha-v2"));
        }

        // Deliberate conflict on b.txt: upload remote edit directly AND edit local copy!
        QVERIFY(write(p2Dir.filePath("remote_staging/b.txt"), "bravo-remote-edit-v2"));
        done = false;
        client.uploadFile(p2Dir.filePath("remote_staging"), QStringLiteral("b.txt"),
                          agentTestRemote + QStringLiteral("/b.txt"),
                          QDateTime::currentSecsSinceEpoch() + 120,
                          [&](const UploadResult &res) {
            QVERIFY2(res.ok, qPrintable(res.error));
            done = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 30000);

        QVERIFY(write(p2Dir.filePath("local/b.txt"), "bravo-local-edit-v2"));
        done = false;
        p2Engine.syncTask(p2Task, false, [&](bool ok, const SyncSummary &s, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            QCOMPARE(s.conflicts, 1);
            done = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 45000);

        {
            QFile bf(p2Dir.filePath("local/b.txt"));
            QVERIFY(bf.open(QIODevice::ReadOnly));
            QCOMPARE(bf.readAll(), QByteArray("bravo-remote-edit-v2"));
            const QStringList conflictFiles = QDir(p2Dir.filePath("local")).entryList({"b (conflict *).txt"});
            QCOMPARE(conflictFiles.size(), 1);
            QFile cf(p2Dir.filePath("local/" + conflictFiles.first()));
            QVERIFY(cf.open(QIODevice::ReadOnly));
            QCOMPARE(cf.readAll(), QByteArray("bravo-local-edit-v2"));
        }

        // Delete 3 local files (>25% of tracked files!) -> dry-run reports them, circuit breaker blocks real sync!
        QFile::remove(p2Dir.filePath("local/a.txt"));
        QFile::remove(p2Dir.filePath("local/c.txt"));
        QFile::remove(p2Dir.filePath("local/d.txt"));

        done = false;
        drySum = SyncSummary{};
        p2Engine.syncTask(p2Task, true, [&](bool ok, const SyncSummary &s, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            drySum = s;
            done = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 30000);
        QCOMPARE(drySum.deletedRemote, 3);

        bool breakerOk = true;
        QString breakerErr;
        done = false;
        p2Engine.syncTask(p2Task, false, [&](bool ok, const SyncSummary &, const QString &err) {
            breakerOk = ok;
            breakerErr = err;
            done = true;
        }, /*allowMassDelete=*/false);
        QTRY_VERIFY_WITH_TIMEOUT(done, 30000);
        QVERIFY(!breakerOk);
        QVERIFY(breakerErr.contains(QStringLiteral("circuit breaker"), Qt::CaseInsensitive));

        // Override mass-delete circuit breaker -> deletes a.txt, c.txt, d.txt on NAS cleanly.
        p2Errors.clear();
        done = false;
        p2Engine.syncTask(p2Task, false, [&](bool ok, const SyncSummary &s, const QString &err) {
            QVERIFY2(ok, qPrintable(err + QStringLiteral(" | ") + p2Errors.join(QStringLiteral("; "))));
            QCOMPARE(s.deletedRemote, 3);
            done = true;
        }, /*allowMassDelete=*/true);
        QTRY_VERIFY_WITH_TIMEOUT(done, 45000);

        // Smart Sync hydrate + offload against live NAS!
        QTemporaryDir smartDir;
        SyncStore smartStore(smartDir.filePath("cfg"), smartDir.filePath("cache"));
        SyncTask smartTask;
        smartTask.id = QStringLiteral("phase2_smart");
        smartTask.name = QStringLiteral("Phase2Smart");
        smartTask.localPath = smartDir.filePath("local");
        smartTask.remotePath = agentTestRemote;
        smartTask.smartSync = true;
        smartTask.ignorePatterns = SyncTask::defaultIgnorePatterns();

        SyncEngine smartEngine(&smartStore, &client);
        done = false;
        smartEngine.syncTask(smartTask, false, [&](bool ok, const SyncSummary &s, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            QVERIFY(s.trackedOnline >= 2);
            done = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 30000);
        QVERIFY(!QFile::exists(smartDir.filePath("local/b.txt")));

        done = false;
        smartEngine.hydrateFile(smartTask, QStringLiteral("b.txt"), [&](bool ok, const QString &p, const QString &err) {
            QVERIFY2(ok, qPrintable(err));
            QVERIFY(QFile::exists(p));
            done = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 30000);

        QString offloadErr;
        QVERIFY2(smartEngine.offloadFile(smartTask, QStringLiteral("b.txt"), &offloadErr), qPrintable(offloadErr));
        QVERIFY(!QFile::exists(smartDir.filePath("local/b.txt")));

        // Special-character filenames + 64 MB binary streaming round-trip on live DS920+!
        QTemporaryDir soakDir;
        QVERIFY(QDir().mkpath(soakDir.filePath("up")));
        QVERIFY(QDir().mkpath(soakDir.filePath("down")));

        const QStringList specialNames{
            QStringLiteral("report [v1] #2 (draft) %.txt"),
            QStringLiteral("café résumé.txt"),
            QStringLiteral("trailing space .txt"),
            QStringLiteral("draft final.txt"),
            QStringLiteral("draft+final.txt"),
            QStringLiteral("draft%20final.txt"),
        };
        for (const QString &name : specialNames) {
            const QByteArray body = QStringLiteral("payload for %1").arg(name).toUtf8();
            QVERIFY(write(soakDir.filePath(QStringLiteral("up/") + name), body));
            done = false;
            client.uploadFile(soakDir.filePath("up"), name, agentTestRemote + QLatin1Char('/') + name,
                              1700000500, [&](const UploadResult &res) {
                QVERIFY2(res.ok, qPrintable(name + QStringLiteral(" upload failed: ") + res.error));
                QCOMPARE(res.size, body.size());
                done = true;
            });
            QTRY_VERIFY_WITH_TIMEOUT(done, 45000);

            done = false;
            client.downloadFile(agentTestRemote + QLatin1Char('/') + name, soakDir.filePath("down"), name,
                                0, false, [&](const DownloadResult &res) {
                QVERIFY2(res.ok, qPrintable(name + QStringLiteral(" download failed: ") + res.error));
                QCOMPARE(res.size, body.size());
                done = true;
            });
            QTRY_VERIFY_WITH_TIMEOUT(done, 45000);
            QFile df(soakDir.filePath(QStringLiteral("down/") + name));
            QVERIFY(df.open(QIODevice::ReadOnly));
            QCOMPARE(df.readAll(), body);
        }

        // 64 MB streaming upload + download + exact SHA-256 verification.
        const QString bigName = QStringLiteral("soak-64mb.bin");
        const QString bigLocal = soakDir.filePath(QStringLiteral("up/") + bigName);
        QCryptographicHash bigHasher(QCryptographicHash::Sha256);
        {
            QFile bf(bigLocal);
            QVERIFY(bf.open(QIODevice::WriteOnly));
            QByteArray chunk(1024 * 1024, '\0');
            for (int mb = 0; mb < 64; ++mb) {
                chunk.fill(static_cast<char>((mb * 31 + 7) & 0xff));
                QCOMPARE(bf.write(chunk), chunk.size());
                bigHasher.addData(chunk);
            }
        }
        const QString expectedBigSha = QString::fromLatin1(bigHasher.result().toHex()).toLower();

        done = false;
        QString uploadedBigSha;
        client.uploadFile(soakDir.filePath("up"), bigName, agentTestRemote + QLatin1Char('/') + bigName,
                          1700000600, [&](const UploadResult &res) {
            QVERIFY2(res.ok, qPrintable(res.error));
            QCOMPARE(res.size, 64LL * 1024 * 1024);
            uploadedBigSha = res.sha256;
            done = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 180000);
        QCOMPARE(uploadedBigSha, expectedBigSha);

        done = false;
        QString downloadedBigSha;
        client.downloadFile(agentTestRemote + QLatin1Char('/') + bigName, soakDir.filePath("down"), bigName,
                            0, false, [&](const DownloadResult &res) {
            QVERIFY2(res.ok, qPrintable(res.error));
            QCOMPARE(res.size, 64LL * 1024 * 1024);
            downloadedBigSha = res.sha256;
            done = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 180000);
        QCOMPARE(downloadedBigSha, expectedBigSha);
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

    void codexTwelveFindingsRegressions() {
        // Finding 1: Cleared FUSE cache + restart must hydrate again (NEVER delete NAS copy),
        // while an explicit FUSE deletion tombstone DOES propagate DeleteRemote.
        {
            QTemporaryDir dir;
            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            FakeRemoteClient client;
            client.connected = true;
            client.currentHost = "https://nas.local:5001";
            client.currentUser = "alex";
            client.files.insert("/home/Drive/important.txt", {false, "precious-nas-data", 1700000100});

            SyncTask task;
            task.id = "f1_fuse_cache";
            task.localPath = dir.filePath("mnt");
            task.remotePath = "/home/Drive";
            task.smartSync = true;
            task.mountOnDemand = true;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();

            SyncEngine engine(&store, &client);
            bool done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                done = true;
            });
            QTRY_VERIFY(done);

            // Hydrate important.txt into the FUSE cache.
            done = false;
            engine.hydrateFile(task, "important.txt", [&](bool ok, const QString &, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                done = true;
            });
            QTRY_VERIFY(done);
            QCOMPARE(store.loadManifest(task.id).value("important.txt").state, HydrationState::Hydrated);

            // Simulate a cleared cache directory before restart (no explicit FUSE unlink!).
            const QString cacheDir = store.cacheDirForTask(task.id);
            QVERIFY(QDir(cacheDir).removeRecursively());
            QVERIFY(SyncStore::ensurePrivateDir(cacheDir));

            // Pure planner check: must NOT return DeleteRemote without an explicit tombstone!
            const SyncManifest base = store.loadManifest(task.id);
            SyncManifest remoteSnap;
            SyncEntry rem;
            rem.relativePath = "important.txt";
            rem.size = 17;
            rem.remoteMtime = 1700000100;
            remoteSnap.insert("important.txt", rem);
            const auto planNoTombstone = SyncEngine::plan(task, base, {}, remoteSnap);
            for (const SyncAction &a : planNoTombstone)
                QVERIFY2(a.kind != SyncAction::Kind::DeleteRemote, "Cleared cache must never plan DeleteRemote");

            // Full sync check: NAS copy survives and file resets to Online so it can re-hydrate!
            done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &s, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                QCOMPARE(s.deletedRemote, 0);
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(client.files.contains("/home/Drive/important.txt"));
            QCOMPARE(store.loadManifest(task.id).value("important.txt").state, HydrationState::Online);

            // Re-hydrate, then record an explicit FUSE unlink tombstone -> MUST propagate DeleteRemote.
            done = false;
            engine.hydrateFile(task, "important.txt", [&](bool ok, const QString &, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(QFile::remove(cacheDir + "/important.txt"));
            QVERIFY(store.recordPendingDelete(task.id, "important.txt"));

            done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &s, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                QCOMPARE(s.deletedRemote, 1);
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(!client.files.contains("/home/Drive/important.txt"));
            QVERIFY(store.loadPendingDeletes(task.id).isEmpty());
        }

        // Finding 2: Distinct filenames with space, '+', and literal '%20' stay distinct
        // after server-side form/query decoding on BOTH Drive API and FileStation API.
        for (bool driveMode : {false, true}) {
            QTemporaryDir dir;
            MockDsmServer dsm;
            dsm.driveApiMode = driveMode;
            const QString root = driveMode ? QStringLiteral("/team-folders/TeamFolder") : QStringLiteral("/home/Drive");
            const QString fSpace = root + QStringLiteral("/draft final.txt");
            const QString fPlus = root + QStringLiteral("/draft+final.txt");
            const QString fPct = root + QStringLiteral("/draft%20final.txt");
            dsm.storedFiles.clear();
            dsm.storedFiles.insert(fSpace, "BODY-SPACE");
            dsm.storedFiles.insert(fPlus, "BODY-PLUS");
            dsm.storedFiles.insert(fPct, "BODY-PERCENT20");
            QVERIFY(dsm.start());

            SynologyClient client;
            client.configure(dsm.url(), "alex", "pw+1%20", false);
            bool done = false;
            client.connectServer({}, [&](bool ok, bool, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                done = true;
            });
            QTRY_VERIFY(done);
            QCOMPARE(client.usesDriveApi(), driveMode);

            QVERIFY(QDir().mkpath(dir.filePath("dl")));
            auto downloadAndCheck = [&](const QString &remote, const QString &rel, const QByteArray &expected) {
                bool d = false;
                client.downloadFile(remote, dir.filePath("dl"), rel, 0, true, [&](const DownloadResult &res) {
                    QVERIFY2(res.ok, qPrintable(res.error));
                    d = true;
                });
                QTRY_VERIFY(d);
                QFile f(dir.filePath("dl/" + rel));
                QVERIFY(f.open(QIODevice::ReadOnly));
                QCOMPARE(f.readAll(), expected);
            };
            downloadAndCheck(fSpace, "draft final.txt", "BODY-SPACE");
            downloadAndCheck(fPlus, "draft+final.txt", "BODY-PLUS");
            downloadAndCheck(fPct, "draft%20final.txt", "BODY-PERCENT20");

            // Deleting ONLY draft%20final.txt must leave draft final.txt and draft+final.txt untouched!
            done = false;
            client.deletePath(fPct, false, [&](bool ok, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(!dsm.storedFiles.contains(fPct));
            QVERIFY(dsm.storedFiles.contains(fSpace));
            QVERIFY(dsm.storedFiles.contains(fPlus));
        }

        // Finding 3: Late/superseded login reply from Host A must NEVER overwrite
        // Host B's active session, tokens, or stored credentials.
        {
            QTemporaryDir dir;
            MockDsmServer hostA;
            hostA.loginSid = QStringLiteral("SID_HOST_A");
            hostA.loginToken = QStringLiteral("TOK_HOST_A");
            hostA.loginDid = QStringLiteral("DID_HOST_A");
            hostA.holdNextLogin = true;
            QVERIFY(hostA.start());

            MockDsmServer hostB;
            hostB.loginSid = QStringLiteral("SID_HOST_B");
            hostB.loginToken = QStringLiteral("TOK_HOST_B");
            hostB.loginDid = QStringLiteral("DID_HOST_B");
            QVERIFY(hostB.start());

            auto *client = new SynologyClient();
            auto *creds = new MemoryCredentialStore();
            auto *picker = new FakeFilePicker();
            auto *svc = new ServiceManager(dir.filePath("systemd"), fakeSystemctl(dir.path()), "/usr/bin/omadrive");
            Backend backend(dir.filePath("cfg"), dir.filePath("cache"), client, creds, picker, svc, false);
            client->setParent(&backend);
            creds->setParent(&backend);
            picker->setParent(&backend);
            svc->setParent(&backend);

            // Start connecting to Host A (login reply held on Host A).
            backend.connectNas(hostA.url(), "userA", "passA", "", false);
            QTRY_VERIFY(hostA.heldLogin != nullptr);

            // Switch to Host B while Host A's login is still pending.
            bool bFinished = false;
            QMetaObject::Connection conn = connect(&backend, &Backend::connectFinished, this, [&](bool ok) {
                if (ok)
                    bFinished = true;
            });
            backend.connectNas(hostB.url(), "userB", "passB", "", false);
            QTRY_VERIFY(bFinished);
            disconnect(conn);
            QCOMPARE(backend.serverHost(), hostB.url());
            QCOMPARE(backend.serverUsername(), QStringLiteral("userB"));
            QCOMPARE(client->deviceId(), QStringLiteral("DID_HOST_B"));

            // Now release the late reply from Host A and verify ZERO state/token/cred pollution!
            hostA.releaseHeldLogin();
            QTest::qWait(100);

            QCOMPARE(backend.serverHost(), hostB.url());
            QCOMPARE(backend.serverUsername(), QStringLiteral("userB"));
            QCOMPARE(client->host(), hostB.url());
            QCOMPARE(client->username(), QStringLiteral("userB"));
            QCOMPARE(client->deviceId(), QStringLiteral("DID_HOST_B"));
            QString storedA, storedB;
            creds->loadPassword(hostA.url(), "userA", [&](const QString &pw, const QString &) { storedA = pw; });
            creds->loadPassword(hostB.url(), "userB", [&](const QString &pw, const QString &) { storedB = pw; });
            QVERIFY(storedA.isEmpty());
            QCOMPARE(storedB, QStringLiteral("passB"));

            // Subsequent request to Host B must send Host B's SID & token, NEVER Host A's!
            bool listDone = false;
            client->listShares([&](bool ok, const QList<RemoteItem> &, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                listDone = true;
            });
            QTRY_VERIFY(listDone);
            QCOMPARE(hostB.lastCookieHeader, QStringLiteral("id=SID_HOST_B"));
            QCOMPARE(hostB.lastSynoTokenHeader, QStringLiteral("TOK_HOST_B"));
        }

        // Finding 4: In-flight download must NEVER overwrite a concurrent local save
        // (both absent destination AND existing destination, including under KeepBoth).
        {
            QTemporaryDir dir;
            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            FakeRemoteClient client;
            client.connected = true;
            client.currentHost = "https://nas.local:5001";
            client.currentUser = "alex";
            client.files.insert("/home/Drive/absent.txt", {false, "REMOTE-ABSENT", 1700000100});
            client.files.insert("/home/Drive/edit.txt", {false, "REMOTE-V1", 1700000100});

            SyncTask task;
            task.id = "f4_inflight";
            task.localPath = dir.filePath("local");
            task.remotePath = "/home/Drive";
            task.smartSync = false;
            task.conflictPolicy = ConflictPolicy::KeepBoth;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();

            SyncEngine engine(&store, &client);

            // Part A: Absent destination — pause download, user creates absent.txt concurrently!
            client.holdNextDownload = true;
            bool done = false;
            SyncSummary sum;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &s, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                sum = s;
                done = true;
            });
            QTRY_VERIFY(client.heldDownload != nullptr);
            QVERIFY(write(dir.filePath("local/absent.txt"), "CONCURRENT-NEW-LOCAL"));
            client.releaseHeldDownload();
            QTRY_VERIFY(done);

            // Exact newly created local bytes must remain untouched!
            {
                QFile af(dir.filePath("local/absent.txt"));
                QVERIFY(af.open(QIODevice::ReadOnly));
                QCOMPARE(af.readAll(), QByteArray("CONCURRENT-NEW-LOCAL"));
            }

            // Part B: Existing destination — remote updates edit.txt, pause download, editor saves mid-transfer!
            client.files["/home/Drive/edit.txt"] = {false, "REMOTE-V2", 1700000200};
            client.holdNextDownload = true;
            done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                done = true;
            });
            QTRY_VERIFY(client.heldDownload != nullptr);
            // Simulate editor saving mid-download via atomic replace (changes inode/ctime/size).
            QVERIFY(write(dir.filePath("local/edit.txt.tmp"), "CONCURRENT-EDITOR-SAVE"));
            QVERIFY(::rename(dir.filePath("local/edit.txt.tmp").toUtf8().constData(),
                             dir.filePath("local/edit.txt").toUtf8().constData()) == 0);
            client.releaseHeldDownload();
            QTRY_VERIFY(done);

            // Remote V2 is at edit.txt AND exact concurrent save is preserved in a conflict copy!
            {
                QFile ef(dir.filePath("local/edit.txt"));
                QVERIFY(ef.open(QIODevice::ReadOnly));
                QCOMPARE(ef.readAll(), QByteArray("REMOTE-V2"));
            }
            const QStringList editConflicts = QDir(dir.filePath("local")).entryList({"edit (conflict*"}, QDir::Files);
            QVERIFY(!editConflicts.isEmpty());
            bool foundSavedBytes = false;
            for (const QString &cfName : editConflicts) {
                QFile cf(dir.filePath("local/" + cfName));
                if (cf.open(QIODevice::ReadOnly) && cf.readAll() == QByteArray("CONCURRENT-EDITOR-SAVE"))
                    foundSavedBytes = true;
            }
            QVERIFY2(foundSavedBytes, "Concurrent mid-download local save was lost");
        }

        // Finding 5: Remote mutations check expected remote revision right before
        // executing so a collaborator's post-scan save is preserved on BOTH upload and delete.
        {
            QTemporaryDir dir;
            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            FakeRemoteClient client;
            client.connected = true;
            client.currentHost = "https://nas.local:5001";
            client.currentUser = "alex";
            client.files.insert("/home/Drive/up.txt", {false, "base-up", 1700000100, "id1", "v1", 1, "h1"});
            client.files.insert("/home/Drive/rm.txt", {false, "base-rm", 1700000100, "id2", "v1", 1, "h1"});

            SyncTask task;
            task.id = "f5_precond";
            task.localPath = dir.filePath("local");
            task.remotePath = "/home/Drive";
            task.smartSync = false;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();

            SyncEngine engine(&store, &client);
            bool done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                done = true;
            });
            QTRY_VERIFY(done);

            // User edits up.txt locally and deletes rm.txt locally.
            QVERIFY(write(dir.filePath("local/up.txt"), "local-edit-up"));
            QVERIFY(QFile::remove(dir.filePath("local/rm.txt")));

            // Collaborator modifies BOTH files on NAS right after scan, before execution!
            client.onBeforeStat = [&](const QString &remotePath) {
                if (remotePath == QLatin1String("/home/Drive/up.txt"))
                    client.files[remotePath] = {false, "COLLABORATOR-UP", 1700000999, "id1", "v2", 2, "h2"};
                else if (remotePath == QLatin1String("/home/Drive/rm.txt"))
                    client.files[remotePath] = {false, "COLLABORATOR-RM", 1700000999, "id2", "v2", 2, "h2"};
            };

            done = false;
            SyncSummary sum;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &s, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                sum = s;
                done = true;
            });
            QTRY_VERIFY(done);
            client.onBeforeStat = nullptr;

            QCOMPARE(sum.uploaded, 0);
            QCOMPARE(sum.deletedRemote, 0);
            QCOMPARE(sum.conflicts, 2);
            QCOMPARE(client.files.value("/home/Drive/up.txt").content, QByteArray("COLLABORATOR-UP"));
            QCOMPARE(client.files.value("/home/Drive/rm.txt").content, QByteArray("COLLABORATOR-RM"));
        }

        // Finding 6: Equal-size + matching-timestamp divergent files under KeepBoth
        // must NOT be adopted — both versions survive through the next sync too.
        {
            QTemporaryDir dir;
            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            FakeRemoteClient client;
            client.connected = true;
            client.currentHost = "https://nas.local:5001";
            client.currentUser = "alex";
            client.files.insert("/home/Drive/div.txt", {false, "BASE", 1700000100, "id6", "v1", 1, "hb"});

            SyncTask task;
            task.id = "f6_keepboth";
            task.localPath = dir.filePath("local");
            task.remotePath = "/home/Drive";
            task.smartSync = false;
            task.conflictPolicy = ConflictPolicy::KeepBoth;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();

            SyncEngine engine(&store, &client);
            bool done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &) {
                QVERIFY(ok);
                done = true;
            });
            QTRY_VERIFY(done);

            // Both sides modify to DIFFERENT 4-byte contents with IDENTICAL timestamp!
            const qint64 sameTs = 1700000500;
            QVERIFY(write(dir.filePath("local/div.txt"), "LOC1"));
            {
                QFile f(dir.filePath("local/div.txt"));
                QVERIFY(f.open(QIODevice::ReadWrite));
                f.setFileTime(QDateTime::fromSecsSinceEpoch(sameTs), QFileDevice::FileModificationTime);
            }
            client.files["/home/Drive/div.txt"] = {false, "REM1", sameTs, "id6", "v2", 2, "hr"};

            done = false;
            SyncSummary sum;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &s, const QString &) {
                QVERIFY(ok);
                sum = s;
                done = true;
            });
            QTRY_VERIFY(done);
            QCOMPARE(sum.conflicts, 1);

            // Now remote updates again (REM2) — next sync must STILL preserve LOC1 in the conflict copy!
            client.files["/home/Drive/div.txt"] = {false, "REM2", sameTs + 50, "id6", "v3", 3, "hr2"};
            done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &) {
                QVERIFY(ok);
                done = true;
            });
            QTRY_VERIFY(done);

            QFile mainF(dir.filePath("local/div.txt"));
            QVERIFY(mainF.open(QIODevice::ReadOnly));
            QCOMPARE(mainF.readAll(), QByteArray("REM2"));
            const QStringList conflicts = QDir(dir.filePath("local")).entryList({"div (conflict*"}, QDir::Files);
            QCOMPARE(conflicts.size(), 1);
            QFile cf(dir.filePath("local/" + conflicts.first()));
            QVERIFY(cf.open(QIODevice::ReadOnly));
            QCOMPARE(cf.readAll(), QByteArray("LOC1"));
        }

        // Finding 7: Offload refuses when offline, when NAS copy vanished/changed,
        // or when an active writable FUSE handle is open.
        {
            QTemporaryDir dir;
            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            FakeRemoteClient client;
            client.connected = true;
            client.currentHost = "https://nas.local:5001";
            client.currentUser = "alex";
            client.files.insert("/home/Drive/evict.txt", {false, "safe-bytes", 1700000100, "id7", "v1", 1, "h7"});

            SyncTask task;
            task.id = "f7_offload";
            task.localPath = dir.filePath("local");
            task.remotePath = "/home/Drive";
            task.smartSync = true;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();

            SyncEngine engine(&store, &client);
            bool done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &) {
                QVERIFY(ok);
                done = true;
            });
            QTRY_VERIFY(done);
            done = false;
            engine.hydrateFile(task, "evict.txt", [&](bool ok, const QString &, const QString &) {
                QVERIFY(ok);
                done = true;
            });
            QTRY_VERIFY(done);

            QString err;
            // 7a. Offline offload refused.
            client.connected = false;
            QVERIFY(!engine.offloadFile(task, "evict.txt", &err));
            QVERIFY(QFile::exists(dir.filePath("local/evict.txt")));
            client.connected = true;

            // 7b. Active writer open -> refused.
            bool writerOpen = true;
            engine.setActiveWriterChecker([&](const QString &tid, const QString &rel) {
                return writerOpen && tid == task.id && rel == QLatin1String("evict.txt");
            });
            QVERIFY(!engine.offloadFile(task, "evict.txt", &err));
            QVERIFY(QFile::exists(dir.filePath("local/evict.txt")));
            writerOpen = false;

            // 7c. NAS file deleted -> refused so last local copy is NOT unlinked!
            client.files.remove("/home/Drive/evict.txt");
            QVERIFY(!engine.offloadFile(task, "evict.txt", &err));
            QVERIFY(QFile::exists(dir.filePath("local/evict.txt")));

            // 7d. NAS file restored with matching revision -> succeeds!
            client.files.insert("/home/Drive/evict.txt", {false, "safe-bytes", 1700000100, "id7", "v1", 1, "h7"});
            QVERIFY(engine.offloadFile(task, "evict.txt", &err));
            QVERIFY(!QFile::exists(dir.filePath("local/evict.txt")));
        }

        // Finding 8: Concurrent pause or removal by a second process while daemon sync is
        // in flight must NEVER be reversed or resurrected when daemon sync finishes.
        {
            QTemporaryDir dir;
            auto *daemonClient = new FakeRemoteClient();
            daemonClient->files.insert("/home/Drive/a.txt", {false, "data", 1700000100});
            auto *daemonCreds = new MemoryCredentialStore();
            auto *daemonPicker = new FakeFilePicker();
            auto *daemonSvc = new ServiceManager(dir.filePath("systemd"), fakeSystemctl(dir.path()), "/usr/bin/omadrive");
            Backend daemon(dir.filePath("cfg"), dir.filePath("cache"), daemonClient, daemonCreds, daemonPicker, daemonSvc, false);
            daemonClient->setParent(&daemon);
            daemonCreds->setParent(&daemon);
            daemonPicker->setParent(&daemon);
            daemonSvc->setParent(&daemon);

            daemon.connectNas("https://nas.local:5001", "alex", "pw", "", true);
            QTRY_VERIFY(daemon.connected());
            daemon.addOrUpdateTask("", "FolderA", dir.filePath("localA"), "/home/Drive",
                                   "two-way", "keep-both", false, false, 30, 0, "");
            QTRY_VERIFY(!daemon.syncing());
            daemon.addOrUpdateTask("", "FolderB", dir.filePath("localB"), "/home/Drive",
                                   "two-way", "keep-both", false, false, 30, 0, "");
            QTRY_VERIFY(!daemon.syncing());
            const QString idA = daemon.taskList().at(0).id;
            const QString idB = daemon.taskList().at(1).id;

            // Start a daemon sync on FolderA and pause it mid-flight.
            daemonClient->holdNextListTree = true;
            daemon.syncTaskById(idA);
            QTRY_VERIFY(daemonClient->heldListTree != nullptr);

            // Second process (GUI/CLI) pauses FolderA and removes FolderB on disk!
            SyncStore peerStore(dir.filePath("cfg"), dir.filePath("cache"));
            QVERIFY(peerStore.mutateConfig([&](ServerConfig *, QList<SyncTask> *tasks) {
                for (int i = tasks->size() - 1; i >= 0; --i) {
                    if (tasks->at(i).id == idA) {
                        (*tasks)[i].paused = true;
                        (*tasks)[i].lastStatus = QStringLiteral("paused");
                    } else if (tasks->at(i).id == idB) {
                        tasks->removeAt(i);
                    }
                }
                return true;
            }));

            // Finish daemon sync for FolderA.
            daemonClient->releaseHeldListTree();
            QTRY_VERIFY(!daemon.syncing());

            // Verify on-disk config STILL has FolderA paused and FolderB deleted!
            QList<SyncTask> diskTasks;
            QVERIFY(peerStore.loadConfig(nullptr, &diskTasks));
            QCOMPARE(diskTasks.size(), 1);
            QCOMPARE(diskTasks.first().id, idA);
            QCOMPARE(diskTasks.first().paused, true);
            QCOMPARE(daemon.taskList().size(), 1);
            QCOMPARE(daemon.taskList().first().paused, true);
        }

        // Finding 9: Malformed folder listings (missing/non-array items/files or missing total)
        // must fail and preserve local files and manifest; valid empty listing still works.
        for (bool driveMode : {false, true}) {
            QTemporaryDir dir;
            MockDsmServer dsm;
            dsm.driveApiMode = driveMode;
            const QString root = driveMode ? QStringLiteral("/team-folders/TeamFolder") : QStringLiteral("/home/Drive");
            dsm.storedFiles.clear();
            dsm.storedFiles.insert(root + "/keep.txt", "keep-me");
            QVERIFY(dsm.start());

            SynologyClient client;
            client.configure(dsm.url(), "alex", "pw", false);
            bool done = false;
            client.connectServer({}, [&](bool ok, bool, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                done = true;
            });
            QTRY_VERIFY(done);

            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            SyncTask task;
            task.id = driveMode ? "f9_drive" : "f9_fs";
            task.localPath = dir.filePath("local");
            task.remotePath = root;
            task.smartSync = false;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();

            SyncEngine engine(&store, &client);
            done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(QFile::exists(dir.filePath("local/keep.txt")));

            const QList<QByteArray> malformedPayloads{
                R"({"success":true,"data":{}})",
                R"({"success":true,"data":{"items":"not-an-array","files":"not-an-array","total":0}})",
                R"({"success":true,"data":{"items":[],"files":[]}})",
                R"({"success":true,"data":{"items":[],"files":[],"total":-1}})",
            };
            for (const QByteArray &bad : malformedPayloads) {
                dsm.rawListResponseOverride = bad;
                done = false;
                bool syncOk = true;
                engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &) {
                    syncOk = ok;
                    done = true;
                });
                QTRY_VERIFY(done);
                QVERIFY2(!syncOk, "Malformed listing must fail instead of deleting local files");
                QVERIFY(QFile::exists(dir.filePath("local/keep.txt")));
                QVERIFY(store.loadManifest(task.id).contains("keep.txt"));
            }

            // Valid empty listing (total: 0, empty array) still propagates legitimate remote deletion.
            dsm.rawListResponseOverride.clear();
            dsm.storedFiles.clear();
            done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &s, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                QCOMPARE(s.deletedLocal, 1);
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(!QFile::exists(dir.filePath("local/keep.txt")));
        }

        // Finding 10: Same-second conflict-copy collisions must preserve the earlier copy
        // byte-for-byte via atomic no-replace commit and allocate a distinct suffix name.
        {
            QTemporaryDir dir;
            const QString root = dir.filePath("root");
            QVERIFY(write(root + "/doc.txt", "FIRST-VERSION"));
            const QDateTime fixedTime = QDateTime::fromSecsSinceEpoch(1700000123, QTimeZone::UTC);
            const QString copy1 = SyncStore::conflictCopyPath("doc.txt", fixedTime, 0);
            const QString copy2 = SyncStore::conflictCopyPath("doc.txt", fixedTime, 1);
            QVERIFY(copy1 != copy2);

            QString err;
            int errNo = 0;
            QVERIFY(SyncStore::copyContainedFileAtomically(root, "doc.txt", copy1, &err, true, &errNo));

            // Now modify doc.txt and attempt another no-replace copy to the EXACT same target name!
            QVERIFY(write(root + "/doc.txt", "SECOND-VERSION"));
            QVERIFY(!SyncStore::copyContainedFileAtomically(root, "doc.txt", copy1, &err, true, &errNo));
            QCOMPARE(errNo, EEXIST);

            // Fallback to suffix index 1 succeeds and BOTH conflict copies retain their exact bytes!
            QVERIFY(SyncStore::copyContainedFileAtomically(root, "doc.txt", copy2, &err, true, &errNo));
            QFile f1(root + "/" + copy1);
            QFile f2(root + "/" + copy2);
            QVERIFY(f1.open(QIODevice::ReadOnly));
            QVERIFY(f2.open(QIODevice::ReadOnly));
            QCOMPARE(f1.readAll(), QByteArray("FIRST-VERSION"));
            QCOMPARE(f2.readAll(), QByteArray("SECOND-VERSION"));
        }

        // Finding 11: Cache retirement rescues scanner-excluded entries (symlinks, .omadrive.tmp.*)
        // instead of deleting them, and busy locked tasks retain BOTH cache and manifest.
        {
            QTemporaryDir dir;
            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));

            // 11a. Cache with an untracked .omadrive.tmp.* file and a symlink -> MUST be rescued, not deleted!
            const QString taskIdA = QStringLiteral("f11_excluded");
            const QString cacheA = store.cacheDirForTask(taskIdA);
            QVERIFY(SyncStore::ensurePrivateDir(cacheA));
            QVERIFY(write(cacheA + "/.omadrive.tmp.keep", "precious-tmp-bytes"));
            QVERIFY(::symlink("/etc/hostname", (cacheA + "/my-link").toUtf8().constData()) == 0);
            QString rescued;
            QString retireErr;
            QVERIFY(store.retireTaskState(taskIdA, &rescued, &retireErr));
            QVERIFY2(!rescued.isEmpty(), "Cache containing scanner-excluded files must be rescued, not deleted");
            QFile rf(rescued + "/.omadrive.tmp.keep");
            QVERIFY(rf.open(QIODevice::ReadOnly));
            QCOMPARE(rf.readAll(), QByteArray("precious-tmp-bytes"));
            struct stat lst{};
            QCOMPARE(::lstat((rescued + "/my-link").toUtf8().constData(), &lst), 0);
            QVERIFY(S_ISLNK(lst.st_mode));

            // 11b. Task locked by another process -> removeTask MUST fail and keep cache, manifest, and task!
            auto *client = new FakeRemoteClient();
            auto *creds = new MemoryCredentialStore();
            auto *picker = new FakeFilePicker();
            auto *svc = new ServiceManager(dir.filePath("systemd"), fakeSystemctl(dir.path()), "/usr/bin/omadrive");
            Backend backend(dir.filePath("cfg"), dir.filePath("cache"), client, creds, picker, svc, false);
            client->setParent(&backend);
            creds->setParent(&backend);
            picker->setParent(&backend);
            svc->setParent(&backend);

            backend.addOrUpdateTask("", "BusyFolder", dir.filePath("mntBusy"), "/home/Drive",
                                    "two-way", "keep-both", true, true, 30, 0, "");
            QCOMPARE(backend.taskList().size(), 1);
            const QString busyId = backend.taskList().first().id;
            const QString busyCache = store.cacheDirForTask(busyId);
            QVERIFY(SyncStore::ensurePrivateDir(busyCache));
            QVERIFY(write(busyCache + "/unsaved.txt", "active-work"));
            SyncManifest m;
            SyncEntry e;
            e.relativePath = "unsaved.txt";
            m.insert("unsaved.txt", e);
            QVERIFY(store.saveManifest(busyId, m));

            auto externalLock = store.lockTask(busyId);
            QVERIFY(externalLock != nullptr);
            backend.removeTask(busyId);

            // Must have aborted cleanly, preserving task config, cache, AND manifest!
            QCOMPARE(backend.taskList().size(), 1);
            QVERIFY(QFile::exists(busyCache + "/unsaved.txt"));
            QVERIFY(store.loadManifest(busyId).contains("unsaved.txt"));
            QVERIFY(!backend.errorMessage().isEmpty());
            externalLock.reset();
        }

        // Finding 12: Opening a missing established local folder must NOT call mkpath()
        // and defeat the missing-root safeguard.
        {
            QTemporaryDir dir;
            auto *client = new FakeRemoteClient();
            client->files.insert("/home/Drive/only.txt", {false, "nas-master-copy", 1700000100});
            auto *creds = new MemoryCredentialStore();
            auto *picker = new FakeFilePicker();
            auto *svc = new ServiceManager(dir.filePath("systemd"), fakeSystemctl(dir.path()), "/usr/bin/omadrive");
            Backend backend(dir.filePath("cfg"), dir.filePath("cache"), client, creds, picker, svc, false);
            client->setParent(&backend);
            creds->setParent(&backend);
            picker->setParent(&backend);
            svc->setParent(&backend);

            backend.connectNas("https://nas.local:5001", "alex", "pw", "", true);
            QTRY_VERIFY(backend.connected());
            const QString origRoot = dir.filePath("local_root");
            backend.addOrUpdateTask("", "Docs", origRoot, "/home/Drive",
                                    "two-way", "keep-both", false, false, 30, 0, "");
            QTRY_VERIFY(!backend.syncing());
            QVERIFY(QFile::exists(origRoot + "/only.txt"));
            const QString taskId = backend.taskList().first().id;

            // Move the local root away (simulating an unmounted volume or moved folder).
            QVERIFY(QDir().rename(origRoot, dir.filePath("moved_root")));
            QVERIFY(!QDir(origRoot).exists());

            // Calling openLocalFolder MUST NOT recreate an empty directory at origRoot!
            backend.openLocalFolder(taskId);
            QVERIFY(!QDir(origRoot).exists());
            QVERIFY(!backend.errorMessage().isEmpty());

            // Subsequent sync must STILL abort on missing root and keep NAS file intact!
            backend.syncTaskById(taskId);
            QTRY_VERIFY(!backend.syncing());
            QVERIFY(client->files.contains("/home/Drive/only.txt"));
        }
    }

    void grokReviewRegressions() {
        // Grok 1: FUSE unlink refuses with EBUSY while an active writer holds the file open,
        // and FUSE rmdir refuses with ENOTEMPTY while cloud-only manifest children exist.
        if (SmartMount::isAvailable()) {
            QTemporaryDir dir;
            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            FakeRemoteClient client;
            client.connected = true;
            client.currentHost = "https://nas.local:5001";
            client.currentUser = "alex";
            client.files.insert("/home/Drive/open.txt", {false, "initial", 1700000100});
            client.files.insert("/home/Drive/cloud_dir/cloud_child.txt", {false, "remote-only", 1700000100});

            SyncTask task;
            task.id = "grok1_fuse";
            task.name = "Grok1Fuse";
            task.localPath = dir.filePath("mnt");
            task.remotePath = "/home/Drive";
            task.smartSync = true;
            task.mountOnDemand = true;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();

            SyncEngine engine(&store, &client);
            bool syncDone = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                syncDone = true;
            });
            QTRY_VERIFY(syncDone);

            // Hydrate open.txt, and create an empty cache directory for cloud_dir
            // while cloud_dir/cloud_child.txt remains cloud-only (absent on disk).
            syncDone = false;
            engine.hydrateFile(task, "open.txt", [&](bool ok, const QString &, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                syncDone = true;
            });
            QTRY_VERIFY(syncDone);
            QVERIFY(SyncStore::ensurePrivateDir(store.cacheDirForTask(task.id) + "/cloud_dir"));

            SmartMount mount(&store, &engine);
            QString mountErr;
            QVERIFY2(mount.mountTask(task, &mountErr), qPrintable(mountErr));

            std::atomic<bool> done{false};
            QString workerErr;
            const QString mnt = task.localPath;
            std::thread worker([&]() {
                const QByteArray openPath = (mnt + "/open.txt").toUtf8();
                const int fd = ::open(openPath.constData(), O_RDWR);
                if (fd < 0) {
                    workerErr = QStringLiteral("open failed: errno=%1").arg(errno);
                    done = true;
                    return;
                }
                if (::unlink(openPath.constData()) == 0 || errno != EBUSY) {
                    workerErr = QStringLiteral("unlink on active writer should fail with EBUSY (errno=%1)").arg(errno);
                    ::close(fd);
                    done = true;
                    return;
                }
                const QByteArray extra("-edited");
                if (::pwrite(fd, extra.constData(), static_cast<size_t>(extra.size()), 7) != extra.size()) {
                    workerErr = QStringLiteral("pwrite after blocked unlink failed");
                    ::close(fd);
                    done = true;
                    return;
                }
                ::close(fd);

                // rmdir on cloud_dir (empty on disk, but cloud_child.txt is in manifest) MUST fail with ENOTEMPTY!
                const QByteArray dirPath = (mnt + "/cloud_dir").toUtf8();
                if (::rmdir(dirPath.constData()) == 0 || errno != ENOTEMPTY) {
                    workerErr = QStringLiteral("rmdir on dir with cloud child should fail with ENOTEMPTY (errno=%1)").arg(errno);
                    done = true;
                    return;
                }
                done = true;
            });

            QTRY_VERIFY_WITH_TIMEOUT(done.load(), 15000);
            worker.join();
            mount.unmountTask(task.id);
            QVERIFY2(workerErr.isEmpty(), qPrintable(workerErr));

            // No tombstones were recorded and the editor's bytes survived and upload cleanly!
            QVERIFY(store.loadPendingDeletes(task.id).isEmpty());
            syncDone = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                syncDone = true;
            });
            QTRY_VERIFY(syncDone);
            QCOMPARE(client.files.value("/home/Drive/open.txt").content, QByteArray("initial-edited"));
            QVERIFY(client.files.contains("/home/Drive/cloud_dir/cloud_child.txt"));
        }

        // Grok 2: FileStation (no file/sync/version/hash IDs) uses overwrite=false for new
        // uploads and refuses destructive overwrite/delete of existing NAS files based only on size+mtime.
        {
            QTemporaryDir dir;
            MockDsmServer dsm;
            dsm.driveApiMode = false;
            dsm.storedFiles.clear();
            dsm.storedFiles.insert("/home/Drive/existing.txt", "NAS-ORIGINAL");
            QVERIFY(dsm.start());

            SynologyClient client;
            client.configure(dsm.url(), "alex", "pw", false);
            bool done = false;
            client.connectServer({}, [&](bool ok, bool, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(!client.usesDriveApi());

            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            SyncTask task;
            task.id = "grok2_fs";
            task.localPath = dir.filePath("local");
            task.remotePath = "/home/Drive";
            task.smartSync = false;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();

            SyncEngine engine(&store, &client);
            // Initial sync downloads existing.txt and uploads brandnew.txt with overwrite=false.
            QVERIFY(write(dir.filePath("local/brandnew.txt"), "NEW-FILE"));
            done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &s, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                QCOMPARE(s.uploaded, 1);
                QCOMPARE(s.downloaded, 1);
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY2(!dsm.lastUploadOverwrite, "New FileStation upload must send overwrite=false");

            // Edit existing.txt locally -> FileStation lacks revision IDs, so destructive overwrite MUST be skipped!
            QVERIFY(write(dir.filePath("local/existing.txt"), "LOCAL-UPDATE"));
            dsm.lastUploadedFile.clear();
            done = false;
            SyncSummary updSum;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &s, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                updSum = s;
                done = true;
            });
            QTRY_VERIFY(done);
            QCOMPARE(updSum.uploaded, 0);
            QCOMPARE(updSum.conflicts, 1);
            QVERIFY(dsm.lastUploadedFile.isEmpty());
            QCOMPARE(dsm.storedFiles.value("/home/Drive/existing.txt"), QByteArray("NAS-ORIGINAL"));

            // Delete existing.txt locally -> FileStation lacks revision IDs, so remote delete MUST be skipped!
            QVERIFY(QFile::remove(dir.filePath("local/existing.txt")));
            dsm.deletedPaths.clear();
            done = false;
            SyncSummary delSum;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &s, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                delSum = s;
                done = true;
            });
            QTRY_VERIFY(done);
            QCOMPARE(delSum.deletedRemote, 0);
            QCOMPARE(delSum.conflicts, 1);
            QVERIFY(dsm.deletedPaths.isEmpty());
            QVERIFY(dsm.storedFiles.contains("/home/Drive/existing.txt"));
        }

        // Grok 3: Drive async delete poll failure is treated as unknown (leaves manifest +
        // tombstone in place), and non-empty remote directories return skippedNonEmpty (kept in manifest).
        {
            QTemporaryDir dir;
            MockDsmServer dsm;
            dsm.driveApiMode = true;
            dsm.storedFiles.clear();
            dsm.storedFiles.insert("/team-folders/TeamFolder/target.txt", "payload");
            QVERIFY(dsm.start());

            SynologyClient client;
            client.configure(dsm.url(), "alex", "pw", false);
            bool done = false;
            client.connectServer({}, [&](bool ok, bool, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                done = true;
            });
            QTRY_VERIFY(done);

            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            SyncTask task;
            task.id = "grok3_del";
            task.localPath = dir.filePath("mnt");
            task.remotePath = "/team-folders/TeamFolder";
            task.smartSync = true;
            task.mountOnDemand = true;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();

            SyncEngine engine(&store, &client);
            done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                done = true;
            });
            QTRY_VERIFY(done);

            // Simulate explicit FUSE unlink of target.txt while async delete poll drops connection!
            QVERIFY(store.recordPendingDelete(task.id, "target.txt"));
            dsm.injectAsyncDeleteTaskId = QStringLiteral("async-99");
            dsm.abortTaskStatusConnection = true;

            done = false;
            bool syncOk = true;
            SyncSummary sum;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &s, const QString &) {
                syncOk = ok;
                sum = s;
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(!syncOk);
            QCOMPARE(sum.deletedRemote, 0);
            QVERIFY2(store.loadManifest(task.id).contains("target.txt"), "Manifest must retain entry on poll error");
            QVERIFY2(store.loadPendingDeletes(task.id).contains("target.txt"), "Tombstone must remain on poll error");

            // Non-empty directory delete returns skippedNonEmpty and keeps dir in manifest!
            FakeRemoteClient fakeClient;
            fakeClient.connected = true;
            fakeClient.currentHost = "https://nas.local:5001";
            fakeClient.currentUser = "alex";
            fakeClient.files.insert("/home/Drive/keepdir", {true, {}, 1700000100});
            fakeClient.files.insert("/home/Drive/keepdir/.DS_Store", {false, "ignored-child", 1700000100});

            QTemporaryDir dir2;
            SyncStore store2(dir2.filePath("cfg"), dir2.filePath("cache"));
            SyncTask task2;
            task2.id = "grok3_nonempty";
            task2.localPath = dir2.filePath("local");
            task2.remotePath = "/home/Drive";
            task2.smartSync = false;
            task2.ignorePatterns = SyncTask::defaultIgnorePatterns();

            SyncEngine engine2(&store2, &fakeClient);
            done = false;
            engine2.syncTask(task2, false, [&](bool ok, const SyncSummary &, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(QDir(dir2.filePath("local")).rmdir("keepdir"));

            done = false;
            SyncSummary dirSum;
            engine2.syncTask(task2, false, [&](bool ok, const SyncSummary &s, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                dirSum = s;
                done = true;
            });
            QTRY_VERIFY(done);
            QCOMPARE(dirSum.deletedRemote, 0);
            QVERIFY(fakeClient.files.contains("/home/Drive/keepdir"));
            QVERIFY2(store2.loadManifest(task2.id).contains("keepdir"),
                     "Non-empty remote directory must remain in manifest when not deleted");
        }

        // Grok 4: System-trusted intercepting CA cert MUST still be blocked BEFORE Qt sends
        // the login POST / password when verifyTls == false and pin is absent or mismatched!
        if (!QStandardPaths::findExecutable("openssl").isEmpty()) {
            QTemporaryDir dir;
            const QString caKey = dir.filePath("ca.key");
            const QString caCertPath = dir.filePath("ca.crt");
            const QString leafKey = dir.filePath("leaf.key");
            const QString leafCsr = dir.filePath("leaf.csr");
            const QString leafCertPath = dir.filePath("leaf.crt");
            const QString extPath = dir.filePath("ext.cnf");
            QVERIFY(write(extPath, "subjectAltName=IP:127.0.0.1\nbasicConstraints=CA:FALSE\n"));

            auto runOpenssl = [&](const QStringList &args) {
                QProcess p;
                p.start("openssl", args);
                return p.waitForFinished(15000) && p.exitCode() == 0;
            };
            QVERIFY(runOpenssl({"req", "-x509", "-newkey", "rsa:2048", "-nodes",
                                "-keyout", caKey, "-out", caCertPath, "-days", "1",
                                "-subj", "/CN=TestInterceptingCA"}));
            QVERIFY(runOpenssl({"req", "-newkey", "rsa:2048", "-nodes",
                                "-keyout", leafKey, "-out", leafCsr,
                                "-subj", "/CN=127.0.0.1"}));
            QVERIFY(runOpenssl({"x509", "-req", "-in", leafCsr, "-CA", caCertPath, "-CAkey", caKey,
                                "-CAcreateserial", "-out", leafCertPath, "-days", "1", "-extfile", extPath}));

            QFile caFile(caCertPath);
            QVERIFY(caFile.open(QIODevice::ReadOnly));
            const QSslCertificate caCert(&caFile, QSsl::Pem);
            QVERIFY(!caCert.isNull());

            // Temporarily install the intercepting CA into Qt's default trust store!
            const QSslConfiguration origDefault = QSslConfiguration::defaultConfiguration();
            struct RestoreDefaultSsl {
                QSslConfiguration orig;
                ~RestoreDefaultSsl() { QSslConfiguration::setDefaultConfiguration(orig); }
            } restoreGuard{origDefault};
            QSslConfiguration poisoned = origDefault;
            QList<QSslCertificate> cas = poisoned.caCertificates();
            cas.append(caCert);
            poisoned.setCaCertificates(cas);
            QSslConfiguration::setDefaultConfiguration(poisoned);

            MockTlsDsmServer tlsServer;
            QVERIFY(tlsServer.loadCert(leafCertPath, leafKey));
            tlsServer.extraChain = {caCert};
            QVERIFY(tlsServer.listen(QHostAddress::LocalHost, 0));

            // 4a. Unpinned (verifyTls=false, empty pin): MUST abort handshake with ZERO bytes received!
            SynologyClient client;
            client.configure(tlsServer.url(), "alex", "ULTRA-SECRET-PW", false);
            bool done = false;
            bool ok = true;
            client.connectServer({}, [&](bool res, bool, const QString &) {
                ok = res;
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(!ok);
            QVERIFY(!tlsServer.sawLoginRequest);
            QVERIFY2(tlsServer.receivedPlaintext.isEmpty(),
                     "Unpinned trusted-CA connection leaked HTTP bytes before pin confirmation");
            QCOMPARE(client.pendingCertSha256(), tlsServer.certSha256());

            // 4b. Mismatched pin against trusted CA: MUST abort handshake with ZERO bytes received!
            client.configure(tlsServer.url(), "alex", "ULTRA-SECRET-PW", false, QString(64, QLatin1Char('0')));
            done = false;
            ok = true;
            client.connectServer({}, [&](bool res, bool, const QString &) {
                ok = res;
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(!ok);
            QVERIFY(!tlsServer.sawLoginRequest);
            QVERIFY2(tlsServer.receivedPlaintext.isEmpty(),
                     "Mismatched-pin trusted-CA connection leaked HTTP bytes/password before abort");

            // 4c. Matching pin succeeds!
            client.configure(tlsServer.url(), "alex", "ULTRA-SECRET-PW", false, tlsServer.certSha256());
            done = false;
            ok = false;
            client.connectServer({}, [&](bool res, bool, const QString &err) {
                QVERIFY2(res, qPrintable(err));
                ok = res;
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(ok);
            QVERIFY(tlsServer.sawLoginRequest);
        }

        // Smaller note 1: normalizeRemotePath preserves literal backslashes instead of collapsing to '/'.
        {
            QCOMPARE(normalizeRemotePath(QStringLiteral("/home/Drive/a\\b")), QStringLiteral("/home/Drive/a\\b"));
            QVERIFY(normalizeRemotePath(QStringLiteral("/home/Drive/a\\b"))
                    != normalizeRemotePath(QStringLiteral("/home/Drive/a/b")));
        }

        // Smaller note 2: checkMassDeleteBreaker catches full/majority wipes on 2- and 3-file folders.
        {
            SyncManifest base2;
            base2.insert("a.txt", SyncEntry{QStringLiteral("a.txt")});
            base2.insert("b.txt", SyncEntry{QStringLiteral("b.txt")});
            QList<SyncAction> del2{
                {SyncAction::Kind::DeleteRemote, QStringLiteral("a.txt"), false, 1, 0, 0, HydrationState::Hydrated},
                {SyncAction::Kind::DeleteRemote, QStringLiteral("b.txt"), false, 1, 0, 0, HydrationState::Hydrated},
            };
            QVERIFY(SyncEngine::checkMassDeleteBreaker(base2, del2, 10));

            SyncManifest base3 = base2;
            base3.insert("c.txt", SyncEntry{QStringLiteral("c.txt")});
            QVERIFY(SyncEngine::checkMassDeleteBreaker(base3, del2, 10)); // 2/3 = 67% > 25% trips!
        }

        // Grok followup 1: A Drive file_id alone (without hash, version_id, or sync_id)
        // must NOT authorize DeleteRemote, because file_id does not change when bytes change.
        {
            QTemporaryDir dir;
            MockDsmServer dsm;
            dsm.driveApiMode = true;
            dsm.omitDriveRevisionIds = true; // Only file_id + size + modified_time, NO hash/version/sync_id!
            dsm.storedFiles.clear();
            dsm.storedFiles.insert("/team-folders/TeamFolder/fidonly.txt", "AAAA");
            QVERIFY(dsm.start());

            SynologyClient client;
            client.configure(dsm.url(), "alex", "pw", false);
            bool done = false;
            client.connectServer({}, [&](bool ok, bool, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                done = true;
            });
            QTRY_VERIFY(done);

            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            SyncTask task;
            task.id = "grok_fid_only";
            task.localPath = dir.filePath("local");
            task.remotePath = "/team-folders/TeamFolder";
            task.smartSync = false;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();

            SyncEngine engine(&store, &client);
            done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(!store.loadManifest(task.id).value("fidonly.txt").remoteFileId.isEmpty());
            QVERIFY(store.loadManifest(task.id).value("fidonly.txt").remoteHash.isEmpty());

            // Delete locally while NAS only exposes file_id (no hash/version/sync_id) -> MUST refuse DeleteRemote!
            QVERIFY(QFile::remove(dir.filePath("local/fidonly.txt")));
            done = false;
            SyncSummary delSum;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &s, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                delSum = s;
                done = true;
            });
            QTRY_VERIFY(done);
            QCOMPARE(delSum.deletedRemote, 0);
            QCOMPARE(delSum.conflicts, 1);
            QVERIFY(dsm.storedFiles.contains("/team-folders/TeamFolder/fidonly.txt"));

            // Once server supplies a real content hash, DeleteRemote proceeds cleanly.
            dsm.omitDriveRevisionIds = false;
            done = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &s, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                QCOMPARE(s.deletedRemote, 1);
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(!dsm.storedFiles.contains("/team-folders/TeamFolder/fidonly.txt"));
        }

        // Grok followup 2: Path-based FUSE truncate(2) counts as an active writer and
        // blocks concurrent unlink() with EBUSY so the shortened file is never lost.
        if (SmartMount::isAvailable()) {
            QTemporaryDir dir;
            SyncStore store(dir.filePath("cfg"), dir.filePath("cache"));
            FakeRemoteClient client;
            client.connected = true;
            client.currentHost = "https://nas.local:5001";
            client.currentUser = "alex";
            client.files.insert("/home/Drive/shrink.txt", {false, "0123456789", 1700000100});

            SyncTask task;
            task.id = "grok_trunc_writer";
            task.name = "GrokTrunc";
            task.localPath = dir.filePath("mnt");
            task.remotePath = "/home/Drive";
            task.smartSync = true;
            task.mountOnDemand = true;
            task.ignorePatterns = SyncTask::defaultIgnorePatterns();

            SyncEngine engine(&store, &client);
            bool syncDone = false;
            engine.syncTask(task, false, [&](bool ok, const SyncSummary &, const QString &err) {
                QVERIFY2(ok, qPrintable(err));
                syncDone = true;
            });
            QTRY_VERIFY(syncDone);

            SmartMount mount(&store, &engine);
            engine.setActiveWriterChecker([&mount](const QString &tid, const QString &rel) {
                return mount.hasActiveWriter(tid, rel);
            });
            QString mountErr;
            QVERIFY2(mount.mountTask(task, &mountErr), qPrintable(mountErr));

            // Pause the hydration triggered by path-based truncate(2) so we can
            // deterministically inspect activeWriters and race offloadFile right
            // inside omadrive_truncate!
            client.holdNextDownload = true;
            std::atomic<bool> truncDone{false};
            int truncRc = 0;
            const QString mnt = task.localPath;
            std::thread truncThread([&]() {
                const QByteArray p = (mnt + "/shrink.txt").toUtf8();
                truncRc = ::truncate(p.constData(), 4);
                truncDone = true;
            });
            struct ThreadGuard {
                FakeRemoteClient *c;
                std::thread *t;
                ~ThreadGuard() {
                    if (c)
                        c->releaseHeldDownload();
                    if (t && t->joinable())
                        t->join();
                }
            } truncGuard{&client, &truncThread};

            QTRY_VERIFY_WITH_TIMEOUT(client.heldDownload != nullptr, 10000);
            QVERIFY2(mount.hasActiveWriter(task.id, "shrink.txt"),
                     "Path-based truncate must register an active writer");

            // Offload during path-based truncate MUST be refused while active writer is held!
            QString offloadErr;
            QVERIFY(!engine.offloadFile(task, "shrink.txt", &offloadErr));

            // Release hydration -> path-based truncate finishes and leaves "0123" intact!
            client.releaseHeldDownload();
            QTRY_VERIFY_WITH_TIMEOUT(truncDone.load(), 10000);
            truncThread.join();
            QCOMPARE(truncRc, 0);
            QTRY_VERIFY(!mount.hasActiveWriter(task.id, "shrink.txt"));

            mount.unmountTask(task.id);
            QVERIFY(store.loadPendingDeletes(task.id).isEmpty());
            QFile sf(store.cacheDirForTask(task.id) + "/shrink.txt");
            QVERIFY(sf.open(QIODevice::ReadOnly));
            QCOMPARE(sf.readAll(), QByteArray("0123"));
        }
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
