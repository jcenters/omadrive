#include "smartmount.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QPointer>
#include <QProcess>
#include <QStandardPaths>

#ifdef OMADRIVE_HAS_FUSE3
#define FUSE_USE_VERSION 35
#include <fuse3/fuse.h>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#endif

struct SmartMount::Session {
    SyncTask task;
    QString mountPoint;
    QString cacheRoot;
    SyncStore *store = nullptr;
    SyncEngine *engine = nullptr;

#ifdef OMADRIVE_HAS_FUSE3
    std::mutex mutex;
    SyncManifest manifest;
    QHash<QString, int> activeWriters;
    struct fuse *fuseHandle = nullptr;
    std::thread worker;
    std::atomic<bool> stopping{false};
#endif
};

#ifdef OMADRIVE_HAS_FUSE3
namespace {

struct OpenHandle {
    int fd = -1;
    bool writable = false;
    QString rel;
};

OpenHandle *openHandle(struct fuse_file_info *fi) {
    return fi && fi->fh ? reinterpret_cast<OpenHandle *>(static_cast<uintptr_t>(fi->fh)) : nullptr;
}

bool isWritableOpenFlags(int flags) {
    const unsigned int writeMask = static_cast<unsigned int>(O_WRONLY)
        | static_cast<unsigned int>(O_RDWR)
        | static_cast<unsigned int>(O_CREAT)
        | static_cast<unsigned int>(O_TRUNC);
    return (static_cast<unsigned int>(flags) & writeMask) != 0u;
}

class ActiveWriterGuard {
public:
    ActiveWriterGuard(SmartMount::Session *session, const QString &rel, bool active = true)
        : m_session(session), m_rel(rel), m_active(active && session != nullptr) {
        if (m_active) {
            std::lock_guard<std::mutex> lock(m_session->mutex);
            m_session->activeWriters[m_rel] = m_session->activeWriters.value(m_rel, 0) + 1;
        }
    }
    ~ActiveWriterGuard() {
        if (m_active) {
            std::lock_guard<std::mutex> lock(m_session->mutex);
            const int next = m_session->activeWriters.value(m_rel, 0) - 1;
            if (next <= 0)
                m_session->activeWriters.remove(m_rel);
            else
                m_session->activeWriters[m_rel] = next;
        }
    }
    void release() { m_active = false; }

private:
    SmartMount::Session *m_session = nullptr;
    QString m_rel;
    bool m_active = false;
};

SmartMount::Session *sessionFromContext() {
    auto *ctx = fuse_get_context();
    return ctx ? static_cast<SmartMount::Session *>(ctx->private_data) : nullptr;
}

QString relFromFusePath(const char *path) {
    QString p = QString::fromUtf8(path);
    while (p.startsWith(QLatin1Char('/')))
        p.remove(0, 1);
    while (p.endsWith(QLatin1Char('/')))
        p.chop(1);
    return p;
}

QByteArray cachePathFor(SmartMount::Session *s, const QString &rel) {
    if (rel.isEmpty())
        return s->cacheRoot.toUtf8();
    const QString contained = SyncStore::resolveContainedPath(s->cacheRoot, rel);
    return contained.toUtf8();
}

bool hydrateBlocking(SmartMount::Session *s, const QString &rel) {
    // Heap-allocate synchronization state so a late callback arriving after a
    // timeout or unmount never writes to a popped stack frame.
    struct WaitState {
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
        bool success = false;
    };
    auto wait = std::make_shared<WaitState>();
    const SyncTask taskCopy = s->task;
    QPointer<SyncEngine> enginePtr(s->engine);

    QMetaObject::invokeMethod(s->engine, [enginePtr, taskCopy, rel, wait]() {
        if (!enginePtr) {
            std::lock_guard<std::mutex> lock(wait->mutex);
            wait->done = true;
            wait->success = false;
            wait->cv.notify_one();
            return;
        }
        enginePtr->hydrateFile(taskCopy, rel, [wait](bool ok, const QString &, const QString &) {
            {
                std::lock_guard<std::mutex> lock(wait->mutex);
                wait->success = ok;
                wait->done = true;
            }
            wait->cv.notify_one();
        });
    }, Qt::QueuedConnection);

    std::unique_lock<std::mutex> lock(wait->mutex);
    wait->cv.wait_for(lock, std::chrono::seconds(60), [&]() { return wait->done || s->stopping.load(); });
    return wait->done && wait->success;
}

void notifyLocalWrite(SmartMount::Session *s, const QString &rel) {
    const SyncTask taskCopy = s->task;
    QPointer<SyncEngine> enginePtr(s->engine);
    QMetaObject::invokeMethod(s->engine, [enginePtr, taskCopy, rel]() {
        if (!enginePtr)
            return;
        if (!rel.isEmpty())
            enginePtr->touchFileAccess(taskCopy, rel);
        emit enginePtr->localChangeDetected(taskCopy.id);
    }, Qt::QueuedConnection);
}

int omadrive_getattr(const char *path, struct stat *stbuf, struct fuse_file_info *) {
    auto *s = sessionFromContext();
    if (!s)
        return -EIO;
    std::memset(stbuf, 0, sizeof(struct stat));

    const QString rel = relFromFusePath(path);
    if (rel.isEmpty()) {
        stbuf->st_mode = S_IFDIR | 0700;
        stbuf->st_nlink = 2;
        stbuf->st_uid = getuid();
        stbuf->st_gid = getgid();
        return 0;
    }

    const QByteArray local = cachePathFor(s, rel);
    if (local.isEmpty())
        return -EACCES;
    if (lstat(local.constData(), stbuf) == 0)
        return 0;

    std::lock_guard<std::mutex> lock(s->mutex);
    if (s->manifest.contains(rel)) {
        const SyncEntry &e = s->manifest.value(rel);
        stbuf->st_uid = getuid();
        stbuf->st_gid = getgid();
        if (e.isDir) {
            stbuf->st_mode = S_IFDIR | 0700;
            stbuf->st_nlink = 2;
        } else {
            stbuf->st_mode = S_IFREG | 0600;
            stbuf->st_nlink = 1;
            stbuf->st_size = static_cast<off_t>(e.size);
        }
        stbuf->st_mtim.tv_sec = static_cast<time_t>(e.remoteMtime > 0 ? e.remoteMtime : e.localMtime);
        stbuf->st_atim.tv_sec = static_cast<time_t>(e.lastAccessedAt > 0 ? e.lastAccessedAt : stbuf->st_mtim.tv_sec);
        return 0;
    }

    // Synthesize intermediate directories that only exist as path prefixes in the manifest.
    const QString prefix = rel + QLatin1Char('/');
    for (auto it = s->manifest.begin(); it != s->manifest.end(); ++it) {
        if (it.key().startsWith(prefix)) {
            stbuf->st_mode = S_IFDIR | 0700;
            stbuf->st_nlink = 2;
            stbuf->st_uid = getuid();
            stbuf->st_gid = getgid();
            return 0;
        }
    }

    return -ENOENT;
}

int omadrive_readdir(const char *path, void *buf, fuse_fill_dir_t filler, off_t,
                     struct fuse_file_info *, enum fuse_readdir_flags) {
    auto *s = sessionFromContext();
    if (!s)
        return -EIO;

