#include "EmbeddingIdentityResolver.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QMutexLocker>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>
#include <QWaitCondition>

#include <memory>
#include <utility>

#include "rag/config/RagSettings.h"

namespace Rag {
namespace {

constexpr int kCacheTtlMs = 60 * 1000;
constexpr int kNegativeTtlMs = 1000;

struct CacheEntry {
    RagEmbeddingIdentity identity;
    qint64 resolvedAtMs = 0;
};

struct FailureEntry {
    QString error;
    bool unsupported = false;
    qint64 failedAtMs = 0;
};

struct InFlight {
    QMutex mutex;
    QWaitCondition finished;
    bool done = false;
    EmbeddingResolution result;
};

QMutex& cacheMutex() {
    static QMutex mutex;
    return mutex;
}

QHash<QString, CacheEntry>& cache() {
    static QHash<QString, CacheEntry> entries;
    return entries;
}

QHash<QString, FailureEntry>& failures() {
    static QHash<QString, FailureEntry> entries;
    return entries;
}

QHash<QString, quint64>& generations() {
    static QHash<QString, quint64> values;
    return values;
}

quint64& epoch() {
    static quint64 value = 0;
    return value;
}

QHash<QString, std::shared_ptr<InFlight>>& inFlight() {
    static QHash<QString, std::shared_ptr<InFlight>> requests;
    return requests;
}

struct ResolverPool : QThreadPool {
    ResolverPool() { setMaxThreadCount(2); }
};

QThreadPool& resolverPool() {
    static ResolverPool pool;
    return pool;
}

struct ModelLookup {
    QString name;
    bool sawNonLatestVariant = false;
};

QString modelBase(const QString& name) {
    const int slash = name.lastIndexOf(QLatin1Char('/'));
    const int colon = name.lastIndexOf(QLatin1Char(':'));
    return colon > slash ? name.left(colon) : name;
}

bool hasExplicitTag(const QString& name) {
    const int slash = name.lastIndexOf(QLatin1Char('/'));
    const int colon = name.lastIndexOf(QLatin1Char(':'));
    return colon > slash;
}

QString cacheKey(const QString& endpoint, const QString& model) {
    return endpoint + QLatin1Char('\n') + model;
}

struct HttpResponse {
    int status = 0;
    bool timedOut = false;
    bool cancelled = false;
    QByteArray body;
    QString error;
};

HttpResponse request(const QUrl& url, const QByteArray& payload, int timeoutMs,
                     const RagCancellationToken& cancel) {
    HttpResponse result;
    QNetworkAccessManager manager;
    manager.setProxy(QNetworkProxy::NoProxy);
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::ManualRedirectPolicy);
    QNetworkReply* reply = nullptr;
    if (payload.isEmpty()) {
        reply = manager.get(request);
    } else {
        request.setHeader(QNetworkRequest::ContentTypeHeader,
                          QStringLiteral("application/json"));
        reply = manager.post(request, payload);
    }

    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, reply, [&result, reply]() {
        result.timedOut = true;
        reply->abort();
    });
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    timeout.start(qMax(1, timeoutMs));
    while (!reply->isFinished() && !cancel.isCancelled()) {
        QTimer::singleShot(50, &loop, &QEventLoop::quit);
        loop.exec();
    }
    if (cancel.isCancelled()) {
        result.cancelled = true;
        reply->abort();
    }
    timeout.stop();
    result.status =
        reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    result.body = reply->isOpen() ? reply->readAll() : QByteArray();
    if (!result.cancelled && !result.timedOut && result.status <= 0 &&
        reply->error() != QNetworkReply::NoError) {
        result.error = reply->errorString();
    }
    reply->deleteLater();
    return result;
}

ModelLookup modelFromTags(const QByteArray& body, const QString& model,
                          QString* digest) {
    const QJsonDocument document = QJsonDocument::fromJson(body);
    const QJsonArray models =
        document.object().value(QStringLiteral("models")).toArray();
    ModelLookup result;
    QString target;
    if (hasExplicitTag(model)) {
        target = model;
    } else {
        // Only the implicit :latest alias is accepted. Never choose an
        // arbitrary other variant of the same base name.
        target = model + QStringLiteral(":latest");
    }
    for (const QJsonValue& value : models) {
        const QJsonObject item = value.toObject();
        QString name = item.value(QStringLiteral("name")).toString();
        if (name.isEmpty()) {
            name = item.value(QStringLiteral("model")).toString();
        }
        if (name == model || name == target) {
            result.name = name;
            *digest = item.value(QStringLiteral("digest")).toString().trimmed();
            return result;
        }
        if (!hasExplicitTag(model) && modelBase(name) == model) {
            result.sawNonLatestVariant = true;
        }
    }
    return result;
}

