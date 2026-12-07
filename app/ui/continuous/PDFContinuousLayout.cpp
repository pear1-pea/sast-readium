#include "PDFContinuousLayout.h"

#include <QtGlobal>

#include <utils/PDFPageCoordinateTransform.h>
#include <algorithm>
#include <limits>

void PDFContinuousLayout::clear() {
    m_pages.clear();
    m_laidOutPageIndices.clear();
    m_documentPageCount = 0;
    m_documentSize = QSizeF();
}

bool PDFContinuousLayout::isEmpty() const { return m_pages.isEmpty(); }

int PDFContinuousLayout::pageCount() const { return m_documentPageCount; }

const QVector<int>& PDFContinuousLayout::laidOutPageIndices() const {
    return m_laidOutPageIndices;
}

void PDFContinuousLayout::rebuild(const QVector<QSizeF>& originalPageSizes,
                                  const PDFContinuousLayoutOptions& options) {
    clear();
    m_options = options;
    const auto rotation =
        pdf::coord::readerRotationFromDegrees(options.rotation);
    m_options.rotation = static_cast<int>(rotation);

    const int pageCount = originalPageSizes.size();
    m_documentPageCount = pageCount;
    const auto scaledSize = [rotation,
                             zoom = m_options.zoom](const QSizeF& size) {
        return pdf::coord::rotatedPageSizePt({size, rotation}) * zoom;
    };

    if (m_options.layoutType == PDFLayoutType::SinglePage) {
        m_documentSize = QSizeF(std::max(qreal(0.0), m_options.viewportWidth),
                                std::max(qreal(0.0), m_options.viewportHeight));
        const int pageIndex = m_options.currentPageIndex;
        if (pageIndex < 0 || pageIndex >= pageCount) {
            return;
        }

        const QSizeF& original = originalPageSizes.at(pageIndex);
        const QSizeF scaled = scaledSize(original);
        const QMarginsF& margins = m_options.documentMargins;
        const qreal paddedWidth =
            margins.left() + scaled.width() + margins.right();
        const qreal paddedHeight =
            margins.top() + scaled.height() + margins.bottom();
        m_documentSize.setWidth(std::max(m_documentSize.width(), paddedWidth));
        m_documentSize.setHeight(
            std::max(m_documentSize.height(), paddedHeight));
        const qreal x =
            margins.left() + (m_documentSize.width() - paddedWidth) / 2.0;
        const qreal y =
            margins.top() + (m_documentSize.height() - paddedHeight) / 2.0;
        const QRectF pageRect(QPointF(x, y), scaled);
        m_pages.push_back({pageIndex, original, pageRect, pageRect});
        m_laidOutPageIndices.push_back(pageIndex);
        return;
    }

    if (pageCount == 0) {
        return;
    }

    qreal maxPageWidth = 0.0;
    QVector<QSizeF> scaledSizes;
    scaledSizes.reserve(pageCount);
    for (const QSizeF& originalSize : originalPageSizes) {
        const QSizeF scaled = scaledSize(originalSize);
        scaledSizes.push_back(scaled);
        maxPageWidth = std::max(maxPageWidth, scaled.width());
    }

    const qreal availableWidth = std::max(
        qreal(0.0), m_options.viewportWidth - m_options.documentMargins.left() -
                        m_options.documentMargins.right());

    // Group pages into rows (single = one page per row).
    const QVector<QVector<int>> rows = buildRows(scaledSizes, availableWidth);

    // Layout width must accommodate the widest row's total content.
    qreal maxRowWidth = maxPageWidth;
    for (const QVector<int>& row : rows) {
        qreal rowWidth = 0.0;
        for (int idx : row) {
            rowWidth += scaledSizes.at(idx).width();
        }
        if (row.size() > 1) {
            rowWidth += m_options.columnSpacing * (row.size() - 1);
        }
        maxRowWidth = std::max(maxRowWidth, rowWidth);
    }
    const qreal layoutWidth = std::max(maxRowWidth, availableWidth);
    const qreal documentWidth = m_options.documentMargins.left() + layoutWidth +
                                m_options.documentMargins.right();

    m_pages.resize(pageCount);
    m_laidOutPageIndices.reserve(pageCount);

    qreal y = m_options.documentMargins.top();
    for (int r = 0; r < rows.size(); ++r) {
        const QVector<int>& row = rows.at(r);

        // Row width and row height (tallest page in the row).
        qreal rowWidth = 0.0;
        qreal rowHeight = 0.0;
        for (int idx : row) {
            const QSizeF& scaled = scaledSizes.at(idx);
            rowWidth += scaled.width();
            rowHeight = std::max(rowHeight, scaled.height());
        }
        if (row.size() > 1) {
            rowWidth += m_options.columnSpacing * (row.size() - 1);
        }

        // Horizontal placement of the whole row inside layoutWidth.
        qreal x = m_options.documentMargins.left();
        if (m_options.horizontalAlignment.testFlag(Qt::AlignHCenter)) {
            x += (layoutWidth - rowWidth) / 2.0;
        } else if (m_options.horizontalAlignment.testFlag(Qt::AlignRight)) {
            x += layoutWidth - rowWidth;
        }

        for (int idx : row) {
            const QSizeF& scaled = scaledSizes.at(idx);

            // Vertical alignment within the row band.
            qreal pageY = y;
            const qreal slack = rowHeight - scaled.height();
            if (m_options.verticalAlignment ==
                PDFVerticalAlignment::AlignCenter) {
                pageY += slack / 2.0;
            } else if (m_options.verticalAlignment ==
                       PDFVerticalAlignment::AlignBottom) {
                pageY += slack;
            }

            PDFPageGeometry geometry;
            geometry.pageIndex = idx;
            geometry.originalSize = originalPageSizes.at(idx);
            geometry.pageRect = QRectF(QPointF(x, pageY), scaled);
            geometry.contentRect = geometry.pageRect;
            m_pages[idx] = geometry;
            m_laidOutPageIndices.push_back(idx);

            x += scaled.width() + m_options.columnSpacing;
        }

        y += rowHeight;
        if (r != rows.size() - 1) {
            y += m_options.pageSpacing;
        }
    }

    y += m_options.documentMargins.bottom();
    m_documentSize = QSizeF(documentWidth, y);
}

