#include <QJsonArray>
#include <QJsonDocument>
#include <QtTest/QtTest>

#include <limits>

#include "rag/retrieve/HybridRetriever.h"
#include "rag/retrieve/QueryRewrite.h"
#include "rag/retrieve/RetrievalGating.h"

using namespace Rag;

namespace {

RetrievalSignals evidence(double coverage = 0.5, double cosine = 0.5) {
    RetrievalSignals result;
    result.lexicalCandidateCount = 3;
    result.vectorCandidateCount = 4;
    result.lexicalTermCoverage = coverage;
    result.top1VectorScore = cosine;
    return result;
}

GatingBucketRule calibratedRule() {
    auto rule = RetrievalGating::defaultBucket("en", "test", "1");
    rule.lexicalRule = {true, true, 0.3, 0.8};
    rule.vectorRule = {true, true, 0.4, 0.9};
    rule.combinedCalibrated = true;
    rule.combinedAllowHardIntercept = true;
    rule.validationPassed = true;
    rule.calibrationDataset = "calibration-v1";
    rule.validationDataset = "validation-v1";
    return rule;
}

QJsonObject fourBucketReport() {
    QJsonArray buckets;
    for (const auto& language : {QStringLiteral("en"), QStringLiteral("zh")}) {
        for (bool hybrid : {false, true}) {
            auto rule = calibratedRule();
            rule.bucketKey =
                hybrid ? RetrievalGating::bucketKey(language, "test", "1")
                       : RetrievalGating::bucketKey(language, {}, {});
            const double low =
                (language == "en" ? 0.2 : 0.4) + (hybrid ? 0.4 : 0.0);
            rule.lexicalRule = {true, !hybrid, low, {}};
            rule.vectorRule =
                hybrid ? GatingChannelRule{true,
                                           false,
                                           language == "en" ? 0.5 : 0.7,
                                           {}}
                       : GatingChannelRule{};
            rule.combinedCalibrated = hybrid;
            rule.combinedAllowHardIntercept = hybrid;
            buckets.append(
                QJsonObject{{"language", language},
                            {"retrieval", hybrid ? "hybrid" : "lexical"},
                            {"bucket_key", rule.bucketKey},
                            {"rule", RetrievalGating::rulesToJson(rule)}});
        }
    }
    return {{"schema_version", 3}, {"buckets", buckets}};
}

}  // namespace

class TestRagGating : public QObject {
    Q_OBJECT
private slots:
    void invalidRulesAreUnassessed();
    void noEvidenceIsDeterministic();
    void lexicalBoundaryAndFallback();
    void combinedTruthTable();
    void missingSignalsDoNotInventConfidence();
    void hardInterceptionRequiresValidation();
    void coverageUsesPhrasesAndWordBoundaries();
    void deadlineCancelsRetrieval();
    void rawSignalsAndLexicalReuse();
    void coverageUsesTopRankedHit();
    void rewriteDedupDependsOnRetrievalMode();
    void calibrationUsesDisjointHoldout();
    void overlappingDocumentsDisableCalibration();
    void inseparableScoresStayAdvisory();
    void jsonRoundTripRejectsInvalidRule();
    void reportLoadsFourBuckets();
    void reportRejectsInvalidBuckets();
    void missingBucketsStayUncalibrated();
    void selectionDoesNotCrossModels();
    void standaloneRuleSelection();
    void lexicalVersionsAreNormalized();
    void undersizedValidationStaysAdvisory();
};

void TestRagGating::invalidRulesAreUnassessed() {
    auto rule = calibratedRule();
    for (double value : {std::numeric_limits<double>::quiet_NaN(),
                         std::numeric_limits<double>::infinity(), -0.1, 1.1}) {
        rule.lexicalRule.lowThreshold = value;
        QVERIFY(!rule.lexicalRule.isValid());
        QCOMPARE(RetrievalGating::assess(evidence(), rule).level,
                 EvidenceConfidence::Unassessed);
    }
    rule.lexicalRule = {true, true, 0.5, 0.5};
    QVERIFY(!rule.lexicalRule.isValid());
    rule.vectorRule = {true, true, -0.1, 0.9};
    QVERIFY(rule.vectorRule.isValid(-1, 1));
}

