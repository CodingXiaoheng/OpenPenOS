// SPDX-License-Identifier: MIT
#include "asr_engine.h"
#include "model_manager.h"
#include "ocr_engine.h"
#include "openpen_ai/common.h"
#include "scan_stitcher.h"

#include <atomic>
#include <condition_variable>
#include <csignal>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>

namespace {

using namespace openpen_ai;

constexpr const char *kDefaultSockDir = "/run/openpen";
constexpr const char *kDefaultSockPath = "/run/openpen/ai.sock";

std::atomic<bool> gQuit{false};

void onSignal(int) {
    gQuit.store(true);
    ScanStitcher::forceLedOff();
}

class EventHub {
public:
    ~EventHub() {
        closeAll();
    }

    void addSubscriber(int fd, const std::string &helloJson) {
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

        std::string hdr =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: application/x-ndjson; charset=utf-8\r\n"
            "Cache-Control: no-cache\r\n"
            "Connection: keep-alive\r\n\r\n" +
            helloJson + "\n";

        ssize_t w = send(fd, hdr.data(), hdr.size(), MSG_NOSIGNAL);
        if (w <= 0) {
            close(fd);
            return;
        }

        std::lock_guard<std::mutex> lk(mMtx);
        mSubs.push_back(fd);
    }

    void broadcast(const std::string &jsonLine) {
        std::string payload = jsonLine + "\n";
        std::lock_guard<std::mutex> lk(mMtx);
        for (auto it = mSubs.begin(); it != mSubs.end();) {
            int fd = *it;
            // Check if peer hung up
            struct pollfd pfd{fd, POLLIN | POLLERR | POLLHUP, 0};
            if (poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLERR | POLLHUP))) {
                close(fd);
                it = mSubs.erase(it);
                continue;
            }
            ssize_t w = send(fd, payload.data(), payload.size(), MSG_NOSIGNAL);
            if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                close(fd);
                it = mSubs.erase(it);
                continue;
            }
            ++it;
        }
    }

    size_t count() const {
        std::lock_guard<std::mutex> lk(mMtx);
        return mSubs.size();
    }

    void closeAll() {
        std::lock_guard<std::mutex> lk(mMtx);
        for (int fd : mSubs) close(fd);
        mSubs.clear();
    }

private:
    mutable std::mutex mMtx;
    std::vector<int> mSubs;
};

std::string serializeOcrOutputJson(const OcrOutput &o, const std::string &extraFields = "") {
    std::ostringstream oss;
    oss << "{\"ok\":" << (o.ok ? "true" : "false")
        << ",\"text\":\"" << jsonEscape(o.text) << "\""
        << ",\"confidence\":" << o.confidence
        << ",\"elapsed_ms\":" << o.elapsedMs
        << ",\"model\":\"" << jsonEscape(o.modelId) << "\"";
    if (!o.error.empty()) {
        oss << ",\"error\":\"" << jsonEscape(o.error) << "\"";
    }
    if (!extraFields.empty()) {
        oss << "," << extraFields;
    }
    oss << ",\"lines\":[";
    for (size_t i = 0; i < o.lines.size(); ++i) {
        const auto &l = o.lines[i];
        if (i > 0) oss << ",";
        oss << "{\"text\":\"" << jsonEscape(l.text) << "\""
            << ",\"score\":" << l.score
            << ",\"box\":[" << l.x << "," << l.y << "," << l.w << "," << l.h << "]}";
    }
    oss << "]}";
    return oss.str();
}

std::string serializeAsrOutputJson(const AsrOutput &a, const std::string &extraFields = "") {
    std::ostringstream oss;
    oss << "{\"ok\":" << (a.ok ? "true" : "false")
        << ",\"text\":\"" << jsonEscape(a.text) << "\""
        << ",\"lang\":\"" << jsonEscape(a.lang) << "\""
        << ",\"duration_sec\":" << a.durationSec
        << ",\"elapsed_ms\":" << a.elapsedMs
        << ",\"model\":\"" << jsonEscape(a.modelId) << "\"";
    if (!a.wavPath.empty()) {
        oss << ",\"wav_path\":\"" << jsonEscape(a.wavPath) << "\"";
    }
    if (!a.error.empty()) {
        oss << ",\"error\":\"" << jsonEscape(a.error) << "\"";
    }
    if (!extraFields.empty()) {
        oss << "," << extraFields;
    }
    oss << "}";
    return oss.str();
}

