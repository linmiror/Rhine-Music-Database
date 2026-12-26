#include "fg/FgConfig.h"
#include "Host.h"
#ifdef RHINE_MUSICKIT
#include "AppleMusic.h"
#endif
#if RHINE_DSP
#include "DspSettings.h"
#endif
#if RHINE_REHEARSAL
#include "RehearsalFiles.h"
#endif
#if RHINE_SENTRY
#include "SentryTelemetry.h"
#endif
#include "ProviderRegistry.h"
#include "PoolTaskGuard.h"
#include "MusicProviders.h"
#include "AccountService.h"
#include "AppStorage.h"
#ifdef Q_OS_MACOS
#include "MacMenuBarSettings.h"
#endif
#include <QBuffer>
#include <QClipboard>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QThread>
#include <QGuiApplication>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLockFile>
#include <QNetworkCookie>
#include <QNetworkReply>
#include <QNetworkInformation>
#include <QPainter>
#include <QPointer>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStyleHints>
#include <QUrlQuery>
#include <QUuid>
#include <QtConcurrentRun>
#include <algorithm>
#include <cmath>
#include <memory>
#include <mutex>

static QString hash(QByteArray value) {
    return QCryptographicHash::hash(value, QCryptographicHash::Sha256).toHex();
}

constexpr qint64 CoverCacheBudgetBytes = 256LL * 1024 * 1024;
constexpr qint64 CoverThumbnailCacheBudgetBytes = 32LL * 1024 * 1024;
constexpr qint64 CoverCacheEntryLimitBytes = 8LL * 1024 * 1024;
constexpr int CoverListRequestDimension = 512;
constexpr int CoverLargeRequestDimension = 1024;
const QString coverPaletteKey = QStringLiteral("RhineSpinePaletteV1");
const QByteArray coverThumbnailHeader = QByteArrayLiteral("RHINE-THUMB-1:");

/**
 * 封面写任务与清除缓存共用的代数状态。
 * 任务独立持有共享状态，Host 销毁后仍可安全判断并放弃过期写回。
 */
struct CoverCacheGenerationState {
    std::mutex mutex;
    quint64 generation = 0;
};

struct CoverCacheGenerationRegistry {
    std::mutex mutex;
    QHash<const Host *, std::shared_ptr<CoverCacheGenerationState>> states;
};

CoverCacheGenerationRegistry &coverCacheGenerationRegistry() {
    static CoverCacheGenerationRegistry registry;
    return registry;
}

std::shared_ptr<CoverCacheGenerationState> coverCacheGenerationState(const Host *host) {
    auto &registry = coverCacheGenerationRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    auto &state = registry.states[host];
    if (!state) {
        state = std::make_shared<CoverCacheGenerationState>();
    }
    return state;
}

void forgetCoverCacheGeneration(const Host *host) {
    auto &registry = coverCacheGenerationRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    registry.states.remove(host);
}

bool isCoverCacheGenerationCurrent(const std::shared_ptr<CoverCacheGenerationState> &state,
                                   quint64 expectedGeneration) {
    if (!state) {
        return false;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->generation == expectedGeneration;
}

QString coverCacheDirectory() {
    const auto cache = AppStorage::cacheDirectory();
    return cache.isEmpty() ? QString() : cache + "/covers";
}

QString coverThumbnailCacheDirectory(int dimension) {
    const auto directory = coverCacheDirectory();
    return directory.isEmpty() ? QString() : directory + "/thumbnails/" + QString::number(dimension);
}

QString coverCachePath(const QString &key, bool thumbnail, int dimension) {
    const auto directory = thumbnail ? coverThumbnailCacheDirectory(dimension) : coverCacheDirectory();
    return directory.isEmpty() ? QString() : directory + "/" + hash(key.toUtf8());
}

/** 网易云 CDN 支持 param 尺寸参数；其他来源保持插件返回的最终地址。 */
static QUrl coverRequestUrl(const QUrl &url, int maximumDimension) {
    const auto host = url.host();
    if (host != QLatin1String("music.126.net") && !host.endsWith(QLatin1String(".music.126.net"))) {
        return url;
    }
    const auto dimension = maximumDimension <= CoverListRequestDimension ? CoverListRequestDimension
                                                                         : CoverLargeRequestDimension;
    auto requestUrl = url;
    QUrlQuery query(requestUrl);
    query.removeAllQueryItems(QStringLiteral("param"));
    query.addQueryItem(QStringLiteral("param"),
                       QString::number(dimension) + QLatin1Char('y') + QString::number(dimension));
    requestUrl.setQuery(query);
    return requestUrl;
}

bool coverUrlAllowed(const QUrl &url) {
    const auto domain = url.host();
    const auto patterns = ProviderRegistry::instance().coverHosts();
    return std::any_of(patterns.cbegin(), patterns.cend(), [&domain](const auto &pattern) {
        return pattern == domain || (pattern.startsWith("*.") && domain.endsWith(pattern.mid(1)));
    });
}

QString localCoverFingerprint(const QString &url, const QString &path) {
    const QFileInfo info(path);
    return url + '\n' + QString::number(info.size()) + '\n' +
           QString::number(info.lastModified().toMSecsSinceEpoch());
}

QString thumbnailImageKey(const QString &cacheKey, int dimension) {
    return "cover-thumb:" + hash(cacheKey.toUtf8()) + ':' + QString::number(dimension);
}

void cleanupLegacyCoverCaches() {
    static std::once_flag once;
    std::call_once(once, [] {
        const auto directory = coverCacheDirectory();
        if (directory.isEmpty()) {
            return;
        }
        static const QRegularExpression namePattern("^[0-9a-f]{64}$");
        QDir root(directory);
        const auto files = root.entryInfoList({"*.img"}, QDir::Files | QDir::NoSymLinks);
        for (const auto &file : files) {
            const auto name = file.completeBaseName();
            if (!namePattern.match(name).hasMatch()) {
                continue;
            }
            QFile::remove(file.absoluteFilePath());
        }
    });
}

QImage decodeCover(const QByteArray &bytes, int dimension) {
    if (bytes.isEmpty() || bytes.size() >= CoverCacheEntryLimitBytes) {
        return {};
    }
    QBuffer buffer;
    buffer.setData(bytes);
    if (!buffer.open(QIODevice::ReadOnly)) {
        return {};
    }
    QImageReader reader(&buffer);
    reader.setAutoTransform(true);
    const auto size = reader.size();
    if (!size.isValid() || size.width() > 8192 || size.height() > 8192) {
        return {};
    }
    // 小图不在解码阶段放大，避免重复插值。
    if (size.width() > dimension || size.height() > dimension) {
        reader.setScaledSize(size.scaled(dimension, dimension, Qt::KeepAspectRatio));
    }
    return reader.read();
}

void attachSpineColor(QImage &image) {
    if (image.isNull()) {
        return;
    }
    const auto sample = image.scaled(8, 8, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    double red = 0;
    double green = 0;
    double blue = 0;
    double weight = 0;
    for (int y = 0; y < sample.height(); ++y) {
        for (int x = 0; x < sample.width(); ++x) {
            const auto pixel = sample.pixelColor(x, y);
            const double amount = pixel.alphaF() * (0.15 + pixel.hsvSaturationF()) * pixel.valueF();
            red += pixel.redF() * amount;
            green += pixel.greenF() * amount;
            blue += pixel.blueF() * amount;
            weight += amount;
        }
    }
    QColor paper("#71604f");
    if (weight > 0) {
        red = 0.6 * red / weight + 0.4 * 0.46;
        green = 0.6 * green / weight + 0.4 * 0.36;
        blue = 0.6 * blue / weight + 0.4 * 0.27;
        const auto luma = 0.2126 * red + 0.7152 * green + 0.0722 * blue;
        const auto scale = std::min(1.0, 0.54 / std::max(0.001, luma));
        paper = QColor::fromRgbF(red * scale, green * scale, blue * scale);
    }
    image.setText(coverPaletteKey, paper.name());
}

void pruneCoverCache(const QString &directory, qint64 budgetBytes);

void writeCoverCache(const QString &path, const QByteArray &bytes,
                     const std::shared_ptr<CoverCacheGenerationState> &state, quint64 generation,
                     qint64 budgetBytes) {
    std::lock_guard<std::mutex> lock(state->mutex);
    const auto directory = QFileInfo(path).absolutePath();
    const auto root = coverCacheDirectory();
    if (state->generation != generation || root.isEmpty() || !QDir().mkpath(QFileInfo(root).absolutePath())) {
        return;
    }
    // 锁文件放在缓存目录外，让清理和写入始终锁住同一个路径。
    QLockFile directoryLock(root + ".lock");
    if (!directoryLock.tryLock(1000) || !QDir().mkpath(directory)) {
        return;
    }
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) {
        return;
    }
    pruneCoverCache(directory, budgetBytes);
}

QImage readCoverCache(const QString &path, int dimension, bool thumbnail,
                      const std::shared_ptr<CoverCacheGenerationState> &state, quint64 generation) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() >= CoverCacheEntryLimitBytes) {
        return {};
    }
    auto bytes = file.readAll();
    file.close();
    const bool hasHeader = thumbnail && bytes.startsWith(coverThumbnailHeader);
    const auto headerSize = coverThumbnailHeader.size() + 7;
    const auto color = hasHeader ? QColor(QString::fromLatin1(bytes.mid(coverThumbnailHeader.size(), 7)))
                                 : QColor();
    if (hasHeader) {
        bytes.remove(0, headerSize);
    }
    auto image = decodeCover(bytes, dimension);
    if (thumbnail && !image.isNull()) {
        if (color.isValid()) {
            image.setText(coverPaletteKey, color.name());
        } else {
            // 旧缩略图只补一次色号，原有编码无需重做。
            attachSpineColor(image);
            writeCoverCache(path, coverThumbnailHeader + image.text(coverPaletteKey).toLatin1() + bytes,
                            state, generation, CoverThumbnailCacheBudgetBytes);
        }
    }
    return image;
}

void pruneCoverCache(const QString &directory, qint64 budgetBytes) {
    QDir root(directory);
    static const QRegularExpression namePattern("^[0-9a-f]{64}$");
    const auto entries = root.entryInfoList(QDir::Files | QDir::NoSymLinks);
    QFileInfoList files;
    for (const auto &entry : entries) {
        if (namePattern.match(entry.fileName()).hasMatch()) {
            files.append(entry);
        }
    }
    qint64 total = 0;
    for (const auto &file : files) {
        total += file.size();
    }
    if (total <= budgetBytes) {
        return;
    }
    auto oldest = files;
    std::sort(oldest.begin(), oldest.end(), [](const QFileInfo &left, const QFileInfo &right) {
        return left.lastModified() < right.lastModified();
    });
    for (const auto &file : oldest) {
        if (total <= budgetBytes) {
            break;
        }
        const auto bytes = file.size();
        if (!QFile::remove(file.absoluteFilePath())) {
            continue;
        }
        total -= bytes;
    }
}

void storeCoverCache(const QString &path, const QImage &image, qint64 budgetBytes,
                     const std::shared_ptr<CoverCacheGenerationState> &generationState,
                     quint64 expectedGeneration) {
    if (path.isEmpty() || image.isNull()) {
        return;
    }
    // 编码可能较慢，先排除已经过期的任务。
    // 最终落盘前还会在同步区内复核代数。
    if (!isCoverCacheGenerationCurrent(generationState, expectedGeneration)) {
        return;
    }
    QByteArray encoded;
    QBuffer buffer(&encoded);
    if (!buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "WEBP", 88)) {
        buffer.close();
        encoded.clear();
        // WebP 插件不可用时退回不透明 JPEG，封面本身通常是照片或插画。
        QImage opaque(image.size(), QImage::Format_RGB32);
        opaque.fill(Qt::white);
        QPainter painter(&opaque);
        painter.drawImage(0, 0, image);
        painter.end();
        buffer.open(QIODevice::WriteOnly);
        if (!opaque.save(&buffer, "JPG", 90)) {
            return;
        }
    }
    if (encoded.isEmpty() || encoded.size() >= CoverCacheEntryLimitBytes) {
        return;
    }
    const auto palette = image.text(coverPaletteKey);
    if (!palette.isEmpty() && budgetBytes == CoverThumbnailCacheBudgetBytes) {
        encoded.prepend(coverThumbnailHeader + palette.toLatin1());
    }
    writeCoverCache(path, encoded, generationState, expectedGeneration, budgetBytes);
}

void touchCoverCache(const QString &path) {
    QFile file(path);
    if (file.open(QIODevice::ReadOnly)) {
        file.setFileTime(QDateTime::currentDateTime(), QFileDevice::FileModificationTime);
    }
}

