#include "syncstore.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QUuid>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#endif

namespace {

bool scanDirFd(int dirFd, const QString &relPrefix, const QStringList &ignorePatterns,
               SyncManifest *entries, QString *error) {
    const int dupFd = ::fcntl(dirFd, F_DUPFD_CLOEXEC, 0);
    if (dupFd < 0) {
        if (error)
            *error = qt_error_string(errno);
        return false;
    }
    DIR *dir = ::fdopendir(dupFd);
    if (!dir) {
        const int err = errno;
        ::close(dupFd);
        if (error)
            *error = qt_error_string(err);
        return false;
    }

    for (;;) {
        errno = 0;
        struct dirent *ent = ::readdir(dir);
        if (!ent) {
            if (errno != 0) {
                const int err = errno;
                ::closedir(dir);
                if (error)
                    *error = qt_error_string(err);
                return false;
            }
            break;
        }

        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0)
            continue;

        const QString name = QString::fromUtf8(ent->d_name);
        const QString rel = relPrefix.isEmpty() ? name : (relPrefix + QLatin1Char('/') + name);
        if (SyncStore::isIgnored(rel, ignorePatterns))
            continue;

        struct stat st{};
        if (::fstatat(dirFd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            const int err = errno;
            ::closedir(dir);
            if (error)
                *error = QStringLiteral("%1: %2").arg(rel, qt_error_string(err));
            return false;
        }

        if (S_ISLNK(st.st_mode))
            continue;
        if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode))
            continue;

        SyncEntry entry;
        entry.relativePath = rel;
        entry.isDir = S_ISDIR(st.st_mode);
        entry.size = entry.isDir ? 0 : static_cast<qint64>(st.st_size);
        entry.localMtime = static_cast<qint64>(st.st_mtim.tv_sec);
        entry.state = HydrationState::Hydrated;
        const qint64 atime = static_cast<qint64>(st.st_atim.tv_sec);
        entry.lastAccessedAt = atime > 0 ? atime : entry.localMtime;
        entry.localInode = static_cast<quint64>(st.st_ino);
        entry.localCtimeNs = static_cast<qint64>(st.st_ctim.tv_sec) * 1000000000LL
            + static_cast<qint64>(st.st_ctim.tv_nsec);
        entries->insert(rel, entry);

        if (entry.isDir) {
            const int childFd = ::openat(dirFd, ent->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (childFd < 0) {
                const int err = errno;
                ::closedir(dir);
                if (error)
                    *error = QStringLiteral("%1: %2").arg(rel, qt_error_string(err));
                return false;
            }
            const bool ok = scanDirFd(childFd, rel, ignorePatterns, entries, error);
            ::close(childFd);
            if (!ok) {
                ::closedir(dir);
                return false;
            }
        }
    }

    ::closedir(dir);
    return true;
}

bool verifyCacheStrictlyCleanFd(int dirFd, const QString &relPrefix, const SyncManifest &manifest) {
    const int dupFd = ::fcntl(dirFd, F_DUPFD_CLOEXEC, 0);
    if (dupFd < 0)
        return false;
    DIR *dir = ::fdopendir(dupFd);
    if (!dir) {
        ::close(dupFd);
        return false;
    }

    for (;;) {
        errno = 0;
        struct dirent *ent = ::readdir(dir);
        if (!ent) {
            const bool ok = (errno == 0);
            ::closedir(dir);
            return ok;
        }
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0)
            continue;

        const QString name = QString::fromUtf8(ent->d_name);
        const QString rel = relPrefix.isEmpty() ? name : (relPrefix + QLatin1Char('/') + name);
        // Never skip ignored, temporary, or oddly-named entries during cache
        // retirement: anything outside our strict manifest verification must be
        // rescued rather than deleted.
        if (!SyncStore::isSafeRelativePath(rel)) {
            ::closedir(dir);
            return false;
        }

        struct stat st{};
        if (::fstatat(dirFd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            ::closedir(dir);
            return false;
        }

        if (S_ISLNK(st.st_mode)) {
            ::closedir(dir);
            return false;
        }
        if (S_ISDIR(st.st_mode)) {
            const int childFd = ::openat(dirFd, ent->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (childFd < 0) {
                ::closedir(dir);
                return false;
            }
            const bool ok = verifyCacheStrictlyCleanFd(childFd, rel, manifest);
            ::close(childFd);
            if (!ok) {
                ::closedir(dir);
                return false;
            }
            continue;
        }
        if (!S_ISREG(st.st_mode)) {
            ::closedir(dir);
            return false;
        }

        if (!manifest.contains(rel)) {
            ::closedir(dir);
            return false;
        }
        const SyncEntry &base = manifest.value(rel);
        if (base.isDir || base.contentSha256.isEmpty()) {
            ::closedir(dir);
            return false;
        }

        const int fd = ::openat(dirFd, ent->d_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            ::closedir(dir);
            return false;
        }
        struct stat fst{};
        if (::fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode)) {
            ::close(fd);
            ::closedir(dir);
            return false;
        }
        QCryptographicHash hash(QCryptographicHash::Sha256);
        char buf[64 * 1024];
        qint64 total = 0;
        bool readOk = true;
        for (;;) {
            const ssize_t n = ::read(fd, buf, sizeof(buf));
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                readOk = false;
                break;
            }
            if (n == 0)
                break;
            hash.addData(QByteArrayView(buf, n));
            total += n;
        }
        ::close(fd);
        const QString diskSha = QString::fromLatin1(hash.result().toHex()).toLower();
        if (!readOk || total != base.size || diskSha != base.contentSha256) {
            ::closedir(dir);
            return false;
        }
    }
}

} // namespace

QString syncDirectionToString(SyncDirection dir) {
    switch (dir) {
    case SyncDirection::TwoWay:
        return QStringLiteral("two-way");
    case SyncDirection::DownloadOnly:
        return QStringLiteral("download-only");
    case SyncDirection::UploadOnly:
        return QStringLiteral("upload-only");
    }
    return QStringLiteral("two-way");
}

SyncDirection syncDirectionFromString(const QString &value) {
    if (value == QLatin1String("download-only"))
        return SyncDirection::DownloadOnly;
    if (value == QLatin1String("upload-only"))
        return SyncDirection::UploadOnly;
    return SyncDirection::TwoWay;
}

