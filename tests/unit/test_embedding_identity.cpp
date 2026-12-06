#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QTimer>
#include <QtTest>

#include <thread>

#include "rag/config/RagSettings.h"
#include "rag/embedding/EmbeddingIdentityResolver.h"

using namespace Rag;

namespace {

class IdentityServer : public QObject {
public:
    IdentityServer() {
        connect(&m_server, &QTcpServer::newConnection, this, [this]() {
            while (QTcpSocket* socket = m_server.nextPendingConnection()) {
                connect(socket, &QTcpSocket::readyRead, socket,
                        [this, socket]() {
                            QByteArray buffer =
                                socket->property("buffer").toByteArray();
                            buffer += socket->readAll();
                            socket->setProperty("buffer", buffer);
                            if (!buffer.contains("\r\n\r\n") ||
                                socket->property("handled").toBool()) {
                                return;
                            }
                            socket->setProperty("handled", true);
                            handle(socket, buffer);
                        });
                connect(socket, &QTcpSocket::disconnected, socket,
                        &QObject::deleteLater);
            }
        });
    }

    bool listen() { return m_server.listen(QHostAddress::LocalHost); }
    QString endpoint() const {
        return QStringLiteral("http://127.0.0.1:%1").arg(m_server.serverPort());
    }

    QString model = QStringLiteral("model-a:latest");
    QStringList additionalModels;
    QString digest = QStringLiteral("digest-a");
    QJsonArray capabilities{QStringLiteral("embedding")};
    bool omitDigest = false;
    bool omitCapabilities = false;
    int tagsStatus = 200;
    int showStatus = 200;
    int tagsRequests = 0;
    int showRequests = 0;
    int responseDelayMs = 0;
    QString lastShowModel;

private:
    static QByteArray requestPath(const QByteArray& request) {
        const int firstSpace = request.indexOf(' ');
        if (firstSpace < 0) {
            return {};
        }
        const int secondSpace = request.indexOf(' ', firstSpace + 1);
        if (secondSpace < 0) {
            return {};
        }
        return request.mid(firstSpace + 1, secondSpace - firstSpace - 1);
    }

    void deliver(QTcpSocket* socket, int status, const QByteArray& body) {
        if (responseDelayMs <= 0) {
            respond(socket, status, body);
            return;
        }
        QTimer::singleShot(responseDelayMs, socket, [socket, status, body]() {
            respond(socket, status, body);
        });
    }

    void handle(QTcpSocket* socket, const QByteArray& request) {
        const QByteArray path = requestPath(request);
        if (path == "/api/tags") {
            ++tagsRequests;
            if (tagsStatus != 200) {
                deliver(socket, tagsStatus, R"({"error":"tags failed"})");
                return;
            }
            QJsonArray modelList;
            QStringList names{model};
            names += additionalModels;
            for (int i = 0; i < names.size(); ++i) {
                const QString& name = names.at(i);
                QJsonObject item{{QStringLiteral("name"), name}};
                if (!omitDigest) {
                    item.insert(
                        QStringLiteral("digest"),
                        i == 0 ? digest : digest + QLatin1Char('-') + name);
                }
                modelList.append(item);
            }
            deliver(socket, 200,
                    QJsonDocument(
                        QJsonObject{{QStringLiteral("models"), modelList}})
                        .toJson(QJsonDocument::Compact));
            return;
        }
        if (path == "/api/show") {
            ++showRequests;
            if (showStatus != 200) {
                deliver(socket, showStatus, R"({"error":"show failed"})");
                return;
            }
            const int bodyStart = request.indexOf("\r\n\r\n");
            if (bodyStart >= 0) {
                lastShowModel =
                    QJsonDocument::fromJson(request.mid(bodyStart + 4))
                        .object()
                        .value(QStringLiteral("model"))
                        .toString();
            }
            QJsonObject object;
            if (!omitCapabilities) {
                object.insert(QStringLiteral("capabilities"), capabilities);
            }
            deliver(socket, 200,
                    QJsonDocument(object).toJson(QJsonDocument::Compact));
            return;
        }
        deliver(socket, 404, R"({"error":"unknown"})");
    }

