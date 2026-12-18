#pragma once

#include "annotation/AnnotationCodec.h"
#include "common/MediaOutputGuard.h"
#include "media/MediaProbe.h"

#include <QJsonDocument>
#include <QSaveFile>
#include <QRegularExpression>

namespace cgplay::SessionFile {

inline QString mediaKey(const QString& path)
{
    if (path.isEmpty()) return {};
    const QString key = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
#ifdef Q_OS_WIN
    return key.toCaseFolded();
#else
    return key;
#endif
}

inline bool isRecoveryName(const QString& name)
{
    static const QRegularExpression pattern(
        QStringLiteral("^_autosave(?:_[0-9a-f]{8}-(?:[0-9a-f]{4}-){3}[0-9a-f]{12})?\\.cgsession$"),
        QRegularExpression::CaseInsensitiveOption);
    return pattern.match(name).hasMatch();
}

inline bool validReviews(const QJsonObject& root)
{
    if (root.contains("annotations") && !AnnotationCodec::decode(root["annotations"])) return false;
    if (!root.contains("annotations_by_media")) return true;
    if (!root["annotations_by_media"].isObject()) return false;
    const auto others = root["annotations_by_media"].toObject();
    QSet<QString> keys{mediaKey(root["media"].toObject()["current_path"].toString())};
    for (auto it = others.begin(); it != others.end(); ++it) {
        const auto key = mediaKey(it.key());
        if (it.key().trimmed().isEmpty() || keys.contains(key) || !AnnotationCodec::decode(it.value()))
            return false;
        keys.insert(key);
    }
    return true;
}

// Immutable snapshot only. No widgets, model references or service lookups
// may cross the worker boundary. Keep the output check next to the commit.
inline QString write(const QString& path, const QJsonObject& root, const QString& reservedDirectory = {})
{
    if (path.isEmpty()) return QStringLiteral("无法分配会话保存路径。");
    if (!reservedDirectory.isEmpty() && isRecoveryName(QFileInfo(path).fileName()) &&
        MediaOutputGuard(reservedDirectory).matches(QFileInfo(path).absolutePath()))
        return QStringLiteral("恢复目录中的自动保存文件由播放器管理，请选择其他文件名。");
    if (!validReviews(root)) return QStringLiteral("批注数据无效，已保留原文件。");
    MediaOutputGuard guard(path);
    const auto current = root["media"].toObject()["current_path"].toString();
    const auto compare = root["compare"].toObject()["path"].toString();
    QSet<QString> checked;
    const auto conflicts = [&](const QString& source) {
        if (source.isEmpty() || checked.contains(source)) return false;
        checked.insert(source);
        return guard.conflicts(source, {}, MediaProbe::isStillImagePath(source));
    };
    bool conflict = conflicts(current) || conflicts(compare);
    const auto reviews = root["annotations_by_media"].toObject();
    for (auto it = reviews.begin(); !conflict && it != reviews.end(); ++it)
        conflict = conflicts(it.key());
    const auto rows = root["playlist"].toObject()["shots"].toArray();
    for (const auto& value : rows) {
        if (conflict) break;
        const auto row = value.toObject();
        const auto source = row["path"].toString();
        // Ordinary repeated shots share a single source/family check. An
        // OTIO clip can carry different references even for the same path.
        if (row.contains("clip") || row["otio_sequence"].toBool()) {
            conflict = guard.conflicts(source, row["clip"].toObject(), row["otio_sequence"].toBool() ||
                (row["last_frame"].toInt() > row["first_frame"].toInt() && MediaProbe::isStillImagePath(source)));
        } else {
            conflict = conflicts(source);
        }
    }
    if (conflict) return QStringLiteral("保存目标与源素材冲突，请选择其他位置。");

    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return file.errorString();
    const auto data = QJsonDocument(root).toJson(QJsonDocument::Compact);
    if (file.write(data) != data.size() || !file.commit())
        return QStringLiteral("无法完整写入会话文件。%1").arg(file.errorString());
    return {};
}

} // namespace cgplay::SessionFile
