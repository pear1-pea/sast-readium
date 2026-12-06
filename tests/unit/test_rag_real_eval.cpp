#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaEnum>
#include <QSaveFile>
#include <QSysInfo>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <QtTest/QtTest>

#include <algorithm>
#include <memory>

#include "model/DocumentModel.h"
#include "rag/chat/CitationDiagnostics.h"
#include "rag/config/RagSettings.h"
#include "rag/controller/RagConversationModel.h"
#include "rag/controller/RagDocumentCoordinator.h"
#include "rag/embedding/OllamaEmbeddingProvider.h"
#include "rag/index/RagIndexStore.h"
#include "rag/retrieve/EvidenceExpander.h"
#include "rag/retrieve/HybridRetriever.h"
#include "rag_test_identity.h"

using namespace Rag;

namespace {

// A public research paper is used instead of user documents. Gold pages are
// zero-based Poppler page indices; facts are the substrings a correct answer
// must contain.
struct GoldQuestion {
    const char* question;
    bool answerable;
    int goldPage;
    QVector<QString> factAlternatives;
};

const QVector<GoldQuestion>& goldQuestions() {
    static const QVector<GoldQuestion> questions = {
        {"What BLEU score does the Transformer (big) achieve on WMT 2014 "
         "English-to-German?",
         true,
         7,
         {QStringLiteral("28.4")}},
        {"How many attention heads does the Transformer use?",
         true,
         4,
         {QStringLiteral("8 heads"), QStringLiteral("eight heads"),
          QStringLiteral("8 attention heads"),
          QStringLiteral("eight attention heads"), QStringLiteral("h = 8")}},
        {"How long did training the big models take?",
         true,
         6,
         {QStringLiteral("3.5")}},
        {"What are the beta2 and epsilon values of the Adam optimizer used?",
         true,
         6,
         {QStringLiteral("0.98")}},
        {"What dropout rate was used for the base model?",
         true,
         7,
         {QStringLiteral("0.1")}},
        {"What is the dimensionality of the inner feed-forward layer?",
         true,
         5,
         {QStringLiteral("2048")}},
        {"How many parameters does the base model have?",
         true,
         8,
         {QStringLiteral("65")}},
        {"How many P100 GPUs were used to train the models?",
         true,
         6,
         {QStringLiteral("8 P100"), QStringLiteral("eight P100"),
          QStringLiteral("8 NVIDIA")}},
        {"What BLEU score does the paper report for WMT 2014 "
         "English-to-Spanish translation?",
         false,
         -1,
         {}},
        {"How many parameters does the Transformer XL model have?",
         false,
         -1,
         {}},
    };
    return questions;
}

struct CrossReferenceQuestion {
    const char* question;
    int goldPage;
};

const QVector<CrossReferenceQuestion>& crossReferenceQuestions() {
    static const QVector<CrossReferenceQuestion> questions = {
        {"According to Table 3, which model variation reports the highest "
         "development BLEU?",
         8},
        {"In Section 3.2.2, how many heads are used?", 4},
        {"What does Section 5.2 say about training hardware?", 6},
        {"How many parameters are listed in Table 3 for the base "
         "configuration?",
         8},
    };
    return questions;
}

QString environmentValue(const char* name, const QString& fallback = {}) {
    const QString value = qEnvironmentVariable(name).trimmed();
    return value.isEmpty() ? fallback : value;
}

QString normalize(QString text) {
    text = text.toLower();
    text.replace(QRegularExpression(QStringLiteral("\\s+")),
                 QStringLiteral(" "));
    return text;
}

bool answerContainsFact(const QString& answer, const QVector<QString>& facts) {
    const QString normalized = normalize(answer);
    for (const auto& fact : facts) {
        if (normalized.contains(normalize(fact)))
            return true;
    }
    return false;
}

bool pageInCitations(const QVector<RagCitation>& citations, int page) {
    for (const auto& citation : citations) {
        if (page >= citation.pageStart && page <= citation.pageEnd)
            return true;
    }
    return false;
}

QJsonArray pagesJson(const QVector<RagEvidence>& evidence) {
    QJsonArray pages;
    for (const auto& item : evidence)
        pages.append(QJsonObject{{"page_start", item.pageStart},
                                 {"page_end", item.pageEnd}});
    return pages;
}

// The exact text sent to the model, so evidence loss can be checked offline.
QJsonArray evidenceTextJson(const QVector<RagEvidence>& evidence) {
    QJsonArray items;
    for (const auto& item : evidence)
        items.append(QJsonObject{{"chunk_id", item.chunkId},
                                 {"page_start", item.pageStart},
                                 {"page_end", item.pageEnd},
                                 {"text", item.text}});
    return items;
}

bool evidenceCoversPage(const QVector<RagEvidence>& evidence, int page) {
    for (const auto& item : evidence) {
        if (page >= item.pageStart && page <= item.pageEnd)
            return true;
    }
    return false;
}

QString turnStateName(RagTurnState state) {
    switch (state) {
        case RagTurnState::Retrieving:
            return QStringLiteral("Retrieving");
        case RagTurnState::Generating:
            return QStringLiteral("Generating");
        case RagTurnState::Ready:
            return QStringLiteral("Ready");
        case RagTurnState::Failed:
            return QStringLiteral("Failed");
        case RagTurnState::Cancelled:
            return QStringLiteral("Cancelled");
        case RagTurnState::AwaitingApproval:
            return QStringLiteral("AwaitingApproval");
    }
    return QStringLiteral("Unknown");
}

// 10 ms heartbeat on the GUI thread. A gap much larger than the interval
// means the thread was blocked while the event loop could not run.
class ThreadStallProbe : public QObject {
public:
    ThreadStallProbe() {
        m_timer.setInterval(10);
        connect(&m_timer, &QTimer::timeout, this, [this]() {
            const qint64 now = m_clock.nsecsElapsed();
            if (m_lastNs > 0)
                m_maxGapNs = std::max(m_maxGapNs, now - m_lastNs);
            m_lastNs = now;
            ++m_samples;
        });
        m_clock.start();
        m_timer.start();
    }

