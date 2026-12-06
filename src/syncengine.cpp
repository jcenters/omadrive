#include "syncengine.h"

#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QSet>
#include <algorithm>

namespace {

constexpr qint64 kMtimeToleranceSecs = 2;

bool mtimeDiffers(qint64 a, qint64 b) {
    return qAbs(a - b) > kMtimeToleranceSecs;
}

bool localMatchesBase(const SyncEntry &local, const SyncEntry &base) {
    if (local.isDir != base.isDir)
        return false;
    if (local.isDir)
        return true;
    return local.size == base.size && !mtimeDiffers(local.localMtime, base.localMtime);
}

bool remoteMatchesBase(const SyncEntry &remote, const SyncEntry &base) {
    if (remote.isDir != base.isDir)
        return false;
    if (remote.isDir)
        return true;
    return remote.size == base.size && !mtimeDiffers(remote.remoteMtime, base.remoteMtime);
}

bool copyFileAtomically(const QString &srcPath, const QString &dstPath, QString *error) {
    QFile src(srcPath);
    if (!src.open(QIODevice::ReadOnly)) {
        if (error)
            *error = src.errorString();
        return false;
    }
    const QFileInfo dstInfo(dstPath);
    if (!QDir().mkpath(dstInfo.absolutePath())) {
        if (error)
            *error = QStringLiteral("Could not create parent directory.");
        return false;
    }
    QSaveFile dst(dstPath);
    dst.setDirectWriteFallback(false);
    if (!dst.open(QIODevice::WriteOnly)) {
        if (error)
            *error = dst.errorString();
        return false;
    }
    constexpr qint64 kChunk = 64 * 1024;
    while (!src.atEnd()) {
        const QByteArray buf = src.read(kChunk);
        if (dst.write(buf) != buf.size()) {
            dst.cancelWriting();
            if (error)
                *error = dst.errorString();
            return false;
        }
    }
    if (!dst.commit()) {
        if (error)
            *error = dst.errorString();
        return false;
    }
    return true;
}

bool removeLocalSafely(const QString &path, bool isDir) {
    if (isDir) {
        QDir dir(path);
        return !dir.exists() || dir.removeRecursively();
    }
    if (!QFile::exists(path))
        return true;
    if (QFile::moveToTrash(path))
        return true;
    return QFile::remove(path);
}

} // namespace

SyncEngine::SyncEngine(SyncStore *store, RemoteClient *client, QObject *parent)
    : QObject(parent), m_store(store), m_client(client) {
    m_watchDebounce.setSingleShot(true);
    m_watchDebounce.setInterval(1200);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this](const QString &path) {
        if (m_suppressWatch || m_syncing)
            return;
        const QString taskId = m_watchPathToTaskId.value(path);
        if (!taskId.isEmpty()) {
            m_pendingChangedTasks.insert(taskId);
            m_watchDebounce.start();
        }
    });
    connect(&m_watchDebounce, &QTimer::timeout, this, [this]() {
        const QSet<QString> changed = m_pendingChangedTasks;
        m_pendingChangedTasks.clear();
        for (const QString &taskId : changed)
            emit localChangeDetected(taskId);
    });
}

QString SyncEngine::conflictCopyName(const QString &relativePath, const QDateTime &when) {
    const QString stamp = when.toUTC().toString(QStringLiteral("yyyy-MM-dd HHmmss"));
    const int slash = relativePath.lastIndexOf(QLatin1Char('/'));
    const QString dir = slash >= 0 ? relativePath.left(slash + 1) : QString();
    const QString file = slash >= 0 ? relativePath.mid(slash + 1) : relativePath;
    const int dot = file.lastIndexOf(QLatin1Char('.'));
    if (dot > 0) {
        return dir + file.left(dot) + QStringLiteral(" (conflict %1)").arg(stamp) + file.mid(dot);
    }
    return dir + file + QStringLiteral(" (conflict %1)").arg(stamp);
}

