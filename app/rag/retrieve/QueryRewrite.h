#pragma once

#include <QString>
#include <QUrl>

#include "rag/domain/RagTypes.h"

namespace Rag {

class QueryRewrite {
public:
    static QString rewrite(const QString& query);
    static QString rewriteWithModel(const QString& query, const QString& model,
                                    const QUrl& endpoint,
                                    const RagCancellationToken& cancel,
                                    QString* error = nullptr);
    static QString normalizedText(const QString& query);
    static bool equivalent(const QString& original, const QString& rewritten,
                           bool vectorAvailable);
};

}  // namespace Rag
