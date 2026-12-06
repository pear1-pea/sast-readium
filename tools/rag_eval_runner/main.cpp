// Offline batch runner for Ask PDF evaluation.
//
// It reuses the product's extraction, chunking, indexing, retrieval and
// context assembly without any window or UI, then writes one run_trace/v1 line
// per question. Gold annotations are read only here and are never passed into
// the chat request.

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QSaveFile>
#include <QSet>
#include <QSysInfo>
#include <QTextStream>
#include <QTimer>
#include <QUuid>

#include <cmath>
#include <cstdio>
#include <map>
#include <memory>

#include "EvalBuildRevision.h"
#include "rag/chat/ContextAssembler.h"
#include "rag/chat/OllamaChatProvider.h"
#include "rag/eval/RunTrace.h"
#include "rag/extract/PdfChunker.h"
#include "rag/extract/PdfTextExtractor.h"
#include "rag/index/RagIndexStore.h"
#include "rag/retrieve/EvidenceExpander.h"
#include "rag/retrieve/HybridRetriever.h"

namespace {

struct Options {
    QString datasetPath;
    QString outputPath;
    QString workDir;
    QString endpoint = QStringLiteral("http://127.0.0.1:11434");
    QString chatModel;
    int topK = 10;
    int timeoutMs = 120000;
    bool generate = true;
    QString dumpPagesDir;
    Rag::OllamaSamplingOptions sampling;
};

struct Case {
    QString caseId;
    QString docPath;
    QString question;
    QString corpusVersion;
    QString goldHash;
    /** Zero means "use the runner default". */
    int topK = 0;
    QVector<Rag::Eval::GoldAnchor> anchors;
};

struct DocState {
    Rag::PdfTextExtractionResult extraction;
    std::optional<Rag::Eval::StageTrace> extractionStage;
    std::optional<Rag::Eval::StageTrace> indexingStage;
    std::unique_ptr<Rag::RagIndexStore> store;
    QString error;
    bool indexed = false;
};

QUrl chatUrlFor(const QString& endpoint) {
    QUrl url(endpoint);
    url.setPath(QStringLiteral("/api/chat"));
    return url;
}

QByteArray httpGet(QNetworkAccessManager& manager, const QUrl& url, bool* ok) {
    *ok = false;
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::ManualRedirectPolicy);
    QNetworkReply* reply = manager.get(request);
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    timeout.start(3000);
    loop.exec();
    QByteArray body;
    if (reply->isFinished() && reply->error() == QNetworkReply::NoError &&
        reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() ==
            200) {
        body = reply->readAll();
        *ok = true;
    }
    reply->abort();
    reply->deleteLater();
    return body;
}

struct OllamaInfo {
    QString version;
    QString chatDigest;
};

OllamaInfo probeOllama(const QString& endpoint, const QString& model) {
    OllamaInfo info;
    QNetworkAccessManager manager;
    manager.setProxy(QNetworkProxy::NoProxy);
    QUrl base(endpoint);

    QUrl versionUrl = base;
    versionUrl.setPath(QStringLiteral("/api/version"));
    bool ok = false;
    const auto versionBody = httpGet(manager, versionUrl, &ok);
    if (ok)
        info.version = QJsonDocument::fromJson(versionBody)
                           .object()
                           .value("version")
                           .toString();

    QUrl tagsUrl = base;
    tagsUrl.setPath(QStringLiteral("/api/tags"));
    const auto tagsBody = httpGet(manager, tagsUrl, &ok);
    if (ok) {
        for (const auto& value : QJsonDocument::fromJson(tagsBody)
                                     .object()
                                     .value("models")
                                     .toArray()) {
            const auto entry = value.toObject();
            if (entry.value("name").toString() != model)
                continue;
            const QString tag = model.section(QLatin1Char(':'), -1).toLower();
            if (!entry.value("remote_host").toString().isEmpty() ||
                !entry.value("remote_model").toString().isEmpty() ||
                tag == QStringLiteral("cloud") ||
                tag.endsWith(QStringLiteral("-cloud")) ||
                entry.value("details").toObject().value("format").toString() !=
                    QStringLiteral("gguf"))
                break;
            info.chatDigest = entry.value("digest").toString();
            break;
        }
    }
    return info;
}

