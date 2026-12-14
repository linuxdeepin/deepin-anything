// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef SERVICEENTRY_H
#define SERVICEENTRY_H

namespace anything_index {

// Registers the three D-Bus service names (org.deepin.Filemanager.TextIndex /
// OcrIndex / FileNameIndex), creates the three D-Bus objects and lowers the
// process priority. Returns 0 on success, -1 if any DBus registration fails.
int registerIndexServices();

// Stops monitoring and running tasks, marks unfinished indexes dirty and
// unregisters the bus names. Returns 0, matching the old DSMUnRegister contract.
int unregisterIndexServices();

// True once unregisterIndexServices() has run to completion.  main()'s atexit
// handler uses this to tell a graceful shutdown (cleanup already done, safe to
// continue static destruction) from an abrupt exit (e.g. fatal XIO error when
// the X server dies before our stop job), where no Qt object may be touched
// anymore.  See main.cpp for the crash this distinction prevents.
bool indexServicesUnregistered();

}   // namespace anything_index

#endif   // SERVICEENTRY_H
