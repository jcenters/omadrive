#include "synologyclient.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHttpMultiPart>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkCookieJar>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QUrlQuery>
#include <sys/stat.h>
#include <unistd.h>

#include "syncstore.h"

namespace {

QString parentRemotePath(const QString &remotePath) {
    const QString norm = normalizeRemotePath(remotePath);
    const int slash = norm.lastIndexOf(QLatin1Char('/'));
    if (slash <= 0)
        return QStringLiteral("/");
    return norm.left(slash);
}

QString baseRemoteName(const QString &remotePath) {
    const QString norm = normalizeRemotePath(remotePath);
    const int slash = norm.lastIndexOf(QLatin1Char('/'));
    return slash >= 0 ? norm.mid(slash + 1) : norm;
}

RemoteItem parseFileObject(const QJsonObject &obj) {
    RemoteItem item;
    item.name = obj.value(QStringLiteral("name")).toString();
    item.path = normalizeRemotePath(obj.value(QStringLiteral("path")).toString());
    item.isDir = obj.value(QStringLiteral("isdir")).toBool(false);
    const QJsonObject additional = obj.value(QStringLiteral("additional")).toObject();
    item.size = additional.value(QStringLiteral("size")).toInteger(0);
    const QJsonObject timeObj = additional.value(QStringLiteral("time")).toObject();
    item.mtime = timeObj.value(QStringLiteral("mtime")).toInteger(0);
    return item;
}

QString certSha256(const QSslCertificate &cert) {
    if (cert.isNull())
        return {};
    return QString::fromLatin1(cert.digest(QCryptographicHash::Sha256).toHex()).toLower();
}

} // namespace

SynologyClient::SynologyClient(QObject *parent) : RemoteClient(parent) {}

QString SynologyClient::normalizeHost(const QString &host) {
    QString clean = host.trimmed();
    if (clean.isEmpty())
        return {};
    // Reject backslashes, whitespace, control characters, and userinfo '@'.
    for (const QChar c : clean) {
        if (c.isSpace() || c < QChar(0x20) || c == QLatin1Char('\\') || c == QLatin1Char('@'))
            return {};
    }
    if (!clean.contains(QLatin1String("://")))
        clean.prepend(QStringLiteral("https://"));

    const QUrl parsed(clean, QUrl::StrictMode);
    if (!parsed.isValid())
        return {};
    const QString scheme = parsed.scheme().toLower();
    if (scheme != QLatin1String("https") && scheme != QLatin1String("http"))
        return {};
    if (!parsed.userInfo().isEmpty() || parsed.hasQuery() || parsed.hasFragment())
        return {};
    const QString path = parsed.path();
    if (!path.isEmpty() && path != QLatin1String("/"))
        return {};

    const QString h = parsed.host(QUrl::FullyEncoded).toLower();
    if (h.isEmpty())
        return {};

    // Rebuild a strict canonical origin so deceptive inputs can never survive.
    const QString hostPart = h.contains(QLatin1Char(':')) ? (QLatin1Char('[') + h + QLatin1Char(']')) : h;
    const int port = parsed.port(-1);
    if (port > 0)
        return QStringLiteral("%1://%2:%3").arg(scheme, hostPart).arg(port);
    return QStringLiteral("%1://%2").arg(scheme, hostPart);
}

QString SynologyClient::describeErrorCode(int code, bool isAuth) {
    if (isAuth) {
        switch (code) {
        case 400:
            return tr("Invalid username or password.");
        case 401:
            return tr("This DSM account is disabled.");
        case 402:
            return tr("Permission denied on the NAS.");
        case 403:
            return tr("Two-factor authentication code required.");
        case 404:
            return tr("Invalid two-factor authentication code.");
        case 406:
            return tr("Two-factor authentication is enforced for this account.");
        case 407:
            return tr("This client IP is blocked by DSM auto-block.");
        default:
            break;
        }
    }
    switch (code) {
    case 101:
        return tr("Invalid Synology API parameter.");
    case 102:
        return tr("The requested Synology API does not exist.");
    case 105:
        return tr("Your DSM account lacks permission for this folder.");
    case 106:
    case 107:
    case 119:
        return tr("Your DSM session expired.");
    case 408:
        return tr("The remote path does not exist on the NAS.");
    default:
        return tr("Synology DSM returned error %1.").arg(code);
    }
}

void SynologyClient::configure(const QString &host, const QString &username, const QString &password,
                               bool verifyTls, const QString &pinnedCertSha256) {
    const QString normalized = normalizeHost(host);
    if (normalized != m_baseUrl || username.trimmed() != m_username) {
        m_sid.clear();
        m_synoToken.clear();
        m_apis.clear();
        m_nam.setCookieJar(new QNetworkCookieJar(&m_nam));
    }
    m_baseUrl = normalized;
    m_username = username.trimmed();
    m_password = password;
    m_verifyTls = verifyTls;
    m_pinnedCertSha256 = pinnedCertSha256.trimmed().toLower();
    m_pendingCertSha256.clear();
    m_tlsPinMismatch = false;
    m_tlsPinConfirmationRequired = false;
}

