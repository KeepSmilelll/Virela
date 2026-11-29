#include "platform/linux/LinuxMprisController.h"

#include "core/PlaybackController.h"
#include "platform/PlatformBridge.h"

#include <QCryptographicHash>
#include <QDBusAbstractAdaptor>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QVariantMap>
#include <algorithm>

namespace virela {

namespace {
const QString serviceName = QStringLiteral("org.mpris.MediaPlayer2.virela");
const QString objectPath = QStringLiteral("/org/mpris/MediaPlayer2");
const QString playerInterface = QStringLiteral("org.mpris.MediaPlayer2.Player");

class RootAdaptor final : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.mpris.MediaPlayer2")
    Q_PROPERTY(bool CanQuit READ yes CONSTANT)
    Q_PROPERTY(bool CanRaise READ yes CONSTANT)
    Q_PROPERTY(bool HasTrackList READ no CONSTANT)
    Q_PROPERTY(QString Identity READ identity CONSTANT)
    Q_PROPERTY(QString DesktopEntry READ desktopEntry CONSTANT)
    Q_PROPERTY(QStringList SupportedUriSchemes READ uriSchemes CONSTANT)
    Q_PROPERTY(QStringList SupportedMimeTypes READ mimeTypes CONSTANT)

public:
    RootAdaptor(QObject* object, PlatformBridge& platform)
        : QDBusAbstractAdaptor(object), platform_(platform) {}

    bool yes() const { return true; }
    bool no() const { return false; }
    QString identity() const { return QStringLiteral("Virela"); }
    QString desktopEntry() const { return QStringLiteral("virela"); }
    QStringList uriSchemes() const { return {QStringLiteral("file")}; }
    QStringList mimeTypes() const {
        return {QStringLiteral("audio/flac"), QStringLiteral("audio/mpeg"), QStringLiteral("audio/wav"),
                QStringLiteral("audio/ogg"), QStringLiteral("audio/mp4")};
    }

public slots:
    void Raise() { emit platform_.showMainWindowRequested(); }
    void Quit() { platform_.requestQuit(); }

private:
    PlatformBridge& platform_;
};

class PlayerAdaptor final : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.mpris.MediaPlayer2.Player")
    Q_PROPERTY(QString PlaybackStatus READ playbackStatus)
    Q_PROPERTY(QString LoopStatus READ loopStatus WRITE setLoopStatus)
    Q_PROPERTY(double Rate READ rate WRITE setRate)
    Q_PROPERTY(bool Shuffle READ shuffle WRITE setShuffle)
    Q_PROPERTY(QVariantMap Metadata READ metadata)
    Q_PROPERTY(double Volume READ volume WRITE setVolume)
    Q_PROPERTY(qlonglong Position READ position)
    Q_PROPERTY(double MinimumRate READ rate CONSTANT)
    Q_PROPERTY(double MaximumRate READ rate CONSTANT)
    Q_PROPERTY(bool CanGoNext READ canGoNext)
    Q_PROPERTY(bool CanGoPrevious READ canGoPrevious)
    Q_PROPERTY(bool CanPlay READ canPlay)
    Q_PROPERTY(bool CanPause READ canPause)
    Q_PROPERTY(bool CanSeek READ canSeek)
    Q_PROPERTY(bool CanControl READ canControl CONSTANT)

public:
    PlayerAdaptor(QObject* object, PlaybackController& player, const QDBusConnection& bus)
        : QDBusAbstractAdaptor(object), player_(player), bus_(bus) {
        syncProperties(false);
        const auto sync = [this]() { syncProperties(true); };
        connect(&player, &PlaybackController::currentTrackChanged, this, sync);
        connect(&player, &PlaybackController::durationChanged, this, sync);
        connect(&player, &PlaybackController::queueChanged, this, sync);
        connect(&player, &PlaybackController::stateChanged, this, sync);
        connect(&player, &PlaybackController::repeatModeChanged, this, sync);
        connect(&player, &PlaybackController::shuffleChanged, this, sync);
        connect(&player, &PlaybackController::volumeChanged, this, sync);
        connect(&player, &PlaybackController::mutedChanged, this, sync);
    }

    QString playbackStatus() const {
        if (player_.isPlaying() || player_.isBuffering()) return QStringLiteral("Playing");
        return player_.isPaused() ? QStringLiteral("Paused") : QStringLiteral("Stopped");
    }
    QString loopStatus() const {
        switch (static_cast<RepeatMode>(player_.repeatMode())) {
        case RepeatMode::One: return QStringLiteral("Track");
        case RepeatMode::All: return QStringLiteral("Playlist");
        default: return QStringLiteral("None");
        }
    }
    void setLoopStatus(const QString& loop) {
        if (loop == QStringLiteral("Track")) player_.setRepeatMode(static_cast<int>(RepeatMode::One));
        if (loop == QStringLiteral("Playlist")) player_.setRepeatMode(static_cast<int>(RepeatMode::All));
        if (loop == QStringLiteral("None")) player_.setRepeatMode(static_cast<int>(RepeatMode::Off));
    }
    double rate() const { return 1.0; }
    void setRate(double rate) { if (rate == 0.0) Pause(); }
    bool shuffle() const { return player_.shuffle(); }
    void setShuffle(bool value) { player_.setShuffle(value); }
    double volume() const { return player_.muted() ? 0.0 : player_.volume(); }
    void setVolume(double value) {
        player_.setVolume(value);
        if (value > 0.0 && player_.muted()) player_.setMuted(false);
    }
    qlonglong position() const { return player_.positionMs() * 1000; }
    bool canGoNext() const {
        return player_.queueCount() > 1 && (canWrapQueue() || player_.currentIndex() + 1 < player_.queueCount());
    }
    bool canGoPrevious() const { return player_.hasTrack(); }
    bool canPlay() const { return player_.queueCount() > 0; }
    bool canPause() const { return player_.hasTrack(); }
    bool canSeek() const { return player_.hasTrack() && player_.durationMs() > 0; }
    bool canControl() const { return true; }