QList<SyncAction> SyncEngine::plan(const SyncTask &task, const SyncManifest &baseline,
                                   const SyncManifest &local, const SyncManifest &remote) {
    QSet<QString> allPaths;
    for (auto it = baseline.begin(); it != baseline.end(); ++it)
        allPaths.insert(it.key());
    for (auto it = local.begin(); it != local.end(); ++it)
        allPaths.insert(it.key());
    for (auto it = remote.begin(); it != remote.end(); ++it)
        allPaths.insert(it.key());

    QStringList sortedPaths(allPaths.begin(), allPaths.end());
    std::sort(sortedPaths.begin(), sortedPaths.end());

    QList<SyncAction> dirCreates;
    QList<SyncAction> fileOps;
    QList<SyncAction> deletes;

    for (const QString &rel : sortedPaths) {
        if (SyncStore::isIgnored(rel, task.ignorePatterns))
            continue;

        const bool inBase = baseline.contains(rel);
        const bool inLocal = local.contains(rel);
        const bool inRemote = remote.contains(rel);

        const SyncEntry base = inBase ? baseline.value(rel) : SyncEntry{};
        const SyncEntry loc = inLocal ? local.value(rel) : SyncEntry{};
        const SyncEntry rem = inRemote ? remote.value(rel) : SyncEntry{};

        const bool isDir = (inLocal && loc.isDir) || (inRemote && rem.isDir) || (inBase && base.isDir);

        // Smart Sync invariant: an Online placeholder is intentionally absent
        // from local disk, so never treat its absence locally as a deletion.
        if (inBase && base.state == HydrationState::Online) {
            if (!inLocal && inRemote) {
                if (!remoteMatchesBase(rem, base)) {
                    SyncAction act;
                    act.kind = SyncAction::Kind::UpdateOnlineMeta;
                    act.relativePath = rel;
                    act.size = rem.size;
                    act.remoteMtime = rem.remoteMtime;
                    act.targetState = HydrationState::Online;
                    fileOps.append(act);
                }
                continue;
            }
            if (!inLocal && !inRemote) {
                SyncAction act;
                act.kind = SyncAction::Kind::ForgetBaseline;
                act.relativePath = rel;
                deletes.append(act);
                continue;
            }
            // Local file appeared at the same path while the entry was Online.
            if (inLocal && !inRemote) {
                if (task.direction != SyncDirection::DownloadOnly) {
                    SyncAction act;
                    act.kind = isDir ? SyncAction::Kind::CreateRemoteDir : SyncAction::Kind::UploadFile;
                    act.relativePath = rel;
                    act.size = loc.size;
                    act.localMtime = loc.localMtime;
                    act.targetState = HydrationState::Hydrated;
                    (isDir ? dirCreates : fileOps).append(act);
                }
                continue;
            }
            // Both local and remote exist while baseline was Online.
            if (isDir) {
                SyncAction act;
                act.kind = SyncAction::Kind::AdoptExisting;
                act.relativePath = rel;
                act.localMtime = loc.localMtime;
                act.remoteMtime = rem.remoteMtime;
                act.targetState = HydrationState::Hydrated;
                dirCreates.append(act);
                continue;
            }
            if (remoteMatchesBase(rem, base) && task.direction != SyncDirection::DownloadOnly) {
                SyncAction act;
                act.kind = SyncAction::Kind::UploadFile;
                act.relativePath = rel;
                act.size = loc.size;
                act.localMtime = loc.localMtime;
                act.targetState = HydrationState::Hydrated;
                fileOps.append(act);
            } else if (loc.size == rem.size && !mtimeDiffers(loc.localMtime, rem.remoteMtime)) {
                SyncAction act;
                act.kind = SyncAction::Kind::AdoptExisting;
                act.relativePath = rel;
                act.size = loc.size;
                act.localMtime = loc.localMtime;
                act.remoteMtime = rem.remoteMtime;
                act.targetState = HydrationState::Hydrated;
                fileOps.append(act);
            } else if (task.direction == SyncDirection::DownloadOnly || task.conflictPolicy == ConflictPolicy::PreferRemote) {
                SyncAction act;
                act.kind = SyncAction::Kind::DownloadFile;
                act.relativePath = rel;
                act.size = rem.size;
                act.remoteMtime = rem.remoteMtime;
                act.targetState = HydrationState::Hydrated;
                fileOps.append(act);
            } else if (task.direction == SyncDirection::UploadOnly || task.conflictPolicy == ConflictPolicy::PreferLocal) {
                SyncAction act;
                act.kind = SyncAction::Kind::UploadFile;
                act.relativePath = rel;
                act.size = loc.size;
                act.localMtime = loc.localMtime;
                act.targetState = HydrationState::Hydrated;
                fileOps.append(act);
            } else {
                SyncAction act;
                act.kind = SyncAction::Kind::ResolveConflictKeepBoth;
                act.relativePath = rel;
                act.size = rem.size;
                act.localMtime = loc.localMtime;
                act.remoteMtime = rem.remoteMtime;
                act.targetState = HydrationState::Hydrated;
                fileOps.append(act);
            }
            continue;
        }

        // Directories (non-Online baseline or new).
        if (isDir) {
            if (!inBase) {
                if (inLocal && !inRemote && task.direction != SyncDirection::DownloadOnly) {
                    dirCreates.append({SyncAction::Kind::CreateRemoteDir, rel, 0, loc.localMtime, 0, HydrationState::Hydrated});
                } else if (!inLocal && inRemote && task.direction != SyncDirection::UploadOnly) {
                    dirCreates.append({task.smartSync ? SyncAction::Kind::TrackOnlineDir : SyncAction::Kind::CreateLocalDir,
                                       rel, 0, 0, rem.remoteMtime,
                                       task.smartSync ? HydrationState::Online : HydrationState::Hydrated});
                } else if (inLocal && inRemote) {
                    dirCreates.append({SyncAction::Kind::AdoptExisting, rel, 0, loc.localMtime, rem.remoteMtime, HydrationState::Hydrated});
                }
            } else {
                if (!inLocal && inRemote && task.direction != SyncDirection::DownloadOnly) {
                    deletes.append({SyncAction::Kind::DeleteRemote, rel, 0, 0, rem.remoteMtime, HydrationState::Hydrated});
                } else if (inLocal && !inRemote && task.direction != SyncDirection::UploadOnly) {
                    deletes.append({SyncAction::Kind::DeleteLocal, rel, 0, loc.localMtime, 0, HydrationState::Hydrated});
                } else if (!inLocal && !inRemote) {
                    deletes.append({SyncAction::Kind::ForgetBaseline, rel, 0, 0, 0, HydrationState::Hydrated});
                }
            }
            continue;
        }

        // Regular files not previously Online.
        if (!inBase) {
            if (inLocal && !inRemote) {
                if (task.direction != SyncDirection::DownloadOnly)
                    fileOps.append({SyncAction::Kind::UploadFile, rel, loc.size, loc.localMtime, 0, HydrationState::Hydrated});
            } else if (!inLocal && inRemote) {
                if (task.direction != SyncDirection::UploadOnly) {
                    if (task.smartSync) {
                        fileOps.append({SyncAction::Kind::TrackOnlineFile, rel, rem.size, 0, rem.remoteMtime, HydrationState::Online});
                    } else {
                        fileOps.append({SyncAction::Kind::DownloadFile, rel, rem.size, 0, rem.remoteMtime, HydrationState::Hydrated});
                    }
                }
            } else if (inLocal && inRemote) {
                if (loc.size == rem.size && !mtimeDiffers(loc.localMtime, rem.remoteMtime)) {
                    fileOps.append({SyncAction::Kind::AdoptExisting, rel, loc.size, loc.localMtime, rem.remoteMtime, HydrationState::Hydrated});
                } else if (task.direction == SyncDirection::UploadOnly) {
                    fileOps.append({SyncAction::Kind::UploadFile, rel, loc.size, loc.localMtime, 0, HydrationState::Hydrated});
                } else if (task.direction == SyncDirection::DownloadOnly) {
                    fileOps.append({SyncAction::Kind::DownloadFile, rel, rem.size, 0, rem.remoteMtime, HydrationState::Hydrated});
                } else if (task.conflictPolicy == ConflictPolicy::PreferLocal) {
                    fileOps.append({SyncAction::Kind::UploadFile, rel, loc.size, loc.localMtime, 0, HydrationState::Hydrated});
                } else if (task.conflictPolicy == ConflictPolicy::PreferRemote) {
                    fileOps.append({SyncAction::Kind::DownloadFile, rel, rem.size, 0, rem.remoteMtime, HydrationState::Hydrated});
                } else {
                    fileOps.append({SyncAction::Kind::ResolveConflictKeepBoth, rel, rem.size, loc.localMtime, rem.remoteMtime, HydrationState::Hydrated});
                }
            }
            continue;
        }

        // In baseline (Hydrated or Pinned).
        const HydrationState keepState = base.state == HydrationState::Pinned ? HydrationState::Pinned : HydrationState::Hydrated;
        if (inLocal && inRemote) {
            const bool localChanged = !localMatchesBase(loc, base);
            const bool remoteChanged = !remoteMatchesBase(rem, base);
            if (!localChanged && !remoteChanged)
                continue;
            if (localChanged && !remoteChanged) {
                if (task.direction != SyncDirection::DownloadOnly)
                    fileOps.append({SyncAction::Kind::UploadFile, rel, loc.size, loc.localMtime, 0, keepState});
            } else if (!localChanged && remoteChanged) {
                if (task.direction != SyncDirection::UploadOnly)
                    fileOps.append({SyncAction::Kind::DownloadFile, rel, rem.size, 0, rem.remoteMtime, keepState});
            } else {
                if (loc.size == rem.size && !mtimeDiffers(loc.localMtime, rem.remoteMtime)) {
                    fileOps.append({SyncAction::Kind::AdoptExisting, rel, loc.size, loc.localMtime, rem.remoteMtime, keepState});
                } else if (task.direction == SyncDirection::UploadOnly || task.conflictPolicy == ConflictPolicy::PreferLocal) {
                    fileOps.append({SyncAction::Kind::UploadFile, rel, loc.size, loc.localMtime, 0, keepState});
                } else if (task.direction == SyncDirection::DownloadOnly || task.conflictPolicy == ConflictPolicy::PreferRemote) {
                    fileOps.append({SyncAction::Kind::DownloadFile, rel, rem.size, 0, rem.remoteMtime, keepState});
                } else {
                    fileOps.append({SyncAction::Kind::ResolveConflictKeepBoth, rel, rem.size, loc.localMtime, rem.remoteMtime, keepState});
                }
            }
        } else if (!inLocal && inRemote) {
            const bool remoteChanged = !remoteMatchesBase(rem, base);
            if (task.direction == SyncDirection::DownloadOnly || remoteChanged) {
                fileOps.append({SyncAction::Kind::DownloadFile, rel, rem.size, 0, rem.remoteMtime, keepState});
            } else {
                deletes.append({SyncAction::Kind::DeleteRemote, rel, rem.size, 0, rem.remoteMtime, HydrationState::Hydrated});
            }
        } else if (inLocal && !inRemote) {
            const bool localChanged = !localMatchesBase(loc, base);
            if (task.direction == SyncDirection::UploadOnly || localChanged) {
                fileOps.append({SyncAction::Kind::UploadFile, rel, loc.size, loc.localMtime, 0, keepState});
            } else {
                deletes.append({SyncAction::Kind::DeleteLocal, rel, loc.size, loc.localMtime, 0, HydrationState::Hydrated});
            }
        } else {
            deletes.append({SyncAction::Kind::ForgetBaseline, rel, 0, 0, 0, HydrationState::Hydrated});
        }
    }

    // Delete deepest paths first so child files are removed before parent dirs.
    std::sort(deletes.begin(), deletes.end(), [](const SyncAction &a, const SyncAction &b) {
        return a.relativePath.count(QLatin1Char('/')) > b.relativePath.count(QLatin1Char('/'));
    });

    QList<SyncAction> result;
    result.reserve(dirCreates.size() + fileOps.size() + deletes.size());
    result.append(dirCreates);
    result.append(fileOps);
    result.append(deletes);
    return result;
}

