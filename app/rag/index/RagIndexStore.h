#pragma once

#include <QSqlDatabase>
#include <QString>
#include <QVector>

#include "rag/domain/RagTypes.h"
#include "rag/index/DocumentStructureGraph.h"

namespace Rag {

class RagIndexStore {
public:
    struct VectorChunk {
        QString chunkId;
        QString chunkHash;
        QString text;
        QVector<float> vector;
    };
    struct GraphSnapshot {
        QString documentHash;
        QString chunkerPolicy;
        QString indexBuildId;
        QString linkPolicy;
        QVector<RagEvidence> chunks;
    };

    static QStringList queryTermsFor(const QString& query);
    static QString normalizedFtsQuery(const QString& query);

    QVector<RagEvidence> allEvidence(
        const DocumentKey& document, QString* error = nullptr,
        const RagCancellationToken* cancellation = nullptr) const;
    bool graphSnapshot(const DocumentKey& document, GraphSnapshot* snapshot,
                       const RagCancellationToken& cancellation = {},
                       QString* error = nullptr);
    bool publishGraphLinks(const GraphSnapshot& snapshot,
                           const QVector<DocumentStructureLink>& links,
                           const RagCancellationToken& cancellation = {},
                           QString* error = nullptr);
    bool ensureGraphLinks(const DocumentKey& document,
                          const RagCancellationToken& cancellation = {},
                          QString* error = nullptr);
    QVector<RagEvidence> linkedEvidence(const DocumentKey& document,
                                        const RagEvidence& anchor,
                                        int limit = 2,
                                        QString* error = nullptr) const;

    /** Current published (query-readable) vector build for one identity. */
    struct PublishedVectorInfo {
        bool found = false;
        QString buildId;
        int dimension = 0;
        int chunkCount = 0;
        int formatVersion = 0;
    };
    /** Metadata needed to decide whether a content hash is a usable cache hit.
     */
    struct CachedDocumentInfo {
        bool found = false;
        int pageCount = 0;
        int chunkCount = 0;
        QString extractorPolicy;
        QString chunkerPolicy;
        /** FTS rows for this content; zero means the index is not searchable.
         */
        int ftsChunkCount = 0;
        bool extractionCoverageKnown = false;
        QVector<int> limitedTextPages;
    };
    RagIndexStore();
    ~RagIndexStore();

    RagIndexStore(const RagIndexStore&) = delete;
    RagIndexStore& operator=(const RagIndexStore&) = delete;

    bool open(const QString& databasePath, QString* error = nullptr);
    void close();
    bool isOpen() const;

    bool replaceDocument(const DocumentKey& document,
                         const QVector<PdfChunk>& chunks,
                         QString* error = nullptr,
                         const RagCancellationToken* cancellation = nullptr);
    /** As above, recording the chunking strategy that produced the chunks. */
    bool replaceDocument(const DocumentKey& document,
                         const QVector<PdfChunk>& chunks,
                         const QString& chunkerPolicy, QString* error = nullptr,
                         const RagCancellationToken* cancellation = nullptr);
    /** As above, recording both extraction and chunking strategies. */
    bool replaceDocument(const DocumentKey& document,
                         const QVector<PdfChunk>& chunks,
                         const QString& extractorPolicy,
                         const QString& chunkerPolicy, QString* error = nullptr,
                         const RagCancellationToken* cancellation = nullptr,
                         const QVector<int>* limitedTextPages = nullptr);
    bool registerDocumentPath(
        const DocumentKey& document, QString* error = nullptr,
        const RagCancellationToken* cancellation = nullptr);
    /**
     * Point `canonicalPath` at a cached content hash.
     *
     * Unlike replaceDocument(), this does not write chunks: it removes stale
     * mappings of the same path to other hashes and prunes content that no
     * longer has a path, then adds the current mapping. Used by cache hits.
     */
    bool retargetDocumentPath(
        const DocumentKey& document, QString* error = nullptr,
        const RagCancellationToken* cancellation = nullptr);
    bool clearAll(QString* error = nullptr);
    /** Remove one path; delete content only when no other path references it.
     */
    bool removeDocumentPath(const QString& canonicalPath,
                            QString* error = nullptr);
    bool containsDocument(const DocumentKey& document,
                          QString* error = nullptr) const;
    /**
     * Look up cached metadata by content hash alone.
     *
     * A missing row is a normal cache miss (`info->found == false`), while a
     * query failure returns false and sets `error`; callers must not turn a
     * database error into a rebuild.
     */
    bool cachedDocumentInfo(const QString& contentHash,
                            CachedDocumentInfo* info,
                            QString* error = nullptr) const;
    bool documentStats(const DocumentKey& document,
                       RagDocumentIndexStats* stats,
                       QString* error = nullptr) const;
    int documentCount(QString* error = nullptr) const;
    /** True when the stored index was built with exactly this policy. */
    bool documentMatchesChunkerPolicy(const DocumentKey& document,
                                      const QString& policy,
                                      QString* error = nullptr) const;
    int documentChunkCount(const DocumentKey& document,
                           QString* error = nullptr) const;
    int vectorCount(const DocumentKey& document,
                    const RagEmbeddingIdentity& identity,
                    QString* error = nullptr) const;
    /** Published vectors across all documents and identities (not staged). */
    int publishedVectorCount(QString* error = nullptr) const;
    /**
     * Validate the published build, delete unusable rows and return usable
     * coverage. An invalid or incomplete published build is unpublished.
     */
    int pruneAndCountVectors(const DocumentKey& document,
                             const RagEmbeddingIdentity& identity,
                             QString* error = nullptr);
    /** Confirmed dimension of the published build, or 0. */
    int vectorSetDimension(const DocumentKey& document,
                           const RagEmbeddingIdentity& identity,
                           QString* error = nullptr) const;
    bool publishedVectorInfo(const DocumentKey& document,
                             const RagEmbeddingIdentity& identity,
                             PublishedVectorInfo* info,
                             QString* error = nullptr) const;

