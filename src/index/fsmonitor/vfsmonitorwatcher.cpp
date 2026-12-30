// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "vfsmonitorwatcher_p.h"
#include "event_relay_receiver.h"

#include <QDir>
#include <QFileInfo>
#include <QSocketNotifier>
#include <QThread>
#include <QTimer>

#include <libmount.h>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <algorithm>
#include <QDebug>
#include "utils/loggerrules.h"

ANYTHING_INDEX_BEGIN_NAMESPACE

namespace {

constexpr char kAnythingBusName[] = "org.deepin.Anything";
constexpr char kAnythingObjectPath[] = "/org/deepin/Anything";
constexpr char kAnythingInterfaceName[] = "org.deepin.Anything";

constexpr size_t kDispatchMaxPathLen = 4096;

// Upper bound of events turned into signals per home-thread wakeup so a huge
// backlog cannot starve the event loop for seconds.
constexpr int kMaxEventsPerDrain = 2048;

// Batch size for recvmmsg(): how many fs_event messages to drain per syscall.
// 64 × 4 KiB = 256 KiB of struct storage — balances syscall reduction
// against memory footprint.
constexpr int kRecvBatchSize = 64;

struct MountEntry
{
    dev_t deviceId { 0 };
    int parentMountId { 0 };
    QString root;
    QString mountPoint;
    bool isRootEqMountPoint { false };
    bool isBindMount { false };
    bool isLowerFs { false };
};

struct fs_event
{
    guint8      act;
    guint32     cookie;
    guint16     major;
    guint32     minor;
    gchar       path[kDispatchMaxPathLen];
};

struct FileIdentity
{
    dev_t deviceId { 0 };
    ino_t inode { 0 };
    bool valid { false };
};

bool isDescendantOfRoot(const QString &path, const QString &root)
{
    if (root == "/")
        return path.startsWith('/');

    if (!path.startsWith(root))
        return false;

    if (path.length() == root.length())
        return false;

    return root.endsWith('/') || path.at(root.length()) == '/';
}

bool mountPointStartsWith(const QString &path, const QString &mountPoint)
{
    if (!path.startsWith(mountPoint))
        return false;

    return mountPoint.endsWith('/') || path.length() == mountPoint.length()
            || path.at(mountPoint.length()) == '/';
}

bool cStringEquals(const char *left, const char *right)
{
    return left && right && qstrcmp(left, right) == 0;
}

bool isLowerFsType(const char *fsType)
{
    return cStringEquals(fsType, "fuse.dlnfs") || cStringEquals(fsType, "ulnfs");
}

QHash<int, MountEntry> collectMountEntries(libmnt_table *mtab)
{
    QHash<int, MountEntry> byMountId;
    libmnt_iter *iter = mnt_new_iter(MNT_ITER_FORWARD);
    if (!iter)
        return byMountId;

    libmnt_fs *fs = nullptr;
    while (mnt_table_next_fs(mtab, iter, &fs) == 0) {
        const char *target = mnt_fs_get_target(fs);
        if (!target)
            continue;

        MountEntry entry;
        entry.deviceId = mnt_fs_get_devno(fs);
        entry.parentMountId = mnt_fs_get_parent_id(fs);
        entry.mountPoint = QString::fromUtf8(target);
        entry.isBindMount = !cStringEquals(mnt_fs_get_root(fs), "/");
        entry.isLowerFs = isLowerFsType(mnt_fs_get_fstype(fs));
        const char *root = mnt_fs_get_root(fs);
        if (root) {
            entry.root = QString::fromUtf8(root);
            entry.isRootEqMountPoint = !entry.root.isEmpty()
                    && entry.root == entry.mountPoint;
        }

        byMountId.insert(mnt_fs_get_id(fs), entry);
    }

    mnt_free_iter(iter);
    return byMountId;
}

}   // anonymous namespace

// ========== VfsSocketReader ==========