QString conflictPolicyToString(ConflictPolicy policy) {
    switch (policy) {
    case ConflictPolicy::KeepBoth:
        return QStringLiteral("keep-both");
    case ConflictPolicy::PreferLocal:
        return QStringLiteral("prefer-local");
    case ConflictPolicy::PreferRemote:
        return QStringLiteral("prefer-remote");
    }
    return QStringLiteral("keep-both");
}

ConflictPolicy conflictPolicyFromString(const QString &value) {
    if (value == QLatin1String("prefer-local"))
        return ConflictPolicy::PreferLocal;
    if (value == QLatin1String("prefer-remote"))
        return ConflictPolicy::PreferRemote;
    return ConflictPolicy::KeepBoth;
}

QString hydrationStateToString(HydrationState state) {
    switch (state) {
    case HydrationState::Online:
        return QStringLiteral("online");
    case HydrationState::Hydrated:
        return QStringLiteral("hydrated");
    case HydrationState::Pinned:
        return QStringLiteral("pinned");
    }
    return QStringLiteral("hydrated");
}

HydrationState hydrationStateFromString(const QString &value) {
    if (value == QLatin1String("online"))
        return HydrationState::Online;
    if (value == QLatin1String("pinned"))
        return HydrationState::Pinned;
    return HydrationState::Hydrated;
}

QString normalizeRemotePath(const QString &path) {
    // Preserve exact filename whitespace (do not .trimmed()!) so distinct Linux
    // filenames like "note" and "note " never collide onto one NAS file.
    if (path.isEmpty())
        return QStringLiteral("/");
    QString clean = path;
    clean.replace(QLatin1Char('\\'), QLatin1Char('/'));
    if (!clean.startsWith(QLatin1Char('/')))
        clean.prepend(QLatin1Char('/'));
    while (clean.size() > 1 && clean.endsWith(QLatin1Char('/')))
        clean.chop(1);
    return clean;
}

QString formatByteSize(qint64 bytes) {
    if (bytes < 0)
        bytes = 0;
    static const char *units[] = {"B", "KB", "MB", "GB", "TB"};
    double value = static_cast<double>(bytes);
    int unit = 0;
    while (value >= 1024.0 && unit < 4) {
        value /= 1024.0;
        ++unit;
    }
    if (unit == 0)
        return QStringLiteral("%1 B").arg(bytes);
    return QStringLiteral("%1 %2").arg(QString::number(value, 'f', value >= 10.0 ? 1 : 2), QLatin1String(units[unit]));
}

QJsonObject ServerConfig::toJson() const {
    return {
        {QStringLiteral("host"), host},
        {QStringLiteral("username"), username},
        {QStringLiteral("deviceName"), deviceName},
        {QStringLiteral("verifyTls"), verifyTls},
        {QStringLiteral("pinnedCertSha256"), pinnedCertSha256},
        {QStringLiteral("autoSync"), autoSync},
        {QStringLiteral("remoteCheckSeconds"), remoteCheckSeconds},
    };
}

ServerConfig ServerConfig::fromJson(const QJsonObject &obj) {
    ServerConfig cfg;
    cfg.host = obj.value(QStringLiteral("host")).toString();
    cfg.username = obj.value(QStringLiteral("username")).toString();
    cfg.deviceName = obj.value(QStringLiteral("deviceName")).toString(QStringLiteral("omadrive"));
    if (cfg.deviceName.trimmed().isEmpty())
        cfg.deviceName = QStringLiteral("omadrive");
    cfg.verifyTls = obj.value(QStringLiteral("verifyTls")).toBool(true);
    cfg.pinnedCertSha256 = obj.value(QStringLiteral("pinnedCertSha256")).toString().trimmed().toLower();
    cfg.autoSync = obj.value(QStringLiteral("autoSync")).toBool(true);
    cfg.remoteCheckSeconds = qBound(10, obj.value(QStringLiteral("remoteCheckSeconds")).toInt(30), 3600);
    return cfg;
}

QStringList SyncTask::defaultIgnorePatterns() {
    return {
        QStringLiteral(".DS_Store"),
        QStringLiteral("Thumbs.db"),
        QStringLiteral("*.tmp"),
        QStringLiteral("*.part"),
        QStringLiteral(".~*"),
        QStringLiteral("@eaDir"),
        QStringLiteral("#recycle"),
        QStringLiteral(".omadrive.tmp.*"),
    };
}

QJsonObject SyncTask::toJson() const {
    QJsonArray ignores;
    for (const QString &pat : ignorePatterns)
        ignores.append(pat);

    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("name"), name},
        {QStringLiteral("localPath"), localPath},
        {QStringLiteral("remotePath"), normalizeRemotePath(remotePath)},
        {QStringLiteral("direction"), syncDirectionToString(direction)},
        {QStringLiteral("conflictPolicy"), conflictPolicyToString(conflictPolicy)},
        {QStringLiteral("smartSync"), smartSync},
        {QStringLiteral("mountOnDemand"), mountOnDemand},
        {QStringLiteral("offloadAfterDays"), offloadAfterDays},
        {QStringLiteral("cacheQuotaMB"), cacheQuotaMB},
        {QStringLiteral("ignorePatterns"), ignores},
        {QStringLiteral("paused"), paused},
        {QStringLiteral("lastSyncAt"), lastSyncAt},
        {QStringLiteral("lastStatus"), lastStatus},
        {QStringLiteral("lastError"), lastError},
    };
}

