#include "OllamaChatProvider.h"
#include <QElapsedTimer>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QTimer>
#include <QtConcurrent>
#include <utility>
#include "ContextAssembler.h"
namespace Rag {
namespace {

RagChatFailure classifyNetworkError(QNetworkReply::NetworkError error) {
    switch (error) {
        case QNetworkReply::ConnectionRefusedError:
        case QNetworkReply::HostNotFoundError:
        case QNetworkReply::NetworkSessionFailedError:
            return RagChatFailure::Unreachable;
        case QNetworkReply::ContentNotFoundError:
            return RagChatFailure::ModelMissing;
        case QNetworkReply::OperationCanceledError:
            return RagChatFailure::Cancelled;
        default:
            return RagChatFailure::Rejected;
    }
}

RagChatFailure classifyServerError(const QString& text) {
    const QString lowered = text.toLower();
    if (lowered.contains(QStringLiteral("model")) &&
        (lowered.contains(QStringLiteral("not found")) ||
         lowered.contains(QStringLiteral("try pulling")) ||
         lowered.contains(QStringLiteral("no such model")))) {
        return RagChatFailure::ModelMissing;
    }
    return RagChatFailure::Rejected;
}

// Only failures that actually concern the optional image payload justify
// dropping it and retrying; a generic context overflow is evidence-driven.
bool imageRelatedRejection(const QString& detail) {
    const QString lowered = detail.toLower();
    return lowered.contains(QStringLiteral("image")) ||
           lowered.contains(QStringLiteral("vision")) ||
           lowered.contains(QStringLiteral("multimodal")) ||
           lowered.contains(QStringLiteral("capabilit"));
}
struct PreparedChatPayload {
    QByteArray body;
    QString error;
};

class OllamaChatTask : public ChatTask {
public:
    OllamaChatTask(QString model, QUrl endpoint, ChatRequest request,
                   int firstByteTimeoutMs, int idleTimeoutMs,
                   OllamaSamplingOptions sampling, QObject* parent)
        : ChatTask(parent),
          m_model(std::move(model)),
          m_endpoint(std::move(endpoint)),
          m_request(std::move(request)),
          m_manager(this),
          m_timeout(this),
          m_firstByteTimeoutMs(qMax(1, firstByteTimeoutMs)),
          m_idleTimeoutMs(qMax(1, idleTimeoutMs)),
          m_sampling(std::move(sampling)) {
        m_manager.setProxy(QNetworkProxy::NoProxy);
        m_timeout.setSingleShot(true);
        connect(&m_timeout, &QTimer::timeout, this, [this]() {
            fail(RagChatFailure::Timeout,
                 QStringLiteral("Answer generation timed out"));
        });
        m_cancelPoll.setInterval(25);
        connect(&m_cancelPoll, &QTimer::timeout, this,
                [this]() { checkCancellation(); });
    }
    void start() override {
        if (m_started || m_terminal)
            return;
        m_started = true;
        if (!m_elapsed.isValid())
            m_elapsed.start();
        if (!checkCancellation())
            return;
        if (m_request.images.size() > 2) {
            fail(RagChatFailure::Rejected,
                 QStringLiteral("Too many page images"));
            return;
        }
        for (const auto& image : m_request.images) {
            if (image.documentHash.isEmpty() ||
                image.documentHash != m_request.documentHash ||
                image.generation != m_request.generation ||
                image.pageIndex < 0 || image.jpegBase64.isEmpty() ||
                image.estimatedTokens <= 0) {
                fail(RagChatFailure::Rejected,
                     QStringLiteral(
                         "Page image does not belong to this request"));
                return;
            }
        }
        m_cancelPoll.start();
        armTimeout(m_firstByteTimeoutMs);
        auto* watcher = new QFutureWatcher<PreparedChatPayload>(this);
        connect(watcher, &QFutureWatcher<PreparedChatPayload>::finished, this,
                [this, watcher]() {
                    const auto payload = watcher->result();
                    watcher->deleteLater();
                    if (!checkCancellation())
                        return;
                    if (!payload.error.isEmpty()) {
                        fail(RagChatFailure::ContextTooSmall, payload.error);
                        return;
                    }
                    sendPayload(payload.body);
                });
        watcher->setFuture(QtConcurrent::run([request = m_request,
                                              model = m_model,
                                              sampling = m_sampling]() {
            PreparedChatPayload payload;
            if (request.cancellation.isCancelled())
                return payload;
            // Keep budget validation and JSON allocation off the UI thread.
            payload.error = ContextAssembler::budgetError(request);
            if (!payload.error.isEmpty() || request.cancellation.isCancelled())
                return payload;
            // Declare the window explicitly so the service limit matches the
            // budget instead of depending on an Ollama version default.
            QJsonObject options{{"num_predict", request.maxOutputTokens},
                                {"num_ctx", request.contextWindowTokens}};
            // Product requests omit sampling options and keep server defaults;
            // evaluation runs opt in explicitly.
            if (sampling.temperature)
                options.insert(QStringLiteral("temperature"),
                               *sampling.temperature);
            if (sampling.seed)
                options.insert(QStringLiteral("seed"), *sampling.seed);
            QJsonObject body{{"model", model},
                             {"messages", ContextAssembler::messages(request)},
                             {"stream", true},
                             {"options", options}};
            if (request.keepAlivePolicy == KeepAlivePolicy::ReleaseAfterReply)
                body.insert(QStringLiteral("keep_alive"), 0);
            else if (request.keepAlivePolicy ==
                     KeepAlivePolicy::ExtendRetention)
                body.insert(QStringLiteral("keep_alive"),
                            QStringLiteral("10m"));
            if (!request.cancellation.isCancelled())
                payload.body =
                    QJsonDocument(body).toJson(QJsonDocument::Compact);
            return payload;
        }));
    }
    void cancel() override {
        if (m_terminal)
            return;
        m_terminal = true;
        m_timeout.stop();
        m_cancelPoll.stop();
        if (m_reply)
            m_reply->abort();
        emit cancelled();
    }

private:
    void sendPayload(const QByteArray& body) {
        if (!checkCancellation())
            return;
        QNetworkRequest request(m_endpoint);
        request.setHeader(QNetworkRequest::ContentTypeHeader,
                          QStringLiteral("application/json"));
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                             QNetworkRequest::ManualRedirectPolicy);
        m_reply = m_manager.post(request, body);
        connect(m_reply, &QNetworkReply::uploadProgress, this,
                [this, size = body.size()](qint64 sent, qint64 total) {
                    if (sent == total && total == size)
                        markUploaded();
                });
        connect(m_reply, &QNetworkReply::readyRead, this,
                [this]() { consume(false); });
        connect(m_reply, &QNetworkReply::finished, this, [this]() {
            if (m_terminal)
                return;
            consume(true);
            if (m_terminal || !m_reply)
                return;
            if (m_reply->error() != QNetworkReply::NoError) {
                const int status =
                    m_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute)
                        .toInt();
                const QString detail = m_reply->errorString();
                // 413 is a payload-size rejection; images are the optional
                // bulk.
                const bool imageFailure =
                    status == 413 || imageRelatedRejection(detail);
                if (imageFailure && retryWithoutImages(detail))
                    return;
                fail(classifyNetworkError(m_reply->error()), detail);
            } else if (!m_done)
                fail(RagChatFailure::Rejected,
                     QStringLiteral("Incomplete chat response"));
            else {
                m_terminal = true;
                m_timeout.stop();
                m_cancelPoll.stop();
                if (m_promptTokens > 0)
                    emit promptEvaluated(m_promptTokens);
                if (m_answerTokens >= 0)
                    emit answerEvaluated(m_answerTokens);
                m_metrics.promptTokens = m_promptTokens;
                emit metricsReady(m_metrics);
                emit completed(m_answer);
            }
        });
        armTimeout(m_firstByteTimeoutMs);
    }
    bool retryWithoutImages(const QString& detail) {
        if (m_request.images.isEmpty() || !m_answer.isEmpty() || m_terminal ||
            m_request.cancellation.isCancelled())
            return false;
        m_request.images.clear();
        m_request.imageFallbackReason =
            QStringLiteral("视觉请求被服务拒绝，本次改用纯文本证据：%1")
                .arg(detail);
        m_timeout.stop();
        if (m_reply) {
            m_reply->disconnect(this);
            m_reply->abort();
            m_reply->deleteLater();
            m_reply = nullptr;
        }
        m_buffer.clear();
        m_done = false;
        m_started = false;
        emit imageFallback(m_request.imageFallbackReason);
        QTimer::singleShot(0, this, [this]() { start(); });
        return true;
    }
    bool checkCancellation() {
        if (m_terminal)
            return false;
        if (m_request.cancellation.deadline.hasExpired()) {
            fail(RagChatFailure::Timeout,
                 QStringLiteral("Question deadline expired"));
            return false;
        }
        if (m_request.cancellation.isCancelled()) {
            cancel();
            return false;
        }
        return true;
    }
    void armTimeout(int localTimeoutMs) {
        if (!checkCancellation())
            return;
        const qint64 remaining =
            m_request.cancellation.deadline.remainingTime();
        m_timeout.start(int(remaining < 0
                                ? localTimeoutMs
                                : qMin<qint64>(localTimeoutMs, remaining)));
    }
    void markUploaded() {
        if (m_uploaded)
            return;
        m_uploaded = true;
        emit requestUploaded();
    }

