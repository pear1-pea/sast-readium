#pragma once

#include <QFrame>
#include <QStringList>
#include <QTimer>

#include "rag/domain/RagConversation.h"

class QLabel;
class QListWidget;
class QPushButton;
class QTextBrowser;
class QUrl;

namespace Rag {

class AskPdfTurnCard : public QFrame {
    Q_OBJECT

public:
    explicit AskPdfTurnCard(const RagConversationTurn& turn,
                            QWidget* parent = nullptr);

    void setTurn(const RagConversationTurn& turn);
    QString turnId() const { return m_turn.id; }

signals:
    void copyRequested(const QString& text);
    void regenerateRequested(const QString& turnId);
    void forceAnswerRequested(const QString& turnId, quint64 generation);
    void stopRequested();
    void citationActivated(const QString& chunkId);
    void settingsRequested();

private:
    void refresh();
    void refreshAnswer();
    void refreshCitations();
    void refreshDiagnostics();
    void refreshCandidates();
    void onAnchorClicked(const QUrl& url);
    static QString citationLabel(const RagCitation& citation);

    RagConversationTurn m_turn;
    QLabel* m_question = nullptr;
    QTextBrowser* m_answer = nullptr;
    QLabel* m_skeleton = nullptr;
    QLabel* m_status = nullptr;
    QLabel* m_diagnostics = nullptr;
    QListWidget* m_citations = nullptr;
    QListWidget* m_candidates = nullptr;
    QPushButton* m_forceButton = nullptr;
    bool m_forcePending = false;
    QPushButton* m_expandButton = nullptr;
    QPushButton* m_copyButton = nullptr;
    QPushButton* m_regenerateButton = nullptr;
    QPushButton* m_stopButton = nullptr;
    QPushButton* m_retryButton = nullptr;
    QPushButton* m_settingsButton = nullptr;
    QStringList m_citationIds;
    QTimer m_refreshTimer;
    bool m_expanded = false;
};

}  // namespace Rag
