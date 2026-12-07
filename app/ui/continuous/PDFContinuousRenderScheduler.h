#pragma once

#include <poppler/qt6/poppler-qt6.h>
#include <QObject>
#include <QSet>
#include <QString>
#include <QThreadPool>
#include <QVector>

#include <atomic>
#include <memory>

#include "PDFContinuousImageCache.h"
#include "PDFContinuousRenderPolicy.h"

class PDFContinuousRenderScheduler : public QObject {
    Q_OBJECT

public:
    struct Statistics {
        quint64 submitted = 0;
        quint64 completed = 0;
        quint64 cancelled = 0;
        quint64 failed = 0;
        qint64 renderTimeMs = 0;
        int peakInFlight = 0;
        qint64 peakReservedBytes = 0;
    };

    explicit PDFContinuousRenderScheduler(QObject* parent = nullptr);
    ~PDFContinuousRenderScheduler() override;

    void setDocumentSource(const QString& filePath, int pageCount);
    void clearDocumentSource();
    void requestPage(const PDFContinuousRenderRequest& request);
    // A batch describes the latest complete set of missing raster targets.
    void requestPages(const QVector<PDFContinuousRenderRequest>& requests,
                      const QSet<int>& retainedPages = {});
    void cancelObsoleteRequests(std::uint64_t currentGeneration);
    void clearPendingRequests();
    void retryFailedRequests();
    void setResourceLimits(int maxConcurrentRenders, qint64 inFlightBytes);
    std::uint64_t currentGeneration() const;
    std::uint64_t documentToken() const;
    int pendingRequestCount() const;
    int waitingRequestCount() const;
    int inFlightRequestCount() const;
    qint64 maxInFlightBytes() const { return m_maxInFlightBytes; }
    qint64 reservedBytes() const;
    Statistics statistics() const;

signals:
    void pageRendered(const PDFContinuousRenderResult& result);
    void renderStarted(int pageIndex);
    void renderFinished(int pageIndex, bool cancelled);

private:
    struct Task {
        quint64 id = 0;
        PDFContinuousRenderRequest request;
        std::shared_ptr<std::atomic_bool> cancelled;
        qint64 reservedBytes = 0;
    };
    static PDFContinuousRenderResult renderPage(
        const QString& documentPath, std::uint64_t documentToken,
        const PDFContinuousRenderRequest& request,
        const std::shared_ptr<std::atomic_bool>& cancelled);
    bool isValid(const PDFContinuousRenderRequest& request) const;
    void dispatchPendingRequests();
    void cancelUnneededTasks();

    QString m_documentPath;
    int m_pageCount = 0;
    QVector<Task> m_tasks;
    QVector<PDFContinuousRenderRequest> m_pendingRequests;
    QSet<PDFContinuousRenderKey> m_failedKeys;
    QSet<int> m_retainedPages;
    bool m_documentLoadFailed = false;
    bool m_dispatching = false;
    std::uint64_t m_currentGeneration = 0;
    std::uint64_t m_documentToken = 0;
    quint64 m_nextTaskId = 0;
    int m_maxConcurrentRenders =
        PDFContinuousRenderPolicy::maxConcurrentRenders;
    qint64 m_maxInFlightBytes = PDFContinuousRenderPolicy::inFlightBytes;
    qint64 m_reservedBytes = 0;
    Statistics m_statistics;
    QThreadPool m_renderPool;
};
