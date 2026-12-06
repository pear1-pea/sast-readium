#include <QElapsedTimer>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <cmath>

#include "rag/chat/CitationDiagnostics.h"
#include "rag/retrieve/EvidenceExpander.h"
#include "rag/retrieve/HybridRetriever.h"
#include "rag_test_identity.h"

using namespace Rag;

namespace {

class FixedEmbedding : public EmbeddingProvider {
public:
    RagEmbeddingIdentity identity() const override {
        return testEmbeddingIdentity(QStringLiteral("fixture-model"),
                                     QStringLiteral("v1"), 2);
    }
    QVector<QVector<float>> embed(const QStringList& texts,
                                  const RagCancellationToken&,
                                  QString* error) override {
        if (error)
            error->clear();
        QVector<QVector<float>> vectors;
        for (const QString& text : texts) {
            vectors.append(text.contains(QStringLiteral("semantic"))
                               ? QVector<float>{1, 0}
                               : QVector<float>{0, 1});
        }
        return vectors;
    }
};

class FailingEmbedding : public EmbeddingProvider {
public:
    RagEmbeddingIdentity identity() const override {
        return testEmbeddingIdentity(QStringLiteral("fixture-model"),
                                     QStringLiteral("v1"), 2);
    }
    QVector<QVector<float>> embed(const QStringList&,
                                  const RagCancellationToken&,
                                  QString* error) override {
        if (error)
            *error = QStringLiteral("embedding unavailable");
        return {};
    }
};

PdfChunk chunk(const DocumentKey& document, const QString& id,
               const QString& text, int page) {
    PdfChunk item;
    item.document = document;
    item.id = id;
    item.chunkHash = id;
    item.text = text;
    item.pageStart = item.pageEnd = page;
    item.locations = {{page, 0, int(text.size()), {QRectF(10, 20, 30, 10)}}};
    return item;
}

PdfChunk rangedChunk(const DocumentKey& document, const QString& id,
                     const QString& text, int page, int charStart) {
    PdfChunk item = chunk(document, id, text, page);
    item.charStart = charStart;
    item.charLength = int(text.size());
    item.locations = {
        {page, charStart, int(text.size()), {QRectF(10, 20, 30, 10)}}};
    return item;
}

}  // namespace

class TestRagP2 : public QObject {
    Q_OBJECT
private slots:
    void testVectorCacheAndHybridRetrieval();
    void testExpansionJoinsCrossPagePremise();
    void testExpansionTrimsSamePageOverlap();
    void testExpansionRespectsCharacterLimit();
    void citationDiagnosticsSummarize();
    void citationDiagnosticsExcludeExplicitRefusals();
    void citationDiagnosticsAvoidRefusalSubstrings();
    void citationDiagnosticsRetainUnknownOnlyMarkers();
    void testExpansionFinalMergeRespectsCharacterLimit();
    void pureRrfKeepsNecessarySamePageSteps() {
        QTemporaryDir directory;
        const QString database = directory.filePath("ablation.sqlite");
        DocumentKey doc;
        doc.canonicalPath = directory.filePath("steps.pdf");
        doc.contentHash = "steps";
        doc.pageCount = 2;
        RagIndexStore store;
        QString error;
        QVERIFY(store.open(database, &error));
        QVERIFY(store.replaceDocument(
            doc,
            {chunk(doc, "step-a", "alpha alpha alpha", 0),
             chunk(doc, "step-b", "alpha alpha alpha", 0),
             chunk(doc, "other", "alpha unrelated filler words", 1)},
            &error));
        HybridRetriever retriever(database);
        const RetrievalRankingPolicy pure{false, false, false, false};
        const auto allSteps = retriever.retrieve(
            doc, "alpha", 2, nullptr, {}, &error, nullptr, nullptr, nullptr,
            HybridRetriever::RetrievalMode::LexicalOnly, pure);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(allSteps.size(), 2);
        QCOMPARE(allSteps[0].pageStart, 0);
        QCOMPARE(allSteps[1].pageStart, 0);
        const auto production = retriever.retrieve(
            doc, "alpha", 2, nullptr, {}, &error, nullptr, nullptr, nullptr,
            HybridRetriever::RetrievalMode::LexicalOnly);
        QCOMPARE(production.size(), 2);
        QCOMPARE(production[1].pageStart, 1);
        const auto explicitDefault = retriever.retrieve(
            doc, "alpha", 2, nullptr, {}, &error, nullptr, nullptr, nullptr,
            HybridRetriever::RetrievalMode::LexicalOnly, {});
        QCOMPARE(explicitDefault[0].chunkId, production[0].chunkId);
        QCOMPARE(explicitDefault[1].chunkId, production[1].chunkId);
    }
};