QVector<QVector<int>> PDFContinuousLayout::buildRows(
    const QVector<QSizeF>& scaledSizes, qreal availableWidth) const {
    const int pageCount = scaledSizes.size();
    QVector<QVector<int>> rows;

    switch (m_options.layoutType) {
        case PDFLayoutType::Grid: {
            const int columns = std::max(1, m_options.gridColumns);
            for (int i = 0; i < pageCount; i += columns) {
                QVector<int> row;
                for (int c = 0; c < columns && i + c < pageCount; ++c) {
                    row.push_back(i + c);
                }
                rows.push_back(row);
            }
            break;
        }
        case PDFLayoutType::Spread: {
            // A page wider than half the available width spans its own row
            // (handles landscape pages mixed into a portrait document).
            const qreal halfWidth =
                availableWidth > 0.0
                    ? (availableWidth - m_options.columnSpacing) / 2.0
                    : 0.0;
            int i = 0;
            while (i < pageCount) {
                if (i == 0 && m_options.firstPageAlone) {
                    rows.push_back({0});
                    i = 1;
                    continue;
                }
                const bool wide =
                    halfWidth > 0.0 && scaledSizes.at(i).width() > halfWidth;
                if (wide) {
                    rows.push_back({i});
                    i += 1;
                } else if (i + 1 < pageCount &&
                           !(halfWidth > 0.0 &&
                             scaledSizes.at(i + 1).width() > halfWidth)) {
                    rows.push_back({i, i + 1});
                    i += 2;
                } else {
                    rows.push_back({i});
                    i += 1;
                }
            }
            break;
        }
        case PDFLayoutType::SinglePage:
            break;
        case PDFLayoutType::Single:
        default:
            for (int i = 0; i < pageCount; ++i) {
                rows.push_back({i});
            }
            break;
    }

    return rows;
}

const PDFContinuousLayoutOptions& PDFContinuousLayout::layoutOptions() const {
    return m_options;
}

QSizeF PDFContinuousLayout::documentSize() const { return m_documentSize; }

qreal PDFContinuousLayout::documentHeight() const {
    return m_documentSize.height();
}

const PDFPageGeometry* PDFContinuousLayout::pageGeometry(int pageIndex) const {
    if (m_options.layoutType == PDFLayoutType::SinglePage) {
        if (m_pages.isEmpty() || m_pages.front().pageIndex != pageIndex) {
            return nullptr;
        }
        return &m_pages.front();
    }
    if (pageIndex < 0 || pageIndex >= m_pages.size()) {
        return nullptr;
    }
    return &m_pages[pageIndex];
}

QRectF PDFContinuousLayout::pageDocumentRect(int pageIndex) const {
    const PDFPageGeometry* geometry = pageGeometry(pageIndex);
    return geometry ? geometry->pageRect : QRectF();
}

QRectF PDFContinuousLayout::pageContentRect(int pageIndex) const {
    const PDFPageGeometry* geometry = pageGeometry(pageIndex);
    return geometry ? geometry->contentRect : QRectF();
}

int PDFContinuousLayout::pageAt(const QPointF& documentPoint) const {
    // Single-column layouts keep pages sorted by top, so binary search works.
    if (m_options.layoutType == PDFLayoutType::Single) {
        const auto it =
            std::upper_bound(m_pages.begin(), m_pages.end(), documentPoint.y(),
                             [](qreal y, const PDFPageGeometry& geometry) {
                                 return y < geometry.contentRect.top();
                             });

        if (it == m_pages.begin()) {
            return -1;
        }

        const PDFPageGeometry& candidate = *(it - 1);
        return candidate.contentRect.contains(documentPoint)
                   ? candidate.pageIndex
                   : -1;
    }

    // Spread/grid pages may share row Y ranges; single-page IDs may be sparse.
    for (const int pageIndex : laidOutPageIndices()) {
        if (pageGeometry(pageIndex)->contentRect.contains(documentPoint)) {
            return pageIndex;
        }
    }
    return -1;
}

