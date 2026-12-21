#pragma once

#include <QObject>
#include <QPointer>
#include <QVector>
#include <ftk/Core/RenderOptions.h>
#include <memory>

class QAction;
class QDialog;
class QMenu;
class QToolButton;
namespace tl { class Player; }

namespace cgplay {

class OcioManager;
class ViewerWidget;
class FrameScope;

struct ReviewLayer
{
    int index = 0;
    QString name;
    QString detail;
    bool data = false;
    bool mixable = false;
    bool light = false;
};

// State belongs to this view. Browsing channels or passes must not change
// a project's OCIO transform, exported colors, shortcuts or saved settings.
class ReviewInspector final : public QObject
{
public:
    ReviewInspector(ViewerWidget*, OcioManager*, QToolButton* channel, QToolButton* layer);
    ~ReviewInspector() override;
    void bind(const std::shared_ptr<tl::Player>&);
    void addMenus(QMenu*);
    void setChannel(ftk::ChannelDisplay);
    void sync();
    ftk::ChannelDisplay channel() const { return _channel; }
    enum class Matte { Black, Checkers, White, Opaque };
    Matte matte() const { return _channel == ftk::ChannelDisplay::Color && !dataLayer() ? _matte : Matte::Black; }
    bool isExr() const { return !_layers.isEmpty(); }
    bool bypassColor() const;
    bool dataLayer() const;
    void selectLayer(int index);
    void showLayers();
    void showMixer();
    void showScope();

private:
    void populateLayerMenu(QMenu*);
    void populateTransformMenu(QMenu*, int);
    void buildChannelMenu(QMenu*);
    void closeTools();
    ViewerWidget* _view;
    OcioManager* _ocio;
    QToolButton* _channelButton;
    QToolButton* _layerButton;
    QMenu* _channels;
    QMenu* _matteMenu = nullptr;
    Matte _matte = Matte::Black;
    QMenu* _passes;
    QMenu* _transform;
    QVector<ReviewLayer> _layers;
    std::weak_ptr<tl::Player> _player;
    QPointer<QDialog> _browser;
    QPointer<QDialog> _mixer;
    FrameScope* _scope = nullptr;
    QAction* _scopeAction = nullptr;
    int _index = -1;
    int _main = -1;
    bool _canMix = false;
    ftk::ChannelDisplay _channel = ftk::ChannelDisplay::Color;
};

} // namespace cgplay
