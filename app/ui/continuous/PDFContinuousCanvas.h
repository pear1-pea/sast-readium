#pragma once

#include <poppler/qt6/poppler-link.h>
#include <poppler/qt6/poppler-qt6.h>
#include <QElapsedTimer>
#include <QPair>
#include <QTimer>
#include <QWidget>

#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

#include "PDFContinuousBlueprint.h"
#include "PDFContinuousCoordinateMapper.h"
#include "PDFContinuousImageCache.h"
#include "model/AnnotationModel.h"
#include "model/SearchModel.h"
#include "rag/domain/EvidenceHighlightRequest.h"
#include "utils/PDFPageCoordinateTransform.h"

class PDFContinuousRenderScheduler;
class QPainter;

class PDFContinuousCanvas : public QWidget {
    Q_OBJECT

public:
    explicit PDFContinuousCanvas(QWidget* parent = nullptr);

    void setBlueprint(std::shared_ptr<const PDFContinuousBlueprint> blueprint);
    std::shared_ptr<const PDFContinuousBlueprint> blueprint() const;

    void setContentOffsetX(qreal offsetX);
    qreal contentOffsetX() const;
    void setContentOffsetY(qreal offsetY);
    qreal contentOffsetY() const;

    void setDocument(std::shared_ptr<Poppler::Document> document);
    void setImageCache(PDFContinuousImageCache* imageCache);
    void setRenderScheduler(PDFContinuousRenderScheduler* renderScheduler);
    void requestVisiblePageRenders(qreal devicePixelRatio);
    void beginZoomInteraction();
    void setRenderingEnabled(bool enabled);
    bool isRenderingEnabled() const;
    void retryFailedRenders();
    void setSearchResults(const QHash<int, QList<SearchResult>>& resultsByPage);
    void clearSearchHighlights();
    bool hasSearchHighlights() const {
        return !m_searchResultsByPage.isEmpty();
    }
    void setEvidenceHighlights(
        const QVector<Rag::EvidenceHighlightRequest>& highlights);
    void clearEvidenceHighlights();
    void setAnnotations(
        const QHash<int, QList<PDFAnnotation>>& annotationsByPage);
    void clearAnnotationOverlays();
    void setAnnotationTool(AnnotationType tool);
    void setAnnotationMode(bool enabled);
    void setAnnotationColor(const QColor& color);
    void setAnnotationOpacity(double opacity);
    void setAnnotationLineWidth(double width);
    void setAnnotationFont(const QString& family, int size);
    bool copySelectedText();
    bool hasTextSelection() const;
    void setSinglePageTargetZoom(double zoom);
    bool isSinglePageFrameReady() const;

    QRectF viewportRectInDocument() const;
    QPair<int, int> visiblePageRange(qreal preloadMargin = 0.0) const;

    int currentPageCandidate(int previousPage = -1) const;

    QPointF viewportToDocument(const QPointF& viewportPoint) const;
    QPointF documentToViewport(const QPointF& documentPoint) const;

