#pragma once

#include <QEventLoopLocker>
#include <QFileSystemWatcher>
#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>
#include <functional>
#include <memory>

#include "syncmodels.h"
#include "syncstore.h"
#include "synologyclient.h"

struct SyncAction {
    enum class Kind {
        CreateRemoteDir,
        CreateLocalDir,
        TrackOnlineDir,
        TrackOnlineFile,
        UpdateOnlineMeta,
        UploadFile,
        DownloadFile,
        DeleteRemote,
        DeleteLocal,
        ResolveConflictKeepBoth,
        AdoptExisting,
        ForgetBaseline,
    };

    Kind kind = Kind::AdoptExisting;
    QString relativePath;
    bool isDir = false;
    qint64 size = 0;
    qint64 localMtime = 0;
    qint64 remoteMtime = 0;
    HydrationState targetState = HydrationState::Hydrated;
    QString remoteFileId = {};
    qint64 remoteSyncId = 0;
    QString remoteVersionId = {};
    QString remoteHash = {};
    bool expectedRemoteExists = false;
    qint64 expectedRemoteSize = 0;
    qint64 expectedRemoteMtime = 0;

    static QString kindToString(Kind k);
};

struct SyncSummary {
    int uploaded = 0;
    int downloaded = 0;
    int trackedOnline = 0;
    int deletedRemote = 0;
    int deletedLocal = 0;
    int conflicts = 0;
    int offloaded = 0;
    int errors = 0;
    QList<SyncAction> plannedActions;
};

class SyncEngine : public QObject {
    Q_OBJECT

public:
    explicit SyncEngine(SyncStore *store, RemoteClient *client, QObject *parent = nullptr);

    // Pure planners for deterministic unit testing and dry runs.
    static QList<SyncAction> plan(const SyncTask &task, const SyncManifest &baseline,
                                  const SyncManifest &local, const SyncManifest &remote,
                                  const QSet<QString> &explicitDeletes = {});
    static QStringList planOffloads(const SyncTask &task, const SyncManifest &manifest,
                                    const SyncManifest &local, qint64 nowEpochSecs,
                                    const QString &rootPath = {});
    static QString conflictCopyName(const QString &relativePath, const QDateTime &when, int attempt = 0);
    static bool checkMassDeleteBreaker(const SyncManifest &baseline, const QList<SyncAction> &actions,
                                       int maxDeletes, int *plannedDeletesOut = nullptr, int *trackedFilesOut = nullptr);

    using ActiveWriterChecker = std::function<bool(const QString &taskId, const QString &relativePath)>;
    void setActiveWriterChecker(ActiveWriterChecker checker) { m_activeWriterChecker = std::move(checker); }

    bool isSyncing() const { return m_syncing; }
    QString currentTaskId() const { return m_currentTaskId; }
    QString currentFile() const { return m_currentFile; }
    int completedSteps() const { return m_completedSteps; }
    int totalSteps() const { return m_totalSteps; }

    void syncTask(const SyncTask &task, bool dryRun,
                  std::function<void(bool ok, const SyncSummary &summary, const QString &error)> callback = {},
                  bool allowMassDelete = false, int maxDeletes = 10);

    // Smart Sync actions on individual files.
    void hydrateFile(const SyncTask &task, const QString &relativePath,
                     std::function<void(bool ok, const QString &localFilePath, const QString &error)> callback = {});
    bool offloadFile(const SyncTask &task, const QString &relativePath, QString *error = nullptr);
    void pinFile(const SyncTask &task, const QString &relativePath, bool pinned,
                 std::function<void(bool ok, const QString &error)> callback = {});
    int runAutoOffload(const SyncTask &task, qint64 nowEpochSecs = 0);
    void touchFileAccess(const SyncTask &task, const QString &relativePath, qint64 nowEpochSecs = 0);

    // Reactive local file watching.
    void watchTasks(const QList<SyncTask> &tasks);

signals:
    void syncingChanged();
    void progressChanged();
    void localChangeDetected(const QString &taskId);
    void manifestChanged(const QString &taskId);
    void activityLogged(const ActivityEvent &event);

private:
    ManifestBinding bindingForTask(const SyncTask &task, const QString &rootPath) const;
    bool offloadFileLocked(const SyncTask &task, const QString &relativePath, QString *error);
    int runAutoOffloadLocked(const SyncTask &task, qint64 nowEpochSecs = 0);
    void executeActions(const SyncTask &task, const ManifestBinding &binding, quint64 generation,
                        const QList<SyncAction> &actions, int index,
                        SyncManifest manifest, SyncSummary summary,
                        std::shared_ptr<QEventLoopLocker> locker,
                        std::shared_ptr<QLockFile> taskLock,
                        std::function<void(bool ok, const SyncSummary &summary, const QString &error)> callback);
    void logEvent(const SyncTask &task, const QString &action, const QString &relativePath,
                  qint64 size, const QString &detail = {}, bool isError = false);
    void registerWatchSubtree(const QString &taskId, const QString &rootPath);
    QString remoteFullPath(const SyncTask &task, const QString &relativePath) const;
    QString localFullPath(const SyncTask &task, const QString &relativePath) const;

    SyncStore *m_store = nullptr;
    RemoteClient *m_client = nullptr;
    bool m_syncing = false;
    quint64 m_syncGeneration = 0;
    QString m_currentTaskId;
    QString m_currentFile;
    int m_completedSteps = 0;
    int m_totalSteps = 0;

    QFileSystemWatcher m_watcher;
    QHash<QString, QString> m_watchPathToTaskId;
    QSet<QString> m_pendingChangedTasks;
    QTimer m_watchDebounce;
    bool m_suppressWatch = false;
    ActiveWriterChecker m_activeWriterChecker;
};
