#include <QFile>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTextStream>
#include <QtTest/QtTest>

#include "rag/domain/RagTypes.h"
#include "rag/extract/PdfChunker.h"
#include "rag/extract/PdfTextExtractor.h"
#include "rag/index/RagIndexStore.h"
#include "rag_test_identity.h"

using namespace Rag;

namespace {

QByteArray buildTextPdf() {
    QByteArray data("%PDF-1.4\n");
    QVector<int> offsets(6, 0);

    auto appendObject = [&data, &offsets](int id, const QByteArray& body) {
        offsets[id] = data.size();
        data += QByteArray::number(id);
        data += " 0 obj\n";
        data += body;
        data += "\nendobj\n";
    };

    const QByteArray stream(
        "BT\n/F1 14 Tf\n72 720 Td\n"
        "(First paragraph for RAG.) Tj\n"
        "0 -24 Td\n(Second paragraph with evidence.) Tj\nET\n");

    appendObject(1, "<< /Type /Catalog /Pages 2 0 R >>");
    appendObject(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    appendObject(3,
                 "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
                 "/Resources << /Font << /F1 5 0 R >> >> /Contents 4 0 R >>");
    appendObject(4, QByteArray("<< /Length ") +
                        QByteArray::number(stream.size()) + " >>\nstream\n" +
                        stream + "endstream");
    appendObject(5, "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");

    const int xrefOffset = data.size();
    data += "xref\n0 6\n0000000000 65535 f \n";
    for (int id = 1; id <= 5; ++id) {
        data += QByteArray::number(offsets[id]).rightJustified(10, '0');
        data += " 00000 n \n";
    }
    data += "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n";
    data += QByteArray::number(xrefOffset);
    data += "\n%%EOF\n";
    return data;
}

QString writeTestPdf(QTemporaryDir& directory) {
    const QString path = directory.filePath(QStringLiteral("rag-p0.pdf"));
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return {};
    }
    file.write(buildTextPdf());
    file.close();
    return path;
}

PdfPageText makePage(int pageIndex, const QString& text) {
    PdfPageText page;
    page.pageIndex = pageIndex;
    page.pageSize = QSizeF(612.0, 792.0);
    page.plainText = text;
    page.extractionSucceeded = true;

    PdfTextBox box;
    box.text = text;
    box.boundingRect = QRectF(72.0, 72.0, 300.0, 24.0);
    box.charStart = 0;
    box.charLength = text.size();
    page.textBoxes.append(box);
    return page;
}

PdfChunk makeChunk(const DocumentKey& document, const QString& id,
                   const QString& text, int pageIndex = 0) {
    PdfChunk chunk;
    chunk.id = id;
    chunk.document = document;
    chunk.pageStart = pageIndex;
    chunk.pageEnd = pageIndex;
    chunk.text = text;
    chunk.chunkHash = id + QStringLiteral("-hash");
    chunk.locations = {{pageIndex,
                        0,
                        static_cast<int>(text.size()),
                        {QRectF(10, 20, 100, 12)}}};
    return chunk;
}

}  // namespace

class TestRagP0 : public QObject {
    Q_OBJECT

private slots:
    void testPdfTextExtraction();
    void testIdentityCheckDoesNotExtract();
    void testIdentityCheckCancellation();
    void testIdentityRejectsDifferentPath();
    void testExtractionCancellation();
    void testChunkingPreservesLocations();
    void testChunkerCoversTextAtEveryConfiguration();
    void testSentenceAwareOverlapStartsCompleteSentences();
    void testChunkerPropagatesSectionPath();
    void testFtsIndexAndEvidenceRoundTrip();
    void testNaturalLanguageQueries();
    void testCjkStopwordsDoNotSplitWords();
    void testBm25ScoresAreMonotonic();
    void testExtractionFailurePreservesFileIdentity();
    void documentStatsAndPathRemoval();
    void extractionCoverageSurvivesCacheAndRollback();
    void coverageMigrationKeepsPublishedVectors();
};

