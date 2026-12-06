#pragma once

#include "rag/domain/RagTypes.h"

namespace Rag {

struct EmbeddingResolution {
    bool success = false;
    /** The service reports the model but it cannot embed. */
    bool unsupported = false;
    QString error;
    RagEmbeddingIdentity identity;
};

/**
 * Resolve a configured endpoint + model tag into an immutable vector identity.
 *
 * The resolver is used by the indexing and query workflows, never by the
 * settings dialog alone. Positive results are cached briefly; callers that must
 * detect a model update pass `forceRefresh`. Concurrent normal callers share an
 * in-flight request, while force refresh starts a separate request.
 */
class EmbeddingIdentityResolver {
public:
    static EmbeddingResolution resolve(const QString& endpoint,
                                       const QString& model, int timeoutMs,
                                       const RagCancellationToken& cancel,
                                       bool forceRefresh = false);

    /** Drop all cached resolutions (tests, endpoint change, explicit refresh).
     */
    static void clearCache();

    static QString policyId();
};

}  // namespace Rag
