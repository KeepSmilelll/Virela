#include "platform/ManagedProcess.h"

#include <QProcess>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace virela {

ManagedProcessGroup::~ManagedProcessGroup() {
    close();
}

void ManagedProcessGroup::configure(QProcess& process) {
#ifdef Q_OS_WIN
    process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* args) {
        args->flags |= CREATE_NO_WINDOW;
    });
#else
    Q_UNUSED(process);
#endif
}

void ManagedProcessGroup::assign(qint64 pid) {
#ifdef Q_OS_WIN
    if (pid <= 0) return;
    if (!jobHandle_) {
        HANDLE job = CreateJobObjectW(nullptr, nullptr);
        if (!job) return;
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
            CloseHandle(job);
            return;
        }
        jobHandle_ = job;
    }
    HANDLE process = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid));
    if (!process) return;
    AssignProcessToJobObject(static_cast<HANDLE>(jobHandle_), process);
    CloseHandle(process);
#else
    Q_UNUSED(pid);
#endif
}

void ManagedProcessGroup::close() {
#ifdef Q_OS_WIN
    if (jobHandle_) {
        CloseHandle(static_cast<HANDLE>(jobHandle_));
        jobHandle_ = nullptr;
    }
#endif
}

void ManagedProcessGroup::requestStop(QProcess& process, bool terminate) {
    if (process.state() == QProcess::NotRunning) return;
    process.closeWriteChannel();
    if (terminate) process.terminate();
}

void ManagedProcessGroup::finishStop(QProcess& process, int graceMs) {
    if (process.state() == QProcess::NotRunning || process.waitForFinished(graceMs)) return;
    process.terminate();
    if (process.state() == QProcess::NotRunning || process.waitForFinished(300)) return;
    process.kill();
    process.waitForFinished(1500);
}

} // namespace virela
