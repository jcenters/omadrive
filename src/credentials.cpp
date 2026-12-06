#include "credentials.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTimer>

SystemCredentialStore::SystemCredentialStore(const QString &dataDir, bool useSecretTool,
                                             bool allowPlaintextFallback, QObject *parent)
    : CredentialStore(parent),
      m_dataDir(dataDir.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) : dataDir),
      m_allowPlaintextFallback(allowPlaintextFallback) {
    if (useSecretTool)
        m_secretTool = QStandardPaths::findExecutable(QStringLiteral("secret-tool"));
}

QString SystemCredentialStore::keyFor(const QString &host, const QString &username) const {
    return username.trimmed() + QLatin1Char('@') + host.trimmed();
}

QString SystemCredentialStore::fallbackPath() const {
    return QDir(m_dataDir).filePath(QStringLiteral("credentials.json"));
}

QHash<QString, QString> SystemCredentialStore::readFallback() const {
    QHash<QString, QString> result;
    QFile file(fallbackPath());
    if (!file.open(QIODevice::ReadOnly))
        return result;
    const QJsonObject obj = QJsonDocument::fromJson(file.readAll()).object();
    for (auto it = obj.begin(); it != obj.end(); ++it)
        result.insert(it.key(), it.value().toString());
    return result;
}

bool SystemCredentialStore::writeFallback(const QHash<QString, QString> &entries, QString *error) const {
    if (!QDir().mkpath(m_dataDir)) {
        if (error)
            *error = QStringLiteral("Could not create credential directory.");
        return false;
    }
    QFile::setPermissions(m_dataDir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    QJsonObject obj;
    for (auto it = entries.begin(); it != entries.end(); ++it)
        obj.insert(it.key(), it.value());

    const QString path = fallbackPath();
    QSaveFile file(path);
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly)) {
        if (error)
            *error = file.errorString();
        return false;
    }
    file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    const QByteArray payload = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    if (file.write(payload) != payload.size() || !file.commit()) {
        if (error)
            *error = file.errorString();
        return false;
    }
    QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    return true;
}

void SystemCredentialStore::savePassword(const QString &host, const QString &username, const QString &password,
                                         std::function<void(bool ok, const QString &error)> callback) {
    if (m_secretTool.isEmpty()) {
        if (!m_allowPlaintextFallback) {
            if (callback)
                callback(false, tr("Desktop keyring (secret-tool) is unavailable; password was not saved to disk."));
            return;
        }
        auto entries = readFallback();
        entries.insert(keyFor(host, username), password);
        QString err;
        const bool ok = writeFallback(entries, &err);
        if (callback)
            callback(ok, err);
        return;
    }

    auto *proc = new QProcess(this);
    auto *timeout = new QTimer(proc);
    timeout->setSingleShot(true);
    timeout->setInterval(4000);
    connect(timeout, &QTimer::timeout, proc, &QProcess::kill);

    auto finish = [this, proc, host, username, password, callback](bool keyringOk) {
        if (keyringOk) {
            if (callback)
                callback(true, {});
            return;
        }
        if (!m_allowPlaintextFallback) {
            if (callback)
                callback(false, tr("Desktop keyring is locked or unavailable; password was not saved to disk."));
            return;
        }
        auto entries = readFallback();
        entries.insert(keyFor(host, username), password);
        QString err;
        const bool ok = writeFallback(entries, &err);
        if (callback)
            callback(ok, err);
    };

    connect(proc, &QProcess::finished, this, [proc, timeout, finish](int code, QProcess::ExitStatus status) {
        timeout->stop();
        const bool ok = (code == 0 && status == QProcess::NormalExit);
        proc->deleteLater();
        finish(ok);
    });
    connect(proc, &QProcess::errorOccurred, this, [proc, timeout, finish](QProcess::ProcessError) {
        timeout->stop();
        proc->deleteLater();
        finish(false);
    });

    connect(proc, &QProcess::started, proc, [proc, password]() {
        QByteArray secret = password.toUtf8();
        proc->write(secret);
        secret.fill('\0');
        proc->closeWriteChannel();
    });

    timeout->start();
    proc->start(m_secretTool, {
        QStringLiteral("store"),
        QStringLiteral("--label=Omadrive (%1)").arg(host),
        QStringLiteral("--"),
        QStringLiteral("application"), QStringLiteral("omadrive"),
        QStringLiteral("host"), host.trimmed(),
        QStringLiteral("username"), username.trimmed(),
    });
}

