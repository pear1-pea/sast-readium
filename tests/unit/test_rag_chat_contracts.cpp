#include <QCryptographicHash>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QPdfWriter>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>

#include "rag/chat/ContextAssembler.h"
#include "rag/chat/OllamaChatProvider.h"
#include "rag/chat/PageImageRenderer.h"
#include "rag/embedding/OllamaEmbeddingProvider.h"
#include "rag_test_identity.h"

using namespace Rag;

namespace {
class ChatServer : public QObject {
public:
    QTcpServer server;
    QVector<QJsonObject> requests;
    bool streamWithoutEnd = false;
    bool rejectImages = false;
    QByteArray rejectionBody = "{\"error\":\"image context is too large\"}\n";
    bool respond = true;

    ChatServer() {
        connect(&server, &QTcpServer::newConnection, this, [this]() {
            while (server.hasPendingConnections()) {
                QTcpSocket* socket = server.nextPendingConnection();
                connect(socket, &QTcpSocket::disconnected, socket,
                        &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, this, [this, socket]() {
                    QByteArray buffer =
                        socket->property("buffer").toByteArray() +
                        socket->readAll();
                    socket->setProperty("buffer", buffer);
                    if (socket->property("responded").toBool())
                        return;
                    const int split = buffer.indexOf("\r\n\r\n");
                    if (split < 0)
                        return;
                    int length = 0;
                    for (const auto& line : buffer.left(split).split('\n')) {
                        if (line.toLower().startsWith("content-length:"))
                            length = line.mid(15).trimmed().toInt();
                    }
                    if (buffer.size() < split + 4 + length)
                        return;
                    socket->setProperty("responded", true);
                    const auto request =
                        QJsonDocument::fromJson(buffer.mid(split + 4, length))
                            .object();
                    requests.append(request);
                    if (!respond)
                        return;
                    bool hasImages = false;
                    for (const auto& message :
                         request.value("messages").toArray())
                        hasImages |= !message.toObject()
                                          .value("images")
                                          .toArray()
                                          .isEmpty();
                    QByteArray body;
                    if (rejectImages && hasImages)
                        body = rejectionBody;
                    else
                        body =
                            "{\"message\":{\"content\":\"Answer\"},\"done\":"
                            "true,\"prompt_eval_count\":12,\"load_duration\":"
                            "123456,\"prompt_eval_duration\":789012}\n";
                    if (streamWithoutEnd) {
                        socket->write(
                            "HTTP/1.1 200 OK\r\nContent-Type: "
                            "application/x-ndjson\r\nConnection: "
                            "close\r\n\r\n");
                        auto* timer = new QTimer(socket);
                        timer->setInterval(10);
                        connect(timer, &QTimer::timeout, socket, [socket]() {
                            socket->write(
                                "{\"message\":{\"content\":\"x\"},\"done\":"
                                "false}\n");
                        });
                        timer->start();
                    } else {
                        socket->write(
                            "HTTP/1.1 200 OK\r\nContent-Type: "
                            "application/x-ndjson\r\nContent-Length: " +
                            QByteArray::number(body.size()) +
                            "\r\nConnection: close\r\n\r\n" + body);
                        socket->disconnectFromHost();
                    }
                });
            }
        });
    }
    QUrl url() const {
        return QUrl(QStringLiteral("http://127.0.0.1:%1/api/chat")
                        .arg(server.serverPort()));
    }
};

ChatRequest requestWithImage() {
    ChatRequest request;
    request.question = "What does the figure show?";
    request.documentHash = "document";
    request.generation = 7;
    PageImage image;
    image.documentHash = request.documentHash;
    image.generation = request.generation;
    image.pageIndex = 2;
    image.jpegBase64 = QByteArray("jpeg").toBase64();
    request.images = {image};
    return request;
}
}  // namespace