    const QString rel = relFromFusePath(path);
    const QByteArray dirPath = cachePathFor(s, rel);
    if (dirPath.isEmpty())
        return -EACCES;

    filler(buf, ".", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
    filler(buf, "..", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));

    QSet<QString> seen;
    const QDir cacheDir(QString::fromUtf8(dirPath));
    if (cacheDir.exists()) {
        for (const QString &name : cacheDir.entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot)) {
            seen.insert(name);
            const QByteArray utf8 = name.toUtf8();
            filler(buf, utf8.constData(), nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
        }
    }

    std::lock_guard<std::mutex> lock(s->mutex);
    const QString prefix = rel.isEmpty() ? QString() : rel + QLatin1Char('/');
    for (auto it = s->manifest.begin(); it != s->manifest.end(); ++it) {
        if (!prefix.isEmpty() && !it.key().startsWith(prefix))
            continue;
        const QString tail = it.key().mid(prefix.size());
        const int slash = tail.indexOf(QLatin1Char('/'));
        const QString childName = slash >= 0 ? tail.left(slash) : tail;
        if (!childName.isEmpty() && !seen.contains(childName)) {
            seen.insert(childName);
            const QByteArray utf8 = childName.toUtf8();
            filler(buf, utf8.constData(), nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
        }
    }
    return 0;
}

int omadrive_open(const char *path, struct fuse_file_info *fi) {
    auto *s = sessionFromContext();
    if (!s)
        return -EIO;

    const QString rel = relFromFusePath(path);
    const QByteArray local = cachePathFor(s, rel);
    if (local.isEmpty())
        return -EACCES;

    const bool writable = isWritableOpenFlags(fi->flags);
    ActiveWriterGuard writerGuard(s, rel, writable);

    if (!QFile::exists(QString::fromUtf8(local))) {
        bool inManifest = false;
        {
            std::lock_guard<std::mutex> lock(s->mutex);
            inManifest = s->manifest.contains(rel) && !s->manifest.value(rel).isDir;
        }
        if (!inManifest)
            return -ENOENT;
        if (!hydrateBlocking(s, rel))
            return -EIO;
    }

    const int openFlags = static_cast<int>(static_cast<unsigned int>(fi->flags) | static_cast<unsigned int>(O_NOFOLLOW));
    const int fd = ::open(local.constData(), openFlags);
    if (fd < 0)
        return -errno;
    writerGuard.release();
    auto *handle = new OpenHandle{fd, writable, rel};
    fi->fh = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(handle));

