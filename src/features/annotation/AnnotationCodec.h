#pragma once

#include "AnnotationItem.h"
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>
#include <cmath>

namespace cgplay::AnnotationCodec {

// Project v1 uses numeric enums and "created". Standalone .review.json
// uses names and "created_time". Never silently coerce one into the other.
enum class Format { Session, Review };

inline bool valid(const AnnotationItem& item)
{
    if (!item.isValid() || item.id.trimmed().isEmpty() || item.frame < 0 ||
        !item.color.isValid() || item.type < AnnotationType::Arrow ||
        item.type >= AnnotationType::_COUNT || item.status < ReviewStatus::Open ||
        item.status >= ReviewStatus::_COUNT) return false;
    for (const auto& point : item.points)
        if (!std::isfinite(point.x()) || !std::isfinite(point.y())) return false;
    for (const auto& comment : item.comments)
        if (comment.status < ReviewStatus::Open || comment.status >= ReviewStatus::_COUNT) return false;
    return true;
}

inline QJsonArray encode(const QVector<AnnotationItem>& items, Format format = Format::Session)
{
    const bool review = format == Format::Review;
    const auto status = [review](ReviewStatus value) {
        return review ? QJsonValue(reviewStatusString(value)) : QJsonValue(static_cast<int>(value));
    };
    QJsonArray rows;
    for (const auto& item : items) {
        QJsonArray points, comments;
        for (const auto& p : item.points) points.append(QJsonArray{p.x(), p.y()});
        for (const auto& c : item.comments) {
            comments.append(QJsonObject{{"author", c.author}, {"text", c.text}, {"time", c.time},
                {"status", status(c.status)}, {"assignee", c.assignee}});
        }
        rows.append(QJsonObject{{"id", item.id}, {"frame", item.frame},
            {"type", review ? QJsonValue(annotationTypeString(item.type)) : QJsonValue(static_cast<int>(item.type))},
            {"color", item.color.name(QColor::HexArgb)}, {"author", item.author},
            {review ? "created_time" : "created", item.createdTime}, {"comment", item.comment},
            {"status", status(item.status)}, {"assignee", item.assignee},
            {"points", points}, {"comments", comments}});
    }
    return rows;
}

inline bool decode(const QJsonValue& value, QVector<AnnotationItem>* output = nullptr,
                   Format format = Format::Session)
{
    if (!value.isArray()) return false;
    const bool review = format == Format::Review;
    const auto strings = [](const QJsonObject& obj, std::initializer_list<const char*> fields) {
        for (const char* name : fields)
            if (obj.contains(name) && !obj.value(name).isString()) return false;
        return true;
    };
    const auto parseStatus = [review](const QJsonValue& field, ReviewStatus& out) {
        if (field.isUndefined()) return true;
        if (review) {
            out = reviewStatusFromString(field.toString());
            return field.isString() && reviewStatusString(out) == field.toString();
        }
        const int number = field.toInt(-1);
        if (number < 0 || number >= static_cast<int>(ReviewStatus::_COUNT)) return false;
        out = static_cast<ReviewStatus>(number);
        return true;
    };
    const QJsonArray rows = value.toArray();
    QSet<QString> ids;
    QVector<AnnotationItem> items;
    if (output) items.reserve(rows.size());
    for (const auto& row : rows) {
        if (!row.isObject()) return false;
        const auto obj = row.toObject();
        const auto id = obj["id"].toString();
        if (id.trimmed().isEmpty() || ids.contains(id) ||
            !strings(obj, {"author", "comment", "assignee", "created", "created_time", "color"}) ||
            (obj.contains("comments") && !obj["comments"].isArray())) return false;
        ids.insert(id);
        AnnotationItem item;
        item.id = id;
        item.frame = obj.contains("frame") ? obj["frame"].toInt(-1) : 0;
        if (obj.contains("type")) {
            if (review) {
                const auto name = obj["type"].toString();
                item.type = annotationTypeFromString(name);
                if (annotationTypeString(item.type) != name) return false;
            } else {
                const int type = obj["type"].toInt(-1);
                if (type < 0 || type >= static_cast<int>(AnnotationType::_COUNT)) return false;
                item.type = static_cast<AnnotationType>(type);
            }
        }
        if (obj.contains("color")) item.color = QColor(obj["color"].toString());
        if (!parseStatus(obj["status"], item.status)) return false;
        item.author = obj["author"].toString("user");
        item.createdTime = obj[review ? "created_time" : "created"].toString();
        item.comment = obj["comment"].toString();
        item.assignee = obj["assignee"].toString("Other");
        const auto points = obj["points"].toArray();
        if (points.isEmpty()) return false;
        item.points.reserve(points.size());
        for (const auto& point : points) {
            const auto xy = point.toArray();
            if (xy.size() != 2 || !xy[0].isDouble() || !xy[1].isDouble()) return false;
            item.points.append(QPointF(xy[0].toDouble(), xy[1].toDouble()));
        }
        const auto comments = obj["comments"].toArray();
        for (const auto& comment : comments) {
            if (!comment.isObject()) return false;
            const auto co = comment.toObject();
            Comment c;
            if (!co["text"].isString() || !strings(co, {"author", "time", "assignee"}) ||
                !parseStatus(co["status"], c.status)) return false;
            c.author = co["author"].toString("user");
            c.text = co["text"].toString();
            c.time = co["time"].toString();
            c.assignee = co["assignee"].toString("Other");
            item.comments.append(c);
        }
        if (!valid(item)) return false;
        if (output) items.append(std::move(item));
    }
    // Commit once. A bad final row must not clear the previous review.
    if (output) *output = std::move(items);
    return true;
}

} // namespace cgplay::AnnotationCodec