void TestRagGating::noEvidenceIsDeterministic() {
    const auto assessment = RetrievalGating::assess({}, {});
    QCOMPARE(assessment.level, EvidenceConfidence::Low);
    QCOMPARE(assessment.reasonCode, QStringLiteral("no_evidence"));
    QVERIFY(assessment.hardInterceptionAllowed);
}

void TestRagGating::lexicalBoundaryAndFallback() {
    const auto rule = calibratedRule();
    QCOMPARE(RetrievalGating::assess(evidence(0.29), rule).level,
             EvidenceConfidence::Low);
    QCOMPARE(RetrievalGating::assess(evidence(0.3), rule).level,
             EvidenceConfidence::Medium);
    QCOMPARE(RetrievalGating::assess(evidence(0.8), rule).level,
             EvidenceConfidence::High);
    auto unavailable = evidence(0.29);
    unavailable.vectorConfigured = true;
    unavailable.vectorAvailable = false;
    QVERIFY(RetrievalGating::assess(unavailable, rule).hardInterceptionAllowed);
}

void TestRagGating::combinedTruthTable() {
    const auto rule = calibratedRule();
    auto values = evidence(0.2, 0.3);
    values.vectorAvailable = true;
    QCOMPARE(RetrievalGating::assess(values, rule).level,
             EvidenceConfidence::Low);
    values.top1VectorScore = 0.4;
    QCOMPARE(RetrievalGating::assess(values, rule).level,
             EvidenceConfidence::Medium);
    values.top1VectorScore = 0.9;
    QCOMPARE(RetrievalGating::assess(values, rule).level,
             EvidenceConfidence::High);
    values.lexicalTermCoverage = 0.8;
    values.top1VectorScore = 0.3;
    QCOMPARE(RetrievalGating::assess(values, rule).level,
             EvidenceConfidence::High);
}

void TestRagGating::missingSignalsDoNotInventConfidence() {
    auto values = evidence();
    values.lexicalTermCoverage.reset();
    QCOMPARE(RetrievalGating::assess(values, calibratedRule()).level,
             EvidenceConfidence::Unassessed);
    values.lexicalTermCoverage = 0.9;
    values.vectorAvailable = true;
    values.top1VectorScore.reset();
    QCOMPARE(RetrievalGating::assess(values, calibratedRule()).level,
             EvidenceConfidence::Unassessed);
}

void TestRagGating::hardInterceptionRequiresValidation() {
    auto rule = calibratedRule();
    rule.validationPassed = false;
    const auto result = RetrievalGating::assess(evidence(0.2), rule);
    QCOMPARE(result.level, EvidenceConfidence::Low);
    QVERIFY(!result.hardInterceptionAllowed);
}

void TestRagGating::coverageUsesPhrasesAndWordBoundaries() {
    QCOMPARE(
        HybridRetriever::lexicalCoverage("alpha beta", "alpha beta").value(),
        1.0);
    QCOMPARE(
        HybridRetriever::lexicalCoverage("alphabet beta", "alpha beta").value(),
        0.5);
    QCOMPARE(HybridRetriever::lexicalCoverage(
                 QStringLiteral("这个问题需要审核"), QStringLiteral("问题"))
                 .value(),
             1.0);
    QCOMPARE(HybridRetriever::lexicalCoverage(QStringLiteral("问候与题目"),
                                              QStringLiteral("问题"))
                 .value(),
             0.0);
    QVERIFY(!HybridRetriever::lexicalCoverage("anything", "?!").has_value());
}

void TestRagGating::deadlineCancelsRetrieval() {
    RagIndexStore store;
    QString error;
    QVERIFY(store.open({}, &error));
    RagCancellationToken cancel;
    cancel.deadline = QDeadlineTimer(0);
    QVERIFY(cancel.isCancelled());
    HybridRetriever retriever({});
    RetrievalSignals values;
    QVERIFY(
        retriever
            .retrieve(store, {}, "alpha", 10, nullptr, cancel, &error, &values)
            .isEmpty());
    QCOMPARE(values.lexicalCandidateCount, 0);
}

