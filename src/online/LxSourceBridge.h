#pragma once

#include "platform/ManagedProcess.h"

#include <QHash>
#include <QObject>
#include <QStringList>
#include <QTimer>
#include <mutex>

namespace virela {

class AppSettings;

class LxSourceBridge : public QObject {
    Q_OBJECT

public:
    struct LxScriptMetadata {
        QString name;
        QString description;
        QString version;
        QString author;
        QString homepage;
    };

    struct EndpointSnapshot {
        bool ready = false;
        QString baseUrl;
        QString token;
        QHash<QString, QStringList> sourceQualities;
    };

    explicit LxSourceBridge(AppSettings* settings, const QString& cacheDir, QObject* parent = nullptr);
    ~LxSourceBridge() override;

    static LxScriptMetadata parseScriptMetadata(const QString& filePath);
    EndpointSnapshot endpointSnapshot() const;

    void setLifecycleActive(bool active);
    void startIfConfigured();
    void reload();
    void stop();

    bool isRunning() const;
    bool isReady() const { return endpointSnapshot().ready; }
    QString scriptName() const { return metadata_.name; }
    QString scriptVersion() const { return metadata_.version; }
    QString scriptAuthor() const { return metadata_.author; }
    QString supportedSourcesSummary() const;
    QString statusText() const;
    QString lastError() const { return lastError_; }

signals:
    void statusChanged();

private:
    QString ensureRunnerExtracted() const;
    void readRunnerOutput();
    void stopProcess();
    void fail(const QString& error);

    AppSettings* settings_;
    QString cacheDir_;
    bool lifecycleActive_ = false;
    QProcess* process_ = nullptr;
    QTimer startupTimer_;
    ManagedProcessGroup processGroup_;
    LxScriptMetadata metadata_;
    QString lastError_;
    QString token_;
    QByteArray stdoutBuffer_;
    mutable std::mutex endpointMutex_;
    EndpointSnapshot endpoint_;
};

} // namespace virela
