#pragma once

#include <QHash>
#include <QObject>
#include <QString>
#include <functional>

class CredentialStore : public QObject {
    Q_OBJECT

public:
    explicit CredentialStore(QObject *parent = nullptr) : QObject(parent) {}
    ~CredentialStore() override = default;

    virtual void savePassword(const QString &host, const QString &username, const QString &password,
                              std::function<void(bool ok, const QString &error)> callback) = 0;
    virtual void loadPassword(const QString &host, const QString &username,
                              std::function<void(const QString &password, const QString &error)> callback) = 0;
    virtual void clearPassword(const QString &host, const QString &username,
                               std::function<void(bool ok)> callback) = 0;
};

// Stores NAS credentials in the desktop Secret Service (via secret-tool).
// Never silently falls back to plaintext disk storage unless explicitly opted in.
class SystemCredentialStore : public CredentialStore {
    Q_OBJECT

public:
    explicit SystemCredentialStore(const QString &dataDir = {}, bool useSecretTool = true,
                                   bool allowPlaintextFallback = false, QObject *parent = nullptr);

    void savePassword(const QString &host, const QString &username, const QString &password,
                      std::function<void(bool ok, const QString &error)> callback) override;
    void loadPassword(const QString &host, const QString &username,
                      std::function<void(const QString &password, const QString &error)> callback) override;
    void clearPassword(const QString &host, const QString &username,
                       std::function<void(bool ok)> callback) override;

private:
    QString keyFor(const QString &host, const QString &username) const;
    QString fallbackPath() const;
    QHash<QString, QString> readFallback() const;
    bool writeFallback(const QHash<QString, QString> &entries, QString *error) const;

    QString m_dataDir;
    QString m_secretTool;
    bool m_allowPlaintextFallback = false;
};

class MemoryCredentialStore : public CredentialStore {
    Q_OBJECT

public:
    explicit MemoryCredentialStore(QObject *parent = nullptr) : CredentialStore(parent) {}

    void savePassword(const QString &host, const QString &username, const QString &password,
                      std::function<void(bool ok, const QString &error)> callback) override;
    void loadPassword(const QString &host, const QString &username,
                      std::function<void(const QString &password, const QString &error)> callback) override;
    void clearPassword(const QString &host, const QString &username,
                       std::function<void(bool ok)> callback) override;

private:
    QHash<QString, QString> m_passwords;
};