int remainingTimeout(const QElapsedTimer& timer, int totalMs) {
    const qint64 elapsed = timer.elapsed();
    return totalMs - int(qMin<qint64>(elapsed, totalMs));
}

}  // namespace

QString EmbeddingIdentityResolver::policyId() {
    // Covers the current Ollama request shape: raw text, truncate=false,
    // server-side tokenisation and no prefix/suffix. Bump when any of these
    // change, including the output-dimension request parameters.
    return QStringLiteral("ollama-embed-v1");
}

void EmbeddingIdentityResolver::clearCache() {
    QMutexLocker lock(&cacheMutex());
    cache().clear();
    failures().clear();
    generations().clear();
    inFlight().clear();
    ++epoch();
}

namespace {

EmbeddingResolution resolveNetwork(const QString& normalized,
                                   const QString& tag, int timeoutMs,
                                   const RagCancellationToken& cancel,
                                   const QString& key,
                                   quint64 requestGeneration,
                                   quint64 requestEpoch) {
    EmbeddingResolution result;
    QElapsedTimer deadline;
    deadline.start();
    auto fail = [&](const QString& message, bool unsupported = false) {
        result.success = false;
        result.unsupported = unsupported;
        result.error = message;
        QMutexLocker lock(&cacheMutex());
        if (requestEpoch == epoch() &&
            generations().value(key) == requestGeneration) {
            failures().insert(key, {message, unsupported,
                                    QDateTime::currentMSecsSinceEpoch()});
        }
        return result;
    };
    const HttpResponse tags =
        request(QUrl(normalized + QStringLiteral("/api/tags")), {},
                qMax(1, remainingTimeout(deadline, timeoutMs)), cancel);
    if (tags.cancelled) {
        result.error = QStringLiteral("Embedding cancelled");
        return result;
    }
    if (tags.timedOut) {
        return fail(QStringLiteral("确认模型身份超时"));
    }
    if (tags.status >= 400 || tags.status == 0) {
        return fail(tags.error.isEmpty()
                        ? QStringLiteral("无法连接 Ollama 服务")
                        : tags.error);
    }
    QString digest;
    const ModelLookup lookup = modelFromTags(tags.body, tag, &digest);
    if (lookup.name.isEmpty()) {
        return fail(
            lookup.sawNonLatestVariant
                ? QStringLiteral(
                      "未找到模型 %1 的默认 :latest tag，请选择显式 tag")
                      .arg(tag)
                : QStringLiteral("Ollama 中找不到模型 %1").arg(tag));
    }
    if (digest.isEmpty()) {
        return fail(QStringLiteral("服务未报告模型 digest，无法确认向量身份"));
    }

    const int showTimeout = remainingTimeout(deadline, timeoutMs);
    if (showTimeout <= 0) {
        return fail(QStringLiteral("确认模型身份超时"));
    }
    // Verify capabilities against the same immutable manifest that will be
    // used for embedding, not against the mutable tag.
    const QJsonObject showPayload{{QStringLiteral("model"), digest}};
    const HttpResponse show =
        request(QUrl(normalized + QStringLiteral("/api/show")),
                QJsonDocument(showPayload).toJson(QJsonDocument::Compact),
                showTimeout, cancel);
    if (show.cancelled) {
        result.error = QStringLiteral("Embedding cancelled");
        return result;
    }
    if (show.timedOut) {
        return fail(QStringLiteral("确认模型身份超时"));
    }
    if (show.status >= 400 || show.status == 0) {
        return fail(show.error.isEmpty()
                        ? QStringLiteral("无法连接 Ollama 服务")
                        : show.error);
    }
    const QJsonObject object = QJsonDocument::fromJson(show.body).object();
    const QJsonArray capabilities =
        object.value(QStringLiteral("capabilities")).toArray();
    if (capabilities.isEmpty()) {
        return fail(QStringLiteral("服务未报告模型能力，无法确认向量身份"));
    }
    bool supportsEmbedding = false;
    for (const QJsonValue& value : capabilities) {
        if (value.toString() == QStringLiteral("embedding")) {
            supportsEmbedding = true;
            break;
        }
    }
    if (!supportsEmbedding) {
        return fail(QStringLiteral("模型 %1 不支持 embedding").arg(tag), true);
    }

    RagEmbeddingIdentity identity;
    identity.provider = QStringLiteral("ollama");
    identity.endpoint = normalized;
    identity.model = lookup.name;
    identity.revision = digest;
    identity.policy = EmbeddingIdentityResolver::policyId();
    result.identity = identity;
    result.success = true;

    {
        QMutexLocker lock(&cacheMutex());
        if (requestEpoch == epoch() &&
            generations().value(key) == requestGeneration) {
            cache().insert(key,
                           {identity, QDateTime::currentMSecsSinceEpoch()});
            failures().remove(key);
        }
    }
    return result;
}

EmbeddingResolution waitForResolution(const std::shared_ptr<InFlight>& shared,
                                      int timeoutMs,
                                      const RagCancellationToken& cancel) {
    EmbeddingResolution result;
    QElapsedTimer timer;
    timer.start();
    const bool mainThread =
        QCoreApplication::instance() &&
        QThread::currentThread() == QCoreApplication::instance()->thread();
    for (;;) {
        {
            QMutexLocker lock(&shared->mutex);
            if (shared->done) {
                return shared->result;
            }
        }
        if (cancel.isCancelled()) {
            result.error = QStringLiteral("Embedding cancelled");
            return result;
        }
        if (timeoutMs <= 0 || timer.elapsed() >= timeoutMs) {
            result.error = QStringLiteral("确认模型身份超时");
            return result;
        }
        if (mainThread) {
            // Tests and the settings dialog resolve from the GUI thread while
            // an in-process HTTP fixture needs event processing.
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(5);
        } else {
            QMutexLocker lock(&shared->mutex);
            if (!shared->done) {
                const int remaining =
                    qMax(1, qMin(20, timeoutMs - int(timer.elapsed())));
                shared->finished.wait(&shared->mutex, remaining);
            }
        }
    }
}

}  // namespace