void TestRagP0::testPdfTextExtraction() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = writeTestPdf(directory);
    QVERIFY(!path.isEmpty());

    RagJobContext context;
    context.jobId = QStringLiteral("extract-test");
    const PdfTextExtractionResult result =
        PdfTextExtractor::extractFile(path, context);

    QVERIFY2(result.success, qPrintable(result.error));
    QVERIFY(result.hasText);
    QVERIFY(result.document.hasContentHash());
    QCOMPARE(result.document.pageCount, 1);
    QCOMPARE(result.pages.size(), 1);
    QVERIFY(result.pages.first().plainText.contains(QStringLiteral("evidence"),
                                                    Qt::CaseInsensitive));
    QVERIFY(!result.pages.first().textBoxes.isEmpty());
    QVERIFY(result.pages.first().textBoxes.first().charLength > 0);
}

void TestRagP0::testIdentityCheckDoesNotExtract() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = writeTestPdf(directory);
    QVERIFY(!path.isEmpty());

    RagJobContext context;
    context.jobId = QStringLiteral("identity-test");
    const PdfIdentityCheckResult identity =
        PdfTextExtractor::identifyFile(path, context);

    QVERIFY2(identity.success, qPrintable(identity.error));
    QVERIFY(identity.document.hasContentHash());
    QCOMPARE(identity.document.pageCount, 0);
    QVERIFY(identity.document.fileSize > 0);
    QVERIFY(identity.document.modifiedTime.isValid());
    QCOMPARE(identity.document.canonicalPath,
             QFileInfo(path).canonicalFilePath());

    // Identity only hashes: a non-PDF file is still identified successfully.
    const QString textPath = directory.filePath(QStringLiteral("plain.txt"));
    {
        QFile file(textPath);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("not a pdf"), qint64(9));
    }
    const PdfIdentityCheckResult textIdentity =
        PdfTextExtractor::identifyFile(textPath, context);
    QVERIFY(textIdentity.success);
    QVERIFY(textIdentity.document.hasContentHash());
    QCOMPARE(textIdentity.document.pageCount, 0);

    // Extraction reuses the verified hash and only adds the parsed pages.
    const PdfTextExtractionResult extraction =
        PdfTextExtractor::extractFile(path, context, identity);
    QVERIFY2(extraction.success, qPrintable(extraction.error));
    QCOMPARE(extraction.document.contentHash, identity.document.contentHash);
    QCOMPARE(extraction.document.pageCount, 1);

    // An identity that was not produced by identifyFile() is rejected.
    PdfIdentityCheckResult unverified;
    unverified.document = identity.document;
    const PdfTextExtractionResult rejected =
        PdfTextExtractor::extractFile(path, context, unverified);
    QVERIFY(!rejected.success);
    QCOMPARE(rejected.error,
             QStringLiteral("Document identity is not verified"));
}

void TestRagP0::testIdentityRejectsDifferentPath() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString first = writeTestPdf(directory);
    QVERIFY(!first.isEmpty());
    const QString second =
        directory.filePath(QStringLiteral("identity-other.pdf"));
    QVERIFY(QFile::copy(first, second));

    RagJobContext context;
    const PdfIdentityCheckResult identity =
        PdfTextExtractor::identifyFile(first, context);
    QVERIFY(identity.success);

    const PdfTextExtractionResult result =
        PdfTextExtractor::extractFile(second, context, identity);
    QVERIFY(!result.success);
    QCOMPARE(result.error,
             QStringLiteral("Document identity does not match the file path"));
}

void TestRagP0::testIdentityCheckCancellation() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = writeTestPdf(directory);
    QVERIFY(!path.isEmpty());

    RagJobContext context;
    context.cancellation.cancel();
    const PdfIdentityCheckResult identity =
        PdfTextExtractor::identifyFile(path, context);
    QVERIFY(!identity.success);
    QCOMPARE(identity.error, QStringLiteral("Extraction cancelled"));
    QVERIFY(identity.document.contentHash.isEmpty());
}

void TestRagP0::testExtractionCancellation() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = writeTestPdf(directory);
    QVERIFY(!path.isEmpty());

    RagJobContext context;
    context.cancellation.cancel();
    const PdfTextExtractionResult result =
        PdfTextExtractor::extractFile(path, context);

    QVERIFY(!result.success);
    QCOMPARE(result.error, QStringLiteral("Extraction cancelled"));
}

