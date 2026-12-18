// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 GM (Flea); adapted under MIT, see LICENSES/Flea-MIT.txt.
// Routing, URI/cache/failure identity and field-code expansion adapted from Flea (MIT).
#include "ThumbnailCache.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QImageReader>
#include <QImageWriter>
#include <QMimeDatabase>
#include <QProcess>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTemporaryFile>
#include <QUrl>
#include <sys/stat.h>
#include <unistd.h>
#include <signal.h>

namespace {
int cachePixels(int size) {
    return size <= 128 ? 128 : size <= 256 ? 256 : size <= 512 ? 512 : 1024;
}
QString cacheClass(int size) {
    return size <= 128 ? "normal" : size <= 256 ? "large" : size <= 512 ? "x-large" : "xx-large";
}
struct Table {
    QHash<QString, QStringList> byMime;
    QString fingerprint;
    Table() {
        QStringList dirs{QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)};
        auto system = qEnvironmentVariable("XDG_DATA_DIRS", "/usr/local/share:/usr/share").split(':', Qt::SkipEmptyParts);
        dirs.append(system);
        QMimeDatabase db;
        QByteArray identity;
        for (const auto& dir : dirs) {
            QDir folder(dir + "/thumbnailers");
            for (const auto& name : folder.entryList({"*.thumbnailer"}, QDir::Files, QDir::Name)) {
                QFile file(folder.filePath(name));
                if (!file.open(QIODevice::ReadOnly)) continue;
                const auto bytes = file.readAll(); identity += name.toUtf8() + bytes;
                // Desktop-entry strings use their own escaping, not shell expansion.
                QHash<QByteArray, QString> fields; bool entry = false;
                for (auto line : bytes.split('\n')) {
                    line = line.trimmed();
                    if (line.startsWith('[')) entry = line == "[Thumbnailer Entry]";
                    if (!entry || line.startsWith('#')) continue;
                    auto eq = line.indexOf('=');
                    // Desktop-entry syntax allows spaces around '=' ("Exec = foo %i %o").
                    if (eq > 0) fields[line.left(eq).trimmed()] = QString::fromUtf8(line.mid(eq + 1).trimmed());
                }
                auto exec = tokenise(fields.value("Exec"));
                if (exec.isEmpty()) continue;
                auto executable = QStandardPaths::findExecutable(exec.first());
                if (executable.isEmpty()) continue;
                const auto attempt = fields.value("TryExec");
                if (!attempt.isEmpty() && QStandardPaths::findExecutable(attempt).isEmpty()) continue;
                exec[0] = executable;
                for (const auto& mime : fields.value("MimeType").split(';', Qt::SkipEmptyParts)) {
                    const auto canonical = db.mimeTypeForName(mime).name();
                    const auto key = canonical.isEmpty() ? mime : canonical;
                    if (!byMime.contains(key)) byMime.insert(key, exec);
                }
            }
        }
        fingerprint = QString::fromLatin1(QCryptographicHash::hash(identity, QCryptographicHash::Sha256).toHex());
    }
    static QStringList tokenise(const QString& input) {
        QStringList tokens; QString token; bool quoted = false, escape = false;
        for (auto c : input) {
            if (escape) { token += c; escape = false; }
            else if (c == '\\') escape = true;
            else if (c == '"') quoted = !quoted;
            else if (c.isSpace() && !quoted) { if (!token.isEmpty()) { tokens << token; token.clear(); } }
            else token += c;
        }
        if (quoted || escape) return {};
        if (!token.isEmpty()) tokens << token;
        return tokens;
    }
};
QString expand(const QString& token, const QString& input, const QString& uri, const QString& output, int size) {
    QString result;
    for (int i = 0; i < token.size(); ++i) {
        if (token[i] != '%' || i + 1 == token.size()) { result += token[i]; continue; }
        const auto code = token[++i];
        if (code == 'i') result += input;
        else if (code == 'u') result += uri;
        else if (code == 'o') result += output;
        else if (code == 's') result += QString::number(size);
        else if (code == '%') result += '%';
        else { result += '%'; result += code; }
    }
    return result;
}
bool directory(const QString& path) {
    if (!QDir().mkpath(path)) return false;
    // The cache is private, and an existing symlink is not a cache directory.
    struct stat s{};
    if (::lstat(QFile::encodeName(path).constData(), &s) || !S_ISDIR(s.st_mode) || s.st_uid != getuid()) return false;
    return ::chmod(QFile::encodeName(path).constData(), 0700) == 0;
}
QImage read(const QString& file) {
    if (QFileInfo(file).size() < 8) return {};
    QImageReader reader(file, "png");
    auto size = reader.size();
    if (!size.isValid() || size.width() > 2048 || size.height() > 2048) return {};
    return reader.read();
}
// Downscale only: a 40px icon stays 40px rather than becoming a blurry 1024px PNG.
QImage fit(const QImage& image, int pixels) {
    if (image.width() <= pixels && image.height() <= pixels) return image;
    return image.scaled(pixels, pixels, Qt::KeepAspectRatio, Qt::SmoothTransformation);
}
bool valid(const QImage& image, const QString& uri, qint64 mtime, qint64 size) {
    return !image.isNull() && image.text("Thumb::URI") == uri && image.text("Thumb::MTime") == QString::number(mtime) &&
        (image.text("Thumb::Size").isEmpty() || image.text("Thumb::Size") == QString::number(size));
}
bool write(QString path, QImage image, const QString& uri, qint64 mtime, qint64 size, const QString& table = {}) {
    if (!directory(QFileInfo(path).absolutePath())) return false;
    image.setText("Thumb::URI", uri); image.setText("Thumb::MTime", QString::number(mtime));
    image.setText("Thumb::Size", QString::number(size)); image.setText("Software", "everything-linux");
    if (!table.isEmpty()) image.setText("X-Everything-Linux-Table", table);
    QSaveFile file(path); if (!file.open(QIODevice::WriteOnly)) return false;
    file.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
    QImageWriter writer(&file, "png");
    return writer.write(image) && file.commit();
}
}