bool SynologyClient::isValidApiPath(const QString &path) {
    if (path.isEmpty() || path.startsWith(QLatin1Char('/')) || path.contains(QLatin1String(".."))
        || path.contains(QLatin1String("://")) || path.contains(QLatin1Char('\\')) || path.contains(QLatin1Char('@'))) {
        return false;
    }
    static const QRegularExpression allowed(QStringLiteral("^[A-Za-z0-9._/-]+$"));
    return allowed.match(path).hasMatch();
}

QString SynologyClient::sanitizeHeaderFilename(const QString &name) {
    QString clean = name;
    clean.remove(QLatin1Char('\r'));
    clean.remove(QLatin1Char('\n'));
    clean.remove(QChar('\0'));
    clean.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
    clean.replace(QLatin1Char('"'), QStringLiteral("\\\""));
    return clean;
}

bool SynologyClient::matchesPinnedFingerprint(const QString &expectedSha256, const QString &actualSha256) {
    const QString exp = expectedSha256.trimmed().toLower();
    const QString act = actualSha256.trimmed().toLower();
    return !exp.isEmpty() && exp == act;
}

bool SynologyClient::isAllowedPinnedSslError(QSslError::SslError error) {
    switch (error) {
    case QSslError::SelfSignedCertificate:
    case QSslError::SelfSignedCertificateInChain:
    case QSslError::UnableToGetLocalIssuerCertificate:
    case QSslError::UnableToVerifyFirstCertificate:
    case QSslError::CertificateUntrusted:
    case QSslError::HostNameMismatch:
        return true;
    default:
        return false;
    }
}

QString SynologyClient::formatFingerprint(const QString &sha256Hex) {
    const QString upper = sha256Hex.trimmed().toUpper();
    QStringList pairs;
    for (int i = 0; i < upper.size(); i += 2)
        pairs.append(upper.mid(i, 2));
    return pairs.join(QLatin1Char(':'));
}

void SynologyClient::clearSensitiveAuth() {
    m_sid.clear();
    m_synoToken.clear();
    m_password.fill(QChar('\0'));
    m_password.clear();
    m_nam.setCookieJar(new QNetworkCookieJar(&m_nam));
}

QUrl SynologyClient::apiUrl(const QString &apiName, const QString &fallbackPath,
                            const QList<QPair<QString, QString>> &params) const {
    const QString cgi = m_apis.contains(apiName) ? m_apis.value(apiName).path : fallbackPath;
    QUrl url(m_baseUrl + QStringLiteral("/webapi/") + cgi);
    QUrlQuery query;
    for (const auto &pair : params)
        query.addQueryItem(pair.first, pair.second);
    url.setQuery(query);
    return url;
}

int SynologyClient::apiVersion(const QString &apiName, int preferredMax) const {
    if (!m_apis.contains(apiName))
        return preferredMax;
    return qBound(1, m_apis.value(apiName).maxVersion, preferredMax);
}

QNetworkRequest SynologyClient::makeRequest(const QUrl &url) const {
    QNetworkRequest req(url);
    req.setTransferTimeout(60000);
    // Never follow HTTP redirects silently, or cookies/tokens/credentials could
    // be forwarded to an untrusted host.
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    // Send DSM session ID via Cookie header instead of URL query string so it
    // never appears in proxy access logs or error messages.
    if (!m_sid.isEmpty())
        req.setRawHeader("Cookie", QByteArray("id=") + m_sid.toUtf8());
    if (!m_synoToken.isEmpty())
        req.setRawHeader("X-SYNO-TOKEN", m_synoToken.toUtf8());
    return req;
}

void SynologyClient::attachTlsPolicy(QNetworkReply *reply) {
    // Enforce any saved certificate pin on EVERY completed TLS handshake, even
    // when the presented certificate chains to a publicly trusted CA (where Qt
    // does not emit sslErrors).
    connect(reply, &QNetworkReply::encrypted, this, [this, reply]() {
        if (m_verifyTls || m_pinnedCertSha256.isEmpty())
            return;
        const QString sha256 = certSha256(reply->sslConfiguration().peerCertificate());
        if (!matchesPinnedFingerprint(m_pinnedCertSha256, sha256)) {
            m_tlsPinMismatch = true;
            reply->abort();
        }
    });

    if (m_verifyTls)
        return;

    connect(reply, &QNetworkReply::sslErrors, this, [this, reply](const QList<QSslError> &errors) {
        const QSslCertificate cert = reply->sslConfiguration().peerCertificate();
        const QString sha256 = certSha256(cert);
        if (sha256.isEmpty())
            return;

        // Only allow the expected self-signed / untrusted-CA / hostname errors;
        // never bypass revoked, expired, or cryptographically broken certs.
        for (const QSslError &err : errors) {
            if (!isAllowedPinnedSslError(err.error()))
                return;
        }

        if (m_pinnedCertSha256.isEmpty()) {
            // Do not silently trust on first connect: capture the fingerprint
            // and abort before credentials are ever transmitted so the user can
            // explicitly verify and approve it.
            m_pendingCertSha256 = sha256;
            m_tlsPinConfirmationRequired = true;
            reply->abort();
            return;
        }

        if (matchesPinnedFingerprint(m_pinnedCertSha256, sha256)) {
            reply->ignoreSslErrors(errors);
        } else {
            m_tlsPinMismatch = true;
            reply->abort();
        }
    });
}

