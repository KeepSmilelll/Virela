#include "online/LxSourceBridge.h"
#include "core/AppSettings.h"
#include "online/LocalBackendManager.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QResource>
#include <QSaveFile>

// Referencing the resource explicitly pulls its object file out of virela_core.
static void initLxRunnerResource() {
    Q_INIT_RESOURCE(virela_lx_runner);
}

namespace virela {

LxSourceBridge::LxSourceBridge(AppSettings* settings, const QString& cacheDir, QObject* parent)
    : QObject(parent), settings_(settings), cacheDir_(cacheDir) {
    startupTimer_.setSingleShot(true);
    connect(&startupTimer_, &QTimer::timeout, this, [this] {
        fail(tr("LX script worker did not start in time"));
    });
    if (settings_) {
        connect(settings_, &AppSettings::onlineLxScriptChanged, this, &LxSourceBridge::reload);
    }
}

LxSourceBridge::~LxSourceBridge() {
    stopProcess();
}

LxSourceBridge::LxScriptMetadata LxSourceBridge::parseScriptMetadata(const QString& filePath) {
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return {};

    static const QRegularExpression field(QStringLiteral(
        R"(^\s*(?:/\*+|//|\*)\s*@(name|description|version|author|homepage)[ \t]+(.*?)(?:\s*\*/)?\s*$)"));
    QHash<QString, QString> fields;
    while (!file.atEnd() && fields.size() < 5) {
        const auto match = field.match(QString::fromUtf8(file.readLine()));
        if (match.hasMatch() && !fields.contains(match.captured(1))) {
            fields.insert(match.captured(1), match.captured(2).trimmed());
        }
    }
    return {fields.value(QStringLiteral("name")), fields.value(QStringLiteral("description")),
            fields.value(QStringLiteral("version")), fields.value(QStringLiteral("author")),
            fields.value(QStringLiteral("homepage"))};
}

LxSourceBridge::EndpointSnapshot LxSourceBridge::endpointSnapshot() const {
    std::lock_guard<std::mutex> lock(endpointMutex_);
    return endpoint_;
}

QString LxSourceBridge::ensureRunnerExtracted() const {
    static const bool initialized = [] {
        initLxRunnerResource();
        return true;
    }();
    Q_UNUSED(initialized);
    QFile resource(QStringLiteral(":/resources/lx_source_runner.mjs"));
    if (!resource.open(QIODevice::ReadOnly) || !QDir().mkpath(cacheDir_)) return {};
    const QByteArray bytes = resource.readAll();
    const QString path = QDir(cacheDir_).absoluteFilePath(QStringLiteral("lx_source_runner.mjs"));
    QFile existing(path);
    if (existing.open(QIODevice::ReadOnly) && existing.readAll() == bytes) return path;
    existing.close();
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) return {};
    return path;
}

void LxSourceBridge::setLifecycleActive(bool active) {
    lifecycleActive_ = active;
    if (!active) stop();
}

void LxSourceBridge::startIfConfigured() {
    if (!lifecycleActive_ || !settings_ || process_) return;
    const QString path = settings_->onlineLxScriptPath();
    metadata_ = {};
    lastError_.clear();
    if (path.isEmpty()) {
        emit statusChanged();
        return;
    }
    const QFileInfo script(path);
    if (!script.isFile()) {
        fail(tr("LX script file was not found"));
        return;
    }
    metadata_ = parseScriptMetadata(path);
    if (metadata_.name.isEmpty()) metadata_.name = script.completeBaseName();
    const QString node = LocalBackendManager::findNodeExecutable();
    if (node.isEmpty()) {
        fail(tr("Node.js 18 or later is required to run LX scripts"));
        return;
    }
    const QString runner = ensureRunnerExtracted();
    if (runner.isEmpty()) {
        fail(tr("Could not extract the LX script runner"));
        return;
    }
    token_ = QString::number(QRandomGenerator::system()->generate64(), 16)
        + QString::number(QRandomGenerator::system()->generate64(), 16);
    auto* process = new QProcess(this);
    process_ = process;
    auto env = QProcessEnvironment::systemEnvironment();
    // Install the VM import rejection hook without inheriting arbitrary Node preload options.
    env.insert(QStringLiteral("NODE_OPTIONS"), QStringLiteral("--experimental-vm-modules"));
    env.insert(QStringLiteral("VIRELA_LX_TOKEN"), token_);
    process->setProcessEnvironment(env);
    ManagedProcessGroup::configure(*process);
    connect(process, &QProcess::started, this, [this, process] {
        processGroup_.assign(process->processId());
        emit statusChanged();
    });
    connect(process, &QProcess::readyReadStandardOutput, this, &LxSourceBridge::readRunnerOutput);
    connect(process, &QProcess::readyReadStandardError, process, [process] {
        process->readAllStandardError();
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) fail(process->errorString());
    });
    connect(process, &QProcess::finished, this, [this] {
        fail(tr("LX script worker exited"));
    });
    startupTimer_.start(8500);
    process->start(node, {QStringLiteral("--max-old-space-size=64"), runner, script.absoluteFilePath()});
    emit statusChanged();
}

