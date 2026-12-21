#pragma once

#include <QImage>
#include <QObject>
#include <QPointer>

class QDialog;
namespace cgplay {

class ViewerWidget;

// Only read back pixels on explicit request. These are display values, after
// zoom and color management, not scene-linear values or a file decoder.
QImage captureVisiblePicture(ViewerWidget* view);
QString displayedFrameLabel(ViewerWidget* view);

class FrameScope final : public QObject
{
public:
    explicit FrameScope(ViewerWidget*);
    void open();
    void close();
private:
    ViewerWidget* _view;
    QImage _reference;
    QString _referenceName;
    QPointer<QDialog> _dialog;
};

} // namespace cgplay
