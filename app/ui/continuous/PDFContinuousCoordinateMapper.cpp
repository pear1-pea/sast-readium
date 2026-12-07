#include "PDFContinuousCoordinateMapper.h"

#include "utils/PDFPageCoordinateTransform.h"

namespace {
using namespace pdf::coord;

PageMetrics pageMetrics(const PDFPageGeometry& geometry,
                        const PDFContinuousBlueprint& blueprint) {
    return {geometry.originalSize,
            readerRotationFromDegrees(blueprint.layoutOptions().rotation)};
}

QRectF localDrawingRect(const PDFPageGeometry& geometry) {
    return {QPointF(), geometry.contentRect.size()};
}

// Legacy PDF-space helpers use the bottom-left origin, unlike Poppler search.
QPointF flipPageY(const QPointF& point, const QSizeF& pageSize) {
    return {point.x(), pageSize.height() - point.y()};
}

QRectF flipPageY(const QRectF& rect, const QSizeF& pageSize) {
    if (rect.isEmpty()) {
        return {};
    }
    return {flipPageY(rect.bottomLeft(), pageSize), rect.size()};
}

}  // namespace

void PDFContinuousCoordinateMapper::setBlueprint(
    std::shared_ptr<const PDFContinuousBlueprint> blueprint) {
    m_blueprint = std::move(blueprint);
}

void PDFContinuousCoordinateMapper::setContentOffset(const QPointF& offset) {
    m_contentOffset = offset;
}

QPointF PDFContinuousCoordinateMapper::viewportToDocument(
    const QPointF& point) const {
    return m_blueprint ? m_blueprint->viewportToDocument(point, m_contentOffset)
                       : QPointF();
}

QPointF PDFContinuousCoordinateMapper::documentToViewport(
    const QPointF& point) const {
    return m_blueprint ? m_blueprint->documentToViewport(point, m_contentOffset)
                       : QPointF();
}

std::optional<PDFPageHit> PDFContinuousCoordinateMapper::hitTestViewport(
    const QPointF& point) const {
    return m_blueprint ? m_blueprint->hitTest(viewportToDocument(point))
                       : std::nullopt;
}

const PDFPageGeometry* PDFContinuousCoordinateMapper::geometryForPage(
    int pageIndex) const {
    return m_blueprint ? m_blueprint->pageGeometry(pageIndex) : nullptr;
}

QPointF PDFContinuousCoordinateMapper::pageToOriginalTopLeft(
    int pageIndex, const QPointF& point) const {
    const auto* geometry = geometryForPage(pageIndex);
    if (!geometry) {
        return {};
    }
    return viewportToPage(ViewportPointPx{point},
                          pageMetrics(*geometry, *m_blueprint),
                          localDrawingRect(*geometry))
        .value;
}

QPointF PDFContinuousCoordinateMapper::originalTopLeftToPage(
    int pageIndex, const QPointF& point) const {
    const auto* geometry = geometryForPage(pageIndex);
    if (!geometry) {
        return {};
    }
    return pageToViewport(PagePointPt{point},
                          pageMetrics(*geometry, *m_blueprint),
                          localDrawingRect(*geometry))
        .value;
}

QPointF PDFContinuousCoordinateMapper::pageToPdf(int pageIndex,
                                                 const QPointF& point) const {
    const auto* geometry = geometryForPage(pageIndex);
    if (!geometry || geometry->originalSize.isEmpty()) {
        return {};
    }
    return flipPageY(pageToOriginalTopLeft(pageIndex, point),
                     geometry->originalSize);
}

QPointF PDFContinuousCoordinateMapper::pdfToPage(int pageIndex,
                                                 const QPointF& point) const {
    const auto* geometry = geometryForPage(pageIndex);
    if (!geometry) {
        return {};
    }
    return originalTopLeftToPage(pageIndex,
                                 flipPageY(point, geometry->originalSize));
}

QRectF PDFContinuousCoordinateMapper::pageRectToPdf(int pageIndex,
                                                    const QRectF& rect) const {
    const auto* geometry = geometryForPage(pageIndex);
    if (!geometry) {
        return {};
    }
    return flipPageY(pageRectToOriginalTopLeft(pageIndex, rect),
                     geometry->originalSize);
}