    const SyncTask taskCopy = s->task;
    QPointer<SyncEngine> enginePtr(s->engine);
    QMetaObject::invokeMethod(s->engine, [enginePtr, taskCopy, rel]() {
        if (enginePtr)
            enginePtr->touchFileAccess(taskCopy, rel);
    }, Qt::QueuedConnection);
    return 0;
}

int omadrive_create(const char *path, mode_t mode, struct fuse_file_info *fi) {
    auto *s = sessionFromContext();
    if (!s)
        return -EIO;

    const QString rel = relFromFusePath(path);
    const QByteArray local = cachePathFor(s, rel);
    if (local.isEmpty())
        return -EACCES;
    const QString localStr = QString::fromUtf8(local);
    SyncStore::ensurePrivateDir(QFileInfo(localStr).absolutePath());

    {
        std::lock_guard<std::mutex> lock(s->mutex);
        s->activeWriters[rel] = s->activeWriters.value(rel, 0) + 1;
    }

    const int createFlags = static_cast<int>(static_cast<unsigned int>(fi->flags)
                                             | static_cast<unsigned int>(O_CREAT)
                                             | static_cast<unsigned int>(O_NOFOLLOW));
    const int fd = ::open(local.constData(), createFlags, mode & 0600u);
    if (fd < 0) {
        const int err = errno;
        std::lock_guard<std::mutex> lock(s->mutex);
        const int next = s->activeWriters.value(rel, 0) - 1;
        if (next <= 0)
            s->activeWriters.remove(rel);
        else
            s->activeWriters[rel] = next;
        return -err;
    }
    if (s->store)
        s->store->clearPendingDelete(s->task.id, rel);
    auto *handle = new OpenHandle{fd, true, rel};
    fi->fh = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(handle));
    return 0;
}

int omadrive_read(const char *, char *buf, size_t size, off_t offset, struct fuse_file_info *fi) {
    auto *h = openHandle(fi);
    if (!h || h->fd < 0)
        return -EBADF;
    const ssize_t res = ::pread(h->fd, buf, size, offset);
    return res < 0 ? -errno : static_cast<int>(res);
}

int omadrive_write(const char *, const char *buf, size_t size, off_t offset, struct fuse_file_info *fi) {
    auto *h = openHandle(fi);
    if (!h || h->fd < 0)
        return -EBADF;
    const ssize_t res = ::pwrite(h->fd, buf, size, offset);
    return res < 0 ? -errno : static_cast<int>(res);
}

int omadrive_release(const char *path, struct fuse_file_info *fi) {
    auto *s = sessionFromContext();
    auto *h = openHandle(fi);
    bool writable = false;
    QString notifyRel = relFromFusePath(path);
    if (h) {
        if (h->fd >= 0)
            ::close(h->fd);
        writable = h->writable;
        if (!h->rel.isEmpty())
            notifyRel = h->rel;
        if (s && h->writable) {
            std::lock_guard<std::mutex> lock(s->mutex);
            const int next = s->activeWriters.value(h->rel, 0) - 1;
            if (next <= 0)
                s->activeWriters.remove(h->rel);
            else
                s->activeWriters[h->rel] = next;
        }
        delete h;
        fi->fh = 0;
    }
    if (s && writable)
        notifyLocalWrite(s, notifyRel);
    return 0;
}

