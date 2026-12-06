#include <QClipboard>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QListWidget>
#include <QPainter>
#include <QPdfWriter>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTextBrowser>
#include <QTimer>
#include <QtTest>

#include "model/DocumentModel.h"
#include "rag/controller/RagDocumentCoordinator.h"
#include "rag/ui/AskPdfTurnCard.h"
#include "rag/ui/AskPdfWidget.h"
#include "ui/page/PDFPageWidget.h"
#include "ui/viewer/PDFViewer.h"

using namespace Rag;

class TestAskPdfWorkflow : public QObject {
    Q_OBJECT
private slots:
    void realPdfStreamCancelRegenerateNavigateAndCopy();
};

void TestAskPdfWorkflow::realPdfStreamCancelRegenerateNavigateAndCopy() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString pdf = directory.filePath("calibration.pdf");
    {
        QPdfWriter writer(pdf);
        writer.setResolution(72);
        QPainter painter(&writer);
        painter.setFont(QFont(QStringLiteral("Helvetica"), 14));
        QVERIFY(writer.newPage());
        painter.drawText(80, 80,
                         "The sapphire calibration threshold is 42 units.");
    }

    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    bool stall = true;
    connect(&server, &QTcpServer::newConnection, this, [&]() {
        auto* socket = server.nextPendingConnection();
        auto received = std::make_shared<QByteArray>();
        connect(socket, &QTcpSocket::disconnected, socket,
                &QObject::deleteLater);
        connect(
            socket, &QTcpSocket::readyRead, socket,
            [socket, received, &stall]() {
                *received += socket->readAll();
                if (socket->property("sent").toBool())
                    return;
                const int header = received->indexOf("\r\n\r\n");
                if (header < 0)
                    return;
                int length = 0;
                for (const auto& line : received->left(header).split('\n')) {
                    if (line.toLower().startsWith("content-length:"))
                        length = line.mid(15).trimmed().toInt();
                }
                if (received->size() < header + 4 + length)
                    return;
                socket->setProperty("sent", true);
                const auto body =
                    QJsonDocument::fromJson(received->mid(header + 4, length))
                        .object();
                // Full-document mode sends the evidence as a separate user
                // message, so search every user message rather than the last.
                QString user;
                for (const auto& value : body.value("messages").toArray()) {
                    const auto message = value.toObject();
                    if (message.value("role").toString() ==
                        QStringLiteral("user")) {
                        user += message.value("content").toString() +
                                QLatin1Char('\n');
                    }
                }
                const auto match =
                    QRegularExpression(
                        "\\[chunk_id=([^\\]]+)\\]\\n\\[page=2\\]")
                        .match(user);
                const QString id = match.captured(1);
                const QStringList deltas{
                    "The sapphire calibration threshold is 42 units. ", "[[ci",
                    "te:", id, "]]"};
                QList<QByteArray> frames;
                for (const auto& delta : deltas) {
                    frames.append(
                        QJsonDocument(
                            QJsonObject{
                                {"message", QJsonObject{{"content", delta}}},
                                {"done", false}})
                            .toJson(QJsonDocument::Compact) +
                        '\n');
                }
                frames.append(
                    "{\"message\":{\"content\":\"\"},\"done\":true,\"prompt_"
                    "eval_count\":42}\n");
                int total = 0;
                for (const auto& frame : frames)
                    total += frame.size();
                socket->write(
                    "HTTP/1.1 200 OK\r\nContent-Type: "
                    "application/x-ndjson\r\nContent-Length: " +
                    QByteArray::number(total) +
                    "\r\nConnection: close\r\n\r\n");
                const int count = stall ? 2 : frames.size();
                for (int i = 0; i < count; ++i) {
                    QTimer::singleShot(20 * i, socket,
                                       [socket, frame = frames[i],
                                        last = !stall && i == count - 1]() {
                                           socket->write(frame);
                                           if (last)
                                               socket->disconnectFromHost();
                                       });
                }
            });
    });
    RagSettings settings;
    settings.endpoint = QString("http://127.0.0.1:%1").arg(server.serverPort());
    settings.chatModel = "fixture";
    settings.answerEnabled = true;
    DocumentModel model;
    RagDocumentCoordinator coordinator(
        &model, directory.filePath("index.sqlite"), nullptr, {}, {}, settings);
    QWidget window;
    auto* layout = new QHBoxLayout(&window);
    PDFViewer viewer(nullptr, false);
    AskPdfWidget widget;
    layout->addWidget(&viewer, 2);
    layout->addWidget(&widget, 1);
    connect(&model, &DocumentModel::documentOpened, &viewer,
            [&](int, const QString&) {
                viewer.setDocument(model.getCurrentDocument(),
                                   model.getCurrentFilePath());
            });
    connect(&coordinator, &RagDocumentCoordinator::currentDocumentStateChanged,
            &widget, [&](const RagDocumentSnapshot& s) {
                widget.setDocumentContext(s.key);
                widget.setIndexState(
                    s.state, s.chunkCount, s.error, s.embeddingState,
                    s.embeddedChunkCount, s.embeddingError, s.failureReason,
                    s.processedPages, s.totalPages, s.limitedTextPages);
            });
    connect(&coordinator, &RagDocumentCoordinator::conversationModelChanged,
            &widget, &AskPdfWidget::setConversationModel);
    connect(&coordinator, &RagDocumentCoordinator::conversationBusyChanged,
            &widget, &AskPdfWidget::setConversationBusy);
    connect(&widget, &AskPdfWidget::questionSubmitted, &coordinator,
            [&](const QString& q) { coordinator.askQuestion(q); });
    connect(&widget, &AskPdfWidget::regenerateTurnRequested, &coordinator,
            &RagDocumentCoordinator::regenerateTurn);
    connect(&widget, &AskPdfWidget::stopGenerationRequested, &coordinator,
            &RagDocumentCoordinator::stopActiveTurn);
    connect(&widget, &AskPdfWidget::citationActivated, &coordinator,
            &RagDocumentCoordinator::activateCitation);
    connect(&coordinator, &RagDocumentCoordinator::citationReady, &viewer,
            [&](const RagEvidence& evidence) {
                QVector<EvidenceHighlightRequest> highlights;
                for (const auto& location : evidence.locations) {
                    EvidenceHighlightRequest h;
                    h.pageIndex = location.pageIndex;
                    h.originalTopLeftRects = location.boundingRects;
                    h.focus = h.pageIndex == evidence.pageStart;
                    highlights.append(h);
                }
                viewer.setEvidenceHighlights(highlights);
                viewer.goToPage(evidence.pageStart);
            });
    window.resize(1200, 800);
    window.show();
    QVERIFY(model.openFromFile(pdf));
    QTRY_VERIFY_WITH_TIMEOUT(coordinator.currentSnapshot().isReady(), 20000);
    QVERIFY(viewer.hasDocument());
    QCOMPARE(coordinator.currentSnapshot().limitedTextPages, QVector<int>{0});
    auto* query = widget.findChild<QPlainTextEdit*>("askPdfQuery");
    QVERIFY(query);
    query->setPlainText("What is the sapphire calibration threshold?");
    QTest::keyClick(query, Qt::Key_Return, Qt::ControlModifier);
    auto* conversation = coordinator.currentConversationModel();
    QVERIFY(conversation);
    QTRY_COMPARE(conversation->count(), 1);
    QTRY_VERIFY(conversation->turns()[0].answerText.contains("42 units"));
    QVERIFY(!conversation->turns()[0].answerText.contains("[[ci"));
    auto* card = widget.findChild<AskPdfTurnCard*>();
    QVERIFY(card);
    auto* stop = card->findChild<QPushButton*>("turnStopButton");
    QVERIFY(stop);
    QTest::mouseClick(stop, Qt::LeftButton);
    QTRY_COMPARE(conversation->turns()[0].state, RagTurnState::Cancelled);
    stall = false;
    auto* retry = card->findChild<QPushButton*>("turnRetryButton");
    QVERIFY(retry);
    QTest::mouseClick(retry, Qt::LeftButton);
    QTRY_COMPARE_WITH_TIMEOUT(conversation->turns()[0].state,
                              RagTurnState::Ready, 10000);
    QCOMPARE(conversation->turns()[0].citations.size(), 1);
    const QString citedId = conversation->turns()[0].citations[0].chunkId;
    auto* answer = card->findChild<QTextBrowser*>("turnAnswer");
    QVERIFY(answer);
    QVERIFY(!answer->toPlainText().contains("chunk_"));
    QVERIFY(!answer->toPlainText().contains("[[cite:"));
    auto* citations = card->findChild<QListWidget*>("turnCitationList");
    QVERIFY(citations);
    QCOMPARE(citations->count(), 1);
    QSignalSpy activated(&coordinator, &RagDocumentCoordinator::citationReady);
    auto* page = viewer.findChild<PDFPageWidget*>();
    QVERIFY(page);
    // The raster is produced on the render thread, so wait for the page
    // widget to commit a frame rather than sampling QLabel state.
    QSignalSpy frames(page, &PDFPageWidget::frameCommitted);
    QTest::mouseClick(citations->viewport(), Qt::LeftButton, Qt::NoModifier,
                      citations->visualItemRect(citations->item(0)).center());
    QTRY_COMPARE(activated.count(), 1);
    QCOMPARE(viewer.getCurrentPage(), 1);
    QTRY_VERIFY_WITH_TIMEOUT(frames.count() > 0, 5000);
    QCOMPARE(frames.first().at(0).toInt(), 1);
    answer->selectAll();
    QTest::keyClick(answer, Qt::Key_C, Qt::ControlModifier);
    const QString copied = QGuiApplication::clipboard()->text();
    QVERIFY(copied.contains("42 units"));
    QVERIFY(copied.contains(QStringLiteral("第 2 页")));
    QVERIFY(!copied.contains("chunk_"));
    QVERIFY(!copied.contains("cite:"));
    auto* copy = card->findChild<QPushButton*>("turnCopyButton");
    QVERIFY(copy);
    QTest::mouseClick(copy, Qt::LeftButton);
    QCOMPARE(QGuiApplication::clipboard()->text(),
             conversation->turns()[0].answerText);
    const QString screenshot =
        qEnvironmentVariable("READIUM_WORKFLOW_SCREENSHOT");
    if (!screenshot.isEmpty())
        QVERIFY(window.grab().save(screenshot));
    const QString other = directory.filePath("other.pdf");
    {
        QPdfWriter writer(other);
        writer.setResolution(72);
        QPainter painter(&writer);
        painter.drawText(
            80, 80,
            "A different document describes ruby calibration as 99 units.");
    }
    QVERIFY(model.openFromFile(other));
    QTRY_COMPARE_WITH_TIMEOUT(model.getDocumentCount(), 2, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(coordinator.currentSnapshot().isReady(), 10000);
    const int before = activated.count();
    coordinator.activateCitation(citedId);
    QCOMPARE(activated.count(), before);
}

QTEST_MAIN(TestAskPdfWorkflow)
#include "test_ask_pdf_workflow.moc"
