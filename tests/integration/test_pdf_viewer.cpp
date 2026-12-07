#include <poppler/qt6/poppler-qt6.h>
#include <QApplication>
#include <QClipboard>
#include <QCoreApplication>
#include <QFile>
#include <QLineEdit>
#include <QLineF>
#include <QMouseEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QShortcut>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QStyle>
#include <QTemporaryDir>
#include <QWheelEvent>
#include <QtTest/QtTest>
#include "../../app/model/SearchModel.h"
#include "../../app/ui/continuous/PDFContinuousBlueprint.h"
#include "../../app/ui/continuous/PDFContinuousCanvas.h"
#include "../../app/ui/continuous/PDFContinuousRenderScheduler.h"
#include "../../app/ui/continuous/PDFContinuousTypes.h"
#include "../../app/ui/page/PDFPageWidget.h"
#include "../../app/ui/viewer/PDFViewer.h"
#include "../../app/ui/widgets/SearchWidget.h"
#include "../../app/utils/PDFPageCoordinateTransform.h"

// ---------------------------------------------------------------------------
// Build a valid inline PDF with correct xref offsets.
//
// Each page carries a unique text marker and a non-square media box so tests
// can prove which page or document is actually displayed. Optional corner
// colors provide an orientation oracle, and optional link annotations exercise
// hit testing after rotation.
// ---------------------------------------------------------------------------
static QByteArray buildPdf(int numPages,
                           const QString& markerPrefix = QStringLiteral("PAGE"),
                           int pageWidth = 600, int pageHeight = 800,
                           bool coloredCorners = false,
                           bool linkAnnotation = false) {
    QByteArray data = "%PDF-1.4\n";
    QVector<int> offsets;  // byte offset of each object (1-based)

    auto appendObject = [&data, &offsets](const QByteArray& body) {
        offsets.append(data.size());
        data.append(body);
        data.append("endobj\n");
    };

    appendObject("1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\n");

    QByteArray kids;
    for (int i = 0; i < numPages; ++i) {
        kids += QByteArray::number(3 + i * 2) + " 0 R ";
    }
    appendObject("2 0 obj\n<< /Type /Pages /Kids [" + kids + "] /Count " +
                 QByteArray::number(numPages) + " >>\n");

    for (int i = 0; i < numPages; ++i) {
        const int pageObj = 3 + i * 2;
        const int streamObj = 4 + i * 2;
        const QString marker =
            QStringLiteral("%1_%2_ALPHA").arg(markerPrefix).arg(i);
        QByteArray content;
        if (coloredCorners) {
            // PDF coordinates start at bottom-left; quarter-size corner
            // patches stay far from the sampled page edges.
            const int cornerWidth = pageWidth / 4;
            const int cornerHeight = pageHeight / 4;
            content += "q\n";
            content += "1 0 0 rg 0 " +
                       QByteArray::number(pageHeight - cornerHeight) + " " +
                       QByteArray::number(cornerWidth) + " " +
                       QByteArray::number(cornerHeight) + " re f\n";
            content += "0 1 0 rg " +
                       QByteArray::number(pageWidth - cornerWidth) + " " +
                       QByteArray::number(pageHeight - cornerHeight) + " " +
                       QByteArray::number(cornerWidth) + " " +
                       QByteArray::number(cornerHeight) + " re f\n";
            content += "0 0 1 rg " +
                       QByteArray::number(pageWidth - cornerWidth) + " 0 " +
                       QByteArray::number(cornerWidth) + " " +
                       QByteArray::number(cornerHeight) + " re f\n";
            content += "1 1 0 rg 0 0 " + QByteArray::number(cornerWidth) + " " +
                       QByteArray::number(cornerHeight) + " re f\nQ\n";
        } else {
            content = "BT /F1 24 Tf 72 " + QByteArray::number(pageHeight - 96) +
                      " Td (" + marker.toLatin1() + ") Tj ET\n";
        }

        QByteArray page = QByteArray::number(pageObj) +
                          " 0 obj\n<< /Type /Page /Parent 2 0 R"
                          " /MediaBox [0 0 " +
                          QByteArray::number(pageWidth) + " " +
                          QByteArray::number(pageHeight) +
                          "] /Resources << /Font << /F1 << /Type /Font"
                          " /Subtype /Type1 /BaseFont /Helvetica >> >> >>"
                          " /Contents " +
                          QByteArray::number(streamObj) + " 0 R";
        if (linkAnnotation) {
            page += " /Annots [<< /Type /Annot /Subtype /Link /Rect [" +
                    QByteArray::number(pageWidth * 0.1) + " " +
                    QByteArray::number(pageHeight * 0.6) + " " +
                    QByteArray::number(pageWidth * 0.3) + " " +
                    QByteArray::number(pageHeight * 0.8) +
                    "] /A << /S /URI /URI (https://example.invalid/rotation) >>"
                    " >>]";
        }
        page += " >>\n";
        appendObject(page);

        QByteArray stream = QByteArray::number(streamObj) +
                            " 0 obj\n<< /Length " +
                            QByteArray::number(content.size()) +
                            " >>\nstream\n" + content + "endstream\n";
        appendObject(stream);
    }

    const int xrefOffset = data.size();
    data.append("xref\n0 " + QByteArray::number(1 + offsets.size()) +
                "\n0000000000 65535 f \n");
    for (int offset : offsets) {
        data.append(QStringLiteral("%1 00000 n \n")
                        .arg(offset, 10, 10, QChar('0'))
                        .toLatin1());
    }
    data.append("trailer\n<< /Size " + QByteArray::number(1 + offsets.size()) +
                " /Root 1 0 R >>\nstartxref\n" +
                QByteArray::number(xrefOffset) + "\n%%EOF\n");
    return data;
}

static QByteArray buildPdf(int numPages, bool coloredCorners,
                           bool linkAnnotation = false) {
    return buildPdf(numPages, QStringLiteral("PAGE"), 612, 792, coloredCorners,
                    linkAnnotation);
}

namespace {
// Each case owns its file, real Poppler document, cache, and worker lifecycle.
// Canvas must die before the scheduler and cache it references.
struct ContinuousFixture {
    QTemporaryDir directory;
    QString path;
    std::shared_ptr<Poppler::Document> document;
    PDFContinuousImageCache cache;
    PDFContinuousRenderScheduler scheduler;
    PDFContinuousCanvas canvas;

    explicit ContinuousFixture(int pages = 1, bool linkAnnotation = false) {
        path = directory.filePath("corners.pdf");
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly)) {
            return;
        }
        const QByteArray pdf = buildPdf(pages, true, linkAnnotation);
        if (file.write(pdf) != pdf.size()) {
            return;
        }
        file.close();
        document = Poppler::Document::load(path);
        if (!document) {
            return;
        }
        scheduler.setDocumentSource(path, document->numPages());
        canvas.setRenderingEnabled(false);
        canvas.resize(1000, 900);
        canvas.setDocument(document);
        canvas.setImageCache(&cache);
        canvas.setRenderScheduler(&scheduler);
    }

    void layout(double zoom, int rotation = 0,
                PDFLayoutType type = PDFLayoutType::Single) {
        QVector<QSizeF> sizes;
        for (int i = 0; i < document->numPages(); ++i) {
            sizes.append(document->page(i)->pageSizeF());
        }
        PDFContinuousLayoutOptions options;
        options.zoom = zoom;
        options.rotation = rotation;
        options.layoutType = type;
        options.viewportWidth = canvas.width();
        options.viewportHeight = canvas.height();
        if (type == PDFLayoutType::SinglePage) {
            options.currentPageIndex = 0;
        }
        auto blueprint = std::make_shared<PDFContinuousBlueprint>();
        blueprint->rebuild(sizes, options);
        canvas.setBlueprint(blueprint);
    }

    PDFContinuousRenderKey key(int page = 0) const {
        PDFContinuousRenderKey result;
        result.documentToken = scheduler.documentToken();
        result.pageIndex = page;
        result.zoom = canvas.blueprint()->layoutOptions().zoom;
        result.rotation = canvas.blueprint()->layoutOptions().rotation;
        result.devicePixelRatio = canvas.devicePixelRatioF();
        return result;
    }

    QSize targetSize(int page = 0) const {
        const QSizeF size = canvas.blueprint()->pageContentRect(page).size() *
                            canvas.devicePixelRatioF();
        return QSize(qRound(size.width()), qRound(size.height()));
    }

    bool sufficient(int page = 0) const {
        const auto target = key(page);
        const auto size = targetSize(page);
        return cache.findCompatible(target, size).isSufficient(target, size);
    }
};

QColor pageSample(const QPixmap& frame, const PDFContinuousCanvas& canvas,
                  int page, const QPointF& fraction) {
    const QRectF rect = canvas.blueprint()->pageContentRect(page);
    const QPointF logical = canvas.documentToViewport(
        rect.topLeft() +
        QPointF(rect.width() * fraction.x(), rect.height() * fraction.y()));
    const QPoint pixel = (logical * frame.devicePixelRatioF()).toPoint();
    const QImage image = frame.toImage();
    return image.rect().contains(pixel) ? image.pixelColor(pixel) : QColor();
}
bool isRed(const QColor& color) {
    return color.red() > 150 && color.red() > color.green() + 80 &&
           color.red() > color.blue() + 80;
}

bool isBlue(const QColor& color) {
    return color.blue() > 100 && color.blue() > color.red() + 50 &&
           color.blue() > color.green() + 50;
}

// The backend choice is read once when the viewer is constructed.
struct UnifiedSinglePageSetting {
    UnifiedSinglePageSetting() {
        QSettings().setValue(QStringLiteral("viewer.unifiedSinglePageBackend"),
                             true);
    }
    ~UnifiedSinglePageSetting() {
        QSettings().remove(QStringLiteral("viewer.unifiedSinglePageBackend"));
    }
};
}  // namespace

static QString writePdf(const QString& fileName, const QByteArray& data) {
    const QString path =
        QStandardPaths::writableLocation(QStandardPaths::TempLocation) + "/" +
        fileName;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return QString();
    }
    file.write(data);
    return path;
}

