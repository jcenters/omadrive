#include "syncstore.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QUuid>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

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
    QString clean = path.trimmed();
    if (clean.isEmpty())
        return QStringLiteral("/");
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
    return entry;
}

QJsonObject ManifestBinding::toJson() const {
    return {
        {QStringLiteral("host"), host},
        {QStringLiteral("username"), username},
        {QStringLiteral("localPath"), localPath},
        {QStringLiteral("remotePath"), remotePath},
    };
}

ManifestBinding ManifestBinding::fromJson(const QJsonObject &obj) {
    ManifestBinding b;
    b.host = obj.value(QStringLiteral("host")).toString();
    b.username = obj.value(QStringLiteral("username")).toString();
    b.localPath = obj.value(QStringLiteral("localPath")).toString();
    b.remotePath = obj.value(QStringLiteral("remotePath")).toString();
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

    // Resolve the nearest existing ancestor's canonical path so indirect
    // symlinks (e.g. ~/link_to_ssh/sub) cannot bypass sensitive-path guards.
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
    for (const QString &sensitive : sensitivePaths) {
        if (clean == sensitive || clean.startsWith(sensitive + QLatin1Char('/'))
            || canonicalTarget == sensitive || canonicalTarget.startsWith(sensitive + QLatin1Char('/'))) {
            if (reason)
                *reason = QStringLiteral("Refusing to sync sensitive configuration or key directory.");
            return false;
        }
    }
    return true;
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
    if (relativePath.contains(QChar('\0')) || relativePath.contains(QLatin1Char('\\')))
        return false;
    if (relativePath.startsWith(QLatin1Char('/')) || relativePath.endsWith(QLatin1Char('/')))
        return false;

    const QStringList segments = relativePath.split(QLatin1Char('/'));
    for (const QString &seg : segments) {
        if (seg.isEmpty() || seg == QLatin1String(".") || seg == QLatin1String(".."))
            return false;
    }
    return true;
}

QString SyncStore::resolveContainedPath(const QString &rootPath, const QString &relativePath) {
    if (rootPath.isEmpty() || !isSafeRelativePath(relativePath))
        return {};

    const QString cleanRoot = QDir::cleanPath(QDir(rootPath).absolutePath());
    const QString candidate = QDir::cleanPath(cleanRoot + QLatin1Char('/') + relativePath);
    const QString requiredPrefix = cleanRoot == QLatin1String("/") ? cleanRoot : cleanRoot + QLatin1Char('/');
    if (!candidate.startsWith(requiredPrefix))
        return {};

    // Reject symlink escapes along any existing ancestor inside rootPath.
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

int SyncStore::openContainedReadOnly(const QString &rootPath, const QString &relativePath, QString *error) {
    if (rootPath.isEmpty() || !isSafeRelativePath(relativePath)) {
        if (error)
            *error = QStringLiteral("Rejected unsafe path.");
        return -1;
    }

    const QByteArray rootUtf8 = QDir::cleanPath(rootPath).toUtf8();
    int dirFd = ::open(rootUtf8.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dirFd < 0) {
        if (error)
            *error = QString::fromLocal8Bit(std::strerror(errno));
        return -1;
    }

    const QStringList parts = relativePath.split(QLatin1Char('/'));
    for (int i = 0; i + 1 < parts.size(); ++i) {
        const QByteArray seg = parts.at(i).toUtf8();
        const int nextFd = ::openat(dirFd, seg.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        ::close(dirFd);
        if (nextFd < 0) {
            if (error)
                *error = QString::fromLocal8Bit(std::strerror(errno));
            return -1;
        }
        dirFd = nextFd;
    }

    const QByteArray leaf = parts.last().toUtf8();
    const int fileFd = ::openat(dirFd, leaf.constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    ::close(dirFd);
    if (fileFd < 0) {
        if (error)
            *error = QString::fromLocal8Bit(std::strerror(errno));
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

void SyncStore::removeManifest(const QString &taskId) const {
    if (!isSafeTaskId(taskId))
        return;
    QFile::remove(QDir(m_configDir).filePath(QStringLiteral("state/%1.json").arg(taskId)));
    QFile::remove(QDir(m_configDir).filePath(QStringLiteral("state/%1.lock").arg(taskId)));
}

void SyncStore::removeTaskCache(const QString &taskId) const {
    const QString cache = cacheDirForTask(taskId);
    if (cache.isEmpty())
        return;
    QDir dir(cache);
    if (dir.exists())
        dir.removeRecursively();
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

SyncManifest SyncStore::scanLocalDirectory(const QString &rootPath, const QStringList &ignorePatterns) {
    SyncManifest manifest;
    QDir root(rootPath);
    if (!root.exists())
        return manifest;

    QDirIterator it(rootPath, QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        const QFileInfo info = it.fileInfo();
        if (info.isSymLink())
            continue;

        const QString rel = root.relativeFilePath(info.absoluteFilePath());
        if (isIgnored(rel, ignorePatterns))
            continue;

        SyncEntry entry;
        entry.relativePath = rel;
        entry.isDir = info.isDir();
        entry.size = entry.isDir ? 0 : info.size();
        entry.localMtime = info.lastModified().toSecsSinceEpoch();
        entry.state = HydrationState::Hydrated;
        const qint64 atime = info.lastRead().toSecsSinceEpoch();
        entry.lastAccessedAt = atime > 0 ? atime : entry.localMtime;
        manifest.insert(rel, entry);
    }
    return manifest;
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
