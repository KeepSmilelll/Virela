#include "platform/PlatformBridge.h"

#include <QVariantMap>
#include <QWindow>

namespace virela {

QString PlatformBridge::nativeAudioBackendName() {
#ifdef Q_OS_WIN
    return QStringLiteral("WASAPI");
#elif defined(Q_OS_MACOS)
    return QStringLiteral("CoreAudio");
#else
    return QStringLiteral("ALSA / PulseAudio");
#endif
}

void PlatformBridge::toggleMaximize(QWindow* window) {
    if (!window) return;
    if (window->visibility() == QWindow::Maximized) {
        window->showNormal();
    } else {
        window->showMaximized();
    }
}

} // namespace virela

#ifdef _WIN32
#include "platform/win32/Win32WindowHelper.h"
#include "platform/win32/Win32SmtcController.h"
#include "platform/win32/Win32TrayIcon.h"
#include "platform/win32/Win32GlobalHotkey.h"

namespace virela {

class Win32PlatformBridge final : public PlatformBridge {
public:
    explicit Win32PlatformBridge(QObject* parent = nullptr) : PlatformBridge(parent) {
        connect(&smtc_, &Win32SmtcController::playRequested, this, &PlatformBridge::mediaPlayRequested);
        connect(&smtc_, &Win32SmtcController::pauseRequested, this, &PlatformBridge::mediaPauseRequested);
        connect(&smtc_, &Win32SmtcController::stopRequested, this, &PlatformBridge::mediaStopRequested);
        connect(&smtc_, &Win32SmtcController::nextRequested, this, &PlatformBridge::mediaNextRequested);
        connect(&smtc_, &Win32SmtcController::previousRequested, this, &PlatformBridge::mediaPreviousRequested);

        connect(&tray_, &Win32TrayIcon::togglePlayPauseRequested, this, &PlatformBridge::mediaTogglePlayPauseRequested);
        connect(&tray_, &Win32TrayIcon::nextRequested, this, &PlatformBridge::mediaNextRequested);
        connect(&tray_, &Win32TrayIcon::previousRequested, this, &PlatformBridge::mediaPreviousRequested);
        connect(&tray_, &Win32TrayIcon::toggleMiniModeRequested, this, &PlatformBridge::toggleMiniModeRequested);
        connect(&tray_, &Win32TrayIcon::showWindowRequested, this, &PlatformBridge::showMainWindowRequested);
        connect(&tray_, &Win32TrayIcon::quitRequested, this, &PlatformBridge::quitRequested);

        connect(&hotkeys_, &Win32GlobalHotkey::togglePlayPauseRequested, this, &PlatformBridge::mediaTogglePlayPauseRequested);
        connect(&hotkeys_, &Win32GlobalHotkey::nextRequested, this, &PlatformBridge::mediaNextRequested);
        connect(&hotkeys_, &Win32GlobalHotkey::previousRequested, this, &PlatformBridge::mediaPreviousRequested);
        connect(&hotkeys_, &Win32GlobalHotkey::volumeUpRequested, this, &PlatformBridge::mediaVolumeUpRequested);
        connect(&hotkeys_, &Win32GlobalHotkey::volumeDownRequested, this, &PlatformBridge::mediaVolumeDownRequested);
        connect(&hotkeys_, &Win32GlobalHotkey::toggleMiniModeRequested, this, &PlatformBridge::toggleMiniModeRequested);
    }

    bool traySupported() const override { return true; }
    bool globalHotkeysSupported() const override { return true; }

    void attachMainWindow(QWindow* window, int titleBarHeightPx) override {
        windowHelper_.attach(window, titleBarHeightPx);
        tray_.attachWindow(window);
        hotkeys_.attachWindow(window);
    }

    void setWindowBackdrop(QWindow* window, const QString& backdropMode, bool isDark) override {
        windowHelper_.setBackdrop(window, backdropMode, isDark);
    }