QStringList SyncEngine::planOffloads(const SyncTask &task, const SyncManifest &manifest,
                                     const SyncManifest &local, qint64 nowEpochSecs) {
    if (!task.smartSync)
        return {};
    if (task.offloadAfterDays <= 0 && task.cacheQuotaMB <= 0)
        return {};

    struct Candidate {
        QString rel;
        qint64 size = 0;
        qint64 lastUsed = 0;
    };

    QList<Candidate> eligible;
    qint64 totalCachedBytes = 0;

    for (auto it = manifest.begin(); it != manifest.end(); ++it) {
        const SyncEntry &entry = it.value();
        if (entry.isDir || entry.state == HydrationState::Online)
            continue;
        if (!local.contains(entry.relativePath))
            continue;

        const SyncEntry &loc = local.value(entry.relativePath);
        totalCachedBytes += loc.size;

        // Never auto-offload pinned files or files with unuploaded local edits.
        if (entry.state == HydrationState::Pinned)
            continue;
        if (!localMatchesBase(loc, entry))
            continue;

        qint64 lastUsed = qMax(entry.lastAccessedAt, loc.lastAccessedAt);
        if (lastUsed <= 0)
            lastUsed = qMax(entry.localMtime, loc.localMtime);

        eligible.append({entry.relativePath, loc.size, lastUsed});
    }

    QSet<QString> chosen;
    QStringList result;

    // Pass 1: Evict cleanly synced files unused longer than offloadAfterDays.
    if (task.offloadAfterDays > 0) {
        const qint64 cutoff = nowEpochSecs - static_cast<qint64>(task.offloadAfterDays) * 86400;
        for (const Candidate &c : eligible) {
            if (c.lastUsed > 0 && c.lastUsed < cutoff) {
                chosen.insert(c.rel);
                result.append(c.rel);
                totalCachedBytes -= c.size;
            }
        }
    }

    // Pass 2: Enforce cache quota by evicting least-recently-used files first.
    if (task.cacheQuotaMB > 0) {
        const qint64 quotaBytes = static_cast<qint64>(task.cacheQuotaMB) * 1024 * 1024;
        if (totalCachedBytes > quotaBytes) {
            QList<Candidate> remaining;
            for (const Candidate &c : eligible) {
                if (!chosen.contains(c.rel))
                    remaining.append(c);
            }
            std::sort(remaining.begin(), remaining.end(), [](const Candidate &a, const Candidate &b) {
                if (a.lastUsed != b.lastUsed)
                    return a.lastUsed < b.lastUsed;
                return a.size > b.size;
            });
            for (const Candidate &c : remaining) {
                if (totalCachedBytes <= quotaBytes)
                    break;
                chosen.insert(c.rel);
                result.append(c.rel);
                totalCachedBytes -= c.size;
            }
        }
    }

    return result;
}

