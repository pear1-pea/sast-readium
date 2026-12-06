#include <QClipboard>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTextBrowser>
#include <QToolButton>
#include <QtTest>
#include "rag/chat/ContextAssembler.h"
#include "rag/chat/OllamaChatProvider.h"
#include "rag/controller/RagConversationModel.h"
#include "rag/domain/RagConversation.h"
#include "rag/embedding/OllamaEmbeddingProvider.h"
#include "rag/ui/AskPdfConversationView.h"
#include "rag/ui/AskPdfProgress.h"
#include "rag/ui/AskPdfState.h"
#include "rag/ui/AskPdfTurnCard.h"
#include "rag/ui/AskPdfWidget.h"
#include "rag_test_identity.h"
using namespace Rag;
class TestRagP3 : public QObject {
    Q_OBJECT
private slots:
    void askPdfStateCopy();
    void askPdfStatePanelActions();
    void askPdfProgressCopy();
    void askPdfStatusTextCopy();
    void progressBarReflectsIndexing();
    void turnCardActions();
    void lowConfidenceRequiresCurrentTurnApproval();
    void turnDiagnosticsFollowModel();
    void forceAnswerReachesWidget();
    void turnCardMarkdownAndCollapse();
    void citationPageLabels();
    void streamingHidesCitationMarkers();
    void streamingHidesSingleBracketMarkers();
    void echoedEvidenceHeadersStayInternal() {
        const QString headers = QStringLiteral(
            "[chunk_id=chunk_a]\n[pages=12-13]\n[page=12]\n[/chunk]");
        const QString raw = "before " + headers + " after [note] [1]";
        const QString expected =
            QStringLiteral("before \n\n\n after [note] [1]");
        const auto answer = CitationValidator::validate(raw, {}, "doc");
        QCOMPARE(answer.plainText, expected);
        QCOMPARE(answer.text, expected);
        QVERIFY(answer.citations.isEmpty());
        for (int split = 0; split <= raw.size(); ++split) {
            RagConversationModel model;
            RagConversationTurn turn;
            turn.id = "echo";
            model.appendTurn(turn);
            model.appendAnswerDelta(turn.id, raw.left(split));
            QVERIFY(!model.turn(turn.id)->answerText.contains("chunk_"));
            model.appendAnswerDelta(turn.id, raw.mid(split));
            QCOMPARE(model.turn(turn.id)->answerText, expected);
        }
        RagConversationModel longHeaderModel;
        RagConversationTurn longTurn;
        longTurn.id = "long-echo";
        longHeaderModel.appendTurn(longTurn);
        const QString longHeader = "[chunk_id=" + QString(700, 'x') + "]";
        for (const QChar character : longHeader) {
            longHeaderModel.appendAnswerDelta(longTurn.id, QString(character));
            QVERIFY(longHeaderModel.turn(longTurn.id)->answerText.isEmpty());
        }
        longHeaderModel.appendAnswerDelta(longTurn.id, "answer");
        QCOMPARE(longHeaderModel.turn(longTurn.id)->answerText,
                 QStringLiteral("answer"));
        for (const auto& partial :
             {QStringLiteral("[chunk_i"), QStringLiteral("[chunk_id=chunk_a"),
              QStringLiteral("[pages=12-")}) {
            QCOMPARE(CitationValidator::validate("answer " + partial, {}, "doc")
                         .plainText,
                     QStringLiteral("answer"));
        }
    }
    void beginAnswerDropsInterruptedMarker();
    void answerCopyShortcutKeepsPages();
    void conversationViewFollowsModel();
    void askPdfWidgetSubmitsAndClearsConversation();
    void statusAndSettingsButton();
    void limitedExtractionNoticeStaysSeparateFromNoEvidence() {
        AskPdfWidget widget;
        DocumentKey document;
        document.canonicalPath = QStringLiteral("/tmp/mixed.pdf");
        document.contentHash = QStringLiteral("mixed-document");
        document.pageCount = 359;
        widget.setDocumentContext(document);
        widget.setIndexState(RagIndexState::Ready, 3, {},
                             RagEmbeddingState::Disabled, 0, {},
                             RagIndexFailureReason::None, 359, 359, {336});
        auto* notice = widget.findChild<QLabel*>("askPdfExtractionNotice");
        QVERIFY(notice);
        QVERIFY(!notice->isHidden());
        QVERIFY(notice->text().contains(QStringLiteral("337")));
        QVERIFY(notice->text().contains(QStringLiteral("空白页或扫描图像")));
        widget.setClearing(true);
        QVERIFY(notice->isHidden());
        widget.setClearing(false);
        QVERIFY(!notice->isHidden());
        document.canonicalPath = QStringLiteral("/tmp/other.pdf");
        document.contentHash = QStringLiteral("other-document");
        widget.setDocumentContext(document);
        QVERIFY(notice->isHidden());
        widget.setIndexState(RagIndexState::Ready, 3);
        QVERIFY(notice->isHidden());
    }
    void citationLabels() {
        RagConversationTurn turn;
        turn.id = "turn_a";
        turn.state = RagTurnState::Ready;
        turn.answerText = "answer";

        RagCitation first;
        first.chunkId = "chunk_a";
        first.pageStart = 11;
        first.pageEnd = 11;
        first.sectionPath = "Methods";
        first.snippet = "Alpha evidence";
        turn.citations.append(first);

        RagCitation second;
        second.chunkId = "chunk_b";
        second.pageStart = 20;
        second.pageEnd = 21;
        second.snippet = "Beta evidence";
        turn.citations.append(second);

        AskPdfTurnCard card(turn);
        auto* list = card.findChild<QListWidget*>("turnCitationList");
        QVERIFY(list);
        QCOMPARE(list->count(), 2);
        QVERIFY(list->item(0)->text().contains("第 12 页"));
        QVERIFY(list->item(0)->text().contains("Methods"));
        QVERIFY(list->item(0)->text().contains("Alpha evidence"));
        QVERIFY(list->item(1)->text().contains("第 21–22 页"));
        QCOMPARE(list->item(0)->data(Qt::UserRole).toString(),
                 QString("chunk_a"));
    }

    void contextAndCitations() {
        RagEvidence item;
        item.chunkId = "chunk_one";
        item.documentHash = "doc";
        item.pageStart = 3;
        item.pageEnd = 3;
        item.sectionPath = "section one";
        item.text = QString(200, 'a');
        auto request =
            ContextAssembler::assemble("question", {item, item}, {}, 300);
        QVERIFY(request.context.size() <= 300);
        QCOMPARE(request.evidence.size(), 1);
        auto answer = CitationValidator::validate(
            "Answer [[cite:chunk_one]] [[cite:fake]] [[cite:chunk_one]]",
            request.evidence, "doc");
        QCOMPARE(answer.citations.size(), 1);
        QCOMPARE(answer.citations.first().chunkId, QString("chunk_one"));
        QCOMPARE(answer.citations.first().pageStart, 3);
        QCOMPARE(answer.citations.first().pageEnd, 3);
        QCOMPARE(answer.citations.first().sectionPath, QString("section one"));
        QCOMPARE(answer.citations.first().snippet.size(), 160);
        QVERIFY(answer.citations.first().snippet.endsWith("..."));
        QVERIFY(!answer.text.contains("[[cite:"));
        // Inline citations carry the page, and the copyable text keeps it too.
        QVERIFY(answer.text.contains(
            QStringLiteral("[第 4 页](readium-cite:chunk_one)")));
        QVERIFY(answer.plainText.contains(QStringLiteral("（第 4 页）")));
        QVERIFY(request.context.contains(QStringLiteral("[page=4]")));
        QCOMPARE(
            CitationValidator::validate("[[cite:chunk_one]]", {item}, "other")
                .citations.size(),
            0);
        QCOMPARE(
            ContextAssembler::assemble("q", {item}, {"q1", "a1", "incomplete"})
                .conversation,
            (QStringList{"q1", "a1"}));
    }

