#include "FileTypes.h"

#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QMimeDatabase>
#include <QSet>
#include <QUrl>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace lerp::files {

namespace {

int quickCountDirEntries(const QString& dirPath, bool showHidden, int cap) {
    const QByteArray encoded = QFile::encodeName(dirPath);
    DIR* dir = ::opendir(encoded.constData());
    if (!dir) {
        return -1;
    }

    int count = 0;
    while (struct dirent* ent = ::readdir(dir)) {
        const char* name = ent->d_name;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
            continue;
        }
        if (!showHidden && name[0] == '.') {
            continue;
        }
        ++count;
        if (count > cap) {
            break;
        }
    }
    ::closedir(dir);
    return count;
}

const QSet<QString>& imageSuffixSet() {
    static const QSet<QString> set = {
        QStringLiteral("png"),
        QStringLiteral("jpg"),
        QStringLiteral("jpeg"),
        QStringLiteral("webp"),
        QStringLiteral("gif"),
        QStringLiteral("bmp"),
        QStringLiteral("svg"),
        QStringLiteral("avif"),
        QStringLiteral("heic"),
        QStringLiteral("heif"),
        QStringLiteral("jxl"),
        QStringLiteral("tif"),
        QStringLiteral("tiff"),
        QStringLiteral("ico"),
    };
    return set;
}

const QSet<QString>& videoSuffixSet() {
    static const QSet<QString> set = {
        QStringLiteral("mp4"), QStringLiteral("mkv"), QStringLiteral("webm"),
        QStringLiteral("avi"), QStringLiteral("mov"), QStringLiteral("flv"),
        QStringLiteral("wmv"), QStringLiteral("m4v"), QStringLiteral("ogv"),
        QStringLiteral("ts"),  QStringLiteral("m2ts"), QStringLiteral("3gp"),
        QStringLiteral("mpg"), QStringLiteral("mpeg"),
    };
    return set;
}

const QSet<QString>& audioSuffixSet() {
    static const QSet<QString> set = {
        QStringLiteral("mp3"), QStringLiteral("flac"), QStringLiteral("ogg"),
        QStringLiteral("opus"), QStringLiteral("wav"), QStringLiteral("m4a"),
        QStringLiteral("aac"), QStringLiteral("wma"),
    };
    return set;
}

const QSet<QString>& archiveSuffixSet() {
    static const QSet<QString> set = {
        QStringLiteral("zip"), QStringLiteral("tar"), QStringLiteral("gz"),
        QStringLiteral("tgz"), QStringLiteral("bz2"), QStringLiteral("xz"),
        QStringLiteral("zst"), QStringLiteral("7z"), QStringLiteral("rar"),
        QStringLiteral("lz4"),
    };
    return set;
}

const QSet<QString>& codeSuffixSet() {
    static const QSet<QString> set = {
        QStringLiteral("c"), QStringLiteral("cc"), QStringLiteral("cpp"),
        QStringLiteral("cxx"), QStringLiteral("h"), QStringLiteral("hh"),
        QStringLiteral("hpp"), QStringLiteral("hxx"), QStringLiteral("rs"),
        QStringLiteral("py"), QStringLiteral("go"), QStringLiteral("js"),
        QStringLiteral("mjs"), QStringLiteral("cjs"), QStringLiteral("ts"),
        QStringLiteral("tsx"), QStringLiteral("jsx"), QStringLiteral("qml"),
        QStringLiteral("sh"), QStringLiteral("bash"), QStringLiteral("zsh"),
        QStringLiteral("fish"), QStringLiteral("java"), QStringLiteral("kt"),
        QStringLiteral("cs"), QStringLiteral("rb"), QStringLiteral("php"),
        QStringLiteral("lua"), QStringLiteral("sql"), QStringLiteral("zig"),
        QStringLiteral("cmake"), QStringLiteral("meson"), QStringLiteral("make"),
        QStringLiteral("mk"), QStringLiteral("asm"), QStringLiteral("glsl"),
        QStringLiteral("wgsl"), QStringLiteral("swift"), QStringLiteral("dart"),
        QStringLiteral("scala"), QStringLiteral("ex"), QStringLiteral("exs"),
        QStringLiteral("hs"), QStringLiteral("ml"),
    };
    return set;
}

