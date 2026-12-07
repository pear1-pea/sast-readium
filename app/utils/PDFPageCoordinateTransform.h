#pragma once

#include <QPointF>
#include <QRectF>
#include <QSizeF>

namespace pdf::coord {

enum class ReaderRotation {
    Degree0 = 0,
    Degree90 = 90,
    Degree180 = 180,
    Degree270 = 270
};

struct PageMetrics {
    QSizeF defaultPageSizePt;
    ReaderRotation readerRotation = ReaderRotation::Degree0;
};

// Poppler's default page direction, including the PDF's own /Rotate.
struct PagePointPt {
    QPointF value;
};
struct PageRectPt {
    QRectF value;
};
struct RotatedPagePointPt {
    QPointF value;
};
struct RotatedPageRectPt {
    QRectF value;
};
struct NormalizedPagePoint {
    QPointF value;
};
struct NormalizedPageRect {
    QRectF value;
};
struct ViewportPointPx {
    QPointF value;
};
struct ViewportRectPx {
    QRectF value;
};

// Non-quadrant angles map to Degree0.
ReaderRotation readerRotationFromDegrees(int degrees);
QSizeF rotatedPageSizePt(const PageMetrics& metrics);

RotatedPagePointPt applyReaderRotation(PagePointPt point,
                                       const PageMetrics& metrics);
RotatedPageRectPt applyReaderRotation(PageRectPt rect,
                                      const PageMetrics& metrics);
PagePointPt removeReaderRotation(RotatedPagePointPt point,
                                 const PageMetrics& metrics);
PageRectPt removeReaderRotation(RotatedPageRectPt rect,
                                const PageMetrics& metrics);

NormalizedPagePoint pageToNormalized(PagePointPt point,
                                     const PageMetrics& metrics);
NormalizedPageRect pageToNormalized(PageRectPt rect,
                                    const PageMetrics& metrics);
PagePointPt normalizedToPage(NormalizedPagePoint point,
                             const PageMetrics& metrics);
PageRectPt normalizedToPage(NormalizedPageRect rect,
                            const PageMetrics& metrics);

// drawingRect is the actual page destination in logical pixels, independent of
// DPR.
ViewportPointPx pageToViewport(PagePointPt point, const PageMetrics& metrics,
                               const QRectF& drawingRect);
ViewportRectPx pageToViewport(PageRectPt rect, const PageMetrics& metrics,
                              const QRectF& drawingRect);
PagePointPt viewportToPage(ViewportPointPx point, const PageMetrics& metrics,
                           const QRectF& drawingRect);
PageRectPt viewportToPage(ViewportRectPx rect, const PageMetrics& metrics,
                          const QRectF& drawingRect);

}  // namespace pdf::coord
