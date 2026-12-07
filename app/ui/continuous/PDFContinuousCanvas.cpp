#include "PDFContinuousCanvas.h"

#include "PDFContinuousRenderPolicy.h"
#include "PDFContinuousRenderScheduler.h"
#include "managers/StyleManager.h"

#include <QApplication>
#include <QClipboard>
#include <QHideEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QPainterPath>
#include <QResizeEvent>
#include <QShowEvent>
#include <QtGlobal>

#include <algorithm>
#include <cmath>

#include "utils/LoggingMacros.h"

namespace {
QColor canvasBackgroundColor() { return STYLE.backgroundColor(); }

QColor canvasPageColor() { return STYLE.surfaceColor(); }

QColor canvasShadowColor() {
    return STYLE.currentTheme() == Theme::Light ? QColor(0, 0, 0, 20)
                                                : QColor(0, 0, 0, 110);
}
}  // namespace

PDFContinuousCanvas::PDFContinuousCanvas(QWidget* parent) : QWidget(parent) {
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setAutoFillBackground(false);
    m_lastDevicePixelRatio = devicePixelRatioF();
    m_settleTimer.setSingleShot(true);
    m_settleTimer.setInterval(PDFContinuousRenderPolicy::settleDelayMs);
    m_refinementTimer.setInterval(
        PDFContinuousRenderPolicy::refinementIntervalMs);
    m_scrollTimer.setSingleShot(true);
    m_scrollTimer.setInterval(PDFContinuousRenderPolicy::settleDelayMs);
    m_requestTimer.setSingleShot(true);
    m_requestTimer.setInterval(0);
    connect(&m_requestTimer, &QTimer::timeout, this,
            [this]() { requestVisiblePageRenders(devicePixelRatioF()); });
    connect(&m_settleTimer, &QTimer::timeout, this, [this]() {
        m_zooming = false;
        m_refinementDue = false;
        m_admittedRefinements.clear();
        m_refinementTimer.stop();
        requestVisiblePageRenders(devicePixelRatioF());
        update();
    });
    connect(&m_refinementTimer, &QTimer::timeout, this, [this]() {
        m_admittedRefinements.clear();
        m_refinementDue = true;
        requestVisiblePageRenders(devicePixelRatioF());
    });
    connect(&m_scrollTimer, &QTimer::timeout, this, [this]() {
        m_fastScrolling = false;
        requestVisiblePageRenders(devicePixelRatioF());
    });
}

void PDFContinuousCanvas::setBlueprint(
    std::shared_ptr<const PDFContinuousBlueprint> blueprint) {
    if (m_blueprint && blueprint &&
        !qFuzzyCompare(m_blueprint->layoutOptions().zoom,
                       blueprint->layoutOptions().zoom)) {
        beginZoomInteraction();
    }
    m_blueprint = std::move(blueprint);
    if (!m_blueprint) {
        m_contentOffsetX = 0.0;
        m_contentOffsetY = 0.0;
    }
    m_coordinateMapper.setBlueprint(m_blueprint);
    m_coordinateMapper.setContentOffset(
        QPointF(m_contentOffsetX, m_contentOffsetY));
    m_pageLinks.clear();
    m_pageText.clear();
    if (!m_blueprint) {
        m_annotationsByPage.clear();
    }
    m_hoveredLink = nullptr;
    m_hoveredLinkPage = -1;
    m_isSelectingText = false;
    if (!m_blueprint ||
        (m_selection && !m_blueprint->pageGeometry(m_selection->pageIndex))) {
        m_selection.reset();
    }
    if (!isSinglePageLayout() ||
        !m_blueprint->pageGeometry(m_activeSinglePageFrame.key.pageIndex)) {
        m_activeSinglePageFrame = {};
    }
    m_isCreatingAnnotation = false;
    m_annotationStart.reset();
    m_annotationEnd.reset();
    unsetCursor();
    m_lastVisibleRange = {-1, -1};
    m_lastCurrentPage = -1;
    updateVisibleRangeSignals();
    requestVisiblePageRenders(devicePixelRatioF());
    update();
}

std::shared_ptr<const PDFContinuousBlueprint> PDFContinuousCanvas::blueprint()
    const {
    return m_blueprint;
}

void PDFContinuousCanvas::setContentOffsetX(qreal offsetX) {
    if (qFuzzyCompare(m_contentOffsetX, offsetX)) {
        return;
    }

    recordScroll(QPointF(offsetX - m_contentOffsetX, 0));
    m_contentOffsetX = offsetX;
    m_coordinateMapper.setContentOffset(
        QPointF(m_contentOffsetX, m_contentOffsetY));
    updateVisibleRangeSignals();
    requestVisiblePageRenders(devicePixelRatioF());
    update();
}

qreal PDFContinuousCanvas::contentOffsetX() const { return m_contentOffsetX; }

void PDFContinuousCanvas::setContentOffsetY(qreal offsetY) {
    if (qFuzzyCompare(m_contentOffsetY, offsetY)) {
        return;
    }

    recordScroll(QPointF(0, offsetY - m_contentOffsetY));
    m_contentOffsetY = offsetY;
    m_coordinateMapper.setContentOffset(
        QPointF(m_contentOffsetX, m_contentOffsetY));
    updateVisibleRangeSignals();
    requestVisiblePageRenders(devicePixelRatioF());
    update();
}

qreal PDFContinuousCanvas::contentOffsetY() const { return m_contentOffsetY; }

void PDFContinuousCanvas::setDocument(
    std::shared_ptr<Poppler::Document> document) {
    m_document = std::move(document);
    m_activeSinglePageFrame = {};
    m_failedRenders.clear();
    m_admittedRefinements.clear();
    m_settleTimer.stop();
    m_refinementTimer.stop();
    m_scrollTimer.stop();
    m_zooming = false;
    m_fastScrolling = false;
    m_scrollClock.invalidate();
    m_pageLinks.clear();
    m_pageText.clear();
    if (!m_document) {
        m_annotationsByPage.clear();
    }
    m_hoveredLink = nullptr;
    m_hoveredLinkPage = -1;
    m_isSelectingText = false;
    m_selection.reset();
    unsetCursor();
}

void PDFContinuousCanvas::setImageCache(PDFContinuousImageCache* imageCache) {
    m_imageCache = imageCache;
    requestVisiblePageRenders(devicePixelRatioF());
    update();
}

