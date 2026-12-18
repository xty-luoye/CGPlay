// CGPlay PlaylistModel.cpp

#include "PlaylistModel.h"
#include "common/jobs/JobSystem.h"
#include "media/MediaProbe.h"
#include "media/ThumbnailService.h"

#include <QFileInfo>
#include <QMimeData>
#include <QPixmap>
#include <QTimer>
#include <QSemaphore>
#include <memory>
#include <QUrl>
#include <QStringList>
#include <QRegularExpression>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <algorithm>
#include <utility>

namespace cgplay {

namespace {

constexpr int kThumbnailStartDelayMs = 500;
constexpr int kMaxThumbnailJobs = 2;
// All playlist models schedule on the GUI thread. Workers release their slots
// independently of the lifetime of the originating window.
QSemaphore thumbnailSlots(kMaxThumbnailJobs);

using RowSpans = QList<QPair<int, int>>;

void appendChangedRow(RowSpans& spans, int row)
{
    if (!spans.isEmpty() && spans.last().second + 1 == row) spans.last().second = row;
    else spans.append(qMakePair(row, row));
}

bool previewSettingsEqual(
    const OcioManager::PreviewTransformSettings& a,
    const OcioManager::PreviewTransformSettings& b)
{
    return a.enabled == b.enabled &&
           a.configPath == b.configPath &&
           a.input == b.input &&
           a.display == b.display &&
           a.view == b.view;
}

} // namespace

// ─── Constructor / Destructor ────────────────────────────────────────────────
PlaylistModel::PlaylistModel(QObject* parent)
    : QAbstractListModel(parent)
{
    auto invalidate = [this] { _indexDirty = true; };
    connect(this, &PlaylistModel::modelReset, this, invalidate);
    connect(this, &PlaylistModel::rowsRemoved, this, invalidate);
    connect(this, &PlaylistModel::rowsMoved, this, invalidate);
    connect(this, &PlaylistModel::layoutChanged, this, invalidate);
    connect(this, &PlaylistModel::rowsInserted, this, [this](const QModelIndex&, int first, int last) {
        if (last + 1 != rowCount()) _indexDirty = true;
        if (!_indexDirty)
            for (int i = first; i <= last; ++i) _pathRows[_shots[i].path].append(i);
    });
}

QList<int> PlaylistModel::_rowsForPath(const QString& path)
{
    if (_indexDirty) {
        _pathRows.clear();
        for (int i = 0; i < rowCount(); ++i) _pathRows[_shots[i].path].append(i);
        _indexDirty = false;
    }
    return _pathRows.value(path);
}

PlaylistModel::~PlaylistModel()
{
    _cancelMetadataJobs();
    _cancelThumbnailJobs();
}

// ─── QAbstractListModel ───────────────────────────────────────────────────────
int PlaylistModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(_shots.size());
}

QVariant PlaylistModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() >= static_cast<int>(_shots.size()))
        return {};

    const auto& shot = _shots[index.row()];

    switch (role) {
    case Qt::DisplayRole:
        return QString("[%1] %2").arg(shot.format).arg(shot.name);
    case NameRole:
        return shot.name;
    case Qt::DecorationRole:
        if (!shot.thumbnail.isNull()) return shot.thumbnail;
        break;
    case PathRole:
        return shot.path;
    case FirstFrameRole:
        return shot.firstFrame;
    case LastFrameRole:
        return shot.lastFrame;
    case FormatRole:
        return shot.format;
    case StatusColorRole:
        return shot.statusColor;
    case WidthRole:
        return shot.width;
    case HeightRole:
        return shot.height;
    case FrameCountRole:
        return shot.frameCount();
    case FpsRole:
        return shot.fps;
    case Qt::ToolTipRole:
        return QString("%1\n%2  frames %3–%4")
            .arg(shot.path)
            .arg(shot.format)
            .arg(shot.firstFrame)
            .arg(shot.lastFrame);
    case Qt::BackgroundRole:
        if (index.row() == _currentIndex)
            return QColor(42, 100, 180, 120);
        break;
    default:
        break;
    }
    return {};
}

Qt::ItemFlags PlaylistModel::flags(const QModelIndex& index) const
{
    Qt::ItemFlags f = Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsDropEnabled;
    if (index.isValid()) f |= Qt::ItemIsDragEnabled;
    return f;
}

QStringList PlaylistModel::mimeTypes() const
{
    return {"text/uri-list"};
}