void sendHttpJson(int fd, int statusCode, const char *statusText, const std::string &body) {
    std::ostringstream hdr;
    hdr << "HTTP/1.1 " << statusCode << " " << statusText << "\r\n"
        << "Content-Type: application/json; charset=utf-8\r\n"
        << "Content-Length: " << (body.size() + 1) << "\r\n"
        << "Connection: close\r\n\r\n"
        << body << "\n";
    std::string resp = hdr.str();
    size_t off = 0;
    while (off < resp.size()) {
        ssize_t w = send(fd, resp.data() + off, resp.size() - off, MSG_NOSIGNAL);
        if (w <= 0) break;
        off += static_cast<size_t>(w);
    }
    close(fd);
}

struct DaemonContext {
    ModelManager models;
    ScanStitcher scanner;
    AsrRecorder recorder;
    EventHub events;

    std::mutex stateMtx;
    OcrOutput lastOcr;
    AsrOutput lastAsr;
    uint64_t asrSeq = 0;
    std::condition_variable asrDoneCv;

    std::string buildStatusJson(const char *eventTag = nullptr) {
        GripHand grip = querySystemGripHand();
        auto cal = scanner.calibration();
        std::string ocrId = models.activeModelId("ocr");
        std::string asrId = models.activeModelId("asr");
        bool ocrLoaded = models.isLoaded("ocr");
        bool asrLoaded = models.isLoaded("asr");
        bool scanning = scanner.isScanning();
        bool recording = recorder.isRecording();
        std::string recSrc = recorder.currentSource();
        double recSec = recorder.currentDurationSec();

        OcrOutput lo;
        AsrOutput la;
        {
            std::lock_guard<std::mutex> lk(stateMtx);
            lo = lastOcr;
            la = lastAsr;
        }

        std::ostringstream oss;
        oss << "{";
        if (eventTag) {
            oss << "\"event\":\"" << eventTag << "\",";
        }
        oss << "\"ok\":true"
            << ",\"service\":\"openpen-aid\""
            << ",\"grip_hand\":\"" << gripHandStr(grip) << "\""
            << ",\"stitch_direction\":\"" << (grip == GripHand::Left ? "left_hand" : "right_hand") << "\""
            << ",\"scanning\":" << (scanning ? "true" : "false")
            << ",\"recording\":" << (recording ? "true" : "false")
            << ",\"recording_source\":\"" << jsonEscape(recSrc) << "\""
            << ",\"recording_sec\":" << recSec
            << ",\"ocr_model\":\"" << jsonEscape(ocrId) << "\""
            << ",\"ocr_loaded\":" << (ocrLoaded ? "true" : "false")
            << ",\"asr_model\":\"" << jsonEscape(asrId) << "\""
            << ",\"asr_loaded\":" << (asrLoaded ? "true" : "false")
            << ",\"subscribers\":" << events.count()
            << ",\"calibration\":{\"source\":\"" << jsonEscape(cal.source)
            << "\",\"top\":" << cal.top << ",\"left\":" << cal.left
            << ",\"width\":" << cal.width << ",\"height\":" << cal.height << "}"
            << ",\"last_ocr_text\":\"" << jsonEscape(lo.text) << "\""
            << ",\"last_asr_text\":\"" << jsonEscape(la.text) << "\""
            << "}";
        return oss.str();
    }
};

