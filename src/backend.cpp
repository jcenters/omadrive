#include "backend.h"

#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QSysInfo>
#include <QUrl>
#include <QUuid>
#include <algorithm>

#include "portalfilepicker.h"

Backend::Backend(const QString &configDir, const QString &cacheDir,
                 RemoteClient *client, CredentialStore *credentials,
                 FilePicker *picker, ServiceManager *serviceManager,
                 bool autoConnectOnStart, QObject *parent)
    : QObject(parent),
      m_store(configDir, cacheDir),
      m_client(client ? client : new SynologyClient(this)),
      m_credentials(credentials ? credentials : new SystemCredentialStore({}, true, false, this)),
      m_picker(picker ? picker : new PortalFilePicker(this)),
      m_service(serviceManager ? serviceManager : new ServiceManager({}, {}, {}, this)),
      m_engine(new SyncEngine(&m_store, m_client, this)),
      m_mount(new SmartMount(&m_store, m_engine, this)) {
    QString err;
    m_store.loadConfig(&m_server, &m_tasks, &err);
    m_activity = m_store.loadActivity();
    if (!m_tasks.isEmpty())
        m_selectedTaskIndex = 0;

    m_engine->setActiveWriterChecker([this](const QString &taskId, const QString &relativePath) {
        return m_mount && m_mount->hasActiveWriter(taskId, relativePath);
    });

    connect(m_engine, &SyncEngine::syncingChanged, this, &Backend::syncStateChanged);
    connect(m_engine, &SyncEngine::progressChanged, this, &Backend::syncStateChanged);
    connect(m_engine, &SyncEngine::activityLogged, this, &Backend::appendActivity);
    connect(m_engine, &SyncEngine::manifestChanged, this, [this](const QString &) {
        rebuildTasksVariant();
        rebuildSelectedFiles();
    });
    connect(m_engine, &SyncEngine::localChangeDetected, this, [this](const QString &taskId) {
        reloadConfigFromDisk();
        if (!m_server.autoSync || !connected())
            return;
        const int idx = findTaskIndex(taskId);
        if (idx >= 0 && !m_tasks.at(idx).paused)
            syncTaskById(taskId);
    });

    connect(m_picker, &FilePicker::directorySelected, this, &Backend::localFolderPicked);
    connect(m_picker, &FilePicker::failed, this, &Backend::setError);

    connect(m_service, &ServiceManager::changed, this, &Backend::serviceChanged);
    connect(m_mount, &SmartMount::mountStateChanged, this, [this](const QString &, bool) {
        rebuildTasksVariant();
        emit selectedTaskChanged();
    });

    connect(&m_remoteCheckTimer, &QTimer::timeout, this, [this]() {
        reloadConfigFromDisk();
        m_engine->watchTasks(m_tasks);
        reconcileMounts();
        updateRemoteTimer();
        if (connected() && !syncing() && m_server.autoSync)
            syncAll();
    });

    rebuildTasksVariant();
    rebuildSelectedFiles();
    rebuildActivityVariant();
    m_engine->watchTasks(m_tasks);
    if (!serviceManager)
        m_service->refresh();

    if (autoConnectOnStart && m_server.isConfigured())
        connectStoredCredentials();
}

Backend::~Backend() {
    m_mount->unmountAll();
}

bool Backend::connected() const {
    return m_client && m_client->isConnected();
}

bool Backend::allPaused() const {
    if (m_tasks.isEmpty())
        return false;
    for (const SyncTask &t : m_tasks) {
        if (!t.paused)
            return false;
    }
    return true;
}

QString Backend::architecture() const {
    return QSysInfo::currentCpuArchitecture();
}

void Backend::setSelectedTaskIndex(int index) {
    if (m_tasks.isEmpty())
        index = -1;
    else
        index = qBound(0, index, static_cast<int>(m_tasks.size()) - 1);

    if (m_selectedTaskIndex == index)
        return;
    m_selectedTaskIndex = index;
    emit selectedTaskChanged();
    rebuildSelectedFiles();
}

QVariantMap Backend::selectedTask() const {
    if (m_selectedTaskIndex < 0 || m_selectedTaskIndex >= m_tasksVariant.size())
        return {};
    return m_tasksVariant.at(m_selectedTaskIndex).toMap();
}

void Backend::setWindowActive(bool active) {
    if (m_windowActive == active)
        return;
    m_windowActive = active;
    emit windowActiveChanged();
    updateRemoteTimer();
}

void Backend::enableDaemonMode() {
    m_daemonMode = true;
    reconcileMounts();
    updateRemoteTimer();
}