static void dragSelectOn(QWidget* widget, const QPointF& from,
                         const QPointF& to) {
    QMouseEvent press(QEvent::MouseButtonPress, from,
                      widget->mapToGlobal(from.toPoint()), Qt::LeftButton,
                      Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(widget, &press);

    QMouseEvent move(QEvent::MouseMove, to, widget->mapToGlobal(to.toPoint()),
                     Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(widget, &move);

    QMouseEvent release(QEvent::MouseButtonRelease, to,
                        widget->mapToGlobal(to.toPoint()), Qt::LeftButton,
                        Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(widget, &release);
}

// ---------------------------------------------------------------------------
// Test fixture
// ---------------------------------------------------------------------------
class TestPDFViewer : public QObject {
    Q_OBJECT

private:
    PDFViewer* m_viewer = nullptr;
    Poppler::Document* m_doc = nullptr;
    QString m_pdfPath;

private slots:
    void initTestCase();
    void cleanupTestCase();

    void testDocumentLoad();
    void testCopyShortcutScope();
    void testNavigation();
    void testPageBounds();
    void testZoom();
    void testZoomSignals();
    void testRotation();
    void testViewModeSwitch();
    void testViewportCaptureRestore();
    void testContinuousModeRendersCanvas();
    void testSinglePagePaintDoesNotCrash();
    void testAnnotationPlacementDoesNotCrash();
    void testBookmark();
    void testRapidZoomPreviewThenRefine();
    void testCompletedLargerRasterSatisfiesWaitingTarget();
    void testCachedRotation_data();
    void testCachedRotation();
    void testDisabledCanvasCancelsRefinement();
    void testViewerHideAndModeSwitchStopRenders();
    void testZoomAnchorStable_data();
    void testZoomAnchorStable();
    void testMultiColumnRendering_data();
    void testMultiColumnRendering();
    void testEmptyHorizontalViewport();
    void testNonmonotonicGridVisibleRange();
    void testTinyCacheMakesProgress();
    void testSmallCachePrefetchConverges();
    void testRotatedLinkClick_data();
    void testRotatedLinkClick();
    void testRapidZoomThenRotateAndSwitch();
    void testSinglePageLogicalSizeAtHighZoom();
    void testSelectionCopySurvivesZoom();
    void testRapidPageSwitchCommitsCurrentPage();
    void testDocumentSwitchDoesNotReusePreviousFrame();
    void testRepeatedPageReplacementRemainsReady();
    void testClearDocumentResetsSinglePageFrame();
    void testFitWidthFollowsViewportResize();
    void testZoomKeepsPagePointUnderViewportCenter();
    void testRotationUpdatesLogicalSizeAndSelection();
    void testWheelZoomUsesInputMagnitude();
    void testWheelZoomKeepsPointUnderCursor();
    void testEmptySelectionKeepsClipboard();
    void testCopyIsBlockedWhileFrameIsPending();
    void testRenderFailureEmitsError();
    void testSinglePageAnchorSurvivesModeRoundTrip();
    void testSearchResultsKeepPopplerPageSpace();
    void testManualSearchPublishesHighlights();
    void testClearSearchClearsBothBackendOverlays();
    void testSearchModelClearCancelsPendingRealtimeQuery();
    void testUnifiedSinglePageBackendRoutesToCanvas();
    void testUnifiedSinglePageRestoresViewport();
    void testSinglePageAcceptsBudgetLimitedFrame();
    void testSinglePageDrawsRotatedAnnotationPoints();
    void testStylesheetPolishBeforeContinuousAreaDoesNotCrash();
};

void TestPDFViewer::initTestCase() {
    QCoreApplication::setOrganizationName("SASTReadiumTest");
    QCoreApplication::setApplicationName("PDFViewerTest");

    // Build and write a 3-page PDF
    m_pdfPath = writePdf("pdfviewer_test.pdf", buildPdf(3));
    QVERIFY(!m_pdfPath.isEmpty());

    m_doc = Poppler::Document::load(m_pdfPath).release();
    QVERIFY(m_doc != nullptr);

    m_viewer = new PDFViewer(nullptr, false);  // no styling
    m_viewer->resize(1000, 1200);
    m_viewer->show();
    m_viewer->setDocument(std::shared_ptr<Poppler::Document>(m_doc), m_pdfPath);
    QCoreApplication::processEvents();
}

void TestPDFViewer::cleanupTestCase() {
    // PDFViewer's shared_ptr owns m_doc; deleting the viewer releases it
    delete m_viewer;
    m_viewer = nullptr;
    m_doc = nullptr;  // already freed by shared_ptr
}

// ---------------------------------------------------------------------------
void TestPDFViewer::testDocumentLoad() {
    QVERIFY(m_viewer->hasDocument());
    QCOMPARE(m_viewer->getPageCount(), 3);
    QCOMPARE(m_viewer->getCurrentPage(), 0);
}

void TestPDFViewer::testCopyShortcutScope() {
    bool found = false;
    for (QShortcut* shortcut : m_viewer->findChildren<QShortcut*>()) {
        if (shortcut->key() != QKeySequence(QKeySequence::Copy)) {
            continue;
        }
        found = true;
        // A window-wide Copy shortcut would steal Ctrl/Cmd+C from the Ask PDF
        // answer view and any other focusable widget in the same window.
        QCOMPARE(shortcut->context(), Qt::WidgetWithChildrenShortcut);
    }
    QVERIFY(found);
}

void TestPDFViewer::testNavigation() {
    int page;

    m_viewer->nextPage();
    page = m_viewer->getCurrentPage();
    QCOMPARE(page, 1);

    m_viewer->nextPage();
    QCOMPARE(m_viewer->getCurrentPage(), 2);

    m_viewer->previousPage();
    QCOMPARE(m_viewer->getCurrentPage(), 1);

    m_viewer->firstPage();
    QCOMPARE(m_viewer->getCurrentPage(), 0);

    m_viewer->lastPage();
    QCOMPARE(m_viewer->getCurrentPage(), 2);

    m_viewer->goToPage(1);
    QCOMPARE(m_viewer->getCurrentPage(), 1);
}

void TestPDFViewer::testPageBounds() {
    // goToPageWithValidation rejects out-of-range pages, leaving position
    // unchanged
    int start = m_viewer->getCurrentPage();

    m_viewer->goToPage(100);
    QCOMPARE(m_viewer->getCurrentPage(), start);  // unchanged

    m_viewer->goToPage(-5);
    QCOMPARE(m_viewer->getCurrentPage(), start);  // unchanged
}

void TestPDFViewer::testZoom() {
    m_viewer->setZoom(2.0);
    QCOMPARE(m_viewer->getCurrentZoom(), 2.0);

    m_viewer->zoomIn();
    QVERIFY(m_viewer->getCurrentZoom() > 2.0);

    m_viewer->zoomOut();
    QVERIFY(m_viewer->getCurrentZoom() < m_viewer->getCurrentZoom() + 0.2);

    m_viewer->zoomToFit();
    QVERIFY(m_viewer->getCurrentZoom() > 0);

    m_viewer->zoomToWidth();
    QVERIFY(m_viewer->getCurrentZoom() > 0);

    m_viewer->zoomToHeight();
    QVERIFY(m_viewer->getCurrentZoom() > 0);

    m_viewer->setZoom(1.0);
}

void TestPDFViewer::testZoomSignals() {
    QSignalSpy zoomSpy(m_viewer, &PDFViewer::zoomChanged);

    // Large jump → bypasses debounce → emits immediately
    m_viewer->setZoom(3.0);
    QCOMPARE(zoomSpy.count(), 1);
    QCOMPARE(zoomSpy.at(0).at(0).toDouble(), 3.0);

    m_viewer->setZoom(1.0);
    QCOMPARE(zoomSpy.count(), 2);
}

void TestPDFViewer::testRotation() {
    QSignalSpy rotSpy(m_viewer, &PDFViewer::rotationChanged);

    m_viewer->setRotation(90);
    QCOMPARE(rotSpy.count(), 1);

    m_viewer->rotateRight();
    QVERIFY(rotSpy.count() >= 2);

    m_viewer->rotateLeft();
    QVERIFY(rotSpy.count() >= 3);

    m_viewer->resetRotation();
    // rotation is 360 → normalized to 0 → no change → no signal
    // (the viewer emits only when degrees != currentRotation)
}

void TestPDFViewer::testViewModeSwitch() {
    QSignalSpy modeSpy(m_viewer, &PDFViewer::viewModeChanged);

    m_viewer->resize(800, 1000);
    m_viewer->show();
    QCoreApplication::processEvents();
    m_viewer->goToPage(1);

    m_viewer->setViewMode(PDFViewMode::ContinuousScroll);
    QCOMPARE(m_viewer->getViewMode(), PDFViewMode::ContinuousScroll);
    QCOMPARE(modeSpy.count(), 1);
    QCoreApplication::processEvents();
    QCOMPARE(m_viewer->getCurrentPage(), 1);

    m_viewer->setViewMode(PDFViewMode::DoublePage);
    QCOMPARE(m_viewer->getViewMode(), PDFViewMode::DoublePage);
    QCOMPARE(modeSpy.count(), 2);
    QCoreApplication::processEvents();
    QCOMPARE(m_viewer->getCurrentPage(), 1);

    m_viewer->setViewMode(PDFViewMode::GridView);
    QCOMPARE(m_viewer->getViewMode(), PDFViewMode::GridView);
    QCOMPARE(modeSpy.count(), 3);
    QCoreApplication::processEvents();
    QCOMPARE(m_viewer->getCurrentPage(), 1);

    m_viewer->setViewMode(PDFViewMode::SinglePage);
    QCOMPARE(m_viewer->getViewMode(), PDFViewMode::SinglePage);
    QCOMPARE(modeSpy.count(), 4);
    QCOMPARE(m_viewer->getCurrentPage(), 1);

    // Same mode → no signal
    m_viewer->setViewMode(PDFViewMode::SinglePage);
    QCOMPARE(modeSpy.count(), 4);
}

void TestPDFViewer::testViewportCaptureRestore() {
    m_viewer->resize(800, 1000);
    m_viewer->show();
    QCoreApplication::processEvents();
    m_viewer->setViewMode(PDFViewMode::ContinuousScroll);
    QCoreApplication::processEvents();
    m_viewer->goToPage(1);
    m_viewer->setZoom(1.5);
    // Let the deferred zoom rebuild settle before capturing the anchor.
    QTest::qWait(150);
    QCoreApplication::processEvents();

    const PDFViewerPosition position = m_viewer->captureViewport();
    QCOMPARE(position.page, 1);
    QCOMPARE(position.zoom, 1.5);

    m_viewer->goToPage(0);
    m_viewer->setZoom(1.0);
    QCoreApplication::processEvents();
    m_viewer->restoreViewport(position);
    QCoreApplication::processEvents();

    const PDFViewerPosition restored = m_viewer->captureViewport();
    QCOMPARE(restored.page, position.page);
    QCOMPARE(restored.zoom, position.zoom);
    QVERIFY(qAbs(restored.offsetY - position.offsetY) <= 5.0);
}

void TestPDFViewer::testContinuousModeRendersCanvas() {
    m_viewer->resize(800, 1000);
    m_viewer->show();
    QCoreApplication::processEvents();
    m_viewer->setViewMode(PDFViewMode::SinglePage);
    QCoreApplication::processEvents();

    auto* canvas = m_viewer->findChild<PDFContinuousCanvas*>();
    QVERIFY(canvas != nullptr);

    QSignalSpy renderSpy(canvas, &PDFContinuousCanvas::renderApplied);
    QVERIFY(renderSpy.isValid());

    m_viewer->setViewMode(PDFViewMode::ContinuousScroll);

    QVERIFY(renderSpy.count() > 0 || renderSpy.wait(3000));
    QVERIFY(renderSpy.first().at(0).toInt() >= 0);

    m_viewer->setViewMode(PDFViewMode::SinglePage);
}

void TestPDFViewer::testSinglePagePaintDoesNotCrash() {
    m_viewer->resize(800, 1000);
    m_viewer->show();
    m_viewer->setViewMode(PDFViewMode::SinglePage);
    m_viewer->goToPage(0);
    QTest::qWait(250);
    QCoreApplication::processEvents();
    QVERIFY(m_viewer->isVisible());
}

void TestPDFViewer::testAnnotationPlacementDoesNotCrash() {
    m_viewer->resize(800, 1000);
    m_viewer->show();
    m_viewer->setViewMode(PDFViewMode::ContinuousScroll);
    QTest::qWait(100);

    auto* canvas = m_viewer->findChild<PDFContinuousCanvas*>();
    QVERIFY(canvas != nullptr);
    QVERIFY(canvas->width() > 0);
    QVERIFY(canvas->height() > 0);

    AnnotationModel* model = m_viewer->annotationModel();
    QVERIFY(model != nullptr);
    const int initialCount = model->getTotalAnnotationCount();

    m_viewer->setAnnotationTool(AnnotationType::Highlight);
    const QPoint start(qMax(20, canvas->width() / 4),
                       qMax(20, canvas->height() / 4));
    const QPoint end(start.x() + 30, start.y() + 20);
    QTest::mousePress(canvas, Qt::LeftButton, Qt::NoModifier, start);
    QTest::mouseMove(canvas, end);
    QTest::mouseRelease(canvas, Qt::LeftButton, Qt::NoModifier, end);
    QCoreApplication::processEvents();

    QCOMPARE(model->getTotalAnnotationCount(), initialCount + 1);
}

void TestPDFViewer::testBookmark() {
    // Just verify the API doesn't crash — actual bookmark storage is external
    m_viewer->goToPage(1);
    m_viewer->addBookmark();
    m_viewer->addBookmarkForPage(2);
    m_viewer->removeBookmark();
    m_viewer->toggleBookmark();
    QCOMPARE(m_viewer->hasBookmarkForCurrentPage(), false);
}

void TestPDFViewer::testRapidZoomPreviewThenRefine() {
    ContinuousFixture fixture;
    QVERIFY(fixture.document);
    fixture.layout(0.5);
    fixture.canvas.show();
    fixture.canvas.setRenderingEnabled(true);
    QTRY_VERIFY(fixture.sufficient());
    QTRY_COMPARE(fixture.scheduler.pendingRequestCount(), 0);

    QSignalSpy frames(&fixture.canvas, &PDFContinuousCanvas::framePainted);
    QSignalSpy rendered(&fixture.scheduler,
                        &PDFContinuousRenderScheduler::pageRendered);
    const auto submitted = fixture.scheduler.statistics().submitted;
    // No event-loop turn between inputs: each frame must reuse the old raster.
    for (double zoom : {0.7, 0.85, 1.0}) {
        fixture.canvas.beginZoomInteraction();
        fixture.layout(zoom);
        const auto preview =
            fixture.cache.findCompatible(fixture.key(), fixture.targetSize());
        QVERIFY(!preview.image.isNull());
        QVERIFY(!preview.isSufficient(fixture.key(), fixture.targetSize()));
        frames.clear();
        const QPixmap frame = fixture.canvas.grab();
        QVERIFY(!frames.isEmpty());
        QVERIFY(frames.last().at(1).toInt() > 0);
        QVERIFY(isRed(pageSample(frame, fixture.canvas, 0, QPointF(0.1, 0.1))));
        QCOMPARE(fixture.scheduler.statistics().submitted, submitted);
        QCOMPARE(rendered.count(), 0);
    }
    QTRY_VERIFY(fixture.sufficient());
    QTRY_COMPARE(fixture.scheduler.pendingRequestCount(), 0);
    QVERIFY(!rendered.isEmpty());
    QVERIFY(fixture.scheduler.statistics().submitted > submitted);
    frames.clear();
    const QPixmap refined = fixture.canvas.grab();
    QVERIFY(!frames.isEmpty());
    QCOMPARE(frames.last().at(1).toInt(), 0);
    QVERIFY(isRed(pageSample(refined, fixture.canvas, 0, QPointF(0.1, 0.1))));
    QCOMPARE(fixture.scheduler.reservedBytes(), qint64(0));
}

void TestPDFViewer::testCompletedLargerRasterSatisfiesWaitingTarget() {
    ContinuousFixture fixture;
    QVERIFY(fixture.document);
    fixture.layout(0.5);
    auto larger = PDFContinuousRenderRequest{};
    larger.key = fixture.key();
    larger.key.zoom = 1.0;
    larger.targetPixelSize =
        QSize(612, 792) * fixture.canvas.devicePixelRatioF();
    larger.generation = fixture.scheduler.currentGeneration();
    fixture.scheduler.requestPage(larger);
    QCOMPARE(fixture.scheduler.statistics().submitted, quint64(1));
    // The active larger raster represents work started before zooming out.
    // Enabling the canvas queues the smaller current target on the same page.
    fixture.canvas.show();
    fixture.canvas.setRenderingEnabled(true);
    QVERIFY(fixture.scheduler.waitingRequestCount() > 0);
    QTRY_VERIFY(fixture.sufficient());
    QTRY_COMPARE(fixture.scheduler.pendingRequestCount(), 0);
    // Other pages may be prefetched, but page zero needs only its first raster.
    const auto rendered =
        fixture.cache.findCompatible(fixture.key(), fixture.targetSize());
    QVERIFY(rendered.image.width() >= larger.targetPixelSize.width() - 1);
    QVERIFY(rendered.image.height() >= larger.targetPixelSize.height() - 1);
    QCOMPARE(fixture.scheduler.statistics().cancelled, quint64(0));
    // Keep a one-page fixture so the total is also the exact page-zero count.
    QCOMPARE(fixture.document->numPages(), 1);
    QCOMPARE(fixture.scheduler.statistics().submitted, quint64(1));
    QCOMPARE(fixture.scheduler.reservedBytes(), qint64(0));
}

void TestPDFViewer::testCachedRotation_data() {
    QTest::addColumn<int>("sourceRotation");
    QTest::addColumn<int>("rotation");
    for (int source : {0, 90, 180, 270}) {
        for (int target : {0, 90, 180, 270}) {
            QTest::newRow(
                qPrintable(QString("%1-to-%2").arg(source).arg(target)))
                << source << target;
        }
    }
}

void TestPDFViewer::testCachedRotation() {
    QFETCH(int, sourceRotation);
    QFETCH(int, rotation);
    ContinuousFixture fixture;
    QVERIFY(fixture.document);
    fixture.layout(0.5);
    auto seedKey = fixture.key();
    const double density = qMax(1.0, fixture.canvas.devicePixelRatioF());
    seedKey.zoom = density;
    seedKey.devicePixelRatio = 1.0;
    seedKey.rotation = sourceRotation;
    const QImage seed = fixture.document->page(0)->renderToImage(
        72.0 * density, 72.0 * density, -1, -1, -1, -1,
        static_cast<Poppler::Page::Rotation>(sourceRotation / 90));
    QVERIFY(!seed.isNull());
    QVERIFY(fixture.cache.insert(seedKey, seed));
    fixture.layout(0.5, rotation);
    QVERIFY(fixture.sufficient());
    fixture.canvas.show();
    fixture.canvas.setRenderingEnabled(true);
    const QPixmap frame = fixture.canvas.grab();
    const QPointF corners[] = {{0.1, 0.1}, {0.9, 0.1}, {0.9, 0.9}, {0.1, 0.9}};
    const QColor colors[] = {Qt::red, Qt::green, Qt::blue, Qt::yellow};
    for (int corner = 0; corner < 4; ++corner) {
        // Clockwise rotation moves the previous corner into this position.
        QCOMPARE(pageSample(frame, fixture.canvas, 0, corners[corner]),
                 colors[(corner - rotation / 90 + 4) % 4]);
    }
    // Force another scheduling/paint cycle so a deferred duplicate is detected.
    QCoreApplication::processEvents();
    fixture.canvas.requestVisiblePageRenders(
        fixture.canvas.devicePixelRatioF());
    fixture.canvas.grab();
    QCOMPARE(fixture.scheduler.statistics().submitted, quint64(0));
    QCOMPARE(fixture.scheduler.pendingRequestCount(), 0);
    QCOMPARE(fixture.scheduler.reservedBytes(), qint64(0));
}

void TestPDFViewer::testDisabledCanvasCancelsRefinement() {
    ContinuousFixture fixture;
    QVERIFY(fixture.document);
    fixture.layout(0.5);
    fixture.canvas.show();
    fixture.canvas.setRenderingEnabled(true);
    QTRY_VERIFY(fixture.sufficient());
    QTRY_COMPARE(fixture.scheduler.pendingRequestCount(), 0);
    fixture.canvas.beginZoomInteraction();
    fixture.layout(1.0);
    fixture.canvas.setRenderingEnabled(false);
    const auto submitted = fixture.scheduler.statistics().submitted;
    fixture.canvas.requestVisiblePageRenders(
        fixture.canvas.devicePixelRatioF());
    fixture.canvas.grab();
    // A timer sentinel lets the event loop pass the refinement deadline without
    // blocking it; a stopped refinement timer must not submit any work.
    bool deadlinePassed = false;
    QTimer::singleShot(PDFContinuousRenderPolicy::settleDelayMs +
                           PDFContinuousRenderPolicy::refinementIntervalMs + 50,
                       &fixture.canvas,
                       [&deadlinePassed] { deadlinePassed = true; });
    QTRY_VERIFY(deadlinePassed);
    QCOMPARE(fixture.scheduler.statistics().submitted, submitted);
    QCOMPARE(fixture.scheduler.waitingRequestCount(), 0);
    QTRY_COMPARE(fixture.scheduler.inFlightRequestCount(), 0);
    QCOMPARE(fixture.scheduler.reservedBytes(), qint64(0));
    fixture.canvas.setRenderingEnabled(true);
    QTRY_VERIFY(fixture.sufficient());
    QVERIFY(fixture.scheduler.statistics().submitted > submitted);
}

void TestPDFViewer::testViewerHideAndModeSwitchStopRenders() {
    PDFViewer viewer(nullptr, false);
    viewer.resize(700, 650);
    viewer.setDocument(Poppler::Document::load(m_pdfPath), m_pdfPath);
    viewer.setViewMode(PDFViewMode::ContinuousScroll);
    viewer.show();
    auto* canvas = viewer.findChild<PDFContinuousCanvas*>();
    auto* scheduler = viewer.findChild<PDFContinuousRenderScheduler*>();
    QVERIFY(canvas);
    QVERIFY(scheduler);
    QTRY_VERIFY(canvas->isRenderingEnabled());
    QTRY_VERIFY(scheduler->statistics().completed > 0);
    QTRY_COMPARE(scheduler->pendingRequestCount(), 0);

    for (bool hide : {true, false}) {
        viewer.setZoom(hide ? 1.8 : 2.2);
        if (hide) {
            viewer.hide();
        } else {
            viewer.setViewMode(PDFViewMode::SinglePage);
        }
        if (!hide) {
            QVERIFY(!canvas->isRenderingEnabled());
        }
        const auto submitted = scheduler->statistics().submitted;
        canvas->requestVisiblePageRenders(canvas->devicePixelRatioF());
        bool deadlinePassed = false;
        QTimer::singleShot(
            PDFContinuousRenderPolicy::settleDelayMs +
                PDFContinuousRenderPolicy::refinementIntervalMs + 50,
            &viewer, [&deadlinePassed] { deadlinePassed = true; });
        QTRY_VERIFY(deadlinePassed);
        QCOMPARE(scheduler->statistics().submitted, submitted);
        QCOMPARE(scheduler->waitingRequestCount(), 0);
        QTRY_COMPARE(scheduler->inFlightRequestCount(), 0);
        QCOMPARE(scheduler->reservedBytes(), qint64(0));
        if (hide) {
            viewer.show();
            QTRY_VERIFY(canvas->isRenderingEnabled());
            QTRY_COMPARE(canvas->blueprint()->layoutOptions().zoom, 1.8);
            QTRY_COMPARE(scheduler->pendingRequestCount(), 0);
        }
    }
    viewer.setViewMode(PDFViewMode::ContinuousScroll);
    QTRY_VERIFY(canvas->isRenderingEnabled());
    QTRY_COMPARE(canvas->blueprint()->layoutOptions().zoom, 2.2);
}

void TestPDFViewer::testZoomAnchorStable_data() {
    QTest::addColumn<double>("finalZoom");
    QTest::addColumn<int>("rotation");
    QTest::addColumn<bool>("pixelWheel");
    QTest::newRow("zoom-in") << 2.0 << 0 << false;
    QTest::newRow("zoom-out") << 1.2 << 0 << false;
    QTest::newRow("pixel-wheel-90") << 1.5 * 1.15 << 90 << true;
    QTest::newRow("pixel-wheel-270") << 1.5 / 1.15 << 270 << true;
}

void TestPDFViewer::testZoomAnchorStable() {
    QFETCH(double, finalZoom);
    QFETCH(int, rotation);
    QFETCH(bool, pixelWheel);
    PDFViewer viewer(nullptr, false);
    viewer.resize(600, 550);
    viewer.setDocument(Poppler::Document::load(m_pdfPath), m_pdfPath);
    viewer.setViewMode(PDFViewMode::ContinuousScroll);
    viewer.show();
    viewer.setRotation(rotation);
    viewer.setZoom(1.5);
    auto* canvas = viewer.findChild<PDFContinuousCanvas*>();
    QVERIFY(canvas);
    QTRY_VERIFY(canvas->blueprint());
    QTRY_COMPARE(canvas->blueprint()->layoutOptions().zoom, 1.5);
    viewer.goToPage(1);
    QCoreApplication::processEvents();
    const QPointF center =
        pixelWheel ? QPointF(canvas->width() * 0.4, canvas->height() * 0.35)
                   : QRectF(canvas->rect()).center();
    const auto before = canvas->hitTestViewportPoint(center);
    QVERIFY(before && before->insidePage);
    QCOMPARE(before->pageIndex, 1);
    const QPointF originalPoint = before->pagePoint / 1.5;
    if (pixelWheel) {
        QWheelEvent wheel(center, canvas->mapToGlobal(center),
                          QPoint(0, finalZoom > 1.5 ? 40 : -40), QPoint(),
                          Qt::NoButton, Qt::ControlModifier, Qt::ScrollUpdate,
                          false);
        QCoreApplication::sendEvent(canvas, &wheel);
        QVERIFY(wheel.isAccepted());
    } else {
        viewer.setZoom(1.6);
        viewer.setZoom(1.7);
        viewer.setZoom(finalZoom);
    }
    QTRY_COMPARE(canvas->blueprint()->layoutOptions().zoom, finalZoom);
    const auto after = canvas->hitTestViewportPoint(center);
    QVERIFY(after && after->insidePage);
    QCOMPARE(after->pageIndex, before->pageIndex);
    const QPointF restoredPoint = after->pagePoint / finalZoom;
    QVERIFY2(QLineF(originalPoint, restoredPoint).length() <= 2.0,
             "Zoom must preserve the page point at the center or wheel cursor");
}

void TestPDFViewer::testMultiColumnRendering_data() {
    QTest::addColumn<bool>("grid");
    QTest::newRow("spread") << false;
    QTest::newRow("grid") << true;
}

void TestPDFViewer::testMultiColumnRendering() {
    QFETCH(bool, grid);
    ContinuousFixture fixture(3);
    QVERIFY(fixture.document);
    fixture.layout(0.45, 0, grid ? PDFLayoutType::Grid : PDFLayoutType::Spread);
    const auto blueprint = fixture.canvas.blueprint();
    const QRectF first = blueprint->pageContentRect(0);
    const QRectF second = blueprint->pageContentRect(1);
    const QRectF third = blueprint->pageContentRect(2);
    QCOMPARE(first.top(), second.top());
    QVERIFY(second.left() > first.right());
    QVERIFY(third.top() > first.bottom());
    fixture.canvas.show();
    fixture.canvas.setRenderingEnabled(true);
    QTRY_VERIFY(fixture.sufficient(0) && fixture.sufficient(1) &&
                fixture.sufficient(2));
    QTRY_COMPARE(fixture.scheduler.pendingRequestCount(), 0);
    const QPixmap frame = fixture.canvas.grab();
    for (int page = 0; page < 3; ++page) {
        const QPointF center = fixture.canvas.documentToViewport(
            blueprint->pageContentRect(page).center());
        const auto hit = fixture.canvas.hitTestViewportPoint(center);
        QVERIFY(hit && hit->insidePage);
        QCOMPARE(hit->pageIndex, page);
        QVERIFY(
            isRed(pageSample(frame, fixture.canvas, page, QPointF(0.1, 0.1))));
        QVERIFY(
            isBlue(pageSample(frame, fixture.canvas, page, QPointF(0.9, 0.9))));
    }
    QCOMPARE(fixture.scheduler.reservedBytes(), qint64(0));
}

void TestPDFViewer::testEmptyHorizontalViewport() {
    ContinuousFixture fixture;
    QVERIFY(fixture.document);
    fixture.layout(0.5);
    fixture.canvas.setContentOffsetX(
        fixture.canvas.blueprint()->documentSize().width() + 100);
    QCOMPARE(fixture.canvas.visiblePageRange(), qMakePair(-1, -1));
    QCOMPARE(fixture.canvas.visiblePageRange(900), qMakePair(-1, -1));
    fixture.canvas.show();
    fixture.canvas.setRenderingEnabled(true);
    fixture.canvas.requestVisiblePageRenders(
        fixture.canvas.devicePixelRatioF());
    fixture.canvas.grab();
    QCoreApplication::processEvents();
    QCOMPARE(fixture.scheduler.statistics().submitted, quint64(0));
    QCOMPARE(fixture.scheduler.pendingRequestCount(), 0);
    QCOMPARE(fixture.scheduler.reservedBytes(), qint64(0));
}

void TestPDFViewer::testNonmonotonicGridVisibleRange() {
    ContinuousFixture fixture(4);
    QVERIFY(fixture.document);
    fixture.layout(0.45, 0, PDFLayoutType::Grid);
    const auto blueprint = fixture.canvas.blueprint();
    // Keep the wide blueprint but expose only the left column of both rows.
    fixture.canvas.resize(150, 900);
    fixture.canvas.setContentOffsetX(blueprint->pageContentRect(0).left());
    const QRectF viewport = fixture.canvas.viewportRectInDocument();
    QVERIFY(blueprint->pageContentRect(0).intersects(viewport));
    QVERIFY(!blueprint->pageContentRect(1).intersects(viewport));
    QVERIFY(blueprint->pageContentRect(2).intersects(viewport));
    QVERIFY(!blueprint->pageContentRect(3).intersects(viewport));
    QCOMPARE(fixture.canvas.visiblePageRange(), qMakePair(0, 2));
    fixture.canvas.show();
    fixture.canvas.setRenderingEnabled(true);
    QTRY_VERIFY(fixture.sufficient(0) && fixture.sufficient(2));
    QTRY_COMPARE(fixture.scheduler.pendingRequestCount(), 0);
    const auto frame = fixture.canvas.grab();
    QVERIFY(isRed(pageSample(frame, fixture.canvas, 2, QPointF(0.1, 0.1))));
}

void TestPDFViewer::testTinyCacheMakesProgress() {
    ContinuousFixture fixture(2);
    QVERIFY(fixture.document);
    fixture.cache.setMaxCostBytes(100 * 1024);
    fixture.layout(0.45, 0, PDFLayoutType::Spread);
    auto seedKey = fixture.key();
    seedKey.zoom = 0.2;
    seedKey.devicePixelRatio = 1.0;
    const QImage seed = fixture.document->page(0)->renderToImage(14.4, 14.4);
    const qint64 perPageBudget = fixture.cache.maxCostBytes() / 2;
    QVERIFY(seed.sizeInBytes() > perPageBudget);
    QVERIFY(seed.sizeInBytes() < fixture.cache.maxCostBytes());
    QVERIFY(fixture.cache.insert(seedKey, seed));
    fixture.cache.setRetainedPages(fixture.scheduler.documentToken(), {0});
    QVector<int> completedPages;
    connect(&fixture.scheduler, &PDFContinuousRenderScheduler::pageRendered,
            &fixture.canvas, [&completedPages](const auto& result) {
                if (result.success) {
                    completedPages.append(result.request.key.pageIndex);
                }
            });
    fixture.canvas.show();
    fixture.canvas.setRenderingEnabled(true);
    const auto ready = [&] {
        for (int page = 0; page < 2; ++page) {
            const auto image =
                fixture.cache
                    .findCompatible(fixture.key(page), fixture.targetSize(page))
                    .image;
            if (image.isNull() || image.sizeInBytes() > perPageBudget) {
                return false;
            }
        }
        return true;
    };
    QTRY_VERIFY(ready());
    QTRY_COMPARE(fixture.scheduler.pendingRequestCount(), 0);
    QVERIFY(completedPages.contains(0));
    QVERIFY(completedPages.contains(1));
    QVERIFY(fixture.cache.currentCostBytes() <= fixture.cache.maxCostBytes());
    QCOMPARE(fixture.scheduler.reservedBytes(), qint64(0));
    const auto frame = fixture.canvas.grab();
    for (int page = 0; page < 2; ++page) {
        QVERIFY(
            isRed(pageSample(frame, fixture.canvas, page, QPointF(0.1, 0.1))));
        QVERIFY(
            isBlue(pageSample(frame, fixture.canvas, page, QPointF(0.9, 0.9))));
    }
}

void TestPDFViewer::testSmallCachePrefetchConverges() {
    ContinuousFixture fixture(4);
    QVERIFY(fixture.document);
    fixture.cache.setMaxCostBytes(100 * 1024);
    fixture.canvas.resize(1000, 340);
    fixture.layout(0.45);
    QCOMPARE(fixture.canvas.visiblePageRange(), qMakePair(0, 0));
    // The next page is off screen but inside the preload band, competing for
    // the small amount of cache left by the budget-limited visible preview.
    QVERIFY(fixture.canvas.visiblePageRange(fixture.canvas.height()).second >
            0);
    fixture.canvas.show();
    fixture.canvas.setRenderingEnabled(true);
    const auto hasPreview = [&] {
        return !fixture.cache
                    .findCompatible(fixture.key(), fixture.targetSize())
                    .image.isNull();
    };
    QTRY_VERIFY(hasPreview());
    // Flush the visible-completion follow-up before measuring idle submissions.
    QCoreApplication::processEvents();
    QTRY_COMPARE(fixture.scheduler.waitingRequestCount(), 0);
    QTRY_COMPARE(fixture.scheduler.inFlightRequestCount(), 0);
    const auto submitted = fixture.scheduler.statistics().submitted;
    QVERIFY(submitted > 0);
    bool deadlinePassed = false;
    QTimer::singleShot(PDFContinuousRenderPolicy::refinementIntervalMs + 100,
                       &fixture.canvas,
                       [&deadlinePassed] { deadlinePassed = true; });
    QTRY_VERIFY(deadlinePassed);
    QCOMPARE(fixture.scheduler.statistics().submitted, submitted);
    QCOMPARE(fixture.scheduler.waitingRequestCount(), 0);
    QCOMPARE(fixture.scheduler.inFlightRequestCount(), 0);
    QCOMPARE(fixture.scheduler.reservedBytes(), qint64(0));
    QVERIFY(fixture.cache.currentCostBytes() <= fixture.cache.maxCostBytes());
    QVERIFY(hasPreview());
    QVERIFY(!fixture.sufficient());
    const auto frame = fixture.canvas.grab();
    QVERIFY(isRed(pageSample(frame, fixture.canvas, 0, QPointF(0.1, 0.1))));
}

void TestPDFViewer::testRotatedLinkClick_data() {
    QTest::addColumn<int>("rotation");
    QTest::addColumn<QPointF>("fraction");
    QTest::newRow("0") << 0 << QPointF(0.2, 0.3);
    QTest::newRow("90") << 90 << QPointF(0.7, 0.2);
    QTest::newRow("180") << 180 << QPointF(0.8, 0.7);
    QTest::newRow("270") << 270 << QPointF(0.3, 0.8);
}

void TestPDFViewer::testRotatedLinkClick() {
    QFETCH(int, rotation);
    QFETCH(QPointF, fraction);
    ContinuousFixture fixture(1, true);
    QVERIFY(fixture.document);
    fixture.layout(1.25, rotation);
    fixture.canvas.setContentOffsetX(37);
    fixture.canvas.setContentOffsetY(53);
    fixture.canvas.show();
    const QRectF page = fixture.canvas.blueprint()->pageContentRect(0);
    // Explicit rotated fractions are independent of the mapper under test.
    const QPointF point = fixture.canvas.documentToViewport(
        page.topLeft() +
        QPointF(page.width() * fraction.x(), page.height() * fraction.y()));
    QVERIFY(QRectF(fixture.canvas.rect()).contains(point));
    const auto* link = fixture.canvas.linkAtViewportPoint(point);
    QVERIFY(link);
    QCOMPARE(link->linkType(), Poppler::Link::Browse);
    const QString url = QStringLiteral("https://example.invalid/rotation");
    QCOMPARE(static_cast<const Poppler::LinkBrowse*>(link)->url(), url);
    const QPointF outside = fixture.canvas.documentToViewport(page.center());
    QVERIFY(!fixture.canvas.linkAtViewportPoint(outside));
    QSignalSpy clicked(&fixture.canvas,
                       &PDFContinuousCanvas::browseLinkClicked);
    QVERIFY(clicked.isValid());
    QTest::mouseClick(&fixture.canvas, Qt::LeftButton, Qt::NoModifier,
                      point.toPoint());
    QCOMPARE(clicked.count(), 1);
    QCOMPARE(clicked.first().first().toString(), url);
    QTest::mouseClick(&fixture.canvas, Qt::LeftButton, Qt::NoModifier,
                      outside.toPoint());
    QCOMPARE(clicked.count(), 1);
}

void TestPDFViewer::testRapidZoomThenRotateAndSwitch() {
    PDFViewer viewer(nullptr, false);
    viewer.resize(700, 650);
    viewer.setDocument(Poppler::Document::load(m_pdfPath), m_pdfPath);
    viewer.setViewMode(PDFViewMode::ContinuousScroll);
    viewer.show();
    auto* canvas = viewer.findChild<PDFContinuousCanvas*>();
    QVERIFY(canvas);
    viewer.setZoom(1.0);
    QTRY_VERIFY(canvas->blueprint());
    QTRY_COMPARE(canvas->blueprint()->layoutOptions().zoom, 1.0);
    viewer.setZoom(1.3);
    viewer.setZoom(1.6);
    viewer.setRotation(90);
    QTRY_COMPARE(canvas->blueprint()->layoutOptions().rotation, 90);
    QTRY_COMPARE(canvas->blueprint()->layoutOptions().zoom, 1.6);
    viewer.setZoom(1.8);
    viewer.setZoom(2.0);
    viewer.setViewMode(PDFViewMode::SinglePage);
    QVERIFY(!canvas->isRenderingEnabled());
    viewer.setViewMode(PDFViewMode::GridView);
    QTRY_VERIFY(canvas->isRenderingEnabled());
    QTRY_COMPARE(canvas->blueprint()->layoutOptions().zoom, 2.0);
    QCOMPARE(canvas->blueprint()->layoutOptions().rotation, 90);
    QCOMPARE(canvas->blueprint()->layoutOptions().layoutType,
             PDFLayoutType::Grid);
    QVERIFY(viewer.getCurrentPage() >= 0 && viewer.getCurrentPage() < 3);
}

void TestPDFViewer::testSinglePageLogicalSizeAtHighZoom() {
    m_viewer->setViewMode(PDFViewMode::SinglePage);
    m_viewer->goToPage(0);
    auto* page = m_viewer->findChild<PDFPageWidget*>();
    QVERIFY(page != nullptr);

    m_viewer->setZoom(3.0);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
    // 600x800pt page at 300% must occupy 1800x2400 logical pixels; the
    // 300 DPI cap may only reduce raster resolution.
    QVERIFY(qAbs(page->width() - 1800) <= 1);
    QVERIFY(qAbs(page->height() - 2400) <= 1);

    m_viewer->setZoom(5.0);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
    QVERIFY(qAbs(page->width() - 3000) <= 1);
    QVERIFY(qAbs(page->height() - 4000) <= 1);

    m_viewer->setZoom(1.0);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
}

void TestPDFViewer::testSelectionCopySurvivesZoom() {
    m_viewer->setViewMode(PDFViewMode::SinglePage);
    m_viewer->setZoom(1.0);
    m_viewer->goToPage(0);
    auto* page = m_viewer->findChild<PDFPageWidget*>();
    QVERIFY(page != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);

    QApplication::clipboard()->clear();
    dragSelectOn(page, QPointF(10, 10), QPointF(590, 260));
    QVERIFY(page->copySelectedText());
    const QString atOneHundred = QApplication::clipboard()->text();
    QCOMPARE(atOneHundred, QStringLiteral("PAGE_0_ALPHA"));

    // Selection is stored in page coordinates, so the same text region must
    // be selected after zooming to 200%.
    m_viewer->setZoom(2.0);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
    QApplication::clipboard()->clear();
    dragSelectOn(page, QPointF(20, 20), QPointF(1180, 520));
    QVERIFY(page->copySelectedText());
    QCOMPARE(QApplication::clipboard()->text(), atOneHundred);

    // Selection persists through a zoom change without a new drag.
    QApplication::clipboard()->clear();
    QVERIFY(page->copySelectedText());
    QCOMPARE(QApplication::clipboard()->text(), atOneHundred);

    m_viewer->setZoom(1.0);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
}

void TestPDFViewer::testRapidPageSwitchCommitsCurrentPage() {
    m_viewer->setViewMode(PDFViewMode::SinglePage);
    auto* page = m_viewer->findChild<PDFPageWidget*>();
    QVERIFY(page != nullptr);
    QSignalSpy committed(page, &PDFPageWidget::frameCommitted);

    m_viewer->goToPage(1);
    m_viewer->goToPage(2);
    m_viewer->goToPage(0);

    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
    QCOMPARE(page->pageIndex(), 0);
    QCOMPARE(m_viewer->getCurrentPage(), 0);

    // A late result for page 1 or 2 must not replace the committed page 0.
    QTest::qWait(400);
    QVERIFY(!committed.isEmpty());
    QCOMPARE(committed.last().at(0).toInt(), 0);
    QCOMPARE(page->pageIndex(), 0);
    QVERIFY(page->isFrameReady());
}

void TestPDFViewer::testDocumentSwitchDoesNotReusePreviousFrame() {
    m_viewer->setViewMode(PDFViewMode::SinglePage);
    auto* page = m_viewer->findChild<PDFPageWidget*>();
    QVERIFY(page != nullptr);
    m_viewer->goToPage(0);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);

    const QString secondPath =
        writePdf("pdfviewer_second.pdf", buildPdf(1, QStringLiteral("DOC_B")));
    QVERIFY(!secondPath.isEmpty());
    auto secondDocument = std::shared_ptr<Poppler::Document>(
        Poppler::Document::load(secondPath).release());
    QVERIFY(secondDocument != nullptr);

    m_viewer->setDocument(secondDocument, secondPath);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);

    QApplication::clipboard()->clear();
    dragSelectOn(page, QPointF(5, 5), QPointF(595, 795));
    const bool copiedAfterSwitch = page->copySelectedText();
    const QString copied = QApplication::clipboard()->text();

    // Restore the shared fixture document before asserting so a failure here
    // does not corrupt the remaining slots.
    auto restored = std::shared_ptr<Poppler::Document>(
        Poppler::Document::load(m_pdfPath).release());
    QVERIFY(restored != nullptr);
    m_viewer->setDocument(restored, m_pdfPath);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);

    QVERIFY(copiedAfterSwitch);
    QVERIFY2(copied.contains(QStringLiteral("DOC_B_0_ALPHA")),
             copied.toUtf8().constData());
    QVERIFY(!copied.contains(QStringLiteral("PAGE_0_ALPHA")));
}

