#pragma once

#include <QUrl>

#include "EmbeddingProvider.h"

namespace Rag {

class OllamaEmbeddingProvider : public EmbeddingProvider {
public:
    explicit OllamaEmbeddingProvider(RagEmbeddingIdentity identity,
                                     int timeoutMs = 30000);
    /** Test seam: override the derived `/api/embed` URL. */
    OllamaEmbeddingProvider(RagEmbeddingIdentity identity, QUrl endpoint,
                            int timeoutMs = 30000);
    RagEmbeddingIdentity identity() const override { return m_identity; }
    QVector<QVector<float>> embed(const QStringList& texts,
                                  const RagCancellationToken& cancel,
                                  QString* error) override;

private:
    RagEmbeddingIdentity m_identity;
    QUrl m_endpoint;
    int m_timeoutMs;
};

}  // namespace Rag
