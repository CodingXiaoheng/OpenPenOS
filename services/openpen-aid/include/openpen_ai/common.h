// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace openpen_ai {

inline int64_t monotonicMs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

inline std::string trimStr(const std::string &s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n' || s[b] == '\0')) ++b;
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n' || s[e - 1] == '\0')) --e;
    return s.substr(b, e - b);
}

inline std::string toLowerAscii(std::string s) {
    for (char &c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

inline bool fileExists(const std::string &p) {
    struct stat st{};
    return !p.empty() && stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

inline bool dirExists(const std::string &p) {
    struct stat st{};
    return !p.empty() && stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

inline std::string jsonEscape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c >= 0x20) out.push_back(static_cast<char>(c));
    }
    return out;
}

// Lightweight flat JSON field extractors for model.json & IPC requests
inline std::string extractJsonString(const std::string &json, const std::string &key, const std::string &defVal = "") {
    std::string needle = "\"" + key + "\"";
    size_t pos = 0;
    while ((pos = json.find(needle, pos)) != std::string::npos) {
        size_t after = pos + needle.size();
        while (after < json.size() && (json[after] == ' ' || json[after] == '\t' || json[after] == '\r' || json[after] == '\n')) ++after;
        if (after < json.size() && json[after] == ':') {
            ++after;
            while (after < json.size() && (json[after] == ' ' || json[after] == '\t' || json[after] == '\r' || json[after] == '\n')) ++after;
            if (after < json.size() && json[after] == '"') {
                ++after;
                std::string out;
                while (after < json.size()) {
                    char c = json[after++];
                    if (c == '\\' && after < json.size()) {
                        char n = json[after++];
                        if (n == 'n') out.push_back('\n');
                        else if (n == 'r') out.push_back('\r');
                        else if (n == 't') out.push_back('\t');
                        else out.push_back(n);
                    } else if (c == '"') {
                        return out;
                    } else {
                        out.push_back(c);
                    }
                }
            }
        }
        pos += needle.size();
    }
    return defVal;
}

inline int extractJsonInt(const std::string &json, const std::string &key, int defVal) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return defVal;
    size_t col = json.find(':', pos + needle.size());
    if (col == std::string::npos) return defVal;
    size_t v = col + 1;
    while (v < json.size() && (json[v] == ' ' || json[v] == '\t' || json[v] == '\r' || json[v] == '\n')) ++v;
    if (v >= json.size()) return defVal;
    if (json[v] == '-' || std::isdigit(static_cast<unsigned char>(json[v]))) {
        return std::atoi(json.c_str() + v);
    }
    return defVal;
}

inline bool extractJsonBool(const std::string &json, const std::string &key, bool defVal) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return defVal;
    size_t col = json.find(':', pos + needle.size());
    if (col == std::string::npos) return defVal;
    size_t v = col + 1;
    while (v < json.size() && (json[v] == ' ' || json[v] == '\t' || json[v] == '\r' || json[v] == '\n')) ++v;
    if (json.compare(v, 4, "true") == 0 || json.compare(v, 1, "1") == 0) return true;
    if (json.compare(v, 5, "false") == 0 || json.compare(v, 1, "0") == 0) return false;
    return defVal;
}

// System config (/userdata/cfg/sys_config.conf) reader & atomic writer
constexpr const char *kPrimarySysCfg = "/userdata/cfg/sys_config.conf";
constexpr const char *kFallbackSysCfg = "/tmp/openfalcon_sys_config.conf";

inline std::string readSysCfg(const std::string &key, const std::string &defVal = "") {
    for (const char *path : {kPrimarySysCfg, kFallbackSysCfg}) {
        std::ifstream ifs(path);
        if (!ifs) continue;
        std::string ln;
        while (std::getline(ifs, ln)) {
            size_t eq = ln.find('=');
            if (eq == std::string::npos) continue;
            if (trimStr(ln.substr(0, eq)) == key) {
                std::string val = trimStr(ln.substr(eq + 1));
                if (!val.empty()) return val;
            }
        }
    }
    return defVal;
}

