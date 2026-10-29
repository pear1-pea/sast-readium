#include <QCoreApplication>
#include <QTextStream>
#include <QThread>

#include "rag/domain/RagTypes.h"
#include "rag/index/RagIndexStore.h"

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    if (argc < 2) {
        return 64;
    }
    Rag::RagIndexStore store;
    QString error;
    if (!store.open(QString::fromLocal8Bit(argv[1]), &error)) {
        QTextStream(stderr) << error << "\n";
        return 2;
    }
    Rag::DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/crash-helper.pdf");
    document.contentHash = QStringLiteral("crash-helper");
    document.pageCount = 1;
    Rag::PdfChunk chunk;
    chunk.id = QStringLiteral("crash-helper-chunk");
    chunk.document = document;
    chunk.text = QStringLiteral("crash helper evidence");
    chunk.chunkHash = QStringLiteral("crash-helper-hash");
    if (!store.replaceDocument(document, {chunk}, &error)) {
        QTextStream(stderr) << error << "\n";
        return 3;
    }
    Rag::RagEmbeddingIdentity identity;
    identity.provider = QStringLiteral("ollama");
    identity.endpoint = QStringLiteral("http://127.0.0.1:1");
    identity.model = QStringLiteral("crash-helper:latest");
    identity.revision = QStringLiteral("crash-helper-digest");
    identity.policy = QStringLiteral("ollama-embed-v1");
    QString buildId;
    if (!store.beginVectorBuild(document, identity, 1, &buildId, &error)) {
        QTextStream(stderr) << error << "\n";
        return 4;
    }
    Rag::RagCancellationToken cancel;
    if (!store.storeVectorBatch(buildId,
                                {{chunk.id, chunk.chunkHash, {}, {1.0f, 0.0f}}},
                                cancel, &error)) {
        QTextStream(stderr) << error << "\n";
        return 5;
    }
    QTextStream(stdout) << "ready\n" << Qt::flush;
    QThread::sleep(60);
    return 0;
}
