#include <poppler/qt6/poppler-qt6.h>
#include <QFile>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTextStream>
#include <QtTest/QtTest>
#include <limits>

#include "../../app/ui/continuous/PDFContinuousRenderScheduler.h"

Q_DECLARE_METATYPE(PDFContinuousRenderResult)

static QByteArray buildPdf(int numPages, QSize pageSize = QSize(612, 792)) {
    QByteArray data;
    QTextStream out(&data);
    QVector<int> offsets;

    out << "%PDF-1.4\n";

    offsets << data.size();
    out << "1 0 obj\n"
           "<< /Type /Catalog /Pages 2 0 R >>\n"
           "endobj\n";

    offsets << data.size();
    out << "2 0 obj\n"
           "<< /Type /Pages /Kids [";
    for (int i = 0; i < numPages; ++i) {
        if (i) {
            out << ' ';
        }
        out << (3 + i * 2) << " 0 R";
    }
    out << "] /Count " << numPages
        << " >>\n"
           "endobj\n";

    for (int i = 0; i < numPages; ++i) {
        const int pageObj = 3 + i * 2;
        const int streamObj = 4 + i * 2;

        offsets << data.size();
        out << pageObj
            << " 0 obj\n"
               "<< /Type /Page /Parent 2 0 R"
               " /MediaBox [0 0 "
            << pageSize.width() << ' ' << pageSize.height() << "] /Contents "
            << streamObj
            << " 0 R >>\n"
               "endobj\n";

        offsets << data.size();
        out << streamObj
            << " 0 obj\n"
               "<< /Length 3 >>\n"
               "stream\n"
               "q Q\n"
               "endstream\n"
               "endobj\n";
    }

    const int xrefOffset = data.size();
    out << "xref\n0 " << (1 + offsets.size()) << "\n"
        << "0000000000 65535 f \n";
    for (int offset : offsets) {
        out << QString("%1 00000 n \n").arg(offset, 10, 10, QChar('0'));
    }
    out << "trailer\n"
        << "<< /Size " << (1 + offsets.size()) << " /Root 1 0 R >>\n"
        << "startxref\n"
        << xrefOffset << "\n"
        << "%%EOF\n";

    return data;
}

static QString writeTestDocument(const QString& fileName) {
    const QString path =
        QStandardPaths::writableLocation(QStandardPaths::TempLocation) + "/" +
        fileName;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return {};
    }
    file.write(buildPdf(1));
    file.close();
    return path;
}

static std::shared_ptr<Poppler::Document> loadTestDocument(
    const QString& fileName) {
    const QString path = writeTestDocument(fileName);
    if (path.isEmpty()) {
        return nullptr;
    }

    return std::shared_ptr<Poppler::Document>(
        Poppler::Document::load(path).release());
}

static PDFContinuousRenderRequest makeRequest(std::uint64_t generation,
                                              std::uint64_t documentToken) {
    PDFContinuousRenderRequest request;
    request.key.pageIndex = 0;
    request.key.documentToken = documentToken;
    request.key.zoom = 1.0;
    request.key.rotation = 0;
    request.key.devicePixelRatio = 1.0;
    request.targetPixelSize = QSize(612, 792);
    request.generation = generation;
    return request;
}

class TestPDFContinuousRenderScheduler : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void testRendersFromDocumentSource();
    void testCurrentGenerationRequestRenders();
    void testStaleGenerationRequestIsDropped();
    void testDocumentChangeAllowsSameRenderKeyAgain();
    void testDocumentTokenChangesAcrossDocuments();
    void testLatestBatchReplacesWaitingRequests();
    void testFailureRequiresExplicitRetry();
    void testPageFailurePersistsUntilDocumentReload();
    void testCancelThenRequestSamePage();
    void testDuplicateActiveRequest();
    void testBoundedRendering();
    void testBoundedSizeAspectRatio_data();
    void testBoundedSizeAspectRatio();
    void testWidePageBoundedRendering();
    void testPriorityUpdate();
    void testConcurrentMemoryBudget();
    void testGenerationCancelsRetainedTask();
    void testReentrantCompletion();
    void testDestroyWithActiveWork();
    void testDocumentReplacementWithActiveWork();
};

