#pragma once

#include <QString>
#include <memory>
namespace cgplay { class IPlaybackService; }
class QWidget;
class QDialog;

namespace cgplay::shot {

// A separate timeline keeps model review independent of the current session,
// playback cache, comparison pair and all user edit state.
bool isScenePath(const QString&);
void enableSceneDrop(QWidget* target, QWidget* owner, std::weak_ptr<IPlaybackService> current);
QDialog* showWorkspace(QWidget*, const QString& scene = {}, std::weak_ptr<IPlaybackService> current = {});

} // namespace cgplay::shot
