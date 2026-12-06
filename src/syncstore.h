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
    // Safely retires a task's FUSE cache: cleanly-synced files are removed,
    // while any unuploaded/modified/untracked files are moved into a private
    // recovery directory instead of being deleted. Returns recovery dir path
    // if any files were rescued, or empty string if cache was clean.
    QString retireTaskCache(const QString &taskId, const SyncManifest &manifest) const;

    QList<ActivityEvent> loadActivity(int maxCount = 200) const;
    bool saveActivity(const QList<ActivityEvent> &events, QString *error = nullptr) const;

    static bool isSafeTaskId(const QString &taskId);
    static bool isSafeLocalSyncRoot(const QString &localPath, QString *reason = nullptr);
    static bool isSafeRelativePath(const QString &relativePath);
    static QString resolveContainedPath(const QString &rootPath, const QString &relativePath);
    static quint64 deviceIdForPath(const QString &path);
    // Descriptor-anchored containment helpers (openat + O_NOFOLLOW).
    static int openContainedReadOnly(const QString &rootPath, const QString &relativePath, QString *error = nullptr);
    static int openContainedParentDir(const QString &rootPath, const QString &relativePath, bool createParents,
                                      QString *leafNameOut, QString *error = nullptr);
    static bool createContainedDir(const QString &rootPath, const QString &relativePath, QString *error = nullptr);
    static bool removeContained(const QString &rootPath, const QString &relativePath, bool isDir, QString *error = nullptr);
    static bool copyContainedFileAtomically(const QString &rootPath, const QString &srcRelPath,
                                            const QString &dstRelPath, QString *error = nullptr);
    static QString sha256ContainedFile(const QString &rootPath, const QString &relativePath, qint64 *sizeOut = nullptr);
    static bool statContainedFile(const QString &rootPath, const QString &relativePath,
                                  qint64 *mtimeSecsOut = nullptr, quint64 *inodeOut = nullptr,
                                  qint64 *ctimeNsOut = nullptr);
    static bool ensurePrivateDir(const QString &path);
    static bool isIgnored(const QString &relativePath, const QStringList &patterns);
    static LocalScanResult scanLocalDirectory(const QString &rootPath, const QStringList &ignorePatterns);
    static SyncStats computeStats(const SyncManifest &manifest);

private:
    bool writeJsonAtomically(const QString &path, const QByteArray &data, QString *error) const;

    QString m_configDir;
    QString m_cacheDir;
};