// Lives in a dedicated QThread. Its only job is to drain the dispatcher
// socket
// as fast as the kernel delivers packets and park the events in the
// userspace queue owned by VfsMonitorFileSystemWatcherPrivate.
//
// Why a dedicated thread: the dispatcher kicks any client whose kernel
// receive buffer overflows (send() -> EAGAIN -> "slow client ... kicking",
// see deepin-anything src/dispatcher/event_relay_dispatcher.c). Kernel
// buffers are capped by net.core.rmem_max / wmem_max (~416 KiB ≈ ~100
// packets of 4 KB), so no setsockopt can absorb a burst of thousands — let
// alone 300k files — if draining depends on how fast events are processed.
// Mirrors the daemon's own event_listener (dedicated thread + draining loop,
// deepin-anything commit f2dd210): keep the read path tiny and buffer in
// userspace.
//
// Because the relay dispatcher closes the connection on the very first
// EAGAIN, this hot loop must stay as cheap as physically possible:
//   - recvmmsg() reads up to kRecvBatchSize fs_event per syscall
//     (SOCK_SEQPACKET preserves message boundaries); the socket is
//     non-blocking (SOCK_NONBLOCK set by the dispatcher), so EAGAIN
//     stops the drain;
//   - received slots are never re-zeroed (a 4 KiB memset per packet); each
//     path is NUL-terminated in place at the path field boundary;
//   - mount/unmount notifications only set a flag — the mount-table refresh
//     (parsing /proc/self/mountinfo plus alias stat()s) runs once after the
//     drain loop instead of stalling it mid-burst;
//   - resolved events are parked in a reusable batch vector and pushed into
//     the userspace queue under a single lock acquisition.
class VfsSocketReader final : public QObject
{
public:
    explicit VfsSocketReader(VfsMonitorFileSystemWatcherPrivate *dd)
        : d(dd)
    {
        // Pre-allocate iovec/mmsghdr arrays for recvmmsg() batch receive.
        // SOCK_SEQPACKET preserves message boundaries: each mmsghdr
        // returns one complete fs_event. The iovec pointers are reset
        // before every batch because the kernel advances them while
        // consuming a message.
        for (int i = 0; i < kRecvBatchSize; ++i) {
            iovs[i].iov_base = &receiveSlots[i];
            iovs[i].iov_len = sizeof(receiveSlots[i]);
            msgHeaders[i].msg_hdr.msg_name = nullptr;
            msgHeaders[i].msg_hdr.msg_namelen = 0;
            msgHeaders[i].msg_hdr.msg_iov = &iovs[i];
            msgHeaders[i].msg_hdr.msg_iovlen = 1;
            msgHeaders[i].msg_hdr.msg_control = nullptr;
            msgHeaders[i].msg_hdr.msg_controllen = 0;
            msgHeaders[i].msg_hdr.msg_flags = 0;
        }
    }

    // Runs in the reader thread. Adopts a connected fd and starts watching.
    void begin(int fd)
    {
        d->pendingFd.storeRelaxed(-1);   // ownership transferred

        if (notifier) {
            notifier->setEnabled(false);
            notifier->deleteLater();
            notifier = nullptr;
        }
        if (socketFd >= 0 && socketFd != fd)
            ::close(socketFd);

        socketFd = fd;
        notifier = new QSocketNotifier(fd, QSocketNotifier::Read, this);
        QObject::connect(notifier, &QSocketNotifier::activated, notifier, [this]() {
            drainSocket();
        });
    }