QColor readCachedSpineColor(const QString &path, const std::shared_ptr<CoverCacheGenerationState> &state,
                           quint64 generation) {
    const auto prefixSize = coverThumbnailHeader.size() + 7;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() <= prefixSize ||
        file.size() >= CoverCacheEntryLimitBytes) {
        return {};
    }
    const auto prefix = file.read(prefixSize);
    file.close();
    if (prefix.startsWith(coverThumbnailHeader)) {
        const QColor color(QString::fromLatin1(prefix.mid(coverThumbnailHeader.size())));
        if (color.isValid()) {
            touchCoverCache(path);
            return color;
        }
    }
    // 只有旧记录或损坏的色号头需要解码缩略图并补写色号。
    const auto image = readCoverCache(path, CoverThumbnailDimension, true, state, generation);
    if (!image.isNull()) {
        touchCoverCache(path);
    }
    return QColor(image.text(coverPaletteKey));
}

// 插件清单声明可落盘的操作，响应还必须通过凭据和临时地址检查。
static bool isDiskCachePayload(const QJsonValue &value, int depth = 0) {
    if (depth > 32) {
        return false;
    }
    if (value.isObject()) {
        const auto object = value.toObject();
        for (auto item = object.constBegin(); item != object.constEnd(); ++item) {
            auto name = item.key().toLower();
            name.remove('_').remove('-');
            static const QRegularExpression sensitive(QStringLiteral(
                "cookie|token|password|passwd|secret|authorization|credential|sessionkey|apikey|signature"));
            if (name.contains(sensitive) || !isDiskCachePayload(item.value(), depth + 1)) {
                return false;
            }
        }
    } else if (value.isArray()) {
        for (const auto &item : value.toArray()) {
            if (!isDiskCachePayload(item, depth + 1)) {
                return false;
            }
        }
    } else if (value.isString()) {
        const auto string = value.toString();
        if (string.startsWith("https://", Qt::CaseInsensitive) ||
            string.startsWith("http://", Qt::CaseInsensitive)) {
            const QUrl url(string);
            if (!url.userInfo().isEmpty() || url.hasQuery() || url.hasFragment()) {
                return false;
            }
        }
    }
    return true;
}
QJsonObject Host::migrateCredential(const QJsonObject &legacy) {
    return AccountService::migrateCredential(legacy);
}

QJsonObject Host::storageCredential(const QJsonObject &credentials) {
    return AccountService::storageCredential(credentials);
}

QJsonObject Host::credentialCookies(const QJsonObject &credentials, const QString &provider,
                                   const QString &edition) {
    return AccountService::credentialCookies(credentials, provider, edition);
}

Host::Host(QString path, bool test, QObject *parent, bool service, PlaybackConnection *connection,
           QString isolatedCachePath, CredentialStorage credentialStorage)
    : QObject(parent), root(path), offline(test), remote(test ? nullptr : connection),
      persistPlatformCredentials(!test && !connection && credentialStorage == CredentialStorage::Platform &&
                                 !qEnvironmentVariableIntValue("RHINE_DISABLE_PLATFORM_CREDENTIALS")),
      playbackOnly(service) {
    m_musicProviders = std::make_unique<MusicProviders>(root, remote, offline, provider, network, images);
    auto &installer = m_musicProviders->installation();
    connect(&installer, &PluginInstallSession::invalidated, this, &Host::invalidated);
    connect(&installer, &PluginInstallSession::reloadRequested, this, &Host::reloadPlugins);
    connect(&installer, &PluginInstallSession::pluginInstallConfirmation, this, &Host::pluginInstallConfirmation);
    connect(&installer, &PluginInstallSession::pluginInstallFinished, this, &Host::pluginInstallFinished);
    provider = m_musicProviders->defaultProvider();
#ifdef RHINE_MUSICKIT
    if (!offline && !remote) {
        AppleMusic::observe(
            [owner = QPointer(this)] {
                if (owner) {
                    emit owner->mediaChanged();
                }
            },
            [owner = QPointer(this)] {
                if (owner) {
                    emit owner->appleSubscriptionChanged();
                }
            },
            [owner = QPointer(this)] {
                if (owner) {
                    emit owner->appleLibraryChanged();
                }
            });
    }
#endif
    if (remote) {
        connect(remote, &PlaybackConnection::pluginRuntimeFailed, this, &Host::markPluginRuntimeFailure);
        connect(remote, &PlaybackConnection::storageInvalidated, this, [this] { clearNetworkImages(); });
        connect(remote, &PlaybackConnection::spectrumChanged, this, &Host::audioSpectrumChanged);
        connect(remote, &PlaybackConnection::diagnosticEvent, this,
                [this](QString event, QJsonObject values) { playbackDiagnostics.record(event, values); });
#ifdef Q_OS_MACOS
        platformInterfaceMediaCommands([this](QString action) { emit mediaAction(action); });
        connect(
            remote, &PlaybackConnection::snapshotChanged, this,
            [this] { platformInterfaceMediaInfo(!remote->snapshot()["current"].toObject().isEmpty()); },
            Qt::QueuedConnection);
#endif
    }
    const auto variants = ProviderRegistry::instance().variants(provider);
    if (!variants.isEmpty()) {
        const auto preferenceKey = ProviderRegistry::instance().variantPreference(provider);
        const auto saved = preferenceKey.isEmpty() ? QString() : preference(preferenceKey);
        bool valid = false;
        for (const auto &value : variants) {
            if (value.toObject()["id"].toString() == saved) {
                valid = true;
                break;
            }
        }
        providerVariant = valid ? saved : variants.first().toObject()["id"].toString("standard");
    }
    if ((!offline && !remote) || (offline && !isolatedCachePath.isEmpty())) {
        const auto cacheRoot = AppStorage::cacheDirectory();
        if (!cacheRoot.isEmpty() || !isolatedCachePath.isEmpty()) {
            const auto database =
                isolatedCachePath.isEmpty() ? cacheRoot + "/cache.sqlite" : isolatedCachePath;
            m_cacheManager = std::make_unique<CacheManager>(database);
            const auto settings = AppStorage::settings();
            const auto quota = [&settings](const QString &name, int fallback, int maximum) {
                bool valid = false;
                const auto value = settings.value("storage/" + name + "-quota-mib", fallback).toInt(&valid);
                return qint64(valid ? std::clamp(value, 0, maximum) : fallback) * 1024 * 1024;
            };
            m_cacheManager->registerNamespace("lyrics", quota("lyrics", 64, 128));
            m_cacheManager->registerNamespace("metadata", quota("metadata", 256, 256));
            if (!offline) {
                clearLegacyMetadata([](QJsonArray items) {
                    const auto result = items.at(0).toObject();
                    if (result["status"] == "failed") {
                        qWarning().noquote() << result["error"].toString();
                    }
                });
            }
        }
    }
    if (!remote) {
        const auto cacheRoot = isolatedCachePath.isEmpty() ? AppStorage::cacheDirectory()
                                                           : QFileInfo(isolatedCachePath).absolutePath();
        if (!cacheRoot.isEmpty()) {
            bool validLimit = false;
            const auto savedLimit =
                AppStorage::settings().value("panel/audio-cache-limit-mib").toLongLong(&validLimit);
            const qint64 limitMiB = validLimit && savedLimit >= -1 && savedLimit <= 1048576
                                        ? savedLimit
                                        : AudioCacheStore::DefaultLimitMiB;
            m_audioCacheStore =
                std::make_shared<AudioCacheStore>(cacheRoot + QStringLiteral("/audio"), limitMiB);
            m_audioCacheStore->open();
            m_audioCacheProxy = std::make_unique<LocalAudioCacheProxy>(this);
#ifdef Q_OS_IOS
            if (qGuiApp) {
                connect(qGuiApp, &QGuiApplication::applicationStateChanged, m_audioCacheProxy.get(),
                        [proxy = m_audioCacheProxy.get()](Qt::ApplicationState state) {
                            if (state == Qt::ApplicationSuspended) {
                                proxy->markListenerStale();
                            } else if (state == Qt::ApplicationActive && proxy->needsListenerRefresh()) {
                                proxy->restartListener();
                            }
                        });
            }
#endif
        }
    }
    if (PlatformFeatures::ExternalPlugins && persistPlatformCredentials) {
        credentials = migrateCredential(QJsonDocument::fromJson(platformCredential()).object());
    }
    if (offline || remote) {
        interval = 0;
    }
    if (!offline && !remote) {
        platformMediaCommands([this](QString action) {
            QMetaObject::invokeMethod(
                this, [this, action] { emit mediaAction(action); }, Qt::QueuedConnection);
        });
    }
    connect(QGuiApplication::styleHints(), &QStyleHints::colorSchemeChanged, this,
            [this] { emit invalidated(); });
    m_musicProviders->bind(this, {
        .ready = [this](const QString &key) { send(key); },
        .reply = [this](const QString &key, QJsonObject response, QString error) {
            finish(key, std::move(response), std::move(error));
        },
        .stopped = [this](const QString &key, bool disconnected) {
            Q_UNUSED(disconnected)
#ifdef Q_OS_IOS
            auto request = flights.find(key);
            if (disconnected && request != flights.end() && !request->retriedAfterDisconnect &&
                !request->waiters.isEmpty() && request->waiters.first().epoch == epoch) {
                const auto &route = request->route;
                const auto operation = route.section('/', 3, 3);
                const bool canRetry =
                    route == "/local/lyrics" || route == "/song/url" || route == "/song/url/v1" ||
                    (route.startsWith("/native/") && QStringList{"playback", "preview", "search", "songs",
                                                                 "lyrics", "comments", "commentReplies"}
                                                         .contains(operation));
                if (canRetry) {
                    // 新请求 ID 隔离旧连接上的超时定时器，原有等待者继续等待结果。
                    request->retriedAfterDisconnect = true;
                    request->id = QUuid::createUuid().toString();
                    const auto requestId = request->id;
                    const auto requestEpoch = epoch;
                    QTimer::singleShot(0, this, [this, key, requestId, requestEpoch] {
                        const auto current = flights.constFind(key);
                        if (current == flights.cend() || current->id != requestId) {
                            return;
                        }
                        if (requestEpoch == epoch) {
                            send(key);
                        } else {
                            finish(key, {}, QStringLiteral("音乐服务已退出，请重试"));
                        }
                    });
                    return;
                }
            }
#endif
            finish(key, {}, QStringLiteral("音乐服务已退出，请重试"));
        },
    });
}
Host::~Host() {
    shutdown();
    forgetCoverCacheGeneration(this);
}
int Host::lifetime(const QString &route) {
    const auto service = MusicProviders::routeProvider(route);
    if (service.isEmpty() || service == "other") {
        return 0;
    }
    const auto cache = ProviderRegistry::instance().cachePolicy(service);
    const auto ttlByRoute = cache["ttlByRoute"].toObject();
    if (route.startsWith("/native/") || route.startsWith("/plugin/")) {
        const auto operation = route.section('/', 3, 3);
        const auto ttl = cache["ttlByOperation"].toObject();
        if (operation == "route") {
            const auto suffix = "/" + route.section('/', 4);
            for (auto it = ttlByRoute.begin(); it != ttlByRoute.end(); ++it) {
                if (suffix == it.key() || suffix.startsWith(it.key() + "/")) {
                    return it.value().toInt();
                }
            }
            return 0;
        }
        return ttl.value(operation).toInt();
    }
    for (auto it = ttlByRoute.begin(); it != ttlByRoute.end(); ++it) {
        if (route == it.key() || route.startsWith(it.key() + "/")) {
            return it.value().toInt();
        }
    }
    return 0;
}
QString Host::cacheKey(QString scope, QString route, QJsonObject params) {
    params.remove("timestamp");
    return hash(QJsonDocument(QJsonArray{scope, route, params}).toJson(QJsonDocument::Compact));
}
/**
 * 接收原生业务请求，在协议外层执行缓存、合并和限流。
 * 记录当前账号代数，异步结果只能交付给仍有效的请求。
 */
static constexpr int SearchIndexCacheSeconds = 30 * 24 * 60 * 60;

static bool completeSearchIndexResponse(const QString &operation, const QJsonValue &value) {
    if (operation == "userPlaylists" || operation == "likedAlbums") {
        const auto page = value.toObject();
        return page["items"].isArray() && !page["incomplete"].toBool() &&
               (!page["more"].toBool() || (operation == "likedAlbums" && page["rawCount"].toInt() > 0));
    }
    if (operation != "detail") {
        return value.isArray();
    }
    const auto detail = value.toArray();
    const auto item = detail.at(0).toObject();
    return !item["id"].toString().isEmpty() && detail.at(1).isArray() &&
           (detail.at(1).toArray().size() >= item["trackCount"].toInt() || !detail.at(2).toArray().isEmpty());
}

