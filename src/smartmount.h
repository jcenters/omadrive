#pragma once

#include <QHash>
#include <QObject>
#include <QString>
#include <memory>

#include "syncmodels.h"
#include "syncengine.h"
#include "syncstore.h"

class SmartMount : public QObject {
    Q_OBJECT

public:
    struct Session;

    explicit SmartMount(SyncStore *store, SyncEngine *engine, QObject *parent = nullptr);
    ~SmartMount() override;

    static bool isAvailable();

    bool isMounted(const QString &taskId) const;
    bool hasActiveWriter(const QString &taskId, const QString &relativePath) const;
    bool mountTask(const SyncTask &task, QString *error = nullptr);
    void unmountTask(const QString &taskId);
    void unmountAll();
    void updateManifest(const QString &taskId, const SyncManifest &manifest);

signals:
    void mountStateChanged(const QString &taskId, bool mounted);

private:
    SyncStore *m_store = nullptr;
    SyncEngine *m_engine = nullptr;
    QHash<QString, std::shared_ptr<Session>> m_sessions;
};