void PDFContinuousCanvas::setRenderScheduler(
    PDFContinuousRenderScheduler* renderScheduler) {
    if (m_renderScheduler) {
        disconnect(m_renderScheduler, nullptr, this, nullptr);
    }
    m_renderScheduler = renderScheduler;
    if (!m_renderScheduler) {
        return;
    }

    connect(
        m_renderScheduler, &PDFContinuousRenderScheduler::pageRendered, this,
        [this](const PDFContinuousRenderResult& result) {
            if (!m_renderingEnabled || m_suspended || !m_renderScheduler ||
                !m_imageCache || !m_blueprint ||
                result.request.key.documentToken !=
                    m_renderScheduler->documentToken()) {
                return;
            }
            if (isSinglePageLayout()) {
                const auto target =
                    singlePageRasterRequest(devicePixelRatioF());
                if (result.request.generation != target.generation ||
                    !(result.request.key == target.key) ||
                    result.request.targetPixelSize != target.targetPixelSize) {
                    return;
                }
                if (result.success) {
                    m_activeSinglePageFrame = {result.request.key,
                                               result.image};
                    m_imageCache->insert(result.request.key, result.image,
                                         m_imageCache->maxCostBytes());
                    emit renderApplied(result.request.key.pageIndex,
                                       quint64(result.request.generation));
                } else {
                    m_failedRenders.insert(result.request.key);
                    LOG_WARNING(
                        "[single-page-canvas] render failed page={} error={}",
                        result.request.key.pageIndex,
                        result.error.toStdString());
                }
                update();
                return;
            }
            if (!result.success) {
                m_failedRenders.insert(result.request.key);
                LOG_WARNING(
                    "[continuous-canvas] render failed page={} error={}",
                    result.request.key.pageIndex, result.error.toStdString());
                update();
                m_admittedRefinements.remove(result.request.key.pageIndex);
                m_requestTimer.start();
                return;
            }
            const auto range = visiblePageRange();
            int visibleCount = 0;
            for (int page = range.first; page >= 0 && page <= range.second;
                 ++page) {
                visibleCount += m_blueprint->pageContentRect(page).intersects(
                    viewportRectInDocument());
            }
            const qint64 budget =
                m_imageCache->maxCostBytes() / std::max(1, visibleCount);
            if (m_imageCache->insert(
                    result.request.key, result.image,
                    std::min(budget, result.request.maxImageBytes))) {
                emit renderApplied(result.request.key.pageIndex,
                                   quint64(result.request.generation));
                const auto* geometry =
                    m_blueprint->pageGeometry(result.request.key.pageIndex);
                if (geometry) {
                    update(QRectF(documentToViewport(
                                      geometry->contentRect.topLeft()),
                                  geometry->contentRect.size())
                               .toAlignedRect()
                               .adjusted(-8, -8, 8, 8));
                }
            }
            // The scheduler defers dispatch during completion signals. Prune
            // targets satisfied by this image before it admits the next task.
            const auto admitted =
                m_admittedRefinements.constFind(result.request.key.pageIndex);
            if (admitted != m_admittedRefinements.cend() &&
                PDFContinuousCachedImage{result.request.key, result.image}
                    .isSufficient(admitted->key, admitted->targetPixelSize)) {
                m_admittedRefinements.remove(result.request.key.pageIndex);
            }
            if (result.request.visible) {
                requestVisiblePageRenders(devicePixelRatioF());
            }
        });
    requestVisiblePageRenders(devicePixelRatioF());
}

void PDFContinuousCanvas::beginZoomInteraction() {
    if (!m_renderingEnabled || m_suspended) {
        return;
    }
    m_zooming = true;
    m_settleTimer.start();
    if (!m_refinementTimer.isActive()) {
        m_refinementTimer.start();
    }
}

void PDFContinuousCanvas::setRenderingEnabled(bool enabled) {
    if (m_renderingEnabled == enabled) {
        return;
    }
    m_renderingEnabled = enabled;
    if (!enabled) {
        m_settleTimer.stop();
        m_refinementTimer.stop();
        m_scrollTimer.stop();
        m_requestTimer.stop();
        m_zooming = false;
        m_admittedRefinements.clear();
        m_fastScrolling = false;
        m_scrollClock.invalidate();
        if (m_renderScheduler) {
            m_renderScheduler->clearPendingRequests();
        }
        if (m_imageCache) {
            m_imageCache->setRetainedPages(0, {});
        }
    } else {
        requestVisiblePageRenders(devicePixelRatioF());
    }
}

bool PDFContinuousCanvas::isRenderingEnabled() const {
    return m_renderingEnabled;
}

void PDFContinuousCanvas::retryFailedRenders() {
    m_failedRenders.clear();
    if (m_renderScheduler) {
        m_renderScheduler->retryFailedRequests();
    }
    requestVisiblePageRenders(devicePixelRatioF());
}

void PDFContinuousCanvas::recordScroll(const QPointF& delta) {
    if (m_zooming || !m_renderingEnabled) {
        return;
    }
    if (m_scrollClock.isValid()) {
        const double seconds =
            std::max(0.001, m_scrollClock.nsecsElapsed() / 1e9);
        const double velocity =
            std::hypot(delta.x(), delta.y()) / std::max(1, height()) / seconds;
        if (velocity >= PDFContinuousRenderPolicy::fastScrollEnter) {
            m_fastScrolling = true;
        }
        if (velocity >= PDFContinuousRenderPolicy::fastScrollExit) {
            m_scrollTimer.start();
        }
    }
    m_scrollClock.start();
    m_scrollDirection = delta;
    if (m_fastScrolling && !m_scrollTimer.isActive()) {
        m_scrollTimer.start();
    }
}

