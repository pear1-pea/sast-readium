#include "PageImageRenderer.h"

#include <poppler/qt6/poppler-qt6.h>
#include <QBuffer>
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QSet>

#include <memory>

namespace Rag {

QVector<PageImage> PageImageRenderer::render(
    const QString& filePath, const QString& documentHash,
    const QVector<int>& pages, quint64 generation,
    const RagCancellationToken& cancellation, QString* error) {
    if (error)
        error->clear();
    const auto fail = [error](const QString& message) -> QVector<PageImage> {
        if (error)
            *error = message;
        return {};
    };
    if (cancellation.isCancelled())
        return fail(QStringLiteral("Page image rendering cancelled"));
    if (documentHash.isEmpty() || pages.isEmpty())
        return {};

    // Read one immutable source snapshot so a path replacement cannot pair a
    // verified hash with bytes from another version of the document.
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly))
        return fail(QStringLiteral("Cannot read page image source"));
    QByteArray bytes;
    QCryptographicHash hash(QCryptographicHash::Sha256);
    while (!file.atEnd()) {
        if (cancellation.isCancelled())
            return fail(QStringLiteral("Page image rendering cancelled"));
        const QByteArray block = file.read(256 * 1024);
        if (block.isEmpty() && file.error() != QFileDevice::NoError)
            return fail(QStringLiteral("Cannot read page image source"));
        hash.addData(block);
        bytes += block;
    }
    if (QString::fromLatin1(hash.result().toHex()) != documentHash)
        return fail(
            QStringLiteral("Page image source changed; rebuild the index"));
    if (cancellation.isCancelled())
        return fail(QStringLiteral("Page image rendering cancelled"));

    struct ThreadDocument {
        QString contentHash;
        std::unique_ptr<Poppler::Document> document;
    };
    thread_local ThreadDocument context;
    if (!context.document || context.contentHash != documentHash) {
        context.document = Poppler::Document::loadFromData(bytes);
        context.contentHash = documentHash;
        if (context.document) {
            context.document->setRenderHint(Poppler::Document::Antialiasing,
                                            true);
            context.document->setRenderHint(Poppler::Document::TextAntialiasing,
                                            true);
        }
    }
    if (!context.document || context.document->isLocked())
        return fail(QStringLiteral("Cannot open page image document"));
    QVector<PageImage> result;
    QSet<int> seen;
    for (int pageIndex : pages) {
        if (result.size() >= 2)
            break;
        if (seen.contains(pageIndex))
            continue;
        seen.insert(pageIndex);
        if (cancellation.isCancelled())
            return fail(QStringLiteral("Page image rendering cancelled"));
        if (pageIndex < 0 || pageIndex >= context.document->numPages())
            return fail(QStringLiteral("Page image index out of range"));
        const std::unique_ptr<Poppler::Page> page(
            context.document->page(pageIndex));
        if (!page)
            return fail(QStringLiteral("Cannot read page image"));
        const QSizeF pageSize = page->pageSizeF();
        const double longestSide = qMax(pageSize.width(), pageSize.height());
        if (longestSide <= 0)
            return fail(QStringLiteral("Invalid page image size"));
        const double dpi = qMin(144.0, 72.0 * 1024.0 / longestSide);
        QImage image = page->renderToImage(dpi, dpi);
        if (cancellation.isCancelled())
            return fail(QStringLiteral("Page image rendering cancelled"));
        if (image.isNull())
            return fail(QStringLiteral("Page image rendering failed"));
        if (image.width() > 1024 || image.height() > 1024)
            image = image.scaled(1024, 1024, Qt::KeepAspectRatio,
                                 Qt::SmoothTransformation);
        QByteArray jpeg;
        QBuffer output(&jpeg);
        if (!output.open(QIODevice::WriteOnly) ||
            !image.save(&output, "JPEG", 85))
            return fail(QStringLiteral("Page image encoding failed"));
        PageImage attachment;
        attachment.documentHash = documentHash;
        attachment.pageIndex = pageIndex;
        attachment.generation = generation;
        attachment.jpegBase64 = jpeg.toBase64();
        result.append(std::move(attachment));
    }
    return result;
}

}  // namespace Rag
