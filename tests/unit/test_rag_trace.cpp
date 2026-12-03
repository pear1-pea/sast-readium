#include <QJsonArray>
#include <QJsonObject>
#include <QtTest>

#include "rag/chat/ContextAssembler.h"
#include "rag/eval/RunTrace.h"

using namespace Rag;
using namespace Rag::Eval;

namespace {

RagEvidence makeEvidence(const QString& id, const QString& documentHash,
                         int page, int start, int length, const QString& text) {
    RagEvidence item;
    item.chunkId = id;
    item.documentHash = documentHash;
    item.pageStart = page;
    item.pageEnd = page;
    item.text = text;
    ChunkPageLocation location;
    location.pageIndex = page;
    location.charStart = start;
    location.charLength = length;
    item.locations.append(location);
    return item;
}

PdfPageText makePage(int index, const QString& text) {
    PdfPageText page;
    page.pageIndex = index;
    page.plainText = text;
    return page;
}

GoldAnchor wholePageAnchor(const PdfPageText& page) {
    return GoldAnchor{page.pageIndex,
                      0,
                      int(page.plainText.size()),
                      pageTextHash(page),
                      page.plainText,
                      QString{},
                      QString{},
                      QStringLiteral("valid")};
}

Coverage computeCoverage(const QVector<PdfPageText>& pages,
                         const QVector<GoldAnchor>& anchors,
                         const QVector<RagEvidence>& evidence,
                         const QString& documentHash) {
    auto coverage = validateAnchors(pages, anchors);
    coverage.spanCoverage =
        spanCoverage(pages, coverage, evidenceRanges(evidence, documentHash));
    return coverage;
}

}  // namespace

class TestRagTrace : public QObject {
    Q_OBJECT
private slots:
    void auditSeparatesValidAndUnknownMarkers();
    void auditAcceptsSingleBracketForm();
    void traceJsonMatchesFrozenContract();
    void coverageUsesUtf16Offsets();
    void coverageSkipsWhitespace();
    void invalidPageHashExcludesAnchor();
    void invalidAnchorReasons();
    void partialAnchorsReportPartialStatus();
};

void TestRagTrace::auditSeparatesValidAndUnknownMarkers() {
    const auto known = makeEvidence("chunk_a", "doc", 0, 0, 4, "text");
    const auto otherDocument =
        makeEvidence("chunk_b", "other", 0, 0, 4, "text");
    const auto audit = auditCitations(
        "答案 [[cite:chunk_a]] [[cite:missing]] "
        "[[cite:chunk_b]]",
        {known, otherDocument}, "doc");
    QCOMPARE(audit.totalParsedMarkers, 3);
    QCOMPARE(audit.validMarkers, 1);
    QCOMPARE(audit.unknownIdMarkers, 2);
    QCOMPARE(audit.marks.size(), 3);
    QCOMPARE(audit.marks.first().rawMarker, QStringLiteral("[[cite:chunk_a]]"));
    QCOMPARE(audit.marks.first().chunkId, QStringLiteral("chunk_a"));
    QVERIFY(audit.marks.first().valid);
    QVERIFY(!audit.marks.at(1).valid);
}

void TestRagTrace::auditAcceptsSingleBracketForm() {
    const auto known = makeEvidence("chunk_a", "doc", 0, 0, 4, "text");
    const auto audit = auditCitations("见 [cite:chunk_a]。", {known}, "doc");
    QCOMPARE(audit.totalParsedMarkers, 1);
    QCOMPARE(audit.validMarkers, 1);
    QCOMPARE(audit.marks.first().rawMarker, QStringLiteral("[cite:chunk_a]"));
}

void TestRagTrace::traceJsonMatchesFrozenContract() {
    RunTrace trace;
    trace.caseId = QStringLiteral("case_1");
    trace.runId = QStringLiteral("run_1");
    trace.documentHash = QStringLiteral("doc");
    trace.sentEvidence.append(
        makeSentEvidence(makeEvidence("chunk_a", "doc", 2, 10, 6, "原文片段")));
    trace.generation.rawOutput = QStringLiteral("答案 [[cite:chunk_a]]");
    trace.generation.estimatedInputTokens = 1234;
    trace.citationAudit = auditCitations(
        trace.generation.rawOutput,
        {makeEvidence("chunk_a", "doc", 2, 10, 6, "原文片段")}, "doc");

    const auto json = trace.toJson();
    QCOMPARE(json.value("schema_id").toString(),
             QStringLiteral("run_trace/v1"));
    QCOMPARE(json.value("citation_syntax_contract").toString(),
             citationSyntaxPattern());
    QVERIFY(json.value("citation_syntax_contract")
                .toString()
                .contains(QStringLiteral("cite:")));

    const auto sampling =
        json.value("reproducibility").toObject().value("sampling").toObject();
    QCOMPARE(sampling.value("temperature").toString(),
             QStringLiteral("unspecified"));
    QCOMPARE(sampling.value("seed").toString(), QStringLiteral("unspecified"));

    const auto sent = json.value("sent_evidence").toArray().first().toObject();
    QCOMPARE(sent.value("chunk_id").toString(), QStringLiteral("chunk_a"));
    QVERIFY(sent.value("text_sent_to_model")
                .toString()
                .contains(QStringLiteral("[chunk_id=chunk_a]")));
    QVERIFY(sent.value("text_sent_to_model")
                .toString()
                .contains(QStringLiteral("[page=3]")));

    const auto checks = json.value("deterministic_checks").toObject();
    QVERIFY(checks.value("span_coverage").isNull());
    QCOMPARE(checks.value("gold_anchor_status").toString(),
             QStringLiteral("absent"));

    const auto audit = json.value("citation_audit").toObject();
    QCOMPARE(audit.value("total_parsed_markers").toInt(), 1);
    QCOMPARE(audit.value("valid_markers").toInt(), 1);
}

