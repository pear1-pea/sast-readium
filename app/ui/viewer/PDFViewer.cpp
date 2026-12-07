#include "PDFViewer.h"
#include <QApplication>
#include <QColor>
#include <QComboBox>
#include <QDateTime>
#include <QDebug>
#include <QDesktopServices>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QGraphicsOpacityEffect>
#include <QGroupBox>
#include <QMimeData>
#include <QNativeGestureEvent>
#include <QPropertyAnimation>
#include <QRect>
#include <QScrollBar>
#include <QSettings>
#include <QShortcut>
#include <QSize>
#include <QSizeF>
#include <QSplitter>
#include <QStackedWidget>
#include <QStyle>
#include <QUrl>
#include <QWheelEvent>
#include <QtCore>
#include <QtGlobal>
#include <QtWidgets>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <stdexcept>
#include "../page/PDFPageWidget.h"
#include "../widgets/SearchWidget.h"
#include "PDFAnimations.h"
#include "PDFPrerenderer.h"
#include "PDFRenderCache.h"
#include "controller/SearchController.h"
#include "controller/ZoomController.h"
#include "managers/StyleManager.h"
#include "model/AnnotationModel.h"
#include "ui/continuous/PDFContinuousCanvas.h"
#include "ui/continuous/PDFContinuousCoordinateMapper.h"
#include "ui/continuous/PDFContinuousImageCache.h"
#include "ui/continuous/PDFContinuousRenderScheduler.h"
#include "utils/LoggingMacros.h"
#include "utils/PDFPageCoordinateTransform.h"

namespace {
QStringList pdfPathsFromMimeData(const QMimeData* mimeData) {
    QStringList paths;
    if (!mimeData || !mimeData->hasUrls()) {
        return paths;
    }

    for (const QUrl& url : mimeData->urls()) {
        if (!url.isLocalFile()) {
            continue;
        }
        const QString path = url.toLocalFile();
        if (QFileInfo(path).isFile() &&
            path.endsWith(QStringLiteral(".pdf"), Qt::CaseInsensitive)) {
            paths.append(path);
        }
    }
    return paths;
}

int normalizeRotation(int rotation) {
    int normalized = rotation % 360;
    if (normalized < 0) {
        normalized += 360;
    }
    return normalized;
}

int quantizeLayoutValue(qreal value) { return qRound(value * 1000.0); }

int quantizeZoom(double zoom) { return qRound(zoom * 10000.0); }

std::atomic<quint64> g_nextDocumentToken{0};

QString viewModeDisplayName(PDFViewMode mode) {
    switch (mode) {
        case PDFViewMode::SinglePage:
            return QStringLiteral("单页");
        case PDFViewMode::ContinuousScroll:
            return QStringLiteral("连续滚动");
        case PDFViewMode::DoublePage:
            return QStringLiteral("双页对开");
        case PDFViewMode::GridView:
            return QStringLiteral("多页网格");
    }
    return QStringLiteral("单页");
}
}  // namespace

struct PDFViewer::Private {
    struct ContinuousLayoutFingerprint {
        quintptr documentId = 0;
        int pageCount = 0;
        int zoomKey = 0;
        int rotation = 0;
        int viewportWidth = 0;
        int viewportHeight = 0;
        int layoutPageIndex = -1;
        int pageSpacingKey = 0;
        int marginLeftKey = 0;
        int marginTopKey = 0;
        int marginRightKey = 0;
        int marginBottomKey = 0;
        int horizontalAlignment = 0;
        int layoutType = 0;
        int firstPageAlone = 0;
        int verticalAlignment = 0;
        int gridColumns = 0;
        int columnSpacingKey = 0;

        bool operator==(const ContinuousLayoutFingerprint& other) const {
            return documentId == other.documentId &&
                   pageCount == other.pageCount && zoomKey == other.zoomKey &&
                   rotation == other.rotation &&
                   viewportWidth == other.viewportWidth &&
                   viewportHeight == other.viewportHeight &&
                   layoutPageIndex == other.layoutPageIndex &&
                   pageSpacingKey == other.pageSpacingKey &&
                   marginLeftKey == other.marginLeftKey &&
                   marginTopKey == other.marginTopKey &&
                   marginRightKey == other.marginRightKey &&
                   marginBottomKey == other.marginBottomKey &&
                   horizontalAlignment == other.horizontalAlignment &&
                   layoutType == other.layoutType &&
                   firstPageAlone == other.firstPageAlone &&
                   verticalAlignment == other.verticalAlignment &&
                   gridColumns == other.gridColumns &&
                   columnSpacingKey == other.columnSpacingKey;
        }
    };

    // UI组件
    QVBoxLayout* mainLayout = nullptr;
    QStackedWidget* viewStack = nullptr;

    // 单页视图组件
    QScrollArea* singlePageScrollArea = nullptr;
    PDFPageWidget* singlePageWidget = nullptr;

    // 连续滚动视图组件
    QAbstractScrollArea* continuousScrollArea = nullptr;
    PDFContinuousCanvas* continuousCanvas = nullptr;
    bool isWidgetReady = false;
    QTimer* continuousResizeTimer = nullptr;
    QTimer* continuousZoomTimer = nullptr;
    struct ContinuousAnchor {
        int pageIndex = -1;
        QPointF originalPoint;
        QPointF viewportPoint;
    };
    std::optional<ContinuousAnchor> pendingZoomAnchor;
    std::optional<ContinuousAnchor> pendingViewportRestore;
    QVector<QSizeF> originalPageSizes;
    bool continuousLayoutFingerprintValid = false;
    ContinuousLayoutFingerprint continuousLayoutFingerprint;

    // Profiling state
    bool continuousProfilingActive = false;
    std::chrono::steady_clock::time_point continuousSwitchStart;
    int profiledTargetPage = -1;
    int renderSamplesRemaining = 0;

    // 搜索控件
    SearchWidget* searchWidget = nullptr;

    // 搜索控制器
    SearchController* searchController = nullptr;
    AnnotationModel* annotationModel = nullptr;
    AnnotationType annotationTool = AnnotationType::Highlight;
    QColor annotationColor = Qt::yellow;
    double annotationOpacity = 0.7;
    double annotationLineWidth = 2.0;
    QString annotationFontFamily = QStringLiteral("Arial");
    int annotationFontSize = 12;

    // 文档数据
    std::shared_ptr<Poppler::Document> document;
    QString documentPath;
    quint64 documentToken = 0;
    int currentPageNumber = 0;
    PDFViewMode currentViewMode = PDFViewMode::SinglePage;
    const bool unifiedSinglePage =
        QSettings()
            .value(QStringLiteral("viewer.unifiedSinglePageBackend"), false)
            .toBool();
    quint64 viewActivation = 0;

    bool usesCanvas(PDFViewMode mode) const {
        return unifiedSinglePage || mode != PDFViewMode::SinglePage;
    }
    bool usesCanvas() const { return usesCanvas(currentViewMode); }
    bool usesCanvasSinglePage() const {
        return unifiedSinglePage && currentViewMode == PDFViewMode::SinglePage;
    }
    int currentRotation = 0;

    // 单页缩放与位置锚点
    bool hasPendingSinglePageAnchor = false;
    PDFViewerPosition pendingSinglePageAnchor;
    bool hasZoomAnchor = false;
    QPointF zoomAnchorPagePoint;
    QPoint zoomAnchorViewportPosition;

    // 缩放控制
    ZoomController* zoomController = nullptr;

    // 测试支持
    bool m_enableStyling = true;

    // 虚拟化渲染
    int visiblePageStart = -1;
    int visiblePageEnd = -1;
    int renderBuffer = 2;
    QTimer* scrollTimer = nullptr;

    // 动画效果
    QPropertyAnimation* fadeAnimation = nullptr;
    QGraphicsOpacityEffect* opacityEffect = nullptr;

    // 渲染缓存
    static constexpr int defaultCacheMB = 100;
    PDFRenderCache m_renderCache{defaultCacheMB};
    PDFContinuousImageCache continuousImageCache;
    PDFContinuousImageCache singlePageImageCache{defaultCacheMB * 1024LL *
                                                 1024};
    PDFContinuousRenderScheduler* continuousRenderScheduler = nullptr;

    // 动画管理器
    PDFAnimationManager* animationManager = nullptr;

    // 预渲染器
    PDFPrerenderer* prerenderer = nullptr;

    ContinuousAnchor captureContinuousAnchor(
        const QPointF& viewportPoint) const {
        ContinuousAnchor anchor;
        const auto blueprint = continuousCanvas->blueprint();
        if (!blueprint || blueprint->isEmpty()) {
            return anchor;
        }
        const QPointF offset(
            continuousScrollArea->horizontalScrollBar()->value(),
            continuousScrollArea->verticalScrollBar()->value());
        const QPointF documentPoint =
            blueprint->viewportToDocument(viewportPoint, offset);
        const auto hit = blueprint->hitTest(documentPoint);
        anchor.pageIndex = hit ? hit->pageIndex
                               : blueprint->currentPageForViewport(
                                     continuousCanvas->viewportRectInDocument(),
                                     currentPageNumber);
        PDFContinuousCoordinateMapper mapper;
        mapper.setBlueprint(blueprint);
        anchor.originalPoint = mapper.pageToOriginalTopLeft(
            anchor.pageIndex,
            blueprint->documentToPage(anchor.pageIndex, documentPoint));
        anchor.viewportPoint = viewportPoint;
        return anchor;
    }

    void restoreContinuousAnchor(const ContinuousAnchor& anchor) {
        const auto blueprint = continuousCanvas->blueprint();
        if (!blueprint || anchor.pageIndex < 0 ||
            !blueprint->pageGeometry(anchor.pageIndex)) {
            return;
        }
        PDFContinuousCoordinateMapper mapper;
        mapper.setBlueprint(blueprint);
        const QPointF offset =
            blueprint->pageToDocument(
                anchor.pageIndex, mapper.originalTopLeftToPage(
                                      anchor.pageIndex, anchor.originalPoint)) -
            anchor.viewportPoint;
        auto* horizontalBar = continuousScrollArea->horizontalScrollBar();
        auto* verticalBar = continuousScrollArea->verticalScrollBar();
        horizontalBar->setValue(qBound(horizontalBar->minimum(),
                                       qRound(offset.x()),
                                       horizontalBar->maximum()));
        verticalBar->setValue(qBound(verticalBar->minimum(), qRound(offset.y()),
                                     verticalBar->maximum()));
    }

