#include "syncengine.h"

#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QSet>
#include <algorithm>
#include <unistd.h>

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

bool copyContainedFileAtomically(const QString &rootPath, const QString &relativePath,
                                 const QString &dstPath, QString *error) {
    const int fd = SyncStore::openContainedReadOnly(rootPath, relativePath, error);
    if (fd < 0)
        return false;

    QFile src;
    if (!src.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
        ::close(fd);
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

// Never recursively erase a directory: ignored or untracked files inside it
// must be preserved. Only remove an empty directory via rmdir().
bool removeLocalSafely(const QString &path, bool isDir) {
    if (isDir) {
        QDir dir(path);
        if (!dir.exists())
            return true;
        if (!dir.entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot).isEmpty())
            return true;
        return QDir().rmdir(path);
    }
    if (!QFile::exists(path))
        return true;
    if (QFile::moveToTrash(path))
        return true;
    return QFile::remove(path);
}

bool isDirectionAllowed(SyncDirection dir, SyncAction::Kind kind) {
    if (dir == SyncDirection::DownloadOnly) {
        switch (kind) {
        case SyncAction::Kind::UploadFile:
        case SyncAction::Kind::CreateRemoteDir:
        case SyncAction::Kind::DeleteRemote:
            return false;
        default:
            return true;
        }
    }
    if (dir == SyncDirection::UploadOnly) {
        switch (kind) {
        case SyncAction::Kind::DownloadFile:
        case SyncAction::Kind::CreateLocalDir:
        case SyncAction::Kind::DeleteLocal:
        case SyncAction::Kind::ResolveConflictKeepBoth:
            return false;
        default:
            return true;
        }
    }
    return true;
}

bool localContentMatchesEntry(const QString &rootPath, const QString &relativePath,
                              const SyncEntry &entry, const SyncEntry *diskHint = nullptr) {
    if (!entry.contentSha256.isEmpty()) {
        qint64 exactSize = 0;
        const QString diskSha = SyncStore::sha256ContainedFile(rootPath, relativePath, &exactSize);
        return !diskSha.isEmpty() && exactSize == entry.size && diskSha == entry.contentSha256;
    }
    if (diskHint)
        return localMatchesBase(*diskHint, entry);
    const QString fullPath = SyncStore::resolveContainedPath(rootPath, relativePath);
    if (fullPath.isEmpty())
        return false;
    const QFileInfo info(fullPath);
    if (!info.exists() || info.isSymLink())
        return false;
    SyncEntry disk;
    disk.isDir = info.isDir();
    disk.size = info.size();
    disk.localMtime = info.lastModified().toSecsSinceEpoch();
    return localMatchesBase(disk, entry);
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
    if (dot > 0)
        return dir + file.left(dot) + QStringLiteral(" (conflict %1)").arg(stamp) + file.mid(dot);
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

    auto push = [&](QList<SyncAction> &bucket, const SyncAction &act) {
        if (isDirectionAllowed(task.direction, act.kind))
            bucket.append(act);
    };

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
                    push(fileOps, {SyncAction::Kind::UpdateOnlineMeta, rel, isDir, rem.size, 0, rem.remoteMtime, HydrationState::Online});
                }
                continue;
            }
            if (!inLocal && !inRemote) {
                push(deletes, {SyncAction::Kind::ForgetBaseline, rel, isDir, 0, 0, 0, HydrationState::Hydrated});
                continue;
            }
            if (inLocal && !inRemote) {
                if (task.direction != SyncDirection::DownloadOnly) {
                    push(isDir ? dirCreates : fileOps,
                         {isDir ? SyncAction::Kind::CreateRemoteDir : SyncAction::Kind::UploadFile,
                          rel, isDir, loc.size, loc.localMtime, 0, HydrationState::Hydrated});
                }
                continue;
            }
            if (isDir) {
                push(dirCreates, {SyncAction::Kind::AdoptExisting, rel, true, 0, loc.localMtime, rem.remoteMtime, HydrationState::Hydrated});
                continue;
            }
            if (task.direction == SyncDirection::DownloadOnly) {
                push(fileOps, {SyncAction::Kind::DownloadFile, rel, false, rem.size, 0, rem.remoteMtime, HydrationState::Hydrated});
            } else if (task.direction == SyncDirection::UploadOnly) {
                push(fileOps, {SyncAction::Kind::UploadFile, rel, false, loc.size, loc.localMtime, 0, HydrationState::Hydrated});
            } else if (remoteMatchesBase(rem, base)) {
                push(fileOps, {SyncAction::Kind::UploadFile, rel, false, loc.size, loc.localMtime, 0, HydrationState::Hydrated});
            } else if (loc.size == rem.size && !mtimeDiffers(loc.localMtime, rem.remoteMtime)) {
                push(fileOps, {SyncAction::Kind::AdoptExisting, rel, false, loc.size, loc.localMtime, rem.remoteMtime, HydrationState::Hydrated});
            } else if (task.conflictPolicy == ConflictPolicy::PreferRemote) {
                push(fileOps, {SyncAction::Kind::DownloadFile, rel, false, rem.size, 0, rem.remoteMtime, HydrationState::Hydrated});
            } else if (task.conflictPolicy == ConflictPolicy::PreferLocal) {
                push(fileOps, {SyncAction::Kind::UploadFile, rel, false, loc.size, loc.localMtime, 0, HydrationState::Hydrated});
            } else {
                push(fileOps, {SyncAction::Kind::ResolveConflictKeepBoth, rel, false, rem.size, loc.localMtime, rem.remoteMtime, HydrationState::Hydrated});
            }
            continue;
        }

        // Directories (non-Online baseline or new).
        if (isDir) {
            if (!inBase) {
                if (inLocal && !inRemote && task.direction != SyncDirection::DownloadOnly) {
                    push(dirCreates, {SyncAction::Kind::CreateRemoteDir, rel, true, 0, loc.localMtime, 0, HydrationState::Hydrated});
                } else if (!inLocal && inRemote && task.direction != SyncDirection::UploadOnly) {
                    push(dirCreates, {task.smartSync ? SyncAction::Kind::TrackOnlineDir : SyncAction::Kind::CreateLocalDir,
                                      rel, true, 0, 0, rem.remoteMtime,
                                      task.smartSync ? HydrationState::Online : HydrationState::Hydrated});
                } else if (inLocal && inRemote) {
                    push(dirCreates, {SyncAction::Kind::AdoptExisting, rel, true, 0, loc.localMtime, rem.remoteMtime, HydrationState::Hydrated});
                }
            } else {
                if (!inLocal && inRemote && task.direction != SyncDirection::DownloadOnly) {
                    push(deletes, {SyncAction::Kind::DeleteRemote, rel, true, 0, 0, rem.remoteMtime, HydrationState::Hydrated});
                } else if (inLocal && !inRemote && task.direction != SyncDirection::UploadOnly) {
                    push(deletes, {SyncAction::Kind::DeleteLocal, rel, true, 0, loc.localMtime, 0, HydrationState::Hydrated});
                } else if (!inLocal && !inRemote) {
                    push(deletes, {SyncAction::Kind::ForgetBaseline, rel, true, 0, 0, 0, HydrationState::Hydrated});
                }
            }
            continue;
        }

        // Regular files not previously Online.
        if (!inBase) {
            if (inLocal && !inRemote) {
                if (task.direction != SyncDirection::DownloadOnly)
                    push(fileOps, {SyncAction::Kind::UploadFile, rel, false, loc.size, loc.localMtime, 0, HydrationState::Hydrated});
            } else if (!inLocal && inRemote) {
                if (task.direction != SyncDirection::UploadOnly) {
                    if (task.smartSync)
                        push(fileOps, {SyncAction::Kind::TrackOnlineFile, rel, false, rem.size, 0, rem.remoteMtime, HydrationState::Online});
                    else
                        push(fileOps, {SyncAction::Kind::DownloadFile, rel, false, rem.size, 0, rem.remoteMtime, HydrationState::Hydrated});
                }
            } else if (inLocal && inRemote) {
                if (loc.size == rem.size && !mtimeDiffers(loc.localMtime, rem.remoteMtime)) {
                    push(fileOps, {SyncAction::Kind::AdoptExisting, rel, false, loc.size, loc.localMtime, rem.remoteMtime, HydrationState::Hydrated});
                } else if (task.direction == SyncDirection::UploadOnly) {
                    push(fileOps, {SyncAction::Kind::UploadFile, rel, false, loc.size, loc.localMtime, 0, HydrationState::Hydrated});
                } else if (task.direction == SyncDirection::DownloadOnly) {
                    push(fileOps, {SyncAction::Kind::DownloadFile, rel, false, rem.size, 0, rem.remoteMtime, HydrationState::Hydrated});
                } else if (task.conflictPolicy == ConflictPolicy::PreferLocal) {
                    push(fileOps, {SyncAction::Kind::UploadFile, rel, false, loc.size, loc.localMtime, 0, HydrationState::Hydrated});
                } else if (task.conflictPolicy == ConflictPolicy::PreferRemote) {
                    push(fileOps, {SyncAction::Kind::DownloadFile, rel, false, rem.size, 0, rem.remoteMtime, HydrationState::Hydrated});
                } else {
                    push(fileOps, {SyncAction::Kind::ResolveConflictKeepBoth, rel, false, rem.size, loc.localMtime, rem.remoteMtime, HydrationState::Hydrated});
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
                    push(fileOps, {SyncAction::Kind::UploadFile, rel, false, loc.size, loc.localMtime, 0, keepState});
            } else if (!localChanged && remoteChanged) {
                if (task.direction != SyncDirection::UploadOnly)
                    push(fileOps, {SyncAction::Kind::DownloadFile, rel, false, rem.size, 0, rem.remoteMtime, keepState});
            } else {
                if (loc.size == rem.size && !mtimeDiffers(loc.localMtime, rem.remoteMtime)) {
                    push(fileOps, {SyncAction::Kind::AdoptExisting, rel, false, loc.size, loc.localMtime, rem.remoteMtime, keepState});
                } else if (task.direction == SyncDirection::UploadOnly) {
                    push(fileOps, {SyncAction::Kind::UploadFile, rel, false, loc.size, loc.localMtime, 0, keepState});
                } else if (task.direction == SyncDirection::DownloadOnly) {
                    push(fileOps, {SyncAction::Kind::DownloadFile, rel, false, rem.size, 0, rem.remoteMtime, keepState});
                } else if (task.conflictPolicy == ConflictPolicy::PreferLocal) {
                    push(fileOps, {SyncAction::Kind::UploadFile, rel, false, loc.size, loc.localMtime, 0, keepState});
                } else if (task.conflictPolicy == ConflictPolicy::PreferRemote) {
                    push(fileOps, {SyncAction::Kind::DownloadFile, rel, false, rem.size, 0, rem.remoteMtime, keepState});
                } else {
                    push(fileOps, {SyncAction::Kind::ResolveConflictKeepBoth, rel, false, rem.size, loc.localMtime, rem.remoteMtime, keepState});
                }
            }
        } else if (!inLocal && inRemote) {
            const bool remoteChanged = !remoteMatchesBase(rem, base);
            if (task.direction == SyncDirection::DownloadOnly) {
                push(fileOps, {SyncAction::Kind::DownloadFile, rel, false, rem.size, 0, rem.remoteMtime, keepState});
            } else if (task.direction == SyncDirection::UploadOnly) {
                // Upload-only must never download into the local folder.
                if (!remoteChanged)
                    push(deletes, {SyncAction::Kind::DeleteRemote, rel, false, rem.size, 0, rem.remoteMtime, HydrationState::Hydrated});
            } else if (remoteChanged) {
                push(fileOps, {SyncAction::Kind::DownloadFile, rel, false, rem.size, 0, rem.remoteMtime, keepState});
            } else {
                push(deletes, {SyncAction::Kind::DeleteRemote, rel, false, rem.size, 0, rem.remoteMtime, HydrationState::Hydrated});
            }
        } else if (inLocal && !inRemote) {
            const bool localChanged = !localMatchesBase(loc, base);
            if (task.direction == SyncDirection::UploadOnly) {
                push(fileOps, {SyncAction::Kind::UploadFile, rel, false, loc.size, loc.localMtime, 0, keepState});
            } else if (task.direction == SyncDirection::DownloadOnly) {
                // Download-only must never upload private local files to the NAS.
                if (!localChanged)
                    push(deletes, {SyncAction::Kind::DeleteLocal, rel, false, loc.size, loc.localMtime, 0, HydrationState::Hydrated});
            } else if (localChanged) {
                push(fileOps, {SyncAction::Kind::UploadFile, rel, false, loc.size, loc.localMtime, 0, keepState});
            } else {
                push(deletes, {SyncAction::Kind::DeleteLocal, rel, false, loc.size, loc.localMtime, 0, HydrationState::Hydrated});
            }
        } else {
            push(deletes, {SyncAction::Kind::ForgetBaseline, rel, false, 0, 0, 0, HydrationState::Hydrated});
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
                                     const SyncManifest &local, qint64 nowEpochSecs,
                                     const QString &rootPath) {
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
        if (!rootPath.isEmpty()) {
            if (!localContentMatchesEntry(rootPath, entry.relativePath, entry, &loc))
                continue;
        } else if (!localMatchesBase(loc, entry)) {
            continue;
        }

        qint64 lastUsed = qMax(entry.lastAccessedAt, loc.lastAccessedAt);
        if (lastUsed <= 0)
            lastUsed = qMax(entry.localMtime, loc.localMtime);

        eligible.append({entry.relativePath, loc.size, lastUsed});
    }

    QSet<QString> chosen;
    QStringList result;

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

ManifestBinding SyncEngine::bindingForTask(const SyncTask &task) const {
    return {
        m_client ? m_client->host() : QString(),
        m_client ? m_client->username() : QString(),
        QDir::cleanPath(task.localPath),
        normalizeRemotePath(task.remotePath),
    };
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

    auto taskLock = std::shared_ptr<QLockFile>(m_store->lockTask(task.id).release());
    if (!taskLock) {
        if (callback)
            callback(false, {}, tr("Another process is currently syncing this folder."));
        return;
    }

    const QString rootPath = m_store->storageRoot(task);
    if (rootPath.isEmpty()) {
        if (callback)
            callback(false, {}, tr("Rejected unsafe path."));
        return;
    }

    ManifestBinding existingBinding;
    const SyncManifest baseline = m_store->loadManifest(task.id, &existingBinding);
    const ManifestBinding currentBinding = bindingForTask(task);
    if (!existingBinding.isEmpty() && !existingBinding.matches(currentBinding)) {
        if (callback)
            callback(false, {}, tr("Sync folder target changed since last sync. Edit and relink this folder before syncing."));
        return;
    }

    // For established tasks, a missing local root (e.g. an unmounted external
    // drive) must NOT be recreated as an empty folder, or sync would infer
    // mass deletions on the NAS.
    if (!QDir(rootPath).exists()) {
        if (!baseline.isEmpty()) {
            if (callback)
                callback(false, {}, tr("Local sync folder is missing or unmounted; aborting sync to prevent deletions."));
            return;
        }
        if (!QDir().mkpath(rootPath)) {
            if (callback)
                callback(false, {}, tr("Could not create local folder: %1").arg(rootPath));
            return;
        }
    }

    m_syncing = true;
    m_currentTaskId = task.id;
    m_currentFile.clear();
    m_completedSteps = 0;
    m_totalSteps = 0;
    emit syncingChanged();
    emit progressChanged();

    auto locker = std::make_shared<QEventLoopLocker>();
    const SyncManifest local = SyncStore::scanLocalDirectory(rootPath, task.ignorePatterns);

    m_client->listTree(task.remotePath, task.ignorePatterns,
                       [this, task, currentBinding, dryRun, baseline, local, rootPath, locker, taskLock, callback](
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
            summary.offloaded = static_cast<int>(planOffloads(task, updatedManifest, local, QDateTime::currentSecsSinceEpoch(), rootPath).size());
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

        executeActions(task, currentBinding, actions, 0, std::move(updatedManifest), SyncSummary{}, locker, taskLock, callback);
    });
}

void SyncEngine::executeActions(const SyncTask &task, const ManifestBinding &binding,
                                const QList<SyncAction> &actions, int index,
                                SyncManifest manifest, SyncSummary summary,
                                std::shared_ptr<QEventLoopLocker> locker,
                                std::shared_ptr<QLockFile> taskLock,
                                std::function<void(bool ok, const SyncSummary &summary, const QString &error)> callback) {
    // Process synchronous metadata/local actions iteratively so large initial
    // Smart Sync indexes never exhaust the call stack.
    while (index < actions.size()) {
        const SyncAction act = actions.at(index);
        m_currentFile = act.relativePath;
        m_completedSteps = index;
        if (index % 64 == 0)
            emit progressChanged();

        const QString rootPath = m_store->storageRoot(task);
        const QString localPath = localFullPath(task, act.relativePath);
        if (localPath.isEmpty()) {
            ++summary.errors;
            logEvent(task, QStringLiteral("error"), act.relativePath, act.size, tr("Rejected unsafe path."), true);
            ++index;
            continue;
        }
        const QString remotePath = remoteFullPath(task, act.relativePath);
        const qint64 nowSecs = QDateTime::currentSecsSinceEpoch();

        auto resumeAsync = [this, task, binding, actions, index, locker, taskLock, callback](SyncManifest m, SyncSummary s) {
            executeActions(task, binding, actions, index + 1, std::move(m), s, locker, taskLock, callback);
        };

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
            ++index;
            continue;
        }

        case SyncAction::Kind::AdoptExisting: {
            SyncEntry entry = manifest.value(act.relativePath);
            entry.relativePath = act.relativePath;
            entry.isDir = QFileInfo(localPath).isDir();
            entry.size = act.size;
            entry.localMtime = act.localMtime;
            entry.remoteMtime = act.remoteMtime;
            entry.state = act.targetState;
            if (!entry.isDir && entry.contentSha256.isEmpty())
                entry.contentSha256 = SyncStore::sha256ContainedFile(rootPath, act.relativePath);
            if (entry.lastAccessedAt <= 0)
                entry.lastAccessedAt = nowSecs;
            manifest.insert(act.relativePath, entry);
            ++index;
            continue;
        }

        case SyncAction::Kind::ForgetBaseline: {
            manifest.remove(act.relativePath);
            ++index;
            continue;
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
            ++index;
            continue;
        }

        case SyncAction::Kind::DeleteLocal: {
            const bool isDir = act.isDir || manifest.value(act.relativePath).isDir;
            m_suppressWatch = true;
            const bool ok = removeLocalSafely(localPath, isDir);
            m_suppressWatch = false;
            if (ok) {
                if (!isDir || !QDir(localPath).exists())
                    manifest.remove(act.relativePath);
                ++summary.deletedLocal;
                logEvent(task, QStringLiteral("delete-local"), act.relativePath, act.size);
            } else {
                ++summary.errors;
                logEvent(task, QStringLiteral("error"), act.relativePath, act.size, tr("Could not remove local file."), true);
            }
            ++index;
            continue;
        }

        case SyncAction::Kind::CreateRemoteDir: {
            m_client->createFolder(remotePath, [this, task, act, manifest, summary, resumeAsync](bool ok, const QString &err) mutable {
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
                resumeAsync(std::move(manifest), summary);
            });
            return;
        }

        case SyncAction::Kind::UploadFile: {
            m_client->uploadFile(rootPath, act.relativePath, remotePath, act.localMtime,
                                 [this, task, act, nowSecs, manifest, summary, resumeAsync](const UploadResult &res) mutable {
                if (res.ok) {
                    SyncEntry entry = manifest.value(act.relativePath);
                    entry.relativePath = act.relativePath;
                    entry.isDir = false;
                    // Record the exact size, mtime, and SHA-256 of the uploaded
                    // snapshot so any edit made while the upload was in flight
                    // is detected on the next sync and never evicted.
                    entry.size = res.size;
                    entry.localMtime = act.localMtime;
                    entry.remoteMtime = res.remoteMtimeSecs;
                    entry.contentSha256 = res.sha256;
                    entry.state = act.targetState;
                    entry.lastAccessedAt = nowSecs;
                    manifest.insert(act.relativePath, entry);
                    ++summary.uploaded;
                    logEvent(task, QStringLiteral("upload"), act.relativePath, entry.size);
                } else {
                    ++summary.errors;
                    logEvent(task, QStringLiteral("error"), act.relativePath, act.size, res.error, true);
                }
                resumeAsync(std::move(manifest), summary);
            });
            return;
        }

        case SyncAction::Kind::DownloadFile: {
            m_suppressWatch = true;
            m_client->downloadFile(remotePath, localPath, act.remoteMtime,
                                   [this, task, act, localPath, nowSecs, manifest, summary, resumeAsync](const DownloadResult &res) mutable {
                m_suppressWatch = false;
                if (res.ok) {
                    const QFileInfo info(localPath);
                    SyncEntry entry = manifest.value(act.relativePath);
                    entry.relativePath = act.relativePath;
                    entry.isDir = false;
                    entry.size = res.size;
                    entry.localMtime = info.lastModified().toSecsSinceEpoch();
                    entry.remoteMtime = act.remoteMtime;
                    entry.contentSha256 = res.sha256;
                    entry.state = act.targetState;
                    entry.lastAccessedAt = nowSecs;
                    manifest.insert(act.relativePath, entry);
                    ++summary.downloaded;
                    logEvent(task, QStringLiteral("download"), act.relativePath, entry.size);
                } else {
                    ++summary.errors;
                    logEvent(task, QStringLiteral("error"), act.relativePath, act.size, res.error, true);
                }
                resumeAsync(std::move(manifest), summary);
            });
            return;
        }

        case SyncAction::Kind::ResolveConflictKeepBoth: {
            const QString conflictRel = conflictCopyName(act.relativePath, QDateTime::currentDateTimeUtc());
            const QString conflictLocal = localFullPath(task, conflictRel);
            if (conflictLocal.isEmpty()) {
                ++summary.errors;
                logEvent(task, QStringLiteral("error"), act.relativePath, act.size, tr("Rejected unsafe path."), true);
                ++index;
                continue;
            }
            QString copyErr;
            m_suppressWatch = true;
            const bool copied = copyContainedFileAtomically(rootPath, act.relativePath, conflictLocal, &copyErr);
            m_suppressWatch = false;
            if (!copied) {
                ++summary.errors;
                logEvent(task, QStringLiteral("error"), act.relativePath, act.size, copyErr, true);
                ++index;
                continue;
            }
            m_suppressWatch = true;
            m_client->downloadFile(remotePath, localPath, act.remoteMtime,
                                   [this, task, act, localPath, conflictRel, nowSecs, manifest, summary, resumeAsync](const DownloadResult &res) mutable {
                m_suppressWatch = false;
                if (res.ok) {
                    const QFileInfo info(localPath);
                    SyncEntry entry;
                    entry.relativePath = act.relativePath;
                    entry.isDir = false;
                    entry.size = res.size;
                    entry.localMtime = info.lastModified().toSecsSinceEpoch();
                    entry.remoteMtime = act.remoteMtime;
                    entry.contentSha256 = res.sha256;
                    entry.state = act.targetState;
                    entry.lastAccessedAt = nowSecs;
                    manifest.insert(act.relativePath, entry);
                    ++summary.conflicts;
                    logEvent(task, QStringLiteral("conflict"), act.relativePath, entry.size,
                             tr("Local copy preserved as %1").arg(conflictRel));
                } else {
                    ++summary.errors;
                    logEvent(task, QStringLiteral("error"), act.relativePath, act.size, res.error, true);
                }
                resumeAsync(std::move(manifest), summary);
            });
            return;
        }

        case SyncAction::Kind::DeleteRemote: {
            const bool isDir = act.isDir || manifest.value(act.relativePath).isDir;
            m_client->deletePath(remotePath, isDir, [this, task, act, manifest, summary, resumeAsync](bool ok, const QString &err) mutable {
                if (ok) {
                    manifest.remove(act.relativePath);
                    ++summary.deletedRemote;
                    logEvent(task, QStringLiteral("delete-remote"), act.relativePath, act.size);
                } else {
                    ++summary.errors;
                    logEvent(task, QStringLiteral("error"), act.relativePath, act.size, err, true);
                }
                resumeAsync(std::move(manifest), summary);
            });
            return;
        }
        }
    }

    QString saveErr;
    const bool manifestSaved = m_store->saveManifest(task.id, manifest, binding, &saveErr);
    if (!manifestSaved) {
        ++summary.errors;
        logEvent(task, QStringLiteral("error"), task.name, 0,
                 tr("Could not save sync state: %1").arg(saveErr), true);
    }

    // Release the sync lock before runAutoOffload acquires it per-file.
    taskLock.reset();
    if (manifestSaved && task.smartSync)
        summary.offloaded = runAutoOffload(task);
    emit manifestChanged(task.id);

    m_syncing = false;
    m_currentTaskId.clear();
    m_currentFile.clear();
    m_completedSteps = m_totalSteps;
    emit syncingChanged();
    emit progressChanged();
    if (callback) {
        callback(summary.errors == 0, summary,
                 summary.errors > 0 ? tr("Completed with %1 errors.").arg(summary.errors) : QString());
    }
}

