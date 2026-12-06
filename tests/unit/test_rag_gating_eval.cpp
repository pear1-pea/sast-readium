#include <QCryptographicHash>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QSysInfo>
#include <QUrl>
#include <QtTest/QtTest>

#include "../fixtures/rag/GatingCorpus.h"
#include "rag/embedding/OllamaEmbeddingProvider.h"
#include "rag/extract/PdfChunker.h"
#include "rag/index/RagIndexStore.h"
#include "rag/retrieve/HybridRetriever.h"
#include "rag/retrieve/RetrievalGating.h"
#include "rag_test_identity.h"

using namespace Rag;

namespace {

constexpr int kRetrievalLimit = 3;

// v4.1 review requires at least 30 validation positives and 30 negatives per
// bucket. Expanding the fixture is out of scope, so reports must expose the
// 12/8 shortfall instead of treating the corpus as contract-compliant.
constexpr int kRequiredValidationPositives = 30;
constexpr int kRequiredValidationNegatives = 30;

struct Sample {
    QString documentId;
    QString language;
    QString query;
    QString split;
    bool answerable = false;
    bool relevant = false;
    QVector<RagTest::GoldSpan> goldSpans;
    QVector<RagEvidence> evidence;
    RetrievalSignals retrievalSignals;
    RetrievalAssessment assessment;
};

struct BucketEvaluation {
    QJsonArray buckets;
    GatingEvaluation calibration;
    GatingEvaluation validation;
    int unassessed = 0;
    QString error;
};

QString corpusText(const RagTest::CorpusDocument& source) {
    return source.pages.join(QLatin1Char('\n'));
}

DocumentKey documentFor(const RagTest::CorpusDocument& source) {
    DocumentKey document;
    document.canonicalPath = source.id + QStringLiteral(".txt");
    document.contentHash = QString::fromLatin1(
        QCryptographicHash::hash(
            (source.id + QLatin1Char('\n') + corpusText(source)).toUtf8(),
            QCryptographicHash::Sha256)
            .toHex());
    document.pageCount = source.pages.size();
    return document;
}

QVector<PdfPageText> pagesFor(const RagTest::CorpusDocument& source) {
    QVector<PdfPageText> pages;
    for (int pageIndex = 0; pageIndex < source.pages.size(); ++pageIndex) {
        const QString& text = source.pages.at(pageIndex);
        PdfPageText page;
        page.pageIndex = pageIndex;
        page.plainText = text;
        page.pageSize = QSizeF(600, 800);
        page.extractionSucceeded = true;
        PdfTextBox box;
        box.text = text;
        box.charStart = 0;
        box.charLength = int(text.size());
        box.boundingRect = QRectF(0, 0, 600, 800);
        page.textBoxes = {box};
        pages.append(page);
    }
    return pages;
}

bool evidenceCoversGold(const QVector<RagEvidence>& evidence,
                        const QVector<RagTest::GoldSpan>& goldSpans) {
    if (goldSpans.isEmpty())
        return false;
    for (const auto& gold : goldSpans) {
        bool hit = false;
        for (const auto& item : evidence) {
            if (gold.pageIndex < item.pageStart ||
                gold.pageIndex > item.pageEnd)
                continue;
            if (item.text.contains(gold.text)) {
                hit = true;
                break;
            }
        }
        if (!hit)
            return false;
    }
    return true;
}

QJsonArray goldSpansJson(const QVector<RagTest::GoldSpan>& goldSpans) {
    QJsonArray spans;
    for (const auto& gold : goldSpans) {
        spans.append(
            QJsonObject{{"text", gold.text}, {"page_index", gold.pageIndex}});
    }
    return spans;
}

QJsonArray evidenceJson(const QVector<RagEvidence>& evidence) {
    QJsonArray items;
    for (const auto& item : evidence) {
        items.append(QJsonObject{{"chunk_id", item.chunkId},
                                 {"page_start", item.pageStart},
                                 {"page_end", item.pageEnd},
                                 {"text", item.text}});
    }
    return items;
}

QJsonObject sampleJson(const Sample& sample) {
    return {
        {"document_id", sample.documentId},
        {"language", sample.language},
        {"query", sample.query},
        {"split", sample.split},
        {"answerable", sample.answerable},
        {"relevant", sample.relevant},
        {"gold_spans", goldSpansJson(sample.goldSpans)},
        {"retrieved", evidenceJson(sample.evidence)},
        {"signals", RetrievalGating::signalsToJson(sample.retrievalSignals)},
        {"assessment", RetrievalGating::assessmentToJson(sample.assessment)}};
}

QByteArray corpusFingerprint(const QVector<RagTest::CorpusDocument>& corpus) {
    QCryptographicHash hash(QCryptographicHash::Sha256);
    auto add = [&hash](const QString& value) {
        const QByteArray bytes = value.toUtf8();
        hash.addData(QByteArray::number(bytes.size()));
        hash.addData(":");
        hash.addData(bytes);
        hash.addData("\n");
    };
    for (const auto& document : corpus) {
        add(QStringLiteral("document"));
        add(document.id);
        add(document.language);
        add(document.calibration ? QStringLiteral("calibration")
                                 : QStringLiteral("validation"));
        for (const QString& page : document.pages)
            add(page);
        for (const auto& query : document.answerable) {
            add(QStringLiteral("answerable"));
            add(query.text);
            for (const auto& gold : query.goldSpans) {
                add(QString::number(gold.pageIndex));
                add(gold.text);
            }
        }
        for (const QString& query : document.unanswerable) {
            add(QStringLiteral("unanswerable"));
            add(query);
        }
    }
    return hash.result().toHex();
}

bool duplicateTextAcrossPages(const RagTest::CorpusDocument& document) {
    QSet<QString> sentences;
    const QRegularExpression boundary(QStringLiteral("[.。]"));
    for (const QString& page : document.pages) {
        for (const QString& part : page.split(boundary, Qt::SkipEmptyParts)) {
            const QString sentence = part.trimmed();
            if (sentence.isEmpty())
                continue;
            if (sentences.contains(sentence))
                return true;
            sentences.insert(sentence);
        }
    }
    return false;
}

bool duplicateSentenceIndexed(const QVector<PdfChunk>& chunks) {
    const QRegularExpression boundary(QStringLiteral("[.。]"));
    for (int i = 0; i < chunks.size(); ++i) {
        for (int j = i + 1; j < chunks.size(); ++j) {
            if (chunks[i].pageStart == chunks[j].pageStart)
                continue;
            for (const QString& part :
                 chunks[i].text.split(boundary, Qt::SkipEmptyParts)) {
                const QString sentence = part.trimmed();
                if (!sentence.isEmpty() && chunks[j].text.contains(sentence))
                    return true;
            }
        }
    }
    return false;
}

QJsonObject corpusMetadata(const QVector<RagTest::CorpusDocument>& corpus) {
    struct ValidationCounts {
        int positives = 0;
        int negatives = 0;
    };
    int pages = 0;
    int answerable = 0;
    int unanswerable = 0;
    int calibrationDocuments = 0;
    int validationDocuments = 0;
    int crossPageAnswerable = 0;
    int duplicateDocuments = 0;
    QHash<QString, ValidationCounts> validationCounts;
    for (const auto& document : corpus) {
        pages += document.pages.size();
        answerable += document.answerable.size();
        unanswerable += document.unanswerable.size();
        if (document.calibration)
            ++calibrationDocuments;
        else {
            ++validationDocuments;
            auto& counts = validationCounts[document.language];
            counts.positives += document.answerable.size();
            counts.negatives += document.unanswerable.size();
        }
        duplicateDocuments += duplicateTextAcrossPages(document);
        for (const auto& query : document.answerable) {
            QSet<int> labelledPages;
            for (const auto& gold : query.goldSpans)
                labelledPages.insert(gold.pageIndex);
            if (labelledPages.size() > 1)
                ++crossPageAnswerable;
        }
    }
    QJsonObject validationByLanguage;
    bool minimumMet = true;
    for (const QString& language :
         {QStringLiteral("en"), QStringLiteral("zh")}) {
        const ValidationCounts counts = validationCounts.value(language);
        const bool met = counts.positives >= kRequiredValidationPositives &&
                         counts.negatives >= kRequiredValidationNegatives;
        minimumMet = minimumMet && met;
        validationByLanguage.insert(language,
                                    QJsonObject{{"positives", counts.positives},
                                                {"negatives", counts.negatives},
                                                {"meets_minimum", met}});
    }
    return {
        {"documents", int(corpus.size())},
        {"pages", pages},
        {"answerable_queries", answerable},
        {"unanswerable_queries", unanswerable},
        {"calibration_documents", calibrationDocuments},
        {"validation_documents", validationDocuments},
        {"cross_page_answerable_queries", crossPageAnswerable},
        {"duplicate_text_documents", duplicateDocuments},
        {"retrieval_limit", kRetrievalLimit},
        {"validation_counts",
         QJsonObject{
             {"by_language", validationByLanguage},
             {"required_positives_per_bucket", kRequiredValidationPositives},
             {"required_negatives_per_bucket", kRequiredValidationNegatives},
             {"minimum_met", minimumMet}}},
        {"fingerprint_algorithm", "sha256"},
        {"fingerprint", QString::fromLatin1(corpusFingerprint(corpus))}};
}

void accumulate(GatingEvaluation& total, const GatingEvaluation& item) {
    total.positives += item.positives;
    total.negatives += item.negatives;
    total.rejectedPositives += item.rejectedPositives;
    total.rejectedNegatives += item.rejectedNegatives;
}

void finalize(GatingEvaluation& evaluation) {
    evaluation.positiveRejectionRate =
        evaluation.positives
            ? double(evaluation.rejectedPositives) / evaluation.positives
            : 0;
    evaluation.negativeInterceptionRate =
        evaluation.negatives
            ? double(evaluation.rejectedNegatives) / evaluation.negatives
            : 0;
    evaluation.passed = evaluation.positives > 0 && evaluation.negatives > 0 &&
                        evaluation.positiveRejectionRate <= 0.05 &&
                        evaluation.negativeInterceptionRate >= 0.85;
}

QJsonObject bucketSummary(const BucketEvaluation& evaluation) {
    return {{"calibration",
             RetrievalGating::evaluationToJson(evaluation.calibration)},
            {"validation",
             RetrievalGating::evaluationToJson(evaluation.validation)},
            {"unassessed_samples", evaluation.unassessed}};
}

QVector<Sample> collectSamples(RagIndexStore& store,
                               const QVector<RagTest::CorpusDocument>& corpus,
                               EmbeddingProvider* provider, QString* error) {
    error->clear();
    HybridRetriever retriever(QString{});
    QVector<Sample> samples;
    for (const auto& source : corpus) {
        const DocumentKey document = documentFor(source);
        const QString split = source.calibration ? QStringLiteral("calibration")
                                                 : QStringLiteral("validation");
        struct QuerySpec {
            QString text;
            bool answerable = false;
            QVector<RagTest::GoldSpan> goldSpans;
        };
        QVector<QuerySpec> queries;
        for (const auto& query : source.answerable)
            queries.append({query.text, true, query.goldSpans});
        for (const QString& query : source.unanswerable)
            queries.append({query, false, {}});
        for (const auto& query : queries) {
            RetrievalSignals retrievalSignals;
            const auto evidence =
                retriever.retrieve(store, document, query.text, kRetrievalLimit,
                                   provider, {}, error, &retrievalSignals);
            if (!error->isEmpty())
                return {};
            const bool relevant = query.answerable &&
                                  evidenceCoversGold(evidence, query.goldSpans);
            samples.append({source.id,
                            source.language,
                            query.text,
                            split,
                            query.answerable,
                            relevant,
                            query.goldSpans,
                            evidence,
                            retrievalSignals,
                            {}});
        }
    }
    return samples;
}

QVector<QVector<float>> embedAll(EmbeddingProvider& provider,
                                 const QStringList& texts, QString* error) {
    error->clear();
    QVector<QVector<float>> result;
    constexpr int kBatchSize = 16;
    for (int start = 0; start < texts.size(); start += kBatchSize) {
        const QStringList batch = texts.mid(start, kBatchSize);
        const auto vectors = provider.embed(batch, {}, error);
        if (!error->isEmpty() || vectors.size() != batch.size())
            return {};
        for (const auto& vector : vectors)
            result.append(vector);
    }
    return result;
}

class CachedEmbeddingProvider : public EmbeddingProvider {
public:
    CachedEmbeddingProvider(QString model, QString version,
                            QHash<QString, QVector<float>> vectors)
        : m_identity(testEmbeddingIdentity(model, version)),
          m_vectors(std::move(vectors)) {}