    void contextKeepsWholeEvidenceAtBudgetBoundary() {
        RagEvidence item;
        item.chunkId = "approval";
        item.documentHash = "doc";
        item.pageStart = item.pageEnd = 2;
        item.text =
            QStringLiteral("填写表单并提交。仅限已经通过审核的申请。🌍");
        item.locations = {
            {2, 80, int(item.text.size()), {QRectF(1, 2, 30, 4)}}};
        const auto full = ContextAssembler::assemble("q", {item}, {});
        QCOMPARE(full.evidence.size(), 1);
        const int exactBudget = full.context.size();
        const auto exact =
            ContextAssembler::assemble("q", {item}, {}, exactBudget);
        QCOMPARE(exact.context, full.context);
        QCOMPARE(exact.evidence.first().text, item.text);
        QCOMPARE(exact.evidence.first().locations.first().charStart, 80);
        QCOMPARE(exact.evidence.first().locations.first().charLength,
                 item.text.size());
        QCOMPARE(exact.evidence.first().locations.first().boundingRects,
                 item.locations.first().boundingRects);

        for (int budget : {-1, 0, 1, exactBudget - 1}) {
            const auto shortRequest =
                ContextAssembler::assemble("q", {item}, {}, budget);
            QVERIFY(shortRequest.context.isEmpty());
            QVERIFY(shortRequest.evidence.isEmpty());
            QVERIFY(CitationValidator::validate("[[cite:approval]]",
                                                shortRequest.evidence, "doc")
                        .citations.isEmpty());
        }
    }