    // Runs in the reader thread. Releases the socket and the notifier.
    void shutdown()
    {
        if (notifier) {
            notifier->setEnabled(false);
            delete notifier;
            notifier = nullptr;
        }

        if (socketFd >= 0) {
            ::close(socketFd);
            socketFd = -1;
        }
    }

private:
    // Runs in the reader thread (QSocketNotifier callback): drain everything
    // the kernel has buffered, then return. Level-triggered, so a still-full
    // buffer re-arms the notifier.
    void drainSocket()
    {
        constexpr size_t kPathOffset = offsetof(fs_event, path);
        constexpr size_t kPathLen = sizeof(fs_event().path);

        while (socketFd >= 0) {
            // Reset iovec pointers before each batch: the kernel may
            // advance them while consuming messages.
            for (int i = 0; i < kRecvBatchSize; ++i) {
                iovs[i].iov_base = &receiveSlots[i];
                iovs[i].iov_len = sizeof(receiveSlots[i]);
            }

            const int nrecv = ::recvmmsg(socketFd, msgHeaders, kRecvBatchSize,
                                          0, nullptr);
            if (nrecv < 0) {
                if (errno == EINTR)
                    continue;

                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    break;   // fully drained for now

                qCWarning(logIndex) << "VfsMonitor: failed to receive dispatcher event:" << std::strerror(errno);
                flushPendingBatch();
                breakConnection();
                return;
            }

            if (nrecv == 0)
                break;   // defensive: should not happen for SEQPACKET

            for (int i = 0; i < nrecv; ++i) {
                const ssize_t received = msgHeaders[i].msg_len;

                if (received == 0) {
                    // SEQPACKET EOF: the dispatcher closed the connection.
                    qCWarning(logIndex) << "VfsMonitor: event dispatcher connection closed";
                    flushPendingBatch();
                    breakConnection();
                    return;
                }

                if (static_cast<size_t>(received) < kPathOffset + 1) {
                    qCWarning(logIndex) << "VfsMonitor: received short dispatcher message:" << received;
                    continue;
                }

                fs_event &event = receiveSlots[i];

                // The server sends sizeof(fs_event) bytes with the path field
                // NUL-terminated by g_strlcpy. Terminate at the path boundary
                // defensively in case a short message left the tail uninitialised.
                const size_t pathBytes = static_cast<size_t>(received) - kPathOffset;
                event.path[std::min(pathBytes, kPathLen) - 1] = '\0';

                dev_t deviceId = makedev(event.major, event.minor);

                const int act = event.act;
                if (act < ACT_NEW_FILE || act > ACT_CLOSE_WRITE_FILE)
                    continue;

                if (act == ACT_MOUNT || act == ACT_UNMOUNT) {
                    // Refreshing the mount table (mtab parse + alias stats)
                    // inside this loop would stall the drain mid-burst long
                    // enough for the dispatcher to overflow and kick us;
                    // coalesce and run it once after the loop instead.
                    mountRefreshPending = true;
                    continue;
                }

                // RENAME_TO is always forwarded: an unresolved destination
                // means "renamed out of the monitored roots" for the paired
                // RENAME_FROM, and a missing pair means "created here"
                // (kept semantics).
                if (act == ACT_RENAME_TO_FILE || act == ACT_RENAME_TO_FOLDER) {
                    const QString resolved = d->resolveAndFilterFullPath(deviceId, event.path);
                    pendingBatch.append(QueuedFsEvent { act, event.cookie, QString(), resolved });
                    continue;
                }

                const QString resolved = d->resolveAndFilterFullPath(deviceId, event.path);
                if (resolved.isNull())
                    continue;

                pendingBatch.append(QueuedFsEvent { act, event.cookie, resolved, QString() });
            }
        }

        flushPendingBatch();

        if (mountRefreshPending) {
            mountRefreshPending = false;
            if (!d->initMountPoints())
                qCWarning(logIndex) << "VfsMonitor: failed to refresh mount point aliases";
        }

        d->scheduleEventDrain();
    }