void TestRagTrace::coverageUsesUtf16Offsets() {
    const QString text = QStringLiteral("报销需要发票🌍");
    const auto page = makePage(0, text);
    auto anchor = wholePageAnchor(page);
    const auto evidence =
        makeEvidence("chunk_a", "doc", 0, 0, text.size(), text);

    const auto coverage =
        computeCoverage({page}, {anchor}, {evidence}, QStringLiteral("doc"));
    QCOMPARE(coverage.validAnchors, 1);
    QCOMPARE(coverage.invalidAnchors, 0);
    QCOMPARE(coverage.anchorStatus, QStringLiteral("valid"));
    QVERIFY(coverage.spanCoverage.has_value());
    QCOMPARE(*coverage.spanCoverage, 1.0);

    // Only the first half is covered, so the anchor misses.
    const auto partial = makeEvidence("chunk_a", "doc", 0, 0, 3, text);
    const auto missed =
        computeCoverage({page}, {anchor}, {partial}, QStringLiteral("doc"));
    QVERIFY(missed.spanCoverage.has_value());
    QCOMPARE(*missed.spanCoverage, 0.0);
}

void TestRagTrace::coverageSkipsWhitespace() {
    const QString text = QStringLiteral("A B");
    const auto page = makePage(0, text);
    auto anchor = wholePageAnchor(page);

    auto evidence = makeEvidence("chunk_a", "doc", 0, 0, 1, text);
    evidence.locations.append(ChunkPageLocation{0, 2, 1, {}});
    const auto coverage =
        computeCoverage({page}, {anchor}, {evidence}, QStringLiteral("doc"));
    QVERIFY(coverage.spanCoverage.has_value());
    QCOMPARE(*coverage.spanCoverage, 1.0);
}

void TestRagTrace::invalidPageHashExcludesAnchor() {
    const QString text = QStringLiteral("原文");
    const auto page = makePage(0, text);
    auto anchor = wholePageAnchor(page);
    anchor.pageTextHash = QStringLiteral("sha256:stale");
    const auto coverage = computeCoverage(
        {page}, {anchor},
        {makeEvidence("chunk_a", "doc", 0, 0, text.size(), text)},
        QStringLiteral("doc"));
    QCOMPARE(coverage.validAnchors, 0);
    QCOMPARE(coverage.invalidAnchors, 1);
    QVERIFY(!coverage.spanCoverage.has_value());
    QCOMPARE(coverage.anchorStatus, QStringLiteral("invalid"));
}

void TestRagTrace::invalidAnchorReasons() {
    const auto page = makePage(0, QStringLiteral("A🌍 B"));
    const GoldAnchor correct{0,
                             1,
                             2,
                             pageTextHash(page),
                             QStringLiteral("🌍"),
                             QStringLiteral("A"),
                             QStringLiteral(" B"),
                             QStringLiteral("valid")};
    QCOMPARE(validateAnchors({page}, {correct}).validAnchors, 1);

    auto missingHash = correct;
    missingHash.pageTextHash.clear();
    auto wrongText = correct;
    wrongText.exactText = QStringLiteral("AB");
    auto missingSuffix = correct;
    missingSuffix.suffix.reset();
    auto wrongPrefix = correct;
    wrongPrefix.prefix = QStringLiteral("C");
    auto splitSurrogate = correct;
    splitSurrogate.charLength = 1;
    const auto coverage = validateAnchors(
        {page},
        {missingHash, wrongText, missingSuffix, wrongPrefix, splitSurrogate});
    QCOMPARE(coverage.anchorStatus, QStringLiteral("invalid"));
    QCOMPARE(coverage.invalidAnchors, 5);
    QCOMPARE(coverage.goldAnchors.at(0).reason,
             QStringLiteral("missing_page_text_hash"));
    QCOMPARE(coverage.goldAnchors.at(1).reason,
             QStringLiteral("exact_text_mismatch"));
    QCOMPARE(coverage.goldAnchors.at(2).reason,
             QStringLiteral("missing_context"));
    QCOMPARE(coverage.goldAnchors.at(3).reason,
             QStringLiteral("prefix_mismatch"));
    QCOMPARE(coverage.goldAnchors.at(4).reason,
             QStringLiteral("invalid_utf16_range"));
}

void TestRagTrace::partialAnchorsReportPartialStatus() {
    const QString text = QStringLiteral("原文");
    const auto page = makePage(0, text);
    const auto valid = wholePageAnchor(page);
    auto outOfRange = valid;
    outOfRange.pageIndex = 4;

    const auto coverage = computeCoverage(
        {page}, {valid, outOfRange},
        {makeEvidence("chunk_a", "doc", 0, 0, text.size(), text)},
        QStringLiteral("doc"));
    QCOMPARE(coverage.validAnchors, 1);
    QCOMPARE(coverage.invalidAnchors, 1);
    QCOMPARE(coverage.anchorStatus, QStringLiteral("partial"));
    QVERIFY(coverage.spanCoverage.has_value());
    QCOMPARE(*coverage.spanCoverage, 1.0);
}

QTEST_MAIN(TestRagTrace)
#include "test_rag_trace.moc"
