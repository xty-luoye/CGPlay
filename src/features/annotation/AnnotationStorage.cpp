// CGPlay AnnotationStorage.cpp

#include "AnnotationStorage.h"
#include "AnnotationCodec.h"

#include <QFile>
#include <QSet>
#include <QSaveFile>
#include <QFileInfo>
#include <QDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QDebug>

namespace cgplay {

bool AnnotationStorage::save(const QVector<AnnotationItem>& annotations,
                              const QString& filepath)
{
    QFileInfo fi(filepath);
    QDir().mkpath(fi.path());

    QJsonObject root;
    root["version"] = 1;

    QSet<QString> ids;
    for (const auto& item : annotations) {
        if (!AnnotationCodec::valid(item) || ids.contains(item.id)) return false;
        ids.insert(item.id);
    }
    root["annotations"] = AnnotationCodec::encode(annotations, AnnotationCodec::Format::Review);

    QSaveFile f(filepath);
    if (!f.open(QIODevice::WriteOnly)) {
        qWarning() << "[AnnotationStorage] Cannot write:" << filepath;
        return false;
    }
    const QByteArray data = QJsonDocument(root).toJson(QJsonDocument::Indented);
    return f.write(data) == data.size() && f.commit();
}

QVector<AnnotationItem> AnnotationStorage::load(const QString& filepath)
{
    QVector<AnnotationItem> result;
    load(filepath, &result);
    return result;
}

bool AnnotationStorage::load(const QString& filepath, QVector<AnnotationItem>* annotations,
                             QString* error)
{
    const auto fail = [error](const QString& message) {
        if (error) *error = message;
        return false;
    };
    if (!annotations) return fail(QStringLiteral("缺少批注接收对象"));
    QVector<AnnotationItem> result;

    QFile f(filepath);
    if (!f.open(QIODevice::ReadOnly)) return fail(f.errorString());

    const QByteArray data = f.readAll();
    if (f.error() != QFileDevice::NoError) return fail(f.errorString());
    QJsonParseError parseError;
    QJsonDocument doc = QJsonDocument::fromJson(data, &parseError);
    f.close();

    if (parseError.error != QJsonParseError::NoError) return fail(parseError.errorString());
    if (!doc.isObject() || !doc.object().value("annotations").isArray())
        return fail(QStringLiteral("无效的批注 JSON：缺少 annotations 数组"));

    auto root = doc.object();
    if (root.contains("version") && root["version"].toInt(-1) != 1)
        return fail(QStringLiteral("不支持的批注版本"));
    if (!AnnotationCodec::decode(root["annotations"], &result, AnnotationCodec::Format::Review))
        return fail(QStringLiteral("批注记录无效，请检查标识、帧号、类型、坐标、颜色和评论。"));
    *annotations = std::move(result);
    if (error) error->clear();
    return true;
}

QString AnnotationStorage::getReviewPath(const QString& mediaPath)
{
    return QFileInfo(mediaPath).absoluteFilePath() + ".review.json";
}

} // namespace cgplay