    void setTitleBarHeight(int heightPx) override {
        windowHelper_.setTitleBarHeight(heightPx);
    }

    void setTitleBarDragEnabled(bool enabled) override {
        windowHelper_.setTitleBarDragEnabled(enabled);
    }

    void setTitleBarInteractiveRects(const QVariantList& rects) override {
        QVector<QRectF> parsed;
        parsed.reserve(rects.size());
        for (const QVariant& v : rects) {
            const QVariantMap m = v.toMap();
            const qreal w = m.value(QStringLiteral("width")).toReal();
            const qreal h = m.value(QStringLiteral("height")).toReal();
            if (w > 0.0 && h > 0.0) {
                parsed.push_back(QRectF(
                    m.value(QStringLiteral("x")).toReal(),
                    m.value(QStringLiteral("y")).toReal(),
                    w, h));
            }
        }
        windowHelper_.setInteractiveRects(parsed);
    }

    void toggleMaximize(QWindow* window) override {
        windowHelper_.toggleMaximize(window);
    }

    void initTray(const QString& tooltip) override { tray_.init(tooltip); }
    void updateTrayTooltip(const QString& tooltip) override { tray_.updateTooltip(tooltip); }
    void setTrayPlayingState(bool playing) override { tray_.setPlayingState(playing); }
    void shutdownTray() override { tray_.shutdown(); }

    void initMediaSession(QWindow* window) override { smtc_.init(window); }
    void updateMediaSessionTrack(const TrackInfo& track, const QImage& thumbnail) override {
        smtc_.updateTrack(track, thumbnail);
    }
    void updateMediaSessionState(PlaybackState state, int64_t posMs, int64_t durMs) override {
        smtc_.updatePlaybackState(state, posMs, durMs);
    }

    void setGlobalHotkeysEnabled(bool enabled) override {
        hotkeys_.setEnabled(enabled);
    }

private:
    Win32WindowHelper windowHelper_;
    Win32SmtcController smtc_;
    Win32TrayIcon tray_;
    Win32GlobalHotkey hotkeys_;
};

std::unique_ptr<PlatformBridge> PlatformBridge::create(QObject* parent) {
    return std::make_unique<Win32PlatformBridge>(parent);
}

} // namespace virela

#elif defined(Q_OS_MACOS)
#include "platform/macos/MacWindowHelper.h"

namespace virela {

class MacPlatformBridge final : public PlatformBridge {
public:
    using PlatformBridge::PlatformBridge;

    void attachMainWindow(QWindow* window, int) override { windowHelper_.attach(window); }
    void setWindowBackdrop(QWindow*, const QString&, bool) override {}
    void setTitleBarHeight(int) override {}
    void toggleMaximize(QWindow* window) override { windowHelper_.toggleZoom(window); }

private:
    MacWindowHelper windowHelper_;
};

std::unique_ptr<PlatformBridge> PlatformBridge::create(QObject* parent) {
    return std::make_unique<MacPlatformBridge>(parent);
}

} // namespace virela

#else
#ifdef VIRELA_HAS_DBUS_MPRIS
#include "platform/linux/LinuxMprisController.h"
#endif

namespace virela {

class LinuxPlatformBridge final : public PlatformBridge {
public:
    using PlatformBridge::PlatformBridge;

    void attachMainWindow(QWindow*, int) override {}
    void setWindowBackdrop(QWindow*, const QString&, bool) override {}
    void setTitleBarHeight(int) override {}

#ifdef VIRELA_HAS_DBUS_MPRIS
    bool mprisSupported() const override { return mpris_.isSupported(); }
    void setMediaSessionPlayer(PlaybackController* player) override { mpris_.start(player); }

private:
    LinuxMprisController mpris_{*this};
#endif
};

std::unique_ptr<PlatformBridge> PlatformBridge::create(QObject* parent) {
    return std::make_unique<LinuxPlatformBridge>(parent);
}

} // namespace virela

#endif
