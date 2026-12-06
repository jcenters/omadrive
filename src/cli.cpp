#include "cli.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSocketNotifier>
#include <QSysInfo>
#include <QTextStream>
#include <csignal>
#include <sys/socket.h>
#include <unistd.h>

#include "backend.h"

namespace {

const QStringList &cliCommands() {
    static const QStringList cmds{
        QStringLiteral("status"),
        QStringLiteral("list"),
        QStringLiteral("sync"),
        QStringLiteral("hydrate"),
        QStringLiteral("offload"),
        QStringLiteral("pin"),
        QStringLiteral("unpin"),
        QStringLiteral("evict"),
        QStringLiteral("pause"),
        QStringLiteral("resume"),
        QStringLiteral("service"),
        QStringLiteral("daemon"),
        QStringLiteral("--help"),
        QStringLiteral("-h"),
        QStringLiteral("help"),
        QStringLiteral("--version"),
        QStringLiteral("-v"),
    };
    return cmds;
}

void printJson(const QJsonObject &obj) {
    QTextStream out(stdout);
    out << QString::fromUtf8(QJsonDocument(obj).toJson(QJsonDocument::Indented));
}

void printUsage() {
    QTextStream out(stdout);
    out << "omadrive — Native Synology Drive client for Omarchy (x86_64 & ARM64)\n\n"
        << "Usage:\n"
        << "  omadrive [open]                         Launch the desktop app\n"
        << "  omadrive status [--json]                Show NAS connection, tasks, and service status\n"
        << "  omadrive list [--json]                  List configured sync folders\n"
        << "  omadrive sync [--task NAME] [--dry-run] [--allow-mass-delete] [--max-deletes N] [--json]\n"
        << "                                          Run a one-shot sync\n"
        << "  omadrive hydrate <task> <file> [--json] Download an online-only file on demand\n"
        << "  omadrive offload <task> <file> [--json] Free local space for a synced file\n"
        << "  omadrive pin <task> <file> [--json]     Pin a file so auto-offload never evicts it\n"
        << "  omadrive unpin <task> <file> [--json]   Allow a pinned file to be auto-offloaded\n"
        << "  omadrive evict [--task NAME] [--json]   Run Smart Sync auto-offload now\n"
        << "  omadrive pause [--task NAME]            Pause one or all sync tasks\n"
        << "  omadrive resume [--task NAME]           Resume one or all sync tasks\n"
        << "  omadrive service <status|enable|disable> [--json]\n"
        << "                                          Manage the background systemd user service\n"
        << "  omadrive daemon                         Run headless background sync & Smart Sync mounts\n"
        << "\nOptions:\n"
        << "  --config <dir>                          Use an alternate config directory\n"
        << "  --json                                  Emit machine-readable JSON\n"
        << "  --version                               Print version\n"
        << "  --help                                  Show this help\n";
}

int g_sigPipe[2] = {-1, -1};

void handleDaemonSignal(int) {
    if (g_sigPipe[0] >= 0) {
        const char byte = 1;
        const ssize_t ignored = ::write(g_sigPipe[0], &byte, sizeof(byte));
        (void)ignored;
    }
}

const SyncTask *findTask(const QList<SyncTask> &tasks, const QString &query) {
    for (const SyncTask &t : tasks) {
        if (t.id == query || t.name.compare(query, Qt::CaseInsensitive) == 0)
            return &t;
    }
    return nullptr;
}

} // namespace

bool isCliCommand(int argc, char *argv[]) {
    for (int i = 1; i < argc; ++i) {
        const QString arg = QString::fromLocal8Bit(argv[i]);
        if (arg == QLatin1String("--config")) {
            ++i;
            continue;
        }
        if (arg == QLatin1String("open"))
            return false;
        return cliCommands().contains(arg);
    }
    return false;
}

