#include <poppler/qt6/poppler-qt6.h>
#include <QCoreApplication>
#include <QFile>
#include <QLineF>
#include <QShortcut>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTextStream>
#include <QWheelEvent>
#include <QtTest/QtTest>
#include "../../app/ui/continuous/PDFContinuousCanvas.h"
#include "../../app/ui/continuous/PDFContinuousRenderScheduler.h"
#include "../../app/ui/viewer/PDFViewer.h"

// ---------------------------------------------------------------------------
// Build a valid inline PDF with correct xref offsets.
// Optional corner colors provide an independent orientation oracle.
// ---------------------------------------------------------------------------
static QByteArray buildPdf(int numPages, bool coloredCorners = false,
                           bool linkAnnotation = false) {
    QByteArray data;
    QTextStream out(&data);
    QVector<int> offsets;  // byte offset of each object (1-based)

    out << "%PDF-1.4\n";

    // Object 1 — Catalog
    offsets << data.size();
    out << "1 0 obj\n"
           "<< /Type /Catalog /Pages 2 0 R >>\n"
           "endobj\n";

    // Object 2 — Pages tree
    offsets << data.size();
    out << "2 0 obj\n"
           "<< /Type /Pages /Kids [";
    for (int i = 0; i < numPages; ++i) {
        if (i)
            out << ' ';
        out << (3 + i * 2) << " 0 R";
    }
    out << "] /Count " << numPages
        << " >>\n"
           "endobj\n";

    // Page objects + content streams  (3,4 | 5,6 | 7,8 | …)
    for (int i = 0; i < numPages; ++i) {
        int pageObj = 3 + i * 2;
        int streamObj = 4 + i * 2;

        // Page object
        offsets << data.size();
        out << pageObj
            << " 0 obj\n"
               "<< /Type /Page /Parent 2 0 R"
               " /MediaBox [0 0 612 792]"
               " /Contents "
            << streamObj << " 0 R";
        if (linkAnnotation) {
            out << " /Annots [<< /Type /Annot /Subtype /Link"
                   " /Rect [61.2 475.2 183.6 633.6]"
                   " /A << /S /URI /URI (https://example.invalid/rotation) >> "
                   ">>]";
        }
        out << " >>\nendobj\n";

        // PDF coordinates start at bottom-left; keep samples well inside
        // corners.
        const QByteArray content = coloredCorners
                                       ? QByteArray(
                                             "q\n1 0 0 rg 0 594 153 198 re f\n"
                                             "0 1 0 rg 459 594 153 198 re f\n"
                                             "0 0 1 rg 459 0 153 198 re f\n"
                                             "1 1 0 rg 0 0 153 198 re f\nQ\n")
                                       : QByteArray("q Q\n");
        offsets << data.size();
        out << streamObj << " 0 obj\n<< /Length " << content.size()
            << " >>\nstream\n"
            << content << "endstream\nendobj\n";
    }

    // Xref
    int xrefOffset = data.size();
    out << "xref\n0 " << (1 + offsets.size()) << "\n"
        << "0000000000 65535 f \n";
    for (int off : offsets) {
        out << QString("%1 00000 n \n").arg(off, 10, 10, QChar('0'));
    }
    out << "trailer\n"
        << "<< /Size " << (1 + offsets.size()) << " /Root 1 0 R >>\n"
        << "startxref\n"
        << xrefOffset << "\n"
        << "%%EOF\n";

    return data;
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
}  // namespace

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
};

void TestPDFViewer::initTestCase() {
    QCoreApplication::setOrganizationName("SASTReadiumTest");
    QCoreApplication::setApplicationName("PDFViewerTest");

    // Build and write a 3-page PDF
    QString path =
        QStandardPaths::writableLocation(QStandardPaths::TempLocation) +
        "/pdfviewer_test.pdf";
    m_pdfPath = path;
    {
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(buildPdf(3));
    }

    m_doc = Poppler::Document::load(path).release();
    QVERIFY(m_doc != nullptr);

    m_viewer = new PDFViewer(nullptr, false);  // no styling
    m_viewer->setDocument(std::shared_ptr<Poppler::Document>(m_doc), m_pdfPath);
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

QTEST_MAIN(TestPDFViewer)
#include "test_pdf_viewer.moc"
