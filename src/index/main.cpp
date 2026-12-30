// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "serviceentry.h"
#include "idleexitmanager.h"
#include "utils/journallogger.h"
#include "utils/loggerrules.h"
#include "utils/trustclient.h"

#include <QGuiApplication>
#include <QSocketNotifier>

#include <sys/socket.h>
#include <signal.h>
#include <unistd.h>
#include <stdio.h>
#include <malloc.h>
#include <QDebug>
#include <cstdlib>

#include <QDBusConnection>
#include <QDBusServiceWatcher>

// Write end of a pipe used to turn SIGTERM/SIGINT into Qt events.
static int g_signalWriteFd = -1;

static void signalHandler(int sig)
{
    (void)sig;
    const char byte = 1;
    ssize_t written = write(g_signalWriteFd, &byte, sizeof(byte));
    (void)written;   // async-signal-safe best effort
}

// Redirect every Qt log message (qDebug/qInfo/qWarning/qCritical) to the
// systemd journal so it can be inspected with:
//   journalctl --user -t deepin-anything-index
// or filtered by priority (journalctl --user -p). Messages keep their source
// location as structured fields (CODE_FILE/CODE_LINE/CODE_FUNC).
// The message handler itself lives in utils/journallogger.cpp so it can be
// unit-tested outside this binary (a static function here was unreachable from
// the test suite, which is how the format-string crash below went unnoticed).