void Host::requestJson(QString route, QJsonObject values, JsonReply callback) {
    if (remote) {
        QPointer<Host> owner(this);
        remote->request("host.request", {{"route", route}, {"values", values}},
                        [owner, callback = std::move(callback)](QJsonObject result, QString error) {
                            if (owner && !owner->stopped) {
                                callback(result, error);
                            }
                        });
        return;
    }
    if (stopped) {
        return;
    }
#ifdef RHINE_ECHO_SIREN_TEST
    // 测试只放行固定源，完全绕过插件运行时和其请求队列。
    if (offline || !route.startsWith("/native/siren/")) {
        callback({}, QStringLiteral("当前测试仅支持塞壬唱片在线请求"));
        return;
    }
    sirenTest.request(route.mid(QStringLiteral("/native/siren/").size()), values["args"].toArray(),
                      [this, callback = std::move(callback)](QJsonValue value, QString error) {
                          if (!stopped) {
                              callback({{"body", QJsonObject{{"code", 200}, {"value", value}}}}, error);
                          }
                      });
#elif defined(RHINE_MUSICKIT)
    // MusicKit manages authorization and caching of personalized responses. Never
    // enqueue these operations on the disabled plugin runtime or store their tokens.
    const auto nativeOperation = route.section('/', 3, 3);
    if (offline || route != "/native/apple/" + nativeOperation || provider != "apple" ||
        !ProviderRegistry::instance().descriptor("apple")["operations"].toObject()[nativeOperation].toBool()) {
        callback({}, QStringLiteral("此版本仅支持 Apple Music"));
        return;
    }
    if (!authenticated() && nativeOperation != "loginBegin" && nativeOperation != "account") {
        callback({}, QStringLiteral("请先连接 Apple Music"));
        return;
    }
    const auto args = values["args"].toArray();
    const bool forceRead = values["_bypassCache"].toBool();
    const auto ticket = appleResponses.lookup(cacheManager(), epoch, nativeOperation, args, forceRead);
    appleResponses.resolve(
        cacheManager(), ticket, forceRead,
        [this, nativeOperation, args, callback = std::move(callback),
         requestEpoch = epoch](const AppleResponseCache::Read &read) {
            if (stopped || epoch != requestEpoch) {
                return;
            }
            if (!read.hit.isEmpty()) {
                callback({{"body", read.hit}, {"_metadataCacheHit", true}}, {});
                return;
            }
            const bool trace = audioDiagnosticsEnabled && nativeOperation == "playback";
            const int session = playbackDiagnostics.session();
            const int serial = trace ? ++diagnosticRequestSerial : 0;
            if (trace) {
                recordPlaybackDiagnostic("request-start", {{"operation", 1}, {"requestSerial", serial}});
            }
            AppleMusic::request(nativeOperation, args,
                                [owner = QPointer(this), callback = std::move(callback), trace, session,
                                 serial, read](QJsonObject body) {
                                    if (owner && !owner->stopped) {
                                        QElapsedTimer callbackTimer;
                                        if (trace) {
                                            callbackTimer.start();
                                        }
                                        owner->appleResponses.finish(owner->cacheManager(), read, body);
                                        if (owner && trace && session == owner->playbackDiagnostics.session()) {
                                            owner->recordPlaybackDiagnostic(
                                                "request-finish", {{"operation", 1},
                                                                   {"requestSerial", serial},
                                                                   {"serviceCode", body["code"]},
                                                                   {"musicKitStage", body["musicKitStage"]},
                                                                   {"musicKitError", body["musicKitError"]}});
                                        }
                                        if (body.isEmpty()) {
                                            callback({}, QStringLiteral("Apple Music 响应无效"));
                                        } else {
                                            callback({{"body", body}}, {});
                                        }
                                        if (owner && trace && session == owner->playbackDiagnostics.session()) {
                                            owner->recordPlaybackDiagnostic(
                                                "request-callback",
                                                {{"operation", 1},
                                                 {"requestSerial", serial},
                                                 {"callbackDurationMs", callbackTimer.nsecsElapsed() / 1e6}});
                                        }
                                    }
                                });
        });
    return;
#endif
    // 跳过缓存标记只作用于宿主层，不在缓存键和下游插件参数中透传。
    const bool bypassCache = values.take(QStringLiteral("_bypassCache")).toBool();
    const auto operation = route.section('/', 3, 3);
    const bool searchIndexCache = values.take(QStringLiteral("_searchIndexCache")).toBool() &&
                                  route.startsWith("/native/") &&
                                  (operation == "userPlaylists" || operation == "likedAlbums" ||
                                   operation == "detail" || operation == "songs");
    if (provider == "local" && route != "/local/lyrics" && route != "/local/furigana" &&
        route != "/local/cantonese" &&
        !(route.startsWith("/native/") &&
          QStringList{"search", "lyrics", "songs"}.contains(route.section('/', 3, 3)))) {
        callback({}, QStringLiteral("本地模式已禁用在线平台操作"));
        return;
    }
    const bool playbackRequest =
        (route.startsWith("/native/") && (operation == "playback" || operation == "preview")) ||
        route == "/song/url" || route == "/song/url/v1";
    if (audioDiagnosticsEnabled && playbackRequest) {
        const int serial = ++diagnosticRequestSerial;
        QElapsedTimer requestClock;
        requestClock.start();
        int operationCode = 3;
        if (route.startsWith("/native/")) {
            operationCode = operation == "preview" ? 2 : 1;
        }
        const int requestProvider = ProviderRegistry::instance().diagnosticsOrdinal(MusicProviders::routeProvider(route), 0);
        recordPlaybackDiagnostic(
            "request-start",
            {{"requestSerial", serial}, {"operation", operationCode}, {"provider", requestProvider}});
        const int diagnosticSession = playbackDiagnostics.session();
        callback = [this, diagnosticSession, callback = std::move(callback), requestClock, serial,
                    operationCode, requestProvider](QJsonObject response, QString error) {
            const auto body = response["body"].toObject();
            QJsonObject values{{"requestSerial", serial},
                               {"operation", operationCode},
                               {"provider", requestProvider},
                               {"requestDurationMs", double(requestClock.elapsed())},
                               {"transportFailed", !error.isEmpty()},
                               {"stale", response["_epoch"].toInt() != epoch},
                               {"replyBytes", QJsonDocument(response).toJson(QJsonDocument::Compact).size()}};
            if (response["_playbackDiagnosticsOmitted"].isDouble()) {
                values["omittedUpstreamEvents"] = response["_playbackDiagnosticsOmitted"];
            }
            for (const auto *key : {"code", "upstreamHttpStatus", "upstreamCode"}) {
                if (body[key].isDouble()) {
                    values[QString(key) == "code" ? "serviceCode" : key] = body[key];
                }
            }
            if (diagnosticSession == playbackDiagnostics.session()) {
                recordPlaybackDiagnostic("request-finish", values);
            }
            for (const auto &entry : response["_playbackDiagnostics"].toArray()) {
                auto upstream = PlaybackDiagnostics::numericFields(entry.toObject());
                upstream["requestSerial"] = serial;
                if (diagnosticSession == playbackDiagnostics.session()) {
                    recordPlaybackDiagnostic("upstream", upstream);
                }
            }
            response.remove("_playbackDiagnostics");
            response.remove("_playbackDiagnosticsOmitted");
            callback(response, error);
        };
    }
    const auto service = MusicProviders::routeProvider(route);
    const auto scopedCookies = cookieSlice(service);
    const auto scopedSecrets = AccountService::secretsFor(credentials, service);
    const auto scope = (scopedCookies.isEmpty() && scopedSecrets.isEmpty())
                           ? QStringLiteral("guest")
                           : hash(QJsonDocument(scopedCookies).toJson(QJsonDocument::Compact) +
                                  QJsonDocument(scopedSecrets).toJson(QJsonDocument::Compact));
    const auto cached = searchIndexCache || lifetime(route) > 0;
    const auto manifest = ProviderRegistry::instance().manifest(service);
    const auto cachePolicy = ProviderRegistry::instance().cachePolicy(service);
    auto cacheVersion = cachePolicy["version"].toString(manifest["version"].toString(QStringLiteral("0")));
    auto cacheValues = values;
    if (searchIndexCache) {
        cacheVersion.prepend(QStringLiteral("search-index:"));
        if (operation == "detail") {
            const auto item = values["args"].toArray().at(0).toObject();
            // 索引用入口和手动打开入口可能带不同标题或封面，集合与请求页数相同即可共用。
            cacheValues["args"] = QJsonArray{QJsonObject{{"id", item["id"]}, {"kind", item["kind"]},
                                                       {"archiveTrackLimit", item["archiveTrackLimit"]}}};
        }
    }
    const auto cacheOperation = route.section('/', 3, 3);
    const auto variant = variantFor(service);
    const auto key = cached ? cacheKey(service + ":" + cacheVersion + ":" + variant + ":" + scope + ":" +
                                           QString::number(metadataRevision),
                                       route, cacheValues)
                            : QUuid::createUuid().toString();
    const auto diskOperations = cachePolicy["diskOperations"].toArray();
    bool diskOperation = false;
    for (const auto &value : diskOperations) {
        if (value.isString() && (value.toString() == cacheOperation || value.toString() == route ||
                                 route.startsWith(value.toString() + "/"))) {
            diskOperation = true;
            break;
        }
    }
    Waiter waiter{std::move(callback), epoch};
    if (!bypassCache && cached && cache.contains(key) &&
        cache[key].expiry > QDateTime::currentMSecsSinceEpoch()) {
        auto body = cache[key].body;
        QTimer::singleShot(0, this, [=, this] {
            respond(waiter, {{"body", body}, {"_metadataCacheHit", true}}, {});
        });
        return;
    }
    if (flights.contains(key)) {
        if (bypassCache) {
            flights[key].bypassCache = true;
        }
        flights[key].waiters.append(waiter);
        return;
    }
    std::optional<CacheKey> diskKey;
    quint64 diskGeneration = 0;
    const bool allowIndexDisk = searchIndexCache &&
                                (scope != "guest" || cacheAccountScope(service) == "guest");
    const bool allowDefaultDisk = !searchIndexCache && scope == "guest" &&
                                  cachePolicy["disk"].toString() == "guest" && diskOperation;
    if (m_cacheManager && !offline && cached && !playbackRequest && (allowIndexDisk || allowDefaultDisk)) {
        // 可识别的账号只在自身的凭据摘要下读写索引；普通元数据仍遵守插件的访客落盘策略。
        const auto diskScope = allowIndexDisk ? QString::fromLatin1(cacheScopeIdentity(service).toHex())
                                              : QStringLiteral("guest");
        diskKey = CacheKey{"metadata", service, diskScope, cacheVersion,
                           QByteArray::fromHex(cacheKey(variant, route, cacheValues).toLatin1())};
        diskGeneration = m_cacheManager->generation("metadata");
    }
    flights.insert(key, {QUuid::createUuid().toString(),
                         route,
                         key,
                         values,
                         scopedCookies,
                         {waiter},
                         diskKey,
                         diskGeneration,
                         metadataRevision,
                         bypassCache,
                         searchIndexCache});
    if (diskKey && !bypassCache) {
        m_cacheManager->lookup(*diskKey, diskGeneration, [this, key](std::optional<QJsonObject> hit) {
            if (stopped || !flights.contains(key)) {
                return;
            }
            const auto &flight = flights[key];
            if (hit && !flight.bypassCache && flight.cacheRevision == metadataRevision &&
                !flight.waiters.isEmpty() && flight.waiters.first().epoch == epoch) {
                const auto work = flights.take(key);
                for (const auto &waiting : work.waiters) {
                    respond(waiting, {{"body", *hit}, {"_metadataCacheHit", true}}, {});
                }
                return;
            }
            dispatchRequest(key);
        });
        return;
    }
    dispatchRequest(key);
}

void Host::dispatchRequest(const QString &key) {
    const auto route = flights.value(key).route;
    const auto operation = route.section('/', 3, 3);
    const auto commentRequest =
        route.startsWith("/comment/") ||
        (route.startsWith("/native/") && QStringList{"comments", "commentReplies"}.contains(operation));
    if (lifetime(route) > 0 || route == "/song/url" || route == "/song/url/v1" || commentRequest) {
        queue.enqueue(key);
        pump();
    } else {
        send(key);
    }
}