Qt::DropActions PlaylistModel::supportedDropActions() const
{
    return Qt::CopyAction | Qt::MoveAction;
}

bool PlaylistModel::dropMimeData(const QMimeData* data, Qt::DropAction action,
                                  int /*row*/, int /*col*/, const QModelIndex& /*parent*/)
{
    if (action == Qt::IgnoreAction) return true;
    if (!data || !data->hasUrls() || !(supportedDropActions() & action)) return false;
    QStringList paths;
    for (const auto& url : data->urls()) {
        if (url.isLocalFile() && !url.toLocalFile().isEmpty()) paths << url.toLocalFile();
    }
    if (paths.isEmpty()) return false;
    addPaths(paths);
    return true;
}

// ─── Playlist operations ──────────────────────────────────────────────────────
void PlaylistModel::addPath(const QString& path)
{
    addPath(path, 0.0);
}

void PlaylistModel::addPath(const QString& path, double fpsOverride)
{
    _addPaths({path}, fpsOverride);
}

void PlaylistModel::_addPaths(const QStringList& paths, double fpsOverride)
{
    // Insert immediately so selection and caller-visible row order stay stable.
    // Only metadata discovery moves to the worker; all model/QPixmap work stays here.
    const int count = static_cast<int>(paths.size() - paths.count(QString()));
    if (!count) return;
    const int first = rowCount();
    MediaInfo pending;
    pending.fps = fpsOverride > 0.0 ? fpsOverride : 24.0;
    beginInsertRows({}, first, first + count - 1);
    for (const QString& path : paths) {
        if (path.isEmpty()) continue;
        ShotItem item = _buildShotItem(path, _previewSettings, fpsOverride, &pending);
        item.fps = fpsOverride > 0.0 ? fpsOverride : 0.0;
        item._metadataReady = path.startsWith(QStringLiteral(":/cgplay/"));
        _shots.push_back(std::move(item));
    }
    endInsertRows();
    for (int row = first; row < first + count; ++row) _queueMetadata(row, fpsOverride);
}

void PlaylistModel::addPath(const QString& path, const MediaInfo& mediaInfo, double fpsOverride)
{
    ShotItem item = _buildShotItem(path, _previewSettings, fpsOverride, &mediaInfo);
    if (!item.isValid()) return;
    item._metadataReady = mediaInfo.error.isEmpty();

    beginInsertRows({}, static_cast<int>(_shots.size()), static_cast<int>(_shots.size()));
    _shots.push_back(std::move(item));
    endInsertRows();
    _queueThumbnail(path);
}

void PlaylistModel::updateMetadata(int row, const MediaInfo& mediaInfo, double fpsOverride)
{
    if (row < 0 || row >= static_cast<int>(_shots.size())) return;
    ShotItem& shot = _shots[static_cast<size_t>(row)];
    const quint64 token = shot._metadataToken;
    const ShotItem updated = _buildShotItem(shot.path, _previewSettings, fpsOverride, &mediaInfo);
    shot._metadataToken = 0;
    shot._metadataReady = mediaInfo.error.isEmpty();
    // Opening a clip refreshes dimensions, not its editorial range or name.
    if (shot.otioTrack >= 0) {
        shot.width = updated.width;
        shot.height = updated.height;
        shot._metadataReady = true;
        if (token) _cancelUnusedMetadataRequests({token});
        Q_EMIT dataChanged(index(row), index(row));
        _queueThumbnail(updated.path);
        return;
    }
    shot.name = updated.name;
    shot.format = updated.format;
    shot.width = updated.width;
    shot.height = updated.height;
    shot.fps = updated.fps;
    shot.firstFrame = updated.firstFrame;
    shot.lastFrame = updated.lastFrame;
    if (token) _cancelUnusedMetadataRequests({token});
    Q_EMIT dataChanged(index(row), index(row));
    _queueThumbnail(updated.path);
}

void PlaylistModel::addPaths(const QStringList& paths)
{
    _addPaths(paths, 0.0);
}

void PlaylistModel::rebuildThumbnails(const OcioManager::PreviewTransformSettings& previewSettings)
{
    if (!previewSettingsEqual(_previewSettings, previewSettings)) {
        _cancelThumbnailJobs();
        _previewSettings = previewSettings;
        if (_shots.empty()) return;
        for (auto& shot : _shots) shot.thumbnail = {};
        Q_EMIT dataChanged(index(0), index(rowCount() - 1), {Qt::DecorationRole});
    }

    // A missing source should not invalidate every other icon or interrupt
    // an active decode. Pending probes enqueue their own thumbnails on success.
    QSet<QString> scheduled;
    for (const auto& shot : _shots) {
        if (!shot.thumbnail.isNull() || !shot.isMetadataReady() || scheduled.contains(shot.path)) continue;
        scheduled.insert(shot.path);
        _scheduleThumbnail(shot.path);
    }
}

