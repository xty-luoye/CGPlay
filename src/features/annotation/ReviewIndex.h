#pragma once
#include "AnnotationItem.h"
#include <QHash>
#include <algorithm>

namespace cgplay::review {
// Numbers are a presentation of the whole review, never IDs. Stable ties
// preserve paint order. Filtering, UI sort order and selection must not
// renumber the same annotation differently across the three views.
struct Mark {
    QString id;
    int frame = 0;
    bool resolved = false;
    bool operator==(const Mark& other) const
    {
        return id == other.id && frame == other.frame && resolved == other.resolved;
    }
};
inline QVector<Mark> index(const QVector<AnnotationItem>& items)
{
    QVector<Mark> marks;
    marks.reserve(items.size());
    for (const auto& a : items)
        marks.push_back({a.id,a.frame,a.status == ReviewStatus::Resolved});
    std::stable_sort(marks.begin(), marks.end(), [](const Mark& a, const Mark& b) {
        return a.frame < b.frame;
    });
    return marks;
}
inline QHash<QString,int> ordinals(const QVector<AnnotationItem>& items)
{
    const auto marks = index(items);
    QHash<QString,int> result;
    result.reserve(marks.size());
    for (int i=0; i<marks.size(); ++i) result.insert(marks[i].id,i+1);
    return result;
}

inline QString number(int ordinal)
{
    return QString::number(ordinal).rightJustified(2, QLatin1Char('0'));
}
} // namespace cgplay::review