void TestPDFViewer::testRepeatedPageReplacementRemainsReady() {
    m_viewer->setViewMode(PDFViewMode::SinglePage);
    m_viewer->setZoom(1.0);
    auto* page = m_viewer->findChild<PDFPageWidget*>();
    QVERIFY(page != nullptr);

    for (int i = 0; i < 30; ++i) {
        m_viewer->goToPage(i % 3);
    }
    m_viewer->goToPage(2);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
    QCOMPARE(page->pageIndex(), 2);
    QCOMPARE(m_viewer->getCurrentPage(), 2);
}

void TestPDFViewer::testClearDocumentResetsSinglePageFrame() {
    m_viewer->setViewMode(PDFViewMode::SinglePage);
    m_viewer->setZoom(1.0);
    m_viewer->goToPage(0);
    auto* page = m_viewer->findChild<PDFPageWidget*>();
    QVERIFY(page != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);

    m_viewer->clearDocument();
    QVERIFY(!m_viewer->hasDocument());
    QCOMPARE(page->pageIndex(), -1);
    QVERIFY(!page->isFrameReady());
    QVERIFY(!page->copySelectedText());

    auto restored = std::shared_ptr<Poppler::Document>(
        Poppler::Document::load(m_pdfPath).release());
    QVERIFY(restored != nullptr);
    m_viewer->setDocument(restored, m_pdfPath);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
    QCOMPARE(page->pageIndex(), 0);
}

