#pragma once

#include <functional>
class QWidget;

namespace cgplay {
class ViewerWidget;
void openInspirationBoard(QWidget* owner, std::function<ViewerWidget*()> currentView);
} // namespace cgplay