void TestPDFContinuousRenderScheduler::initTestCase() {
    qRegisterMetaType<PDFContinuousRenderResult>("PDFContinuousRenderResult");
}

void TestPDFContinuousRenderScheduler::testRendersFromDocumentSource() {
    PDFContinuousRenderScheduler scheduler;
    QVector<PDFContinuousRenderResult> results;
    connect(&scheduler, &PDFContinuousRenderScheduler::pageRendered, this,
            [&results](const PDFContinuousRenderResult& result) {
                results.push_back(result);
            });

    const QString path =
        writeTestDocument("continuous_scheduler_source_only.pdf");
    QVERIFY(!path.isEmpty());
    scheduler.setDocumentSource(path, 1);

    const std::uint64_t generation = scheduler.currentGeneration();
    scheduler.requestPage(makeRequest(generation, scheduler.documentToken()));

    QTRY_VERIFY_WITH_TIMEOUT(results.size() == 1, 3000);
    QVERIFY2(results.first().success,
             results.first().error.toUtf8().constData());
    QVERIFY(!results.first().image.isNull());
}

void TestPDFContinuousRenderScheduler::testCurrentGenerationRequestRenders() {
    PDFContinuousRenderScheduler scheduler;
    QVector<PDFContinuousRenderResult> results;
    connect(&scheduler, &PDFContinuousRenderScheduler::pageRendered, this,
            [&results](const PDFContinuousRenderResult& result) {
                results.push_back(result);
            });

    const auto document = loadTestDocument("continuous_scheduler_current.pdf");
    QVERIFY(document != nullptr);
    scheduler.setDocumentSource(
        QStandardPaths::writableLocation(QStandardPaths::TempLocation) +
            "/continuous_scheduler_current.pdf",
        document->numPages());

    const std::uint64_t generation = scheduler.currentGeneration();
    QVERIFY(generation > 0);
    scheduler.requestPage(makeRequest(generation, scheduler.documentToken()));

    QTRY_VERIFY_WITH_TIMEOUT(results.size() == 1, 3000);
    QCOMPARE(results.first().request.generation, generation);
    QVERIFY2(results.first().success,
             results.first().error.toUtf8().constData());
    QVERIFY(!results.first().image.isNull());
}

void TestPDFContinuousRenderScheduler::testStaleGenerationRequestIsDropped() {
    PDFContinuousRenderScheduler scheduler;
    QVector<PDFContinuousRenderResult> results;
    connect(&scheduler, &PDFContinuousRenderScheduler::pageRendered, this,
            [&results](const PDFContinuousRenderResult& result) {
                results.push_back(result);
            });

    const auto document = loadTestDocument("continuous_scheduler_stale.pdf");
    QVERIFY(document != nullptr);
    const QString path =
        QStandardPaths::writableLocation(QStandardPaths::TempLocation) +
        "/continuous_scheduler_stale.pdf";
    scheduler.setDocumentSource(path, document->numPages());
    const std::uint64_t staleGeneration = scheduler.currentGeneration();
    scheduler.setDocumentSource(path, document->numPages());
    QVERIFY(scheduler.currentGeneration() > staleGeneration);

    scheduler.requestPage(
        makeRequest(staleGeneration, scheduler.documentToken()));
    QTest::qWait(100);

    QCOMPARE(results.size(), 0);
    QCOMPARE(scheduler.pendingRequestCount(), 0);
}