bool readDataset(const QString& path, QVector<Case>* cases, QString* error) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        *error = QStringLiteral("cannot open dataset: %1").arg(path);
        return false;
    }
    const QDir datasetDirectory = QFileInfo(path).absoluteDir();
    QSet<QString> caseIds;
    int lineNumber = 0;
    while (!file.atEnd()) {
        ++lineNumber;
        const QByteArray line = file.readLine().trimmed();
        if (line.isEmpty() || line.startsWith('#'))
            continue;
        QJsonParseError parseError;
        const auto document = QJsonDocument::fromJson(line, &parseError);
        if (parseError.error != QJsonParseError::NoError ||
            !document.isObject()) {
            *error = QStringLiteral("dataset line %1 is not a JSON object")
                         .arg(lineNumber);
            return false;
        }
        const auto object = document.object();
        Case item;
        item.caseId = object.value("case_id").toString();
        item.docPath = object.value("doc_path").toString();
        item.question = object.value("question").toString();
        item.corpusVersion = object.value("corpus_version").toString();
        if (item.caseId.trimmed().isEmpty() || item.docPath.isEmpty() ||
            item.question.trimmed().isEmpty()) {
            *error = QStringLiteral(
                         "dataset line %1 needs case_id, doc_path and question")
                         .arg(lineNumber);
            return false;
        }
        if (caseIds.contains(item.caseId)) {
            *error = QStringLiteral("dataset line %1 has a duplicate case_id")
                         .arg(lineNumber);
            return false;
        }
        caseIds.insert(item.caseId);
        item.docPath =
            QDir::cleanPath(datasetDirectory.absoluteFilePath(item.docPath));
        if (object.contains("top_k")) {
            item.topK = object.value("top_k").toInt();
            if (item.topK < 1) {
                *error =
                    QStringLiteral("dataset line %1 needs a positive top_k")
                        .arg(lineNumber);
                return false;
            }
        }
        const auto inputAnchors = object.value("anchors");
        if (!inputAnchors.isUndefined() && !inputAnchors.isArray()) {
            *error = QStringLiteral("dataset line %1 needs an anchors array")
                         .arg(lineNumber);
            return false;
        }
        const auto anchors = inputAnchors.toArray();
        item.goldHash = Rag::Eval::sha256(
            QJsonDocument(anchors).toJson(QJsonDocument::Compact));
        for (const auto& value : anchors) {
            const auto anchor = value.toObject();
            Rag::Eval::GoldAnchor gold;
            gold.pageIndex = anchor.value("page_index").toInt(-1);
            gold.charStart = anchor.value("char_start").toInt(0);
            gold.charLength = anchor.value("char_length").toInt(0);
            gold.pageTextHash = anchor.value("page_text_hash").toString();
            gold.exactText = anchor.value("exact_text").toString();
            if (const auto prefix = anchor.value("prefix"); prefix.isString())
                gold.prefix = prefix.toString();
            if (const auto suffix = anchor.value("suffix"); suffix.isString())
                gold.suffix = suffix.toString();
            gold.status = anchor.value("status").toString();
            item.anchors.append(gold);
        }
        cases->append(item);
    }
    if (cases->isEmpty()) {
        *error = QStringLiteral("dataset has no cases");
        return false;
    }
    return true;
}

Rag::Eval::GenerationTrace generateAnswer(const Options& options,
                                          const Rag::ChatRequest& request) {
    Rag::Eval::GenerationTrace result;
    result.invoked = true;
    result.estimatedInputTokens = request.estimatedInputTokens;
    Rag::OllamaChatProvider provider(options.chatModel,
                                     chatUrlFor(options.endpoint), 120000,
                                     45000, options.sampling);
    auto* task = provider.generate(request, nullptr);
    QEventLoop loop;
    bool done = false;
    auto finish = [&]() {
        if (done)
            return;
        done = true;
        loop.quit();
    };
    QObject::connect(
        task, &Rag::ChatTask::completed, &loop, [&](const QString& text) {
            result.rawOutput = text;
            if (text.trimmed().isEmpty())
                result.error = QStringLiteral("empty model output");
            finish();
        });
    QObject::connect(task, &Rag::ChatTask::failed, &loop,
                     [&](Rag::RagChatFailure, const QString& error) {
                         result.error = error;
                         finish();
                     });
    QObject::connect(task, &Rag::ChatTask::cancelled, &loop, [&]() {
        if (result.error.isEmpty())
            result.error = QStringLiteral("generation cancelled");
        finish();
    });
    QObject::connect(task, &Rag::ChatTask::requestUploaded, &loop,
                     [&]() { result.dispatched = true; });
    QObject::connect(task, &Rag::ChatTask::promptEvaluated, &loop,
                     [&](int tokens) { result.promptEvalTokens = tokens; });
    QObject::connect(task, &Rag::ChatTask::answerEvaluated, &loop,
                     [&](int tokens) { result.generatedTokens = tokens; });

    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, [&]() {
        result.error = QStringLiteral("generation timed out");
        task->cancel();
        finish();
    });

    QElapsedTimer timer;
    timer.start();
    task->start();
    if (!done) {
        timeout.start(options.timeoutMs);
        loop.exec();
    }
    result.latencyMs = timer.elapsed();
    delete task;
    return result;
}