const QSet<QString>& configSuffixSet() {
    static const QSet<QString> set = {
        QStringLiteral("json"), QStringLiteral("jsonc"), QStringLiteral("toml"),
        QStringLiteral("yaml"), QStringLiteral("yml"), QStringLiteral("ini"),
        QStringLiteral("cfg"), QStringLiteral("conf"), QStringLiteral("xml"),
        QStringLiteral("nix"), QStringLiteral("desktop"), QStringLiteral("service"),
        QStringLiteral("env"), QStringLiteral("properties"),
    };
    return set;
}

const QSet<QString>& webSuffixSet() {
    static const QSet<QString> set = {
        QStringLiteral("html"), QStringLiteral("htm"), QStringLiteral("css"),
        QStringLiteral("scss"), QStringLiteral("sass"), QStringLiteral("less"),
        QStringLiteral("url"), QStringLiteral("webloc"),
    };
    return set;
}

const QSet<QString>& tableSuffixSet() {
    static const QSet<QString> set = {
        QStringLiteral("csv"), QStringLiteral("tsv"), QStringLiteral("ods"),
        QStringLiteral("xls"), QStringLiteral("xlsx"), QStringLiteral("sqlite"),
        QStringLiteral("db"), QStringLiteral("parquet"),
    };
    return set;
}

const QSet<QString>& keySuffixSet() {
    static const QSet<QString> set = {
        QStringLiteral("pem"), QStringLiteral("key"), QStringLiteral("pub"),
        QStringLiteral("crt"), QStringLiteral("cer"), QStringLiteral("p12"),
        QStringLiteral("pfx"), QStringLiteral("gpg"), QStringLiteral("asc"),
    };
    return set;
}

const QSet<QString>& packageSuffixSet() {
    static const QSet<QString> set = {
        QStringLiteral("so"), QStringLiteral("a"), QStringLiteral("o"),
        QStringLiteral("dll"), QStringLiteral("dylib"), QStringLiteral("deb"),
        QStringLiteral("rpm"), QStringLiteral("apk"), QStringLiteral("jar"),
        QStringLiteral("appimage"), QStringLiteral("flatpak"), QStringLiteral("wasm"),
    };
    return set;
}

const QSet<QString>& docSuffixSet() {
    static const QSet<QString> set = {
        QStringLiteral("md"), QStringLiteral("markdown"), QStringLiteral("txt"),
        QStringLiteral("rst"), QStringLiteral("log"), QStringLiteral("pdf"),
        QStringLiteral("doc"), QStringLiteral("docx"), QStringLiteral("odt"),
        QStringLiteral("rtf"), QStringLiteral("tex"), QStringLiteral("org"),
    };
    return set;
}

} // namespace

QString formatBytes(qint64 bytes) {
    if (bytes < 0) {
        return QStringLiteral("0 B");
    }
    constexpr double kKiB = 1024.0;
    constexpr double kMiB = kKiB * 1024.0;
    constexpr double kGiB = kMiB * 1024.0;
    constexpr double kTiB = kGiB * 1024.0;

    if (bytes < 1024) {
        return QStringLiteral("%1 B").arg(bytes);
    }
    if (bytes < static_cast<qint64>(kMiB)) {
        return QStringLiteral("%1 KiB").arg(static_cast<double>(bytes) / kKiB, 0, 'f', 1);
    }
    if (bytes < static_cast<qint64>(kGiB)) {
        return QStringLiteral("%1 MiB").arg(static_cast<double>(bytes) / kMiB, 0, 'f', 1);
    }
    if (bytes < static_cast<qint64>(kTiB)) {
        return QStringLiteral("%1 GiB").arg(static_cast<double>(bytes) / kGiB, 0, 'f', 1);
    }
    return QStringLiteral("%1 TiB").arg(static_cast<double>(bytes) / kTiB, 0, 'f', 1);
}

QString formatModified(const QDateTime& dt) {
    if (!dt.isValid()) {
        return QStringLiteral("—");
    }
    return dt.toString(QStringLiteral("yyyy-MM-dd HH:mm"));
}

QString formatFolderTitle(const QString& path) {
    const QString cleaned = QDir::cleanPath(path);
    if (cleaned == QStringLiteral("/")) {
        return QStringLiteral("/");
    }
    if (cleaned == QDir::cleanPath(QDir::homePath())) {
        return QStringLiteral("Home");
    }
    const QString name = QFileInfo(cleaned).fileName();
    return name.isEmpty() ? cleaned : name;
}

