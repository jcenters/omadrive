#pragma once

#include <QList>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

#include "credentials.h"
#include "filepicker.h"
#include "servicemanager.h"
#include "smartmount.h"
#include "syncengine.h"
#include "syncmodels.h"
#include "syncstore.h"
#include "synologyclient.h"

class Backend : public QObject {
    Q_OBJECT

    Q_PROPERTY(bool connected READ connected NOTIFY connectionChanged)
    Q_PROPERTY(bool connecting READ connecting NOTIFY connectionChanged)
    Q_PROPERTY(bool configured READ configured NOTIFY connectionChanged)
    Q_PROPERTY(QString serverHost READ serverHost NOTIFY connectionChanged)
    Q_PROPERTY(QString serverUsername READ serverUsername NOTIFY connectionChanged)
    Q_PROPERTY(bool verifyTls READ verifyTls NOTIFY connectionChanged)
    Q_PROPERTY(bool autoSync READ autoSync NOTIFY connectionChanged)
    Q_PROPERTY(int remoteCheckSeconds READ remoteCheckSeconds NOTIFY connectionChanged)
    Q_PROPERTY(bool otpRequired READ otpRequired NOTIFY connectionChanged)
    Q_PROPERTY(QString connectionError READ connectionError NOTIFY connectionChanged)
    Q_PROPERTY(QString pendingCertFingerprint READ pendingCertFingerprint NOTIFY connectionChanged)
    Q_PROPERTY(QString pinnedCertFingerprint READ pinnedCertFingerprint NOTIFY connectionChanged)

    Q_PROPERTY(bool syncing READ syncing NOTIFY syncStateChanged)
    Q_PROPERTY(bool allPaused READ allPaused NOTIFY tasksChanged)
    Q_PROPERTY(QString currentFile READ currentFile NOTIFY syncStateChanged)
    Q_PROPERTY(int completedSteps READ completedSteps NOTIFY syncStateChanged)
    Q_PROPERTY(int totalSteps READ totalSteps NOTIFY syncStateChanged)

    Q_PROPERTY(QVariantList tasks READ tasks NOTIFY tasksChanged)
    Q_PROPERTY(int selectedTaskIndex READ selectedTaskIndex WRITE setSelectedTaskIndex NOTIFY selectedTaskChanged)
    Q_PROPERTY(QVariantMap selectedTask READ selectedTask NOTIFY selectedTaskChanged)
    Q_PROPERTY(QVariantList selectedFiles READ selectedFiles NOTIFY selectedFilesChanged)
    Q_PROPERTY(QVariantList activity READ activity NOTIFY activityChanged)

    Q_PROPERTY(QString remoteBrowsePath READ remoteBrowsePath NOTIFY remoteBrowseChanged)
    Q_PROPERTY(QVariantList remoteBrowseItems READ remoteBrowseItems NOTIFY remoteBrowseChanged)
    Q_PROPERTY(bool remoteBrowseBusy READ remoteBrowseBusy NOTIFY remoteBrowseChanged)
    Q_PROPERTY(QString remoteBrowseError READ remoteBrowseError NOTIFY remoteBrowseChanged)

    Q_PROPERTY(bool fuseAvailable READ fuseAvailable CONSTANT)
    Q_PROPERTY(QString architecture READ architecture CONSTANT)
    Q_PROPERTY(bool serviceAvailable READ serviceAvailable NOTIFY serviceChanged)
    Q_PROPERTY(bool serviceEnabled READ serviceEnabled NOTIFY serviceChanged)
    Q_PROPERTY(bool serviceActive READ serviceActive NOTIFY serviceChanged)
    Q_PROPERTY(bool serviceBusy READ serviceBusy NOTIFY serviceChanged)

    Q_PROPERTY(QString notice READ notice NOTIFY bannerChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY bannerChanged)
    Q_PROPERTY(bool windowActive READ windowActive WRITE setWindowActive NOTIFY windowActiveChanged)

public:
    explicit Backend(const QString &configDir = {}, const QString &cacheDir = {},
                     RemoteClient *client = nullptr, CredentialStore *credentials = nullptr,
                     FilePicker *picker = nullptr, ServiceManager *serviceManager = nullptr,
                     bool autoConnectOnStart = true, QObject *parent = nullptr);
    ~Backend() override;

    bool connected() const;
    bool connecting() const { return m_connecting; }
    bool configured() const { return m_server.isConfigured(); }
    QString serverHost() const { return m_server.host; }
    QString serverUsername() const { return m_server.username; }
    bool verifyTls() const { return m_server.verifyTls; }
    bool autoSync() const { return m_server.autoSync; }
    int remoteCheckSeconds() const { return m_server.remoteCheckSeconds; }
    bool otpRequired() const { return m_otpRequired; }
    QString connectionError() const { return m_connectionError; }
    QString pendingCertFingerprint() const;
    QString pinnedCertFingerprint() const;

    bool syncing() const { return m_engine->isSyncing(); }
    bool allPaused() const;
    QString currentFile() const { return m_engine->currentFile(); }
    int completedSteps() const { return m_engine->completedSteps(); }
    int totalSteps() const { return m_engine->totalSteps(); }

    QVariantList tasks() const { return m_tasksVariant; }
    int selectedTaskIndex() const { return m_selectedTaskIndex; }
    void setSelectedTaskIndex(int index);
    QVariantMap selectedTask() const;
    QVariantList selectedFiles() const { return m_selectedFiles; }
    QVariantList activity() const { return m_activityVariant; }