QString newRunId() {
    // The run id also names a directory, so it cannot contain characters that
    // Windows rejects in paths (ISO 8601 uses colons in the time part).
    return QDateTime::currentDateTimeUtc().toString(
               QStringLiteral("yyyy-MM-ddTHH-mm-ssZ")) +
           "_" + QUuid::createUuid().toString(QUuid::WithoutBraces).left(6);
}

DocState& loadDocument(DocState* state, const Case& item,
                       const QString& indexDirectory,
                       const QString& dumpPagesDir) {
    // Cases sharing a PDF reuse one extraction and one index.
    if (state->indexed || !state->error.isEmpty())
        return *state;

    Rag::RagJobContext context;
    context.jobId = QStringLiteral("eval");
    QElapsedTimer timer;
    timer.start();
    state->extraction =
        Rag::PdfTextExtractor::extractFile(item.docPath, context);
    auto& extraction = state->extractionStage.emplace();
    extraction.latencyMs = timer.elapsed();
    for (const auto& page : state->extraction.pages) {
        extraction.ranges.append(Rag::Eval::SourceRanges{
            {}, {{page.pageIndex, 0, int(page.plainText.size()), {}}}});
    }
    if (!state->extraction.success || state->extraction.pages.isEmpty()) {
        state->error = state->extraction.error.isEmpty()
                           ? QStringLiteral("PDF extraction failed")
                           : state->extraction.error;
        return *state;
    }

    timer.restart();
    const auto chunks = Rag::PdfChunker::chunk(
        state->extraction.pages, state->extraction.document, context);
    if (chunks.isEmpty()) {
        state->error = QStringLiteral("PDF produced no chunks");
        return *state;
    }

    const QString hash = state->extraction.document.contentHash.left(12);
    const QString databasePath =
        QDir(indexDirectory).filePath(hash + QStringLiteral(".sqlite"));
    state->store = std::make_unique<Rag::RagIndexStore>();
    QString error;
    if (!state->store->open(databasePath, &error) ||
        !state->store->replaceDocument(state->extraction.document, chunks,
                                       Rag::PdfChunker::policyId(), &error)) {
        state->error =
            error.isEmpty() ? QStringLiteral("indexing failed") : error;
        state->store.reset();
        return *state;
    }
    auto& indexing = state->indexingStage.emplace();
    indexing.latencyMs = timer.elapsed();
    indexing.ranges.reserve(chunks.size());
    for (const auto& chunk : chunks)
        indexing.ranges.append(
            Rag::Eval::SourceRanges{chunk.id, chunk.locations});

    if (!dumpPagesDir.isEmpty()) {
        for (const auto& page : state->extraction.pages) {
            const QString name =
                QStringLiteral("%1-p%2.txt")
                    .arg(hash)
                    .arg(page.pageIndex, 4, 10, QLatin1Char('0'));
            QSaveFile pageFile(QDir(dumpPagesDir).filePath(name));
            const QByteArray text = page.plainText.toUtf8();
            if (!pageFile.open(QIODevice::WriteOnly) ||
                pageFile.write(text) != text.size() || !pageFile.commit()) {
                state->error = QStringLiteral("cannot write extracted page: %1")
                                   .arg(pageFile.fileName());
                return *state;
            }
        }
    }
    state->indexed = true;
    return *state;
}

