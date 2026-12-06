#pragma once

#include <QByteArray>
#include <QCryptographicHash>
#include <QDataStream>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QIODevice>
#include <QMetaType>
#include <QRectF>
#include <QSizeF>
#include <QString>
#include <QVector>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>

namespace Rag {

enum class RetrievalMode { HybridSearch, FullDocument };
enum class EvidenceConfidence { Unassessed, High, Medium, Low };
enum class ChannelBand { Unassessed, Weak, Intermediate, Strong };
enum class KeepAlivePolicy {
    FollowServerDefault,
    ReleaseAfterReply,
    ExtendRetention
};

struct RetrievalSignals {
    bool vectorConfigured = false;
    bool vectorAvailable = false;
    int lexicalCandidateCount = 0;
    int vectorCandidateCount = 0;
    std::optional<double> top1RawBm25;
    std::optional<double> top1LexicalScore;
    std::optional<double> lexicalTermCoverage;
    std::optional<double> top1VectorScore;
    std::optional<double> vectorTop10Margin;
};

struct RetrievalAssessment {
    EvidenceConfidence level = EvidenceConfidence::Unassessed;
    ChannelBand lexicalBand = ChannelBand::Unassessed;
    ChannelBand vectorBand = ChannelBand::Unassessed;
    bool hardInterceptionAllowed = false;
    QString bucketKey;
    QString reasonCode;
    RetrievalSignals retrievalSignals;
};

struct RagRequestMetrics {
    qint64 loadDurationNs = -1;
    qint64 promptEvalDurationNs = -1;
    qint64 timeToFirstContentMs = -1;
    int promptTokens = 0;
};

struct PageImage {
    QString documentHash;
    int pageIndex = -1;
    quint64 generation = 0;
    QByteArray jpegBase64;
    int estimatedTokens = 1536;
};

struct DocumentFingerprint {
    QString canonicalPath;
    qint64 fileSize = 0;
    QDateTime modifiedTime;

    bool operator==(const DocumentFingerprint& other) const {
        return canonicalPath == other.canonicalPath &&
               fileSize == other.fileSize && modifiedTime == other.modifiedTime;
    }
};

struct DocumentKey {
    QString canonicalPath;
    qint64 fileSize = 0;
    QDateTime modifiedTime;
    QString contentHash;
    int pageCount = 0;

    bool hasContentHash() const { return !contentHash.isEmpty(); }

    DocumentFingerprint fingerprint() const {
        return {canonicalPath, fileSize, modifiedTime};
    }
};

struct RagCancellationToken {
    std::shared_ptr<std::atomic_bool> flag =
        std::make_shared<std::atomic_bool>(false);
    QDeadlineTimer deadline{QDeadlineTimer::Forever};

    void cancel() const {
        if (flag) {
            flag->store(true, std::memory_order_relaxed);
        }
    }

    bool isCancelled() const {
        return deadline.hasExpired() ||
               (flag && flag->load(std::memory_order_relaxed));
    }
};

struct RagJobContext {
    QString jobId;
    DocumentKey document;
    quint64 generation = 0;
    RagCancellationToken cancellation;
    /** Optional worker-thread progress callback (marshal to the UI thread). */
    std::function<void(int processed, int total)> onProgress;

    bool isCancelled() const { return cancellation.isCancelled(); }
};

struct PdfTextBox {
    QString text;
    QRectF boundingRect;
    int charStart = 0;
    int charLength = 0;
    bool hasSpaceAfter = false;
};

struct PdfPageText {
    int pageIndex = -1;
    QString plainText;
    QString sectionPath;
    QSizeF pageSize;
    QVector<PdfTextBox> textBoxes;
    bool extractionSucceeded = false;