    PDFContinuousLayoutOptions continuousLayoutOptions() const {
        PDFContinuousLayoutOptions options;
        options.zoom = zoomController->currentZoom();
        options.rotation = currentRotation;
        options.viewportWidth = continuousScrollArea->viewport()->width();
        if (m_enableStyling) {
            options.documentMargins = QMarginsF(STYLE.margin(), STYLE.margin(),
                                                STYLE.margin(), STYLE.margin());
            options.pageSpacing = STYLE.spacing() * 2;
        }
        options.columnSpacing = options.pageSpacing;
        switch (currentViewMode) {
            case PDFViewMode::DoublePage:
                options.layoutType = PDFLayoutType::Spread;
                // Double-page mode shows consecutive pages in every row;
                // the first page is not treated as a standalone cover.
                options.firstPageAlone = false;
                options.verticalAlignment = PDFVerticalAlignment::AlignCenter;
                break;
            case PDFViewMode::GridView:
                options.layoutType = PDFLayoutType::Grid;
                // Multi-page mode is a continuous two-column grid. Two
                // consecutive rows form the visible 2x2 arrangement.
                options.gridColumns = 2;
                options.verticalAlignment = PDFVerticalAlignment::AlignTop;
                break;
            case PDFViewMode::SinglePage:
                if (unifiedSinglePage) {
                    options.layoutType = PDFLayoutType::SinglePage;
                    options.currentPageIndex = currentPageNumber;
                    options.viewportHeight =
                        continuousScrollArea->viewport()->height();
                }
                break;
            case PDFViewMode::ContinuousScroll:
            default:
                options.layoutType = PDFLayoutType::Single;
                break;
        }
        return options;
    }

    ContinuousLayoutFingerprint continuousLayoutFingerprintFor(
        const PDFContinuousLayoutOptions& options) const {
        ContinuousLayoutFingerprint fingerprint;
        fingerprint.documentId = reinterpret_cast<quintptr>(document.get());
        fingerprint.pageCount = document ? document->numPages() : 0;
        fingerprint.zoomKey = quantizeZoom(options.zoom);
        fingerprint.rotation = normalizeRotation(options.rotation);
        fingerprint.viewportWidth = qRound(options.viewportWidth);
        fingerprint.viewportHeight = qRound(options.viewportHeight);
        fingerprint.layoutPageIndex = options.currentPageIndex;
        fingerprint.pageSpacingKey = quantizeLayoutValue(options.pageSpacing);
        fingerprint.marginLeftKey =
            quantizeLayoutValue(options.documentMargins.left());
        fingerprint.marginTopKey =
            quantizeLayoutValue(options.documentMargins.top());
        fingerprint.marginRightKey =
            quantizeLayoutValue(options.documentMargins.right());
        fingerprint.marginBottomKey =
            quantizeLayoutValue(options.documentMargins.bottom());
        fingerprint.horizontalAlignment = int(options.horizontalAlignment);
        fingerprint.layoutType = int(options.layoutType);
        fingerprint.firstPageAlone = options.firstPageAlone ? 1 : 0;
        fingerprint.verticalAlignment = int(options.verticalAlignment);
        fingerprint.gridColumns = options.gridColumns;
        fingerprint.columnSpacingKey =
            quantizeLayoutValue(options.columnSpacing);
        return fingerprint;
    }
};

// PDFViewer Implementation
PDFViewer::PDFViewer(QWidget* parent, bool enableStyling)
    : QWidget(parent), d(std::make_unique<Private>()) {
    d->m_enableStyling = enableStyling;

    // 初始化动画管理器
    d->animationManager = new PDFAnimationManager(this);

    // 初始化预渲染器
    d->prerenderer = new PDFPrerenderer(this);
    d->prerenderer->setStrategy(PDFPrerenderer::PrerenderStrategy::Balanced);
    d->prerenderer->setMaxWorkerThreads(2);
    d->prerenderer->setRenderCache(&d->m_renderCache);

    d->continuousRenderScheduler = new PDFContinuousRenderScheduler(this);

    // 启用拖放功能
    setAcceptDrops(true);

    // 缩放控制器
    d->zoomController = new ZoomController(this);

    // 搜索控制器
    d->searchController = new SearchController(this);
    d->annotationModel = new AnnotationModel(this);

    // 初始化虚拟化渲染
    d->visiblePageStart = -1;
    d->visiblePageEnd = -1;
    d->renderBuffer = 2;

    d->scrollTimer = new QTimer(this);
    d->scrollTimer->setSingleShot(true);
    d->scrollTimer->setInterval(100);

    d->continuousResizeTimer = new QTimer(this);
    d->continuousResizeTimer->setSingleShot(true);
    d->continuousResizeTimer->setInterval(0);
    d->continuousZoomTimer = new QTimer(this);
    d->continuousZoomTimer->setSingleShot(true);
    d->continuousZoomTimer->setInterval(16);

    // 初始化动画效果
    d->opacityEffect = new QGraphicsOpacityEffect(this);
    d->fadeAnimation =
        new QPropertyAnimation(d->opacityEffect, "opacity", this);
    d->fadeAnimation->setDuration(300);

    setupUI();
    setupConnections();
    setupShortcuts();
    loadZoomSettings();
}

PDFViewer::~PDFViewer() {
    d->continuousCanvas->removeEventFilter(this);
    d->continuousScrollArea->viewport()->removeEventFilter(this);
    d->continuousScrollArea->removeEventFilter(this);
    d->continuousZoomTimer->stop();
    d->continuousResizeTimer->stop();
    d->continuousCanvas->setRenderingEnabled(false);
    d->continuousCanvas->setRenderScheduler(nullptr);
    d->continuousCanvas->setImageCache(nullptr);
}

void PDFViewer::dragEnterEvent(QDragEnterEvent* event) {
    if (!pdfPathsFromMimeData(event->mimeData()).isEmpty()) {
        event->acceptProposedAction();
        return;
    }
    event->ignore();
}

void PDFViewer::dropEvent(QDropEvent* event) {
    const QStringList paths = pdfPathsFromMimeData(event->mimeData());
    if (paths.isEmpty()) {
        event->ignore();
        return;
    }

    emit filesDropped(paths);
    emit fileDropped(paths.first());
    event->acceptProposedAction();
}

void PDFViewer::setupUI() {
    d->mainLayout = new QVBoxLayout(this);
    d->mainLayout->setContentsMargins(0, 0, 0, 0);

    // 应用样式 (仅在非测试环境中)
    if (d->m_enableStyling) {
        setStyleSheet(STYLE.getApplicationStyleSheet());
    }

    // 创建视图堆叠组件
    d->viewStack = new QStackedWidget(this);

    setupViewModes();

    // 创建搜索组件
    d->searchWidget = new SearchWidget(this);
    d->searchWidget->setVisible(false);  // 默认隐藏

    d->mainLayout->addWidget(d->searchWidget);
    d->mainLayout->addWidget(d->viewStack, 1);
}

void PDFViewer::setupViewModes() {
    // 创建单页视图
    d->singlePageScrollArea = new QScrollArea(this);
    // 便于调试
    d->singlePageScrollArea->setObjectName("singlePageScrollArea");

    d->singlePageWidget = new PDFPageWidget(d->singlePageScrollArea);
    d->singlePageWidget->setRenderCache(&d->m_renderCache);  // 设置缓存
    d->singlePageScrollArea->setWidget(d->singlePageWidget);
    // The widget owns its exact logical page size, so the scroll area must not
    // stretch it to fill the viewport.
    d->singlePageScrollArea->setWidgetResizable(false);
    d->singlePageScrollArea->setAlignment(Qt::AlignCenter);
    d->singlePageScrollArea->installEventFilter(this);
    d->singlePageScrollArea->viewport()->installEventFilter(this);

    // 应用样式
    if (d->m_enableStyling) {
        d->singlePageScrollArea->setStyleSheet(STYLE.getPDFViewerStyleSheet() +
                                               STYLE.getScrollBarStyleSheet());
    }

    // 创建连续滚动视图
    d->continuousScrollArea = new QAbstractScrollArea(this);
    d->continuousScrollArea->setObjectName("continuousScrollArea");
    d->continuousScrollArea->setHorizontalScrollBarPolicy(
        Qt::ScrollBarAsNeeded);
    d->continuousCanvas =
        new PDFContinuousCanvas(d->continuousScrollArea->viewport());
    d->continuousCanvas->setImageCache(d->usesCanvasSinglePage()
                                           ? &d->singlePageImageCache
                                           : &d->continuousImageCache);
    d->continuousCanvas->setRenderScheduler(d->continuousRenderScheduler);
    d->continuousCanvas->setRenderingEnabled(false);
    d->continuousCanvas->setGeometry(
        d->continuousScrollArea->viewport()->rect());
    d->continuousCanvas->show();

    // 应用样式
    if (d->m_enableStyling) {
        d->continuousScrollArea->setStyleSheet(STYLE.getPDFViewerStyleSheet() +
                                               STYLE.getScrollBarStyleSheet());
    }

    // 添加到堆叠组件
    d->viewStack->addWidget(d->singlePageScrollArea);  // index 0
    d->viewStack->addWidget(d->continuousScrollArea);  // index 1

    // 为连续滚动区域安装事件过滤器以处理Ctrl+滚轮缩放
    d->continuousScrollArea->installEventFilter(this);
    d->continuousScrollArea->viewport()->installEventFilter(this);
    d->continuousCanvas->installEventFilter(this);

    // 默认显示单页视图
    d->viewStack->setCurrentIndex(d->usesCanvas() ? 1 : 0);
}