QString SynologyClient::formatNetworkError(QNetworkReply *reply) const {
    if (m_tlsPinConfirmationRequired && !m_pendingCertSha256.isEmpty())
        return tr("Confirm the NAS TLS certificate fingerprint before connecting.");
    if (m_tlsPinMismatch)
        return tr("The NAS TLS certificate fingerprint changed. Connection refused for your safety.");
    return reply->errorString();
}

void SynologyClient::connectServer(const QString &otpCode,
                                   std::function<void(bool ok, bool otpRequired, const QString &error)> callback) {
    m_tlsPinMismatch = false;
    m_tlsPinConfirmationRequired = false;
    m_pendingCertSha256.clear();
    if (m_baseUrl.isEmpty() || m_username.isEmpty() || m_password.isEmpty()) {
        if (callback)
            callback(false, false, tr("Enter a valid NAS address, username, and password."));
        return;
    }

    discoverApis([this, otpCode, callback](bool ok, const QString &error) {
        if (!ok) {
            if (callback)
                callback(false, false, error);
            return;
        }
        performLogin(otpCode, callback);
    });
}

void SynologyClient::discoverApis(std::function<void(bool ok, const QString &error)> callback) {
    QUrl url(m_baseUrl + QStringLiteral("/webapi/query.cgi"));
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("api"), QStringLiteral("SYNO.API.Info"));
    q.addQueryItem(QStringLiteral("version"), QStringLiteral("1"));
    q.addQueryItem(QStringLiteral("method"), QStringLiteral("query"));
    q.addQueryItem(QStringLiteral("query"),
                   QStringLiteral("SYNO.API.Auth,SYNO.FileStation.List,SYNO.FileStation.Upload,"
                                  "SYNO.FileStation.Download,SYNO.FileStation.CreateFolder,SYNO.FileStation.Delete"));
    url.setQuery(q);

    QNetworkReply *reply = m_nam.get(makeRequest(url));
    attachTlsPolicy(reply);
    connect(reply, &QNetworkReply::finished, this, [this, reply, callback]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (callback)
                callback(false, m_tlsPinConfirmationRequired ? formatNetworkError(reply)
                                                             : tr("Could not reach NAS: %1").arg(formatNetworkError(reply)));
            return;
        }

        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        if (!root.value(QStringLiteral("success")).toBool()) {
            const int code = root.value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt();
            if (callback)
                callback(false, describeErrorCode(code, false));
            return;
        }

        m_apis.clear();
        const QJsonObject data = root.value(QStringLiteral("data")).toObject();
        for (auto it = data.begin(); it != data.end(); ++it) {
            const QJsonObject infoObj = it.value().toObject();
            ApiInfo info;
            info.path = infoObj.value(QStringLiteral("path")).toString();
            info.maxVersion = infoObj.value(QStringLiteral("maxVersion")).toInt(1);
            if (isValidApiPath(info.path))
                m_apis.insert(it.key(), info);
        }
        if (callback)
            callback(true, {});
    });
}