SyncTask SyncTask::fromJson(const QJsonObject &obj) {
    SyncTask task;
    task.id = obj.value(QStringLiteral("id")).toString();
    if (!SyncStore::isSafeTaskId(task.id))
        task.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    task.name = obj.value(QStringLiteral("name")).toString();
    task.localPath = obj.value(QStringLiteral("localPath")).toString();
    task.remotePath = normalizeRemotePath(obj.value(QStringLiteral("remotePath")).toString());
    task.direction = syncDirectionFromString(obj.value(QStringLiteral("direction")).toString());
    task.conflictPolicy = conflictPolicyFromString(obj.value(QStringLiteral("conflictPolicy")).toString());
    task.smartSync = obj.value(QStringLiteral("smartSync")).toBool(true);
    task.mountOnDemand = obj.value(QStringLiteral("mountOnDemand")).toBool(false);
    task.offloadAfterDays = qMax(0, obj.value(QStringLiteral("offloadAfterDays")).toInt(30));
    task.cacheQuotaMB = qMax(0, obj.value(QStringLiteral("cacheQuotaMB")).toInt(0));
    if (obj.contains(QStringLiteral("ignorePatterns"))) {
        for (const QJsonValue &v : obj.value(QStringLiteral("ignorePatterns")).toArray()) {
            const QString pat = v.toString().trimmed();
            if (!pat.isEmpty())
                task.ignorePatterns.append(pat);
        }
    } else {
        task.ignorePatterns = defaultIgnorePatterns();
    }
    task.paused = obj.value(QStringLiteral("paused")).toBool(false);
    task.lastSyncAt = obj.value(QStringLiteral("lastSyncAt")).toString();
    task.lastStatus = obj.value(QStringLiteral("lastStatus")).toString(QStringLiteral("idle"));
    task.lastError = obj.value(QStringLiteral("lastError")).toString();
    return task;
}

QJsonObject SyncEntry::toJson() const {
    return {
        {QStringLiteral("isDir"), isDir},
        {QStringLiteral("size"), size},
        {QStringLiteral("localMtime"), localMtime},
        {QStringLiteral("remoteMtime"), remoteMtime},
        {QStringLiteral("state"), hydrationStateToString(state)},
        {QStringLiteral("lastAccessedAt"), lastAccessedAt},
        {QStringLiteral("contentSha256"), contentSha256},
        {QStringLiteral("localInode"), static_cast<qint64>(localInode)},
        {QStringLiteral("localCtimeNs"), localCtimeNs},
        {QStringLiteral("remoteFileId"), remoteFileId},
        {QStringLiteral("remoteSyncId"), remoteSyncId},
        {QStringLiteral("remoteVersionId"), remoteVersionId},
        {QStringLiteral("remoteHash"), remoteHash},
    };
}

SyncEntry SyncEntry::fromJson(const QString &relPath, const QJsonObject &obj) {
    SyncEntry entry;
    entry.relativePath = relPath;
    entry.isDir = obj.value(QStringLiteral("isDir")).toBool(false);
    entry.size = obj.value(QStringLiteral("size")).toInteger(0);
    entry.localMtime = obj.value(QStringLiteral("localMtime")).toInteger(0);
    entry.remoteMtime = obj.value(QStringLiteral("remoteMtime")).toInteger(0);
    entry.state = hydrationStateFromString(obj.value(QStringLiteral("state")).toString());
    entry.lastAccessedAt = obj.value(QStringLiteral("lastAccessedAt")).toInteger(0);
    entry.contentSha256 = obj.value(QStringLiteral("contentSha256")).toString().trimmed().toLower();
    entry.localInode = static_cast<quint64>(qMax<qint64>(0, obj.value(QStringLiteral("localInode")).toInteger(0)));
    entry.localCtimeNs = obj.value(QStringLiteral("localCtimeNs")).toInteger(0);
    entry.remoteFileId = obj.value(QStringLiteral("remoteFileId")).toString();
    entry.remoteSyncId = obj.value(QStringLiteral("remoteSyncId")).toInteger(0);
    entry.remoteVersionId = obj.value(QStringLiteral("remoteVersionId")).toString();
    entry.remoteHash = obj.value(QStringLiteral("remoteHash")).toString();
    return entry;
}

QJsonObject ManifestBinding::toJson() const {
    return {
        {QStringLiteral("host"), host},
        {QStringLiteral("username"), username},
        {QStringLiteral("localPath"), localPath},
        {QStringLiteral("remotePath"), remotePath},
        {QStringLiteral("rootDeviceId"), static_cast<qint64>(rootDeviceId)},
    };
}

ManifestBinding ManifestBinding::fromJson(const QJsonObject &obj) {
    ManifestBinding b;
    b.host = obj.value(QStringLiteral("host")).toString();
    b.username = obj.value(QStringLiteral("username")).toString();
    b.localPath = obj.value(QStringLiteral("localPath")).toString();
    b.remotePath = obj.value(QStringLiteral("remotePath")).toString();
    b.rootDeviceId = static_cast<quint64>(qMax<qint64>(0, obj.value(QStringLiteral("rootDeviceId")).toInteger(0)));
    return b;
}

QJsonObject ActivityEvent::toJson() const {
    return {
        {QStringLiteral("timestamp"), timestamp},
        {QStringLiteral("taskId"), taskId},
        {QStringLiteral("taskName"), taskName},
        {QStringLiteral("action"), action},
        {QStringLiteral("relativePath"), relativePath},
        {QStringLiteral("size"), size},
        {QStringLiteral("detail"), detail},
        {QStringLiteral("isError"), isError},
    };
}

ActivityEvent ActivityEvent::fromJson(const QJsonObject &obj) {
    ActivityEvent ev;
    ev.timestamp = obj.value(QStringLiteral("timestamp")).toString();
    ev.taskId = obj.value(QStringLiteral("taskId")).toString();
    ev.taskName = obj.value(QStringLiteral("taskName")).toString();
    ev.action = obj.value(QStringLiteral("action")).toString();
    ev.relativePath = obj.value(QStringLiteral("relativePath")).toString();
    ev.size = obj.value(QStringLiteral("size")).toInteger(0);
    ev.detail = obj.value(QStringLiteral("detail")).toString();
    ev.isError = obj.value(QStringLiteral("isError")).toBool(false);
    return ev;
}

SyncStore::SyncStore(const QString &configDir, const QString &cacheDir)
    : m_configDir(configDir.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation) : configDir),
      m_cacheDir(cacheDir.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::CacheLocation) : cacheDir) {}

bool SyncStore::isSafeTaskId(const QString &taskId) {
    static const QRegularExpression allowed(QStringLiteral("^[A-Za-z0-9_-]{1,64}$"));
    return allowed.match(taskId).hasMatch();
}