    QString remoteBrowsePath() const { return m_remoteBrowsePath; }
    QVariantList remoteBrowseItems() const { return m_remoteBrowseItems; }
    bool remoteBrowseBusy() const { return m_remoteBrowseBusy; }
    QString remoteBrowseError() const { return m_remoteBrowseError; }

    bool fuseAvailable() const { return SmartMount::isAvailable(); }
    QString architecture() const;
    bool serviceAvailable() const { return m_service->available(); }
    bool serviceEnabled() const { return m_service->enabled(); }
    bool serviceActive() const { return m_service->active(); }
    bool serviceBusy() const { return m_service->busy(); }

    QString notice() const { return m_notice; }
    QString errorMessage() const { return m_errorMessage; }
    bool windowActive() const { return m_windowActive; }
    void setWindowActive(bool active);

    // Direct C++ accessors for CLI and tests.
    SyncStore *store() { return &m_store; }
    SyncEngine *engine() { return m_engine; }
    SmartMount *smartMount() { return m_mount; }
    RemoteClient *client() { return m_client; }
    ServiceManager *serviceManager() { return m_service; }
    const ServerConfig &serverConfig() const { return m_server; }
    const QList<SyncTask> &taskList() const { return m_tasks; }
    const QList<ActivityEvent> &activityList() const { return m_activity; }
    void connectStoredCredentials(std::function<void(bool ok, const QString &error)> callback = {});

    Q_INVOKABLE void connectNas(const QString &host, const QString &username, const QString &password,
                                const QString &otpCode, bool verifyTls, bool trustPendingCert = false);
    Q_INVOKABLE void clearPendingCert();
    Q_INVOKABLE void disconnectNas();
    Q_INVOKABLE void addOrUpdateTask(const QString &id, const QString &name, const QString &localPath,
                                     const QString &remotePath, const QString &direction,
                                     const QString &conflictPolicy, bool smartSync, bool mountOnDemand,
                                     int offloadAfterDays, int cacheQuotaMB, const QString &ignoreText);
    Q_INVOKABLE void removeTask(const QString &id);
    Q_INVOKABLE void syncNow();
    Q_INVOKABLE void syncAll();
    Q_INVOKABLE void syncTaskById(const QString &id);
    Q_INVOKABLE void togglePauseTask(const QString &id);
    Q_INVOKABLE void togglePauseAll();
    Q_INVOKABLE void openLocalFolder(const QString &id);
    Q_INVOKABLE void pickLocalFolder(const QString &initialPath = {});
    Q_INVOKABLE void browseRemote(const QString &path = {});
    Q_INVOKABLE void browseRemoteUp();

    Q_INVOKABLE void hydrateFile(const QString &taskId, const QString &relativePath);
    Q_INVOKABLE void offloadFile(const QString &taskId, const QString &relativePath);
    Q_INVOKABLE void togglePinFile(const QString &taskId, const QString &relativePath);
    Q_INVOKABLE void offloadUnusedNow(const QString &taskId);
    Q_INVOKABLE void openSyncedFile(const QString &taskId, const QString &relativePath);

    Q_INVOKABLE void toggleBackgroundService();
    Q_INVOKABLE void clearError();
    Q_INVOKABLE void clearNotice();

    // Used by daemon mode to keep remote sync checks running headlessly.
    void enableDaemonMode();

signals:
    void connectionChanged();
    void syncStateChanged();
    void tasksChanged();
    void selectedTaskChanged();
    void selectedFilesChanged();
    void activityChanged();
    void remoteBrowseChanged();
    void serviceChanged();
    void bannerChanged();
    void windowActiveChanged();
    void localFolderPicked(const QString &path);
    void connectFinished(bool ok);

private:
    int findTaskIndex(const QString &id) const;
    bool reloadConfigFromDisk();
    void rebuildTasksVariant();
    void rebuildSelectedFiles();
    void rebuildActivityVariant();
    void saveState();
    void appendActivity(const ActivityEvent &ev);
    void setNotice(const QString &text);
    void setError(const QString &text);
    void drainSyncQueue();
    void updateRemoteTimer();
    void reconcileMounts();

    SyncStore m_store;
    RemoteClient *m_client = nullptr;
    CredentialStore *m_credentials = nullptr;
    FilePicker *m_picker = nullptr;
    ServiceManager *m_service = nullptr;
    SyncEngine *m_engine = nullptr;
    SmartMount *m_mount = nullptr;

    ServerConfig m_server;
    QList<SyncTask> m_tasks;
    QList<ActivityEvent> m_activity;
    QVariantList m_tasksVariant;
    QVariantList m_selectedFiles;
    QVariantList m_activityVariant;

    int m_selectedTaskIndex = -1;
    bool m_connecting = false;
    quint64 m_connectGeneration = 0;
    bool m_otpRequired = false;
    QString m_connectionError;
    QString m_pendingCertSha256;
    QString m_pendingCertHost;

    QString m_remoteBrowsePath = QStringLiteral("/");
    QVariantList m_remoteBrowseItems;
    bool m_remoteBrowseBusy = false;
    QString m_remoteBrowseError;

    QString m_notice;
    QString m_errorMessage;
    bool m_windowActive = true;
    bool m_daemonMode = false;

    QStringList m_syncQueue;
    QTimer m_remoteCheckTimer;
};