void TestPDFContinuousRenderScheduler::
    testDocumentChangeAllowsSameRenderKeyAgain() {
    PDFContinuousRenderScheduler scheduler;
    QVector<PDFContinuousRenderResult> results;
    connect(&scheduler, &PDFContinuousRenderScheduler::pageRendered, this,
            [&results](const PDFContinuousRenderResult& result) {
                results.push_back(result);
            });

    const auto firstDocument =
        loadTestDocument("continuous_scheduler_first.pdf");
    const auto secondDocument =
        loadTestDocument("continuous_scheduler_second.pdf");
    QVERIFY(firstDocument != nullptr);
    QVERIFY(secondDocument != nullptr);

    scheduler.setDocumentSource(
        QStandardPaths::writableLocation(QStandardPaths::TempLocation) +
            "/continuous_scheduler_first.pdf",
        firstDocument->numPages());
    scheduler.requestPage(
        makeRequest(scheduler.currentGeneration(), scheduler.documentToken()));
    QTRY_VERIFY_WITH_TIMEOUT(results.size() == 1, 3000);
    QVERIFY(results.first().success);

    results.clear();
    scheduler.setDocumentSource(
        QStandardPaths::writableLocation(QStandardPaths::TempLocation) +
            "/continuous_scheduler_second.pdf",
        secondDocument->numPages());
    const std::uint64_t secondGeneration = scheduler.currentGeneration();
    scheduler.requestPage(
        makeRequest(secondGeneration, scheduler.documentToken()));

    QTRY_VERIFY_WITH_TIMEOUT(results.size() == 1, 3000);
    QCOMPARE(results.first().request.generation, secondGeneration);
    QVERIFY2(results.first().success,
             results.first().error.toUtf8().constData());
}

void TestPDFContinuousRenderScheduler::
    testDocumentTokenChangesAcrossDocuments() {
    PDFContinuousRenderScheduler scheduler;
    const auto firstDocument =
        loadTestDocument("continuous_scheduler_token_first.pdf");
    const auto secondDocument =
        loadTestDocument("continuous_scheduler_token_second.pdf");
    QVERIFY(firstDocument != nullptr);
    QVERIFY(secondDocument != nullptr);

    scheduler.setDocumentSource(
        QStandardPaths::writableLocation(QStandardPaths::TempLocation) +
            "/continuous_scheduler_token_first.pdf",
        firstDocument->numPages());
    const std::uint64_t firstToken = scheduler.documentToken();
    QVERIFY(firstToken > 0);

    scheduler.setDocumentSource(
        QStandardPaths::writableLocation(QStandardPaths::TempLocation) +
            "/continuous_scheduler_token_second.pdf",
        secondDocument->numPages());
    const std::uint64_t secondToken = scheduler.documentToken();
    QVERIFY(secondToken > firstToken);

    PDFContinuousRenderKey firstKey;
    firstKey.documentToken = firstToken;
    firstKey.pageIndex = 0;
    PDFContinuousRenderKey secondKey = firstKey;
    secondKey.documentToken = secondToken;
    QVERIFY(!(firstKey == secondKey));
}

void TestPDFContinuousRenderScheduler::
    testLatestBatchReplacesWaitingRequests() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath("queue.pdf");
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(buildPdf(7));
    file.close();
    PDFContinuousRenderScheduler scheduler;
    scheduler.setDocumentSource(path, 7);
    QVector<PDFContinuousRenderRequest> first;
    for (int page = 0; page < 6; ++page) {
        auto request = makeRequest(scheduler.currentGeneration(),
                                   scheduler.documentToken());
        request.key.pageIndex = page;
        first.push_back(request);
    }
    scheduler.requestPages(first);
    auto latest = first.first();
    latest.key.pageIndex = 6;
    scheduler.requestPages({latest});
    // No event processing: the two previously submitted jobs still own slots.
    QVERIFY(scheduler.pendingRequestCount() <= 3);
}

