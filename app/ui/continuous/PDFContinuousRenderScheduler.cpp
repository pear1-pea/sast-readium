#include "PDFContinuousRenderScheduler.h"

#include <QElapsedTimer>
#include <QFutureWatcher>
#include <QScopedValueRollback>
#include <QVariant>
#include <QtConcurrent>

#include <algorithm>
#include <cmath>
#include <exception>

#include "utils/LoggingMacros.h"

namespace {
std::atomic<std::uint64_t> g_nextDocumentToken{0};

bool samePage(const PDFContinuousRenderRequest& left,
              const PDFContinuousRenderRequest& right) {
    return left.key.documentToken == right.key.documentToken &&
           left.key.pageIndex == right.key.pageIndex;
}

bool shouldAbort(const QVariant& payload) {
    const auto* cancelled =
        reinterpret_cast<const std::atomic_bool*>(payload.value<quintptr>());
    return cancelled->load(std::memory_order_relaxed);
}

template <typename Page>
QImage renderImage(Page& page, double dpi, Poppler::Page::Rotation rotation,
                   const std::shared_ptr<std::atomic_bool>& cancelled) {
    const QVariant payload =
        QVariant::fromValue(reinterpret_cast<quintptr>(cancelled.get()));
    if constexpr (requires {
                      page.renderToImage(dpi, dpi, -1, -1, -1, -1, rotation,
                                         nullptr, nullptr, &shouldAbort,
                                         payload);
                  }) {
        return page.renderToImage(dpi, dpi, -1, -1, -1, -1, rotation, nullptr,
                                  nullptr, &shouldAbort, payload);
    } else {
        return page.renderToImage(dpi, dpi, -1, -1, -1, -1, rotation);
    }
}
}  // namespace

PDFContinuousRenderScheduler::PDFContinuousRenderScheduler(QObject* parent)
    : QObject(parent) {
    m_renderPool.setMaxThreadCount(m_maxConcurrentRenders);
}

PDFContinuousRenderScheduler::~PDFContinuousRenderScheduler() {
    for (const Task& task : m_tasks) {
        task.cancelled->store(true, std::memory_order_relaxed);
    }
}

void PDFContinuousRenderScheduler::setDocumentSource(const QString& filePath,
                                                     int pageCount) {
    m_documentPath = filePath;
    m_pageCount = qMax(0, pageCount);
    m_documentToken = ++g_nextDocumentToken;
    m_failedKeys.clear();
    m_documentLoadFailed = false;
    clearPendingRequests();
}

void PDFContinuousRenderScheduler::clearDocumentSource() {
    setDocumentSource({}, 0);
}

bool PDFContinuousRenderScheduler::isValid(
    const PDFContinuousRenderRequest& request) const {
    return !m_documentPath.isEmpty() && request.key.pageIndex >= 0 &&
           request.key.pageIndex < m_pageCount &&
           request.generation == m_currentGeneration &&
           request.key.documentToken == m_documentToken &&
           std::isfinite(request.key.zoom) && request.key.zoom > 0 &&
           std::isfinite(request.key.devicePixelRatio) &&
           request.key.devicePixelRatio > 0 && request.key.rotation >= 0 &&
           request.key.rotation < 360 && request.key.rotation % 90 == 0 &&
           request.targetPixelSize.width() > 0 &&
           request.targetPixelSize.height() > 0 && request.maxImageBytes >= 4;
}

void PDFContinuousRenderScheduler::requestPage(
    const PDFContinuousRenderRequest& request) {
    auto requests = m_pendingRequests;
    for (const Task& task : m_tasks) {
        if (!task.cancelled->load(std::memory_order_relaxed)) {
            requests.push_back(task.request);
        }
    }
    requests.push_back(request);
    requestPages(requests, m_retainedPages);
}

