#include <poppler/qt6/poppler-qt6.h>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <memory>

#include "../../app/utils/PDFPageCoordinateTransform.h"

using namespace pdf::coord;

namespace {

// Inline PDF with one 240x360 page carrying the PDF-level /Rotate attribute.
// The text sits near the top-left of the default page direction.
QByteArray buildRotatedPdf(int rotate) {
    QByteArray data = "%PDF-1.4\n";
    QVector<int> offsets;

    auto appendObject = [&data, &offsets](const QByteArray& body) {
        offsets.append(data.size());
        data.append(body);
        data.append("endobj\n");
    };

    appendObject("1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\n");
    appendObject("2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\n");

    const QByteArray content = "BT /F1 24 Tf 42 310 Td (Anchor) Tj ET\n";
    QByteArray page =
        "3 0 obj\n<< /Type /Page /Parent 2 0 R"
        " /MediaBox [0 0 240 360]"
        " /Resources << /Font << /F1 << /Type /Font"
        " /Subtype /Type1 /BaseFont /Helvetica >> >> >>"
        " /Contents 4 0 R";
    if (rotate != 0) {
        page += " /Rotate " + QByteArray::number(rotate);
    }
    page += " >>\n";
    appendObject(page);
    appendObject("4 0 obj\n<< /Length " + QByteArray::number(content.size()) +
                 " >>\nstream\n" + content + "endstream\n");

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

std::unique_ptr<Poppler::Document> loadRotated(QTemporaryDir& dir, int rotate) {
    const QString path = dir.filePath(QStringLiteral("rotated.pdf"));
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return nullptr;
    }
    const QByteArray pdf = buildRotatedPdf(rotate);
    file.write(pdf);
    file.close();
    return std::unique_ptr<Poppler::Document>(Poppler::Document::load(path));
}

}  // namespace

class TestPDFPageCoordinateTransform : public QObject {
    Q_OBJECT

private slots:
    void testRotationNormalization();
    void testRotationRoundTrip();
    void testRotatedSize();
    void testViewportProjection_data();
    void testViewportProjection();
    void testViewportRoundTrip();
    void testNormalizedRoundTrip();
    void testInvalidInputsReturnEmpty();
    void testIntrinsicRotateKeepsPopplerOrientation();
};

void TestPDFPageCoordinateTransform::testRotationNormalization() {
    QCOMPARE(readerRotationFromDegrees(0), ReaderRotation::Degree0);
    QCOMPARE(readerRotationFromDegrees(90), ReaderRotation::Degree90);
    QCOMPARE(readerRotationFromDegrees(450), ReaderRotation::Degree90);
    QCOMPARE(readerRotationFromDegrees(-90), ReaderRotation::Degree270);
    QCOMPARE(readerRotationFromDegrees(45), ReaderRotation::Degree0);
    QCOMPARE(readerRotationFromDegrees(360), ReaderRotation::Degree0);
}

void TestPDFPageCoordinateTransform::testRotationRoundTrip() {
    const QSizeF size(240, 360);
    const QPointF point(42, 34.9);
    for (const auto rotation :
         {ReaderRotation::Degree0, ReaderRotation::Degree90,
          ReaderRotation::Degree180, ReaderRotation::Degree270}) {
        const PageMetrics metrics{size, rotation};
        const auto rotated = applyReaderRotation(PagePointPt{point}, metrics);
        const auto restored = removeReaderRotation(rotated, metrics);
        QCOMPARE(restored.value.x(), point.x());
        QCOMPARE(restored.value.y(), point.y());
    }

    // Clockwise quadrant math in the default page direction.
    const PageMetrics ninety{size, ReaderRotation::Degree90};
    QCOMPARE(applyReaderRotation(PagePointPt{QPointF(0, 0)}, ninety).value,
             QPointF(360, 0));
    QCOMPARE(applyReaderRotation(PagePointPt{QPointF(240, 360)}, ninety).value,
             QPointF(0, 240));
}

void TestPDFPageCoordinateTransform::testRotatedSize() {
    const QSizeF size(240, 360);
    QCOMPARE(rotatedPageSizePt({size, ReaderRotation::Degree0}), size);
    QCOMPARE(rotatedPageSizePt({size, ReaderRotation::Degree90}),
             QSizeF(360, 240));
    QCOMPARE(rotatedPageSizePt({size, ReaderRotation::Degree180}), size);
    QCOMPARE(rotatedPageSizePt({size, ReaderRotation::Degree270}),
             QSizeF(360, 240));
}

void TestPDFPageCoordinateTransform::testViewportProjection_data() {
    QTest::addColumn<int>("rotation");
    QTest::addColumn<QRectF>("drawingRect");
    QTest::addColumn<QRectF>("expected");

    // 600x800pt page rendered at 200% in logical pixels.
    QTest::newRow("0") << 0 << QRectF(0, 0, 1200, 1600)
                       << QRectF(144, 192, 200, 48);
    QTest::newRow("90") << 90 << QRectF(0, 0, 1600, 1200)
                        << QRectF(1360, 144, 48, 200);
    QTest::newRow("180") << 180 << QRectF(0, 0, 1200, 1600)
                         << QRectF(856, 1360, 200, 48);
    QTest::newRow("270") << 270 << QRectF(0, 0, 1600, 1200)
                         << QRectF(192, 856, 48, 200);
    // Drawing offset (letterbox / margins) must not change local geometry.
    QTest::newRow("offset-90")
        << 90 << QRectF(25, 40, 1600, 1200) << QRectF(1385, 184, 48, 200);
}