void TestRagP2::testVectorCacheAndHybridRetrieval() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("index.sqlite"));
    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(path, &error), qPrintable(error));
    DocumentKey doc;
    doc.canonicalPath = dir.filePath(QStringLiteral("source.pdf"));
    doc.contentHash = QStringLiteral("hash1");
    const auto lexical = chunk(doc, QStringLiteral("lexical"),
                               QStringLiteral("keyword appears"), 0);
    const auto semantic =
        chunk(doc, QStringLiteral("semantic"),
              QStringLiteral("related idea without exact words"), 1);
    QVERIFY2(store.replaceDocument(doc, {lexical, semantic}, &error),
             qPrintable(error));
    FixedEmbedding provider;
    const RagEmbeddingIdentity identity = provider.identity();
    QCOMPARE(store.chunksMissingVectors(doc, identity, 0, &error).size(), 2);
    RagCancellationToken cancel;
    QVERIFY2(store.storeVectors(doc, identity,
                                {{lexical.id, lexical.chunkHash, {}, {0, 1}},
                                 {semantic.id, semantic.chunkHash, {}, {1, 0}}},
                                cancel, &error),
             qPrintable(error));
    QCOMPARE(store.chunksMissingVectors(doc, identity, 0, &error).size(), 0);
    QCOMPARE(store
                 .chunksMissingVectors(
                     doc,
                     testEmbeddingIdentity(QStringLiteral("fixture-model"),
                                           QStringLiteral("v2"), 2),
                     0, &error)
                 .size(),
             2);
    // A vector whose dimension differs from the resolved identity is refused.
    QVERIFY(!store.storeVectors(
        doc, identity, {{lexical.id, lexical.chunkHash, {}, {0, 1, 0}}}, cancel,
        &error));
    QCOMPARE(store.loadVectors(doc, identity, &error).size(), 2);
    QVERIFY(store.storeVectors(doc, identity,
                               {{lexical.id, lexical.chunkHash, {}, {0, 1}},
                                {semantic.id, semantic.chunkHash, {}, {1, 0}}},
                               cancel, &error));
    HybridRetriever retriever(path);
    auto found = retriever.retrieve(doc, QStringLiteral("semantic"), 5,
                                    &provider, cancel, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(found.size(), 2);
    QVERIFY(found.first().vectorScore > 0);
    QCOMPARE(found.first().documentHash, doc.contentHash);
    QCOMPARE(found.first().locations.first().pageIndex, 1);
    // Recall@5 = 1, reciprocal rank = 1 for this fixed fixture.
    QCOMPARE(found.first().chunkId, semantic.id);
    auto fallback = retriever.retrieve(doc, QStringLiteral("keyword"), 5,
                                       nullptr, cancel, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(fallback.first().chunkId, lexical.id);

    FailingEmbedding failing;
    auto degraded = retriever.retrieve(doc, QStringLiteral("keyword"), 5,
                                       &failing, cancel, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(degraded.first().chunkId, lexical.id);
    QElapsedTimer timer;
    timer.start();
    int hits = 0;
    double reciprocalRank = 0;
    double discountedGain = 0;
    for (const auto& fixture : QVector<QPair<QString, QString>>{
             {QStringLiteral("semantic"), semantic.id},
             {QStringLiteral("keyword"), lexical.id}}) {
        const auto candidates = retriever.retrieve(doc, fixture.first, 5,
                                                   &provider, cancel, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        for (int rank = 0; rank < qMin(5, int(candidates.size())); ++rank) {
            if (candidates[rank].chunkId == fixture.second) {
                ++hits;
                reciprocalRank += 1.0 / (rank + 1);
                discountedGain += 1.0 / std::log2(rank + 2.0);
                break;
            }
        }
    }
    QCOMPARE(hits, 2);                    // Recall@5 = 1.
    QCOMPARE(reciprocalRank / 2.0, 1.0);  // MRR = 1.
    QCOMPARE(discountedGain / 2.0, 1.0);  // Binary nDCG@5 = 1.
    qInfo() << "Hybrid fixture latency (2 queries, ms):" << timer.elapsed();
    DocumentKey next = doc;
    next.contentHash = QStringLiteral("hash2");
    QVERIFY(store.replaceDocument(
        next, {chunk(next, QStringLiteral("new"), QStringLiteral("fresh"), 0)},
        &error));
    QCOMPARE(store.loadVectors(doc, identity, &error).size(), 0);
}

void TestRagP2::testExpansionJoinsCrossPagePremise() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(dir.filePath(QStringLiteral("expand.sqlite")), &error),
             qPrintable(error));
    DocumentKey doc;
    doc.canonicalPath = QStringLiteral("source.pdf");
    doc.contentHash = QStringLiteral("expand-hash");
    doc.pageCount = 2;
    const QString premise =
        QStringLiteral("The following procedure applies only after approval.");
    const QString step =
        QStringLiteral("Submission portal: upload the form and press Send.");
    QVERIFY2(store.replaceDocument(
                 doc,
                 {rangedChunk(doc, QStringLiteral("premise"), premise, 0, 0),
                  rangedChunk(doc, QStringLiteral("step"), step, 1, 0)},
                 &error),
             qPrintable(error));

    auto anchors = store.evidenceByIds(doc, {QStringLiteral("step")}, &error);
    QCOMPARE(anchors.size(), 1);
    RagEvidence anchor = anchors.first();
    anchor.rank = 0;
    const auto expanded =
        EvidenceExpander::expand({anchor}, store, doc, {}, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(expanded.size(), 1);
    const RagEvidence& merged = expanded.first();
    // The citation keeps the retrieved chunk id while the range covers both
    // pages, so the page highlight and the premise stay together.
    QCOMPARE(merged.chunkId, QStringLiteral("step"));
    QCOMPARE(merged.pageStart, 0);
    QCOMPARE(merged.pageEnd, 1);
    QVERIFY(merged.text.contains(premise));
    QVERIFY(merged.text.contains(step));
    QCOMPARE(merged.locations.size(), 2);
}

void TestRagP2::testExpansionTrimsSamePageOverlap() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(dir.filePath(QStringLiteral("overlap.sqlite")), &error),
             qPrintable(error));
    DocumentKey doc;
    doc.canonicalPath = QStringLiteral("overlap.pdf");
    doc.contentHash = QStringLiteral("overlap-hash");
    doc.pageCount = 1;
    const QString first = QStringLiteral("a").repeated(100);
    const QString secondText =
        QStringLiteral("a").repeated(20) + QStringLiteral("b").repeated(80);
    QVERIFY2(
        store.replaceDocument(
            doc,
            {rangedChunk(doc, QStringLiteral("first"), first, 0, 0),
             rangedChunk(doc, QStringLiteral("second"), secondText, 0, 80)},
            &error),
        qPrintable(error));

    auto anchors = store.evidenceByIds(doc, {QStringLiteral("second")}, &error);
    QCOMPARE(anchors.size(), 1);
    RagEvidence anchor = anchors.first();
    anchor.rank = 0;
    const auto expanded =
        EvidenceExpander::expand({anchor}, store, doc, {}, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(expanded.size(), 1);
    const RagEvidence& merged = expanded.first();
    // 20 characters of chunk overlap are sent once, not duplicated.
    QCOMPARE(merged.text, first + QLatin1Char('\n') + secondText.mid(20));
    QCOMPARE(merged.locations.size(), 1);
    QCOMPARE(merged.locations.first().charStart, 0);
    QCOMPARE(merged.locations.first().charLength, 180);
}

void TestRagP2::testExpansionRespectsCharacterLimit() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(dir.filePath(QStringLiteral("limit.sqlite")), &error),
             qPrintable(error));
    DocumentKey doc;
    doc.canonicalPath = QStringLiteral("limit.pdf");
    doc.contentHash = QStringLiteral("limit-hash");
    doc.pageCount = 2;
    const QString step = QStringLiteral("Only after approval.");
    QVERIFY2(store.replaceDocument(
                 doc,
                 {rangedChunk(doc, QStringLiteral("premise"),
                              QStringLiteral("Long unrelated premise."), 0, 0),
                  rangedChunk(doc, QStringLiteral("step"), step, 1, 0)},
                 &error),
             qPrintable(error));
    auto anchors = store.evidenceByIds(doc, {QStringLiteral("step")}, &error);
    QCOMPARE(anchors.size(), 1);
    RagEvidence anchor = anchors.first();
    anchor.rank = 0;
    EvidenceExpansion tight;
    tight.maxCharacters = int(step.size());
    const auto expanded =
        EvidenceExpander::expand({anchor}, store, doc, tight, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(expanded.size(), 1);
    QCOMPARE(expanded.first().text, step);
}

