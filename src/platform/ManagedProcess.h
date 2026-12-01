#pragma once

#include <QtGlobal>

class QProcess;

namespace virela {

// Owns the child-process group on Windows and shares shutdown handling across platforms.
class ManagedProcessGroup {
public:
    ManagedProcessGroup() = default;
    ~ManagedProcessGroup();
    Q_DISABLE_COPY_MOVE(ManagedProcessGroup)

    static void configure(QProcess& process);
    void assign(qint64 pid);
    void close();

    static void requestStop(QProcess& process, bool terminate = false);
    static void finishStop(QProcess& process, int graceMs);

private:
#ifdef Q_OS_WIN
    void* jobHandle_ = nullptr;
#endif
};

} // namespace virela