    bool hasText() const { return !plainText.trimmed().isEmpty(); }
};

struct ChunkPageLocation {
    int pageIndex = -1;
    int charStart = 0;
    int charLength = 0;
    QVector<QRectF> boundingRects;
};

struct PdfChunk {
    QString id;
    DocumentKey document;
    int pageStart = -1;
    int pageEnd = -1;
    QString text;
    QString sectionPath;
    int charStart = 0;
    int charLength = 0;
    QString chunkHash;
    QVector<ChunkPageLocation> locations;
};

struct RagEvidence {
    QString chunkId;
    QString documentHash;
    int pageStart = -1;
    int pageEnd = -1;
    QString text;
    QString sectionPath;
    QVector<ChunkPageLocation> locations;
    std::optional<double> rawBm25;
    double lexicalScore = 0.0;
    double vectorScore = 0.0;
    double rerankScore = 0.0;
    double finalScore = 0.0;
    int rank = -1;
};

struct RagCitation {
    QString chunkId;
    int pageStart = -1;
    int pageEnd = -1;
    QString sectionPath;
    QString snippet;
};

struct RagAnswer {
    /** Markdown with page-labelled inline citation links. */
    QString text;
    /** Clean text without citation markers, used for copy/history. */
    QString plainText;
    QVector<RagCitation> citations;
    int totalCitationMarkers = 0;
    int unknownCitationMarkers = 0;
    bool unverifiedAnswer = false;
};

/** Terminal reason for a chat generation attempt. */
enum class RagChatFailure {
    None,
    Timeout,
    Unreachable,
    ModelMissing,
    BudgetEvidence,
    ContextTooSmall,
    Rejected,
    Cancelled,
    Unknown
};

/** Lifecycle state of one conversation turn. */
enum class RagTurnState {
    Retrieving,
    Generating,
    Ready,
    Failed,
    Cancelled,
    AwaitingApproval
};

enum class RagIndexState {
    NotIndexed,
    CheckingCache,
    Extracting,
    Chunking,
    Indexing,
    Ready,
    Cancelled,
    Failed,
    Unsupported
};

enum class RagEmbeddingState {
    Disabled,
    Pending,
    Running,
    Ready,
    Failed,
    Cancelled
};

enum class RagIndexFailureReason {
    None,
    FileMissing,
    FileUnreadable,
    Encrypted,
    Corrupt,
    NoPages,
    ScannedImage,
    Database,
    FileChanged,
    Unknown
};

/**
 * Fully resolved embedding model identity.
 *
 * User configuration only supplies endpoint + model tag. Revision (the model
 * digest reported by the service), provider and encoding policy are resolved
 * at runtime, and the dimension is confirmed by the first successful batch.
 * Unresolved identities must not be used to load or store vectors.
 */
struct RagEmbeddingIdentity {
    QString provider;
    QString endpoint;
    QString model;
    /** Immutable service revision (Ollama digest) when known. */
    QString revision;
    /** Client encoding policy: input normalisation, prefixes, truncation. */
    QString policy;
    /** Confirmed output dimension; 0 until the first vector is produced. */
    int dimension = 0;

    bool isResolved() const {
        return !provider.isEmpty() && !endpoint.isEmpty() && !model.isEmpty() &&
               !revision.isEmpty() && !policy.isEmpty();
    }

    /**
     * Stable key for a vector set. Built from an explicit, versioned,
     * length-prefixed field order rather than string concatenation.
     * Dimension is deliberately excluded: it is validation data, not proof of
     * model compatibility.
     */
    QString key() const {
        if (!isResolved()) {
            return {};
        }
        QByteArray canonical;
        QDataStream stream(&canonical, QIODevice::WriteOnly);
        stream.setVersion(QDataStream::Qt_6_0);
        stream << quint32(1) << provider << endpoint << model << revision
               << policy;
        return QString::fromLatin1(
            QCryptographicHash::hash(canonical, QCryptographicHash::Sha256)
                .toHex());
    }

    bool isEmpty() const { return !isResolved(); }

    bool operator==(const RagEmbeddingIdentity& other) const {
        return provider == other.provider && endpoint == other.endpoint &&
               model == other.model && revision == other.revision &&
               policy == other.policy && dimension == other.dimension;
    }
    bool operator!=(const RagEmbeddingIdentity& other) const {
        return !(*this == other);
    }
};

struct RagDocumentSnapshot {
    DocumentKey key;
    QString filePath;
    RagIndexState state = RagIndexState::NotIndexed;
    RagIndexFailureReason failureReason = RagIndexFailureReason::None;
    quint64 generation = 0;
    int stageSequence = 0;
    int processedPages = 0;
    int totalPages = 0;
    int chunkCount = 0;
    QString error;
    QVector<int> limitedTextPages;
    RagEmbeddingState embeddingState = RagEmbeddingState::Disabled;
    RagEmbeddingIdentity embeddingIdentity;
    int embeddedChunkCount = 0;
    QString embeddingError;

    bool isReady() const { return state == RagIndexState::Ready; }
};

struct RagDocumentIndexStats {
    bool present = false;
    int chunkCount = 0;
    int vectorCount = 0;
    qint64 textBytes = 0;
    qint64 vectorBytes = 0;
};

struct RagIndexStats {
    qint64 databaseBytes = 0;
    int documentCount = 0;
    /** Sum of current published chunk counts across all identities/documents.
     */
    int cachedVectorCount = 0;
    RagDocumentIndexStats current;
};

}  // namespace Rag

Q_DECLARE_METATYPE(Rag::RetrievalMode)
Q_DECLARE_METATYPE(Rag::RetrievalAssessment)
Q_DECLARE_METATYPE(Rag::RagRequestMetrics)
Q_DECLARE_METATYPE(Rag::RagIndexStats)
Q_DECLARE_METATYPE(Rag::RagChatFailure)
Q_DECLARE_METATYPE(Rag::RagTurnState)
Q_DECLARE_METATYPE(Rag::RagEvidence)
Q_DECLARE_METATYPE(Rag::RagCitation)
Q_DECLARE_METATYPE(Rag::RagAnswer)
Q_DECLARE_METATYPE(QVector<Rag::RagEvidence>)
Q_DECLARE_METATYPE(QVector<Rag::RagCitation>)
