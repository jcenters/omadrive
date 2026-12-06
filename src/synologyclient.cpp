#include "synologyclient.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkCookieJar>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QTimer>
#include <QUrlQuery>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#include <linux/fs.h>
#endif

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

RemoteItem parseDriveFileObject(const QJsonObject &obj, const QString &parentFolder) {
    RemoteItem item;
    item.name = obj.value(QStringLiteral("name")).toString();
    const QString normParent = normalizeRemotePath(parentFolder);
    if (!item.name.isEmpty() && !item.name.contains(QLatin1Char('/'))) {
        item.path = normParent == QLatin1String("/") ? (QLatin1Char('/') + item.name)
                                                     : (normParent + QLatin1Char('/') + item.name);
    } else {
        item.path = normalizeRemotePath(obj.value(QStringLiteral("display_path")).toString());
    }
    const QString type = obj.value(QStringLiteral("type")).toString();
    item.isDir = (type == QLatin1String("dir") || type == QLatin1String("folder"));
    item.size = item.isDir ? 0 : obj.value(QStringLiteral("size")).toInteger(0);
    item.mtime = obj.value(QStringLiteral("modified_time")).toInteger(0);
    if (item.mtime <= 0)
        item.mtime = obj.value(QStringLiteral("change_time")).toInteger(0);
    item.fileId = obj.value(QStringLiteral("file_id")).toString();
    item.syncId = obj.value(QStringLiteral("sync_id")).toInteger(0);
    item.versionId = obj.value(QStringLiteral("version_id")).toString();
    item.remoteHash = obj.value(QStringLiteral("hash")).toString();
    return item;
}

QString jsonString(const QString &value) {
    return QString::fromUtf8(QJsonDocument(QJsonArray{value}).toJson(QJsonDocument::Compact)).mid(1).chopped(1);
}

QString jsonStringArray(const QStringList &values) {
    QJsonArray arr;
    for (const QString &v : values)
        arr.append(v);
    return QString::fromUtf8(QJsonDocument(arr).toJson(QJsonDocument::Compact));
}

bool isSessionExpiredCode(int code) {
    return code == 106 || code == 107 || code == 119;
}

QString certSha256(const QSslCertificate &cert) {
    if (cert.isNull())
        return {};
    return QString::fromLatin1(cert.digest(QCryptographicHash::Sha256).toHex()).toLower();
}

// Single-pass streaming multipart/form-data QIODevice that emits exact
// Title-Case Content-Disposition headers (required by Synology DSM 7.4's
// case-sensitive multipart parser) and hashes the exact file bytes transmitted
// over the wire in O(1) memory, eliminating any double-read race.
class MultipartHashingDevice : public QIODevice {
public:
    MultipartHashingDevice(int fd, qint64 fileSize, QByteArray prefix, QByteArray suffix, QObject *parent = nullptr)
        : QIODevice(parent),
          m_prefix(std::move(prefix)),
          m_suffix(std::move(suffix)),
          m_fileSize(fileSize),
          m_hasher(QCryptographicHash::Sha256) {
        m_opened = m_file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle);
        if (m_opened)
            open(QIODevice::ReadOnly);
    }

    bool isValid() const { return m_opened; }
    bool isSequential() const override { return false; }
    qint64 size() const override { return m_prefix.size() + m_fileSize + m_suffix.size(); }

    bool seek(qint64 pos) override {
        if (!m_opened || pos < 0 || pos > size())
            return false;
        m_offset = pos;
        if (pos == 0) {
            m_hasher.reset();
            m_bytesRead = 0;
            if (!m_file.seek(0))
                return false;
        } else if (pos > m_prefix.size() && pos <= m_prefix.size() + m_fileSize) {
            if (!m_file.seek(pos - m_prefix.size()))
                return false;
        }
        return QIODevice::seek(pos);
    }

    qint64 bytesTransferred() const { return m_bytesRead; }
    qint64 expectedFileSize() const { return m_fileSize; }
    bool wasTruncated() const { return m_truncated; }
    QString sha256Hex() const { return QString::fromLatin1(m_hasher.result().toHex()).toLower(); }

protected:
    qint64 readData(char *data, qint64 maxlen) override {
        if (!m_opened || maxlen <= 0)
            return m_opened ? 0 : -1;

        qint64 written = 0;
        const qint64 prefixEnd = m_prefix.size();
        const qint64 fileEnd = prefixEnd + m_fileSize;
        const qint64 totalEnd = fileEnd + m_suffix.size();

        if (m_offset < prefixEnd && written < maxlen) {
            const qint64 take = qMin(maxlen - written, prefixEnd - m_offset);
            std::memcpy(data + written, m_prefix.constData() + m_offset, static_cast<size_t>(take));
            m_offset += take;
            written += take;
        }
        if (m_offset >= prefixEnd && m_offset < fileEnd && written < maxlen) {
            const qint64 want = qMin(maxlen - written, fileEnd - m_offset);
            const qint64 n = m_file.read(data + written, want);
            if (n <= 0) {
                // Unexpected read error or mid-upload file truncation: fail the
                // stream cleanly instead of stalling short of Content-Length.
                m_truncated = true;
                return -1;
            }
            m_hasher.addData(QByteArrayView(data + written, n));
            m_bytesRead += n;
            m_offset += n;
            written += n;
        }
        if (m_offset >= fileEnd && m_offset < totalEnd && written < maxlen) {
            const qint64 sufOff = m_offset - fileEnd;
            const qint64 take = qMin(maxlen - written, totalEnd - m_offset);
            std::memcpy(data + written, m_suffix.constData() + sufOff, static_cast<size_t>(take));
            m_offset += take;
            written += take;
        }
        return written;
    }

    qint64 writeData(const char *, qint64) override { return -1; }

