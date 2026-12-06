#pragma once

#include "rag/embedding/EmbeddingProvider.h"
#include "rag/index/RagIndexStore.h"

namespace Rag {

struct RetrievalRankingPolicy {
    bool titleBoost = true;
    bool coverageBoost = true;
    bool lengthPenalty = true;
    bool pageDiversity = true;
};

class HybridRetriever {
public:
    enum class RetrievalMode { Hybrid, LexicalOnly, VectorOnly };
    explicit HybridRetriever(QString databasePath);
    QVector<RagEvidence> retrieve(
        const DocumentKey& document, const QString& query, int limit,
        EmbeddingProvider* provider, const RagCancellationToken& cancel,
        QString* error = nullptr, RetrievalSignals* retrievalSignals = nullptr,
        const QVector<RagEvidence>* reusableLexical = nullptr,
        QVector<RagEvidence>* lexicalOutput = nullptr,
        RetrievalMode mode = RetrievalMode::Hybrid,
        const RetrievalRankingPolicy& policy = {}) const;
    QVector<RagEvidence> retrieve(
        RagIndexStore& store, const DocumentKey& document, const QString& query,
        int limit, EmbeddingProvider* provider,
        const RagCancellationToken& cancel, QString* error = nullptr,
        RetrievalSignals* retrievalSignals = nullptr,
        const QVector<RagEvidence>* reusableLexical = nullptr,
        QVector<RagEvidence>* lexicalOutput = nullptr,
        RetrievalMode mode = RetrievalMode::Hybrid,
        const RetrievalRankingPolicy& policy = {}) const;

    static std::optional<double> lexicalCoverage(const QString& text,
                                                 const QString& query);

private:
    QString m_databasePath;
};

}  // namespace Rag