    static void respond(QTcpSocket* socket, int status,
                        const QByteArray& body) {
        const QByteArray header =
            "HTTP/1.1 " + QByteArray::number(status) +
            (status == 200 ? " OK" : " Error") +
            "\r\nContent-Type: application/json\r\nContent-Length: " +
            QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n";
        socket->write(header + body);
        socket->disconnectFromHost();
    }

    QTcpServer m_server;
};

}  // namespace

class TestEmbeddingIdentity : public QObject {
    Q_OBJECT

private slots:
    void init();
    void cleanup();

    void resolvesAndCaches();
    void digestChangeChangesKey();
    void forcedFailureDropsCachedResolution();
    void missingDigestIsRejected();
    void missingCapabilitiesIsRejected();
    void nonEmbeddingModelIsUnsupported();
    void missingModelIsRejected();
    void endpointIsPartOfIdentity();
    void implicitLatestTagIsCanonicalized();
    void onlyNonLatestVariantIsRejected();
    void latestWinsRegardlessOfTagOrder();
    void registryPortTagIsParsedCorrectly();
    void coalescesConcurrentResolutions();
    void cancelledWaiterDoesNotCancelSharedRequest();
    void olderForceResponseDoesNotOverwriteCache();
    void cancellationSkipsRequests();
};

void TestEmbeddingIdentity::init() { EmbeddingIdentityResolver::clearCache(); }
void TestEmbeddingIdentity::cleanup() {
    EmbeddingIdentityResolver::clearCache();
}

void TestEmbeddingIdentity::resolvesAndCaches() {
    IdentityServer server;
    QVERIFY(server.listen());
    RagCancellationToken cancel;
    const EmbeddingResolution first = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("model-a"), 2000, cancel);
    QVERIFY2(first.success, qPrintable(first.error));
    QVERIFY(first.identity.isResolved());
    QCOMPARE(first.identity.provider, QStringLiteral("ollama"));
    QCOMPARE(first.identity.endpoint, server.endpoint());
    QCOMPARE(first.identity.model, QStringLiteral("model-a:latest"));
    QCOMPARE(first.identity.revision, QStringLiteral("digest-a"));
    QCOMPARE(first.identity.policy, EmbeddingIdentityResolver::policyId());
    QCOMPARE(first.identity.dimension, 0);
    QCOMPARE(server.tagsRequests, 1);
    QCOMPARE(server.showRequests, 1);

    const EmbeddingResolution cached = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("model-a"), 2000, cancel);
    QVERIFY(cached.success);
    QCOMPARE(cached.identity.key(), first.identity.key());
    QCOMPARE(server.tagsRequests, 1);
    QCOMPARE(server.showRequests, 1);

    const EmbeddingResolution refreshed = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("model-a"), 2000, cancel, true);
    QVERIFY(refreshed.success);
    QCOMPARE(refreshed.identity.key(), first.identity.key());
    QCOMPARE(server.tagsRequests, 2);
    QCOMPARE(server.showRequests, 2);
}

void TestEmbeddingIdentity::digestChangeChangesKey() {
    IdentityServer server;
    QVERIFY(server.listen());
    RagCancellationToken cancel;
    const EmbeddingResolution before = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("model-a"), 2000, cancel);
    QVERIFY(before.success);
    server.digest = QStringLiteral("digest-b");
    const EmbeddingResolution after = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("model-a"), 2000, cancel, true);
    QVERIFY2(after.success, qPrintable(after.error));
    QVERIFY(before.identity.key() != after.identity.key());
}

void TestEmbeddingIdentity::forcedFailureDropsCachedResolution() {
    IdentityServer server;
    QVERIFY(server.listen());
    RagCancellationToken cancel;
    QVERIFY(EmbeddingIdentityResolver::resolve(
                server.endpoint(), QStringLiteral("model-a"), 2000, cancel)
                .success);

    server.tagsStatus = 500;
    QVERIFY(!EmbeddingIdentityResolver::resolve(server.endpoint(),
                                                QStringLiteral("model-a"), 2000,
                                                cancel, true)
                 .success);

    // A failed forced check must not leave the old digest usable.
    server.tagsStatus = 200;
    const int before = server.tagsRequests;
    const EmbeddingResolution recovered = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("model-a"), 2000, cancel, true);
    QVERIFY(recovered.success);
    QCOMPARE(server.tagsRequests, before + 1);
}