void TestRagGating::rawSignalsAndLexicalReuse() {
    RagIndexStore store;
    QString error;
    QVERIFY(store.open({}, &error));
    DocumentKey document;
    document.contentHash = "gating-fixture";
    document.canonicalPath = "gating-fixture.pdf";
    document.pageCount = 1;
    PdfChunk chunk;
    chunk.id = "gating-chunk";
    chunk.document = document;
    chunk.pageStart = chunk.pageEnd = 0;
    chunk.text = "alpha beta evidence";
    chunk.chunkHash = "gating-chunk-hash";
    chunk.charLength = chunk.text.size();
    QVERIFY2(store.replaceDocument(document, {chunk}, &error),
             qPrintable(error));
    HybridRetriever retriever({});
    RetrievalSignals values;
    QVector<RagEvidence> lexical;
    const auto result =
        retriever.retrieve(store, document, "alpha beta", 1, nullptr, {},
                           &error, &values, nullptr, &lexical);
    QCOMPARE(result.size(), 1);
    QCOMPARE(values.lexicalCandidateCount, 1);
    QVERIFY(values.top1RawBm25.has_value());
    QVERIFY(*values.top1RawBm25 < 0);
    QCOMPARE(values.lexicalTermCoverage.value(), 1.0);
    QVERIFY(!values.vectorAvailable);
    const auto reused =
        retriever.retrieve(store, document, "beta alpha", 1, nullptr, {},
                           &error, &values, &lexical);
    QCOMPARE(reused.first().chunkId, result.first().chunkId);
    QVERIFY(retriever
                .retrieve(store, document, "unrelated", 1, nullptr, {}, &error,
                          &values)
                .isEmpty());
    QCOMPARE(values.lexicalTermCoverage.value(), 0.0);
}

void TestRagGating::coverageUsesTopRankedHit() {
    RagIndexStore store;
    QString error;
    QVERIFY(store.open({}, &error));
    DocumentKey document;
    document.contentHash = "coverage-document";
    document.canonicalPath = "coverage.pdf";
    document.pageCount = 1;
    QVector<RagEvidence> lexical(2);
    lexical[0].chunkId = "top";
    lexical[0].documentHash = document.contentHash;
    lexical[0].pageStart = lexical[0].pageEnd = 0;
    lexical[0].text = "alpha evidence";
    lexical[1].chunkId = "deep";
    lexical[1].documentHash = document.contentHash;
    lexical[1].pageStart = lexical[1].pageEnd = 0;
    lexical[1].text = "alpha beta boilerplate";
    HybridRetriever retriever({});
    RetrievalSignals values;
    const auto result =
        retriever.retrieve(store, document, "alpha beta", 2, nullptr, {},
                           &error, &values, &lexical);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(result.size(), 2);
    // The top-ranked hit covers half the query; a deeper boilerplate chunk
    // covers all of it, but must not raise the gating signal.
    QCOMPARE(values.lexicalTermCoverage.value(), 0.5);
}

void TestRagGating::rewriteDedupDependsOnRetrievalMode() {
    QVERIFY(QueryRewrite::equivalent("alpha beta", "beta alpha", false));
    QVERIFY(!QueryRewrite::equivalent("alpha beta", "beta alpha", true));
    QVERIFY(QueryRewrite::equivalent("  Alpha beta  ", "alpha beta", true));
    QVERIFY(!QueryRewrite::equivalent("signup", QueryRewrite::rewrite("signup"),
                                      false));
    RagCancellationToken cancelled;
    cancelled.cancel();
    QVERIFY(QueryRewrite::rewriteWithModel("query", "test", QUrl(), cancelled)
                .isEmpty());
}

void TestRagGating::calibrationUsesDisjointHoldout() {
    QVector<GatingSample> calibration;
    QVector<GatingSample> validation;
    for (int i = 0; i < 60; ++i) {
        const bool answerable = i % 2;
        auto values = evidence(answerable ? 0.9 : 0.1);
        calibration.append({QStringLiteral("train-%1").arg(i), answerable,
                            answerable, values});
        validation.append({QStringLiteral("heldout-%1").arg(i), answerable,
                           answerable, values});
    }
    const auto result = RetrievalGating::calibrate(
        calibration, validation, calibratedRule(), "train", "heldout");
    QVERIFY(result.disjointDocuments);
    QVERIFY(result.calibration.passed);
    QVERIFY(result.validation.passed);
    QVERIFY(result.rule.lexicalRule.allowHardIntercept);
    QVERIFY(result.rule.validationPassed);
}