QString SyncEngine::remoteFullPath(const SyncTask &task, const QString &relativePath) const {
    const QString root = normalizeRemotePath(task.remotePath);
    if (relativePath.isEmpty())
        return root;
    if (root == QLatin1String("/"))
        return QLatin1Char('/') + relativePath;
    return root + QLatin1Char('/') + relativePath;
}

QString SyncEngine::localFullPath(const SyncTask &task, const QString &relativePath) const {
    return SyncStore::resolveContainedPath(m_store->storageRoot(task), relativePath);
}

void SyncEngine::logEvent(const SyncTask &task, const QString &action, const QString &relativePath,
                          qint64 size, const QString &detail, bool isError) {
    ActivityEvent ev;
    ev.timestamp = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    ev.taskId = task.id;
    ev.taskName = task.name;
    ev.action = action;
    ev.relativePath = relativePath;
    ev.size = size;
    ev.detail = detail;
    ev.isError = isError;
    emit activityLogged(ev);
}

void SyncEngine::syncTask(const SyncTask &task, bool dryRun,
                          std::function<void(bool ok, const SyncSummary &summary, const QString &error)> callback) {
    if (m_syncing) {
        if (callback)
            callback(false, {}, tr("Another sync is already in progress."));
        return;
    }
    if (!m_client || !m_client->isConnected()) {
        if (callback)
            callback(false, {}, tr("Connect to your Synology NAS before syncing."));
        return;
    }

    QString rootErr;
    if (!SyncStore::isSafeLocalSyncRoot(task.localPath, &rootErr)) {
        if (callback)
            callback(false, {}, tr("Rejected unsafe path."));
        return;
    }

    const QString rootPath = m_store->storageRoot(task);
    if (rootPath.isEmpty() || !QDir().mkpath(rootPath)) {
        if (callback)
            callback(false, {}, tr("Could not create local folder: %1").arg(rootPath));
        return;
    }

    m_syncing = true;
    m_currentTaskId = task.id;
    m_currentFile.clear();
    m_completedSteps = 0;
    m_totalSteps = 0;
    emit syncingChanged();
    emit progressChanged();

    auto locker = std::make_shared<QEventLoopLocker>();
    const SyncManifest baseline = m_store->loadManifest(task.id);
    const SyncManifest local = SyncStore::scanLocalDirectory(rootPath, task.ignorePatterns);

    m_client->listTree(task.remotePath, task.ignorePatterns,
                       [this, task, dryRun, baseline, local, locker, callback](
                           bool ok, const SyncManifest &remote, const QString &error) mutable {
        if (!ok) {
            m_syncing = false;
            m_currentTaskId.clear();
            m_currentFile.clear();
            emit syncingChanged();
            emit progressChanged();
            logEvent(task, QStringLiteral("error"), task.remotePath, 0, error, true);
            if (callback)
                callback(false, {}, error);
            return;
        }

        // Preserve any freshly updated lastAccessedAt from local disk for unchanged entries.
        SyncManifest updatedManifest = baseline;
        for (auto it = updatedManifest.begin(); it != updatedManifest.end(); ++it) {
            if (local.contains(it.key())) {
                const qint64 diskAtime = local.value(it.key()).lastAccessedAt;
                if (diskAtime > it.value().lastAccessedAt)
                    it.value().lastAccessedAt = diskAtime;
            }
        }

        const QList<SyncAction> actions = plan(task, updatedManifest, local, remote);

        if (dryRun) {
            SyncSummary summary;
            for (const SyncAction &act : actions) {
                switch (act.kind) {
                case SyncAction::Kind::UploadFile:
                case SyncAction::Kind::CreateRemoteDir:
                    ++summary.uploaded;
                    break;
                case SyncAction::Kind::DownloadFile:
                case SyncAction::Kind::CreateLocalDir:
                    ++summary.downloaded;
                    break;
                case SyncAction::Kind::TrackOnlineFile:
                case SyncAction::Kind::TrackOnlineDir:
                case SyncAction::Kind::UpdateOnlineMeta:
                    ++summary.trackedOnline;
                    break;
                case SyncAction::Kind::DeleteRemote:
                    ++summary.deletedRemote;
                    break;
                case SyncAction::Kind::DeleteLocal:
                    ++summary.deletedLocal;
                    break;
                case SyncAction::Kind::ResolveConflictKeepBoth:
                    ++summary.conflicts;
                    break;
                default:
                    break;
                }
            }
            summary.offloaded = static_cast<int>(planOffloads(task, updatedManifest, local, QDateTime::currentSecsSinceEpoch()).size());
            m_syncing = false;
            m_currentTaskId.clear();
            emit syncingChanged();
            if (callback)
                callback(true, summary, {});
            return;
        }

        m_totalSteps = static_cast<int>(actions.size());
        m_completedSteps = 0;
        emit progressChanged();

        executeActions(task, actions, 0, updatedManifest, SyncSummary{}, locker, callback);
    });
}