    // Pushes the events collected since the last flush into the userspace
    // queue in one locked pass (dropping on overflow — never blocking).
    // Runs in the reader thread.
    void flushPendingBatch()
    {
        if (pendingBatch.isEmpty())
            return;

        {
            QMutexLocker locker(&d->queueMutex);
            for (QueuedFsEvent &event : pendingBatch) {
                if (d->eventQueue.size() >= d->maxQueuedEvents) {
                    if (!d->overflowFlag.fetchAndStoreRelaxed(1)) {
                        qCWarning(logIndex) << "VfsMonitor: event queue full (" << d->maxQueuedEvents
                                    << "), dropping events until drained";
                    }
                    break;
                }
                d->eventQueue.enqueue(std::move(event));
            }
        }
        pendingBatch.clear();

        d->scheduleEventDrain();
    }

    // Runs in the reader thread. The notifier must be disabled and destroyed
    // via deleteLater because this is called from inside its activated()
    // signal.
    void breakConnection()
    {
        if (notifier) {
            notifier->setEnabled(false);
            notifier->deleteLater();
            notifier = nullptr;
        }

        if (socketFd >= 0) {
            ::close(socketFd);
            socketFd = -1;
        }

        // Everything delivered while the connection is down is lost; the
        // service compensates with a full update task (eventsLost fallback).
        Q_EMIT d->q_ptr->eventsLost();
        QMetaObject::invokeMethod(d->q_ptr, [d = d]() { d->handleDisconnect(); }, Qt::QueuedConnection);
    }

    VfsMonitorFileSystemWatcherPrivate *d;
    QSocketNotifier *notifier { nullptr };
    int socketFd { -1 };

    // Reused receive buffers: recvmmsg() reads up to kRecvBatchSize fs_event
    // per syscall (SOCK_SEQPACKET preserves message boundaries). The iovec
    // and mmsghdr arrays are pre-allocated in the constructor and reset
    // before each batch call.
    fs_event receiveSlots[kRecvBatchSize] {};
    struct iovec iovs[kRecvBatchSize] {};
    struct mmsghdr msgHeaders[kRecvBatchSize] {};
    // Events decoded since the last flush, parked in reader-thread-owned
    // storage so the userspace queue is filled under one lock per batch.
    QVector<QueuedFsEvent> pendingBatch;
    bool mountRefreshPending { false };
};

// ========== VfsMonitorFileSystemWatcherPrivate ==========

VfsMonitorFileSystemWatcherPrivate::VfsMonitorFileSystemWatcherPrivate(
        const QStringList &rootPaths,
        VfsMonitorFileSystemWatcher::PathExcludePredicate excludePredicate,
        VfsMonitorFileSystemWatcher *qq)
    : q_ptr(qq), excludePredicate(std::move(excludePredicate))
{
    this->rootPaths.reserve(rootPaths.size());
    for (const QString &path : rootPaths) {
        this->rootPaths.append(QDir(path).absolutePath());
    }
    this->rootPaths.removeDuplicates();
}

VfsMonitorFileSystemWatcherPrivate::~VfsMonitorFileSystemWatcherPrivate()
{
    if (reconnectTimer) {
        reconnectTimer->stop();
    }

    if (readerThread) {
        if (readerThread->isRunning() && reader) {
            // Ensure the notifier and the fd owned by the reader thread are
            // released before the thread is torn down.
            QMetaObject::invokeMethod(reader, [r = reader]() { r->shutdown(); },
                                      Qt::BlockingQueuedConnection);
        }
        readerThread->quit();
        readerThread->wait();
    }

    delete reader;
    reader = nullptr;

    // Close an fd that was connected but never adopted by the reader thread.
    const int fd = pendingFd.fetchAndStoreRelaxed(-1);
    if (fd >= 0)
        ::close(fd);
}

