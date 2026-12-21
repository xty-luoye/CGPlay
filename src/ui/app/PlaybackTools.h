#pragma once

#include <QVector>
#include <functional>
#include <memory>

class QMenu;
class QWidget;
namespace cgplay {

class IPlaybackService;
struct GeneratedSubtitleCue;
using CurrentCaptions = std::function<QVector<GeneratedSubtitleCue>()>;

void installPlaybackTools(QWidget* owner, QMenu* playback, QMenu* more,
    const std::shared_ptr<IPlaybackService>&, CurrentCaptions);

} // namespace cgplay