void Backend::updateRemoteTimer() {
    // Only poll the NAS for remote changes when connected, autoSync is on,
    // and either the window is active or we're running as the headless daemon.
    const bool shouldPoll = connected() && m_server.autoSync && !m_tasks.isEmpty() && !allPaused()
        && (m_windowActive || m_daemonMode);
    if (shouldPoll) {
        m_remoteCheckTimer.setInterval(qMax(10, m_server.remoteCheckSeconds) * 1000);
        if (!m_remoteCheckTimer.isActive())
            m_remoteCheckTimer.start();
    } else {
        m_remoteCheckTimer.stop();
    }
}

void Backend::reconcileMounts() {
    if (!SmartMount::isAvailable())
        return;

    QSet<QString> wanted;
    for (const SyncTask &task : m_tasks) {
        if (task.smartSync && task.mountOnDemand && !task.paused) {
            wanted.insert(task.id);
            if (!m_mount->isMounted(task.id)) {
                QString err;
                if (!m_mount->mountTask(task, &err))
                    setError(err);
            }
        }
    }
    for (const SyncTask &task : m_tasks) {
        if (!wanted.contains(task.id) && m_mount->isMounted(task.id))
            m_mount->unmountTask(task.id);
    }
}

void Backend::connectStoredCredentials(std::function<void(bool ok, const QString &error)> callback) {
    reloadConfigFromDisk();
    if (!m_server.isConfigured()) {
        if (callback)
            callback(false, tr("No Synology NAS is configured."));
        return;
    }

    const quint64 gen = ++m_connectGeneration;
    const ServerConfig targetServer = m_server;
    m_connecting = true;
    m_connectionError.clear();
    emit connectionChanged();

    m_credentials->loadPassword(targetServer.host, targetServer.username,
                                [this, gen, targetServer, callback](const QString &password, const QString &) {
        if (gen != m_connectGeneration) {
            if (callback)
                callback(false, tr("Connection attempt was superseded."));
            return;
        }
        if (password.isEmpty()) {
            m_connecting = false;
            emit connectionChanged();
            if (callback)
                callback(false, tr("Enter your NAS password to reconnect."));
            return;
        }
        m_credentials->loadPassword(targetServer.host, QStringLiteral("did:") + targetServer.username,
                                    [this, gen, targetServer, pwCopy = QString(password), callback](const QString &deviceId, const QString &) mutable {
            if (gen != m_connectGeneration) {
                pwCopy.fill(QChar('\0'));
                if (callback)
                    callback(false, tr("Connection attempt was superseded."));
                return;
            }
            const QString effDevName = targetServer.deviceName.trimmed().isEmpty()
                ? QStringLiteral("omadrive")
                : targetServer.deviceName.trimmed();
            m_client->configure(targetServer.host, targetServer.username, pwCopy, targetServer.verifyTls,
                                targetServer.pinnedCertSha256, deviceId, effDevName);
            pwCopy.fill(QChar('\0'));
            m_client->connectServer({}, [this, gen, targetServer, callback](bool ok, bool otpReq, const QString &err) {
                if (gen != m_connectGeneration) {
                    if (callback)
                        callback(false, tr("Connection attempt was superseded."));
                    return;
                }
                m_connecting = false;
                m_otpRequired = otpReq;
                m_connectionError = ok ? QString() : err;
                if (ok && !targetServer.verifyTls && !m_client->pinnedCertSha256().isEmpty()
                    && targetServer.pinnedCertSha256 != m_client->pinnedCertSha256()) {
                    const QString newPin = m_client->pinnedCertSha256();
                    m_store.mutateConfig([&](ServerConfig *srv, QList<SyncTask> *) {
                        if (SynologyClient::normalizeHost(srv->host) == SynologyClient::normalizeHost(targetServer.host)
                            && srv->username == targetServer.username) {
                            srv->pinnedCertSha256 = newPin;
                            return true;
                        }
                        return false;
                    });
                    reloadConfigFromDisk();
                }
                emit connectionChanged();
                updateRemoteTimer();
                if (ok)
                    reconcileMounts();
                if (callback)
                    callback(ok, err);
            });
        });
    });
}

QString Backend::pendingCertFingerprint() const {
    return m_pendingCertSha256.isEmpty() ? QString() : SynologyClient::formatFingerprint(m_pendingCertSha256);
}

QString Backend::pinnedCertFingerprint() const {
    return m_server.pinnedCertSha256.isEmpty() ? QString() : SynologyClient::formatFingerprint(m_server.pinnedCertSha256);
}

void Backend::clearPendingCert() {
    if (m_pendingCertSha256.isEmpty() && m_pendingCertHost.isEmpty())
        return;
    m_pendingCertSha256.clear();
    m_pendingCertHost.clear();
    emit connectionChanged();
}