void SynologyClient::performLogin(const QString &otpCode,
                                  std::function<void(bool ok, bool otpRequired, const QString &error)> callback) {
    m_sid.clear();
    m_synoToken.clear();

    const QString authPath = m_apis.contains(QStringLiteral("SYNO.API.Auth"))
        ? m_apis.value(QStringLiteral("SYNO.API.Auth")).path
        : QStringLiteral("auth.cgi");
    const int ver = apiVersion(QStringLiteral("SYNO.API.Auth"), 6);

    QUrl url(m_baseUrl + QStringLiteral("/webapi/") + authPath);
    QUrlQuery body;
    body.addQueryItem(QStringLiteral("api"), QStringLiteral("SYNO.API.Auth"));
    body.addQueryItem(QStringLiteral("version"), QString::number(ver));
    body.addQueryItem(QStringLiteral("method"), QStringLiteral("login"));
    body.addQueryItem(QStringLiteral("account"), m_username);
    body.addQueryItem(QStringLiteral("passwd"), m_password);
    body.addQueryItem(QStringLiteral("session"), QStringLiteral("FileStation"));
    body.addQueryItem(QStringLiteral("format"), QStringLiteral("sid"));
    body.addQueryItem(QStringLiteral("enable_syno_token"), QStringLiteral("yes"));
    if (!otpCode.trimmed().isEmpty())
        body.addQueryItem(QStringLiteral("otp_code"), otpCode.trimmed());

    QNetworkRequest req(url);
    req.setTransferTimeout(30000);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/x-www-form-urlencoded"));

    QByteArray encoded = body.toString(QUrl::FullyEncoded).toUtf8();
    QNetworkReply *reply = m_nam.post(req, encoded);
    encoded.fill('\0');
    attachTlsPolicy(reply);
    connect(reply, &QNetworkReply::finished, this, [this, reply, callback]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (callback)
                callback(false, false, m_tlsPinConfirmationRequired ? formatNetworkError(reply)
                                                                    : tr("Login request failed: %1").arg(formatNetworkError(reply)));
            return;
        }

        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        if (!root.value(QStringLiteral("success")).toBool()) {
            const int code = root.value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt();
            const bool needOtp = (code == 403 || code == 406);
            if (callback)
                callback(false, needOtp, describeErrorCode(code, true));
            return;
        }

        const QJsonObject data = root.value(QStringLiteral("data")).toObject();
        m_sid = data.value(QStringLiteral("sid")).toString();
        m_synoToken = data.value(QStringLiteral("synotoken")).toString();
        if (m_sid.isEmpty()) {
            if (callback)
                callback(false, false, tr("DSM did not return a session token."));
            return;
        }
        if (callback)
            callback(true, false, {});
    });
}

void SynologyClient::disconnectServer(std::function<void()> callback) {
    if (m_sid.isEmpty()) {
        clearSensitiveAuth();
        if (callback)
            callback();
        return;
    }

    const QUrl url = apiUrl(QStringLiteral("SYNO.API.Auth"), QStringLiteral("auth.cgi"), {
        {QStringLiteral("api"), QStringLiteral("SYNO.API.Auth")},
        {QStringLiteral("version"), QString::number(apiVersion(QStringLiteral("SYNO.API.Auth"), 6))},
        {QStringLiteral("method"), QStringLiteral("logout")},
        {QStringLiteral("session"), QStringLiteral("FileStation")},
    });

    QNetworkRequest req = makeRequest(url);
    clearSensitiveAuth();
    QNetworkReply *reply = m_nam.get(req);
    attachTlsPolicy(reply);
    connect(reply, &QNetworkReply::finished, this, [this, reply, callback]() {
        reply->deleteLater();
        m_nam.setCookieJar(new QNetworkCookieJar(&m_nam));
        if (callback)
            callback();
    });
}

void SynologyClient::listShares(std::function<void(bool ok, const QList<RemoteItem> &items, const QString &error)> callback) {
    const QUrl url = apiUrl(QStringLiteral("SYNO.FileStation.List"), QStringLiteral("entry.cgi"), {
        {QStringLiteral("api"), QStringLiteral("SYNO.FileStation.List")},
        {QStringLiteral("version"), QString::number(apiVersion(QStringLiteral("SYNO.FileStation.List"), 2))},
        {QStringLiteral("method"), QStringLiteral("list_share")},
        {QStringLiteral("additional"), QStringLiteral("[\"real_path\",\"size\",\"time\"]")},
    });

    QNetworkReply *reply = m_nam.get(makeRequest(url));
    attachTlsPolicy(reply);
    connect(reply, &QNetworkReply::finished, this, [this, reply, callback]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (callback)
                callback(false, {}, formatNetworkError(reply));
            return;
        }

        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        if (!root.value(QStringLiteral("success")).toBool()) {
            const int code = root.value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt();
            if (callback)
                callback(false, {}, describeErrorCode(code, false));
            return;
        }

        QList<RemoteItem> items;
        const QJsonArray shares = root.value(QStringLiteral("data")).toObject().value(QStringLiteral("shares")).toArray();
        for (const QJsonValue &val : shares) {
            RemoteItem item = parseFileObject(val.toObject());
            item.isDir = true;
            items.append(item);
        }
        if (callback)
            callback(true, items, {});
    });
}

void SynologyClient::listFolder(const QString &remotePath,
                                std::function<void(bool ok, const QList<RemoteItem> &items, const QString &error)> callback) {
    const QString norm = normalizeRemotePath(remotePath);
    if (norm == QLatin1String("/")) {
        listShares(callback);
        return;
    }
    listFolderPage(norm, 0, {}, false, callback);
}