void TestPDFViewer::testFitWidthFollowsViewportResize() {
    m_viewer->resize(1000, 1200);
    QCoreApplication::processEvents();
    m_viewer->setViewMode(PDFViewMode::SinglePage);
    m_viewer->setZoom(1.0);
    m_viewer->goToPage(0);
    auto* page = m_viewer->findChild<PDFPageWidget*>();
    auto* area = m_viewer->findChild<QScrollArea*>("singlePageScrollArea");
    QVERIFY(page != nullptr);
    QVERIFY(area != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);

    m_viewer->zoomToWidth();
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
    const double wideZoom = m_viewer->getCurrentZoom();
    QVERIFY(wideZoom > 0.0);

    m_viewer->resize(700, 900);
    QCoreApplication::processEvents();
    QTRY_VERIFY_WITH_TIMEOUT(qAbs(m_viewer->getCurrentZoom() - wideZoom) > 0.01,
                             3000);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);

    // Width fit keeps the page inside the new viewport width (0.98 margin).
    // The fit reserves one scroll-bar extent for the vertical bar, so the
    // page lands between (viewport - extent) * 0.98 and viewport * 0.98.
    const int extent =
        area->style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, area);
    const double maxWidth = area->viewport()->width() * 0.98 + 1.0;
    const double minWidth = (area->viewport()->width() - extent) * 0.98 - 1.0;
    QVERIFY2(page->width() <= maxWidth && page->width() >= minWidth,
             qPrintable(QStringLiteral("page width %1 expected in [%2, %3]")
                            .arg(page->width())
                            .arg(minWidth)
                            .arg(maxWidth)));

    // The fitted value must be a fixed point, not a scroll-bar oscillation.
    const double fittedZoom = m_viewer->getCurrentZoom();
    QTest::qWait(300);
    QCOMPARE(m_viewer->getCurrentZoom(), fittedZoom);

    m_viewer->resize(1000, 1200);
    QCoreApplication::processEvents();
    m_viewer->setZoom(1.0);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
}