void TestRagP2::citationDiagnosticsSummarize() {
    RagConversationTurn cited;
    cited.state = RagTurnState::Ready;
    cited.answerText = QStringLiteral("Answer with a source.");
    cited.totalCitationMarkers = 3;
    cited.unknownCitationMarkers = 1;
    cited.citations.append(RagCitation{});

    RagConversationTurn uncited;
    uncited.state = RagTurnState::Ready;
    uncited.answerText = QStringLiteral("Answer without a source.");

    RagConversationTurn failed;
    failed.state = RagTurnState::Failed;
    failed.answerText = QStringLiteral("partial");
    failed.totalCitationMarkers = 4;
    failed.unknownCitationMarkers = 4;

    RagConversationTurn empty;
    empty.state = RagTurnState::Ready;

    const auto summary =
        CitationDiagnostics::summarize({cited, uncited, failed, empty});
    QCOMPARE(summary.answeredTurns, 2);
    QCOMPARE(summary.citedTurns, 1);
    QCOMPARE(summary.totalCitationMarkers, 3);
    QCOMPARE(summary.unknownCitationMarkers, 1);
    QVERIFY(summary.unknownCitationIdRate.has_value());
    QCOMPARE(*summary.unknownCitationIdRate, 1.0 / 3.0);
    QVERIFY(summary.citationAttachmentRate.has_value());
    QCOMPARE(*summary.citationAttachmentRate, 0.5);

    RagConversationTurn clamped;
    clamped.state = RagTurnState::Ready;
    clamped.answerText = QStringLiteral("Answer.");
    clamped.totalCitationMarkers = 2;
    clamped.unknownCitationMarkers = 5;
    const auto clampedSummary = CitationDiagnostics::summarize({clamped});
    QCOMPARE(clampedSummary.unknownCitationMarkers, 2);
    QCOMPARE(*clampedSummary.unknownCitationIdRate, 1.0);

    const auto noMarkers = CitationDiagnostics::summarize({uncited});
    QVERIFY(!noMarkers.unknownCitationIdRate.has_value());
    const auto json = CitationDiagnostics::toJson(noMarkers);
    QVERIFY(json.value(QStringLiteral("unknown_citation_id_rate")).isNull());
    QCOMPARE(json.value(QStringLiteral("citation_attachment_rate")).toDouble(),
             0.0);
}