void Host::pump() {
    if (stopped || !active.isEmpty() || queue.isEmpty()) {
        return;
    }
    active = queue.dequeue();
    const auto service = MusicProviders::routeProvider(flights[active].route);
    if (blockedUntil[service] > QDateTime::currentMSecsSinceEpoch()) {
        const auto key = active;
        QTimer::singleShot(0, this, [=, this] {
            finish(key, {}, QStringLiteral("音乐服务提示访问频繁，已暂停该平台的新请求；缓存仍可浏览"));
        });
        return;
    }
    auto key = active;
    int wait = int(qMax<qint64>(0, interval - (QDateTime::currentMSecsSinceEpoch() - lastStart)));
    QTimer::singleShot(wait, this, [=, this] {
        if (!stopped) {
            lastStart = QDateTime::currentMSecsSinceEpoch();
            send(key);
        }
    });
}
void Host::send(QString key) {
    if (!flights.contains(key) || stopped) {
        return;
    }
    auto work = flights[key];
    // 夹具也可覆盖在线策略测试，避免启动真实插件进程。
    if (offline || fixture) {
        QTimer::singleShot(0, this, [=, this] {
            if (fixture) {
                finish(key, fixture(work.route, work.params));
            } else {
                finish(key, {}, "Offline: no local fixture for " + work.route);
            }
        });
        return;
    }
    const auto state = m_musicProviders->begin(work.id, key);
    if (state == MusicProviders::RequestState::Failed) {
        finish(key, {}, "无法创建音乐服务临时目录");
        return;
    }
    if (state == MusicProviders::RequestState::Waiting) {
        return;
    }
    const auto service = MusicProviders::routeProvider(work.route);
    const auto serviceVariant = variantFor(service);
    // 排队期间可能完成登录/设备注册；发送前重新读取最新凭据切片。
    work.cookies = cookieSlice(service);
    QJsonObject envelope{
        {"id", work.id},
        {"route", work.route},
        {"params", work.params},
        {"cookies", work.cookies},
        {"authenticated", AccountService::authMatches(service, work.cookies, AccountService::secretsFor(credentials, service), serviceVariant)}};
    if (audioDiagnosticsEnabled && work.route.startsWith("/native/") &&
        QStringList{"playback", "preview"}.contains(work.route.section('/', 3, 3))) {
        envelope["_collectPlaybackDiagnostics"] = true;
    }
    m_musicProviders->send(service, serviceVariant, std::move(envelope));
    QTimer::singleShot(30000, this, [=, this] {
        if (m_musicProviders->expire(work.id)) {
            finish(key, {}, "音乐请求超时，请重试");
        }
    });
}
void Host::finish(QString key, QJsonObject response, QString error) {
    if (!flights.contains(key)) {
        return;
    }
    const auto work = flights.take(key);
    const auto service = MusicProviders::routeProvider(work.route);
    const auto failure = response.take("_pluginLoadFailure").toObject();
    if (failure["provider"] == service && failure["errorKey"] == "plugin.load-failed") {
        markPluginRuntimeFailure(service, failure["message"].toString());
    }
    // 插件私有 secret 由 manifest 声明，只持久化到当前 provider 切片，不进入 UI 回调。
    const auto responseSecrets =
        ProviderRegistry::instance().credentialPolicy(service)["responseSecrets"].toObject();
    bool secretsChanged = false;
    if (!responseSecrets.isEmpty() && !work.waiters.isEmpty() && work.waiters.first().epoch == epoch) {
        auto secrets = AccountService::secretsFor(credentials, service);
        for (auto it = responseSecrets.begin(); it != responseSecrets.end(); ++it) {
            if (!response.contains(it.key())) {
                continue;
            }
            auto path = it.value().toString();
            path.replace("$variant", variantFor(service));
            AccountService::setSecret(secrets, path, response[it.key()]);
            secretsChanged = true;
        }
        if (secretsChanged) {
            AccountService::setSecretsFor(credentials, service, secrets);
            saveCredential();
        }
    }
    for (auto it = responseSecrets.begin(); it != responseSecrets.end(); ++it) {
        response.remove(it.key());
    }
    response.remove("_credentialKey");
    response.remove("_metadataCacheHit");
    const auto body = response["body"].toObject();
    const auto code = body["code"].toInt(200);
    const auto expiredCodes =
        ProviderRegistry::instance().credentialPolicy(service)["auth"].toObject()["expiredCodes"].toArray();
    if (expiredCodes.contains(QJsonValue(code))) {
        response["authExpired"] = true;
    }
    const auto commentRequest =
        work.route.startsWith("/comment/") ||
        (work.route.startsWith("/native/") &&
         QStringList{"comments", "commentReplies"}.contains(work.route.section('/', 3, 3)));
    const int cacheSeconds = work.searchIndexCache ? SearchIndexCacheSeconds : lifetime(work.route);
    if (cacheSeconds || work.route == "/song/url" || work.route == "/song/url/v1" || commentRequest) {
        const auto message = body["message"].toString(body["msg"].toString());
        if (QList<int>{405, 429, 509}.contains(code) || message.contains("频繁")) {
            blockedUntil[MusicProviders::routeProvider(work.route)] =
                QDateTime::currentMSecsSinceEpoch() + qMax(120000LL, qint64(body["retryAfterMs"].toDouble()));
        }
        if (work.cacheRevision == metadataRevision && cacheSeconds && error.isEmpty() &&
            response["body"].isObject() && code == 200 &&
            (!work.searchIndexCache || completeSearchIndexResponse(work.route.section('/', 3, 3), body["value"]))) {
            const auto ttl = cacheSeconds * 1000LL;
            Entry entry{QDateTime::currentMSecsSinceEpoch() + ttl, body};
            cache.insert(key, entry);
            const int maxEntries =
                qMax(1, ProviderRegistry::instance().cachePolicy(service)["maxEntries"].toInt(256));
            if (cache.size() > maxEntries) {
                for (auto it = cache.begin(); it != cache.end();) {
                    if (it->expiry <= QDateTime::currentMSecsSinceEpoch()) {
                        it = cache.erase(it);
                    } else {
                        ++it;
                    }
                }
                if (cache.size() > maxEntries) {
                    cache.erase(cache.begin());
                }
            }
            if (work.diskKey && !work.waiters.isEmpty() && work.waiters.first().epoch == epoch &&
                (work.searchIndexCache
                     ? work.diskKey->scope == QString::fromLatin1(cacheScopeIdentity(service).toHex())
                     : cacheAccountScope(service) == "guest") && response["cookies"].toArray().isEmpty() &&
                !response.contains("cookie") && !response["authExpired"].toBool() && !secretsChanged) {
                m_cacheManager->store(*work.diskKey, work.diskGeneration, body, ttl,
                                      {}, [](const QJsonObject &value) { return isDiskCachePayload(value); });
            }
        }
    }
    for (auto waiter : work.waiters) {
        respond(waiter, response, error);
    }
    if (active == key) {
        active.clear();
        pump();
    }
}
void Host::respond(const Waiter &waiter, QJsonObject response, QString error) {
    if (stopped) {
        return;
    }
    response["_epoch"] = waiter.epoch;
    waiter.callback(response, error);
}
/**
 * 只接受当前账号代数对应的 Cookie，避免过期请求覆盖新登录。
 */
void Host::acceptCookies(QString json, int responseEpoch, QString credentialKey, QString provider) {
    const auto target = provider.isEmpty() ? this->provider : provider;
    if (remote) {
        remote->call("host.acceptCookies", {{"json", json},
                                            {"epoch", responseEpoch},
                                            {"credentialKey", credentialKey},
                                            {"provider", target}});
        return;
    }
    if (responseEpoch != epoch || stopped) {
        return;
    }
    Q_UNUSED(credentialKey)
    bool changed = false;
    auto cookies = AccountService::cookiesFor(credentials, target);
    for (auto line : QJsonDocument::fromJson(json.toUtf8()).array()) {
        for (auto cookie : QNetworkCookie::parseCookies(line.toString().toUtf8())) {
            const auto name = QString::fromUtf8(cookie.name());
            const auto value = QString::fromUtf8(cookie.value());
            changed |= cookies[name].toString() != value;
            cookies[name] = value;
        }
    }
    if (changed) {
        AccountService::setCookiesFor(credentials, target, cookies);
    }
    // 登录/刷新后的 cookie 或 secret 更新才落盘；guest cookie 不污染账号存储。
    if (changed && AccountService::authMatches(target, cookies, AccountService::secretsFor(credentials, target), variantFor(target))) {
        saveCredential();
    }
}
void Host::schedule(int ms, std::function<void()> callback) {
    QTimer::singleShot(qMax(0, ms), this, [this, callback = std::move(callback)] {
        if (!stopped) {
            callback();
        }
    });
}
bool Host::authenticated() const {
    return hasCredential(provider);
}
bool Host::hasCredential(QString value) const {
#ifdef RHINE_MUSICKIT
    return !offline && value == "apple" && preference("apple-connected") == "on" && AppleMusic::authorized();
#endif
    if (remote) {
        return remote->snapshot()["credentials"].toObject()[value].toBool();
    }
    if (!ProviderRegistry::instance().contains(value)) {
        return false;
    }
    return AccountService::authMatches(value, AccountService::cookiesFor(credentials, value), AccountService::secretsFor(credentials, value), variantFor(value));
}
/**
 * 登录成功、重置登录或切换账号后作废所有旧代数请求；
 * GUI 与服务必须同步递增，否则后续 Cookie 会被服务端当作过期响应丢弃。
 */
void Host::bumpEpoch() {
    if (remote) {
        remote->call("host.bumpEpoch");
    }
    ++epoch;
#if defined(Q_OS_MACOS) || defined(Q_OS_IOS) || defined(Q_OS_WIN)
    cancelAppleTransition();
#endif
}
QJsonObject Host::cookieSlice(const QString &value) const {
    return credentialCookies(credentials, value, variantFor(value));
}
QString Host::variantFor(const QString &value) const {
    if (value == provider) {
        return providerVariant;
    }
    const auto variants = ProviderRegistry::instance().variants(value);
    const auto preferenceKey = ProviderRegistry::instance().variantPreference(value);
    if (!preferenceKey.isEmpty()) {
        const auto saved = preference(preferenceKey);
        for (const auto &variant : variants) {
            if (variant.toObject()["id"].toString() == saved) {
                return saved;
            }
        }
    }
    return variants.isEmpty() ? QString() : variants.first().toObject()["id"].toString("standard");
}
/**
 * 切换音乐来源，保持各来源的凭据与缓存隔离。
 */
void Host::setProvider(QString value) {
    if (!ProviderRegistry::instance().contains(value)) {
        return;
    }
    if (remote) {
        remote->call("host.setProvider", {{"provider", value}});
    }
    if (provider == value) {
        return;
    }
    provider = value;
#if defined(Q_OS_MACOS) || defined(Q_OS_IOS) || defined(Q_OS_WIN)
    cancelAppleTransition();
#endif
    const auto variants = ProviderRegistry::instance().variants(provider);
    if (!variants.isEmpty()) {
        const auto preferenceKey = ProviderRegistry::instance().variantPreference(provider);
        const auto saved = preferenceKey.isEmpty() ? QString() : preference(preferenceKey);
        bool valid = false;
        for (const auto &item : variants) {
            if (item.toObject()["id"].toString() == saved) {
                valid = true;
                break;
            }
        }
        providerVariant = valid ? saved : variants.first().toObject()["id"].toString("standard");
    }
    ++epoch;
    ++metadataRevision;
    cache.clear();
    images.clear();
    thumbnailImages.clear();
    coverFlights.clear();
}
/**
 * 切换插件变体；具体变体语义由插件 manifest/凭据槽决定，core 只负责隔离请求代数。
 */
void Host::setProviderVariant(QString variant) {
    const auto variants = ProviderRegistry::instance().variants(provider);
    if (!variants.isEmpty()) {
        bool valid = false;
        for (const auto &value : variants) {
            if (value.toObject()["id"].toString() == variant) {
                valid = true;
                break;
            }
        }
        if (!valid) {
            return;
        }
    }
    if (variant == providerVariant) {
        return;
    }
    if (remote) {
        remote->call("host.setProviderVariant", {{"variant", variant}});
    }
    providerVariant = variant;
#if defined(Q_OS_MACOS) || defined(Q_OS_IOS) || defined(Q_OS_WIN)
    cancelAppleTransition();
#endif
    const auto preference = ProviderRegistry::instance().variantPreference(provider);
    if (!preference.isEmpty()) {
        setPreference(preference, variant);
    }
    ++epoch;
    ++metadataRevision;
    cache.clear();
    images.clear();
    thumbnailImages.clear();
    coverFlights.clear();
    m_musicProviders->restartOnNextRequest();
}
// 保留现有 UI 和 IPC 入口，安装状态和异步生命周期均由来源服务持有。
QJsonArray Host::pluginManagerState() const {
    return m_musicProviders->installation().pluginManagerState();
}

QJsonObject Host::pluginDetail(QString id) const {
    return m_musicProviders->installation().pluginDetail(id);
}

QJsonObject Host::pluginMarketplaceState() const {
    return m_musicProviders->installation().pluginMarketplaceState();
}

void Host::checkPluginUpdates() {
    m_musicProviders->installation().checkPluginUpdates();
}

void Host::refreshPluginMarketplace() {
    m_musicProviders->installation().refreshPluginMarketplace();
}

QString Host::installMarketplacePlugin(QString id) {
    return m_musicProviders->installation().installMarketplacePlugin(id);
}

bool Host::pluginEnabled(QString id) const {
    return m_musicProviders->catalog().pluginEnabled(id);
}

bool Host::pluginSupportsLogin(const QString &id) const {
#ifdef RHINE_MUSICKIT
    return id == "apple";
#endif
    return m_musicProviders->catalog().pluginSupportsLogin(id);
}

