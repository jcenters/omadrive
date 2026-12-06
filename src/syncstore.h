#pragma once

#include <QList>
#include <QString>
#include <QStringList>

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

    SyncManifest loadManifest(const QString &taskId) const;
    bool saveManifest(const QString &taskId, const SyncManifest &manifest, QString *error = nullptr) const;
    void removeManifest(const QString &taskId) const;

    QList<ActivityEvent> loadActivity(int maxCount = 200) const;
    bool saveActivity(const QList<ActivityEvent> &events, QString *error = nullptr) const;

    static bool isSafeTaskId(const QString &taskId);
    static bool isSafeLocalSyncRoot(const QString &localPath, QString *reason = nullptr);
    static bool isSafeRelativePath(const QString &relativePath);
    static QString resolveContainedPath(const QString &rootPath, const QString &relativePath);
    static bool ensurePrivateDir(const QString &path);
    static bool isIgnored(const QString &relativePath, const QStringList &patterns);
    static SyncManifest scanLocalDirectory(const QString &rootPath, const QStringList &ignorePatterns);
    static SyncStats computeStats(const SyncManifest &manifest);

private:
    bool writeJsonAtomically(const QString &path, const QByteArray &data, QString *error) const;

    QString m_configDir;
    QString m_cacheDir;
};
