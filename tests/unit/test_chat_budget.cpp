#include <QJsonObject>
#include <QtTest>

#include "rag/chat/ContextAssembler.h"

using namespace Rag;

namespace {
RagEvidence evidence(const QString& id, const QString& text) {
    RagEvidence item;
    item.chunkId = id;
    item.documentHash = "document";
    item.pageStart = item.pageEnd = 1;
    item.text = text;
    item.locations = {{1, 90, int(text.size()), {QRectF(1, 2, 30, 4)}}};
    return item;
}

ChatBudget exactBudget(const ChatRequest& request) {
    ChatBudget budget;
    budget.contextWindowTokens =
        int(ContextAssembler::estimateInputTokens(request)) +
        budget.maxOutputTokens + budget.tokenSafetyMargin;
    return budget;
}
}  // namespace

class TestChatBudget : public QObject {
    Q_OBJECT
private slots:
    void countsAllSerializedMessages() {
        ChatRequest request;
        request.question = QStringLiteral("中文问题🌍");
        request.context = "Evidence including a limiting condition.";
        request.conversation = {"previous question", "previous answer"};
        const auto messages = ContextAssembler::messages(request);
        QCOMPARE(messages.size(), 4);
        QCOMPARE(messages[0].toObject().value("content").toString(),
                 request.systemPrompt);
        QCOMPARE(messages[3].toObject().value("content").toString(),
                 request.question + "\nEvidence:\n" + request.context);
        const auto total = ContextAssembler::estimateInputTokens(request);
        qint64 contentBytes = 0;
        for (const auto& message : messages)
            contentBytes +=
                message.toObject().value("content").toString().toUtf8().size();
        QVERIFY(total > contentBytes);
        request.systemPrompt += QStringLiteral("额外限制");
        QCOMPARE(ContextAssembler::estimateInputTokens(request) - total,
                 QStringLiteral("额外限制").toUtf8().size());
    }

    void preservesQuestionAndWholeEvidence() {
        const auto item = evidence(
            "approval", QStringLiteral("提交表单。仅限审核通过者。🌍"));
        const auto full = ContextAssembler::assembleBudgeted("q", {item}, {});
        QVERIFY2(full.assemblyError.isEmpty(), qPrintable(full.assemblyError));
        QCOMPARE(full.evidence.size(), 1);
        auto budget = exactBudget(full);
        const auto exact =
            ContextAssembler::assembleBudgeted("q", {item}, {}, budget);
        QCOMPARE(exact.context, full.context);
        QCOMPARE(exact.estimatedInputTokens + exact.maxOutputTokens +
                     exact.tokenSafetyMargin,
                 budget.contextWindowTokens);
        QCOMPARE(exact.evidence.first().locations.first().charStart, 90);
        QCOMPARE(exact.evidence.first().locations.first().charLength,
                 item.text.size());
        --budget.contextWindowTokens;
        const auto shortRequest =
            ContextAssembler::assembleBudgeted("q", {item}, {}, budget);
        QVERIFY(shortRequest.evidence.isEmpty());
        QVERIFY(shortRequest.context.isEmpty());
        QCOMPARE(shortRequest.skippedEvidenceIds, QStringList{"approval"});
        QVERIFY(!shortRequest.assemblyError.isEmpty());
    }

    void skipsLargeEvidenceAndKeepsLaterBlock() {
        const auto large = evidence("large", QString(6000, 'a'));
        const auto small = evidence("small", "Only after approval.");
        const auto expected =
            ContextAssembler::assembleBudgeted("q", {small}, {});
        const auto result = ContextAssembler::assembleBudgeted(
            "q", {large, small, small}, {}, exactBudget(expected));
        QCOMPARE(result.context, expected.context);
        QCOMPARE(result.evidence.size(), 1);
        QCOMPARE(result.skippedEvidenceIds, QStringList{"large"});
        QVERIFY(result.assemblyError.isEmpty());
    }

    void retainsRecentHistoryPairsAfterEvidence() {
        const auto item = evidence("rule", "Rule with necessary condition.");
        ChatRequest target =
            ContextAssembler::assembleBudgeted("q", {item}, {});
        target.conversation = {"recent question", "recent answer"};
        const auto result = ContextAssembler::assembleBudgeted(
            "q", {item},
            {QString(2000, 'x'), "old answer", "recent question",
             "recent answer", "unpaired question"},
            exactBudget(target));
        QCOMPARE(result.conversation, target.conversation);
        QCOMPARE(result.droppedHistoryTurns, 1);
        QCOMPARE(result.evidence.size(), 1);
        QVERIFY(ContextAssembler::budgetError(result).isEmpty());
        QCOMPARE(result.estimatedInputTokens,
                 ContextAssembler::estimateInputTokens(result));
    }