bool SyncStore::isSafeLocalSyncRoot(const QString &localPath, QString *reason) {
    const QString clean = QDir::cleanPath(localPath.trimmed());
    if (clean.isEmpty() || !QDir::isAbsolutePath(clean)) {
        if (reason)
            *reason = QStringLiteral("Sync folder must be an absolute path.");
        return false;
    }
    const QFileInfo info(clean);
    if (info.isSymLink()) {
        if (reason)
            *reason = QStringLiteral("Sync folder cannot be a symbolic link.");
        return false;
    }

    const QString home = QDir::cleanPath(QDir::homePath());
    const QString canonicalHome = QFileInfo(home).canonicalFilePath().isEmpty()
        ? home
        : QFileInfo(home).canonicalFilePath();

    // Resolve nearest existing ancestor's canonical path so indirect symlinks
    // cannot bypass sensitive-path guards.
    QString canonicalTarget = clean;
    {
        QString probe = clean;
        QStringList tail;
        while (!probe.isEmpty() && probe != QLatin1String("/") && !QFileInfo::exists(probe)) {
            const int slash = probe.lastIndexOf(QLatin1Char('/'));
            if (slash < 0)
                break;
            tail.prepend(probe.mid(slash + 1));
            probe = slash == 0 ? QStringLiteral("/") : probe.left(slash);
        }
        const QString resolvedBase = QFileInfo(probe).canonicalFilePath();
        if (!resolvedBase.isEmpty()) {
            canonicalTarget = resolvedBase;
            for (const QString &seg : tail)
                canonicalTarget = QDir::cleanPath(canonicalTarget + QLatin1Char('/') + seg);
        }
    }

    static const QStringList forbiddenExact{
        QStringLiteral("/"),
        QStringLiteral("/etc"),
        QStringLiteral("/usr"),
        QStringLiteral("/var"),
        QStringLiteral("/boot"),
        QStringLiteral("/dev"),
        QStringLiteral("/proc"),
        QStringLiteral("/sys"),
        QStringLiteral("/root"),
    };
    if (clean == home || canonicalTarget == canonicalHome
        || forbiddenExact.contains(clean) || forbiddenExact.contains(canonicalTarget)) {
        if (reason)
            *reason = QStringLiteral("Refusing to sync a system or home root directory. Pick a dedicated subfolder.");
        return false;
    }

    const QStringList sensitiveSuffixes{
        QStringLiteral("/.ssh"),
        QStringLiteral("/.gnupg"),
        QStringLiteral("/.config"),
        QStringLiteral("/.local/share/keyrings"),
        QStringLiteral("/.local/share/kwalletd"),
        QStringLiteral("/.aws"),
        QStringLiteral("/.password-store"),
        QStringLiteral("/.mozilla"),
        QStringLiteral("/.kube"),
    };
    QStringList sensitivePaths;
    for (const QString &suffix : sensitiveSuffixes) {
        sensitivePaths.append(home + suffix);
        sensitivePaths.append(canonicalHome + suffix);
    }

    auto overlaps = [](const QString &a, const QString &b) {
        return a == b || a.startsWith(b + QLatin1Char('/')) || b.startsWith(a + QLatin1Char('/'));
    };

    // Reject both descendants AND ancestors of protected directories (e.g.
    // ~/.local or ~/.local/share which would recursively upload keyrings).
    for (const QString &sensitive : sensitivePaths) {
        if (overlaps(clean, sensitive) || overlaps(canonicalTarget, sensitive)) {
            if (reason)
                *reason = QStringLiteral("Refusing to sync or encompass sensitive configuration or key directories.");
            return false;
        }
    }
    return true;
}

quint64 SyncStore::deviceIdForPath(const QString &path) {
    struct stat st{};
    const QByteArray utf8 = QDir::cleanPath(path).toUtf8();
    if (::stat(utf8.constData(), &st) != 0)
        return 0;
    return static_cast<quint64>(st.st_dev);
}

QString SyncStore::cacheDirForTask(const QString &taskId) const {
    if (!isSafeTaskId(taskId))
        return {};
    return QDir(m_cacheDir).filePath(QStringLiteral("tasks/%1").arg(taskId));
}

QString SyncStore::storageRoot(const SyncTask &task) const {
    if (task.smartSync && task.mountOnDemand)
        return cacheDirForTask(task.id);
    return task.localPath;
}

bool SyncStore::ensurePrivateDir(const QString &path) {
    if (!QDir().mkpath(path))
        return false;
    QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    return true;
}

bool SyncStore::isSafeRelativePath(const QString &relativePath) {
    if (relativePath.isEmpty())
        return false;
    if (relativePath.contains(QChar('\0')) || relativePath.contains(QLatin1Char('\\'))
        || relativePath.contains(QLatin1Char('\r')) || relativePath.contains(QLatin1Char('\n'))) {
        return false;
    }
    if (relativePath.startsWith(QLatin1Char('/')) || relativePath.endsWith(QLatin1Char('/')))
        return false;

    const QStringList segments = relativePath.split(QLatin1Char('/'));
    for (const QString &seg : segments) {
        if (seg.isEmpty() || seg == QLatin1String(".") || seg == QLatin1String(".."))
            return false;
    }
    return true;
}

QString SyncStore::conflictCopyPath(const QString &relativePath, const QDateTime &when, int attempt) {
    const QFileInfo info(relativePath);
    const QString dir = info.path();
    const QString base = info.completeBaseName();
    const QString ext = info.suffix();
    const QString stamp = when.toUTC().toString(QStringLiteral("yyyy-MM-dd HHmmss"));
    const QString suffixTag = attempt > 0
        ? QStringLiteral("%1-%2").arg(stamp).arg(attempt + 1)
        : stamp;
    const QString fileName = ext.isEmpty()
        ? QStringLiteral("%1 (conflict %2)").arg(base, suffixTag)
        : QStringLiteral("%1 (conflict %2).%3").arg(base, suffixTag, ext);
    return (dir.isEmpty() || dir == QLatin1String(".")) ? fileName : (dir + QLatin1Char('/') + fileName);
}

QString SyncStore::resolveContainedPath(const QString &rootPath, const QString &relativePath) {
    if (rootPath.isEmpty() || !isSafeRelativePath(relativePath))
        return {};

    const QString cleanRoot = QDir::cleanPath(QDir(rootPath).absolutePath());
    const QString candidate = QDir::cleanPath(cleanRoot + QLatin1Char('/') + relativePath);
    const QString requiredPrefix = cleanRoot == QLatin1String("/") ? cleanRoot : cleanRoot + QLatin1Char('/');
    if (!candidate.startsWith(requiredPrefix))
        return {};

    QString current = cleanRoot;
    const QStringList parts = relativePath.split(QLatin1Char('/'));
    for (const QString &part : parts) {
        current += QLatin1Char('/') + part;
        const QFileInfo info(current);
        if (info.isSymLink())
            return {};
    }
    return candidate;
}