    void fail(RagChatFailure failure, const QString& error) {
        if (m_terminal)
            return;
        m_terminal = true;
        m_timeout.stop();
        m_cancelPoll.stop();
        if (m_reply && !m_reply->isFinished())
            m_reply->abort();
        emit failed(failure, error);
    }
    void consume(bool final) {
        if (!checkCancellation())
            return;
        m_buffer += m_reply->readAll();
        if (m_buffer.size() > 1024 * 1024) {
            fail(RagChatFailure::Rejected,
                 QStringLiteral("Chat response too large"));
            return;
        }
        while (!m_terminal) {
            const int newline = m_buffer.indexOf('\n');
            if (newline < 0 && !final)
                break;
            if (m_buffer.isEmpty())
                break;
            const QByteArray line =
                newline < 0 ? m_buffer : m_buffer.left(newline);
            m_buffer.remove(0, newline < 0 ? m_buffer.size() : newline + 1);
            if (line.trimmed().isEmpty())
                continue;
            QJsonParseError error;
            const auto json = QJsonDocument::fromJson(line, &error);
            if (error.error != QJsonParseError::NoError || !json.isObject()) {
                fail(RagChatFailure::Rejected,
                     QStringLiteral("Invalid chat stream"));
                return;
            }
            const auto object = json.object();
            if (object.contains("error")) {
                const QString detail = object.value("error").toString();
                if (imageRelatedRejection(detail) && retryWithoutImages(detail))
                    return;
                fail(classifyServerError(detail), detail);
                return;
            }

            // The first complete NDJSON line is the first byte of progress.
            // Reset on every line, including reasoning chunks with empty
            // content, so long thinking phases are not treated as idle.
            armTimeout(m_idleTimeoutMs);
            if (m_terminal)
                return;

            const QString delta =
                object.value("message").toObject().value("content").toString();
            m_answer += delta;
            if (m_answer.size() > 64000) {
                fail(RagChatFailure::Rejected,
                     QStringLiteral("Answer too long"));
                return;
            }
            if (!delta.isEmpty()) {
                if (m_metrics.timeToFirstContentMs < 0)
                    m_metrics.timeToFirstContentMs = m_elapsed.elapsed();
                emit deltaReceived(delta);
            }
            // The service reports the real tokenizer count on the final chunk.
            const int promptTokens =
                object.value(QStringLiteral("prompt_eval_count")).toInt();
            if (promptTokens > 0)
                m_promptTokens = promptTokens;
            const int answerTokens =
                object.value(QStringLiteral("eval_count")).toInt(-1);
            if (answerTokens >= 0)
                m_answerTokens = answerTokens;
            if (object.value(QStringLiteral("done")).toBool()) {
                const auto duration = [&object](const QString& key) -> qint64 {
                    const auto value = object.value(key);
                    return value.isDouble() ? qMax<qint64>(0, value.toInteger())
                                            : -1;
                };
                m_metrics.loadDurationNs =
                    duration(QStringLiteral("load_duration"));
                m_metrics.promptEvalDurationNs =
                    duration(QStringLiteral("prompt_eval_duration"));
                markUploaded();
                m_done = true;
            }
        }
    }
    QString m_model;
    QUrl m_endpoint;
    ChatRequest m_request;
    QNetworkAccessManager m_manager;
    QTimer m_timeout;
    QTimer m_cancelPoll;
    QElapsedTimer m_elapsed;
    RagRequestMetrics m_metrics;
    QNetworkReply* m_reply = nullptr;
    QByteArray m_buffer;
    QString m_answer;
    int m_firstByteTimeoutMs;
    int m_idleTimeoutMs;
    OllamaSamplingOptions m_sampling;
    int m_promptTokens = 0;
    int m_answerTokens = -1;
    bool m_uploaded = false;
    bool m_started = false;
    bool m_terminal = false;
    bool m_done = false;
};
}  // namespace
OllamaChatProvider::OllamaChatProvider(QString model, QUrl endpoint,
                                       int firstByteTimeoutMs,
                                       int idleTimeoutMs,
                                       OllamaSamplingOptions sampling)
    : m_model(std::move(model)),
      m_endpoint(std::move(endpoint)),
      m_firstByteTimeoutMs(firstByteTimeoutMs),
      m_idleTimeoutMs(idleTimeoutMs),
      m_sampling(std::move(sampling)) {}
ChatTask* OllamaChatProvider::generate(const ChatRequest& request,
                                       QObject* parent) {
    return new OllamaChatTask(m_model, m_endpoint, request,
                              m_firstByteTimeoutMs, m_idleTimeoutMs, m_sampling,
                              parent);
}
}  // namespace Rag