bool isImageSuffix(const QString& lowerSuffix) {
    return imageSuffixSet().contains(lowerSuffix);
}

bool isVideoSuffix(const QString& lowerSuffix) {
    return videoSuffixSet().contains(lowerSuffix);
}

bool isPdfSuffix(const QString& lowerSuffix) {
    return lowerSuffix == QLatin1String("pdf");
}

bool isThumbnailableSuffix(const QString& lowerSuffix) {
    return isImageSuffix(lowerSuffix) || isVideoSuffix(lowerSuffix) || isPdfSuffix(lowerSuffix);
}

bool isTextPreviewable(const QString& lowerSuffix, const QString& mimeType) {
    if (mimeType.startsWith(QStringLiteral("text/"))) {
        return true;
    }
    if (mimeType.contains(QStringLiteral("json")) ||
        mimeType.contains(QStringLiteral("xml")) ||
        mimeType.contains(QStringLiteral("javascript")) ||
        mimeType.contains(QStringLiteral("x-yaml")) ||
        mimeType.contains(QStringLiteral("x-toml")) ||
        mimeType.contains(QStringLiteral("x-shellscript")) ||
        mimeType.contains(QStringLiteral("x-python"))) {
        return true;
    }
    return codeSuffixSet().contains(lowerSuffix) ||
           configSuffixSet().contains(lowerSuffix) ||
           webSuffixSet().contains(lowerSuffix) ||
           lowerSuffix == QStringLiteral("md") ||
           lowerSuffix == QStringLiteral("markdown") ||
           lowerSuffix == QStringLiteral("txt") ||
           lowerSuffix == QStringLiteral("log") ||
           lowerSuffix == QStringLiteral("rst") ||
           lowerSuffix == QStringLiteral("org") ||
           lowerSuffix == QStringLiteral("csv") ||
           lowerSuffix == QStringLiteral("tsv") ||
           lowerSuffix == QStringLiteral("tex");
}

// Every returned string MUST be a valid key in lerp-look/ui/LucidePaths.js.
QString iconNameForEntry(bool isDir, const QString& lowerSuffix, const QString& mimeType) {
    if (isDir) {
        return QStringLiteral("folder");
    }
    if (isImageSuffix(lowerSuffix) || mimeType.startsWith(QStringLiteral("image/"))) {
        return QStringLiteral("wallpaper");
    }
    if (videoSuffixSet().contains(lowerSuffix) || mimeType.startsWith(QStringLiteral("video/"))) {
        return QStringLiteral("camera");
    }
    if (audioSuffixSet().contains(lowerSuffix) || mimeType.startsWith(QStringLiteral("audio/"))) {
        return QStringLiteral("volume");
    }
    if (keySuffixSet().contains(lowerSuffix)) {
        return QStringLiteral("key");
    }
    if (archiveSuffixSet().contains(lowerSuffix)) {
        return QStringLiteral("layers");
    }
    if (codeSuffixSet().contains(lowerSuffix)) {
        return QStringLiteral("terminal");
    }
    if (configSuffixSet().contains(lowerSuffix)) {
        return QStringLiteral("settings");
    }
    if (webSuffixSet().contains(lowerSuffix)) {
        return QStringLiteral("globe");
    }
    if (tableSuffixSet().contains(lowerSuffix)) {
        return QStringLiteral("grid");
    }
    if (packageSuffixSet().contains(lowerSuffix)) {
        return QStringLiteral("plugins");
    }
    if (docSuffixSet().contains(lowerSuffix) || mimeType.startsWith(QStringLiteral("text/"))) {
        return QStringLiteral("layers");
    }
    if (mimeType.contains(QStringLiteral("encrypted")) || lowerSuffix == QStringLiteral("kdbx")) {
        return QStringLiteral("lock");
    }
    return QStringLiteral("info");
}

