#pragma once
// CGPlay ReviewPanel.h — Phase 6: Comment Cards + QTabWidget
#include "AnnotationItem.h"
#include <QWidget>
#include <QTabWidget>
#include <QTreeWidget>
#include <QLineEdit>
#include <QComboBox>
#include <QPushButton>
#include <QVector>
#include <QLabel>
#include <QVBoxLayout>
#include <QFrame>
#include <QScrollArea>
#include <QColor>
#include <QPointer>
#include <QToolButton>
#include <QHash>

namespace cgplay {

class AnnotationManager;

class ReviewPanel : public QWidget
{
    Q_OBJECT
public:
    explicit ReviewPanel(AnnotationManager* mgr, QWidget* parent = nullptr);
    void refresh(const QVector<AnnotationItem>& all, int currentFrame = 0, double mediaFps = 0.0);
    void selectById(const QString& annId);
    void setToolsWidget(QWidget* widget);
    void setSettingsWidget(QWidget* widget);
    void setCurrentTab(int index);
    void applyReviewStyle();
    void setMediaDetails(const QString& details);
    void setPlaybackFrame(int frame);
    void resetComposer();

Q_SIGNALS:
    void jumpToFrame(int frame);
    void annotationSelected(const QString& annId);
    void annotationDeleted(const QString& annId);
    void annotationCommentEdited(const QString& annId, const QString& text);
    void createNoteRequested(const QString& text);
    void replyRequested(const QString& id, const QString& text);
    void statusRequested(const QString& id, int status);
    void toolSelected(const QString& toolName);

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    bool eventFilter(QObject* obj, QEvent* event) override;

private:
    void _setupReviewTab(QWidget* tab);
    void _setupMetadataTab(QWidget* tab);
    void _setupInfoTab(QWidget* tab);
    void _setupSettingsTab(QWidget* tab);
    void _filter();
    void _populateCards(const QVector<AnnotationItem>& anns);
    void _onDoubleClick(QTreeWidgetItem* item, int col);
    void _onClick(QTreeWidgetItem* item, int col);
    void _deleteSelected();
    void _setSelectedCard(QFrame* card, bool emitSignal = true);
    void _syncHighlight(bool preferSelection = false);
    void _revealSelectedCard();
    bool _revealPending = false;
    void _applyCardStyle(QFrame* card, const QColor& statusColor, bool selected);
    void _requestCommentEdit(const QString& annId);

    AnnotationManager*     _mgr;
    QVector<AnnotationItem> _annotations;

    QTabWidget*   _tabWidget     = nullptr;
    QWidget*      _reviewTab     = nullptr;
    QLineEdit*    _search        = nullptr;
    QComboBox*    _statusFilter  = nullptr;
    QComboBox*    _sortCombo     = nullptr;
    QBoxLayout*   _filterRow     = nullptr;
    QWidget* _filters = nullptr;
    QLineEdit* _composer = nullptr;
    QToolButton* _filterToggle = nullptr;
    QPushButton* _send = nullptr;
    QLabel* _metadata = nullptr;
    QLabel* _media = nullptr;
    QLabel* _listTitle = nullptr;
    QHash<QString,int> _numbers;
    QHash<int,QString> _firstAtFrame;
    QHash<QString,int> _sourceRows;
    QPushButton* _remove = nullptr;
    QHash<QString,QFrame*> _byId;
    QString _replyId;
    QString _activeId;
    void _updateMetadata();
    void _submit();
    void _beginReply(const QString& id, const QString& author);
    bool          _compactReview = false;
    bool          _tiny = false;
    QScrollArea*  _scrollArea    = nullptr;
    QWidget*      _cardContainer = nullptr;
    QVBoxLayout*  _cardLayout    = nullptr;
    QWidget*      _toolsHost     = nullptr;
    QVBoxLayout*  _toolsLayout   = nullptr;
    QWidget*      _settingsTabHost = nullptr;
    QVBoxLayout*  _settingsLayout = nullptr;
    QPointer<QWidget> _settingsWidget;
    QLabel*       _settingsPlaceholder = nullptr;
    QFrame*       _selectedCard  = nullptr;
    QString       _lastSignature;
    int           _currentFrame = 0;
    double        _mediaFps = 0.0;
};

} // namespace cgplay