void PDFViewer::setupConnections() {
    // 搜索组件连接
    if (d->searchWidget) {
        connect(d->searchWidget, &SearchWidget::searchRequested, this,
                &PDFViewer::onSearchRequested);
        connect(d->searchWidget, &SearchWidget::resultSelected, this,
                &PDFViewer::onSearchResultSelected);
        connect(d->searchWidget, &SearchWidget::navigateToResult, this,
                &PDFViewer::onNavigateToSearchResult);
        connect(d->searchWidget, &SearchWidget::searchClosed, this,
                &PDFViewer::hideSearch);
        connect(d->searchWidget, &SearchWidget::searchCleared, this,
                &PDFViewer::clearSearchHighlights);

        connect(d->searchWidget->getSearchModel(), &SearchModel::resultsUpdated,
                this, &PDFViewer::setSearchResults);
    }

    // 缩放信号 — ZoomController 触发后应用到控件
    connect(
        d->zoomController, &ZoomController::zoomChanged, this,
        [this](double factor) {
            if (!d->usesCanvas()) {
                const bool hasAnchor = d->hasZoomAnchor;
                QPointF anchorPagePoint = d->zoomAnchorPagePoint;
                QPoint anchorViewportPosition = d->zoomAnchorViewportPosition;
                if (!hasAnchor && d->singlePageWidget) {
                    const QPoint viewportCenter =
                        d->singlePageScrollArea->viewport()->rect().center();
                    const QPoint widgetPoint = d->singlePageWidget->mapFrom(
                        d->singlePageScrollArea->viewport(), viewportCenter);
                    anchorPagePoint =
                        d->singlePageWidget->pagePointAtWidgetPoint(
                            widgetPoint);
                    anchorViewportPosition = viewportCenter;
                }
                d->hasZoomAnchor = false;

                d->singlePageWidget->blockSignals(true);
                d->singlePageWidget->setScaleFactor(factor);
                d->singlePageWidget->blockSignals(false);

                if (!anchorPagePoint.isNull()) {
                    applySinglePageAnchor(anchorPagePoint,
                                          anchorViewportPosition);
                }
            } else if (d->document) {
                d->pendingViewportRestore.reset();
                if (d->usesCanvasSinglePage()) {
                    d->continuousCanvas->setSinglePageTargetZoom(factor);
                }
                d->continuousCanvas->beginZoomInteraction();
                if (!d->pendingZoomAnchor) {
                    d->pendingZoomAnchor = d->captureContinuousAnchor(
                        QRectF(d->continuousScrollArea->viewport()->rect())
                            .center());
                }
                if (!d->continuousZoomTimer->isActive()) {
                    d->continuousZoomTimer->start();
                }
            }
            emit zoomChanged(factor);
        });
    connect(d->zoomController, &ZoomController::zoomSettled, this,
            [this](double) { d->zoomController->saveSettings(); });
    connect(d->scrollTimer, &QTimer::timeout, this,
            &PDFViewer::onScrollChanged);
    connect(d->continuousResizeTimer, &QTimer::timeout, this,
            &PDFViewer::handleContinuousResize);
    connect(d->continuousZoomTimer, &QTimer::timeout, this,
            [this]() { updateContinuousView("zoom"); });
    connect(d->zoomController, &ZoomController::zoomTypeChanged, this,
            [this](ZoomType) { d->zoomController->saveSettings(); });

    connect(d->continuousScrollArea->verticalScrollBar(),
            &QScrollBar::valueChanged, this, [this](int value) {
                if (d->continuousCanvas) {
                    d->continuousCanvas->setContentOffsetY(value);
                }
                d->scrollTimer->start();
            });
    connect(d->continuousScrollArea->horizontalScrollBar(),
            &QScrollBar::valueChanged, this, [this](int value) {
                if (d->continuousCanvas) {
                    d->continuousCanvas->setContentOffsetX(value);
                }
            });

    connect(d->continuousCanvas,
            &PDFContinuousCanvas::currentPageCandidateChanged, this,
            [this](int pageIndex) {
                // Ignore transient candidates while a continuous view is
                // being rebuilt. The saved page is restored after the
                // viewport and blueprint become ready.
                if (!d->isWidgetReady) {
                    return;
                }
                if (pageIndex >= 0 && pageIndex != d->currentPageNumber) {
                    d->currentPageNumber = pageIndex;
                    emit pageChanged(pageIndex);
                }
            });
    connect(d->continuousCanvas, &PDFContinuousCanvas::gotoLinkClicked, this,
            [this](int pageIndex) { goToPage(pageIndex); });
    connect(d->continuousCanvas, &PDFContinuousCanvas::browseLinkClicked, this,
            [](const QString& url) { QDesktopServices::openUrl(QUrl(url)); });

    auto* copySelection = new QShortcut(QKeySequence::Copy, this);
    // Keep Copy local to the viewer. A window-wide shortcut would swallow
    // Ctrl/Cmd+C from other focusable widgets in the same window, such as the
    // Ask PDF answer view.
    copySelection->setContext(Qt::WidgetWithChildrenShortcut);
    connect(copySelection, &QShortcut::activated, this,
            &PDFViewer::copySelectedText);

    connect(
        d->annotationModel, &AnnotationModel::annotationsLoaded, this,
        [this](int) {
            if (d->continuousCanvas) {
                QHash<int, QList<PDFAnnotation>> annotationsByPage;
                for (const PDFAnnotation& annotation :
                     d->annotationModel->getAllAnnotations()) {
                    annotationsByPage[annotation.pageNumber].append(annotation);
                }
                d->continuousCanvas->setAnnotations(annotationsByPage);
            }
        });
    connect(
        d->annotationModel, &AnnotationModel::annotationAdded, this,
        [this](const PDFAnnotation&) {
            if (d->continuousCanvas) {
                QHash<int, QList<PDFAnnotation>> annotationsByPage;
                for (const PDFAnnotation& annotation :
                     d->annotationModel->getAllAnnotations()) {
                    annotationsByPage[annotation.pageNumber].append(annotation);
                }
                d->continuousCanvas->setAnnotations(annotationsByPage);
            }
        });
    connect(
        d->annotationModel, &AnnotationModel::annotationUpdated, this,
        [this](const PDFAnnotation&) {
            if (d->continuousCanvas) {
                QHash<int, QList<PDFAnnotation>> annotationsByPage;
                for (const PDFAnnotation& annotation :
                     d->annotationModel->getAllAnnotations()) {
                    annotationsByPage[annotation.pageNumber].append(annotation);
                }
                d->continuousCanvas->setAnnotations(annotationsByPage);
            }
        });
    connect(
        d->annotationModel, &AnnotationModel::annotationRemoved, this,
        [this](const QString&) {
            if (d->continuousCanvas) {
                QHash<int, QList<PDFAnnotation>> annotationsByPage;
                for (const PDFAnnotation& annotation :
                     d->annotationModel->getAllAnnotations()) {
                    annotationsByPage[annotation.pageNumber].append(annotation);
                }
                d->continuousCanvas->setAnnotations(annotationsByPage);
            }
        });
    connect(d->annotationModel, &AnnotationModel::annotationsCleared, this,
            [this]() {
                if (d->continuousCanvas) {
                    d->continuousCanvas->clearAnnotationOverlays();
                }
            });
    connect(
        d->continuousCanvas, &PDFContinuousCanvas::annotationPlacementRequested,
        this,
        [this](int pageNumber, AnnotationType type,
               const QRectF& normalizedRect) {
            LOG_DEBUG(
                "[annotation] received placement page={} tool={} rect=({}, {}, "
                "{}, {})",
                pageNumber, static_cast<int>(type), normalizedRect.x(),
                normalizedRect.y(), normalizedRect.width(),
                normalizedRect.height());
            if (!d->annotationModel || !d->document) {
                LOG_WARNING(
                    "[annotation] ignored placement without document/model");
                return;
            }

            PDFAnnotation annotation;
            annotation.type = type;
            annotation.pageNumber = pageNumber;
            annotation.boundingRect = normalizedRect;
            annotation.color = d->annotationColor;
            annotation.opacity = d->annotationOpacity;
            annotation.lineWidth = d->annotationLineWidth;
            annotation.fontFamily = d->annotationFontFamily;
            annotation.fontSize = d->annotationFontSize;
            annotation.author = qEnvironmentVariable("USER");
            if (annotation.author.isEmpty()) {
                annotation.author = QStringLiteral("SAST Readium");
            }

            if (type == AnnotationType::Note ||
                type == AnnotationType::FreeText) {
                bool accepted = false;
                const QString content = QInputDialog::getMultiLineText(
                    this, QStringLiteral("添加批注"), QStringLiteral("内容:"),
                    QString(), &accepted);
                if (!accepted || content.trimmed().isEmpty()) {
                    return;
                }
                annotation.content = content.trimmed();
                annotation.fontFamily = QStringLiteral("Arial");
                annotation.fontSize = 12;
            }

            d->annotationModel->addAnnotation(annotation);
            LOG_INFO("[annotation] added id={} page={} tool={}",
                     annotation.id.toStdString(), pageNumber,
                     static_cast<int>(type));
            setMessage(QStringLiteral("已添加批注"));
        });

    // 搜索结果更新 → 重新应用高亮
    connect(d->searchController, &SearchController::resultsChanged, this,
            [this]() { updateSearchHighlightsForCurrentPage(); });

    // 页面组件信号
    connect(d->singlePageWidget, &PDFPageWidget::scaleChanged, this,
            &PDFViewer::onScaleChanged);

    connect(d->singlePageWidget, &PDFPageWidget::zoomAnchorRequested, this,
            [this](const QPointF& pagePoint, const QPoint& viewportPosition) {
                d->hasZoomAnchor = true;
                d->zoomAnchorPagePoint = pagePoint;
                d->zoomAnchorViewportPosition = viewportPosition;
            });

    connect(d->singlePageWidget, &PDFPageWidget::frameCommitted, this,
            [this](int pageIndex) {
                applyPendingSinglePageAnchor();
                if (pageIndex == d->currentPageNumber) {
                    updateSearchHighlightsForCurrentPage();
                }
                if (isFitZoomType()) {
                    applyFitZoom();
                }
            });

    connect(d->singlePageWidget, &PDFPageWidget::renderFailed, this,
            [](int pageIndex, const QString& error) {
                LOG_WARNING("[single-page] render failed page={} error={}",
                            pageIndex, error.toStdString());
            });

    // 监听 StyleManager 的样式表应用信号，确保在主题样式表应用后再更新组件
    connect(&StyleManager::instance(), &StyleManager::styleSheetApplied, this,
            [this]() { updateThemeUI(); });
}

