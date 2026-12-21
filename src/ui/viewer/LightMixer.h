#pragma once

#include <QVector>
#include <memory>

class QDialog;
class QWidget;
namespace tl { class Player; }

namespace cgplay {
struct ReviewLayer;
struct ColorTransformSnapshot;

// An independent frame snapshot. No writable access to session or media.
QDialog* createLightMixer(QWidget*, const std::shared_ptr<tl::Player>&,
    const QVector<ReviewLayer>&, const ColorTransformSnapshot&, int frameNumber);
} // namespace cgplay