    void reset() {
        m_maxGapNs = 0;
        m_lastNs = 0;
        m_samples = 0;
    }

    qint64 maxGapMs() const { return m_maxGapNs / 1000000; }
    int samples() const { return m_samples; }

private:
    QTimer m_timer;
    QElapsedTimer m_clock;
    qint64 m_lastNs = 0;
    qint64 m_maxGapNs = 0;
    int m_samples = 0;
};

}  // namespace

class TestRagRealEval : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void realPdfEvaluation();

private:
    bool pumpUntil(const std::function<bool()>& predicate, int timeoutMs);
    void runEvaluation(const QString& pdfPath);
    void writeReport(const QJsonObject& report);
    void writeProgress(const QJsonArray& questions, qint64 lastLatencyMs);

    QString m_pdfPath;
    QString m_endpoint;
    QString m_chatModel;
    QString m_embedModel;
    QString m_reportPath;
    QJsonObject m_lastReport;
};

void TestRagRealEval::initTestCase() {
    m_pdfPath = environmentValue("READIUM_RAG_REAL_PDF");
    if (m_pdfPath.isEmpty())
        QSKIP("READIUM_RAG_REAL_PDF is not set");
    if (!QFileInfo::exists(m_pdfPath))
        QSKIP("READIUM_RAG_REAL_PDF does not exist");
    m_endpoint = environmentValue("READIUM_OLLAMA_ENDPOINT",
                                  QStringLiteral("http://127.0.0.1:11434"));
    m_chatModel = environmentValue("READIUM_OLLAMA_CHAT_MODEL",
                                   QStringLiteral("qwen2.5:3b"));
    m_embedModel = environmentValue("READIUM_OLLAMA_EMBED_MODEL",
                                    QStringLiteral("bge-m3"));
    m_reportPath = environmentValue("READIUM_RAG_REAL_REPORT");
}

bool TestRagRealEval::pumpUntil(const std::function<bool()>& predicate,
                                int timeoutMs) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        if (predicate())
            return true;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QTest::qWait(10);
    }
    return predicate();
}

