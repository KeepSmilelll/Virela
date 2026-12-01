#include "audio/FFmpegDecoder.h"
#include "audio/IAudioOutput.h"
#include "audio/PlaybackEngine.h"
#include "core/AppSettings.h"
#include "core/PlaybackController.h"
#include "core/ThemeManager.h"
#include "core/WindowLayout.h"
#include "library/CoverArtProvider.h"
#include "library/LibraryDatabase.h"
#include "library/LibraryScanner.h"
#include "lyrics/LyricsController.h"
#include "lyrics/LyricsParser.h"
#include "models/LibraryModels.h"
#include "online/AudioMetadataWriter.h"
#include "online/LocalBackendManager.h"
#include "online/LxSourceBridge.h"
#include "online/OnlineMusicController.h"
#include "online/OnlineMusicService.h"
#include "online/StreamCacheManager.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QMutexLocker>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QProcess>
#include <QRegularExpression>
#include <QSemaphore>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QtTest/QtTest>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <memory>
#include <vector>

using namespace virela;

namespace {

class MockAudioOutput final : public IAudioOutput {
public:
    QVector<AudioDeviceInfo> enumerateDevices() const override {
        return {{QStringLiteral("mock-0"), QStringLiteral("Mock DAC"), true}};
    }

    bool open(const OutputConfig& config,
              int requestedSampleRate,
              int requestedChannels,
              AudioRenderCallback callback,
              ActiveOutputStatus* statusOut) override {
        cb_ = std::move(callback);
        status_.sampleRate = requestedSampleRate > 0 ? requestedSampleRate : 48000;
        status_.channels = requestedChannels > 0 ? requestedChannels : 2;
        status_.hardwareFormat = QStringLiteral("32-bit Float");
        status_.exclusiveActive = (config.mode == OutputMode::WasapiExclusive);
        status_.bitPerfectActive = status_.exclusiveActive && config.bitPerfectBypass;
        status_.deviceName = QStringLiteral("Mock DAC");
        open_ = true;
        if (statusOut) *statusOut = status_;
        return true;
    }

    bool start() override { started_ = open_; return started_; }
    void stop() override { started_ = false; }
    void close() override { started_ = false; open_ = false; cb_ = nullptr; }
    bool isOpen() const override { return open_; }
    bool isStarted() const override { return started_; }
    ActiveOutputStatus activeStatus() const override { return status_; }

    void pull(float* out, uint32_t frames) {
        if (cb_) cb_(out, frames, static_cast<uint32_t>(status_.channels));
    }

private:
    AudioRenderCallback cb_;
    ActiveOutputStatus status_;
    bool open_ = false;
    bool started_ = false;
};

struct HttpReq {
    QString method;
    QString rawTarget;
    QString path;
    QUrlQuery query;
    QHash<QString, QString> headers;
    QByteArray body;
};

struct HttpResp {
    int status = 200;
    QByteArray reason = "OK";
    QByteArray contentType = "application/json; charset=utf-8";
    QByteArray body;
    QList<std::pair<QByteArray, QByteArray>> extraHeaders;
    bool stallIndefinitely = false;
};

class LoopbackHttpServer final {
public:
    using HandlerFn = std::function<HttpResp(const HttpReq&)>;

    explicit LoopbackHttpServer(HandlerFn handler)
        : handler_(std::move(handler)) {}

    ~LoopbackHttpServer() {
        stop();
    }

    LoopbackHttpServer(const LoopbackHttpServer&) = delete;
    LoopbackHttpServer& operator=(const LoopbackHttpServer&) = delete;

    bool listen() {
        if (thread_.isRunning()) {
            return port_ != 0;
        }
        worker_ = new Worker(this);
        worker_->moveToThread(&thread_);
        thread_.start();

        bool ok = false;
        quint16 boundPort = 0;
        QMetaObject::invokeMethod(worker_, [this, &ok, &boundPort]() {
            worker_->server = std::make_unique<QTcpServer>();
            QObject::connect(worker_->server.get(), &QTcpServer::newConnection, worker_, [this]() {
                while (worker_->server) {
                    QTcpSocket* sock = worker_->server->nextPendingConnection();
                    if (!sock) break;
                    handleSocket(sock);
                }
            });
            ok = worker_->server->listen(QHostAddress::LocalHost, 0);
            if (ok) {
                boundPort = worker_->server->serverPort();
            }
        }, Qt::BlockingQueuedConnection);
        port_ = boundPort;
        return ok;
    }

    void stop() {
        if (thread_.isRunning() && worker_) {
            QMetaObject::invokeMethod(worker_, [this]() {
                for (const QPointer<QTcpSocket>& sock : std::as_const(worker_->openSockets)) {
                    if (sock) {
                        sock->disconnect();
                        sock->abort();
                    }
                }
                worker_->openSockets.clear();
                if (worker_->server) {
                    worker_->server->close();
                    worker_->server.reset();
                }
            }, Qt::BlockingQueuedConnection);
            thread_.quit();
            thread_.wait();
        }
        delete worker_;
        worker_ = nullptr;
        port_ = 0;
    }

    QString baseUrl() const {
        return QStringLiteral("http://127.0.0.1:%1").arg(port_);
    }

    int requestCount(const QString& pathPrefix) const {
        QMutexLocker locker(&reqMutex_);
        int total = 0;
        for (const auto& r : requests_) {
            if (r.path.startsWith(pathPrefix)) ++total;
        }
        return total;
    }

    QVector<HttpReq> requests() const {
        QMutexLocker locker(&reqMutex_);
        return requests_;
    }

private:
    class Worker final : public QObject {
    public:
        explicit Worker(LoopbackHttpServer* owner) : owner_(owner) {}
        LoopbackHttpServer* owner_ = nullptr;
        std::unique_ptr<QTcpServer> server;
        QVector<QPointer<QTcpSocket>> openSockets;
    };

    void handleSocket(QTcpSocket* sock) {
        worker_->openSockets.append(sock);
        auto buf = std::make_shared<QByteArray>();
        QObject::connect(sock, &QTcpSocket::disconnected, sock, &QObject::deleteLater);
        QObject::connect(sock, &QTcpSocket::readyRead, worker_, [this, sock, buf]() {
            buf->append(sock->readAll());
            const int hdrEnd = buf->indexOf("\r\n\r\n");
            if (hdrEnd < 0) return;

            const QList<QByteArray> lines = buf->left(hdrEnd).split('\n');
            if (lines.isEmpty()) {
                sock->disconnectFromHost();
                return;
            }
            const QList<QByteArray> reqLine = lines.first().trimmed().split(' ');
            HttpReq req;
            if (reqLine.size() >= 2) {
                req.method = QString::fromLatin1(reqLine[0]);
                req.rawTarget = QString::fromUtf8(reqLine[1]);
                const QUrl u(QStringLiteral("http://localhost") + req.rawTarget);
                req.path = u.path();
                req.query = QUrlQuery(u);
            }
            for (int i = 1; i < lines.size(); ++i) {
                const QByteArray line = lines[i].trimmed();
                const int colon = line.indexOf(':');
                if (colon > 0) {
                    req.headers.insert(
                        QString::fromLatin1(line.left(colon)).trimmed().toLower(),
                        QString::fromUtf8(line.mid(colon + 1)).trimmed());
                }
            }
            const qsizetype length = req.headers.value(QStringLiteral("content-length")).toLongLong();
            if (buf->size() < hdrEnd + 4 + length) return;
            req.body = buf->mid(hdrEnd + 4, length);
            {
                QMutexLocker locker(&reqMutex_);
                requests_.push_back(req);
            }
            buf->clear();

            const HttpResp resp = handler_ ? handler_(req) : HttpResp{};
            if (resp.stallIndefinitely) {
                // Keep socket open without sending headers/body to simulate network hang
                return;
            }

            QByteArray raw;
            raw += "HTTP/1.1 " + QByteArray::number(resp.status) + " " + resp.reason + "\r\n";
            if (!resp.contentType.isEmpty()) {
                raw += "Content-Type: " + resp.contentType + "\r\n";
            }
            for (const auto& h : resp.extraHeaders) {
                raw += h.first + ": " + h.second + "\r\n";
            }
            raw += "Content-Length: " + QByteArray::number(resp.body.size()) + "\r\n";
            raw += "Connection: close\r\n\r\n";
            raw += resp.body;
            sock->write(raw);
            sock->flush();
            sock->disconnectFromHost();
        });
    }

    QThread thread_;
    Worker* worker_ = nullptr;
    quint16 port_ = 0;
    HandlerFn handler_;
    mutable QMutex reqMutex_;
    QVector<HttpReq> requests_;
};

bool writeSyntheticWav(const QString& wavPath, int freqHz, int sampleRate, double durationSec) {
    const uint32_t channels = 2;
    const uint32_t totalFrames = static_cast<uint32_t>(std::llround(sampleRate * durationSec));
    const uint32_t dataBytes = totalFrames * channels * sizeof(int16_t);
    const uint32_t riffSize = 36 + dataBytes;

    QFile f(wavPath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;

    auto writeU32 = [&](uint32_t v) {
        char b[4] = {char(v & 0xFF), char((v >> 8) & 0xFF), char((v >> 16) & 0xFF), char((v >> 24) & 0xFF)};
        f.write(b, 4);
    };
    auto writeU16 = [&](uint16_t v) {
        char b[2] = {char(v & 0xFF), char((v >> 8) & 0xFF)};
        f.write(b, 2);
    };

    f.write("RIFF", 4);
    writeU32(riffSize);
    f.write("WAVE", 4);
    f.write("fmt ", 4);
    writeU32(16);
    writeU16(1);
    writeU16(channels);
    writeU32(static_cast<uint32_t>(sampleRate));
    writeU32(static_cast<uint32_t>(sampleRate) * channels * 2);
    writeU16(channels * 2);
    writeU16(16);
    f.write("data", 4);
    writeU32(dataBytes);

    std::vector<int16_t> samples(totalFrames * channels);
    constexpr double kTwoPi = 6.28318530717958647692;
    for (uint32_t i = 0; i < totalFrames; ++i) {
        const double s = 0.45 * std::sin(kTwoPi * freqHz * static_cast<double>(i) / static_cast<double>(sampleRate));
        const int16_t pcm = static_cast<int16_t>(std::lround(s * 32767.0));
        samples[i * 2 + 0] = pcm;
        samples[i * 2 + 1] = pcm;
    }
    return f.write(reinterpret_cast<const char*>(samples.data()), dataBytes) == static_cast<qint64>(dataBytes);
}

QString resolveFfmpegExecutable() {
#ifdef VIRELA_FFMPEG_EXECUTABLE
    const QString compiled = QStringLiteral(VIRELA_FFMPEG_EXECUTABLE);
    if (QFileInfo::exists(compiled)) return compiled;
#endif
    const QString envRoot = qEnvironmentVariable("FFMPEG_ROOT");
    if (!envRoot.isEmpty()) {
#ifdef _WIN32
        const QString candidate = QDir(envRoot).filePath(QStringLiteral("bin/ffmpeg.exe"));
#else
        const QString candidate = QDir(envRoot).filePath(QStringLiteral("bin/ffmpeg"));
#endif
        if (QFileInfo::exists(candidate)) return candidate;
    }
    return QStringLiteral("ffmpeg");
}

bool generateSyntheticAudio(const QString& outPath,
                            int freqHz,
                            int sampleRate,
                            double durationSec,
                            const QStringList& extraArgs) {
    const QString tmpWav = outPath + QStringLiteral(".src.wav");
    if (!writeSyntheticWav(tmpWav, freqHz, sampleRate, durationSec)) return false;

    QProcess proc;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    const QString ffmpegExe = resolveFfmpegExecutable();
#ifdef _WIN32
    QString binDir;
#ifdef VIRELA_FFMPEG_BIN_DIR
    binDir = QStringLiteral(VIRELA_FFMPEG_BIN_DIR);
#endif
    if (binDir.isEmpty()) binDir = QFileInfo(ffmpegExe).absolutePath();
    if (!binDir.isEmpty()) {
        env.insert(QStringLiteral("PATH"),
                   QDir::toNativeSeparators(binDir) + QLatin1Char(';') + env.value(QStringLiteral("PATH")));
    }
#endif
    proc.setProcessEnvironment(env);

    QStringList args = {
        QStringLiteral("-y"), QStringLiteral("-hide_banner"), QStringLiteral("-loglevel"), QStringLiteral("error"),
        QStringLiteral("-i"), tmpWav
    };
    args.append(extraArgs);
    args.append(outPath);

    proc.start(ffmpegExe, args);
    const bool ok = proc.waitForFinished(15000) && proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0;
    QFile::remove(tmpWav);
    return ok;
}

bool writeCacheIndex(const QDir& dir, int version, const QStringList& fileNames) {
    QJsonArray entries;
    for (const QString& name : fileNames) {
        const QFileInfo file(dir, name);
        entries.append(QJsonObject{
            {QStringLiteral("key"), file.completeBaseName()},
            {QStringLiteral("fileName"), name},
            {QStringLiteral("ext"), file.suffix()},
            {QStringLiteral("sizeBytes"), file.size()},
            {QStringLiteral("lastAccessMs"), 0}
        });
    }
    const QByteArray json = QJsonDocument(QJsonObject{
        {QStringLiteral("version"), version},
        {QStringLiteral("entries"), entries}
    }).toJson();
    QFile index(dir.filePath(QStringLiteral("index.json")));
    return index.open(QIODevice::WriteOnly) && index.write(json) == json.size();
}

QByteArray makeSolidJpeg(const QColor& col, int size = 128) {
    QImage img(size, size, QImage::Format_RGB32);
    img.fill(col);
    QByteArray out;
    QBuffer buf(&out);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "JPG", 88);
    return out;
}

HttpResp serveRangeBytes(const HttpReq& req, const QByteArray& payload, const QByteArray& mime) {
    HttpResp r;
    r.contentType = mime;
    r.extraHeaders.append(std::make_pair(QByteArray("Accept-Ranges"), QByteArray("bytes")));
    const QString rangeHdr = req.headers.value(QStringLiteral("range"));
    if (!rangeHdr.isEmpty() && rangeHdr.startsWith(QStringLiteral("bytes="))) {
        const QString spec = rangeHdr.mid(6);
        const QStringList parts = spec.split(QLatin1Char('-'));
        const qint64 total = payload.size();
        qint64 start = parts[0].isEmpty() ? 0 : parts[0].toLongLong();
        qint64 end = (parts.size() > 1 && !parts[1].isEmpty()) ? parts[1].toLongLong() : (total - 1);
        start = std::clamp<qint64>(start, 0, total - 1);
        end = std::clamp<qint64>(end, start, total - 1);
        r.status = 206;
        r.reason = "Partial Content";
        r.extraHeaders.append(std::make_pair(
            QByteArray("Content-Range"),
            QStringLiteral("bytes %1-%2/%3").arg(start).arg(end).arg(total).toLatin1()));
        r.body = payload.mid(static_cast<qsizetype>(start), static_cast<qsizetype>(end - start + 1));
        return r;
    }
    r.status = 200;
    r.body = payload;
    return r;
}

} // namespace

class TestOnlineMusic : public QObject {
    Q_OBJECT

private slots:
    void testInitialWindowGeometryFor1080pAnd1440pScales() {
        const auto verify = [](const QRect& work, const QSize& expectedSize,
                               const QSize& expectedMinimum = QSize(840, 560)) {
            const auto initial = computeInitialWindowGeometry(work);
            QCOMPARE(initial.geometry.size(), expectedSize);
            QCOMPARE(initial.minimumSize, expectedMinimum);
            QVERIFY(work.contains(initial.geometry));
            QVERIFY(initial.geometry.left() > work.left());
            QVERIFY(initial.geometry.top() > work.top());
            QVERIFY(initial.geometry.right() < work.right());
            QVERIFY(initial.geometry.bottom() < work.bottom());
            QCOMPARE(initial.geometry.x(), work.x() + (work.width() - expectedSize.width()) / 2);
            QCOMPARE(initial.geometry.y(), work.y() + (work.height() - expectedSize.height()) / 2);
        };

        verify(QRect(0, 0, 1920, 1032), QSize(1440, 867));
        verify(QRect(0, 0, 1536, 816), QSize(1180, 685));
        verify(QRect(0, 0, 1280, 672), QSize(1180, 628));
        verify(QRect(0, 0, 2560, 1392), QSize(1560, 940));
        verify(QRect(0, 0, 2048, 1104), QSize(1536, 927));
        verify(QRect(0, 0, 1707, 912), QSize(1280, 766));
        verify(QRect(1920, 0, 1536, 816), QSize(1180, 685));
        verify(QRect(0, 0, 800, 520), QSize(768, 484), QSize(768, 484));
        QCOMPARE(computeInitialWindowGeometry(QRect()).geometry,
                 computeInitialWindowGeometry(QRect(0, 0, 1280, 720)).geometry);
    }

    void settingsDefaultsAndPersistence() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString cfgPath = dir.filePath(QStringLiteral("settings.json"));
        const QDir executableDir(QCoreApplication::applicationDirPath());
        const QString defaultNetease = executableDir.filePath(QStringLiteral("NeteaseCloudMusicApi"));
        const QString defaultMeting = executableDir.filePath(QStringLiteral("MetingApi"));
        const QString availableNetease = QFileInfo(defaultNetease).isDir() ? defaultNetease : QString();
        const QString availableMeting = QFileInfo(defaultMeting).isDir() ? defaultMeting : QString();

        {
            AppSettings s(cfgPath);
            QCOMPARE(s.backdropMode(), QStringLiteral("ambient"));
            // Zero hardcoded public third-party URLs
            QVERIFY(s.onlineNeteaseApiUrl().isEmpty());
            QVERIFY(s.onlineMetingApiUrl().isEmpty());
            QVERIFY(s.onlineLxApiUrl().isEmpty());
            QVERIFY(s.onlineLxApiKey().isEmpty());
            QVERIFY(s.onlineLxScriptPath().isEmpty());
            QCOMPARE(s.onlineDirectUrlPriority(), QStringLiteral("netease"));
            QVERIFY(s.onlineAutoFallback());
            QVERIFY(s.onlineUnblockTrialFallback());
            QCOMPARE(s.onlineAudioQuality(), QStringLiteral("lossless"));
            QVERIFY(s.onlineCookie().isEmpty());
            QCOMPARE(s.onlineCacheMaxMb(), 1024);
            QVERIFY(!s.onlineDownloadDir().isEmpty());
            QVERIFY(!s.onlineAutoStartLocalServices());
            QCOMPARE(s.onlineNeteaseServiceDir(), availableNetease);
            QCOMPARE(s.onlineMetingServiceDir(), availableMeting);

            s.setBackdropMode(QStringLiteral("solid"));
            s.setOnlineNeteaseApiUrl(QStringLiteral("http://127.0.0.1:3000///"));
            s.setOnlineMetingApiUrl(QStringLiteral("http://127.0.0.1:3001/api"));
            QSignalSpy lxScriptChanged(&s, &AppSettings::onlineLxScriptChanged);
            s.setOnlineLxApiUrl(QStringLiteral(" http://127.0.0.1:9763/url/// "));
            QCOMPARE(s.onlineLxApiUrl(), QStringLiteral("http://127.0.0.1:9763/url"));
            s.setOnlineLxApiUrl(QStringLiteral(" http://127.0.0.1:9763/{id}/ "));
            s.setOnlineLxApiKey(QStringLiteral(" local-request-key "));
            QCOMPARE(lxScriptChanged.count(), 0);
            s.setOnlineLxScriptPath(dir.filePath(QStringLiteral("source.js")));
            s.setOnlineLxScriptPath(dir.filePath(QStringLiteral("source.js")));
            QCOMPARE(lxScriptChanged.count(), 1);
            s.setOnlineDirectUrlPriority(QStringLiteral("lx"));
            s.setOnlineAutoFallback(false);
            s.setOnlineUnblockTrialFallback(false);
            QVERIFY(s.onlineAutoFallback());
            QVERIFY(s.onlineUnblockTrialFallback());
            s.setOnlineAudioQuality(QStringLiteral("hires"));
            s.setOnlineCookie(QStringLiteral("MUSIC_U=abc123"));
            s.setOnlineCacheMaxMb(2048);
            s.setOnlineDownloadDir(dir.filePath(QStringLiteral("dl")));
            s.setOnlineAutoStartLocalServices(true);
            s.setOnlineNeteaseServiceDir(dir.filePath(QStringLiteral("ncm")));
            s.setOnlineMetingServiceDir(dir.filePath(QStringLiteral("met")));
        }

        AppSettings reloaded(cfgPath);
        QCOMPARE(reloaded.backdropMode(), QStringLiteral("solid"));
        QVERIFY(reloaded.onlineAutoFallback());
        QVERIFY(reloaded.onlineUnblockTrialFallback());
        QCOMPARE(reloaded.onlineNeteaseApiUrl(), QStringLiteral("http://127.0.0.1:3000"));
        QCOMPARE(reloaded.onlineMetingApiUrl(), QStringLiteral("http://127.0.0.1:3001/api"));
        QCOMPARE(reloaded.onlineLxApiUrl(), QStringLiteral("http://127.0.0.1:9763/{id}/"));
        QCOMPARE(reloaded.onlineLxApiKey(), QStringLiteral("local-request-key"));
        QCOMPARE(reloaded.onlineLxScriptPath(), dir.filePath(QStringLiteral("source.js")));
        QCOMPARE(reloaded.onlineDirectUrlPriority(), QStringLiteral("lx"));
        QCOMPARE(reloaded.onlineAudioQuality(), QStringLiteral("hires"));
        QCOMPARE(reloaded.onlineCookie(), QStringLiteral("MUSIC_U=abc123"));
        QCOMPARE(reloaded.onlineCacheMaxMb(), 2048);
        QCOMPARE(reloaded.onlineDownloadDir(), QDir::cleanPath(dir.filePath(QStringLiteral("dl"))));
        QVERIFY(reloaded.onlineAutoStartLocalServices());
        QCOMPARE(reloaded.onlineNeteaseServiceDir(), QDir::cleanPath(dir.filePath(QStringLiteral("ncm"))));
        QCOMPARE(reloaded.onlineMetingServiceDir(), QDir::cleanPath(dir.filePath(QStringLiteral("met"))));