void Backend::connectNas(const QString &host, const QString &username, const QString &password,
                         const QString &otpCode, bool verifyTls, bool trustPendingCert) {
    const QString normHost = SynologyClient::normalizeHost(host);
    const QString user = username.trimmed();
    if (normHost.isEmpty()) {
        m_connectionError = tr("Enter a valid https:// or http:// NAS address.");
        emit connectionChanged();
        emit connectFinished(false);
        return;
    }
    if (m_engine->isSyncing()) {
        m_connectionError = tr("Wait for the current sync to finish before making this change.");
        emit connectionChanged();
        emit connectFinished(false);
        return;
    }

    const quint64 gen = ++m_connectGeneration;
    m_connecting = true;
    m_connectionError.clear();
    m_otpRequired = false;
    if (!trustPendingCert || normHost != m_pendingCertHost) {
        m_pendingCertSha256.clear();
        m_pendingCertHost.clear();
    }
    emit connectionChanged();

    auto doLogin = [this, gen, normHost, user, otpCode, verifyTls, trustPendingCert](QString pw) {
        if (gen != m_connectGeneration) {
            pw.fill(QChar('\0'));
            return;
        }
        QString effectivePin;
        if (!verifyTls) {
            if (trustPendingCert && normHost == m_pendingCertHost && !m_pendingCertSha256.isEmpty())
                effectivePin = m_pendingCertSha256;
            else if (normHost == SynologyClient::normalizeHost(m_server.host))
                effectivePin = m_server.pinnedCertSha256;
        }

        const QString devName = !m_server.deviceName.isEmpty() ? m_server.deviceName : QStringLiteral("omadrive");
        m_credentials->loadPassword(normHost, QStringLiteral("did:") + user,
                                    [this, gen, normHost, user, pw, otpCode, verifyTls, effectivePin, devName](const QString &storedDid, const QString &) mutable {
            if (gen != m_connectGeneration) {
                pw.fill(QChar('\0'));
                return;
            }
            m_client->configure(normHost, user, pw, verifyTls, effectivePin, storedDid, devName);
            m_client->connectServer(otpCode, [this, gen, normHost, user, pw, verifyTls, effectivePin, storedDid](bool ok, bool otpReq, const QString &err) mutable {
                if (gen != m_connectGeneration) {
                    pw.fill(QChar('\0'));
                    return;
                }
                m_connecting = false;
                m_otpRequired = otpReq;
                if (!ok) {
                    const QString pending = m_client->pendingCertSha256();
                    if (!pending.isEmpty()) {
                        m_pendingCertSha256 = pending;
                        m_pendingCertHost = normHost;
                    }
                    pw.fill(QChar('\0'));
                    m_connectionError = err;
                    emit connectionChanged();
                    emit connectFinished(false);
                    return;
                }

                reloadConfigFromDisk();
                const QString prevHost = SynologyClient::normalizeHost(m_server.host);
                const bool identityChanged = !m_server.host.isEmpty()
                    && (prevHost != normHost || m_server.username != user);

                QStringList rescuedPaths;
                QStringList retireErrors;
                if (identityChanged && !m_tasks.isEmpty()) {
                    // Changing NAS or DSM account must never apply old baselines to
                    // the new server: pause existing tasks and retire stale history
                    // while preserving any unuploaded FUSE cache files.
                    m_mount->unmountAll();
                    m_syncQueue.clear();
                    for (const SyncTask &t : m_tasks) {
                        QString rescued;
                        QString retireErr;
                        if (m_store.retireTaskState(t.id, &rescued, &retireErr)) {
                            if (!rescued.isEmpty())
                                rescuedPaths.append(rescued);
                        } else if (!retireErr.isEmpty()) {
                            retireErrors.append(retireErr);
                        }
                    }
                }

                const QString finalPin = verifyTls ? QString()
                    : (!effectivePin.isEmpty() ? effectivePin : m_client->pinnedCertSha256());
                m_store.mutateConfig([&](ServerConfig *srv, QList<SyncTask> *tasks) {
                    srv->host = normHost;
                    srv->username = user;
                    srv->verifyTls = verifyTls;
                    srv->pinnedCertSha256 = finalPin;
                    if (identityChanged) {
                        for (SyncTask &t : *tasks) {
                            t.paused = true;
                            t.lastStatus = QStringLiteral("paused");
                        }
                    }
                    return true;
                });
                reloadConfigFromDisk();
                m_pendingCertSha256.clear();
                m_pendingCertHost.clear();
                if (identityChanged) {
                    m_engine->watchTasks(m_tasks);
                    rebuildTasksVariant();
                    rebuildSelectedFiles();
                }

                m_credentials->savePassword(normHost, user, pw, [this, gen](bool saved, const QString &saveErr) {
                    if (gen != m_connectGeneration)
                        return;
                    if (!saved && !saveErr.isEmpty())
                        setError(saveErr);
                });
                const QString newDid = m_client->deviceId();
                if (!newDid.isEmpty() && newDid != storedDid) {
                    m_credentials->savePassword(normHost, QStringLiteral("did:") + user, newDid, nullptr);
                }
                pw.fill(QChar('\0'));
                m_connectionError.clear();
                emit connectionChanged();
                if (!retireErrors.isEmpty())
                    setError(retireErrors.first());
                if (identityChanged) {
                    setNotice(!rescuedPaths.isEmpty()
                                  ? tr("Connected to %1. Existing sync folders were paused and unuploaded cache files were preserved in %2.")
                                        .arg(normHost, rescuedPaths.first())
                                  : tr("Connected to %1. Existing sync folders were paused with a fresh baseline.").arg(normHost));
                } else {
                    setNotice(tr("Connected to %1").arg(normHost));
                }
                reconcileMounts();
                updateRemoteTimer();
                emit connectFinished(true);
            });
        });
    };

    if (!password.isEmpty()) {
        doLogin(password);
        return;
    }

    // Reuse stored password when editing TLS/OTP without retyping it.
    m_credentials->loadPassword(normHost, user, [this, gen, doLogin](const QString &stored, const QString &) {
        if (gen != m_connectGeneration)
            return;
        if (stored.isEmpty()) {
            m_connecting = false;
            m_connectionError = tr("Enter your NAS password.");
            emit connectionChanged();
            emit connectFinished(false);
            return;
        }
        doLogin(stored);
    });
}