bool PlaylistModel::replaceShots(std::vector<ShotItem> shots)
{
    if (shots.empty()) return false;
    for (const auto& shot : shots)
        if (shot.path.trimmed().isEmpty() || !shot.isMetadataReady() || shot.lastFrame < shot.firstFrame)
            return false;
    _cancelMetadataJobs();
    _cancelThumbnailJobs();
    beginResetModel();
    _shots.swap(shots);
    _currentIndex = -1;
    endResetModel();
    // Defer disk work to the bounded thumbnail workers. Keep insertion order.
    for (const auto& shot : _shots) _scheduleThumbnail(shot.path);
    return true;
}

void PlaylistModel::addShot(ShotItem shot)
{
    if (!shot.isValid()) return;
    shot._metadataToken = 0;
    shot._metadataReady = true;
    beginInsertRows({}, static_cast<int>(_shots.size()), static_cast<int>(_shots.size()));
    _shots.push_back(std::move(shot));
    endInsertRows();
}

void PlaylistModel::removeShotAt(int index)
{
    removeShots({index});
}

void PlaylistModel::removeShots(QList<int> rows)
{
    rows.removeIf([this](int row) { return row < 0 || row >= rowCount(); });
    if (rows.isEmpty()) return;
    std::sort(rows.begin(), rows.end());
    rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
    QSet<QString> paths;
    QSet<quint64> tokens;
    for (const int row : std::as_const(rows)) {
        const auto& shot = _shots[row];
        paths.insert(shot.path);
        if (shot._metadataToken) tokens.insert(shot._metadataToken);
    }
    // Remove contiguous spans backwards. Filtered-out rows and surviving
    // persistent indexes must keep their identities.
    for (int i = static_cast<int>(rows.size()) - 1; i >= 0;) {
        const int last = rows[i];
        while (i > 0 && rows[i - 1] == rows[i] - 1) --i;
        const int first = rows[i--];
        beginRemoveRows({}, first, last);
        _shots.erase(_shots.begin() + first, _shots.begin() + last + 1);
        if (_currentIndex > last) _currentIndex -= last - first + 1;
        else if (_currentIndex >= first) _currentIndex = -1;
        endRemoveRows();
    }
    _cancelUnusedMetadataRequests(std::move(tokens));
    for (const auto& shot : _shots) paths.remove(shot.path);
    if (paths.isEmpty()) return;
    _queuedThumbnails.subtract(paths);
    _thumbnailQueue.removeIf([&paths](const QString& path) { return paths.contains(path); });
    for (const auto& job : _thumbnailJobs) {
        if (job && paths.contains(job->property("cgplay.thumbnailPath").toString())) {
            job->setProperty("cgplay.thumbnailCanceled", true);
            job->cancel();
        }
    }
}

void PlaylistModel::clear()
{
    _cancelMetadataJobs();
    _cancelThumbnailJobs();
    beginResetModel();
    _shots.clear();
    _currentIndex = -1;
    endResetModel();
}

void PlaylistModel::moveUp(int index)
{
    if (index <= 0 || index >= static_cast<int>(_shots.size())) return;
    beginMoveRows({}, index, index, {}, index - 1);
    std::swap(_shots[index], _shots[index - 1]);
    if (_currentIndex == index) --_currentIndex;
    else if (_currentIndex == index - 1) ++_currentIndex;
    endMoveRows();
    Q_EMIT dataChanged(this->index(index - 1), this->index(index), {Qt::BackgroundRole});
}

void PlaylistModel::moveDown(int index)
{
    if (index < 0 || index >= static_cast<int>(_shots.size()) - 1) return;
    beginMoveRows({}, index + 1, index + 1, {}, index);
    std::swap(_shots[index], _shots[index + 1]);
    if (_currentIndex == index) ++_currentIndex;
    else if (_currentIndex == index + 1) --_currentIndex;
    endMoveRows();
    Q_EMIT dataChanged(this->index(index), this->index(index + 1), {Qt::BackgroundRole});
}

