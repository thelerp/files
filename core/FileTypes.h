#pragma once

#include <QDateTime>
#include <QString>
#include <QVector>

namespace lerp::files {

struct FileEntry {
    QString name;
    QString path;
    bool isDir = false;
    bool isSymlink = false;
    bool isBrokenSymlink = false;
    bool isExecutable = false;
    bool isHidden = false;
    qint64 sizeBytes = 0;
    QString sizeText;
    qint64 modifiedMs = 0;
    QString modifiedText;
    QString typeText;
    QString mimeType;
    QString iconName;
    QString trashUri;   // non-empty for items inside GIO trash:///
    QString origPath;   // original path for Trash items (or parent folder for Search/Recent)
    bool hasThumb = false;
    bool selected = false;
};

QString formatBytes(qint64 bytes);
QString formatModified(const QDateTime& dt);
QString formatFolderTitle(const QString& path);

bool isImageSuffix(const QString& lowerSuffix);
bool isVideoSuffix(const QString& lowerSuffix);
bool isPdfSuffix(const QString& lowerSuffix);
bool isThumbnailableSuffix(const QString& lowerSuffix);
bool isTextPreviewable(const QString& lowerSuffix, const QString& mimeType);

QString iconNameForEntry(bool isDir, const QString& lowerSuffix, const QString& mimeType);
QString typeTextForEntry(bool isDir, bool isSymlink, const QString& lowerSuffix, const QString& mimeType);

QVector<FileEntry> scanDirectorySync(
    const QString& dirPath,
    bool showHidden,
    bool countDirItems,
    QString* errorOut = nullptr
);

QString readTextPreviewSync(const QString& filePath, qint64 maxBytes = 4096);

} // namespace lerp::files