void PDFContinuousRenderScheduler::requestPages(
    const QVector<PDFContinuousRenderRequest>& requests,
    const QSet<int>& retainedPages) {
    m_retainedPages = retainedPages;
    m_pendingRequests.clear();
    QSet<PDFContinuousRenderKey> keys;
    for (auto request : requests) {
        if (!isValid(request)) {
            continue;
        }
        const qint64 budget =
            std::min({request.maxImageBytes, m_maxInFlightBytes,
                      PDFContinuousRenderPolicy::singleImageBytes});
        const QSize size = PDFContinuousRenderPolicy::boundedSize(
            request.targetPixelSize, budget);
        if (size.isEmpty()) {
            continue;
        }
        const double ratio =
            std::min(double(size.width()) / request.targetPixelSize.width(),
                     double(size.height()) / request.targetPixelSize.height());
        request.key.zoom *= ratio;
        request.budgetLimited |= ratio < 1.0;
        request.targetPixelSize = size;
        request.maxImageBytes = budget;
        if (!keys.contains(request.key)) {
            keys.insert(request.key);
            m_pendingRequests.push_back(request);
        } else {
            auto duplicate =
                std::find_if(m_pendingRequests.begin(), m_pendingRequests.end(),
                             [&request](const auto& pending) {
                                 return pending.key == request.key;
                             });
            *duplicate = request;
        }
    }
    cancelUnneededTasks();
    m_pendingRequests.erase(
        std::remove_if(m_pendingRequests.begin(), m_pendingRequests.end(),
                       [this](const auto& request) {
                           return std::any_of(
                               m_tasks.cbegin(), m_tasks.cend(),
                               [&request](const Task& task) {
                                   return !task.cancelled->load(
                                              std::memory_order_relaxed) &&
                                          task.request.generation ==
                                              request.generation &&
                                          task.request.key == request.key &&
                                          task.request.targetPixelSize ==
                                              request.targetPixelSize;
                               });
                       }),
        m_pendingRequests.end());
    dispatchPendingRequests();
}

void PDFContinuousRenderScheduler::cancelUnneededTasks() {
    const bool needsVisible =
        std::any_of(m_pendingRequests.cbegin(), m_pendingRequests.cend(),
                    [](const auto& request) { return request.visible; });
    for (Task& task : m_tasks) {
        const auto latest =
            std::find_if(m_pendingRequests.cbegin(), m_pendingRequests.cend(),
                         [&task](const auto& request) {
                             return samePage(task.request, request);
                         });
        if (latest != m_pendingRequests.cend()) {
            task.request.visible = latest->visible;
            task.request.priority = latest->priority;
        }
        const bool useful =
            std::any_of(m_pendingRequests.cbegin(), m_pendingRequests.cend(),
                        [&task](const auto& request) {
                            return samePage(task.request, request);
                        });
        const bool retained =
            task.request.key.documentToken == m_documentToken &&
            m_retainedPages.contains(task.request.key.pageIndex);
        if (task.request.generation != m_currentGeneration ||
            (!useful && !retained) || (needsVisible && !task.request.visible)) {
            task.cancelled->store(true, std::memory_order_relaxed);
        }
    }
}