QString ThumbnailCache::uriFor(const QString& path) {
    // Flea's GLib-compatible literal set, not QUrl's different RFC encoding.
    return "file://" + QString::fromLatin1(QUrl::toPercentEncoding(QDir::cleanPath(path), "!$&'()*+,-./:=@_~"));
}
QString ThumbnailCache::root() {
    return qEnvironmentVariable("XDG_CACHE_HOME", QDir::homePath() + "/.cache") + "/thumbnails";
}
QString ThumbnailCache::cachePath(const QString& path, int size) {
    const auto key = QCryptographicHash::hash(uriFor(path).toUtf8(), QCryptographicHash::Md5).toHex();
    return root() + "/" + cacheClass(size) + "/" + QString::fromLatin1(key) + ".png";
}
ThumbnailResult ThumbnailCache::load(const QString& path, int size, const std::shared_ptr<std::atomic_bool>& cancelled) {
    static const Table table; // built by the first worker, never on the GUI thread
    ThumbnailResult result;
    if (cancelled->load()) return result;
    const QFileInfo info(path);
    if (!info.isFile() || !info.isReadable()) return result;
    const auto uri = uriFor(path);
    const auto mtime = info.lastModified().toSecsSinceEpoch();
    const auto bytes = info.size();
    const auto key = QString::fromLatin1(QCryptographicHash::hash(uri.toUtf8(), QCryptographicHash::Md5).toHex()) + ".png";
    const auto fail = root() + "/fail/everything-linux/" + key;
    QStringList classes{"normal", "large", "x-large", "xx-large"};
    // Never upscale a smaller cache class when a larger thumbnail is requested.
    classes = classes.mid(classes.indexOf(cacheClass(size)));
    for (const auto& cls : classes) {
        auto cached = read(root() + "/" + cls + "/" + key);
        if (cancelled->load()) return result;
        if (valid(cached, uri, mtime, bytes)) {
            result.image = fit(cached, size);
            result.cacheHit = true; return result;
        }
    }
    const auto marker = read(fail);
    if (valid(marker, uri, mtime, bytes) && marker.text("X-Everything-Linux-Table") == table.fingerprint) {
        result.failed = true; return result;
    }
    QMimeDatabase db;
    const auto mime = db.mimeTypeForFile(path, QMimeDatabase::MatchExtension);
    auto exec = table.byMime.value(mime.name());
    if (exec.isEmpty()) for (const auto& parent : mime.allAncestors()) {
        exec = table.byMime.value(parent); if (!exec.isEmpty()) break;
    }
    if (exec.isEmpty()) return result;
    const int pixels = cachePixels(size);
    const auto target = cachePath(path, pixels);
    if (!directory(root()) || !directory(QFileInfo(target).absolutePath())) return result;
    QTemporaryFile temporary(QFileInfo(target).absolutePath() + "/.everything-XXXXXX.png");
    if (!temporary.open()) return result;
    temporary.setPermissions(QFile::ReadOwner | QFile::WriteOwner); temporary.close();
    const auto canonical = info.canonicalFilePath();
    if (canonical.isEmpty()) return result;
    QStringList args;
    for (int i = 1; i < exec.size(); ++i) args << expand(exec[i], canonical, uriFor(canonical), temporary.fileName(), pixels);
    if (cancelled->load()) return result;
    QProcess process;
    process.setChildProcessModifier([] { ::setpgid(0, 0); });
    process.setStandardOutputFile(QProcess::nullDevice()); process.setStandardErrorFile(QProcess::nullDevice());
    process.start(exec.first(), args);
    if (!process.waitForStarted(1000)) return result;
    result.route = QFileInfo(exec.first()).fileName();
    QElapsedTimer elapsed; elapsed.start();
    bool timedOut=false;
    while (!process.waitForFinished(30)) {
        if (cancelled->load() || (timedOut = elapsed.elapsed() > 10000)) { ::kill(-pid_t(process.processId()), SIGKILL); process.kill(); process.waitForFinished(); break; }
    }
    if (cancelled->load()) return result; // cancellation can be retried later
    const auto failMarker = [&] {
        QImage one(1, 1, QImage::Format_ARGB32); one.fill(Qt::transparent);
        write(fail, one, uri, mtime, bytes, table.fingerprint); result.failed = true;
    };
    const QFileInfo after(path);
    if (after.lastModified().toSecsSinceEpoch() != mtime || after.size() != bytes) return result;
    // A thumbnailer that hangs on this file would hang again: mark it failed until the
    // file or the installed thumbnailers change, like any other failure.
    if (timedOut) { failMarker(); return result; }
    auto image = read(temporary.fileName());
    if (process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0 && !image.isNull()) {
        image = fit(image, pixels);
        if (write(target, image, uri, mtime, bytes)) {
            result.generated = true;
            result.image = fit(image, size);
        }
    } else {
        failMarker();
    }
    return result;
}