private:
    QFile m_file;
    QByteArray m_prefix;
    QByteArray m_suffix;
    bool m_opened = false;
    bool m_truncated = false;
    qint64 m_fileSize = 0;
    qint64 m_offset = 0;
    qint64 m_bytesRead = 0;
    QCryptographicHash m_hasher;
};

bool writeAllFd(int fd, const QByteArray &data, QString *error) {
    qint64 off = 0;
    while (off < data.size()) {
        const ssize_t w = ::write(fd, data.constData() + off, static_cast<size_t>(data.size() - off));
        if (w < 0) {
            if (errno == EINTR)
                continue;
            if (error)
                *error = qt_error_string(errno);
            return false;
        }
        off += w;
    }
    return true;
}

int atomicRenameAt(int dirFd, const char *tmpName, const char *dstName, bool noOverwrite) {
    if (!noOverwrite)
        return ::renameat(dirFd, tmpName, dirFd, dstName);
#if defined(__linux__) && defined(SYS_renameat2) && defined(RENAME_NOREPLACE)
    const long res = ::syscall(SYS_renameat2, dirFd, tmpName, dirFd, dstName, RENAME_NOREPLACE);
    if (res == 0)
        return 0;
    if (errno != ENOSYS && errno != EINVAL)
        return -1;
#endif
    // Fallback when renameat2/RENAME_NOREPLACE is unsupported on a filesystem:
    // linkat fails atomically with EEXIST if dstName already exists.
    if (::linkat(dirFd, tmpName, dirFd, dstName, 0) != 0)
        return -1;
    ::unlinkat(dirFd, tmpName, 0);
    return 0;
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
                               bool verifyTls, const QString &pinnedCertSha256,
                               const QString &deviceId, const QString &deviceName) {
    const QString normalized = normalizeHost(host);
    const QString cleanUser = username.trimmed();
    const QString normPin = pinnedCertSha256.trimmed().toLower();
    const bool identityChanged = (normalized != m_baseUrl || cleanUser != m_username);
    if (identityChanged || verifyTls != m_verifyTls || normPin != m_pinnedCertSha256) {
        m_sid.clear();
        m_synoToken.clear();
        m_apis.clear();
        m_useDriveApi = false;
        m_nam.setCookieJar(new QNetworkCookieJar(&m_nam));
        m_nam.clearConnectionCache();
    }
    m_baseUrl = normalized;
    m_username = cleanUser;
    m_password = password;
    if (!deviceId.isEmpty())
        m_deviceId = deviceId.trimmed();
    else if (identityChanged)
        m_deviceId.clear();
    m_deviceName = deviceName.trimmed().isEmpty() ? QStringLiteral("omadrive") : deviceName.trimmed();
    m_verifyTls = verifyTls;
    m_pinnedCertSha256 = normPin;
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
    m_deviceId.fill(QChar('\0'));
    m_deviceId.clear();
    m_nam.setCookieJar(new QNetworkCookieJar(&m_nam));
    m_nam.clearConnectionCache();
}