void SynologyClient::listFolderPage(const QString &remotePath, int offset, QList<RemoteItem> accumulated, bool retried,
                                    std::function<void(bool ok, const QList<RemoteItem> &items, const QString &error)> callback) {
    const QUrl url = apiUrl(QStringLiteral("SYNO.FileStation.List"), QStringLiteral("entry.cgi"), {
        {QStringLiteral("api"), QStringLiteral("SYNO.FileStation.List")},
        {QStringLiteral("version"), QString::number(apiVersion(QStringLiteral("SYNO.FileStation.List"), 2))},
        {QStringLiteral("method"), QStringLiteral("list")},
        {QStringLiteral("folder_path"), remotePath},
        {QStringLiteral("offset"), QString::number(offset)},
        {QStringLiteral("limit"), QStringLiteral("500")},
        {QStringLiteral("additional"), QStringLiteral("[\"size\",\"time\"]")},
    });

    QNetworkReply *reply = m_nam.get(makeRequest(url));
    attachTlsPolicy(reply);
    connect(reply, &QNetworkReply::finished, this, [this, reply, remotePath, offset, accumulated, retried, callback]() mutable {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (callback)
                callback(false, {}, formatNetworkError(reply));
            return;
        }

        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        if (!root.value(QStringLiteral("success")).toBool()) {
            const int code = root.value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt();
            if (code == 119 && !retried && !m_password.isEmpty()) {
                performLogin({}, [this, remotePath, offset, accumulated, callback](bool ok, bool, const QString &err) {
                    if (!ok) {
                        if (callback)
                            callback(false, {}, err);
                        return;
                    }
                    listFolderPage(remotePath, offset, accumulated, true, callback);
                });
                return;
            }
            if (callback)
                callback(false, {}, describeErrorCode(code, false));
            return;
        }

        const QJsonObject data = root.value(QStringLiteral("data")).toObject();
        const QJsonArray files = data.value(QStringLiteral("files")).toArray();
        const int total = data.value(QStringLiteral("total")).toInt(static_cast<int>(files.size()));
        for (const QJsonValue &v : files)
            accumulated.append(parseFileObject(v.toObject()));

        if (offset + files.size() < total) {
            if (files.isEmpty()) {
                // Never treat a truncated listing as a complete snapshot, or
                // missing files could be interpreted as deletions.
                if (callback)
                    callback(false, {}, tr("Incomplete folder listing returned by NAS."));
                return;
            }
            listFolderPage(remotePath, offset + static_cast<int>(files.size()), accumulated, retried, callback);
            return;
        }

        if (callback)
            callback(true, accumulated, {});
    });
}

void SynologyClient::listTree(const QString &remotePath, const QStringList &ignorePatterns,
                              std::function<void(bool ok, const SyncManifest &manifest, const QString &error)> callback) {
    const QString root = normalizeRemotePath(remotePath);
    listTreeStep(root, ignorePatterns, {root}, {root}, {}, callback);
}

void SynologyClient::listTreeStep(const QString &rootRemote, const QStringList &ignorePatterns, QStringList pendingDirs,
                                  QSet<QString> visitedDirs, SyncManifest accumulated,
                                  std::function<void(bool ok, const SyncManifest &manifest, const QString &error)> callback) {
    constexpr int kMaxTreeEntries = 100000;
    constexpr int kMaxTreeDepth = 64;

    if (pendingDirs.isEmpty()) {
        if (callback)
            callback(true, accumulated, {});
        return;
    }

    const QString current = pendingDirs.takeFirst();
    listFolder(current, [this, rootRemote, ignorePatterns, pendingDirs, visitedDirs, accumulated, callback](
                            bool ok, const QList<RemoteItem> &items, const QString &error) mutable {
        if (!ok) {
            if (callback)
                callback(false, {}, error);
            return;
        }

        const QString prefix = rootRemote == QLatin1String("/") ? QStringLiteral("/") : rootRemote + QLatin1Char('/');
        for (const RemoteItem &item : items) {
            if (accumulated.size() >= kMaxTreeEntries) {
                if (callback)
                    callback(false, {}, tr("Remote folder exceeds safety limit; aborting sync to prevent incomplete state."));
                return;
            }
            if (!item.path.startsWith(prefix))
                continue;
            const QString rel = item.path.mid(prefix.size());
            if (!SyncStore::isSafeRelativePath(rel) || SyncStore::isIgnored(rel, ignorePatterns))
                continue;
            if (rel.count(QLatin1Char('/')) >= kMaxTreeDepth) {
                if (callback)
                    callback(false, {}, tr("Remote folder exceeds safety limit; aborting sync to prevent incomplete state."));
                return;
            }

            SyncEntry entry;
            entry.relativePath = rel;
            entry.isDir = item.isDir;
            entry.size = item.isDir ? 0 : item.size;
            entry.remoteMtime = item.mtime;
            entry.state = HydrationState::Online;
            accumulated.insert(rel, entry);

            if (item.isDir && !visitedDirs.contains(item.path)) {
                visitedDirs.insert(item.path);
                pendingDirs.append(item.path);
            }
        }

        listTreeStep(rootRemote, ignorePatterns, pendingDirs, visitedDirs, accumulated, callback);
    });
}