void TestPDFContinuousRenderScheduler::testFailureRequiresExplicitRetry() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath("retry.pdf");
    PDFContinuousRenderScheduler scheduler;
    scheduler.setDocumentSource(path, 1);
    QSignalSpy rendered(&scheduler,
                        &PDFContinuousRenderScheduler::pageRendered);
    auto request =
        makeRequest(scheduler.currentGeneration(), scheduler.documentToken());
    scheduler.requestPage(request);
    QTRY_COMPARE_WITH_TIMEOUT(rendered.size(), 1, 3000);
    QVERIFY(!qvariant_cast<PDFContinuousRenderResult>(rendered.first().first())
                 .success);
    QCOMPARE(scheduler.inFlightRequestCount(), 0);
    QCOMPARE(scheduler.reservedBytes(), 0);
    QCOMPARE(scheduler.waitingRequestCount(), 1);
    scheduler.requestPage(request);
    QCOMPARE(scheduler.statistics().submitted, quint64(1));
    scheduler.clearPendingRequests();
    request.generation = scheduler.currentGeneration();
    scheduler.requestPage(request);
    QCOMPARE(scheduler.statistics().submitted, quint64(1));
    QCOMPARE(scheduler.waitingRequestCount(), 1);
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(buildPdf(1));
    file.close();
    scheduler.retryFailedRequests();
    QTRY_COMPARE_WITH_TIMEOUT(rendered.size(), 2, 3000);
    QVERIFY(qvariant_cast<PDFContinuousRenderResult>(rendered.last().first())
                .success);
    QCOMPARE(scheduler.pendingRequestCount(), 0);
    QCOMPARE(scheduler.reservedBytes(), 0);
    QCOMPARE(scheduler.statistics().failed, quint64(1));
}

void TestPDFContinuousRenderScheduler::testCancelThenRequestSamePage() {
    PDFContinuousRenderScheduler scheduler;
    scheduler.setResourceLimits(1, PDFContinuousRenderPolicy::inFlightBytes);
    scheduler.setDocumentSource(writeTestDocument("scheduler_cancel.pdf"), 1);
    QSignalSpy rendered(&scheduler,
                        &PDFContinuousRenderScheduler::pageRendered);
    scheduler.requestPage(
        makeRequest(scheduler.currentGeneration(), scheduler.documentToken()));
    scheduler.requestPages({});
    auto request =
        makeRequest(scheduler.currentGeneration(), scheduler.documentToken());
    scheduler.requestPage(request);
    QCOMPARE(scheduler.inFlightRequestCount(), 1);
    QCOMPARE(scheduler.waitingRequestCount(), 1);
    QTRY_COMPARE_WITH_TIMEOUT(rendered.size(), 1, 3000);
    const auto result =
        qvariant_cast<PDFContinuousRenderResult>(rendered.first().first());
    QVERIFY(result.success);
    QCOMPARE(result.request.generation, request.generation);
    QCOMPARE(scheduler.statistics().cancelled, quint64(1));
    QCOMPARE(scheduler.statistics().submitted, quint64(2));
    QCOMPARE(scheduler.pendingRequestCount(), 0);
    QCOMPARE(scheduler.reservedBytes(), 0);
}

void TestPDFContinuousRenderScheduler::testDuplicateActiveRequest() {
    PDFContinuousRenderScheduler scheduler;
    scheduler.setDocumentSource(writeTestDocument("scheduler_duplicate.pdf"),
                                1);
    auto request =
        makeRequest(scheduler.currentGeneration(), scheduler.documentToken());
    request.visible = false;
    scheduler.requestPage(request);
    request.visible = true;
    request.priority = -10;
    scheduler.requestPages({request, request});
    QCOMPARE(scheduler.waitingRequestCount(), 0);
    QCOMPARE(scheduler.inFlightRequestCount(), 1);
    QSignalSpy rendered(&scheduler,
                        &PDFContinuousRenderScheduler::pageRendered);
    QTRY_COMPARE_WITH_TIMEOUT(scheduler.pendingRequestCount(), 0, 3000);
    QCOMPARE(rendered.size(), 1);
    QVERIFY(qvariant_cast<PDFContinuousRenderResult>(rendered.first().first())
                .success);
    const auto result =
        qvariant_cast<PDFContinuousRenderResult>(rendered.first().first());
    QVERIFY(result.request.visible);
    QCOMPARE(result.request.priority, -10);
    QCOMPARE(scheduler.statistics().submitted, quint64(1));
    QCOMPARE(scheduler.statistics().cancelled, quint64(0));
}

