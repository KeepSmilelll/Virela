#include "platform/macos/MacWindowHelper.h"

#include <QGuiApplication>
#include <QWindow>
#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>

namespace virela {

void MacWindowHelper::attach(QWindow* window) {
    if (!window || QGuiApplication::platformName() != QStringLiteral("cocoa")) return;

    const auto updateCorners = [window]() {
        const auto visibility = window->visibility();
        if (visibility == QWindow::Hidden) return;
        NSView* view = reinterpret_cast<NSView*>(window->winId());
        NSWindow* nativeWindow = view.window;
        nativeWindow.hasShadow = YES;
        nativeWindow.titleVisibility = NSWindowTitleHidden;
        nativeWindow.titlebarAppearsTransparent = YES;
        view.wantsLayer = YES;
        view.layer.cornerRadius = visibility == QWindow::Maximized || visibility == QWindow::FullScreen ? 0.0 : 10.0;
        view.layer.masksToBounds = YES;
        [view.window invalidateShadow];
    };
    QObject::connect(window, &QWindow::visibilityChanged, window, updateCorners);
    updateCorners();
}

void MacWindowHelper::toggleZoom(QWindow* window) {
    if (!window) return;
    if (window->visibility() == QWindow::Maximized || window->visibility() == QWindow::FullScreen) {
        window->showNormal();
    } else {
        window->showMaximized();
    }
}

} // namespace virela
