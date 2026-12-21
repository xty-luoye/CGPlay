#include "ReviewInspector.h"
#include "FrameScope.h"
#include "LightMixer.h"
#include "ViewerWidget.h"
#include "ocio/OcioManager.h"
#include "playback/api/IPlaybackService.h"

#include <tlRender/Timeline/Player.h>
#include <tlRender/IO/IO.h>
#include <ftk/Core/Image.h>

#include <algorithm>
#include <QActionGroup>
#include <QApplication>
#include <QDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QSignalBlocker>
#include <QToolButton>
#include <QVBoxLayout>

namespace cgplay {
namespace {
using Channel = ftk::ChannelDisplay;
QString menuText(QString name) { return name.replace('&', QStringLiteral("&&")); }

QString channelName(Channel channel)
{
    switch (channel) {
    case Channel::Red: return QStringLiteral("R");
    case Channel::Green: return QStringLiteral("G");
    case Channel::Blue: return QStringLiteral("B");
    case Channel::Alpha: return QStringLiteral("A");
    default: return QStringLiteral("RGB");
    }
}

bool isData(const QString& name)
{
    static const QRegularExpression pattern(
        QStringLiteral(R"((?:^|[._/\s-])(?:n|p|z|normals?|position|depth|velocity|motion(?:vectors?)?|uv|id|objectid|materialid|mask|disparity|crypto[^._/\s-]*)(?:$|[._/\s-]))"),
        QRegularExpression::CaseInsensitiveOption);
    return pattern.match(name).hasMatch();
}

bool isLight(const QString& name)
{
    static const QRegularExpression pattern(
        QStringLiteral("light|key|fill|rim|sun|sky|bounce|direct|specular|diffuse|emission|灯|光照"),
        QRegularExpression::CaseInsensitiveOption);
    return pattern.match(name).hasMatch();
}

QString layerText(const ReviewLayer& layer)
{
    return QStringLiteral("%1    %2    ·    %3").arg(layer.index + 1, 2, 10, QLatin1Char('0'))
        .arg(layer.name, layer.detail);
}

void showTool(QDialog* dialog)
{
    if (qApp->property("cgplay.automationBackground").toBool()) {
        dialog->setAttribute(Qt::WA_DontShowOnScreen);
        dialog->setAttribute(Qt::WA_ShowWithoutActivating);
    }
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->show();
    if (!dialog->testAttribute(Qt::WA_DontShowOnScreen)) dialog->raise();
}
} // namespace

ReviewInspector::ReviewInspector(ViewerWidget* view, OcioManager* ocio, QToolButton* channel, QToolButton* layer)
    : QObject(view), _view(view), _ocio(ocio), _channelButton(channel), _layerButton(layer),
      _channels(new QMenu(QStringLiteral("查看通道"), view)),
      _passes(new QMenu(QStringLiteral("图层与灯光"), view)),
      _transform(new QMenu(QStringLiteral("色彩空间"), view)),
      _scope(new FrameScope(view))
{
    _channels->setObjectName(QStringLiteral("ViewChannelMenu"));
    _passes->setObjectName(QStringLiteral("ViewLayersMenu"));
    _transform->setObjectName(QStringLiteral("ViewTransformMenu"));
    buildChannelMenu(_channels);
    for (auto* button : {channel, layer}) {
        button->setToolButtonStyle(Qt::ToolButtonTextOnly);
        button->setPopupMode(QToolButton::InstantPopup);
    }
    channel->setMenu(_channels);
    layer->setMenu(_passes);
    channel->setFixedSize(64, 30);
    layer->setFixedSize(138, 30);
    connect(_passes, &QMenu::aboutToShow, this, [this] { populateLayerMenu(_passes); });
    for (int i = 0; i < 3; ++i) {
        auto* submenu = _transform->addMenu(QStringList{QStringLiteral("输入空间"),
            QStringLiteral("显示设备"), QStringLiteral("视图变换")}.at(i));
        submenu->setObjectName(QStringLiteral("ViewTransformChoice%1").arg(i));
        connect(submenu, &QMenu::aboutToShow, this, [this, submenu, i] { populateTransformMenu(submenu, i); });
    }
    _transform->addSeparator();
    auto* reset = _transform->addAction(QStringLiteral("曝光归零，恢复标准伽马"));
    reset->setObjectName(QStringLiteral("ViewResetGrade"));
    connect(reset, &QAction::triggered, this, [this] {
        if (_ocio) { _ocio->setExposure(0.F); _ocio->setGamma(1.F); }
    });
    auto* settings = _transform->addAction(QStringLiteral("配置与显示设置…"));
    connect(settings, &QAction::triggered, this, [this] { if (_ocio) _ocio->showSettings(_view); });
    _transform->setEnabled(_ocio != nullptr);
    _scopeAction = new QAction(QStringLiteral("画面体检与参考帧…"), this);
    _scopeAction->setObjectName(QStringLiteral("ViewFrameScope"));
    connect(_scopeAction, &QAction::triggered, this, &ReviewInspector::showScope);
    sync();
}

ReviewInspector::~ReviewInspector() { closeTools(); }

void ReviewInspector::closeTools()
{
    if (_browser) _browser->close();
    if (_mixer) _mixer->close();
    _browser.clear();
    _mixer.clear();
    _scope->close();
}

void ReviewInspector::addMenus(QMenu* menu)
{
    if (!menu || menu->actions().contains(_channels->menuAction())) return;
    connect(menu,&QMenu::aboutToShow,this,&ReviewInspector::sync);
    menu->addMenu(_channels);
    menu->addMenu(_passes);
    menu->addMenu(_transform);
    menu->addAction(_scopeAction);
}

void ReviewInspector::buildChannelMenu(QMenu* menu)
{
    auto* group = new QActionGroup(menu);
    group->setExclusive(true);
    const auto add = [this, menu, group](Channel value, const QString& text) {
        auto* action = menu->addAction(text);
        action->setObjectName(QStringLiteral("Channel") + channelName(value));
        action->setCheckable(true);
        action->setData(static_cast<int>(value));
        group->addAction(action);
        connect(action, &QAction::triggered, this, [this, value] { setChannel(value); });
    };
    add(Channel::Color, QStringLiteral("RGB     彩色"));
    menu->addSeparator();
    add(Channel::Red, QStringLiteral("R          红通道"));
    add(Channel::Green, QStringLiteral("G          绿通道"));
    add(Channel::Blue, QStringLiteral("B          蓝通道"));
    add(Channel::Alpha, QStringLiteral("A          透明度"));
    menu->addSeparator();
    _matteMenu=menu->addMenu(QStringLiteral("RGB 透明背景"));
    _matteMenu->setObjectName(QStringLiteral("ViewMatteMenu"));
    auto* backgrounds=new QActionGroup(_matteMenu);
    const auto choice=[this,backgrounds](Matte value,const char* id,const QString& label) {
        auto* action=_matteMenu->addAction(label);
        action->setObjectName(QString::fromLatin1(id));
        action->setCheckable(true);
        action->setData(int(value));
        backgrounds->addAction(action);
        connect(action,&QAction::triggered,this,[this,value] {
            _matte=value;
            _channel=Channel::Color;
            sync();_view->_inspectionChanged();
        });
    };
    choice(Matte::Black,"MatteBlack",QStringLiteral("黑色"));
    choice(Matte::Checkers,"MatteCheckers",QStringLiteral("棋盘格"));
    choice(Matte::White,"MatteWhite",QStringLiteral("白色"));
    choice(Matte::Opaque,"MatteOpaque",QStringLiteral("忽略 Alpha，查看原始 RGB"));
}

void ReviewInspector::bind(const std::shared_ptr<tl::Player>& player)
{
    closeTools();
    _player = player;
    _matte=Matte::Black;
    _layers.clear();
    _main = _index = -1;
    _canMix = false;
    if (player) {
        const auto& video = player->getIOInfo().video;
        const bool exr = QString::fromStdString(player->getPath().getExt()).endsWith(QStringLiteral("exr"), Qt::CaseInsensitive);
        int preferred = -1;
        for (size_t i = 0; i < video.size(); ++i) {
            const auto& info = video[i];
            const int channels = ftk::getChannelCount(info.type);
            QString name = QString::fromStdString(info.name).simplified();
            if (name.isEmpty()) name = QStringLiteral("图层 %1").arg(i + 1);
            const bool data = exr && (channels < 3 || isData(name));
            const bool floats = info.type == ftk::ImageType::RGB_F16 || info.type == ftk::ImageType::RGBA_F16 ||
                info.type == ftk::ImageType::RGB_F32 || info.type == ftk::ImageType::RGBA_F32 ||
                info.type == ftk::ImageType::RGB_F16_P;
            const bool primary = name.compare(QStringLiteral("RGB"), Qt::CaseInsensitive) == 0 ||
                name.compare(QStringLiteral("RGBA"), Qt::CaseInsensitive) == 0 ||
                name.compare(QStringLiteral("beauty"), Qt::CaseInsensitive) == 0 ||
                name.compare(QStringLiteral("combined"), Qt::CaseInsensitive) == 0;
            if (primary && !data && preferred < 0) preferred = static_cast<int>(i);
            if (_main < 0 && !data) _main = static_cast<int>(i);
            const bool light = !data && isLight(name);
            const QString detail = QStringLiteral("%1  ·  %2 位  ·  %3 × %4")
                .arg(data ? QStringLiteral("数据") : light ? QStringLiteral("灯光") : QStringLiteral("颜色"))
                .arg(ftk::getBitDepth(info.type)).arg(info.size.w).arg(info.size.h);
            _layers.append({static_cast<int>(i), name, detail, data, exr && !data && floats && !primary, light});
        }
        if (preferred >= 0) _main = preferred;
        if (_main < 0 && !_layers.isEmpty()) _main = 0;
        _index = player->getVideoLayer();
        if (_index < 0 || _index >= _layers.size()) _index = -1;
        // Multiple encoded video streams are not necessarily switchable passes.
        if (!exr) { _layers.clear(); _index = _main = -1; }
        _canMix = _layers.size() > 1 && std::any_of(_layers.cbegin(), _layers.cend(),
            [](const ReviewLayer& layer) { return layer.mixable; });
    }
    _channel = Channel::Color;
    sync();
    _view->_inspectionChanged();
}

bool ReviewInspector::dataLayer() const
{
    return _index >= 0 && _index < _layers.size() && _layers.at(_index).data;
}

bool ReviewInspector::bypassColor() const { return dataLayer() || _channel == Channel::Alpha; }

void ReviewInspector::sync()
{
    for (auto* action : _channels->actions()) {
        if (action->isCheckable()) action->setChecked(action->data().toInt() == static_cast<int>(_channel));
    }
    const bool layered = _layers.size() > 1;
    const auto player = _player.lock();
    const bool media = player && !player->getIOInfo().video.empty();
    const bool compare = player && !player->getCompare().empty();
    _scopeAction->setEnabled(media && !compare);
    _channelButton->setEnabled(media);
    _channelButton->setText(channelName(_channel));
    QString hint=QStringLiteral("查看通道  ·  %1").arg(channelName(_channel));
    _matteMenu->setEnabled(media && !dataLayer());
    for (auto* option:_matteMenu->actions()) {
        const bool selected=option->data().toInt()==int(_matte);
        option->setChecked(selected);
        if (selected && matte()!=Matte::Black) hint+=QStringLiteral("  ·  ")+option->text();
    }
    _channelButton->setToolTip(hint);
    _channelButton->setAccessibleName(_channelButton->toolTip());
    _passes->setEnabled(layered && !compare);
    _layerButton->setVisible(layered && _view->width() >= 410);
    _layerButton->setEnabled(!compare);
    if (!layered) _layerButton->setAccessibleName({});
    if (layered && _index >= 0) {
        const auto& layer = _layers.at(_index);
        _layerButton->setText(menuText(_layerButton->fontMetrics().elidedText(layer.name, Qt::ElideMiddle, 105)));
        _layerButton->setToolTip(layerText(layer).toHtmlEscaped());
        _layerButton->setAccessibleName(QStringLiteral("当前图层  %1").arg(layer.name));
    }
}

void ReviewInspector::setChannel(Channel channel)
{
    if (_channel == channel) return;
    _channel = channel;
    sync();
    _view->_inspectionChanged();
}

void ReviewInspector::selectLayer(int index)
{
    const auto player = _player.lock();
    if (!player || !player->getCompare().empty() || index < 0 || index >= _layers.size() ||
        index >= static_cast<int>(player->getIOInfo().video.size())) return;
    if (index != player->getVideoLayer()) player->setVideoLayer(index);
    _index = index;
    // Restore RGB on layer changes. A preferred background remains dormant
    // while inspecting numeric data such as normals or depth.
    _channel = Channel::Color;
    sync();
    _view->_inspectionChanged();
}

void ReviewInspector::populateLayerMenu(QMenu* menu)
{
    menu->clear();
    const auto player=_player.lock();
    if (_layers.size() <= 1 || !player || !player->getCompare().empty()) return;
    const auto add = [menu](const char* name, const QString& title) {
        auto* a = menu->addAction(title);
        a->setObjectName(QString::fromLatin1(name));
        return a;
    };
    connect(add("LayerSearch", QStringLiteral("查找图层…")), &QAction::triggered, this, &ReviewInspector::showLayers);
    auto* mix = add("LayerMix", QStringLiteral("灯光混合台…"));
    mix->setEnabled(_canMix);
    connect(mix, &QAction::triggered, this, &ReviewInspector::showMixer);
    menu->addSeparator();
    connect(add("LayerMain", QStringLiteral("恢复主画面")), &QAction::triggered, this, [this] { selectLayer(_main); });
    connect(add("LayerPrev", QStringLiteral("上一层")), &QAction::triggered, this, [this] {
        selectLayer((_index + _layers.size() - 1) % _layers.size());
    });
    connect(add("LayerNext", QStringLiteral("下一层")), &QAction::triggered, this, [this] {
        selectLayer((_index + 1) % _layers.size());
    });
    menu->addSeparator();
    // A search dialog scales to hundreds of passes without a screen-high menu.
    for (const auto& layer : _layers) {
        if (layer.index >= 12 && layer.index != _index) continue;
        auto* act = menu->addAction(menuText(menu->fontMetrics().elidedText(
            QStringLiteral("%1   %2").arg(layer.index + 1, 2, 10, QChar('0')).arg(layer.name), Qt::ElideMiddle, 274)));
        act->setCheckable(true);
        act->setChecked(layer.index == _index);
        act->setData(layer.index);
        act->setToolTip(layerText(layer).toHtmlEscaped());
        connect(act, &QAction::triggered, this, [this, index = layer.index] { selectLayer(index); });
    }
}

void ReviewInspector::populateTransformMenu(QMenu* menu, int kind)
{
    menu->clear();
    if (!_ocio) return;
    const auto opts = _ocio->previewTransformSettings();
    const auto items = kind == 0 ? _ocio->availableColorSpaces() :
        kind == 1 ? _ocio->availableDisplays() : _ocio->availableViews(opts.display);
    const QString current = kind == 0 ? opts.input : kind == 1 ? opts.display : opts.view;
    for (const auto& name : items) {
        auto* action = menu->addAction(menuText(name));
        action->setCheckable(true);
        action->setChecked(name == current);
        action->setData(name);
        connect(action, &QAction::triggered, this, [this, kind, name] {
            auto candidate = _ocio->previewTransformSettings();
            candidate.enabled = true;
            if (kind == 0) candidate.input = name;
            else if (kind == 1) {
                candidate.display = name;
                if (!_ocio->availableViews(name).contains(candidate.view)) candidate.view.clear();
            } else candidate.view = name;
            QString error;
            if (!_ocio->applyConfiguration(candidate, &error)) {
                auto* message = new QMessageBox(QMessageBox::Warning, QStringLiteral("无法切换色彩空间"),
                    {}, QMessageBox::Ok, _view);
                message->setTextFormat(Qt::PlainText);
                message->setText(error);
                showTool(message);
            }
        });
    }
}

void ReviewInspector::showLayers()
{
    if (_layers.size() < 2 || _player.expired()) return;
    if (_browser) { showTool(_browser); return; }
    auto* dlg = new QDialog(_view);
    _browser = dlg;
    dlg->setObjectName(QStringLiteral("ViewLayerBrowser"));
    dlg->setWindowTitle(QStringLiteral("图层与灯光"));
    dlg->resize(468, 490);
    auto* body = new QVBoxLayout(dlg);
    body->setContentsMargins(16, 16, 16, 16);
    body->setSpacing(10);
    auto* query = new QLineEdit(dlg);
    query->setMinimumHeight(34);
    query->setPlaceholderText(QStringLiteral("搜索图层名、灯光或数据…"));
    query->setObjectName(QStringLiteral("LayerFilter"));
    query->setAccessibleName(QStringLiteral("筛选图层"));
    query->setClearButtonEnabled(true);
    body->addWidget(query);
    auto* list = new QListWidget(dlg);
    list->setObjectName(QStringLiteral("LayerList"));
    list->setStyleSheet(QStringLiteral("QListWidget#LayerList::item { padding: 5px 9px; border-radius: 4px; } "
        "QListWidget#LayerList::item:selected { background: #81461F; color: white; }"));
    list->setAccessibleName(QStringLiteral("可用图层"));
    list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    list->setTextElideMode(Qt::ElideMiddle);
    list->setUniformItemSizes(true);
    for (const auto& layer : _layers) {
        auto* row = new QListWidgetItem(layerText(layer), list);
        row->setSizeHint(QSize(0, 36));
        row->setToolTip(row->text().toHtmlEscaped());
    }
    body->addWidget(list, 1);
    auto* count = new QLabel(dlg);
    body->addWidget(count);
    auto* buttons = new QHBoxLayout();
    auto* reset = new QPushButton(QStringLiteral("主画面"), dlg);
    auto* mix = new QPushButton(QStringLiteral("灯光混合台…"), dlg);
    auto* close = new QPushButton(QStringLiteral("完成"), dlg);
    for (auto* button : {reset, mix, close}) { button->setAutoDefault(false); button->setMinimumHeight(32); }
    buttons->addWidget(reset);
    buttons->addWidget(mix);
    buttons->addStretch();
    buttons->addWidget(close);
    body->addLayout(buttons);
    mix->setEnabled(_canMix);
    auto filter = [list, count, this](const QString& text) {
        const QSignalBlocker blocked(list);
        int matches = 0, first = -1;
        const auto words = text.simplified().split(' ', Qt::SkipEmptyParts);
        for (int i = 0; i < list->count(); ++i) {
            auto* item = list->item(i);
            const bool ok = std::all_of(words.cbegin(), words.cend(), [item](const QString& word) {
                return item->text().contains(word, Qt::CaseInsensitive);
            });
            item->setHidden(!ok);
            if (ok && !matches++) first = i;
        }
        count->setText(matches ? QStringLiteral("%1 / %2 层   ·   点选或用 ↑ ↓ 切换，回车查看").arg(matches).arg(list->count())
                               : QStringLiteral("未找到图层，试试其他名称"));
        list->setCurrentRow(_index >= 0 && !list->isRowHidden(_index) ? _index : first);
    };
    connect(query, &QLineEdit::textChanged, dlg, filter);
    connect(query, &QLineEdit::returnPressed, dlg, [this, list] { selectLayer(list->currentRow()); });
    connect(list, &QListWidget::currentRowChanged, this, &ReviewInspector::selectLayer);
    connect(list, &QListWidget::itemClicked, dlg, [this, list](QListWidgetItem* item) {
        if (list->row(item) != _index) selectLayer(list->row(item));
    });
    connect(reset, &QPushButton::clicked, dlg, [this, query, list] {
        query->clear();
        selectLayer(_main);
        list->setCurrentRow(_main);
    });
    connect(mix, &QPushButton::clicked, this, &ReviewInspector::showMixer);
    connect(close, &QPushButton::clicked, dlg, &QDialog::accept);
    filter({});
    showTool(dlg);
    query->setFocus();
}

void ReviewInspector::showMixer()
{
    auto player = _player.lock();
    if (!player || !_canMix || !player->getCompare().empty()) return;
    if (_mixer) { showTool(_mixer); return; }
    auto* playback = _view->playbackService();
    playback->pause();
    _mixer = createLightMixer(_view, player, _layers,
        _ocio ? _ocio->exportColorSnapshot() : ColorTransformSnapshot{}, playback->currentFrame() + 1);
    showTool(_mixer);
}

void ReviewInspector::showScope() { _scope->open(); }

} // namespace cgplay