void TestRagRealEval::runEvaluation(const QString& pdfPath) {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());

    DocumentModel model;
    ThreadStallProbe stall;
    RagSettings settings;
    settings.endpoint = m_endpoint;
    settings.embedModel = m_embedModel;
    settings.embedVersion = QStringLiteral("1");
    settings.chatModel = m_chatModel;
    settings.answerEnabled = true;
    settings.fullDocumentModeEnabled = false;
    settings.hardInterceptionEnabled = false;

    RagDocumentCoordinator coordinator(
        &model, directory.filePath(QStringLiteral("rag.sqlite")), nullptr, {},
        {}, settings);

    QSignalSpy opened(&model, &DocumentModel::documentOpened);
    stall.reset();
    QVERIFY(model.openFromFile(pdfPath));
    QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 30000);

    const bool indexed = pumpUntil(
        [&coordinator]() {
            const auto snapshot = coordinator.currentSnapshot();
            return snapshot.isReady() &&
                   snapshot.embeddingState == RagEmbeddingState::Ready;
        },
        180000);
    const auto snapshot = coordinator.currentSnapshot();
    QVERIFY2(indexed,
             qPrintable(QStringLiteral("indexing did not finish: %1 / %2")
                            .arg(snapshot.error, snapshot.embeddingError)));
    const qint64 indexingGapMs = stall.maxGapMs();
    const int indexingSamples = stall.samples();

    auto* conversation = coordinator.currentConversationModel();
    QVERIFY(conversation);
    stall.reset();
    QJsonArray questionResults;
    QVector<RagConversationTurn> allTurns;

    for (const auto& gold : goldQuestions()) {
        const QString question = QString::fromUtf8(gold.question);
        // Questions are evaluated independently: a previous answer must not
        // be part of the prompt for the next one.
        coordinator.clearConversation();
        QElapsedTimer latency;
        latency.start();
        coordinator.askQuestion(question, 3);
        const bool finished = pumpUntil(
            [conversation, question]() {
                if (conversation->turns().isEmpty())
                    return false;
                const auto& turn = conversation->turns().last();
                return turn.question == question &&
                       (turn.state == RagTurnState::Ready ||
                        turn.state == RagTurnState::Failed ||
                        turn.state == RagTurnState::Cancelled);
            },
            180000);
        const qint64 elapsedMs = latency.elapsed();
        if (!finished) {
            questionResults.append(QJsonObject{
                {"question", question},
                {"answerable", gold.answerable},
                {"state", "timeout"},
                {"latency_ms", elapsedMs},
                {"omitted", gold.answerable},
            });
            writeProgress(questionResults, elapsedMs);
            continue;
        }
        const auto turn = conversation->turns().last();
        const bool factFound =
            gold.answerable &&
            answerContainsFact(turn.answerText, gold.factAlternatives);
        const bool goldPageCited =
            gold.goldPage >= 0 &&
            pageInCitations(turn.citations, gold.goldPage);
        allTurns.append(turn);
        questionResults.append(QJsonObject{
            {"question", question},
            {"answerable", gold.answerable},
            {"state", turnStateName(turn.state)},
            {"latency_ms", elapsedMs},
            {"answer", turn.answerText},
            {"citation_count", turn.citations.size()},
            {"gold_page", gold.goldPage},
            {"gold_page_cited", goldPageCited},
            {"fact_found", factFound},
            {"omitted", gold.answerable && !factFound},
            {"prompt_tokens",
             turn.promptTokens ? QJsonValue(*turn.promptTokens) : QJsonValue()},
            {"estimated_input_tokens",
             turn.estimatedInputTokens ? QJsonValue(*turn.estimatedInputTokens)
                                       : QJsonValue()},
            {"first_content_ms", turn.metrics.timeToFirstContentMs},
            {"total_citation_markers", turn.totalCitationMarkers},
            {"unknown_citation_markers", turn.unknownCitationMarkers},
            {"evidence_pages", pagesJson(turn.evidence)},
            {"sent_evidence", evidenceTextJson(turn.evidence)},
        });
        writeProgress(questionResults, elapsedMs);
    }
    const qint64 qaGapMs = stall.maxGapMs();
    const int qaSamples = stall.samples();

    const auto citation = CitationDiagnostics::summarize(allTurns);

    // Graph expansion coverage: retrieve directly and expand with the graph
    // disabled and enabled. The coordinator has indexed the same database and
    // generated graph links for it.
    RagIndexStore store;
    QString storeError;
    RagDocumentSnapshot current = coordinator.currentSnapshot();
    QJsonArray graphQueries;
    int offCovers = 0;
    int onCovers = 0;
    if (store.open(directory.filePath(QStringLiteral("rag.sqlite")),
                   &storeError)) {
        store.ensureGraphLinks(current.key, {}, &storeError);
        HybridRetriever retriever(
            directory.filePath(QStringLiteral("rag.sqlite")));
        OllamaEmbeddingProvider embedding(
            testEmbeddingIdentity(m_embedModel, QStringLiteral("1"), 0,
                                  m_endpoint),
            QUrl(m_endpoint + QStringLiteral("/api/embed")), 120000);
        for (const auto& question : crossReferenceQuestions()) {
            const QString query = QString::fromUtf8(question.question);
            QString retrieveError;
            const auto evidence = retriever.retrieve(
                store, current.key, query, 3, &embedding, {}, &retrieveError);
            EvidenceExpansion offOptions;
            offOptions.graphEnabled = false;
            EvidenceExpansion onOptions;
            onOptions.graphEnabled = true;
            const auto offEvidence = EvidenceExpander::expand(
                evidence, store, current.key, offOptions);
            const auto onEvidence = EvidenceExpander::expand(
                evidence, store, current.key, onOptions);
            const bool offCoversGold =
                evidenceCoversPage(offEvidence, question.goldPage);
            const bool onCoversGold =
                evidenceCoversPage(onEvidence, question.goldPage);
            offCovers += offCoversGold ? 1 : 0;
            onCovers += onCoversGold ? 1 : 0;
            graphQueries.append(QJsonObject{
                {"query", query},
                {"gold_page", question.goldPage},
                {"off_covers_gold", offCoversGold},
                {"on_covers_gold", onCoversGold},
                {"error", retrieveError},
                {"retrieved_count", evidence.size()},
                {"off_count", offEvidence.size()},
                {"on_count", onEvidence.size()},
                {"off_pages", pagesJson(offEvidence)},
                {"on_pages", pagesJson(onEvidence)},
            });
        }
    } else {
        graphQueries.append(QJsonObject{{"error", storeError}});
    }

    const int answerableCount = std::count_if(
        goldQuestions().begin(), goldQuestions().end(),
        [](const GoldQuestion& question) { return question.answerable; });
    int omitted = 0;
    int failedTurns = 0;
    for (const auto& value : questionResults) {
        const auto entry = value.toObject();
        if (entry.value("answerable").toBool() &&
            (entry.value("state").toString() == QStringLiteral("Failed") ||
             entry.value("state").toString() == QStringLiteral("timeout")))
            ++failedTurns;
        if (entry.value("omitted").toBool())
            ++omitted;
    }
    const int graphQueryCount = crossReferenceQuestions().size();

    QJsonObject summary{
        {"answerable_questions", answerableCount},
        {"answered_turns", citation.answeredTurns},
        {"refused_turns", citation.refusedTurns},
        {"failed_turns", failedTurns},
        {"omitted_answers", omitted},
        {"answer_omission_rate",
         answerableCount > 0 ? double(omitted) / answerableCount : 0.0},
        {"citation_attachment_rate",
         citation.citationAttachmentRate
             ? QJsonValue(*citation.citationAttachmentRate)
             : QJsonValue()},
        {"unknown_citation_id_rate",
         citation.unknownCitationIdRate
             ? QJsonValue(*citation.unknownCitationIdRate)
             : QJsonValue()},
        {"gold_page_cited_rate",
         answerableCount > 0
             ? double(std::count_if(questionResults.begin(),
                                    questionResults.end(),
                                    [](const QJsonValue& value) {
                                        return value.toObject()
                                            .value("gold_page_cited")
                                            .toBool();
                                    })) /
                   answerableCount
             : 0.0},
        {"graph_coverage_off",
         graphQueryCount > 0 ? double(offCovers) / graphQueryCount : 0.0},
        {"graph_coverage_on",
         graphQueryCount > 0 ? double(onCovers) / graphQueryCount : 0.0},
        {"graph_coverage_improvement",
         offCovers > 0 ? double(onCovers - offCovers) / offCovers
                       : (onCovers > 0 ? 1.0 : 0.0)},
    };

    QJsonObject report{
        {"schema_version", 1},
        {"report_kind", "real-pdf-eval"},
        {"status", "complete"},
        {"document",
         QJsonObject{
             {"path", QFileInfo(pdfPath).fileName()},
             {"sha256",
              QString::fromLatin1(QCryptographicHash::hash(
                                      [&]() {
                                          QFile file(pdfPath);
                                          if (!file.open(QIODevice::ReadOnly))
                                              return QByteArray();
                                          return file.readAll();
                                      }(),
                                      QCryptographicHash::Sha256)
                                      .toHex())},
             {"pages", current.key.pageCount},
             {"chunks", current.chunkCount},
         }},
        {"models", QJsonObject{{"endpoint", m_endpoint},
                               {"chat", m_chatModel},
                               {"embedding", m_embedModel}}},
        {"environment",
         QJsonObject{{"os", QSysInfo::prettyProductName()},
                     {"kernel_version", QSysInfo::kernelVersion()},
                     {"cpu_architecture", QSysInfo::currentCpuArchitecture()},
                     {"qt_version", QString::fromLatin1(qVersion())}}},
        {"ui_thread", QJsonObject{{"heartbeat_interval_ms", 10},
                                  {"indexing_max_gap_ms", indexingGapMs},
                                  {"indexing_samples", indexingSamples},
                                  {"qa_max_gap_ms", qaGapMs},
                                  {"qa_samples", qaSamples}}},
        {"questions", questionResults},
        {"citation_diagnostics", CitationDiagnostics::toJson(citation)},
        {"graph_expansion",
         QJsonObject{
             {"queries", graphQueries},
             {"query_count", graphQueryCount},
             {"coverage_off",
              graphQueryCount > 0 ? double(offCovers) / graphQueryCount : 0.0},
             {"coverage_on",
              graphQueryCount > 0 ? double(onCovers) / graphQueryCount : 0.0}}},
        {"summary", summary},
    };
    m_lastReport = report;
}

