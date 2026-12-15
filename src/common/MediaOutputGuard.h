#pragma once
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QJsonObject>
#include <QRegularExpression>
#include <QUrl>

namespace cgplay {
class MediaOutputGuard {
    QString target;
    QHash<QString, QString> resolved;
    QString path(const QString& name) {
        auto it = resolved.constFind(name);
        if (it != resolved.cend()) return it.value();
        QFileInfo file(name);
        auto full = file.canonicalFilePath();
        if (full.isEmpty()) {
            const auto parent = file.absoluteDir().canonicalPath();
            full = parent.isEmpty() ? file.absoluteFilePath() : QDir(parent).filePath(file.fileName());
        }
        return resolved.insert(name, QDir::cleanPath(full)).value();
    }
public:
    explicit MediaOutputGuard(const QString& output) { target = path(output); }
    bool matches(const QString& media) {
        return !media.isEmpty() && !target.compare(path(media), Qt::CaseInsensitive);
    }
    bool family(const QString& base, const QString& prefix, const QString& suffix) {
        const QFileInfo sample(base + prefix + "0" + suffix);
        if (path(sample.absolutePath()).compare(path(QFileInfo(target).absolutePath()), Qt::CaseInsensitive)) return false;
        const QString stem = QDir::fromNativeSeparators(prefix).section('/', -1);
        return QRegularExpression("^" + QRegularExpression::escape(stem) + "[0-9]+" +
            QRegularExpression::escape(suffix) + "$", QRegularExpression::CaseInsensitiveOption)
            .match(QFileInfo(target).fileName()).hasMatch();
    }
    bool conflicts(const QString& media, const QJsonObject& clip = {}, bool sequence = false) {
        if (matches(media)) return true;
        const auto refs = clip["media_references"].toObject();
        for (const auto& v : refs) {
            const auto ref = v.toObject();
            if (matches(ref["target_url"].toString())) return true;
            if (ref.contains("target_url_base") && family(ref["target_url_base"].toString(),
                ref["name_prefix"].toString(), ref["name_suffix"].toString())) return true;
        }
        if (sequence && refs.isEmpty()) {
            static const QRegularExpression digits(R"(^(.*?)([0-9]+)(\.[^.]+)$)");
            QFileInfo f(media);
            const auto m = digits.match(f.fileName());
            if (m.hasMatch()) return family(f.absolutePath()+"/", m.captured(1), m.captured(3));
        }
        return false;
    }
};
}