void PDFContinuousRenderScheduler::dispatchPendingRequests() {
    if (m_dispatching || m_documentLoadFailed) {
        return;
    }
    QScopedValueRollback<bool> guard(m_dispatching, true);
    while (m_tasks.size() < m_maxConcurrentRenders) {
        auto best = m_pendingRequests.end();
        for (auto it = m_pendingRequests.begin(); it != m_pendingRequests.end();
             ++it) {
            const bool blocked = std::any_of(
                m_tasks.cbegin(), m_tasks.cend(), [&it](const Task& task) {
                    return samePage(task.request, *it);
                });
            const qint64 bytes =
                PDFContinuousRenderPolicy::imageBytes(it->targetPixelSize);
            if (blocked || m_failedKeys.contains(it->key) ||
                bytes > m_maxInFlightBytes - m_reservedBytes) {
                continue;
            }
            if (best == m_pendingRequests.end() ||
                (it->visible && !best->visible) ||
                (it->visible == best->visible &&
                 it->priority < best->priority)) {
                best = it;
            }
        }
        if (best == m_pendingRequests.end()) {
            break;
        }
        Task task{++m_nextTaskId, *best,
                  std::make_shared<std::atomic_bool>(false),
                  PDFContinuousRenderPolicy::imageBytes(best->targetPixelSize)};
        m_pendingRequests.erase(best);
        m_tasks.push_back(task);
        m_reservedBytes += task.reservedBytes;
        ++m_statistics.submitted;
        m_statistics.peakInFlight =
            std::max(m_statistics.peakInFlight, int(m_tasks.size()));
        m_statistics.peakReservedBytes =
            std::max(m_statistics.peakReservedBytes, m_reservedBytes);
        auto* watcher = new QFutureWatcher<PDFContinuousRenderResult>(this);
        connect(
            watcher, &QFutureWatcher<PDFContinuousRenderResult>::finished, this,
            [this, watcher, task]() {
                {
                    // Signals may replace the document or request more work
                    // synchronously.
                    QScopedValueRollback<bool> completionGuard(m_dispatching,
                                                               true);
                    auto result = watcher->future().takeResult();
                    watcher->deleteLater();
                    const auto active =
                        std::find_if(m_tasks.cbegin(), m_tasks.cend(),
                                     [&task](const Task& entry) {
                                         return entry.id == task.id;
                                     });
                    if (active != m_tasks.cend()) {
                        result.request.visible = active->request.visible;
                        result.request.priority = active->request.priority;
                    }
                    m_tasks.erase(std::remove_if(m_tasks.begin(), m_tasks.end(),
                                                 [&task](const Task& active) {
                                                     return active.id ==
                                                            task.id;
                                                 }),
                                  m_tasks.end());
                    result.cancelled |=
                        task.cancelled->load(std::memory_order_relaxed);
                    ++m_statistics.completed;
                    m_statistics.renderTimeMs += result.renderTimeMs;
                    const bool current =
                        task.request.generation == m_currentGeneration &&
                        task.request.key.documentToken == m_documentToken;
                    if (result.cancelled) {
                        ++m_statistics.cancelled;
                    } else if (current) {
                        if (!result.success) {
                            ++m_statistics.failed;
                            m_failedKeys.insert(task.request.key);
                            m_documentLoadFailed |= result.documentLoadFailed;
                            if (std::none_of(m_pendingRequests.cbegin(),
                                             m_pendingRequests.cend(),
                                             [&task](const auto& request) {
                                                 return request.key ==
                                                        task.request.key;
                                             })) {
                                m_pendingRequests.push_back(task.request);
                            }
                        }
                        if (result.success) {
                            m_pendingRequests.erase(
                                std::remove_if(
                                    m_pendingRequests.begin(),
                                    m_pendingRequests.end(),
                                    [&task](const auto& request) {
                                        return request.key ==
                                                   task.request.key &&
                                               request.targetPixelSize ==
                                                   task.request.targetPixelSize;
                                    }),
                                m_pendingRequests.end());
                        }
                        emit pageRendered(result);
                    }
                    result.image = {};
                    m_reservedBytes -= task.reservedBytes;
                    LOG_DEBUG(
                        "[continuous-render] finish page={} cancelled={}"
                        "render_ms={} waiting={} in_flight={} reserved={}",
                        task.request.key.pageIndex, result.cancelled,
                        result.renderTimeMs, m_pendingRequests.size(),
                        m_tasks.size(), m_reservedBytes);
                    emit renderFinished(task.request.key.pageIndex,
                                        result.cancelled);
                }
                dispatchPendingRequests();
            });
        watcher->setFuture(QtConcurrent::run(
            &m_renderPool, &PDFContinuousRenderScheduler::renderPage,
            m_documentPath, m_documentToken, task.request, task.cancelled));
        emit renderStarted(task.request.key.pageIndex);
    }
}

void PDFContinuousRenderScheduler::cancelObsoleteRequests(
    std::uint64_t currentGeneration) {
    m_currentGeneration = currentGeneration;
    m_retainedPages.clear();
    m_pendingRequests.clear();
    cancelUnneededTasks();
}

void PDFContinuousRenderScheduler::clearPendingRequests() {
    cancelObsoleteRequests(m_currentGeneration + 1);
}

void PDFContinuousRenderScheduler::retryFailedRequests() {
    m_failedKeys.clear();
    m_documentLoadFailed = false;
    dispatchPendingRequests();
}

void PDFContinuousRenderScheduler::setResourceLimits(int concurrency,
                                                     qint64 bytes) {
    if (!m_tasks.isEmpty()) {
        return;
    }
    m_maxConcurrentRenders = qBound(1, concurrency, 4);
    m_maxInFlightBytes =
        std::clamp(bytes, qint64(36), PDFContinuousRenderPolicy::inFlightBytes);
    m_renderPool.setMaxThreadCount(m_maxConcurrentRenders);
}