void TestPDFContinuousRenderScheduler::testBoundedRendering() {
    PDFContinuousRenderScheduler scheduler;
    constexpr qint64 budget = 64 * 1024;
    scheduler.setResourceLimits(2, budget);
    scheduler.setDocumentSource(writeTestDocument("scheduler_bounded.pdf"), 1);
    auto request =
        makeRequest(scheduler.currentGeneration(), scheduler.documentToken());
    request.targetPixelSize *= 100;
    request.key.zoom = 100;
    scheduler.requestPage(request);
    QVERIFY(scheduler.reservedBytes() <= budget);
    QVERIFY(scheduler.reservedBytes() > 0);
    QSignalSpy rendered(&scheduler,
                        &PDFContinuousRenderScheduler::pageRendered);
    QTRY_COMPARE_WITH_TIMEOUT(rendered.size(), 1, 3000);
    const auto result =
        qvariant_cast<PDFContinuousRenderResult>(rendered.first().first());
    QVERIFY2(result.success, qPrintable(result.error));
    QVERIFY(result.request.budgetLimited);
    QVERIFY(result.image.sizeInBytes() <= budget);
    QVERIFY(result.image.width() < request.targetPixelSize.width());
    QCOMPARE(scheduler.reservedBytes(), 0);
}

void TestPDFContinuousRenderScheduler::testBoundedSizeAspectRatio_data() {
    QTest::addColumn<QSizeF>("wanted");
    QTest::addColumn<qint64>("budget");
    QTest::newRow("wide-10-to-1")
        << QSizeF(50000, 5000) << PDFContinuousRenderPolicy::singleImageBytes;
    QTest::newRow("tall-1-to-10")
        << QSizeF(5000, 50000) << PDFContinuousRenderPolicy::singleImageBytes;
    QTest::newRow("wide-small-budget") << QSizeF(50000, 5000) << qint64(65536);
    QTest::newRow("minimum-budget") << QSizeF(50000, 5000) << qint64(36);
    QTest::newRow("below-minimum") << QSizeF(50000, 5000) << qint64(35);
    QTest::newRow("zero-budget") << QSizeF(50000, 5000) << qint64(0);
    QTest::newRow("negative-budget") << QSizeF(50000, 5000) << qint64(-1);
    QTest::newRow("extreme-wide") << QSizeF(1e300, 1) << qint64(65536);
    QTest::newRow("extreme-tall") << QSizeF(1, 1e300) << qint64(65536);
    QTest::newRow("extreme-square") << QSizeF(1e300, 1e300) << qint64(65536);
    QTest::newRow("short-axis-rounding")
        << QSizeF(2.364095973725723e18, 7556168790461437.0)
        << std::numeric_limits<qint64>::max();
    QTest::newRow("maximum-finite")
        << QSizeF(std::numeric_limits<double>::max(), 1.0) << qint64(65536);
    QTest::newRow("subnormal")
        << QSizeF(std::numeric_limits<double>::denorm_min(),
                  std::numeric_limits<double>::denorm_min())
        << qint64(36);
}