int omadrive_truncate(const char *path, off_t size, struct fuse_file_info *fi) {
    auto *s = sessionFromContext();
    if (!s)
        return -EIO;
    if (auto *h = openHandle(fi); h && h->fd >= 0)
        return ::ftruncate(h->fd, size) < 0 ? -errno : 0;
    const QString rel = relFromFusePath(path);
    const QByteArray local = cachePathFor(s, rel);
    if (local.isEmpty())
        return -EACCES;

    // Count path-based truncate as an active writer across hydration and
    // ftruncate so concurrent unlink/rename/offload cannot discard the file.
    ActiveWriterGuard writerGuard(s, rel, true);
    struct stat st{};
    if (::lstat(local.constData(), &st) != 0 && errno == ENOENT) {
        bool inManifest = false;
        {
            std::lock_guard<std::mutex> lock(s->mutex);
            inManifest = s->manifest.contains(rel) && !s->manifest.value(rel).isDir;
        }
        if (inManifest && !hydrateBlocking(s, rel))
            return -EIO;
    }
    const int fd = ::open(local.constData(), O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    const int res = ::ftruncate(fd, size);
    const int err = errno;
    ::close(fd);
    if (res < 0)
        return -err;
    notifyLocalWrite(s, rel);
    return 0;
}

int omadrive_mkdir(const char *path, mode_t mode) {
    auto *s = sessionFromContext();
    if (!s)
        return -EIO;
    const QString rel = relFromFusePath(path);
    const QByteArray local = cachePathFor(s, rel);
    if (local.isEmpty())
        return -EACCES;
    const QString localStr = QString::fromUtf8(local);
    SyncStore::ensurePrivateDir(QFileInfo(localStr).absolutePath());
    const int res = ::mkdir(local.constData(), mode & 0700u);
    if (res < 0)
        return -errno;
    if (s->store)
        s->store->clearPendingDelete(s->task.id, rel);
    notifyLocalWrite(s, rel);
    return 0;
}

bool hasActiveWriterInSubtreeLocked(const SmartMount::Session *s, const QString &rel) {
    if (s->activeWriters.value(rel, 0) > 0)
        return true;
    const QString prefix = rel + QLatin1Char('/');
    for (auto it = s->activeWriters.begin(); it != s->activeWriters.end(); ++it) {
        if (it.value() > 0 && it.key().startsWith(prefix))
            return true;
    }
    return false;
}

bool hasManifestChildLocked(const SmartMount::Session *s, const QString &rel) {
    const QString prefix = rel + QLatin1Char('/');
    for (auto it = s->manifest.begin(); it != s->manifest.end(); ++it) {
        if (it.key().startsWith(prefix))
            return true;
    }
    return false;
}

int omadrive_unlink(const char *path) {
    auto *s = sessionFromContext();
    if (!s)
        return -EIO;
    const QString rel = relFromFusePath(path);
    const QByteArray local = cachePathFor(s, rel);
    if (local.isEmpty())
        return -EACCES;
    {
        std::lock_guard<std::mutex> lock(s->mutex);
        if (s->activeWriters.value(rel, 0) > 0)
            return -EBUSY;
        if (::unlink(local.constData()) < 0) {
            if (errno != ENOENT)
                return -errno;
            if (s->manifest.contains(rel) && !s->manifest.value(rel).isDir)
                return -EOPNOTSUPP;
            return -ENOENT;
        }
        s->manifest.remove(rel);
    }
    if (s->store)
        s->store->recordPendingDelete(s->task.id, rel);
    notifyLocalWrite(s, rel);
    return 0;
}

int omadrive_rmdir(const char *path) {
    auto *s = sessionFromContext();
    if (!s)
        return -EIO;
    const QString rel = relFromFusePath(path);
    const QByteArray local = cachePathFor(s, rel);
    if (local.isEmpty())
        return -EACCES;
    {
        std::lock_guard<std::mutex> lock(s->mutex);
        if (hasActiveWriterInSubtreeLocked(s, rel))
            return -EBUSY;
        if (hasManifestChildLocked(s, rel))
            return -ENOTEMPTY;
        if (::rmdir(local.constData()) < 0) {
            if (errno != ENOENT)
                return -errno;
            if (s->manifest.contains(rel) && s->manifest.value(rel).isDir)
                return -EOPNOTSUPP;
            return -ENOENT;
        }
        s->manifest.remove(rel);
    }
    if (s->store)
        s->store->recordPendingDelete(s->task.id, rel);
    notifyLocalWrite(s, rel);
    return 0;
}

int omadrive_rename(const char *from, const char *to, unsigned int flags) {
    if (flags != 0)
        return -EINVAL;
    auto *s = sessionFromContext();
    if (!s)
        return -EIO;
    const QString relFrom = relFromFusePath(from);
    const QString relTo = relFromFusePath(to);
    const QByteArray src = cachePathFor(s, relFrom);
    const QByteArray dst = cachePathFor(s, relTo);
    if (src.isEmpty() || dst.isEmpty())
        return -EACCES;
    {
        std::lock_guard<std::mutex> lock(s->mutex);
        if (hasActiveWriterInSubtreeLocked(s, relFrom) || hasActiveWriterInSubtreeLocked(s, relTo))
            return -EBUSY;
    }
    struct stat st{};
    if (::lstat(src.constData(), &st) != 0) {
        if (errno != ENOENT)
            return -errno;
        bool onlineFile = false;
        bool manifestDir = false;
        {
            std::lock_guard<std::mutex> lock(s->mutex);
            if (s->manifest.contains(relFrom)) {
                onlineFile = !s->manifest.value(relFrom).isDir;
                manifestDir = s->manifest.value(relFrom).isDir;
            } else if (hasManifestChildLocked(s, relFrom)) {
                manifestDir = true;
            }
        }
        if (manifestDir)
            return -EOPNOTSUPP;
        if (!onlineFile)
            return -ENOENT;
        if (!hydrateBlocking(s, relFrom))
            return -EIO;
    }
    SyncStore::ensurePrivateDir(QFileInfo(QString::fromUtf8(dst)).absolutePath());
    {
        std::lock_guard<std::mutex> lock(s->mutex);
        if (hasActiveWriterInSubtreeLocked(s, relFrom) || hasActiveWriterInSubtreeLocked(s, relTo))
            return -EBUSY;
        if (::rename(src.constData(), dst.constData()) < 0)
            return -errno;
        s->manifest.remove(relFrom);
    }
    if (s->store) {
        s->store->recordPendingDelete(s->task.id, relFrom);
        s->store->clearPendingDelete(s->task.id, relTo);
    }
    notifyLocalWrite(s, relTo);
    return 0;
}

int omadrive_utimens(const char *path, const struct timespec tv[2], struct fuse_file_info *) {
    auto *s = sessionFromContext();
    if (!s)
        return -EIO;
    const QByteArray local = cachePathFor(s, relFromFusePath(path));
    if (local.isEmpty())
        return -EACCES;
    if (::utimensat(AT_FDCWD, local.constData(), tv, AT_SYMLINK_NOFOLLOW) < 0 && errno != ENOENT)
        return -errno;
    return 0;
}

const struct fuse_operations &fuseOps() {
    static const struct fuse_operations ops = [] {
        struct fuse_operations o{};
        o.getattr = omadrive_getattr;
        o.readdir = omadrive_readdir;
        o.open = omadrive_open;
        o.create = omadrive_create;
        o.read = omadrive_read;
        o.write = omadrive_write;
        o.release = omadrive_release;
        o.truncate = omadrive_truncate;
        o.mkdir = omadrive_mkdir;
        o.unlink = omadrive_unlink;
        o.rmdir = omadrive_rmdir;
        o.rename = omadrive_rename;
        o.utimens = omadrive_utimens;
        return o;
    }();
    return ops;
}

} // namespace
#endif