        reloaded.setOnlineNeteaseServiceDir(defaultNetease);
        reloaded.setOnlineMetingServiceDir(defaultMeting);
        QFile portableConfig(cfgPath);
        QVERIFY(portableConfig.open(QIODevice::ReadOnly));
        const auto portableValues = QJsonDocument::fromJson(portableConfig.readAll()).object();
        QCOMPARE(portableValues.value(QStringLiteral("onlineNeteaseServiceDir")).toString(), QString());
        QCOMPARE(portableValues.value(QStringLiteral("onlineMetingServiceDir")).toString(), QString());
        QCOMPARE(reloaded.onlineNeteaseServiceDir(), availableNetease);
        QCOMPARE(reloaded.onlineMetingServiceDir(), availableMeting);

        QFile config(cfgPath);
        QVERIFY(config.open(QIODevice::ReadOnly));
        QJsonObject legacyConfig = QJsonDocument::fromJson(config.readAll()).object();
        config.close();
        legacyConfig.insert(QStringLiteral("onlineAutoFallback"), false);
        legacyConfig.insert(QStringLiteral("onlineUnblockTrialFallback"), false);

        const QStringList legacyModes = {QStringLiteral("frosted"), QStringLiteral("mica"),
                                         QStringLiteral("acrylic"), QStringLiteral("mica_alt")};
        for (const auto& mode : legacyModes) {
            legacyConfig.insert(QStringLiteral("backdropMode"), mode);
            QVERIFY(config.open(QIODevice::WriteOnly | QIODevice::Truncate));
            const QByteArray legacyJson = QJsonDocument(legacyConfig).toJson();
            QCOMPARE(config.write(legacyJson), legacyJson.size());
            config.close();

            AppSettings legacy(cfgPath);
            QCOMPARE(legacy.backdropMode(), QStringLiteral("ambient"));
            QVERIFY(legacy.onlineAutoFallback());
            QVERIFY(legacy.onlineUnblockTrialFallback());
        }
    }

    void lxSourceHttpProtocolAndFallback();
    void lxSourceJsScriptBridgeEndToEnd();
    void qqDirectSearchDetailAndAggregateMerge();

    void searchCanLeavePlaylistDetailAndClearResults() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        LoopbackHttpServer server([](const HttpReq& req) {
            HttpResp resp;
            if (req.path == QStringLiteral("/playlist/detail")) {
                resp.body = R"({"code":200,"playlist":{"id":31,"name":"Test Playlist","tracks":[]}})";
            } else if (req.path == QStringLiteral("/cloudsearch")) {
                resp.body = R"({"code":200,"result":{"songs":[{"id":101,"name":"Test Song","dt":269000}]}})";
            }
            return resp;
        });
        QVERIFY(server.listen());
        AppSettings settings(dir.filePath(QStringLiteral("settings.json")));
        settings.setOnlineNeteaseApiUrl(server.baseUrl());
        OnlineMusicService service(&settings, nullptr);
        service.setQqApiBaseUrlForTesting(server.baseUrl());
        OnlineMusicController controller(&service, nullptr, &settings, nullptr, nullptr, nullptr, nullptr);

        controller.search(QStringLiteral("Test"), QStringLiteral("songs"));
        QTRY_COMPARE(controller.songsModel()->property("count").toInt(), 1);

        controller.search(QStringLiteral("https://music.163.com/#/playlist?id=31"), QStringLiteral("songs"));
        QVERIFY(controller.inDetail());
        QCOMPARE(controller.searchQuery(), QStringLiteral("Test"));

        controller.search(QStringLiteral("Next"), QStringLiteral("songs"));
        QVERIFY(!controller.inDetail());
        QCOMPARE(controller.searchQuery(), QStringLiteral("Next"));
        QCOMPARE(controller.songsModel()->property("count").toInt(), 0);
        QTRY_COMPARE(controller.songsModel()->property("count").toInt(), 1);

        controller.search(QString(), QStringLiteral("songs"));
        QVERIFY(controller.searchQuery().isEmpty());
        QVERIFY(!controller.isBusy());
        QCOMPARE(controller.songsModel()->property("count").toInt(), 0);
    }

    void playlistInputExtraction() {
        QCOMPARE(OnlineMusicService::extractPlaylistId(QStringLiteral("3778678")), QStringLiteral("3778678"));
        QCOMPARE(OnlineMusicService::extractPlaylistId(QStringLiteral("https://music.163.com/#/playlist?id=24381616")),
                 QStringLiteral("24381616"));
        QCOMPARE(OnlineMusicService::extractPlaylistId(QStringLiteral("https://music.163.com/playlist?id=99887766&userid=1")),
                 QStringLiteral("99887766"));
        QCOMPARE(OnlineMusicService::extractPlaylistId(QStringLiteral("https://y.music.163.com/m/playlist?id=55667788")),
                 QStringLiteral("55667788"));
        QCOMPARE(OnlineMusicService::extractPlaylistId(QStringLiteral("https://music.163.com/playlist/11223344/")),
                 QStringLiteral("11223344"));
        QCOMPARE(OnlineMusicService::extractPlaylistId(QStringLiteral("分享歌单 https://music.163.com/#/playlist?id=77665544 来自网易云")),
                 QStringLiteral("77665544"));
        QVERIFY(OnlineMusicService::extractPlaylistId(QStringLiteral("not a playlist")).isEmpty());

        QCOMPARE(
            OnlineMusicService::sizedCoverUrl(QStringLiteral("http://p4.music.126.net/abc/123.jpg"), 120),
            QStringLiteral("http://p4.music.126.net/abc/123.jpg?param=120y120"));
        QCOMPARE(
            OnlineMusicService::sizedCoverUrl(QStringLiteral("http://p4.music.126.net/abc/123.jpg?param=50y50"), 120),
            QStringLiteral("http://p4.music.126.net/abc/123.jpg?param=50y50"));
        QCOMPARE(
            OnlineMusicService::sizedCoverUrl(QStringLiteral("image://cover/abcd?size=96"), 120),
            QStringLiteral("image://cover/abcd?size=96"));
        QCOMPARE(
            OnlineMusicService::sizedCoverUrl(QStringLiteral("https://example.com/cover.jpg"), 120),
            QStringLiteral("https://example.com/cover.jpg"));
    }

    void neteaseAndMetingApisAndFallback() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        std::atomic<bool> neteaseShouldFailUrl{false};
        std::atomic<bool> neteaseShouldMatchUrl{false};
        QMutex cookieMutex;
        QString observedCookie;

        LoopbackHttpServer neteaseSrv([&](const HttpReq& req) -> HttpResp {
            {
                QMutexLocker locker(&cookieMutex);
                observedCookie = req.headers.value(QStringLiteral("cookie"));
            }
            HttpResp resp;
            if (req.path == QStringLiteral("/search/hot")) {
                resp.body = R"({"code":200,"result":{"hots":[]}})";
            } else if (req.path == QStringLiteral("/cloudsearch")) {
                const QString type = req.query.queryItemValue(QStringLiteral("type"));
                if (type == QStringLiteral("1")) {
                    resp.body = R"({"code":200,"result":{"songs":[{"id":101,"name":"晴天","dt":269000,"ar":[{"id":11,"name":"周杰伦"}],"al":{"id":21,"name":"叶惠美","picUrl":"http://127.0.0.1/c.jpg"},"hr":{"br":999000}}]}})";
                } else if (type == QStringLiteral("10")) {
                    resp.body = R"({"code":200,"result":{"albums":[{"id":21,"name":"叶惠美","size":11,"publishTime":1059609600000,"artist":{"id":11,"name":"周杰伦"},"picUrl":"https://example.test/album.jpg","blurPicUrl":"https://example.test/album-fallback.jpg"}]}})";
                } else if (type == QStringLiteral("100")) {
                    resp.body = R"({"code":200,"result":{"artists":[{"id":11,"name":"周杰伦","albumSize":15,"musicSize":200,"picUrl":"https://example.test/artist.jpg","img1v1Url":"https://example.test/artist-fallback.jpg"}]}})";
                } else if (type == QStringLiteral("1000")) {
                    resp.body = R"({"code":200,"result":{"playlists":[{"id":31,"name":"深夜无损","trackCount":2,"playCount":999,"creator":{"nickname":"Tester"}}]}})";
                }
            } else if (req.path == QStringLiteral("/playlist/detail")) {
                resp.body = R"({"code":200,"playlist":{"id":31,"name":"深夜无损","trackCount":1,"creator":{"nickname":"Tester"},"tracks":[{"id":101,"name":"晴天","dt":269000,"ar":[{"id":11,"name":"周杰伦"}],"al":{"id":21,"name":"叶惠美"}}]}})";
            } else if (req.path == QStringLiteral("/album")) {
                resp.body = R"({"code":200,"album":{"id":21,"name":"叶惠美","artist":{"name":"周杰伦"}},"songs":[{"id":101,"name":"晴天","dt":269000,"ar":[{"id":11,"name":"周杰伦"}]}]})";
            } else if (req.path == QStringLiteral("/artists")) {
                resp.body = R"({"code":200,"artist":{"id":11,"name":"周杰伦"},"hotSongs":[{"id":101,"name":"晴天","dt":269000,"ar":[{"id":11,"name":"周杰伦"}],"al":{"id":21,"name":"叶惠美"}}]})";
            } else if (req.path == QStringLiteral("/song/url/v1")) {
                if (neteaseShouldFailUrl.load(std::memory_order_acquire)) {
                    resp.body = R"({"code":200,"data":[{"id":101,"url":null,"freeTrialInfo":{"start":0,"end":30}}]})";
                } else {
                    resp.body = R"({"code":200,"data":[{"id":101,"url":"http://127.0.0.1:9/netease.flac","type":"flac","level":"lossless","br":999000,"freeTrialInfo":null}]})";
                }
            } else if (req.path == QStringLiteral("/song/url/match")) {
                if (neteaseShouldMatchUrl.load(std::memory_order_acquire)) {
                    resp.body = R"({"code":200,"data":"http://127.0.0.1:9/unblocked.mp3","proxyUrl":""})";
                } else {
                    resp.status = 404;
                    resp.body = R"({"code":404})";
                }
            } else {
                resp.status = 404;
            }
            return resp;
        });
        QVERIFY(neteaseSrv.listen());

        LoopbackHttpServer metingSrv([&](const HttpReq& req) -> HttpResp {
            HttpResp resp;
            const QString type = req.query.queryItemValue(QStringLiteral("type"));
            if (type == QStringLiteral("song")) {
                resp.body = R"([{"id":"101","name":"晴天"}])";
            } else if (type == QStringLiteral("url")) {
                resp.status = 302;
                resp.reason = "Found";
                resp.contentType = "";
                resp.extraHeaders.append(std::make_pair(QByteArray("Location"), QByteArray("http://127.0.0.1:9/meting.mp3")));
            } else {
                resp.status = 404;
            }
            return resp;
        });
        QVERIFY(metingSrv.listen());

        AppSettings settings(dir.filePath(QStringLiteral("settings.json")));
        settings.setOnlineNeteaseApiUrl(neteaseSrv.baseUrl());
        settings.setOnlineMetingApiUrl(metingSrv.baseUrl());
        settings.setOnlineCookie(QStringLiteral("MUSIC_U=testcookie"));
        settings.setOnlineDirectUrlPriority(QStringLiteral("netease"));
        settings.setOnlineAutoFallback(true);

        StreamCacheManager cache(dir.filePath(QStringLiteral("cache")));
        OnlineMusicService svc(&settings, &cache);

        // Connection test
        bool connDone = false;
        BackendTestResult netRes, metRes;
        svc.testConnections([&](BackendTestResult n, BackendTestResult m) {
            netRes = n;
            metRes = m;
            connDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(connDone, 3000);
        QVERIFY(netRes.ok);
        QVERIFY(netRes.latencyMs >= 0);
        QVERIFY(metRes.ok);
        {
            QMutexLocker locker(&cookieMutex);
            QCOMPARE(observedCookie, QStringLiteral("MUSIC_U=testcookie"));
        }

        // Aggregate searches
        QVector<TrackInfo> songs;
        bool sDone = false;
        svc.searchSongs(QStringLiteral("晴天"), 20, 0, [&](bool ok, QVector<TrackInfo> t, QString) {
            QVERIFY(ok);
            songs = std::move(t);
            sDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(sDone, 3000);
        QCOMPARE(songs.size(), 1);
        QCOMPARE(songs.first().remoteId, QStringLiteral("101"));
        QCOMPARE(songs.first().formatBadge, QStringLiteral("Hi-Res"));

        QVector<OnlineAlbumItem> albums;
        bool alDone = false;
        svc.searchAlbums(QStringLiteral("叶惠美"), 20, 0, [&](bool ok, QVector<OnlineAlbumItem> a, QString) {
            QVERIFY(ok);
            albums = std::move(a);
            alDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(alDone, 3000);
        QCOMPARE(albums.size(), 1);
        QCOMPARE(albums.first().name, QStringLiteral("叶惠美"));
        QCOMPARE(albums.first().coverUrl, QStringLiteral("https://example.test/album.jpg"));
        QCOMPARE(albums.first().fallbackCoverUrl, QStringLiteral("https://example.test/album-fallback.jpg"));

        QVector<OnlineArtistItem> artists;
        bool arDone = false;
        svc.searchArtists(QStringLiteral("周杰伦"), 20, 0, [&](bool ok, QVector<OnlineArtistItem> a, QString) {
            QVERIFY(ok);
            artists = std::move(a);
            arDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(arDone, 3000);
        QCOMPARE(artists.size(), 1);
        QCOMPARE(artists.first().coverUrl, QStringLiteral("https://example.test/artist.jpg"));
        QCOMPARE(artists.first().fallbackCoverUrl, QStringLiteral("https://example.test/artist-fallback.jpg"));

        QVector<OnlinePlaylistItem> playlists;
        bool plDone = false;
        svc.searchPlaylists(QStringLiteral("深夜"), 20, 0, [&](bool ok, QVector<OnlinePlaylistItem> p, QString) {
            QVERIFY(ok);
            playlists = std::move(p);
            plDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(plDone, 3000);
        QCOMPARE(playlists.size(), 1);

        // Priority: Netease first
        const ResolvedStreamInfo r1 = svc.resolveStreamBlocking(songs.first());
        QVERIFY(r1.ok);
        QCOMPARE(r1.backendUsed, QStringLiteral("netease"));
        QCOMPARE(r1.streamUrl, QStringLiteral("http://127.0.0.1:9/netease.flac"));

        // Priority: Meting first (302 redirect capture)
        settings.setOnlineDirectUrlPriority(QStringLiteral("meting"));
        const ResolvedStreamInfo r2 = svc.resolveStreamBlocking(songs.first());
        QVERIFY(r2.ok);
        QCOMPARE(r2.backendUsed, QStringLiteral("meting"));
        QCOMPARE(r2.streamUrl, QStringLiteral("http://127.0.0.1:9/meting.mp3"));

        // Auto fallback from Netease null/trial -> Meting (when /song/url/match is unavailable)
        settings.setOnlineDirectUrlPriority(QStringLiteral("netease"));
        neteaseShouldFailUrl.store(true, std::memory_order_release);
        neteaseShouldMatchUrl.store(false, std::memory_order_release);
        const ResolvedStreamInfo r3 = svc.resolveStreamBlocking(songs.first());
        QVERIFY(r3.ok);
        QCOMPARE(r3.backendUsed, QStringLiteral("meting"));

        // Auto rescue via self-hosted /song/url/match when Netease returns VIP trial / null
        neteaseShouldMatchUrl.store(true, std::memory_order_release);
        const ResolvedStreamInfo r4 = svc.resolveStreamBlocking(songs.first());
        QVERIFY(r4.ok);
        QCOMPARE(r4.backendUsed, QStringLiteral("netease-match"));
        QVERIFY(!r4.isTrial);
        QCOMPARE(r4.codecHint, QStringLiteral("mp3"));
        QCOMPARE(r4.streamUrl, QStringLiteral("http://127.0.0.1:9/unblocked.mp3"));

        // Trial and copyright matching remains enabled after a legacy setter call.
        settings.setOnlineUnblockTrialFallback(false);
        const ResolvedStreamInfo r5 = svc.resolveStreamBlocking(songs.first());
        QVERIFY(r5.ok);
        QCOMPARE(r5.backendUsed, QStringLiteral("netease-match"));
        QVERIFY(!r5.isTrial);
        QCOMPARE(r5.streamUrl, QStringLiteral("http://127.0.0.1:9/unblocked.mp3"));
    }

    void losslessResolutionPrefersFlacOverTrialAndUnmMp3() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        enum class MatchResponse { Flac, Empty, Mp3, ProxyFlac };
        std::atomic<MatchResponse> generalResponse{MatchResponse::Flac};
        std::atomic<bool> fullNeteaseMp3{false};
        std::atomic<bool> metingFlac{false};
        LoopbackHttpServer server([&](const HttpReq& req) {
            HttpResp resp;
            if (req.path == QStringLiteral("/song/url") || (req.path == QStringLiteral("/song/url/v1") && fullNeteaseMp3)) {
                resp.body = req.path == QStringLiteral("/song/url")
                    ? R"({"code":200,"data":[{"id":482636090,"url":"http://127.0.0.1:9/trial.mp3","type":"mp3","br":128000,"time":45000,"freeTrialInfo":null}]})"
                    : R"({"code":200,"data":[{"id":482636090,"url":"http://127.0.0.1:9/full.mp3","type":".MPEG","br":128000,"level":"lossless","time":178200,"freeTrialInfo":null}]})";
            } else if (req.path == QStringLiteral("/song/url/match")) {
                if (req.query.queryItemValue(QStringLiteral("source")) == QStringLiteral("unm")) {
                    resp.body = R"({"code":200,"data":"http://127.0.0.1:9/unm.mp3"})";
                } else {
                    switch (generalResponse.load()) {
                    case MatchResponse::Flac:
                        resp.body = R"({"code":200,"data":"http://127.0.0.1:9/call_of_silence.flac"})";
                        break;
                    case MatchResponse::Empty:
                        resp.body = R"({"code":200,"data":[]})";
                        break;
                    case MatchResponse::Mp3:
                        resp.body = R"({"code":200,"data":{"url":"http://127.0.0.1:9/match.mp3","br":128000,"level":"lossless"}})";
                        break;
                    case MatchResponse::ProxyFlac:
                        resp.body = R"({"code":200,"proxyUrl":"http://127.0.0.1:9/proxy","data":[{"url":"http://127.0.0.1:9/call_of_silence.flac","br":1400000}]})";
                        break;
                    }
                }
            } else if (req.path == QStringLiteral("/meting") && metingFlac) {
                resp.body = R"([{"url":"http://127.0.0.1:9/meting","type":".FLAC","br":1000000,"level":"lossless"}])";
            } else {
                resp.status = 404;
            }
            return resp;
        });
        QVERIFY(server.listen());

        AppSettings settings(dir.filePath(QStringLiteral("settings.json")));
        settings.setOnlineNeteaseApiUrl(server.baseUrl());
        settings.setOnlineMetingApiUrl(server.baseUrl() + QStringLiteral("/meting"));
        settings.setOnlineDirectUrlPriority(QStringLiteral("meting"));
        StreamCacheManager cache(dir.filePath(QStringLiteral("cache")));
        OnlineMusicService service(&settings, &cache);
        TrackInfo track;
        track.source = QStringLiteral("netease");
        track.remoteId = QStringLiteral("482636090");
        track.title = QStringLiteral("Call of Silence");
        track.durationMs = 178200;

        qsizetype checkedRequests = 0;
        const auto newRequests = [&]() {
            QStringList paths;
            const auto requests = server.requests();
            for (; checkedRequests < requests.size(); ++checkedRequests) {
                const auto& request = requests.at(checkedRequests);
                QString path = request.path;
                if (request.query.hasQueryItem(QStringLiteral("source"))) {
                    path += QStringLiteral("?source=") + request.query.queryItemValue(QStringLiteral("source"));
                }
                paths.append(path);
            }
            return paths;
        };
        const QString meting = QStringLiteral("/meting");
        const QString v1 = QStringLiteral("/song/url/v1");
        const QString legacy = QStringLiteral("/song/url");
        const QString match = QStringLiteral("/song/url/match");
        const QString unm = match + QStringLiteral("?source=unm");
        const QString lossless = QStringLiteral("lossless");
        const QString standard = QStringLiteral("standard");

        auto result = service.resolveStreamBlocking(track, lossless);
        QVERIFY(result.ok);
        QVERIFY(!result.isTrial);
        QCOMPARE(result.backendUsed, QStringLiteral("netease-match"));
        QCOMPARE(result.streamUrl, QStringLiteral("http://127.0.0.1:9/call_of_silence.flac"));
        QCOMPARE(result.codecHint, QStringLiteral("flac"));
        QCOMPARE(result.formatBadge, QStringLiteral("Lossless"));
        QCOMPARE(newRequests(), (QStringList{meting, v1, legacy, match}));

        settings.setOnlineDirectUrlPriority(QStringLiteral("netease"));
        result = service.resolveStreamBlocking(track, standard);
        QVERIFY(result.ok);
        QVERIFY(!result.isTrial);
        QCOMPARE(result.streamUrl, QStringLiteral("http://127.0.0.1:9/unm.mp3"));
        QCOMPARE(result.codecHint, QStringLiteral("mp3"));
        QCOMPARE(result.formatBadge, QStringLiteral("MP3"));
        QCOMPARE(newRequests(), (QStringList{v1, legacy, unm}));

        generalResponse = MatchResponse::Empty;
        result = service.resolveStreamBlocking(track, lossless);
        QVERIFY(result.ok);
        QCOMPARE(result.streamUrl, QStringLiteral("http://127.0.0.1:9/unm.mp3"));
        QCOMPARE(result.codecHint, QStringLiteral("mp3"));
        QCOMPARE(result.qualityResolved, standard);
        QCOMPARE(result.formatBadge, QStringLiteral("MP3"));
        QCOMPARE(newRequests(), (QStringList{v1, legacy, match, unm, meting}));

        generalResponse = MatchResponse::Flac;
        fullNeteaseMp3 = true;
        result = service.resolveStreamBlocking(track, lossless);
        QVERIFY(result.ok);
        QCOMPARE(result.streamUrl, QStringLiteral("http://127.0.0.1:9/call_of_silence.flac"));
        QCOMPARE(result.formatBadge, QStringLiteral("Lossless"));
        QCOMPARE(newRequests(), (QStringList{v1, match}));

        generalResponse = MatchResponse::ProxyFlac;
        result = service.resolveStreamBlocking(track, lossless);
        QVERIFY(result.ok);
        QCOMPARE(result.streamUrl, QStringLiteral("http://127.0.0.1:9/proxy"));
        QCOMPARE(result.codecHint, QStringLiteral("flac"));
        QCOMPARE(result.bitrateKbps, 1400);
        QCOMPARE(result.formatBadge, QStringLiteral("Hi-Res"));
        QCOMPARE(newRequests(), (QStringList{v1, match}));

        generalResponse = MatchResponse::Mp3;
        fullNeteaseMp3 = false;
        metingFlac = true;
        result = service.resolveStreamBlocking(track, lossless);
        QVERIFY(result.ok);
        QCOMPARE(result.backendUsed, QStringLiteral("meting"));
        QCOMPARE(result.codecHint, QStringLiteral("flac"));
        QCOMPARE(result.bitrateKbps, 1000);
        QCOMPARE(result.formatBadge, QStringLiteral("Lossless"));
        QCOMPARE(newRequests(), (QStringList{v1, legacy, match, unm, meting}));
        for (const auto& request : server.requests()) {
            QCOMPARE(request.query.queryItemValue(QStringLiteral("id")), track.remoteId);
        }
    }

    void onlineLyricsYrcWithTlyricAndSidecarRoundTrip() {
        const QByteArray lyricJson =
            "{\"code\":200,"
            "\"yrc\":{\"lyric\":\"{\\\"t\\\":0,\\\"c\\\":[]}\\n[1000,2000](1000,500,0)Hel(1500,500,0)lo\\n[4000,1800](4000,900,0)Wo(4900,900,0)rld\\n\"},"
            "\"lrc\":{\"lyric\":\"[00:01.00]Hello\\n[00:04.00]World\\n\"},"
            "\"tlyric\":{\"lyric\":\"[00:01.08]你好\\n[00:04.00]世界\\n\"}}";

        const OnlineLyricsResult parsed = OnlineMusicService::parseNeteaseLyricsJson(lyricJson);
        QVERIFY(parsed.ok);
        QVERIFY(!parsed.yrc.isEmpty());
        QVERIFY(!parsed.tlyric.isEmpty());

        LyricsController ctrl;
        ctrl.loadRawLyrics(parsed.yrc, parsed.tlyric, parsed.sourceLabel);
        QVERIFY(ctrl.hasLyrics());
        QVERIFY(ctrl.isSynced());
        QVERIFY(ctrl.hasEnhancedWords());
        QCOMPARE(ctrl.rowCount(), 2);
        QCOMPARE(ctrl.data(ctrl.index(0), LyricsController::TextRole).toString(), QStringLiteral("Hello"));
        QCOMPARE(ctrl.data(ctrl.index(0), LyricsController::TranslationRole).toString(), QStringLiteral("你好"));
        QCOMPARE(ctrl.data(ctrl.index(1), LyricsController::TranslationRole).toString(), QStringLiteral("世界"));

        // Verify sidecar .yrc write + reload preserves both word tokens and translations
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QString ext;
        const QString sidecarText = LyricsParser::composeSidecarLyrics(parsed.yrc, parsed.lrc, parsed.tlyric, &ext);
        QCOMPARE(ext, QStringLiteral("yrc"));

        const QString songPath = dir.filePath(QStringLiteral("test_song.flac"));
        QFile sidecarFile(dir.filePath(QStringLiteral("test_song.yrc")));
        QVERIFY(sidecarFile.open(QIODevice::WriteOnly | QIODevice::Truncate));
        sidecarFile.write(sidecarText.toUtf8());
        sidecarFile.close();

        const ParsedLyrics reloaded = LyricsParser::loadForTrack(songPath);
        QCOMPARE(reloaded.sourceLabel, QStringLiteral("YRC"));
        QCOMPARE(reloaded.lines.size(), 2);
        QCOMPARE(reloaded.lines[0].words.size(), 2);
        QCOMPARE(reloaded.lines[0].translation, QStringLiteral("你好"));
        QCOMPARE(reloaded.lines[1].translation, QStringLiteral("世界"));
    }

    void streamFormatDetectionAndLyingContentType() {
        const QUrl flacUrl(QStringLiteral("https://example.test/song.FLAC?type=mp3"));
        const QUrl streamUrl(QStringLiteral("https://example.test/stream?type=url"));
        const QUrl proxyUrl(QStringLiteral("https://example.test/proxy?url=https%3A%2F%2Fcdn.test%2Ftrack.WV%3Fx%3D1"));
        const QUrl nestedProxy(QStringLiteral("https://example.test/proxy?target=https%3A%2F%2Fcdn.test%2Fstream%3Fext%3Dflac"));
        const QUrl taggedUrl(QStringLiteral("https://example.test/stream?type=song&format=.MP4"));
        QCOMPARE(StreamCacheManager::inferExtensionFromUrl(flacUrl), QStringLiteral("flac"));
        QCOMPARE(StreamCacheManager::inferExtensionFromUrl(proxyUrl), QStringLiteral("wv"));
        QCOMPARE(StreamCacheManager::inferExtensionFromUrl(taggedUrl), QStringLiteral("m4a"));
        QCOMPARE(StreamCacheManager::inferExtensionFromUrl(QUrl(QStringLiteral("https://example.test/track.MPEG"))),
                 QStringLiteral("mp3"));
        QVERIFY(StreamCacheManager::inferExtensionFromUrl(nestedProxy).isEmpty());
        QVERIFY(StreamCacheManager::inferExtensionFromUrl(streamUrl).isEmpty());
        QVERIFY(StreamCacheManager::inferExtensionFromUrl(QUrl(QStringLiteral("https://example.test/cover.jpg"))).isEmpty());
        QVERIFY(StreamCacheManager::inferExtensionFromUrl(QUrl(QStringLiteral("https://example.test/stream?u=ftp://cdn.test/a.flac"))).isEmpty());

        const QString mpeg = QStringLiteral("audio/mpeg");
        QCOMPARE(StreamCacheManager::inferExtension(mpeg, flacUrl), QStringLiteral("flac"));
        QCOMPARE(StreamCacheManager::inferExtension(mpeg, streamUrl, QStringLiteral(".FLAC")), QStringLiteral("flac"));
        QCOMPARE(StreamCacheManager::inferExtension(QStringLiteral(" Audio/OPUS ; charset=binary "), flacUrl),
                 QStringLiteral("opus"));
        QCOMPARE(StreamCacheManager::inferExtension(QStringLiteral("audio/aac"), streamUrl), QStringLiteral("m4a"));
        QCOMPARE(StreamCacheManager::inferExtension(QStringLiteral("application/octet-stream"), streamUrl, QStringLiteral("alac")),
                 QStringLiteral("alac"));
        QCOMPARE(StreamCacheManager::inferExtension({}, streamUrl), QStringLiteral("mp3"));

        const auto detect = &StreamCacheManager::detectExtensionFromMagic;
        QCOMPARE(detect("fLaC"), QStringLiteral("flac"));
        QCOMPARE(detect("ID3"), QStringLiteral("mp3"));
        const QByteArray id3WithTag = QByteArray::fromHex("49443304000000000003") + "tag";
        QCOMPARE(detect(id3WithTag + "fLaC"), QStringLiteral("flac"));
        QCOMPARE(detect(id3WithTag + "fLa"), QStringLiteral("mp3"));
        QCOMPARE(detect(QByteArray::fromHex("49443304000080000000") + "fLaC"), QStringLiteral("mp3"));
        QCOMPARE(detect(QByteArray::fromHex("fffb")), QStringLiteral("mp3"));
        QCOMPARE(detect(QByteArray::fromHex("fff1")), QStringLiteral("aac"));
        QVERIFY(detect(QByteArray::fromHex("ffeb")).isEmpty());
        QCOMPARE(detect("1234ftyp"), QStringLiteral("m4a"));
        QCOMPARE(detect("RIFF1234WAVE"), QStringLiteral("wav"));
        QVERIFY(detect("RIFF").isEmpty());
        QCOMPARE(detect("OggS"), QStringLiteral("ogg"));
        QCOMPARE(detect("OggS1234OpusHead"), QStringLiteral("opus"));
        QCOMPARE(detect(QByteArray("OggS") + QByteArray(124, '\0') + "OpusHead"), QStringLiteral("ogg"));
        QCOMPARE(detect("MAC "), QStringLiteral("ape"));
        QCOMPARE(detect("wvpk"), QStringLiteral("wv"));
        QCOMPARE(detect("DSD "), QStringLiteral("dsf"));
        QCOMPARE(detect("FRM812345678DSD "), QStringLiteral("dff"));
        QCOMPARE(detect(QByteArray::fromHex("1a45dfa3")), QStringLiteral("webm"));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString flacPath = dir.filePath(QStringLiteral("source.flac"));
        QVERIFY(generateSyntheticAudio(flacPath, 520, 44100, 0.8, {QStringLiteral("-c:a"), QStringLiteral("flac")}));
        QFile flac(flacPath);
        QVERIFY(flac.open(QIODevice::ReadOnly));
        const QByteArray flacBytes = flac.readAll();
        flac.close();
        QVERIFY(flacBytes.startsWith("fLaC"));

        LoopbackHttpServer server([&](const HttpReq& req) {
            return serveRangeBytes(req, flacBytes, "audio/mpeg");
        });
        QVERIFY(server.listen());
        StreamCacheManager cache(dir.filePath(QStringLiteral("cache")));
        const QStringList streamPaths{QStringLiteral("/call_of_silence.flac"), QStringLiteral("/stream?id=482636090")};
        for (const QString& path : streamPaths) {
            const QString key = StreamCacheManager::makeCacheKey(QStringLiteral("netease"), path, QStringLiteral("lossless"));
            const auto session = cache.openOrStartSession(key, QUrl(server.baseUrl() + path));
            QString cachedFile;
            QTRY_VERIFY_WITH_TIMEOUT(!(cachedFile = cache.findCompletedCacheFile(key)).isEmpty(), 5000);
            QVERIFY(session->isComplete());
            QCOMPARE(session->ext(), QStringLiteral("flac"));
            QCOMPARE(QFileInfo(cachedFile).fileName(), key + QStringLiteral(".flac"));
            QCOMPARE(StreamCacheManager::detectExtensionFromFile(cachedFile), QStringLiteral("flac"));
        }

        const QDir legacyDir(dir.filePath(QStringLiteral("legacy-cache")));
        QVERIFY(QDir().mkpath(legacyDir.path()));
        const QString misnamedFlac = QStringLiteral("key_flac.mp3");
        const QString legacyMp3 = QStringLiteral("key_mp3.mp3");
        QVERIFY(QFile::copy(flacPath, legacyDir.filePath(misnamedFlac)));
        QVERIFY(generateSyntheticAudio(legacyDir.filePath(legacyMp3), 520, 44100, 0.8,
                                       {QStringLiteral("-c:a"), QStringLiteral("libmp3lame")}));
        QCOMPARE(StreamCacheManager::detectExtensionFromFile(legacyDir.filePath(legacyMp3)), QStringLiteral("mp3"));
        QVERIFY(writeCacheIndex(legacyDir, 2, {misnamedFlac, legacyMp3}));

        StreamCacheManager migrated(legacyDir.path());
        QFile index(legacyDir.filePath(QStringLiteral("index.json")));
        QVERIFY(index.open(QIODevice::ReadOnly));
        const auto root = QJsonDocument::fromJson(index.readAll()).object();
        index.close();
        QCOMPARE(root.value(QStringLiteral("version")).toInt(), 3);
        const auto entries = root.value(QStringLiteral("entries")).toArray();
        QCOMPARE(entries.size(), 1);
        QCOMPARE(entries.first().toObject().value(QStringLiteral("ext")).toString(), QStringLiteral("flac"));
        QCOMPARE(migrated.findCompletedCacheFile(QStringLiteral("key_flac")), legacyDir.filePath(QStringLiteral("key_flac.flac")));
        QVERIFY(migrated.findCompletedCacheFile(QStringLiteral("key_mp3")).isEmpty());
        QVERIFY(!legacyDir.exists(misnamedFlac));
        QVERIFY(!legacyDir.exists(legacyMp3));
    }

    void streamCacheProgressiveSeekLruAndZeroTraffic() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        const QString srcFlac = dir.filePath(QStringLiteral("source.flac"));
        QVERIFY(generateSyntheticAudio(srcFlac, 660, 44100, 3.0, {QStringLiteral("-c:a"), QStringLiteral("flac")}));
        QFile sf(srcFlac);
        QVERIFY(sf.open(QIODevice::ReadOnly));
        const QByteArray flacBytes = sf.readAll();
        sf.close();
        QVERIFY(flacBytes.size() > 32768);

        LoopbackHttpServer cdnSrv([&](const HttpReq& req) -> HttpResp {
            return serveRangeBytes(req, flacBytes, "audio/flac");
        });
        QVERIFY(cdnSrv.listen());

        const QString cacheDir = dir.filePath(QStringLiteral("stream_cache"));
        StreamCacheManager cache(cacheDir, 1024 * 1024);

        const QString key1 = StreamCacheManager::makeCacheKey(QStringLiteral("netease"), QStringLiteral("5001"), QStringLiteral("lossless"));
        auto session = cache.openOrStartSession(key1, QUrl(cdnSrv.baseUrl() + QStringLiteral("/track1.flac")));
        QVERIFY(session);

        // Zero-traffic check: opening same active key reuses same session instance
        auto reused = cache.openOrStartSession(key1, QUrl(cdnSrv.baseUrl() + QStringLiteral("/track1.flac")));
        QCOMPARE(reused.get(), session.get());

        FFmpegDecoder dec;
        QString err;
        QVERIFY2(dec.openStream(session, 44100, 2, 176400, &err), qPrintable(err));
        QVERIFY(dec.trackInfo().durationMs >= 2800);

        // Seek forward and backward smoothly over progressive stream cache
        QVERIFY(dec.seekRelativeMs(1800));
        std::vector<float> buf(2048 * 2);
        bool eof = false;
        const size_t nSeek = dec.decodeFrames(buf.data(), 1024, eof);
        QVERIFY(nSeek > 0);
        QVERIFY(dec.seekRelativeMs(200));
        QVERIFY(dec.decodeFrames(buf.data(), 1024, eof) > 0);
        dec.close();

        // Wait for session completion and verify completed cache hit
        QTRY_VERIFY_WITH_TIMEOUT(!cache.findCompletedCacheFile(key1).isEmpty(), 5000);
        QCOMPARE(QFileInfo(cache.findCompletedCacheFile(key1)).size(), flacBytes.size());

        // Verify LRU eviction enforces cap when a second large entry exceeds maxCacheBytes
        const qint64 tightCap = std::max<qint64>(1024 * 1024, flacBytes.size() + 4096);
        cache.setMaxCacheBytes(tightCap);
        const QString key2 = StreamCacheManager::makeCacheKey(QStringLiteral("netease"), QStringLiteral("5002"), QStringLiteral("lossless"));
        auto s2 = cache.openOrStartSession(key2, QUrl(cdnSrv.baseUrl() + QStringLiteral("/track2.flac")));
        s2->setDownloadPinned(true);
        QTRY_VERIFY_WITH_TIMEOUT(!cache.findCompletedCacheFile(key2).isEmpty(), 5000);

        // key1 + key2 wouldn't fit if cap < 2 * flacBytes.size()
        if (flacBytes.size() * 2 > tightCap) {
            QVERIFY(cache.currentCacheBytes() <= tightCap);
        }
    }

    void ffmpegDecoderInterruptAndTimeoutProtection() {
        LoopbackHttpServer stalledSrv([](const HttpReq&) -> HttpResp {
            HttpResp r;
            r.stallIndefinitely = true;
            return r;
        });
        QVERIFY(stalledSrv.listen());

        // 1. Timeout protection test
        {
            FFmpegDecoder dec;
            dec.setNetworkTimeoutMs(600);
            QElapsedTimer t;
            t.start();
            QString err;
            const bool ok = dec.open(stalledSrv.baseUrl() + QStringLiteral("/hang.mp3"), 0, 2, 176400, 0, 0, &err);
            QVERIFY(!ok);
            QVERIFY(dec.wasTimedOut());
            QVERIFY2(t.elapsed() < 3500, qPrintable(QStringLiteral("Timeout took too long: %1 ms").arg(t.elapsed())));
        }

        // 2. Immediate cross-thread abort protection test (simulating track skip while stalled)
        {
            FFmpegDecoder dec;
            dec.setNetworkTimeoutMs(10000);
            std::atomic<bool> abortFlag{false};
            dec.setExternalAbortFlag(&abortFlag);
            QTimer::singleShot(150, this, [&]() {
                abortFlag.store(true, std::memory_order_release);
            });
            QElapsedTimer t;
            t.start();
            // Pump Qt timer in background thread? QTimer fires on main thread, so run open in worker thread!
            bool ok = true;
            std::thread worker([&]() {
                QString err;
                ok = dec.open(stalledSrv.baseUrl() + QStringLiteral("/hang2.mp3"), 0, 2, 176400, 0, 0, &err);
            });
            QTRY_VERIFY_WITH_TIMEOUT(abortFlag.load(), 1000);
            worker.join();
            QVERIFY(!ok);
            QVERIFY(dec.wasAborted());
            QVERIFY2(t.elapsed() < 2500, qPrintable(QStringLiteral("Abort took too long: %1 ms").arg(t.elapsed())));
        }
    }

    void zeroTrafficDownloadMetadataCoverLyricsAndLibraryIngest() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        const QString flacSrc = dir.filePath(QStringLiteral("raw.flac"));
        const QString mp3Src = dir.filePath(QStringLiteral("raw.mp3"));
        QVERIFY(generateSyntheticAudio(flacSrc, 520, 44100, 0.8, {QStringLiteral("-c:a"), QStringLiteral("flac")}));
        QVERIFY(generateSyntheticAudio(mp3Src, 520, 44100, 0.8, {QStringLiteral("-c:a"), QStringLiteral("libmp3lame"), QStringLiteral("-b:a"), QStringLiteral("192k")}));

        QFile ff(flacSrc);
        QVERIFY(ff.open(QIODevice::ReadOnly));
        const QByteArray flacBytes = ff.readAll();
        ff.close();

        QFile mf(mp3Src);
        QVERIFY(mf.open(QIODevice::ReadOnly));
        const QByteArray mp3Bytes = mf.readAll();
        mf.close();

        const QByteArray coverJpg = makeSolidJpeg(QColor(240, 72, 110), 160);

        QString srvBaseUrl;
        LoopbackHttpServer srv([&](const HttpReq& req) -> HttpResp {
            HttpResp r;
            if (req.path == QStringLiteral("/audio/cached.flac")) {
                return serveRangeBytes(req, flacBytes, "audio/flac");
            }
            if (req.path == QStringLiteral("/audio/direct.mp3")) {
                return serveRangeBytes(req, mp3Bytes, "audio/mpeg");
            }
            if (req.path == QStringLiteral("/cover.jpg")) {
                r.contentType = "image/jpeg";
                r.body = coverJpg;
                return r;
            }
            if (req.path == QStringLiteral("/lyric/new")) {
                r.body = R"({"code":200,"yrc":{"lyric":"[0,1500](0,700,0)Vire(700,800,0)la\n"},"tlyric":{"lyric":"[00:00.00]维蕾拉\n"}})";
                return r;
            }
            if (req.path == QStringLiteral("/song/url/v1")) {
                const QString id = req.query.queryItemValue(QStringLiteral("id"));
                if (id == QStringLiteral("701")) {
                    r.body = QStringLiteral(R"({"code":200,"data":[{"id":701,"url":"%1/audio/cached.flac","type":"flac","level":"lossless","br":999000}]})")
                                 .arg(srvBaseUrl).toUtf8();
                } else {
                    r.body = QStringLiteral(R"({"code":200,"data":[{"id":702,"url":"%1/audio/direct.mp3","type":"mp3","level":"exhigh","br":320000}]})")
                                 .arg(srvBaseUrl).toUtf8();
                }
                return r;
            }
            r.status = 404;
            return r;
        });
        QVERIFY(srv.listen());
        srvBaseUrl = srv.baseUrl();

        AppSettings settings(dir.filePath(QStringLiteral("settings.json")));
        settings.setOnlineNeteaseApiUrl(srv.baseUrl());
        settings.setOnlineAudioQuality(QStringLiteral("lossless"));
        const QString dlDir = dir.filePath(QStringLiteral("downloads"));
        settings.setOnlineDownloadDir(dlDir);

        LibraryDatabase db;
        QVERIFY(db.open(QStringLiteral(":memory:")));
        CoverArtProvider covers(dir.filePath(QStringLiteral("covers")));
        LibraryScanner scanner(&db, &covers);

        StreamCacheManager cache(dir.filePath(QStringLiteral("stream_cache")));
        OnlineMusicService service(&settings, &cache);
        PlaybackEngine engine(std::make_unique<MockAudioOutput>());
        ThemeManager theme(&settings);
        PlaybackController player(&engine, &settings, &theme);
        LibraryController libCtrl(&db, &scanner, &covers, &settings, &player);
        LyricsController lyrCtrl;
        OnlineMusicController onlineCtrl(&service, &cache, &settings, &player, &libCtrl, &lyrCtrl, &covers);

        // Pre-populate cache with track 701 (simulates already-played track)
        const QString key701 = StreamCacheManager::makeCacheKey(QStringLiteral("netease"), QStringLiteral("701"), QStringLiteral("lossless"));
        auto preSession = cache.openOrStartSession(key701, QUrl(srv.baseUrl() + QStringLiteral("/audio/cached.flac")));
        preSession->setDownloadPinned(true);
        QTRY_VERIFY_WITH_TIMEOUT(!cache.findCompletedCacheFile(key701).isEmpty(), 5000);
        const int audioHitsBeforeDownload = srv.requestCount(QStringLiteral("/audio/cached.flac"));
        QCOMPARE(audioHitsBeforeDownload, 1);

        // Inject track 701 (FLAC cached) and 702 (MP3 uncached) via mock playlist detail
        TrackInfo tFlac;
        tFlac.source = QStringLiteral("netease");
        tFlac.remoteId = QStringLiteral("701");
        tFlac.title = QStringLiteral("Cached Symphony");
        tFlac.artist = QStringLiteral("Virela Artist");
        tFlac.album = QStringLiteral("Virela Album");
        tFlac.coverUrl = srv.baseUrl() + QStringLiteral("/cover.jpg");

        TrackInfo tMp3;
        tMp3.source = QStringLiteral("netease");
        tMp3.remoteId = QStringLiteral("702");
        tMp3.title = QStringLiteral("Fresh Track");
        tMp3.artist = QStringLiteral("Virela Artist");
        tMp3.album = QStringLiteral("Virela Album");
        tMp3.coverUrl = srv.baseUrl() + QStringLiteral("/cover.jpg");

        // Test AudioMetadataWriter directly + zero-traffic controller flow
        const QString dlFlac = QDir(dlDir).filePath(QStringLiteral("Virela Artist - Cached Symphony.flac"));
        const QString dlMp3 = QDir(dlDir).filePath(QStringLiteral("Virela Artist - Fresh Track.mp3"));

        // Use OnlineMusicController::downloadCurrentTrack for 701 -> MUST make ZERO extra /audio/cached.flac requests!
        engine.setOnlineStreamResolver([&](const TrackInfo& tr, const std::atomic<bool>*) -> ResolvedOnlinePlayback {
            ResolvedOnlinePlayback out;
            const QString k = StreamCacheManager::makeCacheKey(tr.source, tr.remoteId, settings.onlineAudioQuality());
            out.localCachePath = cache.findCompletedCacheFile(k);
            return out;
        });

        QObject::connect(&engine, &PlaybackEngine::currentTrackChanged,
                         &onlineCtrl, [&](const TrackInfo& tr, int) {
            onlineCtrl.onCurrentTrackChanged(tr);
        });

        QSignalSpy trackChangedSpy(&engine, &PlaybackEngine::currentTrackChanged);
        engine.playTrack(tFlac);
        QTRY_COMPARE_WITH_TIMEOUT(trackChangedSpy.count(), 1, 3000);
        QCOMPARE(player.bufferedRatio(), 1.0);
        onlineCtrl.downloadCurrentTrack();
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(dlFlac), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(onlineCtrl.activeDownloadCount() == 0, 5000);
        QCOMPARE(onlineCtrl.currentTrackDownloadStatus(), QStringLiteral("done"));
        QCOMPARE(onlineCtrl.downloadTasks().size(), 1);
        QCOMPARE(onlineCtrl.downloadTasks().first().toMap().value(QStringLiteral("status")).toString(),
                 QStringLiteral("done"));
        onlineCtrl.clearFinishedDownloads();
        QCOMPARE(onlineCtrl.downloadTasks().size(), 0);

        // Zero-traffic verification!
        QCOMPARE(srv.requestCount(QStringLiteral("/audio/cached.flac")), audioHitsBeforeDownload);

        // Verify embedded metadata, embedded cover, sidecar .yrc, and LibraryDatabase ingestion
        TrackInfo probedFlac;
        QVERIFY(FFmpegDecoder::probeFile(dlFlac, probedFlac));
        QCOMPARE(probedFlac.title, QStringLiteral("Cached Symphony"));
        QCOMPARE(probedFlac.artist, QStringLiteral("Virela Artist"));
        QCOMPARE(probedFlac.album, QStringLiteral("Virela Album"));
        QVERIFY(!FFmpegDecoder::extractEmbeddedCover(dlFlac).isEmpty());
        QVERIFY(QFileInfo::exists(QDir(dlDir).filePath(QStringLiteral("Virela Artist - Cached Symphony.yrc"))));
        QCOMPARE(db.totalTrackCount(), 1);

        // Also verify AudioMetadataWriter on MP3 + ingestLocalFile
        QString mp3Err;
        QVERIFY2(AudioMetadataWriter::writeMetadataAndCover(
            mp3Src, dlMp3, tMp3, coverJpg, QStringLiteral("[00:00.00]Line"), &mp3Err), qPrintable(mp3Err));
        QVERIFY(libCtrl.ingestLocalFile(dlMp3));
        TrackInfo probedMp3;
        QVERIFY(FFmpegDecoder::probeFile(dlMp3, probedMp3));
        QCOMPARE(probedMp3.title, QStringLiteral("Fresh Track"));
        QCOMPARE(probedMp3.artist, QStringLiteral("Virela Artist"));
        QVERIFY(!FFmpegDecoder::extractEmbeddedCover(dlMp3).isEmpty());
        QCOMPARE(db.totalTrackCount(), 2);
    }

    void downloadReverifiesMagicBytesWhenCacheFileMisnamed() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        const QString quality = QStringLiteral("lossless");
        const QString key = StreamCacheManager::makeCacheKey(QStringLiteral("netease"), QStringLiteral("482636090"), quality);
        const QDir cacheDir(dir.filePath(QStringLiteral("cache")));
        QVERIFY(QDir().mkpath(cacheDir.path()));
        const QString misnamedFile = key + QStringLiteral(".mp3");
        const QString misnamedPath = cacheDir.filePath(misnamedFile);
        QVERIFY(generateSyntheticAudio(misnamedPath, 520, 44100, 0.8,
                                       {QStringLiteral("-c:a"), QStringLiteral("flac"),
                                        QStringLiteral("-f"), QStringLiteral("flac")}));
        QVERIFY(writeCacheIndex(cacheDir, 3, {misnamedFile}));
        StreamCacheManager cache(cacheDir.path());
        QCOMPARE(cache.findCompletedCacheFile(key), misnamedPath);

        const QByteArray coverJpeg = makeSolidJpeg(QColor(240, 72, 110), 160);
        QVERIFY(!coverJpeg.isEmpty());
        LoopbackHttpServer server([&](const HttpReq& req) {
            HttpResp resp;
            if (req.path == QStringLiteral("/cloudsearch")) {
                resp.body = QStringLiteral(
                    "{\"code\":200,\"result\":{\"songs\":[{\"id\":482636090,\"name\":\"Call of Silence\",\"dt\":800,"
                    "\"ar\":[{\"name\":\"Test Artist\"}],\"al\":{\"name\":\"Test Album\",\"picUrl\":\"http://%1/cover.jpg\"}}]}}")
                    .arg(req.headers.value(QStringLiteral("host"))).toUtf8();
            } else if (req.path == QStringLiteral("/cover.jpg")) {
                resp.contentType = "image/jpeg";
                resp.body = coverJpeg;
            } else if (req.path == QStringLiteral("/lyric/new")) {
                resp.body = R"({"code":200,"lrc":{"lyric":"[00:00.00]Test line"}})";
            } else {
                resp.status = 404;
            }
            return resp;
        });
        QVERIFY(server.listen());

        AppSettings settings(dir.filePath(QStringLiteral("settings.json")));
        settings.setOnlineNeteaseApiUrl(server.baseUrl());
        settings.setOnlineAudioQuality(quality);
        const QDir downloads(dir.filePath(QStringLiteral("downloads")));
        settings.setOnlineDownloadDir(downloads.path());
        OnlineMusicService service(&settings, &cache);
        service.setQqApiBaseUrlForTesting(server.baseUrl());
        OnlineMusicController controller(&service, &cache, &settings, nullptr, nullptr, nullptr, nullptr);
        controller.search(QStringLiteral("Call of Silence"), QStringLiteral("songs"));
        QTRY_COMPARE_WITH_TIMEOUT(controller.songsModel()->property("count").toInt(), 1, 3000);
        controller.downloadSongAt(0);
        QTRY_COMPARE_WITH_TIMEOUT(controller.activeDownloadCount(), 0, 5000);
        QCOMPARE(controller.downloadTasks().size(), 1);
        QCOMPARE(controller.downloadTasks().first().toMap().value(QStringLiteral("status")).toString(), QStringLiteral("done"));

        const QString outputPath = downloads.filePath(QStringLiteral("Test Artist - Call of Silence.flac"));
        QVERIFY(QFileInfo::exists(outputPath));
        QVERIFY(!downloads.exists(QStringLiteral("Test Artist - Call of Silence.mp3")));
        TrackInfo probed;
        QVERIFY(FFmpegDecoder::probeFile(outputPath, probed));
        QCOMPARE(probed.title, QStringLiteral("Call of Silence"));
        QCOMPARE(probed.artist, QStringLiteral("Test Artist"));
        QCOMPARE(probed.album, QStringLiteral("Test Album"));
        QCOMPARE(FFmpegDecoder::extractEmbeddedCover(outputPath), coverJpeg);
        QCOMPARE(server.requestCount(QStringLiteral("/song/url")), 0);
    }

    void playbackEngineOnlineQueueStoresRemoteIdOnly() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        const QString flacSrc = dir.filePath(QStringLiteral("online_q.flac"));
        QVERIFY(generateSyntheticAudio(flacSrc, 440, 44100, 0.5, {QStringLiteral("-c:a"), QStringLiteral("flac")}));
        QFile f(flacSrc);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QByteArray flacBytes = f.readAll();
        f.close();

        LoopbackHttpServer srv([&](const HttpReq& req) -> HttpResp {
            if (req.path == QStringLiteral("/stream.flac")) {
                return serveRangeBytes(req, flacBytes, "audio/flac");
            }
            HttpResp r;
            r.status = 404;
            return r;
        });
        QVERIFY(srv.listen());

        AppSettings settings(dir.filePath(QStringLiteral("settings.json")));
        StreamCacheManager cache(dir.filePath(QStringLiteral("cache")));
        auto mockRaw = std::make_unique<MockAudioOutput>();
        MockAudioOutput* mockPtr = mockRaw.get();
        PlaybackEngine engine(std::move(mockRaw));
        engine.equalizer().setEnabled(true);
        engine.equalizer().setBandGainDb(0, 3.0);

        int resolveCalls = 0;
        engine.setOnlineStreamResolver([&](const TrackInfo& tr, const std::atomic<bool>*) -> ResolvedOnlinePlayback {
            ++resolveCalls;
            ResolvedOnlinePlayback res;
            const QString key = StreamCacheManager::makeCacheKey(tr.source, tr.remoteId, QStringLiteral("lossless"));
            res.session = cache.openOrStartSession(key, QUrl(srv.baseUrl() + QStringLiteral("/stream.flac")));
            return res;
        });

        TrackInfo q1;
        q1.source = QStringLiteral("netease");
        q1.remoteId = QStringLiteral("9001");
        q1.title = QStringLiteral("Online Queue Track");
        q1.artist = QStringLiteral("Online Artist");
        q1.durationMs = 500;

        QSignalSpy trackSpy(&engine, &PlaybackEngine::currentTrackChanged);
        engine.setQueue({q1}, 0, true);
        QTRY_VERIFY_WITH_TIMEOUT(trackSpy.count() >= 1 && mockPtr->isStarted(), 4000);
        QCOMPARE(resolveCalls, 1);

        // Queue entry MUST retain source + remoteId and NEVER persist transient URLs in filePath
        const auto q = engine.queue();
        QCOMPARE(q.size(), 1);
        QCOMPARE(q.first().source, QStringLiteral("netease"));
        QCOMPARE(q.first().remoteId, QStringLiteral("9001"));
        QVERIFY(q.first().filePath.isEmpty());

        // Render PCM through EQ + FFT to verify full DSP/Spectrum reuse
        std::vector<float> pcm(1024 * 2, 0.0f);
        mockPtr->pull(pcm.data(), 1024);
        double energy = 0.0;
        for (float v : pcm) energy += v * v;
        QVERIFY(energy > 0.0);
    }

    void localBackendManagerStartAndStopLifecycle() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        if (LocalBackendManager::findNodeExecutable().isEmpty()) {
            QSKIP("Node.js runtime unavailable in test environment");
        }

        auto reservePort = [](QTcpSocket& socket) {
            socket.setProxy(QNetworkProxy::NoProxy);
            return socket.bind(QHostAddress::LocalHost, 0, QAbstractSocket::DontShareAddress);
        };
        QTcpSocket neteaseReservation;
        QTcpSocket metingReservation;
        QVERIFY(reservePort(neteaseReservation));
        QVERIFY(reservePort(metingReservation));
        const quint16 portA = neteaseReservation.localPort();
        const quint16 portB = metingReservation.localPort();

        const QString ncmDir = dir.filePath(QStringLiteral("ncm_srv"));
        const QString metDir = dir.filePath(QStringLiteral("met_srv"));
        QVERIFY(QDir().mkpath(ncmDir));
        QVERIFY(QDir().mkpath(metDir));

        {
            QFile f(QDir(ncmDir).filePath(QStringLiteral("server.js")));
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(
                "const http = require('http');\n"
                "const fs = require('fs');\n"
                "const host = process.env.HOST || '127.0.0.1';\n"
                "const port = Number(process.env.PORT || 3000);\n"
                "const s = http.createServer((req, res) => {\n"
                "  fs.writeFileSync('request', req.url);\n"
                "  res.writeHead(200, {'Content-Type': 'application/json'});\n"
                "  res.end('{\"ok\":true,\"service\":\"ncm\"}');\n"
                "});\n"
                "const bye = () => s.close(() => process.exit(0));\n"
                "process.on('SIGTERM', bye); process.on('SIGINT', bye);\n"
                "if (process.env.VIRELA_MANAGED === '1') { process.stdin.resume(); process.stdin.on('end', bye); process.stdin.on('close', bye); }\n"
                "s.listen(port, host, () => fs.writeFileSync('ready', String(s.address().port)));\n");
        }
        {
            QFile f(QDir(metDir).filePath(QStringLiteral("server.mjs")));
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(
                "import http from 'node:http';\n"
                "import fs from 'node:fs';\n"
                "const host = process.env.HOST || '127.0.0.1';\n"
                "const port = Number(process.env.PORT || 3001);\n"
                "const s = http.createServer((req, res) => {\n"
                "  fs.writeFileSync('request', req.url);\n"
                "  res.writeHead(200, {'Content-Type': 'application/json'});\n"
                "  res.end('{\"ok\":true,\"service\":\"met\"}');\n"
                "});\n"
                "const bye = () => s.close(() => process.exit(0));\n"
                "process.on('SIGTERM', bye); process.on('SIGINT', bye);\n"
                "if (process.env.VIRELA_MANAGED === '1') { process.stdin.resume(); process.stdin.on('end', bye); process.stdin.on('close', bye); }\n"
                "s.listen(port, host, () => fs.writeFileSync('ready', String(s.address().port)));\n");
        }

        AppSettings settings(dir.filePath(QStringLiteral("settings.json")));
        settings.setOnlineNeteaseApiUrl(QStringLiteral("http://127.0.0.1:%1").arg(portA));
        settings.setOnlineMetingApiUrl(QStringLiteral("http://127.0.0.1:%1/api").arg(portB));
        settings.setOnlineNeteaseServiceDir(ncmDir);
        settings.setOnlineMetingServiceDir(metDir);
        settings.setOnlineAutoStartLocalServices(true);

        neteaseReservation.close();
        metingReservation.close();
        QVERIFY(!LocalBackendManager::isPortAccepting(QStringLiteral("127.0.0.1"), portA, 200));
        QVERIFY(!LocalBackendManager::isPortAccepting(QStringLiteral("127.0.0.1"), portB, 200));
        LocalBackendManager mgr(&settings);
        mgr.startConfiguredServices();

        const auto readMarker = [](const QString& serviceDir, const QString& name) {
            QFile marker(QDir(serviceDir).filePath(name));
            return marker.open(QIODevice::ReadOnly) ? marker.readAll() : QByteArray{};
        };
        const auto waitForListener = [&](const QString& serviceDir, quint16 port) {
            return QTest::qWaitFor([&] {
                return readMarker(serviceDir, QStringLiteral("ready")) == QByteArray::number(port);
            });
        };
        const auto backendStatus = [&] {
            return mgr.statusText() + QStringLiteral(" / ") + mgr.lastError();
        };
        QVERIFY2(waitForListener(ncmDir, portA), qPrintable(backendStatus()));
        QVERIFY2(waitForListener(metDir, portB), qPrintable(backendStatus()));
        QVERIFY(mgr.neteaseRunning());
        QVERIFY(mgr.metingRunning());

        QNetworkAccessManager http;
        http.setProxy(QNetworkProxy::NoProxy);
        const QList<std::pair<quint16, QString>> expected = {
            {portA, ncmDir}, {portB, metDir}
        };
        for (const auto& [port, serviceDir] : expected) {
            const QString service = port == portA ? QStringLiteral("ncm") : QStringLiteral("met");
            QNetworkRequest request(QUrl(QStringLiteral("http://127.0.0.1:%1/health").arg(port)));
            request.setRawHeader("Connection", "close");
            auto* reply = http.get(request);
            connect(reply, &QNetworkReply::finished, reply, [reply, service] {
                if (reply->error() != QNetworkReply::NoError) qWarning() << service << reply->errorString();
            });
            QTRY_COMPARE_WITH_TIMEOUT(readMarker(serviceDir, QStringLiteral("request")), QByteArray("/health"), 5000);
            QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(), 5000);
            QVERIFY2(reply->error() == QNetworkReply::NoError, qPrintable(reply->errorString()));
            QCOMPARE(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), 200);
            const auto response = QJsonDocument::fromJson(reply->readAll()).object();
            QCOMPARE(response.value(QStringLiteral("service")).toString(), service);
            reply->deleteLater();
        }

        mgr.stopAllServices();
        QVERIFY(!mgr.neteaseRunning());
        QVERIFY(!mgr.metingRunning());
        QTRY_VERIFY_WITH_TIMEOUT(
            !LocalBackendManager::isPortAccepting(QStringLiteral("127.0.0.1"), portA, 80)
            && !LocalBackendManager::isPortAccepting(QStringLiteral("127.0.0.1"), portB, 80),
            4000);
    }

    void detectPlaylistLinkIdAndBufferedRatioReset() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        AppSettings settings(dir.filePath(QStringLiteral("settings.json")));
        StreamCacheManager cache(dir.filePath(QStringLiteral("cache")));
        OnlineMusicService service(&settings, &cache);
        PlaybackEngine engine(std::make_unique<MockAudioOutput>());
        ThemeManager theme(&settings);
        PlaybackController player(&engine, &settings, &theme);
        OnlineMusicController ctrl(&service, &cache, &settings, &player, nullptr, nullptr, nullptr);

        QCOMPARE(ctrl.detectPlaylistLinkId(QStringLiteral("https://music.163.com/#/playlist?id=24381616")),
                 QStringLiteral("24381616"));
        QCOMPARE(ctrl.detectPlaylistLinkId(QStringLiteral("分享歌单 https://music.163.com/playlist?id=987654321")),
                 QStringLiteral("987654321"));
        QCOMPARE(ctrl.detectPlaylistLinkId(QStringLiteral("24381616")),
                 QStringLiteral("24381616"));
        // Short numeric queries (like album years) and plain keywords must NOT trigger playlist detection
        QVERIFY(ctrl.detectPlaylistLinkId(QStringLiteral("1989")).isEmpty());
        QVERIFY(ctrl.detectPlaylistLinkId(QStringLiteral("2025")).isEmpty());
        QVERIFY(ctrl.detectPlaylistLinkId(QStringLiteral("Jay Chou")).isEmpty());

        QCOMPARE(player.bufferedRatio(), 0.0);
        engine.stop();
        QCOMPARE(engine.bufferedRatio(), 0.0);
    }

    void qqMusicPlaylistAndPlaybackSupport() {
        const QString tencent = QStringLiteral("tencent");
        const QString netease = QStringLiteral("netease");
        const QString playlistId = QStringLiteral("123456");
        const QString qqLink = QStringLiteral("https://y.qq.com/n/ryqq/playlist/123456");
        const QByteArray directJson = R"({"code":0,"cdlist":[{"disstid":123456,"dissname":"QQ Favorites","nickname":"Curator","logo":"http://127.0.0.1/qq.jpg","desc":"Notes","songnum":3,"songlist":[{"songmid":"001TestSongMid","songname":"Night Song","singer":[{"name":"A. Singer"},{"name":"B Singer"}],"albumname":"Album","albummid":"004TestAlbum","interval":180,"sizeflac":1234},{"mid":"004AnotherMid","songname":"Another"},{"songid":"9902","songname":"Last"}]}]})";
        const auto direct = OnlineMusicService::parseQqPlaylistDetailJson(directJson);
        QVERIFY(direct.ok);
        QCOMPARE(direct.info.source, tencent);
        QCOMPARE(direct.info.id, playlistId);
        QCOMPARE(direct.info.name, QStringLiteral("QQ Favorites"));
        QCOMPARE(direct.info.creator, QStringLiteral("Curator"));
        QCOMPARE(direct.info.description, QStringLiteral("Notes"));
        QCOMPARE(direct.info.trackCount, 3);
        QCOMPARE(direct.tracks.size(), 3);
        QCOMPARE(direct.tracks[0].source, tencent);
        QCOMPARE(direct.tracks[0].remoteId, QStringLiteral("001TestSongMid"));
        QCOMPARE(direct.tracks[0].artist, QStringLiteral("A. Singer / B Singer"));
        QCOMPARE(direct.tracks[0].album, QStringLiteral("Album"));
        QCOMPARE(direct.tracks[0].remoteAlbumId, QStringLiteral("004TestAlbum"));
        QCOMPARE(direct.tracks[0].coverUrl, QStringLiteral("https://y.gtimg.cn/music/photo_new/T002R300x300M000004TestAlbum.jpg"));
        QCOMPARE(direct.tracks[0].durationMs, 180000);
        QCOMPARE(direct.tracks[0].formatBadge, QStringLiteral("Lossless"));
        QCOMPARE(direct.tracks[1].remoteId, QStringLiteral("004AnotherMid"));
        QCOMPARE(direct.tracks[2].remoteId, QStringLiteral("9902"));
        QCOMPARE(direct.tracks[2].formatBadge, QStringLiteral("Online"));

        std::atomic directAvailable{true};
        std::atomic metingStreamAvailable{true};
        std::atomic qqStreamAvailable{true};
        std::atomic searchableMatch{true};
        QString audioUrl;
        QString serverUrl;
        const QString qqPath = QStringLiteral("/qzone/fcg-bin/fcg_ucc_getcdinfo_byids_cp.fcg");
        const QString vkeyPath = QStringLiteral("/cgi-bin/musicu.fcg");
        LoopbackHttpServer server([&](const HttpReq& req) -> HttpResp {
            HttpResp response;
            const auto query = [&](const char* name) {
                return req.query.queryItemValue(QString::fromLatin1(name), QUrl::FullyDecoded);
            };
            if (req.path == qqPath && query("disstid") == playlistId
                && req.headers.value(QStringLiteral("referer")) == QStringLiteral("https://y.qq.com/")) {
                response.body = directAvailable ? directJson : QByteArray(R"({"code":0,"cdlist":[{"songlist":[]}]})");
            } else if (req.path == QStringLiteral("/meting") && query("server") == tencent) {
                if (query("type") == QStringLiteral("playlist") && query("id") == playlistId) {
                    response.body = R"([{"title":"Night Song","artist":["A. Singer","B Singer"],"url":"/meting?id=001TestSongMid"},{"title":"Second","author":"Solo","songmid":"A123B","source":"tencent"}])";
                } else if (query("type") == QStringLiteral("lrc") && query("id") == QStringLiteral("001TestSongMid")) {
                    response.body = R"({"lyric":"[00:00.00]Night","tlyric":"[00:00.00]Translation"})";
                } else if (query("type") == QStringLiteral("url") && query("id") == QStringLiteral("001TestSongMid") && metingStreamAvailable) {
                    response.body = QStringLiteral(R"({"url":"%1","type":"flac","br":920000})").arg(audioUrl).toUtf8();
                } else {
                    response.status = 404;
                }
            } else if (req.path == vkeyPath) {
                const QJsonObject request = QJsonDocument::fromJson(query("data").toUtf8()).object()
                    .value(QStringLiteral("req_0")).toObject();
                const QJsonObject params = request.value(QStringLiteral("param")).toObject();
                if (request.value(QStringLiteral("method")).toString() != QStringLiteral("CgiGetVkey")
                    || params.value(QStringLiteral("songmid")).toArray() != QJsonArray{QStringLiteral("001TestSongMid")}
                    || !req.headers.value(QStringLiteral("cookie")).isEmpty()) {
                    response.status = 400;
                } else {
                    response.body = QStringLiteral(R"({"code":0,"req_0":{"code":0,"data":{"sip":["%1/audio/"],"midurlinfo":[{"songmid":"001WrongMid","purl":"wrong.mp3"},{"songmid":"001TestSongMid","purl":"%2"}]}}})")
                        .arg(serverUrl, qqStreamAvailable ? QStringLiteral("original.mp3?vkey=test") : QString())
                        .toUtf8();
                }
            } else if (req.path == QStringLiteral("/cloudsearch") && query("type") == QStringLiteral("1")
                       && query("limit") == QStringLiteral("5") && query("keywords") == QStringLiteral("Night Song A. Singer / B Singer")) {
                response.body = searchableMatch
                    ? R"({"code":200,"result":{"songs":[{"id":50,"name":"Night Song","ar":[{"name":"Wrong Artist"}],"dt":180000},{"id":51,"name":"Night Song Live","ar":[{"name":"A Singer"},{"name":"B Singer"}],"dt":180000},{"id":52,"name":"Night Song","ar":[{"name":"A Singer"},{"name":"B Singer"}],"dt":184000},{"id":53,"name":"night song","ar":[{"name":"B Singer"},{"name":"A Singer"}],"dt":180500}]}})"
                    : R"({"code":200,"result":{"songs":[{"id":50,"name":"Night Song","ar":[{"name":"Wrong Artist"}],"dt":180000}]}})";
            } else if (req.path == QStringLiteral("/song/url/v1") && query("id") == QStringLiteral("53")) {
                response.body = QStringLiteral(R"({"code":200,"data":[{"id":53,"url":"%1","type":"flac","level":"lossless","br":999000}]})").arg(audioUrl).toUtf8();
            } else {
                response.status = 404;
            }
            return response;
        });
        QVERIFY(server.listen());
        serverUrl = server.baseUrl();
        audioUrl = serverUrl + QStringLiteral("/stream.flac");
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        AppSettings settings(dir.filePath(QStringLiteral("settings.json")));
        StreamCacheManager cache(dir.filePath(QStringLiteral("cache")));
        OnlineMusicService service(&settings, &cache);
        service.setQqApiBaseUrlForTesting(server.baseUrl());
        OnlineMusicController ctrl(&service, &cache, &settings, nullptr, nullptr, nullptr, nullptr);

        const QStringList qqLinks{
            qqLink,
            QStringLiteral("Share: (https://y.qq.com/n/ryqq_v2/playlist/123456?from=share)"),
            QStringLiteral("https://y.qq.com/n/yqq/playlist/123456.html"),
            QStringLiteral("https://y.qq.com/n/yqq/playsquare/123456.html"),
            QStringLiteral("https://i.y.qq.com/share/taoge.html?id=123456"),
            QStringLiteral("https://i.y.qq.com/share/taoge.html?tid=123456"),
            QStringLiteral("https://i.y.qq.com/share/taoge.html?disstid=123456"),
            QStringLiteral("https://c.y.qq.com/share?disstid=123456"),
            QStringLiteral("y.qq.com/n/ryqq/playlist/123456")
        };
        for (const QString& link : qqLinks) {
            const auto parsed = OnlineMusicService::parsePlaylistLink(link);
            QVERIFY2(parsed.isValid(), qPrintable(link));
            QCOMPARE(parsed.source, tencent);
            QCOMPARE(parsed.id, playlistId);
            QCOMPARE(ctrl.detectPlaylistLinkSource(link), tencent);
            QCOMPARE(ctrl.detectPlaylistLinkId(link), playlistId);
        }
        const QStringList neteaseLinks{
            playlistId, QStringLiteral("https://music.163.com/#/playlist?id=123456"),
            QStringLiteral("https://y.music.163.com/m/playlist?id=123456"),
            QStringLiteral("https://example.test/playlist/123456"), QStringLiteral("?id=123456")
        };
        for (const QString& link : neteaseLinks) {
            QCOMPARE(OnlineMusicService::extractPlaylistId(link), playlistId);
            QCOMPARE(ctrl.detectPlaylistLinkSource(link), netease);
        }
        QVERIFY(ctrl.detectPlaylistLinkId(QStringLiteral("123")).isEmpty());
        QVERIFY(ctrl.detectPlaylistLinkSource(QStringLiteral("https://y.qq.com/n/ryqq/songDetail/123456?id=123456")).isEmpty());

        // Direct playlist detail works with no user-configured catalog or Meting endpoint.
        ctrl.search(qqLink);
        QTRY_VERIFY(!ctrl.isBusy());
        QVERIFY(ctrl.inDetail());
        QCOMPARE(ctrl.detailSource(), tencent);
        QCOMPARE(ctrl.detailRemoteId(), playlistId);
        QCOMPARE(ctrl.detailTrackCount(), 3);
        QCOMPARE(server.requestCount(qqPath), 1);

        settings.setOnlineMetingApiUrl(server.baseUrl() + QStringLiteral("/meting"));
        directAvailable = false;
        ctrl.openPlaylist(playlistId, {}, {}, {}, {}, tencent);
        QTRY_VERIFY(!ctrl.isBusy());
        QCOMPARE(ctrl.detailSource(), tencent);
        QCOMPARE(ctrl.detailTrackCount(), 2);
        auto* detail = qobject_cast<OnlineTrackListModel*>(ctrl.detailTracksModel());
        QVERIFY(detail);
        QCOMPARE(detail->tracks().first().remoteId, direct.tracks.first().remoteId);
        QCOMPARE(detail->tracks().first().artist, direct.tracks.first().artist);
        QCOMPARE(detail->tracks().first().source, tencent);

        const auto meting = OnlineMusicService::parseMetingTracksJson(
            "[{\"source\":\"tencent\",\"artist\":\"Solo\",\"lrc\":\"https://example.test/lrc/00Ab123.mp3\"}]");
        QCOMPARE(meting.size(), 1);
        QCOMPARE(meting.first().source, tencent);
        QCOMPARE(meting.first().remoteId, QStringLiteral("00Ab123"));

        OnlineLyricsResult lyrics;
        service.fetchLyrics(direct.tracks.first().remoteId,
                            [&](OnlineLyricsResult result) { lyrics = std::move(result); }, tencent);
        QTRY_VERIFY(lyrics.ok);
        QCOMPARE(lyrics.sourceLabel, QStringLiteral("QQ Music LRC"));
        QCOMPARE(lyrics.tlyric, QStringLiteral("[00:00.00]Translation"));

        const QString lossless = QStringLiteral("lossless");
        auto stream = service.resolveStreamBlocking(direct.tracks.first(), lossless);
        QVERIFY2(stream.ok, qPrintable(stream.error));
        QCOMPARE(stream.streamUrl, audioUrl);
        QCOMPARE(stream.backendUsed, QStringLiteral("meting"));
        QCOMPARE(server.requestCount(vkeyPath), 0);
        QCOMPARE(server.requestCount(QStringLiteral("/cloudsearch")), 0);

        metingStreamAvailable = false;
        stream = service.resolveStreamBlocking(direct.tracks.first(), lossless);
        QVERIFY2(stream.ok, qPrintable(stream.error));
        QCOMPARE(stream.backendUsed, tencent);
        QCOMPARE(stream.streamUrl, serverUrl + QStringLiteral("/audio/original.mp3?vkey=test"));
        QCOMPARE(stream.formatBadge, QStringLiteral("MP3"));
        QCOMPARE(server.requestCount(vkeyPath), 1);

        qqStreamAvailable = false;
        settings.setOnlineNeteaseApiUrl(server.baseUrl());
        stream = service.resolveStreamBlocking(direct.tracks.first(), lossless);
        QVERIFY2(stream.ok, qPrintable(stream.error));
        QCOMPARE(stream.backendUsed, netease);
        QCOMPARE(stream.qualityResolved, lossless);
        QCOMPARE(stream.streamUrl, audioUrl);
        QCOMPARE(server.requestCount(QStringLiteral("/song/url/v1")), 1);

        searchableMatch = false;
        stream = service.resolveStreamBlocking(direct.tracks.first(), lossless);
        QVERIFY(!stream.ok);
        QCOMPARE(stream.error, OnlineMusicService::tr("No playable QQ Music stream was found."));
        QCOMPARE(server.requestCount(QStringLiteral("/song/url/v1")), 1);
    }

    void onlineCoverHashPersistenceAcrossTrackSwitches() {
        const QByteArray coverA = makeSolidJpeg(Qt::red, 96);
        const QByteArray coverB = makeSolidJpeg(Qt::blue, 96);
        QSemaphore releaseFirstCover;
        LoopbackHttpServer server([&](const HttpReq& req) -> HttpResp {
            HttpResp response;
            if (req.path == QStringLiteral("/a.jpg")) {
                if (!releaseFirstCover.tryAcquire(1, 5000)) {
                    response.status = 503;
                    return response;
                }
                response.contentType = "image/jpeg";
                response.body = coverA;
            } else if (req.path == QStringLiteral("/b.jpg")) {
                response.contentType = "image/jpeg";
                response.body = coverB;
            } else {
                response.body = R"({"code":200,"lrc":{"lyric":"[00:00.00]Test"}})";
            }
            return response;
        });
        QVERIFY(server.listen());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        AppSettings settings(dir.filePath(QStringLiteral("settings.json")));
        settings.setOnlineNeteaseApiUrl(server.baseUrl());
        LibraryDatabase db;
        QVERIFY(db.open(QStringLiteral(":memory:")));
        CoverArtProvider covers(dir.filePath(QStringLiteral("covers")));
        StreamCacheManager cache(dir.filePath(QStringLiteral("cache")));
        OnlineMusicService service(&settings, &cache);
        PlaybackEngine engine(std::make_unique<MockAudioOutput>());
        ThemeManager theme(&settings);
        PlaybackController player(&engine, &settings, &theme);
        LibraryController library(&db, nullptr, &covers, &settings, &player);
        OnlineMusicController ctrl(&service, &cache, &settings, &player, &library, nullptr, &covers);
        connect(&engine, &PlaybackEngine::currentTrackChanged, &ctrl,
                [&ctrl](const TrackInfo& track, int) { ctrl.onCurrentTrackChanged(track); });

        TrackInfo first;
        first.source = QStringLiteral("netease");
        first.remoteId = QStringLiteral("123");
        first.title = QStringLiteral("First");
        first.coverUrl = server.baseUrl() + QStringLiteral("/a.jpg");
        TrackInfo second = first;
        second.remoteId = QStringLiteral("456");
        second.title = QStringLiteral("Second");
        second.coverUrl = server.baseUrl() + QStringLiteral("/b.jpg");

        emit engine.currentTrackChanged(first, 0);
        emit engine.trackStartedPlayback(first);
        QTRY_COMPARE(server.requestCount(QStringLiteral("/a.jpg")), 1);
        emit engine.currentTrackChanged(second, 1);
        releaseFirstCover.release();

        auto coverFor = [&](const TrackInfo& track) {
            TrackInfo row;
            return db.findOnlineTrack(track.source, track.remoteId, row) ? row.coverHash : QString();
        };
        QTRY_VERIFY(!coverFor(first).isEmpty());
        QTRY_VERIFY(player.trackCoverUrl().startsWith(QStringLiteral("image://cover/")));
        // The cover for the active track arrived before playback created its history row.
        emit engine.trackStartedPlayback(second);
        QTRY_VERIFY(!coverFor(second).isEmpty());
        QVERIFY(coverFor(first) != coverFor(second));
        QVERIFY(player.trackCoverUrl().contains(coverFor(second)));

        const auto recent = library.recentTracksSummary();
        QCOMPARE(recent.size(), 2);
        for (const auto& item : recent) {
            const auto row = item.toMap();
            const TrackInfo& track = row.value(QStringLiteral("remoteId")).toString() == first.remoteId ? first : second;
            QCOMPARE(row.value(QStringLiteral("coverHash")).toString(), coverFor(track));
        }

        emit engine.currentTrackChanged(first, 0);
        QVERIFY(player.trackCoverUrl().contains(coverFor(first)));
        ctrl.trimMemory();
        covers.clearRamCache();
        emit engine.currentTrackChanged(first, 0);
        QVERIFY(player.trackCoverUrl().contains(coverFor(first)));
        QCOMPARE(server.requestCount(QStringLiteral("/a.jpg")), 1);
    }

    void discoverParsersAndFallbackEndpoints() {
        enum EndpointMode { Offline, Primary, Secondary, Toplist, Slim };
        std::atomic mode{Offline};
        LoopbackHttpServer server([&](const HttpReq& req) -> HttpResp {
            HttpResp response;
            const auto endpoint = mode.load();
            const QString path = req.path;
            const QString id = req.query.queryItemValue(QStringLiteral("id"));
            if (path.startsWith(QStringLiteral("/search/hot"))) {
                response.body = R"({"code":200,"data":[{"searchWord":"Must not be requested"}]})";
            } else if (endpoint == Primary && path == QStringLiteral("/personalized")) {
                response.body = R"({"code":200,"result":[{"id":123456,"name":"Impressionist Mix","coverImgUrl":"//127.0.0.1/recommended.jpg","trackCount":15}]})";
            } else if (endpoint == Primary && path == QStringLiteral("/personalized/newsong")) {
                response.body = R"({"code":200,"result":[{"song":{"id":9001,"name":"Arabesque","duration":180000,"artists":[{"id":1,"name":"Claude"}],"hrMusic":{"sr":96000}}}]})";
            } else if (endpoint == Secondary && path == QStringLiteral("/top/playlist")) {
                response.body = R"({"code":200,"playlists":[{"id":654321,"name":"Top Playlists","picUrl":"http://127.0.0.1/top.jpg","trackCount":40}]})";
            } else if (endpoint == Secondary && path == QStringLiteral("/top/song")) {
                response.body = R"({"code":200,"data":[{"id":9002,"name":"Pavane"}]})";
            } else if (endpoint == Toplist && path == QStringLiteral("/toplist")) {
                response.body = R"({"code":200,"list":[{"id":334455,"name":"Top Chart","coverImgUrl":"http://127.0.0.1/chart.jpg","trackCount":2,"playCount":22,"description":"Chart"}]})";
            } else if (endpoint == Slim && path == QStringLiteral("/cloudsearch")
                       && req.query.queryItemValue(QStringLiteral("type")) == QStringLiteral("1000")
                       && req.query.queryItemValue(QStringLiteral("keywords"), QUrl::FullyDecoded) == QStringLiteral("\u7CBE\u9009")
                       && req.query.queryItemValue(QStringLiteral("offset")) == QStringLiteral("0")) {
                response.body = R"({"code":200,"result":{"playlists":[{"id":111222,"name":"Curated Search"}]}})";
            } else if ((endpoint == Slim && id == QStringLiteral("3779629")) || id == QStringLiteral("111222")) {
                if (path == QStringLiteral("/playlist/detail")) {
                    response.body = R"({"code":200,"playlist":{"id":111222,"trackCount":2,"tracks":[{"id":9003,"name":"Chart Song"},{"id":9004,"name":"Another Song"}]}})";
                } else {
                    response.status = 404;
                }
            } else {
                response.status = 404;
            }
            return response;
        });
        QVERIFY(server.listen());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        AppSettings settings(dir.filePath(QStringLiteral("settings.json")));
        StreamCacheManager cache(dir.filePath(QStringLiteral("cache")));
        OnlineMusicService service(&settings, &cache);
        service.setQqApiBaseUrlForTesting(server.baseUrl());
        PlaybackEngine engine(std::make_unique<MockAudioOutput>());
        ThemeManager theme(&settings);
        PlaybackController player(&engine, &settings, &theme);
        OnlineMusicController ctrl(&service, &cache, &settings, &player, nullptr, nullptr, nullptr);
        auto* recMdl = qobject_cast<OnlinePlaylistListModel*>(ctrl.recommendedPlaylistsModel());
        auto* newMdl = qobject_cast<OnlineTrackListModel*>(ctrl.newSongsModel());
        QVERIFY(recMdl && newMdl);

        ctrl.ensureDiscoverLoaded();
        QCOMPARE(server.requestCount(QStringLiteral("/")), 0);
        QVERIFY(!ctrl.discoverLoaded());
        QVERIFY(!ctrl.discoverLoading());

        settings.setOnlineNeteaseApiUrl(server.baseUrl());
        ctrl.ensureDiscoverLoaded();
        QTRY_VERIFY_WITH_TIMEOUT(!ctrl.discoverLoading(), 4000);
        QVERIFY(!ctrl.discoverLoaded());
        QVERIFY(!ctrl.discoverError().isEmpty());
        QCOMPARE(recMdl->count(), 0);
        QCOMPARE(newMdl->count(), 0);

        // A cold-start failure must recover without a manual refresh.
        mode = Primary;
        QTRY_VERIFY_WITH_TIMEOUT(ctrl.discoverLoaded() && !ctrl.discoverLoading(), 5000);
        QCOMPARE(recMdl->count(), 1);
        QCOMPARE(recMdl->data(recMdl->index(0), OnlinePlaylistListModel::CoverUrlRole).toString(),
                 QStringLiteral("https://127.0.0.1/recommended.jpg"));
        QCOMPARE(newMdl->count(), 1);
        QCOMPARE(newMdl->tracks().first().title, QStringLiteral("Arabesque"));
        QCOMPARE(newMdl->tracks().first().artist, QStringLiteral("Claude"));
        QCOMPARE(newMdl->tracks().first().formatBadge, QStringLiteral("Hi-Res"));

        if (!LocalBackendManager::findNodeExecutable().isEmpty()) {
            QFile entry(dir.filePath(QStringLiteral("server.js")));
            QVERIFY(entry.open(QIODevice::WriteOnly));
            entry.close();
            settings.setOnlineNeteaseServiceDir(dir.path());
            settings.setOnlineAutoStartLocalServices(true);
            LocalBackendManager manager(&settings);
            OnlineMusicController readyCtrl(&service, &cache, &settings, nullptr, nullptr, nullptr, nullptr);
            readyCtrl.setLocalBackendManager(&manager);
            manager.startConfiguredServices();
            QVERIFY(manager.neteaseRunning());
            QTRY_VERIFY(readyCtrl.discoverLoaded());
        }

        mode = Secondary;
        ctrl.refreshDiscover();
        QTRY_VERIFY_WITH_TIMEOUT(!ctrl.discoverLoading(), 4000);
        QVERIFY(ctrl.discoverLoaded());
        QCOMPARE(recMdl->data(recMdl->index(0), OnlinePlaylistListModel::PlaylistIdRole).toString(), QStringLiteral("654321"));
        QCOMPARE(recMdl->data(recMdl->index(0), OnlinePlaylistListModel::CoverUrlRole).toString(),
                 QStringLiteral("http://127.0.0.1/top.jpg"));
        QCOMPARE(newMdl->tracks().first().title, QStringLiteral("Pavane"));

        mode = Toplist;
        ctrl.refreshDiscover();
        QTRY_VERIFY_WITH_TIMEOUT(!ctrl.discoverLoading(), 4000);
        QVERIFY(ctrl.discoverLoaded());
        QCOMPARE(recMdl->count(), 1);
        QCOMPARE(recMdl->data(recMdl->index(0), OnlinePlaylistListModel::DescriptionRole).toString(), QStringLiteral("Chart"));
        QCOMPARE(recMdl->data(recMdl->index(0), OnlinePlaylistListModel::PlayCountRole).toLongLong(), 22);
        QCOMPARE(newMdl->count(), 0);

        mode = Slim;
        ctrl.refreshDiscover();
        QTRY_VERIFY_WITH_TIMEOUT(!ctrl.discoverLoading(), 4000);
        QVERIFY(ctrl.discoverLoaded());
        QVERIFY(ctrl.discoverError().isEmpty());
        QVERIFY(ctrl.hotSearches().isEmpty());
        QCOMPARE(server.requestCount(QStringLiteral("/search/hot")), 0);
        QCOMPARE(recMdl->data(recMdl->index(0), OnlinePlaylistListModel::PlaylistIdRole).toString(), QStringLiteral("111222"));
        QCOMPARE(newMdl->tracks().first().title, QStringLiteral("Chart Song"));

        QVector<TrackInfo> limited;
        bool limitedDone = false;
        service.fetchNewSongs(1, [&](bool ok, QVector<TrackInfo> tracks, const QString&) {
            if (ok) limited = std::move(tracks);
            limitedDone = true;
        });
        QTRY_VERIFY(limitedDone);
        QCOMPARE(limited.size(), 1);
        QCOMPARE(limited.first().remoteId, QStringLiteral("9003"));

        ctrl.playPlaylistById(QStringLiteral("111222"));
        QTRY_COMPARE(player.queueCount(), 2);
        QVERIFY(!ctrl.inDetail());
        QCOMPARE(server.requestCount(QStringLiteral("/search/hot")), 0);

        ctrl.openPlaylist(QStringLiteral("111222"));
        auto* detailMdl = qobject_cast<OnlineTrackListModel*>(ctrl.detailTracksModel());
        QVERIFY(detailMdl);
        QTRY_COMPARE(detailMdl->count(), 2);
        ctrl.downloadSelectedDetail({-1, 1, 1, 2});
        QTRY_COMPARE(ctrl.activeDownloadCount(), 0);
        const auto tasks = ctrl.downloadTasks();
        QCOMPARE(tasks.size(), 1);
        const auto selected = tasks.first().toMap().value(QStringLiteral("trackMap")).toMap();
        QCOMPARE(selected.value(QStringLiteral("remoteId")).toString(), QStringLiteral("9004"));
        ctrl.closeDetail();

        // Memory hygiene: search -> switching category clears previous category model; opening/closing detail clears detail tracks
        ctrl.search(QStringLiteral("Debussy"), QStringLiteral("songs"));
        auto* songsMdl = qobject_cast<OnlineTrackListModel*>(ctrl.songsModel());
        auto* albumsMdl = qobject_cast<OnlineAlbumListModel*>(ctrl.albumsModel());
        QVERIFY(songsMdl && albumsMdl);

        ctrl.openAlbum(QStringLiteral("2"), QStringLiteral("Piano Works"), QStringLiteral("Claude"));
        ctrl.closeDetail();
        QVERIFY(!ctrl.inDetail());
        QCOMPARE(detailMdl->count(), 0);

        ctrl.search(QStringLiteral(""), QStringLiteral("songs"));
        ctrl.trimMemory();
        QCOMPARE(songsMdl->count(), 0);
        QCOMPARE(albumsMdl->count(), 0);

        // Seamless local-lossless upgrade resolution in OnlineMusicController
        LibraryDatabase db;
        QVERIFY(db.open(QStringLiteral(":memory:")));
        CoverArtProvider covers(dir.filePath(QStringLiteral("covers")));
        LibraryScanner scanner(&db, &covers);
        LibraryController libCtrl(&db, &scanner, &covers, &settings, &player);
        OnlineMusicController unifiedCtrl(&service, &cache, &settings, &player, &libCtrl, nullptr, &covers);

        const QString dlDir = dir.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir().mkpath(dlDir));
        const QString dlWav = QDir(dlDir).filePath(QStringLiteral("9001.wav"));
        {
            // Minimal valid 44-byte WAV header + 0.1s PCM
            QFile wf(dlWav);
            QVERIFY(wf.open(QIODevice::WriteOnly));
            const uint32_t sr = 44100;
            const uint32_t dataBytes = 4410 * 2 * 2;
            const uint32_t riffSize = 36 + dataBytes;
            const uint32_t byteRate = sr * 4;
            QByteArray hdr;
            hdr.append("RIFF");
            hdr.append(reinterpret_cast<const char*>(&riffSize), 4);
            hdr.append("WAVEfmt ");
            const uint32_t fmtSize = 16;
            const uint16_t pcmFmt = 1, ch = 2, blkAlign = 4, bits = 16;
            hdr.append(reinterpret_cast<const char*>(&fmtSize), 4);
            hdr.append(reinterpret_cast<const char*>(&pcmFmt), 2);
            hdr.append(reinterpret_cast<const char*>(&ch), 2);
            hdr.append(reinterpret_cast<const char*>(&sr), 4);
            hdr.append(reinterpret_cast<const char*>(&byteRate), 4);
            hdr.append(reinterpret_cast<const char*>(&blkAlign), 2);
            hdr.append(reinterpret_cast<const char*>(&bits), 2);
            hdr.append("data");
            hdr.append(reinterpret_cast<const char*>(&dataBytes), 4);
            hdr.append(QByteArray(static_cast<int>(dataBytes), '\0'));
            wf.write(hdr);
        }

        // Favorite online track 9001, then ingest downloaded local file with upgrade
        QVariantMap onlineMap;
        onlineMap.insert(QStringLiteral("source"), QStringLiteral("netease"));
        onlineMap.insert(QStringLiteral("remoteId"), QStringLiteral("9001"));
        onlineMap.insert(QStringLiteral("title"), QStringLiteral("Arabesque"));
        onlineMap.insert(QStringLiteral("artist"), QStringLiteral("Claude"));
        onlineMap.insert(QStringLiteral("durationMs"), 100);
        QVERIFY(libCtrl.toggleTrackFavorite(onlineMap));
        QVERIFY(libCtrl.ingestDownloadedTrack(dlWav, QStringLiteral("netease"), QStringLiteral("9001")));

        // Discover newSongs on unifiedCtrl automatically reflects "done" downloadStatus and plays upgraded local track
        mode = Primary;
        unifiedCtrl.refreshDiscover();
        QTRY_VERIFY_WITH_TIMEOUT(!unifiedCtrl.discoverLoading() && unifiedCtrl.discoverLoaded(), 4000);
        auto* uNewMdl = qobject_cast<OnlineTrackListModel*>(unifiedCtrl.newSongsModel());
        QVERIFY(uNewMdl != nullptr);
        QCOMPARE(uNewMdl->count(), 1);
        QCOMPARE(uNewMdl->data(uNewMdl->index(0), OnlineTrackListModel::DownloadStatusRole).toString(),
                 QStringLiteral("done"));
        unifiedCtrl.playNewSongAt(0);
        QTRY_VERIFY_WITH_TIMEOUT(!player.trackIsOnline() && player.trackFilePath().endsWith(QStringLiteral("9001.wav")), 3000);
        engine.stop();
    }
};