bool VfsMonitorFileSystemWatcherPrivate::initMountPoints()
{
    mountPoints.clear();
    childMountPoints.clear();
    lowerFsExists = false;

    struct libmnt_table *mtab = mnt_new_table();
    if (!mtab) {
        return false;
    }

    if (mnt_table_parse_mtab(mtab, nullptr) < 0) {
        mnt_free_table(mtab);
        return false;
    }

    const QHash<int, MountEntry> byMountId = collectMountEntries(mtab);
    mnt_free_table(mtab);

    // Mount table: iterate over all mount entries. An entry is included when
    // its mount point and any rootPaths entry mutually contain each other
    // (the mount point is under a root, a root is under the mount point, or
    // they are equal). "/" trivially satisfies "contains a root".
    QHash<int, MountEntry> mountTree;
    for (auto it = byMountId.cbegin(); it != byMountId.cend(); ++it) {
        const auto &entry = it.value();

        const bool isCandidateMountEntry = std::any_of(rootPaths.cbegin(), rootPaths.cend(),
                                               [&entry](const QString &root) {
                                                   // root contains the mount point
                                                   return isDescendantOfRoot(entry.mountPoint, root)
                                                           || entry.mountPoint == root
                                                           // mount point contains the root
                                                           || isDescendantOfRoot(root, entry.mountPoint);
                                               });
        if (!isCandidateMountEntry)
            continue;

        MountPointInfo info;
        info.root = entry.root;
        info.mountPoint = entry.mountPoint;
        info.isRootEqMountPoint = entry.isRootEqMountPoint;
        mountPoints[entry.deviceId].append(info);
        mountTree.insert(it.key(), entry);
        lowerFsExists = lowerFsExists || entry.isLowerFs;
    }
    // Child mount table: only needed when a lowerfs exists. Iterate over the
    // mount tree and, by mount_id, collect each entry's child mount points
    // under the parent's device_id.
    if (lowerFsExists) {
        for (auto it = mountTree.cbegin(); it != mountTree.cend(); ++it) {
            const auto &parent = it.value();
            QStringList children;
            for (const auto &entry : std::as_const(mountTree)) {
                if (entry.parentMountId == it.key())
                    children.append(entry.mountPoint);
            }

            if (!children.isEmpty())
                childMountPoints[parent.deviceId].append(children);
        }
    }

    return !mountPoints.isEmpty();
}

bool VfsMonitorFileSystemWatcherPrivate::isLowerFsEvent(dev_t deviceId, const QString &fullPath) const
{
    if (!lowerFsExists)
        return false;

    auto it = childMountPoints.find(deviceId);
    if (it == childMountPoints.end())
        return false;

    for (const QString &childMountPoint : it.value()) {
        if (mountPointStartsWith(fullPath, childMountPoint)) {
            return true;
        }
    }

    return false;
}

QString VfsMonitorFileSystemWatcherPrivate::resolveAndFilterFullPath(dev_t deviceId,
                                                                     const char *relativePath) const
{
    auto it = mountPoints.find(deviceId);
    if (it == mountPoints.end())
        return {};

    const QList<MountPointInfo> &points = it.value();
    const QString relPath = QString::fromUtf8(relativePath);

    // Resolve: find a (root, mount_point, is_root_eq_mount_point) entry
    // whose root contains the relative path, then build the event path.
    for (const MountPointInfo &info : points) {
        const QString &root = info.root;
        const QString &mp = info.mountPoint;

        // The root must contain the relative path.
        if (!mountPointStartsWith(relPath, root))
            continue;

        QString fullPath;
        if (info.isRootEqMountPoint) {
            // Root equals mount point: the relative path is already the
            // event path.
            fullPath = relPath;
        } else if (root == "/") {
            // Root is root: prepend the mount point directly.
            fullPath = (mp == "/") ? relPath : (mp + relPath);
        } else {
            // Strip the root prefix, then prepend the mount point.
            const QString suffix = relPath.mid(root.length());
            fullPath = (mp == "/") ? suffix : (mp + suffix);
        }

        if (isLowerFsEvent(deviceId, fullPath))
            continue;

        if (excludePredicate && excludePredicate(fullPath))
            continue;

        // The dispatcher broadcasts every event on a device, so paths that
        // share a device with a monitored root but sit outside it are still
        // resolved and enqueued. A split-disk install makes this common:
        // "/", "/ostree" and similar siblings all live on the same device as
        // each other, so an ostree checkout burst lands in the queue even
        // though /ostree is blacklisted. The per-runtime blacklist cannot help
        // here because it only runs after dequeue, by which point a burst may
        // already have overflowed the queue and dropped real root events —
        // which in turn triggers a compensating full-index UPDATE. Same-device
        // aliases cannot be told apart later, so the membership test has to
        // happen before enqueue.
        if (!rootPaths.isEmpty()) {
            const bool inMonitoredRoot = std::any_of(rootPaths.cbegin(), rootPaths.cend(),
                                                     [&fullPath](const QString &monitoredRoot) {
                                                         return fullPath == monitoredRoot
                                                                 || isDescendantOfRoot(fullPath, monitoredRoot);
                                                     });
            if (!inMonitoredRoot)
                continue;
        }

        return fullPath;
    }

    return {};
}