void TestRagP2::citationDiagnosticsExcludeExplicitRefusals() {
    QVector<RagConversationTurn> refusals;
    for (const QString& answer :
         {QStringLiteral(
              "I cannot answer this question based on the provided document."),
          QStringLiteral("  SORRY,   I cannot answer this question.  "),
          QStringLiteral("I can’t answer this question!"),
          QStringLiteral(
              "The provided evidence is insufficient to answer this question."),
          QStringLiteral("抱歉，提供的证据不足以回答这个问题。"),
          QStringLiteral("文档中没有足够的信息回答这个问题。"),
          QStringLiteral("我无法根据提供的文档回答这个问题。")}) {
        RagConversationTurn refusal;
        refusal.state = RagTurnState::Ready;
        refusal.answerText = answer;
        // Removed unknown markers must still contribute even on a refusal.
        refusal.totalCitationMarkers = 2;
        refusal.unknownCitationMarkers = 2;
        refusals.append(refusal);
    }
    const auto onlyRefusals = CitationDiagnostics::summarize(refusals);
    QCOMPARE(onlyRefusals.answeredTurns, 0);
    QCOMPARE(onlyRefusals.refusedTurns, refusals.size());
    QCOMPARE(onlyRefusals.citedTurns, 0);
    QVERIFY(!onlyRefusals.citationAttachmentRate.has_value());
    QCOMPARE(*onlyRefusals.unknownCitationIdRate, 1.0);
    const auto refusedJson = CitationDiagnostics::toJson(onlyRefusals);
    QVERIFY(refusedJson.value("citation_attachment_rate").isNull());
    QCOMPARE(refusedJson.value("refused_turns").toInt(), refusals.size());

    RagConversationTurn cited;
    cited.state = RagTurnState::Ready;
    cited.answerText = QStringLiteral("The deadline is Friday.");
    cited.citations.append(RagCitation{});
    cited.totalCitationMarkers = 3;
    cited.unknownCitationMarkers = 1;
    auto mixed = refusals;
    mixed.append(cited);
    const auto summary = CitationDiagnostics::summarize(mixed);
    QCOMPARE(summary.answeredTurns, 1);
    QCOMPARE(summary.citedTurns, 1);
    QCOMPARE(*summary.citationAttachmentRate, 1.0);
    QCOMPARE(summary.totalCitationMarkers, 3 + 2 * refusals.size());
    QCOMPARE(summary.unknownCitationMarkers, 1 + 2 * refusals.size());
    QCOMPARE(
        *summary.unknownCitationIdRate,
        double(summary.unknownCitationMarkers) / summary.totalCitationMarkers);
}