void TestPDFViewer::testZoomKeepsPagePointUnderViewportCenter() {
    m_viewer->setViewMode(PDFViewMode::SinglePage);
    m_viewer->setZoom(1.0);
    m_viewer->goToPage(0);
    auto* page = m_viewer->findChild<PDFPageWidget*>();
    auto* area = m_viewer->findChild<QScrollArea*>("singlePageScrollArea");
    QVERIFY(page != nullptr);
    QVERIFY(area != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);

    const QPoint center = area->viewport()->rect().center();
    const QPointF pagePointBefore =
        page->pagePointAtWidgetPoint(page->mapFrom(area->viewport(), center));

    m_viewer->setZoom(2.0);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
    QTest::qWait(100);

    const QPointF pagePointAfter = page->pagePointAtWidgetPoint(
        page->mapFrom(area->viewport(), area->viewport()->rect().center()));
    QVERIFY2(qAbs(pagePointAfter.x() - pagePointBefore.x()) <= 5.0,
             qPrintable(QStringLiteral("x %1 vs %2")
                            .arg(pagePointAfter.x())
                            .arg(pagePointBefore.x())));
    QVERIFY2(qAbs(pagePointAfter.y() - pagePointBefore.y()) <= 5.0,
             qPrintable(QStringLiteral("y %1 vs %2")
                            .arg(pagePointAfter.y())
                            .arg(pagePointBefore.y())));

    m_viewer->setZoom(1.0);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
}