void TestEmbeddingIdentity::missingDigestIsRejected() {
    IdentityServer server;
    server.omitDigest = true;
    QVERIFY(server.listen());
    const EmbeddingResolution result = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("model-a"), 2000, {});
    QVERIFY(!result.success);
    QVERIFY(!result.identity.isResolved());
    QVERIFY(result.error.contains(QStringLiteral("digest")));
}

void TestEmbeddingIdentity::missingCapabilitiesIsRejected() {
    IdentityServer server;
    server.omitCapabilities = true;
    QVERIFY(server.listen());
    const EmbeddingResolution result = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("model-a"), 2000, {});
    QVERIFY(!result.success);
    QVERIFY(!result.unsupported);
    QVERIFY(result.error.contains(QStringLiteral("能力")));
}

void TestEmbeddingIdentity::nonEmbeddingModelIsUnsupported() {
    IdentityServer server;
    server.capabilities = QJsonArray{QStringLiteral("completion")};
    QVERIFY(server.listen());
    const EmbeddingResolution result = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("model-a"), 2000, {});
    QVERIFY(!result.success);
    QVERIFY(result.unsupported);
    QVERIFY(result.error.contains(QStringLiteral("不支持 embedding")));
}

void TestEmbeddingIdentity::missingModelIsRejected() {
    IdentityServer server;
    QVERIFY(server.listen());
    const EmbeddingResolution result = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("missing"), 2000, {});
    QVERIFY(!result.success);
    QVERIFY(result.error.contains(QStringLiteral("找不到模型")));
}

void TestEmbeddingIdentity::implicitLatestTagIsCanonicalized() {
    IdentityServer server;
    server.model = QStringLiteral("model-a:latest");
    QVERIFY(server.listen());
    const EmbeddingResolution alias = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("model-a"), 2000, {});
    QVERIFY2(alias.success, qPrintable(alias.error));
    QCOMPARE(alias.identity.model, QStringLiteral("model-a:latest"));

    const EmbeddingResolution canonical = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("model-a:latest"), 2000, {});
    QVERIFY(canonical.success);
    QCOMPARE(alias.identity.key(), canonical.identity.key());
}

void TestEmbeddingIdentity::onlyNonLatestVariantIsRejected() {
    IdentityServer server;
    server.model = QStringLiteral("model-a:567m");
    QVERIFY(server.listen());
    const EmbeddingResolution result = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("model-a"), 2000, {});
    QVERIFY(!result.success);
    QVERIFY(result.error.contains(QStringLiteral("latest")));
    QCOMPARE(server.showRequests, 0);
}

void TestEmbeddingIdentity::latestWinsRegardlessOfTagOrder() {
    IdentityServer server;
    server.model = QStringLiteral("model-a:567m");
    server.additionalModels = {QStringLiteral("model-a:latest")};
    QVERIFY(server.listen());
    const EmbeddingResolution result = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("model-a"), 2000, {});
    QVERIFY2(result.success, qPrintable(result.error));
    QCOMPARE(result.identity.model, QStringLiteral("model-a:latest"));
    QCOMPARE(server.lastShowModel, QStringLiteral("digest-a-model-a:latest"));
}

void TestEmbeddingIdentity::registryPortTagIsParsedCorrectly() {
    IdentityServer server;
    server.model = QStringLiteral("registry.example:5000/model:latest");
    QVERIFY(server.listen());
    const EmbeddingResolution result = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("registry.example:5000/model"), 2000,
        {});
    QVERIFY2(result.success, qPrintable(result.error));
    QCOMPARE(result.identity.model,
             QStringLiteral("registry.example:5000/model:latest"));
}

void TestEmbeddingIdentity::endpointIsPartOfIdentity() {
    IdentityServer first;
    IdentityServer second;
    QVERIFY(first.listen());
    QVERIFY(second.listen());
    const EmbeddingResolution a = EmbeddingIdentityResolver::resolve(
        first.endpoint(), QStringLiteral("model-a"), 2000, {});
    const EmbeddingResolution b = EmbeddingIdentityResolver::resolve(
        second.endpoint(), QStringLiteral("model-a"), 2000, {});
    QVERIFY(a.success);
    QVERIFY(b.success);
    QVERIFY(a.identity.key() != b.identity.key());
}