bool Host::pluginUpdateAvailable(QString id) const {
    return m_musicProviders->installation().pluginUpdateAvailable(id);
}

QString Host::setPluginEnabled(QString id, bool enabled) {
    return m_musicProviders->installation().setPluginEnabled(id, enabled);
}

QString Host::rollbackPlugin(QString id) {
    return m_musicProviders->installation().rollbackPlugin(id);
}

QString Host::uninstallPlugin(QString id) {
    return m_musicProviders->installation().uninstallPlugin(id);
}

QString Host::importPluginPackage(const QUrl &url) {
    return m_musicProviders->installation().importPluginPackage(url);
}

void Host::confirmPluginInstall() {
    m_musicProviders->installation().confirmPluginInstall();
}

void Host::cancelPluginInstall() {
    m_musicProviders->installation().cancelPluginInstall();
}

bool Host::pluginInstallPending() const {
    return m_musicProviders->installation().pluginInstallPending();
}

QJsonObject Host::pluginCatalog() const {
    return m_musicProviders->catalog().pluginCatalog();
}

void Host::markPluginRuntimeFailure(const QString &id, const QString &reason) {
    const auto message = m_musicProviders->catalog().markPluginRuntimeFailure(id, reason);
    if (!message.isEmpty()) {
        emit pluginRuntimeFailed(id, message);
        emit invalidated();
    }
}

void Host::reloadPlugins() {
    m_musicProviders->reload();
    if (!remote) {
        m_musicProviders->restartOnNextRequest();
    }
    const auto variants = ProviderRegistry::instance().variants(provider);
    if (!variants.isEmpty()) {
        bool validVariant = false;
        for (const auto &value : variants) {
            if (value.toObject()["id"].toString() == providerVariant) {
                validVariant = true;
                break;
            }
        }
        if (!validVariant) {
            const auto preferenceKey = ProviderRegistry::instance().variantPreference(provider);
            const auto saved = preferenceKey.isEmpty() ? QString() : preference(preferenceKey);
            bool selectedSaved = false;
            for (const auto &value : variants) {
                if (value.toObject()["id"].toString() == saved) {
                    providerVariant = saved;
                    selectedSaved = true;
                    break;
                }
            }
            if (!selectedSaved) {
                providerVariant = variants.first().toObject()["id"].toString("standard");
            }
        }
    }
    // 插件版本变化后旧元数据、封面和限流状态不再代表当前实现。
    const auto generationState = coverCacheGenerationState(this);
    {
        std::lock_guard<std::mutex> lock(generationState->mutex);
        ++imageCacheGeneration;
        generationState->generation = imageCacheGeneration;
    }
    cache.clear();
    images.clear();
    thumbnailImages.clear();
    coverFlights.clear();
    blockedUntil.clear();
    ++metadataRevision;
    emit pluginsReloaded();
    emit invalidated();
}
QString Host::saveCredential() {
#ifdef RHINE_MUSICKIT
    if (!AppleMusic::authorized()) {
        return QStringLiteral("Apple Music 尚未授权");
    }
    setPreference("apple-connected", "on");
    return {};
#endif
    if (remote) {
        return remote->call("host.saveCredential")["value"].toString();
    }
    if (offline || !persistPlatformCredentials) {
        return {};
    }
    return platformSaveCredential(QJsonDocument(storageCredential(credentials)).toJson(QJsonDocument::Compact));
}
/**
 * 作废当前来源的请求并清理凭据，另一来源的账号保持独立。
 */
void Host::logout() {
    if (remote) {
        remote->call("host.logout");
        ++epoch;
        cache.clear();
        images.clear();
        thumbnailImages.clear();
        coverFlights.clear();
        return;
    }
    mediaControl("stop");
#ifdef RHINE_MUSICKIT
    appleResponses.clear();
    if (m_cacheManager) {
        m_cacheManager->clear("metadata", [](QJsonObject) {});
        m_cacheManager->clear("lyrics", [](QJsonObject) {});
    }
    AppleMusic::reset();
    setPreference("apple-connected", "");
#endif
    AccountService::logout(credentials, provider, providerVariant);
    ++epoch;
    // 结束进程同时关闭插件的长连接；其他来源的持久凭据仍保留。
    m_musicProviders->restartOnNextRequest();
    cache.clear();
    images.clear();
    thumbnailImages.clear();
    coverFlights.clear();
    if (PlatformFeatures::ExternalPlugins && !offline && persistPlatformCredentials) {
        if (AccountService::hasStoredCredentials(credentials)) {
            saveCredential();
        } else {
            platformDeleteCredential();
        }
    }
}
void Host::loadArchiveSpineColor(const QString &url, std::function<void(QColor)> callback) {
    loadCover(url, [this, callback = std::move(callback)](const QString &key) {
        callback(QColor(image(key).text(coverPaletteKey)));
    }, CoverThumbnailDimension);
}

bool Host::canLoadLocalCover() const {
    return provider == "local" || offline ||
           (remote && remote->snapshot()["current"].toObject()["provider"] == "local");
}

/** 只查封面缓存。命中时返回色号，未命中时由资料库决定何时调度网络。 */
void Host::lookupArchiveSpineColor(const QString &url, std::function<void(QColor)> callback) {
    const QUrl local(url);
    QString cacheKey;
    if (local.isLocalFile()) {
        if (canLoadLocalCover()) {
            cacheKey = localCoverFingerprint(url, local.toLocalFile());
        }
    } else {
        auto normalized = url;
        const QUrl remoteUrl(normalized.replace("http://", "https://"));
        if (coverUrlAllowed(remoteUrl)) {
            cacheKey = coverRequestUrl(remoteUrl, CoverThumbnailDimension).toString();
        }
    }
    if (cacheKey.isEmpty()) {
        callback({});
        return;
    }
    if (const auto image = thumbnailImages.object(thumbnailImageKey(cacheKey, CoverThumbnailDimension))) {
        const QColor color(image->text(coverPaletteKey));
        if (color.isValid()) {
            callback(color);
            return;
        }
    }
    const auto path = coverCachePath(cacheKey, true, CoverThumbnailDimension);
    const auto generation = imageCacheGeneration;
    const auto requestEpoch = epoch;
    const auto state = coverCacheGenerationState(this);
    auto watcher = new QFutureWatcher<QColor>(this);
    connect(watcher, &QFutureWatcher<QColor>::finished, this,
            [this, watcher, generation, requestEpoch, callback = std::move(callback)] {
                const auto color = watcher->result();
                watcher->deleteLater();
                if (!stopped && epoch == requestEpoch && imageCacheGeneration == generation) {
                    callback(color);
                }
            });
    watcher->setFuture(QtConcurrent::run([path, state, generation] {
        return Rhine::runPoolTaskValue("host-spine-color", [&] {
            return readCachedSpineColor(path, state, generation);
        }, QColor());
    }));
}