void PDFViewer::setupShortcuts() {
    QShortcut* zoomActualSize = new QShortcut(QKeySequence("Ctrl+Alt+0"), this);
    QShortcut* zoom25 = new QShortcut(QKeySequence("Ctrl+Alt+1"), this);
    QShortcut* zoom50 = new QShortcut(QKeySequence("Ctrl+Alt+2"), this);
    QShortcut* zoom75 = new QShortcut(QKeySequence("Ctrl+Alt+3"), this);
    QShortcut* zoom100 = new QShortcut(QKeySequence("Ctrl+Alt+4"), this);
    QShortcut* zoom150 = new QShortcut(QKeySequence("Ctrl+Alt+5"), this);
    QShortcut* zoom200 = new QShortcut(QKeySequence("Ctrl+Alt+6"), this);

    QShortcut* rotate180 = new QShortcut(QKeySequence("Ctrl+Shift+R"), this);

    // 导航快捷键 - 高级
    QShortcut* nextPage2 = new QShortcut(QKeySequence("Space"), this);
    QShortcut* prevPage2 = new QShortcut(QKeySequence("Shift+Space"), this);
    QShortcut* nextPage3 = new QShortcut(QKeySequence("Right"), this);
    QShortcut* prevPage3 = new QShortcut(QKeySequence("Left"), this);
    QShortcut* nextPage4 = new QShortcut(QKeySequence("Down"), this);
    QShortcut* prevPage4 = new QShortcut(QKeySequence("Up"), this);
    QShortcut* jump10Forward = new QShortcut(QKeySequence("Alt+Right"), this);
    QShortcut* jump10Backward = new QShortcut(QKeySequence("Alt+Left"), this);

    // 连接预设缩放级别
    connect(zoomActualSize, &QShortcut::activated, this,
            [this]() { setZoom(1.0); });
    connect(zoom25, &QShortcut::activated, this, [this]() { setZoom(0.25); });
    connect(zoom50, &QShortcut::activated, this, [this]() { setZoom(0.5); });
    connect(zoom75, &QShortcut::activated, this, [this]() { setZoom(0.75); });
    connect(zoom100, &QShortcut::activated, this, [this]() { setZoom(1.0); });
    connect(zoom150, &QShortcut::activated, this, [this]() { setZoom(1.5); });
    connect(zoom200, &QShortcut::activated, this, [this]() { setZoom(2.0); });

    connect(rotate180, &QShortcut::activated, this,
            [this]() { setRotation(d->currentRotation + 180); });

    // 连接高级导航快捷键
    connect(nextPage2, &QShortcut::activated, this, &PDFViewer::nextPage);
    connect(prevPage2, &QShortcut::activated, this, &PDFViewer::previousPage);
    connect(nextPage3, &QShortcut::activated, this, &PDFViewer::nextPage);
    connect(prevPage3, &QShortcut::activated, this, &PDFViewer::previousPage);
    connect(nextPage4, &QShortcut::activated, this, &PDFViewer::nextPage);
    connect(prevPage4, &QShortcut::activated, this, &PDFViewer::previousPage);

    // 连接跳转快捷键
    connect(jump10Forward, &QShortcut::activated, this,
            [this]() { goToPage(d->currentPageNumber + 10); });
    connect(jump10Backward, &QShortcut::activated, this,
            [this]() { goToPage(d->currentPageNumber - 10); });
}

void PDFViewer::setDocument(std::shared_ptr<Poppler::Document> doc,
                            const QString& filePath) {
    d->continuousZoomTimer->stop();
    d->continuousResizeTimer->stop();
    d->pendingZoomAnchor.reset();
    d->pendingViewportRestore.reset();
    ++d->viewActivation;
    clearSearchHighlights();
    if (d->searchWidget) {
        d->searchWidget->setDocument(doc);
    }
    d->originalPageSizes.clear();
    d->continuousCanvas->setRenderingEnabled(false);
    try {
        // 清理旧文档
        if (d->document) {
            d->m_renderCache.clear();  // 清理渲染缓存
        }

        d->document = doc;
        d->documentPath = filePath;
        d->currentPageNumber = 0;
        d->currentRotation = 0;  // 重置旋转
        d->continuousLayoutFingerprintValid = false;
        clearEvidenceHighlights();

        if (d->document) {
            if (d->documentPath.isEmpty()) {
                throw std::runtime_error(
                    "PDFViewer requires a file path for continuous rendering");
            }

            // Configure d->document for high-quality rendering
            d->document->setRenderHint(Poppler::Document::Antialiasing, true);
            d->document->setRenderHint(Poppler::Document::TextAntialiasing,
                                       true);
            d->document->setRenderHint(Poppler::Document::TextHinting, true);
            d->document->setRenderHint(Poppler::Document::TextSlightHinting,
                                       true);
            d->document->setRenderHint(Poppler::Document::ThinLineShape, true);
            d->document->setRenderHint(Poppler::Document::OverprintPreview,
                                       true);

            // Share d->document with d->prerenderer
            if (d->prerenderer) {
                d->prerenderer->setDocument(d->document.get());
            }
            if (d->continuousCanvas) {
                d->continuousCanvas->setDocument(d->document);
            }
            if (d->annotationModel) {
                d->annotationModel->setDocument(d->document);
            }
            d->singlePageImageCache.clear();
            d->continuousImageCache.clear();
            // 验证文档有效性
            int numPages = d->document->numPages();
            if (numPages <= 0) {
                throw std::runtime_error("文档没有有效页面");
            }

            // 测试第一页是否可以访问
            std::unique_ptr<Poppler::Page> testPage(d->document->page(0));
            if (!testPage) {
                throw std::runtime_error("无法访问文档页面");
            }

            if (d->continuousRenderScheduler) {
                d->continuousRenderScheduler->setDocumentSource(d->documentPath,
                                                                numPages);
            }

            d->documentToken = ++g_nextDocumentToken;
            d->singlePageWidget->setDocumentSource(d->documentPath,
                                                   d->documentToken);

            if (d->usesCanvas()) {
                createContinuousPages("document");
                d->isWidgetReady = true;
                if (d->usesCanvasSinglePage() && isFitZoomType()) {
                    applyFitZoom();
                    rebuildContinuousCanvasBlueprint("document-fit");
                }
                scrollToPageInContinuousView(0);
                d->continuousCanvas->setRenderingEnabled(true);
            } else {
                updatePageDisplay();
            }

            setMessage(QString("文档加载成功，共 %1 页").arg(numPages));

        } else {
            d->documentPath.clear();
            d->documentToken = ++g_nextDocumentToken;
            d->singlePageWidget->setDocumentSource(QString(), d->documentToken);
            d->singlePageWidget->setPage(std::unique_ptr<Poppler::Page>());
            d->singlePageImageCache.clear();
            d->continuousImageCache.clear();
            if (d->continuousRenderScheduler) {
                d->continuousRenderScheduler->clearDocumentSource();
            }
            if (d->continuousCanvas) {
                d->continuousCanvas->setDocument(nullptr);
                d->continuousCanvas->setBlueprint(nullptr);
            }
            d->continuousLayoutFingerprintValid = false;
            if (d->annotationModel) {
                d->annotationModel->setDocument(nullptr);
            }
            d->continuousScrollArea->horizontalScrollBar()->setRange(0, 0);
            d->continuousScrollArea->verticalScrollBar()->setRange(0, 0);
            d->continuousCanvas->setContentOffsetX(0.0);
            d->continuousCanvas->setContentOffsetY(0.0);

            setMessage("文档已关闭");
        }

        emit documentChanged(d->document != nullptr);

    } catch (const std::exception& e) {
        // 文档加载失败，清理状态
        d->document = nullptr;
        d->originalPageSizes.clear();
        d->continuousLayoutFingerprintValid = false;
        d->continuousCanvas->setRenderingEnabled(false);
        d->documentPath.clear();
        d->documentToken = ++g_nextDocumentToken;
        d->singlePageWidget->setDocumentSource(QString(), d->documentToken);
        d->singlePageWidget->setPage(std::unique_ptr<Poppler::Page>());
        d->singlePageImageCache.clear();
        d->continuousImageCache.clear();
        if (d->continuousRenderScheduler) {
            d->continuousRenderScheduler->clearDocumentSource();
        }
        if (d->continuousCanvas) {
            d->continuousCanvas->setDocument(nullptr);
            d->continuousCanvas->setBlueprint(nullptr);
        }

        setMessage(QString("文档加载失败: %1").arg(e.what()));
        qDebug() << "Document loading failed:" << e.what();

        emit documentChanged(false);
    }
}

void PDFViewer::clearDocument() { setDocument(nullptr, QString()); }

AnnotationModel* PDFViewer::annotationModel() const {
    return d->annotationModel;
}

void PDFViewer::setAnnotationStoragePath(const QString& storagePath) {
    if (d->annotationModel) {
        d->annotationModel->setStoragePath(storagePath);
    }
}

bool PDFViewer::saveAnnotations() {
    if (!d->annotationModel ||
        !d->annotationModel->saveAnnotationsToStorage()) {
        setMessage(QStringLiteral("批注保存失败"));
        return false;
    }
    setMessage(QStringLiteral("批注已保存"));
    return true;
}

bool PDFViewer::loadAnnotations() {
    if (!d->annotationModel ||
        !d->annotationModel->loadAnnotationsFromStorage()) {
        setMessage(QStringLiteral("没有可加载的批注"));
        return false;
    }
    setMessage(QStringLiteral("批注已加载"));
    return true;
}

void PDFViewer::clearAnnotations() {
    if (d->annotationModel) {
        d->annotationModel->clearAnnotations();
        setMessage(QStringLiteral("批注已清除（保存后生效）"));
    }
}

void PDFViewer::setAnnotationTool(AnnotationType tool) {
    d->annotationTool = tool;
    if (d->continuousCanvas) {
        d->continuousCanvas->setAnnotationTool(tool);
    }
}

void PDFViewer::setAnnotationMode(bool enabled) {
    if (d->continuousCanvas) {
        d->continuousCanvas->setAnnotationMode(enabled);
    }
}

