#include "syncengine.h"

#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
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
    if (local.size != base.size || mtimeDiffers(local.localMtime, base.localMtime))
        return false;
    if (!local.contentSha256.isEmpty() && !base.contentSha256.isEmpty())
        return local.contentSha256 == base.contentSha256;
    return true;
}

bool remoteMatchesBase(const SyncEntry &remote, const SyncEntry &base) {
    if (remote.isDir != base.isDir)
        return false;
    if (remote.isDir)
        return true;
    if (!remote.remoteHash.isEmpty() && !base.remoteHash.isEmpty())
        return remote.size == base.size && remote.remoteHash == base.remoteHash;
    if (!remote.remoteVersionId.isEmpty() && !base.remoteVersionId.isEmpty())
        return remote.size == base.size && remote.remoteVersionId == base.remoteVersionId;
    if (remote.remoteSyncId > 0 && base.remoteSyncId > 0)
        return remote.size == base.size && remote.remoteSyncId == base.remoteSyncId;
    return remote.size == base.size && !mtimeDiffers(remote.remoteMtime, base.remoteMtime);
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

// Strict eviction check: requires a verified transferred SHA-256 digest.
// Adopted or legacy entries without a digest are never auto-evicted.
bool localContentVerifiedForEviction(const QString &rootPath, const QString &relativePath, const SyncEntry &entry) {
    if (entry.contentSha256.isEmpty())
        return false;
    qint64 exactSize = 0;
    const QString diskSha = SyncStore::sha256ContainedFile(rootPath, relativePath, &exactSize);
    return !diskSha.isEmpty() && exactSize == entry.size && diskSha == entry.contentSha256;
}

// Content check before destructive local deletion or overwrite during sync.
// When a verified SHA-256 exists, verifies exact byte equality so same-size
// edits within 2s or mid-sync edits are never discarded.
bool localContentUnchangedSinceBase(const QString &rootPath, const QString &relativePath, const SyncEntry &entry) {
    if (!entry.contentSha256.isEmpty()) {
        qint64 exactSize = 0;
        const QString diskSha = SyncStore::sha256ContainedFile(rootPath, relativePath, &exactSize);
        return !diskSha.isEmpty() && exactSize == entry.size && diskSha == entry.contentSha256;
    }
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

bool isSafeTaskRoot(const SyncStore *store, const SyncTask &task, QString *reason = nullptr) {
    if (task.smartSync && task.mountOnDemand) {
        // When FUSE3 on-demand mounting is enabled, SyncEngine operates solely on
        // the private cache root (never touching the FUSE mountpoint itself, which
        // would recurse into FUSE during hydrateBlocking). SmartMount::mountTask
        // validates task.localPath with isSafeLocalSyncRoot() before mounting.
        const QString cacheRoot = store ? store->storageRoot(task) : QString();
        if (!SyncStore::isSafeTaskId(task.id) || !QDir::isAbsolutePath(task.localPath)
            || cacheRoot.isEmpty() || !SyncStore::isSafeLocalSyncRoot(cacheRoot, reason)) {
            if (reason && reason->isEmpty())
                *reason = QStringLiteral("Invalid mount-on-demand task root.");
            return false;
        }
        return true;
    }
    return SyncStore::isSafeLocalSyncRoot(task.localPath, reason);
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

QString SyncAction::kindToString(Kind k) {
    switch (k) {
    case Kind::CreateRemoteDir:
        return QStringLiteral("create-remote-dir");
    case Kind::CreateLocalDir:
        return QStringLiteral("create-local-dir");
    case Kind::TrackOnlineDir:
        return QStringLiteral("track-online-dir");
    case Kind::TrackOnlineFile:
        return QStringLiteral("track-online-file");
    case Kind::UpdateOnlineMeta:
        return QStringLiteral("update-online-meta");
    case Kind::UploadFile:
        return QStringLiteral("upload");
    case Kind::DownloadFile:
        return QStringLiteral("download");
    case Kind::DeleteRemote:
        return QStringLiteral("delete-remote");
    case Kind::DeleteLocal:
        return QStringLiteral("delete-local");
    case Kind::ResolveConflictKeepBoth:
        return QStringLiteral("conflict-keep-both");
    case Kind::AdoptExisting:
        return QStringLiteral("adopt");
    case Kind::ForgetBaseline:
        return QStringLiteral("forget-baseline");
    }
    return QStringLiteral("unknown");
}

bool SyncEngine::checkMassDeleteBreaker(const SyncManifest &baseline, const QList<SyncAction> &actions,
                                        int maxDeletes, int *plannedDeletesOut, int *trackedFilesOut) {
    int plannedDeletes = 0;
    for (const SyncAction &act : actions) {
        if (!act.isDir && (act.kind == SyncAction::Kind::DeleteLocal || act.kind == SyncAction::Kind::DeleteRemote))
            ++plannedDeletes;
    }
    int trackedFiles = 0;
    for (auto it = baseline.begin(); it != baseline.end(); ++it) {
        if (!it.value().isDir)
            ++trackedFiles;
    }
    if (plannedDeletesOut)
        *plannedDeletesOut = plannedDeletes;
    if (trackedFilesOut)
        *trackedFilesOut = trackedFiles;
    if (plannedDeletes <= 0)
        return false;
    const int limit = qMax(1, maxDeletes);
    if (plannedDeletes > limit)
        return true;
    return trackedFiles >= 4 && (plannedDeletes * 4 > trackedFiles);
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

    const SyncEntry *currentRemote = nullptr;
    auto push = [&](QList<SyncAction> &bucket, SyncAction act) {
        if (currentRemote) {
            act.remoteFileId = currentRemote->remoteFileId;
            act.remoteSyncId = currentRemote->remoteSyncId;
            act.remoteVersionId = currentRemote->remoteVersionId;
            act.remoteHash = currentRemote->remoteHash;
        }
        if (isDirectionAllowed(task.direction, act.kind))
            bucket.append(std::move(act));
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
        currentRemote = inRemote ? &rem : nullptr;

        // File vs directory type collision: never overwrite or delete either side.
        if (inLocal && inRemote && loc.isDir != rem.isDir)
            continue;
        if (inBase && ((inLocal && loc.isDir != base.isDir) || (inRemote && rem.isDir != base.isDir)))
            continue;

        const bool isDir = (inLocal && loc.isDir) || (inRemote && rem.isDir) || (inBase && base.isDir);

        // Smart Sync invariant: an Online placeholder is intentionally absent
        // from local disk, so never treat its absence locally as a deletion.
        if (inBase && base.state == HydrationState::Online) {
            if (!inLocal && inRemote) {
                if (!remoteMatchesBase(rem, base))
                    push(fileOps, {SyncAction::Kind::UpdateOnlineMeta, rel, isDir, rem.size, 0, rem.remoteMtime, HydrationState::Online});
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
                push(fileOps, {task.conflictPolicy == ConflictPolicy::KeepBoth
                                   ? SyncAction::Kind::ResolveConflictKeepBoth
                                   : SyncAction::Kind::DownloadFile,
                               rel, false, rem.size, loc.localMtime, rem.remoteMtime, HydrationState::Hydrated});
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
                    push(fileOps, {task.conflictPolicy == ConflictPolicy::KeepBoth
                                       ? SyncAction::Kind::ResolveConflictKeepBoth
                                       : SyncAction::Kind::DownloadFile,
                                   rel, false, rem.size, loc.localMtime, rem.remoteMtime, HydrationState::Hydrated});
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
                    push(fileOps, {task.conflictPolicy == ConflictPolicy::KeepBoth
                                       ? SyncAction::Kind::ResolveConflictKeepBoth
                                       : SyncAction::Kind::DownloadFile,
                                   rel, false, rem.size, loc.localMtime, rem.remoteMtime, keepState});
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

        // Never auto-offload pinned files, unverified entries (no SHA-256), or
        // files with unuploaded local edits.
        if (entry.state == HydrationState::Pinned || entry.contentSha256.isEmpty())
            continue;
        if (!rootPath.isEmpty()) {
            if (!localContentVerifiedForEviction(rootPath, entry.relativePath, entry))
                continue;
        } else {
            if (!localMatchesBase(loc, entry))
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

ManifestBinding SyncEngine::bindingForTask(const SyncTask &task, const QString &rootPath) const {
    return {
        m_client ? m_client->host() : QString(),
        m_client ? m_client->username() : QString(),
        QDir::cleanPath(task.localPath),
        normalizeRemotePath(task.remotePath),
        SyncStore::deviceIdForPath(rootPath),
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
                          std::function<void(bool ok, const SyncSummary &summary, const QString &error)> callback,
                          bool allowMassDelete, int maxDeletes) {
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
    if (!isSafeTaskRoot(m_store, task, &rootErr)) {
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

    // For established tasks, a missing local root (or an unmounted volume that
    // left an empty mountpoint on a different st_dev) must NOT proceed.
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

    const ManifestBinding currentBinding = bindingForTask(task, rootPath);
    if (!existingBinding.isEmpty()) {
        if (!existingBinding.matches(currentBinding)) {
            if (callback)
                callback(false, {}, tr("Sync folder target changed since last sync. Edit and relink this folder before syncing."));
            return;
        }
        if (existingBinding.rootDeviceId != 0 && currentBinding.rootDeviceId != 0
            && existingBinding.rootDeviceId != currentBinding.rootDeviceId) {
            if (callback)
                callback(false, {}, tr("Local sync folder filesystem changed (unmounted volume?); aborting sync to prevent deletions."));
            return;
        }
    }

    const LocalScanResult localScan = SyncStore::scanLocalDirectory(rootPath, task.ignorePatterns);
    if (!localScan.complete) {
        if (callback)
            callback(false, {}, tr("Local folder scan was incomplete: %1").arg(localScan.error));
        return;
    }

    m_syncing = true;
    const quint64 generation = ++m_syncGeneration;
    m_currentTaskId = task.id;
    m_currentFile.clear();
    m_completedSteps = 0;
    m_totalSteps = 0;
    emit syncingChanged();
    emit progressChanged();

    auto locker = std::make_shared<QEventLoopLocker>();
    const SyncManifest local = localScan.entries;

    m_client->listTree(task.remotePath, task.ignorePatterns,
                       [this, task, currentBinding, generation, dryRun, allowMassDelete, maxDeletes,
                        baseline, local, rootPath, locker, taskLock = std::move(taskLock), callback](
                           bool ok, const SyncManifest &remote, const QString &error) mutable {
        auto releaseLock = [&taskLock]() {
            if (taskLock) {
                taskLock->unlock();
                taskLock.reset();
            }
        };
        if (generation != m_syncGeneration || !m_client || m_client->host() != currentBinding.host
            || m_client->username() != currentBinding.username) {
            releaseLock();
            m_syncing = false;
            m_currentTaskId.clear();
            m_currentFile.clear();
            emit syncingChanged();
            if (callback)
                callback(false, {}, tr("Sync aborted because the NAS connection changed."));
            return;
        }

        if (!ok) {
            releaseLock();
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

        SyncManifest localWithDigests = local;
        SyncManifest updatedManifest = baseline;
        const qint64 planNowSecs = QDateTime::currentSecsSinceEpoch();
        for (auto it = updatedManifest.begin(); it != updatedManifest.end(); ++it) {
            if (localWithDigests.contains(it.key())) {
                SyncEntry &locEntry = localWithDigests[it.key()];
                const qint64 diskAtime = locEntry.lastAccessedAt;
                if (diskAtime > it.value().lastAccessedAt)
                    it.value().lastAccessedAt = diskAtime;

                // Git-style stat-cache + racy-window SHA-256 check: if a tracked
                // file has identical size and mtime within 2s, hash it whenever
                // its inode/ctime changed (catches same-size + restored-mtime
                // rewrites) or it lies inside the 2-second racy window.
                const SyncEntry &baseEntry = it.value();
                if (!baseEntry.isDir && !locEntry.isDir && baseEntry.state != HydrationState::Online
                    && !baseEntry.contentSha256.isEmpty()
                    && locEntry.size == baseEntry.size
                    && !mtimeDiffers(locEntry.localMtime, baseEntry.localMtime)) {
                    const bool statChanged = (baseEntry.localCtimeNs == 0)
                        || (locEntry.localCtimeNs != baseEntry.localCtimeNs)
                        || (baseEntry.localInode != 0 && locEntry.localInode != baseEntry.localInode);
                    const bool racyWindow = (qAbs(planNowSecs - locEntry.localMtime) <= kMtimeToleranceSecs)
                        && (locEntry.size <= 64 * 1024 * 1024);
                    if (statChanged || racyWindow)
                        locEntry.contentSha256 = SyncStore::sha256ContainedFile(rootPath, it.key());
                }
            }
        }

        const QList<SyncAction> actions = plan(task, updatedManifest, localWithDigests, remote);

        if (dryRun) {
            SyncSummary summary;
            summary.plannedActions = actions;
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
            releaseLock();
            m_syncing = false;
            m_currentTaskId.clear();
            emit syncingChanged();
            if (callback)
                callback(true, summary, {});
            return;
        }

        if (!allowMassDelete) {
            int plannedDeletes = 0;
            int trackedFiles = 0;
            if (checkMassDeleteBreaker(updatedManifest, actions, maxDeletes, &plannedDeletes, &trackedFiles)) {
                const QString msg = tr("Mass-delete circuit breaker tripped: %1 of %2 tracked files planned for deletion (limit %3 or 25%). Run with --allow-mass-delete to override.")
                                        .arg(plannedDeletes)
                                        .arg(trackedFiles)
                                        .arg(qMax(1, maxDeletes));
                releaseLock();
                m_syncing = false;
                m_currentTaskId.clear();
                emit syncingChanged();
                logEvent(task, QStringLiteral("error"), task.name, 0, msg, true);
                if (callback)
                    callback(false, {}, msg);
                return;
            }
        }

        m_totalSteps = static_cast<int>(actions.size());
        m_completedSteps = 0;
        emit progressChanged();

        executeActions(task, currentBinding, generation, actions, 0, std::move(updatedManifest), SyncSummary{}, locker, taskLock, callback);
    });
}

void SyncEngine::executeActions(const SyncTask &task, const ManifestBinding &binding, quint64 generation,
                                const QList<SyncAction> &actions, int index,
                                SyncManifest manifest, SyncSummary summary,
                                std::shared_ptr<QEventLoopLocker> locker,
                                std::shared_ptr<QLockFile> taskLock,
                                std::function<void(bool ok, const SyncSummary &summary, const QString &error)> callback) {
    while (index < actions.size()) {
        // Guard against connection identity changes mid-sync.
        if (generation != m_syncGeneration || !m_client || !m_client->isConnected()
            || m_client->host() != binding.host || m_client->username() != binding.username) {
            if (taskLock) {
                taskLock->unlock();
                taskLock.reset();
            }
            m_syncing = false;
            m_currentTaskId.clear();
            m_currentFile.clear();
            emit syncingChanged();
            if (callback)
                callback(false, summary, tr("Sync aborted because the NAS connection changed."));
            return;
        }

        const SyncAction &act = actions.at(index);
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

        auto resumeAsync = [this, task, binding, generation, actions, index, locker, taskLock, callback](SyncManifest m, SyncSummary s) {
            executeActions(task, binding, generation, actions, index + 1, std::move(m), s, locker, taskLock, callback);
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
            entry.remoteFileId = act.remoteFileId;
            entry.remoteSyncId = act.remoteSyncId;
            entry.remoteVersionId = act.remoteVersionId;
            entry.remoteHash = act.remoteHash;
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
            entry.isDir = act.isDir || QFileInfo(localPath).isDir();
            entry.size = act.size;
            entry.localMtime = act.localMtime;
            entry.remoteMtime = act.remoteMtime;
            entry.state = act.targetState;
            entry.remoteFileId = act.remoteFileId;
            entry.remoteSyncId = act.remoteSyncId;
            entry.remoteVersionId = act.remoteVersionId;
            entry.remoteHash = act.remoteHash;
            // Do NOT forge contentSha256 on adopted files: remote bytes were
            // never transferred, so this entry stays ineligible for eviction
            // until verified by an actual transfer.
            entry.contentSha256.clear();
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
            QString mkErr;
            m_suppressWatch = true;
            const bool ok = SyncStore::createContainedDir(rootPath, act.relativePath, &mkErr);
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
                logEvent(task, QStringLiteral("error"), act.relativePath, 0,
                         mkErr.isEmpty() ? tr("Could not create local folder.") : mkErr, true);
            }
            ++index;
            continue;
        }

        case SyncAction::Kind::DeleteLocal: {
            const bool isDir = act.isDir || manifest.value(act.relativePath).isDir;
            // Verify local file content hasn't been edited (including same-size
            // edits within 2s or mid-sync edits) before deleting!
            if (!isDir && manifest.contains(act.relativePath) && QFileInfo::exists(localPath)) {
                if (!localContentUnchangedSinceBase(rootPath, act.relativePath, manifest.value(act.relativePath))) {
                    logEvent(task, QStringLiteral("conflict"), act.relativePath, act.size,
                             tr("Skipped deleting modified local file."));
                    ++index;
                    continue;
                }
            }

            QString rmErr;
            m_suppressWatch = true;
            const bool ok = SyncStore::removeContained(rootPath, act.relativePath, isDir, &rmErr);
            m_suppressWatch = false;
            if (ok) {
                if (!isDir || !QDir(localPath).exists())
                    manifest.remove(act.relativePath);
                ++summary.deletedLocal;
                logEvent(task, QStringLiteral("delete-local"), act.relativePath, act.size);
            } else {
                ++summary.errors;
                logEvent(task, QStringLiteral("error"), act.relativePath, act.size,
                         rmErr.isEmpty() ? tr("Could not remove local file.") : rmErr, true);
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
                                 [this, task, act, rootPath, nowSecs, manifest, summary, resumeAsync](const UploadResult &res) mutable {
                if (res.ok) {
                    SyncEntry entry = manifest.value(act.relativePath);
                    entry.relativePath = act.relativePath;
                    entry.isDir = false;
                    entry.size = res.size;
                    entry.localMtime = act.localMtime;
                    entry.remoteMtime = res.remoteMtimeSecs;
                    entry.contentSha256 = res.sha256;
                    entry.state = act.targetState;
                    entry.lastAccessedAt = nowSecs;
                    entry.remoteFileId = res.remoteFileId;
                    entry.remoteSyncId = res.remoteSyncId;
                    entry.remoteVersionId = res.remoteVersionId;
                    entry.remoteHash = res.remoteHash;
                    SyncStore::statContainedFile(rootPath, act.relativePath, &entry.localMtime,
                                                 &entry.localInode, &entry.localCtimeNs);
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
            // If a tracked local file was modified (even same-size within 2s or
            // mid-sync) before overwriting it, preserve a conflict copy first!
            QString preservedConflict;
            if ((task.direction != SyncDirection::DownloadOnly || task.conflictPolicy == ConflictPolicy::KeepBoth)
                && manifest.contains(act.relativePath)
                && manifest.value(act.relativePath).state != HydrationState::Online
                && QFileInfo::exists(localPath)) {
                if (!localContentUnchangedSinceBase(rootPath, act.relativePath, manifest.value(act.relativePath))) {
                    QString conflictRel;
                    QString copyErr;
                    bool copied = false;
                    const QDateTime nowUtc = QDateTime::currentDateTimeUtc();
                    for (int attempt = 0; attempt < 16 && !copied; ++attempt) {
                        conflictRel = conflictCopyName(act.relativePath, nowUtc.addSecs(attempt));
                        m_suppressWatch = true;
                        copied = SyncStore::copyContainedFileAtomically(rootPath, act.relativePath, conflictRel, &copyErr);
                        m_suppressWatch = false;
                    }
                    if (!copied) {
                        ++summary.errors;
                        logEvent(task, QStringLiteral("error"), act.relativePath, act.size, copyErr, true);
                        ++index;
                        continue;
                    }
                    preservedConflict = conflictRel;
                }
            }

            m_suppressWatch = true;
            m_client->downloadFile(remotePath, rootPath, act.relativePath, act.remoteMtime, false,
                                   [this, task, act, rootPath, localPath, preservedConflict, nowSecs, manifest, summary, resumeAsync](const DownloadResult &res) mutable {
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
                    entry.remoteFileId = act.remoteFileId;
                    entry.remoteSyncId = act.remoteSyncId;
                    entry.remoteVersionId = act.remoteVersionId;
                    entry.remoteHash = act.remoteHash;
                    SyncStore::statContainedFile(rootPath, act.relativePath, &entry.localMtime,
                                                 &entry.localInode, &entry.localCtimeNs);
                    manifest.insert(act.relativePath, entry);
                    if (!preservedConflict.isEmpty()) {
                        ++summary.conflicts;
                        logEvent(task, QStringLiteral("conflict"), act.relativePath, entry.size,
                                 tr("Local copy preserved as %1").arg(preservedConflict));
                    } else {
                        ++summary.downloaded;
                        logEvent(task, QStringLiteral("download"), act.relativePath, entry.size);
                    }
                } else {
                    ++summary.errors;
                    logEvent(task, QStringLiteral("error"), act.relativePath, act.size, res.error, true);
                }
                resumeAsync(std::move(manifest), summary);
            });
            return;
        }

        case SyncAction::Kind::ResolveConflictKeepBoth: {
            QString conflictRel;
            QString copyErr;
            bool copied = false;
            const QDateTime nowUtc = QDateTime::currentDateTimeUtc();
            for (int attempt = 0; attempt < 16 && !copied; ++attempt) {
                conflictRel = conflictCopyName(act.relativePath, nowUtc.addSecs(attempt));
                if (localFullPath(task, conflictRel).isEmpty()) {
                    copyErr = tr("Rejected unsafe path.");
                    break;
                }
                m_suppressWatch = true;
                copied = SyncStore::copyContainedFileAtomically(rootPath, act.relativePath, conflictRel, &copyErr);
                m_suppressWatch = false;
            }
            if (!copied) {
                ++summary.errors;
                logEvent(task, QStringLiteral("error"), act.relativePath, act.size, copyErr, true);
                ++index;
                continue;
            }
            m_suppressWatch = true;
            m_client->downloadFile(remotePath, rootPath, act.relativePath, act.remoteMtime, false,
                                   [this, task, act, rootPath, localPath, conflictRel, nowSecs, manifest, summary, resumeAsync](const DownloadResult &res) mutable {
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
                    entry.remoteFileId = act.remoteFileId;
                    entry.remoteSyncId = act.remoteSyncId;
                    entry.remoteVersionId = act.remoteVersionId;
                    entry.remoteHash = act.remoteHash;
                    SyncStore::statContainedFile(rootPath, act.relativePath, &entry.localMtime,
                                                 &entry.localInode, &entry.localCtimeNs);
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

    // Reuse the already-held taskLock directly so eviction never stalls waiting
    // on a lock still referenced by an outer callback frame.
    if (manifestSaved && task.smartSync)
        summary.offloaded = runAutoOffloadLocked(task);

    if (taskLock) {
        taskLock->unlock();
        taskLock.reset();
    }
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
    if (!isSafeTaskRoot(m_store, task)) {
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
    ManifestBinding binding;
    SyncManifest manifest = m_store->loadManifest(task.id, &binding);
    const ManifestBinding currentBinding = bindingForTask(task, rootPath);
    if (!binding.isEmpty() && !binding.matches(currentBinding)) {
        taskLock.reset();
        if (callback)
            callback(false, {}, tr("Sync folder target changed since last sync. Edit and relink this folder before syncing."));
        return;
    }

    if (!manifest.contains(relativePath)) {
        taskLock.reset();
        if (callback)
            callback(false, {}, tr("File not found in sync manifest."));
        return;
    }

    const SyncEntry entry = manifest.value(relativePath);
    const QString localPath = localFullPath(task, relativePath);
    if (localPath.isEmpty()) {
        taskLock.reset();
        if (callback)
            callback(false, {}, tr("Rejected unsafe path."));
        return;
    }
    if (entry.isDir) {
        QString err;
        const bool ok = SyncStore::createContainedDir(rootPath, relativePath, &err);
        taskLock.reset();
        if (callback)
            callback(ok, ok ? localPath : QString(), err);
        return;
    }

    if (entry.state != HydrationState::Online && QFile::exists(localPath)) {
        manifest[relativePath].lastAccessedAt = QDateTime::currentSecsSinceEpoch();
        m_store->saveManifest(task.id, manifest, binding);
        taskLock.reset();
        if (callback)
            callback(true, localPath, {});
        return;
    }

    // Never overwrite a local file that appeared while the entry was Online.
    if (entry.state == HydrationState::Online && QFileInfo::exists(localPath)) {
        taskLock.reset();
        if (callback)
            callback(false, {}, tr("A local file already exists at this path; sync first to avoid overwriting it."));
        return;
    }

    auto locker = std::make_shared<QEventLoopLocker>();
    m_suppressWatch = true;
    const bool noOverwrite = (entry.state == HydrationState::Online);
    m_client->downloadFile(remoteFullPath(task, relativePath), rootPath, relativePath, entry.remoteMtime, noOverwrite,
                           [this, task, rootPath, binding, relativePath, localPath, locker, taskLock = std::move(taskLock), callback](const DownloadResult &res) mutable {
        auto releaseLock = [&taskLock]() {
            if (taskLock) {
                taskLock->unlock();
                taskLock.reset();
            }
        };
        m_suppressWatch = false;
        if (!res.ok) {
            releaseLock();
            logEvent(task, QStringLiteral("error"), relativePath, 0, res.error, true);
            if (callback)
                callback(false, {}, res.error);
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
        SyncStore::statContainedFile(rootPath, relativePath, &updated.localMtime,
                                     &updated.localInode, &updated.localCtimeNs);
        current.insert(relativePath, updated);

        QString saveErr;
        if (!m_store->saveManifest(task.id, current, currentBinding.isEmpty() ? binding : currentBinding, &saveErr)) {
            releaseLock();
            if (callback)
                callback(false, {}, tr("Could not save sync state: %1").arg(saveErr));
            return;
        }
        releaseLock();
        emit manifestChanged(task.id);
        logEvent(task, QStringLiteral("hydrate"), relativePath, updated.size);
        if (callback)
            callback(true, localPath, {});
    });
}

bool SyncEngine::offloadFileLocked(const SyncTask &task, const QString &relativePath, QString *error) {
    if (!isSafeTaskRoot(m_store, task)) {
        if (error)
            *error = tr("Rejected unsafe path.");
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
        if (!localContentVerifiedForEviction(rootPath, relativePath, entry)) {
            if (error)
                *error = tr("This file has unsynced local changes. Sync before freeing space.");
            return false;
        }
    }

    // Persist Online state BEFORE unlinking the local file.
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
        QString rmErr;
        m_suppressWatch = true;
        const bool removed = SyncStore::removeContained(rootPath, relativePath, false, &rmErr);
        m_suppressWatch = false;
        if (!removed) {
            manifest.insert(relativePath, previousEntry);
            m_store->saveManifest(task.id, manifest, binding);
            if (error)
                *error = rmErr.isEmpty() ? tr("Could not remove local cached copy.") : rmErr;
            return false;
        }
    }

    logEvent(task, QStringLiteral("offload"), relativePath, entry.size);
    return true;
}

bool SyncEngine::offloadFile(const SyncTask &task, const QString &relativePath, QString *error) {
    auto lock = m_store->lockTask(task.id);
    if (!lock) {
        if (error)
            *error = tr("Another process is currently syncing this folder.");
        return false;
    }
    const bool ok = offloadFileLocked(task, relativePath, error);
    lock.reset();
    if (ok)
        emit manifestChanged(task.id);
    return ok;
}

void SyncEngine::pinFile(const SyncTask &task, const QString &relativePath, bool pinned,
                         std::function<void(bool ok, const QString &error)> callback) {
    if (!isSafeTaskRoot(m_store, task)) {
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

int SyncEngine::runAutoOffloadLocked(const SyncTask &task, qint64 nowEpochSecs) {
    if (!task.smartSync || !isSafeTaskRoot(m_store, task))
        return 0;
    const qint64 now = nowEpochSecs > 0 ? nowEpochSecs : QDateTime::currentSecsSinceEpoch();
    const QString rootPath = m_store->storageRoot(task);
    const SyncManifest manifest = m_store->loadManifest(task.id);
    const LocalScanResult localScan = SyncStore::scanLocalDirectory(rootPath, task.ignorePatterns);
    if (!localScan.complete)
        return 0;
    const QStringList candidates = planOffloads(task, manifest, localScan.entries, now, rootPath);
    int offloaded = 0;
    for (const QString &rel : candidates) {
        if (offloadFileLocked(task, rel, nullptr))
            ++offloaded;
    }
    return offloaded;
}

int SyncEngine::runAutoOffload(const SyncTask &task, qint64 nowEpochSecs) {
    auto lock = m_store->lockTask(task.id);
    if (!lock)
        return 0;
    const int offloaded = runAutoOffloadLocked(task, nowEpochSecs);
    lock.reset();
    if (offloaded > 0)
        emit manifestChanged(task.id);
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