Rag::Eval::RunTrace runCase(const Case& item, DocState& document, bool reused,
                            const Options& options, const QString& runId,
                            const Rag::Eval::Reproducibility& repro) {
    const int topK = item.topK > 0 ? item.topK : options.topK;
    const Rag::EvidenceExpansion expansion;
    const Rag::ChatBudget budget;
    Rag::Eval::RunTrace trace;
    trace.caseId = item.caseId;
    trace.runId = runId;
    trace.documentHash = document.extraction.document.contentHash;
    trace.questionHash = Rag::Eval::sha256(item.question.toUtf8());
    trace.goldHash = item.goldHash;
    trace.corpusVersion = item.corpusVersion;
    trace.reproducibility = repro;
    trace.reproducibility.contextWindowTokens = budget.contextWindowTokens;
    trace.retrievalConfig = QJsonObject{
        {"mode", "lexical"},
        {"top_k", topK},
        {"chunk_policy", Rag::PdfChunker::policyId()},
        {"expansion",
         QJsonObject{{"neighbor_radius", expansion.neighborRadius},
                     {"max_characters", expansion.maxCharacters},
                     {"allow_adjacent_page", expansion.allowAdjacentPage}}},
        {"context",
         QJsonObject{{"num_ctx", budget.contextWindowTokens},
                     {"max_output_tokens", budget.maxOutputTokens},
                     {"token_safety_margin", budget.tokenSafetyMargin},
                     {"max_evidence_characters", budget.maxEvidenceCharacters},
                     {"max_history_turns", budget.maxHistoryTurns}}}};

    const auto& pages = document.extraction.pages;
    trace.coverage = Rag::Eval::validateAnchors(pages, item.anchors);
    auto recordCoverage = [&](auto& stage) {
        if (stage)
            stage->spanCoverage =
                Rag::Eval::spanCoverage(pages, trace.coverage, stage->ranges);
    };
    trace.stages.extraction = document.extractionStage;
    trace.stages.indexing = document.indexingStage;
    for (auto* stage : {&trace.stages.extraction, &trace.stages.indexing}) {
        if (reused && *stage) {
            (*stage)->reused = true;
            (*stage)->latencyMs.reset();
        }
        recordCoverage(*stage);
    }
    if (!document.indexed) {
        trace.caseError = document.error;
        return trace;
    }

    auto recordEvidence = [&](auto& stage,
                              const QVector<Rag::RagEvidence>& evidence,
                              std::optional<qint64> latencyMs) {
        stage = Rag::Eval::StageTrace{
            Rag::Eval::evidenceRanges(evidence, trace.documentHash), latencyMs,
            std::nullopt, false};
        recordCoverage(stage);
    };
    Rag::RagCancellationToken cancel;
    Rag::HybridRetriever retriever{QString()};
    QElapsedTimer timer;
    timer.start();
    const auto hits = retriever.retrieve(
        *document.store, document.extraction.document, item.question, topK,
        nullptr, cancel, &trace.caseError);
    recordEvidence(trace.stages.retrieval, hits, timer.elapsed());
    if (!trace.caseError.isEmpty())
        return trace;

    timer.restart();
    const auto expanded = Rag::EvidenceExpander::expand(
        hits, *document.store, document.extraction.document, expansion,
        &trace.caseError);
    recordEvidence(trace.stages.expansion, expanded, timer.elapsed());
    if (!trace.caseError.isEmpty())
        return trace;

    timer.restart();
    const auto request = Rag::ContextAssembler::assembleBudgeted(
        item.question, expanded, {}, budget);
    recordEvidence(trace.stages.assembly, request.evidence, timer.elapsed());
    trace.generation.estimatedInputTokens = request.estimatedInputTokens;
    if (options.generate)
        trace.generation = generateAnswer(options, request);
    if (trace.generation.dispatched) {
        recordEvidence(trace.stages.sent, request.evidence, std::nullopt);
        trace.coverage.spanCoverage = trace.stages.sent->spanCoverage;
        for (const auto& evidence : request.evidence)
            trace.sentEvidence.append(Rag::Eval::makeSentEvidence(evidence));
        trace.citationAudit = Rag::Eval::auditCitations(
            trace.generation.rawOutput, request.evidence, trace.documentHash);
    }
    return trace;
}

}  // namespace

