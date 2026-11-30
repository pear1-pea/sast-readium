#include <sys/resource.h>
#include <QApplication>
#include <QCommandLineParser>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPageSize>
#include <QPainter>
#include <QPdfWriter>
#include <QSaveFile>
#include <QThread>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <future>
#include <thread>
#include "ui/continuous/PDFContinuousCanvas.h"
#include "ui/continuous/PDFContinuousRenderScheduler.h"
namespace {
constexpr int timeoutMs = 10000;
// Bound painting and shutdown; checkpointed trials survive a hard timeout.
class TrialDeadline {
public:
    TrialDeadline()
        : worker([this] {
              if (done.get_future().wait_for(std::chrono::seconds(90)) ==
                  std::future_status::timeout) {
                  std::_Exit(124);
              }
          }) {}
    ~TrialDeadline() {
        done.set_value();
        worker.join();
    }

private:
    std::promise<void> done;
    std::thread worker;
};
double milliseconds(const QElapsedTimer& timer) {
    return double(timer.nsecsElapsed()) / 1000000.0;
}
bool waitFor(const std::function<bool()>& ready) {
    QElapsedTimer timer;
    timer.start();
    while (!ready()) {
        if (timer.elapsed() >= timeoutMs) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
    }
    return true;
}
QJsonValue peakRssBytes() {
    struct rusage usage {};
    if (getrusage(RUSAGE_SELF, &usage) != 0) {
        return QJsonValue::Null;
    }
#ifdef Q_OS_MACOS
    return double(usage.ru_maxrss);
#else
    return double(usage.ru_maxrss) * 1024.0;
#endif
}
QVector<QSizeF> generatePdf(const QString& path, const QString& kind) {
    const int count = kind == "long" ? 120 : 6;
    QVector<QSizeF> sizes;
    for (int page = 0; page < count; ++page) {
        sizes.append(kind == "large"                    ? QSizeF(1800, 2400)
                     : kind == "mixed-size" && page % 2 ? QSizeF(850, 600)
                                                        : QSizeF(600, 800));
    }
    if (QFile::exists(path)) {
        const auto document = Poppler::Document::load(path);
        if (!document || document->numPages() != count) {
            return {};
        }
        for (int i = 0; i < count; ++i) {
            const auto page = document->page(i);
            if (!page || page->pageSizeF() != sizes[i]) {
                return {};
            }
        }
        return sizes;
    }
    QPdfWriter writer(path);
    writer.setResolution(72);
    if (!writer.setPageSize(QPageSize(sizes.first(), QPageSize::Point))) {
        return {};
    }
    QPainter painter(&writer);
    if (!painter.isActive()) {
        return {};
    }
    QImage scan(1200, 1600, QImage::Format_RGB32);
    for (int y = 0; y < scan.height(); ++y) {
        auto* row = reinterpret_cast<QRgb*>(scan.scanLine(y));
        for (int x = 0; x < scan.width(); ++x) {
            row[x] = qRgb((x * 17 + y * 3) % 256, (x + y * 7) % 256,
                          ((x / 12 + y / 12) % 2) * 180);
        }
    }
    for (int page = 0; page < count; ++page) {
        if (page &&
            (!writer.setPageSize(QPageSize(sizes[page], QPageSize::Point)) ||
             !writer.newPage())) {
            return {};
        }
        const QRectF bounds(0, 0, writer.width(), writer.height());
        painter.fillRect(bounds, Qt::white);
        if (kind == "scan") {
            painter.drawImage(bounds, scan);
        } else if (kind == "vector") {
            for (int i = 0; i < 1800; ++i) {
                painter.setPen(QColor::fromHsv(i % 360, 180, 180));
                painter.drawEllipse(QPointF((i * 37) % writer.width(),
                                            (i * 53) % writer.height()),
                                    5 + i % 31, 8 + i % 43);
            }
        } else {
            painter.setPen(Qt::black);
            for (int line = 0; line < 50; ++line) {
                painter.drawText(QPointF(20, 20 + line * 14),
                                 QString("Readium %1 / %2 / %3: ABC 0123456789")
                                     .arg(kind)
                                     .arg(page)
                                     .arg(line));
            }
        }
    }
    return painter.end() ? sizes : QVector<QSizeF>{};
}
QJsonObject statistics(const PDFContinuousRenderScheduler& scheduler) {
#if defined(READIUM_RENDER_OPTIMIZED) && READIUM_RENDER_OPTIMIZED
    const auto stats = scheduler.statistics();
    return {{"submitted", double(stats.submitted)},
            {"completed", double(stats.completed)},
            {"cancelled", double(stats.cancelled)},
            {"failed", double(stats.failed)},
            {"render_time_ms", double(stats.renderTimeMs)}};
#else
    Q_UNUSED(scheduler);
    return {};
#endif
}
QJsonObject trial(const QString& path, const QVector<QSizeF>& sizes,
                  bool warm) {
    QJsonObject row;
    QJsonArray timeouts;
    auto document = std::shared_ptr<Poppler::Document>(
        Poppler::Document::load(path).release());
    if (!document || document->numPages() != sizes.size()) {
        return {{"error", "fixture_load_failed"}};
    }
    PDFContinuousImageCache cache;
    PDFContinuousRenderScheduler scheduler;
    PDFContinuousCanvas canvas;
    canvas.resize(1000, 700);
    canvas.setDocument(document);
    canvas.setImageCache(&cache);
    canvas.setRenderScheduler(&scheduler);
    scheduler.setDocumentSource(path, document->numPages());
    int successes = 0;
    QObject::connect(&scheduler, &PDFContinuousRenderScheduler::pageRendered,
                     &canvas, [&](const PDFContinuousRenderResult& result) {
                         successes += result.success ? 1 : 0;
                     });
    canvas.show();
    const qreal dpr = canvas.devicePixelRatioF();
    const auto layout = [&](double zoom, int rotation) {
        auto blueprint = std::make_shared<PDFContinuousBlueprint>();
        PDFContinuousLayoutOptions options;
        options.zoom = zoom;
        options.rotation = rotation;
        options.viewportWidth = canvas.width();
        blueprint->rebuild(sizes, options);
        canvas.setBlueprint(blueprint);
        canvas.requestVisiblePageRenders(dpr);
    };
    bool budgetLimited = false;
    const auto hasContent = [&](bool sufficient) {
        const auto blueprint = canvas.blueprint();
        const auto* geometry = blueprint ? blueprint->pageGeometry(0) : nullptr;
        if (!geometry) {
            return false;
        }
        // Page zero alone intersects this fixed viewport for every fixture.
        const auto& options = blueprint->layoutOptions();
        PDFContinuousRenderKey key{scheduler.documentToken(), 0, options.zoom,
                                   options.rotation, dpr};
#if defined(READIUM_RENDER_OPTIMIZED) && READIUM_RENDER_OPTIMIZED
        const auto wanted = geometry->originalSize * (options.zoom * dpr);
        QSize pixels = PDFContinuousRenderPolicy::boundedSize(
            wanted, std::min(PDFContinuousRenderPolicy::singleImageBytes,
                             cache.maxCostBytes()));
        budgetLimited |= pixels.width() + 1 < wanted.width() ||
                         pixels.height() + 1 < wanted.height();
        if (options.rotation % 180) {
            pixels.transpose();
        }
        const auto found = cache.findCompatible(key, pixels);
        return sufficient ? found.isSufficient(key, pixels)
                          : !found.image.isNull();
#else
        Q_UNUSED(sufficient);
        return !cache.get(key).isNull();
#endif
    };
    const auto wait = [&](const QString& stage,
                          const std::function<bool()>& ready) {
        const bool ok = waitFor(ready);
        if (!ok) {
            timeouts.append(stage);
        }
        return ok;
    };
    const auto idle = [&] { return scheduler.pendingRequestCount() == 0; };
    if (warm) {
        layout(1, 0);
        wait("warmup_content", [&] { return hasContent(true); });
        wait("warmup_drain", idle);
        canvas.grab();
    }
    successes = 0;
    row["optimized_statistics_before"] = statistics(scheduler);
    QElapsedTimer clock;
    clock.start();
    layout(1, 0);
    const bool initial =
        wait("initial_content", [&] { return hasContent(false); });
    canvas.grab();
    row["initial_content_grab_ms"] =
        initial ? QJsonValue(milliseconds(clock)) : QJsonValue::Null;
    wait("initial_sufficient", [&] { return hasContent(true); });
    wait("initial_drain", idle);
    const int beforeZoom = successes;
    QJsonArray inputs;
    for (double zoom : {1.2, 1.4, 1.6, 1.8}) {
        clock.restart();
        layout(zoom, 0);
        canvas.grab();
        row["input_to_grab_ms"] = milliseconds(clock);
        inputs.append(QJsonObject{{"zoom", zoom},
                                  {"input_to_grab_ms", row["input_to_grab_ms"]},
                                  {"source_available", hasContent(false)}});
        if (zoom < 1.8) {
            waitFor([&] { return clock.elapsed() >= 20; });
        }
    }
    row["zoom_inputs"] = inputs;
    const bool final =
        wait("zoom_sufficient", [&] { return hasContent(true); });
    canvas.grab();
    row["zoom_final_grab_ms"] =
        final ? QJsonValue(milliseconds(clock)) : QJsonValue::Null;
    wait("zoom_drain", idle);
    row["zoom_page_rendered_successes"] = successes - beforeZoom;
    row["zoom_resolution"] = budgetLimited ? "limited" : "native";
    QJsonArray rotations;
    for (int angle : {90, 180, 270, 360}) {
        const int before = successes;
        QJsonObject rotation{
            {"angle", angle},
            {"optimized_statistics_before", statistics(scheduler)}};
        clock.restart();
        layout(1.8, angle);
        canvas.grab();
        rotation["input_to_grab_ms"] = milliseconds(clock);
        const bool ready = wait(QString("rotation_%1_sufficient").arg(angle),
                                [&] { return hasContent(true); });
        canvas.grab();
        rotation["final_grab_ms"] =
            ready ? QJsonValue(milliseconds(clock)) : QJsonValue::Null;
        wait(QString("rotation_%1_drain").arg(angle), idle);
        rotation["page_rendered_successes"] = successes - before;
        rotation["optimized_statistics_after"] = statistics(scheduler);
        rotations.append(rotation);
    }
    row["rotations"] = rotations;
    row["page_rendered_successes"] = successes;
    row["optimized_statistics_after"] = statistics(scheduler);
    row["cache_bytes"] = double(cache.currentCostBytes());
    row["rss_process_high_water_bytes"] = peakRssBytes();
    row["dpr"] = dpr;
    row["timeouts"] = timeouts;
    row["status"] = timeouts.isEmpty() ? "ok" : "timeout";
    return row;
}
bool save(const QString& path, const QJsonObject& root) {
    QSaveFile file(path);
    const QByteArray bytes = QJsonDocument(root).toJson();
    return file.open(QIODevice::WriteOnly) &&
           file.write(bytes) == bytes.size() && file.commit();
}
}  // namespace
int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    qputenv("QT_OPENGL", "software");
    qputenv("QT_SCALE_FACTOR", "1");
    QApplication app(argc, argv);
    QCommandLineParser parser;
    parser.addHelpOption();
    parser.addOption({"output", "Raw JSON output path", "path"});
    parser.addOption({"fixture-dir", "Persistent shared PDF fixtures", "path"});
    parser.addOption({"runs", "Trials per fixture/cache case", "count", "20"});
    parser.process(app);
    bool valid = false;
    const int runs = parser.value("runs").toInt(&valid);
    if (!valid || runs < 1 || parser.value("output").isEmpty()) {
        parser.showHelp(2);
    }
    QDir fixtures(parser.isSet("fixture-dir")
                      ? parser.value("fixture-dir")
                      : QFileInfo(parser.value("output")).absolutePath() +
                            "/samples");
    if (!fixtures.mkpath(".")) {
        return 2;
    }
    QJsonObject root{
        {"schema_version", 1},
        {"qt_version", qVersion()},
        {"runs", runs},
        {"phase_timeout_ms", timeoutMs},
        {"trial_deadline_ms", 90000},
        {"measurement", "offscreen grab completion; not display latency"},
        {"cache_scope", "cold=fresh; warm=preloaded 1x; OS cache uncontrolled"},
        {"rss_scope", "cumulative process peak bytes"},
        {"target_page", 0}};