    void historyRemainsContiguousAndUncut() {
        const auto item = evidence("rule", "Rule.");
        ChatBudget tight;
        tight.contextWindowTokens = 4096;
        const auto result = ContextAssembler::assembleBudgeted(
            "q", {item}, {"old", "answer", QString(8000, 'x'), "recent answer"},
            tight);
        QVERIFY(result.conversation.isEmpty());
        QCOMPARE(result.droppedHistoryTurns, 2);
        const QString question(2100, 'q');
        ChatBudget budget;
        budget.contextWindowTokens = 8192;
        const auto longQuestion =
            ContextAssembler::assembleBudgeted(question, {item}, {}, budget);
        QCOMPARE(longQuestion.question, question);
        QVERIFY(longQuestion.assemblyError.isEmpty());
    }

    void maximalChunksFitDefaultWindow() {
        // A 1200-character Chinese chunk is the largest unit the chunker emits.
        // The default window must fit several of them or every real question
        // would fail with a budget error.
        const QString text(1200, QChar(0x4E2D));
        const QVector<RagEvidence> chunks{
            evidence("a", text), evidence("b", text), evidence("c", text)};
        const auto result =
            ContextAssembler::assembleBudgeted("问题", chunks, {});
        QVERIFY2(result.assemblyError.isEmpty(),
                 qPrintable(result.assemblyError));
        QCOMPARE(result.evidence.size(), 3);
        QVERIFY(result.skippedEvidenceIds.isEmpty());
        QVERIFY(ContextAssembler::budgetError(result).isEmpty());
    }

    void rejectsImpossibleBudgetAndQuestion() {
        const auto item = evidence("rule", "Rule.");
        ChatBudget budget;
        budget.maxOutputTokens = budget.contextWindowTokens;
        auto result =
            ContextAssembler::assembleBudgeted("q", {item}, {}, budget);
        QVERIFY(!result.assemblyError.isEmpty());
        QVERIFY(result.evidence.isEmpty());
        budget = {};
        budget.tokenSafetyMargin = -1;
        QVERIFY(!ContextAssembler::assembleBudgeted("q", {item}, {}, budget)
                     .assemblyError.isEmpty());
        const QString question(20000, 'q');
        result = ContextAssembler::assembleBudgeted(question, {item}, {});
        QCOMPARE(result.question, question);
        QVERIFY(!result.assemblyError.isEmpty());
        QVERIFY(result.evidence.isEmpty());
    }

    void fullDocumentKeepsEvidenceBeforeHistory() {
        auto later = evidence("later", "Second page.");
        later.pageStart = later.pageEnd = 3;
        auto earlier = evidence("earlier", QStringLiteral("第一页完整证据。"));
        const auto request = ContextAssembler::assembleFullDocument(
            "current", {later, earlier},
            {"old q", "old a", "recent q", "recent a"});
        QVERIFY2(request.assemblyError.isEmpty(),
                 qPrintable(request.assemblyError));
        QCOMPARE(request.mode, RetrievalMode::FullDocument);
        QCOMPARE(request.evidence.size(), 2);
        QCOMPARE(request.evidence.first().chunkId, QString("earlier"));
        QCOMPARE(request.evidence.first().locations.first().charStart,
                 earlier.locations.first().charStart);
        QCOMPARE(request.evidence.first().locations.first().boundingRects,
                 earlier.locations.first().boundingRects);
        const auto messages = ContextAssembler::messages(request);
        QCOMPARE(messages.size(), 7);
        QVERIFY(messages[1].toObject()["content"].toString().contains(
            "[chunk_id=earlier]"));
        QCOMPARE(messages[2].toObject()["content"].toString(),
                 QString("old q"));
        QCOMPARE(messages.last().toObject()["content"].toString(),
                 QString("current"));
        auto second = request;
        second.question = "follow up";
        second.conversation = {"other", "history"};
        QCOMPARE(ContextAssembler::messages(second)[1], messages[1]);
        QCOMPARE(request.estimatedInputTokens,
                 ContextAssembler::estimateInputTokens(request));
    }