void Backend::disconnectNas() {
    ++m_connectGeneration;
    m_connecting = false;
    m_remoteCheckTimer.stop();
    m_syncQueue.clear();
    m_mount->unmountAll();
    m_client->disconnectServer([this]() {
        m_connectionError.clear();
        m_otpRequired = false;
        emit connectionChanged();
        setNotice(tr("Disconnected from NAS."));
    });
}

void Backend::addOrUpdateTask(const QString &id, const QString &name, const QString &localPath,
                              const QString &remotePath, const QString &direction,
                              const QString &conflictPolicy, bool smartSync, bool mountOnDemand,
                              int offloadAfterDays, int cacheQuotaMB, const QString &ignoreText) {
    const QString cleanLocal = QDir::cleanPath(localPath.trimmed());
    const QString cleanRemote = normalizeRemotePath(remotePath);
    if (cleanLocal.isEmpty() || cleanRemote.isEmpty()) {
        setError(tr("Choose both a local folder and a remote NAS folder."));
        return;
    }
    QString rootErr;
    if (!SyncStore::isSafeLocalSyncRoot(cleanLocal, &rootErr)) {
        setError(tr("Choose a dedicated local subfolder (cannot sync /, home root, symlinks, or sensitive config directories)."));
        return;
    }

    QStringList ignores;
    for (const QString &part : ignoreText.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
        const QString trimmed = part.trimmed();
        if (!trimmed.isEmpty())
            ignores.append(trimmed);
    }
    if (ignores.isEmpty())
        ignores = SyncTask::defaultIgnorePatterns();

    reloadConfigFromDisk();
    const int existing = id.isEmpty() ? -1 : findTaskIndex(id);
    if (existing >= 0 && m_engine->isSyncing()) {
        setError(tr("Wait for the current sync to finish before making this change."));
        return;
    }
    SyncTask task = existing >= 0 ? m_tasks.at(existing) : SyncTask{};
    const bool endpointsChanged = existing >= 0
        && (QDir::cleanPath(task.localPath) != cleanLocal
            || normalizeRemotePath(task.remotePath) != cleanRemote
            || task.mountOnDemand != (smartSync && mountOnDemand));
    if (task.id.isEmpty())
        task.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    task.name = name.trimmed().isEmpty() ? QFileInfo(cleanLocal).fileName() : name.trimmed();
    if (task.name.isEmpty())
        task.name = tr("Sync Folder");
    task.localPath = cleanLocal;
    task.remotePath = cleanRemote;
    task.direction = syncDirectionFromString(direction);
    task.conflictPolicy = conflictPolicyFromString(conflictPolicy);
    task.smartSync = smartSync;
    task.mountOnDemand = smartSync && mountOnDemand;
    task.offloadAfterDays = qMax(0, offloadAfterDays);
    task.cacheQuotaMB = qMax(0, cacheQuotaMB);
    task.ignorePatterns = ignores;

    QString rescuedPath;
    if (endpointsChanged) {
        // Relinking a task to a different local/remote path must start with a
        // clean baseline so prior deletions/uploads cannot leak across folders.
        // Hold the task lock across BOTH cache retirement and manifest removal;
        // abort if another process is syncing this task.
        m_mount->unmountTask(task.id);
        m_syncQueue.removeAll(task.id);
        QString retireErr;
        if (!m_store.retireTaskState(task.id, &rescuedPath, &retireErr)) {
            setError(retireErr);
            reconcileMounts();
            return;
        }
        task.lastStatus = QStringLiteral("idle");
        task.lastError.clear();
    }

    QString saveErr;
    const bool saved = m_store.mutateConfig([&](ServerConfig *, QList<SyncTask> *tasks) {
        for (int i = 0; i < tasks->size(); ++i) {
            if (tasks->at(i).id == task.id) {
                (*tasks)[i] = task;
                return true;
            }
        }
        tasks->append(task);
        return true;
    }, &saveErr);
    if (!saved) {
        setError(saveErr);
        return;
    }

    reloadConfigFromDisk();
    m_selectedTaskIndex = findTaskIndex(task.id);
    rebuildTasksVariant();
    emit selectedTaskChanged();
    rebuildSelectedFiles();
    m_engine->watchTasks(m_tasks);
    reconcileMounts();
    updateRemoteTimer();
    if (!rescuedPath.isEmpty())
        setNotice(tr("Updated %1 (unuploaded cache preserved in %2)").arg(task.name, rescuedPath));
    else
        setNotice(existing >= 0 ? tr("Updated %1").arg(task.name) : tr("Added %1").arg(task.name));

    if (connected() && !task.paused)
        syncTaskById(task.id);
}