#if defined(READIUM_RENDER_OPTIMIZED) && READIUM_RENDER_OPTIMIZED
    root["variant"] = "optimized";
#else
    root["variant"] = "baseline";
#endif
    QJsonArray trials;
    bool failed = false;
    for (const QString& kind :
         {"text", "vector", "scan", "mixed-size", "large", "long"}) {
        const QString path = fixtures.filePath(kind + ".pdf");
        const auto sizes = generatePdf(path, kind);
        if (sizes.isEmpty()) {
            return 2;
        }
        QFile sample(path);
        if (!sample.open(QIODevice::ReadOnly)) {
            return 2;
        }
        QJsonArray points;
        for (const auto& size : sizes) {
            points.append(QJsonArray{size.width(), size.height()});
        }
        auto samples = root["samples"].toObject();
        samples[kind] = QJsonObject{
            {"path", QFileInfo(path).absoluteFilePath()},
            {"sha256", QString::fromLatin1(
                           QCryptographicHash::hash(sample.readAll(),
                                                    QCryptographicHash::Sha256)
                               .toHex())},
            {"page_sizes_points", points},
            {"bytes", double(sample.size())}};
        root["samples"] = samples;
        for (int run = 0; run < runs; ++run) {
            for (bool warm : {false, true}) {
                QJsonObject record{{"fixture", kind},
                                   {"run", run},
                                   {"cache", warm ? "warm" : "cold"},
                                   {"page_count", sizes.size()},
                                   {"status", "interrupted"}};
                trials.append(record);
                root["trials"] = trials;
                if (!save(parser.value("output"), root)) {
                    return 2;
                }
                {
                    TrialDeadline deadline;
                    const auto result = trial(path, sizes, warm);
                    for (auto it = result.begin(); it != result.end(); ++it) {
                        record[it.key()] = it.value();
                    }
                }
                failed |= record["status"].toString() != "ok";
                trials[trials.size() - 1] = record;
                root["trials"] = trials;
                if (!save(parser.value("output"), root)) {
                    return 2;
                }
            }
        }
    }
    return failed ? 1 : 0;
}