EmbeddingResolution EmbeddingIdentityResolver::resolve(
    const QString& endpoint, const QString& model, int timeoutMs,
    const RagCancellationToken& cancel, bool forceRefresh) {
    EmbeddingResolution result;
    const QString normalized = RagSettings::normalizedEndpoint(endpoint);
    const QString tag = model.trimmed();
    if (normalized.isEmpty()) {
        result.error = QStringLiteral("Ollama 地址无效");
        return result;
    }
    if (tag.isEmpty()) {
        result.error = QStringLiteral("未选择 embedding 模型");
        return result;
    }
    if (cancel.isCancelled()) {
        result.error = QStringLiteral("Embedding cancelled");
        return result;
    }

    const QString key = cacheKey(normalized, tag);
    std::shared_ptr<InFlight> shared;
    quint64 requestGeneration = 0;
    quint64 requestEpoch = 0;
    {
        QMutexLocker lock(&cacheMutex());
        if (forceRefresh) {
            // Never keep a stale digest available when the caller explicitly
            // asks for a fresh check, even if this attempt fails. A force
            // request never joins an older in-flight request; it replaces it
            // for new callers while existing waiters keep their result.
            cache().remove(key);
            failures().remove(key);
        } else {
            const auto cached = cache().constFind(key);
            if (cached != cache().constEnd() &&
                QDateTime::currentMSecsSinceEpoch() - cached->resolvedAtMs <
                    kCacheTtlMs) {
                result.success = true;
                result.identity = cached->identity;
                return result;
            }
            shared = inFlight().value(key);
            if (!shared) {
                const auto failure = failures().constFind(key);
                if (failure != failures().constEnd() &&
                    QDateTime::currentMSecsSinceEpoch() - failure->failedAtMs <
                        kNegativeTtlMs) {
                    result.unsupported = failure->unsupported;
                    result.error = failure->error;
                    return result;
                }
            }
        }
        if (!shared) {
            requestGeneration = ++generations()[key];
            requestEpoch = epoch();
            shared = std::make_shared<InFlight>();
            inFlight().insert(key, shared);
            const RagCancellationToken sharedCancel;
            resolverPool().start([shared, normalized, tag, timeoutMs, key,
                                  requestGeneration, requestEpoch,
                                  sharedCancel]() {
                EmbeddingResolution resolved =
                    resolveNetwork(normalized, tag, timeoutMs, sharedCancel,
                                   key, requestGeneration, requestEpoch);
                {
                    QMutexLocker lock(&shared->mutex);
                    shared->result = resolved;
                    shared->done = true;
                    shared->finished.wakeAll();
                }
                {
                    QMutexLocker lock(&cacheMutex());
                    if (inFlight().value(key) == shared) {
                        inFlight().remove(key);
                    }
                }
            });
        }
    }

    return waitForResolution(shared, timeoutMs, cancel);
}

}  // namespace Rag