void LxSourceBridge::readRunnerOutput() {
    stdoutBuffer_ += process_->readAllStandardOutput();
    const qsizetype end = stdoutBuffer_.indexOf('\n');
    if (end < 0) return;
    const QByteArray line = stdoutBuffer_.left(end).trimmed();
    stdoutBuffer_.remove(0, end + 1);
    const auto payload = QJsonDocument::fromJson(line.mid(line.indexOf(' ') + 1)).object();
    if (line.startsWith("VIRELA_LX_ERROR ")) {
        const QString code = payload.value(QStringLiteral("code")).toString();
        QString error = payload.value(QStringLiteral("error")).toString();
        if (code == QStringLiteral("node-version")) error = tr("Node.js 18 or later is required to run LX scripts");
        else if (code == QStringLiteral("missing-token")) error = tr("LX script worker token is missing");
        else if (code == QStringLiteral("not-initialized")) error = tr("LX script did not announce initialization");
        else if (code == QStringLiteral("no-handler")) error = tr("LX script did not register a request handler");
        if (error.isEmpty()) error = tr("LX script initialization failed");
        fail(error);
        return;
    }
    const int port = payload.value(QStringLiteral("port")).toInt();
    if (!line.startsWith("VIRELA_LX_READY ") || port <= 0 || port > 65535) {
        fail(tr("Invalid LX script worker response"));
        return;
    }

    EndpointSnapshot snapshot;
    snapshot.ready = true;
    snapshot.baseUrl = QStringLiteral("http://127.0.0.1:%1").arg(port);
    snapshot.token = token_;
    const auto sources = payload.value(QStringLiteral("sources")).toObject();
    for (auto it = sources.constBegin(); it != sources.constEnd(); ++it) {
        const auto source = it.value().toObject();
        const auto actions = source.value(QStringLiteral("actions")).toArray();
        QStringList qualities;
        if (actions.isEmpty() || actions.contains(QStringLiteral("musicUrl"))) {
            const auto values = source.value(QStringLiteral("qualitys")).toArray();
            for (const auto& value : values) {
                if (value.isString()) qualities.append(value.toString());
            }
            snapshot.sourceQualities.insert(it.key(), qualities);
        }
    }
    startupTimer_.stop();
    {
        std::lock_guard<std::mutex> lock(endpointMutex_);
        endpoint_ = std::move(snapshot);
    }
    emit statusChanged();
}

bool LxSourceBridge::isRunning() const {
    return process_ && process_->state() == QProcess::Running;
}

QString LxSourceBridge::supportedSourcesSummary() const {
    auto sources = endpointSnapshot().sourceQualities.keys();
    sources.sort();
    return sources.join(QStringLiteral(", "));
}

QString LxSourceBridge::statusText() const {
    if (!lastError_.isEmpty()) return tr("LX script error (%1)").arg(lastError_);
    if (isReady()) return tr("LX script ready");
    if (process_) return tr("Starting LX script…");
    if (settings_ && !settings_->onlineLxScriptPath().isEmpty()) return tr("LX script stopped");
    return tr("No LX script selected");
}

void LxSourceBridge::reload() {
    stop();
    startIfConfigured();
}

void LxSourceBridge::stopProcess() {
    startupTimer_.stop();
    {
        std::lock_guard<std::mutex> lock(endpointMutex_);
        endpoint_ = {};
    }
    token_.clear();
    stdoutBuffer_.clear();
    if (!process_) return;
    auto* process = process_;
    process_ = nullptr;
    process->disconnect(this);
    ManagedProcessGroup::requestStop(*process);
    ManagedProcessGroup::finishStop(*process, 350);
    processGroup_.close();
    process->deleteLater();
}

void LxSourceBridge::stop() {
    stopProcess();
    lastError_.clear();
    emit statusChanged();
}

void LxSourceBridge::fail(const QString& error) {
    stopProcess();
    lastError_ = error;
    emit statusChanged();
}

} // namespace virela
