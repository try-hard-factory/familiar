#ifndef MODEL_ASSET_PATH_H
#define MODEL_ASSET_PATH_H

#include <QFileInfo>
#include <QString>

// Resolve symlinks before checking containment. Qt canonical paths use
// forward slashes on all platforms, including Windows drive roots.
inline QString model_asset_path(const QString& root, const QString& candidate)
{
    QString directory = QFileInfo(root).canonicalFilePath();
    if (directory.isEmpty()) {
        return {};
    }
    if (!directory.endsWith(QLatin1Char('/'))) {
        directory += QLatin1Char('/');
    }
    const QString path = QFileInfo(candidate).canonicalFilePath();
    return path.startsWith(directory) ? path : QString{};
}

#endif
