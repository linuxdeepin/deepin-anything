// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "serviceentry.h"

#include "dbus/textindexdbus.h"
#include "dbus/ocrindexdbus.h"
#include "dbus/filenameindexdbus.h"

#include "processprioritymanager.h"

#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMetaType>
#include <QHash>
#include <QDebug>
#include "utils/loggerrules.h"

#include <atomic>

namespace anything_index {

static TextIndexDBus *textIndexDBus = nullptr;
static OcrIndexDBus *ocrIndexDBus = nullptr;
static FileNameIndexDBus *fileNameIndexDBus = nullptr;

// Set (release semantics) once unregisterIndexServices() has run to completion.
// Read by main()'s atexit handler to decide between continuing static
// destruction (graceful path, cleanup already done) and _exit() (abrupt path:
// fatal XIO error, no Qt object may be touched anymore).
static std::atomic<bool> g_unregistered { false };

int registerIndexServices()
{
    // ProcessFileMoves 参数类型未注册时 QtDBus 会剔除该方法（a{ss} 线格式不变）
    qDBusRegisterMetaType<QHash<QString, QString>>();

    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.registerService(Defines::kTextIndexDBusService)) {
        qCWarning(logIndex) << "deepin-anything-index: failed to register text index DBus service, another instance may be running:" << bus.lastError().message();
        return -1;
    }

    if (!bus.registerService(Defines::kOcrIndexDBusService)) {
        qCWarning(logIndex) << "deepin-anything-index: failed to register OCR index DBus service, another instance may be running:" << bus.lastError().message();
        bus.unregisterService(Defines::kTextIndexDBusService);
        return -1;
    }

    if (!bus.registerService(Defines::kFileNameIndexDBusService)) {
        qCWarning(logIndex) << "deepin-anything-index: failed to register filename index DBus service, another instance may be running:" << bus.lastError().message();
        bus.unregisterService(Defines::kOcrIndexDBusService);
        bus.unregisterService(Defines::kTextIndexDBusService);
        return -1;
    }

    textIndexDBus = new TextIndexDBus();
    ocrIndexDBus = new OcrIndexDBus();
    fileNameIndexDBus = new FileNameIndexDBus();
    ProcessPriorityManager::lowerAllAvailablePriorities(true);

    return 0;
}

int unregisterIndexServices()
{
    if (fileNameIndexDBus) {
        fileNameIndexDBus->cleanup();
        fileNameIndexDBus->deleteLater();
        fileNameIndexDBus = nullptr;
    }

    if (ocrIndexDBus) {
        ocrIndexDBus->cleanup();
        ocrIndexDBus->deleteLater();
        ocrIndexDBus = nullptr;
    }

    if (textIndexDBus) {
        textIndexDBus->cleanup();
        textIndexDBus->deleteLater();
        textIndexDBus = nullptr;
    }

    QDBusConnection bus = QDBusConnection::sessionBus();
    bus.unregisterService(Defines::kFileNameIndexDBusService);
    bus.unregisterService(Defines::kOcrIndexDBusService);
    bus.unregisterService(Defines::kTextIndexDBusService);

    g_unregistered.store(true, std::memory_order_release);
    return 0;
}

bool indexServicesUnregistered()
{
    return g_unregistered.load(std::memory_order_acquire);
}

}   // namespace anything_index