void Backend::removeTask(const QString &id) {
    reloadConfigFromDisk();
    const int idx = findTaskIndex(id);
    if (idx < 0)
        return;
    if (m_engine->isSyncing()) {
        setError(tr("Wait for the current sync to finish before making this change."));
        return;
    }

    const QString name = m_tasks.at(idx).name;
    m_mount->unmountTask(id);
    m_syncQueue.removeAll(id);
    QString rescuedPath;
    QString retireErr;
    if (!m_store.retireTaskState(id, &rescuedPath, &retireErr)) {
        setError(retireErr);
        reconcileMounts();
        return;
    }

    QString saveErr;
    if (!m_store.mutateConfig([&](ServerConfig *, QList<SyncTask> *tasks) {
        for (int i = 0; i < tasks->size(); ++i) {
            if (tasks->at(i).id == id) {
                tasks->removeAt(i);
                return true;
            }
        }
        return false;
    }, &saveErr)) {
        setError(saveErr);
        return;
    }

    reloadConfigFromDisk();
    if (m_tasks.isEmpty())
        m_selectedTaskIndex = -1;
    else if (m_selectedTaskIndex < 0 || m_selectedTaskIndex >= m_tasks.size())
        m_selectedTaskIndex = static_cast<int>(m_tasks.size()) - 1;

    rebuildTasksVariant();
    emit selectedTaskChanged();
    rebuildSelectedFiles();
    m_engine->watchTasks(m_tasks);
    updateRemoteTimer();
    if (!rescuedPath.isEmpty())
        setNotice(tr("Removed sync folder %1 (unuploaded cache preserved in %2)").arg(name, rescuedPath));
    else
        setNotice(tr("Removed sync folder %1 (files kept on disk)").arg(name));
}

void Backend::syncNow() {
    reloadConfigFromDisk();
    if (!connected()) {
        setError(tr("Connect to your Synology NAS before syncing."));
        return;
    }
    if (m_selectedTaskIndex >= 0 && m_selectedTaskIndex < m_tasks.size()) {
        const SyncTask &task = m_tasks.at(m_selectedTaskIndex);
        if (!task.paused) {
            syncTaskById(task.id);
            return;
        }
    }
    syncAll();
}

void Backend::syncAll() {
    reloadConfigFromDisk();
    if (!connected()) {
        setError(tr("Connect to your Synology NAS before syncing."));
        return;
    }
    for (const SyncTask &task : m_tasks) {
        if (!task.paused && !m_syncQueue.contains(task.id))
            m_syncQueue.append(task.id);
    }
    drainSyncQueue();
}

void Backend::syncTaskById(const QString &id) {
    reloadConfigFromDisk();
    const int idx = findTaskIndex(id);
    if (idx < 0)
        return;
    if (!connected()) {
        setError(tr("Connect to your Synology NAS before syncing."));
        return;
    }
    if (!m_syncQueue.contains(id))
        m_syncQueue.append(id);
    drainSyncQueue();
}

