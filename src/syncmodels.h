#pragma once

#include <QDateTime>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

enum class SyncDirection {
    TwoWay,
    DownloadOnly,
    UploadOnly,
};

enum class ConflictPolicy {
    KeepBoth,
    PreferLocal,
    PreferRemote,
};

enum class HydrationState {
    Online,
    Hydrated,
    Pinned,
};

struct ServerConfig {
    QString host;
    QString username;
    QString deviceName = QStringLiteral("omadrive");
    bool verifyTls = true;
    QString pinnedCertSha256;
    bool autoSync = true;
    int remoteCheckSeconds = 30;

    bool isConfigured() const { return !host.trimmed().isEmpty() && !username.trimmed().isEmpty(); }
    QJsonObject toJson() const;
    static ServerConfig fromJson(const QJsonObject &obj);
};

struct SyncTask {
    QString id;
    QString name;
    QString localPath;
    QString remotePath;
    SyncDirection direction = SyncDirection::TwoWay;
    ConflictPolicy conflictPolicy = ConflictPolicy::KeepBoth;
    bool smartSync = true;
    bool mountOnDemand = false;
    int offloadAfterDays = 30;
    int cacheQuotaMB = 0;
    QStringList ignorePatterns;
    bool paused = false;
    QString lastSyncAt;
    QString lastStatus = QStringLiteral("idle");
    QString lastError;

    static QStringList defaultIgnorePatterns();
    QJsonObject toJson() const;
    static SyncTask fromJson(const QJsonObject &obj);
};

struct SyncEntry {
    QString relativePath;
    bool isDir = false;
    qint64 size = 0;
    qint64 localMtime = 0;
    qint64 remoteMtime = 0;
    HydrationState state = HydrationState::Hydrated;
    qint64 lastAccessedAt = 0;
    QString contentSha256 = {};
    quint64 localInode = 0;
    qint64 localCtimeNs = 0;
    QString remoteFileId = {};
    qint64 remoteSyncId = 0;
    QString remoteVersionId = {};
    QString remoteHash = {};

    QJsonObject toJson() const;
    static SyncEntry fromJson(const QString &relPath, const QJsonObject &obj);
};

struct ManifestBinding {
    QString host;
    QString username;
    QString localPath;
    QString remotePath;
    quint64 rootDeviceId = 0;

    bool isEmpty() const { return host.isEmpty() && username.isEmpty() && localPath.isEmpty() && remotePath.isEmpty(); }
    bool matches(const ManifestBinding &other) const {
        return host == other.host && username == other.username
            && localPath == other.localPath && remotePath == other.remotePath;
    }
    QJsonObject toJson() const;
    static ManifestBinding fromJson(const QJsonObject &obj);
};

using SyncManifest = QHash<QString, SyncEntry>;

struct LocalScanResult {
    SyncManifest entries;
    bool complete = false;
    QString error;
};

struct ActivityEvent {
    QString timestamp;
    QString taskId;
    QString taskName;
    QString action;
    QString relativePath;
    qint64 size = 0;
    QString detail;
    bool isError = false;

    QJsonObject toJson() const;
    static ActivityEvent fromJson(const QJsonObject &obj);
};

struct RemoteItem {
    QString name;
    QString path;
    bool isDir = false;
    qint64 size = 0;
    qint64 mtime = 0;
    QString fileId = {};
    qint64 syncId = 0;
    QString versionId = {};
    QString remoteHash = {};
};

struct SyncStats {
    int totalFiles = 0;
    int onlineFiles = 0;
    int hydratedFiles = 0;
    int pinnedFiles = 0;
    qint64 totalRemoteBytes = 0;
    qint64 localCachedBytes = 0;
};

QString syncDirectionToString(SyncDirection dir);
SyncDirection syncDirectionFromString(const QString &value);
QString conflictPolicyToString(ConflictPolicy policy);
ConflictPolicy conflictPolicyFromString(const QString &value);
QString hydrationStateToString(HydrationState state);
HydrationState hydrationStateFromString(const QString &value);
QString normalizeRemotePath(const QString &path);
QString formatByteSize(qint64 bytes);