void SynologyClient::createFolder(const QString &remotePath, std::function<void(bool ok, const QString &error)> callback) {
    const QString norm = normalizeRemotePath(remotePath);
    const QString parent = parentRemotePath(norm);
    const QString name = baseRemoteName(norm);

    const QUrl url = apiUrl(QStringLiteral("SYNO.FileStation.CreateFolder"), QStringLiteral("entry.cgi"), {
        {QStringLiteral("api"), QStringLiteral("SYNO.FileStation.CreateFolder")},
        {QStringLiteral("version"), QString::number(apiVersion(QStringLiteral("SYNO.FileStation.CreateFolder"), 2))},
        {QStringLiteral("method"), QStringLiteral("create")},
        {QStringLiteral("folder_path"), parent},
        {QStringLiteral("name"), name},
        {QStringLiteral("force_parent"), QStringLiteral("true")},
    });

    QNetworkReply *reply = m_nam.get(makeRequest(url));
    attachTlsPolicy(reply);
    connect(reply, &QNetworkReply::finished, this, [this, reply, callback]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (callback)
                callback(false, formatNetworkError(reply));
            return;
        }
        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        if (!root.value(QStringLiteral("success")).toBool()) {
            const int code = root.value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt();
            if (code == 1100 || code == 1101) {
                if (callback)
                    callback(true, {});
                return;
            }
            if (callback)
                callback(false, describeErrorCode(code, false));
            return;
        }
        if (callback)
            callback(true, {});
    });
}

void SynologyClient::uploadFile(const QString &localRootPath, const QString &relativePath, const QString &remotePath,
                                qint64 localMtimeSecs, std::function<void(const UploadResult &result)> callback) {
    QString openErr;
    const int fd = SyncStore::openContainedReadOnly(localRootPath, relativePath, &openErr);
    if (fd < 0) {
        if (callback)
            callback({false, 0, 0, {}, tr("Could not open local file: %1").arg(openErr)});
        return;
    }

    // Hash the exact file descriptor we are about to upload, then rewind so
    // the uploaded bytes and recorded SHA-256 digest come from the same inode.
    auto *file = new QFile();
    if (!file->open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
        ::close(fd);
        const QString err = file->errorString();
        delete file;
        if (callback)
            callback({false, 0, 0, {}, tr("Could not open local file: %1").arg(err)});
        return;
    }

    QCryptographicHash hasher(QCryptographicHash::Sha256);
    qint64 exactSize = 0;
    while (!file->atEnd()) {
        const QByteArray chunk = file->read(64 * 1024);
        hasher.addData(chunk);
        exactSize += chunk.size();
    }
    const QString exactSha = QString::fromLatin1(hasher.result().toHex()).toLower();
    if (!file->seek(0)) {
        delete file;
        if (callback)
            callback({false, 0, 0, {}, tr("Could not rewind local file for upload.")});
        return;
    }

    const QString norm = normalizeRemotePath(remotePath);
    const QString destDir = parentRemotePath(norm);
    const QString fileName = baseRemoteName(norm);

    auto *multiPart = new QHttpMultiPart(QHttpMultiPart::FormDataType);
    auto addField = [multiPart](const QString &name, const QString &value) {
        QHttpPart part;
        part.setHeader(QNetworkRequest::ContentDispositionHeader,
                       QStringLiteral("form-data; name=\"%1\"").arg(name));
        part.setBody(value.toUtf8());
        multiPart->append(part);
    };

    const int ver = apiVersion(QStringLiteral("SYNO.FileStation.Upload"), 2);
    addField(QStringLiteral("api"), QStringLiteral("SYNO.FileStation.Upload"));
    addField(QStringLiteral("version"), QString::number(ver));
    addField(QStringLiteral("method"), QStringLiteral("upload"));
    addField(QStringLiteral("path"), destDir);
    addField(QStringLiteral("create_parents"), QStringLiteral("true"));
    addField(QStringLiteral("overwrite"), QStringLiteral("true"));
    if (localMtimeSecs > 0)
        addField(QStringLiteral("mtime"), QString::number(localMtimeSecs * 1000));

    // File part must come last per Synology FileStation Upload specification.
    QHttpPart filePart;
    filePart.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/octet-stream"));
    filePart.setHeader(QNetworkRequest::ContentDispositionHeader,
                       QStringLiteral("form-data; name=\"file\"; filename=\"%1\"").arg(sanitizeHeaderFilename(fileName)));
    file->setParent(multiPart);
    filePart.setBodyDevice(file);
    multiPart->append(filePart);

    const QUrl url = apiUrl(QStringLiteral("SYNO.FileStation.Upload"), QStringLiteral("entry.cgi"), {
        {QStringLiteral("api"), QStringLiteral("SYNO.FileStation.Upload")},
        {QStringLiteral("version"), QString::number(ver)},
        {QStringLiteral("method"), QStringLiteral("upload")},
    });

    QNetworkRequest req = makeRequest(url);
    req.setTransferTimeout(300000);
    QNetworkReply *reply = m_nam.post(req, multiPart);
    multiPart->setParent(reply);
    attachTlsPolicy(reply);

    connect(reply, &QNetworkReply::finished, this, [this, reply, localMtimeSecs, exactSize, exactSha, callback]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (callback)
                callback({false, 0, 0, {}, tr("Upload failed: %1").arg(formatNetworkError(reply))});
            return;
        }
        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        if (!root.value(QStringLiteral("success")).toBool()) {
            const int code = root.value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt();
            if (callback)
                callback({false, 0, 0, {}, describeErrorCode(code, false)});
            return;
        }
        const qint64 remoteMtime = localMtimeSecs > 0 ? localMtimeSecs : QDateTime::currentSecsSinceEpoch();
        if (callback)
            callback({true, remoteMtime, exactSize, exactSha, {}});
    });
}