void Host::loadCover(QString input, TextReply callback, int maximumDimension, bool allowPlaybackOnly) {
#ifdef USE_MUSICKIT_MOCK
    if (input == "mock://cover/blue" || input == "mock://cover/orange") {
        QImage cover(256, 256, QImage::Format_RGB32);
        cover.fill(input.endsWith("blue") ? 0xff295ca6 : 0xffed7738);
        images.insert(input, new QImage(cover), int(cover.sizeInBytes()));
        callback(input);
        return;
    }
#endif
    const bool thumbnail = maximumDimension <= CoverThumbnailDimension;
    const auto dimension = std::clamp(maximumDimension, CoverThumbnailDimension, 1024);
    // 后台默认只保留封面地址；系统媒体控件需要封面文件时显式放行解码。
    if (playbackOnly && !allowPlaybackOnly) {
        schedule(0, [input, callback] { callback(input); });
        return;
    }
    const QUrl local(input);
    if (local.isLocalFile()) {
        if (!canLoadLocalCover()) {
            callback({});
            return;
        }
        const auto path = local.toLocalFile();
        const auto fingerprint = thumbnail ? localCoverFingerprint(input, path) : QString();
        const auto key = thumbnail ? thumbnailImageKey(fingerprint, dimension) : input;
        auto &memoryCache = thumbnail ? thumbnailImages : images;
        if (memoryCache.contains(key)) {
            callback(key);
            return;
        }
        const auto generation = epoch;
        const auto imageGeneration = imageCacheGeneration;
        const auto generationState = coverCacheGenerationState(this);
        const auto cachePath = thumbnail ? coverCachePath(fingerprint, thumbnail, dimension) : QString();
        auto watcher = new QFutureWatcher<QImage>(this);
        connect(watcher, &QFutureWatcher<QImage>::finished, this,
                [this, watcher, generation, imageGeneration, key, thumbnail, callback] {
                    const auto image = watcher->result();
                    watcher->deleteLater();
                    if (generation == epoch && !stopped) {
                        if (imageGeneration != imageCacheGeneration) {
                            callback({});
                            return;
                        }
                        if (!image.isNull()) {
                            auto &target = thumbnail ? thumbnailImages : images;
                            target.insert(key, new QImage(image), qMax(1, int(image.sizeInBytes() / 1024)));
                        }
                        callback(image.isNull() ? QString() : key);
                    }
                });
        watcher->setFuture(QtConcurrent::run([path, dimension, cachePath, generationState, imageGeneration] {
            return Rhine::runPoolTaskValue("host-cover-local-read", [&] {
                if (!cachePath.isEmpty()) {
                    auto cached = readCoverCache(cachePath, dimension, true, generationState, imageGeneration);
                    if (!cached.isNull()) {
                        touchCoverCache(cachePath);
                        return cached;
                    }
                }
                QImageReader reader(path);
                const auto size = reader.size();
                if (!size.isValid() || size.width() > 8192 || size.height() > 8192) {
                    return QImage();
                }
                if (size.width() > dimension || size.height() > dimension) {
                    reader.setScaledSize(size.scaled(dimension, dimension, Qt::KeepAspectRatio));
                }
                auto image = reader.read();
                if (!cachePath.isEmpty() && !image.isNull()) {
                    attachSpineColor(image);
                    storeCoverCache(cachePath, image, CoverThumbnailCacheBudgetBytes, generationState,
                                    imageGeneration);
                }
                return image;
            }, QImage());
        }));
        return;
    }
    QUrl url(input.replace("http://", "https://"));
    if (!coverUrlAllowed(url)) {
        callback({});
        return;
    }
    // 解码尺寸保持调用方要求；网易云网络请求统一使用 512/1024 两档缩略图。
    const auto requestUrl = coverRequestUrl(url, dimension);
    const auto urlKey = requestUrl.toString();
    const auto key = thumbnail ? thumbnailImageKey(urlKey, dimension) : urlKey;
    auto &memoryCache = thumbnail ? thumbnailImages : images;
    if (memoryCache.contains(key)) {
        callback(key);
        return;
    }
    const auto imageEpoch = epoch;
    const auto imageGeneration = imageCacheGeneration;
    const auto generationState = coverCacheGenerationState(this);
    // epoch 也进入 flight 键，账号切换后不能复用上一账号仍在进行的封面请求。
    const auto flightKey = QString::number(imageGeneration) + ':' + QString::number(imageEpoch) + ':' + key;
    if (coverFlights.contains(flightKey)) {
        coverFlights[flightKey].append({callback, epoch});
        return;
    }
    coverFlights[flightKey] = {{callback, epoch}};
    const auto cachePath = coverCachePath(urlKey, thumbnail, dimension);
    const auto failFlight = [this, flightKey] {
        const auto waiters = coverFlights.take(flightKey);
        for (const auto &waiter : waiters) {
            if (waiter.epoch == epoch) {
                waiter.callback({});
            }
        }
    };
    const auto completeFlight = [this, key, cachePath, flightKey, imageEpoch, imageGeneration,
                                 generationState, thumbnail](QImage image, bool storeOnDisk = false) {
        const auto waiters = coverFlights.take(flightKey);
        // 账号切换后旧响应既不能进入内存缓存，也不能通知当前账号的 waiter。
        if (stopped || imageEpoch != epoch || imageGeneration != imageCacheGeneration || image.isNull()) {
            for (const auto &waiter : waiters) {
                if (waiter.epoch == epoch) {
                    waiter.callback({});
                }
            }
            return;
        }
        auto &target = thumbnail ? thumbnailImages : images;
        target.insert(key, new QImage(image), qMax(1, int(image.sizeInBytes() / 1024)));
        if (storeOnDisk && !cachePath.isEmpty()) {
            const auto budget = thumbnail ? CoverThumbnailCacheBudgetBytes : CoverCacheBudgetBytes;
            (void)QtConcurrent::run([cachePath, image, budget, generationState, imageGeneration] {
                (void)Rhine::runPoolTask("host-cover-cache-store", [&] {
                    storeCoverCache(cachePath, image, budget, generationState, imageGeneration);
                });
            });
        }
        for (const auto &waiter : waiters) {
            if (waiter.epoch == epoch) {
                waiter.callback(key);
            }
        }
    };
    const auto requestNetwork = [this, requestUrl, dimension, thumbnail, failFlight, completeFlight] {
        if (offline) {
            failFlight();
            return;
        }
        QNetworkRequest request(requestUrl);
        request.setTransferTimeout(20000);
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                             QNetworkRequest::NoLessSafeRedirectPolicy);
        auto reply = network.get(request);
        connect(reply, &QNetworkReply::downloadProgress, reply, [reply](qint64 size, qint64) {
            if (size >= CoverCacheEntryLimitBytes) {
                reply->abort();
            }
        });
        connect(reply, &QNetworkReply::finished, this,
                [this, reply, dimension, thumbnail, failFlight, completeFlight]() {
                    const auto bytes = reply->readAll();
                    const bool valid =
                        reply->error() == QNetworkReply::NoError &&
                        reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200 &&
                        bytes.size() < CoverCacheEntryLimitBytes;
                    reply->deleteLater();
                    if (!valid) {
                        failFlight();
                        return;
                    }
                    // 解码在工作线程执行，结果和持久化仍由 Host 生命周期内完成。
                    auto watcher = new QFutureWatcher<QImage>(this);
                    connect(watcher, &QFutureWatcher<QImage>::finished, this,
                            [watcher, completeFlight] {
                                const auto image = watcher->result();
                                watcher->deleteLater();
                                completeFlight(image, true);
                            });
                    watcher->setFuture(QtConcurrent::run([bytes, dimension, thumbnail] {
                        return Rhine::runPoolTaskValue("host-cover-network-decode", [&] {
                            auto image = decodeCover(bytes, dimension);
                            if (thumbnail) {
                                attachSpineColor(image);
                            }
                            return image;
                        }, QImage());
                    }));
                });
    };
    if (!cachePath.isEmpty()) {
        auto watcher = new QFutureWatcher<QImage>(this);
        connect(watcher, &QFutureWatcher<QImage>::finished, this,
                [this, watcher, imageEpoch, imageGeneration, failFlight, completeFlight,
                 requestNetwork] {
                    const auto image = watcher->result();
                    watcher->deleteLater();
                    if (stopped || imageEpoch != epoch || imageGeneration != imageCacheGeneration) {
                        failFlight();
                        return;
                    }
                    if (image.isNull()) {
                        requestNetwork();
                        return;
                    }
                    completeFlight(image);
                });
        watcher->setFuture(QtConcurrent::run([cachePath, dimension, thumbnail, generationState,
                                              imageGeneration] {
            return Rhine::runPoolTaskValue("host-cover-cache-read", [&] {
                cleanupLegacyCoverCaches();
                auto image = readCoverCache(cachePath, dimension, thumbnail, generationState, imageGeneration);
                if (!image.isNull()) {
                    touchCoverCache(cachePath);
                }
                return image;
            }, QImage());
        }));
        return;
    }
    requestNetwork();
}
QString Host::qrImage(QString data) {
    if (data.size() > 8 * 1024 * 1024 ||
        !QRegularExpression("^data:image/(png|jpeg|gif|webp);base64,").match(data).hasMatch()) {
        return {};
    }
    const auto bytes = QByteArray::fromBase64(data.mid(data.indexOf(',') + 1).toLatin1());
    auto value = QImage::fromData(bytes);
    if (value.isNull() || value.width() > 4096 || value.height() > 4096) {
        return {};
    }
    const auto key = "login-qr:" + hash(bytes);
    images.insert(key, new QImage(value), int(value.sizeInBytes() / 1024));
    return key;
}
QString Host::qr(QString text) {
    auto name = "qr:" + hash(text.toUtf8());
    images.insert(name, new QImage(platformQR(text)), 1024);
    return name;
}
QImage Host::image(const QString &key) const {
    if (key == ":/hud/quality-disc.png") {
        static const QImage disc(QStringLiteral(":/hud/quality-disc.png"));
        return disc;
    }
    // 质量徽章由插件 manifest quality.badges 指向插件内相对资产；core 不写平台文件名。
    static const QRegularExpression qualityKey("^quality:([a-z0-9-]{1,40}):([A-Za-z0-9_-]{1,40})$");
    const auto match = key.startsWith(QLatin1String("quality:")) ? qualityKey.match(key)
                                                                 : QRegularExpressionMatch{};
    if (match.hasMatch()) {
        static QCache<QString, QImage> badges(32);
        if (auto cached = badges.object(key)) {
            return *cached;
        }
        const auto provider = match.captured(1);
        const auto badge = match.captured(2);
        const auto image = m_musicProviders->qualityBadge(provider, badge);
        badges.insert(key, new QImage(image), 32);
        return image;
    }
    auto p = key.startsWith(QLatin1String("cover-thumb:")) ? thumbnailImages.object(key) : images.object(key);
    return p ? *p : QImage();
}
void Host::trimMemory(const QStringList &retainedImages) {
    QHash<QString, QImage> retained;
    for (const auto &key : retainedImages) {
        const auto pixels = image(key);
        if (!pixels.isNull()) {
            retained.insert(key, pixels);
        }
    }
    // 请求结果仍可从磁盘按需读取；保留当前 HUD 图片，避免恢复后二维码或封面空白。
#ifdef RHINE_MUSICKIT
    appleResponses.trimMemory();
#endif
    cache.clear();
    images.clear();
    thumbnailImages.clear();
    int retainedCost = 0;
    int thumbnailCost = 0;
    for (auto it = retained.cbegin(); it != retained.cend(); ++it) {
        const auto cost = qMax(1, int(it->sizeInBytes() / 1024));
        if (it.key().startsWith(QLatin1String("cover-thumb:"))) {
            thumbnailCost += cost;
        } else {
            retainedCost += cost;
        }
    }
    // 渲染预算
    images.setMaxCost(qMax(4 * 1024, retainedCost));
    thumbnailImages.setMaxCost(qMax(2 * 1024, thumbnailCost));
    for (auto it = retained.begin(); it != retained.end(); ++it) {
        auto &target = it.key().startsWith(QLatin1String("cover-thumb:")) ? thumbnailImages : images;
        target.insert(it.key(), new QImage(it.value()), qMax(1, int(it->sizeInBytes() / 1024)));
    }
}
void Host::fixtureImage(const QString &key, const QImage &image) {
    // 仅离线窗口验收可注入本地封面，不读取账号或访问封面服务器。
    if (offline && !image.isNull()) {
        auto &target = key.startsWith(QLatin1String("cover-thumb:")) ? thumbnailImages : images;
        target.insert(key, new QImage(image), int(image.sizeInBytes() / 1024));
    }
}
void Host::playOfficial(QString id, TextReply callback) {
    if (!PlatformFeatures::OfficialPlayback) {
        callback(QStringLiteral("当前平台仅支持面板内播放"));
        return;
    }
    if (!QRegularExpression("^[0-9]{1,20}$").match(id).hasMatch()) {
        callback("请先选择一首歌曲");
        return;
    }
    if (offline) {
        callback("OFFLINE_PLAY:" + id);
        return;
    }
    const auto config = ProviderRegistry::instance().externalPlayback(provider);
    if (config["type"].toString() != "url-scheme" || config["scheme"].toString().isEmpty()) {
        callback(QStringLiteral("当前来源不支持官方客户端"));
        return;
    }
    QPointer<Host> guarded(this);
    platformPlay(id, config, activates(), [guarded, callback](QString message) mutable {
        if (guarded && !guarded->stopped) {
            callback(message);
        }
    });
}
void Host::ensureAudioPlayer() {
    if (audio) {
        return;
    }
    audio = std::make_unique<AudioPlayer>([this] { emit mediaChanged(); });
    audio->setAudioCache(m_audioCacheStore, m_audioCacheProxy.get());
#if RHINE_DSP
    // 播放服务是偏好的实际写入端，合并一次预设或一串滑动产生的多次写入。
    auto *updateDsp = new QTimer(this);
    updateDsp->setSingleShot(true);
    connect(this, &Host::preferenceChanged, updateDsp, [updateDsp](const QString &key) {
        if (key.startsWith("dsp-") && key != "dsp-fade" && key != "dsp-last-eq") {
            updateDsp->start(80);
        }
    });
    connect(updateDsp, &QTimer::timeout, this, [this] {
        if (audio) {
            audio->refreshDsp();
        }
    });
#endif
    audio->diagnosticEvent = [this](const QString &event, const QJsonObject &values) {
        recordPlaybackDiagnostic(event, values);
    };
    if constexpr (!PlatformFeatures::NativeAppleAudio) {
        audio->setOutputPolicy(preference("audio-output-policy") == "source"
                                   ? AudioOutputFormat::Policy::Source
                                   : AudioOutputFormat::Policy::System);
    }
    audio->enableDiagnostics(audioDiagnosticsEnabled);
    audio->spectrumChanged = [this](QJsonArray levels) { emit audioSpectrumChanged(levels); };
    audio->enableSpectrum(audioSpectrumEnabled);
}

bool Host::mediaLoad(QString url, bool alternative, double position, bool paused) {
    return mediaLoadWithCache(std::move(url), alternative, position, paused, {});
}

#if RHINE_REHEARSAL
// 仅已验证的临时混音可按本地文件打开。原来源、账号和音频缓存保持不变。
bool Host::loadContinuousMix(const QString &path, const QString &preset, double position, bool paused,
                             double pendingFraction) {
    const auto file = RehearsalFiles::continuousFile(path, preset);
    if (remote || file.isEmpty()) {
        return false;
    }
    if (pendingFraction >= 0.) {
        // 原曲未提供时长时，先从已完成的整曲清单换算时间，再启动解码器。
        const auto manifest = RehearsalFiles::manifestPath(QFileInfo(file).dir().filePath("manifest.json"));
        // The manifest includes activity for the entire song. Use the same bounded reader as the queue.
        if (manifest.isEmpty()) {
            return false;
        }
        const auto duration = RehearsalFiles::readObject(manifest)["durationMs"].toDouble();
        if (duration <= 0.) {
            return false;
        }
        position = duration * pendingFraction;
    }
    ensureAudioPlayer();
    return audio->load(QUrl::fromLocalFile(file).toString(), offline, false, "local", position, paused);
}
#endif

bool Host::mediaLoadWithCache(QString url, bool alternative, double position, bool paused,
                              AudioPlayer::CacheOptions cacheOptions, double initialFraction) {
#ifdef RHINE_MUSICKIT
    return false;
#endif
    if (remote) {
        lastMediaLoad = MediaLoadFailure::None;
        return remote
            ->call("host.mediaLoad", {{"url", url},
                                      {"alternative", alternative},
                                      {"position", position},
                                      {"paused", paused}})["value"]
            .toBool();
    }
    ensureAudioPlayer();
#if RHINE_SENTRY
    auto *trace = RhineSentry::beginPlaybackPreparation();
    const bool prepared =
        audio->load(url, offline, alternative, provider, position, paused, std::move(cacheOptions), initialFraction);
    lastMediaLoad = prepared ? MediaLoadFailure::None : audio->lastLoadFailure();
    RhineSentry::finishPlaybackPreparation(trace, prepared);
    return prepared;
#else
    const bool prepared =
        audio->load(url, offline, alternative, provider, position, paused, std::move(cacheOptions), initialFraction);
    lastMediaLoad = prepared ? MediaLoadFailure::None : audio->lastLoadFailure();
    return prepared;
#endif
}
bool Host::isStreamingAudioCacheActive() const {
    return audio && audio->isStreamingCacheActive();
}

#if defined(Q_OS_MACOS) || defined(Q_OS_IOS) || defined(Q_OS_WIN)
void Host::setAppleTransitionPreparation(AppleTransitionPreparation preparation) {
    if (appleTransitionPreparation == preparation) {
        return;
    }
    appleTransitionPreparation = preparation;
    if (audioDiagnosticsEnabled) {
        recordPlaybackDiagnostic("transition-prepare", playbackSnapshot());
    }
}

bool Host::prepareAppleTransition(const QUrl &next, bool alternative,
                                  AudioPlayer::CacheOptions nextCacheOptions) {
    if (!audio ||
        !audio->prepareAppleTransition(next, offline, alternative, provider, std::move(nextCacheOptions))) {
        setAppleTransitionPreparation(AppleTransitionPreparation::PlaybackUnavailable);
        return false;
    }
    setAppleTransitionPreparation(AppleTransitionPreparation::Accepted);
    audio->appleTransitionCommitted = [this] { emit appleTransitionCommitted(); };
    return true;
}

void Host::cancelAppleTransition() {
    if (audio) {
        audio->cancelAppleTransition();
    }
    setAppleTransitionPreparation(AppleTransitionPreparation::WaitingForPlayback);
}
#endif

