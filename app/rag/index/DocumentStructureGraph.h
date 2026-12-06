#pragma once

#include <QString>
#include <QVector>

#include "rag/domain/RagTypes.h"

namespace Rag {

struct DocumentStructureLink {
    QString sourceId;
    QString targetId;
    QString type;
    double weight = 0.0;
};

class DocumentStructureGraph {
public:
    static QString policyId();
    static QVector<DocumentStructureLink> build(
        const QVector<RagEvidence>& chunks,
        const RagCancellationToken& cancellation = {});
};

}  // namespace Rag
