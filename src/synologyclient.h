#pragma once

#include <QHash>
#include <QNetworkAccessManager>
#include <QObject>
#include <QSet>
#include <QSslError>
#include <QString>
#include <QStringList>
#include <functional>

#include "syncmodels.h"

struct UploadResult {
    bool ok = false;
    qint64 remoteMtimeSecs = 0;
    qint64 size = 0;
    QString sha256 = {};
    QString error = {};
    QString remoteFileId = {};
    qint64 remoteSyncId = 0;
    QString remoteVersionId = {};
    QString remoteHash = {};
};

struct DownloadPrecondition {
    bool checkExisting = false;
    quint64 expectedInode = 0;
    qint64 expectedCtimeNs = 0;
    qint64 expectedSize = -1;
};

struct DownloadResult {
    bool ok = false;
    qint64 size = 0;
    QString sha256 = {};
    QString error = {};
    QString preservedConflictRel = {};
    bool existedConflict = false;
};

struct DeleteResult {
    bool ok = false;
    bool deleted = false;
    bool skippedNonEmpty = false;
    QString error = {};
};

class RemoteClient : public QObject {
    Q_OBJECT

public:
    explicit RemoteClient(QObject *parent = nullptr) : QObject(parent) {}
    ~RemoteClient() override = default;

    virtual void configure(const QString &host, const QString &username, const QString &password,
                           bool verifyTls, const QString &pinnedCertSha256 = {},
                           const QString &deviceId = {}, const QString &deviceName = {}) = 0;
    virtual bool isConnected() const = 0;
    virtual QString host() const = 0;
    virtual QString username() const = 0;
    virtual QString pinnedCertSha256() const { return {}; }
    virtual QString pendingCertSha256() const { return {}; }
    virtual QString deviceId() const { return {}; }
    virtual bool usesDriveApi() const { return false; }

    virtual void connectServer(const QString &otpCode,
                               std::function<void(bool ok, bool otpRequired, const QString &error)> callback) = 0;
    virtual void disconnectServer(std::function<void()> callback) = 0;

    virtual void listShares(std::function<void(bool ok, const QList<RemoteItem> &items, const QString &error)> callback) = 0;
    virtual void listFolder(const QString &remotePath,
                            std::function<void(bool ok, const QList<RemoteItem> &items, const QString &error)> callback) = 0;
    virtual void statRemoteItem(const QString &remotePath,
                                std::function<void(bool ok, bool exists, const RemoteItem &item, const QString &error)> callback) = 0;
    virtual void listTree(const QString &remotePath, const QStringList &ignorePatterns,
                          std::function<void(bool ok, const SyncManifest &manifest, const QString &error)> callback) = 0;

    virtual void createFolder(const QString &remotePath,
                              std::function<void(bool ok, const QString &error)> callback) = 0;
    virtual void uploadFile(const QString &localRootPath, const QString &relativePath, const QString &remotePath,
                            qint64 localMtimeSecs, bool allowOverwrite,
                            std::function<void(const UploadResult &result)> callback) = 0;
    void uploadFile(const QString &localRootPath, const QString &relativePath, const QString &remotePath,
                    qint64 localMtimeSecs, std::function<void(const UploadResult &result)> callback) {
        uploadFile(localRootPath, relativePath, remotePath, localMtimeSecs, true, std::move(callback));
    }
    virtual void downloadFile(const QString &remotePath, const QString &localRootPath, const QString &relativePath,
                              qint64 remoteMtimeSecs, bool noOverwrite,
                              const DownloadPrecondition &precondition,
                              std::function<void(const DownloadResult &result)> callback) = 0;
    void downloadFile(const QString &remotePath, const QString &localRootPath, const QString &relativePath,
                      qint64 remoteMtimeSecs, bool noOverwrite,
                      std::function<void(const DownloadResult &result)> callback) {
        downloadFile(remotePath, localRootPath, relativePath, remoteMtimeSecs, noOverwrite,
                     DownloadPrecondition{}, std::move(callback));
    }
    virtual void deletePath(const QString &remotePath, bool isDir,
                            std::function<void(const DeleteResult &result)> callback) = 0;
    void deletePath(const QString &remotePath, bool isDir,
                    std::function<void(bool ok, const QString &error)> callback) {
        deletePath(remotePath, isDir, [cb = std::move(callback)](const DeleteResult &res) {
            if (cb)
                cb(res.ok, res.error);
        });
    }
};

class SynologyClient : public RemoteClient {
    Q_OBJECT

public:
    explicit SynologyClient(QObject *parent = nullptr);

    void configure(const QString &host, const QString &username, const QString &password,
                   bool verifyTls, const QString &pinnedCertSha256 = {},
                   const QString &deviceId = {}, const QString &deviceName = {}) override;
    bool isConnected() const override { return !m_sid.isEmpty(); }
    QString host() const override { return m_baseUrl; }
    QString username() const override { return m_username; }
    QString pinnedCertSha256() const override { return m_pinnedCertSha256; }
    QString pendingCertSha256() const override { return m_pendingCertSha256; }
    QString deviceId() const override { return m_deviceId; }
    bool usesDriveApi() const override { return m_useDriveApi; }

    void connectServer(const QString &otpCode,
                       std::function<void(bool ok, bool otpRequired, const QString &error)> callback) override;
    void disconnectServer(std::function<void()> callback) override;