int SyncStore::openContainedParentDir(const QString &rootPath, const QString &relativePath, bool createParents,
                                      QString *leafNameOut, QString *error) {
    if (rootPath.isEmpty() || !isSafeRelativePath(relativePath)) {
        if (error)
            *error = QStringLiteral("Rejected unsafe path.");
        return -1;
    }

    const QByteArray rootUtf8 = QDir::cleanPath(rootPath).toUtf8();
    int dirFd = ::open(rootUtf8.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dirFd < 0) {
        if (error)
            *error = qt_error_string(errno);
        return -1;
    }

    const QStringList parts = relativePath.split(QLatin1Char('/'));
    for (int i = 0; i + 1 < parts.size(); ++i) {
        const QByteArray seg = parts.at(i).toUtf8();
        if (createParents) {
            if (::mkdirat(dirFd, seg.constData(), 0700) != 0 && errno != EEXIST) {
                const int err = errno;
                ::close(dirFd);
                if (error)
                    *error = qt_error_string(err);
                return -1;
            }
        }
        const int nextFd = ::openat(dirFd, seg.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        ::close(dirFd);
        if (nextFd < 0) {
            if (error)
                *error = qt_error_string(errno);
            return -1;
        }
        dirFd = nextFd;
    }

    if (leafNameOut)
        *leafNameOut = parts.last();
    return dirFd;
}

int SyncStore::openContainedReadOnly(const QString &rootPath, const QString &relativePath, QString *error) {
    QString leaf;
    const int parentFd = openContainedParentDir(rootPath, relativePath, false, &leaf, error);
    if (parentFd < 0)
        return -1;

    const QByteArray leafUtf8 = leaf.toUtf8();
    const int fileFd = ::openat(parentFd, leafUtf8.constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    ::close(parentFd);
    if (fileFd < 0) {
        if (error)
            *error = qt_error_string(errno);
        return -1;
    }

    struct stat st{};
    if (::fstat(fileFd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fileFd);
        if (error)
            *error = QStringLiteral("Target is not a regular file.");
        return -1;
    }
    return fileFd;
}

bool SyncStore::createContainedDir(const QString &rootPath, const QString &relativePath, QString *error) {
    QString leaf;
    const int parentFd = openContainedParentDir(rootPath, relativePath, true, &leaf, error);
    if (parentFd < 0)
        return false;

    const QByteArray leafUtf8 = leaf.toUtf8();
    const int res = ::mkdirat(parentFd, leafUtf8.constData(), 0755);
    const int err = errno;
    if (res != 0 && err != EEXIST) {
        ::close(parentFd);
        if (error)
            *error = qt_error_string(err);
        return false;
    }
    // Verify the target is a real directory, not a symlink.
    struct stat st{};
    const bool ok = (::fstatat(parentFd, leafUtf8.constData(), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode));
    ::close(parentFd);
    if (!ok && error)
        *error = QStringLiteral("Target is not a directory.");
    return ok;
}

bool SyncStore::removeContained(const QString &rootPath, const QString &relativePath, bool isDir, QString *error) {
    QString leaf;
    const int parentFd = openContainedParentDir(rootPath, relativePath, false, &leaf, error);
    if (parentFd < 0)
        return false;

    const QByteArray leafUtf8 = leaf.toUtf8();
    struct stat st{};
    if (::fstatat(parentFd, leafUtf8.constData(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
        const int err = errno;
        ::close(parentFd);
        if (err == ENOENT)
            return true;
        if (error)
            *error = qt_error_string(err);
        return false;
    }
    if (S_ISLNK(st.st_mode)) {
        ::close(parentFd);
        if (error)
            *error = QStringLiteral("Refusing to remove symbolic link.");
        return false;
    }

    if (isDir) {
        // Non-recursive directory removal: preserve non-empty directories that
        // still contain ignored or untracked children.
        const int res = ::unlinkat(parentFd, leafUtf8.constData(), AT_REMOVEDIR);
        const int err = errno;
        ::close(parentFd);
        if (res == 0 || err == ENOENT || err == ENOTEMPTY || err == EEXIST)
            return true;
        if (error)
            *error = qt_error_string(err);
        return false;
    }

    const int res = ::unlinkat(parentFd, leafUtf8.constData(), 0);
    const int err = errno;
    ::close(parentFd);
    if (res == 0 || err == ENOENT)
        return true;
    if (error)
        *error = qt_error_string(err);
    return false;
}

bool SyncStore::atomicRenameAt(int parentFd, const char *oldName, const char *newName,
                               bool noOverwrite, int *errnoOut) {
    if (errnoOut)
        *errnoOut = 0;
    if (!noOverwrite) {
        if (::renameat(parentFd, oldName, parentFd, newName) == 0)
            return true;
        if (errnoOut)
            *errnoOut = errno;
        return false;
    }

#ifdef SYS_renameat2
    if (::syscall(SYS_renameat2, parentFd, oldName, parentFd, newName, RENAME_NOREPLACE) == 0)
        return true;
    const int err = errno;
    if (err != ENOSYS && err != EINVAL) {
        if (errnoOut)
            *errnoOut = err;
        return false;
    }
#endif
    // Fallback on filesystems without renameat2(RENAME_NOREPLACE): linkat
    // atomically fails with EEXIST if the destination already exists.
    if (::linkat(parentFd, oldName, parentFd, newName, 0) != 0) {
        if (errnoOut)
            *errnoOut = errno;
        return false;
    }
    ::unlinkat(parentFd, oldName, 0);
    return true;
}

bool SyncStore::copyContainedFileAtomically(const QString &rootPath, const QString &srcRelPath,
                                            const QString &dstRelPath, QString *error,
                                            bool noOverwrite, int *errnoOut) {
    if (errnoOut)
        *errnoOut = 0;
    const int srcFd = openContainedReadOnly(rootPath, srcRelPath, error);
    if (srcFd < 0)
        return false;

    QString dstLeaf;
    const int dstParentFd = openContainedParentDir(rootPath, dstRelPath, true, &dstLeaf, error);
    if (dstParentFd < 0) {
        ::close(srcFd);
        return false;
    }

    const QByteArray tmpName = QStringLiteral(".omadrive.tmp.%1").arg(QRandomGenerator::global()->generate64()).toUtf8();
    const int dstFd = ::openat(dstParentFd, tmpName.constData(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (dstFd < 0) {
        const int err = errno;
        ::close(srcFd);
        ::close(dstParentFd);
        if (errnoOut)
            *errnoOut = err;
        if (error)
            *error = qt_error_string(err);
        return false;
    }

    char buf[64 * 1024];
    bool ok = true;
    for (;;) {
        const ssize_t n = ::read(srcFd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errnoOut)
                *errnoOut = errno;
            if (error)
                *error = qt_error_string(errno);
            ok = false;
            break;
        }
        if (n == 0)
            break;
        ssize_t written = 0;
        while (written < n) {
            const ssize_t w = ::write(dstFd, buf + written, static_cast<size_t>(n - written));
            if (w < 0) {
                if (errno == EINTR)
                    continue;
                if (errnoOut)
                    *errnoOut = errno;
                if (error)
                    *error = qt_error_string(errno);
                ok = false;
                break;
            }
            written += w;
        }
        if (!ok)
            break;
    }

    if (ok && ::fsync(dstFd) != 0) {
        if (errnoOut)
            *errnoOut = errno;
        if (error)
            *error = qt_error_string(errno);
        ok = false;
    }
    ::close(srcFd);
    ::close(dstFd);

    const QByteArray dstLeafUtf8 = dstLeaf.toUtf8();
    int renameErr = 0;
    if (!ok || !atomicRenameAt(dstParentFd, tmpName.constData(), dstLeafUtf8.constData(), noOverwrite, &renameErr)) {
        if (ok) {
            if (errnoOut)
                *errnoOut = renameErr;
            if (error)
                *error = qt_error_string(renameErr);
        }
        ::unlinkat(dstParentFd, tmpName.constData(), 0);
        ::close(dstParentFd);
        return false;
    }
    ::close(dstParentFd);
    return true;
}

QString SyncStore::sha256ContainedFile(const QString &rootPath, const QString &relativePath, qint64 *sizeOut) {
    const int fd = openContainedReadOnly(rootPath, relativePath);
    if (fd < 0)
        return {};

    QCryptographicHash hash(QCryptographicHash::Sha256);
    char buf[64 * 1024];
    qint64 total = 0;
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            ::close(fd);
            return {};
        }
        if (n == 0)
            break;
        hash.addData(QByteArrayView(buf, n));
        total += n;
    }
    ::close(fd);
    if (sizeOut)
        *sizeOut = total;
    return QString::fromLatin1(hash.result().toHex()).toLower();
}

bool SyncStore::statContainedFile(const QString &rootPath, const QString &relativePath,
                                  qint64 *mtimeSecsOut, quint64 *inodeOut, qint64 *ctimeNsOut,
                                  qint64 *sizeOut) {
    QString leaf;
    const int dirFd = openContainedParentDir(rootPath, relativePath, false, &leaf);
    if (dirFd < 0)
        return false;
    struct stat st{};
    const QByteArray leafUtf8 = leaf.toUtf8();
    const bool ok = (::fstatat(dirFd, leafUtf8.constData(), &st, AT_SYMLINK_NOFOLLOW) == 0) && !S_ISLNK(st.st_mode);
    ::close(dirFd);
    if (!ok)
        return false;
    if (mtimeSecsOut)
        *mtimeSecsOut = static_cast<qint64>(st.st_mtim.tv_sec);
    if (inodeOut)
        *inodeOut = static_cast<quint64>(st.st_ino);
    if (ctimeNsOut) {
        *ctimeNsOut = static_cast<qint64>(st.st_ctim.tv_sec) * 1000000000LL
            + static_cast<qint64>(st.st_ctim.tv_nsec);
    }
    if (sizeOut)
        *sizeOut = static_cast<qint64>(st.st_size);
    return true;
}

bool SyncStore::writeJsonAtomically(const QString &path, const QByteArray &data, QString *error) const {
    const QFileInfo info(path);
    if (!ensurePrivateDir(info.absolutePath())) {
        if (error)
            *error = QStringLiteral("Could not create directory: %1").arg(info.absolutePath());
        return false;
    }

    QSaveFile file(path);
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly)) {
        if (error)
            *error = file.errorString();
        return false;
    }
    if (file.write(data) != data.size() || !file.commit()) {
        if (error)
            *error = file.errorString();
        return false;
    }
    QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    return true;
}

bool SyncStore::loadConfig(ServerConfig *server, QList<SyncTask> *tasks, QString *error) const {
    const QString path = QDir(m_configDir).filePath(QStringLiteral("config.json"));
    QFile file(path);
    if (!file.exists()) {
        if (server)
            *server = ServerConfig{};
        if (tasks)
            tasks->clear();
        return true;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        if (error)
            *error = file.errorString();
        return false;
    }

    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        if (error)
            *error = parseError.errorString();
        return false;
    }

    const QJsonObject root = doc.object();
    if (server)
        *server = ServerConfig::fromJson(root.value(QStringLiteral("server")).toObject());
    if (tasks) {
        tasks->clear();
        for (const QJsonValue &val : root.value(QStringLiteral("tasks")).toArray())
            tasks->append(SyncTask::fromJson(val.toObject()));
    }
    return true;
}

