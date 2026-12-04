// SPDX-License-Identifier: MIT
#include "openpen_ai/common.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

using namespace openpen_ai;

namespace {

std::string resolveSockPath() {
    if (const char *env = getenv("OPENPEN_AI_SOCK")) {
        if (env[0]) return env;
    }
    return "/run/openpen/ai.sock";
}

int connectUnixSocket(const std::string &sockPath) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sockPath.c_str(), sizeof(addr.sun_path) - 1);
    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

bool sendHttpRequest(const std::string &sockPath, const std::string &method,
                     const std::string &path, const std::string &jsonBody,
                     int &httpCodeOut, std::string &respBodyOut) {
    int fd = connectUnixSocket(sockPath);
    if (fd < 0) {
        respBodyOut = "{\"ok\":false,\"error\":\"Cannot connect to " + jsonEscape(sockPath) + " (is openpen-aid running?)\"}";
        httpCodeOut = 503;
        return false;
    }

    std::ostringstream req;
    req << method << " " << path << " HTTP/1.1\r\n"
        << "Host: localhost\r\n"
        << "Content-Type: application/json\r\n"
        << "Content-Length: " << jsonBody.size() << "\r\n"
        << "Connection: close\r\n\r\n"
        << jsonBody;
    std::string wire = req.str();
    size_t off = 0;
    while (off < wire.size()) {
        ssize_t w = send(fd, wire.data() + off, wire.size() - off, 0);
        if (w <= 0) break;
        off += static_cast<size_t>(w);
    }

    std::string raw;
    char buf[4096];
    ssize_t n;
    while ((n = recv(fd, buf, sizeof(buf), 0)) > 0) {
        raw.append(buf, static_cast<size_t>(n));
    }
    close(fd);

    size_t sp = raw.find(' ');
    httpCodeOut = (sp != std::string::npos) ? std::atoi(raw.c_str() + sp + 1) : 0;
    size_t sep = raw.find("\r\n\r\n");
    respBodyOut = (sep != std::string::npos) ? trimStr(raw.substr(sep + 4)) : trimStr(raw);
    return httpCodeOut >= 200 && httpCodeOut < 300;
}

int streamEvents(const std::string &sockPath) {
    int fd = connectUnixSocket(sockPath);
    if (fd < 0) {
        fprintf(stderr, "Error: cannot connect to %s\n", sockPath.c_str());
        return 1;
    }
    const char *req = "GET /events HTTP/1.1\r\nHost: localhost\r\n\r\n";
    if (send(fd, req, strlen(req), 0) <= 0) {
        close(fd);
        return 1;
    }

    std::string buf;
    bool headersDone = false;
    char chunk[2048];
    ssize_t n;
    while ((n = recv(fd, chunk, sizeof(chunk), 0)) > 0) {
        buf.append(chunk, static_cast<size_t>(n));
        if (!headersDone) {
            size_t sep = buf.find("\r\n\r\n");
            if (sep == std::string::npos) continue;
            buf.erase(0, sep + 4);
            headersDone = true;
        }
        size_t nl;
        while ((nl = buf.find('\n')) != std::string::npos) {
            std::string line = buf.substr(0, nl);
            buf.erase(0, nl + 1);
            if (!line.empty()) {
                printf("%s\n", line.c_str());
                fflush(stdout);
            }
        }
    }
    close(fd);
    return 0;
}