QRectF PDFContinuousCoordinateMapper::pdfRectToNormalizedOriginal(
    int pageIndex, const QRectF& rect) const {
    const auto* geometry = geometryForPage(pageIndex);
    if (!geometry) {
        return {};
    }
    return originalTopLeftRectToNormalized(
        pageIndex, flipPageY(rect, geometry->originalSize));
}

QRectF PDFContinuousCoordinateMapper::pageRectToOriginalTopLeft(
    int pageIndex, const QRectF& rect) const {
    const auto* geometry = geometryForPage(pageIndex);
    if (!geometry) {
        return {};
    }
    return viewportToPage(ViewportRectPx{rect},
                          pageMetrics(*geometry, *m_blueprint),
                          localDrawingRect(*geometry))
        .value;
}

QRectF PDFContinuousCoordinateMapper::originalTopLeftRectToPage(
    int pageIndex, const QRectF& rect) const {
    const auto* geometry = geometryForPage(pageIndex);
    if (!geometry) {
        return {};
    }
    return pageToViewport(PageRectPt{rect},
                          pageMetrics(*geometry, *m_blueprint),
                          localDrawingRect(*geometry))
        .value;
}

QRectF PDFContinuousCoordinateMapper::originalTopLeftRectToNormalized(
    int pageIndex, const QRectF& rect) const {
    const auto* geometry = geometryForPage(pageIndex);
    if (!geometry) {
        return {};
    }
    return pageToNormalized(PageRectPt{rect},
                            pageMetrics(*geometry, *m_blueprint))
        .value;
}

QRectF PDFContinuousCoordinateMapper::originalTopLeftRectToViewport(
    int pageIndex, const QRectF& rect) const {
    const auto* geometry = geometryForPage(pageIndex);
    if (!geometry) {
        return {};
    }
    const QRectF drawingRect(
        documentToViewport(geometry->contentRect.topLeft()),
        geometry->contentRect.size());
    return pageToViewport(PageRectPt{rect},
                          pageMetrics(*geometry, *m_blueprint), drawingRect)
        .value;
}

QRectF PDFContinuousCoordinateMapper::pageRectToViewport(
    int pageIndex, const QRectF& rect) const {
    const auto* geometry = geometryForPage(pageIndex);
    if (!geometry) {
        return {};
    }
    return {
        documentToViewport(geometry->contentRect.topLeft() + rect.topLeft()),
        rect.size()};
}

QRectF PDFContinuousCoordinateMapper::pdfRectToViewport(
    int pageIndex, const QRectF& rect) const {
    const auto* geometry = geometryForPage(pageIndex);
    if (!geometry) {
        return {};
    }
    return originalTopLeftRectToViewport(
        pageIndex, flipPageY(rect, geometry->originalSize));
}

QPointF PDFContinuousCoordinateMapper::normalizedOriginalPointToViewport(
    int pageIndex, const QPointF& point) const {
    const auto* geometry = geometryForPage(pageIndex);
    if (!geometry) {
        return {};
    }
    const auto metrics = pageMetrics(*geometry, *m_blueprint);
    const QRectF drawingRect(
        documentToViewport(geometry->contentRect.topLeft()),
        geometry->contentRect.size());
    return pageToViewport(normalizedToPage(NormalizedPagePoint{point}, metrics),
                          metrics, drawingRect)
        .value;
}

QRectF PDFContinuousCoordinateMapper::normalizedOriginalRectToPage(
    int pageIndex, const QRectF& rect) const {
    const auto* geometry = geometryForPage(pageIndex);
    if (!geometry) {
        return {};
    }
    const auto metrics = pageMetrics(*geometry, *m_blueprint);
    return pageToViewport(normalizedToPage(NormalizedPageRect{rect}, metrics),
                          metrics, localDrawingRect(*geometry))
        .value;
}

QRectF PDFContinuousCoordinateMapper::pageRectToNormalizedOriginal(
    int pageIndex, const QRectF& rect) const {
    return originalTopLeftRectToNormalized(
        pageIndex, pageRectToOriginalTopLeft(pageIndex, rect));
}