void SystemCredentialStore::loadPassword(const QString &host, const QString &username,
                                         std::function<void(const QString &password, const QString &error)> callback) {
    if (m_secretTool.isEmpty()) {
        const QString pw = m_allowPlaintextFallback ? readFallback().value(keyFor(host, username)) : QString();
        if (callback)
            callback(pw, {});
        return;
    }

    auto *proc = new QProcess(this);
    auto *timeout = new QTimer(proc);
    timeout->setSingleShot(true);
    timeout->setInterval(4000);
    connect(timeout, &QTimer::timeout, proc, &QProcess::kill);

    connect(proc, &QProcess::finished, this, [this, proc, timeout, host, username, callback](int code, QProcess::ExitStatus status) {
        timeout->stop();
        const QString out = QString::fromUtf8(proc->readAllStandardOutput());
        proc->deleteLater();
        if (code == 0 && status == QProcess::NormalExit && !out.isEmpty()) {
            if (callback)
                callback(out, {});
            return;
        }
        const QString pw = m_allowPlaintextFallback ? readFallback().value(keyFor(host, username)) : QString();
        if (callback)
            callback(pw, {});
    });
    connect(proc, &QProcess::errorOccurred, this, [this, proc, timeout, host, username, callback](QProcess::ProcessError) {
        timeout->stop();
        proc->deleteLater();
        const QString pw = m_allowPlaintextFallback ? readFallback().value(keyFor(host, username)) : QString();
        if (callback)
            callback(pw, {});
    });

    timeout->start();
    proc->start(m_secretTool, {
        QStringLiteral("lookup"),
        QStringLiteral("--"),
        QStringLiteral("application"), QStringLiteral("omadrive"),
        QStringLiteral("host"), host.trimmed(),
        QStringLiteral("username"), username.trimmed(),
    });
}

void SystemCredentialStore::clearPassword(const QString &host, const QString &username,
                                          std::function<void(bool ok)> callback) {
    auto entries = readFallback();
    if (entries.remove(keyFor(host, username)) > 0)
        writeFallback(entries, nullptr);

    if (m_secretTool.isEmpty()) {
        if (callback)
            callback(true);
        return;
    }

    auto *proc = new QProcess(this);
    connect(proc, &QProcess::finished, this, [proc, callback](int, QProcess::ExitStatus) {
        proc->deleteLater();
        if (callback)
            callback(true);
    });
    connect(proc, &QProcess::errorOccurred, this, [proc, callback](QProcess::ProcessError) {
        proc->deleteLater();
        if (callback)
            callback(true);
    });
    proc->start(m_secretTool, {
        QStringLiteral("clear"),
        QStringLiteral("--"),
        QStringLiteral("application"), QStringLiteral("omadrive"),
        QStringLiteral("host"), host.trimmed(),
        QStringLiteral("username"), username.trimmed(),
    });
}

void MemoryCredentialStore::savePassword(const QString &host, const QString &username, const QString &password,
                                         std::function<void(bool ok, const QString &error)> callback) {
    m_passwords.insert(username + QLatin1Char('@') + host, password);
    if (callback)
        callback(true, {});
}

void MemoryCredentialStore::loadPassword(const QString &host, const QString &username,
                                         std::function<void(const QString &password, const QString &error)> callback) {
    if (callback)
        callback(m_passwords.value(username + QLatin1Char('@') + host), {});
}

void MemoryCredentialStore::clearPassword(const QString &host, const QString &username,
                                          std::function<void(bool ok)> callback) {
    m_passwords.remove(username + QLatin1Char('@') + host);
    if (callback)
        callback(true);
}