bool SyncStore::saveConfig(const ServerConfig &server, const QList<SyncTask> &tasks, QString *error) const {
    QJsonArray arr;
    for (const SyncTask &task : tasks)
        arr.append(task.toJson());

    const QJsonObject root{
        {QStringLiteral("version"), 1},
        {QStringLiteral("server"), server.toJson()},
        {QStringLiteral("tasks"), arr},
    };

    const QString path = QDir(m_configDir).filePath(QStringLiteral("config.json"));
    return writeJsonAtomically(path, QJsonDocument(root).toJson(QJsonDocument::Indented), error);
}

std::unique_ptr<QLockFile> SyncStore::lockConfig(int timeoutMs) const {
    if (!ensurePrivateDir(m_configDir))
        return {};
    auto lock = std::make_unique<QLockFile>(QDir(m_configDir).filePath(QStringLiteral("config.lock")));
    lock->setStaleLockTime(30000);
    if (!lock->tryLock(timeoutMs))
        return {};
    return lock;
}

bool SyncStore::mutateConfig(const std::function<bool(ServerConfig *, QList<SyncTask> *)> &fn,
                             QString *error) const {
    auto lock = lockConfig(5000);
    if (!lock) {
        if (error)
            *error = QStringLiteral("Configuration is locked by another process.");
        return false;
    }
    ServerConfig server;
    QList<SyncTask> tasks;
    if (!loadConfig(&server, &tasks, error))
        return false;
    if (!fn(&server, &tasks))
        return true;
    return saveConfig(server, tasks, error);
}