void TestPDFContinuousRenderScheduler::testBoundedSizeAspectRatio() {
    QFETCH(QSizeF, wanted);
    QFETCH(qint64, budget);
    const QSize target = PDFContinuousRenderPolicy::boundedSize(wanted, budget);
    if (budget < 36) {
        QVERIFY(target.isEmpty());
        return;
    }
    QVERIFY(!target.isEmpty());
    QVERIFY(PDFContinuousRenderPolicy::imageBytes(target) <= budget);
    QCOMPARE(PDFContinuousRenderPolicy::boundedSize(target, budget), target);
    const double density = std::min({1.0, target.width() / wanted.width(),
                                     target.height() / wanted.height()});
    QVERIFY(std::isfinite(density));
    QVERIFY(std::abs(target.width() - wanted.width() * density) <= 1.0);
    QVERIFY(std::abs(target.height() - wanted.height() * density) <= 1.0);
}

void TestPDFContinuousRenderScheduler::testWidePageBoundedRendering() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath("wide.pdf");
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    const QByteArray pdf = buildPdf(1, QSize(10000, 1000));
    QCOMPARE(file.write(pdf), qint64(pdf.size()));
    file.close();

    constexpr qint64 budget = 64 * 1024;
    PDFContinuousRenderScheduler scheduler;
    scheduler.setResourceLimits(1, budget);
    scheduler.setDocumentSource(path, 1);
    auto request =
        makeRequest(scheduler.currentGeneration(), scheduler.documentToken());
    request.targetPixelSize =
        PDFContinuousRenderPolicy::boundedSize(QSizeF(50000, 5000), budget);
    request.maxImageBytes = budget;
    request.key.zoom = std::min(request.targetPixelSize.width() / 10000.0,
                                request.targetPixelSize.height() / 1000.0);
    QSignalSpy rendered(&scheduler,
                        &PDFContinuousRenderScheduler::pageRendered);
    scheduler.requestPage(request);
    QTRY_COMPARE_WITH_TIMEOUT(rendered.size(), 1, 3000);
    const auto result =
        qvariant_cast<PDFContinuousRenderResult>(rendered.first().first());
    QVERIFY2(result.success, qPrintable(result.error));
    QVERIFY(result.image.sizeInBytes() <= budget);
    const PDFContinuousCachedImage cached{result.request.key, result.image};
    QVERIFY(cached.isSufficient(request.key, request.targetPixelSize));
    QCOMPARE(scheduler.pendingRequestCount(), 0);
    QCOMPARE(scheduler.reservedBytes(), qint64(0));
}

void TestPDFContinuousRenderScheduler::testPriorityUpdate() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath("priority.pdf");
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(buildPdf(4));
    file.close();
    PDFContinuousRenderScheduler scheduler;
    scheduler.setResourceLimits(1, PDFContinuousRenderPolicy::inFlightBytes);
    scheduler.setDocumentSource(path, 4);
    auto active =
        makeRequest(scheduler.currentGeneration(), scheduler.documentToken());
    auto first = active;
    first.key.pageIndex = 1;
    auto second = active;
    second.key.pageIndex = 2;
    second.priority = 20;
    auto background = active;
    background.key.pageIndex = 3;
    background.visible = false;
    background.priority = -100;
    QSignalSpy started(&scheduler,
                       &PDFContinuousRenderScheduler::renderStarted);
    scheduler.requestPages({active, first, second, background});
    second.priority = -10;
    scheduler.requestPages({active, first, second, background});
    QCOMPARE(scheduler.waitingRequestCount(), 3);
    QTRY_COMPARE_WITH_TIMEOUT(scheduler.pendingRequestCount(), 0, 3000);
    QCOMPARE(started.size(), 4);
    QCOMPARE(started[0][0].toInt(), 0);
    QCOMPARE(started[1][0].toInt(), 2);
    QCOMPARE(started[2][0].toInt(), 1);
    QCOMPARE(started[3][0].toInt(), 3);
}