void Host::mediaControl(QString action, double value) {
#ifdef RHINE_MUSICKIT
    if (!offline) {
        AppleMusic::control(action, value);
        emit mediaChanged();
    }
    return;
#endif
    if (remote) {
        remote->call("host.mediaControl", {{"action", action}, {"value", value}});
        return;
    }
    if (action == "volume" && !PlatformFeatures::ApplicationVolume) {
        value = 1.0;
    }
    if (action == "spectrum") {
        audioSpectrumEnabled = value > 0;
        if (audio) {
            audio->enableSpectrum(audioSpectrumEnabled);
        }
        return;
    }
    if (!audio && action == "volume") {
        ensureAudioPlayer();
    }
    if (audio) {
        audio->control(action, value);
    }
    emit mediaChanged();
}
void Host::mediaMetadata(QString title, QString artist, QString album, const QString &coverUrl) {
#if defined(Q_OS_IOS) && defined(RHINE_MUSICKIT) && !defined(USE_MUSICKIT_MOCK)
    // ApplicationMusicPlayer 自行维护锁屏信息，平台没有文件消费者。缓存命中时
    // refreshMediaCover 会在调用栈内完成 PNG 编码和落盘，整个分支都无需执行。
    Q_UNUSED(title);
    Q_UNUSED(artist);
    Q_UNUSED(album);
    Q_UNUSED(coverUrl);
#else
    mediaTitle = title.left(256);
    mediaArtist = artist.left(256);
    mediaAlbum = album.left(256);
    if (coverUrl != mediaCoverUrl) {
        mediaCoverUrl = coverUrl;
        refreshMediaCover();
    }
    lastMediaUpdate = 0;
#endif
}

/** 把当前曲目的封面取到本地（系统媒体控件的 artwork 需要真实文件/位图，不能是远端地址）。
 *  复用 loadCover 的下载与去重，把回调拿到的键反查回 QImage 缓存再落盘。 */
void Host::refreshMediaCover() {
    mediaCoverPath.clear();
    if (mediaCoverUrl.isEmpty()) {
        lastMediaUpdate = 0;
        return;
    }
    loadCover(
        mediaCoverUrl,
        [this, coverUrl = mediaCoverUrl](QString key) {
            if (coverUrl != mediaCoverUrl) {
                return;
            }
            const QImage *image = key.isEmpty() ? nullptr : images.object(key);
            if (!image || image->isNull()) {
                return;
            }
            const auto path = AppStorage::cacheDirectory() + "/media-cover.png";
            QSaveFile file(path);
            if (file.open(QIODevice::WriteOnly) && image->save(&file, "PNG") && file.commit()) {
                mediaCoverPath = path;
                // 下一秒的常规上报会把封面带给平台媒体控件。
                lastMediaUpdate = 0;
            }
        },
        512, true);
}
bool Host::isMusicPlaybackRequested() const {
    if (remote) {
        const auto &snapshot = remote->snapshot();
        const auto state = snapshot.value("state").toObject();
        const bool preparing = snapshot.value("preparingPlayback").toBool(snapshot.value("loading").toBool());
        return preparing || state.value("playing").toBool() || state.value("requested").toBool();
    }
#ifdef RHINE_MUSICKIT
    return !offline && AppleMusic::state().value("requested").toBool();
#else
    return audio && audio->isPlaybackRequested();
#endif
}

void Host::setMediaMode(const QString &value) {
    mediaMode = value;
}

void Host::setMediaStatus(const QString &value) {
    mediaStatus = value;
}

/** 平台媒体快照：音频状态 + 播放服务维护的模式/状态，界面与播放器拿到的是原始状态。 */
QVariantMap Host::platformMediaReport() const {
#ifdef RHINE_MUSICKIT
    auto report = offline ? QVariantMap() : AppleMusic::state();
#else
    auto report = audio ? audio->state() : QVariantMap();
#endif
    if (!mediaMode.isEmpty()) {
        report.insert(QStringLiteral("mode"), mediaMode);
    }
    if (!mediaStatus.isEmpty()) {
        report.insert(QStringLiteral("status"), mediaStatus);
    }
    return report;
}

void Host::pushMediaState() {
#if !defined(Q_OS_IOS) || !defined(RHINE_MUSICKIT) || defined(USE_MUSICKIT_MOCK)
    if (remote || offline) {
        return;
    }
    lastMediaUpdate = QDateTime::currentMSecsSinceEpoch();
    platformMediaInfo(mediaTitle, mediaArtist, mediaAlbum, platformMediaReport(), mediaCoverPath);
#endif
}

QVariantMap Host::mediaState() const {
    if (remote) {
        return remote->snapshot()["state"].toObject().toVariantMap();
    }
#ifdef RHINE_MUSICKIT
    auto state = offline ? QVariantMap() : AppleMusic::state();
#else
    auto state = audio ? audio->state() : QVariantMap();
#endif
#if !defined(Q_OS_IOS) || !defined(RHINE_MUSICKIT) || defined(USE_MUSICKIT_MOCK)
    auto now = QDateTime::currentMSecsSinceEpoch();
    if (!offline && now - lastMediaUpdate >= 1000) {
        lastMediaUpdate = now;
        platformMediaInfo(mediaTitle, mediaArtist, mediaAlbum, platformMediaReport(), mediaCoverPath);
    }
#endif
    return state;
}
void Host::copy(QString text) {
    QGuiApplication::clipboard()->setText(text);
}
void Host::open(QString url) {
    if (!offline && QUrl(url).scheme() == "https") {
        QDesktopServices::openUrl(QUrl(url));
    }
}
bool Host::systemDark() const {
    return QGuiApplication::styleHints()->colorScheme() == Qt::ColorScheme::Dark;
}
void Host::invalidateMetadata() {
    if (remote) {
        remote->call("host.invalidateMetadata");
        return;
    }
    clearMetadata([](QJsonArray) {});
}

/** 先作废内存请求，再在后台清理旧版磁盘缓存。清理期间暂停磁盘读写。 */
void Host::clearMetadata(StorageCoordinator::Completion done) {
#ifdef RHINE_MUSICKIT
    appleResponses.invalidateCatalog();
#endif
    ++metadataRevision;
    cache.clear();
    if (offline) {
        done({StorageCoordinator::result("metadata", "cleared")});
        return;
    }
    if (m_cacheManager) {
        m_cacheManager->clear("metadata", [this, done](QJsonObject database) {
            clearLegacyMetadata([done, database](QJsonArray results) {
                results.append(database);
                done(results);
            });
        });
        return;
    }
    clearLegacyMetadata(std::move(done));
}

void Host::clearLegacyMetadata(StorageCoordinator::Completion done) {
    const auto fallback = StorageCoordinator::result(
        "legacy-metadata", "failed", QStringLiteral("无法清理旧版元数据缓存"));
    auto *watcher = new QFutureWatcher<QJsonObject>(this);
    connect(watcher, &QFutureWatcher<QJsonObject>::finished, this, [this, watcher, done] {
        const auto result = watcher->result();
        watcher->deleteLater();
        done({result});
    });
    watcher->setFuture(QtConcurrent::run([path = AppStorage::cacheDirectory() + "/metadata", fallback] {
        return Rhine::runPoolTaskValue("host-legacy-metadata-clear", [&] {
            const QFileInfo directory(path);
            if (directory.isSymLink() || (directory.exists() && !directory.isReadable())) {
                return StorageCoordinator::result("legacy-metadata", "failed",
                                                  QStringLiteral("无法读取缓存目录"));
            }
            const QDir metadata(path);
            const QRegularExpression key(QStringLiteral("^[0-9a-f]{64}\\.json$"));
            qint64 releasedBytes = 0;
            int removed = 0;
            int failed = 0;
            for (const auto &entry : metadata.entryInfoList(QDir::Files | QDir::NoSymLinks)) {
                if (!key.match(entry.fileName()).hasMatch()) {
                    continue;
                }
                // Linux 删除目录项后 QFileInfo::size() 可能已变为 0，必须在落盘删除前记录释放量。
                const auto fileBytes = entry.size();
                if (QFile::remove(entry.absoluteFilePath())) {
                    releasedBytes += fileBytes;
                    ++removed;
                } else if (QFileInfo::exists(entry.absoluteFilePath())) {
                    ++failed;
                }
            }
            auto result = StorageCoordinator::result(
                "legacy-metadata", failed ? "failed" : "cleared",
                failed ? QStringLiteral("无法移除 %1 个元数据文件").arg(failed) : QString());
            result["entries"] = removed;
            result["removedFileBytes"] = releasedBytes;
            return result;
        }, fallback);
    }));
}

QJsonObject Host::clearNetworkImages() {
    const auto generationState = coverCacheGenerationState(this);
    std::unique_lock<std::mutex> generationLock(generationState->mutex);
    ++imageCacheGeneration;
    generationState->generation = imageCacheGeneration;
    const auto costBefore = images.totalCost() + thumbnailImages.totalCost();
    int removed = 0;
    for (const auto &key : images.keys()) {
        if (key.startsWith(QLatin1String("https://")) && images.remove(key)) {
            ++removed;
        }
    }
    removed += thumbnailImages.size();
    thumbnailImages.clear();
    qint64 diskBytes = 0;
    const auto coverCache = coverCacheDirectory();
    if (!coverCache.isEmpty()) {
        QLockFile directoryLock(coverCache + ".lock");
        QDir directory(coverCache);
        if (directory.exists() && directoryLock.tryLock(1000)) {
            QDirIterator files(coverCache, QDir::Files | QDir::NoSymLinks, QDirIterator::Subdirectories);
            while (files.hasNext()) {
                files.next();
                diskBytes += files.fileInfo().size();
            }
            directory.removeRecursively();
        }
    }
    auto result = StorageCoordinator::result("network-images", "cleared");
    result["entries"] = removed;
    result["memoryBytes"] = (costBefore - images.totalCost() - thumbnailImages.totalCost()) * 1024LL;
    result["diskBytes"] = diskBytes;
    generationLock.unlock();
    emit coverCacheCleared();
    return result;
}
/** 清除可重建的缓存；登录凭据、账号设置与本地音乐库保持不变。 */
void Host::clearCache() {
#ifdef RHINE_MUSICKIT
    appleResponses.clear();
    if (m_cacheManager) m_cacheManager->clear("lyrics", [](QJsonObject) {});
#endif
    clearNetworkImages();
    if (remote) {
        remote->request("host.clearCache", {}, [](QJsonObject, QString) {});
        return;
    }
    invalidateMetadata();
    // QML 与渲染管线的磁盘缓存由框架按需重建，交给持有渲染生命周期的界面处理。
}
namespace {
// 可读写的偏好键。读取与写入必须共用同一份名单：两份名单一旦分叉，写入会成功但读回
// 为空，界面上的表现就是"设置完立刻跳回原值"。
const QStringList &preferenceKeys() {
    static const QStringList keys{
#if RHINE_SENTRY
        QString::fromLatin1(RhineSentry::ConsentKey),
#endif
        "search-history",
        "play-history",
        "local-cover-cache",
        "theme",
        "motion",
        "startup-animation",
        "initialized",
        "onboarding",
#ifdef RHINE_MUSICKIT
        "apple-connected",
#endif
        "archive-tutorial",
        "detail-autoplay",
        "resume-playback",
        "skip-detail-on-switch",
        "archive-disc-action",
        "archive-disc-double-click-action",
        "archive-enter-action",
        "archive-arrow-keys",
        "archive-track-key-action",
        "archive-wheel-action",
        "archive-drag-action",
        "archive-column-key-action",
        "single-play-mode",
        "disc-rotation",
        "case-appearance",
        "modern-player-bar",
        "scene-enhancement",
        "play-button-style",
        "taskbar-title",
        "song-id",
        "ui-sounds",
        "text-scale",
        "archive-mask-strength",
        "debug-mode",
#if RHINE_DSP
        "tuning-mode",
        "dsp-eq",
        "dsp-profile",
        "dsp-fade",
        "dsp-bypass",
        "dsp-432",
        "dsp-ir",
        "dsp-ir-mix",
        "dsp-convolver",
        "dsp-last-eq",
        "dsp-gain",
        "dsp-low",
        "dsp-mid",
        "dsp-high",
        "dsp-crossfeed",
        "dsp-space",
        "dsp-compressor",
        "dsp-limiter",
#endif
        "audio-exclusive",
        "graphics-backend",
        "mv-auto",
        "mv-opacity",
        "mv-screen",
        "mv-offsets",
        "mv-versions",
        "mv-mode",
        "global-shortcuts",
        "global-shortcuts-enabled",
        "archive-shortcuts",
        // Linux 显卡选择：存的是 /sys/class/drm 里 cardN 的序号（0 基），不是型号。
        // 换卡后序号可能指向另一张卡或不存在，启动时由 initializeLinuxGraphics 校验并回退。
        "gpu-index",
        "vsync",
        "supersample",
        "render-scale",
        "dynamic-resolution",
        "aa-mode",
        "aa-scale",
        "msaa",
        "fsr-quality",
        "fsr-sharpness",
        "fg",
        "close-behavior",
#if RHINE_UPDATER
        "auto-update",
#endif
        "volume",
        "quality",
        "alternate-source",
#if !defined(Q_OS_MACOS) && !defined(Q_OS_IOS)
        "audio-output-policy",
#endif
#if defined(Q_OS_MACOS) || defined(Q_OS_IOS) || defined(Q_OS_WIN)
        "apple-smart-transition",
#endif
        "apple-add-playlist-songs",
        "apple-add-favorite-songs",
        "provider",
        "lyrics-cache",
        "lyrics-script",
        "lyrics-blur",
        "lyrics-font-scale",
        "lyrics-global-offset-ms",
        "lyrics-pronunciation",
        "cantoneseSpelling",
        "cantonese-track-overrides",
        "lyrics-translation",
        "audio-cache-limit-mib",
        "desktop-lyrics",
        "desktop-lyrics-size",
        "desktop-lyrics-translation-size",
        "desktop-lyrics-opacity",
        "desktop-lyrics-line-color",
        "desktop-lyrics-translation-color",
        "desktop-lyrics-line-weight",
        "desktop-lyrics-translation-weight",
        "desktop-lyrics-line-outline",
        "desktop-lyrics-translation-outline",
        "desktop-lyrics-line-outline-color",
        "desktop-lyrics-translation-outline-color",
        "desktop-lyrics-locked",
        "desktop-lyrics-position",
#if defined(Q_OS_MACOS)
        "menu-bar-layout",
        MacMenuBar::EnabledPreference,
        MacMenuBar::ControlsPreference,
        MacMenuBar::IconPreference,
        MacMenuBar::WidthPreference,
        MacMenuBar::TranslationPreference,
#endif
    };
    return keys;
}
}
QString Host::preference(QString key) const {
#if RHINE_SENTRY
    if (key == QLatin1String(RhineSentry::ConsentKey)) {
        return offline ? QString() : RhineSentry::preference();
    }
#endif
    if (remote) {
        if (!remotePreferences.contains(key)) {
            const auto value = remote->call("host.preference", {{"key", key}})["value"].toString();
            if (remote->error().isEmpty()) {
                remotePreferences.insert(key, value);
            }
            return value;
        }
        return remotePreferences.value(key);
    }
    if (offline || !isPreferenceKey(key)) {
        return {};
    }
    return AppStorage::settings().value("panel/" + key).toString();
}