std::optional<PDFPageHit> PDFContinuousLayout::hitTest(
    const QPointF& documentPoint) const {
    const int pageIndex = pageAt(documentPoint);
    if (pageIndex < 0) {
        return std::nullopt;
    }

    PDFPageHit hit;
    hit.pageIndex = pageIndex;
    hit.insidePage = true;
    hit.documentPoint = documentPoint;
    hit.pagePoint = documentToPage(pageIndex, documentPoint);
    return hit;
}

QPointF PDFContinuousLayout::viewportToDocument(
    const QPointF& viewportPoint, const QPointF& contentOffset) const {
    return viewportPoint + contentOffset;
}

QPointF PDFContinuousLayout::documentToViewport(
    const QPointF& documentPoint, const QPointF& contentOffset) const {
    return documentPoint - contentOffset;
}

QPointF PDFContinuousLayout::documentToPage(
    int pageIndex, const QPointF& documentPoint) const {
    const PDFPageGeometry* geometry = pageGeometry(pageIndex);
    if (!geometry) {
        return QPointF();
    }
    return documentPoint - geometry->contentRect.topLeft();
}

QPointF PDFContinuousLayout::pageToDocument(int pageIndex,
                                            const QPointF& pagePoint) const {
    const PDFPageGeometry* geometry = pageGeometry(pageIndex);
    if (!geometry) {
        return QPointF();
    }
    return geometry->contentRect.topLeft() + pagePoint;
}

int PDFContinuousLayout::currentPageForViewport(const QRectF& viewportRect,
                                                int previousPage,
                                                qreal hysteresisPx) const {
    if (m_pages.isEmpty()) {
        return -1;
    }

    const QPointF center = viewportRect.center();
    const int strictPage = pageAt(center);
    if (strictPage >= 0) {
        return strictPage;
    }

    if (const PDFPageGeometry* previous = pageGeometry(previousPage)) {
        const QRectF previousRect = previous->contentRect.adjusted(
            0.0, -hysteresisPx, 0.0, hysteresisPx);
        if (previousRect.contains(center)) {
            return previousPage;
        }
    }

    return nearestPageByY(center.y());
}

qreal PDFContinuousLayout::scrollOffsetForPage(
    int pageIndex, qreal viewportHeight, PageScrollAlignment alignment) const {
    const PDFPageGeometry* geometry = pageGeometry(pageIndex);
    if (!geometry) {
        return 0.0;
    }

    qreal offset = geometry->contentRect.top();
    if (alignment == PageScrollAlignment::Center) {
        offset = geometry->contentRect.center().y() - viewportHeight / 2.0;
    } else if (alignment == PageScrollAlignment::KeepVisible) {
        offset = geometry->contentRect.top();
    }

    const qreal maxOffset =
        std::max(qreal(0.0), documentHeight() - viewportHeight);
    return qBound(qreal(0.0), offset, maxOffset);
}

PDFViewportAnchor PDFContinuousLayout::captureAnchor(
    const QRectF& documentViewportRect, int preferredPage) const {
    PDFViewportAnchor anchor;
    anchor.viewportPoint = QPointF(documentViewportRect.width() / 2.0,
                                   documentViewportRect.height() / 2.0);

    const QPointF documentPoint = documentViewportRect.center();
    int pageIndex = preferredPage;
    const PDFPageGeometry* preferred = pageGeometry(pageIndex);
    if (!preferred || !preferred->contentRect.contains(documentPoint)) {
        pageIndex = pageAt(documentPoint);
    }
    if (pageIndex < 0) {
        pageIndex = nearestPageByY(documentPoint.y());
    }

    anchor.pageIndex = pageIndex;
    anchor.pagePoint =
        documentToPage(pageIndex, documentPoint) / m_options.zoom;
    return anchor;
}

qreal PDFContinuousLayout::restoreAnchorOffset(const PDFViewportAnchor& anchor,
                                               qreal viewportHeight) const {
    const PDFPageGeometry* geometry = pageGeometry(anchor.pageIndex);
    if (!geometry) {
        return 0.0;
    }

    const QPointF scaledPagePoint = anchor.pagePoint * m_options.zoom;
    const QPointF documentPoint =
        pageToDocument(anchor.pageIndex, scaledPagePoint);
    const qreal offset = documentPoint.y() - anchor.viewportPoint.y();
    const qreal maxOffset =
        std::max(qreal(0.0), documentHeight() - viewportHeight);
    return qBound(qreal(0.0), offset, maxOffset);
}

int PDFContinuousLayout::nearestPageByY(qreal documentY) const {
    int bestPage = -1;
    qreal bestDistance = std::numeric_limits<qreal>::max();
    for (const int pageIndex : laidOutPageIndices()) {
        const QRectF& rect = pageGeometry(pageIndex)->contentRect;
        qreal distance = 0.0;
        if (documentY < rect.top()) {
            distance = rect.top() - documentY;
        } else if (documentY > rect.bottom()) {
            distance = documentY - rect.bottom();
        }

        if (distance < bestDistance) {
            bestDistance = distance;
            bestPage = pageIndex;
        }
    }
    return bestPage;
}