#ifndef Q_MOC_RUN
void TestOnlineMusic::qqDirectSearchDetailAndAggregateMerge() {
    const QString tencent = QStringLiteral("tencent");
    const QString netease = QStringLiteral("netease");
    const QString all = QStringLiteral("all");
    const QString songMid = QStringLiteral("000NQDjk4BA0W3");
    const QString albumMid = QStringLiteral("004MGitN0zEHpb");
    const QString artistMid = QStringLiteral("0025NhlN2yWrP4");
    const QString albumCover = QStringLiteral("https://y.gtimg.cn/music/photo_new/T002R300x300M000") + albumMid + QStringLiteral(".jpg");
    const QString artistCover = QStringLiteral("https://y.gtimg.cn/music/photo_new/T001R300x300M000") + artistMid + QStringLiteral(".jpg");
    const QString musicu = QStringLiteral("/cgi-bin/musicu.fcg");
    const QString searchCp = QStringLiteral("/soso/fcgi-bin/search_for_qq_cp");
    const QString smartbox = QStringLiteral("/splcloud/fcgi-bin/smartbox_new.fcg");
    const QString playlistSearch = QStringLiteral("/soso/fcgi-bin/client_music_search_songlist");
    const QString lyricPath = QStringLiteral("/lyric/fcgi-bin/fcg_query_lyric_new.fcg");
    const QString cloudsearch = QStringLiteral("/cloudsearch");
    const QString referer = QStringLiteral("https://y.qq.com/");
    const QString playlistReferer = QStringLiteral("https://y.qq.com/portal/search.html");
    const QString query = QStringLiteral("周杰伦 暗号");
    const QString artistQuery = QStringLiteral("周杰伦 相关歌手");
    const QString qqFails = QStringLiteral("QQ fails");
    const QString qqInvalid = QStringLiteral("QQ invalid response");
    const QByteArray song = R"({"mid":"000NQDjk4BA0W3","name":"暗号","singer":[{"name":"周杰伦","mid":"0025NhlN2yWrP4"}],"album":{"name":"八度空间","mid":"004MGitN0zEHpb"},"interval":268,"file":{"size_flac":29000000,"size_320mp3":10240000}})";
    const QByteArray playlistRow = R"({"dissid":87654321,"dissname":"<em>Hits</em>&nbsp;&amp; Favorites","creator":{"name":"A &quot;Fan&quot;"},"imgurl":"http://qpic.y.qq.com/music/playlist.jpg","song_count":20,"listennum":4300000000,"introduction":"&lt;精选&gt; &#39;02"})";
    const QByteArray cover = R"json({"id":803,"name":"暗号 (翻唱)","ar":[{"name":"Cover Singer"}]})json";
    std::atomic_bool qqPrimaryFails{false};
    std::atomic_bool smartboxFails{false};
    std::atomic_bool neteaseFails{false};

    LoopbackHttpServer server([&](const HttpReq& request) -> HttpResp {
        HttpResp response;
        const auto param = [&](const QString& key) {
            return request.query.queryItemValue(key, QUrl::FullyDecoded);
        };
        const bool qqReferer = request.headers.value(QStringLiteral("referer")) == referer;
        if (request.method == QStringLiteral("GET") && (request.path == searchCp || request.path == smartbox
                                                       || request.path == playlistSearch)) {
            const QString keyword = param(request.path == searchCp ? QStringLiteral("w")
                : request.path == smartbox ? QStringLiteral("key") : QStringLiteral("query"));
            if (qqPrimaryFails || keyword == qqFails || (request.path == smartbox && smartboxFails)) {
                response.status = 500;
                return response;
            }
            if (keyword == qqInvalid) {
                response.body = R"({"code":0,"data":{"song":{"list":{}}}})";
            } else if (request.path == searchCp && qqReferer) {
                if (param(QStringLiteral("t")) == QStringLiteral("0")) {
                    QByteArray singers = R"({"name":"<em>周杰伦</em>","mid":"0025NhlN2yWrP4"})";
                    if (keyword == artistQuery) {
                        singers += R"(,{"name":"Featured Singer","mid":"featured"},{"name":"Featured Singer","mid":"featured"})";
                    }
                    response.body = R"({"code":0,"data":{"zhida":{"type":2,"singermid":"0025NhlN2yWrP4","singername":"周杰伦","albumnum":15,"songnum":300},"song":{"list":[{"songmid":"000NQDjk4BA0W3","songname":"<span class=\"highlight\">暗</span><em>号</em>","singer":[)"
                        + singers + R"(],"albumname":"八度空间","albummid":"004MGitN0zEHpb","interval":268,"sizeflac":29000000}]}}})";
                } else if (param(QStringLiteral("t")) == QStringLiteral("8")) {
                    response.body = R"({"code":0,"data":{"album":{"list":[{"albumMID":"004MGitN0zEHpb","albumName":"八度空间","singerName":"周杰伦","singerMID":"0025NhlN2yWrP4","publicTime":"2002-07-18","song_count":10}]}}})";
                }
            } else if (request.path == smartbox && qqReferer) {
                const QByteArray portraitId = keyword == artistQuery ? QByteArray("Portrait") : artistMid.toLatin1();
                response.body = R"({"code":0,"data":{"singer":{"itemlist":[{"mid":"0025NhlN2yWrP4","name":"<em>周杰伦</em>","pic":"http://y.gtimg.cn/music/photo_new/T001R150x150M000)"
                    + portraitId + R"(.jpg"}]}}})";
            } else if (request.path == playlistSearch
                       && request.headers.value(QStringLiteral("referer")) == playlistReferer) {
                QByteArray row = playlistRow;
                if (param(QStringLiteral("page_no")) == QStringLiteral("2")) {
                    row.replace("&#39;02", "&#39;02 \xe5\xbe.&#46;&#46;");
                }
                response.body = R"({"code":0,"data":{"list":[)" + row + "]}}";
            }
        } else if (request.path == musicu && request.method == QStringLiteral("POST") && qqReferer) {
            const auto payload = QJsonDocument::fromJson(request.body).object();
            const auto comm = payload.value(QStringLiteral("comm")).toObject();
            const auto rpc = payload.value(QStringLiteral("req")).toObject();
            const auto params = rpc.value(QStringLiteral("param")).toObject();
            const auto info = payload.value(QStringLiteral("info")).toObject();
            const auto infoParams = info.value(QStringLiteral("param")).toObject();
            const auto module = info.value(QStringLiteral("module")).toString();
            const auto songList = payload.value(QStringLiteral("songs")).toObject();
            const auto songParams = songList.value(QStringLiteral("param")).toObject();
            if (rpc.value(QStringLiteral("method")).toString() == QStringLiteral("DoSearchForQQMusicDesktop")) {
                QByteArray category;
                QByteArray rows;
                switch (params.value(QStringLiteral("search_type")).toInt(-1)) {
                case 0:
                    category = "song";
                    rows = song;
                    break;
                case 1:
                    category = "singer";
                    rows = R"({"singerMID":"0025NhlN2yWrP4","singerName":"周杰伦","singerPic":"http://y.gtimg.cn/music/photo_new/T001R150x150M0000025NhlN2yWrP4.jpg","albumNum":15,"songNum":300})";
                    break;
                case 2:
                    category = "album";
                    rows = R"({"albumMID":"004MGitN0zEHpb","albumName":"八度空间","singer_list":[{"name":"周杰伦"}],"singerMID":"0025NhlN2yWrP4","albumPic":"http://qpic.y.qq.com/music/album.jpg","publicTime":"2002-07-18","song_count":10})";
                    break;
                case 3:
                    category = "songlist";
                    rows = playlistRow;
                    break;
                }
                if (!category.isEmpty()) {
                    response.body = params.value(QStringLiteral("query")).toString() == qqFails
                        ? QByteArray(R"({"code":0,"req":{"code":2001,"data":{"body":{"song":{"list":[]}}}}})")
                        : R"({"code":0,"req":{"code":0,"data":{"body":{")" + category + R"(":{"list":[)" + rows + "]}}}}}";
                }
            } else if (comm.value(QStringLiteral("ct")).toInt() == 24
                       && module == QStringLiteral("music.musichallAlbum.AlbumInfoServer")
                       && info.value(QStringLiteral("method")).toString() == QStringLiteral("GetAlbumDetail")
                       && infoParams.value(QStringLiteral("albumMid")).toString() == albumMid
                       && songList.value(QStringLiteral("method")).toString() == QStringLiteral("GetAlbumSongList")
                       && songParams.value(QStringLiteral("albumMid")).toString() == albumMid) {
                response.body = R"({"code":0,"info":{"code":0,"data":{"basicInfo":{"albumMid":"004MGitN0zEHpb","albumName":"八度空间","publishDate":"2002-07-18","desc":"Notes &amp; credits"},"singer":{"singerList":[{"singerMid":"0025NhlN2yWrP4","singerName":"周杰伦"}]}}},"songs":{"code":0,"data":{"songList":[{"songInfo":{"mid":"000NQDjk4BA0W3","title":"暗号","singer":[{"mid":"0025NhlN2yWrP4","name":"周杰伦"}],"interval":268}}]}}})";
            } else if (comm.value(QStringLiteral("ct")).toInt() == 24
                       && module == QStringLiteral("music.musichallSinger.SingerInfoInter")
                       && info.value(QStringLiteral("method")).toString() == QStringLiteral("GetSingerDetail")
                       && infoParams.value(QStringLiteral("singer_mids")).toArray() == QJsonArray{artistMid}
                       && songList.value(QStringLiteral("method")).toString() == QStringLiteral("GetSingerSongList")
                       && songParams.value(QStringLiteral("singerMid")).toString() == artistMid) {
                response.body = R"({"code":0,"info":{"code":0,"data":{"singer_list":[{"basic_info":{"singer_mid":"0025NhlN2yWrP4","singer_pmid":"002AlternateCover","name":"周杰伦"},"ex_info":{"desc":"Singer &amp; songwriter"}}]}},"songs":{"code":0,"data":{"songList":[)"
                    + song + "]}}}";
            }
        } else if (request.path == lyricPath && request.method == QStringLiteral("GET") && qqReferer
                   && param(QStringLiteral("format")) == QStringLiteral("json")
                   && param(QStringLiteral("nobase64")) == QStringLiteral("1")
                   && param(QStringLiteral("g_tk")) == QStringLiteral("5381")) {
            if (param(QStringLiteral("songmid")) == songMid) {
                response.body = R"({"code":0,"lyric":"[00:00.00]It&apos;s 暗号","trans":"[00:00.00]A &amp; B"})";
            } else if (param(QStringLiteral("songmid")) == QStringLiteral("empty")) {
                response.body = R"({"code":0,"lyric":" "})";
            }
        } else if (request.path == QStringLiteral("/meting") && param(QStringLiteral("server")) == tencent
                   && param(QStringLiteral("type")) == QStringLiteral("lrc")) {
            response.body = R"({"lyric":"[00:00.00]Meting fallback"})";
        } else if (request.path == QStringLiteral("/meting") && param(QStringLiteral("server")) == tencent
                   && param(QStringLiteral("type")) == QStringLiteral("search") && param(QStringLiteral("id")) == qqFails) {
            response.body = R"([{"id":"meting-song","title":"Meting search fallback"}])";
        } else if (request.path == cloudsearch) {
            if (neteaseFails) {
                response.status = 500;
                return response;
            }
            if (param(QStringLiteral("type")) == QStringLiteral("10")) {
                response.body = R"({"code":200,"result":{"albums":[{"id":51,"name":"Other album"},{"id":52,"name":"八度空间"},{"id":51,"name":"Other album"}]}})";
            } else {
                response.body = R"({"code":200,"result":{"songs":[)" + cover + "," + cover + "]}}";
            }
        }
        if (response.body.isEmpty()) response.status = 404;
        return response;
    });
    QVERIFY(server.listen());
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString config = dir.filePath(QStringLiteral("settings.json"));
    AppSettings settings(config);
    OnlineMusicService service(&settings, nullptr);
    service.setQqApiBaseUrlForTesting(server.baseUrl());

    bool done = false;
    bool ok = false;
    QString error;
    QVector<TrackInfo> tracks;
    const auto captureSongs = [&](bool success, QVector<TrackInfo> result, QString message) {
        ok = success;
        tracks = std::move(result);
        error = std::move(message);
        done = true;
    };
    service.searchSongs(query, 10, 20, captureSongs, tencent);
    QTRY_VERIFY(done);
    QVERIFY2(ok, qPrintable(error));
    QCOMPARE(tracks.size(), 1);
    QCOMPARE(tracks.first().remoteId, songMid);
    QCOMPARE(tracks.first().title, QStringLiteral("暗号"));
    QCOMPARE(tracks.first().artist, QStringLiteral("周杰伦"));
    QCOMPARE(tracks.first().album, QStringLiteral("八度空间"));
    QCOMPARE(tracks.first().remoteArtistId, artistMid);
    QCOMPARE(tracks.first().remoteAlbumId, albumMid);
    QCOMPARE(tracks.first().coverUrl, albumCover);
    QCOMPARE(tracks.first().durationMs, 268000);
    QCOMPARE(tracks.first().formatBadge, QStringLiteral("Lossless"));
    QCOMPARE(tracks.first().source, tencent);
    QCOMPARE(server.requestCount(musicu), 0);
    const auto primaryRequest = server.requests().first();
    QCOMPARE(primaryRequest.method, QStringLiteral("GET"));
    QCOMPARE(primaryRequest.path, searchCp);
    QCOMPARE(primaryRequest.headers.value(QStringLiteral("referer")), referer);
    QCOMPARE(primaryRequest.query.queryItemValue(QStringLiteral("w"), QUrl::FullyDecoded), query);
    QCOMPARE(primaryRequest.query.queryItemValue(QStringLiteral("t")), QStringLiteral("0"));
    QCOMPARE(primaryRequest.query.queryItemValue(QStringLiteral("n")), QStringLiteral("10"));
    QCOMPARE(primaryRequest.query.queryItemValue(QStringLiteral("perpage")), QStringLiteral("10"));
    QCOMPARE(primaryRequest.query.queryItemValue(QStringLiteral("p")), QStringLiteral("3"));
    QCOMPARE(primaryRequest.query.queryItemValue(QStringLiteral("g_tk")), QStringLiteral("5381"));
    QCOMPARE(primaryRequest.query.queryItemValue(QStringLiteral("zhidaqu")), QStringLiteral("1"));
    QCOMPARE(primaryRequest.query.queryItemValue(QStringLiteral("catZhida")), QStringLiteral("1"));

    qqPrimaryFails = true;
    done = false;
    service.searchSongs(query, 10, 20, captureSongs, tencent);
    QTRY_VERIFY(done);
    QVERIFY2(ok, qPrintable(error));
    QCOMPARE(tracks.size(), 1);
    QCOMPARE(tracks.first().remoteId, songMid);
    QCOMPARE(tracks.first().formatBadge, QStringLiteral("Lossless"));
    QCOMPARE(server.requestCount(searchCp), 2);
    QCOMPARE(server.requestCount(musicu), 1);
    const auto request = server.requests().last();
    QCOMPARE(request.path, musicu);
    QCOMPARE(request.method, QStringLiteral("POST"));
    QCOMPARE(request.headers.value(QStringLiteral("content-type")), QStringLiteral("application/json; charset=utf-8"));
    QCOMPARE(request.headers.value(QStringLiteral("user-agent")), QStringLiteral("Virela/2.0"));
    const auto search = QJsonDocument::fromJson(request.body).object();
    const auto rpc = search.value(QStringLiteral("req")).toObject();
    const auto searchParams = rpc.value(QStringLiteral("param")).toObject();
    QCOMPARE(rpc.value(QStringLiteral("module")).toString(), QStringLiteral("music.search.SearchCgiService"));
    QCOMPARE(searchParams.value(QStringLiteral("query")).toString(), query);
    QCOMPARE(searchParams.value(QStringLiteral("grp")).toInt(), 1);
    QCOMPARE(searchParams.value(QStringLiteral("num_per_page")).toInt(), 10);
    QCOMPARE(searchParams.value(QStringLiteral("page_num")).toInt(), 3);
    QCOMPARE(searchParams.value(QStringLiteral("search_type")).toInt(), 0);
    qqPrimaryFails = false;

    done = false;
    service.searchSongs(qqInvalid, 10, 0, captureSongs, tencent);
    QTRY_VERIFY(done);
    QVERIFY2(ok, qPrintable(error));
    QCOMPARE(tracks.first().remoteId, songMid);
    QCOMPARE(server.requestCount(musicu), 2);

    done = false;
    service.searchSongs(query, 20, 0, captureSongs, all);
    QTRY_VERIFY(done);
    QVERIFY(ok);
    QCOMPARE(tracks.size(), 1);
    QCOMPARE(server.requestCount(cloudsearch), 0);

    settings.setOnlineNeteaseApiUrl(server.baseUrl());
    done = false;
    service.searchSongs(query, 20, 0, captureSongs, all);
    QTRY_VERIFY(done);
    QVERIFY2(ok, qPrintable(error));
    QCOMPARE(tracks.size(), 2);
    QCOMPARE(tracks[0].title, QStringLiteral("暗号"));
    QCOMPARE(tracks[0].source, tencent);
    QCOMPARE(tracks[1].title, QStringLiteral("暗号 (翻唱)"));
    QCOMPARE(tracks[1].source, netease);
    for (const auto& aggregateRequest : server.requests().last(2)) {
        if (aggregateRequest.path == cloudsearch) {
            QCOMPARE(aggregateRequest.query.queryItemValue(QStringLiteral("limit")), QStringLiteral("15"));
        } else {
            QCOMPARE(aggregateRequest.path, searchCp);
            QCOMPARE(aggregateRequest.query.queryItemValue(QStringLiteral("n")), QStringLiteral("15"));
        }
    }

    QVector<OnlineAlbumItem> albums;
    const auto captureAlbums = [&](bool success, QVector<OnlineAlbumItem> result, QString message) {
        ok = success;
        albums = std::move(result);
        error = std::move(message);
        done = true;
    };
    done = false;
    service.searchAlbums(QStringLiteral("八度空间"), 20, 0, captureAlbums, all);
    QTRY_VERIFY(done);
    QVERIFY2(ok, qPrintable(error));
    QCOMPARE(albums.size(), 3);
    QCOMPARE(albums[0].source, tencent);
    QCOMPARE(albums[0].coverUrl, albumCover);
    QVERIFY(albums[0].fallbackCoverUrl.isEmpty());
    QCOMPARE(albums[0].artist, QStringLiteral("周杰伦"));
    QCOMPARE(albums[0].year, 2002);
    QCOMPARE(albums[1].source, netease);
    QCOMPARE(albums[1].name, albums[0].name);
    QCOMPARE(albums[2].name, QStringLiteral("Other album"));
    QCOMPARE(server.requestCount(musicu), 2);
    for (const auto& albumRequest : server.requests().last(2)) {
        if (albumRequest.path == searchCp) {
            QCOMPARE(albumRequest.method, QStringLiteral("GET"));
            QCOMPARE(albumRequest.query.queryItemValue(QStringLiteral("t")), QStringLiteral("8"));
        }
    }

    QVector<OnlinePlaylistItem> playlists;
    const auto capturePlaylists = [&](bool success, QVector<OnlinePlaylistItem> result, QString message) {
        ok = success;
        playlists = std::move(result);
        error = std::move(message);
        done = true;
    };
    done = false;
    service.searchPlaylists(QStringLiteral("Favorites"), 10, 20, capturePlaylists, tencent);
    QTRY_VERIFY(done);
    QVERIFY2(ok, qPrintable(error));
    QCOMPARE(playlists.size(), 1);
    QCOMPARE(playlists[0].id, QStringLiteral("87654321"));
    QCOMPARE(playlists[0].name, QStringLiteral("Hits & Favorites"));
    QCOMPARE(playlists[0].creator, QStringLiteral("A \"Fan\""));
    QCOMPARE(playlists[0].trackCount, 20);
    QCOMPARE(playlists[0].playCount, 4300000000LL);
    QCOMPARE(playlists[0].description, QStringLiteral("<精选> '02 ") + QString::fromUtf8("\xe5\xbe") + QStringLiteral("..."));
    const auto playlistRequest = server.requests().last();
    QCOMPARE(playlistRequest.method, QStringLiteral("GET"));
    QCOMPARE(playlistRequest.path, playlistSearch);
    QCOMPARE(playlistRequest.headers.value(QStringLiteral("referer")), playlistReferer);
    QCOMPARE(playlistRequest.query.queryItemValue(QStringLiteral("page_no")), QStringLiteral("2"));
    QCOMPARE(playlistRequest.query.queryItemValue(QStringLiteral("num_per_page")), QStringLiteral("10"));
    QVERIFY(QRegularExpression(QStringLiteral("^[1-9][0-9]{16}$"))
                .match(playlistRequest.query.queryItemValue(QStringLiteral("searchid"))).hasMatch());

    QVector<OnlineArtistItem> artists;
    const auto captureArtists = [&](bool success, QVector<OnlineArtistItem> result, QString message) {
        ok = success;
        artists = std::move(result);
        error = std::move(message);
        done = true;
    };
    done = false;
    service.searchArtists(artistQuery, 10, 20, captureArtists, tencent);
    QTRY_VERIFY(done);
    QVERIFY2(ok, qPrintable(error));
    QCOMPARE(artists.size(), 2);
    QCOMPARE(artists[0].id, artistMid);
    QCOMPARE(artists[0].name, QStringLiteral("周杰伦"));
    QCOMPARE(artists[0].albumCount, 15);
    QCOMPARE(artists[0].trackCount, 300);
    QCOMPARE(artists[0].coverUrl, QStringLiteral("https://y.gtimg.cn/music/photo_new/T001R300x300M000Portrait.jpg"));
    QCOMPARE(artists[0].fallbackCoverUrl, artistCover);
    QCOMPARE(artists[1].id, QStringLiteral("featured"));
    QCOMPARE(artists[1].coverUrl, QStringLiteral("https://y.gtimg.cn/music/photo_new/T001R300x300M000featured.jpg"));
    QCOMPARE(server.requestCount(smartbox), 1);
    QCOMPARE(server.requestCount(musicu), 2);
    for (const auto& artistRequest : server.requests().last(2)) {
        QCOMPARE(artistRequest.method, QStringLiteral("GET"));
        QCOMPARE(artistRequest.headers.value(QStringLiteral("referer")), referer);
        if (artistRequest.path == smartbox) {
            QCOMPARE(artistRequest.query.queryItemValue(QStringLiteral("key"), QUrl::FullyDecoded), artistQuery);
            QCOMPARE(artistRequest.query.queryItemValue(QStringLiteral("is_xml")), QStringLiteral("0"));
        } else {
            QCOMPARE(artistRequest.path, searchCp);
            QCOMPARE(artistRequest.query.queryItemValue(QStringLiteral("w"), QUrl::FullyDecoded), artistQuery);
            QCOMPARE(artistRequest.query.queryItemValue(QStringLiteral("n")), QStringLiteral("15"));
            QCOMPARE(artistRequest.query.queryItemValue(QStringLiteral("p")), QStringLiteral("1"));
        }
    }

    smartboxFails = true;
    done = false;
    service.searchArtists(artistQuery, 1, 0, captureArtists, tencent);
    QTRY_VERIFY(done);
    QVERIFY2(ok, qPrintable(error));
    QCOMPARE(artists.size(), 1);
    QCOMPARE(artists[0].id, artistMid);
    QCOMPARE(artists[0].coverUrl, artistCover);
    QCOMPARE(artists[0].albumCount, 15);
    QCOMPARE(artists[0].trackCount, 300);
    QCOMPARE(server.requestCount(musicu), 2);
    smartboxFails = false;

    qqPrimaryFails = true;
    done = false;
    service.searchAlbums(QStringLiteral("八度空间"), 10, 0, captureAlbums, tencent);
    QTRY_VERIFY(done);
    QVERIFY2(ok, qPrintable(error));
    QCOMPARE(albums.size(), 1);
    QCOMPARE(albums[0].coverUrl, QStringLiteral("https://qpic.y.qq.com/music/album.jpg"));
    QCOMPARE(albums[0].fallbackCoverUrl, albumCover);
    done = false;
    service.searchArtists(artistQuery, 10, 0, captureArtists, tencent);
    QTRY_VERIFY(done);
    QVERIFY2(ok, qPrintable(error));
    QCOMPARE(artists.size(), 1);
    QCOMPARE(artists[0].id, artistMid);
    QCOMPARE(artists[0].coverUrl, artistCover);
    done = false;
    service.searchPlaylists(QStringLiteral("Favorites"), 10, 0, capturePlaylists, tencent);
    QTRY_VERIFY(done);
    QVERIFY2(ok, qPrintable(error));
    QCOMPARE(playlists.size(), 1);
    QCOMPARE(playlists[0].description, QStringLiteral("<精选> '02"));
    QCOMPARE(server.requestCount(musicu), 5);
    qqPrimaryFails = false;

    done = false;
    service.searchSongs(qqFails, 20, 0, captureSongs, tencent);
    QTRY_VERIFY(done);
    QVERIFY(!ok);
    QCOMPARE(error, OnlineMusicService::tr("QQ Music search failed."));
    QVERIFY(tracks.isEmpty());
    QCOMPARE(server.requestCount(musicu), 6);

    done = false;
    service.searchSongs(qqFails, 20, 0, captureSongs, all);
    QTRY_VERIFY(done);
    QVERIFY(ok);
    QCOMPARE(tracks.size(), 1);
    QCOMPARE(tracks.first().source, netease);

    neteaseFails = true;
    done = false;
    service.searchSongs(query, 20, 0, captureSongs, all);
    QTRY_VERIFY(done);
    QVERIFY2(ok, qPrintable(error));
    QCOMPARE(tracks.size(), 1);
    QCOMPARE(tracks.first().source, tencent);
    done = false;
    service.searchSongs(qqFails, 20, 0, captureSongs, all);
    QTRY_VERIFY(done);
    QVERIFY(!ok);
    QVERIFY(!error.isEmpty());
    QVERIFY(tracks.isEmpty());

    settings.setOnlineNeteaseApiUrl({});
    settings.setOnlineMetingApiUrl(server.baseUrl() + QStringLiteral("/meting"));
    for (const auto& id : {songMid, QStringLiteral("missing"), QStringLiteral("empty")}) {
        OnlineLyricsResult lyrics;
        done = false;
        service.fetchLyrics(id, [&](OnlineLyricsResult result) {
            lyrics = std::move(result);
            done = true;
        }, tencent);
        QTRY_VERIFY(done);
        QVERIFY(lyrics.ok);
        if (id == songMid) {
            QCOMPARE(lyrics.lrc, QStringLiteral("[00:00.00]It's 暗号"));
            QCOMPARE(lyrics.tlyric, QStringLiteral("[00:00.00]A & B"));
            QCOMPARE(server.requestCount(QStringLiteral("/meting")), 0);
        } else {
            QCOMPARE(lyrics.lrc, QStringLiteral("[00:00.00]Meting fallback"));
        }
    }
    QCOMPARE(server.requestCount(lyricPath), 3);
    QCOMPARE(server.requestCount(QStringLiteral("/meting")), 2);

    done = false;
    service.searchSongs(qqFails, 10, 0, captureSongs, tencent);
    QTRY_VERIFY(done);
    QVERIFY2(ok, qPrintable(error));
    QCOMPARE(tracks.size(), 1);
    QCOMPARE(tracks[0].source, tencent);
    QCOMPARE(tracks[0].remoteId, QStringLiteral("meting-song"));
    QCOMPARE(server.requestCount(QStringLiteral("/meting")), 3);

    OnlineAlbumDetail album;
    OnlineArtistDetail artist;
    service.fetchAlbumDetail(albumMid, [&](OnlineAlbumDetail result) { album = std::move(result); }, tencent);
    service.fetchArtistDetail(artistMid, [&](OnlineArtistDetail result) { artist = std::move(result); }, tencent);
    QTRY_VERIFY(album.ok && artist.ok);
    QCOMPARE(album.info.source, tencent);
    QCOMPARE(album.info.id, albumMid);
    QCOMPARE(album.info.artistId, artistMid);
    QCOMPARE(album.info.description, QStringLiteral("Notes & credits"));
    QCOMPARE(album.tracks.size(), 1);
    QCOMPARE(album.tracks.first().album, QStringLiteral("八度空间"));
    QCOMPARE(album.tracks.first().coverUrl, albumCover);
    QCOMPARE(album.tracks.first().year, 2002);
    QCOMPARE(artist.info.source, tencent);
    QCOMPARE(artist.info.id, artistMid);
    QCOMPARE(artist.info.name, QStringLiteral("周杰伦"));
    QCOMPARE(artist.info.briefDesc, QStringLiteral("Singer & songwriter"));
    QVERIFY(artist.info.coverUrl.endsWith(QStringLiteral("002AlternateCover.jpg")));
    QCOMPARE(artist.info.fallbackCoverUrl, artistCover);
    QCOMPARE(artist.tracks.size(), 1);
    QCOMPARE(artist.tracks.first().remoteId, songMid);

    OnlineMusicController controller(&service, nullptr, &settings, nullptr, nullptr, nullptr, nullptr);
    QCOMPARE(controller.searchSource(), all);
    QVERIFY(controller.isBackendConfigured());
    QVERIFY(!controller.isNeteaseConfigured());
    controller.search(QStringLiteral("八度空间"), QStringLiteral("albums"), tencent);
    QCOMPARE(settings.onlineSearchSource(), tencent);
    AppSettings reloaded(config);
    QCOMPARE(reloaded.onlineSearchSource(), tencent);
    auto* albumModel = qobject_cast<OnlineAlbumListModel*>(controller.albumsModel());
    QVERIFY(albumModel);
    QTRY_COMPARE(albumModel->count(), 1);
    QCOMPARE(albumModel->roleNames().value(OnlineAlbumListModel::SourceRole), QByteArray("source"));
    const auto albumSource = albumModel->data(albumModel->index(0), OnlineAlbumListModel::SourceRole).toString();
    QCOMPARE(albumSource, tencent);
    controller.openAlbum(albumMid, {}, {}, {}, {}, albumSource);
    QCOMPARE(controller.detailSource(), tencent);
    QTRY_COMPARE(controller.detailTrackCount(), 1);
    QCOMPARE(controller.detailTitle(), QStringLiteral("八度空间"));

    controller.search(QStringLiteral("周杰伦"), QStringLiteral("artists"));
    auto* artistModel = qobject_cast<OnlineArtistListModel*>(controller.artistsModel());
    QVERIFY(artistModel);
    QTRY_COMPARE(artistModel->count(), 1);
    QCOMPARE(artistModel->roleNames().value(OnlineArtistListModel::SourceRole), QByteArray("source"));
    const auto artistSource = artistModel->data(artistModel->index(0), OnlineArtistListModel::SourceRole).toString();
    QCOMPARE(artistSource, tencent);
    QCOMPARE(artistModel->data(artistModel->index(0), OnlineArtistListModel::CoverUrlRole).toString(), artistCover);
    controller.openArtist(artistMid, {}, {}, {}, artistSource);
    QCOMPARE(controller.detailSource(), tencent);
    QTRY_COMPARE(controller.detailTrackCount(), 1);
    QCOMPARE(controller.detailTitle(), QStringLiteral("周杰伦"));

    controller.search(QStringLiteral("Favorites"), QStringLiteral("playlists"));
    auto* playlistModel = qobject_cast<OnlinePlaylistListModel*>(controller.playlistsModel());
    QVERIFY(playlistModel);
    QTRY_COMPARE(playlistModel->count(), 1);
    QCOMPARE(playlistModel->roleNames().value(OnlinePlaylistListModel::SourceRole), QByteArray("source"));
    const auto playlist = playlistModel->index(0);
    QCOMPARE(playlistModel->data(playlist, OnlinePlaylistListModel::SourceRole).toString(), tencent);
    QCOMPARE(playlistModel->data(playlist, OnlinePlaylistListModel::NameRole).toString(), QStringLiteral("Hits & Favorites"));
    QCOMPARE(playlistModel->data(playlist, OnlinePlaylistListModel::CreatorRole).toString(), QStringLiteral("A \"Fan\""));
    QCOMPARE(playlistModel->data(playlist, OnlinePlaylistListModel::DescriptionRole).toString(), QStringLiteral("<精选> '02"));
    QCOMPARE(playlistModel->data(playlist, OnlinePlaylistListModel::PlayCountRole).toLongLong(), 4300000000LL);

    settings.setOnlineSearchSource(QStringLiteral(" NETEASE "));
    QCOMPARE(controller.searchSource(), netease);
    settings.setOnlineSearchSource(QStringLiteral("invalid"));
    QCOMPARE(controller.searchSource(), all);
}

