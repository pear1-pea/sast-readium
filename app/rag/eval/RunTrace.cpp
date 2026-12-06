#include "RunTrace.h"

#include <QCryptographicHash>
#include <QHash>
#include <QJsonArray>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>

#include "rag/chat/ContextAssembler.h"

namespace Rag::Eval {
namespace {

QJsonArray rectsJson(const QVector<QRectF>& rects) {
    QJsonArray result;
    for (const auto& rect : rects) {
        result.append(
            QJsonArray{rect.x(), rect.y(), rect.width(), rect.height()});
    }
    return result;
}

QJsonArray locationsJson(const QVector<ChunkPageLocation>& locations) {
    QJsonArray result;
    for (const auto& location : locations) {
        result.append(
            QJsonObject{{"page", location.pageIndex},
                        {"char_start", location.charStart},
                        {"char_length", location.charLength},
                        {"bounding_rects", rectsJson(location.boundingRects)}});
    }
    return result;
}

template <typename T>
QJsonValue nullable(const std::optional<T>& value) {
    return value ? QJsonValue(*value) : QJsonValue(QJsonValue::Null);
}

QJsonValue stageJson(const std::optional<StageTrace>& stage) {
    if (!stage)
        return QJsonValue(QJsonValue::Null);

    QJsonArray ranges;
    for (const auto& item : stage->ranges) {
        QJsonArray locations;
        for (const auto& location : item.locations) {
            locations.append(QJsonObject{{"page", location.pageIndex},
                                         {"char_start", location.charStart},
                                         {"char_length", location.charLength}});
        }
        ranges.append(
            QJsonObject{{"chunk_id", item.chunkId}, {"locations", locations}});
    }
    return QJsonObject{{"count", stage->ranges.size()},
                       {"latency_ms", nullable(stage->latencyMs)},
                       {"span_coverage", nullable(stage->spanCoverage)},
                       {"reused", stage->reused},
                       {"ranges", ranges}};
}

QJsonObject coverageJson(const Coverage& coverage) {
    QJsonArray anchors;
    for (const auto& anchor : coverage.goldAnchors) {
        anchors.append(QJsonObject{
            {"page_index", anchor.pageIndex},
            {"char_start", anchor.charStart},
            {"char_length", anchor.charLength},
            {"status", anchor.reason.isEmpty() ? "valid" : "invalid"},
            {"reason", anchor.reason}});
    }
    return QJsonObject{{"span_coverage", nullable(coverage.spanCoverage)},
                       {"gold_anchor_status", coverage.anchorStatus},
                       {"valid_anchors", coverage.validAnchors},
                       {"invalid_anchors", coverage.invalidAnchors},
                       {"gold_anchors", anchors}};
}

QJsonObject reproducibilityJson(const Reproducibility& value) {
    return QJsonObject{
        {"git_commit", value.gitCommit.isEmpty() ? QStringLiteral("unspecified")
                                                 : value.gitCommit},
        {"source_dirty", nullable(value.sourceDirty)},
        {"os_arch", value.osArch},
        {"ollama_version", value.ollamaVersion.isEmpty()
                               ? QStringLiteral("unspecified")
                               : value.ollamaVersion},
        {"chat_model", value.chatModel},
        {"chat_model_digest", value.chatModelDigest.isEmpty()
                                  ? QStringLiteral("unspecified")
                                  : value.chatModelDigest},
        {"embedding_model", value.embeddingModel},
        {"embedding_model_digest", value.embeddingModelDigest.isEmpty()
                                       ? QStringLiteral("unspecified")
                                       : value.embeddingModelDigest},
        {"num_ctx", value.contextWindowTokens},
        {"sampling",
         QJsonObject{
             {"temperature", value.sampling.temperature
                                 ? QJsonValue(*value.sampling.temperature)
                                 : QJsonValue(QStringLiteral("unspecified"))},
             {"seed", value.sampling.seed
                          ? QJsonValue(*value.sampling.seed)
                          : QJsonValue(QStringLiteral("unspecified"))}}}};
}

QJsonObject citationAuditJson(const CitationAudit& audit) {
    QJsonArray marks;
    for (const auto& mark : audit.marks) {
        marks.append(QJsonObject{{"raw_marker", mark.rawMarker},
                                 {"chunk_id", mark.chunkId},
                                 {"valid", mark.valid}});
    }
    return QJsonObject{{"parsed_citations", marks},
                       {"total_parsed_markers", audit.totalParsedMarkers},
                       {"unknown_id_markers", audit.unknownIdMarkers},
                       {"valid_markers", audit.validMarkers}};
}

bool splitsSurrogatePair(const QString& text, qsizetype offset) {
    return offset > 0 && offset < text.size() &&
           text.at(offset - 1).isHighSurrogate() &&
           text.at(offset).isLowSurrogate();
}

QString anchorError(const GoldAnchor& anchor, const QVector<PdfPageText>& pages,
                    QHash<int, QString>& pageHashes) {
    if (anchor.status != QStringLiteral("valid")) {
        return anchor.status == QStringLiteral("invalid")
                   ? QStringLiteral("marked_invalid")
                   : QStringLiteral("invalid_input_status");
    }
    if (anchor.pageIndex < 0 || anchor.pageIndex >= pages.size())
        return QStringLiteral("page_unavailable");
    if (anchor.pageTextHash.isEmpty())
        return QStringLiteral("missing_page_text_hash");
    auto hash = pageHashes.constFind(anchor.pageIndex);
    if (hash == pageHashes.cend()) {
        hash = pageHashes.insert(anchor.pageIndex,
                                 pageTextHash(pages.at(anchor.pageIndex)));
    }
    if (anchor.pageTextHash != *hash)
        return QStringLiteral("page_text_hash_mismatch");

    const QString& text = pages.at(anchor.pageIndex).plainText;
    const qint64 start = anchor.charStart;
    const qint64 end = start + anchor.charLength;
    if (start < 0 || anchor.charLength <= 0 || end > text.size() ||
        splitsSurrogatePair(text, start) || splitsSurrogatePair(text, end))
        return QStringLiteral("invalid_utf16_range");
    if (anchor.exactText.trimmed().isEmpty() ||
        QStringView(text).mid(start, anchor.charLength) != anchor.exactText)
        return QStringLiteral("exact_text_mismatch");
    if (!anchor.prefix || !anchor.suffix)
        return QStringLiteral("missing_context");
    if (anchor.prefix->size() > start ||
        (anchor.prefix->isEmpty() && start > 0) ||
        QStringView(text).mid(start - anchor.prefix->size(),
                              anchor.prefix->size()) != *anchor.prefix)
        return QStringLiteral("prefix_mismatch");
    if (anchor.suffix->size() > text.size() - end ||
        (anchor.suffix->isEmpty() && end < text.size()) ||
        QStringView(text).mid(end, anchor.suffix->size()) != *anchor.suffix)
        return QStringLiteral("suffix_mismatch");
    return {};
}

bool whitespaceOnly(const QString& text, qsizetype start, qsizetype end) {
    return QStringView(text).mid(start, end - start).trimmed().isEmpty();
}

}  // namespace

QString citationSyntaxPattern() {
    // Single source of truth: the product validator's own pattern.
    return CitationValidator::citationPattern().pattern();
}

QString sha256(const QByteArray& bytes) {
    const auto digest =
        QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
    return QStringLiteral("sha256:") + QString::fromLatin1(digest.toHex());
}

QString pageTextHash(const PdfPageText& page) {
    return sha256(page.plainText.toUtf8());
}

SentEvidenceTrace makeSentEvidence(const RagEvidence& evidence) {
    SentEvidenceTrace trace;
    trace.chunkId = evidence.chunkId;
    trace.pageStart = evidence.pageStart;
    trace.pageEnd = evidence.pageEnd;
    // The same serialization the model receives, not a re-implementation.
    trace.textSentToModel = ContextAssembler::evidenceBlock(evidence);
    trace.locations = evidence.locations;
    return trace;
}

CitationAudit auditCitations(const QString& rawOutput,
                             const QVector<RagEvidence>& sentEvidence,
                             const QString& documentHash) {
    CitationAudit audit;
    QSet<QString> allowed;
    for (const auto& item : sentEvidence) {
        if (!item.chunkId.isEmpty() && item.documentHash == documentHash)
            allowed.insert(item.chunkId);
    }
    const QRegularExpression pattern(citationSyntaxPattern());
    auto iterator = pattern.globalMatch(rawOutput);
    while (iterator.hasNext()) {
        const auto match = iterator.next();
        CitationMark mark;
        mark.rawMarker = match.captured(0);
        mark.chunkId = match.captured(1);
        mark.valid = allowed.contains(mark.chunkId);
        audit.marks.append(mark);
        ++audit.totalParsedMarkers;
        if (mark.valid)
            ++audit.validMarkers;
        else
            ++audit.unknownIdMarkers;
    }
    return audit;
}

QVector<SourceRanges> evidenceRanges(const QVector<RagEvidence>& evidence,
                                     const QString& documentHash) {
    QVector<SourceRanges> ranges;
    ranges.reserve(evidence.size());
    for (const auto& item : evidence) {
        if (item.documentHash == documentHash)
            ranges.append(SourceRanges{item.chunkId, item.locations});
    }
    return ranges;
}

Coverage validateAnchors(const QVector<PdfPageText>& pages,
                         const QVector<GoldAnchor>& anchors) {
    Coverage coverage;
    QHash<int, QString> pageHashes;
    for (const auto& anchor : anchors) {
        const QString reason = anchorError(anchor, pages, pageHashes);
        coverage.goldAnchors.append(AnchorAudit{
            anchor.pageIndex, anchor.charStart, anchor.charLength, reason});
        if (reason.isEmpty())
            ++coverage.validAnchors;
        else
            ++coverage.invalidAnchors;
    }
    if (coverage.invalidAnchors > 0) {
        coverage.anchorStatus = coverage.validAnchors > 0
                                    ? QStringLiteral("partial")
                                    : QStringLiteral("invalid");
    } else if (coverage.validAnchors > 0) {
        coverage.anchorStatus = QStringLiteral("valid");
    }
    return coverage;
}

std::optional<double> spanCoverage(const QVector<PdfPageText>& pages,
                                   const Coverage& coverage,
                                   const QVector<SourceRanges>& ranges) {
    if (coverage.validAnchors == 0)
        return std::nullopt;

    QHash<int, QVector<std::pair<qsizetype, qsizetype>>> intervals;
    for (const auto& anchor : coverage.goldAnchors) {
        if (anchor.reason.isEmpty())
            intervals[anchor.pageIndex];
    }
    for (const auto& item : ranges) {
        for (const auto& location : item.locations) {
            auto page = intervals.find(location.pageIndex);
            if (page == intervals.end() || location.charStart < 0 ||
                location.charLength <= 0)
                continue;
            const qint64 end = qint64(location.charStart) + location.charLength;
            if (end <= pages.at(location.pageIndex).plainText.size())
                page->append({location.charStart, qsizetype(end)});
        }
    }
    for (auto& page : intervals)
        std::ranges::sort(page);

    int complete = 0;
    for (const auto& anchor : coverage.goldAnchors) {
        if (!anchor.reason.isEmpty())
            continue;
        const auto& page = intervals.constFind(anchor.pageIndex).value();
        const auto& text = pages.at(anchor.pageIndex).plainText;
        qsizetype coveredUntil = anchor.charStart;
        const qsizetype anchorEnd = coveredUntil + anchor.charLength;
        for (const auto& [start, end] : page) {
            if (end <= coveredUntil)
                continue;
            if (!whitespaceOnly(text, coveredUntil,
                                qBound(coveredUntil, start, anchorEnd)))
                break;
            coveredUntil = qMin(end, anchorEnd);
            if (coveredUntil == anchorEnd)
                break;
        }
        if (whitespaceOnly(text, coveredUntil, anchorEnd))
            ++complete;
    }
    return double(complete) / coverage.validAnchors;
}

QJsonObject RunTrace::toJson() const {
    QJsonArray sent;
    for (const auto& item : sentEvidence) {
        sent.append(QJsonObject{{"chunk_id", item.chunkId},
                                {"page_start", item.pageStart},
                                {"page_end", item.pageEnd},
                                {"text_sent_to_model", item.textSentToModel},
                                {"locations", locationsJson(item.locations)}});
    }
    return QJsonObject{
        {"schema_id", QString::fromLatin1(kRunTraceSchemaId)},
        {"run_id", runId},
        {"case_id", caseId},
        {"document_hash", documentHash},
        {"case_error", caseError},
        {"case_input", QJsonObject{{"question_sha256", questionHash},
                                   {"gold_sha256", goldHash},
                                   {"corpus_version", corpusVersion}}},
        {"reproducibility", reproducibilityJson(reproducibility)},
        {"retrieval_config", retrievalConfig},
        {"stages", QJsonObject{{"extraction", stageJson(stages.extraction)},
                               {"indexing", stageJson(stages.indexing)},
                               {"retrieval", stageJson(stages.retrieval)},
                               {"expansion", stageJson(stages.expansion)},
                               {"assembly", stageJson(stages.assembly)},
                               {"sent", stageJson(stages.sent)}}},
        {"sent_evidence", sent},
        {"citation_syntax_contract", citationSyntaxPattern()},
        {"raw_model_output", generation.rawOutput},
        {"citation_audit", citationAuditJson(citationAudit)},
        {"generation",
         QJsonObject{
             {"invoked", generation.invoked},
             {"dispatched", generation.dispatched},
             {"error", generation.error},
             {"prompt_eval_tokens", generation.promptEvalTokens},
             {"generated_tokens", nullable(generation.generatedTokens)},
             {"estimated_input_tokens", generation.estimatedInputTokens},
             {"latency_ms", generation.latencyMs}}},
        {"deterministic_checks", coverageJson(coverage)}};
}

}  // namespace Rag::Eval
