#pragma once

#include <QDateTime>
#include <QList>
#include <QLockFile>
#include <QSet>
#include <QString>
#include <QStringList>
#include <functional>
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
    std::unique_ptr<QLockFile> lockConfig(int timeoutMs = 5000) const;
    bool mutateConfig(const std::function<bool(ServerConfig *, QList<SyncTask> *)> &fn,
                      QString *error = nullptr) const;
    bool updateTaskStatus(const QString &taskId, const QString &lastSyncAt, const QString &lastStatus,
                          const QString &lastError, QString *error = nullptr) const;

    std::unique_ptr<QLockFile> lockTask(const QString &taskId, int timeoutMs = 5000) const;
    SyncManifest loadManifest(const QString &taskId, ManifestBinding *bindingOut = nullptr) const;
    bool saveManifest(const QString &taskId, const SyncManifest &manifest,
                      const ManifestBinding &binding = {}, QString *error = nullptr) const;
    bool removeManifest(const QString &taskId, QString *error = nullptr) const;

    // Explicit FUSE user-deletion tombstones so cache disappearance triggers
    // re-hydration instead of propagating a NAS delete.
    QSet<QString> loadPendingDeletes(const QString &taskId) const;
    bool recordPendingDelete(const QString &taskId, const QString &relativePath, QString *error = nullptr) const;
    bool clearPendingDelete(const QString &taskId, const QString &relativePath, QString *error = nullptr) const;

    // Safely retires a task's FUSE cache: cleanly-synced files are removed,
    // while any unuploaded/modified/untracked/non-regular files are moved into
    // a private recovery directory instead of being deleted. Returns recovery
    // dir path if any files were rescued, or empty string if cache was clean.
    QString retireTaskCache(const QString &taskId, const SyncManifest &manifest) const;
    // Acquires the per-task lock, verifies/retires the cache against the
    // on-disk manifest, and removes state files under the same lock. Returns
    // false (retaining both cache and manifest) if the task is locked.
    bool retireTaskState(const QString &taskId, QString *rescuedPathOut = nullptr,
                         QString *error = nullptr) const;

    QList<ActivityEvent> loadActivity(int maxCount = 200) const;
    bool saveActivity(const QList<ActivityEvent> &events, QString *error = nullptr) const;

    static bool isSafeTaskId(const QString &taskId);
    static bool isSafeLocalSyncRoot(const QString &localPath, QString *reason = nullptr);
    static bool isSafeRelativePath(const QString &relativePath);
    static QString conflictCopyPath(const QString &relativePath, const QDateTime &when, int attempt = 0);
    static QString resolveContainedPath(const QString &rootPath, const QString &relativePath);
    static quint64 deviceIdForPath(const QString &path);
    // Descriptor-anchored containment helpers (openat + O_NOFOLLOW).
    static bool atomicRenameAt(int parentFd, const char *oldName, const char *newName,
                               bool noOverwrite, int *errnoOut = nullptr);
    static int openContainedReadOnly(const QString &rootPath, const QString &relativePath, QString *error = nullptr);
    static int openContainedParentDir(const QString &rootPath, const QString &relativePath, bool createParents,
                                      QString *leafNameOut, QString *error = nullptr);
    static bool createContainedDir(const QString &rootPath, const QString &relativePath, QString *error = nullptr);
    static bool removeContained(const QString &rootPath, const QString &relativePath, bool isDir, QString *error = nullptr);
    static bool copyContainedFileAtomically(const QString &rootPath, const QString &srcRelPath,
                                            const QString &dstRelPath, QString *error = nullptr,
                                            bool noOverwrite = true, int *errnoOut = nullptr);
    static QString sha256ContainedFile(const QString &rootPath, const QString &relativePath, qint64 *sizeOut = nullptr);
    static bool statContainedFile(const QString &rootPath, const QString &relativePath,
                                  qint64 *mtimeSecsOut = nullptr, quint64 *inodeOut = nullptr,
                                  qint64 *ctimeNsOut = nullptr, qint64 *sizeOut = nullptr);
    static bool ensurePrivateDir(const QString &path);
    static bool isIgnored(const QString &relativePath, const QStringList &patterns);
    static LocalScanResult scanLocalDirectory(const QString &rootPath, const QStringList &ignorePatterns);
    static SyncStats computeStats(const SyncManifest &manifest);

private:
    bool writeJsonAtomically(const QString &path, const QByteArray &data, QString *error) const;

    QString m_configDir;
    QString m_cacheDir;
};