int main(int argc, char* argv[]) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("rag_eval_runner"));

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("Batch Ask PDF evaluation and run_trace/v1 export"));
    parser.addHelpOption();
    const QCommandLineOption datasetOption(
        QStringList{QStringLiteral("d"), QStringLiteral("dataset")},
        QStringLiteral("JSONL cases file"), QStringLiteral("path"));
    const QCommandLineOption outputOption(
        QStringList{QStringLiteral("o"), QStringLiteral("out")},
        QStringLiteral("JSONL trace output"), QStringLiteral("path"));
    const QCommandLineOption workDirOption(
        QStringLiteral("work-dir"),
        QStringLiteral("Directory for temporary indexes"),
        QStringLiteral("path"));
    const QCommandLineOption endpointOption(
        QStringLiteral("endpoint"), QStringLiteral("Local Ollama base URL"),
        QStringLiteral("url"), QStringLiteral("http://127.0.0.1:11434"));
    const QCommandLineOption modelOption(
        QStringLiteral("model"), QStringLiteral("Installed local chat model"),
        QStringLiteral("name"));
    const QCommandLineOption topKOption(
        QStringLiteral("top-k"), QStringLiteral("Retrieved chunks per case"),
        QStringLiteral("n"), QStringLiteral("10"));
    const QCommandLineOption noLlmOption(
        QStringLiteral("no-llm"),
        QStringLiteral("Skip generation and export retrieval traces only"));
    const QCommandLineOption temperatureOption(
        QStringLiteral("temperature"), QStringLiteral("Sampling temperature"),
        QStringLiteral("value"));
    const QCommandLineOption seedOption(QStringLiteral("seed"),
                                        QStringLiteral("Sampling seed"),
                                        QStringLiteral("n"));
    const QCommandLineOption timeoutOption(
        QStringLiteral("timeout-ms"), QStringLiteral("Generation timeout"),
        QStringLiteral("ms"), QStringLiteral("120000"));
    const QCommandLineOption dumpPagesOption(
        QStringLiteral("dump-pages"),
        QStringLiteral("Write each extracted page's text to this directory"),
        QStringLiteral("dir"));
    parser.addOption(datasetOption);
    parser.addOption(outputOption);
    parser.addOption(workDirOption);
    parser.addOption(endpointOption);
    parser.addOption(modelOption);
    parser.addOption(topKOption);
    parser.addOption(noLlmOption);
    parser.addOption(temperatureOption);
    parser.addOption(seedOption);
    parser.addOption(timeoutOption);
    parser.addOption(dumpPagesOption);
    parser.process(app);

    if (!parser.isSet(datasetOption) || !parser.isSet(outputOption)) {
        QTextStream(stderr)
            << "--dataset and --out are required. See --help.\n";
        return 2;
    }

    Options options;
    options.datasetPath = parser.value(datasetOption);
    options.outputPath = parser.value(outputOption);
    options.endpoint = parser.value(endpointOption);
    options.chatModel = parser.value(modelOption);
    options.topK = parser.value(topKOption).toInt();
    if (options.topK < 1) {
        QTextStream(stderr) << "--top-k must be a positive integer\n";
        return 2;
    }
    options.generate = !parser.isSet(noLlmOption);
    options.timeoutMs = qMax(1000, parser.value(timeoutOption).toInt());
    options.dumpPagesDir = parser.value(dumpPagesOption);
    if (parser.isSet(temperatureOption)) {
        bool ok = false;
        const double value = parser.value(temperatureOption).toDouble(&ok);
        if (!ok || !std::isfinite(value) || value < 0) {
            QTextStream(stderr)
                << "--temperature must be a finite non-negative number\n";
            return 2;
        }
        options.sampling.temperature = value;
    }
    if (parser.isSet(seedOption)) {
        bool ok = false;
        const int value = parser.value(seedOption).toInt(&ok);
        if (!ok) {
            QTextStream(stderr) << "--seed must be an integer\n";
            return 2;
        }
        options.sampling.seed = value;
    }
    if (options.generate && options.chatModel.isEmpty()) {
        QTextStream(stderr) << "--model is required unless --no-llm is set\n";
        return 2;
    }

    QVector<Case> cases;
    QString error;
    if (!readDataset(options.datasetPath, &cases, &error)) {
        QTextStream(stderr) << error << '\n';
        return 2;
    }

    Rag::Eval::Reproducibility repro;
    repro.gitCommit = QString::fromLatin1(Rag::Eval::kBuildGitCommit);
    if (Rag::Eval::kBuildSourceDirty >= 0)
        repro.sourceDirty = bool(Rag::Eval::kBuildSourceDirty);
    repro.osArch = QSysInfo::productType() + QLatin1Char('-') +
                   QSysInfo::currentCpuArchitecture();
    repro.embeddingModelDigest = QStringLiteral("disabled");
    if (options.generate) {
        QUrl endpoint(options.endpoint);
        if (!endpoint.isValid() ||
            (endpoint.scheme() != QStringLiteral("http") &&
             endpoint.scheme() != QStringLiteral("https")) ||
            !QHostAddress(endpoint.host()).isLoopback() ||
            !endpoint.userInfo().isEmpty() || endpoint.hasQuery() ||
            endpoint.hasFragment()) {
            QTextStream(stderr)
                << "--endpoint must be a numeric loopback HTTP(S) URL\n";
            return 2;
        }
        if (!options.chatModel.section(QLatin1Char('/'), -1)
                 .contains(QLatin1Char(':')))
            options.chatModel += QStringLiteral(":latest");
        const auto info = probeOllama(options.endpoint, options.chatModel);
        if (info.chatDigest.isEmpty() || info.version.isEmpty()) {
            QTextStream(stderr) << "Cannot verify the local Ollama version and "
                                   "installed GGUF model tag\n";
            return 2;
        }
        repro.chatModel = options.chatModel;
        repro.ollamaVersion = info.version;
        repro.chatModelDigest = info.chatDigest;
        repro.sampling.temperature = options.sampling.temperature;
        repro.sampling.seed = options.sampling.seed;
    } else {
        repro.chatModelDigest = QStringLiteral("disabled");
    }

    const QString runId = newRunId();
    options.workDir = parser.isSet(workDirOption)
                          ? parser.value(workDirOption)
                          : QDir(QDir::tempPath())
                                .filePath(QStringLiteral("readium-rag-eval"));
    const QString indexDirectory =
        QDir(options.workDir).filePath(QStringLiteral("run-") + runId);
    if (!QDir().mkpath(indexDirectory)) {
        QTextStream(stderr) << "cannot create " << indexDirectory << '\n';
        return 2;
    }

    if (!options.dumpPagesDir.isEmpty() &&
        !QDir().mkpath(options.dumpPagesDir)) {
        QTextStream(stderr) << "cannot create " << options.dumpPagesDir << '\n';
        return 2;
    }
    QLockFile outputLock(options.outputPath + QStringLiteral(".lock"));
    outputLock.setStaleLockTime(0);
    if (!outputLock.tryLock()) {
        QTextStream(stderr)
            << "cannot lock trace output: " << options.outputPath << '\n';
        return 2;
    }
    if (QFileInfo::exists(options.outputPath)) {
        QTextStream(stderr)
            << "trace output already exists: " << options.outputPath << '\n';
        return 2;
    }
    QSaveFile output(options.outputPath);
    if (!output.open(QIODevice::WriteOnly)) {
        QTextStream(stderr) << "cannot write " << options.outputPath << '\n';
        return 2;
    }

    std::map<QString, DocState> documents;
    int failures = 0;
    for (const auto& item : cases) {
        auto [slot, inserted] = documents.try_emplace(item.docPath);
        auto& document = slot->second;
        if (inserted)
            loadDocument(&document, item, indexDirectory, options.dumpPagesDir);
        const auto trace =
            runCase(item, document, !inserted, options, runId, repro);
        if (!trace.caseError.isEmpty() || !trace.generation.error.isEmpty())
            ++failures;
        const auto bytes =
            QJsonDocument(trace.toJson()).toJson(QJsonDocument::Compact) + '\n';
        if (output.write(bytes) != bytes.size()) {
            QTextStream(stderr)
                << "cannot write " << options.outputPath << '\n';
            return 2;
        }
    }
    if (!output.commit()) {
        QTextStream(stderr) << "cannot finalize " << options.outputPath << '\n';
        return 2;
    }
    QTextStream(stderr) << "cases=" << cases.size()
                        << " with_errors=" << failures
                        << " traces=" << options.outputPath << '\n';
    return failures == 0 ? 0 : 1;
}
