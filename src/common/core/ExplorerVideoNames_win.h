#pragma once

#include <QCryptographicHash>
#include <QDir>

namespace cgplay::explorer_video {

inline QString objectPrefix(const QString& playerPath)
{
    const QString identity = QDir::fromNativeSeparators(playerPath).toCaseFolded()
        + QLatin1Char('|') + QDir::homePath().toCaseFolded();
    return QStringLiteral("Local\\CGPlay.Open.2.")
        + QString::fromLatin1(QCryptographicHash::hash(identity.toUtf8(), QCryptographicHash::Sha256).toHex())
        + QLatin1Char('.');
}

}