    RagEmbeddingIdentity identity() const override { return m_identity; }
    QVector<QVector<float>> embed(const QStringList& texts,
                                  const RagCancellationToken&,
                                  QString* error) override {
        if (error)
            error->clear();
        QVector<QVector<float>> result;
        for (const QString& text : texts) {
            const auto it = m_vectors.constFind(text);
            if (it == m_vectors.constEnd()) {
                if (error)
                    *error = QStringLiteral("Missing cached embedding");
                return {};
            }
            result.append(it.value());
        }
        return result;
    }

private:
    RagEmbeddingIdentity m_identity;
    QHash<QString, QVector<float>> m_vectors;
};

BucketEvaluation evaluateBuckets(const QVector<Sample>& samples,
                                 const QString& retrieval,
                                 const QString& embeddingModel,
                                 const QString& embeddingVersion) {
    BucketEvaluation result;
    for (const QString& language :
         {QStringLiteral("en"), QStringLiteral("zh")}) {
        QVector<GatingSample> calibration;
        QVector<GatingSample> validation;
        int relevantSamples = 0;
        for (const auto& sample : samples) {
            if (sample.language != language)
                continue;
            GatingSample gating;
            gating.documentId = sample.documentId;
            gating.answerable = sample.answerable;
            gating.relevant = sample.relevant;
            gating.retrievalSignals = sample.retrievalSignals;
            if (sample.relevant)
                ++relevantSamples;
            (sample.split == QStringLiteral("calibration") ? calibration
                                                           : validation)
                .append(gating);
        }
        if (calibration.size() != 30 || validation.size() != 62) {
            result.error =
                QStringLiteral("Unexpected sample split for %1").arg(language);
            return result;
        }
        int validationPositives = 0;
        int validationNegatives = 0;
        for (const auto& sample : validation) {
            if (sample.answerable)
                ++validationPositives;
            else
                ++validationNegatives;
        }
        const bool validationMinimumMet =
            validationPositives >= kRequiredValidationPositives &&
            validationNegatives >= kRequiredValidationNegatives;

        const auto bucket = RetrievalGating::defaultBucket(
            language, embeddingModel, embeddingVersion);
        auto calibrated = RetrievalGating::calibrate(
            calibration, validation, bucket,
            QStringLiteral("gating-corpus-calibration-v2"),
            QStringLiteral("gating-corpus-validation-v2"));
        if (!calibrated.disjointDocuments) {
            result.error =
                QStringLiteral("Calibration documents overlap for %1")
                    .arg(language);
            return result;
        }

        QJsonArray bucketSamples;
        for (const auto& sample : samples) {
            if (sample.language != language)
                continue;
            auto assessed = sample;
            assessed.assessment = RetrievalGating::assess(
                sample.retrievalSignals, calibrated.rule);
            if (assessed.assessment.level == EvidenceConfidence::Unassessed)
                ++result.unassessed;
            if (assessed.assessment.hardInterceptionAllowed &&
                !calibrated.rule.validationPassed) {
                result.error = QStringLiteral(
                    "Hard interception escaped an unvalidated bucket");
                return result;
            }
            bucketSamples.append(sampleJson(assessed));
        }
        accumulate(result.calibration, calibrated.calibration);
        accumulate(result.validation, calibrated.validation);
        QJsonObject entry{
            {"language", language},
            {"retrieval", retrieval},
            {"bucket_key", calibrated.rule.bucketKey},
            {"calibration_dataset", calibrated.rule.calibrationDataset},
            {"validation_dataset", calibrated.rule.validationDataset},
            {"disjoint_documents", calibrated.disjointDocuments},
            {"rule", RetrievalGating::rulesToJson(calibrated.rule)},
            {"calibration",
             RetrievalGating::evaluationToJson(calibrated.calibration)},
            {"validation",
             RetrievalGating::evaluationToJson(calibrated.validation)},
            {"relevant_samples", relevantSamples},
            {"validation_sample_counts",
             QJsonObject{{"positives", validationPositives},
                         {"negatives", validationNegatives},
                         {"required_positives", kRequiredValidationPositives},
                         {"required_negatives", kRequiredValidationNegatives},
                         {"meets_minimum", validationMinimumMet}}},
            {"samples", bucketSamples}};
        if (!embeddingModel.isEmpty()) {
            entry.insert(QStringLiteral("embedding_model"), embeddingModel);
            entry.insert(QStringLiteral("embedding_version"), embeddingVersion);
        }
        result.buckets.append(entry);
    }
    finalize(result.calibration);
    finalize(result.validation);
    return result;
}

}  // namespace