void TestRagRealEval::writeReport(const QJsonObject& report) {
    if (m_reportPath.isEmpty())
        return;
    QSaveFile file(m_reportPath);
    if (!file.open(QIODevice::WriteOnly)) {
        qWarning() << "cannot write report:" << file.errorString();
        return;
    }
    file.write(QJsonDocument(report).toJson(QJsonDocument::Indented));
    if (!file.commit())
        qWarning() << "report commit failed:" << file.errorString();
}

void TestRagRealEval::writeProgress(const QJsonArray& questions,
                                    qint64 lastLatencyMs) {
    if (m_reportPath.isEmpty())
        return;
    // Partial reports survive a watchdog timeout: a stalled run still shows
    // which questions completed and which one hung.
    writeReport(QJsonObject{
        {"schema_version", 1},
        {"report_kind", "real-pdf-eval"},
        {"status", "running"},
        {"questions", questions},
        {"last_latency_ms", lastLatencyMs},
    });
    qInfo().noquote()
        << QStringLiteral("progress: %1 questions").arg(questions.size());
}

void TestRagRealEval::realPdfEvaluation() {
    runEvaluation(m_pdfPath);
    const auto report = m_lastReport;

    writeReport(report);

    if (m_reportPath.isEmpty()) {
        const auto summary = report.value("summary").toObject();
        qInfo().noquote() << QJsonDocument(summary).toJson(
            QJsonDocument::Compact);
    }

    const auto summary = report.value("summary").toObject();
    // A refusal or an explicit "not found" answer is acceptable for the
    // unanswerable questions; the run only asserts that the pipeline finished.
    QCOMPARE(summary.value("failed_turns").toInt(), 0);
}

QTEST_MAIN(TestRagRealEval)
#include "test_rag_real_eval.moc"