void SyncEngine::executeActions(const SyncTask &task, const QList<SyncAction> &actions, int index,
                                SyncManifest manifest, SyncSummary summary,
                                std::shared_ptr<QEventLoopLocker> locker,
                                std::function<void(bool ok, const SyncSummary &summary, const QString &error)> callback) {
    if (index >= actions.size()) {
        m_store->saveManifest(task.id, manifest);
        if (task.smartSync)
            summary.offloaded = runAutoOffload(task);
        emit manifestChanged(task.id);

        m_syncing = false;
        m_currentTaskId.clear();
        m_currentFile.clear();
        m_completedSteps = m_totalSteps;
        emit syncingChanged();
        emit progressChanged();
        if (callback)
            callback(summary.errors == 0, summary, summary.errors > 0 ? tr("Completed with %1 errors.").arg(summary.errors) : QString());
        return;
    }

    const SyncAction act = actions.at(index);
    m_currentFile = act.relativePath;
    m_completedSteps = index;
    emit progressChanged();

    auto next = [this, task, actions, index, locker, callback](SyncManifest m, SyncSummary s) {
        executeActions(task, actions, index + 1, std::move(m), s, locker, callback);
    };

    const QString localPath = localFullPath(task, act.relativePath);
    if (localPath.isEmpty()) {
        ++summary.errors;
        logEvent(task, QStringLiteral("error"), act.relativePath, act.size, tr("Rejected unsafe path."), true);
        next(std::move(manifest), summary);
        return;
    }
    const QString remotePath = remoteFullPath(task, act.relativePath);
    const qint64 nowSecs = QDateTime::currentSecsSinceEpoch();

    switch (act.kind) {
    case SyncAction::Kind::TrackOnlineDir:
    case SyncAction::Kind::TrackOnlineFile:
    case SyncAction::Kind::UpdateOnlineMeta: {
        SyncEntry entry;
        entry.relativePath = act.relativePath;
        entry.isDir = (act.kind == SyncAction::Kind::TrackOnlineDir);
        entry.size = act.size;
        entry.remoteMtime = act.remoteMtime;
        entry.state = HydrationState::Online;
        manifest.insert(act.relativePath, entry);
        ++summary.trackedOnline;
        if (act.kind == SyncAction::Kind::TrackOnlineFile)
            logEvent(task, QStringLiteral("online"), act.relativePath, act.size);
        next(std::move(manifest), summary);
        return;
    }

    case SyncAction::Kind::AdoptExisting: {
        SyncEntry entry = manifest.value(act.relativePath);
        entry.relativePath = act.relativePath;
        entry.isDir = QFileInfo(localPath).isDir();
        entry.size = act.size;
        entry.localMtime = act.localMtime;
        entry.remoteMtime = act.remoteMtime;
        entry.state = act.targetState;
        if (entry.lastAccessedAt <= 0)
            entry.lastAccessedAt = nowSecs;
        manifest.insert(act.relativePath, entry);
        next(std::move(manifest), summary);
        return;
    }

    case SyncAction::Kind::ForgetBaseline: {
        manifest.remove(act.relativePath);
        next(std::move(manifest), summary);
        return;
    }

    case SyncAction::Kind::CreateLocalDir: {
        m_suppressWatch = true;
        const bool ok = QDir().mkpath(localPath);
        m_suppressWatch = false;
        if (ok) {
            SyncEntry entry;
            entry.relativePath = act.relativePath;
            entry.isDir = true;
            entry.localMtime = QFileInfo(localPath).lastModified().toSecsSinceEpoch();
            entry.remoteMtime = act.remoteMtime;
            entry.state = HydrationState::Hydrated;
            manifest.insert(act.relativePath, entry);
            ++summary.downloaded;
        } else {
            ++summary.errors;
            logEvent(task, QStringLiteral("error"), act.relativePath, 0, tr("Could not create local folder."), true);
        }
        next(std::move(manifest), summary);
        return;
    }

    case SyncAction::Kind::CreateRemoteDir: {
        m_client->createFolder(remotePath, [this, task, act, manifest, summary, next](bool ok, const QString &err) mutable {
            if (ok) {
                SyncEntry entry;
                entry.relativePath = act.relativePath;
                entry.isDir = true;
                entry.localMtime = act.localMtime;
                entry.remoteMtime = QDateTime::currentSecsSinceEpoch();
                entry.state = HydrationState::Hydrated;
                manifest.insert(act.relativePath, entry);
                ++summary.uploaded;
            } else {
                ++summary.errors;
                logEvent(task, QStringLiteral("error"), act.relativePath, 0, err, true);
            }
            next(std::move(manifest), summary);
        });
        return;
    }

    case SyncAction::Kind::UploadFile: {
        m_client->uploadFile(localPath, remotePath, act.localMtime,
                             [this, task, act, localPath, nowSecs, manifest, summary, next](
                                 bool ok, qint64 remoteMtime, const QString &err) mutable {
            if (ok) {
                const QFileInfo info(localPath);
                SyncEntry entry = manifest.value(act.relativePath);
                entry.relativePath = act.relativePath;
                entry.isDir = false;
                entry.size = info.size();
                entry.localMtime = info.lastModified().toSecsSinceEpoch();
                entry.remoteMtime = remoteMtime;
                entry.state = act.targetState;
                entry.lastAccessedAt = nowSecs;
                manifest.insert(act.relativePath, entry);
                ++summary.uploaded;
                logEvent(task, QStringLiteral("upload"), act.relativePath, entry.size);
            } else {
                ++summary.errors;
                logEvent(task, QStringLiteral("error"), act.relativePath, act.size, err, true);
            }
            next(std::move(manifest), summary);
        });
        return;
    }

    case SyncAction::Kind::DownloadFile: {
        m_suppressWatch = true;
        m_client->downloadFile(remotePath, localPath, act.remoteMtime,
                               [this, task, act, localPath, nowSecs, manifest, summary, next](
                                   bool ok, const QString &err) mutable {
            m_suppressWatch = false;
            if (ok) {
                const QFileInfo info(localPath);
                SyncEntry entry = manifest.value(act.relativePath);
                entry.relativePath = act.relativePath;
                entry.isDir = false;
                entry.size = info.size();
                entry.localMtime = info.lastModified().toSecsSinceEpoch();
                entry.remoteMtime = act.remoteMtime;
                entry.state = act.targetState;
                entry.lastAccessedAt = nowSecs;
                manifest.insert(act.relativePath, entry);
                ++summary.downloaded;
                logEvent(task, QStringLiteral("download"), act.relativePath, entry.size);
            } else {
                ++summary.errors;
                logEvent(task, QStringLiteral("error"), act.relativePath, act.size, err, true);
            }
            next(std::move(manifest), summary);
        });
        return;
    }

    case SyncAction::Kind::ResolveConflictKeepBoth: {
        const QString conflictRel = conflictCopyName(act.relativePath, QDateTime::currentDateTimeUtc());
        const QString conflictLocal = localFullPath(task, conflictRel);
        if (conflictLocal.isEmpty()) {
            ++summary.errors;
            logEvent(task, QStringLiteral("error"), act.relativePath, act.size, tr("Rejected unsafe path."), true);
            next(std::move(manifest), summary);
            return;
        }
        QString copyErr;
        m_suppressWatch = true;
        const bool copied = copyFileAtomically(localPath, conflictLocal, &copyErr);
        m_suppressWatch = false;
        if (!copied) {
            ++summary.errors;
            logEvent(task, QStringLiteral("error"), act.relativePath, act.size, copyErr, true);
            next(std::move(manifest), summary);
            return;
        }
        m_suppressWatch = true;
        m_client->downloadFile(remotePath, localPath, act.remoteMtime,
                               [this, task, act, localPath, conflictRel, nowSecs, manifest, summary, next](
                                   bool ok, const QString &err) mutable {
            m_suppressWatch = false;
            if (ok) {
                const QFileInfo info(localPath);
                SyncEntry entry;
                entry.relativePath = act.relativePath;
                entry.isDir = false;
                entry.size = info.size();
                entry.localMtime = info.lastModified().toSecsSinceEpoch();
                entry.remoteMtime = act.remoteMtime;
                entry.state = act.targetState;
                entry.lastAccessedAt = nowSecs;
                manifest.insert(act.relativePath, entry);
                ++summary.conflicts;
                logEvent(task, QStringLiteral("conflict"), act.relativePath, entry.size,
                         tr("Local copy preserved as %1").arg(conflictRel));
            } else {
                ++summary.errors;
                logEvent(task, QStringLiteral("error"), act.relativePath, act.size, err, true);
            }
            next(std::move(manifest), summary);
        });
        return;
    }

    case SyncAction::Kind::DeleteRemote: {
        m_client->deletePath(remotePath, [this, task, act, manifest, summary, next](bool ok, const QString &err) mutable {
            if (ok) {
                manifest.remove(act.relativePath);
                ++summary.deletedRemote;
                logEvent(task, QStringLiteral("delete-remote"), act.relativePath, act.size);
            } else {
                ++summary.errors;
                logEvent(task, QStringLiteral("error"), act.relativePath, act.size, err, true);
            }
            next(std::move(manifest), summary);
        });
        return;
    }

    case SyncAction::Kind::DeleteLocal: {
        const bool isDir = manifest.value(act.relativePath).isDir;
        m_suppressWatch = true;
        const bool ok = removeLocalSafely(localPath, isDir);
        m_suppressWatch = false;
        if (ok) {
            manifest.remove(act.relativePath);
            ++summary.deletedLocal;
            logEvent(task, QStringLiteral("delete-local"), act.relativePath, act.size);
        } else {
            ++summary.errors;
            logEvent(task, QStringLiteral("error"), act.relativePath, act.size, tr("Could not remove local file."), true);
        }
        next(std::move(manifest), summary);
        return;
    }
    }
}