QString typeTextForEntry(bool isDir, bool isSymlink, const QString& lowerSuffix, const QString& mimeType) {
    if (isDir) {
        return isSymlink ? QStringLiteral("Folder link") : QStringLiteral("Folder");
    }
    if (lowerSuffix == QStringLiteral("md") || lowerSuffix == QStringLiteral("markdown")) {
        return QStringLiteral("Markdown document");
    }
    if (lowerSuffix == QStringLiteral("cpp") || lowerSuffix == QStringLiteral("cc") || lowerSuffix == QStringLiteral("cxx")) {
        return QStringLiteral("C++ source");
    }
    if (lowerSuffix == QStringLiteral("hpp") || lowerSuffix == QStringLiteral("hh") || lowerSuffix == QStringLiteral("hxx")) {
        return QStringLiteral("C++ header");
    }
    if (lowerSuffix == QStringLiteral("c")) {
        return QStringLiteral("C source");
    }
    if (lowerSuffix == QStringLiteral("h")) {
        return QStringLiteral("C header");
    }
    if (lowerSuffix == QStringLiteral("qml")) {
        return QStringLiteral("QML file");
    }
    if (lowerSuffix == QStringLiteral("rs")) {
        return QStringLiteral("Rust source");
    }
    if (lowerSuffix == QStringLiteral("py")) {
        return QStringLiteral("Python script");
    }
    if (lowerSuffix == QStringLiteral("js") || lowerSuffix == QStringLiteral("mjs")) {
        return QStringLiteral("JavaScript file");
    }
    if (lowerSuffix == QStringLiteral("ts") || lowerSuffix == QStringLiteral("tsx")) {
        return QStringLiteral("TypeScript file");
    }
    if (lowerSuffix == QStringLiteral("json") || lowerSuffix == QStringLiteral("jsonc")) {
        return QStringLiteral("JSON document");
    }
    if (lowerSuffix == QStringLiteral("toml")) {
        return QStringLiteral("TOML config");
    }
    if (lowerSuffix == QStringLiteral("yaml") || lowerSuffix == QStringLiteral("yml")) {
        return QStringLiteral("YAML document");
    }
    if (lowerSuffix == QStringLiteral("nix")) {
        return QStringLiteral("Nix expression");
    }
    if (lowerSuffix == QStringLiteral("sh") || lowerSuffix == QStringLiteral("bash") ||
        lowerSuffix == QStringLiteral("zsh") || lowerSuffix == QStringLiteral("fish")) {
        return QStringLiteral("Shell script");
    }
    if (lowerSuffix == QStringLiteral("png")) {
        return QStringLiteral("PNG image");
    }
    if (lowerSuffix == QStringLiteral("jpg") || lowerSuffix == QStringLiteral("jpeg")) {
        return QStringLiteral("JPEG image");
    }
    if (lowerSuffix == QStringLiteral("webp")) {
        return QStringLiteral("WebP image");
    }
    if (lowerSuffix == QStringLiteral("gif")) {
        return QStringLiteral("GIF image");
    }
    if (lowerSuffix == QStringLiteral("svg")) {
        return QStringLiteral("SVG vector");
    }
    if (lowerSuffix == QStringLiteral("bmp")) {
        return QStringLiteral("BMP image");
    }
    if (lowerSuffix == QStringLiteral("pdf")) {
        return QStringLiteral("PDF document");
    }
    if (lowerSuffix == QStringLiteral("txt")) {
        return QStringLiteral("Plain text");
    }
    if (!lowerSuffix.isEmpty()) {
        return lowerSuffix.toUpper() + QStringLiteral(" file");
    }
    if (mimeType == QStringLiteral("application/octet-stream") || mimeType.isEmpty()) {
        return QStringLiteral("File");
    }
    return mimeType;
}