class TestRagChatContracts : public QObject {
    Q_OBJECT
private slots:
    void keepAliveAndMetrics_data() {
        QTest::addColumn<int>("policy");
        QTest::newRow("server-default")
            << int(KeepAlivePolicy::FollowServerDefault);
        QTest::newRow("release") << int(KeepAlivePolicy::ReleaseAfterReply);
        QTest::newRow("extend") << int(KeepAlivePolicy::ExtendRetention);
    }
    void keepAliveAndMetrics() {
        QFETCH(int, policy);
        ChatServer server;
        QVERIFY(server.server.listen(QHostAddress::LocalHost));
        OllamaChatProvider provider("fixture", server.url());
        ChatRequest request;
        request.question = "question";
        request.keepAlivePolicy = KeepAlivePolicy(policy);
        auto* task = provider.generate(request, this);
        QSignalSpy completed(task, &ChatTask::completed);
        QSignalSpy metrics(task, &ChatTask::metricsReady);
        task->start();
        QTRY_COMPARE(completed.size(), 1);
        QCOMPARE(server.requests.size(), 1);
        const auto body = server.requests.first();
        QCOMPARE(body["messages"].toArray(),
                 ContextAssembler::messages(request));
        if (request.keepAlivePolicy == KeepAlivePolicy::FollowServerDefault)
            QVERIFY(!body.contains("keep_alive"));
        else if (request.keepAlivePolicy == KeepAlivePolicy::ReleaseAfterReply)
            QCOMPARE(body["keep_alive"].toInt(), 0);
        else
            QCOMPARE(body["keep_alive"].toString(), QString("10m"));
        QCOMPARE(metrics.size(), 1);
        const auto result =
            qvariant_cast<RagRequestMetrics>(metrics.first().first());
        QCOMPARE(result.loadDurationNs, qint64(123456));
        QCOMPARE(result.promptEvalDurationNs, qint64(789012));
        QCOMPARE(result.promptTokens, 12);
        QVERIFY(result.timeToFirstContentMs >= 0);
    }
    void deadlineSurvivesStreamingProgress() {
        ChatServer server;
        server.streamWithoutEnd = true;
        QVERIFY(server.server.listen(QHostAddress::LocalHost));
        OllamaChatProvider provider("fixture", server.url(), 2000, 2000);
        ChatRequest request;
        // The payload is prepared off the UI thread, so the budget must also
        // cover thread-pool startup on a loaded CI runner. It still has to be
        // shorter than the 2 s idle timeout to fire mid-stream.
        request.cancellation.deadline = QDeadlineTimer(500);
        auto* task = provider.generate(request, this);
        QSignalSpy failed(task, &ChatTask::failed);
        QSignalSpy completed(task, &ChatTask::completed);
        task->start();
        QTRY_COMPARE_WITH_TIMEOUT(failed.size(), 1, 3000);
        QCOMPARE(qvariant_cast<RagChatFailure>(failed.first().first()),
                 RagChatFailure::Timeout);
        QCOMPARE(completed.size(), 0);
        QCOMPARE(server.requests.size(), 1);
    }
    void cancelledBeforeSendMakesNoRequest() {
        ChatServer server;
        QVERIFY(server.server.listen(QHostAddress::LocalHost));
        OllamaChatProvider provider("fixture", server.url());
        ChatRequest request;
        request.cancellation.cancel();
        auto* task = provider.generate(request, this);
        QSignalSpy cancelled(task, &ChatTask::cancelled);
        task->start();
        QCOMPARE(cancelled.size(), 1);
        QTest::qWait(30);
        QVERIFY(server.requests.isEmpty());
    }
    void cancelledDuringPreparationMakesNoRequest() {
        ChatServer server;
        QVERIFY(server.server.listen(QHostAddress::LocalHost));
        OllamaChatProvider provider("fixture", server.url());
        auto* task = provider.generate({}, this);
        QSignalSpy cancelled(task, &ChatTask::cancelled);
        QSignalSpy completed(task, &ChatTask::completed);
        task->start();
        task->cancel();
        QCOMPARE(cancelled.size(), 1);
        QTest::qWait(100);
        QVERIFY(server.requests.isEmpty());
        QCOMPARE(completed.size(), 0);
        delete task;
    }
    void destroyedDuringPreparationMakesNoRequest() {
        ChatServer server;
        QVERIFY(server.server.listen(QHostAddress::LocalHost));
        OllamaChatProvider provider("fixture", server.url());
        auto* task = provider.generate({}, this);
        task->start();
        delete task;
        QTest::qWait(100);
        QVERIFY(server.requests.isEmpty());
    }
    void staleImageNeverSent() {
        ChatServer server;
        QVERIFY(server.server.listen(QHostAddress::LocalHost));
        OllamaChatProvider provider("fixture", server.url());
        auto request = requestWithImage();
        request.images.first().generation++;
        auto* task = provider.generate(request, this);
        QSignalSpy failed(task, &ChatTask::failed);
        task->start();
        QCOMPARE(failed.size(), 1);
        QTest::qWait(30);
        QVERIFY(server.requests.isEmpty());
    }
    void rejectedVisualRequestRetriesTextOnce() {
        ChatServer server;
        server.rejectImages = true;
        QVERIFY(server.server.listen(QHostAddress::LocalHost));
        OllamaChatProvider provider("fixture", server.url());
        auto request = requestWithImage();
        request.cancellation.deadline = QDeadlineTimer(2000);
        auto* task = provider.generate(request, this);
        QSignalSpy completed(task, &ChatTask::completed);
        QSignalSpy fallback(task, &ChatTask::imageFallback);
        QSignalSpy failed(task, &ChatTask::failed);
        task->start();
        QTRY_COMPARE(completed.size(), 1);
        QCOMPARE(failed.size(), 0);
        QCOMPARE(fallback.size(), 1);
        QCOMPARE(server.requests.size(), 2);
        const auto imageMessage =
            server.requests[0]["messages"].toArray().last().toObject();
        QCOMPARE(imageMessage["images"].toArray().size(), 1);
        QVERIFY(imageMessage["content"].toString().contains("page 3"));
        QVERIFY(!server.requests[1]["messages"]
                     .toArray()
                     .last()
                     .toObject()
                     .contains("images"));
    }
    void unrelatedContextRejectionDoesNotDropImages() {
        ChatServer server;
        server.rejectImages = true;
        server.rejectionBody = "{\"error\":\"context length exceeded\"}\n";
        QVERIFY(server.server.listen(QHostAddress::LocalHost));
        OllamaChatProvider provider("fixture", server.url());
        auto request = requestWithImage();
        request.cancellation.deadline = QDeadlineTimer(2000);
        auto* task = provider.generate(request, this);
        QSignalSpy fallback(task, &ChatTask::imageFallback);
        QSignalSpy failed(task, &ChatTask::failed);
        task->start();
        QTRY_COMPARE(failed.size(), 1);
        QCOMPARE(fallback.size(), 0);
        QCOMPARE(server.requests.size(), 1);
    }
    void embeddingUsesSharedDeadline() {
        ChatServer server;
        server.respond = false;
        QVERIFY(server.server.listen(QHostAddress::LocalHost));
        OllamaEmbeddingProvider provider(testEmbeddingIdentity("fixture", "v1"),
                                         server.url(), 2000);
        RagCancellationToken cancel;
        cancel.deadline = QDeadlineTimer(80);
        QElapsedTimer elapsed;
        elapsed.start();
        QString error;
        QVERIFY(provider.embed({"question"}, cancel, &error).isEmpty());
        QVERIFY(!error.isEmpty());
        QVERIFY(elapsed.elapsed() < 1000);
    }
    void rendererChecksContentIdentityAndSize() {
        QTemporaryDir temporary;
        QVERIFY(temporary.isValid());
        const QString path = temporary.filePath("source.pdf");
        {
            QPdfWriter writer(path);
            QPainter painter(&writer);
            painter.drawText(100, 100, "First page");
            writer.newPage();
            painter.drawText(100, 100, "Second page");
        }
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QString hash = QString::fromLatin1(
            QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256)
                .toHex());
        QString error;
        const auto images =
            PageImageRenderer::render(path, hash, {0, 0, 1}, 9, {}, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(images.size(), 2);
        QCOMPARE(images.first().documentHash, hash);
        QCOMPARE(images.first().generation, quint64(9));
        const auto decoded =
            QImage::fromData(QByteArray::fromBase64(images.first().jpegBase64));
        QVERIFY(!decoded.isNull());
        QVERIFY(decoded.width() <= 1024 && decoded.height() <= 1024);
        QVERIFY(PageImageRenderer::render(path, "different hash", {0}, 10, {},
                                          &error)
                    .isEmpty());
        QVERIFY(!error.isEmpty());
    }
};

QTEST_MAIN(TestRagChatContracts)
#include "test_rag_chat_contracts.moc"