QPair<QString, QString> VfsMonitorFileSystemWatcherPrivate::splitPath(const QString &fullPath)
{
    QFileInfo fi(fullPath);
    return qMakePair(fi.absolutePath(), fi.fileName());
}

int VfsMonitorFileSystemWatcherPrivate::connectDispatcherSocket()
{
    // Obtain the event channel fd via D-Bus fd passing from the
    // org.deepin.Anything service's GetEventChannel method.
    EventRelayReceiver *receiver = event_relay_receiver_new(
        kAnythingBusName, kAnythingObjectPath, kAnythingInterfaceName);
    if (!receiver) {
        qCWarning(logIndex) << "VfsMonitor: failed to create event relay receiver";
        return -1;
    }

    int fd = -1;
    guint32 protocol_id = 0;
    if (!event_relay_receiver_get_fd(receiver, &fd, &protocol_id)) {
        qCWarning(logIndex) << "VfsMonitor: failed to get fd from relay receiver";
        event_relay_receiver_free(receiver);
        return -1;
    }

    // The receiver owns the fd and closes it on free. Dup so the reader
    // thread owns its own fd, then free the receiver.
    fd = ::dup(fd);
    event_relay_receiver_free(receiver);

    if (fd < 0) {
        qCWarning(logIndex) << "VfsMonitor: failed to dup relay fd:" << std::strerror(errno);
        return -1;
    }

    // The dispatcher already sets the receive buffer via SO_RCVBUFFORCE
    // (with SO_RCVBUF fallback) on the socketpair fd before passing it
    // through D-Bus.  Re-issuing SO_RCVBUF here would override that with
    // a value capped by rmem_max, potentially *shrinking* the buffer on
    // systems where rmem_max < 8 MiB.

    return fd;
}

void VfsMonitorFileSystemWatcherPrivate::startReaderThread(int fd)
{
    reader = new VfsSocketReader(this);
    readerThread = new QThread(q_ptr);
    reader->moveToThread(readerThread);
    pendingFd.storeRelaxed(fd);
    readerThread->start();
    QMetaObject::invokeMethod(reader, [this, fd]() { reader->begin(fd); }, Qt::QueuedConnection);
}

bool VfsMonitorFileSystemWatcherPrivate::initDispatcher()
{
    Q_Q(VfsMonitorFileSystemWatcher);

    if (!initMountPoints()) {
        qCWarning(logIndex) << "VfsMonitor: failed to initialize mount point aliases";
    }

    // Reconnect timer lives on the home thread (the thread that called
    // create()). It is single-shot and rearmed by attemptReconnect().
    reconnectTimer = new QTimer(q);
    reconnectTimer->setSingleShot(true);
    QObject::connect(reconnectTimer, &QTimer::timeout, q, [this]() {
        attemptReconnect();
    });
    reconnectBackoffMs = 0;

    // Queue capacity override for tests and tuning.
    bool ok = false;
    const int envQueue = qEnvironmentVariableIntValue("DFM_VFSMONITOR_MAX_QUEUE", &ok);
    if (ok && envQueue > 0)
        maxQueuedEvents = envQueue;

    const int fd = connectDispatcherSocket();
    if (fd < 0) {
        // Initial connection failed: the dispatcher is not running yet.
        // Return false so create() reports the watcher as unavailable and
        // FSMonitorPrivate degrades to inotify-only mode. The auto-reconnect
        // timer created above only self-heals connections that were
        // established at runtime and then dropped; it cannot help here
        // because create() deletes this watcher on a failed first connect.
        return false;
    }

    startReaderThread(fd);

    qCInfo(logIndex) << "VfsMonitor: connected to deepin-anything event dispatcher";
    return true;
}