    std::optional<PDFPageHit> hitTestViewportPoint(
        const QPointF& viewportPoint) const;
    const Poppler::Link* linkAtViewportPoint(
        const QPointF& viewportPoint) const;

signals:
    void visiblePageRangeChanged(int firstPage, int lastPage);
    void currentPageCandidateChanged(int pageIndex);
    void pageClicked(int pageIndex, QPointF pagePoint);
    void linkHovered(int pageIndex, const Poppler::Link* link);
    void linkClicked(int pageIndex, const Poppler::Link* link);
    void browseLinkClicked(const QString& url);
    void gotoLinkClicked(int pageIndex);
    void annotationPlacementRequested(int pageIndex, AnnotationType type,
                                      const QRectF& normalizedRect);
    void renderApplied(int pageIndex, quint64 generation);
    void framePainted(qint64 elapsedNanoseconds, int previewPages);

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void showEvent(QShowEvent* event) override;
    bool event(QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;

private:
    void updateVisibleRangeSignals();
    void recordScroll(const QPointF& delta);
    bool isSinglePageLayout() const;
    PDFContinuousRenderRequest singlePageRasterRequest(qreal dpr) const;
    void requestSinglePageRender(qreal dpr);
    PDFContinuousCachedImage singlePageImage(
        const PDFContinuousRenderRequest& target, bool allowPreview) const;
    PDFContinuousRenderRequest rasterRequest(int pageIndex, qreal dpr,
                                             qint64 budget,
                                             double density) const;
    PDFContinuousRenderKey renderKeyForPage(int pageIndex,
                                            qreal devicePixelRatio) const;
    void loadPageLinks(int pageIndex) const;
    QPointF linkPointForHit(const PDFPageHit& hit) const;
    void drawSearchHighlights(QPainter& painter, int pageIndex,
                              const PDFPageGeometry& geometry);
    void drawEvidenceHighlights(QPainter& painter, int pageIndex,
                                const PDFPageGeometry& geometry);
    void drawAnnotationOverlays(QPainter& painter, int pageIndex,
                                const PDFPageGeometry& geometry);
    void drawTextSelection(QPainter& painter, int pageIndex);
    QRectF annotationRectToViewportRect(const QRectF& annotationRect,
                                        const PDFPageGeometry& geometry) const;
    void emitTypedLinkClicked(const Poppler::Link* link);
    void loadPageText(int pageIndex) const;
    bool textBoxAtViewportPoint(const QPointF& viewportPoint,
                                int* pageIndex = nullptr) const;
    QString selectedText() const;
    QRectF annotationRectInNormalizedCoordinates(int pageIndex) const;

    std::shared_ptr<const PDFContinuousBlueprint> m_blueprint;
    PDFContinuousCoordinateMapper m_coordinateMapper;
    std::shared_ptr<Poppler::Document> m_document;
    qreal m_contentOffsetX = 0.0;
    qreal m_contentOffsetY = 0.0;
    PDFContinuousImageCache* m_imageCache = nullptr;
    PDFContinuousCachedImage m_activeSinglePageFrame;
    std::optional<double> m_singlePageTargetZoom;
    PDFContinuousRenderScheduler* m_renderScheduler = nullptr;
    mutable std::unordered_map<int, std::vector<std::unique_ptr<Poppler::Link>>>
        m_pageLinks;
    mutable std::unordered_map<int,
                               std::vector<std::unique_ptr<Poppler::TextBox>>>
        m_pageText;
    QHash<int, QList<SearchResult>> m_searchResultsByPage;
    QVector<Rag::EvidenceHighlightRequest> m_evidenceHighlights;
    QHash<int, QList<PDFAnnotation>> m_annotationsByPage;
    qreal m_lastDevicePixelRatio = 1.0;
    QTimer m_settleTimer;
    QTimer m_refinementTimer;
    QTimer m_scrollTimer;
    QElapsedTimer m_scrollClock;
    QTimer m_requestTimer;
    bool m_renderingEnabled = true;
    bool m_suspended = false;
    bool m_zooming = false;
    bool m_refinementDue = false;
    bool m_fastScrolling = false;
    QPointF m_scrollDirection;
    QSet<PDFContinuousRenderKey> m_failedRenders;
    QHash<int, PDFContinuousRenderRequest> m_admittedRefinements;
    QPair<int, int> m_lastVisibleRange{-1, -1};
    int m_lastCurrentPage = -1;
    const Poppler::Link* m_hoveredLink = nullptr;
    int m_hoveredLinkPage = -1;
    bool m_isSelectingText = false;
    struct Selection {
        int pageIndex;
        pdf::coord::PagePointPt start;
        pdf::coord::PagePointPt end;
    };
    std::optional<Selection> m_selection;
    bool m_annotationMode = false;
    AnnotationType m_annotationTool = AnnotationType::Highlight;
    QColor m_annotationColor = Qt::yellow;
    qreal m_annotationOpacity = 0.7;
    qreal m_annotationLineWidth = 2.0;
    QString m_annotationFontFamily = QStringLiteral("Arial");
    int m_annotationFontSize = 12;
    bool m_isCreatingAnnotation = false;
    std::optional<PDFPageHit> m_annotationStart;
    std::optional<PDFPageHit> m_annotationEnd;
};
