#pragma once

#include <QStringList>
#include <QVector>

#include "rag/domain/RagTypes.h"

namespace Rag {

class EmbeddingProvider {
public:
    virtual ~EmbeddingProvider() = default;
    /** Fully resolved identity used for both document and query vectors. */
    virtual RagEmbeddingIdentity identity() const = 0;
    virtual QVector<QVector<float>> embed(const QStringList& texts,
                                          const RagCancellationToken& cancel,
                                          QString* error) = 0;
};

}  // namespace Rag