void SyncEngine::hydrateFile(const SyncTask &task, const QString &relativePath,
                             std::function<void(bool ok, const QString &localFilePath, const QString &error)> callback) {
    if (!m_client || !m_client->isConnected()) {
        if (callback)
            callback(false, {}, tr("Connect to your Synology NAS before syncing."));
        return;
    }

    SyncManifest manifest = m_store->loadManifest(task.id);
    if (!manifest.contains(relativePath)) {
        if (callback)
            callback(false, {}, tr("File not found in sync manifest."));
        return;
    }

    const SyncEntry entry = manifest.value(relativePath);
    const QString localPath = localFullPath(task, relativePath);
    if (localPath.isEmpty()) {
        if (callback)
            callback(false, {}, tr("Rejected unsafe path."));
        return;
    }
    if (entry.isDir) {
        QDir().mkpath(localPath);
        if (callback)
            callback(true, localPath, {});
        return;
    }

    if (entry.state != HydrationState::Online && QFile::exists(localPath)) {
        touchFileAccess(task, relativePath);
        if (callback)
            callback(true, localPath, {});
        return;
    }

    auto locker = std::make_shared<QEventLoopLocker>();
    m_suppressWatch = true;
    m_client->downloadFile(remoteFullPath(task, relativePath), localPath, entry.remoteMtime,
                           [this, task, relativePath, localPath, locker, callback](bool ok, const QString &err) {
        m_suppressWatch = false;
        if (!ok) {
            logEvent(task, QStringLiteral("error"), relativePath, 0, err, true);
            if (callback)
                callback(false, {}, err);
            return;
        }

        SyncManifest current = m_store->loadManifest(task.id);
        SyncEntry updated = current.value(relativePath);
        const QFileInfo info(localPath);
        updated.relativePath = relativePath;
        updated.isDir = false;
        updated.size = info.size();
        updated.localMtime = info.lastModified().toSecsSinceEpoch();
        if (updated.state == HydrationState::Online)
            updated.state = HydrationState::Hydrated;
        updated.lastAccessedAt = QDateTime::currentSecsSinceEpoch();
        current.insert(relativePath, updated);
        m_store->saveManifest(task.id, current);
        emit manifestChanged(task.id);
        logEvent(task, QStringLiteral("hydrate"), relativePath, updated.size);
        if (callback)
            callback(true, localPath, {});
    });
}