void TestRagP0::testChunkingPreservesLocations() {
    const QString text = QStringLiteral(
        "First paragraph has enough text for a chunk with spaces.\n\n"
        "Second paragraph carries evidence for the query.");
    const PdfPageText page = makePage(4, text);

    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/rag-p0.pdf");
    document.contentHash = QStringLiteral("document-hash");
    document.pageCount = 5;

    RagJobContext context;
    PdfChunkerOptions options;
    options.targetCharacters = 40;
    options.maxCharacters = 50;
    options.overlapCharacters = 8;

    const QVector<PdfChunk> chunks =
        PdfChunker::chunk({page}, document, context, options);

    QVERIFY(chunks.size() >= 2);
    for (const PdfChunk& chunk : chunks) {
        QCOMPARE(chunk.pageStart, 4);
        QCOMPARE(chunk.pageEnd, 4);
        QVERIFY(!chunk.id.isEmpty());
        QVERIFY(!chunk.chunkHash.isEmpty());
        QCOMPARE(chunk.text, text.mid(chunk.charStart, chunk.charLength));
        QCOMPARE(chunk.locations.size(), 1);
        QCOMPARE(chunk.locations.first().pageIndex, 4);
        QCOMPARE(chunk.locations.first().charStart, chunk.charStart);
        QCOMPARE(chunk.locations.first().charLength, chunk.charLength);
        QVERIFY(!chunk.locations.first().boundingRects.isEmpty());
    }
}

void TestRagP0::testChunkerCoversTextAtEveryConfiguration() {
    QString text;
    for (int i = 0; i < 12; ++i) {
        text +=
            QStringLiteral(
                "Sentence %1 states a complete condition with enough words.")
                .arg(i);
        text += QLatin1Char('\n');
    }
    text += QStringLiteral(
        "\nOverlong paragraph without blank lines carries an exception "
        "that must stay searchable. ");
    text += text.right(120);
    const QString nextText = QStringLiteral("Next page premise.");
    const PdfPageText page = makePage(2, text);
    const PdfPageText next = makePage(3, nextText);

    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/rag-p0-coverage.pdf");
    document.contentHash = QStringLiteral("coverage-hash");
    document.pageCount = 4;

    RagJobContext context;
    const QVector<QPair<QString, PdfChunkerOptions>> configurations{
        {QStringLiteral("default"), {800, 1200, 120, false}},
        {QStringLiteral("no-overlap"), {800, 1200, 0, false}},
        {QStringLiteral("sentence"), {800, 1200, 120, true}},
        {QStringLiteral("smaller"), {180, 260, 120, false}}};
    QSet<QString> policies;
    for (const auto& configuration : configurations) {
        const auto& options = configuration.second;
        const QVector<PdfChunk> chunks =
            PdfChunker::chunk({page, next}, document, context, options);
        QVERIFY(!chunks.isEmpty());
        policies.insert(PdfChunker::policyId(options));

        QSet<int> covered;
        bool nextPageCovered = false;
        for (const PdfChunk& chunk : chunks) {
            // Boundaries never cross pages.
            QCOMPARE(chunk.pageStart, chunk.pageEnd);
            QVERIFY(chunk.text.size() <= options.maxCharacters);
            const QString& source = chunk.pageStart == 2 ? text : nextText;
            QCOMPARE(chunk.text, source.mid(chunk.charStart, chunk.charLength));
            for (const auto& location : chunk.locations) {
                QCOMPARE(location.pageIndex, chunk.pageStart);
                QCOMPARE(location.charStart, chunk.charStart);
                QCOMPARE(location.charLength, chunk.charLength);
            }
            if (chunk.pageStart == 2) {
                for (int i = chunk.charStart;
                     i < chunk.charStart + chunk.charLength; ++i) {
                    covered.insert(i);
                }
            } else {
                nextPageCovered = true;
            }
        }
        for (int i = 0; i < text.size(); ++i) {
            if (!text.at(i).isSpace())
                QVERIFY2(covered.contains(i), qPrintable(configuration.first));
        }
        QVERIFY(nextPageCovered);
    }
    // Every strategy has its own identity, so changing one invalidates old
    // chunks instead of mixing strategies in a single index.
    QCOMPARE(policies.size(), configurations.size());
}