void SyncEngine::hydrateFile(const SyncTask &task, const QString &relativePath,
                             std::function<void(bool ok, const QString &localFilePath, const QString &error)> callback) {
    if (!m_client || !m_client->isConnected()) {
        if (callback)
            callback(false, {}, tr("Connect to your Synology NAS before syncing."));
        return;
    }
    if (!SyncStore::isSafeLocalSyncRoot(task.localPath)) {
        if (callback)
            callback(false, {}, tr("Rejected unsafe path."));
        return;
    }

    ManifestBinding binding;
    SyncManifest manifest = m_store->loadManifest(task.id, &binding);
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
                           [this, task, binding, relativePath, localPath, locker, callback](const DownloadResult &res) {
        m_suppressWatch = false;
        if (!res.ok) {
            logEvent(task, QStringLiteral("error"), relativePath, 0, res.error, true);
            if (callback)
                callback(false, {}, res.error);
            return;
        }

        auto lock = m_store->lockTask(task.id);
        if (!lock) {
            if (callback)
                callback(false, {}, tr("Another process is currently syncing this folder."));
            return;
        }

        ManifestBinding currentBinding;
        SyncManifest current = m_store->loadManifest(task.id, &currentBinding);
        SyncEntry updated = current.value(relativePath);
        const QFileInfo info(localPath);
        updated.relativePath = relativePath;
        updated.isDir = false;
        updated.size = res.size;
        updated.localMtime = info.lastModified().toSecsSinceEpoch();
        updated.contentSha256 = res.sha256;
        if (updated.state == HydrationState::Online)
            updated.state = HydrationState::Hydrated;
        updated.lastAccessedAt = QDateTime::currentSecsSinceEpoch();
        current.insert(relativePath, updated);

        QString saveErr;
        if (!m_store->saveManifest(task.id, current, currentBinding.isEmpty() ? binding : currentBinding, &saveErr)) {
            lock.reset();
            if (callback)
                callback(false, {}, tr("Could not save sync state: %1").arg(saveErr));
            return;
        }
        lock.reset();
        emit manifestChanged(task.id);
        logEvent(task, QStringLiteral("hydrate"), relativePath, updated.size);
        if (callback)
            callback(true, localPath, {});
    });
}