void PDFViewer::setAnnotationColor(const QColor& color) {
    d->annotationColor = color;
    if (d->continuousCanvas) {
        d->continuousCanvas->setAnnotationColor(color);
    }
}

void PDFViewer::setAnnotationOpacity(double opacity) {
    d->annotationOpacity = opacity;
    if (d->continuousCanvas) {
        d->continuousCanvas->setAnnotationOpacity(opacity);
    }
}

void PDFViewer::setAnnotationLineWidth(double width) {
    d->annotationLineWidth = width;
    if (d->continuousCanvas) {
        d->continuousCanvas->setAnnotationLineWidth(width);
    }
}

void PDFViewer::setAnnotationFont(const QString& family, int size) {
    d->annotationFontFamily = family;
    d->annotationFontSize = size;
    if (d->continuousCanvas) {
        d->continuousCanvas->setAnnotationFont(family, size);
    }
}

void PDFViewer::goToPage(int pageNumber) {
    goToPageWithValidation(pageNumber, false);
}

bool PDFViewer::goToPageWithValidation(int pageNumber, bool showMessage) {
    if (!d->document) {
        if (showMessage) {
            setMessage("没有打开的文档");
        }
        return false;
    }

    if (pageNumber < 0 || pageNumber >= d->document->numPages()) {
        if (showMessage) {
            setMessage(
                QString("页码超出范围 (1-%1)").arg(d->document->numPages()));
        }
        return false;
    }

    d->pendingViewportRestore.reset();
    if (d->continuousZoomTimer->isActive()) {
        updateContinuousView("navigation");
    }
    d->currentPageNumber = pageNumber;

    if (d->usesCanvasSinglePage() && isFitZoomType()) {
        applyFitZoom();
    }
    updatePageDisplay();

    if (!d->usesCanvas() && isFitZoomType()) {
        applyFitZoom();
    }

    // Update search highlights for the new page
    updateSearchHighlightsForCurrentPage();

    emit pageChanged(pageNumber);

    if (showMessage) {
        setMessage(QString("跳转到第 %1 页").arg(pageNumber + 1));
    }

    return true;
}

PDFViewerPosition PDFViewer::captureViewport() const {
    if (d->continuousZoomTimer->isActive()) {
        const_cast<PDFViewer*>(this)->updateContinuousView("capture");
    }
    PDFViewerPosition position;
    position.page = d->currentPageNumber;
    position.mode = getViewMode();
    position.zoom = d->zoomController->currentZoom();
    position.zoomType = d->zoomController->zoomType();
    position.rotation = d->currentRotation;
    if (d->usesCanvas()) {
        position.offsetX =
            d->continuousScrollArea->horizontalScrollBar()->value();
        position.offsetY =
            d->continuousScrollArea->verticalScrollBar()->value();
        const auto anchor = d->captureContinuousAnchor(
            QRectF(d->continuousScrollArea->viewport()->rect()).center());
        if (anchor.pageIndex == position.page && d->document) {
            position.pagePoint = anchor.originalPoint;
            position.hasPagePoint = true;
        }
    } else if (d->singlePageWidget && d->singlePageWidget->isFrameReady()) {
        const QPoint viewportCenter =
            d->singlePageScrollArea->viewport()->rect().center();
        const QPoint widgetPoint = d->singlePageWidget->mapFrom(
            d->singlePageScrollArea->viewport(), viewportCenter);
        position.pagePoint =
            d->singlePageWidget->pagePointAtWidgetPoint(widgetPoint);
        position.hasPagePoint = true;
    }
    return position;
}

void PDFViewer::restoreViewport(const PDFViewerPosition& position) {
    if (!d->document || position.page < 0 ||
        position.page >= d->document->numPages()) {
        return;
    }
    if (position.rotation != d->currentRotation) {
        setRotation(position.rotation);
    }
    const bool canvas = d->usesCanvas();
    if (position.zoom > 0.0) {
        // Hold the saved factor during navigation, which can recompute fit.
        setZoom(position.zoom);
    }
    if (!canvas && position.hasPagePoint) {
        d->pendingSinglePageAnchor = position;
        d->hasPendingSinglePageAnchor = true;
    }
    goToPage(position.page);
    if (position.zoom > 0.0) {
        setZoomWithType(position.zoom, position.zoomType);
    }
    if (!canvas) {
        applyPendingSinglePageAnchor();
    } else if (position.hasPagePoint) {
        updateContinuousView("restore");
        const QPointF center =
            QRectF(d->continuousScrollArea->viewport()->rect()).center();
        const Private::ContinuousAnchor anchor{position.page,
                                               position.pagePoint, center};
        d->restoreContinuousAnchor(anchor);
        // Scrollbars can resize the viewport after navigation returns.
        d->pendingViewportRestore = anchor;
        d->continuousResizeTimer->start();
    } else if (getViewMode() == position.mode) {
        d->continuousScrollArea->horizontalScrollBar()->setValue(
            qRound(position.offsetX));
        d->continuousScrollArea->verticalScrollBar()->setValue(
            qRound(position.offsetY));
    }
}

void PDFViewer::nextPage() {
    if (d->document && d->currentPageNumber < d->document->numPages() - 1) {
        goToPage(d->currentPageNumber + 1);
    }
}

void PDFViewer::previousPage() {
    if (d->document && d->currentPageNumber > 0) {
        goToPage(d->currentPageNumber - 1);
    }
}

void PDFViewer::firstPage() {
    if (d->document) {
        goToPage(0);
    }
}

void PDFViewer::lastPage() {
    if (d->document) {
        goToPage(d->document->numPages() - 1);
    }
}

void PDFViewer::zoomIn() { d->zoomController->zoomIn(); }

void PDFViewer::zoomOut() { d->zoomController->zoomOut(); }

void PDFViewer::zoomToFit() {
    if (!d->document) {
        return;
    }
    d->zoomController->setZoom(d->zoomController->currentZoom(),
                               ZoomType::FitPage);
    applyFitZoom();
}

void PDFViewer::zoomToWidth() {
    if (!d->document) {
        return;
    }
    d->zoomController->setZoom(d->zoomController->currentZoom(),
                               ZoomType::FitWidth);
    applyFitZoom();
}

void PDFViewer::setZoom(double factor) { d->zoomController->setZoom(factor); }

int PDFViewer::getPageCount() const {
    return d->document ? d->document->numPages() : 0;
}

double PDFViewer::getCurrentZoom() const {
    return d->zoomController->currentZoom();
}

PDFViewMode PDFViewer::getViewMode() const { return d->currentViewMode; }

int PDFViewer::getCurrentPage() const { return d->currentPageNumber; }

bool PDFViewer::hasDocument() const { return d->document != nullptr; }

void PDFViewer::updatePageDisplay() {
    if (!d->document || d->currentPageNumber < 0 ||
        d->currentPageNumber >= d->document->numPages()) {
        if (!d->usesCanvas()) {
            d->singlePageWidget->setPage(std::unique_ptr<Poppler::Page>(),
                                         d->zoomController->currentZoom(),
                                         d->currentRotation);
        }
        return;
    }

    if (!d->usesCanvas()) {
        // 添加淡入淡出动画
        if (d->fadeAnimation->state() != QAbstractAnimation::Running) {
            d->singlePageWidget->setGraphicsEffect(d->opacityEffect);
            d->fadeAnimation->setStartValue(0.3);
            d->fadeAnimation->setEndValue(1.0);
            d->fadeAnimation->start();
        }

        std::unique_ptr<Poppler::Page> page(
            d->document->page(d->currentPageNumber));
        if (page) {
            d->singlePageWidget->setPage(std::move(page),
                                         d->zoomController->currentZoom(),
                                         d->currentRotation);
        }
    } else if (d->usesCanvas()) {
        if (!d->isWidgetReady) {
            return;
        }

        if (d->usesCanvasSinglePage()) {
            d->continuousZoomTimer->stop();
            d->pendingZoomAnchor.reset();
            rebuildContinuousCanvasBlueprint("single-page-navigation");
        }
        scrollToPageInContinuousView(d->currentPageNumber);
    }
}

void PDFViewer::updateContinuousView(const char* reason) {
    if (!d->document || !d->usesCanvas()) {
        return;
    }

    d->continuousZoomTimer->stop();
    const auto anchor =
        d->pendingZoomAnchor.value_or(d->captureContinuousAnchor(
            QRectF(d->continuousScrollArea->viewport()->rect()).center()));
    d->pendingZoomAnchor.reset();
    rebuildContinuousCanvasBlueprint(reason);
    d->restoreContinuousAnchor(anchor);
}

void PDFViewer::onScaleChanged(double scale) {
    d->zoomController->setZoom(scale);
}

