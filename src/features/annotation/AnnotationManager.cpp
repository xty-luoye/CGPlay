// CGPlay AnnotationManager.cpp

#include "AnnotationManager.h"
#include "AnnotationCodec.h"
#include "annotation/api/IAnnotationViewBridge.h"

#include "common/core/ServiceLocator.h"
#include "common/events/api/EventTypes.h"
#include "common/events/api/IEventBus.h"

#include <QJsonArray>
#include <utility>

namespace cgplay {

AnnotationManager::AnnotationManager(QObject* parent)
    : QObject(parent) {}

// ─── CRUD ──────────────────────────────────────────────────────────────────────
QString AnnotationManager::add(const AnnotationItem& ann)
{
    auto item = ann;
    if (item.id.trimmed().isEmpty() || get(item.id)) {
        do { item.id = QUuid::createUuid().toString(QUuid::WithoutBraces).left(8); } while (get(item.id));
    }
    _annotations.append(item);
    _pushUndo({Edit::Add, {{_annotations.size() - 1, item}}});
    _notify();
    return item.id;
}

bool AnnotationManager::remove(const QString& annId)
{
    for (int i = 0; i < _annotations.size(); ++i) {
        if (_annotations[i].id == annId) {
            _pushUndo({Edit::Remove, {{i, _annotations[i]}}});
            _annotations.removeAt(i);
            _notify();
            return true;
        }
    }
    return false;
}

bool AnnotationManager::removeAtFrame(int frame)
{
    UndoEntry removed{Edit::Remove, {}};
    for (qsizetype i = 0; i < _annotations.size(); ++i) {
        const auto& item = _annotations.at(i);
        if (item.frame == frame) removed.items.append(IndexedItem{i, item});
    }
    if (removed.items.isEmpty()) return false;
    _pushUndo(std::move(removed));
    _annotations.removeIf([frame](const AnnotationItem& item) { return item.frame == frame; });
    _notify();
    return true;
}

bool AnnotationManager::update(const QString& annId, const AnnotationItem& newAnn)
{
    for (int i = 0; i < _annotations.size(); ++i) {
        if (_annotations[i].id == annId) {
            // Save old state for undo
            const AnnotationItem oldState = _annotations[i];

            // Apply new values
            _annotations[i].type    = newAnn.type;
            _annotations[i].color   = newAnn.color;
            _annotations[i].comment = newAnn.comment;
            _annotations[i].comments = newAnn.comments;
            _annotations[i].points  = newAnn.points;
            _annotations[i].status  = newAnn.status;
            _annotations[i].assignee = newAnn.assignee;

            _pushUndo({Edit::Update, {{i, oldState}}});
            _notify();
            return true;
        }
    }
    return false;
}

AnnotationItem* AnnotationManager::get(const QString& annId)
{
    for (auto& a : _annotations) {
        if (a.id == annId) return &a;
    }
    return nullptr;
}

const AnnotationItem* AnnotationManager::get(const QString& annId) const
{
    for (const auto& a : _annotations) {
        if (a.id == annId) return &a;
    }
    return nullptr;
}

QVector<AnnotationItem> AnnotationManager::getAtFrame(int frame) const
{
    _rebuildFrameLookupCache();
    return _annotationsByFrameCache.value(frame);
}

QSet<int> AnnotationManager::getFramesWithAnnotations() const
{
    _rebuildFrameLookupCache();
    QSet<int> frames;
    for (auto it = _annotationsByFrameCache.cbegin(); it != _annotationsByFrameCache.cend(); ++it) {
        frames.insert(it.key());
    }
    return frames;
}

QVector<AnnotationItem> AnnotationManager::all() const
{
    return _annotations;
}

void AnnotationManager::clear()
{
    _annotations.clear();
    _selectedAnnotationId.clear();
    _undoStack.clear();
    _redoStack.clear();
    _notify();
}

// ─── Undo / Redo ───────────────────────────────────────────────────────────────
void AnnotationManager::_pushUndo(UndoEntry entry)
{
    _undoStack.append(std::move(entry));
    if (_undoStack.size() > kMaxUndo)
        _undoStack.removeFirst();
    _redoStack.clear(); // new action resets redo history
}

bool AnnotationManager::undo()
{
    return _applyHistory(false);
}

bool AnnotationManager::redo()
{
    return _applyHistory(true);
}

bool AnnotationManager::_applyHistory(bool redo)
{
    auto& source = redo ? _redoStack : _undoStack;
    auto& target = redo ? _undoStack : _redoStack;
    if (source.isEmpty()) return false;
    auto entry = source.takeLast();
    // The drawing order is part of the review. All replacements clear both
    // stacks, so each operation can replay its original, ordered positions.
    if (entry.edit == Edit::Update) {
        for (auto& row : entry.items) std::swap(_annotations[row.index], row.item);
    } else if ((entry.edit == Edit::Add) == redo) {
        for (const auto& row : std::as_const(entry.items)) _annotations.insert(row.index, row.item);
    } else {
        for (auto it = entry.items.crbegin(); it != entry.items.crend(); ++it)
            _annotations.removeAt(it->index);
    }
    target.append(std::move(entry));
    _notify();
    return true;
}

void AnnotationManager::clearUndoStack()
{
    _undoStack.clear();
    _redoStack.clear();
}

// ─── 批量操作 ──────────────────────────────────────────────────────────────────
void AnnotationManager::fromList(const QVector<AnnotationItem>& list)
{
    _annotations = list;
    _selectedAnnotationId.clear();
    clearUndoStack();
    _notify();
}

QVector<AnnotationItem> AnnotationManager::toList() const
{
    return _annotations;
}

QString AnnotationManager::getFrameSummary(int frame) const
{
    auto anns = getAtFrame(frame);
    if (anns.isEmpty()) return {};
    QStringList previews;
    for (const auto& a : anns) {
        QString t = a.latestCommentText();
        if (!t.isEmpty())
            previews.append(t.mid(0, 20));
    }
    QString summary = QString("%1 annotations").arg(anns.size());
    if (!previews.isEmpty())
        summary += ": " + previews.join("; ");
    return summary;
}

QVector<AnnotationItem> AnnotationManager::annotations() const
{
    return all();
}

void AnnotationManager::replaceAnnotations(const QVector<AnnotationItem>& annotations)
{
    fromList(annotations);
}

void AnnotationManager::clearAnnotations()
{
    clear();
}

QString AnnotationManager::addAnnotation(const AnnotationItem& annotation)
{
    return add(annotation);
}

bool AnnotationManager::removeAnnotation(const QString& annotationId)
{
    return remove(annotationId);
}

bool AnnotationManager::removeSelectedAnnotation()
{
    return !_selectedAnnotationId.isEmpty() && remove(_selectedAnnotationId);
}

bool AnnotationManager::updateAnnotationComment(const QString& annotationId, const QString& text)
{
    auto* ann = get(annotationId);
    if (!ann) {
        return false;
    }

    if (ann->comment == text) return true;
    AnnotationItem updated = *ann;
    updated.comment = text;
    // Legacy reviews can mirror the primary text into a single history
    // record. Never overwrite a separate reply when editing the parent.
    if (updated.comments.size()==1 && updated.comments.first().text==ann->comment &&
        updated.comments.first().author==ann->author) {
        updated.comments.last().text = text;
    }
    return update(annotationId, updated);
}

QString AnnotationManager::createNote(const QString& text)
{
    AnnotationItem ann;
    ann.type = AnnotationType::Point;
    ann.comment = text;
    ann.author = QString::fromUtf8("用户");
    ann.status = ReviewStatus::Open;
    ann.color = _currentToolColor;
    ann.points.append(QPointF(0.5, 0.5));
    if (const auto* view = ServiceLocator::getService<IAnnotationViewBridge>()) {
        ann.frame = std::max(0, view->currentFrame());
        if (view->mediaWidth() > 0 && view->mediaHeight() > 0)
            ann.points[0] = QPointF(view->mediaWidth() * 0.5, view->mediaHeight() * 0.5);
    }
    return addAnnotation(ann);
}

void AnnotationManager::selectAnnotation(const QString& annotationId)
{
    if (_selectedAnnotationId == annotationId) {
        return;
    }
    _selectedAnnotationId = annotationId;
    _notify(false);
    Q_EMIT selectionChanged(_selectedAnnotationId);
}

QString AnnotationManager::selectedAnnotationId() const
{
    return _selectedAnnotationId;
}

void AnnotationManager::setTool(int tool)
{
    if (_currentTool == tool) {
        return;
    }
    _currentTool = tool;
    _notify(false);
}

int AnnotationManager::currentTool() const
{
    return _currentTool;
}

void AnnotationManager::setToolColor(const QColor& color)
{
    if (_currentToolColor == color) {
        return;
    }
    _currentToolColor = color;
    _notify(false);
}

QColor AnnotationManager::currentToolColor() const
{
    return _currentToolColor;
}

QString AnnotationManager::sessionKey() const
{
    return QStringLiteral("annotations");
}

void AnnotationManager::serializeInto(QJsonObject& root) const
{
    root[sessionKey()] = AnnotationCodec::encode(_annotations);
}

void AnnotationManager::deserializeFrom(const QJsonObject& root)
{
    QVector<AnnotationItem> items;
    if (AnnotationCodec::decode(root.value(sessionKey()), &items)) fromList(items);
}

// ─── Private ───────────────────────────────────────────────────────────────────
void AnnotationManager::_rebuildFrameLookupCache() const
{
    if (!_annotationsByFrameDirty) {
        return;
    }

    _annotationsByFrameCache.clear();
    for (const auto& annotation : _annotations) {
        _annotationsByFrameCache[annotation.frame].append(annotation);
    }
    _annotationsByFrameDirty = false;
}

void AnnotationManager::_notify(bool edited)
{
    if (edited) {
        if (!_selectedAnnotationId.isEmpty() && !std::as_const(*this).get(_selectedAnnotationId))
            _selectedAnnotationId.clear();
        _annotationsByFrameDirty = true;
        Q_EMIT dataChanged();
    }
    // Brush and selection events still refresh the overlay and review panel.
    if (auto* eventBus = ServiceLocator::getService<IEventBus>()) {
        eventBus->publish(AnnotationChangedEvent{ _annotations });
    }
    if (_onChanged)
        _onChanged();
}

} // namespace cgplay
