#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QTemporaryDir>
#include <QTextStream>
#include <QTimer>
#include <QUrl>

#include <cmath>
#include <limits>
#include <memory>

#include "rag/chat/ChatProvider.h"
#include "rag/chat/ContextAssembler.h"
#include "rag/chat/OllamaChatProvider.h"
#include "rag/config/RagSettings.h"
#include "rag/domain/RagTypes.h"
#include "rag/embedding/EmbeddingIdentityResolver.h"
#include "rag/embedding/OllamaEmbeddingProvider.h"
#include "rag/extract/PdfChunker.h"
#include "rag/extract/PdfTextExtractor.h"
#include "rag/index/RagIndexStore.h"
#include "rag/retrieve/EvidenceExpander.h"
#include "rag/retrieve/HybridRetriever.h"
#include "rag/retrieve/LexicalRetriever.h"

using namespace Rag;

namespace {

constexpr int kContextWindow = 16384;
constexpr int kExpansionMaxCharacters = 2400;
// A page below this many trimmed characters is treated as not text-extractable.
// This is a text-presence check, not an OCR-quality judgement.
constexpr int kMinUsablePageChars = 20;

struct CorpusDocument {
    QString id;
    QString title;
    QString filename;
    QString sourceUrl;
    QString sha256;
    QString license;
    int pageCount = 0;
};

struct EvidenceAnnotation {
    QString id;
    int pageIndex = -1;
    QString pageLabel;
    QString quote;
    QString role;
    QVector<QRectF> rects;
    QSizeF pageSize;
};

struct SourceAnchor {
    int pageIndex = -1;
    QVector<QRectF> rects;
    QSizeF pageSize;
};

struct QuestionAnnotation {
    QString id;
    QString documentId;
    QString category;
    QString question;
    QString answerability;
    QString extractionExpectation;
    QVector<EvidenceAnnotation> requiredEvidence;
    QStringList expectedAnswerPoints;
    QVector<int> expectedPages;
    QVector<int> sourcePages;
    SourceAnchor sourceAnchor;
    QString notes;
};

struct MappingResult {
    bool ok = false;
    int start = 0;
    int length = 0;
    int matches = 0;
    QVector<QRectF> rects;
    double rectDistance = 0.0;
    QString error;
};

struct Options {
    QString corpusPath;
    QString annotationsPath;
    QString corpusDir;
    QString outputPath;
    QString workDir;
    QString questionId;
    QString mode = QStringLiteral("retrieval");
    QString retrievalMode = QStringLiteral("hybrid");
    QString endpoint = QStringLiteral("http://127.0.0.1:11435");
    QString embedModel = QStringLiteral("bge-m3:latest");
    QString chatModel = QStringLiteral("qwen2.5:3b");
    int topK = 5;
    int embedTimeoutMs = 180000;
    bool reuseIndex = false;
    bool manualEvidence = false;
    QString rankingPolicy = QStringLiteral("production");
    bool expandEvidence = true;
    bool dedupOnly = false;
};

QString sha256File(const QString& path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(&file);
    return QString::fromLatin1(hash.result().toHex());
}

QJsonArray rectsJson(const QVector<QRectF>& rects) {
    QJsonArray result;
    for (const QRectF& rect : rects) {
        result.append(
            QJsonArray{rect.x(), rect.y(), rect.width(), rect.height()});
    }
    return result;
}

QJsonArray locationsJson(const QVector<ChunkPageLocation>& locations) {
    QJsonArray result;
    for (const auto& location : locations) {
        result.append(
            QJsonObject{{"page_index", location.pageIndex},
                        {"char_start", location.charStart},
                        {"char_length", location.charLength},
                        {"rects", rectsJson(location.boundingRects)}});
    }
    return result;
}

QJsonObject evidenceJson(const RagEvidence& item) {
    return QJsonObject{{"chunk_id", item.chunkId},
                       {"document_hash", item.documentHash},
                       {"page_start", item.pageStart},
                       {"page_end", item.pageEnd},
                       {"section", item.sectionPath},
                       {"rank", item.rank},
                       {"lexical_score", item.lexicalScore},
                       {"vector_score", item.vectorScore},
                       {"rerank_score", item.rerankScore},
                       {"final_score", item.finalScore},
                       {"text", item.text},
                       {"locations", locationsJson(item.locations)}};
}

QJsonArray evidenceArrayJson(const QVector<RagEvidence>& evidence) {
    QJsonArray result;
    for (const auto& item : evidence) {
        result.append(evidenceJson(item));
    }
    return result;
}

QJsonArray chunksJson(const QVector<PdfChunk>& chunks) {
    QJsonArray result;
    for (const auto& chunk : chunks) {
        result.append(
            QJsonObject{{"chunk_id", chunk.id},
                        {"chunk_hash", chunk.chunkHash},
                        {"page_start", chunk.pageStart},
                        {"page_end", chunk.pageEnd},
                        {"char_start", chunk.charStart},
                        {"char_length", chunk.charLength},
                        {"section", chunk.sectionPath},
                        {"text", chunk.text},
                        {"locations", locationsJson(chunk.locations)}});
    }
    return result;
}

QVector<QRectF> textRects(const PdfPageText& page, int start, int length) {
    QVector<QRectF> rects;
    const int end = start + length;
    for (const auto& box : page.textBoxes) {
        const int boxEnd = box.charStart + box.charLength;
        if (boxEnd <= start || box.charStart >= end) {
            continue;
        }
        if (box.boundingRect.isValid() && box.boundingRect.width() > 0 &&
            box.boundingRect.height() > 0) {
            rects.append(box.boundingRect);
        }
    }
    // Keep distinct line boxes rather than one box that covers unrelated text.
    QVector<QRectF> grouped;
    for (const QRectF& rect : rects) {
        bool merged = false;
        for (QRectF& existing : grouped) {
            if (qAbs(existing.center().y() - rect.center().y()) <= 2.0) {
                existing = existing.united(rect);
                merged = true;
                break;
            }
        }
        if (!merged) {
            grouped.append(rect);
        }
    }
    return grouped;
}

double rectDistance(const QVector<QRectF>& left, const QVector<QRectF>& right) {
    if (right.isEmpty()) {
        return 0.0;
    }
    double total = 0.0;
    for (const QRectF& expected : right) {
        double best = std::numeric_limits<double>::max();
        for (const QRectF& actual : left) {
            const QPointF delta = actual.center() - expected.center();
            best = qMin(best, std::hypot(delta.x(), delta.y()));
        }
        total += best;
    }
    return total / right.size();
}

MappingResult mapQuote(const PdfPageText& page,
                       const EvidenceAnnotation& evidence) {
    MappingResult result;
    if (evidence.quote.isEmpty()) {
        result.error = QStringLiteral("quote is empty");
        return result;
    }
    QVector<int> starts;
    int from = 0;
    while (true) {
        const int at = page.plainText.indexOf(evidence.quote, from);
        if (at < 0) {
            break;
        }
        starts.append(at);
        from = at + qMax(1, evidence.quote.size());
    }
    result.matches = starts.size();
    if (starts.isEmpty()) {
        result.error = QStringLiteral("quote not found in extracted page text");
        return result;
    }
    if (starts.size() > 1 && evidence.rects.isEmpty()) {
        result.error = QStringLiteral(
            "quote matches multiple times and no rect disambiguation is "
            "available");
        return result;
    }
    int bestStart = starts.first();
    double bestDistance = std::numeric_limits<double>::max();
    QVector<QRectF> bestRects;
    for (int start : starts) {
        const auto rects = textRects(page, start, int(evidence.quote.size()));
        const double distance = rectDistance(rects, evidence.rects);
        if (distance < bestDistance) {
            bestDistance = distance;
            bestStart = start;
            bestRects = rects;
        }
    }
    if (bestDistance > 24.0) {
        result.error = QStringLiteral(
            "quote rect is not close enough to the mapped text boxes");
        return result;
    }
    result.ok = true;
    result.start = bestStart;
    result.length = int(evidence.quote.size());
    result.rects = bestRects;
    result.rectDistance = bestDistance;
    return result;
}

QSet<int> coveredPositions(const QVector<RagEvidence>& evidence,
                           const QString& documentHash, int page) {
    QSet<int> positions;
    for (const auto& item : evidence) {
        if (item.documentHash != documentHash) {
            continue;
        }
        for (const auto& location : item.locations) {
            if (location.pageIndex != page) {
                continue;
            }
            for (int i = 0; i < location.charLength; ++i) {
                positions.insert(location.charStart + i);
            }
        }
    }
    return positions;
}

struct StructureEvidence {
    int pageIndex = -1;
    int start = 0;
    int length = 0;
};

double requiredRecall(const QVector<StructureEvidence>& required,
                      const QVector<MappingResult>& mappings,
                      const QVector<RagEvidence>& evidence,
                      const QVector<PdfPageText>& pages,
                      const QString& documentHash) {
    if (required.isEmpty()) {
        return 0.0;
    }
    int coveredCount = 0;
    for (int i = 0; i < required.size(); ++i) {
        if (!mappings[i].ok || required[i].pageIndex < 0 ||
            required[i].pageIndex >= pages.size()) {
            continue;
        }
        const auto covered =
            coveredPositions(evidence, documentHash, required[i].pageIndex);
        bool found = true;
        const auto& text = pages[required[i].pageIndex].plainText;
        for (int j = 0; j < mappings[i].length; ++j) {
            const int offset = mappings[i].start + j;
            if (offset < 0 || offset >= text.size()) {
                found = false;
                break;
            }
            if (!text.at(offset).isSpace() && !covered.contains(offset)) {
                found = false;
                break;
            }
        }
        if (found) {
            ++coveredCount;
        }
    }
    return double(coveredCount) / required.size();
}

QJsonObject mappingJson(const MappingResult& mapping) {
    return QJsonObject{{"ok", mapping.ok},
                       {"char_start", mapping.start},
                       {"char_length", mapping.length},
                       {"matches", mapping.matches},
                       {"rects", rectsJson(mapping.rects)},
                       {"rect_distance", mapping.rectDistance},
                       {"error", mapping.error}};
}

QString modelDigest(const QString& endpoint, const QString& model) {
    if (endpoint.isEmpty() || model.isEmpty()) {
        return {};
    }
    QNetworkAccessManager manager;
    manager.setProxy(QNetworkProxy::NoProxy);
    QNetworkRequest request(QUrl(endpoint + QStringLiteral("/api/tags")));
    QNetworkReply* reply = manager.get(request);
    QEventLoop loop;
    QTimer::singleShot(5000, &loop, &QEventLoop::quit);
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();
    const QByteArray data = reply->isOpen() ? reply->readAll() : QByteArray();
    reply->deleteLater();
    const QJsonArray models = QJsonDocument::fromJson(data)
                                  .object()
                                  .value(QStringLiteral("models"))
                                  .toArray();
    for (const auto& value : models) {
        const auto item = value.toObject();
        QString name = item.value(QStringLiteral("name")).toString();
        if (name.isEmpty()) {
            name = item.value(QStringLiteral("model")).toString();
        }
        if (name == model) {
            return item.value(QStringLiteral("digest")).toString();
        }
    }
    return {};
}

QString gitOutput(const QStringList& arguments) {
    QProcess process;
    process.setProgram(QStringLiteral("git"));
    process.setArguments(arguments);
    process.start();
    if (!process.waitForStarted(1000) || !process.waitForFinished(3000)) {
        return {};
    }
    return QString::fromUtf8(process.readAllStandardOutput()).trimmed();
}

QJsonObject configJson(const Options& options, const QString& extractorPolicy,
                       const QString& chunkerPolicy,
                       const RagEmbeddingIdentity& identity,
                       const QString& pdfHash, const QString& corpusHash,
                       const QString& annotationsHash) {
    QJsonObject config{
        {"git_revision",
         gitOutput({QStringLiteral("rev-parse"), QStringLiteral("HEAD")})},
        {"git_dirty",
         !gitOutput({QStringLiteral("status"), QStringLiteral("--porcelain")})
              .isEmpty()},
        {"qt_version", QString::fromLatin1(qVersion())},
        {"ollama_endpoint", options.endpoint},
        {"embed_model", options.embedModel},
        {"chat_model", options.chatModel},
        {"embedding_model", identity.model},
        {"embedding_revision", identity.revision},
        {"embedding_policy", identity.policy},
        {"embedding_dimension", identity.dimension},
        {"extractor_policy", extractorPolicy},
        {"chunker_policy", chunkerPolicy},
        {"top_k", options.topK},
        {"retrieval_mode", options.retrievalMode},
        {"reuse_index", options.reuseIndex},
        {"embed_timeout_ms", options.embedTimeoutMs},
        {"manual_evidence", options.manualEvidence},
        {"ranking_policy", options.rankingPolicy},
        {"expand_evidence", options.expandEvidence},
        {"dedup_only", options.dedupOnly},
        {"context_window_tokens", kContextWindow},
        {"expansion_max_characters", kExpansionMaxCharacters},
        {"pdf_sha256", pdfHash},
        {"corpus_manifest_sha256", corpusHash},
        {"annotations_sha256", annotationsHash}};
    return config;
}

bool loadCorpus(const QString& path, QVector<CorpusDocument>* documents,
                QString* error) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        *error = file.errorString();
        return false;
    }
    QJsonParseError parseError;
    const auto json = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !json.isObject()) {
        *error = QStringLiteral("invalid corpus JSON");
        return false;
    }
    const auto root = json.object();
    if (root.value(QStringLiteral("schema_version")).toInt() != 2) {
        *error = QStringLiteral("unsupported corpus schema");
        return false;
    }
    for (const auto& value :
         root.value(QStringLiteral("documents")).toArray()) {
        const auto object = value.toObject();
        CorpusDocument document;
        document.id = object.value(QStringLiteral("document_id")).toString();
        document.title = object.value(QStringLiteral("title")).toString();
        document.filename = object.value(QStringLiteral("filename")).toString();
        document.sourceUrl =
            object.value(QStringLiteral("source_url")).toString();
        document.sha256 = object.value(QStringLiteral("sha256")).toString();
        document.license = object.value(QStringLiteral("license")).toString();
        document.pageCount = object.value(QStringLiteral("page_count")).toInt();
        if (document.id.isEmpty() || document.filename.isEmpty() ||
            document.sha256.size() != 64 || document.pageCount <= 0) {
            *error = QStringLiteral("invalid corpus document entry");
            return false;
        }
        documents->append(document);
    }
    return !documents->isEmpty();
}