void PDFViewer::setViewMode(PDFViewMode mode) {
    if (mode == d->currentViewMode) {
        return;
    }

    // 保存当前状态
    int savedPageNumber = d->currentPageNumber;
    int savedRotation = d->currentRotation;
    const PDFViewerPosition savedViewport = captureViewport();

    PDFViewMode oldMode = d->currentViewMode;
    d->currentViewMode = mode;
    d->pendingViewportRestore.reset();
    const quint64 activation = ++d->viewActivation;

    try {
        if (d->usesCanvas(mode)) {
            d->continuousProfilingActive = true;
            d->continuousSwitchStart = std::chrono::steady_clock::now();
            d->profiledTargetPage = savedPageNumber;
            d->renderSamplesRemaining = 3;
            LOG_INFO(
                "[continuous-prof] switch start mode=continuous page={} "
                "pages={} zoom={:.3f} rotation={}",
                savedPageNumber, d->document ? d->document->numPages() : 0,
                d->zoomController->currentZoom(), savedRotation);
        } else {
            d->continuousProfilingActive = false;
            d->profiledTargetPage = -1;
            d->renderSamplesRemaining = 0;
        }

        // 切换视图
        if (!d->usesCanvas()) {
            d->currentPageNumber = savedPageNumber;
            d->currentRotation = savedRotation;
            switchToSinglePageMode();
            updatePageDisplay();
            if (isFitZoomType()) {
                applyFitZoom();
            }
            if (savedViewport.hasPagePoint) {
                d->pendingSinglePageAnchor = savedViewport;
                d->hasPendingSinglePageAnchor = true;
                applyPendingSinglePageAnchor();
            }
        } else {
            d->currentPageNumber = savedPageNumber;
            d->currentRotation = savedRotation;
            switchToContinuousMode();

            if (d->usesCanvasSinglePage() && d->document) {
                d->isWidgetReady = true;
                if (isFitZoomType()) {
                    applyFitZoom();
                }
                updatePageDisplay();
                if (savedViewport.hasPagePoint) {
                    d->restoreContinuousAnchor(
                        {savedPageNumber, savedViewport.pagePoint,
                         QRectF(d->continuousScrollArea->viewport()->rect())
                             .center()});
                }
            } else {
                QTimer::singleShot(
                    0, this, [this, activation, savedViewport]() {
                        if (activation != d->viewActivation ||
                            !d->usesCanvas() || !d->document) {
                            return;
                        }

                        auto readyMs = std::chrono::duration_cast<
                                           std::chrono::milliseconds>(
                                           std::chrono::steady_clock::now() -
                                           d->continuousSwitchStart)
                                           .count();
                        LOG_INFO(
                            "[continuous-prof] ready callback elapsed_ms={} "
                            "scroll_max={}",
                            readyMs,
                            d->continuousScrollArea->verticalScrollBar()
                                ->maximum());

                        d->isWidgetReady = true;
                        const int savedPageNumber = d->currentPageNumber;

                        d->visiblePageStart =
                            qMax(0, savedPageNumber - d->renderBuffer);
                        d->visiblePageEnd =
                            qMin(d->document->numPages() - 1,
                                 savedPageNumber + d->renderBuffer);
                        LOG_INFO(
                            "[continuous-prof] initial render window start={} "
                            "end={} "
                            "target_page={}",
                            d->visiblePageStart, d->visiblePageEnd,
                            savedPageNumber);
                        renderVisiblePages();

                        finalizeContinuousModeInitialization(savedPageNumber);
                        if (savedViewport.hasPagePoint &&
                            savedViewport.page == savedPageNumber) {
                            d->restoreContinuousAnchor(
                                {savedPageNumber, savedViewport.pagePoint,
                                 QRectF(d->continuousScrollArea->viewport()
                                            ->rect())
                                     .center()});
                        }

                        auto totalMs = std::chrono::duration_cast<
                                           std::chrono::milliseconds>(
                                           std::chrono::steady_clock::now() -
                                           d->continuousSwitchStart)
                                           .count();
                        LOG_INFO(
                            "[continuous-prof] switch scheduled target page={} "
                            "elapsed_ms={}",
                            savedPageNumber, totalMs);
                    });
            }
        }

        updateSearchHighlightsForCurrentPage();
        emit viewModeChanged(mode);
        setMessage(QString("切换到%1模式").arg(viewModeDisplayName(mode)));

    } catch (const std::exception& e) {
        // 恢复到原来的模式
        d->currentViewMode = oldMode;

        setMessage(QString("切换视图模式失败: %1").arg(e.what()));
        qDebug() << "View mode switch failed:" << e.what();
    }
}

void PDFViewer::switchToSinglePageMode() {
    d->continuousCanvas->setRenderingEnabled(false);
    d->continuousZoomTimer->stop();
    d->continuousResizeTimer->stop();
    d->pendingZoomAnchor.reset();
    d->isWidgetReady = false;
    d->scrollTimer->stop();
    d->visiblePageStart = -1;
    d->visiblePageEnd = -1;
    d->viewStack->setCurrentIndex(0);
}

void PDFViewer::switchToContinuousMode() {
    d->continuousCanvas->setRenderingEnabled(false);
    d->continuousCanvas->setImageCache(d->usesCanvasSinglePage()
                                           ? &d->singlePageImageCache
                                           : &d->continuousImageCache);
    d->continuousZoomTimer->stop();
    d->continuousResizeTimer->stop();
    d->pendingZoomAnchor.reset();
    d->isWidgetReady = false;
    d->scrollTimer->stop();
    d->visiblePageStart = -1;
    d->visiblePageEnd = -1;
    d->viewStack->setCurrentIndex(1);
    if (d->document) {
        createContinuousPages("switch");
        d->continuousCanvas->setRenderingEnabled(true);
    }
}

void PDFViewer::createContinuousPages(const char* reason) {
    rebuildContinuousCanvasBlueprint(reason);
}

void PDFViewer::rebuildContinuousCanvasBlueprint(const char* reason) {
    if (!d->document || !d->continuousCanvas) {
        return;
    }

    auto rebuildStart = std::chrono::steady_clock::now();
    PDFContinuousLayoutOptions options = d->continuousLayoutOptions();
    if (d->usesCanvasSinglePage()) {
        d->continuousCanvas->setSinglePageTargetZoom(options.zoom);
    }
    const auto fingerprint = d->continuousLayoutFingerprintFor(options);
    if (d->continuousLayoutFingerprintValid &&
        d->continuousLayoutFingerprint == fingerprint) {
        LOG_DEBUG(
            "[continuous-prof] skip canvas blueprint rebuild reason={} "
            "page_count={} viewport_w={} zoom_key={} rotation={}",
            reason, fingerprint.pageCount, fingerprint.viewportWidth,
            fingerprint.zoomKey, fingerprint.rotation);
        updateContinuousCanvasGeometry();
        updateVisiblePages();
        return;
    }

    if (d->originalPageSizes.isEmpty()) {
        d->originalPageSizes.reserve(d->document->numPages());
        for (int i = 0; i < d->document->numPages(); ++i) {
            std::unique_ptr<Poppler::Page> page(d->document->page(i));
            d->originalPageSizes.push_back(page ? page->pageSizeF()
                                                : QSizeF(100, 140));
        }
    }

    auto blueprint = std::make_shared<PDFContinuousBlueprint>();
    blueprint->rebuild(d->originalPageSizes, options);
    d->continuousCanvas->setBlueprint(blueprint);
    d->continuousLayoutFingerprint = fingerprint;
    d->continuousLayoutFingerprintValid = true;
    updateContinuousCanvasGeometry();
    updateAllPagesSearchHighlights();
    if (d->annotationModel) {
        QHash<int, QList<PDFAnnotation>> annotationsByPage;
        for (const PDFAnnotation& annotation :
             d->annotationModel->getAllAnnotations()) {
            annotationsByPage[annotation.pageNumber].append(annotation);
        }
        d->continuousCanvas->setAnnotations(annotationsByPage);
    }

    auto rebuildMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - rebuildStart)
                         .count();
    LOG_INFO(
        "[continuous-prof] rebuild canvas blueprint pages={} document_h={:.1f} "
        "elapsed_ms={} reason={} viewport_w={} zoom_key={} rotation={}",
        d->document->numPages(), blueprint->documentHeight(), rebuildMs, reason,
        fingerprint.viewportWidth, fingerprint.zoomKey, fingerprint.rotation);
}

void PDFViewer::handleContinuousResize() {
    if (!d->document || !d->usesCanvas() || !d->continuousCanvas) {
        return;
    }

    auto restore = d->pendingViewportRestore;
    d->pendingViewportRestore.reset();
    if (d->usesCanvasSinglePage() && isFitZoomType()) {
        applyFitZoom();
    }
    updateContinuousView("resize");
    if (restore) {
        restore->viewportPoint =
            QRectF(d->continuousScrollArea->viewport()->rect()).center();
        d->restoreContinuousAnchor(*restore);
    }
}

void PDFViewer::updateContinuousCanvasGeometry() {
    if (!d->continuousCanvas) {
        return;
    }

    const QRect viewportRect = d->continuousScrollArea->viewport()->rect();
    if (d->continuousCanvas->geometry() != viewportRect) {
        d->continuousCanvas->setGeometry(viewportRect);
    }

    const auto blueprint = d->continuousCanvas->blueprint();
    const qreal documentWidth =
        blueprint ? blueprint->documentSize().width() : 0.0;
    const qreal documentHeight = blueprint ? blueprint->documentHeight() : 0.0;
    const int viewportWidth = d->continuousScrollArea->viewport()->width();
    const int viewportHeight = d->continuousScrollArea->viewport()->height();
    const int maxHorizontalOffset =
        qMax(0, qCeil(documentWidth) - viewportWidth);
    const int maxOffset = qMax(0, qCeil(documentHeight) - viewportHeight);
    QScrollBar* horizontalBar = d->continuousScrollArea->horizontalScrollBar();
    horizontalBar->setRange(0, maxHorizontalOffset);
    horizontalBar->setPageStep(viewportWidth);
    horizontalBar->setSingleStep(qMax(16, viewportWidth / 12));
    QScrollBar* verticalBar = d->continuousScrollArea->verticalScrollBar();
    verticalBar->setRange(0, maxOffset);
    verticalBar->setPageStep(viewportHeight);
    verticalBar->setSingleStep(qMax(16, viewportHeight / 12));
    if (d->continuousCanvas) {
        d->continuousCanvas->setContentOffsetX(horizontalBar->value());
    }
    d->continuousCanvas->setContentOffsetY(verticalBar->value());
    d->continuousCanvas->update();
}

void PDFViewer::updateVisiblePages() {
    if (!d->document || !d->usesCanvas() || !d->isWidgetReady ||
        !d->continuousCanvas) {
        return;
    }

    const auto range = d->continuousCanvas->visiblePageRange(
        d->continuousScrollArea->viewport()->height());
    d->visiblePageStart = range.first;
    d->visiblePageEnd = range.second;
    d->continuousCanvas->requestVisiblePageRenders(
        d->continuousCanvas->devicePixelRatioF());
}

void PDFViewer::renderVisiblePages() {
    if (!d->document || !d->isWidgetReady || !d->continuousCanvas) {
        return;
    }
    d->continuousCanvas->requestVisiblePageRenders(
        d->continuousCanvas->devicePixelRatioF());
}

void PDFViewer::onScrollChanged() {
    if (d->usesCanvas()) {
        updateVisiblePages();
    }
}