    QVariantMap metadata() const {
        if (!player_.hasTrack()) return {};
        const auto& track = player_.currentTrackInfo();
        QVariantMap values{
            {QStringLiteral("mpris:trackid"), QVariant::fromValue(trackPath())},
            {QStringLiteral("mpris:length"), player_.durationMs() * 1000},
            {QStringLiteral("xesam:title"), track.displayTitle()},
            {QStringLiteral("xesam:album"), track.album},
            {QStringLiteral("xesam:artist"), track.artist.split(QStringLiteral(" / "), Qt::SkipEmptyParts)}
        };
        if (!track.coverUrl.isEmpty()) values.insert(QStringLiteral("mpris:artUrl"), track.coverUrl);
        if (!track.filePath.isEmpty()) values.insert(QStringLiteral("xesam:url"), QUrl::fromLocalFile(track.filePath).toString());
        return values;
    }

public slots:
    void Next() { if (canGoNext()) player_.next(); }
    void Previous() { if (canGoPrevious()) player_.previous(); }
    void Pause() { if (player_.isPlaying() || player_.isBuffering()) player_.pause(); }
    void PlayPause() { if (canPlay()) player_.togglePlayPause(); }
    void Stop() { player_.stop(); }
    void Play() { if (canPlay() && !player_.isPlaying() && !player_.isBuffering()) player_.play(); }
    void Seek(qlonglong offset) {
        if (!canSeek()) return;
        if (offset > player_.durationMs() * 1000 - position()) {
            Next();
            return;
        }
        seekTo(std::max<qlonglong>(0, position() + offset));
    }
    void SetPosition(const QDBusObjectPath& id, qlonglong value) {
        if (canSeek() && id == trackPath() && value >= 0 && value <= player_.durationMs() * 1000) seekTo(value);
    }
    void OpenUri(const QString& uri) {
        const QUrl url(uri);
        if (url.isLocalFile()) player_.openUrls({url});
    }

signals:
    void Seeked(qlonglong Position);

private:
    bool canWrapQueue() const { return shuffle() || player_.repeatMode() == static_cast<int>(RepeatMode::All); }
    QDBusObjectPath trackPath() const {
        const auto key = QCryptographicHash::hash(player_.trackKey().toUtf8(), QCryptographicHash::Sha1).toHex();
        return QDBusObjectPath(objectPath + QStringLiteral("/Track/") + QString::fromLatin1(key));
    }
    void seekTo(qlonglong usec) {
        player_.seekMs(usec / 1000);
        emit Seeked(usec / 1000 * 1000);
    }
    void syncProperties(bool notify) {
        const QVariantMap current{
            {QStringLiteral("PlaybackStatus"), playbackStatus()}, {QStringLiteral("LoopStatus"), loopStatus()},
            {QStringLiteral("Shuffle"), shuffle()}, {QStringLiteral("Volume"), volume()},
            {QStringLiteral("Metadata"), metadata()}, {QStringLiteral("CanGoNext"), canGoNext()},
            {QStringLiteral("CanGoPrevious"), canGoPrevious()}, {QStringLiteral("CanPlay"), canPlay()},
            {QStringLiteral("CanPause"), canPause()}, {QStringLiteral("CanSeek"), canSeek()}
        };
        QVariantMap changed;
        for (auto it = current.cbegin(); it != current.cend(); ++it) {
            if (properties_.value(it.key()) != it.value()) changed.insert(it.key(), it.value());
        }
        properties_ = current;
        if (!notify || changed.isEmpty()) return;
        auto signal = QDBusMessage::createSignal(objectPath, QStringLiteral("org.freedesktop.DBus.Properties"),
                                                  QStringLiteral("PropertiesChanged"));
        signal.setArguments({playerInterface, changed, QStringList{}});
        bus_.send(signal);
    }

    PlaybackController& player_;
    QDBusConnection bus_;
    QVariantMap properties_;
};
} // namespace

LinuxMprisController::LinuxMprisController(PlatformBridge& platform)
    : platform_(platform), bus_(QDBusConnection::sessionBus()) {}

LinuxMprisController::~LinuxMprisController() {
    if (!registered_) return;
    bus_.unregisterService(serviceName);
    bus_.unregisterObject(objectPath);
}

void LinuxMprisController::start(PlaybackController* player) {
    if (!player || registered_ || !isSupported()) return;
    auto* rootAdaptor = new RootAdaptor(this, platform_);
    auto* playerAdaptor = new PlayerAdaptor(this, *player, bus_);
    const bool objectRegistered = bus_.registerObject(objectPath, this, QDBusConnection::ExportAdaptors);
    if (objectRegistered && bus_.registerService(serviceName)) {
        registered_ = true;
        return;
    }
    if (objectRegistered) bus_.unregisterObject(objectPath);
    delete playerAdaptor;
    delete rootAdaptor;
}

} // namespace virela

#include "LinuxMprisController.moc"
