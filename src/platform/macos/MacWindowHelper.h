#pragma once

class QWindow;

namespace virela {

class MacWindowHelper {
public:
    void attach(QWindow* window);
    void toggleZoom(QWindow* window);
};

} // namespace virela