void Backend::drainSyncQueue() {
    if (m_engine->isSyncing() || m_connecting || m_syncQueue.isEmpty())
        return;

    reloadConfigFromDisk();
    const QString nextId = m_syncQueue.takeFirst();
    const int idx = findTaskIndex(nextId);
    if (idx < 0 || m_tasks.at(idx).paused) {
        rebuildTasksVariant();
        m_engine->watchTasks(m_tasks);
        reconcileMounts();
        updateRemoteTimer();
        drainSyncQueue();
        return;
    }

    m_tasks[idx].lastStatus = QStringLiteral("syncing");
    m_tasks[idx].lastError.clear();
    rebuildTasksVariant();
    emit selectedTaskChanged();

    const SyncTask taskCopy = m_tasks.at(idx);
    m_engine->syncTask(taskCopy, false, [this, nextId](bool ok, const SyncSummary &summary, const QString &err) {
        const QString stamp = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
        const QString status = !ok ? QStringLiteral("error")
                                   : (summary.conflicts > 0 ? QStringLiteral("conflict") : QStringLiteral("synced"));
        const QString statusErr = !ok ? err : QString();
        // Merge only status fields into the latest on-disk config under lock so
        // a concurrent GUI/CLI pause or task removal is never clobbered.
        m_store.updateTaskStatus(nextId, stamp, status, statusErr);
        reloadConfigFromDisk();
        rebuildTasksVariant();
        emit selectedTaskChanged();
        rebuildSelectedFiles();
        m_engine->watchTasks(m_tasks);
        reconcileMounts();
        updateRemoteTimer();
        if (!ok && !err.isEmpty())
            setError(err);
        drainSyncQueue();
    });
}

void Backend::togglePauseTask(const QString &id) {
    QString saveErr;
    const bool ok = m_store.mutateConfig([&](ServerConfig *, QList<SyncTask> *tasks) {
        for (SyncTask &t : *tasks) {
            if (t.id == id) {
                t.paused = !t.paused;
                t.lastStatus = t.paused ? QStringLiteral("paused") : QStringLiteral("idle");
                return true;
            }
        }
        return false;
    }, &saveErr);
    if (!ok) {
        setError(saveErr);
        return;
    }
    reloadConfigFromDisk();
    rebuildTasksVariant();
    emit selectedTaskChanged();
    m_engine->watchTasks(m_tasks);
    reconcileMounts();
    updateRemoteTimer();
}

void Backend::togglePauseAll() {
    reloadConfigFromDisk();
    const bool pause = !allPaused();
    QString saveErr;
    const bool ok = m_store.mutateConfig([&](ServerConfig *, QList<SyncTask> *tasks) {
        for (SyncTask &task : *tasks) {
            task.paused = pause;
            task.lastStatus = pause ? QStringLiteral("paused") : QStringLiteral("idle");
        }
        return true;
    }, &saveErr);
    if (!ok) {
        setError(saveErr);
        return;
    }
    if (pause)
        m_syncQueue.clear();
    reloadConfigFromDisk();
    rebuildTasksVariant();
    emit selectedTaskChanged();
    m_engine->watchTasks(m_tasks);
    reconcileMounts();
    updateRemoteTimer();
}

void Backend::openLocalFolder(const QString &id) {
    reloadConfigFromDisk();
    const int idx = findTaskIndex(id);
    if (idx < 0)
        return;
    const QString path = m_tasks.at(idx).localPath;
    if (!SyncStore::isSafeLocalSyncRoot(path)) {
        setError(tr("Rejected unsafe path."));
        return;
    }
    if (!QDir(path).exists()) {
        if (!m_store.loadManifest(id).isEmpty()) {
            setError(tr("Local sync folder is missing or unmounted. Restore it or edit this folder to relink it."));
            return;
        }
        if (!QDir().mkpath(path)) {
            setError(tr("Could not create local folder: %1").arg(path));
            return;
        }
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(path));
}

void Backend::pickLocalFolder(const QString &initialPath) {
    m_picker->openDirectory(initialPath);
}

void Backend::browseRemote(const QString &path) {
    if (!connected()) {
        m_remoteBrowseError = tr("Connect to your Synology NAS first.");
        emit remoteBrowseChanged();
        return;
    }

    const QString target = path.trimmed().isEmpty() ? QStringLiteral("/") : normalizeRemotePath(path);
    m_remoteBrowsePath = target;
    m_remoteBrowseBusy = true;
    m_remoteBrowseError.clear();
    emit remoteBrowseChanged();

    m_client->listFolder(target, [this, target](bool ok, const QList<RemoteItem> &items, const QString &err) {
        m_remoteBrowseBusy = false;
        if (!ok) {
            m_remoteBrowseError = err;
            m_remoteBrowseItems.clear();
            emit remoteBrowseChanged();
            return;
        }

        QVariantList list;
        for (const RemoteItem &item : items) {
            if (!item.isDir)
                continue;
            list.append(QVariantMap{
                {QStringLiteral("name"), item.name},
                {QStringLiteral("path"), item.path},
            });
        }
        m_remoteBrowsePath = target;
        m_remoteBrowseItems = list;
        m_remoteBrowseError.clear();
        emit remoteBrowseChanged();
    });
}

void Backend::browseRemoteUp() {
    if (m_remoteBrowsePath == QLatin1String("/"))
        return;
    const int slash = m_remoteBrowsePath.lastIndexOf(QLatin1Char('/'));
    browseRemote(slash <= 0 ? QStringLiteral("/") : m_remoteBrowsePath.left(slash));
}