int main(int argc, char *argv[])
{
    // Pin glibc allocator behavior before any thread exists. Incremental
    // index tasks allocate and free large transients in bursts (whole-file
    // wchar copies, Lucene analyzer/posting buffers). Under glibc defaults
    // those pages stay resident: freed mmap'd blocks silently raise the
    // dynamic mmap threshold (up to 32MB, so later bursts grow the brk heap
    // instead), and the per-task worker QThreads each hold their own arena
    // at its high-water mark. Result: idle RSS lingers around the last
    // burst's peak. Fixed values (setting M_MMAP_THRESHOLD explicitly also
    // disables the dynamic adjustment) keep big blocks on mmap where free
    // returns pages to the OS immediately.
    mallopt(M_ARENA_MAX, 2);
    mallopt(M_MMAP_THRESHOLD, 2 * 1024 * 1024);
    mallopt(M_TRIM_THRESHOLD, 256 * 1024);

    qInstallMessageHandler(anything_index::journalMessageHandler);

    // Must run before any Qt logging call and before QGuiApplication is
    // constructed: Qt caches QT_LOGGING_RULES when the logging registry is
    // initialized and environment rules take precedence over
    // QLoggingCategory::setFilterRules(), so LoggerRules copies and unsets the
    // variable before installing the DConfig log_rules.
    anything_index::LoggerRules::initLoggerRules();

    // IdleMonitor relies on KIdleTime, whose poller plugins are tied to a QPA
    // platform integration (a QCoreApplication finds none). Run with the real
    // session platform when a display exists, offscreen otherwise (same
    // pattern as deepin-anything-extractor).
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")
        && qEnvironmentVariableIsEmpty("DISPLAY")
        && qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY")) {
        qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
    }

    QGuiApplication app(argc, argv);
    QGuiApplication::setApplicationName("deepin-anything-index");
    QGuiApplication::setApplicationVersion("1.0.0");

    // Trust negotiation with deepin-security-loader (--fd1/--fd2). Ask the
    // loader to whitelist our unique bus name for org.deepin.Anything access;
    // quit on rejection before owning any bus names.
    int request_fd = -1, response_fd = -1;
    if (anything_index::parse_trust_fds(argc, argv, request_fd, response_fd)) {
        if (!anything_index::request_dbus_trust("org.deepin.Anything",
                                                "/org/deepin/Anything",
                                                "org.deepin.Anything",
                                                request_fd, response_fd)) {
            qCCritical(logIndex) << "deepin-anything-index: DBus trust request rejected by security loader, quit";
            return 1;
        }
    }

    if (anything_index::registerIndexServices() != 0) {
        qCWarning(logIndex) << "deepin-anything-index: failed to register DBus services, exiting";
        return 1;
    }

    // Exit the process after a configurable idle timeout (dconfig key
    // idle_exit_timeout_minutes, default 10 min).  The service
    // is D-Bus-activated, so the next request to any index service name
    // restarts it automatically.  dde-file-manager's keepBackendAlive polls
    // IsEnabled every 5 minutes while indexes are enabled, which resets the
    // idle timer and keeps the service alive.
    anything_index::startIdleExitManager();

    // Bind the index lifecycle to the daemon: watch the daemon's D-Bus name
    // (org.deepin.Anything) on the system bus for unregistration.  When the
    // daemon stops or crashes its bus name is released — at that point we
    // unregister our own session-bus names and exit so that dde-file-manager's
    // existing QDBusServiceWatcher detects the index name unregistration and
    // switches the UI to an error state.  When the daemon restarts the index
    // is D-Bus-activated again and re-establishes the VFS monitor connection.
    auto *daemonWatcher = new QDBusServiceWatcher(
        QStringLiteral("org.deepin.Anything"),
        QDBusConnection::systemBus(),
        QDBusServiceWatcher::WatchForUnregistration,
        &app);
    QObject::connect(daemonWatcher, &QDBusServiceWatcher::serviceUnregistered,
                     &app, []() {
        qCWarning(logIndex) << "deepin-anything-index: daemon (org.deepin.Anything) "
                      "disappeared on system bus, exiting to maintain "
                      "lifecycle binding";
        anything_index::unregisterIndexServices();
        QCoreApplication::exit(0);
    });

    // Safety net for abrupt exits that go through C exit() rather than the
    // SIGTERM handler or aboutToQuit.  The key case: at system shutdown or
    // when the X server dies first, QGuiApplication's XCB backend hits a
    // fatal XIO error and calls exit(1) while worker threads are still
    // running.  Once __run_exit_handlers starts, Qt static destruction runs
    // concurrently with those threads and races on shared state (observed:
    // SEGV in QString refcount teardown and in a socket-notifier lambda on
    // the vfs reader thread) — the per-logout coredumps of BUG-386767.
    //
    // The handler therefore never touches Qt objects: when cleanup has NOT
    // completed (abrupt exit) it terminates via _exit(), skipping static
    // destruction entirely.  The sentinel file deliberately survives; the
    // next startup sees it and runs the existing abnormal-exit recovery
    // (Dirty state → compensating full Update), which is exactly the same
    // outcome as a crash or SIGKILL.  When cleanup HAS completed (graceful
    // SIGTERM/idle path ran first) the handler returns and normal static
    // destruction proceeds, so the sentinel removal done by cleanup() stands.
    //
    // atexit() does NOT run on SIGKILL, SIGSEGV, or a direct _exit(), so
    // genuine abnormal exits are still correctly detected by the sentinel.
    if (std::atexit([]() {
            if (!anything_index::indexServicesUnregistered())
                _exit(1);
        }) != 0) {
        qCWarning(logIndex) << "deepin-anything-index: failed to register atexit handler";
    }

    // Turn SIGTERM/SIGINT into a graceful shutdown (stop monitoring, stop the
    // running task, mark unfinished indexes dirty, unregister bus names).
    int signalFds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, signalFds) == 0) {
        g_signalWriteFd = signalFds[1];
        auto *notifier = new QSocketNotifier(signalFds[0], QSocketNotifier::Read, &app);
        QObject::connect(notifier, &QSocketNotifier::activated, &app, []() {
            anything_index::unregisterIndexServices();
            QCoreApplication::exit(0);
        });
        struct sigaction sa;
        sa.sa_handler = signalHandler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESTART;
        sigaction(SIGTERM, &sa, nullptr);
        sigaction(SIGINT, &sa, nullptr);
    } else {
        qCWarning(logIndex) << "deepin-anything-index: failed to create signal pipe, graceful shutdown disabled";
    }

    QObject::connect(&app, &QCoreApplication::aboutToQuit, &app, []() {
        anything_index::unregisterIndexServices();
    });

    return app.exec();
}