bool SyncEngine::offloadFile(const SyncTask &task, const QString &relativePath, QString *error) {
    if (!SyncStore::isSafeLocalSyncRoot(task.localPath)) {
        if (error)
            *error = tr("Rejected unsafe path.");
        return false;
    }

    auto lock = m_store->lockTask(task.id);
    if (!lock) {
        if (error)
            *error = tr("Another process is currently syncing this folder.");
        return false;
    }

    ManifestBinding binding;
    SyncManifest manifest = m_store->loadManifest(task.id, &binding);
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

    const QString rootPath = m_store->storageRoot(task);
    const QString localPath = localFullPath(task, relativePath);
    if (localPath.isEmpty()) {
        if (error)
            *error = tr("Rejected unsafe path.");
        return false;
    }

    const QFileInfo info(localPath);
    if (info.exists()) {
        if (!localContentMatchesEntry(rootPath, relativePath, entry)) {
            if (error)
                *error = tr("This file has unsynced local changes. Sync before freeing space.");
            return false;
        }
    }

    // Persist Online state BEFORE unlinking the local file. If we crash or the
    // manifest write fails, the NAS copy is never mistaken for locally deleted.
    const SyncEntry previousEntry = entry;
    entry.state = HydrationState::Online;
    entry.localMtime = 0;
    manifest.insert(relativePath, entry);

    QString saveErr;
    if (!m_store->saveManifest(task.id, manifest, binding, &saveErr)) {
        if (error)
            *error = tr("Could not save sync state: %1").arg(saveErr);
        return false;
    }

    if (info.exists()) {
        m_suppressWatch = true;
        const bool removed = QFile::remove(localPath);
        m_suppressWatch = false;
        if (!removed) {
            manifest.insert(relativePath, previousEntry);
            m_store->saveManifest(task.id, manifest, binding);
            lock.reset();
            if (error)
                *error = tr("Could not remove local cached copy.");
            return false;
        }
    }

    lock.reset();
    emit manifestChanged(task.id);
    logEvent(task, QStringLiteral("offload"), relativePath, entry.size);
    return true;
}