void handleClient(DaemonContext *ctx, int cfd) {
    struct timeval tv{};
    tv.tv_sec = 5;
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::string req;
    req.reserve(1024);
    char buf[2048];
    size_t headerEnd = std::string::npos;
    size_t contentLen = 0;

    while (req.size() < 65536) {
        ssize_t n = recv(cfd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, static_cast<size_t>(n));
        if (headerEnd == std::string::npos) {
            headerEnd = req.find("\r\n\r\n");
            if (headerEnd != std::string::npos) {
                std::string hdrs = toLowerAscii(req.substr(0, headerEnd));
                size_t clPos = hdrs.find("content-length:");
                if (clPos != std::string::npos) {
                    contentLen = static_cast<size_t>(std::max(0, std::atoi(hdrs.c_str() + clPos + 15)));
                }
            }
        }
        if (headerEnd != std::string::npos && req.size() >= headerEnd + 4 + contentLen) {
            break;
        }
    }

    if (req.empty()) {
        close(cfd);
        return;
    }

    // Parse request line ("GET /status HTTP/1.1" or simple raw line)
    size_t lineEnd = req.find("\r\n");
    if (lineEnd == std::string::npos) lineEnd = req.find('\n');
    std::string firstLine = req.substr(0, lineEnd);
    std::istringstream iss(firstLine);
    std::string method, path;
    iss >> method >> path;
    size_t qmark = path.find('?');
    if (qmark != std::string::npos) path = path.substr(0, qmark);

    std::string body = (headerEnd != std::string::npos && headerEnd + 4 <= req.size())
                           ? req.substr(headerEnd + 4, contentLen > 0 ? contentLen : std::string::npos)
                           : "";

    if (method == "GET" && path == "/events") {
        // Hand socket ownership over to EventHub (do NOT close cfd here)
        struct timeval zeroTv{};
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &zeroTv, sizeof(zeroTv));
        ctx->events.addSubscriber(cfd, ctx->buildStatusJson("hello"));
        return;
    }

    if (method == "GET" && (path == "/status" || path == "/health")) {
        sendHttpJson(cfd, 200, "OK", ctx->buildStatusJson());
        return;
    }

    if (method == "GET" && path == "/models") {
        ctx->models.discoverModels();
        auto list = ctx->models.listModels();
        std::string activeOcr = ctx->models.activeModelId("ocr");
        std::string activeAsr = ctx->models.activeModelId("asr");

        std::ostringstream oss;
        oss << "{\"ok\":true"
            << ",\"active_ocr\":\"" << jsonEscape(activeOcr) << "\""
            << ",\"active_asr\":\"" << jsonEscape(activeAsr) << "\""
            << ",\"models\":[";
        for (size_t i = 0; i < list.size(); ++i) {
            const auto &m = list[i];
            bool active = (m.task == "ocr" && m.id == activeOcr) ||
                          (m.task == "asr" && m.id == activeAsr);
            bool loaded = active && ctx->models.isLoaded(m.task);
            if (i > 0) oss << ",";
            oss << "{\"id\":\"" << jsonEscape(m.id) << "\""
                << ",\"name\":\"" << jsonEscape(m.name) << "\""
                << ",\"task\":\"" << jsonEscape(m.task) << "\""
                << ",\"backend\":\"" << jsonEscape(m.backend) << "\""
                << ",\"engine\":\"" << jsonEscape(m.engine) << "\""
                << ",\"dir\":\"" << jsonEscape(m.dir) << "\""
                << ",\"active\":" << (active ? "true" : "false")
                << ",\"loaded\":" << (loaded ? "true" : "false") << "}";
        }
        oss << "]}";
        sendHttpJson(cfd, 200, "OK", oss.str());
        return;
    }

    if (method == "POST" && path == "/models/select") {
        std::string task = extractJsonString(body, "task", "");
        std::string id = extractJsonString(body, "id", extractJsonString(body, "model", ""));
        std::string err;
        if (!ctx->models.selectModel(task, id, err)) {
            sendHttpJson(cfd, 400, "Bad Request",
                         "{\"ok\":false,\"error\":\"" + jsonEscape(err) + "\"}");
            return;
        }
        std::string ev = "{\"event\":\"model_changed\",\"ok\":true,\"task\":\"" +
                         jsonEscape(toLowerAscii(task)) + "\",\"id\":\"" + jsonEscape(id) + "\"}";
        ctx->events.broadcast(ev);
        sendHttpJson(cfd, 200, "OK", ev);
        return;
    }

    if (method == "POST" && path == "/ocr/file") {
        std::string imgPath = extractJsonString(body, "path", extractJsonString(body, "file", ""));
        bool singleLine = extractJsonBool(body, "single_line", false);
        bool emitEvent = extractJsonBool(body, "broadcast", false);

        OcrOutput out = ctx->models.runOcrFile(imgPath, singleLine);
        if (out.ok) {
            std::lock_guard<std::mutex> lk(ctx->stateMtx);
            ctx->lastOcr = out;
        }
        if (emitEvent && out.ok) {
            ctx->events.broadcast(serializeOcrOutputJson(
                out, "\"event\":\"ocr_result\",\"source\":\"file\",\"image_path\":\"" + jsonEscape(imgPath) + "\""));
        }
        sendHttpJson(cfd, out.ok ? 200 : 400, out.ok ? "OK" : "Bad Request",
                     serializeOcrOutputJson(out, "\"image_path\":\"" + jsonEscape(imgPath) + "\""));
        return;
    }

    if (method == "POST" && path == "/scan/start") {
        std::string err;
        if (!ctx->scanner.startManualScan(err)) {
            sendHttpJson(cfd, 409, "Conflict", "{\"ok\":false,\"error\":\"" + jsonEscape(err) + "\"}");
            return;
        }
        sendHttpJson(cfd, 200, "OK", "{\"ok\":true,\"scanning\":true}");
        return;
    }

    if (method == "POST" && path == "/scan/stop") {
        bool stopped = ctx->scanner.stopManualScan();
        sendHttpJson(cfd, 200, "OK",
                     std::string("{\"ok\":true,\"stopped\":") + (stopped ? "true" : "false") + "}");
        return;
    }

    if (method == "POST" && path == "/asr/start") {
        std::string source = extractJsonString(body, "source", "api");
        std::string err;
        if (!ctx->recorder.start(source, err)) {
            sendHttpJson(cfd, 409, "Conflict", "{\"ok\":false,\"error\":\"" + jsonEscape(err) + "\"}");
            return;
        }
        sendHttpJson(cfd, 200, "OK",
                     "{\"ok\":true,\"recording\":true,\"source\":\"" + jsonEscape(source) + "\"}");
        return;
    }

    if (method == "POST" && path == "/asr/cancel") {
        bool cancelled = ctx->recorder.cancel();
        sendHttpJson(cfd, 200, "OK",
                     std::string("{\"ok\":true,\"cancelled\":") + (cancelled ? "true" : "false") + "}");
        return;
    }

    if (method == "POST" && (path == "/asr/stop" || path == "/asr/toggle")) {
        if (path == "/asr/toggle" && !ctx->recorder.isRecording()) {
            std::string source = extractJsonString(body, "source", "api");
            std::string err;
            if (!ctx->recorder.start(source, err)) {
                sendHttpJson(cfd, 409, "Conflict", "{\"ok\":false,\"error\":\"" + jsonEscape(err) + "\"}");
                return;
            }
            sendHttpJson(cfd, 200, "OK",
                         "{\"ok\":true,\"action\":\"started\",\"recording\":true,\"source\":\"" + jsonEscape(source) + "\"}");
            return;
        }

        if (!ctx->recorder.isRecording()) {
            sendHttpJson(cfd, 200, "OK", "{\"ok\":false,\"recording\":false,\"error\":\"Not currently recording\"}");
            return;
        }

        bool waitResult = extractJsonBool(body, "wait", true);
        uint64_t prevSeq = 0;
        {
            std::lock_guard<std::mutex> lk(ctx->stateMtx);
            prevSeq = ctx->asrSeq;
        }
        ctx->recorder.stop();

        if (!waitResult) {
            sendHttpJson(cfd, 200, "OK", "{\"ok\":true,\"action\":\"stopping\",\"recording\":false}");
            return;
        }

        // Wait up to 25s for ASR inference completion
        AsrOutput res;
        {
            std::unique_lock<std::mutex> lk(ctx->stateMtx);
            ctx->asrDoneCv.wait_for(lk, std::chrono::seconds(25), [&]() {
                return ctx->asrSeq > prevSeq || gQuit.load();
            });
            res = ctx->lastAsr;
        }
        sendHttpJson(cfd, res.ok ? 200 : 500, res.ok ? "OK" : "Error",
                     serializeAsrOutputJson(res, "\"action\":\"stopped\""));
        return;
    }

    if (method == "POST" && path == "/asr/file") {
        std::string wavPath = extractJsonString(body, "path", extractJsonString(body, "file", ""));
        std::string lang = extractJsonString(body, "lang", extractJsonString(body, "language", ""));
        bool emitEvent = extractJsonBool(body, "broadcast", false);

        AsrOutput out = ctx->models.runAsrWavFile(wavPath, lang);
        if (out.ok) {
            std::lock_guard<std::mutex> lk(ctx->stateMtx);
            ctx->lastAsr = out;
        }
        if (emitEvent && out.ok) {
            ctx->events.broadcast(serializeAsrOutputJson(out, "\"event\":\"asr_result\",\"source\":\"file\""));
        }
        sendHttpJson(cfd, out.ok ? 200 : 400, out.ok ? "OK" : "Bad Request", serializeAsrOutputJson(out));
        return;
    }

    sendHttpJson(cfd, 404, "Not Found", "{\"ok\":false,\"error\":\"Unknown endpoint\"}");
}

} // namespace