bool loadQuestion(const QString& path, const QString& corpusId,
                  const QString& requestedQuestion,
                  QuestionAnnotation* question, QString* error) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        *error = file.errorString();
        return false;
    }
    QJsonParseError parseError;
    const auto json = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !json.isObject()) {
        *error = QStringLiteral("invalid annotations JSON");
        return false;
    }
    const auto root = json.object();
    if (root.value(QStringLiteral("schema_version")).toInt() != 2) {
        *error = QStringLiteral("unsupported annotations schema");
        return false;
    }
    if (root.value(QStringLiteral("corpus_id")).toString() != corpusId) {
        *error = QStringLiteral("annotations corpus_id does not match corpus");
        return false;
    }
    const auto geometry = root.value(QStringLiteral("geometry")).toObject();
    if (geometry.value(QStringLiteral("unit")).toString() !=
            QStringLiteral("pdf point (1/72 inch)") ||
        geometry.value(QStringLiteral("origin")).toString() !=
            QStringLiteral("top-left")) {
        *error = QStringLiteral("unsupported geometry convention");
        return false;
    }
    QSet<QString> questionIds;
    QSet<QString> evidenceIds;
    const auto questions = root.value(QStringLiteral("questions")).toArray();
    QJsonObject selected;
    for (const auto& value : questions) {
        const auto object = value.toObject();
        const QString id =
            object.value(QStringLiteral("question_id")).toString();
        if (id.isEmpty() || questionIds.contains(id)) {
            *error = QStringLiteral("missing or duplicate question id");
            return false;
        }
        questionIds.insert(id);
        for (const auto& evidenceValue :
             object.value(QStringLiteral("required_evidence")).toArray()) {
            const QString evidenceId = evidenceValue.toObject()
                                           .value(QStringLiteral("evidence_id"))
                                           .toString();
            if (evidenceId.isEmpty() || evidenceIds.contains(evidenceId)) {
                *error = QStringLiteral("missing or duplicate evidence id");
                return false;
            }
            evidenceIds.insert(evidenceId);
        }
        if ((requestedQuestion.isEmpty() && selected.isEmpty()) ||
            id == requestedQuestion) {
            selected = object;
        }
    }
    if (selected.isEmpty()) {
        *error = requestedQuestion.isEmpty()
                     ? QStringLiteral("annotations contain no questions")
                     : QStringLiteral("requested question not found");
        return false;
    }
    question->id = selected.value(QStringLiteral("question_id")).toString();
    question->documentId =
        selected.value(QStringLiteral("document_id")).toString();
    question->category = selected.value(QStringLiteral("category")).toString();
    question->question = selected.value(QStringLiteral("question")).toString();
    question->answerability =
        selected.value(QStringLiteral("answerability")).toString();
    question->extractionExpectation =
        selected.value(QStringLiteral("extraction_expectation")).toString();
    if ((question->answerability != QStringLiteral("answerable") &&
         question->answerability != QStringLiteral("unanswerable")) ||
        (question->extractionExpectation != QStringLiteral("supported") &&
         question->extractionExpectation != QStringLiteral("partial") &&
         question->extractionExpectation != QStringLiteral("unsupported"))) {
        *error =
            QStringLiteral("invalid answerability or extraction expectation");
        return false;
    }
    question->notes = selected.value(QStringLiteral("notes")).toString();
    for (const auto& value :
         selected.value(QStringLiteral("expected_answer_points")).toArray()) {
        question->expectedAnswerPoints.append(value.toString());
    }
    for (const auto& value :
         selected.value(QStringLiteral("expected_pages")).toArray()) {
        question->expectedPages.append(value.toInt());
    }
    for (const auto& value :
         selected.value(QStringLiteral("source_pages")).toArray()) {
        question->sourcePages.append(value.toInt(-1));
    }
    if (selected.contains(QStringLiteral("source_anchor"))) {
        const auto anchor =
            selected.value(QStringLiteral("source_anchor")).toObject();
        question->sourceAnchor.pageIndex =
            anchor.value(QStringLiteral("pdf_page_index")).toInt(-1);
        const auto pageSize =
            anchor.value(QStringLiteral("page_size_pdf_points")).toArray();
        if (pageSize.size() != 2) {
            *error = QStringLiteral("source anchor is missing page size");
            return false;
        }
        question->sourceAnchor.pageSize =
            QSizeF(pageSize[0].toDouble(), pageSize[1].toDouble());
        if (question->sourceAnchor.pageSize.width() <= 0 ||
            question->sourceAnchor.pageSize.height() <= 0) {
            *error = QStringLiteral("source anchor page size must be positive");
            return false;
        }
        for (const auto& rectValue :
             anchor.value(QStringLiteral("rects_pdf_points")).toArray()) {
            const auto rect = rectValue.toArray();
            if (rect.size() != 4) {
                *error =
                    QStringLiteral("source anchor rect must have four values");
                return false;
            }
            const QRectF valueRect(rect[0].toDouble(), rect[1].toDouble(),
                                   rect[2].toDouble(), rect[3].toDouble());
            if (valueRect.width() <= 0 || valueRect.height() <= 0 ||
                valueRect.x() < 0 || valueRect.y() < 0 ||
                valueRect.right() >
                    question->sourceAnchor.pageSize.width() + 1.0 ||
                valueRect.bottom() >
                    question->sourceAnchor.pageSize.height() + 1.0) {
                *error =
                    QStringLiteral("source anchor rect is outside the page");
                return false;
            }
            question->sourceAnchor.rects.append(valueRect);
        }
    }
    for (const auto& value :
         selected.value(QStringLiteral("required_evidence")).toArray()) {
        const auto object = value.toObject();
        EvidenceAnnotation evidence;
        evidence.id = object.value(QStringLiteral("evidence_id")).toString();
        evidence.pageIndex =
            object.value(QStringLiteral("pdf_page_index")).toInt(-1);
        evidence.pageLabel =
            object.value(QStringLiteral("page_label")).toString();
        if (!evidence.pageLabel.isEmpty()) {
            const QRegularExpression label(
                QStringLiteral("^p\\. ([0-9]+) of PDF$"));
            const auto match = label.match(evidence.pageLabel);
            if (!match.hasMatch() ||
                match.captured(1).toInt() != evidence.pageIndex + 1) {
                *error = QStringLiteral(
                    "page_label does not match pdf_page_index+1");
                return false;
            }
        }
        evidence.quote = object.value(QStringLiteral("quote")).toString();
        evidence.role = object.value(QStringLiteral("role")).toString();
        const auto pageSize =
            object.value(QStringLiteral("page_size_pdf_points")).toArray();
        if (pageSize.size() != 2) {
            *error = QStringLiteral("evidence is missing page size");
            return false;
        }
        evidence.pageSize =
            QSizeF(pageSize[0].toDouble(), pageSize[1].toDouble());
        if (evidence.pageSize.width() <= 0 || evidence.pageSize.height() <= 0) {
            *error = QStringLiteral("evidence page size must be positive");
            return false;
        }
        for (const auto& rectValue :
             object.value(QStringLiteral("rects_pdf_points")).toArray()) {
            const auto rect = rectValue.toArray();
            if (rect.size() != 4) {
                *error = QStringLiteral("evidence rect must have four values");
                return false;
            }
            const QRectF valueRect(rect[0].toDouble(), rect[1].toDouble(),
                                   rect[2].toDouble(), rect[3].toDouble());
            if (valueRect.width() <= 0 || valueRect.height() <= 0 ||
                valueRect.x() < 0 || valueRect.y() < 0 ||
                valueRect.right() > evidence.pageSize.width() + 1.0 ||
                valueRect.bottom() > evidence.pageSize.height() + 1.0) {
                *error = QStringLiteral("evidence rect is outside the page");
                return false;
            }
            evidence.rects.append(valueRect);
        }
        if (question->extractionExpectation == QStringLiteral("supported") &&
            evidence.quote.isEmpty()) {
            *error = QStringLiteral("supported evidence quote is empty");
            return false;
        }
        question->requiredEvidence.append(evidence);
    }
    const bool unsupported =
        question->extractionExpectation == QStringLiteral("unsupported");
    if (question->answerability == QStringLiteral("answerable")) {
        if (unsupported) {
            if (!question->requiredEvidence.isEmpty()) {
                *error = QStringLiteral(
                    "unsupported question must not carry required evidence");
                return false;
            }
            if (question->sourcePages.isEmpty() ||
                question->sourceAnchor.pageIndex < 0 ||
                question->sourceAnchor.rects.isEmpty()) {
                *error = QStringLiteral(
                    "unsupported question needs source_pages and "
                    "source_anchor");
                return false;
            }
            if (!question->sourcePages.contains(
                    question->sourceAnchor.pageIndex)) {
                *error = QStringLiteral(
                    "source anchor page is not listed in source_pages");
                return false;
            }
        } else if (question->requiredEvidence.isEmpty()) {
            *error = QStringLiteral("answerable question has no evidence");
            return false;
        }
    } else if (!question->requiredEvidence.isEmpty()) {
        *error = QStringLiteral(
            "unanswerable question must not carry required evidence");
        return false;
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("rag_eval"));

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("Real-PDF Ask PDF evaluation runner"));
    parser.addHelpOption();
    QCommandLineOption corpusOption(
        QStringLiteral("corpus"), QStringLiteral("Corpus manifest JSON"),
        QStringLiteral("path"), QStringLiteral("tests/rag_eval/corpus.json"));
    QCommandLineOption annotationsOption(
        QStringLiteral("annotations"), QStringLiteral("Annotation JSON"),
        QStringLiteral("path"),
        QStringLiteral("tests/rag_eval/annotations.json"));
    QCommandLineOption corpusDirOption(
        QStringLiteral("corpus-dir"),
        QStringLiteral("Directory containing PDFs"), QStringLiteral("path"),
        QStringLiteral("tests/rag_eval/corpus"));
    QCommandLineOption outOption(QStringLiteral("out"),
                                 QStringLiteral("Output report JSON"),
                                 QStringLiteral("path"));
    QCommandLineOption workDirOption(
        QStringLiteral("work-dir"),
        QStringLiteral("Persistent work directory (default: temporary)"),
        QStringLiteral("path"));
    QCommandLineOption questionOption(QStringLiteral("question"),
                                      QStringLiteral("Question id"),
                                      QStringLiteral("id"));
    QCommandLineOption modeOption(
        QStringLiteral("mode"), QStringLiteral("parse, retrieval or answer"),
        QStringLiteral("mode"), QStringLiteral("retrieval"));
    QCommandLineOption retrievalOption(
        QStringLiteral("retrieval"), QStringLiteral("lexical or hybrid"),
        QStringLiteral("mode"), QStringLiteral("hybrid"));
    QCommandLineOption topKOption(QStringLiteral("top-k"),
                                  QStringLiteral("Retrieved evidence limit"),
                                  QStringLiteral("count"), QStringLiteral("5"));
    QCommandLineOption endpointOption(
        QStringLiteral("endpoint"), QStringLiteral("Ollama endpoint"),
        QStringLiteral("url"), QStringLiteral("http://127.0.0.1:11435"));
    QCommandLineOption embedOption(
        QStringLiteral("embed-model"), QStringLiteral("Embedding model tag"),
        QStringLiteral("tag"), QStringLiteral("bge-m3:latest"));
    QCommandLineOption chatOption(
        QStringLiteral("chat-model"), QStringLiteral("Chat model tag"),
        QStringLiteral("tag"), QStringLiteral("qwen2.5:3b"));
    QCommandLineOption reuseOption(
        QStringLiteral("reuse-index"),
        QStringLiteral("Reuse text index and published vectors in --work-dir"));
    QCommandLineOption embedTimeoutOption(
        QStringLiteral("embed-timeout-ms"),
        QStringLiteral("Per-embedding-request timeout"), QStringLiteral("ms"),
        QStringLiteral("180000"));
    QCommandLineOption manualEvidenceOption(
        QStringLiteral("manual-evidence"),
        QStringLiteral("Answer from annotated necessary evidence only"));
    QCommandLineOption rankingOption(
        QStringLiteral("ranking-policy"),
        QStringLiteral("production, rrf, title, coverage, length, diverse"),
        QStringLiteral("policy"), QStringLiteral("production"));
    QCommandLineOption noExpansionOption(
        QStringLiteral("no-expansion"),
        QStringLiteral("Skip evidence expansion for ablation"));
    parser.addOption(rankingOption);
    parser.addOption(noExpansionOption);
    QCommandLineOption dedupOnlyOption(
        QStringLiteral("dedup-only"),
        QStringLiteral("Merge overlapping hits without adding neighbors"));
    parser.addOption(dedupOnlyOption);
    parser.addOptions({corpusOption, annotationsOption, corpusDirOption,
                       outOption, workDirOption, questionOption, modeOption,
                       retrievalOption, topKOption, endpointOption, embedOption,
                       chatOption, reuseOption, embedTimeoutOption,
                       manualEvidenceOption});
    parser.process(app);

    QTextStream err(stderr);
    QTextStream out(stdout);
    const QString outputPath = parser.value(outOption);
    if (outputPath.isEmpty()) {
        err << "rag_eval: --out is required\n";
        return 64;
    }
    const QString mode = parser.value(modeOption);
    if (mode != QStringLiteral("parse") &&
        mode != QStringLiteral("retrieval") &&
        mode != QStringLiteral("answer")) {
        err << "rag_eval: invalid --mode\n";
        return 64;
    }
    const QString retrievalMode = parser.value(retrievalOption);
    if (retrievalMode != QStringLiteral("lexical") &&
        retrievalMode != QStringLiteral("hybrid") &&
        retrievalMode != QStringLiteral("vector")) {
        err << "rag_eval: invalid --retrieval\n";
        return 64;
    }

    Options options;
    options.corpusPath =
        QDir::current().absoluteFilePath(parser.value(corpusOption));
    options.annotationsPath =
        QDir::current().absoluteFilePath(parser.value(annotationsOption));
    options.corpusDir =
        QDir::current().absoluteFilePath(parser.value(corpusDirOption));
    options.outputPath = QDir::current().absoluteFilePath(outputPath);
    options.workDir = parser.value(workDirOption);
    if (!options.workDir.isEmpty()) {
        options.workDir = QDir::current().absoluteFilePath(options.workDir);
    }
    options.questionId = parser.value(questionOption);
    options.mode = mode;
    options.retrievalMode = retrievalMode;
    options.topK = parser.value(topKOption).toInt();
    if (options.topK <= 0) {
        err << "rag_eval: --top-k must be positive\n";
        return 64;
    }
    options.endpoint =
        RagSettings::normalizedEndpoint(parser.value(endpointOption));
    options.embedModel = parser.value(embedOption);
    options.chatModel = parser.value(chatOption);
    options.reuseIndex = parser.isSet(reuseOption);
    options.manualEvidence = parser.isSet(manualEvidenceOption);
    options.rankingPolicy = parser.value(rankingOption);
    const QStringList policies{
        QStringLiteral("production"), QStringLiteral("rrf"),
        QStringLiteral("title"),      QStringLiteral("coverage"),
        QStringLiteral("length"),     QStringLiteral("diverse")};
    if (!policies.contains(options.rankingPolicy)) {
        err << "rag_eval: invalid --ranking-policy\n";
        return 64;
    }
    const int policyLevel =
        options.rankingPolicy == QStringLiteral("production")
            ? 4
            : policies.indexOf(options.rankingPolicy) - 1;
    const RetrievalRankingPolicy rankingPolicy{
        policyLevel >= 1, policyLevel >= 2, policyLevel >= 3, policyLevel >= 4};
    options.expandEvidence = !parser.isSet(noExpansionOption);
    options.dedupOnly = parser.isSet(dedupOnlyOption);
    if (!options.expandEvidence && options.dedupOnly) {
        err << "rag_eval: --dedup-only conflicts with --no-expansion\n";
        return 64;
    }

    options.embedTimeoutMs = parser.value(embedTimeoutOption).toInt();
    if (options.embedTimeoutMs <= 0) {
        err << "rag_eval: --embed-timeout-ms must be positive\n";
        return 64;
    }

    QString error;
    QVector<CorpusDocument> documents;
    if (!loadCorpus(options.corpusPath, &documents, &error)) {
        err << "rag_eval: corpus: " << error << "\n";
        return 2;
    }
    const QString corpusId = QStringLiteral("rag-real-baseline-2026-10");
    QuestionAnnotation question;
    if (!loadQuestion(options.annotationsPath, corpusId, options.questionId,
                      &question, &error)) {
        err << "rag_eval: annotations: " << error << "\n";
        return 2;
    }
    const CorpusDocument* corpusDocument = nullptr;
    for (const auto& document : documents) {
        if (document.id == question.documentId) {
            corpusDocument = &document;
            break;
        }
    }
    if (!corpusDocument) {
        err << "rag_eval: question references unknown document\n";
        return 2;
    }
    const QString pdfPath =
        QDir(options.corpusDir).filePath(corpusDocument->filename);
    if (!QFileInfo::exists(pdfPath)) {
        err << "rag_eval: missing PDF " << pdfPath << "\n";
        return 2;
    }
    const QString pdfHash = sha256File(pdfPath);
    if (pdfHash != corpusDocument->sha256) {
        err << "rag_eval: PDF hash mismatch; refusing old annotations\n"
            << "  expected " << corpusDocument->sha256 << "\n"
            << "  actual   " << pdfHash << "\n";
        return 2;
    }

    QElapsedTimer totalTimer;
    totalTimer.start();
    RagJobContext jobContext;
    const PdfTextExtractionResult extraction =
        PdfTextExtractor::extractFile(pdfPath, jobContext);
    QJsonArray errors;
    auto addError = [&errors](const QString& message) {
        errors.append(message);
    };
    QJsonObject report;
    report.insert(QStringLiteral("schema_version"), 1);
    report.insert(QStringLiteral("generated_at"),
                  QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    report.insert(QStringLiteral("corpus_id"), corpusId);
    report.insert(QStringLiteral("corpus_manifest"), options.corpusPath);
    report.insert(QStringLiteral("annotations"), options.annotationsPath);
    QJsonObject documentJson{
        {"document_id", corpusDocument->id},
        {"title", corpusDocument->title},
        {"filename", corpusDocument->filename},
        {"source_url", corpusDocument->sourceUrl},
        {"pdf_sha256", pdfHash},
        {"license", corpusDocument->license},
        {"page_count", corpusDocument->pageCount},
        {"distribution_policy", QStringLiteral("local-only")}};
    report.insert(QStringLiteral("document"), documentJson);
    QJsonObject questionJson{
        {"question_id", question.id},
        {"document_id", question.documentId},
        {"category", question.category},
        {"question", question.question},
        {"answerability", question.answerability},
        {"extraction_expectation", question.extractionExpectation},
        {"expected_answer_points",
         QJsonArray::fromStringList(question.expectedAnswerPoints)},
        {"expected_pages",
         [&question]() {
             QJsonArray pages;
             for (int page : question.expectedPages) {
                 pages.append(page);
             }
             return pages;
         }()},
        {"source_pages",
         [&question]() {
             QJsonArray pages;
             for (int page : question.sourcePages) {
                 pages.append(page);
             }
             return pages;
         }()},
        {"source_anchor", [&question]() {
             QJsonArray rects;
             for (const auto& rect : question.sourceAnchor.rects) {
                 rects.append(QJsonArray{rect.x(), rect.y(), rect.width(),
                                         rect.height()});
             }
             return QJsonObject{
                 {"page_index", question.sourceAnchor.pageIndex},
                 {"rects_pdf_points", rects},
                 {"page_size_pdf_points",
                  QJsonArray{question.sourceAnchor.pageSize.width(),
                             question.sourceAnchor.pageSize.height()}}};
         }()}};
    report.insert(QStringLiteral("question"), questionJson);

    QJsonObject stages;
    QJsonArray pagesJson;
    for (const auto& page : extraction.pages) {
        pagesJson.append(
            QJsonObject{{"page_index", page.pageIndex},
                        {"extraction_succeeded", page.extractionSucceeded},
                        {"section", page.sectionPath},
                        {"text", page.plainText},
                        {"page_width", page.pageSize.width()},
                        {"page_height", page.pageSize.height()},
                        {"text_box_count", int(page.textBoxes.size())}});
    }
    stages.insert(QStringLiteral("parse"),
                  QJsonObject{{"success", extraction.success},
                              {"has_text", extraction.hasText},
                              {"reason", int(extraction.reason)},
                              {"error", extraction.error},
                              {"page_count", int(extraction.pages.size())},
                              {"content_hash", extraction.document.contentHash},
                              {"pages", pagesJson}});

    if (!extraction.success) {
        addError(QStringLiteral("PDF extraction failed: ") + extraction.error);
        stages.insert(QStringLiteral("chunking"), QJsonObject{});
        stages.insert(QStringLiteral("retrieval"), QJsonObject{});
        stages.insert(QStringLiteral("expansion"), QJsonObject{});
        stages.insert(QStringLiteral("context"), QJsonObject{});
        stages.insert(QStringLiteral("generation"), QJsonObject{});
        stages.insert(QStringLiteral("validation"), QJsonObject{});
        report.insert(QStringLiteral("stages"), stages);
        report.insert(QStringLiteral("errors"), errors);
        QSaveFile file(options.outputPath);
        if (!file.open(QIODevice::WriteOnly)) {
            err << "rag_eval: cannot write report: " << file.errorString()
                << "\n";
            return 1;
        }
        file.write(QJsonDocument(report).toJson(QJsonDocument::Indented));
        if (!file.commit()) {
            err << "rag_eval: cannot commit report: " << file.errorString()
                << "\n";
            return 1;
        }
        return 1;
    }

    DocumentKey document = extraction.document;
    document.canonicalPath = pdfPath;
    document.pageCount = extraction.pages.size();
    if (document.pageCount != corpusDocument->pageCount) {
        addError(
            QStringLiteral("PDF page count does not match corpus manifest"));
    }
    {
        QSet<int> evidencePages;
        for (const auto& evidence : question.requiredEvidence) {
            evidencePages.insert(evidence.pageIndex);
        }
        QSet<int> expectedPages;
        for (int page : question.expectedPages) {
            if (page < 0 || page >= document.pageCount) {
                addError(QStringLiteral("expected page is out of range: %1")
                             .arg(page));
            }
            expectedPages.insert(page);
        }
        for (int page : question.sourcePages) {
            if (page < 0 || page >= document.pageCount) {
                addError(QStringLiteral("source page is out of range: %1")
                             .arg(page));
            }
        }
        if (question.answerability == QStringLiteral("answerable") &&
            question.extractionExpectation != QStringLiteral("unsupported") &&
            expectedPages != evidencePages) {
            addError(QStringLiteral(
                "expected_pages does not equal the evidence page set"));
        }
    }
    if (extraction.document.contentHash != pdfHash) {
        addError(
            QStringLiteral("extractor content hash does not match PDF hash"));
    }
    const bool expectsUnsupported =
        question.extractionExpectation == QStringLiteral("unsupported");
    int sourcePage = -1;
    if (!question.sourcePages.isEmpty()) {
        sourcePage = question.sourcePages.first();
    } else if (!question.requiredEvidence.isEmpty()) {
        sourcePage = question.requiredEvidence.first().pageIndex;
    } else if (!question.expectedPages.isEmpty()) {
        sourcePage = question.expectedPages.first();
    }
    int sourcePageChars = 0;
    int sourcePageTextBoxes = 0;
    bool sourcePageTextUsable = false;
    QString extractionObserved =
        question.answerability == QStringLiteral("unanswerable")
            ? QStringLiteral("not_applicable")
            : QStringLiteral("unknown");
    if (sourcePage >= 0 && sourcePage < extraction.pages.size()) {
        const auto& page = extraction.pages[sourcePage];
        sourcePageChars = int(page.plainText.trimmed().size());
        sourcePageTextBoxes = int(page.textBoxes.size());
        sourcePageTextUsable = sourcePageChars >= kMinUsablePageChars;
        extractionObserved = sourcePageTextUsable
                                 ? QStringLiteral("supported")
                                 : QStringLiteral("unsupported");
    }
    if (question.sourceAnchor.pageIndex >= 0 &&
        question.sourceAnchor.pageIndex < extraction.pages.size()) {
        const auto& page = extraction.pages[question.sourceAnchor.pageIndex];
        if (qAbs(page.pageSize.width() -
                 question.sourceAnchor.pageSize.width()) > 1.0 ||
            qAbs(page.pageSize.height() -
                 question.sourceAnchor.pageSize.height()) > 1.0) {
            addError(QStringLiteral(
                "source anchor page size does not match extracted page"));
        }
    }
    if (expectsUnsupported && sourcePageTextUsable) {
        addError(
            QStringLiteral("annotation expects unsupported extraction but "
                           "the source page text is usable"));
    }
    if (!expectsUnsupported && sourcePage >= 0 && !sourcePageTextUsable) {
        addError(
            QStringLiteral("source page text is not usable but the "
                           "annotation does not expect unsupported "
                           "extraction"));
    }
    stages.insert(QStringLiteral("extraction_observed"),
                  QJsonObject{{"page_index", sourcePage},
                              {"text_characters", sourcePageChars},
                              {"text_box_count", sourcePageTextBoxes},
                              {"text_usable", sourcePageTextUsable},
                              {"observed", extractionObserved},
                              {"expected", question.extractionExpectation},
                              {"min_usable_characters", kMinUsablePageChars}});
    if (extraction.pages.size() > 71) {
        out << "page71_size=" << extraction.pages[71].pageSize.width() << "x"
            << extraction.pages[71].pageSize.height() << "\n";
    }

    QVector<MappingResult> mappings;
    QVector<StructureEvidence> required;
    QJsonArray mappingJsonArray;
    for (const auto& evidence : question.requiredEvidence) {
        MappingResult mapping;
        if (evidence.pageIndex < 0 ||
            evidence.pageIndex >= extraction.pages.size()) {
            mapping.error = QStringLiteral("evidence page is out of range");
        } else {
            const auto& page = extraction.pages[evidence.pageIndex];
            if (page.pageSize.width() > 0 &&
                (qAbs(page.pageSize.width() - evidence.pageSize.width()) >
                     1.0 ||
                 qAbs(page.pageSize.height() - evidence.pageSize.height()) >
                     1.0)) {
                mapping.error = QStringLiteral(
                    "annotation page size does not match extracted page");
            } else {
                mapping = mapQuote(page, evidence);
            }
        }
        if (!mapping.ok) {
            addError(QStringLiteral("anchor map failed for %1: %2")
                         .arg(evidence.id, mapping.error));
        }
        mappings.append(mapping);
        required.append(StructureEvidence{evidence.pageIndex, mapping.start,
                                          mapping.length});
        mappingJsonArray.append(
            QJsonObject{{"evidence_id", evidence.id},
                        {"page_index", evidence.pageIndex},
                        {"quote", evidence.quote},
                        {"role", evidence.role},
                        {"annotation_rects", rectsJson(evidence.rects)},
                        {"mapped", mappingJson(mapping)}});
    }

    const PdfChunkerOptions chunkOptions;
    QElapsedTimer chunkTimer;
    chunkTimer.start();
    const auto chunks =
        PdfChunker::chunk(extraction.pages, document, {}, chunkOptions);
    const qint64 chunkMs = chunkTimer.elapsed();
    const QString extractorPolicy = PdfTextExtractor::policyId();
    const QString chunkerPolicy = PdfChunker::policyId(chunkOptions);
    stages.insert(QStringLiteral("anchor_mapping"), mappingJsonArray);
    stages.insert(QStringLiteral("chunking"),
                  QJsonObject{{"elapsed_ms", double(chunkMs)},
                              {"policy", chunkerPolicy},
                              {"chunk_count", int(chunks.size())},
                              {"chunks", chunksJson(chunks)}});

    QVector<RagEvidence> rawEvidence;
    QVector<RagEvidence> expandedEvidence;
    ChatRequest request;
    QString retrievalError;
    QString expansionError;
    QElapsedTimer retrievalTimer;
    QString embeddingError;
    RagEmbeddingIdentity identity;
    QJsonObject embeddingJson;
    QString dbPath;
    qint64 indexMs = 0;
    std::unique_ptr<QTemporaryDir> temporaryDir;
    if (mode != QStringLiteral("parse") && !options.manualEvidence &&
        !expectsUnsupported) {
        QString workDir = options.workDir;
        if (workDir.isEmpty()) {
            temporaryDir = std::make_unique<QTemporaryDir>();
            workDir = temporaryDir->path();
        } else {
            QDir().mkpath(workDir);
        }
        dbPath = QDir(workDir).filePath(QStringLiteral("rag-eval.sqlite"));
        if (!options.reuseIndex) {
            for (const QString& suffix :
                 {QStringLiteral(""), QStringLiteral("-wal"),
                  QStringLiteral("-shm")}) {
                QFile::remove(dbPath + suffix);
            }
        }
        QElapsedTimer indexTimer;
        indexTimer.start();
        RagIndexStore store;
        if (!store.open(dbPath, &error)) {
            addError(QStringLiteral("cannot open index: ") + error);
        } else {
            bool textIndexReady = false;
            if (options.reuseIndex &&
                store.containsDocument(document, &error) &&
                store.documentChunkCount(document, &error) == chunks.size()) {
                textIndexReady = true;
            } else if (!store.replaceDocument(document, chunks, extractorPolicy,
                                              chunkerPolicy, &error)) {
                addError(QStringLiteral("cannot index document: ") + error);
            } else {
                textIndexReady = true;
            }
            if (!textIndexReady) {
                // error already recorded
            } else {
                RagCancellationToken cancel;
                std::unique_ptr<EmbeddingProvider> provider;
                if (retrievalMode == QStringLiteral("hybrid") ||
                    retrievalMode == QStringLiteral("vector")) {
                    const EmbeddingResolution resolution =
                        EmbeddingIdentityResolver::resolve(options.endpoint,
                                                           options.embedModel,
                                                           8000, cancel, false);
                    if (!resolution.success) {
                        embeddingError = resolution.error;
                        addError(QStringLiteral("embedding identity: ") +
                                 resolution.error);
                    } else {
                        identity = resolution.identity;
                        auto* ollama = new OllamaEmbeddingProvider(
                            identity, options.embedTimeoutMs);
                        provider.reset(ollama);
                        QElapsedTimer embeddingTimer;
                        embeddingTimer.start();
                        RagIndexStore::PublishedVectorInfo published;
                        const bool vectorsReady =
                            options.reuseIndex &&
                            store.publishedVectorInfo(document, identity,
                                                      &published, &error) &&
                            published.found &&
                            published.chunkCount == chunks.size();
                        if (vectorsReady) {
                            identity.dimension = published.dimension;
                            embeddingJson =
                                QJsonObject{{"model", identity.model},
                                            {"revision", identity.revision},
                                            {"policy", identity.policy},
                                            {"dimension", identity.dimension},
                                            {"written", 0},
                                            {"reused", true},
                                            {"elapsed_ms",
                                             double(embeddingTimer.elapsed())},
                                            {"error", QString()}};
                        } else {
                            QString buildId;
                            if (!store.beginVectorBuild(document, identity,
                                                        chunks.size(), &buildId,
                                                        &error)) {
                                embeddingError = error;
                                addError(
                                    QStringLiteral("begin vector build: ") +
                                    error);
                            } else {
                                int vectorsWritten = 0;
                                while (
                                    !provider->identity().revision.isEmpty()) {
                                    const auto batch =
                                        store.chunksMissingVectorsForBuild(
                                            buildId, 8, &error);
                                    if (!error.isEmpty()) {
                                        embeddingError = error;
                                        break;
                                    }
                                    if (batch.isEmpty()) {
                                        break;
                                    }
                                    QStringList texts;
                                    for (const auto& chunk : batch) {
                                        texts.append(chunk.text);
                                    }
                                    const auto vectors = provider->embed(
                                        texts, cancel, &embeddingError);
                                    if (!embeddingError.isEmpty() ||
                                        vectors.size() != batch.size()) {
                                        addError(QStringLiteral(
                                                     "embedding failed: ") +
                                                 embeddingError);
                                        break;
                                    }
                                    int dimension = vectors.first().size();
                                    if (identity.dimension == 0) {
                                        identity.dimension = dimension;
                                    }
                                    auto indexed = batch;
                                    bool valid = true;
                                    for (int i = 0; i < indexed.size(); ++i) {
                                        if (vectors[i].size() !=
                                            identity.dimension) {
                                            valid = false;
                                            break;
                                        }
                                        indexed[i].vector = vectors[i];
                                    }
                                    if (!valid) {
                                        embeddingError = QStringLiteral(
                                            "embedding dimension changed");
                                        addError(embeddingError);
                                        break;
                                    }
                                    if (!store.storeVectorBatch(
                                            buildId, indexed, cancel, &error)) {
                                        embeddingError = error;
                                        addError(
                                            QStringLiteral("store vectors: ") +
                                            error);
                                        break;
                                    }
                                    vectorsWritten += indexed.size();
                                }
                                if (embeddingError.isEmpty() &&
                                    !store.publishVectorBuild(buildId, cancel,
                                                              &error)) {
                                    embeddingError = error;
                                    addError(
                                        QStringLiteral("publish vectors: ") +
                                        error);
                                }
                                embeddingJson = QJsonObject{
                                    {"model", identity.model},
                                    {"revision", identity.revision},
                                    {"policy", identity.policy},
                                    {"dimension", identity.dimension},
                                    {"written", vectorsWritten},
                                    {"reused", false},
                                    {"elapsed_ms",
                                     double(embeddingTimer.elapsed())},
                                    {"error", embeddingError}};
                            }
                        }
                    }
                }
                indexMs = indexTimer.elapsed();
                if (embeddingError.isEmpty()) {
                    retrievalTimer.start();
                    if (retrievalMode == QStringLiteral("lexical")) {
                        LexicalRetriever retriever(dbPath);
                        rawEvidence =
                            retriever.retrieve(document, question.question,
                                               options.topK, &retrievalError);
                    } else if (retrievalMode == QStringLiteral("vector")) {
                        HybridRetriever retriever(dbPath);
                        rawEvidence = retriever.retrieve(
                            store, document, question.question, options.topK,
                            provider.get(), cancel, &retrievalError, nullptr,
                            nullptr, nullptr,
                            HybridRetriever::RetrievalMode::VectorOnly,
                            rankingPolicy);
                    } else {
                        HybridRetriever retriever(dbPath);
                        rawEvidence = retriever.retrieve(
                            store, document, question.question, options.topK,
                            provider.get(), cancel, &retrievalError, nullptr,
                            nullptr, nullptr,
                            HybridRetriever::RetrievalMode::Hybrid,
                            rankingPolicy);
                    }
                    const qint64 retrievalMs = retrievalTimer.elapsed();
                    if (!retrievalError.isEmpty()) {
                        addError(QStringLiteral("retrieval: ") +
                                 retrievalError);
                    }
                    if (retrievalError.isEmpty()) {
                        EvidenceExpansion expansion;
                        if (options.dedupOnly) {
                            expansion.neighborRadius = 0;
                        }
                        const auto expanded =
                            options.expandEvidence
                                ? EvidenceExpander::expand(rawEvidence, store,
                                                           document, expansion,
                                                           &expansionError)
                                : rawEvidence;
                        if (!expansionError.isEmpty()) {
                            addError(QStringLiteral("expansion: ") +
                                     expansionError);
                        } else {
                            expandedEvidence = expanded;
                            ChatBudget budget;
                            budget.contextWindowTokens = kContextWindow;
                            request = ContextAssembler::assembleBudgeted(
                                question.question, expandedEvidence, {},
                                budget);
                        }
                    }
                    QJsonArray overBudget;
                    for (const auto& evidence : expandedEvidence) {
                        if (evidence.text.size() > kExpansionMaxCharacters) {
                            overBudget.append(evidence.chunkId);
                        }
                    }
                    stages.insert(
                        QStringLiteral("retrieval"),
                        QJsonObject{
                            {"mode", retrievalMode},
                            {"top_k", options.topK},
                            {"elapsed_ms", double(retrievalMs)},
                            {"evidence", evidenceArrayJson(rawEvidence)},
                            {"recall",
                             question.answerability !=
                                         QStringLiteral("answerable") ||
                                     required.isEmpty()
                                 ? QJsonValue()
                                 : QJsonValue(requiredRecall(
                                       required, mappings, rawEvidence,
                                       extraction.pages,
                                       document.contentHash))}});
                    stages.insert(
                        QStringLiteral("expansion"),
                        QJsonObject{
                            {"max_characters", kExpansionMaxCharacters},
                            {"evidence", evidenceArrayJson(expandedEvidence)},
                            {"recall",
                             question.answerability !=
                                         QStringLiteral("answerable") ||
                                     required.isEmpty()
                                 ? QJsonValue()
                                 : QJsonValue(requiredRecall(
                                       required, mappings, expandedEvidence,
                                       extraction.pages,
                                       document.contentHash))},
                            {"over_budget_chunk_ids", overBudget}});
                    QJsonArray skippedIds;
                    for (const QString& id : request.skippedEvidenceIds) {
                        skippedIds.append(id);
                    }
                    stages.insert(
                        QStringLiteral("context"),
                        QJsonObject{
                            {"characters", int(request.context.size())},
                            {"evidence", evidenceArrayJson(request.evidence)},
                            {"skipped_evidence_ids", skippedIds},
                            {"estimated_input_tokens",
                             double(request.estimatedInputTokens)},
                            {"max_output_tokens", request.maxOutputTokens},
                            {"recall",
                             question.answerability !=
                                         QStringLiteral("answerable") ||
                                     required.isEmpty()
                                 ? QJsonValue()
                                 : QJsonValue(requiredRecall(
                                       required, mappings, request.evidence,
                                       extraction.pages,
                                       document.contentHash))}});
                }
            }
        }
    }
    if (expectsUnsupported && mode != QStringLiteral("parse")) {
        const QJsonObject skipped{
            {"mode", retrievalMode},
            {"evidence", QJsonArray{}},
            {"recall", QJsonValue()},
            {"skipped_reason", QStringLiteral("extraction_unsupported")}};
        stages.insert(QStringLiteral("retrieval"), skipped);
        stages.insert(QStringLiteral("expansion"), skipped);
        stages.insert(QStringLiteral("context"), skipped);
    }
    if (mode != QStringLiteral("parse") && options.manualEvidence &&
        !expectsUnsupported) {
        QVector<RagEvidence> manual;
        for (int i = 0; i < question.requiredEvidence.size(); ++i) {
            if (!mappings[i].ok) {
                continue;
            }
            const auto& annotation = question.requiredEvidence[i];
            RagEvidence item;
            item.chunkId = QStringLiteral("manual:") + annotation.id;
            item.documentHash = document.contentHash;
            item.pageStart = annotation.pageIndex;
            item.pageEnd = annotation.pageIndex;
            item.sectionPath.clear();
            item.rank = i;
            item.text = annotation.quote;
            item.locations.append(
                ChunkPageLocation{annotation.pageIndex, mappings[i].start,
                                  mappings[i].length, mappings[i].rects});
            manual.append(item);
        }
        ChatBudget budget;
        budget.contextWindowTokens = kContextWindow;
        request = ContextAssembler::assembleBudgeted(question.question, manual,
                                                     {}, budget);
        QJsonArray skippedIds;
        for (const QString& id : request.skippedEvidenceIds) {
            skippedIds.append(id);
        }
        QJsonValue manualRecall =
            question.answerability != QStringLiteral("answerable") ||
                    required.isEmpty()
                ? QJsonValue()
                : QJsonValue(requiredRecall(required, mappings, manual,
                                            extraction.pages,
                                            document.contentHash));
        stages.insert(QStringLiteral("retrieval"),
                      QJsonObject{{"mode", QStringLiteral("manual")},
                                  {"top_k", int(manual.size())},
                                  {"elapsed_ms", 0.0},
                                  {"evidence", evidenceArrayJson(manual)},
                                  {"recall", manualRecall}});
        stages.insert(QStringLiteral("expansion"),
                      QJsonObject{{"max_characters", kExpansionMaxCharacters},
                                  {"evidence", evidenceArrayJson(manual)},
                                  {"recall", manualRecall},
                                  {"over_budget_chunk_ids", QJsonArray{}}});
        stages.insert(
            QStringLiteral("context"),
            QJsonObject{{"characters", int(request.context.size())},
                        {"evidence", evidenceArrayJson(request.evidence)},
                        {"skipped_evidence_ids", skippedIds},
                        {"estimated_input_tokens",
                         double(request.estimatedInputTokens)},
                        {"max_output_tokens", request.maxOutputTokens},
                        {"recall", manualRecall}});
    }
    stages.insert(QStringLiteral("embedding"), embeddingJson);

    QJsonObject generationJson;
    QJsonObject validationJson;
    QString answerError;
    RagAnswer answer;
    QString rawAnswer;
    int promptTokens = 0;
    qint64 answerMs = 0;
    if (mode == QStringLiteral("answer") && !request.evidence.isEmpty()) {
        OllamaChatProvider chat(
            options.chatModel,
            QUrl(options.endpoint + QStringLiteral("/api/chat")), 120000,
            45000);
        ChatTask* task = chat.generate(request, &app);
        QEventLoop loop;
        bool terminal = false;
        QElapsedTimer answerTimer;
        answerTimer.start();
        QObject::connect(task, &ChatTask::completed, &app,
                         [&](const QString& text) {
                             rawAnswer = text;
                             terminal = true;
                             loop.quit();
                         });
        QObject::connect(task, &ChatTask::failed, &app,
                         [&](RagChatFailure failure, const QString& message) {
                             answerError = QStringLiteral("chat failure %1: %2")
                                               .arg(int(failure))
                                               .arg(message);
                             terminal = true;
                             loop.quit();
                         });
        QObject::connect(task, &ChatTask::cancelled, &app, [&]() {
            answerError = QStringLiteral("chat cancelled");
            terminal = true;
            loop.quit();
        });
        QObject::connect(task, &ChatTask::promptEvaluated, &app,
                         [&](int tokens) { promptTokens = tokens; });
        QTimer::singleShot(180000, &loop, &QEventLoop::quit);
        task->start();
        loop.exec();
        answerMs = answerTimer.elapsed();
        if (!terminal) {
            task->cancel();
            answerError = QStringLiteral("chat timed out");
        }
        task->deleteLater();
        if (answerError.isEmpty()) {
            answer = CitationValidator::validate(rawAnswer, request.evidence,
                                                 document.contentHash);
            const QRegularExpression pattern(
                QStringLiteral("\\[{1,2}cite:[^\\]\\r\\n]+\\]{1,2}"));
            int markers = 0;
            auto it = pattern.globalMatch(rawAnswer);
            while (it.hasNext()) {
                it.next();
                ++markers;
            }
            generationJson = QJsonObject{{"raw_answer", rawAnswer},
                                         {"answer", answer.text},
                                         {"plain_text", answer.plainText},
                                         {"elapsed_ms", double(answerMs)},
                                         {"prompt_eval_count", promptTokens},
                                         {"chat_model", options.chatModel}};
            QJsonArray citations;
            for (const auto& citation : answer.citations) {
                citations.append(QJsonObject{{"chunk_id", citation.chunkId},
                                             {"page_start", citation.pageStart},
                                             {"page_end", citation.pageEnd},
                                             {"section", citation.sectionPath},
                                             {"snippet", citation.snippet}});
            }
            validationJson =
                QJsonObject{{"citation_markers", markers},
                            {"valid_citations", int(answer.citations.size())},
                            {"citations", citations}};
        } else {
            addError(answerError);
            generationJson = QJsonObject{{"error", answerError},
                                         {"elapsed_ms", double(answerMs)}};
        }
    } else if (mode == QStringLiteral("answer")) {
        if (expectsUnsupported &&
            extractionObserved == QStringLiteral("unsupported")) {
            generationJson = QJsonObject{
                {"degraded", true},
                {"reason", QStringLiteral("extraction_unsupported")},
                {"notice",
                 QStringLiteral("无法从该页提取文本，页面可能是扫描图像。")}};
        } else {
            answerError =
                QStringLiteral("no evidence available for generation");
            addError(answerError);
            generationJson = QJsonObject{{"error", answerError}};
        }
    }
    stages.insert(QStringLiteral("generation"), generationJson);
    stages.insert(QStringLiteral("validation"), validationJson);
    report.insert(QStringLiteral("stages"), stages);

    const auto corpusHash = sha256File(options.corpusPath);
    const auto annotationsHash = sha256File(options.annotationsPath);
    QJsonObject config =
        configJson(options, extractorPolicy, chunkerPolicy, identity, pdfHash,
                   corpusHash, annotationsHash);
    config.insert(QStringLiteral("chat_model_revision"),
                  modelDigest(options.endpoint, options.chatModel));
    const ChatRequest defaultPrompt;
    config.insert(QStringLiteral("prompt_sha256"),
                  QString::fromLatin1(QCryptographicHash::hash(
                                          defaultPrompt.systemPrompt.toUtf8(),
                                          QCryptographicHash::Sha256)
                                          .toHex()));
    report.insert(QStringLiteral("config"), config);

    const bool endToEndEligible =
        question.answerability == QStringLiteral("answerable") &&
        extractionObserved != QStringLiteral("unsupported");
    QJsonValue unsupportedHandled;
    if (expectsUnsupported && mode == QStringLiteral("answer")) {
        unsupportedHandled = QJsonValue(
            extractionObserved == QStringLiteral("unsupported") &&
            generationJson.value(QStringLiteral("degraded")).toBool());
    }
    QJsonValue endToEndMechanical;
    if (mode == QStringLiteral("answer") &&
        question.answerability == QStringLiteral("answerable")) {
        endToEndMechanical = QJsonValue(
            endToEndEligible && !answer.text.isEmpty() && errors.isEmpty());
    }
    QJsonObject metrics{
        {"source_answer_present",
         question.answerability == QStringLiteral("answerable")},
        {"extraction_observed", extractionObserved},
        {"source_page", sourcePage},
        {"source_page_text_characters", sourcePageChars},
        {"source_page_text_boxes", sourcePageTextBoxes},
        {"end_to_end_eligible", endToEndEligible},
        {"end_to_end_mechanical_success", endToEndMechanical},
        {"unsupported_handled_correctly", unsupportedHandled},
        {"parse_required_evidence_recovered",
         mappings.isEmpty() ? QJsonValue()
                            : QJsonValue(double(std::count_if(
                                             mappings.cbegin(), mappings.cend(),
                                             [](const MappingResult& mapping) {
                                                 return mapping.ok;
                                             })) /
                                         double(mappings.size()))},
        {"retrieval_recall",
         stages.value("retrieval").toObject().value("recall")},
        {"expanded_recall",
         stages.value("expansion").toObject().value("recall")},
        {"context_recall", stages.value("context").toObject().value("recall")},
        {"citation_markers", validationJson.value("citation_markers")},
        {"valid_citations", validationJson.value("valid_citations")},
        {"answer_available", !answer.text.isEmpty()},
        {"index_elapsed_ms", double(indexMs)},
        {"answer_elapsed_ms", double(answerMs)}};
    report.insert(QStringLiteral("metrics"), metrics);
    report.insert(QStringLiteral("errors"), errors);

    QSaveFile reportFile(options.outputPath);
    if (!reportFile.open(QIODevice::WriteOnly)) {
        err << "rag_eval: cannot open report: " << reportFile.errorString()
            << "\n";
        return 1;
    }
    const QByteArray bytes =
        QJsonDocument(report).toJson(QJsonDocument::Indented);
    if (reportFile.write(bytes) != bytes.size() || !reportFile.commit()) {
        err << "rag_eval: cannot write report: " << reportFile.errorString()
            << "\n";
        return 1;
    }
    out << "question=" << question.id << " pdf=" << pdfPath << " mode=" << mode
        << " retrieval=" << retrievalMode << " chunks=" << chunks.size()
        << " raw=" << rawEvidence.size()
        << " expanded=" << expandedEvidence.size()
        << " context=" << request.evidence.size()
        << " answer_chars=" << answer.text.size()
        << " citations=" << answer.citations.size()
        << " errors=" << errors.size() << " report=" << options.outputPath
        << "\n";
    return errors.isEmpty() ? 0 : 1;
}