void TestEmbeddingIdentity::coalescesConcurrentResolutions() {
    IdentityServer server;
    server.responseDelayMs = 200;
    QVERIFY(server.listen());
    RagCancellationToken firstCancel;
    RagCancellationToken secondCancel;
    EmbeddingResolution second;
    std::thread waiter([&]() {
        second = EmbeddingIdentityResolver::resolve(
            server.endpoint(), QStringLiteral("model-a"), 3000, secondCancel);
    });
    QThread::msleep(30);
    const EmbeddingResolution first = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("model-a"), 3000, firstCancel);
    waiter.join();
    QVERIFY2(first.success, qPrintable(first.error));
    QVERIFY2(second.success, qPrintable(second.error));
    QCOMPARE(first.identity.key(), second.identity.key());
    QCOMPARE(server.tagsRequests, 1);
    QCOMPARE(server.showRequests, 1);
}

void TestEmbeddingIdentity::cancelledWaiterDoesNotCancelSharedRequest() {
    IdentityServer server;
    server.responseDelayMs = 300;
    QVERIFY(server.listen());
    RagCancellationToken cancelled;
    std::thread canceller([&]() {
        QThread::msleep(60);
        cancelled.cancel();
    });
    const EmbeddingResolution aborted = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("model-a"), 3000, cancelled);
    canceller.join();
    QVERIFY(!aborted.success);
    QVERIFY(aborted.error.contains(QStringLiteral("cancelled")));
    QCOMPARE(server.tagsRequests, 1);

    // The shared request must still complete and serve a later caller.
    RagCancellationToken retryCancel;
    const EmbeddingResolution recovered = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("model-a"), 3000, retryCancel);
    QVERIFY2(recovered.success, qPrintable(recovered.error));
    QCOMPARE(server.tagsRequests, 1);
    QCOMPARE(server.showRequests, 1);
}

void TestEmbeddingIdentity::olderForceResponseDoesNotOverwriteCache() {
    IdentityServer server;
    server.responseDelayMs = 300;
    QVERIFY(server.listen());
    RagCancellationToken oldCancel;
    EmbeddingResolution oldResult;
    std::thread older([&]() {
        oldResult = EmbeddingIdentityResolver::resolve(
            server.endpoint(), QStringLiteral("model-a"), 3000, oldCancel,
            true);
    });

    // Let the first /api/tags request reach the fixture before changing digest.
    QElapsedTimer timer;
    timer.start();
    while (server.tagsRequests == 0 && timer.elapsed() < 1000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
    QCOMPARE(server.tagsRequests, 1);
    server.digest = QStringLiteral("digest-b");

    RagCancellationToken freshCancel;
    const EmbeddingResolution fresh = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("model-a"), 3000, freshCancel, true);
    older.join();
    QVERIFY2(oldResult.success, qPrintable(oldResult.error));
    QVERIFY2(fresh.success, qPrintable(fresh.error));
    QCOMPARE(oldResult.identity.revision, QStringLiteral("digest-a"));
    QCOMPARE(fresh.identity.revision, QStringLiteral("digest-b"));

    const int requests = server.tagsRequests;
    RagCancellationToken cachedCancel;
    const EmbeddingResolution cached = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("model-a"), 3000, cachedCancel);
    QVERIFY2(cached.success, qPrintable(cached.error));
    QCOMPARE(cached.identity.revision, QStringLiteral("digest-b"));
    QCOMPARE(server.tagsRequests, requests);
}

void TestEmbeddingIdentity::cancellationSkipsRequests() {
    IdentityServer server;
    QVERIFY(server.listen());
    RagCancellationToken cancel;
    cancel.cancel();
    const EmbeddingResolution result = EmbeddingIdentityResolver::resolve(
        server.endpoint(), QStringLiteral("model-a"), 2000, cancel);
    QVERIFY(!result.success);
    QCOMPARE(result.error, QStringLiteral("Embedding cancelled"));
    QCOMPARE(server.tagsRequests, 0);
    QCOMPARE(server.showRequests, 0);
}

QTEST_GUILESS_MAIN(TestEmbeddingIdentity)
#include "test_embedding_identity.moc"
