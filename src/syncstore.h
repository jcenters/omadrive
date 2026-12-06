#pragma once

#include <QList>
#include <QLockFile>
#include <QString>
#include <QStringList>
#include <memory>

#include "syncmodels.h"

class SyncStore {
public:
    explicit SyncStore(const QString &configDir = {}, const QString &cacheDir = {});

    QString configDir() const { return m_configDir; }
    QString cacheDir() const { return m_cacheDir; }
    QString cacheDirForTask(const QString &taskId) const;
    QString storageRoot(const SyncTask &task) const;

    bool loadConfig(ServerConfig *server, QList<SyncTask> *tasks, QString *error = nullptr) const;
    bool saveConfig(const ServerConfig &server, const QList<SyncTask> &tasks, QString *error = nullptr) const;

    std::unique_ptr<QLockFile> lockTask(const QString &taskId, int timeoutMs = 5000) const;
    SyncManifest loadManifest(const QString &taskId, ManifestBinding *bindingOut = nullptr) const;
    bool saveManifest(const QString &taskId, const SyncManifest &manifest,
                      const ManifestBinding &binding = {}, QString *error = nullptr) const;
    void removeManifest(const QString &taskId) const;
    void removeTaskCache(const QString &taskId) const;

    QList<ActivityEvent> loadActivity(int maxCount = 200) const;
    bool saveActivity(const QList<ActivityEvent> &events, QString *error = nullptr) const;

    static bool isSafeTaskId(const QString &taskId);
    static bool isSafeLocalSyncRoot(const QString &localPath, QString *reason = nullptr);
    static bool isSafeRelativePath(const QString &relativePath);
    static QString resolveContainedPath(const QString &rootPath, const QString &relativePath);
    // Opens a regular file inside rootPath via step-by-step openat(O_NOFOLLOW)
    // from an O_DIRECTORY root fd, preventing TOCTOU symlink escapes.
    // Returns a valid file descriptor (caller closes) or -1 on failure.
    static int openContainedReadOnly(const QString &rootPath, const QString &relativePath, QString *error = nullptr);
    static QString sha256ContainedFile(const QString &rootPath, const QString &relativePath, qint64 *sizeOut = nullptr);
    static bool ensurePrivateDir(const QString &path);
    static bool isIgnored(const QString &relativePath, const QStringList &patterns);
    static SyncManifest scanLocalDirectory(const QString &rootPath, const QStringList &ignorePatterns);
    static SyncStats computeStats(const SyncManifest &manifest);

private:
    bool writeJsonAtomically(const QString &path, const QByteArray &data, QString *error) const;

    QString m_configDir;
    QString m_cacheDir;
};
