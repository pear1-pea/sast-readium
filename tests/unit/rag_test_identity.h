#pragma once

#include "rag/domain/RagTypes.h"

inline Rag::RagEmbeddingIdentity testEmbeddingIdentity(
    const QString& model = QStringLiteral("fixture"),
    const QString& revision = QStringLiteral("revision-1"), int dimension = 0,
    const QString& endpoint = QStringLiteral("http://127.0.0.1:11434"),
    const QString& policy = QStringLiteral("test-embed-v1")) {
    Rag::RagEmbeddingIdentity identity;
    identity.provider = QStringLiteral("ollama");
    identity.endpoint = endpoint;
    identity.model = model;
    identity.revision = revision;
    identity.policy = policy;
    identity.dimension = dimension;
    return identity;
}