void TestRagP0::testSentenceAwareOverlapStartsCompleteSentences() {
    QString text;
    for (int i = 0; i < 20; ++i) {
        text +=
            QStringLiteral("Sentence number %1 has exactly enough words here.")
                .arg(i);
        text += QLatin1Char(' ');
    }
    const PdfPageText page = makePage(0, text);
    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/rag-p0-sentences.pdf");
    document.contentHash = QStringLiteral("sentence-hash");
    document.pageCount = 1;
    RagJobContext context;

    PdfChunkerOptions options;
    options.targetCharacters = 80;
    options.maxCharacters = 120;
    options.overlapCharacters = 60;

    const QVector<PdfChunk> plain =
        PdfChunker::chunk({page}, document, context, options);
    options.sentenceAwareOverlap = true;
    const QVector<PdfChunk> aware =
        PdfChunker::chunk({page}, document, context, options);
    QVERIFY(aware.size() >= 3);

    auto startsAfterSentence = [&text](const PdfChunk& chunk) {
        int index = chunk.charStart - 1;
        while (index >= 0 && text.at(index).isSpace())
            --index;
        return index < 0 || text.at(index) == QChar('.');
    };
    bool plainCutMidSentence = false;
    for (const PdfChunk& chunk : plain)
        plainCutMidSentence =
            plainCutMidSentence || !startsAfterSentence(chunk);
    QVERIFY(plainCutMidSentence);
    for (const PdfChunk& chunk : aware)
        QVERIFY2(startsAfterSentence(chunk), qPrintable(chunk.text.left(40)));

    // A condition that straddles a cut is still present verbatim in one chunk.
    const QString premise =
        QStringLiteral("Sentence number 5 has exactly enough words here.");
    bool premiseIntact = false;
    for (const PdfChunk& chunk : aware)
        premiseIntact = premiseIntact || chunk.text.contains(premise);
    QVERIFY(premiseIntact);
}

void TestRagP0::testChunkerPropagatesSectionPath() {
    PdfPageText page =
        makePage(1, QStringLiteral("Body text under a heading."));
    page.sectionPath = QStringLiteral("Chapter 2 › Risks");
    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/rag-p0-outline.pdf");
    document.contentHash = QStringLiteral("outline-hash");
    document.pageCount = 2;

    const QVector<PdfChunk> chunks =
        PdfChunker::chunk({page}, document, RagJobContext{});
    QVERIFY(!chunks.isEmpty());
    for (const PdfChunk& chunk : chunks)
        QCOMPARE(chunk.sectionPath, page.sectionPath);
}