void TestOnlineMusic::lxSourceHttpProtocolAndFallback() {
    const QString tx = QStringLiteral("tx");
    const QString wy = QStringLiteral("wy");
    const QString flac = QStringLiteral("flac");
    const QString hires = QStringLiteral("hires");
    const QString lossless = QStringLiteral("lossless");
    const QString standard = QStringLiteral("standard");
    const QString httpBackend = QStringLiteral("lx-http");
    const QString q128 = QStringLiteral("128k");
    const QString q320 = QStringLiteral("320k");
    const QString q24bit = QStringLiteral("flac24bit");
    const QString requestKey = QStringLiteral("loopback-request-key");
    const QString userAgent = QStringLiteral("lx-music-request/2.0.0");
    const QString keyHeader = QStringLiteral("x-request-key");
    const QString uaHeader = QStringLiteral("user-agent");
    for (const auto& [platform, code] : QList<std::pair<QString, QString>>{
             {QStringLiteral("netease"), wy}, {wy, wy},
             {QStringLiteral("tencent"), tx}, {QStringLiteral("qq"), tx}, {tx, tx},
             {QStringLiteral("kuwo"), QStringLiteral("kw")}, {QStringLiteral("kw"), QStringLiteral("kw")},
             {QStringLiteral("kugou"), QStringLiteral("kg")}, {QStringLiteral("kg"), QStringLiteral("kg")},
             {QStringLiteral("migu"), QStringLiteral("mg")}, {QStringLiteral("mg"), QStringLiteral("mg")}}) {
        QCOMPARE(OnlineMusicService::mapSourceToLxCode(platform), code);
    }
    QVERIFY(OnlineMusicService::mapSourceToLxCode(QStringLiteral("local")).isEmpty());
    QCOMPARE(OnlineMusicService::lxQualityFallbackChain(hires), (QStringList{q24bit, flac, q320, q128}));
    QCOMPARE(OnlineMusicService::lxQualityFallbackChain(lossless), (QStringList{flac, q320, q128}));
    QCOMPARE(OnlineMusicService::lxQualityFallbackChain(QStringLiteral("exhigh")), (QStringList{q320, q128}));
    QCOMPARE(OnlineMusicService::lxQualityFallbackChain(standard), QStringList{q128});
    QCOMPARE(OnlineMusicService::lxQualityFallbackChain(hires, {q128, flac}), (QStringList{flac, q128}));
    QCOMPARE(OnlineMusicService::lxQualityFallbackChain(standard, {flac}), QStringList{q128});

    TrackInfo qq;
    qq.source = QStringLiteral("tencent");
    qq.remoteId = QStringLiteral("000NQDjk4BA0W3");
    qq.title = QStringLiteral("\u6697\u53f7");
    qq.artist = QStringLiteral("\u5468\u6770\u4f26");
    qq.album = QStringLiteral("A/B & C+");
    const QString txPath = QStringLiteral("/url/tx/") + qq.remoteId;
    const QString txFlac = txPath + QStringLiteral("/flac");
    const QString txHiRes = txPath + QStringLiteral("/flac24bit");
    const QString wyPath = QStringLiteral("/url/wy/42/flac");
    const QString neteasePath = QStringLiteral("/song/url/v1");
    const QString metingPath = QStringLiteral("/meting");
    const QString streamUrl = QStringLiteral("http://127.0.0.1:9/stream.flac");
    const QString opaqueUrl = QStringLiteral("http://127.0.0.1:9/stream");
    std::atomic<bool> neteaseTrial{true};
    std::atomic<bool> healthAvailable{true};
    std::atomic<bool> lxLosslessAvailable{true};
    std::atomic<bool> metingHighQuality{false};

    LoopbackHttpServer redirectTarget([](const HttpReq&) {
        HttpResp res;
        res.body = "redirect followed";
        return res;
    });
    QVERIFY(redirectTarget.listen());
    LoopbackHttpServer server([&](const HttpReq& req) {
        HttpResp res;
        if (req.path.startsWith(QStringLiteral("/url/")) || req.path == QStringLiteral("/health")
            || req.path == QStringLiteral("/")) {
            if (req.headers.value(keyHeader) != requestKey || req.headers.value(uaHeader) != userAgent) {
                res.status = 401;
            } else if (req.path == txHiRes || (req.path == txFlac && !lxLosslessAvailable)
                       || (req.path == QStringLiteral("/health") && !healthAvailable)) {
                res.status = 404;
            } else if (req.path == txFlac) {
                res.contentType = "audio/flac; charset=utf-8";
                res.body = opaqueUrl.toUtf8();
            } else if (req.path == wyPath) {
                res.body = QJsonDocument(QJsonObject{
                    {QStringLiteral("code"), 0}, {QStringLiteral("data"), QJsonObject{
                        {QStringLiteral("url"), streamUrl}, {QStringLiteral("type"), flac},
                        {QStringLiteral("br"), 960000}}}
                }).toJson(QJsonDocument::Compact);
            } else if (req.path == txPath + QStringLiteral("/128k")) {
                res.body = R"({"url":"http://127.0.0.1:9/low.mp3","br":128000})";
            } else if (req.path != QStringLiteral("/health") && req.path != QStringLiteral("/")) {
                res.status = 404;
            }
        } else if (req.path == neteasePath) {
            res.body = neteaseTrial
                ? R"({"code":200,"data":[{"id":42,"url":"http://127.0.0.1:9/trial.mp3","type":"mp3","br":128000,"freeTrialInfo":{"start":0,"end":30}}]})"
                : R"({"code":200,"data":[{"id":42,"url":"http://127.0.0.1:9/full.mp3","type":"mp3","br":128000,"freeTrialInfo":null}]})";
        } else if (req.path == metingPath && metingHighQuality) {
            res.body = R"({"url":"http://127.0.0.1:9/high.mp3","br":320000})";
        } else if (req.path == QStringLiteral("/redirect")) {
            res.status = 307;
            res.extraHeaders.append({"Location", (redirectTarget.baseUrl() + QStringLiteral("/target")).toUtf8()});
        } else {
            res.status = 404;
        }
        return res;
    });
    QVERIFY(server.listen());
    const QString base = server.baseUrl();
    QCOMPARE(OnlineMusicService::buildLxRequestUrl(base, tx, qq.remoteId, flac), QUrl(base + txFlac));
    QCOMPARE(OnlineMusicService::buildLxRequestUrl(base + QStringLiteral("/url/"), tx, qq.remoteId, flac), QUrl(base + txFlac));
    QVERIFY(OnlineMusicService::buildLxRequestUrl(base, tx, QStringLiteral("part/a?b#c"), flac).toEncoded()
                .endsWith("/url/tx/part%2Fa%3Fb%23c/flac"));
    const QUrl templated = OnlineMusicService::buildLxRequestUrl(
        base + QStringLiteral("/api/{source}/{id}?quality={quality}&title={title}&artist={artist}&album={album}"),
        tx, QStringLiteral("part/a?b#c"), flac, qq);
    QVERIFY(templated.toEncoded().contains("/api/tx/part%2Fa%3Fb%23c?"));
    const QUrlQuery query(templated);
    QCOMPARE(query.queryItemValue(QStringLiteral("quality")), flac);
    QCOMPARE(query.queryItemValue(QStringLiteral("title"), QUrl::FullyDecoded), qq.title);
    QCOMPARE(query.queryItemValue(QStringLiteral("artist"), QUrl::FullyDecoded), qq.artist);
    QCOMPARE(query.queryItemValue(QStringLiteral("album"), QUrl::FullyDecoded), qq.album);

    BlockingHttpResult reply;
    reply.ok = true;
    reply.statusCode = 200;
    for (const QByteArray& response : {
             QByteArray(R"({"code":0,"data":"http://127.0.0.1:9/stream.flac"})"),
             QByteArray(R"({"code":200,"data":"http://127.0.0.1:9/stream.flac"})"),
             QByteArray(R"({"url":"http://127.0.0.1:9/stream.flac"})"), streamUrl.toUtf8()}) {
        reply.body = response;
        QCOMPARE(OnlineMusicService::parseLxUrlResponse(reply, flac, httpBackend).streamUrl, streamUrl);
    }
    reply.statusCode = 302;
    reply.redirectLocation = QUrl(streamUrl);
    QCOMPARE(OnlineMusicService::parseLxUrlResponse(reply, flac, httpBackend).streamUrl, streamUrl);
    reply.statusCode = 200;
    reply.body = R"({"code":1,"url":"http://127.0.0.1:9/stream.flac"})";
    QVERIFY(!OnlineMusicService::parseLxUrlResponse(reply, flac, httpBackend).ok);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    AppSettings settings(dir.filePath(QStringLiteral("settings.json")));
    settings.setOnlineNeteaseApiUrl(base);
    settings.setOnlineMetingApiUrl(base + metingPath);
    settings.setOnlineLxApiUrl(base + QStringLiteral("/url"));
    settings.setOnlineLxApiKey(requestKey);
    StreamCacheManager cache(dir.filePath(QStringLiteral("cache")));
    OnlineMusicService service(&settings, &cache);
    service.setQqApiBaseUrlForTesting(base);

    auto stream = service.resolveStreamBlocking(qq, hires);
    QVERIFY2(stream.ok, qPrintable(stream.error));
    QCOMPARE(stream.backendUsed, httpBackend);
    QCOMPARE(stream.streamUrl, opaqueUrl);
    QCOMPARE(stream.codecHint, flac);
    QCOMPARE(stream.qualityResolved, lossless);
    QCOMPARE(stream.formatBadge, QStringLiteral("Lossless"));
    auto requests = server.requests();
    QCOMPARE(requests.size(), 3);
    QCOMPARE(requests[0].path, metingPath);
    QCOMPARE(requests[0].query.queryItemValue(QStringLiteral("server")), qq.source);
    QCOMPARE(requests[1].path, txHiRes);
    QCOMPARE(requests[2].path, txFlac);
    for (int i = 1; i < requests.size(); ++i) {
        QCOMPARE(requests[i].method, QStringLiteral("GET"));
        QCOMPARE(requests[i].headers.value(keyHeader), requestKey);
        QCOMPARE(requests[i].headers.value(uaHeader), userAgent);
    }

    TrackInfo netease = qq;
    netease.source = QStringLiteral("netease");
    netease.remoteId = QStringLiteral("42");
    for (bool trial : {true, false}) {
        neteaseTrial = trial;
        const auto count = server.requests().size();
        stream = service.resolveStreamBlocking(netease, lossless);
        QVERIFY2(stream.ok, qPrintable(stream.error));
        QVERIFY(!stream.isTrial);
        QCOMPARE(stream.backendUsed, httpBackend);
        QCOMPARE(stream.streamUrl, streamUrl);
        QCOMPARE(stream.codecHint, flac);
        QCOMPARE(stream.bitrateKbps, 960);
        requests = server.requests();
        QCOMPARE(requests[count].path, neteasePath);
        QCOMPARE(requests.last().path, wyPath);
    }

    settings.setOnlineDirectUrlPriority(QStringLiteral("lx"));
    auto oldCount = server.requests().size();
    stream = service.resolveStreamBlocking(qq, lossless);
    QCOMPARE(stream.backendUsed, httpBackend);
    requests = server.requests();
    QCOMPARE(requests.size(), oldCount + 1);
    QCOMPARE(requests.last().path, txFlac);
    oldCount = requests.size();
    stream = service.resolveStreamBlocking(netease, lossless);
    QCOMPARE(stream.backendUsed, httpBackend);
    requests = server.requests();
    QCOMPARE(requests.size(), oldCount + 1);
    QCOMPARE(requests.last().path, wyPath);

    metingHighQuality = true;
    lxLosslessAvailable = false;
    for (const auto& priority : {QStringLiteral("netease"), QStringLiteral("lx")}) {
        settings.setOnlineDirectUrlPriority(priority);
        stream = service.resolveStreamBlocking(qq, lossless);
        QVERIFY2(stream.ok, qPrintable(stream.error));
        QCOMPARE(stream.backendUsed, QStringLiteral("meting"));
        QCOMPARE(stream.formatBadge, QStringLiteral("HQ 320k"));
    }

    for (bool healthy : {true, false}) {
        healthAvailable = healthy;
        bool done = false;
        BackendTestResult diagnostic;
        service.testLxSourceConnection([&](BackendTestResult result) {
            diagnostic = std::move(result);
            done = true;
        });
        QTRY_VERIFY(done);
        QVERIFY2(diagnostic.ok, qPrintable(diagnostic.message));
        QVERIFY(diagnostic.configured);
        QCOMPARE(diagnostic.statusCode, 200);
        const auto last = server.requests().last();
        QCOMPARE(last.path, healthy ? QStringLiteral("/health") : QStringLiteral("/"));
        QCOMPARE(last.headers.value(keyHeader), requestKey);
        QCOMPARE(last.headers.value(uaHeader), userAgent);
    }

    const auto redirected = cache.runBlockingHttpRequest(QStringLiteral("POST"), QUrl(base + QStringLiteral("/redirect")),
        QStringLiteral("session=private"), {{"X-Request-Key", "private"}, {"X-Virela-Token", "private"},
         {"Content-Type", "application/json"}, {"User-Agent", userAgent.toUtf8()}}, "{}", 4000);
    QVERIFY2(redirected.ok, qPrintable(redirected.errorString));
    QCOMPARE(redirected.body, QByteArray("redirect followed"));
    const auto post = server.requests().last();
    QCOMPARE(post.method, QStringLiteral("POST"));
    QCOMPARE(post.body, QByteArray("{}"));
    QCOMPARE(post.headers.value(QStringLiteral("cookie")), QStringLiteral("session=private"));
    QCOMPARE(post.headers.value(QStringLiteral("content-type")), QStringLiteral("application/json"));
    QCOMPARE(redirectTarget.requests().size(), 1);
    const auto followed = redirectTarget.requests().first();
    QCOMPARE(followed.method, QStringLiteral("GET"));
    QVERIFY(followed.body.isEmpty());
    QVERIFY(!followed.headers.contains(QStringLiteral("cookie")));
    QVERIFY(!followed.headers.contains(keyHeader));
    QVERIFY(!followed.headers.contains(QStringLiteral("x-virela-token")));
    QCOMPARE(followed.headers.value(uaHeader), userAgent);
}

void TestOnlineMusic::lxSourceJsScriptBridgeEndToEnd() {
    if (LocalBackendManager::findNodeExecutable().isEmpty()) QSKIP("Node.js is not installed");
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString songId = QStringLiteral("000NQDjk4BA0W3");
    const QString streamUrl = QStringLiteral("http://127.0.0.1:9/script.flac");
    const QString lyricsTitle = QStringLiteral("\u6697\u53f7");
    const QString artist = QStringLiteral("\u5468\u6770\u4f26");
    const QString digest = QString::fromLatin1(QCryptographicHash::hash(songId.toUtf8(), QCryptographicHash::Md5).toHex());
    LoopbackHttpServer server([&](const HttpReq& req) {
        HttpResp response;
        if (req.path == QStringLiteral("/lookup") && req.method == QStringLiteral("POST")
            && req.query.queryItemValue(QStringLiteral("hash")) == digest
            && req.headers.value(QStringLiteral("content-type")).startsWith(QStringLiteral("application/x-www-form-urlencoded"))
            && QUrlQuery(QString::fromUtf8(req.body).replace(QLatin1Char('+'), QLatin1Char(' ')))
                   .queryItemValue(QStringLiteral("title"), QUrl::FullyDecoded) == lyricsTitle) {
            response.body = QJsonDocument(QJsonObject{{QStringLiteral("url"), streamUrl}}).toJson(QJsonDocument::Compact);
        } else if (req.path == QStringLiteral("/probe") && req.method == QStringLiteral("GET")) {
            response.body = R"({"ok":true})";
        } else if (req.path == QStringLiteral("/url/tx/other/flac")) {
            response.body = R"({"code":200,"data":"http://127.0.0.1:9/fallback.flac"})";
        } else {
            response.status = 404;
        }
        return response;
    });
    QVERIFY(server.listen());

    const QString path = dir.filePath(QStringLiteral("lx-test.js"));
    QFile script(path);
    QVERIFY(script.open(QIODevice::WriteOnly));
    const QByteArray code = QByteArray(R"js(/**
 * @name Loopback LX
 * @description Local test source
 * @version 1.2.3
 * @author Virela Tests
 * @homepage http://127.0.0.1/
 */
const { EVENT_NAMES, request, on, send, utils } = window.lx;
if (typeof require !== 'undefined' || typeof process !== 'undefined' || typeof fetch !== 'undefined')
    throw new Error('Unexpected host global');
let codeGenerationBlocked = false;
try { Buffer.constructor('return 1')(); } catch { codeGenerationBlocked = true; }
if (!codeGenerationBlocked) throw new Error('Dynamic code generation is available');
if (lx.version !== '2.0.0' || lx.env !== 'desktop' || lx.currentScriptInfo.name !== 'Loopback LX')
    throw new Error('Missing LX metadata');
const baseUrl = '__LOOPBACK__';
on(EVENT_NAMES.request, async ({ source, action, info: { type, musicInfo } }) => {
    if (musicInfo.songmid === 'other') return null;
    if (source !== 'tx' || action !== 'musicUrl' || type !== 'flac'
        || musicInfo.id !== '000NQDjk4BA0W3' || musicInfo.hash !== musicInfo.id
        || musicInfo.meta.songId !== musicInfo.id || musicInfo.source !== source
        || musicInfo.albumName !== 'Test Album' || musicInfo.meta.albumName !== musicInfo.albumName
        || musicInfo.singer !== '\u5468\u6770\u4f26' || musicInfo.interval !== 181)
        throw new Error('Unexpected musicInfo');
    const importBlocked = await import('node:fs').then(() => false, error => error instanceof Error);
    if (!importBlocked) throw new Error('Dynamic import escaped the LX context');
    const probe = await request(new URL('/probe', baseUrl));
    if (!probe.body.ok || !Buffer.isBuffer(probe.raw)) throw new Error('Unexpected promise response');
    const raw = utils.buffer.from(musicInfo.name);
    const title = utils.buffer.bufToString(await utils.zlib.inflate(await utils.zlib.deflate(raw)));
    const form = new URLSearchParams({ title });
    const url = new URL('/lookup', baseUrl);
    url.searchParams.set('hash', utils.crypto.md5(musicInfo.songmid));
    return new Promise((resolve, reject) => {
        const cancel = request(url, { method: 'POST', form }, (err, response, body) => {
            if (err) reject(err);
            else if (response.statusCode !== 200 || body !== response.body) reject(new Error('Unexpected LX response'));
            else resolve({ url: body.url });
        });
        if (typeof cancel !== 'function') reject(new Error('Missing request cancel function'));
    });
});
setTimeout(() => send(EVENT_NAMES.inited, { status: true, sources: {
    tx: { type: 'music', actions: ['musicUrl'], qualitys: ['flac'] }
}}), 25);
)js").replace("__LOOPBACK__", server.baseUrl().toUtf8());
    QCOMPARE(script.write(code), code.size());
    script.close();

    auto metadata = LxSourceBridge::parseScriptMetadata(path);
    QCOMPARE(metadata.name, QStringLiteral("Loopback LX"));
    QCOMPARE(metadata.description, QStringLiteral("Local test source"));
    QCOMPARE(metadata.version, QStringLiteral("1.2.3"));
    QCOMPARE(metadata.author, QStringLiteral("Virela Tests"));
    QCOMPARE(metadata.homepage, QStringLiteral("http://127.0.0.1/"));

    AppSettings settings(dir.filePath(QStringLiteral("settings.json")));
    StreamCacheManager cache(dir.filePath(QStringLiteral("cache/streams")));
    LxSourceBridge bridge(&settings, dir.filePath(QStringLiteral("cache")));
    OnlineMusicService service(&settings, &cache);
    service.setQqApiBaseUrlForTesting(server.baseUrl());
    service.setLxSourceBridge(&bridge);
    bridge.setLifecycleActive(true);
    bridge.startIfConfigured();
    QVERIFY(!bridge.isRunning());
    QVERIFY(!QFileInfo::exists(dir.filePath(QStringLiteral("cache/lx_source_runner.mjs"))));
    settings.setOnlineLxScriptPath(dir.filePath(QStringLiteral("missing.js")));
    QVERIFY(!bridge.isRunning());
    QVERIFY(!bridge.lastError().isEmpty());
    QVERIFY(!QFileInfo::exists(dir.filePath(QStringLiteral("cache/lx_source_runner.mjs"))));
    settings.setOnlineLxScriptPath(path);
    QTRY_VERIFY_WITH_TIMEOUT(bridge.isReady() || !bridge.lastError().isEmpty(), 10000);
    QVERIFY2(bridge.isReady(), qPrintable(bridge.lastError()));
    QVERIFY(bridge.isRunning());
    QCOMPARE(bridge.scriptName(), metadata.name);
    QCOMPARE(bridge.scriptVersion(), metadata.version);
    QCOMPARE(bridge.scriptAuthor(), metadata.author);
    QCOMPARE(bridge.supportedSourcesSummary(), QStringLiteral("tx"));
    const auto endpoint = bridge.endpointSnapshot();
    QVERIFY(!endpoint.token.isEmpty());
    QCOMPARE(endpoint.sourceQualities.value(QStringLiteral("tx")), QStringList{QStringLiteral("flac")});
    settings.setOnlineLxApiUrl(server.baseUrl());
    settings.setOnlineDirectUrlPriority(QStringLiteral("lx"));
    QCOMPARE(bridge.endpointSnapshot().token, endpoint.token);

    const QUrl health(endpoint.baseUrl + QStringLiteral("/health"));
    QCOMPARE(cache.runBlockingHttpGet(health, {}, 3000).statusCode, 401);
    const auto authorized = cache.runBlockingHttpRequest(QStringLiteral("GET"), health, {},
        {{"X-Virela-Token", endpoint.token.toUtf8()}}, {}, 3000);
    QVERIFY(authorized.ok);
    QCOMPARE(QJsonDocument::fromJson(authorized.body).object().value(QStringLiteral("name")).toString(), metadata.name);

    TrackInfo qq;
    qq.source = QStringLiteral("tencent");
    qq.remoteId = songId;
    qq.title = lyricsTitle;
    qq.artist = artist;
    qq.album = QStringLiteral("Test Album");
    qq.durationMs = 180600;
    auto stream = service.resolveStreamBlocking(qq, QStringLiteral("hires"));
    QVERIFY2(stream.ok, qPrintable(stream.error + QStringLiteral(" / ") + bridge.lastError()));
    QCOMPARE(stream.backendUsed, QStringLiteral("lx-script"));
    QCOMPARE(stream.streamUrl, streamUrl);
    QCOMPARE(stream.qualityResolved, QStringLiteral("lossless"));
    QCOMPARE(server.requestCount(QStringLiteral("/probe")), 1);
    QCOMPARE(server.requestCount(QStringLiteral("/lookup")), 1);
    QCOMPARE(server.requestCount(QStringLiteral("/url/")), 0);

    qq.remoteId = QStringLiteral("other");
    stream = service.resolveStreamBlocking(qq, QStringLiteral("lossless"));
    QVERIFY2(stream.ok, qPrintable(stream.error));
    QCOMPARE(stream.backendUsed, QStringLiteral("lx-http"));
    QCOMPARE(stream.streamUrl, QStringLiteral("http://127.0.0.1:9/fallback.flac"));

    settings.setOnlineLxApiUrl({});
    bool scriptTested = false;
    service.testLxSourceConnection([&](BackendTestResult result) {
        scriptTested = result.configured && result.ok;
    });
    QVERIFY(scriptTested);
    bridge.reload();
    QTRY_VERIFY_WITH_TIMEOUT(bridge.isReady() || !bridge.lastError().isEmpty(), 10000);
    QVERIFY2(bridge.isReady(), qPrintable(bridge.lastError()));
    QVERIFY(bridge.endpointSnapshot().token != endpoint.token);
    bridge.stop();
    QVERIFY(!bridge.isRunning());
    QVERIFY(!bridge.isReady());
    QVERIFY(bridge.endpointSnapshot().token.isEmpty());
    QVERIFY(bridge.endpointSnapshot().sourceQualities.isEmpty());
}

#endif

QTEST_MAIN(TestOnlineMusic)
#include "test_online_music.moc"