QVector<FileEntry> scanDirectorySync(
    const QString& dirPath,
    bool showHidden,
    bool countDirItems,
    QString* errorOut
) {
    QVector<FileEntry> results;
    const QFileInfo dirInfo(dirPath);
    if (!dirInfo.exists()) {
        if (errorOut) {
            *errorOut = QStringLiteral("Folder does not exist: %1").arg(dirPath);
        }
        return results;
    }
    if (!dirInfo.isDir()) {
        if (errorOut) {
            *errorOut = QStringLiteral("Not a folder: %1").arg(dirPath);
        }
        return results;
    }
    if (!dirInfo.isReadable()) {
        if (errorOut) {
            *errorOut = QStringLiteral("Permission denied: %1").arg(dirPath);
        }
        return results;
    }

    QDir::Filters filters = QDir::AllEntries | QDir::NoDotAndDotDot | QDir::System;
    if (showHidden) {
        filters |= QDir::Hidden;
    }

    QMimeDatabase mimeDb;
    QDirIterator it(dirPath, filters, QDirIterator::NoIteratorFlags);

    QElapsedTimer countBudget;
    countBudget.start();
    int dirsCounted = 0;

    while (it.hasNext()) {
        it.next();
        const QFileInfo info = it.fileInfo();
        const QString name = info.fileName();
        const bool isHidden = name.startsWith(QLatin1Char('.')) || info.isHidden();
        if (!showHidden && isHidden) {
            continue;
        }

        FileEntry entry;
        entry.name = name;
        entry.path = info.filePath();
        entry.isSymlink = info.isSymLink();
        entry.isBrokenSymlink = entry.isSymlink && !info.exists();
        entry.isDir = info.isDir();
        entry.isExecutable = !entry.isDir && !entry.isBrokenSymlink && info.isExecutable();
        entry.isHidden = isHidden;
        entry.sizeBytes = entry.isDir ? 0 : info.size();

        const QDateTime mod = info.lastModified();
        entry.modifiedMs = mod.isValid() ? mod.toMSecsSinceEpoch() : 0;
        entry.modifiedText = formatModified(mod);

        const QString lowerSuffix = info.suffix().toLower();
        if (entry.isDir) {
            entry.mimeType = QStringLiteral("inode/directory");
            entry.iconName = QStringLiteral("folder");
            entry.typeText = typeTextForEntry(true, entry.isSymlink, {}, entry.mimeType);
            if (countDirItems && dirsCounted < 128 && countBudget.elapsed() < 12) {
                const int n = quickCountDirEntries(entry.path, showHidden, 999);
                ++dirsCounted;
                if (n < 0) {
                    entry.sizeText = QStringLiteral("—");
                } else if (n > 999) {
                    entry.sizeText = QStringLiteral("999+ items");
                } else if (n == 1) {
                    entry.sizeText = QStringLiteral("1 item");
                } else {
                    entry.sizeText = QStringLiteral("%1 items").arg(n);
                }
            } else {
                entry.sizeText = QStringLiteral("—");
            }
        } else {
            // Content-sniff extensionless local files (Makefile, scripts, ELF binaries);
            // keep fast MatchExtension for normal files with extensions.
            const QMimeDatabase::MatchMode mode =
                (lowerSuffix.isEmpty() && !entry.isBrokenSymlink) ? QMimeDatabase::MatchDefault
                                                                  : QMimeDatabase::MatchExtension;
            const QMimeType mime = mimeDb.mimeTypeForFile(info, mode);
            entry.mimeType = mime.name();
            entry.iconName = iconNameForEntry(false, lowerSuffix, entry.mimeType);
            entry.typeText = entry.isBrokenSymlink
                ? QStringLiteral("Broken link")
                : typeTextForEntry(false, entry.isSymlink, lowerSuffix, entry.mimeType);
            entry.sizeText = formatBytes(entry.sizeBytes);
            entry.hasThumb = !entry.isBrokenSymlink && isThumbnailableSuffix(lowerSuffix);
        }

        results.append(std::move(entry));
    }

    return results;
}

QString readTextPreviewSync(const QString& filePath, qint64 maxBytes) {
    if (maxBytes <= 0) return {};
    const QByteArray encoded = QFile::encodeName(filePath);
    // Open non-blocking and verify S_ISREG so FIFOs / device nodes can NEVER hang the worker.
    const int fd = ::open(encoded.constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return {};

    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return {};
    }

    QByteArray raw;
    raw.resize(static_cast<qsizetype>(std::min<qint64>(maxBytes, std::max<qint64>(0, st.st_size))));
    qint64 totalRead = 0;
    while (totalRead < raw.size()) {
        const ssize_t n = ::read(fd, raw.data() + totalRead, static_cast<std::size_t>(raw.size() - totalRead));
        if (n <= 0) break;
        totalRead += n;
    }
    ::close(fd);
    raw.truncate(static_cast<qsizetype>(totalRead));
    if (raw.contains('\0')) {
        return {};
    }
    QString text = QString::fromUtf8(raw);
    if (st.st_size > maxBytes) {
        text.append(QStringLiteral("\n…"));
    }
    return text;
}

} // namespace lerp::files