void TestRagP0::testFtsIndexAndEvidenceRoundTrip() {
    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(QString(), &error), qPrintable(error));
    QCOMPARE(error, QString());

    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/rag-p0.pdf");
    document.contentHash = QStringLiteral("document-hash");
    document.pageCount = 1;

    PdfChunk first;
    first.id = QStringLiteral("chunk_first");
    first.document = document;
    first.pageStart = 0;
    first.pageEnd = 0;
    first.text = QStringLiteral("The evidence is stored on the first page.");
    first.chunkHash = QStringLiteral("chunk-hash-first");
    first.locations = {
        {0, 0, static_cast<int>(first.text.size()), {QRectF(10, 20, 100, 12)}}};

    PdfChunk second;
    second.id = QStringLiteral("chunk_second");
    second.document = document;
    second.pageStart = 0;
    second.pageEnd = 0;
    second.text = QStringLiteral("A different paragraph without the keyword.");
    second.chunkHash = QStringLiteral("chunk-hash-second");
    second.locations = {{0,
                         0,
                         static_cast<int>(second.text.size()),
                         {QRectF(10, 40, 100, 12)}}};

    PdfChunk chinese;
    chinese.id = QStringLiteral("chunk_chinese");
    chinese.document = document;
    chinese.pageStart = 0;
    chinese.pageEnd = 0;
    chinese.text = QStringLiteral("这是一个中文证据片段，用于验证 FTS5 检索。");
    chinese.chunkHash = QStringLiteral("chunk-hash-chinese");
    chinese.locations = {{0,
                          0,
                          static_cast<int>(chinese.text.size()),
                          {QRectF(10, 60, 100, 12)}}};

    QVERIFY2(store.replaceDocument(document, {first, second, chinese}, &error),
             qPrintable(error));
    QCOMPARE(error, QString());
    QVERIFY(store.containsDocument(document));

    const QVector<RagEvidence> results =
        store.search(document, QStringLiteral("evidence"), 5, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(results.size(), 1);
    QCOMPARE(results.first().chunkId, first.id);
    QCOMPARE(results.first().documentHash, document.contentHash);
    QCOMPARE(results.first().locations.size(), 1);
    QCOMPARE(results.first().locations.first().pageIndex, 0);
    QCOMPARE(results.first().locations.first().boundingRects.first(),
             QRectF(10, 20, 100, 12));

    const QVector<RagEvidence> chineseResults =
        store.search(document, QStringLiteral("中文证据"), 5, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(chineseResults.size(), 1);
    QCOMPARE(chineseResults.first().chunkId, chinese.id);

    error = QStringLiteral("stale error");
    const QVector<RagEvidence> emptyResults =
        store.search(document, QStringLiteral(""), 5, &error);
    QVERIFY(emptyResults.isEmpty());
    QCOMPARE(error, QString());
}

void TestRagP0::testNaturalLanguageQueries() {
    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(QString(), &error), qPrintable(error));

    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/rag-natural.pdf");
    document.contentHash = QStringLiteral("rag-natural-document");
    document.pageCount = 3;

    const PdfChunk english = makeChunk(
        document, QStringLiteral("english"),
        QStringLiteral(
            "Alpha evidence describes the main conclusion of document one."),
        0);
    const PdfChunk chinese =
        makeChunk(document, QStringLiteral("chinese"),
                  QStringLiteral("本文的主要结论是索引可以提升检索质量。"), 1);
    const PdfChunk noise =
        makeChunk(document, QStringLiteral("noise"),
                  QStringLiteral("Completely unrelated weather notes."), 2);

    QVERIFY2(store.replaceDocument(document, {english, chinese, noise}, &error),
             qPrintable(error));

    const QVector<RagEvidence> englishResults = store.search(
        document, QStringLiteral("What evidence is in document one?"), 5,
        &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY(!englishResults.isEmpty());
    QCOMPARE(englishResults.first().chunkId, english.id);

    const QVector<RagEvidence> chineseResults = store.search(
        document, QStringLiteral("这篇文档的主要结论是什么"), 5, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY(!chineseResults.isEmpty());
    QCOMPARE(chineseResults.first().chunkId, chinese.id);
}

void TestRagP0::testCjkStopwordsDoNotSplitWords() {
    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(QString(), &error), qPrintable(error));

    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/rag-cjk-stopwords.pdf");
    document.contentHash = QStringLiteral("rag-cjk-stopwords-document");
    document.pageCount = 1;
    const PdfChunk chunk = makeChunk(document, QStringLiteral("question"),
                                     QStringLiteral("问题需要单独成词处理"), 0);

    QVERIFY2(store.replaceDocument(document, {chunk}, &error),
             qPrintable(error));
    const auto results =
        store.search(document, QStringLiteral("这个问题的答案"), 5, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY(!results.isEmpty());
    QCOMPARE(results.first().chunkId, chunk.id);
}

void TestRagP0::testBm25ScoresAreMonotonic() {
    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(QString(), &error), qPrintable(error));

    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/rag-bm25.pdf");
    document.contentHash = QStringLiteral("rag-bm25-document");
    document.pageCount = 2;

    const PdfChunk stronger = makeChunk(
        document, QStringLiteral("stronger"),
        QStringLiteral("alpha evidence conclusion evidence details"), 0);
    const PdfChunk weaker =
        makeChunk(document, QStringLiteral("weaker"),
                  QStringLiteral("alpha only unrelated notes"), 1);

    QVERIFY2(store.replaceDocument(document, {stronger, weaker}, &error),
             qPrintable(error));

    const QVector<RagEvidence> results =
        store.search(document, QStringLiteral("alpha evidence"), 5, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(results.size(), 2);
    QCOMPARE(results.first().chunkId, stronger.id);

    double strongerScore = -1.0;
    double weakerScore = -1.0;
    for (const RagEvidence& item : results) {
        if (item.chunkId == stronger.id)
            strongerScore = item.lexicalScore;
        if (item.chunkId == weaker.id)
            weakerScore = item.lexicalScore;
    }
    QVERIFY(strongerScore > weakerScore);
    QVERIFY(strongerScore < 1.0);
    QVERIFY(weakerScore >= 0.0);
}

void TestRagP0::testExtractionFailurePreservesFileIdentity() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("broken.pdf"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.write("this is not a pdf") > 0);
    file.close();

    RagJobContext context;
    context.jobId = QStringLiteral("broken-pdf");
    const PdfTextExtractionResult result =
        PdfTextExtractor::extractFile(path, context);

    QVERIFY(!result.success);
    QCOMPARE(result.reason, RagIndexFailureReason::Corrupt);
    QVERIFY(!result.document.canonicalPath.isEmpty());
    QVERIFY(!result.document.contentHash.isEmpty());
    QVERIFY(!result.error.isEmpty());

    const PdfTextExtractionResult missing = PdfTextExtractor::extractFile(
        directory.filePath("missing.pdf"), context);
    QVERIFY(!missing.success);
    QCOMPARE(missing.reason, RagIndexFailureReason::FileMissing);
}

void TestRagP0::documentStatsAndPathRemoval() {
    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(QString(), &error), qPrintable(error));

    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/stats-a.pdf");
    document.contentHash = QStringLiteral("stats-hash");
    document.pageCount = 2;
    const QVector<PdfChunk> chunks = {
        makeChunk(document, QStringLiteral("stats-a"),
                  QStringLiteral("alpha text for stats"), 0),
        makeChunk(document, QStringLiteral("stats-b"),
                  QStringLiteral("beta text for stats"), 1)};
    QVERIFY2(store.replaceDocument(document, chunks, &error),
             qPrintable(error));

    RagDocumentIndexStats stats;
    QVERIFY2(store.documentStats(document, &stats, &error), qPrintable(error));
    QCOMPARE(stats.chunkCount, 2);
    QVERIFY(stats.present);
    QVERIFY(stats.textBytes > 0);
    QCOMPARE(store.documentCount(&error), 1);
    const RagEmbeddingIdentity identity =
        testEmbeddingIdentity(QStringLiteral("m"), QStringLiteral("1"), 2);
    QCOMPARE(store.vectorCount(document, identity, &error), 0);

    QVector<RagIndexStore::VectorChunk> vectors;
    for (const PdfChunk& chunk : chunks) {
        vectors.append({chunk.id, chunk.chunkHash, chunk.text, {1.0f, 0.0f}});
    }
    QVERIFY2(store.storeVectors(document, identity, vectors, {}, &error),
             qPrintable(error));
    QCOMPARE(store.vectorCount(document, identity, &error), 2);
    QVERIFY2(store.documentStats(document, &stats, &error), qPrintable(error));
    QCOMPARE(stats.vectorCount, 2);
    QCOMPARE(store.publishedVectorCount(&error), 2);
    QVERIFY(stats.vectorBytes > 0);

    DocumentKey second = document;
    second.canonicalPath = QStringLiteral("/tmp/stats-b.pdf");
    QVERIFY2(store.registerDocumentPath(second, &error), qPrintable(error));
    QVERIFY2(store.removeDocumentPath(second.canonicalPath, &error),
             qPrintable(error));
    // The first path still references the content.
    QVERIFY(store.containsDocument(document, &error));
    QVERIFY2(store.removeDocumentPath(document.canonicalPath, &error),
             qPrintable(error));
    QVERIFY(!store.containsDocument(document, &error));
    QCOMPARE(store.documentCount(&error), 0);
}

