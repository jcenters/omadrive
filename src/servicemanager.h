#pragma once

#include <QObject>
#include <QString>
#include <functional>

// Manages ~/.config/systemd/user/omadrive.service for headless background sync
// and always-on Smart Sync mounts.
class ServiceManager : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool available READ available NOTIFY changed)
    Q_PROPERTY(bool enabled READ enabled NOTIFY changed)
    Q_PROPERTY(bool active READ active NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)

public:
    explicit ServiceManager(const QString &unitDirectory = {}, const QString &systemctlBinary = {},
                            const QString &execBinary = {}, QObject *parent = nullptr);

    bool available() const { return !m_systemctl.isEmpty(); }
    bool enabled() const { return m_enabled; }
    bool active() const { return m_active; }
    bool busy() const { return m_busy; }
    QString unitFilePath() const;

    void refresh(std::function<void()> callback = {});
    void setEnabled(bool enable, std::function<void(bool ok, const QString &error)> callback = {});

signals:
    void changed();

private:
    bool writeUnitFile(QString *error) const;
    void runSystemctl(const QStringList &args, std::function<void(int exitCode, const QString &out, const QString &err)> callback);

    QString m_unitDirectory;
    QString m_systemctl;
    QString m_execBinary;
    bool m_enabled = false;
    bool m_active = false;
    bool m_busy = false;
};