class TestRagGatingEval : public QObject {
    Q_OBJECT
private slots:
    void goldLabelsUseLabelledPages();
    void corpusCalibrationAndValidation();
};

void TestRagGatingEval::goldLabelsUseLabelledPages() {
    RagEvidence first;
    first.pageStart = first.pageEnd = 0;
    first.text = QStringLiteral("duplicate sentence.");
    RagEvidence second;
    second.pageStart = second.pageEnd = 1;
    second.text = QStringLiteral("duplicate sentence.");
    const RagTest::GoldSpan onSecond{QStringLiteral("duplicate sentence."), 1};
    const RagTest::GoldSpan onFirst{QStringLiteral("duplicate sentence."), 0};

    QVERIFY(!evidenceCoversGold({first}, {onSecond}));
    QVERIFY(evidenceCoversGold({second}, {onSecond}));
    QVERIFY(evidenceCoversGold({first, second}, {onSecond}));
    QVERIFY(evidenceCoversGold({first, second}, {onFirst, onSecond}));
    QVERIFY(!evidenceCoversGold({second}, {onFirst, onSecond}));
    QVERIFY(!evidenceCoversGold({}, {onSecond}));
    QVERIFY(!evidenceCoversGold({first}, {}));
}

void TestRagGatingEval::corpusCalibrationAndValidation() {
    const auto corpus = RagTest::gatingCorpus();
    QCOMPARE(int(corpus.size()), 32);

    int multiPageDocuments = 0;
    int crossPageQueries = 0;
    int duplicateDocuments = 0;
    for (const auto& source : corpus) {
        QVERIFY2(!source.pages.isEmpty(), qPrintable(source.id));
        QCOMPARE(int(source.answerable.size()), 3);
        if (source.calibration) {
            QCOMPARE(int(source.unanswerable.size()), 2);
        } else {
            QVERIFY2(source.unanswerable.size() == 2 ||
                         source.unanswerable.size() == 4,
                     qPrintable(source.id));
        }
        if (source.pages.size() > 1)
            ++multiPageDocuments;
        if (duplicateTextAcrossPages(source))
            ++duplicateDocuments;
        for (const auto& query : source.answerable) {
            QVERIFY2(!query.goldSpans.isEmpty(),
                     qPrintable(source.id + QStringLiteral(": ") + query.text));
            QSet<int> labelledPages;
            for (const auto& goldSpan : query.goldSpans) {
                QVERIFY2(goldSpan.pageIndex >= 0 &&
                             goldSpan.pageIndex < source.pages.size(),
                         qPrintable(source.id + QStringLiteral(": ") +
                                    goldSpan.text));
                QVERIFY2(
                    source.pages.at(goldSpan.pageIndex).contains(goldSpan.text),
                    qPrintable(source.id + QStringLiteral(": ") +
                               goldSpan.text));
                labelledPages.insert(goldSpan.pageIndex);
            }
            if (labelledPages.size() > 1)
                ++crossPageQueries;
        }
    }
    QCOMPARE(multiPageDocuments, 8);
    QCOMPARE(crossPageQueries, 4);
    QCOMPARE(duplicateDocuments, 4);

    const QJsonObject metadata = corpusMetadata(corpus);
    QCOMPARE(metadata.value("documents").toInt(), 32);
    QCOMPARE(metadata.value("pages").toInt(), 40);
    QCOMPARE(metadata.value("answerable_queries").toInt(), 96);
    QCOMPARE(metadata.value("unanswerable_queries").toInt(), 88);
    QCOMPARE(metadata.value("calibration_documents").toInt(), 12);
    QCOMPARE(metadata.value("validation_documents").toInt(), 20);
    const QJsonObject validationCounts =
        metadata.value("validation_counts").toObject();
    QCOMPARE(validationCounts.value("required_positives_per_bucket").toInt(),
             kRequiredValidationPositives);
    QCOMPARE(validationCounts.value("required_negatives_per_bucket").toInt(),
             kRequiredValidationNegatives);
    QCOMPARE(validationCounts.value("minimum_met").toBool(), true);
    const bool validationMinimumMet =
        validationCounts.value("minimum_met").toBool();
    const QJsonObject validationByLanguage =
        validationCounts.value("by_language").toObject();
    for (const QString& language :
         {QStringLiteral("en"), QStringLiteral("zh")}) {
        const QJsonObject counts =
            validationByLanguage.value(language).toObject();
        QCOMPARE(counts.value("positives").toInt(), 30);
        QCOMPARE(counts.value("negatives").toInt(), 32);
        QCOMPARE(counts.value("meets_minimum").toBool(), true);
    }

    RagIndexStore store;
    QString error;
    QVERIFY2(store.open({}, &error), qPrintable(error));

    QHash<QString, QVector<PdfChunk>> chunksByDocument;
    for (const auto& source : corpus) {
        const DocumentKey document = documentFor(source);
        const auto chunks = PdfChunker::chunk(pagesFor(source), document, {});
        QVERIFY2(!chunks.isEmpty(), qPrintable(source.id));
        QSet<int> indexedPages;
        for (const auto& chunk : chunks) {
            QCOMPARE(chunk.pageStart, chunk.pageEnd);
            QVERIFY(chunk.pageStart >= 0);
            QVERIFY(chunk.pageStart < source.pages.size());
            indexedPages.insert(chunk.pageStart);
        }
        QCOMPARE(indexedPages.size(), source.pages.size());
        if (duplicateTextAcrossPages(source)) {
            QVERIFY2(duplicateSentenceIndexed(chunks), qPrintable(source.id));
        }
        QVERIFY2(store.replaceDocument(document, chunks, &error),
                 qPrintable(source.id + QStringLiteral(": ") + error));
        chunksByDocument.insert(source.id, chunks);
    }

    const auto lexicalSamples = collectSamples(store, corpus, nullptr, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(int(lexicalSamples.size()), 184);
    const auto lexical =
        evaluateBuckets(lexicalSamples, QStringLiteral("lexical"), {}, {});
    QVERIFY2(lexical.error.isEmpty(), qPrintable(lexical.error));

    QStringList modes{QStringLiteral("lexical")};
    QJsonObject summary{{QStringLiteral("lexical"), bucketSummary(lexical)}};
    QJsonArray buckets = lexical.buckets;

    // Hybrid calibration is opt-in: default ctest must not require Ollama.
    const QString embeddingModel =
        qEnvironmentVariable("READIUM_OLLAMA_EMBED_MODEL").trimmed();
    QString embeddingVersion =
        qEnvironmentVariable("READIUM_OLLAMA_EMBED_VERSION").trimmed();
    const QString embeddingDigest =
        qEnvironmentVariable("READIUM_OLLAMA_EMBED_DIGEST").trimmed();
    QString endpoint =
        qEnvironmentVariable("READIUM_OLLAMA_ENDPOINT").trimmed();
    if (embeddingVersion.isEmpty())
        embeddingVersion = QStringLiteral("1");
    if (endpoint.isEmpty())
        endpoint = QStringLiteral("http://127.0.0.1:11434");
    while (endpoint.endsWith(QLatin1Char('/')))
        endpoint.chop(1);
    if (!embeddingModel.isEmpty()) {
        const RagEmbeddingIdentity embeddingIdentity = testEmbeddingIdentity(
            embeddingModel, embeddingVersion, 0, endpoint);
        OllamaEmbeddingProvider ollama(
            embeddingIdentity, QUrl(endpoint + QStringLiteral("/api/embed")),
            120000);
        QStringList chunkTexts;
        for (const auto& source : corpus) {
            for (const auto& chunk : chunksByDocument.value(source.id))
                chunkTexts.append(chunk.text);
        }
        QStringList queryTexts;
        for (const auto& sample : lexicalSamples)
            queryTexts.append(sample.query);
        const auto chunkVectors = embedAll(ollama, chunkTexts, &error);
        QVERIFY2(error.isEmpty(),
                 qPrintable(QStringLiteral("Embedding chunks: ") + error));
        QCOMPARE(int(chunkVectors.size()), int(chunkTexts.size()));
        const auto queryVectors = embedAll(ollama, queryTexts, &error);
        QVERIFY2(error.isEmpty(),
                 qPrintable(QStringLiteral("Embedding queries: ") + error));
        QCOMPARE(int(queryVectors.size()), int(queryTexts.size()));

        QHash<QString, QVector<float>> cache;
        int offset = 0;
        for (const auto& source : corpus) {
            for (const auto& chunk : chunksByDocument.value(source.id))
                cache.insert(chunk.text, chunkVectors.at(offset++));
        }
        offset = 0;
        for (const auto& sample : lexicalSamples)
            cache.insert(sample.query, queryVectors.at(offset++));
        CachedEmbeddingProvider cached(embeddingModel, embeddingVersion, cache);

        offset = 0;
        for (const auto& source : corpus) {
            const DocumentKey document = documentFor(source);
            QVector<RagIndexStore::VectorChunk> vectors;
            for (const auto& chunk : chunksByDocument.value(source.id)) {
                RagIndexStore::VectorChunk item;
                item.chunkId = chunk.id;
                item.chunkHash = chunk.chunkHash;
                item.text = chunk.text;
                item.vector = chunkVectors.at(offset++);
                vectors.append(item);
            }
            QVERIFY2(store.storeVectors(document, embeddingIdentity, vectors,
                                        {}, &error),
                     qPrintable(source.id + QStringLiteral(": ") + error));
        }

        const auto hybridSamples =
            collectSamples(store, corpus, &cached, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(int(hybridSamples.size()), 184);
        int vectorAvailable = 0;
        for (const auto& sample : hybridSamples)
            vectorAvailable += sample.retrievalSignals.vectorAvailable;
        QVERIFY2(vectorAvailable > 0,
                 "Vector retrieval produced no candidates");

        const auto hybrid =
            evaluateBuckets(hybridSamples, QStringLiteral("hybrid"),
                            embeddingModel, embeddingVersion);
        QVERIFY2(hybrid.error.isEmpty(), qPrintable(hybrid.error));
        summary.insert(QStringLiteral("hybrid"), bucketSummary(hybrid));
        for (const auto& bucket : hybrid.buckets)
            buckets.append(bucket);
        modes.append(QStringLiteral("hybrid"));
    }

    const QString hardware =
        qEnvironmentVariable("READIUM_RAG_EVAL_HARDWARE").trimmed();
    const QJsonObject report{
        {"schema_version", 3},
        {"report_kind", "gating-corpus"},
        {"corpus", "gating-corpus-v2"},
        {"feature_rule_version", "coverage-cosine-v1"},
        {"qt_version", QString::fromLatin1(QT_VERSION_STR)},
        {"environment",
         QJsonObject{
             {"os", QSysInfo::prettyProductName()},
             {"kernel_version", QSysInfo::kernelVersion()},
             {"cpu_architecture", QSysInfo::currentCpuArchitecture()},
             {"hardware", hardware.isEmpty() ? QJsonValue(QJsonValue::Null)
                                             : QJsonValue(hardware)}}},
        {"retrieval_modes", QJsonArray::fromStringList(modes)},
        {"embedding_model", embeddingModel.isEmpty()
                                ? QJsonValue(QJsonValue::Null)
                                : QJsonValue(embeddingModel)},
        {"embedding_version", embeddingModel.isEmpty()
                                  ? QJsonValue(QJsonValue::Null)
                                  : QJsonValue(embeddingVersion)},
        {"embedding_model_digest", embeddingDigest.isEmpty()
                                       ? QJsonValue(QJsonValue::Null)
                                       : QJsonValue(embeddingDigest)},
        // This test never generates answers, so chat model metadata stays null.
        {"chat_model", QJsonValue(QJsonValue::Null)},
        {"scope",
         "Offline calibration and validation; hybrid mode runs only when "
         "READIUM_OLLAMA_EMBED_MODEL is set. No chat model is exercised."},
        {"label_definition",
         "answerable marks calibration positives and negatives. relevant is "
         "true only when retrieved evidence covers every page-labelled gold "
         "span for an answerable query; negatives and missed spans are not "
         "relevant."},
        {"split_definition",
         "Documents flagged calibration build the rule; disjoint validation "
         "documents are observed once after the rule is fixed."},
        {"corpus_metadata", metadata},
        {"contract_compliance",
         QJsonObject{
             {"validation_sample_minimum_met", validationMinimumMet},
             {"note",
              "Each language bucket has 30 validation positives and 32 "
              "negatives, meeting the 30/30 floor. Manual quality metrics "
              "remain unmeasured."}}},
        {"gating_summary", summary},
        {"buckets", buckets}};
    QString ruleError;
    const auto loadedRules =
        RetrievalGating::ruleSetFromJson(report, &ruleError);
    QVERIFY2(ruleError.isEmpty(), qPrintable(ruleError));
    QCOMPARE(loadedRules.size(), buckets.size());
    for (const auto& bucketValue : buckets) {
        const auto bucket = bucketValue.toObject();
        const auto selected = RetrievalGating::selectBucket(
            loadedRules, bucket.value("language").toString(), embeddingModel,
            embeddingVersion, bucket.value("retrieval").toString() == "hybrid",
            &ruleError);
        QVERIFY2(ruleError.isEmpty(), qPrintable(ruleError));
        QCOMPARE(selected.bucketKey,
                 bucket.value("rule").toObject().value("bucketKey").toString());
        QCOMPARE(
            selected.validationPassed,
            bucket.value("rule").toObject().value("validationPassed").toBool());
    }
    const QString reportPath = qEnvironmentVariable("READIUM_RAG_EVAL_REPORT");
    if (!reportPath.isEmpty()) {
        QVERIFY2(QFileInfo(reportPath).isAbsolute(),
                 "Report path must be absolute");
        QSaveFile output(reportPath);
        QVERIFY2(output.open(QIODevice::WriteOnly),
                 qPrintable(output.errorString()));
        const auto bytes =
            QJsonDocument(report).toJson(QJsonDocument::Indented);
        QCOMPARE(output.write(bytes), qint64(bytes.size()));
        QVERIFY2(output.commit(), qPrintable(output.errorString()));
    }
}

QTEST_GUILESS_MAIN(TestRagGatingEval)
#include "test_rag_gating_eval.moc"