void TestRagP0::extractionCoverageSurvivesCacheAndRollback() {
    QTemporaryDir directory;
    const QString path = directory.filePath("coverage.sqlite");
    DocumentKey document;
    document.canonicalPath = directory.filePath("partial.pdf");
    document.contentHash = "partial-document";
    document.pageCount = 3;
    const auto chunks =
        QVector<PdfChunk>{makeChunk(document, "readable", "readable evidence")};
    const QVector<int> limited{1, 2};
    QString error;
    RagIndexStore store;
    QVERIFY2(store.open(path, &error), qPrintable(error));
    QVERIFY2(store.replaceDocument(document, chunks, "extract-v1", "chunk-v1",
                                   &error, nullptr, &limited),
             qPrintable(error));
    store.close();
    QVERIFY2(store.open(path, &error), qPrintable(error));
    RagIndexStore::CachedDocumentInfo info;
    QVERIFY(store.cachedDocumentInfo(document.contentHash, &info, &error));
    QVERIFY(info.extractionCoverageKnown);
    QCOMPARE(info.limitedTextPages, limited);
    RagCancellationToken cancelled;
    cancelled.cancel();
    const QVector<int> empty;
    QVERIFY(!store.replaceDocument(document, chunks, "extract-v1", "chunk-v1",
                                   &error, &cancelled, &empty));
    QVERIFY(store.cachedDocumentInfo(document.contentHash, &info, &error));
    QCOMPARE(info.limitedTextPages, limited);
    QVERIFY(store.replaceDocument(document, chunks, "extract-v1", "chunk-v1",
                                  &error, nullptr, &empty));
    QVERIFY(store.cachedDocumentInfo(document.contentHash, &info, &error));
    QVERIFY(info.extractionCoverageKnown);
    QVERIFY(info.limitedTextPages.isEmpty());
}