PDFContinuousRenderRequest PDFContinuousCanvas::rasterRequest(
    int pageIndex, qreal dpr, qint64 budget, double density) const {
    PDFContinuousRenderRequest request;
    const auto* geometry = m_blueprint->pageGeometry(pageIndex);
    request.key = renderKeyForPage(pageIndex, dpr);
    request.key.rotation = 0;
    const QSizeF wanted = geometry->originalSize * density;
    request.targetPixelSize =
        PDFContinuousRenderPolicy::boundedSize(wanted, budget);
    if (!request.targetPixelSize.isEmpty()) {
        request.key.zoom = std::min(request.targetPixelSize.width() /
                                        geometry->originalSize.width(),
                                    request.targetPixelSize.height() /
                                        geometry->originalSize.height()) /
                           dpr;
    }
    request.budgetLimited =
        request.targetPixelSize.width() + 1 < wanted.width() ||
        request.targetPixelSize.height() + 1 < wanted.height();
    request.maxImageBytes = budget;
    request.generation = m_renderScheduler->currentGeneration();
    return request;
}

bool PDFContinuousCanvas::isSinglePageLayout() const {
    return m_blueprint &&
           m_blueprint->layoutOptions().layoutType == PDFLayoutType::SinglePage;
}

PDFContinuousRenderRequest PDFContinuousCanvas::singlePageRasterRequest(
    qreal dpr) const {
    if (!isSinglePageLayout() || !m_renderScheduler) {
        return {};
    }
    const auto& pages = m_blueprint->laidOutPageIndices();
    if (pages.isEmpty()) {
        return {};
    }
    const qint64 budget = std::min(PDFContinuousRenderPolicy::singleImageBytes,
                                   m_renderScheduler->maxInFlightBytes());
    auto request = rasterRequest(pages.first(), dpr, budget,
                                 m_blueprint->layoutOptions().zoom * dpr);
    request.visible = true;
    return request;
}

PDFContinuousCachedImage PDFContinuousCanvas::singlePageImage(
    const PDFContinuousRenderRequest& target, bool allowPreview) const {
    if (!m_imageCache || target.key.pageIndex < 0) {
        return {};
    }
    const bool samePage =
        !m_activeSinglePageFrame.image.isNull() &&
        m_activeSinglePageFrame.key.documentToken == target.key.documentToken &&
        m_activeSinglePageFrame.key.pageIndex == target.key.pageIndex;
    const auto satisfies = [&target](const PDFContinuousCachedImage& frame) {
        return qFuzzyCompare(frame.key.devicePixelRatio,
                             target.key.devicePixelRatio) &&
               frame.isSufficient(target.key, target.targetPixelSize);
    };
    if (samePage && satisfies(m_activeSinglePageFrame)) {
        return m_activeSinglePageFrame;
    }
    const auto cached =
        m_imageCache->findCompatible(target.key, target.targetPixelSize);
    if (satisfies(cached)) {
        return cached;
    }
    return allowPreview ? (samePage ? m_activeSinglePageFrame : cached)
                        : PDFContinuousCachedImage{};
}

void PDFContinuousCanvas::setSinglePageTargetZoom(double zoom) {
    m_singlePageTargetZoom = zoom;
}

bool PDFContinuousCanvas::isSinglePageFrameReady() const {
    return isSinglePageLayout() && m_renderingEnabled && !m_suspended &&
           (!m_singlePageTargetZoom ||
            qFuzzyCompare(*m_singlePageTargetZoom,
                          m_blueprint->layoutOptions().zoom)) &&
           !singlePageImage(singlePageRasterRequest(devicePixelRatioF()), false)
                .image.isNull();
}

void PDFContinuousCanvas::requestSinglePageRender(qreal dpr) {
    const auto target = singlePageRasterRequest(dpr);
    if (target.key.pageIndex < 0 || target.targetPixelSize.isEmpty()) {
        m_renderScheduler->requestPages({}, {});
        return;
    }
    const QSet<int> visible{target.key.pageIndex};
    m_imageCache->setRetainedPages(target.key.documentToken, visible);
    const auto ready = singlePageImage(target, false);
    if (!ready.image.isNull() || m_failedRenders.contains(target.key)) {
        if (!ready.image.isNull()) {
            m_activeSinglePageFrame = ready;
        }
        m_renderScheduler->requestPages({}, visible);
    } else {
        m_renderScheduler->requestPages({target}, visible);
    }
}