void printUsage() {
    printf(
        "Usage: openpen-ai <command> [args]\n\n"
        "Commands:\n"
        "  status                          Show openpen-aid status, grip hand, and active models\n"
        "  models                          List discovered OCR & ASR models in /userdata/models\n"
        "  model set <ocr|asr> <model-id>  Hot-swap active OCR or ASR model at runtime\n"
        "  ocr <image-file> [--line]       Run OCR on PNG/JPEG/PGM image\n"
        "  scan <start|stop>               Software trigger for pen-tip scanner\n"
        "  asr start [source]              Start microphone recording\n"
        "  asr stop                        Stop microphone recording and print transcription\n"
        "  asr toggle [source]             Toggle microphone recording (tap-once start / tap-again stop)\n"
        "  asr cancel                      Abort active recording without transcribing\n"
        "  asr file <audio.wav> [lang]     Transcribe a 16-bit mono WAV file\n"
        "  watch                           Stream live NDJSON events (scans, ASR, model hot-swaps)\n");
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        printUsage();
        return 1;
    }

    std::string sockPath = resolveSockPath();
    std::string cmd = argv[1];
    int code = 0;
    std::string resp;

    if (cmd == "help" || cmd == "--help" || cmd == "-h") {
        printUsage();
        return 0;
    }

    if (cmd == "status") {
        bool ok = sendHttpRequest(sockPath, "GET", "/status", "", code, resp);
        printf("%s\n", resp.c_str());
        return ok ? 0 : 1;
    }

    if (cmd == "models") {
        bool ok = sendHttpRequest(sockPath, "GET", "/models", "", code, resp);
        printf("%s\n", resp.c_str());
        return ok ? 0 : 1;
    }

    if (cmd == "model" && argc >= 5 && std::string(argv[2]) == "set") {
        std::string task = argv[3];
        std::string id = argv[4];
        std::string body = "{\"task\":\"" + jsonEscape(task) + "\",\"id\":\"" + jsonEscape(id) + "\"}";
        bool ok = sendHttpRequest(sockPath, "POST", "/models/select", body, code, resp);
        printf("%s\n", resp.c_str());
        return ok ? 0 : 1;
    }

    if (cmd == "ocr" && argc >= 3) {
        std::string imgPath = argv[2];
        bool singleLine = (argc >= 4 && std::string(argv[3]) == "--line");
        char realBuf[4096];
        if (realpath(imgPath.c_str(), realBuf)) imgPath = realBuf;
        std::string body = "{\"path\":\"" + jsonEscape(imgPath) +
                           "\",\"single_line\":" + (singleLine ? "true" : "false") + "}";
        bool ok = sendHttpRequest(sockPath, "POST", "/ocr/file", body, code, resp);
        printf("%s\n", resp.c_str());
        return ok ? 0 : 1;
    }

    if (cmd == "scan" && argc >= 3) {
        std::string sub = argv[2];
        if (sub == "start") {
            bool ok = sendHttpRequest(sockPath, "POST", "/scan/start", "{}", code, resp);
            printf("%s\n", resp.c_str());
            return ok ? 0 : 1;
        }
        if (sub == "stop") {
            bool ok = sendHttpRequest(sockPath, "POST", "/scan/stop", "{}", code, resp);
            printf("%s\n", resp.c_str());
            return ok ? 0 : 1;
        }
    }

    if (cmd == "asr" && argc >= 3) {
        std::string sub = argv[2];
        if (sub == "start") {
            std::string src = (argc >= 4) ? argv[3] : "cli";
            bool ok = sendHttpRequest(sockPath, "POST", "/asr/start",
                                      "{\"source\":\"" + jsonEscape(src) + "\"}", code, resp);
            printf("%s\n", resp.c_str());
            return ok ? 0 : 1;
        }
        if (sub == "stop") {
            bool ok = sendHttpRequest(sockPath, "POST", "/asr/stop", "{\"wait\":true}", code, resp);
            printf("%s\n", resp.c_str());
            return ok ? 0 : 1;
        }
        if (sub == "toggle") {
            std::string src = (argc >= 4) ? argv[3] : "cli";
            bool ok = sendHttpRequest(sockPath, "POST", "/asr/toggle",
                                      "{\"source\":\"" + jsonEscape(src) + "\",\"wait\":true}", code, resp);
            printf("%s\n", resp.c_str());
            return ok ? 0 : 1;
        }
        if (sub == "cancel") {
            bool ok = sendHttpRequest(sockPath, "POST", "/asr/cancel", "{}", code, resp);
            printf("%s\n", resp.c_str());
            return ok ? 0 : 1;
        }
        if (sub == "file" && argc >= 4) {
            std::string wavPath = argv[3];
            std::string lang = (argc >= 5) ? argv[4] : "";
            char realBuf[4096];
            if (realpath(wavPath.c_str(), realBuf)) wavPath = realBuf;
            std::string body = "{\"path\":\"" + jsonEscape(wavPath) + "\",\"lang\":\"" + jsonEscape(lang) + "\"}";
            bool ok = sendHttpRequest(sockPath, "POST", "/asr/file", body, code, resp);
            printf("%s\n", resp.c_str());
            return ok ? 0 : 1;
        }
    }

    if (cmd == "watch" || cmd == "events") {
        return streamEvents(sockPath);
    }

    printUsage();
    return 1;
}