void PlaylistModel::sort(bool ascending)
{
    if (rowCount() < 2) return;
    // Sort an index permutation so duplicate paths and names retain row identity.
    std::vector<int> order(_shots.size());
    for (int i = 0; i < rowCount(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [this, ascending](int a, int b) {
        return ascending ? (_shots[a].name < _shots[b].name) : (_shots[a].name > _shots[b].name);
    });
    // A sort reorders existing items. A model reset would also invalidate
    // the selection and pending media opens held by persistent indexes.
    Q_EMIT layoutAboutToBeChanged({}, QAbstractItemModel::VerticalSortHint);
    const auto before = persistentIndexList();
    std::vector<int> newRows(_shots.size());
    std::vector<ShotItem> sorted;
    sorted.reserve(_shots.size());
    for (int i = 0; i < static_cast<int>(order.size()); ++i) {
        newRows[order[i]] = i;
        sorted.push_back(std::move(_shots[order[i]]));
    }
    _shots = std::move(sorted);
    if (_currentIndex >= 0) _currentIndex = newRows[_currentIndex];
    QModelIndexList after;
    after.reserve(before.size());
    for (const auto& oldIndex : before)
        after.append(index(newRows[oldIndex.row()], oldIndex.column()));
    changePersistentIndexList(before, after);
    Q_EMIT layoutChanged({}, QAbstractItemModel::VerticalSortHint);
}

const ShotItem& PlaylistModel::shotAt(int index) const
{
    static ShotItem empty;
    if (index < 0 || index >= static_cast<int>(_shots.size())) return empty;
    return _shots[index];
}

int PlaylistModel::currentIndex() const { return _currentIndex; }

void PlaylistModel::setStatusColor(int index, const QColor& color)
{
    if (index < 0 || index >= static_cast<int>(_shots.size())) return;
    if (!color.isValid() || _shots[index].statusColor == color) return;
    _shots[index].statusColor = color;
    Q_EMIT dataChanged(this->index(index), this->index(index), {StatusColorRole});
}

QColor PlaylistModel::statusColorAt(int index) const
{
    if (index < 0 || index >= static_cast<int>(_shots.size())) return {};
    return _shots[index].statusColor;
}

void PlaylistModel::setCurrentIndex(int index)
{
    if (index < 0 || index >= static_cast<int>(_shots.size())) return;
    int prev = _currentIndex;
    _currentIndex = index;

    // Notify view to repaint old and new rows
    if (prev >= 0) Q_EMIT dataChanged(this->index(prev), this->index(prev));
    Q_EMIT dataChanged(this->index(index), this->index(index));
    Q_EMIT currentChanged(index, _shots[index]);
}

// ─── Helpers ─────────────────────────────────────────────────────────────────
ShotItem PlaylistModel::_buildShotItem(
    const QString& path,
    const OcioManager::PreviewTransformSettings& previewSettings,
    double fpsOverride,
    const MediaInfo* mediaInfo)
{
    ShotItem item;
    item.path   = path;
    const cgplay::MediaInfo probedMedia = mediaInfo
        ? cgplay::MediaInfo{}
        : cgplay::MediaProbe::probe(path, fpsOverride);
    const cgplay::MediaInfo& media = mediaInfo ? *mediaInfo : probedMedia;
    item.format = media.formatLabel.isEmpty() ? _detectFormat(path) : media.formatLabel;
    item.name = media.name.isEmpty() ? _displayName(path) : media.name;
    item.firstFrame = media.firstFrame;
    item.lastFrame = media.lastFrame >= media.firstFrame
        ? media.lastFrame
        : media.firstFrame + std::max(1, media.effectiveFrameCount()) - 1;
    item.width = media.width;
    item.height = media.height;
    item.fps = fpsOverride > 0.0 ? fpsOverride : (media.fps > 0.0 ? media.fps : 24.0);

    const QString lowerPath = path.toLower();
    if (lowerPath.startsWith(":/cgplay/")) {
        QPixmap px(path);
        if (!px.isNull()) {
            item.thumbnail = QIcon(px);
        }
    }

    return item;
}

void PlaylistModel::_queueMetadata(int row, double fpsOverride)
{
    if (row < 0 || row >= static_cast<int>(_shots.size())) return;
    ShotItem& shot = _shots[static_cast<size_t>(row)];
    if (shot.path.isEmpty() || shot.path.startsWith(QStringLiteral(":/cgplay/"))) return;
    if (_metadataJob && _activeMetadata.token &&
        _activeMetadataGeneration == _metadataGeneration &&
        _activeMetadata.path == shot.path && _activeMetadata.fpsOverride == fpsOverride) {
        shot._metadataToken = _activeMetadata.token;
        return;
    }
    const auto key = qMakePair(shot.path, fpsOverride);
    if (const auto token = _queuedMetadataTokens.value(key)) {
        shot._metadataToken = token;
        return;
    }
    MetadataRequest request{++_nextMetadataToken, shot.path, fpsOverride};
    shot._metadataToken = request.token;
    _queuedMetadataTokens.insert(key, request.token);
    _metadataQueue.enqueue(request);
    _startNextMetadata();
}

void PlaylistModel::_startNextMetadata()
{
    // Canceled work still occupies this slot until its worker acknowledges it.
    if (_metadataJob || _metadataQueue.isEmpty()) return;
    const MetadataRequest request = _metadataQueue.dequeue();
    _queuedMetadataTokens.remove({request.path, request.fpsOverride});
    const quint64 generation = _metadataGeneration;
    const auto media = std::make_shared<MediaInfo>();
    auto* job = JobRunner::start(QStringLiteral("playlist.metadata"), this, 8000,
        [request, media](JobContext& context) {
            *media = MediaProbe::probe(request.path, request.fpsOverride, &context);
            if (context.isCancellationRequested()) return JobOutcome::canceled();
            if (context.hasTimedOut()) return JobOutcome::timedOut();
            return media->error.isEmpty()
                ? JobOutcome::success()
                : JobOutcome::failure(QStringLiteral("metadata-failed"), media->error);
        });
    _metadataJob = job;
    _activeMetadata = request;
    _activeMetadataGeneration = generation;
    connect(job, &JobHandle::finished, this,
        [this, job, request, generation, media](const JobOutcome& outcome) {
            if (_metadataJob == job) {
                _metadataJob.clear();
                _activeMetadata = {};
            }
            job->deleteLater();
            if (generation == _metadataGeneration) {
                // A single completed request can own thousands of identical
                // shots. Compute its shared values once, then notify by span.
                const auto updated = outcome.succeeded() ? _buildShotItem(
                    request.path, _previewSettings, request.fpsOverride, media.get()) : ShotItem{};
                RowSpans changed;
                for (int row : _rowsForPath(request.path)) {
                    if (row >= rowCount()) continue;
                    ShotItem& shot = _shots[static_cast<size_t>(row)];
                    if (shot._metadataToken != request.token) continue;
                    shot._metadataToken = 0;
                    shot._metadataReady = outcome.succeeded();
                    if (outcome.succeeded()) {
                        shot.name = updated.name;
                        shot.format = updated.format;
                        shot.width = updated.width;
                        shot.height = updated.height;
                        shot.fps = updated.fps;
                        shot.firstFrame = updated.firstFrame;
                        shot.lastFrame = updated.lastFrame;
                    }
                    appendChangedRow(changed, row);
                }
                for (const auto& span : std::as_const(changed)) {
                    if (generation != _metadataGeneration) break;
                    Q_EMIT dataChanged(index(span.first), index(span.second));
                }
                if (generation == _metadataGeneration && outcome.succeeded() && !changed.isEmpty())
                    _queueThumbnail(request.path);
            }
            _startNextMetadata();
        });
}

void PlaylistModel::_cancelMetadataJobs()
{
    ++_metadataGeneration;
    _metadataQueue.clear();
    _queuedMetadataTokens.clear();
    if (_metadataJob) _metadataJob->cancel();
}

void PlaylistModel::_cancelUnusedMetadataRequests(QSet<quint64> tokens)
{
    if (tokens.isEmpty()) return;
    for (const auto& shot : _shots) {
        tokens.remove(shot._metadataToken);
        if (tokens.isEmpty()) return;
    }
    _metadataQueue.removeIf([this, &tokens](const MetadataRequest& request) {
        if (!tokens.contains(request.token)) return false;
        _queuedMetadataTokens.remove({request.path, request.fpsOverride});
        return true;
    });
    if (_metadataJob && tokens.contains(_activeMetadata.token)) {
        _metadataJob->cancel();
        _activeMetadata.token = 0; // A later re-add must not join this canceled request.
    }
}

void PlaylistModel::_queueThumbnail(const QString& path)
{
    const quint64 generation = _thumbnailGeneration;
    QTimer::singleShot(kThumbnailStartDelayMs, this, [this, path, generation] {
        if (generation == _thumbnailGeneration) _scheduleThumbnail(path);
    });
}

void PlaylistModel::_scheduleThumbnail(const QString& path)
{
    if (path.isEmpty() || _queuedThumbnails.contains(path)) return;
    for (const auto& job : _thumbnailJobs) {
        if (job && job->property("cgplay.thumbnailPath").toString() == path &&
            job->property("cgplay.thumbnailGeneration").toULongLong() == _thumbnailGeneration &&
            !job->property("cgplay.thumbnailCanceled").toBool()) return;
    }
    _queuedThumbnails.insert(path);
    _thumbnailQueue.enqueue(path);
    _drainThumbnailQueue();
}

void PlaylistModel::_drainThumbnailQueue()
{
    while (_thumbnailJobs.size() < kMaxThumbnailJobs && !_thumbnailQueue.isEmpty()) {
        if (!thumbnailSlots.available()) {
            if (!_thumbnailRetryPending) {
                _thumbnailRetryPending = true;
                QTimer::singleShot(40, this, [this] {
                    _thumbnailRetryPending = false;
                    _drainThumbnailQueue();
                });
            }
            return;
        }
        const auto path = _thumbnailQueue.dequeue();
        _queuedThumbnails.remove(path);
        _startThumbnail(path);
    }
}

void PlaylistModel::_startThumbnail(const QString& path)
{
    const ShotItem* shotIt = nullptr;
    for (int row : _rowsForPath(path)) {
        const auto& shot = _shots[row];
        if (!shot._metadataToken && shot.thumbnail.isNull()) {
            shotIt = &shot;
            break;
        }
    }
    if (!shotIt) return;

    MediaInfo media;
    media.path = shotIt->path;
    media.name = shotIt->name;
    media.formatLabel = shotIt->format;
    media.firstFrame = shotIt->firstFrame;
    media.lastFrame = shotIt->lastFrame;
    media.frameCount = std::max(1, shotIt->frameCount());
    media.width = shotIt->width;
    media.height = shotIt->height;
    media.fps = shotIt->fps;
    media.exists = true;
    media.isStillImage = MediaProbe::isStillImagePath(path);
    media.isVideo = MediaProbe::isVideoPath(path);
    const auto previewSettings = _previewSettings;
    const quint64 generation = _thumbnailGeneration;
    thumbnailSlots.acquire();
    auto permit = std::make_shared<QSemaphoreReleaser>(thumbnailSlots);
    auto* job = JobRunner::start(
        QStringLiteral("playlist.thumbnail"),
        this,
        30000,
        [path, previewSettings, media, permit](JobContext& context) {
            if (context.shouldStop() || !QFileInfo::exists(path)) return JobOutcome::canceled();
            const QImage image = ThumbnailService::makePlaylistImage(
                path, previewSettings, &media, &context);
            if (context.isCancellationRequested()) return JobOutcome::canceled();
            if (context.hasTimedOut()) return JobOutcome::timedOut();
            return image.isNull()
                ? JobOutcome::failure(QStringLiteral("thumbnail-failed"), QStringLiteral("Unable to generate thumbnail"))
                : JobOutcome::success(QVariant::fromValue(image));
        });
    job->setProperty("cgplay.thumbnailPath", path);
    job->setProperty("cgplay.thumbnailGeneration", QVariant::fromValue(_thumbnailGeneration));
    _thumbnailJobs.push_back(job);
    connect(job, &JobHandle::finished, this,
        [this, job, path, generation](const JobOutcome& outcome) {
            _thumbnailJobs.erase(
                std::remove_if(_thumbnailJobs.begin(), _thumbnailJobs.end(),
                    [job](const QPointer<JobHandle>& candidate) {
                        return candidate.isNull() || candidate == job;
                    }),
                _thumbnailJobs.end());
            job->deleteLater();
            if (generation == _thumbnailGeneration && outcome.succeeded() &&
                !job->property("cgplay.thumbnailCanceled").toBool()) {
                const QImage image = outcome.value.value<QImage>();
                if (!image.isNull()) {
                    const QIcon icon(QPixmap::fromImage(image));
                    RowSpans changed;
                    for (int row : _rowsForPath(path)) {
                        if (row >= rowCount()) continue;
                        ShotItem& shot = _shots[static_cast<size_t>(row)];
                        if (shot.path != path || !shot.thumbnail.isNull()) continue;
                        shot.thumbnail = icon;
                        appendChangedRow(changed, row);
                    }
                    for (const auto& span : std::as_const(changed)) {
                        if (generation != _thumbnailGeneration) break;
                        Q_EMIT dataChanged(index(span.first), index(span.second), {Qt::DecorationRole});
                    }
                }
            }
            _drainThumbnailQueue();
        });
}

void PlaylistModel::_cancelThumbnailJobs()
{
    ++_thumbnailGeneration;
    _thumbnailQueue.clear();
    _queuedThumbnails.clear();
    for (const auto& job : _thumbnailJobs) {
        if (job) {
            job->setProperty("cgplay.thumbnailCanceled", true);
            job->cancel();
        }
    }
    // Keep canceled workers counted until finished, including during rebuilds.
}

QString PlaylistModel::_detectFormat(const QString& path)
{
    static const QStringList exrExts  {"exr"};
    static const QStringList dpxExts  {"dpx"};
    static const QStringList imgExts  {"tif","tiff","png","jpg","jpeg","tga"};

    QString ext = QFileInfo(path).suffix().toLower();
    if (exrExts.contains(ext))  return "EXR";
    if (dpxExts.contains(ext))  return "DPX";
    if (MediaProbe::isVideoPath(path)) return "视频";
    if (imgExts.contains(ext))  return "图片";
    return "未知";
}

QString PlaylistModel::_detectFormatPublic(const QString& path)
{
    return _detectFormat(path);
}

QString PlaylistModel::_displayName(const QString& path)
{
    QFileInfo fi(path);
    // Strip frame number suffix for sequences
    static QRegularExpression seqRe(R"((.+?)\.\d+\.[a-zA-Z]+$)");
    auto m = seqRe.match(fi.fileName());
    if (m.hasMatch()) return m.captured(1);
    return fi.completeBaseName();
}

// ─── v1.4 Session 序列化 ────────────────────────────────────────────────
static QJsonObject encodePlaylist(const std::vector<ShotItem>& shots, int selected)
{
    QJsonObject root;
    root["current_index"] = selected;

    QJsonArray arr;
    QJsonObject headers;
    for (const auto& s : shots) {
        QJsonObject o;
        o["path"]        = s.path;
        o["name"]        = s.name;
        o["first_frame"] = s.firstFrame;
        o["last_frame"]  = s.lastFrame;
        o["format"]      = s.format;
        o["width"]       = s.width;
        o["height"]      = s.height;
        o["fps"]         = s.fps;
        o["metadata_ready"] = s.isMetadataReady();
        o["otio_track"] = s.otioTrack;
        o["otio_sequence"] = s.otioSequence;
        o["track_kind"]  = s.trackKind;
        o["track_name"]  = s.trackName;
        if (s.statusColor.isValid())
            o["status_color"] = s.statusColor.name(QColor::HexArgb);
        if (!s.otioClip.isEmpty()) {
            const auto key = QString::number(s.otioTrack);
            if (!headers.contains(key))
                headers[key] = QJsonObject{{"timeline", s.otioTimeline}, {"stack", s.otioStack}, {"track", s.otioTrackData}};
            o["clip"] = s.otioClip;
        }
        arr.append(o);
    }
    if (!headers.isEmpty()) root["otio_headers"] = headers;
    root["shots"] = arr;
    return root;
}

QJsonObject PlaylistModel::toJson() const
{
    return encodePlaylist(_shots, _currentIndex);
}

std::function<QJsonObject()> PlaylistModel::jsonSnapshot() const
{
    // Freeze row order, selection and metadata on the model's thread. Drop
    // icon engines here so no GUI resource follows the snapshot to a worker.
    auto copy = std::make_shared<std::vector<ShotItem>>(_shots);
    for (auto& row : *copy) row.thumbnail = {};
    std::shared_ptr<const std::vector<ShotItem>> rows = std::move(copy);
    return [rows = std::move(rows), selected = _currentIndex] {
        return encodePlaylist(*rows, selected);
    };
}

bool PlaylistModel::validJson(const QJsonObject& root)
{
    if (!root["shots"].isArray() ||
        (root.contains("otio_headers") && !root["otio_headers"].isObject())) return false;
    const auto rows = root["shots"].toArray();
    const int selected = root.value("current_index").isUndefined() ? -1 : root["current_index"].toInt(-2);
    if (selected < -1 || selected >= rows.size()) return false;
    for (const auto& value : rows) {
        const auto o = value.toObject();
        const int first = o["first_frame"].toInt();
        const int last = o["last_frame"].toInt();
        for (const auto* key : {"name", "format", "track_kind", "track_name"})
            if (o.contains(key) && !o[key].isString()) return false;
        for (const auto* key : {"width", "height"})
            if (o.contains(key) && o[key].toInt(-1) < 0) return false;
        for (const auto* key : {"metadata_ready", "otio_sequence"})
            if (o.contains(key) && !o[key].isBool()) return false;
        if ((o.contains("otio_track") && o["otio_track"].toInt(-2) < -1) ||
            (o.contains("status_color") && !QColor(o["status_color"].toString()).isValid())) return false;
        if (o.contains("clip")) {
            const auto header = o.contains("timeline") ? o :
                root["otio_headers"].toObject().value(QString::number(o["otio_track"].toInt(-1))).toObject();
            const auto clip = o["clip"].toObject();
            const auto key = clip["active_media_reference_key"].toString();
            const auto ref = clip["media_references"].toObject().value(key).toObject();
            if (key.isEmpty() || o["otio_track"].toInt(-1) < 0 ||
                !header["timeline"].toObject()["OTIO_SCHEMA"].toString().startsWith("Timeline.") ||
                !header["stack"].toObject()["OTIO_SCHEMA"].toString().startsWith("Stack.") ||
                !header["track"].toObject()["OTIO_SCHEMA"].toString().startsWith("Track.") ||
                !clip["OTIO_SCHEMA"].toString().startsWith("Clip.") ||
                (o["otio_sequence"].toBool() ? ref["target_url_base"].toString().isEmpty()
                    : ref["target_url"].toString().trimmed().isEmpty())) return false;
        }
        if (o["path"].toString().trimmed().isEmpty() || last < first ||
            (o["otio_track"].toInt(-1) >= 0 && (first < 0 || o["fps"].toDouble() <= 0)) ||
            qint64(last) - first >= INT_MAX ||
            (o.contains("first_frame") && o["first_frame"] != QJsonValue(first)) ||
            (o.contains("last_frame") && o["last_frame"] != QJsonValue(last)) ||
            (o.contains("fps") && o["fps"].toDouble(-1) < 0)) return false;
    }
    return true;
}

void PlaylistModel::fromJson(const QJsonObject& root)
{
    if (!validJson(root)) return;
    _cancelMetadataJobs();
    _cancelThumbnailJobs();
    beginResetModel();
    _shots.clear();
    _currentIndex = root["current_index"].toInt(-1);

    const QJsonArray arr = root["shots"].toArray();
    for (const auto& v : arr) {
        QJsonObject o = v.toObject();
        ShotItem s;
        s.path       = o["path"].toString();
        s.name       = o["name"].toString();
        s.firstFrame = o["first_frame"].toInt(0);
        s.lastFrame  = o["last_frame"].toInt(0);
        s.format     = o["format"].toString("未知");
        s.width      = o["width"].toInt(0);
        s.height     = o["height"].toInt(0);
        s.fps        = o["fps"].toDouble(24.0);
        s._metadataReady = o["metadata_ready"].toBool(true);
        s.otioTrack = o["otio_track"].toInt(-1);
        const auto header = o.contains("timeline") ? o :
            root["otio_headers"].toObject().value(QString::number(s.otioTrack)).toObject();
        s.otioTimeline = header["timeline"].toObject();
        s.otioStack = header["stack"].toObject();
        s.otioTrackData = header["track"].toObject();
        s.otioClip = o["clip"].toObject();
        s.otioSequence = o["otio_sequence"].toBool();
        s.trackKind  = o["track_kind"].toString("Video");
        s.trackName  = o["track_name"].toString();
        if (o.contains("status_color"))
            s.statusColor = QColor(o["status_color"].toString());
        _shots.push_back(s);
    }
    if (_currentIndex < 0 || _currentIndex >= rowCount()) _currentIndex = -1;
    endResetModel();
    for (int row = 0; row < static_cast<int>(_shots.size()); ++row) {
        // A whole-file probe would overwrite the imported clip trim.
        if (_shots[static_cast<size_t>(row)].otioTrack >= 0) {
            _scheduleThumbnail(_shots[row].path);
            continue;
        }
        const double fps = _shots[static_cast<size_t>(row)].fps;
        _queueMetadata(row, fps > 0.0 ? fps : 0.0);
    }
}

} // namespace cgplay