void SynologyClient::downloadFile(const QString &remotePath, const QString &localPath, qint64 remoteMtimeSecs,
                                  std::function<void(const DownloadResult &result)> callback) {
    const QFileInfo targetInfo(localPath);
    if (!QDir().mkpath(targetInfo.absolutePath())) {
        if (callback)
            callback({false, 0, {}, tr("Could not create local folder: %1").arg(targetInfo.absolutePath())});
        return;
    }

    auto *saveFile = new QSaveFile(localPath);
    saveFile->setDirectWriteFallback(false);
    if (!saveFile->open(QIODevice::WriteOnly)) {
        const QString err = saveFile->errorString();
        delete saveFile;
        if (callback)
            callback({false, 0, {}, tr("Could not write local file: %1").arg(err)});
        return;
    }

    const QUrl url = apiUrl(QStringLiteral("SYNO.FileStation.Download"), QStringLiteral("entry.cgi"), {
        {QStringLiteral("api"), QStringLiteral("SYNO.FileStation.Download")},
        {QStringLiteral("version"), QString::number(apiVersion(QStringLiteral("SYNO.FileStation.Download"), 2))},
        {QStringLiteral("method"), QStringLiteral("download")},
        {QStringLiteral("path"), normalizeRemotePath(remotePath)},
        {QStringLiteral("mode"), QStringLiteral("download")},
    });

    QNetworkRequest req = makeRequest(url);
    req.setTransferTimeout(300000);
    QNetworkReply *reply = m_nam.get(req);
    attachTlsPolicy(reply);

    auto writeFailed = std::make_shared<bool>(false);
    auto isJsonErrorCandidate = std::make_shared<bool>(false);
    auto headerChecked = std::make_shared<bool>(false);
    auto jsonBuffer = std::make_shared<QByteArray>();
    auto hasher = std::make_shared<QCryptographicHash>(QCryptographicHash::Sha256);
    auto totalSize = std::make_shared<qint64>(0);

    auto checkHeaders = [reply, headerChecked, isJsonErrorCandidate]() {
        if (*headerChecked)
            return;
        *headerChecked = true;
        const QString contentType = reply->header(QNetworkRequest::ContentTypeHeader).toString().toLower();
        const QString disposition = QString::fromUtf8(reply->rawHeader("Content-Disposition")).toLower();
        if (contentType.contains(QLatin1String("application/json")) && !disposition.contains(QLatin1String("attachment")))
            *isJsonErrorCandidate = true;
    };

    auto writeChunk = [saveFile, writeFailed, hasher, totalSize](const QByteArray &chunk) {
        if (chunk.isEmpty())
            return true;
        if (saveFile->write(chunk) != chunk.size()) {
            *writeFailed = true;
            return false;
        }
        hasher->addData(chunk);
        *totalSize += chunk.size();
        return true;
    };

    connect(reply, &QNetworkReply::readyRead, this, [reply, writeFailed, checkHeaders, isJsonErrorCandidate, jsonBuffer, writeChunk]() {
        checkHeaders();
        if (*writeFailed)
            return;
        const QByteArray chunk = reply->readAll();
        if (*isJsonErrorCandidate && jsonBuffer->size() < 64 * 1024) {
            jsonBuffer->append(chunk);
            return;
        }
        if (!jsonBuffer->isEmpty()) {
            if (!writeChunk(*jsonBuffer))
                return;
            jsonBuffer->clear();
            *isJsonErrorCandidate = false;
        }
        writeChunk(chunk);
    });

    connect(reply, &QNetworkReply::finished, this,
            [this, reply, saveFile, writeFailed, checkHeaders, isJsonErrorCandidate, jsonBuffer, hasher, totalSize, writeChunk, localPath, remoteMtimeSecs, callback]() {
        reply->deleteLater();
        checkHeaders();
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (reply->error() != QNetworkReply::NoError || *writeFailed || (httpStatus != 0 && httpStatus != 200)) {
            const QString err = *writeFailed ? saveFile->errorString()
                              : (reply->error() != QNetworkReply::NoError ? formatNetworkError(reply)
                                                                          : tr("Unexpected HTTP status %1.").arg(httpStatus));
            saveFile->cancelWriting();
            delete saveFile;
            if (callback)
                callback({false, 0, {}, tr("Download failed: %1").arg(err)});
            return;
        }

        const QByteArray remaining = reply->readAll();
        if (*isJsonErrorCandidate) {
            jsonBuffer->append(remaining);
            QJsonParseError parseErr;
            const QJsonDocument doc = QJsonDocument::fromJson(*jsonBuffer, &parseErr);
            if (parseErr.error == QJsonParseError::NoError && doc.isObject()
                && doc.object().contains(QLatin1String("success"))
                && !doc.object().value(QLatin1String("success")).toBool(true)) {
                const int code = doc.object().value(QLatin1String("error")).toObject().value(QLatin1String("code")).toInt();
                saveFile->cancelWriting();
                delete saveFile;
                if (callback)
                    callback({false, 0, {}, describeErrorCode(code, false)});
                return;
            }
            if (!writeChunk(*jsonBuffer)) {
                const QString err = saveFile->errorString();
                saveFile->cancelWriting();
                delete saveFile;
                if (callback)
                    callback({false, 0, {}, tr("Download failed: %1").arg(err)});
                return;
            }
        } else if (!writeChunk(remaining)) {
            const QString err = saveFile->errorString();
            saveFile->cancelWriting();
            delete saveFile;
            if (callback)
                callback({false, 0, {}, tr("Download failed: %1").arg(err)});
            return;
        }

        if (!saveFile->commit()) {
            const QString err = saveFile->errorString();
            delete saveFile;
            if (callback)
                callback({false, 0, {}, tr("Could not finalize downloaded file: %1").arg(err)});
            return;
        }
        delete saveFile;

        if (remoteMtimeSecs > 0) {
            QFile written(localPath);
            if (written.open(QIODevice::ReadWrite | QIODevice::ExistingOnly)) {
                written.setFileTime(QDateTime::fromSecsSinceEpoch(remoteMtimeSecs), QFileDevice::FileModificationTime);
                written.close();
            }
        }

        const QString sha = QString::fromLatin1(hasher->result().toHex()).toLower();
        if (callback)
            callback({true, *totalSize, sha, {}});
    });
}