inline bool writeSysCfg(const std::string &key, const std::string &val) {
    auto writeOne = [&](const char *cfgPath) -> bool {
        std::vector<std::pair<std::string, std::string>> entries;
        {
            std::ifstream ifs(cfgPath);
            if (ifs) {
                std::string ln;
                while (std::getline(ifs, ln)) {
                    size_t eq = ln.find('=');
                    if (eq == std::string::npos) continue;
                    std::string k = trimStr(ln.substr(0, eq));
                    std::string v = trimStr(ln.substr(eq + 1));
                    if (k.empty() || k[0] == '-') continue;
                    bool upd = false;
                    for (auto &kv : entries) {
                        if (kv.first == k) { kv.second = v; upd = true; break; }
                    }
                    if (!upd) entries.emplace_back(k, v);
                }
            }
        }
        bool found = false;
        for (auto &kv : entries) {
            if (kv.first == key) { kv.second = val; found = true; break; }
        }
        if (!found) entries.emplace_back(key, val);

        std::string tmp = std::string(cfgPath) + ".aid." + std::to_string(getpid());
        FILE *fp = fopen(tmp.c_str(), "wb");
        if (!fp) return false;
        for (const auto &kv : entries) {
            fprintf(fp, "%s=%s\n", kv.first.c_str(), kv.second.c_str());
        }
        fflush(fp);
        fsync(fileno(fp));
        fclose(fp);
        chmod(tmp.c_str(), 0644);
        if (rename(tmp.c_str(), cfgPath) != 0) {
            unlink(tmp.c_str());
            return false;
        }
        return true;
    };
    mkdir("/userdata", 0755);
    mkdir("/userdata/cfg", 0755);
    if (writeOne(kPrimarySysCfg)) return true;
    return writeOne(kFallbackSysCfg);
}

enum class GripHand : uint8_t {
    Left = 0,
    Right = 1
};

inline GripHand querySystemGripHand() {
    if (const char *env = getenv("OPENFALCON_GRIP_HAND")) {
        if (env[0]) {
            std::string s = toLowerAscii(trimStr(env));
            if (s == "left" || s == "0") return GripHand::Left;
            if (s == "right" || s == "1") return GripHand::Right;
        }
    }
    std::string v = toLowerAscii(readSysCfg("grip_hand", readSysCfg("hand_mode", "right")));
    return (v == "left" || v == "0" || v == "left_hand") ? GripHand::Left : GripHand::Right;
}

inline const char *gripHandStr(GripHand h) {
    return h == GripHand::Left ? "left" : "right";
}

struct GrayImage {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> data; // row-major width * height, 0=black .. 255=white

    bool empty() const { return width <= 0 || height <= 0 || data.size() < static_cast<size_t>(width) * height; }
};

struct RgbImage {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> data; // row-major width * height * 3 (R, G, B)

    bool empty() const { return width <= 0 || height <= 0 || data.size() < static_cast<size_t>(width) * height * 3; }
};

struct ModelManifest {
    std::string id;
    std::string name;
    std::string task;     // "ocr" or "asr"
    std::string backend;  // "onnx", "mnn", "rknn"
    std::string engine;   // "ppocr_ctc", "sense_voice", "paraformer", "transducer", "whisper", ...
    std::string dir;      // absolute directory path
    std::string rawJson;
};

struct OcrLineResult {
    std::string text;
    float score = 0.0f;
    int x = 0, y = 0, w = 0, h = 0;
};

struct OcrOutput {
    bool ok = false;
    std::string text;
    float confidence = 0.0f;
    int64_t elapsedMs = 0;
    std::string modelId;
    std::string error;
    std::vector<OcrLineResult> lines;
};

struct AsrOutput {
    bool ok = false;
    std::string text;
    std::string lang;
    double durationSec = 0.0;
    int64_t elapsedMs = 0;
    std::string modelId;
    std::string wavPath;
    std::string error;
};

bool loadImageRgb(const std::string &path, RgbImage &out);
bool saveGrayPng(const std::string &path, const GrayImage &img);
RgbImage grayToRgb(const GrayImage &g);
GrayImage rgbToGray(const RgbImage &rgb);
RgbImage rotateRgb180(const RgbImage &in);
GrayImage rotateGray180(const GrayImage &in);

} // namespace openpen_ai