void Host::readPreferenceAsync(const QString &key, TextReply callback) {
    if (!remote || remotePreferences.contains(key)) {
        callback(preference(key));
        return;
    }
    remote->request("host.preference", {{"key", key}},
                    [owner = QPointer(this), key, callback = std::move(callback)](const QJsonObject &result,
                                                                                  const QString &error) {
                        if (!owner) {
                            return;
                        }
                        if (error.isEmpty() && !owner->remotePreferences.contains(key)) {
                            owner->remotePreferences.insert(key, result.value("value").toString());
                        }
                        callback(owner->remotePreferences.value(key));
                    });
}

void Host::setPreference(QString key, QString value) {
#if RHINE_SENTRY
    if (key == QLatin1String(RhineSentry::ConsentKey)) {
        if (offline || !RhineSentry::savePreference(value)) {
            return;
        }
        // 先保存共享开关，后台连接中断也不能让遥测在下次启动时恢复。
        if (remote && value == QLatin1String(RhineSentry::DisabledPreference)) {
            remote->request("host.stopSentry", {}, [](QJsonObject, QString) {});
        }
        emit preferenceChanged(key, value);
        return;
    }
#endif
    if (remote) {
        remote->call("host.setPreference", {{"key", key}, {"value", value}});
        if (!remote->error().isEmpty()) {
            return;
        }
        remotePreferences.remove(key);
        // 后台服务只负责持久化；GUI 进程仍要应用渲染配置的热切换，否则设置页读到了新值，
        // 性能面板与渲染器却还停留在旧状态。
        if (key == QLatin1String("fg")) {
            RhineFg::applyInterpolationPreference(value);
        }
        emit preferenceChanged(key, value);
        return;
    }
    if (key == "audio-output-policy") {
        if (PlatformFeatures::NativeAppleAudio || (value != "system" && value != "source")) {
            return;
        }
        if (audio) {
            audio->setOutputPolicy(value == "source" ? AudioOutputFormat::Policy::Source
                                                     : AudioOutputFormat::Policy::System);
        }
    }
    if (!offline && value.size() < 262144 && isPreferenceKey(key)) {
        AppStorage::settings().setValue("panel/" + key, value);
        // 帧生成开关是唯一"不必重启也能生效"的偏好：呈现层每帧解析 RHINE_FG，
        // 所以这里写完磁盘再同步一次环境变量，设置页点一下就切换插值。
        // 具体转换在 RhineFg::applyInterpolationPreference（有单测）。
        if (key == QLatin1String("fg")) {
            RhineFg::applyInterpolationPreference(value);
        }
        emit preferenceChanged(key, value);
    }
}
QString Host::writeStoragePreference(const QString &key, const QString &value) {
    if (offline) {
        return {};
    }
    if (remote || !isPreferenceKey(key)) {
        return QStringLiteral("当前进程无法写入此存储项");
    }
    auto settings = AppStorage::settings();
    settings.setValue("panel/" + key, value);
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        return QStringLiteral("无法保存存储项 %1").arg(key);
    }
    emit preferenceChanged(key, value);
    return {};
}

void Host::forgetPreference(const QString &key) {
    remotePreferences.remove(key);
}

CacheManager *Host::cacheManager() const {
    return m_cacheManager.get();
}

std::shared_ptr<AudioCacheStore> Host::audioCacheStore() const {
    return m_audioCacheStore;
}

QJsonObject Host::audioCacheList() const {
    if (!m_audioCacheStore) {
        return {{"available", false},
                {"entries", QJsonArray{}},
                {"entryCount", 0},
                {"totalBytes", 0},
                {"limitMiB", double(AudioCacheStore::DefaultLimitMiB)}};
    }
    const auto stats = m_audioCacheStore->stats();
    QJsonArray entries;
    for (const auto &entry : m_audioCacheStore->listEntries()) {
        entries.append(entry.toJson());
    }
    return {
        {"available", stats.available},           {"entries", entries},
        {"entryCount", double(stats.entryCount)}, {"totalBytes", double(stats.totalBytes)},
        {"limitMiB", double(stats.limitMiB)},
    };
}

QJsonObject Host::audioCacheDelete(const QStringList &keys) {
    if (!m_audioCacheStore) {
        return {{"available", false}, {"removedCount", 0}, {"freedBytes", 0}};
    }
    const auto removal = m_audioCacheStore->removeKeys(keys);
    auto result = removal.toJson();
    result.insert(QStringLiteral("available"), m_audioCacheStore->isAvailable());
    result.insert(QStringLiteral("limitMiB"), double(m_audioCacheStore->limitMiB()));
    return result;
}

QJsonObject Host::audioCacheClear() {
    if (!m_audioCacheStore) {
        return {{"available", false}, {"removedCount", 0}, {"freedBytes", 0}};
    }
    const auto removal = m_audioCacheStore->clearAll();
    auto result = removal.toJson();
    result.insert(QStringLiteral("available"), m_audioCacheStore->isAvailable());
    result.insert(QStringLiteral("limitMiB"), double(m_audioCacheStore->limitMiB()));
    return result;
}

QJsonObject Host::audioCacheSetLimit(qint64 limitMiB) {
    const qint64 clamped = limitMiB < 0 ? -1 : std::clamp<qint64>(limitMiB, 0, 1048576);
    setPreference(QStringLiteral("audio-cache-limit-mib"), QString::number(clamped));
    if (!m_audioCacheStore) {
        return {{"available", false}, {"limitMiB", double(clamped)}};
    }
    const auto stats = m_audioCacheStore->setLimitMiB(clamped);
    auto result = stats.toJson();
    result.insert(QStringLiteral("available"), stats.available);
    return result;
}

QString Host::cacheAccountScope(const QString &service) const {
    const auto cookies = cookieSlice(service);
    const auto secrets = AccountService::secretsFor(credentials, service);
    if (cookies.isEmpty() && secrets.isEmpty() && !hasCredential(service)) {
        return QStringLiteral("guest");
    }
    return QStringLiteral("account");
}

QString Host::cacheVariant(const QString &service) const {
    return variantFor(service);
}

QByteArray Host::cacheScopeIdentity(const QString &service) const {
    const QJsonArray state{cookieSlice(service), AccountService::secretsFor(credentials, service)};
    return QCryptographicHash::hash(QJsonDocument(state).toJson(QJsonDocument::Compact),
                                    QCryptographicHash::Sha256);
}

bool Host::isPreferenceKey(const QString &key) {
#if RHINE_DSP
    if (key == "dsp-protect" || DspSettings::parameter(key)) {
        return true;
    }
    if (key.startsWith("dsp-band-")) {
        return std::any_of(DspSettings::frequencies.begin(), DspSettings::frequencies.end(),
                           [&](int hz) { return DspSettings::bandKey(hz) == key; });
    }
#endif
    if (preferenceKeys().contains(key)) {
        return true;
    }
    for (const auto *prefix : {"welcome-name-", "account-id-", "provider-variant-", "provider-option-",
                               "plugin-setting-"}) {
        const QString head = QString::fromLatin1(prefix);
        if (!key.startsWith(head)) {
            continue;
        }
        const auto suffix = key.mid(head.size());
        for (const auto &id : ProviderRegistry::instance().ids()) {
            if (suffix == id || suffix.startsWith(id + "-")) {
                return true;
            }
        }
    }
    return false;
}
bool Host::activates() const {
    return offline ? false : platformActivates();
}
void Host::setActivates(bool value) {
    if (!offline) {
        platformSetActivates(value);
    }
}
QString Host::asset(QString name) const {
    return QUrl::fromLocalFile(root + "/" + name).toString();
}
QString Host::read(QString name) const {
    QFile f(root + "/" + name);
    if (!f.open(QIODevice::ReadOnly)) {
        return {};
    }
    return QString::fromUtf8(f.readAll());
}
/**
 * 停止桥接子进程并释放等待请求，避免退出后仍有回调。
 */
void Host::shutdown() {
    if (remote) {
#ifdef Q_OS_MACOS
        platformInterfaceMediaCommands({});
#endif
        stopped = true;
        return;
    }
    if (stopped) {
        return;
    }
    stopped = true;
#ifdef RHINE_MUSICKIT
    if (!offline) {
        AppleMusic::observe({});
        AppleMusic::reset();
    }
#endif
    coverFlights.clear();
    if (!offline) {
        platformMediaCommands({});
        platformMediaInfo({}, {}, {}, {});
    }
    audio.reset();
    m_audioCacheProxy.reset();
    m_audioCacheStore.reset();
    m_musicProviders->shutdown(this);
    flights.clear();
    queue.clear();
}

/** 性能面板按需开启解码统计，网络只读取系统公开的枚举状态，不枚举地址或网络名称。 */
void Host::enablePlaybackDiagnostics(bool enabled) {
    if (remote) {
        remote->call("host.diagnostics", {{"enabled", enabled}});
        return;
    }
    audioDiagnosticsEnabled = enabled;
    if (enabled && !QNetworkInformation::instance()) {
        QNetworkInformation::loadDefaultBackend();
    }
    if (audio) {
        audio->enableDiagnostics(enabled);
    }
}

QJsonObject Host::playbackSnapshot() const {
    if (remote) {
        return remote->snapshot()["diagnostics"].toObject();
    }
    auto values = audio ? audio->diagnosticState() : QJsonObject();
#if defined(Q_OS_MACOS) || defined(Q_OS_IOS) || defined(Q_OS_WIN)
    values["transitionPreparation"] = int(appleTransitionPreparation);
#endif
    m_musicProviders->appendDiagnostics(values);
    const auto *information = QNetworkInformation::instance();
    if (information) {
        if (information->supports(QNetworkInformation::Feature::Reachability)) {
            values["networkReachability"] = int(information->reachability());
        }
        if (information->supports(QNetworkInformation::Feature::TransportMedium)) {
            values["networkTransport"] = int(information->transportMedium());
        }
        if (information->supports(QNetworkInformation::Feature::Metered)) {
            values["networkMetered"] = information->isMetered();
        }
        if (information->supports(QNetworkInformation::Feature::CaptivePortal)) {
            values["networkCaptive"] = information->isBehindCaptivePortal();
        }
    }
    return PlaybackDiagnostics::numericFields(values);
}

void Host::recordPlaybackDiagnostic(const QString &event, const QJsonObject &values) {
    const auto safe = PlaybackDiagnostics::numericFields(values);
    playbackDiagnostics.record(event, safe);
    emit playbackDiagnostic(event, safe);
}