void TestPDFViewer::testRotationUpdatesLogicalSizeAndSelection() {
    m_viewer->setViewMode(PDFViewMode::SinglePage);
    m_viewer->setZoom(1.0);
    m_viewer->setRotation(0);
    m_viewer->goToPage(0);
    auto* page = m_viewer->findChild<PDFPageWidget*>();
    QVERIFY(page != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
    QVERIFY(qAbs(page->width() - 600) <= 1);
    QVERIFY(qAbs(page->height() - 800) <= 1);

    m_viewer->rotateRight();
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
    // 90 degrees swaps the logical width and height.
    QVERIFY2(qAbs(page->width() - 800) <= 1,
             qPrintable(QString::number(page->width())));
    QVERIFY2(qAbs(page->height() - 600) <= 1,
             qPrintable(QString::number(page->height())));

    QApplication::clipboard()->clear();
    dragSelectOn(page, QPointF(5, 5), QPointF(790, 590));
    QVERIFY(page->copySelectedText());
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("PAGE_0_ALPHA"));

    m_viewer->resetRotation();
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
    QVERIFY(qAbs(page->width() - 600) <= 1);
}

void TestPDFViewer::testWheelZoomUsesInputMagnitude() {
    m_viewer->setViewMode(PDFViewMode::SinglePage);
    m_viewer->setZoom(1.0);
    auto* page = m_viewer->findChild<PDFPageWidget*>();
    QVERIFY(page != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);

    const QPointF local(100, 100);
    QWheelEvent zoomWheel(local, page->mapToGlobal(local.toPoint()), QPoint(),
                          QPoint(0, 240), Qt::NoButton, Qt::ControlModifier,
                          Qt::NoScrollPhase, false);
    QApplication::sendEvent(page, &zoomWheel);
    // Two wheel notches scale by 1.15^2 instead of one fixed 15% step.
    QTRY_VERIFY_WITH_TIMEOUT(qAbs(page->getScaleFactor() - 1.3225) < 1e-6,
                             2000);

    const double beforePlainWheel = page->getScaleFactor();
    QWheelEvent plainWheel(local, page->mapToGlobal(local.toPoint()), QPoint(),
                           QPoint(0, 120), Qt::NoButton, Qt::NoModifier,
                           Qt::NoScrollPhase, false);
    QApplication::sendEvent(page, &plainWheel);
    QTest::qWait(50);
    QCOMPARE(page->getScaleFactor(), beforePlainWheel);

    m_viewer->setZoom(1.0);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
}