void TestPDFPageCoordinateTransform::testViewportProjection() {
    QFETCH(int, rotation);
    QFETCH(QRectF, drawingRect);
    QFETCH(QRectF, expected);

    const PageMetrics metrics{QSizeF(600, 800),
                              readerRotationFromDegrees(rotation)};
    // Poppler search output: top-left page-space points.
    const QRectF pageRect(72, 96, 100, 24);
    const QRectF projected =
        pageToViewport(PageRectPt{pageRect}, metrics, drawingRect).value;
    QVERIFY2(qAbs(projected.x() - expected.x()) < 0.001 &&
                 qAbs(projected.y() - expected.y()) < 0.001 &&
                 qAbs(projected.width() - expected.width()) < 0.001 &&
                 qAbs(projected.height() - expected.height()) < 0.001,
             qPrintable(QStringLiteral("got %1,%2 %3x%4")
                            .arg(projected.x())
                            .arg(projected.y())
                            .arg(projected.width())
                            .arg(projected.height())));
}

void TestPDFPageCoordinateTransform::testViewportRoundTrip() {
    const PageMetrics metrics{QSizeF(600, 800), ReaderRotation::Degree270};
    const QRectF drawingRect(12, 20, 1600, 1200);
    const QRectF pageRect(72, 96, 100, 24);

    const QRectF projected =
        pageToViewport(PageRectPt{pageRect}, metrics, drawingRect).value;
    const QRectF restored =
        viewportToPage(ViewportRectPx{projected}, metrics, drawingRect).value;
    QVERIFY(qAbs(restored.x() - pageRect.x()) < 0.001);
    QVERIFY(qAbs(restored.y() - pageRect.y()) < 0.001);
    QVERIFY(qAbs(restored.width() - pageRect.width()) < 0.001);
    QVERIFY(qAbs(restored.height() - pageRect.height()) < 0.001);
}

void TestPDFPageCoordinateTransform::testNormalizedRoundTrip() {
    const PageMetrics metrics{QSizeF(600, 800), ReaderRotation::Degree90};
    const QRectF pageRect(72, 96, 100, 24);
    const QRectF normalized =
        pageToNormalized(PageRectPt{pageRect}, metrics).value;
    QVERIFY(qAbs(normalized.x() - 0.12) < 1e-9);
    QVERIFY(qAbs(normalized.y() - 0.12) < 1e-9);
    const QRectF restored =
        normalizedToPage(NormalizedPageRect{normalized}, metrics).value;
    QVERIFY(qAbs(restored.x() - pageRect.x()) < 1e-9);
    QVERIFY(qAbs(restored.y() - pageRect.y()) < 1e-9);
}

void TestPDFPageCoordinateTransform::testInvalidInputsReturnEmpty() {
    const PageMetrics empty{QSizeF(), ReaderRotation::Degree0};
    QVERIFY(pageToViewport(PagePointPt{QPointF(1, 2)}, empty,
                           QRectF(0, 0, 100, 100))
                .value.isNull());
    const PageMetrics valid{QSizeF(100, 100), ReaderRotation::Degree0};
    QVERIFY(pageToViewport(PagePointPt{QPointF(1, 2)}, valid, QRectF())
                .value.isNull());
}

void TestPDFPageCoordinateTransform::
    testIntrinsicRotateKeepsPopplerOrientation() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    auto document = loadRotated(directory, 90);
    QVERIFY(document != nullptr);
    std::unique_ptr<Poppler::Page> page(document->page(0));
    QVERIFY(page != nullptr);

    // pageSizeF() already includes the file's /Rotate: 240x360 becomes 360x240.
    const QSizeF defaultSize = page->pageSizeF();
    QCOMPARE(defaultSize, QSizeF(360, 240));

    const auto textBoxes = page->textList();
    QVERIFY(!textBoxes.empty());
    const QRectF textRect = textBoxes.front()->boundingBox();
    QVERIFY(QRectF(QPointF(), defaultSize)
                .adjusted(-1, -1, 1, 1)
                .contains(textRect));

    const auto hits = page->search(QStringLiteral("Anchor"));
    QVERIFY(!hits.isEmpty());
    // Search and text extraction share the same top-left page space.
    QVERIFY(qAbs(hits.front().x() - textRect.x()) <= 1.0);
    QVERIFY(qAbs(hits.front().y() - textRect.y()) <= 1.0);

    // A reader rotation on top of the file rotation transposes again.
    const PageMetrics metrics{defaultSize, ReaderRotation::Degree90};
    QCOMPARE(rotatedPageSizePt(metrics), QSizeF(240, 360));
}

QTEST_MAIN(TestPDFPageCoordinateTransform)
#include "test_pdf_page_coordinate_transform.moc"