void PDFContinuousCanvas::requestVisiblePageRenders(qreal dpr) {
    if (!m_renderingEnabled || m_suspended || !m_blueprint ||
        !m_renderScheduler || !m_imageCache || !std::isfinite(dpr) ||
        dpr <= 0) {
        return;
    }
    if (isSinglePageLayout()) {
        requestSinglePageRender(dpr);
        return;
    }
    const QRectF viewport = viewportRectInDocument();
    const auto range = visiblePageRange();
    const bool prefetch = !m_zooming && !m_fastScrolling;
    const QRectF candidateRect = viewport.adjusted(0, prefetch ? -height() : 0,
                                                   0, prefetch ? height() : 0);
    const auto candidates = visiblePageRange(prefetch ? height() : 0);
    QSet<int> visible;
    if (range.first >= 0) {
        for (int page = range.first; page <= range.second; ++page) {
            if (m_blueprint->pageContentRect(page).intersects(viewport)) {
                visible.insert(page);
            }
        }
    }
    m_imageCache->setRetainedPages(m_renderScheduler->documentToken(), visible);
    const qint64 pageBudget = std::min(
        PDFContinuousRenderPolicy::singleImageBytes,
        m_imageCache->maxCostBytes() / std::max(1, int(visible.size())));
    const double density = m_blueprint->layoutOptions().zoom * dpr;
    qint64 reservedVisible = 0;
    for (int page : visible) {
        const auto target = rasterRequest(page, dpr, pageBudget, density);
        const auto cached =
            m_imageCache->findCompatible(target.key, target.targetPixelSize);
        reservedVisible += std::max(
            PDFContinuousRenderPolicy::imageBytes(target.targetPixelSize),
            cached.image.isNull() ? qint64(0) : cached.image.sizeInBytes());
    }
    const int preloadCount = std::max(
        1, candidates.second - candidates.first + 1 - int(visible.size()));
    const qint64 preloadBudget = std::min(
        pageBudget,
        std::max(qint64(0), m_imageCache->maxCostBytes() - reservedVisible) /
            preloadCount);
    QVector<PDFContinuousRenderRequest> requests;
    QSet<int> oversizedPages;
    QSet<int> retained = visible;
    for (auto it = m_admittedRefinements.begin();
         it != m_admittedRefinements.end();) {
        if (!visible.contains(it.key())) {
            it = m_admittedRefinements.erase(it);
        } else {
            ++it;
        }
    }
    for (int page = candidates.first; page >= 0 && page <= candidates.second;
         ++page) {
        const auto* geometry = m_blueprint->pageGeometry(page);
        if (!geometry || !geometry->contentRect.intersects(candidateRect)) {
            continue;
        }
        const bool onScreen = visible.contains(page);
        if (!onScreen && !prefetch) {
            continue;
        }
        const qint64 budget = onScreen ? pageBudget : preloadBudget;
        if (budget < 36) {
            continue;
        }
        auto request = rasterRequest(page, dpr, budget, density);
        auto cached =
            m_imageCache->findCompatible(request.key, request.targetPixelSize);
        const bool oversized = onScreen && !cached.image.isNull() &&
                               cached.image.sizeInBytes() > pageBudget;
        if (m_failedRenders.contains(request.key)) {
            if (oversized) {
                retained.remove(page);
            }
            continue;
        }
        if (oversized) {
            oversizedPages.insert(page);
        }
        if (cached.isSufficient(request.key, request.targetPixelSize) &&
            !oversized) {
            continue;
        }
        if (m_zooming && !oversized && m_refinementDue) {
            m_admittedRefinements.insert(page, request);
        }
        if (m_zooming && !oversized && m_admittedRefinements.contains(page)) {
            request = m_admittedRefinements.value(page);
        } else if (m_zooming && !oversized) {
            if (!cached.image.isNull()) {
                continue;
            }
            request =
                rasterRequest(page, dpr, pageBudget, std::min(density, 1.0));
        }
        request.visible = onScreen;
        const QPointF distance =
            geometry->contentRect.center() - viewport.center();
        const double magnitude = std::hypot(distance.x(), distance.y());
        const int band = oversized ? 0 : cached.image.isNull() ? 1 : 2;
        const bool forward =
            QPointF::dotProduct(distance, m_scrollDirection) >= 0;
        request.priority = (onScreen  ? band
                            : forward ? 3
                                      : 4) *
                               1000000 +
                           int(std::min(999999.0, magnitude));
        requests.push_back(request);
    }
    if (!oversizedPages.isEmpty()) {
        // Free each visible page's fair share before admitting missing pages.
        requests.erase(std::remove_if(requests.begin(), requests.end(),
                                      [&oversizedPages](const auto& request) {
                                          return !oversizedPages.contains(
                                              request.key.pageIndex);
                                      }),
                       requests.end());
    }
    m_imageCache->setRetainedPages(m_renderScheduler->documentToken(),
                                   retained);
    m_refinementDue = false;
    m_renderScheduler->requestPages(requests, visible);
}

void PDFContinuousCanvas::setSearchResults(
    const QHash<int, QList<SearchResult>>& resultsByPage) {
    m_searchResultsByPage = resultsByPage;
    update();
}

void PDFContinuousCanvas::clearSearchHighlights() {
    m_searchResultsByPage.clear();
    update();
}

void PDFContinuousCanvas::setEvidenceHighlights(
    const QVector<Rag::EvidenceHighlightRequest>& highlights) {
    m_evidenceHighlights = highlights;
    update();
}

void PDFContinuousCanvas::clearEvidenceHighlights() {
    m_evidenceHighlights.clear();
    update();
}

void PDFContinuousCanvas::setAnnotations(
    const QHash<int, QList<PDFAnnotation>>& annotationsByPage) {
    m_annotationsByPage = annotationsByPage;
    update();
}

void PDFContinuousCanvas::clearAnnotationOverlays() {
    m_annotationsByPage.clear();
    update();
}

void PDFContinuousCanvas::setAnnotationTool(AnnotationType tool) {
    m_annotationTool = tool;
    m_annotationMode = true;
    m_isSelectingText = false;
    m_selection.reset();
    update();
}

void PDFContinuousCanvas::setAnnotationMode(bool enabled) {
    m_annotationMode = enabled;
    if (!enabled) {
        m_isCreatingAnnotation = false;
        m_annotationStart.reset();
        m_annotationEnd.reset();
    }
    setCursor(enabled ? Qt::CrossCursor : Qt::ArrowCursor);
    update();
}

void PDFContinuousCanvas::setAnnotationColor(const QColor& color) {
    m_annotationColor = color;
}

void PDFContinuousCanvas::setAnnotationOpacity(double opacity) {
    m_annotationOpacity = qBound(0.1, opacity, 1.0);
}

void PDFContinuousCanvas::setAnnotationLineWidth(double width) {
    m_annotationLineWidth = qMax(1.0, width);
}

void PDFContinuousCanvas::setAnnotationFont(const QString& family, int size) {
    m_annotationFontFamily = family;
    m_annotationFontSize = size;
}

bool PDFContinuousCanvas::hasTextSelection() const {
    return m_selection && !selectedText().isEmpty();
}

bool PDFContinuousCanvas::copySelectedText() {
    if (isSinglePageLayout() && !isSinglePageFrameReady()) {
        return false;
    }
    const QString text = selectedText();
    if (text.isEmpty()) {
        return false;
    }

    if (QClipboard* clipboard = QApplication::clipboard()) {
        clipboard->setText(text);
        return true;
    }
    return false;
}

QRectF PDFContinuousCanvas::viewportRectInDocument() const {
    if (!m_blueprint) {
        return QRectF();
    }

    return QRectF(QPointF(m_contentOffsetX, m_contentOffsetY),
                  QSizeF(width(), height()));
}

QPair<int, int> PDFContinuousCanvas::visiblePageRange(
    qreal preloadMargin) const {
    if (!m_blueprint || m_blueprint->isEmpty()) {
        return {-1, -1};
    }

    const QRectF visibleRect = viewportRectInDocument().adjusted(
        0.0, -preloadMargin, 0.0, preloadMargin);
    int first = -1;
    int last = -1;

    for (int i : m_blueprint->laidOutPageIndices()) {
        const PDFPageGeometry* geometry = m_blueprint->pageGeometry(i);
        if (!geometry) {
            continue;
        }
        if (geometry->contentRect.intersects(visibleRect)) {
            if (first < 0) {
                first = i;
            }
            last = i;
        } else if (m_blueprint->layoutOptions().layoutType ==
                       PDFLayoutType::Single &&
                   geometry->contentRect.top() > visibleRect.bottom()) {
            break;
        }
    }

    return {first, last};
}