void TestRagP2::citationDiagnosticsAvoidRefusalSubstrings() {
    QVector<RagConversationTurn> turns;
    for (const QString& answer :
         {QStringLiteral("The phrase 'I cannot answer this question' is an "
                         "example refusal."),
          QStringLiteral("I cannot answer this question. However, the deadline "
                         "is Friday."),
          QStringLiteral("There is insufficient evidence of contamination; the "
                         "samples passed."),
          QStringLiteral("\"I cannot answer this question.\""),
          QStringLiteral("文档中的‘无法回答’指的是问卷漏答。"),
          QStringLiteral("提供的证据不足以回答这个问题。但截止日期是周五。"),
          QStringLiteral("证据不足的原因是采样偏差。"),
          // Unknown paraphrases stay eligible rather than being guessed.
          QStringLiteral(
              "I cannot answer this question without additional context.")}) {
        RagConversationTurn turn;
        turn.state = RagTurnState::Ready;
        turn.answerText = answer;
        turns.append(turn);
    }
    const auto summary = CitationDiagnostics::summarize(turns);
    QCOMPARE(summary.answeredTurns, turns.size());
    QCOMPARE(summary.refusedTurns, 0);
    QCOMPARE(*summary.citationAttachmentRate, 0.0);
}

void TestRagP2::citationDiagnosticsRetainUnknownOnlyMarkers() {
    RagConversationTurn markerOnly;
    markerOnly.state = RagTurnState::Ready;
    // Citation validation removed every marker, leaving no answer text.
    markerOnly.totalCitationMarkers = 2;
    markerOnly.unknownCitationMarkers = 2;
    RagConversationTurn invalidCounts;
    invalidCounts.state = RagTurnState::Ready;
    invalidCounts.totalCitationMarkers = -5;
    invalidCounts.unknownCitationMarkers = 3;
    auto summary = CitationDiagnostics::summarize({markerOnly, invalidCounts});
    QCOMPARE(summary.answeredTurns, 0);
    QCOMPARE(summary.refusedTurns, 0);
    QCOMPARE(summary.totalCitationMarkers, 2);
    QCOMPARE(summary.unknownCitationMarkers, 2);
    QCOMPARE(*summary.unknownCitationIdRate, 1.0);
    QVERIFY(!summary.citationAttachmentRate.has_value());

    markerOnly.state = RagTurnState::Cancelled;
    summary = CitationDiagnostics::summarize({markerOnly});
    QCOMPARE(summary.totalCitationMarkers, 0);
    QVERIFY(!summary.unknownCitationIdRate.has_value());
}

void TestRagP2::testExpansionFinalMergeRespectsCharacterLimit() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    RagIndexStore store;
    QString error;
    QVERIFY2(store.open(dir.filePath(QStringLiteral("chain.sqlite")), &error),
             qPrintable(error));
    DocumentKey doc;
    doc.canonicalPath = QStringLiteral("chain.pdf");
    doc.contentHash = QStringLiteral("chain-hash");
    doc.pageCount = 3;
    const QString first = QStringLiteral("a").repeated(100);
    const QString second = QStringLiteral("b").repeated(100);
    const QString third = QStringLiteral("c").repeated(100);
    QVERIFY2(store.replaceDocument(
                 doc,
                 {rangedChunk(doc, QStringLiteral("p0"), first, 0, 0),
                  rangedChunk(doc, QStringLiteral("p1"), second, 1, 0),
                  rangedChunk(doc, QStringLiteral("p2"), third, 2, 0)},
                 &error),
             qPrintable(error));
    auto firstAnchor = store.evidenceByIds(doc, {QStringLiteral("p0")}, &error);
    auto lastAnchor = store.evidenceByIds(doc, {QStringLiteral("p2")}, &error);
    QCOMPARE(firstAnchor.size(), 1);
    QCOMPARE(lastAnchor.size(), 1);
    firstAnchor.first().rank = 0;
    lastAnchor.first().rank = 1;
    EvidenceExpansion options;
    options.maxCharacters = 250;
    const auto expanded = EvidenceExpander::expand(
        {firstAnchor.first(), lastAnchor.first()}, store, doc, options, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(expanded.size(), 2);
    for (const auto& item : expanded) {
        QVERIFY(item.text.size() <= options.maxCharacters);
    }
}

QTEST_MAIN(TestRagP2)
#include "test_rag_p2.moc"
