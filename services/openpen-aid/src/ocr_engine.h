// SPDX-License-Identifier: MIT
#pragma once

#include "openpen_ai/common.h"

#include <memory>
#include <mutex>

namespace openpen_ai {

class IOcrBackend {
public:
    virtual ~IOcrBackend() = default;
    virtual bool load(const ModelManifest &manifest, std::string &errOut) = 0;
    virtual OcrOutput recognize(const RgbImage &img, bool singleLineHint = false) = 0;
    virtual const ModelManifest &manifest() const = 0;
};

// Factory supporting runtime backend selection ("onnx" now; extensible to "mnn"/"rknn")
std::unique_ptr<IOcrBackend> createOcrBackend(const ModelManifest &manifest, std::string &errOut);

} // namespace openpen_ai