void TestRagGating::overlappingDocumentsDisableCalibration() {
    GatingSample sample{"shared", true, true, evidence(0.9)};
    const auto result = RetrievalGating::calibrate({sample}, {sample},
                                                   calibratedRule(), "a", "b");
    QVERIFY(!result.disjointDocuments);
    QVERIFY(!result.rule.validationPassed);
}

void TestRagGating::inseparableScoresStayAdvisory() {
    QVector<GatingSample> train{{"a", true, true, evidence(0.5)},
                                {"b", false, false, evidence(0.5)}};
    QVector<GatingSample> heldout{{"c", true, true, evidence(0.5)},
                                  {"d", false, false, evidence(0.5)}};
    const auto result = RetrievalGating::calibrate(
        train, heldout, calibratedRule(), "train", "heldout");
    QVERIFY(!result.rule.validationPassed);
    QVERIFY(!result.rule.lexicalRule.allowHardIntercept);
}

void TestRagGating::jsonRoundTripRejectsInvalidRule() {
    auto object = RetrievalGating::rulesToJson(calibratedRule());
    QString error;
    auto rule = RetrievalGating::rulesFromJson(object, &error);
    QVERIFY(error.isEmpty());
    QVERIFY(rule.validationPassed);
    auto lexical = object.value("lexicalRule").toObject();
    lexical.insert("lowThreshold", -1);
    object.insert("lexicalRule", lexical);
    rule = RetrievalGating::rulesFromJson(object, &error);
    QVERIFY(!error.isEmpty());
    QVERIFY(!rule.validationPassed);
    QCOMPARE(RetrievalGating::assess(evidence(), rule).level,
             EvidenceConfidence::Unassessed);
}

