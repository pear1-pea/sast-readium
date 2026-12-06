#pragma once

#include <QJsonObject>
#include <QString>
#include <QVector>

#include <optional>

#include "rag/domain/RagTypes.h"

namespace Rag::Eval {

/**
 * Versioned offline evaluation trace for one question.
 *
 * This is deliberately separate from the in-process evidence baseline report:
 * it records what was actually sent to the chat model, what the model returned
 * before citation cleanup, and the deterministic checks computed by the batch
 * runner.
 */
inline constexpr const char* kRunTraceSchemaId = "run_trace/v1";

/**
 * Regex source accepted by CitationValidator.
 *
 * Derived from the validator's own pattern so the runner audits exactly the
 * markers the product parses. Accepted forms: `[cite:ID]` and `[[cite:ID]]`.
 */
QString citationSyntaxPattern();

struct CitationMark {
    QString rawMarker;
    QString chunkId;
    bool valid = false;
};

struct CitationAudit {
    QVector<CitationMark> marks;
    int totalParsedMarkers = 0;
    int unknownIdMarkers = 0;
    int validMarkers = 0;
};

struct SentEvidenceTrace {
    QString chunkId;
    int pageStart = -1;
    int pageEnd = -1;
    QString textSentToModel;
    QVector<ChunkPageLocation> locations;
};

struct SamplingTrace {
    std::optional<double> temperature;
    std::optional<int> seed;
};

struct Reproducibility {
    QString gitCommit;
    std::optional<bool> sourceDirty;
    QString osArch;
    QString ollamaVersion;
    QString chatModel;
    QString chatModelDigest;
    QString embeddingModel;
    QString embeddingModelDigest;
    int contextWindowTokens = 0;
    SamplingTrace sampling;
};

struct GenerationTrace {
    bool invoked = false;
    bool dispatched = false;
    QString rawOutput;
    QString error;
    int promptEvalTokens = 0;
    std::optional<int> generatedTokens;
    qint64 estimatedInputTokens = 0;
    qint64 latencyMs = 0;
};

struct SourceRanges {
    QString chunkId;
    QVector<ChunkPageLocation> locations;
};

struct StageTrace {
    QVector<SourceRanges> ranges;
    std::optional<qint64> latencyMs;
    std::optional<double> spanCoverage;
    bool reused = false;
};

struct PipelineTrace {
    std::optional<StageTrace> extraction;
    std::optional<StageTrace> indexing;
    std::optional<StageTrace> retrieval;
    std::optional<StageTrace> expansion;
    std::optional<StageTrace> assembly;
    std::optional<StageTrace> sent;
};

/**
 * A gold source range inside one page's extracted text.
 *
 * `pageTextHash` is the hash of the page text the annotator saw. A mismatch
 * invalidates the anchor instead of silently reusing stale offsets.
 */
struct GoldAnchor {
    int pageIndex = -1;
    int charStart = 0;
    int charLength = 0;
    QString pageTextHash;
    QString exactText;
    std::optional<QString> prefix;
    std::optional<QString> suffix;
    QString status;
};

struct AnchorAudit {
    int pageIndex;
    int charStart;
    int charLength;
    QString reason;
};

struct Coverage {
    std::optional<double> spanCoverage;
    int validAnchors = 0;
    int invalidAnchors = 0;
    QString anchorStatus = QStringLiteral("absent");
    QVector<AnchorAudit> goldAnchors;
};

struct RunTrace {
    QString caseId;
    QString runId;
    QString documentHash;
    /** Extraction, indexing or retrieval failure for this case, if any. */
    QString caseError;
    QString questionHash;
    QString goldHash;
    QString corpusVersion;
    Reproducibility reproducibility;
    QJsonObject retrievalConfig;
    PipelineTrace stages;
    QVector<SentEvidenceTrace> sentEvidence;
    GenerationTrace generation;
    CitationAudit citationAudit;
    Coverage coverage;
    QJsonObject toJson() const;
};

QString sha256(const QByteArray& bytes);
QString pageTextHash(const PdfPageText& page);

SentEvidenceTrace makeSentEvidence(const RagEvidence& evidence);
QVector<SourceRanges> evidenceRanges(const QVector<RagEvidence>& evidence,
                                     const QString& documentHash);

/**
 * Audit raw model output against the evidence that was actually sent.
 * Invalid ids are counted here before CitationValidator drops them.
 */
CitationAudit auditCitations(const QString& rawOutput,
                             const QVector<RagEvidence>& sentEvidence,
                             const QString& documentHash);

Coverage validateAnchors(const QVector<PdfPageText>& pages,
                         const QVector<GoldAnchor>& anchors);

/** Fraction of valid spans covered by the union of the stage's source ranges.
 */
std::optional<double> spanCoverage(const QVector<PdfPageText>& pages,
                                   const Coverage& coverage,
                                   const QVector<SourceRanges>& ranges);

}  // namespace Rag::Eval