void TestPDFContinuousRenderScheduler::testConcurrentMemoryBudget() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath("concurrent.pdf");
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(buildPdf(6));
    file.close();
    PDFContinuousRenderScheduler scheduler;
    const qint64 pageBytes =
        PDFContinuousRenderPolicy::imageBytes(QSize(612, 792));
    scheduler.setResourceLimits(4, pageBytes * 2);
    scheduler.setDocumentSource(path, 6);
    QVector<PDFContinuousRenderRequest> requests;
    for (int page = 0; page < 6; ++page) {
        auto request = makeRequest(scheduler.currentGeneration(),
                                   scheduler.documentToken());
        request.key.pageIndex = page;
        requests.push_back(request);
    }
    QSignalSpy rendered(&scheduler,
                        &PDFContinuousRenderScheduler::pageRendered);
    scheduler.requestPages(requests);
    QCOMPARE(scheduler.inFlightRequestCount(), 2);
    QCOMPARE(scheduler.reservedBytes(), pageBytes * 2);
    QCOMPARE(scheduler.waitingRequestCount(), 4);
    QTRY_COMPARE_WITH_TIMEOUT(scheduler.pendingRequestCount(), 0, 5000);
    QCOMPARE(rendered.size(), 6);
    for (const auto& emission : rendered) {
        QVERIFY(
            qvariant_cast<PDFContinuousRenderResult>(emission.first()).success);
    }
    QCOMPARE(scheduler.statistics().peakInFlight, 2);
    QCOMPARE(scheduler.statistics().peakReservedBytes, pageBytes * 2);
    QCOMPARE(scheduler.reservedBytes(), 0);
}

void TestPDFContinuousRenderScheduler::testGenerationCancelsRetainedTask() {
    PDFContinuousRenderScheduler scheduler;
    scheduler.setDocumentSource(writeTestDocument("scheduler_retained.pdf"), 1);
    const auto request =
        makeRequest(scheduler.currentGeneration(), scheduler.documentToken());
    scheduler.requestPage(request);
    scheduler.cancelObsoleteRequests(scheduler.currentGeneration() + 1);
    scheduler.requestPages({}, {0});
    QSignalSpy rendered(&scheduler,
                        &PDFContinuousRenderScheduler::pageRendered);
    QTRY_COMPARE_WITH_TIMEOUT(scheduler.pendingRequestCount(), 0, 3000);
    QCOMPARE(rendered.size(), 0);
    QCOMPARE(scheduler.statistics().cancelled, quint64(1));
    QCOMPARE(scheduler.reservedBytes(), 0);
}

void TestPDFContinuousRenderScheduler::testReentrantCompletion() {
    PDFContinuousRenderScheduler scheduler;
    scheduler.setResourceLimits(1, PDFContinuousRenderPolicy::inFlightBytes);
    scheduler.setDocumentSource(writeTestDocument("scheduler_reentrant.pdf"),
                                1);
    int results = 0;
    connect(
        &scheduler, &PDFContinuousRenderScheduler::pageRendered, &scheduler,
        [&](const PDFContinuousRenderResult& result) {
            QVERIFY(result.success);
            if (++results == 1) {
                scheduler.clearPendingRequests();
                scheduler.requestPage(makeRequest(scheduler.currentGeneration(),
                                                  scheduler.documentToken()));
            }
        });
    scheduler.requestPage(
        makeRequest(scheduler.currentGeneration(), scheduler.documentToken()));
    QTRY_COMPARE_WITH_TIMEOUT(results, 2, 3000);
    QCOMPARE(scheduler.pendingRequestCount(), 0);
    QCOMPARE(scheduler.reservedBytes(), 0);
    QCOMPARE(scheduler.statistics().peakInFlight, 1);
}

void TestPDFContinuousRenderScheduler::testDestroyWithActiveWork() {
    const QString path = writeTestDocument("scheduler_destroy.pdf");
    QVERIFY(!path.isEmpty());
    auto scheduler = std::make_unique<PDFContinuousRenderScheduler>();
    scheduler->setDocumentSource(path, 1);
    scheduler->requestPage(makeRequest(scheduler->currentGeneration(),
                                       scheduler->documentToken()));
    QCOMPARE(scheduler->inFlightRequestCount(), 1);
    scheduler.reset();
    QCoreApplication::processEvents();
}