SmartMount::SmartMount(SyncStore *store, SyncEngine *engine, QObject *parent)
    : QObject(parent), m_store(store), m_engine(engine) {
    if (m_engine) {
        connect(m_engine, &SyncEngine::manifestChanged, this, [this](const QString &taskId) {
            if (m_sessions.contains(taskId))
                updateManifest(taskId, m_store->loadManifest(taskId));
        });
    }
}

SmartMount::~SmartMount() {
    unmountAll();
}

bool SmartMount::isAvailable() {
#ifdef OMADRIVE_HAS_FUSE3
    return QFile::exists(QStringLiteral("/dev/fuse"))
        && !QStandardPaths::findExecutable(QStringLiteral("fusermount3")).isEmpty();
#else
    return false;
#endif
}

bool SmartMount::isMounted(const QString &taskId) const {
    return m_sessions.contains(taskId);
}

bool SmartMount::hasActiveWriter(const QString &taskId, const QString &relativePath) const {
#ifdef OMADRIVE_HAS_FUSE3
    auto session = m_sessions.value(taskId);
    if (!session)
        return false;
    std::lock_guard<std::mutex> lock(session->mutex);
    return session->activeWriters.value(relativePath, 0) > 0;
#else
    Q_UNUSED(taskId);
    Q_UNUSED(relativePath);
    return false;
#endif
}