QNetworkReply *SynologyClient::postForm(const QUrl &url, const QList<QPair<QString, QString>> &fields, int timeoutMs) {
    QUrlQuery body;
    for (const auto &pair : fields)
        body.addQueryItem(pair.first, pair.second);
    QNetworkRequest req = makeRequest(url);
    req.setTransferTimeout(timeoutMs);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/x-www-form-urlencoded"));
    QNetworkReply *reply = m_nam.post(req, body.toString(QUrl::FullyEncoded).toUtf8());
    attachTlsPolicy(reply);
    return reply;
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
    // Enforce certificate pinning on EVERY completed TLS handshake when
    // verification is off — including when a certificate chains to a trusted CA
    // (such as a local intercepting CA) where Qt never emits sslErrors.
    connect(reply, &QNetworkReply::encrypted, this, [this, reply]() {
        if (m_verifyTls)
            return;
        const QString sha256 = certSha256(reply->sslConfiguration().peerCertificate());
        if (sha256.isEmpty()) {
            m_tlsPinMismatch = true;
            reply->abort();
            return;
        }
        if (m_pinnedCertSha256.isEmpty()) {
            m_pendingCertSha256 = sha256;
            m_tlsPinConfirmationRequired = true;
            reply->abort();
            return;
        }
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
                   QStringLiteral("SYNO.API.Auth,"
                                  "SYNO.SynologyDrive.TeamFolders,SYNO.SynologyDrive.Files,"
                                  "SYNO.SynologyDrive.Revisions,SYNO.SynologyDrive.Tasks,"
                                  "SYNO.FileStation.List,SYNO.FileStation.Upload,"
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
        m_useDriveApi = m_apis.contains(QStringLiteral("SYNO.SynologyDrive.Files"));
        m_activeSession = m_useDriveApi ? QStringLiteral("SynologyDrive") : QStringLiteral("FileStation");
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
        : QStringLiteral("entry.cgi");
    const int ver = apiVersion(QStringLiteral("SYNO.API.Auth"), 6);

    QUrl url(m_baseUrl + QStringLiteral("/webapi/") + authPath);
    QUrlQuery body;
    body.addQueryItem(QStringLiteral("api"), QStringLiteral("SYNO.API.Auth"));
    body.addQueryItem(QStringLiteral("version"), QString::number(ver));
    body.addQueryItem(QStringLiteral("method"), QStringLiteral("login"));
    body.addQueryItem(QStringLiteral("account"), m_username);
    body.addQueryItem(QStringLiteral("passwd"), m_password);
    body.addQueryItem(QStringLiteral("session"), m_activeSession);
    body.addQueryItem(QStringLiteral("format"), QStringLiteral("sid"));
    body.addQueryItem(QStringLiteral("enable_syno_token"), QStringLiteral("yes"));
    const QString devName = m_deviceName.isEmpty() ? QStringLiteral("omadrive") : m_deviceName;
    if (!otpCode.trimmed().isEmpty()) {
        body.addQueryItem(QStringLiteral("otp_code"), otpCode.trimmed());
        body.addQueryItem(QStringLiteral("enable_device_token"), QStringLiteral("yes"));
        body.addQueryItem(QStringLiteral("device_name"), devName);
    } else if (!m_deviceId.isEmpty()) {
        body.addQueryItem(QStringLiteral("device_id"), m_deviceId);
        body.addQueryItem(QStringLiteral("device_name"), devName);
    }

    QNetworkRequest req(url);
    req.setTransferTimeout(45000);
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
        const QString did = data.value(QStringLiteral("did")).toString();
        if (!did.isEmpty())
            m_deviceId = did;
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

    const QUrl url = apiUrl(QStringLiteral("SYNO.API.Auth"), QStringLiteral("entry.cgi"), {});
    const QList<QPair<QString, QString>> fields{
        {QStringLiteral("api"), QStringLiteral("SYNO.API.Auth")},
        {QStringLiteral("version"), QString::number(apiVersion(QStringLiteral("SYNO.API.Auth"), 6))},
        {QStringLiteral("method"), QStringLiteral("logout")},
        {QStringLiteral("session"), m_activeSession},
    };
    QNetworkReply *reply = postForm(url, fields, 15000);
    clearSensitiveAuth();
    connect(reply, &QNetworkReply::finished, this, [this, reply, callback]() {
        reply->deleteLater();
        m_nam.setCookieJar(new QNetworkCookieJar(&m_nam));
        if (callback)
            callback();
    });
}

void SynologyClient::listShares(std::function<void(bool ok, const QList<RemoteItem> &items, const QString &error)> callback) {
    listSharesImpl(false, std::move(callback));
}

void SynologyClient::listSharesImpl(bool retried,
                                    std::function<void(bool ok, const QList<RemoteItem> &items, const QString &error)> callback) {
    if (m_useDriveApi) {
        const QUrl url = apiUrl(QStringLiteral("SYNO.SynologyDrive.TeamFolders"), QStringLiteral("entry.cgi"), {});
        QNetworkReply *reply = postForm(url, {
            {QStringLiteral("api"), QStringLiteral("SYNO.SynologyDrive.TeamFolders")},
            {QStringLiteral("version"), QString::number(apiVersion(QStringLiteral("SYNO.SynologyDrive.TeamFolders"), 1))},
            {QStringLiteral("method"), QStringLiteral("list")},
        });
        connect(reply, &QNetworkReply::finished, this, [this, reply, retried, callback]() {
            reply->deleteLater();
            if (reply->error() != QNetworkReply::NoError) {
                if (callback)
                    callback(false, {}, formatNetworkError(reply));
                return;
            }
            const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
            if (!root.value(QStringLiteral("success")).toBool()) {
                const int code = root.value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt();
                if (isSessionExpiredCode(code) && !retried && !m_password.isEmpty()) {
                    performLogin({}, [this, callback](bool ok, bool, const QString &err) {
                        if (!ok) {
                            if (callback)
                                callback(false, {}, err);
                            return;
                        }
                        listSharesImpl(true, callback);
                    });
                    return;
                }
                if (callback)
                    callback(false, {}, describeErrorCode(code, false));
                return;
            }
            QList<RemoteItem> items;
            RemoteItem myDrive;
            myDrive.name = QStringLiteral("My Drive");
            myDrive.path = QStringLiteral("/mydrive");
            myDrive.isDir = true;
            items.append(myDrive);

            const QJsonArray arr = root.value(QStringLiteral("data")).toObject().value(QStringLiteral("items")).toArray();
            for (const QJsonValue &val : arr) {
                const QJsonObject obj = val.toObject();
                const QString name = obj.value(QStringLiteral("name")).toString();
                if (name.isEmpty() || name.contains(QLatin1Char('/')))
                    continue;
                RemoteItem item;
                item.name = name;
                item.path = QStringLiteral("/team-folders/") + name;
                item.isDir = true;
                item.fileId = obj.value(QStringLiteral("file_id")).toString();
                items.append(item);
            }
            if (callback)
                callback(true, items, {});
        });
        return;
    }

    const QUrl url = apiUrl(QStringLiteral("SYNO.FileStation.List"), QStringLiteral("entry.cgi"), {
        {QStringLiteral("api"), QStringLiteral("SYNO.FileStation.List")},
        {QStringLiteral("version"), QString::number(apiVersion(QStringLiteral("SYNO.FileStation.List"), 2))},
        {QStringLiteral("method"), QStringLiteral("list_share")},
        {QStringLiteral("additional"), QStringLiteral("[\"real_path\",\"size\",\"time\"]")},
    });

    QNetworkReply *reply = m_nam.get(makeRequest(url));
    attachTlsPolicy(reply);
    connect(reply, &QNetworkReply::finished, this, [this, reply, retried, callback]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (callback)
                callback(false, {}, formatNetworkError(reply));
            return;
        }

        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        if (!root.value(QStringLiteral("success")).toBool()) {
            const int code = root.value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt();
            if (isSessionExpiredCode(code) && !retried && !m_password.isEmpty()) {
                performLogin({}, [this, callback](bool ok, bool, const QString &err) {
                    if (!ok) {
                        if (callback)
                            callback(false, {}, err);
                        return;
                    }
                    listSharesImpl(true, callback);
                });
                return;
            }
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
    QNetworkReply *reply = nullptr;
    if (m_useDriveApi) {
        const QUrl url = apiUrl(QStringLiteral("SYNO.SynologyDrive.Files"), QStringLiteral("entry.cgi"), {});
        reply = postForm(url, {
            {QStringLiteral("api"), QStringLiteral("SYNO.SynologyDrive.Files")},
            {QStringLiteral("version"), QString::number(apiVersion(QStringLiteral("SYNO.SynologyDrive.Files"), 2))},
            {QStringLiteral("method"), QStringLiteral("list")},
            {QStringLiteral("path"), jsonString(remotePath)},
            {QStringLiteral("offset"), QString::number(offset)},
            {QStringLiteral("limit"), QStringLiteral("500")},
        });
    } else {
        const QUrl url = apiUrl(QStringLiteral("SYNO.FileStation.List"), QStringLiteral("entry.cgi"), {
            {QStringLiteral("api"), QStringLiteral("SYNO.FileStation.List")},
            {QStringLiteral("version"), QString::number(apiVersion(QStringLiteral("SYNO.FileStation.List"), 2))},
            {QStringLiteral("method"), QStringLiteral("list")},
            {QStringLiteral("folder_path"), remotePath},
            {QStringLiteral("offset"), QString::number(offset)},
            {QStringLiteral("limit"), QStringLiteral("500")},
            {QStringLiteral("additional"), QStringLiteral("[\"size\",\"time\"]")},
        });
        reply = m_nam.get(makeRequest(url));
        attachTlsPolicy(reply);
    }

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
            if (isSessionExpiredCode(code) && !retried && !m_password.isEmpty()) {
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
        const QJsonArray files = m_useDriveApi ? data.value(QStringLiteral("items")).toArray()
                                               : data.value(QStringLiteral("files")).toArray();
        const int total = data.value(QStringLiteral("total")).toInt(static_cast<int>(files.size()));
        for (const QJsonValue &v : files) {
            accumulated.append(m_useDriveApi ? parseDriveFileObject(v.toObject(), remotePath)
                                             : parseFileObject(v.toObject()));
        }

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
            entry.remoteFileId = item.fileId;
            entry.remoteSyncId = item.syncId;
            entry.remoteVersionId = item.versionId;
            entry.remoteHash = item.remoteHash;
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
    createFolderImpl(remotePath, false, std::move(callback));
}

void SynologyClient::createFolderImpl(const QString &remotePath, bool retried,
                                      std::function<void(bool ok, const QString &error)> callback) {
    const QString norm = normalizeRemotePath(remotePath);
    QNetworkReply *reply = nullptr;
    if (m_useDriveApi) {
        const QUrl url = apiUrl(QStringLiteral("SYNO.SynologyDrive.Files"), QStringLiteral("entry.cgi"), {});
        reply = postForm(url, {
            {QStringLiteral("api"), QStringLiteral("SYNO.SynologyDrive.Files")},
            {QStringLiteral("version"), QString::number(apiVersion(QStringLiteral("SYNO.SynologyDrive.Files"), 2))},
            {QStringLiteral("method"), QStringLiteral("create")},
            {QStringLiteral("type"), jsonString(QStringLiteral("folder"))},
            {QStringLiteral("path"), jsonString(norm)},
            {QStringLiteral("conflict_action"), jsonString(QStringLiteral("version"))},
        });
    } else {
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
        reply = m_nam.get(makeRequest(url));
        attachTlsPolicy(reply);
    }
    connect(reply, &QNetworkReply::finished, this, [this, reply, norm, retried, callback]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (callback)
                callback(false, formatNetworkError(reply));
            return;
        }
        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        if (!root.value(QStringLiteral("success")).toBool()) {
            const int code = root.value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt();
            if (isSessionExpiredCode(code) && !retried && !m_password.isEmpty()) {
                performLogin({}, [this, norm, callback](bool ok, bool, const QString &err) {
                    if (!ok) {
                        if (callback)
                            callback(false, err);
                        return;
                    }
                    createFolderImpl(norm, true, callback);
                });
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
    uploadFileImpl(localRootPath, relativePath, remotePath, localMtimeSecs, false, std::move(callback));
}

void SynologyClient::uploadFileImpl(const QString &localRootPath, const QString &relativePath, const QString &remotePath,
                                    qint64 localMtimeSecs, bool retried,
                                    std::function<void(const UploadResult &result)> callback) {
    QString openErr;
    const int fd = SyncStore::openContainedReadOnly(localRootPath, relativePath, &openErr);
    if (fd < 0) {
        if (callback)
            callback({false, 0, 0, {}, tr("Could not open local file: %1").arg(openErr)});
        return;
    }

    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        const QString err = qt_error_string(errno);
        ::close(fd);
        if (callback)
            callback({false, 0, 0, {}, tr("Could not open local file: %1").arg(err)});
        return;
    }

    const QString norm = normalizeRemotePath(remotePath);
    const QString destDir = parentRemotePath(norm);
    const QString fileName = baseRemoteName(norm);
    const QByteArray boundary = QByteArray("----Omadrive")
        + QByteArray::number(QRandomGenerator::global()->generate64(), 16)
        + QByteArray::number(QRandomGenerator::global()->generate64(), 16);

    QByteArray prefix;
    auto addField = [&prefix, &boundary](const QString &name, const QString &value) {
        prefix.append("--");
        prefix.append(boundary);
        prefix.append("\r\nContent-Disposition: form-data; name=\"");
        prefix.append(name.toUtf8());
        prefix.append("\"\r\n\r\n");
        prefix.append(value.toUtf8());
        prefix.append("\r\n");
    };

    QUrl url;
    if (m_useDriveApi) {
        const int ver = apiVersion(QStringLiteral("SYNO.SynologyDrive.Files"), 2);
        addField(QStringLiteral("type"), QStringLiteral("file"));
        addField(QStringLiteral("path"), norm);
        addField(QStringLiteral("conflict_action"), QStringLiteral("version"));
        if (localMtimeSecs > 0)
            addField(QStringLiteral("mtime"), QString::number(localMtimeSecs));

        url = apiUrl(QStringLiteral("SYNO.SynologyDrive.Files"), QStringLiteral("entry.cgi"), {
            {QStringLiteral("api"), QStringLiteral("SYNO.SynologyDrive.Files")},
            {QStringLiteral("version"), QString::number(ver)},
            {QStringLiteral("method"), QStringLiteral("upload")},
        });
    } else {
        const int ver = apiVersion(QStringLiteral("SYNO.FileStation.Upload"), 2);
        addField(QStringLiteral("api"), QStringLiteral("SYNO.FileStation.Upload"));
        addField(QStringLiteral("version"), QString::number(ver));
        addField(QStringLiteral("method"), QStringLiteral("upload"));
        addField(QStringLiteral("path"), destDir);
        addField(QStringLiteral("create_parents"), QStringLiteral("true"));
        addField(QStringLiteral("overwrite"), QStringLiteral("true"));
        if (localMtimeSecs > 0)
            addField(QStringLiteral("mtime"), QString::number(localMtimeSecs * 1000));

        url = apiUrl(QStringLiteral("SYNO.FileStation.Upload"), QStringLiteral("entry.cgi"), {
            {QStringLiteral("api"), QStringLiteral("SYNO.FileStation.Upload")},
            {QStringLiteral("version"), QString::number(ver)},
            {QStringLiteral("method"), QStringLiteral("upload")},
        });
    }

    // File part must come last per Synology upload specification.
    prefix.append("--");
    prefix.append(boundary);
    prefix.append("\r\nContent-Disposition: form-data; name=\"file\"; filename=\"");
    prefix.append(sanitizeHeaderFilename(fileName).toUtf8());
    prefix.append("\"\r\nContent-Type: application/octet-stream\r\n\r\n");
    const QByteArray suffix = QByteArray("\r\n--") + boundary + QByteArray("--\r\n");

    auto *hashingDevice = new MultipartHashingDevice(fd, static_cast<qint64>(st.st_size), std::move(prefix), suffix);
    if (!hashingDevice->isValid()) {
        delete hashingDevice;
        if (callback)
            callback({false, 0, 0, {}, tr("Could not open local file: %1").arg(relativePath)});
        return;
    }

    QNetworkRequest req = makeRequest(url);
    req.setRawHeader("Content-Type", QByteArray("multipart/form-data; boundary=") + boundary);
    req.setHeader(QNetworkRequest::ContentLengthHeader, hashingDevice->size());
    req.setTransferTimeout(300000);
    QNetworkReply *reply = m_nam.post(req, hashingDevice);
    hashingDevice->setParent(reply);
    attachTlsPolicy(reply);

    connect(reply, &QNetworkReply::finished, this,
            [this, reply, hashingDevice, localRootPath, relativePath, norm, localMtimeSecs, retried, callback]() {
        const qint64 sentSize = hashingDevice->bytesTransferred();
        const qint64 expectedSize = hashingDevice->expectedFileSize();
        const bool truncated = hashingDevice->wasTruncated() || (sentSize != expectedSize);
        const QString sentSha = hashingDevice->sha256Hex();
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError || truncated) {
            const QString err = reply->error() != QNetworkReply::NoError
                ? formatNetworkError(reply)
                : tr("Local file changed during upload.");
            if (callback)
                callback({false, 0, 0, {}, tr("Upload failed: %1").arg(err), {}, 0, {}, {}});
            return;
        }
        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        if (!root.value(QStringLiteral("success")).toBool()) {
            const int code = root.value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt();
            if (isSessionExpiredCode(code) && !retried && !m_password.isEmpty()) {
                performLogin({}, [this, localRootPath, relativePath, norm, localMtimeSecs, callback](bool ok, bool, const QString &err) {
                    if (!ok) {
                        if (callback)
                            callback({false, 0, 0, {}, err, {}, 0, {}, {}});
                        return;
                    }
                    uploadFileImpl(localRootPath, relativePath, norm, localMtimeSecs, true, callback);
                });
                return;
            }
            if (callback)
                callback({false, 0, 0, {}, describeErrorCode(code, false), {}, 0, {}, {}});
            return;
        }
        const QJsonObject data = root.value(QStringLiteral("data")).toObject();
        qint64 remoteMtime = data.value(QStringLiteral("modified_time")).toInteger(0);
        if (remoteMtime <= 0)
            remoteMtime = localMtimeSecs > 0 ? localMtimeSecs : QDateTime::currentSecsSinceEpoch();
        if (callback) {
            callback({true, remoteMtime, sentSize, sentSha, {},
                      data.value(QStringLiteral("file_id")).toString(),
                      data.value(QStringLiteral("sync_id")).toInteger(0),
                      data.value(QStringLiteral("version_id")).toString(),
                      data.value(QStringLiteral("hash")).toString()});
        }
    });
}

void SynologyClient::downloadFile(const QString &remotePath, const QString &localRootPath, const QString &relativePath,
                                  qint64 remoteMtimeSecs, bool noOverwrite,
                                  std::function<void(const DownloadResult &result)> callback) {
    downloadFileImpl(remotePath, localRootPath, relativePath, remoteMtimeSecs, noOverwrite, false, std::move(callback));
}

void SynologyClient::downloadFileImpl(const QString &remotePath, const QString &localRootPath, const QString &relativePath,
                                      qint64 remoteMtimeSecs, bool noOverwrite, bool retried,
                                      std::function<void(const DownloadResult &result)> callback) {
    QString leafName;
    QString dirErr;
    const int parentFd = SyncStore::openContainedParentDir(localRootPath, relativePath, true, &leafName, &dirErr);
    if (parentFd < 0) {
        if (callback)
            callback({false, 0, {}, tr("Could not write local file: %1").arg(dirErr)});
        return;
    }

    const QByteArray leafUtf8 = leafName.toUtf8();
    if (noOverwrite) {
        struct stat existing{};
        if (::fstatat(parentFd, leafUtf8.constData(), &existing, AT_SYMLINK_NOFOLLOW) == 0) {
            ::close(parentFd);
            if (callback)
                callback({false, 0, {}, tr("A local file already exists at this path; sync first to avoid overwriting it.")});
            return;
        }
    }

    const QByteArray tmpName = QStringLiteral(".omadrive.tmp.%1").arg(QRandomGenerator::global()->generate64()).toUtf8();
    const int tmpFd = ::openat(parentFd, tmpName.constData(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (tmpFd < 0) {
        const QString err = qt_error_string(errno);
        ::close(parentFd);
        if (callback)
            callback({false, 0, {}, tr("Could not write local file: %1").arg(err)});
        return;
    }

    struct DownloadState {
        int parentFd = -1;
        int tmpFd = -1;
        QByteArray tmpName;
        QByteArray leafUtf8;
        bool writeFailed = false;
        QString writeError;
        bool isJsonErrorCandidate = false;
        bool headerChecked = false;
        QByteArray jsonBuffer;
        QCryptographicHash hasher{QCryptographicHash::Sha256};
        qint64 totalSize = 0;

        void cleanup(bool unlinkTemp) {
            if (tmpFd >= 0) {
                ::close(tmpFd);
                tmpFd = -1;
            }
            if (unlinkTemp && parentFd >= 0 && !tmpName.isEmpty())
                ::unlinkat(parentFd, tmpName.constData(), 0);
            if (parentFd >= 0) {
                ::close(parentFd);
                parentFd = -1;
            }
        }
        ~DownloadState() { cleanup(true); }
    };

    auto st = std::make_shared<DownloadState>();
    st->parentFd = parentFd;
    st->tmpFd = tmpFd;
    st->tmpName = tmpName;
    st->leafUtf8 = leafUtf8;

    QNetworkReply *reply = nullptr;
    if (m_useDriveApi) {
        const QUrl url = apiUrl(QStringLiteral("SYNO.SynologyDrive.Files"), QStringLiteral("entry.cgi"), {});
        reply = postForm(url, {
            {QStringLiteral("api"), QStringLiteral("SYNO.SynologyDrive.Files")},
            {QStringLiteral("version"), QString::number(apiVersion(QStringLiteral("SYNO.SynologyDrive.Files"), 2))},
            {QStringLiteral("method"), QStringLiteral("download")},
            {QStringLiteral("files"), jsonStringArray({normalizeRemotePath(remotePath)})},
            {QStringLiteral("force_download"), QStringLiteral("true")},
        }, 300000);
    } else {
        const QUrl url = apiUrl(QStringLiteral("SYNO.FileStation.Download"), QStringLiteral("entry.cgi"), {
            {QStringLiteral("api"), QStringLiteral("SYNO.FileStation.Download")},
            {QStringLiteral("version"), QString::number(apiVersion(QStringLiteral("SYNO.FileStation.Download"), 2))},
            {QStringLiteral("method"), QStringLiteral("download")},
            {QStringLiteral("path"), normalizeRemotePath(remotePath)},
            {QStringLiteral("mode"), QStringLiteral("download")},
        });
        QNetworkRequest req = makeRequest(url);
        req.setTransferTimeout(300000);
        reply = m_nam.get(req);
        attachTlsPolicy(reply);
    }

    auto checkHeaders = [reply, st]() {
        if (st->headerChecked)
            return;
        st->headerChecked = true;
        const QString contentType = reply->header(QNetworkRequest::ContentTypeHeader).toString().toLower();
        const QString disposition = QString::fromUtf8(reply->rawHeader("Content-Disposition")).toLower();
        if (contentType.contains(QLatin1String("application/json")) && !disposition.contains(QLatin1String("attachment")))
            st->isJsonErrorCandidate = true;
    };

    auto writeChunk = [st](const QByteArray &chunk) {
        if (chunk.isEmpty())
            return true;
        if (!writeAllFd(st->tmpFd, chunk, &st->writeError)) {
            st->writeFailed = true;
            return false;
        }
        st->hasher.addData(chunk);
        st->totalSize += chunk.size();
        return true;
    };

    connect(reply, &QNetworkReply::readyRead, this, [reply, st, checkHeaders, writeChunk]() {
        checkHeaders();
        if (st->writeFailed)
            return;
        const QByteArray chunk = reply->readAll();
        if (st->isJsonErrorCandidate && st->jsonBuffer.size() < 64 * 1024) {
            st->jsonBuffer.append(chunk);
            return;
        }
        if (!st->jsonBuffer.isEmpty()) {
            if (!writeChunk(st->jsonBuffer))
                return;
            st->jsonBuffer.clear();
            st->isJsonErrorCandidate = false;
        }
        writeChunk(chunk);
    });

    connect(reply, &QNetworkReply::finished, this,
            [this, reply, st, checkHeaders, writeChunk, remotePath, localRootPath, relativePath, remoteMtimeSecs, noOverwrite, retried, callback]() {
        reply->deleteLater();
        checkHeaders();
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (reply->error() != QNetworkReply::NoError || st->writeFailed || (httpStatus != 0 && httpStatus != 200)) {
            const QString err = st->writeFailed ? st->writeError
                              : (reply->error() != QNetworkReply::NoError ? formatNetworkError(reply)
                                                                          : tr("Unexpected HTTP status %1.").arg(httpStatus));
            st->cleanup(true);
            if (callback)
                callback({false, 0, {}, tr("Download failed: %1").arg(err)});
            return;
        }

        const QByteArray remaining = reply->readAll();
        if (st->isJsonErrorCandidate) {
            st->jsonBuffer.append(remaining);
            QJsonParseError parseErr;
            const QJsonDocument doc = QJsonDocument::fromJson(st->jsonBuffer, &parseErr);
            if (parseErr.error == QJsonParseError::NoError && doc.isObject()
                && doc.object().contains(QLatin1String("success"))
                && !doc.object().value(QLatin1String("success")).toBool(true)) {
                const int code = doc.object().value(QLatin1String("error")).toObject().value(QLatin1String("code")).toInt();
                st->cleanup(true);
                if (isSessionExpiredCode(code) && !retried && !m_password.isEmpty()) {
                    performLogin({}, [this, remotePath, localRootPath, relativePath, remoteMtimeSecs, noOverwrite, callback](bool ok, bool, const QString &err) {
                        if (!ok) {
                            if (callback)
                                callback({false, 0, {}, err});
                            return;
                        }
                        downloadFileImpl(remotePath, localRootPath, relativePath, remoteMtimeSecs, noOverwrite, true, callback);
                    });
                    return;
                }
                if (callback)
                    callback({false, 0, {}, describeErrorCode(code, false)});
                return;
            }
            if (!writeChunk(st->jsonBuffer)) {
                const QString err = st->writeError;
                st->cleanup(true);
                if (callback)
                    callback({false, 0, {}, tr("Download failed: %1").arg(err)});
                return;
            }
        } else if (!writeChunk(remaining)) {
            const QString err = st->writeError;
            st->cleanup(true);
            if (callback)
                callback({false, 0, {}, tr("Download failed: %1").arg(err)});
            return;
        }

        if (remoteMtimeSecs > 0) {
            struct timespec ts[2]{};
            ts[0].tv_nsec = UTIME_OMIT;
            ts[1].tv_sec = static_cast<time_t>(remoteMtimeSecs);
            ts[1].tv_nsec = 0;
            ::futimens(st->tmpFd, ts);
        }

        if (::fsync(st->tmpFd) != 0) {
            const QString err = qt_error_string(errno);
            st->cleanup(true);
            if (callback)
                callback({false, 0, {}, tr("Could not finalize downloaded file: %1").arg(err)});
            return;
        }

        ::close(st->tmpFd);
        st->tmpFd = -1;

        if (atomicRenameAt(st->parentFd, st->tmpName.constData(), st->leafUtf8.constData(), noOverwrite) != 0) {
            const int errNo = errno;
            const QString err = (noOverwrite && errNo == EEXIST)
                ? tr("A local file already exists at this path; sync first to avoid overwriting it.")
                : qt_error_string(errNo);
            st->cleanup(true);
            if (callback)
                callback({false, 0, {}, tr("Could not finalize downloaded file: %1").arg(err)});
            return;
        }

        const qint64 bytes = st->totalSize;
        const QString sha = QString::fromLatin1(st->hasher.result().toHex()).toLower();
        st->cleanup(false);
        if (callback)
            callback({true, bytes, sha, {}});
    });
}

void SynologyClient::deletePath(const QString &remotePath, bool isDir,
                                std::function<void(bool ok, const QString &error)> callback) {
    const QString norm = normalizeRemotePath(remotePath);
    if (!isDir) {
        sendDeleteRequest(norm, false, callback);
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
        sendDeleteRequest(norm, false, callback);
    });
}

void SynologyClient::sendDeleteRequest(const QString &remotePath, bool retried,
                                       std::function<void(bool ok, const QString &error)> callback) {
    const QString norm = normalizeRemotePath(remotePath);
    QNetworkReply *reply = nullptr;
    if (m_useDriveApi) {
        const QUrl url = apiUrl(QStringLiteral("SYNO.SynologyDrive.Files"), QStringLiteral("entry.cgi"), {});
        reply = postForm(url, {
            {QStringLiteral("api"), QStringLiteral("SYNO.SynologyDrive.Files")},
            {QStringLiteral("version"), QString::number(apiVersion(QStringLiteral("SYNO.SynologyDrive.Files"), 2))},
            {QStringLiteral("method"), QStringLiteral("delete")},
            {QStringLiteral("files"), jsonStringArray({norm})},
        });
    } else {
        const QUrl url = apiUrl(QStringLiteral("SYNO.FileStation.Delete"), QStringLiteral("entry.cgi"), {
            {QStringLiteral("api"), QStringLiteral("SYNO.FileStation.Delete")},
            {QStringLiteral("version"), QString::number(apiVersion(QStringLiteral("SYNO.FileStation.Delete"), 2))},
            {QStringLiteral("method"), QStringLiteral("delete")},
            {QStringLiteral("path"), norm},
            {QStringLiteral("recursive"), QStringLiteral("false")},
        });
        reply = m_nam.get(makeRequest(url));
        attachTlsPolicy(reply);
    }

    connect(reply, &QNetworkReply::finished, this, [this, reply, norm, retried, callback]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (callback)
                callback(false, formatNetworkError(reply));
            return;
        }
        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        if (!root.value(QStringLiteral("success")).toBool()) {
            const int code = root.value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt();
            if (isSessionExpiredCode(code) && !retried && !m_password.isEmpty()) {
                performLogin({}, [this, norm, callback](bool ok, bool, const QString &err) {
                    if (!ok) {
                        if (callback)
                            callback(false, err);
                        return;
                    }
                    sendDeleteRequest(norm, true, callback);
                });
                return;
            }
            // 408 (FileStation) / 1002 (Drive) mean the path is already gone on
            // the NAS; 900 and other errors are real deletion failures.
            if (code == 408 || (m_useDriveApi && code == 1002)) {
                if (callback)
                    callback(true, {});
                return;
            }
            if (callback)
                callback(false, describeErrorCode(code, false));
            return;
        }
        const QString asyncTaskId = root.value(QStringLiteral("data")).toObject().value(QStringLiteral("async_task_id")).toString();
        if (m_useDriveApi && !asyncTaskId.isEmpty() && m_apis.contains(QStringLiteral("SYNO.SynologyDrive.Tasks"))) {
            waitForDriveTask(asyncTaskId, 20, callback);
            return;
        }
        if (callback)
            callback(true, {});
    });
}

void SynologyClient::waitForDriveTask(const QString &taskId, int remainingAttempts,
                                      std::function<void(bool ok, const QString &error)> callback) {
    if (remainingAttempts <= 0) {
        if (callback)
            callback(true, {});
        return;
    }
    const QUrl url = apiUrl(QStringLiteral("SYNO.SynologyDrive.Tasks"), QStringLiteral("entry.cgi"), {});
    QNetworkReply *reply = postForm(url, {
        {QStringLiteral("api"), QStringLiteral("SYNO.SynologyDrive.Tasks")},
        {QStringLiteral("version"), QString::number(apiVersion(QStringLiteral("SYNO.SynologyDrive.Tasks"), 1))},
        {QStringLiteral("method"), QStringLiteral("status")},
        {QStringLiteral("task_id"), jsonString(taskId)},
    }, 15000);
    connect(reply, &QNetworkReply::finished, this, [this, reply, taskId, remainingAttempts, callback]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (callback)
                callback(true, {});
            return;
        }
        const QJsonObject root = QJsonDocument::fromJson(reply->readAll()).object();
        if (root.contains(QLatin1String("success")) && !root.value(QStringLiteral("success")).toBool()) {
            const int code = root.value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt();
            if (callback)
                callback(false, describeErrorCode(code, false));
            return;
        }
        const QJsonObject data = root.value(QStringLiteral("data")).toObject();
        const bool hasMore = data.value(QStringLiteral("has_more")).toBool(false);
        const QString status = data.value(QStringLiteral("status")).toString().toLower();
        if (status == QLatin1String("failed") || status == QLatin1String("error")
            || data.value(QStringLiteral("failed")).toInt(0) > 0) {
            if (callback)
                callback(false, tr("Remote delete task failed on the NAS."));
            return;
        }
        if (hasMore || status == QLatin1String("in_progress") || status == QLatin1String("running")) {
            QTimer::singleShot(150, this, [this, taskId, remainingAttempts, callback]() {
                waitForDriveTask(taskId, remainingAttempts - 1, callback);
            });
            return;
        }
        if (callback)
            callback(true, {});
    });
}