void PDFViewer::finalizeContinuousModeInitialization(int pageNumber,
                                                     int attemptsRemaining) {
    Q_UNUSED(attemptsRemaining)
    if (!d->usesCanvas() || !d->document) {
        return;
    }

    scrollToPageInContinuousView(pageNumber);
    updateVisiblePages();
}

void PDFViewer::scrollToPageInContinuousView(int pageNumber) {
    if (!d->document || !d->usesCanvas() || !d->continuousCanvas ||
        pageNumber < 0 || pageNumber >= d->document->numPages()) {
        return;
    }

    const auto blueprint = d->continuousCanvas->blueprint();
    if (!blueprint) {
        return;
    }

    const qreal targetOffset = blueprint->scrollOffsetForPage(
        pageNumber, d->continuousScrollArea->viewport()->height(),
        d->usesCanvasSinglePage() ? PageScrollAlignment::Top
                                  : PageScrollAlignment::Center);
    const QRectF pageRect = blueprint->pageContentRect(pageNumber);
    const qreal targetHorizontalOffset =
        pageRect.center().x() -
        d->continuousScrollArea->viewport()->width() / 2.0;
    d->continuousScrollArea->horizontalScrollBar()->setValue(
        qRound(targetHorizontalOffset));
    d->continuousScrollArea->verticalScrollBar()->setValue(
        qRound(targetOffset));
    updateVisiblePages();
}

void PDFViewer::toggleTheme() {
    STYLE.toggleTheme();

    setMessage(QString("已切换到%1主题")
                   .arg(STYLE.currentTheme() == Theme::Dark ? "暗色" : "亮色"));
}

void PDFViewer::updateThemeUI() {
    // 重新应用主界面样式
    setStyleSheet(STYLE.getApplicationStyleSheet());

    // 更新滚动区域样式
    QString scrollStyle =
        STYLE.getPDFViewerStyleSheet() + STYLE.getScrollBarStyleSheet();
    if (d->singlePageScrollArea)
        d->singlePageScrollArea->setStyleSheet(scrollStyle);
    if (d->continuousScrollArea)
        d->continuousScrollArea->setStyleSheet(scrollStyle);

    // 递归更新所有子控件的样式，强制重新绘制
    QList<QWidget*> allWidgets = findChildren<QWidget*>();
    for (QWidget* widget : allWidgets) {
        // 取消样式缓存并重新应用
        widget->style()->unpolish(widget);
        widget->style()->polish(widget);
        widget->update();
    }

    // 强制整体重绘
    update();
    repaint();
}

void PDFViewer::setZoomFromPercentage(int percentage) {
    d->zoomController->setFromPercentage(percentage);
}

void PDFViewer::setZoomWithType(double factor, ZoomType type) {
    if (!d->document || d->document->numPages() == 0) {
        return;
    }
    d->zoomController->setZoom(factor, type);
}

void PDFViewer::zoomToHeight() {
    if (!d->document) {
        return;
    }
    d->zoomController->setZoom(d->zoomController->currentZoom(),
                               ZoomType::FitHeight);
    applyFitZoom();
}

bool PDFViewer::isFitZoomType() const {
    const ZoomType type = d->zoomController->zoomType();
    return type == ZoomType::FitPage || type == ZoomType::FitWidth ||
           type == ZoomType::FitHeight;
}

void PDFViewer::applyFitZoom() {
    if (!d->document) {
        return;
    }
    const ZoomType type = d->zoomController->zoomType();
    if (type != ZoomType::FitPage && type != ZoomType::FitWidth &&
        type != ZoomType::FitHeight) {
        return;
    }

    QAbstractScrollArea* area =
        d->usesCanvas() ? d->continuousScrollArea : d->singlePageScrollArea;
    if (!area || !area->viewport()) {
        return;
    }
    const bool canvasSinglePage = d->usesCanvasSinglePage();
    QSizeF viewportSize = canvasSinglePage ? area->maximumViewportSize()
                                           : area->viewport()->size();
    if (canvasSinglePage) {
        const auto margins = d->continuousLayoutOptions().documentMargins;
        viewportSize -= QSizeF(margins.left() + margins.right(),
                               margins.top() + margins.bottom());
    }
    if (viewportSize.width() <= 0 || viewportSize.height() <= 0) {
        return;
    }

    std::unique_ptr<Poppler::Page> page(
        d->document->page(d->currentPageNumber));
    if (!page) {
        return;
    }
    const QSizeF pageSize = pdf::coord::rotatedPageSizePt(
        {page->pageSizeF(),
         pdf::coord::readerRotationFromDegrees(d->currentRotation)});
    if (pageSize.width() <= 0 || pageSize.height() <= 0) {
        return;
    }

    constexpr double kFitMargin = 0.98;
    const int scrollBarExtent =
        area->style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, area);
    double scale = 1.0;
    switch (type) {
        case ZoomType::FitPage:
            scale = qMin(viewportSize.width() / pageSize.width(),
                         viewportSize.height() / pageSize.height()) *
                    kFitMargin;
            break;
        case ZoomType::FitWidth:
            scale = viewportSize.width() / pageSize.width() * kFitMargin;
            // The fitted page is usually taller than the viewport, so the
            // vertical bar will appear. Reserve its extent up front; otherwise
            // the bar toggles the viewport width and the fit value oscillates.
            if (pageSize.height() * scale > viewportSize.height() &&
                viewportSize.width() > scrollBarExtent) {
                scale = (viewportSize.width() - scrollBarExtent) /
                        pageSize.width() * kFitMargin;
            }
            break;
        case ZoomType::FitHeight:
            scale = viewportSize.height() / pageSize.height() * kFitMargin;
            if (pageSize.width() * scale > viewportSize.width() &&
                viewportSize.height() > scrollBarExtent) {
                scale = (viewportSize.height() - scrollBarExtent) /
                        pageSize.height() * kFitMargin;
            }
            break;
        default:
            return;
    }
    d->zoomController->setZoom(scale, type);
}

void PDFViewer::applySinglePageAnchor(const QPointF& pagePoint,
                                      const QPoint& viewportPosition) {
    if (!d->singlePageWidget || d->usesCanvas()) {
        return;
    }
    QTimer::singleShot(0, this, [this, pagePoint, viewportPosition]() {
        if (!d->document || d->usesCanvas()) {
            return;
        }
        const QPointF widgetPoint =
            d->singlePageWidget->widgetPointForPagePoint(pagePoint);
        if (widgetPoint.isNull()) {
            return;
        }
        QScrollBar* horizontal = d->singlePageScrollArea->horizontalScrollBar();
        QScrollBar* vertical = d->singlePageScrollArea->verticalScrollBar();
        horizontal->setValue(qRound(widgetPoint.x() - viewportPosition.x()));
        vertical->setValue(qRound(widgetPoint.y() - viewportPosition.y()));
    });
}

void PDFViewer::applyPendingSinglePageAnchor() {
    if (!d->hasPendingSinglePageAnchor || d->usesCanvas()) {
        return;
    }
    if (d->pendingSinglePageAnchor.page != d->currentPageNumber) {
        return;
    }
    d->hasPendingSinglePageAnchor = false;
    applySinglePageAnchor(d->pendingSinglePageAnchor.pagePoint,
                          d->singlePageScrollArea->viewport()->rect().center());
}

void PDFViewer::saveZoomSettings() { d->zoomController->saveSettings(); }

void PDFViewer::loadZoomSettings() { d->zoomController->loadSettings(); }

bool PDFViewer::eventFilter(QObject* object, QEvent* event) {
    // During construction the single-page area installs this filter before the
    // continuous area exists, and styling can deliver polish events to it.
    QAbstractScrollArea* continuousArea = d->continuousScrollArea;
    const bool fromContinuousArea =
        continuousArea &&
        (object == continuousArea || object == continuousArea->viewport());
    const bool continuousInput =
        d->usesCanvas() && d->document &&
        (fromContinuousArea || object == d->continuousCanvas);
    auto zoomAt = [this](double factor, const QPointF& globalPosition) {
        if (!qIsFinite(factor) || factor <= 0.0 || !d->continuousScrollArea ||
            qAbs(qBound(0.1, factor, 5.0) - getCurrentZoom()) < 0.001) {
            return;
        }
        d->pendingZoomAnchor = d->captureContinuousAnchor(
            d->continuousScrollArea->viewport()->mapFromGlobal(globalPosition));
        d->zoomController->setZoom(factor);
    };
    if (continuousInput && event->type() == QEvent::Wheel) {
        auto* wheelEvent = static_cast<QWheelEvent*>(event);
        if (wheelEvent->modifiers() & Qt::ControlModifier) {
            const int delta = wheelEvent->angleDelta().y() != 0
                                  ? wheelEvent->angleDelta().y()
                                  : wheelEvent->pixelDelta().y();
            if (delta != 0) {
                zoomAt(getCurrentZoom() * (delta > 0 ? 1.15 : (1.0 / 1.15)),
                       wheelEvent->globalPosition());
            }
            event->accept();
            return true;
        }
    }
#if QT_CONFIG(gestures)
    if (continuousInput && event->type() == QEvent::NativeGesture) {
        auto* gesture = static_cast<QNativeGestureEvent*>(event);
        if (gesture->gestureType() == Qt::ZoomNativeGesture) {
            zoomAt(getCurrentZoom() * (1.0 + gesture->value()),
                   gesture->globalPosition());
            event->accept();
            return true;
        }
    }
#endif

    if (fromContinuousArea && event->type() == QEvent::Resize &&
        d->usesCanvas() && d->document) {
        QResizeEvent* resizeEvent = static_cast<QResizeEvent*>(event);
        const char* resizeObject =
            object == d->continuousScrollArea ? "scrollArea" : "viewport";
        QScrollBar* verticalBar = d->continuousScrollArea->verticalScrollBar();
        const int scrollBarExtent =
            d->continuousScrollArea->style()->pixelMetric(
                QStyle::PM_ScrollBarExtent, nullptr, d->continuousScrollArea);
        const auto resizeFingerprint =
            d->continuousLayoutFingerprintFor(d->continuousLayoutOptions());
        LOG_DEBUG(
            "[continuous-prof] resize event object={} old={}x{} new={}x{} "
            "viewport={}x{} viewport_contents_w={} scroll_area_contents_w={} "
            "vbar_visible={} vbar_max={} vbar_value={} vbar_page_step={} "
            "scrollbar_extent={} zoom={:.4f} rotation={} "
            "fingerprint_valid={} current_viewport_w={} last_viewport_w={} "
            "current_zoom_key={} last_zoom_key={}",
            resizeObject, resizeEvent->oldSize().width(),
            resizeEvent->oldSize().height(), resizeEvent->size().width(),
            resizeEvent->size().height(),
            d->continuousScrollArea->viewport()->width(),
            d->continuousScrollArea->viewport()->height(),
            d->continuousScrollArea->viewport()->contentsRect().width(),
            d->continuousScrollArea->contentsRect().width(),
            verticalBar->isVisible(), verticalBar->maximum(),
            verticalBar->value(), verticalBar->pageStep(), scrollBarExtent,
            d->zoomController->currentZoom(), d->currentRotation,
            d->continuousLayoutFingerprintValid,
            resizeFingerprint.viewportWidth,
            d->continuousLayoutFingerprint.viewportWidth,
            resizeFingerprint.zoomKey, d->continuousLayoutFingerprint.zoomKey);
        d->continuousResizeTimer->start();
    }

    QAbstractScrollArea* singleArea = d->singlePageScrollArea;
    if (singleArea &&
        (object == singleArea || object == singleArea->viewport()) &&
        event->type() == QEvent::Resize && !d->usesCanvas() && d->document &&
        isFitZoomType()) {
        // Recompute fit after the viewport has its new size.
        QTimer::singleShot(0, this, &PDFViewer::applyFitZoom);
    }

    return QWidget::eventFilter(object, event);
}

