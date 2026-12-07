#include "PDFPageCoordinateTransform.h"

#include <cmath>

namespace pdf::coord {
namespace {

bool validSize(const QSizeF& size) {
    return size.width() > 0 && size.height() > 0 &&
           std::isfinite(size.width()) && std::isfinite(size.height());
}

bool validDrawingRect(const QRectF& rect) {
    return validSize(rect.size()) && std::isfinite(rect.x()) &&
           std::isfinite(rect.y());
}

QPointF divideBySize(const QPointF& point, const QSizeF& size) {
    return {point.x() / size.width(), point.y() / size.height()};
}

QPointF multiplyBySize(const QPointF& point, const QSizeF& size) {
    return {point.x() * size.width(), point.y() * size.height()};
}

template <typename MapPoint>
QRectF mapRect(const QRectF& rect, MapPoint mapPoint) {
    if (rect.isEmpty()) {
        return {};
    }
    // Opposite corners still bound the rectangle after quadrant rotation.
    return QRectF(mapPoint(rect.topLeft()), mapPoint(rect.bottomRight()))
        .normalized();
}

}  // namespace

ReaderRotation readerRotationFromDegrees(int degrees) {
    const int wrapped = (degrees % 360 + 360) % 360;
    return wrapped % 90 == 0 ? static_cast<ReaderRotation>(wrapped)
                             : ReaderRotation::Degree0;
}

QSizeF rotatedPageSizePt(const PageMetrics& metrics) {
    const QSizeF size = metrics.defaultPageSizePt;
    if (!validSize(size)) {
        return {};
    }
    return metrics.readerRotation == ReaderRotation::Degree90 ||
                   metrics.readerRotation == ReaderRotation::Degree270
               ? QSizeF(size.height(), size.width())
               : size;
}

RotatedPagePointPt applyReaderRotation(PagePointPt point,
                                       const PageMetrics& metrics) {
    const QSizeF size = metrics.defaultPageSizePt;
    if (!validSize(size)) {
        return {};
    }
    const qreal x = point.value.x();
    const qreal y = point.value.y();
    switch (metrics.readerRotation) {
        case ReaderRotation::Degree90:
            return {{size.height() - y, x}};
        case ReaderRotation::Degree180:
            return {{size.width() - x, size.height() - y}};
        case ReaderRotation::Degree270:
            return {{y, size.width() - x}};
        case ReaderRotation::Degree0:
            return {point.value};
    }
    return {};
}

RotatedPageRectPt applyReaderRotation(PageRectPt rect,
                                      const PageMetrics& metrics) {
    return {mapRect(rect.value, [&](const QPointF& point) {
        return applyReaderRotation(PagePointPt{point}, metrics).value;
    })};
}

PagePointPt removeReaderRotation(RotatedPagePointPt point,
                                 const PageMetrics& metrics) {
    const QSizeF size = metrics.defaultPageSizePt;
    if (!validSize(size)) {
        return {};
    }
    const qreal x = point.value.x();
    const qreal y = point.value.y();
    switch (metrics.readerRotation) {
        case ReaderRotation::Degree90:
            return {{y, size.height() - x}};
        case ReaderRotation::Degree180:
            return {{size.width() - x, size.height() - y}};
        case ReaderRotation::Degree270:
            return {{size.width() - y, x}};
        case ReaderRotation::Degree0:
            return {point.value};
    }
    return {};
}

PageRectPt removeReaderRotation(RotatedPageRectPt rect,
                                const PageMetrics& metrics) {
    return {mapRect(rect.value, [&](const QPointF& point) {
        return removeReaderRotation(RotatedPagePointPt{point}, metrics).value;
    })};
}

NormalizedPagePoint pageToNormalized(PagePointPt point,
                                     const PageMetrics& metrics) {
    return validSize(metrics.defaultPageSizePt)
               ? NormalizedPagePoint{divideBySize(point.value,
                                                  metrics.defaultPageSizePt)}
               : NormalizedPagePoint{};
}

NormalizedPageRect pageToNormalized(PageRectPt rect,
                                    const PageMetrics& metrics) {
    return {mapRect(rect.value, [&](const QPointF& point) {
        return pageToNormalized(PagePointPt{point}, metrics).value;
    })};
}

PagePointPt normalizedToPage(NormalizedPagePoint point,
                             const PageMetrics& metrics) {
    return validSize(metrics.defaultPageSizePt)
               ? PagePointPt{multiplyBySize(point.value,
                                            metrics.defaultPageSizePt)}
               : PagePointPt{};
}

PageRectPt normalizedToPage(NormalizedPageRect rect,
                            const PageMetrics& metrics) {
    return {mapRect(rect.value, [&](const QPointF& point) {
        return normalizedToPage(NormalizedPagePoint{point}, metrics).value;
    })};
}

ViewportPointPx pageToViewport(PagePointPt point, const PageMetrics& metrics,
                               const QRectF& drawingRect) {
    const QSizeF rotatedSize = rotatedPageSizePt(metrics);
    if (rotatedSize.isEmpty() || !validDrawingRect(drawingRect)) {
        return {};
    }
    const QPointF rotated = applyReaderRotation(point, metrics).value;
    return {
        drawingRect.topLeft() +
        multiplyBySize(divideBySize(rotated, rotatedSize), drawingRect.size())};
}

ViewportRectPx pageToViewport(PageRectPt rect, const PageMetrics& metrics,
                              const QRectF& drawingRect) {
    return {mapRect(rect.value, [&](const QPointF& point) {
        return pageToViewport(PagePointPt{point}, metrics, drawingRect).value;
    })};
}

PagePointPt viewportToPage(ViewportPointPx point, const PageMetrics& metrics,
                           const QRectF& drawingRect) {
    const QSizeF rotatedSize = rotatedPageSizePt(metrics);
    if (rotatedSize.isEmpty() || !validDrawingRect(drawingRect)) {
        return {};
    }
    const QPointF relativePoint = point.value - drawingRect.topLeft();
    const QPointF rotated = multiplyBySize(
        divideBySize(relativePoint, drawingRect.size()), rotatedSize);
    return removeReaderRotation(RotatedPagePointPt{rotated}, metrics);
}

PageRectPt viewportToPage(ViewportRectPx rect, const PageMetrics& metrics,
                          const QRectF& drawingRect) {
    return {mapRect(rect.value, [&](const QPointF& point) {
        return viewportToPage(ViewportPointPx{point}, metrics, drawingRect)
            .value;
    })};
}

}  // namespace pdf::coord