void Backend::hydrateFile(const QString &taskId, const QString &relativePath) {
    const int idx = findTaskIndex(taskId);
    if (idx < 0)
        return;
    m_engine->hydrateFile(m_tasks.at(idx), relativePath, [this, relativePath](bool ok, const QString &, const QString &err) {
        if (!ok)
            setError(err);
        else
            setNotice(tr("Downloaded %1").arg(relativePath));
    });
}

void Backend::offloadFile(const QString &taskId, const QString &relativePath) {
    const int idx = findTaskIndex(taskId);
    if (idx < 0)
        return;
    QString err;
    if (!m_engine->offloadFile(m_tasks.at(idx), relativePath, &err))
        setError(err);
    else
        setNotice(tr("Freed local space for %1").arg(relativePath));
}

void Backend::togglePinFile(const QString &taskId, const QString &relativePath) {
    const int idx = findTaskIndex(taskId);
    if (idx < 0)
        return;
    const SyncManifest manifest = m_store.loadManifest(taskId);
    const bool currentlyPinned = manifest.value(relativePath).state == HydrationState::Pinned;
    m_engine->pinFile(m_tasks.at(idx), relativePath, !currentlyPinned, [this, relativePath, currentlyPinned](bool ok, const QString &err) {
        if (!ok)
            setError(err);
        else
            setNotice(currentlyPinned ? tr("Unpinned %1").arg(relativePath) : tr("Pinned %1 for offline access").arg(relativePath));
    });
}

void Backend::offloadUnusedNow(const QString &taskId) {
    const int idx = findTaskIndex(taskId);
    if (idx < 0)
        return;
    const int count = m_engine->runAutoOffload(m_tasks.at(idx));
    if (count == 0)
        setNotice(tr("No unused files were eligible to offload."));
    else
        setNotice(tr("Offloaded %Ln unused files", "", count));
}

void Backend::openSyncedFile(const QString &taskId, const QString &relativePath) {
    const int idx = findTaskIndex(taskId);
    if (idx < 0)
        return;
    m_engine->hydrateFile(m_tasks.at(idx), relativePath, [this](bool ok, const QString &localFile, const QString &err) {
        if (!ok) {
            setError(err);
            return;
        }
        QDesktopServices::openUrl(QUrl::fromLocalFile(localFile));
    });
}

void Backend::toggleBackgroundService() {
    m_service->setEnabled(!m_service->enabled(), [this](bool ok, const QString &err) {
        if (!ok)
            setError(err);
        else
            setNotice(m_service->enabled() ? tr("Background sync service enabled.") : tr("Background sync service disabled."));
    });
}

void Backend::clearError() {
    if (m_errorMessage.isEmpty())
        return;
    m_errorMessage.clear();
    emit bannerChanged();
}

void Backend::clearNotice() {
    if (m_notice.isEmpty())
        return;
    m_notice.clear();
    emit bannerChanged();
}

int Backend::findTaskIndex(const QString &id) const {
    for (int i = 0; i < m_tasks.size(); ++i) {
        if (m_tasks.at(i).id == id)
            return i;
    }
    return -1;
}

bool Backend::reloadConfigFromDisk() {
    const QString selectedId = (m_selectedTaskIndex >= 0 && m_selectedTaskIndex < m_tasks.size())
        ? m_tasks.at(m_selectedTaskIndex).id
        : QString();
    ServerConfig freshServer;
    QList<SyncTask> freshTasks;
    if (!m_store.loadConfig(&freshServer, &freshTasks))
        return false;
    m_server = freshServer;
    m_tasks = freshTasks;
    if (m_tasks.isEmpty()) {
        m_selectedTaskIndex = -1;
    } else if (!selectedId.isEmpty()) {
        const int idx = findTaskIndex(selectedId);
        m_selectedTaskIndex = idx >= 0 ? idx : qBound(0, m_selectedTaskIndex, static_cast<int>(m_tasks.size()) - 1);
    } else if (m_selectedTaskIndex < 0 || m_selectedTaskIndex >= m_tasks.size()) {
        m_selectedTaskIndex = 0;
    }
    return true;
}