bool SyncStore::updateTaskStatus(const QString &taskId, const QString &lastSyncAt,
                                 const QString &lastStatus, const QString &lastError,
                                 QString *error) const {
    return mutateConfig([&](ServerConfig *, QList<SyncTask> *tasks) {
        for (SyncTask &t : *tasks) {
            if (t.id == taskId) {
                if (!lastSyncAt.isEmpty())
                    t.lastSyncAt = lastSyncAt;
                t.lastStatus = lastStatus;
                t.lastError = lastError;
                return true;
            }
        }
        // Task was removed by another process — do not resurrect it.
        return false;
    }, error);
}

std::unique_ptr<QLockFile> SyncStore::lockTask(const QString &taskId, int timeoutMs) const {
    if (!isSafeTaskId(taskId))
        return {};
    const QString stateDir = QDir(m_configDir).filePath(QStringLiteral("state"));
    if (!ensurePrivateDir(stateDir))
        return {};
    auto lock = std::make_unique<QLockFile>(QDir(stateDir).filePath(QStringLiteral("%1.lock").arg(taskId)));
    lock->setStaleLockTime(30000);
    if (!lock->tryLock(timeoutMs))
        return {};
    return lock;
}

SyncManifest SyncStore::loadManifest(const QString &taskId, ManifestBinding *bindingOut) const {
    SyncManifest manifest;
    if (bindingOut)
        *bindingOut = ManifestBinding{};
    if (!isSafeTaskId(taskId))
        return manifest;
    const QString path = QDir(m_configDir).filePath(QStringLiteral("state/%1.json").arg(taskId));
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return manifest;

    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    if (bindingOut && root.contains(QStringLiteral("binding")))
        *bindingOut = ManifestBinding::fromJson(root.value(QStringLiteral("binding")).toObject());

    const QJsonObject entries = root.value(QStringLiteral("entries")).toObject();
    for (auto it = entries.begin(); it != entries.end(); ++it) {
        if (isSafeRelativePath(it.key()))
            manifest.insert(it.key(), SyncEntry::fromJson(it.key(), it.value().toObject()));
    }
    return manifest;
}

bool SyncStore::saveManifest(const QString &taskId, const SyncManifest &manifest,
                             const ManifestBinding &binding, QString *error) const {
    if (!isSafeTaskId(taskId)) {
        if (error)
            *error = QStringLiteral("Invalid task identifier.");
        return false;
    }
    QJsonObject entries;
    for (auto it = manifest.begin(); it != manifest.end(); ++it) {
        if (isSafeRelativePath(it.key()))
            entries.insert(it.key(), it.value().toJson());
    }

    QJsonObject root{
        {QStringLiteral("version"), 2},
        {QStringLiteral("entries"), entries},
    };
    if (!binding.isEmpty())
        root.insert(QStringLiteral("binding"), binding.toJson());

    const QString path = QDir(m_configDir).filePath(QStringLiteral("state/%1.json").arg(taskId));
    return writeJsonAtomically(path, QJsonDocument(root).toJson(QJsonDocument::Compact), error);
}

bool SyncStore::removeManifest(const QString &taskId, QString *error) const {
    if (!isSafeTaskId(taskId)) {
        if (error)
            *error = QStringLiteral("Invalid task identifier.");
        return false;
    }
    // Acquire the task lock before removing state and never manually unlink
    // the .lock file so another process holding it cannot be bypassed.
    auto lock = lockTask(taskId, 2000);
    if (!lock) {
        if (error)
            *error = QStringLiteral("Another process is currently syncing this folder.");
        return false;
    }
    QFile::remove(QDir(m_configDir).filePath(QStringLiteral("state/%1.json").arg(taskId)));
    QFile::remove(QDir(m_configDir).filePath(QStringLiteral("state/%1.deletes.json").arg(taskId)));
    return true;
}

QSet<QString> SyncStore::loadPendingDeletes(const QString &taskId) const {
    QSet<QString> result;
    if (!isSafeTaskId(taskId))
        return result;
    const QString path = QDir(m_configDir).filePath(QStringLiteral("state/%1.deletes.json").arg(taskId));
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return result;
    const QJsonArray arr = QJsonDocument::fromJson(file.readAll()).array();
    for (const QJsonValue &v : arr) {
        const QString rel = v.toString();
        if (isSafeRelativePath(rel))
            result.insert(rel);
    }
    return result;
}

bool SyncStore::recordPendingDelete(const QString &taskId, const QString &relativePath, QString *error) const {
    if (!isSafeTaskId(taskId) || !isSafeRelativePath(relativePath))
        return false;
    const QString stateDir = QDir(m_configDir).filePath(QStringLiteral("state"));
    if (!ensurePrivateDir(stateDir))
        return false;
    QLockFile lock(QDir(stateDir).filePath(QStringLiteral("%1.deletes.lock").arg(taskId)));
    lock.setStaleLockTime(10000);
    if (!lock.tryLock(3000)) {
        if (error)
            *error = QStringLiteral("Could not lock pending-delete state.");
        return false;
    }
    QSet<QString> deletes = loadPendingDeletes(taskId);
    deletes.insert(relativePath);
    QJsonArray arr;
    for (const QString &rel : deletes)
        arr.append(rel);
    const QString path = QDir(stateDir).filePath(QStringLiteral("%1.deletes.json").arg(taskId));
    return writeJsonAtomically(path, QJsonDocument(arr).toJson(QJsonDocument::Compact), error);
}