void SyncEngine::pinFile(const SyncTask &task, const QString &relativePath, bool pinned,
                         std::function<void(bool ok, const QString &error)> callback) {
    if (!SyncStore::isSafeLocalSyncRoot(task.localPath)) {
        if (callback)
            callback(false, tr("Rejected unsafe path."));
        return;
    }

    ManifestBinding binding;
    SyncManifest manifest = m_store->loadManifest(task.id, &binding);
    if (!manifest.contains(relativePath)) {
        if (callback)
            callback(false, tr("File not found in sync manifest."));
        return;
    }

    const QString localPath = localFullPath(task, relativePath);
    if (localPath.isEmpty()) {
        if (callback)
            callback(false, tr("Rejected unsafe path."));
        return;
    }

    SyncEntry entry = manifest.value(relativePath);
    if (!pinned) {
        auto lock = m_store->lockTask(task.id);
        if (!lock) {
            if (callback)
                callback(false, tr("Another process is currently syncing this folder."));
            return;
        }
        if (entry.state == HydrationState::Pinned) {
            entry.state = QFile::exists(localPath) ? HydrationState::Hydrated : HydrationState::Online;
            manifest.insert(relativePath, entry);
            QString saveErr;
            if (!m_store->saveManifest(task.id, manifest, binding, &saveErr)) {
                lock.reset();
                if (callback)
                    callback(false, tr("Could not save sync state: %1").arg(saveErr));
                return;
            }
            lock.reset();
            emit manifestChanged(task.id);
        }
        if (callback)
            callback(true, {});
        return;
    }

    if (entry.state == HydrationState::Online || !QFile::exists(localPath)) {
        hydrateFile(task, relativePath, [this, task, relativePath, callback](bool ok, const QString &, const QString &err) {
            if (!ok) {
                if (callback)
                    callback(false, err);
                return;
            }
            auto lock = m_store->lockTask(task.id);
            if (!lock) {
                if (callback)
                    callback(false, tr("Another process is currently syncing this folder."));
                return;
            }
            ManifestBinding currentBinding;
            SyncManifest current = m_store->loadManifest(task.id, &currentBinding);
            if (current.contains(relativePath)) {
                current[relativePath].state = HydrationState::Pinned;
                QString saveErr;
                if (!m_store->saveManifest(task.id, current, currentBinding, &saveErr)) {
                    lock.reset();
                    if (callback)
                        callback(false, tr("Could not save sync state: %1").arg(saveErr));
                    return;
                }
                lock.reset();
                emit manifestChanged(task.id);
            } else {
                lock.reset();
            }
            if (callback)
                callback(true, {});
        });
        return;
    }

    auto lock = m_store->lockTask(task.id);
    if (!lock) {
        if (callback)
            callback(false, tr("Another process is currently syncing this folder."));
        return;
    }
    entry.state = HydrationState::Pinned;
    manifest.insert(relativePath, entry);
    QString saveErr;
    if (!m_store->saveManifest(task.id, manifest, binding, &saveErr)) {
        lock.reset();
        if (callback)
            callback(false, tr("Could not save sync state: %1").arg(saveErr));
        return;
    }
    lock.reset();
    emit manifestChanged(task.id);
    if (callback)
        callback(true, {});
}