int PDFContinuousCanvas::currentPageCandidate(int previousPage) const {
    if (!m_blueprint) {
        return -1;
    }
    return m_blueprint->currentPageForViewport(viewportRectInDocument(),
                                               previousPage);
}

QPointF PDFContinuousCanvas::viewportToDocument(
    const QPointF& viewportPoint) const {
    if (!m_blueprint) {
        return QPointF();
    }
    return m_coordinateMapper.viewportToDocument(viewportPoint);
}

QPointF PDFContinuousCanvas::documentToViewport(
    const QPointF& documentPoint) const {
    if (!m_blueprint) {
        return QPointF();
    }
    return m_coordinateMapper.documentToViewport(documentPoint);
}

std::optional<PDFPageHit> PDFContinuousCanvas::hitTestViewportPoint(
    const QPointF& viewportPoint) const {
    if (!m_blueprint) {
        return std::nullopt;
    }
    return m_coordinateMapper.hitTestViewport(viewportPoint);
}

const Poppler::Link* PDFContinuousCanvas::linkAtViewportPoint(
    const QPointF& viewportPoint) const {
    const auto hit = hitTestViewportPoint(viewportPoint);
    if (!hit || !m_document) {
        return nullptr;
    }

    loadPageLinks(hit->pageIndex);
    const auto it = m_pageLinks.find(hit->pageIndex);
    if (it == m_pageLinks.end()) {
        return nullptr;
    }

    const QPointF linkPoint = linkPointForHit(*hit);
    for (const std::unique_ptr<Poppler::Link>& link : it->second) {
        if (link && link->linkArea().contains(linkPoint)) {
            return link.get();
        }
    }
    return nullptr;
}

void PDFContinuousCanvas::paintEvent(QPaintEvent* event) {
    QPainter painter(this);
    painter.fillRect(event->rect(), canvasBackgroundColor());
    if (!m_blueprint || m_blueprint->isEmpty()) {
        return;
    }

    const auto range = visiblePageRange();
    if (range.first < 0 || range.second < 0) {
        return;
    }

    painter.setRenderHint(QPainter::Antialiasing, true);
    int previewPages = 0;
    QElapsedTimer paintTimer;
    paintTimer.start();
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
    const QRectF documentViewport = viewportRectInDocument();
    const bool singlePage = isSinglePageLayout();
    const auto& pages = m_blueprint->laidOutPageIndices();
    const auto first =
        std::lower_bound(pages.cbegin(), pages.cend(), range.first);
    for (auto it = first; it != pages.cend() && *it <= range.second; ++it) {
        const int i = *it;
        const PDFPageGeometry* geometry = m_blueprint->pageGeometry(i);
        if (!geometry || !geometry->contentRect.intersects(documentViewport)) {
            continue;
        }

        const QRectF viewportRect =
            QRectF(documentToViewport(geometry->contentRect.topLeft()),
                   geometry->contentRect.size());
        painter.fillRect(viewportRect.adjusted(4, 4, 4, 4),
                         canvasShadowColor());
        painter.fillRect(viewportRect, canvasPageColor());
        if (m_imageCache) {
            const PDFContinuousRenderKey key =
                renderKeyForPage(i, devicePixelRatioF());
            const QSize target(
                qCeil(viewportRect.width() * devicePixelRatioF()),
                qCeil(viewportRect.height() * devicePixelRatioF()));
            const auto cached =
                singlePage
                    ? singlePageImage(
                          singlePageRasterRequest(devicePixelRatioF()), true)
                    : m_imageCache->findCompatible(key, target);
            if (!cached.image.isNull()) {
                previewPages += !cached.isSufficient(key, target);
                const int rotation =
                    ((key.rotation - cached.key.rotation) % 360 + 360) % 360;
                QSizeF sourceRect = viewportRect.size();
                if (rotation % 180 != 0) {
                    sourceRect.transpose();
                }
                painter.save();
                painter.translate(viewportRect.center());
                painter.rotate(rotation);
                painter.drawImage(
                    QRectF(-sourceRect.width() / 2, -sourceRect.height() / 2,
                           sourceRect.width(), sourceRect.height()),
                    cached.image);
                painter.restore();
            } else {
                const bool failed = std::any_of(
                    m_failedRenders.cbegin(), m_failedRenders.cend(),
                    [&key](const auto& failedKey) {
                        return failedKey.documentToken == key.documentToken &&
                               failedKey.pageIndex == key.pageIndex;
                    });
                painter.setPen(STYLE.textSecondaryColor());
                painter.drawText(
                    viewportRect, Qt::AlignCenter,
                    failed
                        ? QStringLiteral("Failed to render page %1").arg(i + 1)
                        : QStringLiteral("Loading page %1").arg(i + 1));
            }
        } else {
            painter.setPen(STYLE.textSecondaryColor());
            painter.drawText(viewportRect, Qt::AlignCenter,
                             QStringLiteral("Page %1").arg(i + 1));
        }
        drawSearchHighlights(painter, i, *geometry);
        drawEvidenceHighlights(painter, i, *geometry);
        drawAnnotationOverlays(painter, i, *geometry);
        drawTextSelection(painter, i);
        painter.setPen(QPen(STYLE.borderColor(), 1.0));
        painter.drawRect(viewportRect);
    }
    emit framePainted(paintTimer.nsecsElapsed(), previewPages);
}

void PDFContinuousCanvas::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    updateVisibleRangeSignals();
    requestVisiblePageRenders(devicePixelRatioF());
}

void PDFContinuousCanvas::hideEvent(QHideEvent* event) {
    const bool enabled = m_renderingEnabled;
    setRenderingEnabled(false);
    m_renderingEnabled = enabled;
    m_suspended = true;
    QWidget::hideEvent(event);
}

void PDFContinuousCanvas::showEvent(QShowEvent* event) {
    m_suspended = false;
    QWidget::showEvent(event);
    requestVisiblePageRenders(devicePixelRatioF());
}

bool PDFContinuousCanvas::event(QEvent* event) {
    const qreal currentDevicePixelRatio = devicePixelRatioF();
    if (!qFuzzyCompare(m_lastDevicePixelRatio, currentDevicePixelRatio)) {
        m_lastDevicePixelRatio = currentDevicePixelRatio;
        requestVisiblePageRenders(currentDevicePixelRatio);
        update();
    }
    return QWidget::event(event);
}

