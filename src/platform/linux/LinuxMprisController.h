#pragma once

#include <QDBusConnection>
#include <QObject>

namespace virela {

class PlatformBridge;
class PlaybackController;

class LinuxMprisController final : public QObject {
public:
    explicit LinuxMprisController(PlatformBridge& platform);
    ~LinuxMprisController() override;

    bool isSupported() const { return bus_.isConnected(); }
    void start(PlaybackController* player);

private:
    PlatformBridge& platform_;
    QDBusConnection bus_;
    bool registered_ = false;
};

} // namespace virela
