// SPDX-License-Identifier: MIT
#pragma once

#include "asr_engine.h"
#include "ocr_engine.h"

#include <mutex>

namespace openpen_ai {

class ModelManager {
public:
    ModelManager() = default;

    void discoverModels();
    bool loadInitialModels(bool lazyAsr, std::string &warnOut);

    std::vector<ModelManifest> listModels(const std::string &taskFilter = "") const;
    std::string activeModelId(const std::string &task) const;
    ModelManifest activeManifest(const std::string &task) const;
    bool isLoaded(const std::string &task) const;

    // Atomic hot-swap: unloads current backend for `task` first to stay well within RAM budget,
    // loads `modelId`, and persists selection to /userdata/cfg/sys_config.conf
    bool selectModel(const std::string &task, const std::string &modelId, std::string &errOut);

    OcrOutput runOcr(const RgbImage &img, bool singleLineHint);
    OcrOutput runOcrFile(const std::string &imagePath, bool singleLineHint);

    AsrOutput runAsrSamples(const float *samples, int32_t numSamples,
                            int32_t sampleRate, const std::string &langHint = "");
    AsrOutput runAsrWavFile(const std::string &wavPath, const std::string &langHint = "");

private:
    mutable std::mutex mCatalogMtx;
    std::vector<ModelManifest> mCatalog;
    std::string mDesiredOcrId;
    std::string mDesiredAsrId;

    mutable std::mutex mOcrMtx;
    std::unique_ptr<IOcrBackend> mOcr;

    mutable std::mutex mAsrMtx;
    std::unique_ptr<IAsrBackend> mAsr;

    bool findManifest(const std::string &task, const std::string &id, ModelManifest &out) const;
    bool ensureOcrLoadedLocked(std::string &errOut);
    bool ensureAsrLoadedLocked(std::string &errOut);
};

} // namespace openpen_ai
