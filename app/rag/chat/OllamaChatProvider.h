#pragma once
#include <QUrl>

#include <optional>

#include "ChatProvider.h"
namespace Rag {
/**
 * Optional sampling parameters for offline evaluation runs.
 *
 * The desktop product leaves both unset, so the request omits them and the
 * server's own defaults apply. A pinned seed only reduces sampling variance in
 * the same environment; it is not a cross-version determinism guarantee.
 */
struct OllamaSamplingOptions {
    std::optional<double> temperature;
    std::optional<int> seed;
};
class OllamaChatProvider : public ChatProvider {
public:
    explicit OllamaChatProvider(
        QString model,
        QUrl endpoint = QUrl(QStringLiteral("http://127.0.0.1:11434/api/chat")),
        int firstByteTimeoutMs = 120000, int idleTimeoutMs = 45000,
        OllamaSamplingOptions sampling = {});
    ChatTask* generate(const ChatRequest& request, QObject* parent) override;

private:
    QString m_model;
    QUrl m_endpoint;
    int m_firstByteTimeoutMs;
    int m_idleTimeoutMs;
    OllamaSamplingOptions m_sampling;
};
}  // namespace Rag