void Backend::rebuildTasksVariant() {
    QVariantList list;
    list.reserve(m_tasks.size());
    for (const SyncTask &t : m_tasks) {
        const SyncManifest manifest = m_store.loadManifest(t.id);
        const SyncStats stats = SyncStore::computeStats(manifest);
        const qint64 saved = qMax<qint64>(0, stats.totalRemoteBytes - stats.localCachedBytes);
        list.append(QVariantMap{
            {QStringLiteral("id"), t.id},
            {QStringLiteral("name"), t.name},
            {QStringLiteral("localPath"), t.localPath},
            {QStringLiteral("remotePath"), t.remotePath},
            {QStringLiteral("direction"), syncDirectionToString(t.direction)},
            {QStringLiteral("conflictPolicy"), conflictPolicyToString(t.conflictPolicy)},
            {QStringLiteral("smartSync"), t.smartSync},
            {QStringLiteral("mountOnDemand"), t.mountOnDemand},
            {QStringLiteral("mounted"), m_mount->isMounted(t.id)},
            {QStringLiteral("offloadAfterDays"), t.offloadAfterDays},
            {QStringLiteral("cacheQuotaMB"), t.cacheQuotaMB},
            {QStringLiteral("ignorePatterns"), t.ignorePatterns.join(QStringLiteral(", "))},
            {QStringLiteral("paused"), t.paused},
            {QStringLiteral("lastSyncAt"), t.lastSyncAt},
            {QStringLiteral("lastStatus"), t.lastStatus},
            {QStringLiteral("lastError"), t.lastError},
            {QStringLiteral("totalFiles"), stats.totalFiles},
            {QStringLiteral("onlineFiles"), stats.onlineFiles},
            {QStringLiteral("hydratedFiles"), stats.hydratedFiles},
            {QStringLiteral("pinnedFiles"), stats.pinnedFiles},
            {QStringLiteral("totalBytes"), stats.totalRemoteBytes},
            {QStringLiteral("cachedBytes"), stats.localCachedBytes},
            {QStringLiteral("savedBytes"), saved},
            {QStringLiteral("totalSizeText"), formatByteSize(stats.totalRemoteBytes)},
            {QStringLiteral("cachedSizeText"), formatByteSize(stats.localCachedBytes)},
            {QStringLiteral("savedSizeText"), formatByteSize(saved)},
        });
    }
    m_tasksVariant = list;
    emit tasksChanged();
    emit selectedTaskChanged();
}

void Backend::rebuildSelectedFiles() {
    QVariantList list;
    if (m_selectedTaskIndex >= 0 && m_selectedTaskIndex < m_tasks.size()) {
        const SyncTask &task = m_tasks.at(m_selectedTaskIndex);
        const SyncManifest manifest = m_store.loadManifest(task.id);
        QList<SyncEntry> entries;
        for (auto it = manifest.begin(); it != manifest.end(); ++it) {
            if (!it.value().isDir)
                entries.append(it.value());
        }
        std::sort(entries.begin(), entries.end(), [](const SyncEntry &a, const SyncEntry &b) {
            return a.relativePath.compare(b.relativePath, Qt::CaseInsensitive) < 0;
        });

        list.reserve(entries.size());
        for (const SyncEntry &e : entries) {
            const int slash = e.relativePath.lastIndexOf(QLatin1Char('/'));
            const QString name = slash >= 0 ? e.relativePath.mid(slash + 1) : e.relativePath;
            const QString folder = slash >= 0 ? e.relativePath.left(slash) : QString();
            list.append(QVariantMap{
                {QStringLiteral("relativePath"), e.relativePath},
                {QStringLiteral("name"), name},
                {QStringLiteral("folder"), folder},
                {QStringLiteral("size"), e.size},
                {QStringLiteral("sizeText"), formatByteSize(e.size)},
                {QStringLiteral("state"), hydrationStateToString(e.state)},
                {QStringLiteral("remoteMtime"), e.remoteMtime},
                {QStringLiteral("lastAccessedAt"), e.lastAccessedAt},
            });
        }
    }
    m_selectedFiles = list;
    emit selectedFilesChanged();
}

void Backend::rebuildActivityVariant() {
    QVariantList list;
    list.reserve(m_activity.size());
    for (const ActivityEvent &ev : m_activity) {
        list.append(QVariantMap{
            {QStringLiteral("timestamp"), ev.timestamp},
            {QStringLiteral("taskId"), ev.taskId},
            {QStringLiteral("taskName"), ev.taskName},
            {QStringLiteral("action"), ev.action},
            {QStringLiteral("relativePath"), ev.relativePath},
            {QStringLiteral("size"), ev.size},
            {QStringLiteral("sizeText"), ev.size > 0 ? formatByteSize(ev.size) : QString()},
            {QStringLiteral("detail"), ev.detail},
            {QStringLiteral("isError"), ev.isError},
        });
    }
    m_activityVariant = list;
    emit activityChanged();
}

void Backend::saveState() {
    m_store.saveConfig(m_server, m_tasks);
}

void Backend::appendActivity(const ActivityEvent &ev) {
    m_activity.prepend(ev);
    while (m_activity.size() > 200)
        m_activity.removeLast();
    m_store.saveActivity(m_activity);
    rebuildActivityVariant();
}

void Backend::setNotice(const QString &text) {
    m_notice = text;
    if (!text.isEmpty())
        m_errorMessage.clear();
    emit bannerChanged();
}

void Backend::setError(const QString &text) {
    m_errorMessage = text;
    emit bannerChanged();
}
