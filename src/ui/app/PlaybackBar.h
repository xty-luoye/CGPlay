#pragma once
// CGPlay PlaybackBar.h — Phase 7: 52px playback bar below Timeline
#include <QWidget>
#include <QToolButton>
#include <QLabel>
#include <QSlider>
#include <QString>
#include <memory>

class QTimer;
class QHBoxLayout;
class QAction;
class QResizeEvent;

namespace cgplay {

class IPlaybackService;

class PlaybackBar : public QWidget
{
    Q_OBJECT
public:
    explicit PlaybackBar(std::shared_ptr<IPlaybackService> playback,
                         QWidget* parent = nullptr);
    ~PlaybackBar() override;

    QToolButton* playBtn() const { return _btnPlay; }
    void setProgressButton(QToolButton* progress);
    void applyReviewStyle();
    void setPlayButtonColors(const QColor& background, const QColor& hover,
                             const QColor& pressed, const QColor& foreground);
    void setTranslationVisible(bool visible);
    bool translationVisible() const;
    void setTranslationMode(const QString& modeId);
    QString translationMode() const;
    int navigationStepFrames() const;
    void setNavigationStep(bool inSeconds, int amount);
    bool navigationInSeconds() const { return _navigationInSeconds; }
    int navigationStepAmount() const { return _navigationStepAmount; }
    void setDisplaySeconds(bool enabled);
    bool displaySeconds() const { return _displaySeconds; }

Q_SIGNALS:
    void fullscreenRequested();
    void translationVisibilityToggled(bool visible);
    void translationModeChanged(const QString& modeId);
    void navigationStepChanged(bool inSeconds, int amount);
    void displaySecondsChanged(bool enabled);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;

private:
    QToolButton* _makeBtn(const QString& text, const QString& tip, int size, bool accent=false);
    void _updateTranslationModeButton();
    void _onStateChanged(int state);
    void _refreshPlayGlyph();
    void _refreshPlaybackOptions();
    void _queueVolumeValue(int sliderValue);
    void _applyPendingVolume();
    void _updateResponsiveLayout();
    void _refreshTimeDisplay();
    void _refreshNavigationStep();

    std::shared_ptr<IPlaybackService> _playback;

    QToolButton* _btnPrev     = nullptr;
    QToolButton* _btnPlay     = nullptr;
    QToolButton* _btnNext     = nullptr;
    QToolButton* _btnTranslation = nullptr;
    QToolButton* _btnTranslationMode = nullptr;
    QToolButton* _btnSpeed  = nullptr;
    QAction*     _actQuickMode = nullptr;
    QAction*     _actHighQualityMode = nullptr;
    QToolButton* _btnLoop     = nullptr;
    QToolButton* _btnMute     = nullptr;
    QHBoxLayout* _readout = nullptr;
    QToolButton* _progress = nullptr;
    QToolButton* _first = nullptr;
    QToolButton* _last = nullptr;
    QToolButton* _expand = nullptr;
    QToolButton* _more = nullptr;
    QSlider* _inlineVolume = nullptr;
    bool _playing = false;
    QColor _playColor;
    QColor _playHoverColor;
    QColor _playPressedColor;
    QToolButton* _lblFrame    = nullptr;
    QToolButton* _btnNavigationStep = nullptr;
    QSlider*     _volSlider   = nullptr;
    QTimer*      _volumeApplyTimer = nullptr;
    int          _pendingVolumeValue = 1000;
    QString      _translationMode = QStringLiteral("quick-playback");
    bool         _navigationInSeconds = true;
    int          _navigationStepAmount = 5;
    bool         _displaySeconds = false;
};

} // namespace cgplay