void TestPDFContinuousRenderScheduler::testDocumentReplacementWithActiveWork() {
    PDFContinuousRenderScheduler scheduler;
    scheduler.setResourceLimits(1, PDFContinuousRenderPolicy::inFlightBytes);
    const QString path = writeTestDocument("scheduler_replace_active.pdf");
    QVERIFY(!path.isEmpty());
    scheduler.setDocumentSource(path, 1);
    const auto oldToken = scheduler.documentToken();
    scheduler.requestPage(makeRequest(scheduler.currentGeneration(), oldToken));
    const qint64 reservation = scheduler.reservedBytes();
    QVERIFY(reservation > 0);
    scheduler.clearDocumentSource();
    QCOMPARE(scheduler.reservedBytes(), reservation);
    scheduler.setDocumentSource(path, 1);
    QSignalSpy rendered(&scheduler,
                        &PDFContinuousRenderScheduler::pageRendered);
    scheduler.requestPage(
        makeRequest(scheduler.currentGeneration(), scheduler.documentToken()));
    QCOMPARE(scheduler.waitingRequestCount(), 1);
    QTRY_COMPARE_WITH_TIMEOUT(scheduler.pendingRequestCount(), 0, 3000);
    QCOMPARE(rendered.size(), 1);
    const auto result =
        qvariant_cast<PDFContinuousRenderResult>(rendered.first().first());
    QVERIFY(result.success);
    QCOMPARE(result.request.key.documentToken, scheduler.documentToken());
    QVERIFY(result.request.key.documentToken != oldToken);
    QCOMPARE(scheduler.statistics().cancelled, quint64(1));
    QCOMPARE(scheduler.reservedBytes(), 0);
}

void TestPDFContinuousRenderScheduler::
    testPageFailurePersistsUntilDocumentReload() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath("page_failure.pdf");
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(buildPdf(1));
    file.close();
    PDFContinuousRenderScheduler scheduler;
    scheduler.setDocumentSource(path, 2);
    auto request =
        makeRequest(scheduler.currentGeneration(), scheduler.documentToken());
    request.key.pageIndex = 1;
    QSignalSpy rendered(&scheduler,
                        &PDFContinuousRenderScheduler::pageRendered);
    scheduler.requestPage(request);
    QTRY_COMPARE_WITH_TIMEOUT(rendered.size(), 1, 3000);
    const auto failure =
        qvariant_cast<PDFContinuousRenderResult>(rendered.first().first());
    QVERIFY(!failure.success);
    QVERIFY(!failure.documentLoadFailed);
    scheduler.clearPendingRequests();
    request.generation = scheduler.currentGeneration();
    scheduler.requestPage(request);
    QCOMPARE(scheduler.statistics().submitted, quint64(1));
    QCOMPARE(scheduler.waitingRequestCount(), 1);
    scheduler.retryFailedRequests();
    QTRY_COMPARE_WITH_TIMEOUT(rendered.size(), 2, 3000);
    QCOMPARE(scheduler.statistics().submitted, quint64(2));
    QCOMPARE(scheduler.statistics().failed, quint64(2));
    QCOMPARE(scheduler.reservedBytes(), 0);
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write(buildPdf(2));
    file.close();
    scheduler.setDocumentSource(path, 2);
    request.generation = scheduler.currentGeneration();
    request.key.documentToken = scheduler.documentToken();
    scheduler.requestPage(request);
    QTRY_COMPARE_WITH_TIMEOUT(rendered.size(), 3, 3000);
    QVERIFY(qvariant_cast<PDFContinuousRenderResult>(rendered.last().first())
                .success);
    QCOMPARE(scheduler.pendingRequestCount(), 0);
}

QTEST_MAIN(TestPDFContinuousRenderScheduler)
#include "test_pdf_continuous_render_scheduler.moc"