bool SmartMount::mountTask(const SyncTask &task, QString *error) {
#ifdef OMADRIVE_HAS_FUSE3
    if (!isAvailable()) {
        if (error)
            *error = tr("On-demand mounting requires fuse3 and /dev/fuse.");
        return false;
    }
    if (m_sessions.contains(task.id))
        return true;

    QString rootErr;
    if (!SyncStore::isSafeLocalSyncRoot(task.localPath, &rootErr)) {
        if (error)
            *error = rootErr;
        return false;
    }

    const QString cacheRoot = m_store->cacheDirForTask(task.id);
    if (cacheRoot.isEmpty() || !QDir().mkpath(task.localPath) || !SyncStore::ensurePrivateDir(cacheRoot)) {
        if (error)
            *error = tr("Could not prepare mount or cache directory.");
        return false;
    }

    auto session = std::make_shared<Session>();
    session->task = task;
    session->mountPoint = task.localPath;
    session->cacheRoot = cacheRoot;
    session->store = m_store;
    session->engine = m_engine;
    session->manifest = m_store->loadManifest(task.id);
    for (const QString &deletedRel : m_store->loadPendingDeletes(task.id))
        session->manifest.remove(deletedRel);

    QByteArray prog = "omadrive";
    QByteArray optFlag = "-o";
    QByteArray optVal = "fsname=omadrive,subtype=synology,default_permissions,nosuid,nodev";
    char *argv[] = {prog.data(), optFlag.data(), optVal.data(), nullptr};
    struct fuse_args args = FUSE_ARGS_INIT(3, argv);

    struct fuse *f = fuse_new(&args, &fuseOps(), sizeof(fuse_operations), session.get());
    fuse_opt_free_args(&args);
    if (!f) {
        if (error)
            *error = tr("Could not initialize FUSE3 session.");
        return false;
    }

    const QByteArray mpUtf8 = task.localPath.toUtf8();
    if (fuse_mount(f, mpUtf8.constData()) != 0) {
        fuse_destroy(f);
        if (error)
            *error = tr("Could not mount on-demand folder at %1.").arg(task.localPath);
        return false;
    }

    session->fuseHandle = f;
    session->worker = std::thread([session]() {
        struct fuse_loop_config cfg{};
        cfg.clone_fd = 0;
        cfg.max_idle_threads = 10;
        fuse_loop_mt(session->fuseHandle, &cfg);
    });

    m_sessions.insert(task.id, session);
    emit mountStateChanged(task.id, true);
    return true;
#else
    Q_UNUSED(task);
    if (error)
        *error = tr("Omadrive was built without fuse3 on-demand mount support.");
    return false;
#endif
}

void SmartMount::unmountTask(const QString &taskId) {
#ifdef OMADRIVE_HAS_FUSE3
    auto session = m_sessions.take(taskId);
    if (!session)
        return;

    session->stopping = true;
    if (session->fuseHandle) {
        fuse_exit(session->fuseHandle);
        QProcess::execute(QStringLiteral("fusermount3"), {QStringLiteral("-u"), QStringLiteral("-z"), session->mountPoint});
    }
    if (session->worker.joinable())
        session->worker.join();
    if (session->fuseHandle) {
        fuse_unmount(session->fuseHandle);
        fuse_destroy(session->fuseHandle);
        session->fuseHandle = nullptr;
    }
    emit mountStateChanged(taskId, false);
#else
    Q_UNUSED(taskId);
#endif
}

void SmartMount::unmountAll() {
    const QStringList ids = m_sessions.keys();
    for (const QString &id : ids)
        unmountTask(id);
}

void SmartMount::updateManifest(const QString &taskId, const SyncManifest &manifest) {
#ifdef OMADRIVE_HAS_FUSE3
    auto session = m_sessions.value(taskId);
    if (!session)
        return;
    SyncManifest filtered = manifest;
    if (m_store) {
        for (const QString &deletedRel : m_store->loadPendingDeletes(taskId))
            filtered.remove(deletedRel);
    }
    std::lock_guard<std::mutex> lock(session->mutex);
    session->manifest = std::move(filtered);
#else
    Q_UNUSED(taskId);
    Q_UNUSED(manifest);
#endif
}
