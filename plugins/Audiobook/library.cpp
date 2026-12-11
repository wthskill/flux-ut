/*
 * Copyright (C) 2026  wthskll
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; version 3.
 *
 * flux is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "library.h"
#include "discoverer.h"
#include "importer.h"

#include <QCollator>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QStandardPaths>
#include <QUrl>

#include <algorithm>

namespace {
const QStringList AUDIO_SUFFIXES = {
    QStringLiteral("mp3"), QStringLiteral("m4a"), QStringLiteral("m4b"), QStringLiteral("aac"),
    QStringLiteral("ogg"), QStringLiteral("oga"), QStringLiteral("opus"), QStringLiteral("flac"),
    QStringLiteral("wav"), QStringLiteral("mka"), QStringLiteral("mp4"),
};
const QStringList IMAGE_SUFFIXES = {
    QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("png"), QStringLiteral("webp"),
};
// Bump when the meaning of cached metadata changes, to force rediscovery.
const int CACHE_VERSION = 3;

const QStringList PREFERRED_COVER_NAMES = {
    QStringLiteral("cover"), QStringLiteral("folder"), QStringLiteral("front"), QStringLiteral("album"),
};

bool isAudio(const QFileInfo &info)
{
    return info.isFile() && AUDIO_SUFFIXES.contains(info.suffix().toLower());
}

QCollator naturalCollator()
{
    QCollator collator;
    collator.setNumericMode(true);
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    return collator;
}

void naturalSort(QStringList &paths)
{
    const QCollator collator = naturalCollator();
    std::sort(paths.begin(), paths.end(), [&collator](const QString &a, const QString &b) {
        return collator.compare(a, b) < 0;
    });
}

QStringList audioFilesIn(const QString &dir, bool recursive)
{
    QStringList files;
    QDirIterator it(dir, QDir::Files | QDir::Readable,
                    recursive ? QDirIterator::Subdirectories | QDirIterator::FollowSymlinks
                              : QDirIterator::NoIteratorFlags);
    while (it.hasNext()) {
        it.next();
        if (isAudio(it.fileInfo()))
            files.append(it.filePath());
    }
    naturalSort(files);
    return files;
}

QString findFolderCover(const Book &book)
{
    if (!book.ownsFolder) {
        const QFileInfo audio(book.files.value(0));
        for (const QString &suffix : IMAGE_SUFFIXES) {
            const QString candidate = audio.path() + QLatin1Char('/') + audio.completeBaseName()
                                      + QLatin1Char('.') + suffix;
            if (QFileInfo::exists(candidate))
                return candidate;
        }
        return QString();
    }

    QStringList images;
    QDirIterator it(book.folder, QDir::Files | QDir::Readable);
    while (it.hasNext()) {
        it.next();
        if (IMAGE_SUFFIXES.contains(it.fileInfo().suffix().toLower()))
            images.append(it.filePath());
    }
    naturalSort(images);
    for (const QString &image : images) {
        if (PREFERRED_COVER_NAMES.contains(QFileInfo(image).completeBaseName().toLower()))
            return image;
    }
    return images.value(0);
}

QString prettyFileName(const QString &path)
{
    QString name = QFileInfo(path).completeBaseName();
    name.replace(QLatin1Char('_'), QLatin1Char(' '));
    return name.trimmed();
}

// Rejects metadata strings containing Unicode replacement characters (U+FFFD)
// caused by mis-encoded ID3/MP4 tags so we can fall back cleanly.
QString cleanTagText(const QString &value)
{
    if (value.isEmpty() || value.contains(QChar::ReplacementCharacter))
        return QString();
    return value.trimmed();
}
}

qint64 Book::durationMs() const
{
    qint64 total = 0;
    for (qint64 d : durations)
        total += d;
    return total;
}

qint64 Book::fileOffset(int index) const
{
    qint64 offset = 0;
    for (int i = 0; i < index && i < durations.size(); ++i)
        offset += durations.at(i);
    return offset;
}

Library::Library(QObject *parent)
    : QAbstractListModel(parent)
    , m_settings(QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation)
                     + QStringLiteral("/flux.conf"),
                 QSettings::IniFormat)
{
    m_settings.remove(QStringLiteral("libraryFolders"));  // from versions that read ~/Music

    m_discoverer = new Discoverer;
    m_discoverer->moveToThread(&m_workerThread);
    connect(&m_workerThread, &QThread::finished, m_discoverer, &QObject::deleteLater);
    connect(this, &Library::requestDiscovery, m_discoverer, &Discoverer::discoverBook, Qt::QueuedConnection);
    connect(m_discoverer, &Discoverer::fileDiscovered, this, &Library::onFileDiscovered, Qt::QueuedConnection);
    connect(m_discoverer, &Discoverer::bookDiscovered, this, &Library::onBookDiscovered, Qt::QueuedConnection);
    m_workerThread.start(QThread::LowPriority);

    m_importer = new Importer;
    m_importer->moveToThread(&m_importThread);
    connect(&m_importThread, &QThread::finished, m_importer, &QObject::deleteLater);
    connect(this, &Library::requestImport, m_importer, &Importer::run, Qt::QueuedConnection);
    connect(m_importer, &Importer::progress, this, [this](double fraction) {
        m_importProgress = fraction;
        Q_EMIT importProgressChanged();
    }, Qt::QueuedConnection);
    connect(m_importer, &Importer::finished, this, &Library::onImportFinished, Qt::QueuedConnection);
    m_importThread.start(QThread::LowPriority);

    cleanIncoming();
    loadCache();
    rescan();
}

Library::~Library()
{
    m_workerThread.quit();
    m_workerThread.wait(3000);
    m_importThread.quit();
    m_importThread.wait(3000);
    m_settings.sync();
}

int Library::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : m_books.size();
}

QVariant Library::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() >= m_books.size())
        return QVariant();
    const Book &book = m_books.at(index.row());
    switch (role) {
    case BookIdRole: return book.id;
    case TitleRole: return book.title;
    case AuthorRole: return book.author;
    case CoverRole: return book.coverPath.isEmpty() ? QString() : QUrl::fromLocalFile(book.coverPath).toString();
    case DurationRole: return book.durationMs();
    case PositionRole: return book.positionMs();
    case ProgressRole: {
        if (book.finished)
            return 1.0;
        const qint64 total = book.durationMs();
        return total > 0 ? double(book.positionMs()) / total : 0.0;
    }
    case RateRole: return book.rate > 0 ? book.rate : defaultRate();
    case LastPlayedRole: return book.lastPlayed;
    case FinishedRole: return book.finished;
    case ReadyRole: return book.ready;
    case FileCountRole: return book.files.size();
    case ChapterCountRole: return book.chapters.size();
    case SizeRole: {
        qint64 size = 0;
        for (const QString &file : book.files)
            size += QFileInfo(file).size();
        return size;
    }
    }
    return QVariant();
}

QHash<int, QByteArray> Library::roleNames() const
{
    return {
        {BookIdRole, "bookId"},
        {TitleRole, "title"},
        {AuthorRole, "author"},
        {CoverRole, "cover"},
        {DurationRole, "durationMs"},
        {PositionRole, "positionMs"},
        {ProgressRole, "progress"},
        {RateRole, "rate"},
        {LastPlayedRole, "lastPlayed"},
        {FinishedRole, "finished"},
        {ReadyRole, "ready"},
        {FileCountRole, "fileCount"},
        {ChapterCountRole, "chapterCount"},
        {SizeRole, "sizeBytes"},
    };
}

QString Library::libraryDir() const
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/books");
}

qint64 Library::usedBytes() const
{
    qint64 total = 0;
    for (const Book &book : m_books) {
        for (const QString &file : book.files)
            total += QFileInfo(file).size();
    }
    return total;
}

bool Library::onboardingDone() const
{
    return m_settings.value(QStringLiteral("onboardingDone"), false).toBool();
}

void Library::setOnboardingDone(bool done)
{
    if (done == onboardingDone())
        return;
    m_settings.setValue(QStringLiteral("onboardingDone"), done);
    m_settings.sync();
    Q_EMIT onboardingDoneChanged();
}

bool Library::backgroundGuideSeen() const
{
    return m_settings.value(QStringLiteral("backgroundGuideSeen"), false).toBool();
}

void Library::setBackgroundGuideSeen(bool seen)
{
    if (seen == backgroundGuideSeen())
        return;
    m_settings.setValue(QStringLiteral("backgroundGuideSeen"), seen);
    m_settings.sync();
    Q_EMIT backgroundGuideSeenChanged();
}

double Library::defaultRate() const
{
    return m_settings.value(QStringLiteral("defaultRate"), 1.0).toDouble();
}

void Library::setDefaultRate(double rate)
{
    if (qFuzzyCompare(rate, defaultRate()))
        return;
    m_settings.setValue(QStringLiteral("defaultRate"), rate);
    Q_EMIT defaultRateChanged();
}

QString Library::continueBookId() const
{
    const Book *best = nullptr;
    for (const Book &book : m_books) {
        if (book.lastPlayed > 0 && !book.finished && (!best || book.lastPlayed > best->lastPlayed))
            best = &book;
    }
    return best ? best->id : QString();
}

void Library::rescan()
{
    QVector<Book> found;
    scanFolder(libraryDir(), found);
    for (Book &book : found) {
        applyMetadata(book);
        loadProgress(book);
    }

    const QCollator collator = naturalCollator();
    std::sort(found.begin(), found.end(), [&collator](const Book &a, const Book &b) {
        return collator.compare(a.title, b.title) < 0;
    });

    beginResetModel();
    m_books = found;
    endResetModel();
    Q_EMIT countChanged();
    Q_EMIT continueBookIdChanged();

    const bool wasScanning = scanning();
    for (const Book &book : qAsConst(m_books)) {
        const bool needCover = book.coverPath.isEmpty() && !m_coverCache.contains(book.id);
        if (book.ready && !needCover)
            continue;
        ++m_pendingDiscoveries;
        Q_EMIT requestDiscovery(book.id, book.files, needCover ? coverCacheBase(book.id) : QString());
    }
    if (wasScanning != scanning())
        Q_EMIT scanningChanged();
}

void Library::scanFolder(const QString &root, QVector<Book> &out) const
{
    QDir dir(root);
    if (!dir.exists())
        return;

    QVector<Book> folderBooks;
    QStringList subdirs = dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Readable);
    for (const QString &name : qAsConst(subdirs)) {
        const QString path = dir.absoluteFilePath(name);
        const QStringList files = audioFilesIn(path, true);
        if (files.isEmpty())
            continue;
        Book book;
        book.id = path;
        book.folder = path;
        book.ownsFolder = true;
        book.files = files;
        folderBooks.append(book);
    }

    // The importer always creates a folder per book; loose files only
    // appear if someone puts them there by hand.
    const QStringList loose = audioFilesIn(dir.absolutePath(), false);
    for (const QString &file : loose) {
        Book book;
        book.id = file;
        book.folder = dir.absolutePath();
        book.files = QStringList(file);
        out.append(book);
    }
    out += folderBooks;
}

void Library::applyMetadata(Book &book) const
{
    QVector<QJsonObject> metas;
    book.durations = QVector<qint64>(book.files.size(), 0);
    book.ready = true;
    for (int i = 0; i < book.files.size(); ++i) {
        const QString &path = book.files.at(i);
        const QJsonObject entry = m_fileCache.value(path).toObject();
        const QFileInfo info(path);
        const bool valid = !entry.isEmpty()
                           && entry.value(QStringLiteral("size")).toVariant().toLongLong() == info.size()
                           && entry.value(QStringLiteral("mtime")).toVariant().toLongLong()
                                  == info.lastModified().toMSecsSinceEpoch();
        if (!valid)
            book.ready = false;
        metas.append(valid ? entry : QJsonObject());
        book.durations[i] = valid ? entry.value(QStringLiteral("durationMs")).toVariant().toLongLong() : 0;
    }

    const QJsonObject first = metas.value(0);
    const QString album = cleanTagText(first.value(QStringLiteral("album")).toString());
    const QString title = cleanTagText(first.value(QStringLiteral("title")).toString());
    const QString folderName = QFileInfo(book.folder).fileName();
    if (book.files.size() == 1)
        book.title = !album.isEmpty() ? album : (!title.isEmpty() ? title : prettyFileName(book.files.first()));
    else
        book.title = !album.isEmpty() ? album : (!folderName.isEmpty() ? folderName : title);

    const QString artist = cleanTagText(first.value(QStringLiteral("artist")).toString());
    book.author = !artist.isEmpty() ? artist : first.value(QStringLiteral("artist")).toString();

    book.coverPath = findFolderCover(book);
    if (book.coverPath.isEmpty()) {
        const QString cached = m_coverCache.value(book.id).toString();
        if (!cached.isEmpty() && QFileInfo::exists(cached))
            book.coverPath = cached;
    }

    // Chapters: embedded TOC of each file, else one chapter per file.
    QVariantList chapters;
    qint64 offset = 0;
    for (int i = 0; i < book.files.size(); ++i) {
        const QJsonArray toc = metas.at(i).value(QStringLiteral("chapters")).toArray();
        if (!toc.isEmpty()) {
            for (int c = 0; c < toc.size(); ++c) {
                const QJsonObject ch = toc.at(c).toObject();
                QString name = cleanTagText(ch.value(QStringLiteral("title")).toString());
                if (name.isEmpty())
                    name = tr("Chapter %1").arg(chapters.size() + 1);
                chapters.append(QVariantMap{
                    {QStringLiteral("title"), name},
                    {QStringLiteral("startMs"), offset + ch.value(QStringLiteral("startMs")).toVariant().toLongLong()},
                });
            }
        } else if (book.files.size() > 1) {
            QString name = cleanTagText(metas.at(i).value(QStringLiteral("title")).toString());
            if (name.isEmpty())
                name = prettyFileName(book.files.at(i));
            chapters.append(QVariantMap{
                {QStringLiteral("title"), name},
                {QStringLiteral("startMs"), offset},
            });
        }
        offset += book.durations.at(i);
    }
    const qint64 total = book.durationMs();
    for (int c = 0; c < chapters.size(); ++c) {
        QVariantMap ch = chapters.at(c).toMap();
        const qint64 start = ch.value(QStringLiteral("startMs")).toLongLong();
        const qint64 end = c + 1 < chapters.size()
                               ? chapters.at(c + 1).toMap().value(QStringLiteral("startMs")).toLongLong()
                               : total;
        ch.insert(QStringLiteral("durationMs"), qMax<qint64>(0, end - start));
        chapters[c] = ch;
    }
    book.chapters = chapters;
}

void Library::loadProgress(Book &book) const
{
    const QString key = settingsKey(book.id);
    book.fileIndex = qBound(0, m_settings.value(key + QStringLiteral("/fileIndex"), 0).toInt(),
                            qMax(0, book.files.size() - 1));
    book.filePositionMs = m_settings.value(key + QStringLiteral("/positionMs"), 0).toLongLong();
    book.rate = m_settings.value(key + QStringLiteral("/rate"), 0.0).toDouble();
    book.lastPlayed = m_settings.value(key + QStringLiteral("/lastPlayed"), 0).toLongLong();
    book.finished = m_settings.value(key + QStringLiteral("/finished"), false).toBool();
}

void Library::saveProgress(const QString &bookId, int fileIndex, qint64 filePositionMs,
                           double rate, bool finished)
{
    const int row = rowOf(bookId);
    if (row < 0)
        return;
    const QString before = continueBookId();
    Book &book = m_books[row];
    book.fileIndex = fileIndex;
    book.filePositionMs = filePositionMs;
    book.rate = rate;
    book.finished = finished;
    book.lastPlayed = QDateTime::currentMSecsSinceEpoch();

    const QString key = settingsKey(bookId);
    m_settings.setValue(key + QStringLiteral("/id"), bookId);
    m_settings.setValue(key + QStringLiteral("/fileIndex"), fileIndex);
    m_settings.setValue(key + QStringLiteral("/positionMs"), filePositionMs);
    m_settings.setValue(key + QStringLiteral("/rate"), rate);
    m_settings.setValue(key + QStringLiteral("/lastPlayed"), book.lastPlayed);
    m_settings.setValue(key + QStringLiteral("/finished"), finished);
    // Sync right away: the app may be killed at any time once in background.
    m_settings.sync();

    notifyChanged(row);
    if (before != continueBookId())
        Q_EMIT continueBookIdChanged();
}

void Library::touch(const QString &bookId)
{
    const int row = rowOf(bookId);
    if (row < 0)
        return;
    const QString before = continueBookId();
    Book &book = m_books[row];
    book.lastPlayed = QDateTime::currentMSecsSinceEpoch();

    const QString key = settingsKey(bookId);
    m_settings.setValue(key + QStringLiteral("/id"), bookId);
    m_settings.setValue(key + QStringLiteral("/lastPlayed"), book.lastPlayed);
    m_settings.sync();

    notifyChanged(row);
    if (before != continueBookId())
        Q_EMIT continueBookIdChanged();
}

void Library::resetProgress(const QString &bookId)
{
    const int row = rowOf(bookId);
    if (row < 0)
        return;
    const double rate = m_books.at(row).rate;
    saveProgress(bookId, 0, 0, rate, false);
}

void Library::updateFileDuration(const QString &bookId, int fileIndex, qint64 durationMs)
{
    const int row = rowOf(bookId);
    if (row < 0 || durationMs <= 0)
        return;
    Book &book = m_books[row];
    if (fileIndex < 0 || fileIndex >= book.files.size() || book.durations.at(fileIndex) > 0)
        return;
    const QString path = book.files.at(fileIndex);
    QJsonObject entry = m_fileCache.value(path).toObject();
    if (entry.isEmpty())
        return;
    entry.insert(QStringLiteral("durationMs"), durationMs);
    m_fileCache.insert(path, entry);
    saveCache();
    applyMetadata(book);
    notifyChanged(row);
    Q_EMIT bookUpdated(bookId);
}

void Library::onFileDiscovered(const QString &bookId, const QVariantMap &meta)
{
    Q_UNUSED(bookId);
    const QString path = meta.value(QStringLiteral("path")).toString();
    const QFileInfo info(path);
    QJsonObject entry = QJsonObject::fromVariantMap(meta);
    entry.remove(QStringLiteral("path"));
    entry.insert(QStringLiteral("size"), info.size());
    entry.insert(QStringLiteral("mtime"), info.lastModified().toMSecsSinceEpoch());
    m_fileCache.insert(path, entry);
}

void Library::onBookDiscovered(const QString &bookId, const QString &coverPath)
{
    if (!coverPath.isEmpty() || !m_coverCache.contains(bookId))
        m_coverCache.insert(bookId, coverPath);
    saveCache();

    m_pendingDiscoveries = qMax(0, m_pendingDiscoveries - 1);
    const int row = rowOf(bookId);
    if (row >= 0) {
        applyMetadata(m_books[row]);
        notifyChanged(row);
        Q_EMIT bookUpdated(bookId);
    }
    if (!scanning())
        Q_EMIT scanningChanged();
}

void Library::importFiles(const QStringList &urls)
{
    QStringList paths;
    for (const QString &url : urls) {
        const QUrl u(url);
        paths.append(u.isLocalFile() ? u.toLocalFile() : url);
    }
    if (paths.isEmpty())
        return;
    if (!m_importing) {
        m_importing = true;
        m_importProgress = 0;
        Q_EMIT importingChanged();
        Q_EMIT importProgressChanged();
    }
    Q_EMIT requestImport(paths, libraryDir());
}

void Library::onImportFinished(const QStringList &folders, const QStringList &errors)
{
    rescan();
    QStringList titles;
    for (const QString &folder : folders) {
        const Book *book = find(folder);
        titles.append(book ? book->title : QFileInfo(folder).fileName());
    }
    m_importing = false;
    Q_EMIT importingChanged();
    Q_EMIT importFinished(titles, errors);
}

void Library::removeBook(const QString &bookId)
{
    const int row = rowOf(bookId);
    if (row < 0)
        return;
    const Book book = m_books.at(row);
    const QString root = libraryDir() + QLatin1Char('/');

    // Only ever delete inside the library folder.
    if (book.ownsFolder && book.folder.startsWith(root))
        QDir(book.folder).removeRecursively();
    else if (!book.ownsFolder && book.id.startsWith(root))
        QFile::remove(book.id);
    else
        return;

    for (const QString &file : book.files)
        m_fileCache.remove(file);
    const QString cover = m_coverCache.value(bookId).toString();
    if (!cover.isEmpty())
        QFile::remove(cover);
    m_coverCache.remove(bookId);
    saveCache();
    m_settings.remove(settingsKey(bookId));
    m_settings.sync();

    const QString before = continueBookId();
    beginRemoveRows(QModelIndex(), row, row);
    m_books.remove(row);
    endRemoveRows();
    Q_EMIT countChanged();
    if (before != continueBookId())
        Q_EMIT continueBookIdChanged();
}

// Content Hub puts imported files into the app's persistent store. Leftovers
// there are from imports that were interrupted.
void Library::cleanIncoming() const
{
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
         + QStringLiteral("/Contents")).removeRecursively();
}

QVariantMap Library::get(const QString &bookId) const
{
    const int row = rowOf(bookId);
    if (row < 0)
        return QVariantMap();
    QVariantMap result;
    const QHash<int, QByteArray> roles = roleNames();
    for (auto it = roles.cbegin(); it != roles.cend(); ++it)
        result.insert(QString::fromLatin1(it.value()), data(index(row), it.key()));
    result.insert(QStringLiteral("chapters"), m_books.at(row).chapters);
    return result;
}

QString Library::bookIdAt(int row) const
{
    return row >= 0 && row < m_books.size() ? m_books.at(row).id : QString();
}

const Book *Library::find(const QString &bookId) const
{
    const int row = rowOf(bookId);
    return row >= 0 ? &m_books.at(row) : nullptr;
}

int Library::rowOf(const QString &bookId) const
{
    for (int i = 0; i < m_books.size(); ++i) {
        if (m_books.at(i).id == bookId)
            return i;
    }
    return -1;
}

void Library::notifyChanged(int row)
{
    const QModelIndex idx = index(row);
    Q_EMIT dataChanged(idx, idx);
}

QString Library::settingsKey(const QString &bookId)
{
    return QStringLiteral("books/")
           + QString::fromLatin1(QCryptographicHash::hash(bookId.toUtf8(), QCryptographicHash::Sha1).toHex());
}

QString Library::coverCacheBase(const QString &bookId) const
{
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
                        + QStringLiteral("/covers");
    QDir().mkpath(dir);
    return dir + QLatin1Char('/')
           + QString::fromLatin1(QCryptographicHash::hash(bookId.toUtf8(), QCryptographicHash::Sha1).toHex());
}

void Library::loadCache()
{
    QFile file(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
               + QStringLiteral("/metadata.json"));
    if (!file.open(QIODevice::ReadOnly))
        return;
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    if (root.value(QStringLiteral("version")).toInt() != CACHE_VERSION)
        return;
    m_fileCache = root.value(QStringLiteral("files")).toObject();
    m_coverCache = root.value(QStringLiteral("covers")).toObject();

    // Drop entries for files outside the library (older versions read ~/Music).
    const QString prefix = libraryDir() + QLatin1Char('/');
    for (const QString &key : m_fileCache.keys()) {
        if (!key.startsWith(prefix))
            m_fileCache.remove(key);
    }
    for (const QString &key : m_coverCache.keys()) {
        if (!key.startsWith(prefix))
            m_coverCache.remove(key);
    }
}

void Library::saveCache()
{
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir().mkpath(dir);
    QFile file(dir + QStringLiteral("/metadata.json"));
    if (!file.open(QIODevice::WriteOnly))
        return;
    QJsonObject root;
    root.insert(QStringLiteral("version"), CACHE_VERSION);
    root.insert(QStringLiteral("files"), m_fileCache);
    root.insert(QStringLiteral("covers"), m_coverCache);
    file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
}