int SyncEngine::runAutoOffload(const SyncTask &task, qint64 nowEpochSecs) {
    if (!task.smartSync || !SyncStore::isSafeLocalSyncRoot(task.localPath))
        return 0;
    const qint64 now = nowEpochSecs > 0 ? nowEpochSecs : QDateTime::currentSecsSinceEpoch();
    const QString rootPath = m_store->storageRoot(task);
    const SyncManifest manifest = m_store->loadManifest(task.id);
    const SyncManifest local = SyncStore::scanLocalDirectory(rootPath, task.ignorePatterns);
    const QStringList candidates = planOffloads(task, manifest, local, now, rootPath);
    int offloaded = 0;
    for (const QString &rel : candidates) {
        if (offloadFile(task, rel))
            ++offloaded;
    }
    return offloaded;
}

void SyncEngine::touchFileAccess(const SyncTask &task, const QString &relativePath, qint64 nowEpochSecs) {
    auto lock = m_store->lockTask(task.id, 1000);
    if (!lock)
        return;
    ManifestBinding binding;
    SyncManifest manifest = m_store->loadManifest(task.id, &binding);
    if (!manifest.contains(relativePath))
        return;
    manifest[relativePath].lastAccessedAt = nowEpochSecs > 0 ? nowEpochSecs : QDateTime::currentSecsSinceEpoch();
    m_store->saveManifest(task.id, manifest, binding);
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