int main(int argc, char **argv) {
    std::string sockPath = kDefaultSockPath;
    bool lazyAsr = false;
    bool noHardwareScan = false;

    if (const char *envSock = getenv("OPENPEN_AI_SOCK")) {
        if (envSock[0]) sockPath = envSock;
    }

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--sock" && i + 1 < argc) {
            sockPath = argv[++i];
        } else if (arg == "--lazy-asr") {
            lazyAsr = true;
        } else if (arg == "--no-hw-scan") {
            noHardwareScan = true;
        } else if (arg == "--help" || arg == "-h") {
            printf("Usage: openpen-aid [--sock /run/openpen/ai.sock] [--lazy-asr] [--no-hw-scan]\n");
            return 0;
        }
    }

    signal(SIGINT, onSignal);
    signal(SIGTERM, onSignal);
    signal(SIGPIPE, SIG_IGN);
    ScanStitcher::forceLedOff();

    DaemonContext ctx;

    // Wire pen-tip scan callbacks -> OCR -> NDJSON broadcast
    ctx.scanner.setCallbacks(
        [&ctx](const std::string &trigger, GripHand grip) {
            std::ostringstream oss;
            oss << "{\"event\":\"scan_start\",\"trigger\":\"" << jsonEscape(trigger)
                << "\",\"grip_hand\":\"" << gripHandStr(grip)
                << "\",\"stitch_direction\":\"" << (grip == GripHand::Left ? "left_hand" : "right_hand") << "\"}";
            ctx.events.broadcast(oss.str());
        },
        [&ctx](const ScanStitchResult &sr) {
            if (!sr.ok || sr.image.empty()) {
                std::ostringstream oss;
                oss << "{\"event\":\"scan_result\",\"ok\":false"
                    << ",\"trigger\":\"" << jsonEscape(sr.trigger) << "\""
                    << ",\"grip_hand\":\"" << gripHandStr(sr.gripHand) << "\""
                    << ",\"frames\":" << sr.capturedFrames
                    << ",\"stitch_ms\":" << sr.durationMs
                    << ",\"error\":\"" << jsonEscape(sr.error) << "\"}";
                ctx.events.broadcast(oss.str());
                return;
            }

            RgbImage rgb = grayToRgb(sr.image);
            OcrOutput ocr = ctx.models.runOcr(rgb, /*singleLineHint=*/true);
            {
                std::lock_guard<std::mutex> lk(ctx.stateMtx);
                ctx.lastOcr = ocr;
            }

            std::ostringstream extra;
            extra << "\"event\":\"scan_result\""
                  << ",\"trigger\":\"" << jsonEscape(sr.trigger) << "\""
                  << ",\"grip_hand\":\"" << gripHandStr(sr.gripHand) << "\""
                  << ",\"stitch_direction\":\"" << (sr.gripHand == GripHand::Left ? "left_hand" : "right_hand") << "\""
                  << ",\"frames\":" << sr.capturedFrames
                  << ",\"keyframes\":" << sr.stitchedKeyframes
                  << ",\"stitch_ms\":" << sr.durationMs
                  << ",\"ocr_ms\":" << ocr.elapsedMs
                  << ",\"width\":" << sr.image.width
                  << ",\"height\":" << sr.image.height
                  << ",\"image_path\":\"" << jsonEscape(sr.savedPngPath) << "\"";

            std::string ev = serializeOcrOutputJson(ocr, extra.str());
            fprintf(stderr, "[openpen-aid] scan_result (%s, %dx%d, %d kf, ocr=%lldms): '%s' (%.2f)\n",
                    gripHandStr(sr.gripHand), sr.image.width, sr.image.height,
                    sr.stitchedKeyframes, static_cast<long long>(ocr.elapsedMs),
                    ocr.text.c_str(), ocr.confidence);
            ctx.events.broadcast(ev);
        });

    // Wire ALSA recorder callbacks -> ASR -> NDJSON broadcast
    ctx.recorder.setCallbacks(
        [&ctx](const std::string &event, const std::string &source, double durSec, float level) {
            std::ostringstream oss;
            oss << "{\"event\":\"" << jsonEscape(event) << "\""
                << ",\"source\":\"" << jsonEscape(source) << "\""
                << ",\"duration_sec\":" << durSec
                << ",\"level\":" << level << "}";
            ctx.events.broadcast(oss.str());
        },
        [&ctx](const std::string &source, const std::vector<float> &samples,
               int sampleRate, const std::string &savedWav, const std::string &err) {
            // Run heavy neural ASR inference asynchronously off the ALSA capture thread
            std::thread([&ctx, source, samples, sampleRate, savedWav, err]() {
                AsrOutput out;
                if (!err.empty()) {
                    out.ok = false;
                    out.error = err;
                } else if (samples.empty()) {
                    out.ok = true;
                    out.text = "";
                    out.modelId = ctx.models.activeModelId("asr");
                } else {
                    out = ctx.models.runAsrSamples(samples.data(), static_cast<int32_t>(samples.size()), sampleRate);
                    out.wavPath = savedWav;
                }

                {
                    std::lock_guard<std::mutex> lk(ctx.stateMtx);
                    ctx.lastAsr = out;
                    ctx.asrSeq++;
                }
                ctx.asrDoneCv.notify_all();

                std::string ev = serializeAsrOutputJson(
                    out, "\"event\":\"asr_result\",\"source\":\"" + jsonEscape(source) + "\"");
                fprintf(stderr, "[openpen-aid] asr_result (src=%s, %.2fs, %lldms): '%s'\n",
                        source.c_str(), out.durationSec, static_cast<long long>(out.elapsedMs),
                        out.text.c_str());
                ctx.events.broadcast(ev);
            }).detach();
        });

    std::string initWarns;
    ctx.models.loadInitialModels(lazyAsr, initWarns);
    if (!initWarns.empty()) {
        fprintf(stderr, "[openpen-aid] startup warnings: %s\n", initWarns.c_str());
    }

    // Create socket parent directory
    size_t slash = sockPath.rfind('/');
    if (slash != std::string::npos && slash > 0) {
        std::string dir = sockPath.substr(0, slash);
        mkdir(kDefaultSockDir, 0755);
        mkdir(dir.c_str(), 0755);
    }
    unlink(sockPath.c_str());

    int sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sfd < 0) {
        perror("[openpen-aid] socket(AF_UNIX)");
        return 1;
    }

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sockPath.c_str(), sizeof(addr.sun_path) - 1);
    if (bind(sfd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
        perror("[openpen-aid] bind");
        close(sfd);
        return 1;
    }
    chmod(sockPath.c_str(), 0666);

    if (listen(sfd, 16) < 0) {
        perror("[openpen-aid] listen");
        close(sfd);
        unlink(sockPath.c_str());
        return 1;
    }

    if (!noHardwareScan) {
        ctx.scanner.startHardwareMonitor();
    }

    fprintf(stderr, "[openpen-aid] listening on %s (grip=%s)\n",
            sockPath.c_str(), gripHandStr(querySystemGripHand()));

    while (!gQuit.load()) {
        struct pollfd pfd{sfd, POLLIN, 0};
        int r = poll(&pfd, 1, 250);
        if (r <= 0) continue;
        if (pfd.revents & POLLIN) {
            int cfd = accept4(sfd, nullptr, nullptr, SOCK_CLOEXEC);
            if (cfd >= 0) {
                std::thread(handleClient, &ctx, cfd).detach();
            }
        }
    }

    fprintf(stderr, "[openpen-aid] shutting down...\n");
    ctx.recorder.cancel();
    ctx.scanner.stopAll();
    ctx.events.closeAll();
    close(sfd);
    unlink(sockPath.c_str());
    ScanStitcher::forceLedOff();
    return 0;
}