void SynologyClient::deletePath(const QString &remotePath, bool isDir,
                                std::function<void(bool ok, const QString &error)> callback) {
    const QString norm = normalizeRemotePath(remotePath);
    if (!isDir) {
        sendDeleteRequest(norm, callback);
        return;
    }

    // Never recursively delete a remote directory: check if it still contains
    // ignored or untracked children and preserve it when non-empty.
    listFolder(norm, [this, norm, callback](bool ok, const QList<RemoteItem> &items, const QString &err) {
        if (!ok) {
            if (callback)
                callback(false, err);
            return;
        }
        if (!items.isEmpty()) {
            if (callback)
                callback(true, {});
            return;
        }
        sendDeleteRequest(norm, callback);
    });
}

void SynologyClient::sendDeleteRequest(const QString &remotePath, std::function<void(bool ok, const QString &error)> callback) {
    const QUrl url = apiUrl(QStringLiteral("SYNO.FileStation.Delete"), QStringLiteral("entry.cgi"), {
        {QStringLiteral("api"), QStringLiteral("SYNO.FileStation.Delete")},
        {QStringLiteral("version"), QString::number(apiVersion(QStringLiteral("SYNO.FileStation.Delete"), 2))},
        {QStringLiteral("method"), QStringLiteral("delete")},
        {QStringLiteral("path"), normalizeRemotePath(remotePath)},
        {QStringLiteral("recursive"), QStringLiteral("false")},
    });

    QNetworkReply *reply = m_nam.get(makeRequest(url));
    attachTlsPolicy(reply);
    connect(reply, &QNetworkReply::finished, this, [this, reply, callback]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (callback)
                callback(false, formatNetworkError(reply));
            return;
        }
        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        if (!root.value(QStringLiteral("success")).toBool()) {
            const int code = root.value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt();
            if (code == 408 || code == 900) {
                if (callback)
                    callback(true, {});
                return;
            }
            if (callback)
                callback(false, describeErrorCode(code, false));
            return;
        }
        if (callback)
            callback(true, {});
    });
}