void PDFViewer::keyPressEvent(QKeyEvent* event) {
    QWidget::keyPressEvent(event);
}

void PDFViewer::setMessage(const QString& message) {
    // 发出信号让主窗口显示消息
    // 这里可以通过信号传递给StatusBar或者其他消息显示组件
    qDebug() << "PDFViewer Message:" << message;
}

void PDFViewer::rotateLeft() {
    if (!d->document || d->document->numPages() == 0) {
        setMessage("没有可旋转的文档");
        return;
    }
    setRotation(d->currentRotation - 90);
}

void PDFViewer::rotateRight() {
    if (!d->document || d->document->numPages() == 0) {
        setMessage("没有可旋转的文档");
        return;
    }
    setRotation(d->currentRotation + 90);
}

void PDFViewer::resetRotation() {
    if (!d->document || d->document->numPages() == 0) {
        setMessage("没有可重置的文档");
        return;
    }
    setRotation(0);
}

void PDFViewer::setRotation(int degrees) {
    // 检查文档有效性
    if (!d->document || d->document->numPages() == 0) {
        qDebug() << "Cannot rotate: no valid d->document";
        return;
    }

    if (degrees % 90 != 0) {
        LOG_WARNING("Unsupported viewer rotation: {}", degrees);
        return;
    }
    degrees = normalizeRotation(degrees);

    if (degrees != d->currentRotation) {
        d->pendingViewportRestore.reset();
        int oldRotation = d->currentRotation;
        d->currentRotation = degrees;

        try {
            // 更新当前视图
            if (!d->usesCanvas()) {
                if (d->currentPageNumber >= 0 &&
                    d->currentPageNumber < d->document->numPages()) {
                    std::unique_ptr<Poppler::Page> page(
                        d->document->page(d->currentPageNumber));
                    if (page) {
                        d->singlePageWidget->setPage(
                            std::move(page), d->zoomController->currentZoom(),
                            d->currentRotation);
                    } else {
                        throw std::runtime_error(
                            "Failed to get page for rotation");
                    }
                }
            } else {
                // 更新连续视图中的所有页面
                updateContinuousViewRotation();
            }

            if (d->currentViewMode == PDFViewMode::SinglePage &&
                isFitZoomType()) {
                applyFitZoom();
            }

            emit rotationChanged(d->currentRotation);
            setMessage(QString("页面已旋转到 %1 度").arg(d->currentRotation));
        } catch (const std::exception& e) {
            // 恢复旧的旋转状态
            d->currentRotation = oldRotation;
            setMessage(QString("旋转失败: %1").arg(e.what()));
            qDebug() << "Rotation failed:" << e.what();
        }
    }
}

void PDFViewer::updateContinuousViewRotation() {
    if (!d->document || !d->usesCanvas()) {
        return;
    }
    updateContinuousView("rotation");
}

// 搜索功能实现
void PDFViewer::showSearch() {
    if (d->searchWidget) {
        d->searchWidget->setVisible(true);
        d->searchWidget->focusSearchInput();
        d->searchWidget->setDocument(d->document);
    }
}

void PDFViewer::hideSearch() {
    if (d->searchWidget) {
        d->searchWidget->setVisible(false);
        d->searchWidget->clearSearch();
        clearSearchHighlights();
    }
}

void PDFViewer::toggleSearch() {
    if (d->searchWidget) {
        if (d->searchWidget->isVisible()) {
            hideSearch();
        } else {
            showSearch();
        }
    }
}

void PDFViewer::findNext() {
    if (d->searchWidget && d->searchWidget->isVisible()) {
        d->searchWidget->nextResult();
    }
}

void PDFViewer::findPrevious() {
    if (d->searchWidget && d->searchWidget->isVisible()) {
        d->searchWidget->previousResult();
    }
}

void PDFViewer::clearSearch() {
    if (d->searchWidget) {
        d->searchWidget->clearSearch();
    }
    clearSearchHighlights();
}

void PDFViewer::copySelectedText() {
    const bool copied = d->usesCanvas()
                            ? d->continuousCanvas->copySelectedText()
                            : d->singlePageWidget->copySelectedText();
    if (copied) {
        setMessage(QStringLiteral("已复制选中文本"));
    }
}

// 搜索相关槽函数
void PDFViewer::onSearchRequested(const QString& query,
                                  const SearchOptions& options) {
    clearSearchHighlights();

    if (!query.isEmpty() && d->document) {
        setMessage(QString("搜索: %1").arg(query));
    }
}

void PDFViewer::onSearchResultSelected(const SearchResult& result) {
    if (result.pageNumber >= 0) {
        goToPage(result.pageNumber);
        d->searchController->highlightCurrent(result);
    }
}

void PDFViewer::onNavigateToSearchResult(int pageNumber) {
    if (pageNumber >= 0 &&
        pageNumber < (d->document ? d->document->numPages() : 0)) {
        goToPage(pageNumber);
        updateSearchHighlightsForCurrentPage();
        setMessage(QString("已导航到第 %1 页的搜索结果").arg(pageNumber + 1));
    }
}

// Search highlighting implementation
void PDFViewer::setSearchResults(const QList<SearchResult>& results) {
    d->searchController->setResults(results);
}

void PDFViewer::setEvidenceHighlights(
    const QVector<Rag::EvidenceHighlightRequest>& highlights) {
    d->singlePageWidget->setEvidenceHighlights(highlights);
    d->continuousCanvas->setEvidenceHighlights(highlights);
}

void PDFViewer::clearEvidenceHighlights() {
    d->singlePageWidget->clearEvidenceHighlights();
    d->continuousCanvas->clearEvidenceHighlights();
}

void PDFViewer::clearSearchHighlights() {
    d->searchController->clear();
    d->singlePageWidget->clearSearchHighlights();
    d->continuousCanvas->clearSearchHighlights();
}

void PDFViewer::highlightCurrentSearchResult(const SearchResult& result) {
    d->searchController->highlightCurrent(result);
}

void PDFViewer::updateSearchHighlightsForCurrentPage() {
    if (!d->usesCanvas() && d->singlePageWidget) {
        QList<SearchResult> pageResults =
            d->searchController->resultsForPage(d->currentPageNumber);
        d->singlePageWidget->setSearchResults(pageResults);

    } else if (d->usesCanvas()) {
        updateAllPagesSearchHighlights();
    }
}

void PDFViewer::updateAllPagesSearchHighlights() {
    if (!d->usesCanvas() || !d->continuousCanvas) {
        return;
    }

    d->continuousCanvas->setSearchResults(d->searchController->resultsByPage());
}

// 书签功能实现
void PDFViewer::addBookmark() {
    if (d->document && d->currentPageNumber >= 0) {
        addBookmarkForPage(d->currentPageNumber);
    }
}

void PDFViewer::addBookmarkForPage(int pageNumber) {
    if (!d->document || pageNumber < 0 ||
        pageNumber >= d->document->numPages()) {
        setMessage("无法添加书签：页面无效");
        return;
    }

    // 发出书签请求信号，让上层组件处理
    emit bookmarkRequested(pageNumber);
    setMessage(QString("已为第 %1 页添加书签").arg(pageNumber + 1));
}

void PDFViewer::removeBookmark() {
    if (d->document && d->currentPageNumber >= 0) {
        // 这里需要与BookmarkWidget集成来实际删除书签
        // 目前只是发出信号
        setMessage(
            QString("已移除第 %1 页的书签").arg(d->currentPageNumber + 1));
    }
}

void PDFViewer::toggleBookmark() {
    if (hasBookmarkForCurrentPage()) {
        removeBookmark();
    } else {
        addBookmark();
    }
}

bool PDFViewer::hasBookmarkForCurrentPage() const {
    // 这里需要与BookmarkWidget集成来检查书签状态
    // 目前返回false作为占位符
    return false;
}

void PDFViewer::setCacheSize(int maxCostMB) {
    const int budget = qMax(0, maxCostMB);
    d->m_renderCache.setMaxCost(budget);
    d->singlePageImageCache.setMaxCostBytes(qint64(budget) * 1024 * 1024);
    d->continuousCanvas->requestVisiblePageRenders(
        d->continuousCanvas->devicePixelRatioF());
    d->continuousCanvas->update();
}

int PDFViewer::getCacheSize() const { return d->m_renderCache.maxCost(); }

void PDFViewer::clearCache() {
    d->m_renderCache.clear();
    d->singlePageImageCache.clear();
    d->continuousImageCache.clear();
    d->continuousCanvas->requestVisiblePageRenders(
        d->continuousCanvas->devicePixelRatioF());
    d->continuousCanvas->update();
}