void PDFContinuousCanvas::mouseMoveEvent(QMouseEvent* event) {
    if (m_isCreatingAnnotation) {
        const auto hit = hitTestViewportPoint(event->position());
        if (hit && hit->insidePage && m_annotationStart &&
            hit->pageIndex == m_annotationStart->pageIndex) {
            m_annotationEnd = hit;
            update();
        }
        return;
    }

    if (m_isSelectingText) {
        const auto hit = hitTestViewportPoint(event->position());
        if (hit && hit->insidePage && m_selection &&
            hit->pageIndex == m_selection->pageIndex) {
            m_selection->end = {m_coordinateMapper.pageToOriginalTopLeft(
                hit->pageIndex, hit->pagePoint)};
            update();
        }
        QWidget::mouseMoveEvent(event);
        return;
    }

    const auto hit = hitTestViewportPoint(event->position());
    const Poppler::Link* link = linkAtViewportPoint(event->position());
    const int linkPage = hit ? hit->pageIndex : -1;
    if (m_annotationMode) {
        setCursor(Qt::CrossCursor);
    } else if (link) {
        setCursor(Qt::PointingHandCursor);
    } else if (textBoxAtViewportPoint(event->position())) {
        setCursor(Qt::IBeamCursor);
    } else {
        setCursor(Qt::ArrowCursor);
    }
    if (link != m_hoveredLink || linkPage != m_hoveredLinkPage) {
        m_hoveredLink = link;
        m_hoveredLinkPage = link ? linkPage : -1;
        emit linkHovered(m_hoveredLinkPage, m_hoveredLink);
    }
    QWidget::mouseMoveEvent(event);
}

void PDFContinuousCanvas::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Escape) {
        m_isCreatingAnnotation = false;
        m_annotationStart.reset();
        m_annotationEnd.reset();
        m_isSelectingText = false;
        update();
        event->accept();
        return;
    }
    QWidget::keyPressEvent(event);
}

void PDFContinuousCanvas::mousePressEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton) {
        setFocus(Qt::MouseFocusReason);
        const auto hit = hitTestViewportPoint(event->position());
        if (m_annotationMode && hit && hit->insidePage) {
            LOG_DEBUG(
                "[annotation] begin placement page={} tool={} point=({}, {})",
                hit->pageIndex, static_cast<int>(m_annotationTool),
                hit->pagePoint.x(), hit->pagePoint.y());
            m_isCreatingAnnotation = true;
            m_annotationStart = hit;
            m_annotationEnd = hit;
            update();
            return;
        }
        const Poppler::Link* link = linkAtViewportPoint(event->position());
        if (link && hit) {
            emit linkClicked(hit->pageIndex, link);
            emitTypedLinkClicked(link);
        } else if (hit) {
            if (hit->insidePage &&
                (!isSinglePageLayout() || isSinglePageFrameReady())) {
                m_isSelectingText = true;
                const pdf::coord::PagePointPt point{
                    m_coordinateMapper.pageToOriginalTopLeft(hit->pageIndex,
                                                             hit->pagePoint)};
                m_selection = Selection{hit->pageIndex, point, point};
                update();
            }
            emit pageClicked(hit->pageIndex, hit->pagePoint);
        } else {
            m_selection.reset();
            update();
        }
    }
    QWidget::mousePressEvent(event);
}

void PDFContinuousCanvas::mouseReleaseEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton && m_isCreatingAnnotation) {
        const auto hit = hitTestViewportPoint(event->position());
        if (hit && hit->insidePage && m_annotationStart &&
            hit->pageIndex == m_annotationStart->pageIndex) {
            m_annotationEnd = hit;
            const QRectF normalizedRect =
                annotationRectInNormalizedCoordinates(hit->pageIndex);
            if (!normalizedRect.isEmpty()) {
                LOG_DEBUG(
                    "[annotation] placement requested page={} tool={} "
                    "rect=({}, {}, {}, {})",
                    hit->pageIndex, static_cast<int>(m_annotationTool),
                    normalizedRect.x(), normalizedRect.y(),
                    normalizedRect.width(), normalizedRect.height());
                emit annotationPlacementRequested(
                    hit->pageIndex, m_annotationTool, normalizedRect);
            }
        }
        m_isCreatingAnnotation = false;
        m_annotationStart.reset();
        m_annotationEnd.reset();
        update();
        return;
    }

    if (event->button() == Qt::LeftButton && m_isSelectingText) {
        const auto hit = hitTestViewportPoint(event->position());
        if (hit && hit->insidePage && m_selection &&
            hit->pageIndex == m_selection->pageIndex) {
            m_selection->end = {m_coordinateMapper.pageToOriginalTopLeft(
                hit->pageIndex, hit->pagePoint)};
        }
        m_isSelectingText = false;
        update();
    }
    QWidget::mouseReleaseEvent(event);
}

QRectF PDFContinuousCanvas::annotationRectInNormalizedCoordinates(
    int pageIndex) const {
    if (!m_annotationStart || !m_annotationEnd || !m_blueprint ||
        m_annotationStart->pageIndex != pageIndex ||
        m_annotationEnd->pageIndex != pageIndex) {
        return QRectF();
    }

    QRectF displayRect(m_annotationStart->pagePoint,
                       m_annotationEnd->pagePoint);
    displayRect = displayRect.normalized();
    if (displayRect.width() < 2.0 && displayRect.height() < 2.0) {
        displayRect = QRectF(m_annotationStart->pagePoint - QPointF(12.0, 12.0),
                             QSizeF(24.0, 24.0));
    }

    const bool textAnnotation = m_annotationTool == AnnotationType::Highlight ||
                                m_annotationTool == AnnotationType::Underline ||
                                m_annotationTool == AnnotationType::StrikeOut;
    if (!textAnnotation) {
        return m_coordinateMapper.pageRectToNormalizedOriginal(pageIndex,
                                                               displayRect);
    }

    const QRectF selectedPage =
        m_coordinateMapper.pageRectToOriginalTopLeft(pageIndex, displayRect);
    loadPageText(pageIndex);
    const auto it = m_pageText.find(pageIndex);
    if (it == m_pageText.end()) {
        return m_coordinateMapper.pageRectToNormalizedOriginal(pageIndex,
                                                               displayRect);
    }

    QRectF textBounds;
    bool foundText = false;
    for (const auto& textBox : it->second) {
        if (!textBox || !textBox->boundingBox().intersects(selectedPage)) {
            continue;
        }
        textBounds = foundText ? textBounds.united(textBox->boundingBox())
                               : textBox->boundingBox();
        foundText = true;
    }
    return foundText ? m_coordinateMapper.originalTopLeftRectToNormalized(
                           pageIndex, textBounds)
                     : m_coordinateMapper.pageRectToNormalizedOriginal(
                           pageIndex, displayRect);
}