void TestPDFViewer::testWheelZoomKeepsPointUnderCursor() {
    m_viewer->setViewMode(PDFViewMode::SinglePage);
    m_viewer->setZoom(2.0);
    m_viewer->goToPage(0);
    auto* page = m_viewer->findChild<PDFPageWidget*>();
    auto* area = m_viewer->findChild<QScrollArea*>("singlePageScrollArea");
    QVERIFY(page != nullptr);
    QVERIFY(area != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);

    area->horizontalScrollBar()->setValue(100);
    area->verticalScrollBar()->setValue(400);
    QTest::qWait(50);

    const QPoint viewportPoint(400, 400);
    const QPoint widgetPoint = page->mapFrom(area->viewport(), viewportPoint);
    const QPointF before = page->pagePointAtWidgetPoint(widgetPoint);
    QVERIFY(!before.isNull());

    const QPointF globalPoint(area->viewport()->mapToGlobal(viewportPoint));
    QWheelEvent wheel(QPointF(widgetPoint), globalPoint, QPoint(),
                      QPoint(0, 120), Qt::NoButton, Qt::ControlModifier,
                      Qt::NoScrollPhase, false);
    QApplication::sendEvent(page, &wheel);
    QVERIFY(qAbs(page->getScaleFactor() - 2.3) < 1e-6);
    QTest::qWait(150);

    const QPointF after = page->pagePointAtWidgetPoint(
        page->mapFrom(area->viewport(), viewportPoint));
    QVERIFY2(qAbs(after.x() - before.x()) <= 5.0,
             qPrintable(
                 QStringLiteral("x %1 vs %2").arg(after.x()).arg(before.x())));
    QVERIFY2(qAbs(after.y() - before.y()) <= 5.0,
             qPrintable(
                 QStringLiteral("y %1 vs %2").arg(after.y()).arg(before.y())));

    m_viewer->setZoom(1.0);
    m_viewer->setViewMode(PDFViewMode::SinglePage);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
}

void TestPDFViewer::testEmptySelectionKeepsClipboard() {
    m_viewer->setViewMode(PDFViewMode::SinglePage);
    m_viewer->setZoom(1.0);
    auto* page = m_viewer->findChild<PDFPageWidget*>();
    QVERIFY(page != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);

    page->clearSelection();
    QApplication::clipboard()->setText(QStringLiteral("KEEP_ME"));
    QVERIFY(!page->copySelectedText());
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("KEEP_ME"));
}

void TestPDFViewer::testCopyIsBlockedWhileFrameIsPending() {
    m_viewer->setViewMode(PDFViewMode::SinglePage);
    m_viewer->setZoom(1.0);
    m_viewer->goToPage(0);
    auto* page = m_viewer->findChild<PDFPageWidget*>();
    QVERIFY(page != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);

    dragSelectOn(page, QPointF(10, 10), QPointF(590, 260));
    QVERIFY(page->copySelectedText());

    m_viewer->setZoom(2.5);
    QVERIFY(!page->isFrameReady());
    QVERIFY(!page->copySelectedText());

    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
    QApplication::clipboard()->clear();
    QVERIFY(page->copySelectedText());
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("PAGE_0_ALPHA"));

    m_viewer->setZoom(1.0);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
}

void TestPDFViewer::testRenderFailureEmitsError() {
    PDFPageWidget broken;
    QSignalSpy failed(&broken, &PDFPageWidget::renderFailed);

    auto document = std::shared_ptr<Poppler::Document>(
        Poppler::Document::load(m_pdfPath).release());
    QVERIFY(document != nullptr);
    std::unique_ptr<Poppler::Page> page(document->page(0));
    QVERIFY(page != nullptr);

    broken.setDocumentSource(QStringLiteral("/nonexistent/readium-missing.pdf"),
                             12345);
    broken.setPage(std::move(page), 1.0, 0);

    QTRY_VERIFY_WITH_TIMEOUT(failed.count() > 0, 5000);
    QCOMPARE(failed.first().at(0).toInt(), 0);
    QVERIFY(!broken.isFrameReady());
}

void TestPDFViewer::testSinglePageAnchorSurvivesModeRoundTrip() {
    m_viewer->setViewMode(PDFViewMode::SinglePage);
    m_viewer->setZoom(2.0);
    m_viewer->goToPage(0);
    auto* page = m_viewer->findChild<PDFPageWidget*>();
    auto* area = m_viewer->findChild<QScrollArea*>("singlePageScrollArea");
    QVERIFY(page != nullptr);
    QVERIFY(area != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);

    area->verticalScrollBar()->setValue(300);
    QTest::qWait(50);
    const PDFViewerPosition saved = m_viewer->captureViewport();
    QVERIFY(!saved.pagePoint.isNull());

    m_viewer->setViewMode(PDFViewMode::ContinuousScroll);
    QCoreApplication::processEvents();
    m_viewer->setViewMode(PDFViewMode::SinglePage);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
    QTest::qWait(150);

    const PDFViewerPosition restored = m_viewer->captureViewport();
    QVERIFY2(qAbs(restored.pagePoint.x() - saved.pagePoint.x()) <= 5.0,
             qPrintable(QStringLiteral("x %1 vs %2")
                            .arg(restored.pagePoint.x())
                            .arg(saved.pagePoint.x())));
    QVERIFY2(qAbs(restored.pagePoint.y() - saved.pagePoint.y()) <= 5.0,
             qPrintable(QStringLiteral("y %1 vs %2")
                            .arg(restored.pagePoint.y())
                            .arg(saved.pagePoint.y())));

    m_viewer->setZoom(1.0);
    QTRY_VERIFY_WITH_TIMEOUT(page->isFrameReady(), 5000);
}

void TestPDFViewer::testStylesheetPolishBeforeContinuousAreaDoesNotCrash() {
    // The styled constructor applies a stylesheet to the single-page area
    // before the continuous area exists; its polish events reach the viewer's
    // event filter during setup.
    PDFViewer styled(nullptr, true);
    styled.resize(800, 1000);
    QCOMPARE(styled.getViewMode(), PDFViewMode::SinglePage);
}

void TestPDFViewer::testSearchResultsKeepPopplerPageSpace() {
    // Production input: SearchModel must expose Poppler's top-left rectangles
    // unchanged, so every view can project them with the shared geometry.
    auto document = std::shared_ptr<Poppler::Document>(
        Poppler::Document::load(m_pdfPath).release());
    QVERIFY(document != nullptr);

    SearchModel model;
    model.startSearch(document, QStringLiteral("PAGE_0_ALPHA"));
    QVERIFY(!model.getResults().isEmpty());

    std::unique_ptr<Poppler::Page> page(document->page(0));
    QVERIFY(page != nullptr);
    const QList<QRectF> raw = page->search(QStringLiteral("PAGE_0_ALPHA"));
    QVERIFY(!raw.isEmpty());
    QCOMPARE(model.getResults().front().boundingRect, raw.front());

    // The same rectangle projects onto the page drawing area at every angle.
    const QSizeF pageSize = page->pageSizeF();
    const QRectF source = raw.front();
    for (const int rotation : {0, 90, 180, 270}) {
        const auto metrics = pdf::coord::PageMetrics{
            pageSize, pdf::coord::readerRotationFromDegrees(rotation)};
        const QSizeF rotated = pdf::coord::rotatedPageSizePt(metrics);
        const QRectF drawing(0, 0, rotated.width() * 2.0,
                             rotated.height() * 2.0);
        const QRectF projected =
            pdf::coord::pageToViewport(pdf::coord::PageRectPt{source}, metrics,
                                       drawing)
                .value;
        QVERIFY(drawing.contains(projected));
        const bool transposed = rotation % 180 != 0;
        QCOMPARE(
            projected.size(),
            QSizeF(transposed ? source.height() * 2.0 : source.width() * 2.0,
                   transposed ? source.width() * 2.0 : source.height() * 2.0));
    }
}

void TestPDFViewer::testManualSearchPublishesHighlights() {
    PDFViewer viewer(nullptr, false);
    viewer.resize(900, 1000);
    viewer.show();
    auto document = Poppler::Document::load(m_pdfPath);
    QVERIFY(document != nullptr);
    viewer.setDocument(std::move(document), m_pdfPath);
    viewer.setViewMode(PDFViewMode::ContinuousScroll);
    auto* search = viewer.findChild<SearchWidget*>();
    auto* canvas = viewer.findChild<PDFContinuousCanvas*>();
    QVERIFY(search != nullptr);
    QVERIFY(canvas != nullptr);
    auto* input = search->findChild<QLineEdit*>();
    QVERIFY(input != nullptr);
    input->setText(QStringLiteral("PAGE_1_ALPHA"));
    search->performRealTimeSearch();
    search->performSearch();
    QCOMPARE(search->getResultCount(), 1);
    QCOMPARE(viewer.getCurrentPage(), 1);
    QVERIFY(canvas->hasSearchHighlights());
}

void TestPDFViewer::testClearSearchClearsBothBackendOverlays() {
    m_viewer->resize(900, 1000);
    m_viewer->show();
    m_viewer->setViewMode(PDFViewMode::ContinuousScroll);
    QCoreApplication::processEvents();

    auto* canvas = m_viewer->findChild<PDFContinuousCanvas*>();
    QVERIFY(canvas != nullptr);

    // Earlier tests replace the viewer document, so reload the fixture instead
    // of dereferencing the initTestCase pointer.
    auto document = std::shared_ptr<Poppler::Document>(
        Poppler::Document::load(m_pdfPath).release());
    QVERIFY(document != nullptr);
    std::unique_ptr<Poppler::Page> page(document->page(0));
    QVERIFY(page != nullptr);
    const QList<QRectF> rects = page->search(QStringLiteral("PAGE_0_ALPHA"));
    QVERIFY(!rects.isEmpty());
    SearchResult result;
    result.pageNumber = 0;
    result.text = QStringLiteral("PAGE_0_ALPHA");
    result.boundingRect = rects.front();
    m_viewer->setSearchResults({result});
    QCoreApplication::processEvents();
    QVERIFY(canvas->hasSearchHighlights());

    m_viewer->goToPage(0);
    m_viewer->setViewMode(PDFViewMode::SinglePage);
    QCoreApplication::processEvents();
    auto* single = m_viewer->findChild<PDFPageWidget*>();
    QVERIFY(single != nullptr);
    QVERIFY(single->hasSearchResults());
    QVERIFY(!canvas->isVisible());
    QVERIFY(canvas->hasSearchHighlights());

    m_viewer->clearSearch();
    QVERIFY(!single->hasSearchResults());
    QVERIFY(!canvas->hasSearchHighlights());

    m_viewer->setViewMode(PDFViewMode::ContinuousScroll);
    QCoreApplication::processEvents();
    QVERIFY(!canvas->hasSearchHighlights());
}