void VfsMonitorFileSystemWatcherPrivate::scheduleEventDrain()
{
    if (!drainScheduled.testAndSetRelaxed(0, 1))
        return;

    QMetaObject::invokeMethod(q_ptr, [this]() { drainQueuedEvents(); }, Qt::QueuedConnection);
}

void VfsMonitorFileSystemWatcherPrivate::drainQueuedEvents()
{
    Q_Q(VfsMonitorFileSystemWatcher);

    // Re-open the gate before checking the queue so an event enqueued while
    // this drain runs cannot be lost (see scheduleEventDrain).
    drainScheduled.storeRelaxed(0);

    QVector<QueuedFsEvent> batch;
    {
        QMutexLocker locker(&queueMutex);
        while (!eventQueue.isEmpty() && batch.size() < kMaxEventsPerDrain)
            batch.append(eventQueue.dequeue());
    }

    if (!batch.isEmpty()) {
        for (const QueuedFsEvent &event : std::as_const(batch))
            dispatchQueuedEvent(event);

        // Clean up orphaned RENAME_FROM entries.
        static constexpr int kPendingRenameCleanupThreshold = 1000;
        if (pendingRenames.size() > kPendingRenameCleanupThreshold) {
            qCWarning(logIndex) << "VfsMonitor: pending rename table too large ("
                        << pendingRenames.size() << "), clearing";
            pendingRenames.clear();
        }
    }

    {
        QMutexLocker locker(&queueMutex);
        if (!eventQueue.isEmpty()) {
            scheduleEventDrain();
        }
    }

    if (overflowFlag.testAndSetRelaxed(1, 0)) {
        qCWarning(logIndex) << "VfsMonitor: userspace event queue overflowed, filesystem events were dropped";
        Q_EMIT q->eventsLost();
    }
}