    /**
     * Start a staged build. Vectors written through storeVectorBatch() are not
     * visible to queries until publishVectorBuild() succeeds.
     */
    bool beginVectorBuild(const DocumentKey& document,
                          const RagEmbeddingIdentity& identity,
                          int expectedChunks, QString* buildId,
                          QString* error = nullptr);
    bool storeVectorBatch(const QString& buildId,
                          const QVector<VectorChunk>& chunks,
                          const RagCancellationToken& cancel,
                          QString* error = nullptr);
    bool publishVectorBuild(const QString& buildId,
                            const RagCancellationToken& cancel,
                            QString* error = nullptr);
    bool abortVectorBuild(const QString& buildId, QString* error = nullptr);
    QVector<VectorChunk> chunksMissingVectorsForBuild(
        const QString& buildId, int limit, QString* error = nullptr) const;

    QVector<RagEvidence> search(const DocumentKey& document,
                                const QString& query, int limit = 10,
                                QString* error = nullptr) const;
    /**
     * Compatibility wrapper: write one complete build and publish it
     * atomically. Used by tests and one-shot callers.
     */
    bool storeVectors(const DocumentKey& document,
                      const RagEmbeddingIdentity& identity,
                      const QVector<VectorChunk>& chunks,
                      const RagCancellationToken& cancel,
                      QString* error = nullptr);
    QVector<VectorChunk> loadVectors(const DocumentKey& document,
                                     const RagEmbeddingIdentity& identity,
                                     QString* error = nullptr) const;
    QVector<VectorChunk> chunksMissingVectors(
        const DocumentKey& document, const RagEmbeddingIdentity& identity,
        int limit, QString* error = nullptr) const;
    bool invalidateVectors(const DocumentKey& document,
                           const RagEmbeddingIdentity& identity,
                           QString* error = nullptr);
    /**
     * Remove aborted builds immediately and crashed Building builds older than
     * the lease threshold. Published Complete builds are never touched.
     */
    bool cleanupVectorBuilds(QString* error = nullptr);
    static int vectorFormatVersion();
    QVector<RagEvidence> evidenceByIds(const DocumentKey& document,
                                       const QStringList& ids,
                                       QString* error = nullptr) const;
    /**
     * Up to `radius` chunks before and after `anchor` in reading order
     * (page, character offset), excluding the anchor itself.
     */
    QVector<RagEvidence> adjacentChunks(const DocumentKey& document,
                                        const RagEvidence& anchor, int radius,
                                        QString* error = nullptr) const;

private:
    bool initializeSchema(QString* error);
    bool createSchema(QString* error);
    bool migrateSchemaFromVersionZero(QString* error);
    bool ensureChunkerPolicyColumn(QString* error);
    bool ensureGraphColumns(QString* error);
    bool ensureExtractorPolicyColumn(QString* error);
    bool ensureExtractionCoverageColumn(QString* error);
    bool migrateVectorIdentitySchema(QString* error);
    bool deleteVectorStateForHash(const QString& documentHash, QString* error);
    bool deleteContentForHash(const QString& documentHash, QString* error);
    static QString ftsQueryFor(const QString& query);
    static QString locationsToJson(const QVector<ChunkPageLocation>& locations);
    static QVector<ChunkPageLocation> locationsFromJson(const QString& json);
    static void setError(QString* error, const QString& message);

    QSqlDatabase m_database;
    QString m_connectionName;
};

}  // namespace Rag