    void listShares(std::function<void(bool ok, const QList<RemoteItem> &items, const QString &error)> callback) override;
    void listFolder(const QString &remotePath,
                    std::function<void(bool ok, const QList<RemoteItem> &items, const QString &error)> callback) override;
    void statRemoteItem(const QString &remotePath,
                        std::function<void(bool ok, bool exists, const RemoteItem &item, const QString &error)> callback) override;
    void listTree(const QString &remotePath, const QStringList &ignorePatterns,
                  std::function<void(bool ok, const SyncManifest &manifest, const QString &error)> callback) override;

    void createFolder(const QString &remotePath,
                      std::function<void(bool ok, const QString &error)> callback) override;
    using RemoteClient::uploadFile;
    void uploadFile(const QString &localRootPath, const QString &relativePath, const QString &remotePath,
                    qint64 localMtimeSecs, bool allowOverwrite,
                    std::function<void(const UploadResult &result)> callback) override;
    using RemoteClient::downloadFile;
    void downloadFile(const QString &remotePath, const QString &localRootPath, const QString &relativePath,
                      qint64 remoteMtimeSecs, bool noOverwrite,
                      const DownloadPrecondition &precondition,
                      std::function<void(const DownloadResult &result)> callback) override;
    using RemoteClient::deletePath;
    void deletePath(const QString &remotePath, bool isDir,
                    std::function<void(const DeleteResult &result)> callback) override;

    static QByteArray encodeFormFields(const QList<QPair<QString, QString>> &fields);
    static QString normalizeHost(const QString &host);
    static QString describeErrorCode(int code, bool isAuth);
    static bool isValidApiPath(const QString &path);
    static QString sanitizeHeaderFilename(const QString &name);
    static bool matchesPinnedFingerprint(const QString &expectedSha256, const QString &actualSha256);
    static bool isAllowedPinnedSslError(QSslError::SslError error);
    static QString formatFingerprint(const QString &sha256Hex);

private:
    struct ApiInfo {
        QString path;
        int maxVersion = 1;
    };

    QUrl apiUrl(const QString &apiName, const QString &fallbackPath, const QList<QPair<QString, QString>> &params) const;
    int apiVersion(const QString &apiName, int preferredMax) const;
    QNetworkRequest makeRequest(const QUrl &url) const;
    void applyTlsRequestConfig(QNetworkRequest *req) const;
    void attachTlsPolicy(QNetworkReply *reply, quint64 authGen);
    QString formatNetworkError(QNetworkReply *reply) const;
    void clearSensitiveAuth();

    void discoverApis(quint64 authGen, const QString &attemptHost, const QString &attemptUser,
                      std::function<void(bool ok, const QString &error)> callback);
    void performLogin(quint64 authGen, const QString &attemptHost, const QString &attemptUser,
                      const QString &otpCode,
                      std::function<void(bool ok, bool otpRequired, const QString &error)> callback);
    void listSharesImpl(bool retried, quint64 authGen,
                        std::function<void(bool ok, const QList<RemoteItem> &items, const QString &error)> callback);
    void listFolderPage(const QString &remotePath, int offset, QList<RemoteItem> accumulated, bool retried, quint64 authGen,
                        std::function<void(bool ok, const QList<RemoteItem> &items, const QString &error)> callback);
    void statRemoteItemImpl(const QString &remotePath, bool retried, quint64 authGen,
                            std::function<void(bool ok, bool exists, const RemoteItem &item, const QString &error)> callback);
    void statViaParentList(const QString &normPath,
                           std::function<void(bool ok, bool exists, const RemoteItem &item, const QString &error)> callback);
    void listTreeStep(const QString &rootRemote, const QStringList &ignorePatterns, QStringList pendingDirs,
                      QSet<QString> visitedDirs, SyncManifest accumulated,
                      std::function<void(bool ok, const SyncManifest &manifest, const QString &error)> callback);
    void createFolderImpl(const QString &remotePath, bool retried, quint64 authGen,
                          std::function<void(bool ok, const QString &error)> callback);
    void uploadFileImpl(const QString &localRootPath, const QString &relativePath, const QString &remotePath,
                        qint64 localMtimeSecs, bool allowOverwrite, bool retried, quint64 authGen,
                        std::function<void(const UploadResult &result)> callback);
    void downloadFileImpl(const QString &remotePath, const QString &localRootPath, const QString &relativePath,
                          qint64 remoteMtimeSecs, bool noOverwrite, const DownloadPrecondition &precondition,
                          bool retried, quint64 authGen,
                          std::function<void(const DownloadResult &result)> callback);
    void sendDeleteRequest(const QString &remotePath, bool retried, quint64 authGen,
                           std::function<void(const DeleteResult &result)> callback);
    void waitForDriveTask(const QString &taskId, const QString &deletedPath, int remainingAttempts, quint64 authGen,
                          std::function<void(const DeleteResult &result)> callback);
    QNetworkReply *postForm(const QUrl &url, const QList<QPair<QString, QString>> &fields, quint64 authGen, int timeoutMs = 60000);

    QNetworkAccessManager m_nam;
    quint64 m_authGeneration = 0;
    QString m_baseUrl;
    QString m_username;
    QString m_password;
    QString m_deviceId;
    QString m_deviceName = QStringLiteral("omadrive");
    bool m_verifyTls = true;
    bool m_useDriveApi = false;
    QString m_activeSession = QStringLiteral("FileStation");
    QString m_pinnedCertSha256;
    QString m_pendingCertSha256;
    bool m_tlsPinMismatch = false;
    bool m_tlsPinConfirmationRequired = false;
    QString m_sid;
    QString m_synoToken;
    QHash<QString, ApiInfo> m_apis;
};