    void fullDocumentAllOrNothingWithLatestHistory() {
        const auto item = evidence("full", QString(1200, 'a'));
        const auto minimal =
            ContextAssembler::assembleFullDocument("q", {item}, {});
        auto budget = exactBudget(minimal);
        QCOMPARE(ContextAssembler::assembleFullDocument("q", {item}, {}, budget)
                     .evidence.size(),
                 1);
        --budget.contextWindowTokens;
        const auto rejected =
            ContextAssembler::assembleFullDocument("q", {item}, {}, budget);
        QVERIFY(!rejected.assemblyError.isEmpty());
        QVERIFY(rejected.evidence.isEmpty());
        QVERIFY(rejected.context.isEmpty());
        budget = exactBudget(minimal);
        const auto withHistory = ContextAssembler::assembleFullDocument(
            "q", {item}, {"previous question", QString(1800, 'h')}, budget);
        QVERIFY(!withHistory.assemblyError.isEmpty());
        QVERIFY(withHistory.evidence.isEmpty());
    }

    void fullDocumentKeepsContiguousHistorySuffix() {
        const auto item = evidence("full", "Complete source.");
        const auto minimal = ContextAssembler::assembleFullDocument(
            "q", {item}, {"recent q", "recent a"});
        const auto request = ContextAssembler::assembleFullDocument(
            "q", {item},
            {"old q", "old a", QString(4000, 'm'), "middle a", "recent q",
             "recent a"},
            exactBudget(minimal));
        QVERIFY(request.assemblyError.isEmpty());
        QCOMPARE(request.conversation, (QStringList{"recent q", "recent a"}));
        QCOMPARE(request.droppedHistoryTurns, 2);
    }

    void fullDocumentAbortsOnCancellation() {
        QVector<RagEvidence> chunks;
        for (int i = 0; i < 8; ++i)
            chunks.append(evidence(QString::number(i), QString(500, 'a')));
        RagCancellationToken cancelled;
        cancelled.cancel();
        const auto request = ContextAssembler::assembleFullDocument(
            "q", chunks, {"previous question", "previous answer"}, {},
            &cancelled);
        QVERIFY(!request.assemblyError.isEmpty());
        QVERIFY(request.evidence.isEmpty());
        QVERIFY(request.context.isEmpty());
        RagCancellationToken live;
        const auto complete =
            ContextAssembler::assembleFullDocument("q", chunks, {}, {}, &live);
        QVERIFY2(complete.assemblyError.isEmpty(),
                 qPrintable(complete.assemblyError));
        QCOMPARE(complete.evidence.size(), chunks.size());
    }

    void visualBudgetDropsImagesBeforeText() {
        auto request = ContextAssembler::assembleFullDocument(
            "q", {evidence("full", "Complete source.")}, {});
        const QString context = request.context;
        PageImage first;
        first.documentHash = "document";
        first.pageIndex = 1;
        first.jpegBase64 = "aGVsbG8=";
        auto second = first;
        second.pageIndex = 2;
        request.images = {first};
        auto budget = exactBudget(request);
        request.contextWindowTokens = budget.contextWindowTokens;
        request.images.append(second);
        ContextAssembler::fitImagesToBudget(request);
        QCOMPARE(request.images.size(), 1);
        QCOMPARE(request.context, context);
        QVERIFY(!request.imageFallbackReason.isEmpty());
        request.contextWindowTokens -= 2000;
        ContextAssembler::fitImagesToBudget(request);
        QVERIFY(request.images.isEmpty());
        QCOMPARE(request.context, context);
    }

    void citationDiagnosticsIgnoreOrdinaryMarkdown() {
        const auto source = evidence("valid", "Evidence.");
        auto answer = CitationValidator::validate(
            "A [normal label](https://example.org) [[cite:valid]] [cite:bad] "
            "[[cite:bad]]",
            {source}, "document");
        QCOMPARE(answer.totalCitationMarkers, 3);
        QCOMPARE(answer.unknownCitationMarkers, 2);
        QVERIFY(!answer.unverifiedAnswer);
        answer = CitationValidator::validate("Uncited claim [ordinary]",
                                             {source}, "document");
        QCOMPARE(answer.totalCitationMarkers, 0);
        QVERIFY(answer.unverifiedAnswer);
    }

    void outputReservationReducesInputCapacity() {
        const auto item = evidence("rule", QString(500, 'a'));
        const auto full = ContextAssembler::assembleBudgeted("q", {item}, {});
        auto budget = exactBudget(full);
        ++budget.maxOutputTokens;
        QVERIFY(ContextAssembler::assembleBudgeted("q", {item}, {}, budget)
                    .evidence.isEmpty());
        budget = exactBudget(full);
        budget.maxEvidenceCharacters = 0;
        QVERIFY(ContextAssembler::assembleBudgeted("q", {item}, {}, budget)
                    .evidence.isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestChatBudget)
#include "test_chat_budget.moc"