bool SyncStore::clearPendingDelete(const QString &taskId, const QString &relativePath, QString *error) const {
    if (!isSafeTaskId(taskId) || !isSafeRelativePath(relativePath))
        return false;
    const QString stateDir = QDir(m_configDir).filePath(QStringLiteral("state"));
    const QString path = QDir(stateDir).filePath(QStringLiteral("%1.deletes.json").arg(taskId));
    if (!QFileInfo::exists(path))
        return true;
    QLockFile lock(QDir(stateDir).filePath(QStringLiteral("%1.deletes.lock").arg(taskId)));
    lock.setStaleLockTime(10000);
    if (!lock.tryLock(3000)) {
        if (error)
            *error = QStringLiteral("Could not lock pending-delete state.");
        return false;
    }
    QSet<QString> deletes = loadPendingDeletes(taskId);
    if (!deletes.remove(relativePath))
        return true;
    if (deletes.isEmpty()) {
        QFile::remove(path);
        return true;
    }
    QJsonArray arr;
    for (const QString &rel : deletes)
        arr.append(rel);
    return writeJsonAtomically(path, QJsonDocument(arr).toJson(QJsonDocument::Compact), error);
}

QString SyncStore::retireTaskCache(const QString &taskId, const SyncManifest &manifest) const {
    const QString cache = cacheDirForTask(taskId);
    if (cache.isEmpty() || !QDir(cache).exists())
        return {};

    const QByteArray cacheUtf8 = QDir::cleanPath(cache).toUtf8();
    const int cacheFd = ::open(cacheUtf8.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    bool clean = false;
    if (cacheFd >= 0) {
        clean = verifyCacheStrictlyCleanFd(cacheFd, {}, manifest);
        ::close(cacheFd);
    }

    if (clean) {
        QDir(cache).removeRecursively();
        return {};
    }

    // Preserve the entire cache directory intact in a private recovery folder
    // so zero unuploaded FUSE edits, symlinks, or untracked entries can be lost.
    const QString stamp = QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMdd-HHmmss"));
    const QString recoveryRoot = QDir(m_configDir).filePath(QStringLiteral("recovered"));
    if (!ensurePrivateDir(recoveryRoot))
        return cache;
    for (int suffix = 0; suffix < 64; ++suffix) {
        const QString name = suffix == 0
            ? QStringLiteral("%1-%2").arg(taskId, stamp)
            : QStringLiteral("%1-%2-%3").arg(taskId, stamp).arg(suffix + 1);
        const QString dest = QDir(recoveryRoot).filePath(name);
        if (QFileInfo::exists(dest))
            continue;
        if (QDir().rename(cache, dest))
            return dest;
    }
    return cache;
}

bool SyncStore::retireTaskState(const QString &taskId, QString *rescuedPathOut, QString *error) const {
    if (rescuedPathOut)
        rescuedPathOut->clear();
    if (!isSafeTaskId(taskId)) {
        if (error)
            *error = QStringLiteral("Invalid task identifier.");
        return false;
    }
    auto lock = lockTask(taskId, 2000);
    if (!lock) {
        if (error)
            *error = QStringLiteral("Another process is currently syncing this folder.");
        return false;
    }
    const SyncManifest manifest = loadManifest(taskId);
    const QString rescued = retireTaskCache(taskId, manifest);
    if (rescuedPathOut)
        *rescuedPathOut = rescued;
    QFile::remove(QDir(m_configDir).filePath(QStringLiteral("state/%1.json").arg(taskId)));
    QFile::remove(QDir(m_configDir).filePath(QStringLiteral("state/%1.deletes.json").arg(taskId)));
    return true;
}

QList<ActivityEvent> SyncStore::loadActivity(int maxCount) const {
    QList<ActivityEvent> result;
    const QString path = QDir(m_configDir).filePath(QStringLiteral("activity.json"));
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return result;

    const QJsonArray arr = QJsonDocument::fromJson(file.readAll()).array();
    const int limit = qMin(static_cast<int>(arr.size()), maxCount);
    for (int i = 0; i < limit; ++i)
        result.append(ActivityEvent::fromJson(arr.at(i).toObject()));
    return result;
}

bool SyncStore::saveActivity(const QList<ActivityEvent> &events, QString *error) const {
    QJsonArray arr;
    const int limit = qMin(static_cast<int>(events.size()), 200);
    for (int i = 0; i < limit; ++i)
        arr.append(events.at(i).toJson());

    const QString path = QDir(m_configDir).filePath(QStringLiteral("activity.json"));
    return writeJsonAtomically(path, QJsonDocument(arr).toJson(QJsonDocument::Compact), error);
}

bool SyncStore::isIgnored(const QString &relativePath, const QStringList &patterns) {
    if (!isSafeRelativePath(relativePath))
        return true;

    const QStringList parts = relativePath.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (const QString &part : parts) {
        if (part.startsWith(QLatin1String(".omadrive.tmp.")))
            return true;
    }

    for (const QString &raw : patterns) {
        const QString pattern = raw.trimmed();
        if (pattern.isEmpty())
            continue;
        const QRegularExpression re(QRegularExpression::wildcardToRegularExpression(pattern));
        if (re.match(relativePath).hasMatch())
            return true;
        for (const QString &part : parts) {
            if (re.match(part).hasMatch())
                return true;
        }
    }
    return false;
}

LocalScanResult SyncStore::scanLocalDirectory(const QString &rootPath, const QStringList &ignorePatterns) {
    LocalScanResult result;
    const QByteArray rootUtf8 = QDir::cleanPath(rootPath).toUtf8();
    const int rootFd = ::open(rootUtf8.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (rootFd < 0) {
        result.complete = false;
        result.error = qt_error_string(errno);
        return result;
    }

    result.complete = scanDirFd(rootFd, {}, ignorePatterns, &result.entries, &result.error);
    ::close(rootFd);
    return result;
}

SyncStats SyncStore::computeStats(const SyncManifest &manifest) {
    SyncStats stats;
    for (auto it = manifest.begin(); it != manifest.end(); ++it) {
        const SyncEntry &e = it.value();
        if (e.isDir)
            continue;
        ++stats.totalFiles;
        stats.totalRemoteBytes += e.size;
        if (e.state == HydrationState::Online) {
            ++stats.onlineFiles;
        } else {
            stats.localCachedBytes += e.size;
            if (e.state == HydrationState::Pinned)
                ++stats.pinnedFiles;
            else
                ++stats.hydratedFiles;
        }
    }
    return stats;
}