bool SyncEngine::offloadFile(const SyncTask &task, const QString &relativePath, QString *error) {
    SyncManifest manifest = m_store->loadManifest(task.id);
    if (!manifest.contains(relativePath)) {
        if (error)
            *error = tr("File not found in sync manifest.");
        return false;
    }

    SyncEntry entry = manifest.value(relativePath);
    if (entry.isDir) {
        if (error)
            *error = tr("Folders cannot be offloaded directly.");
        return false;
    }
    if (entry.state == HydrationState::Online)
        return true;

    const QString localPath = localFullPath(task, relativePath);
    if (localPath.isEmpty()) {
        if (error)
            *error = tr("Rejected unsafe path.");
        return false;
    }
    const QFileInfo info(localPath);
    if (info.exists()) {
        SyncEntry disk;
        disk.isDir = false;
        disk.size = info.size();
        disk.localMtime = info.lastModified().toSecsSinceEpoch();
        if (!localMatchesBase(disk, entry)) {
            if (error)
                *error = tr("This file has unsynced local changes. Sync before freeing space.");
            return false;
        }
        m_suppressWatch = true;
        const bool removed = QFile::remove(localPath);
        m_suppressWatch = false;
        if (!removed) {
            if (error)
                *error = tr("Could not remove local cached copy.");
            return false;
        }
    }

    entry.state = HydrationState::Online;
    entry.localMtime = 0;
    manifest.insert(relativePath, entry);
    m_store->saveManifest(task.id, manifest);
    emit manifestChanged(task.id);
    logEvent(task, QStringLiteral("offload"), relativePath, entry.size);
    return true;
}