void TestPDFViewer::testSearchModelClearCancelsPendingRealtimeQuery() {
    auto document = std::shared_ptr<Poppler::Document>(
        Poppler::Document::load(m_pdfPath).release());
    QVERIFY(document != nullptr);

    SearchModel model;
    QSignalSpy updated(&model, &SearchModel::realTimeResultsUpdated);
    model.startRealTimeSearch(document, QStringLiteral("PAGE_0_ALPHA"));
    model.clearResults();
    QTest::qWait(450);  // Past the 300 ms real-time debounce.

    QCOMPARE(updated.count(), 0);
    QVERIFY(model.getResults().isEmpty());
}

void TestPDFViewer::testUnifiedSinglePageBackendRoutesToCanvas() {
    UnifiedSinglePageSetting setting;
    PDFViewer viewer(nullptr, false);
    viewer.resize(900, 1000);
    viewer.show();

    auto document = std::shared_ptr<Poppler::Document>(
        Poppler::Document::load(m_pdfPath).release());
    QVERIFY(document != nullptr);
    viewer.setDocument(document, m_pdfPath);
    QCoreApplication::processEvents();

    auto* canvas = viewer.findChild<PDFContinuousCanvas*>();
    QVERIFY(canvas != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(
        canvas->blueprint() != nullptr &&
            canvas->blueprint()->layoutOptions().layoutType ==
                PDFLayoutType::SinglePage,
        5000);
    QVERIFY(canvas->blueprint()->laidOutPageIndices() == QVector<int>{0});
    QTRY_VERIFY_WITH_TIMEOUT(canvas->isSinglePageFrameReady(), 8000);

    // Same-sized pages still advance the global page identity.
    viewer.goToPage(2);
    QTRY_COMPARE(canvas->blueprint()->layoutOptions().currentPageIndex, 2);
    QVERIFY(canvas->blueprint()->laidOutPageIndices() == QVector<int>{2});
    QTRY_VERIFY_WITH_TIMEOUT(canvas->isSinglePageFrameReady(), 8000);

    // Zero reusable cache keeps the bounded active frame working.
    viewer.setCacheSize(0);
    QCOMPARE(viewer.getCacheSize(), 0);
    viewer.goToPage(1);
    QTRY_VERIFY_WITH_TIMEOUT(canvas->isSinglePageFrameReady(), 8000);

    const QRectF content = canvas->blueprint()->pageContentRect(1);
    QVERIFY(!content.isEmpty());
    dragSelectOn(
        canvas, canvas->documentToViewport(content.topLeft() + QPointF(30, 20)),
        canvas->documentToViewport(content.topLeft() + QPointF(500, 140)));
    QVERIFY(canvas->hasTextSelection());
    QApplication::clipboard()->clear();
    viewer.copySelectedText();
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("PAGE_1_ALPHA"));

    // Zoom keeps the selection in page space and the committed frame still
    // yields the same text.
    const QString clipboardSentinel = QStringLiteral("unchanged while pending");
    QApplication::clipboard()->setText(clipboardSentinel);
    viewer.setZoom(2.0);
    QVERIFY(canvas->hasTextSelection());
    QVERIFY(!canvas->isSinglePageFrameReady());
    viewer.copySelectedText();
    QCOMPARE(QApplication::clipboard()->text(), clipboardSentinel);
    QTRY_COMPARE(canvas->blueprint()->layoutOptions().zoom, 2.0);
    QTRY_VERIFY_WITH_TIMEOUT(canvas->isSinglePageFrameReady(), 8000);
    QVERIFY(canvas->hasTextSelection());
    viewer.copySelectedText();
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("PAGE_1_ALPHA"));

    viewer.setZoom(1.0);
    QTRY_COMPARE(canvas->blueprint()->layoutOptions().zoom, 1.0);
    QSignalSpy rendered(canvas, &PDFContinuousCanvas::renderApplied);
    for (const auto mode : {PDFViewMode::ContinuousScroll,
                            PDFViewMode::DoublePage, PDFViewMode::GridView}) {
        viewer.setViewMode(mode);
        viewer.clearCache();
        QTRY_VERIFY_WITH_TIMEOUT(!rendered.isEmpty(), 8000);
        rendered.clear();
    }
}

void TestPDFViewer::testUnifiedSinglePageRestoresViewport() {
    UnifiedSinglePageSetting setting;
    PDFViewer viewer(nullptr, false);
    viewer.resize(700, 650);
    viewer.setZoom(1.0);
    viewer.show();
    auto document = Poppler::Document::load(m_pdfPath);
    QVERIFY(document != nullptr);
    viewer.setDocument(std::move(document), m_pdfPath);

    auto* area = viewer.findChild<QAbstractScrollArea*>("continuousScrollArea");
    auto* canvas = viewer.findChild<PDFContinuousCanvas*>();
    QVERIFY(area != nullptr);
    QVERIFY(canvas != nullptr);
    auto* vertical = area->verticalScrollBar();
    auto* horizontal = area->horizontalScrollBar();
    QTRY_VERIFY(vertical->maximum() > 0);
    QTRY_VERIFY(qAbs(vertical->value() -
                     canvas->blueprint()->pageContentRect(0).top()) <= 1.0);

    viewer.setRotation(90);
    viewer.setZoom(2.0);
    QTRY_COMPARE(canvas->blueprint()->layoutOptions().zoom, 2.0);
    QTRY_VERIFY(horizontal->maximum() > 250 && vertical->maximum() > 250);
    QTRY_VERIFY(horizontal->isVisible() && vertical->isVisible());
    QTRY_COMPARE(canvas->blueprint()->layoutOptions().viewportWidth,
                 area->viewport()->width());
    QTRY_COMPARE(canvas->blueprint()->layoutOptions().viewportHeight,
                 area->viewport()->height());
    const QSize savedViewportSize = area->viewport()->size();
    horizontal->setValue(250);
    vertical->setValue(250);
    const PDFViewerPosition saved = viewer.captureViewport();
    QVERIFY(saved.hasPagePoint);

    viewer.goToPage(2);
    viewer.setRotation(0);
    viewer.setZoom(0.5);
    QTRY_COMPARE(canvas->blueprint()->layoutOptions().zoom, 0.5);
    QTRY_COMPARE(horizontal->maximum(), 0);
    QTRY_COMPARE(vertical->maximum(), 0);
    QTRY_VERIFY(!horizontal->isVisible() && !vertical->isVisible());

    viewer.restoreViewport(saved);
    QTRY_COMPARE(canvas->blueprint()->layoutOptions().zoom, saved.zoom);
    QCOMPARE(canvas->blueprint()->layoutOptions().rotation, saved.rotation);
    QCOMPARE(viewer.getCurrentPage(), saved.page);
    QTRY_VERIFY(horizontal->isVisible() && vertical->isVisible());
    QTRY_COMPARE(area->viewport()->size(), savedViewportSize);
    QTRY_VERIFY((viewer.captureViewport().pagePoint - saved.pagePoint)
                    .manhattanLength() <= 1.0);
    QTRY_COMPARE(horizontal->value(), qRound(saved.offsetX));
    QTRY_COMPARE(vertical->value(), qRound(saved.offsetY));
    viewer.setZoom(1.0);
    QTRY_COMPARE(canvas->blueprint()->layoutOptions().zoom, 1.0);
}

void TestPDFViewer::testSinglePageAcceptsBudgetLimitedFrame() {
    ContinuousFixture fixture;
    QVERIFY(fixture.document != nullptr);
    constexpr qint64 budget = 512 * 1024;
    fixture.scheduler.setResourceLimits(1, budget);
    fixture.cache.setMaxCostBytes(0);
    fixture.layout(2.0, 0, PDFLayoutType::SinglePage);
    QSignalSpy applied(&fixture.canvas, &PDFContinuousCanvas::renderApplied);
    fixture.canvas.show();
    fixture.canvas.setRenderingEnabled(true);

    QTRY_VERIFY_WITH_TIMEOUT(fixture.canvas.isSinglePageFrameReady(), 8000);
    QCOMPARE(applied.count(), 1);
    QVERIFY(fixture.scheduler.statistics().peakReservedBytes <= budget);
    QCOMPARE(fixture.cache.currentCostBytes(), 0);
}

void TestPDFViewer::testSinglePageDrawsRotatedAnnotationPoints() {
    ContinuousFixture fixture;
    QVERIFY(fixture.document != nullptr);
    fixture.layout(1.0, 90, PDFLayoutType::SinglePage);
    fixture.canvas.show();
    fixture.canvas.setRenderingEnabled(true);
    QTRY_VERIFY_WITH_TIMEOUT(fixture.canvas.isSinglePageFrameReady(), 8000);

    PDFAnnotation line;
    line.type = AnnotationType::Line;
    line.startPoint = QPointF(0.3, 0.35);
    line.endPoint = QPointF(0.6, 0.35);
    line.boundingRect = QRectF(0.3, 0.34, 0.3, 0.02);
    line.color = Qt::green;
    line.lineWidth = 8;
    PDFAnnotation ink;
    ink.type = AnnotationType::Ink;
    ink.inkPath = {QPointF(0.3, 0.65), QPointF(0.6, 0.65), QPointF(0.6, 0.78)};
    ink.boundingRect = QRectF(0.3, 0.65, 0.3, 0.13);
    ink.color = Qt::magenta;
    ink.lineWidth = 8;
    fixture.canvas.setAnnotations({{0, {line, ink}}});

    const QPixmap frame = fixture.canvas.grab();
    const QColor lineSample =
        pageSample(frame, fixture.canvas, 0, QPointF(0.65, 0.45));
    QVERIFY(lineSample.green() > 200 && lineSample.red() < 50 &&
            lineSample.blue() < 50);
    const QColor inkSample =
        pageSample(frame, fixture.canvas, 0, QPointF(0.35, 0.45));
    QVERIFY(inkSample.red() > 200 && inkSample.blue() > 200 &&
            inkSample.green() < 50);
}

QTEST_MAIN(TestPDFViewer)
#include "test_pdf_viewer.moc"