void PDFContinuousCanvas::loadPageLinks(int pageIndex) const {
    if (m_pageLinks.contains(pageIndex) || !m_document || pageIndex < 0 ||
        pageIndex >= m_document->numPages()) {
        return;
    }

    std::unique_ptr<Poppler::Page> page(m_document->page(pageIndex));
    if (!page) {
        m_pageLinks.emplace(pageIndex,
                            std::vector<std::unique_ptr<Poppler::Link>>{});
        return;
    }
    m_pageLinks.emplace(pageIndex, page->links());
}

void PDFContinuousCanvas::loadPageText(int pageIndex) const {
    if (m_pageText.contains(pageIndex) || !m_document || pageIndex < 0 ||
        pageIndex >= m_document->numPages()) {
        return;
    }

    std::unique_ptr<Poppler::Page> page(m_document->page(pageIndex));
    if (!page) {
        m_pageText.emplace(pageIndex,
                           std::vector<std::unique_ptr<Poppler::TextBox>>{});
        return;
    }
    m_pageText.emplace(pageIndex, page->textList());
}

QString PDFContinuousCanvas::selectedText() const {
    if (!m_selection) {
        return QString();
    }

    const int pageIndex = m_selection->pageIndex;
    const QRectF selection =
        QRectF(m_selection->start.value, m_selection->end.value).normalized();
    if (selection.isEmpty()) {
        return QString();
    }

    loadPageText(pageIndex);
    const auto it = m_pageText.find(pageIndex);
    if (it == m_pageText.end()) {
        return QString();
    }

    QString result;
    qreal previousTop = 0.0;
    qreal previousHeight = 0.0;
    bool hasPrevious = false;
    for (const std::unique_ptr<Poppler::TextBox>& textBox : it->second) {
        if (!textBox || !textBox->boundingBox().intersects(selection)) {
            continue;
        }

        const QRectF box = textBox->boundingBox();
        if (hasPrevious) {
            const qreal lineThreshold = qMax(previousHeight, box.height());
            if (qAbs(box.top() - previousTop) > lineThreshold * 0.8) {
                result += QChar('\n');
            } else if (result.endsWith(QChar('\n')) == false &&
                       !result.endsWith(QChar(' '))) {
                result += QChar(' ');
            }
        }
        result += textBox->text();
        if (textBox->hasSpaceAfter()) {
            result += QChar(' ');
        }
        previousTop = box.top();
        previousHeight = box.height();
        hasPrevious = true;
    }

    return result.trimmed();
}

bool PDFContinuousCanvas::textBoxAtViewportPoint(const QPointF& viewportPoint,
                                                 int* pageIndex) const {
    const auto hit = hitTestViewportPoint(viewportPoint);
    if (!hit || !hit->insidePage) {
        return false;
    }

    loadPageText(hit->pageIndex);
    const auto it = m_pageText.find(hit->pageIndex);
    if (it == m_pageText.end()) {
        return false;
    }

    const QPointF pagePoint = m_coordinateMapper.pageToOriginalTopLeft(
        hit->pageIndex, hit->pagePoint);
    for (const auto& textBox : it->second) {
        if (textBox && textBox->boundingBox().contains(pagePoint)) {
            if (pageIndex) {
                *pageIndex = hit->pageIndex;
            }
            return true;
        }
    }
    return false;
}

QPointF PDFContinuousCanvas::linkPointForHit(const PDFPageHit& hit) const {
    if (!m_blueprint) {
        return QPointF();
    }
    const PDFPageGeometry* geometry = m_blueprint->pageGeometry(hit.pageIndex);
    if (!geometry || geometry->originalSize.isEmpty()) {
        return QPointF();
    }

    const QPointF original =
        m_coordinateMapper.pageToOriginalTopLeft(hit.pageIndex, hit.pagePoint);
    const qreal x = original.x() / geometry->originalSize.width();
    const qreal y = original.y() / geometry->originalSize.height();
    return QPointF(std::clamp(x, qreal(0.0), qreal(1.0)),
                   std::clamp(y, qreal(0.0), qreal(1.0)));
}

void PDFContinuousCanvas::drawSearchHighlights(
    QPainter& painter, int pageIndex, const PDFPageGeometry& geometry) {
    const auto it = m_searchResultsByPage.constFind(pageIndex);
    if (it == m_searchResultsByPage.constEnd() || it.value().isEmpty()) {
        return;
    }

    painter.save();
    for (const SearchResult& result : it.value()) {
        if (!result.isValidForHighlight()) {
            continue;
        }

        const QRectF highlightRect =
            m_coordinateMapper.originalTopLeftRectToViewport(
                pageIndex, result.boundingRect);
        if (highlightRect.isEmpty()) {
            continue;
        }
        const QColor color = result.isCurrentResult ? QColor(255, 165, 0, 150)
                                                    : QColor(255, 255, 0, 100);
        painter.fillRect(highlightRect, color);
        if (result.isCurrentResult) {
            painter.setPen(QPen(color.darker(150), 2));
            painter.drawRect(highlightRect);
        }
    }

    painter.restore();
}

void PDFContinuousCanvas::drawEvidenceHighlights(
    QPainter& painter, int pageIndex, const PDFPageGeometry& geometry) {
    Q_UNUSED(geometry)
    painter.save();
    for (const Rag::EvidenceHighlightRequest& request : m_evidenceHighlights) {
        if (request.pageIndex != pageIndex) {
            continue;
        }
        for (const QRectF& rect : request.originalTopLeftRects) {
            const QRectF viewportRect =
                m_coordinateMapper.originalTopLeftRectToViewport(pageIndex,
                                                                 rect);
            if (viewportRect.isEmpty()) {
                continue;
            }
            painter.fillRect(viewportRect, request.color);
            if (request.focus) {
                painter.setPen(QPen(request.color.darker(160), 2));
                painter.drawRect(viewportRect);
            }
        }
    }
    painter.restore();
}