void SyncEngine::pinFile(const SyncTask &task, const QString &relativePath, bool pinned,
                         std::function<void(bool ok, const QString &error)> callback) {
    SyncManifest manifest = m_store->loadManifest(task.id);
    if (!manifest.contains(relativePath)) {
        if (callback)
            callback(false, tr("File not found in sync manifest."));
        return;
    }

    SyncEntry entry = manifest.value(relativePath);
    if (!pinned) {
        if (entry.state == HydrationState::Pinned) {
            entry.state = QFile::exists(localFullPath(task, relativePath))
                ? HydrationState::Hydrated
                : HydrationState::Online;
            manifest.insert(relativePath, entry);
            m_store->saveManifest(task.id, manifest);
            emit manifestChanged(task.id);
        }
        if (callback)
            callback(true, {});
        return;
    }

    if (entry.state == HydrationState::Online || !QFile::exists(localFullPath(task, relativePath))) {
        hydrateFile(task, relativePath, [this, task, relativePath, callback](bool ok, const QString &, const QString &err) {
            if (!ok) {
                if (callback)
                    callback(false, err);
                return;
            }
            SyncManifest current = m_store->loadManifest(task.id);
            if (current.contains(relativePath)) {
                current[relativePath].state = HydrationState::Pinned;
                m_store->saveManifest(task.id, current);
                emit manifestChanged(task.id);
            }
            if (callback)
                callback(true, {});
        });
        return;
    }

    entry.state = HydrationState::Pinned;
    manifest.insert(relativePath, entry);
    m_store->saveManifest(task.id, manifest);
    emit manifestChanged(task.id);
    if (callback)
        callback(true, {});
}

int SyncEngine::runAutoOffload(const SyncTask &task, qint64 nowEpochSecs) {
    if (!task.smartSync)
        return 0;
    const qint64 now = nowEpochSecs > 0 ? nowEpochSecs : QDateTime::currentSecsSinceEpoch();
    const SyncManifest manifest = m_store->loadManifest(task.id);
    const SyncManifest local = SyncStore::scanLocalDirectory(m_store->storageRoot(task), task.ignorePatterns);
    const QStringList candidates = planOffloads(task, manifest, local, now);
    int offloaded = 0;
    for (const QString &rel : candidates) {
        if (offloadFile(task, rel))
            ++offloaded;
    }
    return offloaded;
}

void SyncEngine::touchFileAccess(const SyncTask &task, const QString &relativePath, qint64 nowEpochSecs) {
    SyncManifest manifest = m_store->loadManifest(task.id);
    if (!manifest.contains(relativePath))
        return;
    manifest[relativePath].lastAccessedAt = nowEpochSecs > 0 ? nowEpochSecs : QDateTime::currentSecsSinceEpoch();
    m_store->saveManifest(task.id, manifest);
}

void SyncEngine::watchTasks(const QList<SyncTask> &tasks) {
    if (!m_watcher.directories().isEmpty())
        m_watcher.removePaths(m_watcher.directories());
    m_watchPathToTaskId.clear();

    for (const SyncTask &task : tasks) {
        if (task.paused)
            continue;
        const QString root = m_store->storageRoot(task);
        if (QDir(root).exists())
            registerWatchSubtree(task.id, root);
    }
}

void SyncEngine::registerWatchSubtree(const QString &taskId, const QString &rootPath) {
    m_watcher.addPath(rootPath);
    m_watchPathToTaskId.insert(rootPath, taskId);

    QDirIterator it(rootPath, QDir::Dirs | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    int count = 0;
    while (it.hasNext() && count < 512) {
        const QString dir = it.next();
        m_watcher.addPath(dir);
        m_watchPathToTaskId.insert(dir, taskId);
        ++count;
    }
}