void TestRagGating::reportLoadsFourBuckets() {
    QString error;
    const auto rules =
        RetrievalGating::ruleSetFromJson(fourBucketReport(), &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(rules.size(), 4);
    for (const auto& language : {QStringLiteral("en"), QStringLiteral("zh")}) {
        for (bool vectors : {false, true}) {
            const auto rule = RetrievalGating::selectBucket(
                rules, language, "test", "1", vectors, &error);
            QVERIFY2(error.isEmpty(), qPrintable(error));
            QCOMPARE(rule.bucketKey,
                     vectors ? RetrievalGating::bucketKey(language, "test", "1")
                             : RetrievalGating::bucketKey(language, {}, {}));
            auto values = evidence(0.3, 0.6);
            values.vectorConfigured = true;
            values.vectorAvailable = vectors;
            const auto assessed = RetrievalGating::assess(values, rule);
            QCOMPARE(assessed.level, language == "en"
                                         ? EvidenceConfidence::Medium
                                         : EvidenceConfidence::Low);
            QVERIFY(assessed.hardInterceptionAllowed);
            QCOMPARE(assessed.vectorBand,
                     vectors ? (language == "en" ? ChannelBand::Intermediate
                                                 : ChannelBand::Weak)
                             : ChannelBand::Unassessed);
        }
    }
}

void TestRagGating::reportRejectsInvalidBuckets() {
    const auto valid = fourBucketReport();
    QVector<QJsonObject> invalid{
        QJsonObject{},
        {{"schema_version", 3}},
        {{"schema_version", 3}, {"buckets", QJsonArray{}}},
        {{"schema_version", 2}, {"buckets", valid.value("buckets")}},
        {{"schema_version", 3}, {"buckets", "not-an-array"}},
        {{"schema_version", 3}, {"buckets", QJsonArray{QJsonObject{}}}},
        {{"schema_version", 3}, {"buckets", QJsonArray{42}}}};
    auto entries = valid.value("buckets").toArray();
    entries.append(entries.first());
    invalid.append({{"schema_version", 3}, {"buckets", entries}});
    for (const QString& field :
         {QStringLiteral("bucketKey"), QStringLiteral("featureRuleVersion"),
          QStringLiteral("lexicalRule")}) {
        auto brokenRule = entries.first().toObject().value("rule").toObject();
        brokenRule.insert(field, field == "bucketKey"
                                     ? QJsonValue("malformed-key")
                                     : QJsonValue());
        auto brokenEntries = valid.value("buckets").toArray();
        brokenEntries[0] = QJsonObject{{"rule", brokenRule}};
        invalid.append({{"schema_version", 3}, {"buckets", brokenEntries}});
    }
    for (const auto& report : invalid) {
        QString error;
        QVERIFY(RetrievalGating::ruleSetFromJson(report, &error).isEmpty());
        QVERIFY(!error.isEmpty());
    }
}

void TestRagGating::missingBucketsStayUncalibrated() {
    QString error;
    const auto report = fourBucketReport();
    // A model-specific rule cannot supply lexical fallback after vector
    // failure.
    const auto hybrid = report.value("buckets")
                            .toArray()
                            .at(1)
                            .toObject()
                            .value("rule")
                            .toObject();
    const auto onlyHybrid = RetrievalGating::ruleSetFromJson(hybrid, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    auto selected = RetrievalGating::selectBucket(onlyHybrid, "en", "test", "1",
                                                  false, &error);
    QVERIFY(!error.isEmpty());
    QCOMPARE(selected.bucketKey, RetrievalGating::bucketKey("en", {}, {}));
    auto assessed = RetrievalGating::assess(evidence(0.1), selected);
    QCOMPARE(assessed.level, EvidenceConfidence::Unassessed);
    QVERIFY(!assessed.hardInterceptionAllowed);

    const auto rules = RetrievalGating::ruleSetFromJson(report, &error);
    for (bool vectors : {false, true}) {
        selected = RetrievalGating::selectBucket(rules, "fr", "test", "1",
                                                 vectors, &error);
        QVERIFY(!error.isEmpty());
        auto values = evidence(0.1);
        values.vectorAvailable = vectors;
        assessed = RetrievalGating::assess(values, selected);
        QCOMPARE(assessed.level, EvidenceConfidence::Unassessed);
        QVERIFY(!assessed.hardInterceptionAllowed);
    }
    selected =
        RetrievalGating::selectBucket({}, "en", "test", "1", false, &error);
    QVERIFY(!error.isEmpty());
    QVERIFY(!selected.validationPassed);
}

void TestRagGating::selectionDoesNotCrossModels() {
    QString error;
    auto rules = RetrievalGating::ruleSetFromJson(fourBucketReport(), &error);
    for (const auto& identity :
         QVector<QPair<QString, QString>>{{"other-model", "1"},
                                          {"test", "2"},
                                          {"test", ""},
                                          {"", "1"},
                                          {"lexical_only", ""}}) {
        const auto rule = RetrievalGating::selectBucket(
            rules, "en", identity.first, identity.second, true, &error);
        QVERIFY(!error.isEmpty());
        auto values = evidence(0.1, 0.1);
        values.vectorAvailable = true;
        const auto assessed = RetrievalGating::assess(values, rule);
        QCOMPARE(assessed.level, EvidenceConfidence::Unassessed);
        QVERIFY(!assessed.hardInterceptionAllowed);
    }
    // An explicit lexical-only rule is independent of the configured model.
    const auto lexical = RetrievalGating::selectBucket(
        rules, "en", "other-model", "2", false, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY(lexical.validationPassed);
    QVERIFY(!lexical.vectorRule.calibrated);

    rules.append(rules.at(1));
    const auto duplicate =
        RetrievalGating::selectBucket(rules, "en", "test", "1", true, &error);
    QVERIFY(!error.isEmpty());
    QVERIFY(!duplicate.validationPassed);
}

void TestRagGating::standaloneRuleSelection() {
    QString error;
    const auto rules = RetrievalGating::ruleSetFromJson(
        RetrievalGating::rulesToJson(calibratedRule()), &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(rules.size(), 1);
    const auto selected =
        RetrievalGating::selectBucket(rules, "en", "test", "1", true, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(selected.bucketKey, calibratedRule().bucketKey);
    QVERIFY(selected.validationPassed);

    auto unsafeLexical = calibratedRule();
    unsafeLexical.bucketKey = RetrievalGating::bucketKey("en", {}, {});
    const auto rejected = RetrievalGating::selectBucket(
        {unsafeLexical}, "en", "test", "1", false, &error);
    QVERIFY(!error.isEmpty());
    QVERIFY(!rejected.validationPassed);
}

void TestRagGating::lexicalVersionsAreNormalized() {
    QCOMPARE(RetrievalGating::defaultBucket("en", {}, "1").bucketKey,
             RetrievalGating::defaultBucket("en").bucketKey);
    const auto ruleJson = fourBucketReport()
                              .value("buckets")
                              .toArray()
                              .first()
                              .toObject()
                              .value("rule")
                              .toObject();
    auto legacy = ruleJson;
    legacy.insert(
        "bucketKey",
        QString::fromUtf8(QJsonDocument(QJsonArray{"en", "lexical_only", "1",
                                                   "coverage-cosine-v1"})
                              .toJson(QJsonDocument::Compact)));
    QString error;
    const auto parsed = RetrievalGating::rulesFromJson(legacy, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(parsed.bucketKey, RetrievalGating::bucketKey("en", {}, {}));
    const auto rules = RetrievalGating::ruleSetFromJson(legacy, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    const auto selected = RetrievalGating::selectBucket(
        rules, "en", "some-configured-model", "2", false, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY(selected.validationPassed);
    QVERIFY(selected.lexicalRule.allowHardIntercept);
    QCOMPARE(selected.bucketKey, parsed.bucketKey);

    // Legacy and current lexical keys identify the same bucket, so both in a
    // report are ambiguous even when their serialized versions differ.
    const QJsonObject duplicate{
        {"schema_version", 3},
        {"buckets", QJsonArray{QJsonObject{{"rule", ruleJson}},
                               QJsonObject{{"rule", legacy}}}}};
    QVERIFY(RetrievalGating::ruleSetFromJson(duplicate, &error).isEmpty());
    QVERIFY(!error.isEmpty());
}

void TestRagGating::undersizedValidationStaysAdvisory() {
    const auto samples = [](const QString& prefix, int positives, int negatives,
                            bool vectors) {
        QVector<GatingSample> result;
        for (int i = 0; i < positives + negatives; ++i) {
            const bool positive = i < positives;
            auto values = evidence(positive ? 0.9 : 0.1, positive ? 0.9 : 0.1);
            values.vectorAvailable = vectors;
            result.append(
                {prefix + QString::number(i), positive, positive, values});
        }
        return result;
    };
    for (bool vectors : {false, true}) {
        const auto train = samples("train-", 30, 30, vectors);
        for (const auto& counts : QVector<QPair<int, int>>{
                 {1, 1}, {29, 30}, {30, 29}, {29, 29}, {30, 30}}) {
            const auto heldout =
                samples("heldout-", counts.first, counts.second, vectors);
            const auto bucket =
                vectors ? RetrievalGating::defaultBucket("en", "test", "1")
                        : RetrievalGating::defaultBucket("en");
            const auto result = RetrievalGating::calibrate(
                train, heldout, bucket, "train", "heldout");
            QVERIFY(result.disjointDocuments);
            QVERIFY(result.calibration.passed);
            // Perfect measured rates alone must not certify a small holdout.
            QVERIFY(result.validation.passed);
            QCOMPARE(result.validation.positives, counts.first);
            QCOMPARE(result.validation.negatives, counts.second);
            QCOMPARE(result.validation.positiveRejectionRate, 0.0);
            QCOMPARE(result.validation.negativeInterceptionRate, 1.0);
            const bool enough = counts.first >= 30 && counts.second >= 30;
            QCOMPARE(result.rule.validationPassed, enough);
            QCOMPARE(result.rule.lexicalRule.allowHardIntercept,
                     !vectors && enough);
            QCOMPARE(result.rule.combinedAllowHardIntercept, vectors && enough);
            auto weak = evidence(0.1, 0.1);
            weak.vectorAvailable = vectors;
            const auto assessed = RetrievalGating::assess(weak, result.rule);
            QCOMPARE(assessed.level, EvidenceConfidence::Low);
            QCOMPARE(assessed.hardInterceptionAllowed, enough);
        }
    }
}

QTEST_MAIN(TestRagGating)
#include "test_rag_gating.moc"