void VfsMonitorFileSystemWatcherPrivate::dispatchQueuedEvent(const QueuedFsEvent &event)
{
    auto *q = q_ptr;
    const int act = event.action;

    if (act == ACT_RENAME_FROM_FILE || act == ACT_RENAME_FROM_FOLDER) {
        auto [parentPath, name] = splitPath(event.pathA);
        RenameFromInfo info;
        info.path = parentPath;
        info.name = name;
        info.isDirectory = (act == ACT_RENAME_FROM_FOLDER);
        pendingRenames.insert(event.cookie, info);
        return;
    }

    if (act == ACT_RENAME_TO_FILE || act == ACT_RENAME_TO_FOLDER) {
        const bool isDir = (act == ACT_RENAME_TO_FOLDER);
        auto it = pendingRenames.find(event.cookie);
        if (it != pendingRenames.end()) {
            if (!event.pathB.isEmpty()) {
                auto [parentPath, name] = splitPath(event.pathB);
                if (isDir)
                    Q_EMIT q->directoryMoved(it->path, it->name, parentPath, name);
                else
                    Q_EMIT q->fileMoved(it->path, it->name, parentPath, name);
            } else {
                // Destination outside the monitored roots: the source
                // effectively disappeared from the index.
                if (isDir)
                    Q_EMIT q->directoryDeleted(it->path, it->name);
                else
                    Q_EMIT q->fileDeleted(it->path, it->name);
            }
            pendingRenames.erase(it);
        } else if (!event.pathB.isEmpty()) {
            auto [parentPath, name] = splitPath(event.pathB);
            if (isDir)
                Q_EMIT q->directoryCreated(parentPath, name);
            else
                Q_EMIT q->fileCreated(parentPath, name);
        }
        return;
    }

    auto [parentPath, name] = splitPath(event.pathA);

    switch (act) {
    case ACT_NEW_FILE:
    case ACT_NEW_LINK:
    case ACT_NEW_SYMLINK:
        Q_EMIT q->fileCreated(parentPath, name);
        break;
    case ACT_NEW_FOLDER:
        Q_EMIT q->directoryCreated(parentPath, name);
        break;
    case ACT_DEL_FILE:
        Q_EMIT q->fileDeleted(parentPath, name);
        break;
    case ACT_DEL_FOLDER:
        Q_EMIT q->directoryDeleted(parentPath, name);
        break;
    case ACT_RENAME_FILE:
        Q_EMIT q->fileCreated(parentPath, name);
        break;
    case ACT_RENAME_FOLDER:
        Q_EMIT q->directoryCreated(parentPath, name);
        break;
    case ACT_CLOSE_WRITE_FILE:
        Q_EMIT q->fileClosed(parentPath, name);
        break;
    default:
        break;
    }
}

void VfsMonitorFileSystemWatcherPrivate::handleDisconnect()
{
    // The reader thread has already released the socket and the notifier.
    // Backoff: start at 1 s, double up to 30 s. Reset to 0 on a successful
    // reconnect (attemptReconnect) so the next outage starts fresh.
    if (reconnectBackoffMs <= 0)
        reconnectBackoffMs = 1000;

    if (!reconnectTimer)
        return;   // shutting down

    qCInfo(logIndex) << "VfsMonitor: scheduling dispatcher reconnect in" << reconnectBackoffMs << "ms";
    reconnectTimer->start(reconnectBackoffMs);
}

void VfsMonitorFileSystemWatcherPrivate::attemptReconnect()
{
    const int fd = connectDispatcherSocket();
    if (fd >= 0) {
        // Hand the new fd to the reader thread (which owns the notifier).
        pendingFd.storeRelaxed(fd);
        QMetaObject::invokeMethod(reader, [this, fd]() { reader->begin(fd); }, Qt::QueuedConnection);
        reconnectBackoffMs = 0;   // success: next outage restarts at 1 s
        qCInfo(logIndex) << "VfsMonitor: reconnected to deepin-anything event dispatcher";
        return;
    }

    // Grow the backoff (cap at 30 s) and retry.
    reconnectBackoffMs = std::min(reconnectBackoffMs * 2, 30000);
    if (reconnectTimer)
        reconnectTimer->start(reconnectBackoffMs);
}

// ========== VfsMonitorFileSystemWatcher ==========

VfsMonitorFileSystemWatcher::VfsMonitorFileSystemWatcher(const QStringList &rootPaths,
                                                         PathExcludePredicate excludePredicate,
                                                         QObject *parent)
    : QObject(parent), d_ptr(new VfsMonitorFileSystemWatcherPrivate(rootPaths, std::move(excludePredicate), this))
{
}

VfsMonitorFileSystemWatcher::~VfsMonitorFileSystemWatcher()
{
}

VfsMonitorFileSystemWatcher *VfsMonitorFileSystemWatcher::create(const QStringList &rootPaths,
                                                                 PathExcludePredicate excludePredicate,
                                                                 QObject *parent)
{
    auto *watcher = new VfsMonitorFileSystemWatcher(rootPaths, std::move(excludePredicate), parent);

    if (!watcher->d_func()->initDispatcher()) {
        delete watcher;
        return nullptr;
    }

    return watcher;
}

ANYTHING_INDEX_END_NAMESPACE