QRectF PDFContinuousCanvas::annotationRectToViewportRect(
    const QRectF& annotationRect, const PDFPageGeometry& geometry) const {
    return m_coordinateMapper.pageRectToViewport(
        geometry.pageIndex, m_coordinateMapper.normalizedOriginalRectToPage(
                                geometry.pageIndex, annotationRect));
}

void PDFContinuousCanvas::drawAnnotationOverlays(
    QPainter& painter, int pageIndex, const PDFPageGeometry& geometry) {
    const auto it = m_annotationsByPage.constFind(pageIndex);
    if (it == m_annotationsByPage.constEnd() || it.value().isEmpty()) {
        return;
    }

    painter.save();
    const auto projectPoint = [this, pageIndex](const QPointF& point) {
        return m_coordinateMapper.normalizedOriginalPointToViewport(pageIndex,
                                                                    point);
    };
    for (const PDFAnnotation& annotation : it.value()) {
        if (!annotation.isVisible || annotation.boundingRect.isEmpty()) {
            continue;
        }

        QColor color =
            annotation.color.isValid() ? annotation.color : Qt::yellow;
        color.setAlphaF(std::clamp(annotation.opacity, 0.0, 1.0));
        const QRectF rect =
            annotationRectToViewportRect(annotation.boundingRect, geometry);
        const qreal lineWidth = qMax(annotation.lineWidth, 1.0);
        painter.setPen(QPen(color, lineWidth));

        switch (annotation.type) {
            case AnnotationType::Highlight:
                color.setAlphaF(
                    std::clamp(annotation.opacity * 0.35, 0.0, 1.0));
                painter.fillRect(rect, color);
                break;
            case AnnotationType::Underline:
                painter.drawLine(rect.bottomLeft(), rect.bottomRight());
                break;
            case AnnotationType::StrikeOut:
                painter.drawLine(rect.left(), rect.center().y(), rect.right(),
                                 rect.center().y());
                break;
            case AnnotationType::Rectangle:
                painter.drawRect(rect);
                break;
            case AnnotationType::Circle:
                painter.drawEllipse(rect);
                break;
            case AnnotationType::Line:
            case AnnotationType::Arrow:
                painter.drawLine(projectPoint(annotation.startPoint),
                                 projectPoint(annotation.endPoint));
                break;
            case AnnotationType::Ink: {
                QPainterPath path;
                for (int i = 0; i < annotation.inkPath.size(); ++i) {
                    const QPointF point =
                        projectPoint(annotation.inkPath.at(i));
                    if (i == 0) {
                        path.moveTo(point);
                    } else {
                        path.lineTo(point);
                    }
                }
                painter.drawPath(path);
                break;
            }
            case AnnotationType::Note:
            case AnnotationType::FreeText:
            case AnnotationType::Squiggly:
                painter.drawRect(rect);
                if (!annotation.content.isEmpty()) {
                    painter.drawText(
                        rect.adjusted(4, 4, -4, -4),
                        Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap,
                        annotation.content);
                }
                break;
        }
    }
    painter.restore();
}

void PDFContinuousCanvas::drawTextSelection(QPainter& painter, int pageIndex) {
    if (!m_selection || m_selection->pageIndex != pageIndex) {
        return;
    }
    const QRectF pageSelection =
        QRectF(m_selection->start.value, m_selection->end.value).normalized();
    const QRectF viewportSelection =
        m_coordinateMapper.originalTopLeftRectToViewport(pageIndex,
                                                         pageSelection);
    if (viewportSelection.width() < 1.0 && viewportSelection.height() < 1.0) {
        return;
    }

    loadPageText(pageIndex);
    const auto it = m_pageText.find(pageIndex);
    painter.save();
    bool drewText = false;
    if (it != m_pageText.end()) {
        for (const auto& textBox : it->second) {
            if (!textBox || !textBox->boundingBox().intersects(pageSelection)) {
                continue;
            }
            painter.fillRect(m_coordinateMapper.originalTopLeftRectToViewport(
                                 pageIndex, textBox->boundingBox()),
                             QColor(64, 128, 255, 115));
            drewText = true;
        }
    }
    if (!drewText) {
        painter.fillRect(viewportSelection, QColor(64, 128, 255, 90));
    }
    painter.restore();
}

void PDFContinuousCanvas::emitTypedLinkClicked(const Poppler::Link* link) {
    if (!link) {
        return;
    }

    if (link->linkType() == Poppler::Link::Browse) {
        const auto* browseLink = static_cast<const Poppler::LinkBrowse*>(link);
        emit browseLinkClicked(browseLink->url());
    } else if (link->linkType() == Poppler::Link::Goto) {
        const auto* gotoLink = static_cast<const Poppler::LinkGoto*>(link);
        if (!gotoLink->isExternal()) {
            const int pageIndex = gotoLink->destination().pageNumber() - 1;
            emit gotoLinkClicked(pageIndex);
        }
    }
}

void PDFContinuousCanvas::updateVisibleRangeSignals() {
    const auto range = visiblePageRange();
    if (range != m_lastVisibleRange) {
        m_lastVisibleRange = range;
        emit visiblePageRangeChanged(range.first, range.second);
    }

    const int page = currentPageCandidate(m_lastCurrentPage);
    if (page != m_lastCurrentPage) {
        m_lastCurrentPage = page;
        emit currentPageCandidateChanged(page);
    }
}

PDFContinuousRenderKey PDFContinuousCanvas::renderKeyForPage(
    int pageIndex, qreal devicePixelRatio) const {
    PDFContinuousRenderKey key;
    if (m_renderScheduler) {
        key.documentToken = m_renderScheduler->documentToken();
    }
    key.pageIndex = pageIndex;
    if (m_blueprint) {
        const PDFContinuousLayoutOptions& options =
            m_blueprint->layoutOptions();
        key.zoom = options.zoom;
        key.rotation = options.rotation;
    }
    key.devicePixelRatio = devicePixelRatio;
    return key;
}
