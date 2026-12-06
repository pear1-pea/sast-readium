#pragma once

#include <QString>
#include <QVector>

#include "rag/domain/RagTypes.h"

namespace Rag {

class PageImageRenderer {
public:
    // Call on a worker thread; each thread owns its Poppler document handle.
    static QVector<PageImage> render(const QString& filePath,
                                     const QString& documentHash,
                                     const QVector<int>& pages,
                                     quint64 generation,
                                     const RagCancellationToken& cancellation,
                                     QString* error = nullptr);
};

}  // namespace Rag