    void contextSkipsOversizedBlocksAndContinues() {
        RagEvidence oversized;
        oversized.chunkId = "long";
        oversized.documentHash = "doc";
        oversized.text = QString(500, 'x') + " Only after approval.";
        RagEvidence small;
        small.chunkId = "small";
        small.documentHash = "doc";
        small.pageStart = small.pageEnd = 0;
        small.text = "Approval is required.";
        RagEvidence longHeader = small;
        longHeader.chunkId = QString(300, 'h');
        RagEvidence empty = small;
        empty.chunkId = "empty";
        empty.text.clear();

        const auto expected = ContextAssembler::assemble("q", {small}, {});
        const auto request = ContextAssembler::assemble(
            "q", {oversized, longHeader, empty, small, small}, {},
            expected.context.size());
        QCOMPARE(request.context, expected.context);
        QCOMPARE(request.evidence.size(), 1);
        QCOMPARE(request.evidence.first().chunkId, small.chunkId);
        QCOMPARE(request.evidence.first().text, small.text);
        const auto answer = CitationValidator::validate(
            "[[cite:long]] [[cite:small]]", request.evidence, "doc");
        QCOMPARE(answer.citations.size(), 1);
        QCOMPARE(answer.citations.first().chunkId, small.chunkId);
        QCOMPARE(answer.citations.first().snippet, small.text);
    }
    void chatRequestCarriesBudgetAndRealPromptTokens() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QByteArray received;
        connect(&server, &QTcpServer::newConnection, this, [&]() {
            auto* socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, socket,
                    [socket, &received]() {
                        received += socket->readAll();
                        if (socket->property("sent").toBool())
                            return;
                        const int headerEnd = received.indexOf("\r\n\r\n");
                        if (headerEnd < 0)
                            return;
                        int length = 0;
                        const auto lines = received.left(headerEnd).split('\n');
                        for (const auto& line : lines) {
                            if (line.toLower().startsWith("content-length:"))
                                length = line.mid(15).trimmed().toInt();
                        }
                        if (received.size() < headerEnd + 4 + length)
                            return;
                        socket->setProperty("sent", true);
                        const QByteArray body =
                            "{\"message\":{\"content\":\"ok\"},\"done\":false,"
                            "\"prompt_eval_count\":42}\n"
                            "{\"message\":{\"content\":\"\"},\"done\":true,"
                            "\"eval_count\":3}\n";
                        socket->write(
                            "HTTP/1.1 200 OK\r\nContent-Type: "
                            "application/x-ndjson\r\nContent-Length: " +
                            QByteArray::number(body.size()) +
                            "\r\nConnection: close\r\n\r\n" + body);
                    });
        });

        ChatRequest request;
        request.question = QStringLiteral("question");
        request.context = QStringLiteral("evidence");
        request.systemPrompt = QStringLiteral("custom system prompt");
        request.contextWindowTokens = 2048;
        request.maxOutputTokens = 512;
        request.tokenSafetyMargin = 64;

        OllamaChatProvider provider("fixture",
                                    QUrl(QString("http://127.0.0.1:%1/api/chat")
                                             .arg(server.serverPort())));
        auto* task = provider.generate(request, this);
        QSignalSpy done(task, &ChatTask::completed);
        QSignalSpy tokens(task, &ChatTask::promptEvaluated);
        QSignalSpy uploaded(task, &ChatTask::requestUploaded);
        QSignalSpy answerTokens(task, &ChatTask::answerEvaluated);
        task->start();
        QTRY_COMPARE(done.count(), 1);
        QCOMPARE(uploaded.count(), 1);
        QCOMPARE(tokens.count(), 1);
        QCOMPARE(tokens.first().first().toInt(), 42);
        QCOMPARE(answerTokens.count(), 1);
        QCOMPARE(answerTokens.first().first().toInt(), 3);

        const int headerEnd = received.indexOf("\r\n\r\n");
        QVERIFY(headerEnd > 0);
        int length = 0;
        const auto lines = received.left(headerEnd).split('\n');
        for (const auto& line : lines) {
            if (line.toLower().startsWith("content-length:"))
                length = line.mid(15).trimmed().toInt();
        }
        const auto body =
            QJsonDocument::fromJson(received.mid(headerEnd + 4, length))
                .object();
        const auto options = body.value("options").toObject();
        QCOMPARE(options.value("num_ctx").toInt(), 2048);
        QCOMPARE(options.value("num_predict").toInt(), 512);
        // Product requests leave sampling to the server default.
        QVERIFY(!options.contains("temperature"));
        QVERIFY(!options.contains("seed"));
        const auto messages = body.value("messages").toArray();
        QCOMPARE(messages.first().toObject().value("content").toString(),
                 request.systemPrompt);
        QCOMPARE(messages.last().toObject().value("content").toString(),
                 request.question + "\nEvidence:\n" + request.context);
        delete task;
    }

    void samplingOptionsAreOptional() {
        const auto fillOptions = [this](OllamaSamplingOptions sampling,
                                        QJsonObject* options) {
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            QByteArray received;
            connect(&server, &QTcpServer::newConnection, this, [&]() {
                auto* socket = server.nextPendingConnection();
                connect(
                    socket, &QTcpSocket::readyRead, socket,
                    [socket, &received]() {
                        received += socket->readAll();
                        if (socket->property("sent").toBool())
                            return;
                        const int headerEnd = received.indexOf("\r\n\r\n");
                        if (headerEnd < 0)
                            return;
                        int length = 0;
                        for (const auto& line :
                             received.left(headerEnd).split('\n')) {
                            if (line.toLower().startsWith("content-length:"))
                                length = line.mid(15).trimmed().toInt();
                        }
                        if (received.size() < headerEnd + 4 + length)
                            return;
                        socket->setProperty("sent", true);
                        const QByteArray body =
                            "{\"message\":{\"content\":\"ok\"},"
                            "\"done\":true}\n";
                        socket->write(
                            "HTTP/1.1 200 OK\r\nContent-Type: "
                            "application/x-ndjson\r\nContent-Length: " +
                            QByteArray::number(body.size()) +
                            "\r\nConnection: close\r\n\r\n" + body);
                    });
            });

            ChatRequest request;
            request.question = QStringLiteral("question");
            OllamaChatProvider provider(
                "fixture",
                QUrl(QString("http://127.0.0.1:%1/api/chat")
                         .arg(server.serverPort())),
                120000, 45000, sampling);
            auto* task = provider.generate(request, this);
            QSignalSpy done(task, &ChatTask::completed);
            task->start();
            QTRY_COMPARE(done.count(), 1);
            delete task;

            const int headerEnd = received.indexOf("\r\n\r\n");
            QVERIFY(headerEnd > 0);
            int length = 0;
            for (const auto& line : received.left(headerEnd).split('\n')) {
                if (line.toLower().startsWith("content-length:"))
                    length = line.mid(15).trimmed().toInt();
            }
            *options =
                QJsonDocument::fromJson(received.mid(headerEnd + 4, length))
                    .object()
                    .value("options")
                    .toObject();
        };

        QJsonObject defaults;
        fillOptions({}, &defaults);
        QVERIFY(!defaults.contains("temperature"));
        QVERIFY(!defaults.contains("seed"));

        OllamaSamplingOptions pinned;
        pinned.temperature = 0.0;
        pinned.seed = 7;
        QJsonObject configured;
        fillOptions(pinned, &configured);
        QCOMPARE(configured.value("temperature").toDouble(), 0.0);
        QCOMPARE(configured.value("seed").toInt(), 7);
    }

    void chatRejectsRequestOverBudget() {
        OllamaChatProvider provider("fixture");
        ChatRequest request;
        request.maxOutputTokens = 4096;
        auto* task = provider.generate(request, this);
        QSignalSpy failed(task, &ChatTask::failed);
        QSignalSpy done(task, &ChatTask::completed);
        QSignalSpy uploaded(task, &ChatTask::requestUploaded);
        task->start();
        QTRY_COMPARE(failed.count(), 1);
        QCOMPARE(done.count(), 0);
        QCOMPARE(uploaded.count(), 0);
        QVERIFY(!failed.first().at(1).toString().isEmpty());
        delete task;
    }

    void idleTimeoutAfterFirstLine() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        connect(&server, &QTcpServer::newConnection, this, [&]() {
            auto* socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, socket, [socket]() {
                socket->readAll();
                if (socket->property("sent").toBool())
                    return;
                socket->setProperty("sent", true);
                const QByteArray body =
                    "{\"message\":{\"content\":\"partial\"},\"done\":false}\n";
                socket->write(
                    "HTTP/1.1 200 OK\r\nContent-Type: "
                    "application/x-ndjson\r\nContent-Length: 100\r\n"
                    "Connection: keep-alive\r\n\r\n" +
                    body);
            });
        });

        OllamaChatProvider provider("fixture",
                                    QUrl(QString("http://127.0.0.1:%1/api/chat")
                                             .arg(server.serverPort())),
                                    500, 100);
        auto* task = provider.generate({}, this);
        QSignalSpy failed(task, &ChatTask::failed);
        QSignalSpy done(task, &ChatTask::completed);
        task->start();
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, 3000);
        QCOMPARE(done.count(), 0);
        delete task;
    }

    void slowStreamWithSmallIdleGapsCompletes() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        connect(&server, &QTcpServer::newConnection, this, [&]() {
            auto* socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, socket, [socket]() {
                socket->readAll();
                if (socket->property("sent").toBool())
                    return;
                socket->setProperty("sent", true);
                const QByteArray body =
                    "{\"message\":{\"content\":\"a\"},\"done\":false}\n"
                    "{\"message\":{\"content\":\"b\"},\"done\":false}\n"
                    "{\"message\":{\"content\":\"c\"},\"done\":false}\n"
                    "{\"message\":{\"content\":\"d\"},\"done\":true}\n";
                socket->write(
                    "HTTP/1.1 200 OK\r\nContent-Type: "
                    "application/x-ndjson\r\nContent-Length: " +
                    QByteArray::number(body.size()) +
                    "\r\nConnection: keep-alive\r\n\r\n" +
                    body.left(body.indexOf('\n') + 1));
                for (int i = 1; i < 4; ++i) {
                    QTimer::singleShot(100 * i, socket, [socket, body, i]() {
                        int start = 0;
                        for (int line = 0; line < i; ++line)
                            start = body.indexOf('\n', start) + 1;
                        const int end = body.indexOf('\n', start) + 1;
                        socket->write(body.mid(start, end - start));
                    });
                }
            });
        });

        OllamaChatProvider provider("fixture",
                                    QUrl(QString("http://127.0.0.1:%1/api/chat")
                                             .arg(server.serverPort())),
                                    500, 250);
        auto* task = provider.generate({}, this);
        QSignalSpy failed(task, &ChatTask::failed);
        QSignalSpy done(task, &ChatTask::completed);
        task->start();
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, 4000);
        QCOMPARE(failed.count(), 0);
        QCOMPARE(done.first().first().toString(), QString("abcd"));
        delete task;
    }

    void embeddingRequestRespectsConfiguredTimeout() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        connect(&server, &QTcpServer::newConnection, this, [&]() {
            auto* socket = server.nextPendingConnection();
            // Accept the request but never answer.
            connect(socket, &QTcpSocket::readyRead, socket,
                    [socket]() { socket->readAll(); });
        });

        OllamaEmbeddingProvider provider(
            testEmbeddingIdentity(QStringLiteral("fixture"),
                                  QStringLiteral("v1"), 2),
            QUrl(QStringLiteral("http://127.0.0.1:%1/api/embed")
                     .arg(server.serverPort())),
            100);
        RagCancellationToken cancel;
        QString error;
        QElapsedTimer timer;
        timer.start();
        const auto vectors =
            provider.embed({QStringLiteral("text")}, cancel, &error);
        QVERIFY(vectors.isEmpty());
        QVERIFY(!error.isEmpty());
        QVERIFY2(timer.elapsed() < 3000,
                 qPrintable(QString::number(timer.elapsed())));
    }

    void fragmentedStream() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        connect(&server, &QTcpServer::newConnection, this, [&]() {
            auto* socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, socket, [socket]() {
                const auto data = socket->readAll();
                if (!data.contains("POST") || socket->property("sent").toBool())
                    return;
                socket->setProperty("sent", true);
                QByteArray body =
                    "{\"message\":{\"content\":\"Hello\"},\"done\":false}\n"
                    "{\"message\":{\"content\":\" world\"},\"done\":true}\n";
                socket->write(
                    "HTTP/1.1 200 OK\r\nContent-Type: "
                    "application/x-ndjson\r\nContent-Length: " +
                    QByteArray::number(body.size()) +
                    "\r\nConnection: close\r\n\r\n" + body.left(13));
                QTimer::singleShot(20, socket, [socket, body]() {
                    socket->write(body.mid(13));
                    socket->disconnectFromHost();
                });
            });
        });
        OllamaChatProvider provider("fixture",
                                    QUrl(QString("http://127.0.0.1:%1/api/chat")
                                             .arg(server.serverPort())));
        auto* task = provider.generate({}, this);
        QSignalSpy done(task, &ChatTask::completed);
        QSignalSpy failed(task, &ChatTask::failed);
        task->start();
        QTRY_COMPARE(done.count(), 1);
        QCOMPARE(done.first().first().toString(), QString("Hello world"));
        QCOMPARE(failed.count(), 0);
        task->deleteLater();
    }
    void cancelBeforeStart() {
        OllamaChatProvider provider("fixture");
        auto* task = provider.generate({}, this);
        QSignalSpy cancelled(task, &ChatTask::cancelled);
        task->cancel();
        task->start();
        QCOMPARE(cancelled.count(), 1);
        delete task;
    }
    void cancelRunningRequest() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        OllamaChatProvider provider("fixture",
                                    QUrl(QString("http://127.0.0.1:%1/api/chat")
                                             .arg(server.serverPort())));
        auto* task = provider.generate({}, this);
        QSignalSpy cancelled(task, &ChatTask::cancelled);
        QSignalSpy done(task, &ChatTask::completed);
        QSignalSpy failed(task, &ChatTask::failed);
        task->start();
        QTRY_VERIFY(server.hasPendingConnections());
        task->cancel();
        QCOMPARE(cancelled.count(), 1);
        QCOMPARE(done.count(), 0);
        QCOMPARE(failed.count(), 0);
        delete task;
    }
    void streamErrors_data() {
        QTest::addColumn<QByteArray>("body");
        QTest::newRow("invalid-json") << QByteArray("not-json\n");
        QTest::newRow("server-error")
            << QByteArray("{\"error\":\"model missing\"}\n");
        QTest::newRow("missing-done") << QByteArray(
            "{\"message\":{\"content\":\"partial\"},\"done\":false}\n");
    }
    void streamErrors() {
        QFETCH(QByteArray, body);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        connect(&server, &QTcpServer::newConnection, this, [&]() {
            auto* socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, socket, [socket, body]() {
                socket->readAll();
                if (socket->property("sent").toBool())
                    return;
                socket->setProperty("sent", true);
                socket->write("HTTP/1.1 200 OK\r\nContent-Length: " +
                              QByteArray::number(body.size()) +
                              "\r\nConnection: close\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
        });
        OllamaChatProvider provider("fixture",
                                    QUrl(QString("http://127.0.0.1:%1/api/chat")
                                             .arg(server.serverPort())));
        auto* task = provider.generate({}, this);
        QSignalSpy failed(task, &ChatTask::failed);
        QSignalSpy done(task, &ChatTask::completed);
        task->start();
        QTRY_COMPARE(failed.count(), 1);
        QCOMPARE(done.count(), 0);
        delete task;
    }
};

void TestRagP3::askPdfStateCopy() {
    AskPdfViewInput input;
    input.hasDocument = true;
    input.indexState = RagIndexState::Ready;
    input.embeddingState = RagEmbeddingState::Ready;
    input.answerEnabled = true;

    QCOMPARE(askPdfViewState(input), AskPdfViewState::ReadyIdle);

    input.answerEnabled = false;
    auto view = askPdfStateView(input);
    QCOMPARE(view.state, AskPdfViewState::EvidenceOnly);
    QVERIFY(view.title.contains(QStringLiteral("未启用回答生成")));
    QCOMPARE(view.primaryText, QStringLiteral("配置本地模型"));
    QCOMPARE(view.primaryAction, AskPdfStateAction::OpenSettings);

    input.answerEnabled = true;
    input.hasSearched = true;
    view = askPdfStateView(input);
    QCOMPARE(view.state, AskPdfViewState::NoEvidence);
    QVERIFY(view.title.contains(QStringLiteral("没有找到足够相关的证据")));
    QCOMPARE(view.primaryAction, AskPdfStateAction::FocusQuery);

    input.hasSearched = false;
    input.embeddingState = RagEmbeddingState::Disabled;
    view = askPdfStateView(input);
    QCOMPARE(view.state, AskPdfViewState::SemanticUnavailable);
    QVERIFY(view.title.contains(QStringLiteral("语义检索不可用")));

    input.embeddingState = RagEmbeddingState::Ready;
    input.queryFailed = true;
    input.queryError = QStringLiteral("boom");
    view = askPdfStateView(input);
    QCOMPARE(view.state, AskPdfViewState::QueryFailed);
    QCOMPARE(view.detail, QStringLiteral("boom"));
    QCOMPARE(view.primaryAction, AskPdfStateAction::RetryQuery);

    input.queryFailed = false;
    input.answerFailed = true;
    input.answerError = QStringLiteral("chat failed");
    view = askPdfStateView(input);
    QCOMPARE(view.state, AskPdfViewState::AnswerFailed);
    QCOMPARE(view.primaryAction, AskPdfStateAction::RetryAnswer);
    QCOMPARE(view.secondaryAction, AskPdfStateAction::OpenSettings);

    input.answerFailed = false;
    input.hasDocument = false;
    QCOMPARE(askPdfViewState(input), AskPdfViewState::NoDocument);

    input.hasDocument = true;
    input.indexState = RagIndexState::Failed;
    input.failureReason = RagIndexFailureReason::Encrypted;
    view = askPdfStateView(input);
    QCOMPARE(view.state, AskPdfViewState::IndexFailed);
    QVERIFY(view.title.contains(QStringLiteral("加密")));
    QCOMPARE(view.primaryAction, AskPdfStateAction::RebuildIndex);

    input.failureReason = RagIndexFailureReason::Database;
    view = askPdfStateView(input);
    QVERIFY(view.title.contains(QStringLiteral("本地索引")));
    QCOMPARE(view.secondaryAction, AskPdfStateAction::ClearIndex);

    input.failureReason = RagIndexFailureReason::FileChanged;
    view = askPdfStateView(input);
    QVERIFY(view.title.contains(QStringLiteral("发生了变化")));
    QCOMPARE(view.primaryAction, AskPdfStateAction::RebuildIndex);

    input.indexState = RagIndexState::Unsupported;
    input.failureReason = RagIndexFailureReason::ScannedImage;
    view = askPdfStateView(input);
    QCOMPARE(view.state, AskPdfViewState::IndexUnsupported);
    QVERIFY(view.title.contains(QStringLiteral("扫描版")));
    QVERIFY(view.primaryText.isEmpty());

    input.indexState = RagIndexState::Ready;
    input.busy = true;
    QCOMPARE(askPdfViewState(input), AskPdfViewState::Searching);
}

void TestRagP3::askPdfStatePanelActions() {
    AskPdfWidget widget;
    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/example.pdf");
    document.contentHash = QStringLiteral("hash");
    widget.setDocumentContext(document);
    widget.setIndexState(RagIndexState::Ready, 3, {}, RagEmbeddingState::Ready,
                         3, {});

    auto* panel =
        widget.findChild<QWidget*>(QStringLiteral("askPdfStatePanel"));
    auto* title = widget.findChild<QLabel*>(QStringLiteral("askPdfStateTitle"));
    auto* primary =
        widget.findChild<QPushButton*>(QStringLiteral("askPdfStatePrimary"));
    QVERIFY(panel);
    QVERIFY(title);
    QVERIFY(primary);
    QVERIFY(!panel->isVisibleTo(&widget));

    QSignalSpy settingsSpy(&widget, &AskPdfWidget::settingsRequested);
    widget.setAnswerEnabled(false);
    QVERIFY(panel->isVisibleTo(&widget));
    QVERIFY(title->text().contains(QStringLiteral("未启用回答生成")));
    QCOMPARE(primary->text(), QStringLiteral("配置本地模型"));
    primary->click();
    QCOMPARE(settingsSpy.count(), 1);
}

void TestRagP3::askPdfProgressCopy() {
    AskPdfProgressInput input;
    input.embeddingsEnabled = true;
    input.indexState = RagIndexState::CheckingCache;
    auto view = askPdfProgressView(input);
    QVERIFY(view.visible);
    QVERIFY(view.indeterminate);
    QVERIFY(view.text.contains(QStringLiteral("校验文件")));

    input.indexState = RagIndexState::Extracting;
    input.totalPages = 12;
    input.processedPages = 3;
    view = askPdfProgressView(input);
    QVERIFY(view.visible);
    QVERIFY(!view.indeterminate);
    // Stage-local progress: 3 of 12 pages is 25%, not a cumulative 15%.
    QCOMPARE(view.percent, 25);
    QVERIFY(view.text.contains(QStringLiteral("阶段 1/4")));
    QVERIFY(view.text.contains(QStringLiteral("3/12")));

    input.indexState = RagIndexState::Chunking;
    input.processedPages = 6;
    view = askPdfProgressView(input);
    QVERIFY(view.indeterminate);
    QCOMPARE(view.percent, 0);
    QVERIFY(view.text.contains(QStringLiteral("阶段 2/4")));

    input.indexState = RagIndexState::Indexing;
    view = askPdfProgressView(input);
    QVERIFY(view.visible);
    QVERIFY(view.indeterminate);
    QCOMPARE(view.percent, 0);
    QVERIFY(view.text.contains(QStringLiteral("阶段 3/4")));

    input.indexState = RagIndexState::Ready;
    input.embeddingState = RagEmbeddingState::Pending;
    view = askPdfProgressView(input);
    QVERIFY(view.visible);
    QVERIFY(view.indeterminate);
    QVERIFY(view.text.contains(QStringLiteral("阶段 4/4")));

    input.embeddingState = RagEmbeddingState::Running;
    input.chunkCount = 100;
    input.embeddedChunkCount = 40;
    view = askPdfProgressView(input);
    QVERIFY(view.visible);
    QVERIFY(!view.indeterminate);
    QCOMPARE(view.percent, 40);
    QVERIFY(view.text.contains(QStringLiteral("40/100")));
    QVERIFY(view.text.contains(QStringLiteral("文本块")));

    input.embeddingState = RagEmbeddingState::Ready;
    view = askPdfProgressView(input);
    QVERIFY(!view.visible);

    input.embeddingsEnabled = false;
    input.embeddingState = RagEmbeddingState::Running;
    view = askPdfProgressView(input);
    QVERIFY(!view.visible);

    // Without embeddings the pipeline has three stages.
    input.indexState = RagIndexState::Extracting;
    input.processedPages = 3;
    view = askPdfProgressView(input);
    QVERIFY(view.text.contains(QStringLiteral("阶段 1/3")));

    input.indexState = RagIndexState::Failed;
    view = askPdfProgressView(input);
    QVERIFY(!view.visible);
}

void TestRagP3::askPdfStatusTextCopy() {
    AskPdfViewInput input;
    input.hasDocument = true;
    input.indexState = RagIndexState::NotIndexed;
    QCOMPARE(askPdfStatusText(input), QStringLiteral("尚未建立索引"));

    input.indexState = RagIndexState::Indexing;
    QCOMPARE(askPdfStatusText(input), QStringLiteral("正在建立搜索索引..."));

    input.indexState = RagIndexState::Ready;
    input.embeddingState = RagEmbeddingState::Ready;
    QVERIFY(askPdfStatusText(input).contains(QStringLiteral("索引就绪")));

    input.indexState = RagIndexState::Failed;
    input.failureReason = RagIndexFailureReason::Encrypted;
    QVERIFY(askPdfStatusText(input).contains(QStringLiteral("加密")));

    input.indexState = RagIndexState::Cancelled;
    QVERIFY(askPdfStatusText(input).contains(QStringLiteral("索引已取消")));

    input.hasDocument = false;
    input.indexState = RagIndexState::NotIndexed;
    QCOMPARE(askPdfStatusText(input), QStringLiteral("未打开 PDF"));
}

void TestRagP3::progressBarReflectsIndexing() {
    AskPdfWidget widget;
    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/progress.pdf");
    document.contentHash = QStringLiteral("progress-hash");
    widget.setDocumentContext(document);
    widget.setEmbeddingEnabled(true);

    auto* bar =
        widget.findChild<QProgressBar*>(QStringLiteral("askPdfProgress"));
    QVERIFY(bar);

    widget.setIndexState(RagIndexState::Extracting, 0, {},
                         RagEmbeddingState::Disabled, 0, {},
                         RagIndexFailureReason::None, 3, 12);
    QVERIFY(bar->isVisibleTo(&widget));
    QCOMPARE(bar->value(), 25);
    QVERIFY(bar->format().contains(QStringLiteral("阶段 1/4")));
    QVERIFY(bar->format().contains(QStringLiteral("3/12")));

    widget.setIndexState(RagIndexState::Ready, 100, {},
                         RagEmbeddingState::Running, 40, {},
                         RagIndexFailureReason::None, 12, 12);
    QVERIFY(bar->isVisibleTo(&widget));
    QCOMPARE(bar->value(), 40);
    QVERIFY(bar->format().contains(QStringLiteral("阶段 4/4")));

    widget.setIndexState(RagIndexState::Ready, 100, {},
                         RagEmbeddingState::Ready, 100, {},
                         RagIndexFailureReason::None, 12, 12);
    QVERIFY(!bar->isVisibleTo(&widget));
}

void TestRagP3::turnCardActions() {
    RagConversationTurn turn;
    turn.id = QStringLiteral("turn-a");
    turn.state = RagTurnState::Ready;
    turn.question = QStringLiteral("question");
    turn.answerText = QStringLiteral("answer");

    RagConversationTurn loading;
    loading.id = QStringLiteral("loading");
    loading.state = RagTurnState::Retrieving;
    AskPdfTurnCard loadingCard(loading);
    auto* skeleton =
        loadingCard.findChild<QLabel*>(QStringLiteral("turnSkeleton"));
    QVERIFY(skeleton);
    QVERIFY(skeleton->isVisibleTo(&loadingCard));

    AskPdfTurnCard card(turn);
    auto* copy = card.findChild<QPushButton*>(QStringLiteral("turnCopyButton"));
    auto* regenerate =
        card.findChild<QPushButton*>(QStringLiteral("turnRegenerateButton"));
    auto* stop = card.findChild<QPushButton*>(QStringLiteral("turnStopButton"));
    auto* retry =
        card.findChild<QPushButton*>(QStringLiteral("turnRetryButton"));
    QVERIFY(copy);
    QVERIFY(regenerate);
    QVERIFY(stop);
    QVERIFY(retry);

    QSignalSpy copySpy(&card, &AskPdfTurnCard::copyRequested);
    QSignalSpy regenerateSpy(&card, &AskPdfTurnCard::regenerateRequested);
    QSignalSpy stopSpy(&card, &AskPdfTurnCard::stopRequested);

    QVERIFY(copy->isVisibleTo(&card));
    copy->click();
    QCOMPARE(copySpy.count(), 1);
    QCOMPARE(copySpy.first().first().toString(), QStringLiteral("answer"));

    QVERIFY(regenerate->isVisibleTo(&card));
    regenerate->click();
    QCOMPARE(regenerateSpy.count(), 1);
    QCOMPARE(regenerateSpy.first().first().toString(),
             QStringLiteral("turn-a"));

    turn.state = RagTurnState::Generating;
    card.setTurn(turn);
    QVERIFY(stop->isVisibleTo(&card));
    stop->click();
    QCOMPARE(stopSpy.count(), 1);

    turn.state = RagTurnState::Failed;
    turn.error = QStringLiteral("boom");
    card.setTurn(turn);
    QVERIFY(retry->isVisibleTo(&card));
    QVERIFY(!stop->isVisibleTo(&card));
    retry->click();
    QCOMPARE(regenerateSpy.count(), 2);
}

void TestRagP3::lowConfidenceRequiresCurrentTurnApproval() {
    RagConversationTurn turn;
    turn.id = QStringLiteral("low-confidence");
    turn.generation = 7;
    turn.state = RagTurnState::AwaitingApproval;
    turn.assessment.level = EvidenceConfidence::Low;
    for (int i = 0; i < 5; ++i) {
        RagEvidence item;
        item.chunkId = QStringLiteral("chunk-%1").arg(i);
        item.documentHash = QStringLiteral("document");
        item.pageStart = item.pageEnd = i;
        item.text = QStringLiteral("Evidence %1").arg(i);
        turn.evidence.append(item);
    }
    AskPdfTurnCard card(turn);
    auto* force = card.findChild<QPushButton*>("turnForceAnswerButton");
    auto* candidates = card.findChild<QListWidget*>("turnCandidateList");
    auto* citations = card.findChild<QListWidget*>("turnCitationList");
    auto* status = card.findChild<QLabel*>("turnStatus");
    QVERIFY(force);
    QVERIFY(candidates);
    QVERIFY(citations);
    QVERIFY(status);
    QVERIFY(status->text().contains(QStringLiteral("已暂停回答")));
    QVERIFY(force->isVisibleTo(&card));
    QCOMPARE(candidates->count(), 3);
    QVERIFY(candidates->item(0)->text().contains(QStringLiteral("第 1 页")));
    QVERIFY(candidates->item(0)->text().contains(QStringLiteral("Evidence 0")));
    QCOMPARE(citations->count(), 0);
    QSignalSpy approval(&card, &AskPdfTurnCard::forceAnswerRequested);
    QSignalSpy navigation(&card, &AskPdfTurnCard::citationActivated);
    candidates->itemClicked(candidates->item(1));
    QCOMPARE(navigation.count(), 1);
    QCOMPARE(navigation.first().first().toString(), QStringLiteral("chunk-1"));
    force->click();
    force->click();
    QCOMPARE(approval.count(), 1);
    QCOMPARE(approval.first().at(0).toString(), turn.id);
    QCOMPARE(approval.first().at(1).toULongLong(), turn.generation);
    QVERIFY(!force->isEnabled());
    card.setTurn(turn);
    QVERIFY(!force->isEnabled());
    ++turn.generation;
    card.setTurn(turn);
    QVERIFY(force->isEnabled());
    turn.state = RagTurnState::Generating;
    card.setTurn(turn);
    QVERIFY(!force->isVisibleTo(&card));
    QVERIFY(!candidates->isVisibleTo(&card));
    turn.state = RagTurnState::AwaitingApproval;
    turn.evidence.clear();
    card.setTurn(turn);
    QVERIFY(!force->isVisibleTo(&card));
    QVERIFY(!candidates->isVisibleTo(&card));
    force->click();
    QCOMPARE(approval.count(), 1);
}

void TestRagP3::turnDiagnosticsFollowModel() {
    RagConversationTurn turn;
    turn.id = QStringLiteral("diagnostics");
    turn.state = RagTurnState::Ready;
    turn.mode = RetrievalMode::FullDocument;
    turn.answerText = QStringLiteral("A citation-free answer");
    turn.unverifiedAnswer = true;
    turn.imageFallbackReason =
        QStringLiteral("模型不支持页面图像，本次使用文本证据");
    RagEvidence evidence;
    evidence.chunkId = QStringLiteral("chunk");
    evidence.text = QStringLiteral("evidence");
    turn.evidence = {evidence};
    AskPdfTurnCard card(turn);
    auto* label = card.findChild<QLabel*>("turnDiagnostics");
    QVERIFY(label);
    QVERIFY(label->text().contains(QStringLiteral("全文模式")));
    QVERIFY(label->text().contains(QStringLiteral("未附有效引用")));
    QVERIFY(label->text().contains(turn.imageFallbackReason));
    turn.mode = RetrievalMode::HybridSearch;
    turn.assessment.level = EvidenceConfidence::Low;
    turn.unverifiedAnswer = false;
    turn.imageFallbackReason.clear();
    card.setTurn(turn);
    QVERIFY(label->text().contains(QStringLiteral("相关性：低")));
    QVERIFY(!label->text().contains(QStringLiteral("全文模式")));
    QVERIFY(!label->text().contains(QStringLiteral("未附有效引用")));
    QVERIFY(!label->text().contains(QStringLiteral("模型不支持")));
    auto* force = card.findChild<QPushButton*>("turnForceAnswerButton");
    QVERIFY(!force->isVisibleTo(&card));
}

void TestRagP3::forceAnswerReachesWidget() {
    RagConversationModel model;
    RagConversationTurn turn;
    turn.id = QStringLiteral("widget-approval");
    turn.generation = 42;
    turn.state = RagTurnState::AwaitingApproval;
    RagEvidence evidence;
    evidence.chunkId = QStringLiteral("evidence");
    evidence.text = QStringLiteral("Some evidence");
    turn.evidence = {evidence};
    model.appendTurn(turn);
    AskPdfWidget widget;
    widget.setConversationModel(&model);
    QSignalSpy approval(&widget, &AskPdfWidget::forceAnswerRequested);
    auto* force = widget.findChild<QPushButton*>("turnForceAnswerButton");
    QVERIFY(force);
    force->click();
    QCOMPARE(approval.count(), 1);
    QCOMPARE(approval.first().at(0).toString(), turn.id);
    QCOMPARE(approval.first().at(1).toULongLong(), turn.generation);
}

void TestRagP3::turnCardMarkdownAndCollapse() {
    RagConversationTurn turn;
    turn.id = QStringLiteral("turn-long");
    turn.state = RagTurnState::Ready;
    turn.question = QStringLiteral("question");
    turn.answerText = QString(700, QLatin1Char('a'));
    turn.answerMarkdown = QString(700, QLatin1Char('a')) +
                          QStringLiteral(" [1](readium-cite:chunk_a)");
    RagCitation citation;
    citation.chunkId = QStringLiteral("chunk_a");
    citation.pageStart = 3;
    citation.pageEnd = 3;
    citation.sectionPath = QStringLiteral("Methods");
    citation.snippet = QStringLiteral("snippet");
    turn.citations.append(citation);

    AskPdfTurnCard card(turn);
    auto* answer = card.findChild<QTextBrowser*>(QStringLiteral("turnAnswer"));
    auto* expand =
        card.findChild<QPushButton*>(QStringLiteral("turnExpandButton"));
    QVERIFY(answer);
    QVERIFY(expand);
    QVERIFY(expand->isVisibleTo(&card));
    QVERIFY(answer->toPlainText().size() < turn.answerText.size());

    QSignalSpy citationSpy(&card, &AskPdfTurnCard::citationActivated);
    answer->anchorClicked(QUrl(QStringLiteral("readium-cite:chunk_a")));
    QCOMPARE(citationSpy.count(), 1);
    QCOMPARE(citationSpy.first().first().toString(), QStringLiteral("chunk_a"));

    expand->click();
    QVERIFY(answer->toPlainText().size() >= turn.answerText.size());
    QCOMPARE(expand->text(), QStringLiteral("收起"));
}

void TestRagP3::conversationViewFollowsModel() {
    RagConversationModel model;
    AskPdfConversationView view;
    view.setModel(&model);
    QVERIFY(view.findChildren<AskPdfTurnCard*>().isEmpty());

    RagConversationTurn turn;
    turn.id = QStringLiteral("turn-a");
    turn.question = QStringLiteral("question");
    turn.state = RagTurnState::Retrieving;
    model.appendTurn(turn);
    const auto cards = view.findChildren<AskPdfTurnCard*>();
    QCOMPARE(cards.size(), 1);
    auto* status =
        cards.first()->findChild<QLabel*>(QStringLiteral("turnStatus"));
    QVERIFY(status);
    QVERIFY(status->text().contains(QStringLiteral("检索")));

    model.updateTurn(QStringLiteral("turn-a"), [](RagConversationTurn& value) {
        value.state = RagTurnState::Ready;
        value.answerText = QStringLiteral("answer");
    });
    auto* answer =
        cards.first()->findChild<QTextBrowser*>(QStringLiteral("turnAnswer"));
    QVERIFY(answer);
    QCOMPARE(answer->toPlainText(), QStringLiteral("answer"));

    model.clear();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QVERIFY(view.findChildren<AskPdfTurnCard*>().isEmpty());
}

void TestRagP3::askPdfWidgetSubmitsAndClearsConversation() {
    AskPdfWidget widget;
    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/ask-pdf.pdf");
    document.contentHash = QStringLiteral("ask-pdf-hash");
    widget.setDocumentContext(document);
    widget.setIndexState(RagIndexState::Ready, 3, {}, RagEmbeddingState::Ready,
                         3, {});

    auto* query =
        widget.findChild<QPlainTextEdit*>(QStringLiteral("askPdfQuery"));
    auto* send = widget.findChild<QPushButton*>(QStringLiteral("askPdfSend"));
    auto* stop = widget.findChild<QToolButton*>(QStringLiteral("askPdfStop"));
    auto* clear = widget.findChild<QToolButton*>(
        QStringLiteral("askPdfClearConversation"));
    QVERIFY(query);
    QVERIFY(send);
    QVERIFY(stop);
    QVERIFY(clear);

    QSignalSpy questionSpy(&widget, &AskPdfWidget::questionSubmitted);
    QSignalSpy clearSpy(&widget, &AskPdfWidget::clearConversationRequested);

    query->setPlainText(QStringLiteral("what is the conclusion?"));
    send->click();
    QCOMPARE(questionSpy.count(), 1);
    QCOMPARE(questionSpy.first().first().toString(),
             QStringLiteral("what is the conclusion?"));
    QVERIFY(query->toPlainText().isEmpty());

    widget.setConversationBusy(true);
    QVERIFY(query->isEnabled());
    QVERIFY(!send->isEnabled());
    QVERIFY(stop->isVisibleTo(&widget));

    widget.setConversationBusy(false);
    QVERIFY(send->isEnabled());
    QVERIFY(!stop->isVisibleTo(&widget));

    clear->click();
    QCOMPARE(clearSpy.count(), 1);
}

void TestRagP3::statusAndSettingsButton() {
    AskPdfWidget widget;
    DocumentKey document;
    document.canonicalPath = QStringLiteral("/tmp/status.pdf");
    document.contentHash = QStringLiteral("status-hash");
    widget.setDocumentContext(document);
    auto* status = widget.findChild<QLabel*>(QStringLiteral("askPdfStatus"));
    auto* settings =
        widget.findChild<QToolButton*>(QStringLiteral("askPdfSettings"));
    QVERIFY(status);
    QVERIFY(settings);

    QSignalSpy settingsSpy(&widget, &AskPdfWidget::settingsRequested);
    settings->click();
    QCOMPARE(settingsSpy.count(), 1);

    widget.setAnswerEnabled(true);
    widget.setIndexState(RagIndexState::Ready, 5, {},
                         RagEmbeddingState::Disabled, 0, {});
    QVERIFY(status->text().contains(QStringLiteral("语义检索关闭")));
    QVERIFY(status->text().contains(QStringLiteral("5 个文本块")));
    QVERIFY(!status->text().contains(QStringLiteral("回答已关闭")));

    widget.setIndexState(RagIndexState::Ready, 5, {},
                         RagEmbeddingState::Running, 2, {});
    QVERIFY(status->text().contains(QStringLiteral("2/5")));

    widget.setAnswerEnabled(false);
    QVERIFY(status->text().contains(QStringLiteral("回答已关闭")));
}

void TestRagP3::citationPageLabels() {
    RagEvidence range;
    range.chunkId = QStringLiteral("range");
    range.documentHash = QStringLiteral("doc");
    range.pageStart = 11;
    range.pageEnd = 12;
    range.text = QStringLiteral("evidence");

    const auto answer = CitationValidator::validate(
        QStringLiteral("[[cite:range]]"), {range}, QStringLiteral("doc"));
    QCOMPARE(answer.text, QStringLiteral("[第 12–13 页](readium-cite:range)"));
    QCOMPARE(answer.plainText, QStringLiteral("（第 12–13 页）"));

    RagEvidence unknown = range;
    unknown.chunkId = QStringLiteral("unknown");
    unknown.pageStart = -1;
    unknown.pageEnd = -1;
    const auto unknownAnswer = CitationValidator::validate(
        QStringLiteral("[[cite:unknown]]"), {unknown}, QStringLiteral("doc"));
    QCOMPARE(unknownAnswer.text,
             QStringLiteral("[引用](readium-cite:unknown)"));
    QCOMPARE(unknownAnswer.plainText, QStringLiteral("（引用）"));
    QVERIFY(!unknownAnswer.text.contains(QStringLiteral("第 0 页")));

    // A single-bracket marker is accepted, and an echoed placeholder is
    // dropped instead of leaking into the answer text.
    const auto single = CitationValidator::validate(
        QStringLiteral("[cite:range]"), {range}, QStringLiteral("doc"));
    QCOMPARE(single.text, QStringLiteral("[第 12–13 页](readium-cite:range)"));
    const auto placeholder =
        CitationValidator::validate(QStringLiteral("See [cite:chunk_id] above"),
                                    {range}, QStringLiteral("doc"));
    QVERIFY(!placeholder.text.contains(QStringLiteral("cite:")));
    QVERIFY(!placeholder.text.contains(QStringLiteral("chunk_id")));
    QVERIFY(placeholder.plainText.contains(QStringLiteral("See")));

    // The evidence header uses the same 1-based range and omits unknown pages.
    const auto request =
        ContextAssembler::assembleBudgeted(QStringLiteral("q"), {range}, {});
    QVERIFY(request.context.contains(QStringLiteral("[pages=12-13]")));
    const auto unknownRequest =
        ContextAssembler::assembleBudgeted(QStringLiteral("q"), {unknown}, {});
    QVERIFY(!unknownRequest.context.contains(QStringLiteral("[page")));
}

void TestRagP3::streamingHidesCitationMarkers() {
    RagConversationModel model;
    RagConversationTurn turn;
    turn.id = QStringLiteral("turn-stream");
    turn.question = QStringLiteral("q");
    model.appendTurn(turn);

    const QString id = QStringLiteral("turn-stream");
    model.appendAnswerDelta(id, QStringLiteral("在第 12 页 [[cit"));
    QCOMPARE(model.turn(id)->answerText, QStringLiteral("在第 12 页 "));

    // The marker is completed by the next delta and stays hidden.
    model.appendAnswerDelta(id, QStringLiteral("e:chunk_a]]，见上文。"));
    QCOMPARE(model.turn(id)->answerText,
             QStringLiteral("在第 12 页 ，见上文。"));
    QVERIFY(!model.turn(id)->answerText.contains(QStringLiteral("[[")));

    // A single '[' is held for one delta but is not a citation marker.
    model.appendAnswerDelta(id, QStringLiteral(" ["));
    QCOMPARE(model.turn(id)->answerText,
             QStringLiteral("在第 12 页 ，见上文。 "));
    model.appendAnswerDelta(id, QStringLiteral("1]"));
    QCOMPARE(model.turn(id)->answerText,
             QStringLiteral("在第 12 页 ，见上文。 [1]"));

    // A complete marker inside one delta is hidden immediately.
    model.appendAnswerDelta(id, QStringLiteral("a[[cite:x]]b"));
    QVERIFY(model.turn(id)->answerText.endsWith(QStringLiteral("ab")));

    model.setAnswer(id, QStringLiteral("final（第 12 页）"),
                    QStringLiteral("final [第 12 页](readium-cite:x)"), {});
    QCOMPARE(model.turn(id)->answerText, QStringLiteral("final（第 12 页）"));
}

void TestRagP3::streamingHidesSingleBracketMarkers() {
    RagConversationModel model;
    RagConversationTurn turn;
    turn.id = QStringLiteral("turn-single");
    turn.question = QStringLiteral("q");
    model.appendTurn(turn);

    const QString id = QStringLiteral("turn-single");
    // Some models drop one bracket from the prompt's [[cite:id]] form.
    model.appendAnswerDelta(id, QStringLiteral("答案 [cit"));
    QCOMPARE(model.turn(id)->answerText, QStringLiteral("答案 "));
    model.appendAnswerDelta(id, QStringLiteral("e:chunk_a] 结束"));
    QCOMPARE(model.turn(id)->answerText, QStringLiteral("答案  结束"));

    // Bracketed text that is not a citation stays visible.
    model.appendAnswerDelta(id, QStringLiteral(" [note] [1]"));
    QCOMPARE(model.turn(id)->answerText,
             QStringLiteral("答案  结束 [note] [1]"));

    model.appendAnswerDelta(id, QStringLiteral(" [cite:chunk_a]!"));
    QCOMPARE(model.turn(id)->answerText,
             QStringLiteral("答案  结束 [note] [1] !"));
}

void TestRagP3::beginAnswerDropsInterruptedMarker() {
    RagConversationModel model;
    RagConversationTurn turn;
    turn.id = QStringLiteral("turn-regen");
    turn.state = RagTurnState::Generating;
    turn.question = QStringLiteral("q");
    turn.citations.append(RagCitation{});
    model.appendTurn(turn);

    const QString id = QStringLiteral("turn-regen");
    // A stopped answer can leave a half marker held back for the next delta.
    model.appendAnswerDelta(id, QStringLiteral("旧答案 [[cit"));
    QCOMPARE(model.turn(id)->answerText, QStringLiteral("旧答案 "));

    model.beginAnswer(id);
    QCOMPARE(model.turn(id)->answerText, QString());
    QVERIFY(model.turn(id)->answerMarkdown.isEmpty());
    QVERIFY(model.turn(id)->citations.isEmpty());

    // The new stream must not start with the stale fragment.
    model.appendAnswerDelta(id, QStringLiteral("新答案"));
    QCOMPARE(model.turn(id)->answerText, QStringLiteral("新答案"));
}

void TestRagP3::answerCopyShortcutKeepsPages() {
    RagConversationTurn turn;
    turn.id = QStringLiteral("turn-copy");
    turn.state = RagTurnState::Ready;
    turn.question = QStringLiteral("q");
    turn.answerText = QStringLiteral("该情节在第 4 页（第 4 页）");
    turn.answerMarkdown =
        QStringLiteral("该情节在第 4 页[第 4 页](readium-cite:chunk_a)");
    RagCitation citation;
    citation.chunkId = QStringLiteral("chunk_a");
    citation.pageStart = 3;
    citation.pageEnd = 3;
    turn.citations.append(citation);

    AskPdfTurnCard card(turn);
    auto* answer = card.findChild<QTextBrowser*>(QStringLiteral("turnAnswer"));
    QVERIFY(answer);
    answer->selectAll();
    QTest::keyClick(answer, Qt::Key_C, Qt::ControlModifier);
    // The browser copies its rendered text: the page link survives and chunk
    // ids never appear.
    const QString copied = QGuiApplication::clipboard()->text();
    QVERIFY(copied.contains(QStringLiteral("第 4 页")));
    QVERIFY(!copied.contains(QStringLiteral("chunk_")));

    auto* copy = card.findChild<QPushButton*>(QStringLiteral("turnCopyButton"));
    QVERIFY(copy);
    QSignalSpy copySpy(&card, &AskPdfTurnCard::copyRequested);
    copy->click();
    QCOMPARE(copySpy.count(), 1);
    QCOMPARE(copySpy.first().first().toString(), turn.answerText);
}

QTEST_MAIN(TestRagP3)
#include "test_rag_p3.moc"