std::uint64_t PDFContinuousRenderScheduler::currentGeneration() const {
    return m_currentGeneration;
}
std::uint64_t PDFContinuousRenderScheduler::documentToken() const {
    return m_documentToken;
}
int PDFContinuousRenderScheduler::pendingRequestCount() const {
    return m_pendingRequests.size() + m_tasks.size();
}
int PDFContinuousRenderScheduler::waitingRequestCount() const {
    return m_pendingRequests.size();
}
int PDFContinuousRenderScheduler::inFlightRequestCount() const {
    return m_tasks.size();
}
qint64 PDFContinuousRenderScheduler::reservedBytes() const {
    return m_reservedBytes;
}
PDFContinuousRenderScheduler::Statistics
PDFContinuousRenderScheduler::statistics() const {
    return m_statistics;
}

PDFContinuousRenderResult PDFContinuousRenderScheduler::renderPage(
    const QString& documentPath, std::uint64_t documentToken,
    const PDFContinuousRenderRequest& request,
    const std::shared_ptr<std::atomic_bool>& cancelled) {
    PDFContinuousRenderResult result;
    result.request = request;
    QElapsedTimer timer;
    timer.start();
    const auto finish = [&]() {
        result.cancelled = cancelled->load(std::memory_order_relaxed);
        if (result.cancelled) {
            result.image = {};
            result.success = false;
        }
        result.renderTimeMs = timer.elapsed();
        return result;
    };
    if (cancelled->load(std::memory_order_relaxed)) {
        return finish();
    }
    struct RenderThreadContext {
        QString path;
        std::uint64_t token = 0;
        std::unique_ptr<Poppler::Document> document;
    };
    thread_local RenderThreadContext context;
    try {
        if (context.path != documentPath || context.token != documentToken ||
            !context.document) {
            context.document.reset();
            context.path = documentPath;
            context.token = documentToken;
            context.document = Poppler::Document::load(documentPath);
            if (context.document) {
                context.document->setRenderHint(Poppler::Document::Antialiasing,
                                                true);
                context.document->setRenderHint(
                    Poppler::Document::TextAntialiasing, true);
                context.document->setRenderHint(Poppler::Document::TextHinting,
                                                true);
                context.document->setRenderHint(
                    Poppler::Document::TextSlightHinting, true);
                context.document->setRenderHint(
                    Poppler::Document::ThinLineShape, true);
                context.document->setRenderHint(
                    Poppler::Document::OverprintPreview, true);
            }
        }
        if (!context.document) {
            result.documentLoadFailed = true;
            result.error = QStringLiteral("Cannot load worker document");
            return finish();
        }
        if (cancelled->load(std::memory_order_relaxed)) {
            return finish();
        }
        auto page = context.document->page(request.key.pageIndex);
        if (!page) {
            result.error = QStringLiteral("Cannot access page");
            return finish();
        }
        QSizeF points = page->pageSizeF();
        if (request.key.rotation % 180 != 0) {
            points.transpose();
        }
        const QSize bounded = PDFContinuousRenderPolicy::boundedSize(
            request.targetPixelSize, request.maxImageBytes);
        if (!std::isfinite(points.width()) || !std::isfinite(points.height()) ||
            points.width() <= 0 || points.height() <= 0 || bounded.isEmpty()) {
            result.error = QStringLiteral("Invalid page size");
            return finish();
        }
        const double density =
            std::min(double(bounded.width()) / points.width(),
                     double(bounded.height()) / points.height());
        result.request.key.zoom = density / request.key.devicePixelRatio;
        if (cancelled->load(std::memory_order_relaxed)) {
            return finish();
        }
        result.image = renderImage(
            *page, 72.0 * density,
            static_cast<Poppler::Page::Rotation>(request.key.rotation / 90),
            cancelled);
        if (result.image.isNull()) {
            result.error = QStringLiteral("Render returned empty image");
        } else if (result.image.sizeInBytes() >
                   std::min(request.maxImageBytes,
                            PDFContinuousRenderPolicy::imageBytes(
                                request.targetPixelSize))) {
            result.image = {};
            result.error =
                QStringLiteral("Rendered image exceeds reserved budget");
        } else {
            result.image.setDevicePixelRatio(request.key.devicePixelRatio);
            result.success = true;
        }
    } catch (const std::exception& error) {
        result.error = QString::fromUtf8(error.what());
    } catch (...) {
        result.error = QStringLiteral("Unknown worker rendering error");
    }
    return finish();
}
