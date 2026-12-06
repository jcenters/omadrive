#include "servicemanager.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTimer>

ServiceManager::ServiceManager(const QString &unitDirectory, const QString &systemctlBinary,
                               const QString &execBinary, QObject *parent)
    : QObject(parent),
      m_unitDirectory(unitDirectory.isEmpty() ? QDir::homePath() + QStringLiteral("/.config/systemd/user") : unitDirectory),
      m_systemctl(systemctlBinary.isEmpty() ? QStandardPaths::findExecutable(QStringLiteral("systemctl")) : systemctlBinary),
      m_execBinary(execBinary) {}

QString ServiceManager::unitFilePath() const {
    return QDir(m_unitDirectory).filePath(QStringLiteral("omadrive.service"));
}

bool ServiceManager::writeUnitFile(QString *error) const {
    if (!QDir().mkpath(m_unitDirectory)) {
        if (error)
            *error = tr("Could not create systemd user directory.");
        return false;
    }

    QString bin = m_execBinary;
    if (bin.isEmpty())
        bin = QCoreApplication::applicationFilePath();
    if (bin.isEmpty())
        bin = QStringLiteral("omadrive");
    if (bin.contains(QLatin1Char('\n')) || bin.contains(QLatin1Char('\r')) || bin.contains(QChar('\0'))) {
        if (error)
            *error = tr("Invalid executable path for background service.");
        return false;
    }
    bin.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
    bin.replace(QLatin1Char('"'), QStringLiteral("\\\""));
    bin.replace(QLatin1Char('%'), QStringLiteral("%%"));

    const QByteArray unit = QStringLiteral(
        "[Unit]\n"
        "Description=Omadrive Synology Drive Sync Daemon\n"
        "After=network-online.target\n"
        "Wants=network-online.target\n"
        "\n"
        "[Service]\n"
        "Type=simple\n"
        "UMask=0077\n"
        "ExecStart=\"%1\" daemon\n"
        "Restart=on-failure\n"
        "RestartSec=5\n"
        "\n"
        "[Install]\n"
        "WantedBy=default.target\n").arg(bin).toUtf8();

    QSaveFile file(unitFilePath());
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly)) {
        if (error)
            *error = file.errorString();
        return false;
    }
    if (file.write(unit) != unit.size() || !file.commit()) {
        if (error)
            *error = file.errorString();
        return false;
    }
    return true;
}

void ServiceManager::runSystemctl(const QStringList &args,
                                  std::function<void(int exitCode, const QString &out, const QString &err)> callback) {
    if (m_systemctl.isEmpty()) {
        if (callback)
            callback(1, {}, tr("systemctl is not available on this system."));
        return;
    }

    auto *proc = new QProcess(this);
    auto *timeout = new QTimer(proc);
    timeout->setSingleShot(true);
    timeout->setInterval(5000);
    connect(timeout, &QTimer::timeout, proc, &QProcess::kill);

    connect(proc, &QProcess::finished, this, [proc, timeout, callback](int code, QProcess::ExitStatus status) {
        timeout->stop();
        const QString out = QString::fromUtf8(proc->readAllStandardOutput()).trimmed();
        const QString err = QString::fromUtf8(proc->readAllStandardError()).trimmed();
        proc->deleteLater();
        if (callback)
            callback(status == QProcess::NormalExit ? code : 1, out, err);
    });
    connect(proc, &QProcess::errorOccurred, this, [proc, timeout, callback](QProcess::ProcessError) {
        timeout->stop();
        const QString err = proc->errorString();
        proc->deleteLater();
        if (callback)
            callback(1, {}, err);
    });

    timeout->start();
    proc->start(m_systemctl, args);
}

void ServiceManager::refresh(std::function<void()> callback) {
    if (m_systemctl.isEmpty()) {
        m_enabled = false;
        m_active = false;
        emit changed();
        if (callback)
            callback();
        return;
    }

    runSystemctl({QStringLiteral("--user"), QStringLiteral("is-enabled"), QStringLiteral("omadrive.service")},
                 [this, callback](int code, const QString &out, const QString &) {
        m_enabled = (code == 0 && out == QLatin1String("enabled"));
        runSystemctl({QStringLiteral("--user"), QStringLiteral("is-active"), QStringLiteral("omadrive.service")},
                     [this, callback](int activeCode, const QString &activeOut, const QString &) {
            m_active = (activeCode == 0 && activeOut == QLatin1String("active"));
            emit changed();
            if (callback)
                callback();
        });
    });
}

void ServiceManager::setEnabled(bool enable, std::function<void(bool ok, const QString &error)> callback) {
    if (m_systemctl.isEmpty()) {
        if (callback)
            callback(false, tr("systemctl is not available on this system."));
        return;
    }

    if (enable) {
        QString err;
        if (!writeUnitFile(&err)) {
            if (callback)
                callback(false, err);
            return;
        }
    }

    m_busy = true;
    emit changed();

    runSystemctl({QStringLiteral("--user"), QStringLiteral("daemon-reload")},
                 [this, enable, callback](int reloadCode, const QString &, const QString &reloadErr) {
        if (reloadCode != 0) {
            m_busy = false;
            emit changed();
            if (callback)
                callback(false, reloadErr.isEmpty() ? tr("Could not reload user systemd daemon.") : reloadErr);
            return;
        }

        const QStringList args = enable
            ? QStringList{QStringLiteral("--user"), QStringLiteral("enable"), QStringLiteral("--now"), QStringLiteral("omadrive.service")}
            : QStringList{QStringLiteral("--user"), QStringLiteral("disable"), QStringLiteral("--now"), QStringLiteral("omadrive.service")};

        runSystemctl(args, [this, enable, callback](int code, const QString &, const QString &err) {
            if (!enable)
                QFile::remove(unitFilePath());
            m_busy = false;
            refresh([callback, code, err]() {
                if (callback)
                    callback(code == 0, code == 0 ? QString() : (err.isEmpty() ? tr("Could not update background sync service.") : err));
            });
        });
    });
}