void TestRagP0::coverageMigrationKeepsPublishedVectors() {
    QTemporaryDir directory;
    const QString path = directory.filePath("migration.sqlite");
    DocumentKey document;
    document.canonicalPath = directory.filePath("legacy.pdf");
    document.contentHash = "migration-document";
    document.pageCount = 1;
    const auto chunk =
        makeChunk(document, "migration-chunk", "legacy evidence");
    const auto identity = testEmbeddingIdentity("model", "digest", 2);
    QString error;
    RagIndexStore store;
    QVERIFY(store.open(path, &error));
    QVERIFY(store.replaceDocument(document, {chunk}, &error));
    QVERIFY(store.storeVectors(
        document, identity,
        {{chunk.id, chunk.chunkHash, chunk.text, {1.0f, 0.0f}}}, {}, &error));
    store.close();
    const QString connection = "coverage-migration-fixture";
    {
        auto db = QSqlDatabase::addDatabase("QSQLITE", connection);
        db.setDatabaseName(path);
        QVERIFY(db.open());
        QSqlQuery query(db);
        QVERIFY(query.exec("PRAGMA foreign_keys = OFF"));
        QVERIFY(query.exec(
            "CREATE TABLE documents_v6 (document_hash TEXT PRIMARY KEY, "
            "file_size INTEGER NOT NULL, modified_time TEXT NOT NULL, "
            "page_count INTEGER NOT NULL, "
            "extractor_policy TEXT NOT NULL DEFAULT '', chunker_policy TEXT "
            "NOT NULL DEFAULT '')"));
        QVERIFY(query.exec(
            "INSERT INTO documents_v6 SELECT document_hash, file_size, "
            "modified_time, page_count, extractor_policy, chunker_policy FROM "
            "documents"));
        QVERIFY(query.exec("DROP TABLE documents"));
        QVERIFY(query.exec("ALTER TABLE documents_v6 RENAME TO documents"));
        QVERIFY(query.exec("PRAGMA user_version = 6"));
        db.close();
    }
    QSqlDatabase::removeDatabase(connection);
    QVERIFY2(store.open(path, &error), qPrintable(error));
    QCOMPARE(store.vectorCount(document, identity, &error), 1);
    QCOMPARE(store.documentChunkCount(document, &error), 1);
    RagIndexStore::CachedDocumentInfo info;
    QVERIFY(store.cachedDocumentInfo(document.contentHash, &info, &error));
    QVERIFY(!info.extractionCoverageKnown);
    QVERIFY(info.limitedTextPages.isEmpty());
}

QTEST_MAIN(TestRagP0)
#include "test_rag_p0.moc"
