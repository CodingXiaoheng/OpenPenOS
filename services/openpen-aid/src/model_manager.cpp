// SPDX-License-Identifier: MIT
#include "model_manager.h"

#include <dirent.h>

namespace openpen_ai {

namespace {

std::vector<std::string> candidateModelRoots() {
    std::vector<std::string> roots;
    if (const char *env = getenv("OPENPEN_MODEL_DIR")) {
        if (env[0] && dirExists(env)) roots.emplace_back(env);
    }
    for (const char *p : {"/userdata/models", "/mnt/userdisk/models", "/userdisk/models", "/usr/share/openpen-ai/models"}) {
        if (dirExists(p)) {
            bool dup = false;
            for (const auto &r : roots) {
                if (r == p) { dup = true; break; }
            }
            if (!dup) roots.emplace_back(p);
        }
    }
    return roots;
}

bool parseManifestFile(const std::string &taskDirName, const std::string &subDirName,
                       const std::string &dirPath, ModelManifest &out) {
    std::string jsonPath = dirPath + "/model.json";
    if (!fileExists(jsonPath)) return false;

    std::ifstream ifs(jsonPath);
    if (!ifs) return false;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    std::string raw = oss.str();
    if (raw.empty()) return false;

    out.rawJson = raw;
    out.dir = dirPath;
    out.id = extractJsonString(raw, "id", subDirName);
    out.name = extractJsonString(raw, "name", out.id);
    out.task = toLowerAscii(extractJsonString(raw, "task", taskDirName));
    out.backend = toLowerAscii(extractJsonString(raw, "backend", "onnx"));
    out.engine = toLowerAscii(extractJsonString(raw, "engine", out.task == "ocr" ? "ppocr_ctc" : "sense_voice"));
    return !out.id.empty() && (out.task == "ocr" || out.task == "asr");
}

} // namespace

void ModelManager::discoverModels() {
    std::lock_guard<std::mutex> lk(mCatalogMtx);
    mCatalog.clear();

    auto roots = candidateModelRoots();
    for (const auto &root : roots) {
        for (const char *task : {"ocr", "asr"}) {
            std::string taskDir = root + "/" + task;
            DIR *d = opendir(taskDir.c_str());
            if (!d) continue;
            struct dirent *ent = nullptr;
            while ((ent = readdir(d)) != nullptr) {
                if (ent->d_name[0] == '.') continue;
                std::string mdir = taskDir + "/" + ent->d_name;
                if (!dirExists(mdir)) continue;
                ModelManifest m;
                if (!parseManifestFile(task, ent->d_name, mdir, m)) continue;

                bool exists = false;
                for (const auto &ex : mCatalog) {
                    if (ex.task == m.task && ex.id == m.id) { exists = true; break; }
                }
                if (!exists) {
                    mCatalog.push_back(std::move(m));
                }
            }
            closedir(d);
        }
    }

    // Sort deterministically by task then id
    std::sort(mCatalog.begin(), mCatalog.end(), [](const ModelManifest &a, const ModelManifest &b) {
        if (a.task != b.task) return a.task < b.task;
        return a.id < b.id;
    });

    std::string cfgOcr = readSysCfg("ocr_model", "ppocrv5-mobile");
    std::string cfgAsr = readSysCfg("asr_model", "sense-voice-zh-en-ja-ko-yue");

    auto pickValid = [&](const std::string &task, const std::string &preferred) -> std::string {
        for (const auto &m : mCatalog) {
            if (m.task == task && m.id == preferred) return m.id;
        }
        for (const auto &m : mCatalog) {
            if (m.task == task) return m.id;
        }
        return preferred;
    };

    if (mDesiredOcrId.empty()) mDesiredOcrId = pickValid("ocr", cfgOcr);
    else mDesiredOcrId = pickValid("ocr", mDesiredOcrId);

    if (mDesiredAsrId.empty()) mDesiredAsrId = pickValid("asr", cfgAsr);
    else mDesiredAsrId = pickValid("asr", mDesiredAsrId);

    fprintf(stderr, "[openpen-aid] discovered %zu model(s) (active ocr='%s', asr='%s')\n",
            mCatalog.size(), mDesiredOcrId.c_str(), mDesiredAsrId.c_str());
}

bool ModelManager::loadInitialModels(bool lazyAsr, std::string &warnOut) {
    discoverModels();
    std::ostringstream warns;

    {
        std::lock_guard<std::mutex> lk(mOcrMtx);
        std::string err;
        if (!ensureOcrLoadedLocked(err) && !err.empty()) {
            warns << "OCR: " << err << "; ";
        }
    }

    if (!lazyAsr) {
        std::lock_guard<std::mutex> lk(mAsrMtx);
        std::string err;
        if (!ensureAsrLoadedLocked(err) && !err.empty()) {
            warns << "ASR: " << err << "; ";
        }
    }

    warnOut = warns.str();
    return warnOut.empty();
}

std::vector<ModelManifest> ModelManager::listModels(const std::string &taskFilter) const {
    std::lock_guard<std::mutex> lk(mCatalogMtx);
    if (taskFilter.empty()) return mCatalog;
    std::string tf = toLowerAscii(taskFilter);
    std::vector<ModelManifest> out;
    for (const auto &m : mCatalog) {
        if (m.task == tf) out.push_back(m);
    }
    return out;
}

std::string ModelManager::activeModelId(const std::string &task) const {
    std::lock_guard<std::mutex> lk(mCatalogMtx);
    return toLowerAscii(task) == "ocr" ? mDesiredOcrId : mDesiredAsrId;
}

ModelManifest ModelManager::activeManifest(const std::string &task) const {
    ModelManifest m;
    std::string t = toLowerAscii(task);
    std::string id = activeModelId(t);
    findManifest(t, id, m);
    return m;
}

bool ModelManager::isLoaded(const std::string &task) const {
    if (toLowerAscii(task) == "ocr") {
        std::lock_guard<std::mutex> lk(mOcrMtx);
        return mOcr != nullptr;
    }
    std::lock_guard<std::mutex> lk(mAsrMtx);
    return mAsr != nullptr;
}

bool ModelManager::findManifest(const std::string &task, const std::string &id, ModelManifest &out) const {
    std::lock_guard<std::mutex> lk(mCatalogMtx);
    for (const auto &m : mCatalog) {
        if (m.task == task && m.id == id) {
            out = m;
            return true;
        }
    }
    return false;
}

bool ModelManager::ensureOcrLoadedLocked(std::string &errOut) {
    std::string targetId = activeModelId("ocr");
    if (mOcr && mOcr->manifest().id == targetId) return true;

    ModelManifest manifest;
    if (!findManifest("ocr", targetId, manifest)) {
        errOut = "OCR model '" + targetId + "' not found in /userdata/models/ocr";
        return false;
    }
    mOcr.reset();
    int64_t t0 = monotonicMs();
    mOcr = createOcrBackend(manifest, errOut);
    if (!mOcr) return false;
    fprintf(stderr, "[openpen-aid] loaded OCR model '%s' (%s/%s) in %lld ms\n",
            manifest.id.c_str(), manifest.backend.c_str(), manifest.engine.c_str(),
            static_cast<long long>(monotonicMs() - t0));
    return true;
}

bool ModelManager::ensureAsrLoadedLocked(std::string &errOut) {
    std::string targetId = activeModelId("asr");
    if (mAsr && mAsr->manifest().id == targetId) return true;

    ModelManifest manifest;
    if (!findManifest("asr", targetId, manifest)) {
        errOut = "ASR model '" + targetId + "' not found in /userdata/models/asr";
        return false;
    }
    mAsr.reset();
    int64_t t0 = monotonicMs();
    mAsr = createAsrBackend(manifest, errOut);
    if (!mAsr) return false;
    fprintf(stderr, "[openpen-aid] loaded ASR model '%s' (%s/%s) in %lld ms\n",
            manifest.id.c_str(), manifest.backend.c_str(), manifest.engine.c_str(),
            static_cast<long long>(monotonicMs() - t0));
    return true;
}

bool ModelManager::selectModel(const std::string &taskRaw, const std::string &modelId, std::string &errOut) {
    std::string task = toLowerAscii(trimStr(taskRaw));
    if (task != "ocr" && task != "asr") {
        errOut = "Invalid task '" + taskRaw + "' (expected 'ocr' or 'asr')";
        return false;
    }

    // Re-scan disk so newly dropped-in model folders work immediately without restarting openpen-aid!
    discoverModels();

    ModelManifest target;
    if (!findManifest(task, modelId, target)) {
        errOut = "Model '" + modelId + "' not found for task '" + task + "'";
        return false;
    }

    if (task == "ocr") {
        std::lock_guard<std::mutex> lk(mOcrMtx);
        if (mOcr && mOcr->manifest().id == modelId) {
            writeSysCfg("ocr_model", modelId);
            return true;
        }
        // Unload previous OCR sessions first before allocating new weights
        mOcr.reset();
        auto next = createOcrBackend(target, errOut);
        if (!next) {
            // Best-effort restore previous desired model if still valid
            std::string dummy;
            ensureOcrLoadedLocked(dummy);
            return false;
        }
        mOcr = std::move(next);
        {
            std::lock_guard<std::mutex> clk(mCatalogMtx);
            mDesiredOcrId = modelId;
        }
        writeSysCfg("ocr_model", modelId);
        return true;
    }

    std::lock_guard<std::mutex> lk(mAsrMtx);
    if (mAsr && mAsr->manifest().id == modelId) {
        writeSysCfg("asr_model", modelId);
        return true;
    }
    // Crucial on 968 MB RAM: unload old ~230 MB ASR weights before loading new ASR model!
    mAsr.reset();
    auto next = createAsrBackend(target, errOut);
    if (!next) {
        std::string dummy;
        ensureAsrLoadedLocked(dummy);
        return false;
    }
    mAsr = std::move(next);
    {
        std::lock_guard<std::mutex> clk(mCatalogMtx);
        mDesiredAsrId = modelId;
    }
    writeSysCfg("asr_model", modelId);
    return true;
}

OcrOutput ModelManager::runOcr(const RgbImage &img, bool singleLineHint) {
    std::lock_guard<std::mutex> lk(mOcrMtx);
    std::string err;
    if (!ensureOcrLoadedLocked(err)) {
        OcrOutput out;
        out.error = err;
        return out;
    }
    return mOcr->recognize(img, singleLineHint);
}

OcrOutput ModelManager::runOcrFile(const std::string &imagePath, bool singleLineHint) {
    RgbImage img;
    if (!loadImageRgb(imagePath, img)) {
        OcrOutput out;
        out.error = "Failed to read image file: " + imagePath;
        return out;
    }
    return runOcr(img, singleLineHint);
}

AsrOutput ModelManager::runAsrSamples(const float *samples, int32_t numSamples,
                                      int32_t sampleRate, const std::string &langHint) {
    std::lock_guard<std::mutex> lk(mAsrMtx);
    std::string err;
    if (!ensureAsrLoadedLocked(err)) {
        AsrOutput out;
        out.error = err;
        return out;
    }
    return mAsr->transcribeSamples(samples, numSamples, sampleRate, langHint);
}

AsrOutput ModelManager::runAsrWavFile(const std::string &wavPath, const std::string &langHint) {
    std::lock_guard<std::mutex> lk(mAsrMtx);
    std::string err;
    if (!ensureAsrLoadedLocked(err)) {
        AsrOutput out;
        out.error = err;
        return out;
    }
    return mAsr->transcribeWavFile(wavPath, langHint);
}

} // namespace openpen_ai