int runCli(int argc, char *argv[]) {
    QCoreApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("omadrive"));
    app.setApplicationVersion(QStringLiteral("0.1.0"));

    QStringList args = app.arguments().mid(1);
    QString configDir = qEnvironmentVariable("OMADRIVE_CONFIG_DIR");
    QString taskFilter;
    bool json = false;
    bool dryRun = false;
    bool allowMassDelete = false;
    int maxDeletes = 10;
    QStringList positional;

    for (int i = 0; i < args.size(); ++i) {
        const QString &a = args.at(i);
        if (a == QLatin1String("--json")) {
            json = true;
        } else if (a == QLatin1String("--dry-run")) {
            dryRun = true;
        } else if (a == QLatin1String("--allow-mass-delete")) {
            allowMassDelete = true;
        } else if (a == QLatin1String("--max-deletes") && i + 1 < args.size()) {
            maxDeletes = qMax(1, args.at(++i).toInt());
        } else if (a == QLatin1String("--config") && i + 1 < args.size()) {
            configDir = args.at(++i);
        } else if (a == QLatin1String("--task") && i + 1 < args.size()) {
            taskFilter = args.at(++i);
        } else {
            positional.append(a);
        }
    }

    const QString cmd = positional.isEmpty() ? QStringLiteral("help") : positional.first();
    if (cmd == QLatin1String("--help") || cmd == QLatin1String("-h") || cmd == QLatin1String("help")) {
        printUsage();
        return 0;
    }
    if (cmd == QLatin1String("--version") || cmd == QLatin1String("-v")) {
        QTextStream out(stdout);
        out << "omadrive " << app.applicationVersion() << " (" << QSysInfo::currentCpuArchitecture() << ")\n";
        return 0;
    }

    Backend backend(configDir, {}, nullptr, nullptr, nullptr, nullptr, false);

    if (cmd == QLatin1String("status") || cmd == QLatin1String("list")) {
        QEventLoop loop;
        backend.serviceManager()->refresh([&loop]() { loop.quit(); });
        loop.exec();

        QJsonArray tasksArr;
        for (const SyncTask &t : backend.taskList()) {
            const SyncStats stats = SyncStore::computeStats(backend.store()->loadManifest(t.id));
            QJsonObject obj = t.toJson();
            obj.insert(QStringLiteral("totalFiles"), stats.totalFiles);
            obj.insert(QStringLiteral("onlineFiles"), stats.onlineFiles);
            obj.insert(QStringLiteral("hydratedFiles"), stats.hydratedFiles);
            obj.insert(QStringLiteral("pinnedFiles"), stats.pinnedFiles);
            obj.insert(QStringLiteral("totalBytes"), stats.totalRemoteBytes);
            obj.insert(QStringLiteral("cachedBytes"), stats.localCachedBytes);
            tasksArr.append(obj);
        }

        if (json) {
            if (cmd == QLatin1String("list")) {
                printJson({{QStringLiteral("tasks"), tasksArr}});
            } else {
                printJson({
                    {QStringLiteral("version"), app.applicationVersion()},
                    {QStringLiteral("architecture"), QSysInfo::currentCpuArchitecture()},
                    {QStringLiteral("fuseAvailable"), SmartMount::isAvailable()},
                    {QStringLiteral("configured"), backend.configured()},
                    {QStringLiteral("server"), backend.serverConfig().toJson()},
                    {QStringLiteral("service"), QJsonObject{
                        {QStringLiteral("available"), backend.serviceAvailable()},
                        {QStringLiteral("enabled"), backend.serviceEnabled()},
                        {QStringLiteral("active"), backend.serviceActive()},
                    }},
                    {QStringLiteral("tasks"), tasksArr},
                });
            }
            return 0;
        }

        QTextStream out(stdout);
        if (cmd == QLatin1String("status")) {
            out << "Omadrive " << app.applicationVersion() << " (" << QSysInfo::currentCpuArchitecture() << ")\n";
            out << "NAS: " << (backend.configured() ? backend.serverHost() + " (" + backend.serverUsername() + ")" : QStringLiteral("Not configured")) << "\n";
            out << "Smart Sync FUSE3: " << (SmartMount::isAvailable() ? "available" : "unavailable") << "\n";
            out << "Background service: " << (backend.serviceActive() ? "active" : (backend.serviceEnabled() ? "enabled" : "disabled")) << "\n";
            out << "Sync folders: " << backend.taskList().size() << "\n";
        }
        for (const SyncTask &t : backend.taskList()) {
            const SyncStats stats = SyncStore::computeStats(backend.store()->loadManifest(t.id));
            out << "  - " << t.name << " [" << t.lastStatus << "]"
                << (t.smartSync ? " [smart-sync]" : "")
                << ": " << t.localPath << " <-> " << t.remotePath
                << " (" << stats.onlineFiles << " online, " << (stats.hydratedFiles + stats.pinnedFiles)
                << " cached, " << formatByteSize(stats.localCachedBytes) << "/" << formatByteSize(stats.totalRemoteBytes) << ")\n";
        }
        return 0;
    }

    if (cmd == QLatin1String("pause") || cmd == QLatin1String("resume")) {
        const bool pause = (cmd == QLatin1String("pause"));
        if (!taskFilter.isEmpty()) {
            const SyncTask *task = findTask(backend.taskList(), taskFilter);
            if (!task) {
                QTextStream(stderr) << "Unknown task: " << taskFilter << "\n";
                return 1;
            }
            if (task->paused != pause)
                backend.togglePauseTask(task->id);
        } else {
            for (const SyncTask &t : backend.taskList()) {
                if (t.paused != pause)
                    backend.togglePauseTask(t.id);
            }
        }
        if (json)
            printJson({{QStringLiteral("ok"), true}, {QStringLiteral("paused"), pause}});
        return 0;
    }

    if (cmd == QLatin1String("service")) {
        const QString action = positional.size() >= 2 ? positional.at(1) : QStringLiteral("status");
        QEventLoop loop;
        bool ok = true;
        QString err;
        if (action == QLatin1String("status")) {
            backend.serviceManager()->refresh([&loop]() { loop.quit(); });
            loop.exec();
        } else if (action == QLatin1String("enable") || action == QLatin1String("disable")) {
            backend.serviceManager()->setEnabled(action == QLatin1String("enable"), [&](bool res, const QString &e) {
                ok = res;
                err = e;
                loop.quit();
            });
            loop.exec();
        } else {
            QTextStream(stderr) << "Usage: omadrive service <status|enable|disable>\n";
            return 1;
        }
        if (json) {
            printJson({
                {QStringLiteral("ok"), ok},
                {QStringLiteral("available"), backend.serviceAvailable()},
                {QStringLiteral("enabled"), backend.serviceEnabled()},
                {QStringLiteral("active"), backend.serviceActive()},
                {QStringLiteral("error"), err},
            });
        } else if (!ok) {
            QTextStream(stderr) << err << "\n";
        } else {
            QTextStream(stdout) << "Service " << (backend.serviceActive() ? "active" : (backend.serviceEnabled() ? "enabled" : "disabled")) << "\n";
        }
        return ok ? 0 : 1;
    }

    // Commands below require connecting to the NAS (including offload/evict so
    // the remote copy is verified live before unlinking any local file).
    if (cmd == QLatin1String("sync") || cmd == QLatin1String("hydrate")
        || cmd == QLatin1String("offload") || cmd == QLatin1String("evict")
        || cmd == QLatin1String("pin") || cmd == QLatin1String("unpin")
        || cmd == QLatin1String("daemon")) {
        if (!backend.configured()) {
            const QString err = QStringLiteral("No Synology NAS is configured. Launch omadrive to connect.");
            if (json)
                printJson({{QStringLiteral("ok"), false}, {QStringLiteral("error"), err}});
            else
                QTextStream(stderr) << err << "\n";
            return 1;
        }

        bool connected = false;
        QString connectErr;
        {
            QEventLoop loop;
            backend.connectStoredCredentials([&](bool ok, const QString &err) {
                connected = ok;
                connectErr = err;
                loop.quit();
            });
            loop.exec();
        }

        if (!connected) {
            if (json)
                printJson({{QStringLiteral("ok"), false}, {QStringLiteral("error"), connectErr}});
            else
                QTextStream(stderr) << connectErr << "\n";
            return 1;
        }

        if (cmd == QLatin1String("evict")) {
            int totalOffloaded = 0;
            for (const SyncTask &t : backend.taskList()) {
                if (!taskFilter.isEmpty() && t.id != taskFilter && t.name.compare(taskFilter, Qt::CaseInsensitive) != 0)
                    continue;
                totalOffloaded += backend.engine()->runAutoOffload(t);
            }
            if (json)
                printJson({{QStringLiteral("ok"), true}, {QStringLiteral("offloaded"), totalOffloaded}});
            else
                QTextStream(stdout) << "Offloaded " << totalOffloaded << " unused files.\n";
            return 0;
        }

        if (cmd == QLatin1String("offload")) {
            if (positional.size() < 3) {
                QTextStream(stderr) << "Usage: omadrive offload <task> <relative-path>\n";
                return 1;
            }
            const SyncTask *task = findTask(backend.taskList(), positional.at(1));
            if (!task) {
                QTextStream(stderr) << "Unknown task: " << positional.at(1) << "\n";
                return 1;
            }
            QString err;
            const bool ok = backend.engine()->offloadFile(*task, positional.at(2), &err);
            if (json)
                printJson({{QStringLiteral("ok"), ok}, {QStringLiteral("error"), err}});
            else if (!ok)
                QTextStream(stderr) << err << "\n";
            else
                QTextStream(stdout) << "Offloaded " << positional.at(2) << "\n";
            return ok ? 0 : 1;
        }

        if (cmd == QLatin1String("daemon")) {
            QSocketNotifier *sigNotifier = nullptr;
            if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, g_sigPipe) == 0) {
                sigNotifier = new QSocketNotifier(g_sigPipe[1], QSocketNotifier::Read, &app);
                QObject::connect(sigNotifier, &QSocketNotifier::activated, &app, [sigNotifier]() {
                    sigNotifier->setEnabled(false);
                    char buf[16];
                    while (::read(g_sigPipe[1], buf, sizeof(buf)) > 0) {}
                    QCoreApplication::quit();
                });
                std::signal(SIGINT, handleDaemonSignal);
                std::signal(SIGTERM, handleDaemonSignal);
            }
            backend.enableDaemonMode();
            backend.syncAll();
            const int rc = app.exec();
            if (g_sigPipe[0] >= 0) {
                ::close(g_sigPipe[0]);
                g_sigPipe[0] = -1;
            }
            if (g_sigPipe[1] >= 0) {
                ::close(g_sigPipe[1]);
                g_sigPipe[1] = -1;
            }
            return rc;
        }

        if (cmd == QLatin1String("hydrate") || cmd == QLatin1String("pin") || cmd == QLatin1String("unpin")) {
            if (positional.size() < 3) {
                QTextStream(stderr) << "Usage: omadrive " << cmd << " <task> <relative-path>\n";
                return 1;
            }
            const SyncTask *task = findTask(backend.taskList(), positional.at(1));
            if (!task) {
                QTextStream(stderr) << "Unknown task: " << positional.at(1) << "\n";
                return 1;
            }
            QEventLoop loop;
            bool ok = false;
            QString err;
            QString localFile;
            if (cmd == QLatin1String("hydrate")) {
                backend.engine()->hydrateFile(*task, positional.at(2), [&](bool r, const QString &p, const QString &e) {
                    ok = r;
                    localFile = p;
                    err = e;
                    loop.quit();
                });
            } else {
                backend.engine()->pinFile(*task, positional.at(2), cmd == QLatin1String("pin"), [&](bool r, const QString &e) {
                    ok = r;
                    err = e;
                    loop.quit();
                });
            }
            loop.exec();
            if (json)
                printJson({{QStringLiteral("ok"), ok}, {QStringLiteral("localPath"), localFile}, {QStringLiteral("error"), err}});
            else if (!ok)
                QTextStream(stderr) << err << "\n";
            else
                QTextStream(stdout) << cmd << " completed: " << positional.at(2) << "\n";
            return ok ? 0 : 1;
        }

        // One-shot sync.
        QList<SyncTask> targets;
        for (const SyncTask &t : backend.taskList()) {
            if (!taskFilter.isEmpty()) {
                if (t.id == taskFilter || t.name.compare(taskFilter, Qt::CaseInsensitive) == 0)
                    targets.append(t);
            } else if (!t.paused) {
                targets.append(t);
            }
        }
        if (!taskFilter.isEmpty() && targets.isEmpty()) {
            QTextStream(stderr) << "Unknown task: " << taskFilter << "\n";
            return 1;
        }

        bool allOk = true;
        QJsonArray results;
        for (const SyncTask &t : targets) {
            QEventLoop loop;
            bool ok = false;
            SyncSummary sum;
            QString err;
            backend.engine()->syncTask(t, dryRun, [&](bool r, const SyncSummary &s, const QString &e) {
                ok = r;
                sum = s;
                err = e;
                loop.quit();
            }, allowMassDelete, maxDeletes);
            loop.exec();
            if (!ok)
                allOk = false;
            QJsonArray plannedArr;
            for (const SyncAction &act : sum.plannedActions) {
                plannedArr.append(QJsonObject{
                    {QStringLiteral("action"), SyncAction::kindToString(act.kind)},
                    {QStringLiteral("path"), act.relativePath},
                    {QStringLiteral("isDir"), act.isDir},
                    {QStringLiteral("size"), act.size},
                });
            }
            results.append(QJsonObject{
                {QStringLiteral("task"), t.name},
                {QStringLiteral("ok"), ok},
                {QStringLiteral("uploaded"), sum.uploaded},
                {QStringLiteral("downloaded"), sum.downloaded},
                {QStringLiteral("trackedOnline"), sum.trackedOnline},
                {QStringLiteral("deletedRemote"), sum.deletedRemote},
                {QStringLiteral("deletedLocal"), sum.deletedLocal},
                {QStringLiteral("conflicts"), sum.conflicts},
                {QStringLiteral("offloaded"), sum.offloaded},
                {QStringLiteral("planned"), plannedArr},
                {QStringLiteral("error"), err},
            });
        }

        if (json) {
            printJson({{QStringLiteral("ok"), allOk}, {QStringLiteral("dryRun"), dryRun}, {QStringLiteral("results"), results}});
        } else {
            QTextStream out(stdout);
            for (const QJsonValue &v : results) {
                const QJsonObject o = v.toObject();
                out << o.value(QStringLiteral("task")).toString() << ": "
                    << (o.value(QStringLiteral("ok")).toBool() ? "ok" : "error")
                    << " (up=" << o.value(QStringLiteral("uploaded")).toInt()
                    << ", down=" << o.value(QStringLiteral("downloaded")).toInt()
                    << ", online=" << o.value(QStringLiteral("trackedOnline")).toInt()
                    << ", delRemote=" << o.value(QStringLiteral("deletedRemote")).toInt()
                    << ", delLocal=" << o.value(QStringLiteral("deletedLocal")).toInt()
                    << ", offloaded=" << o.value(QStringLiteral("offloaded")).toInt() << ")\n";
                if (dryRun) {
                    for (const QJsonValue &pv : o.value(QStringLiteral("planned")).toArray()) {
                        const QJsonObject po = pv.toObject();
                        out << "  [dry-run] " << po.value(QStringLiteral("action")).toString()
                            << " " << po.value(QStringLiteral("path")).toString() << "\n";
                    }
                }
                if (!o.value(QStringLiteral("error")).toString().isEmpty())
                    QTextStream(stderr) << "  " << o.value(QStringLiteral("error")).toString() << "\n";
            }
        }
        return allOk ? 0 : 1;
    }

    printUsage();
    return 1;
}
