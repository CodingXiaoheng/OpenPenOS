// SPDX-License-Identifier: MIT
#include "ocr_engine.h"

#include <cmath>
#include <onnxruntime_c_api.h>

namespace openpen_ai {

namespace {

// Process-wide ONNX Runtime environment singleton (ORT recommends 1 OrtEnv per process)
struct SharedOrtRuntime {
    const OrtApi *api = nullptr;
    OrtEnv *env = nullptr;
    OrtMemoryInfo *cpuMem = nullptr;
    std::string initErr;

    static SharedOrtRuntime &instance() {
        static SharedOrtRuntime inst;
        return inst;
    }

private:
    SharedOrtRuntime() {
        const OrtApiBase *base = OrtGetApiBase();
        if (!base) {
            initErr = "OrtGetApiBase returned null";
            return;
        }
        // Request API v20 for wide compatibility across ORT 1.20..1.28+
        api = base->GetApi(20);
        if (!api) api = base->GetApi(ORT_API_VERSION);
        if (!api) {
            initErr = "OrtApiBase::GetApi failed";
            return;
        }
        OrtStatus *st = api->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "openpen-aid", &env);
        if (st) {
            initErr = api->GetErrorMessage(st);
            api->ReleaseStatus(st);
            env = nullptr;
            return;
        }
        st = api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &cpuMem);
        if (st) {
            initErr = api->GetErrorMessage(st);
            api->ReleaseStatus(st);
            cpuMem = nullptr;
        }
    }
};

RgbImage cropRgb(const RgbImage &img, int x, int y, int w, int h) {
    RgbImage out;
    if (img.empty()) return out;
    int x0 = std::max(0, x);
    int y0 = std::max(0, y);
    int x1 = std::min(img.width, x + w);
    int y1 = std::min(img.height, y + h);
    if (x1 <= x0 || y1 <= y0) return out;
    out.width = x1 - x0;
    out.height = y1 - y0;
    out.data.resize(static_cast<size_t>(out.width) * out.height * 3);
    for (int r = 0; r < out.height; ++r) {
        const uint8_t *src = img.data.data() + (static_cast<size_t>(y0 + r) * img.width + x0) * 3;
        uint8_t *dst = out.data.data() + static_cast<size_t>(r) * out.width * 3;
        memcpy(dst, src, static_cast<size_t>(out.width) * 3);
    }
    return out;
}

RgbImage resizeRgbBilinear(const RgbImage &src, int dstW, int dstH) {
    RgbImage dst;
    if (src.empty() || dstW <= 0 || dstH <= 0) return dst;
    dst.width = dstW;
    dst.height = dstH;
    dst.data.resize(static_cast<size_t>(dstW) * dstH * 3);
    const float scaleX = static_cast<float>(src.width) / dstW;
    const float scaleY = static_cast<float>(src.height) / dstH;

    for (int y = 0; y < dstH; ++y) {
        float fy = (y + 0.5f) * scaleY - 0.5f;
        int y0 = static_cast<int>(std::floor(fy));
        float wy = fy - y0;
        int y1 = std::min(src.height - 1, std::max(0, y0 + 1));
        y0 = std::min(src.height - 1, std::max(0, y0));

        uint8_t *outRow = dst.data.data() + static_cast<size_t>(y) * dstW * 3;
        const uint8_t *row0 = src.data.data() + static_cast<size_t>(y0) * src.width * 3;
        const uint8_t *row1 = src.data.data() + static_cast<size_t>(y1) * src.width * 3;

        for (int x = 0; x < dstW; ++x) {
            float fx = (x + 0.5f) * scaleX - 0.5f;
            int x0 = static_cast<int>(std::floor(fx));
            float wx = fx - x0;
            int x1 = std::min(src.width - 1, std::max(0, x0 + 1));
            x0 = std::min(src.width - 1, std::max(0, x0));

            for (int c = 0; c < 3; ++c) {
                float v00 = row0[x0 * 3 + c];
                float v01 = row0[x1 * 3 + c];
                float v10 = row1[x0 * 3 + c];
                float v11 = row1[x1 * 3 + c];
                float v0 = v00 + wx * (v01 - v00);
                float v1 = v10 + wx * (v11 - v10);
                int val = static_cast<int>(std::lround(v0 + wy * (v1 - v0)));
                outRow[x * 3 + c] = static_cast<uint8_t>(std::min(255, std::max(0, val)));
            }
        }
    }
    return dst;
}

// Trim excess uniform margin on a single-line pen scan while leaving comfortable padding
RgbImage trimLineMargins(const RgbImage &img) {
    if (img.empty() || img.width < 16 || img.height < 12) return img;
    GrayImage g = rgbToGray(img);

    // Estimate background luminance from top & bottom rows
    std::vector<uint8_t> borderSamples;
    borderSamples.reserve(img.width * 2);
    for (int x = 0; x < img.width; ++x) {
        borderSamples.push_back(g.data[x]);
        borderSamples.push_back(g.data[static_cast<size_t>(img.height - 1) * img.width + x]);
    }
    std::nth_element(borderSamples.begin(), borderSamples.begin() + borderSamples.size() / 2, borderSamples.end());
    int bg = borderSamples[borderSamples.size() / 2];

    int minX = img.width, maxX = -1, minY = img.height, maxY = -1;
    const int diffThresh = 28;
    for (int y = 0; y < img.height; ++y) {
        const uint8_t *row = g.data.data() + static_cast<size_t>(y) * img.width;
        int rowHits = 0;
        for (int x = 0; x < img.width; ++x) {
            if (std::abs(static_cast<int>(row[x]) - bg) >= diffThresh) {
                ++rowHits;
                if (x < minX) minX = x;
                if (x > maxX) maxX = x;
            }
        }
        if (rowHits >= 2) {
            if (y < minY) minY = y;
            if (y > maxY) maxY = y;
        }
    }
    if (maxX <= minX + 4 || maxY <= minY + 4) return img;
    int padY = std::max(6, (maxY - minY) / 5);
    int padX = std::max(10, (maxY - minY) / 3);
    int x0 = std::max(0, minX - padX);
    int y0 = std::max(0, minY - padY);
    int x1 = std::min(img.width, maxX + padX + 1);
    int y1 = std::min(img.height, maxY + padY + 1);
    return cropRgb(img, x0, y0, x1 - x0, y1 - y0);
}

struct DetBox {
    int x0, y0, x1, y1;
    float score;
};

class OnnxPpOcrEngine final : public IOcrBackend {
public:
    ~OnnxPpOcrEngine() override {
        unload();
    }

    const ModelManifest &manifest() const override { return mManifest; }

    bool load(const ModelManifest &manifest, std::string &errOut) override {
        std::lock_guard<std::mutex> lk(mMtx);
        unload();
        mManifest = manifest;

        auto &rt = SharedOrtRuntime::instance();
        if (!rt.api || !rt.env || !rt.cpuMem) {
            errOut = "ONNX Runtime init failed: " + rt.initErr;
            return false;
        }
        mApi = rt.api;

        std::string recRel = extractJsonString(manifest.rawJson, "rec", "rec.onnx");
        std::string detRel = extractJsonString(manifest.rawJson, "det", "det.onnx");
        std::string clsRel = extractJsonString(manifest.rawJson, "cls", "cls.onnx");
        std::string dictRel = extractJsonString(manifest.rawJson, "dict", "dict.txt");
        mInputHeight = std::max(32, extractJsonInt(manifest.rawJson, "input_height", 48));
        mThreads = std::max(1, std::min(4, extractJsonInt(manifest.rawJson, "num_threads", 3)));

        std::string recPath = manifest.dir + "/" + recRel;
        if (!fileExists(recPath)) {
            errOut = "Missing OCR recognition model: " + recPath;
            return false;
        }

        if (!openSession(recPath, mThreads, &mRecSess, mRecInName, mRecOutName, errOut)) {
            unload();
            return false;
        }

        // Load vocabulary from dict.txt or embedded 'character' metadata
        if (!loadDictionary(manifest.dir + "/" + dictRel, errOut)) {
            unload();
            return false;
        }

        std::string detPath = manifest.dir + "/" + detRel;
        if (!detRel.empty() && fileExists(detPath)) {
            std::string detErr;
            if (!openSession(detPath, mThreads, &mDetSess, mDetInName, mDetOutName, detErr)) {
                fprintf(stderr, "[openpen-aid] warning: det model skipped (%s)\n", detErr.c_str());
                mDetSess = nullptr;
            }
        }

        std::string clsPath = manifest.dir + "/" + clsRel;
        if (!clsRel.empty() && fileExists(clsPath)) {
            std::string clsErr;
            if (!openSession(clsPath, std::min(2, mThreads), &mClsSess, mClsInName, mClsOutName, clsErr)) {
                fprintf(stderr, "[openpen-aid] warning: cls model skipped (%s)\n", clsErr.c_str());
                mClsSess = nullptr;
            }
        }

        return true;
    }

    OcrOutput recognize(const RgbImage &img, bool singleLineHint) override {
        std::lock_guard<std::mutex> lk(mMtx);
        OcrOutput out;
        out.modelId = mManifest.id;
        int64_t t0 = monotonicMs();

        if (!mRecSess || img.empty()) {
            out.error = mRecSess ? "Empty input image" : "OCR model not loaded";
            return out;
        }

        // Single-line fast path for stitched pen-tip scans (or ultra-wide strips)
        bool treatAsLine = singleLineHint || !mDetSess ||
                           (img.height <= 140 && img.width >= img.height * 2);

        if (treatAsLine) {
            RgbImage trimmed = trimLineMargins(img);
            const RgbImage &src = trimmed.empty() ? img : trimmed;
            auto best = recognizeSingleLineWithAutoFlip(src);
            out.elapsedMs = monotonicMs() - t0;
            out.ok = true;
            out.text = best.first;
            out.confidence = best.second;
            if (!best.first.empty()) {
                out.lines.push_back({best.first, best.second, 0, 0, img.width, img.height});
            }
            return out;
        }

        // Multi-line detection + orientation classification + recognition
        std::vector<DetBox> boxes = detectTextLines(img);
        if (boxes.empty()) {
            // Fallback to full-image line recognition when image is already tightly cropped
            RgbImage trimmed = trimLineMargins(img);
            auto best = recognizeSingleLineWithAutoFlip(trimmed.empty() ? img : trimmed);
            out.elapsedMs = monotonicMs() - t0;
            out.ok = true;
            out.text = best.first;
            out.confidence = best.second;
            if (!best.first.empty()) {
                out.lines.push_back({best.first, best.second, 0, 0, img.width, img.height});
            }
            return out;
        }

        std::string combined;
        float scoreSum = 0.0f;
        int validLines = 0;

        for (const auto &b : boxes) {
            int bw = b.x1 - b.x0;
            int bh = b.y1 - b.y0;
            if (bw < 6 || bh < 6) continue;
            RgbImage crop = cropRgb(img, b.x0, b.y0, bw, bh);
            if (crop.empty()) continue;

            // Vertical text box transpose if significantly taller than wide
            if (crop.height > crop.width * 2 && crop.width < 96) {
                RgbImage rot;
                rot.width = crop.height;
                rot.height = crop.width;
                rot.data.resize(crop.data.size());
                for (int y = 0; y < crop.height; ++y) {
                    for (int x = 0; x < crop.width; ++x) {
                        int dx = y;
                        int dy = crop.width - 1 - x;
                        const uint8_t *sp = crop.data.data() + (static_cast<size_t>(y) * crop.width + x) * 3;
                        uint8_t *dp = rot.data.data() + (static_cast<size_t>(dy) * rot.width + dx) * 3;
                        dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
                    }
                }
                crop = std::move(rot);
            }

            auto res = recognizeSingleLineWithAutoFlip(crop);
            std::string lineTxt = trimStr(res.first);
            if (lineTxt.empty() || res.second < 0.25f) continue;

            if (!combined.empty()) combined += "\n";
            combined += lineTxt;
            scoreSum += res.second;
            ++validLines;
            out.lines.push_back({lineTxt, res.second, b.x0, b.y0, bw, bh});
        }

        out.elapsedMs = monotonicMs() - t0;
        out.ok = true;
        out.text = combined;
        out.confidence = validLines > 0 ? (scoreSum / validLines) : 0.0f;
        return out;
    }

private:
    std::mutex mMtx;
    ModelManifest mManifest;
    const OrtApi *mApi = nullptr;
    OrtSession *mRecSess = nullptr;
    OrtSession *mDetSess = nullptr;
    OrtSession *mClsSess = nullptr;
    std::string mRecInName, mRecOutName;
    std::string mDetInName, mDetOutName;
    std::string mClsInName, mClsOutName;
    std::vector<std::string> mVocab; // index 0 = CTC blank
    int mInputHeight = 48;
    int mThreads = 3;

    void unload() {
        if (mApi) {
            if (mRecSess) { mApi->ReleaseSession(mRecSess); mRecSess = nullptr; }
            if (mDetSess) { mApi->ReleaseSession(mDetSess); mDetSess = nullptr; }
            if (mClsSess) { mApi->ReleaseSession(mClsSess); mClsSess = nullptr; }
        }
        mVocab.clear();
    }

    bool openSession(const std::string &onnxPath, int threads, OrtSession **outSess,
                     std::string &inName, std::string &outName, std::string &errOut) {
        auto &rt = SharedOrtRuntime::instance();
        OrtSessionOptions *opts = nullptr;
        OrtStatus *st = mApi->CreateSessionOptions(&opts);
        if (st) {
            errOut = mApi->GetErrorMessage(st);
            mApi->ReleaseStatus(st);
            return false;
        }
        st = mApi->SetIntraOpNumThreads(opts, threads);
        if (st) mApi->ReleaseStatus(st);
        st = mApi->SetInterOpNumThreads(opts, 1);
        if (st) mApi->ReleaseStatus(st);
        st = mApi->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_ALL);
        if (st) mApi->ReleaseStatus(st);

        st = mApi->CreateSession(rt.env, onnxPath.c_str(), opts, outSess);
        mApi->ReleaseSessionOptions(opts);
        if (st) {
            errOut = "CreateSession(" + onnxPath + "): " + mApi->GetErrorMessage(st);
            mApi->ReleaseStatus(st);
            *outSess = nullptr;
            return false;
        }

        OrtAllocator *alloc = nullptr;
        st = mApi->GetAllocatorWithDefaultOptions(&alloc);
        if (st) mApi->ReleaseStatus(st);

        char *nm = nullptr;
        st = mApi->SessionGetInputName(*outSess, 0, alloc, &nm);
        if (st) {
            errOut = mApi->GetErrorMessage(st);
            mApi->ReleaseStatus(st);
            return false;
        }
        inName = nm ? nm : "x";
        if (nm) { st = mApi->AllocatorFree(alloc, nm); if (st) mApi->ReleaseStatus(st); }

        nm = nullptr;
        st = mApi->SessionGetOutputName(*outSess, 0, alloc, &nm);
        if (st) {
            errOut = mApi->GetErrorMessage(st);
            mApi->ReleaseStatus(st);
            return false;
        }
        outName = nm ? nm : "fetch_name_0";
        if (nm) { st = mApi->AllocatorFree(alloc, nm); if (st) mApi->ReleaseStatus(st); }
        return true;
    }

    bool loadDictionary(const std::string &dictPath, std::string &errOut) {
        mVocab.clear();
        mVocab.emplace_back(""); // index 0 = CTC blank

        bool loaded = false;
        if (fileExists(dictPath)) {
            std::ifstream ifs(dictPath);
            std::string ln;
            while (std::getline(ifs, ln)) {
                while (!ln.empty() && (ln.back() == '\r' || ln.back() == '\n')) ln.pop_back();
                if (!ln.empty()) mVocab.push_back(ln);
            }
            loaded = mVocab.size() > 10;
        }

        if (!loaded && mRecSess) {
            // Fallback to embedded ONNX metadata key 'character'
            OrtAllocator *alloc = nullptr;
            OrtStatus *st = mApi->GetAllocatorWithDefaultOptions(&alloc);
            if (st) mApi->ReleaseStatus(st);
            OrtModelMetadata *meta = nullptr;
            st = mApi->SessionGetModelMetadata(mRecSess, &meta);
            if (!st && meta) {
                char *val = nullptr;
                st = mApi->ModelMetadataLookupCustomMetadataMap(meta, alloc, "character", &val);
                if (!st && val) {
                    std::istringstream iss(val);
                    std::string ln;
                    while (std::getline(iss, ln)) {
                        while (!ln.empty() && (ln.back() == '\r' || ln.back() == '\n')) ln.pop_back();
                        if (!ln.empty()) mVocab.push_back(ln);
                    }
                    loaded = mVocab.size() > 10;
                    OrtStatus *s2 = mApi->AllocatorFree(alloc, val);
                    if (s2) mApi->ReleaseStatus(s2);
                } else if (st) {
                    mApi->ReleaseStatus(st);
                }
                mApi->ReleaseModelMetadata(meta);
            } else if (st) {
                mApi->ReleaseStatus(st);
            }
        }

        if (!loaded) {
            errOut = "Failed to load OCR character dictionary (" + dictPath + ")";
            return false;
        }
        // PP-OCR use_space_char=True appends ASCII space at the final index (vocab_size = dict_lines + 2)
        mVocab.emplace_back(" ");
        return true;
    }

    // Returns probability in [0, 1] that the line is upside-down (180 degrees)
    float classifyUpsideDownProb(const RgbImage &lineImg) {
        if (!mClsSess || lineImg.empty()) return 0.0f;
        constexpr int kClsH = 80;
        constexpr int kClsW = 160;
        int resizedW = std::min(kClsW, std::max(16, static_cast<int>(std::lround(
            static_cast<double>(lineImg.width) * kClsH / std::max(1, lineImg.height)))));
        RgbImage r = resizeRgbBilinear(lineImg, resizedW, kClsH);
        if (r.empty()) return 0.0f;

        std::vector<float> input(3 * kClsH * kClsW, 0.0f);
        const size_t plane = kClsH * kClsW;
        for (int y = 0; y < kClsH; ++y) {
            const uint8_t *row = r.data.data() + static_cast<size_t>(y) * resizedW * 3;
            for (int x = 0; x < resizedW; ++x) {
                // BGR order matching PaddleOCR cv2.imread
                input[0 * plane + y * kClsW + x] = row[x * 3 + 2] / 127.5f - 1.0f;
                input[1 * plane + y * kClsW + x] = row[x * 3 + 1] / 127.5f - 1.0f;
                input[2 * plane + y * kClsW + x] = row[x * 3 + 0] / 127.5f - 1.0f;
            }
        }

        int64_t inShape[4] = {1, 3, kClsH, kClsW};
        OrtValue *inTensor = nullptr;
        auto &rt = SharedOrtRuntime::instance();
        OrtStatus *st = mApi->CreateTensorWithDataAsOrtValue(
            rt.cpuMem, input.data(), input.size() * sizeof(float),
            inShape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &inTensor);
        if (st || !inTensor) {
            if (st) mApi->ReleaseStatus(st);
            return 0.0f;
        }

        const char *inNames[1] = {mClsInName.c_str()};
        const char *outNames[1] = {mClsOutName.c_str()};
        OrtValue *outTensor = nullptr;
        st = mApi->Run(mClsSess, nullptr, inNames, &inTensor, 1, outNames, 1, &outTensor);
        mApi->ReleaseValue(inTensor);
        if (st || !outTensor) {
            if (st) mApi->ReleaseStatus(st);
            return 0.0f;
        }

        float *probs = nullptr;
        st = mApi->GetTensorMutableData(outTensor, reinterpret_cast<void **>(&probs));
        float p180 = (!st && probs) ? probs[1] : 0.0f;
        if (st) mApi->ReleaseStatus(st);
        mApi->ReleaseValue(outTensor);
        return p180;
    }

    std::pair<std::string, float> recognizeSingleLineRaw(const RgbImage &lineImg) {
        if (lineImg.empty()) return {"", 0.0f};
        const int targetH = mInputHeight;
        int resizedW = static_cast<int>(std::lround(
            static_cast<double>(lineImg.width) * targetH / std::max(1, lineImg.height)));
        resizedW = std::max(32, std::min(1920, resizedW));
        int paddedW = std::max(targetH, resizedW + 8);

        RgbImage r = resizeRgbBilinear(lineImg, resizedW, targetH);
        if (r.empty()) return {"", 0.0f};

        // Pad right edge with right-border average pixel
        uint8_t padR = r.data[(resizedW - 1) * 3 + 0];
        uint8_t padG = r.data[(resizedW - 1) * 3 + 1];
        uint8_t padB = r.data[(resizedW - 1) * 3 + 2];
        float normB = padB / 127.5f - 1.0f;
        float normG = padG / 127.5f - 1.0f;
        float normR = padR / 127.5f - 1.0f;

        const size_t plane = static_cast<size_t>(targetH) * paddedW;
        std::vector<float> input(3 * plane, 0.0f);
        for (int y = 0; y < targetH; ++y) {
            const uint8_t *row = r.data.data() + static_cast<size_t>(y) * resizedW * 3;
            for (int x = 0; x < resizedW; ++x) {
                input[0 * plane + y * paddedW + x] = row[x * 3 + 2] / 127.5f - 1.0f;
                input[1 * plane + y * paddedW + x] = row[x * 3 + 1] / 127.5f - 1.0f;
                input[2 * plane + y * paddedW + x] = row[x * 3 + 0] / 127.5f - 1.0f;
            }
            for (int x = resizedW; x < paddedW; ++x) {
                input[0 * plane + y * paddedW + x] = normB;
                input[1 * plane + y * paddedW + x] = normG;
                input[2 * plane + y * paddedW + x] = normR;
            }
        }

        int64_t inShape[4] = {1, 3, targetH, paddedW};
        OrtValue *inTensor = nullptr;
        auto &rt = SharedOrtRuntime::instance();
        OrtStatus *st = mApi->CreateTensorWithDataAsOrtValue(
            rt.cpuMem, input.data(), input.size() * sizeof(float),
            inShape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &inTensor);
        if (st || !inTensor) {
            if (st) mApi->ReleaseStatus(st);
            return {"", 0.0f};
        }

        const char *inNames[1] = {mRecInName.c_str()};
        const char *outNames[1] = {mRecOutName.c_str()};
        OrtValue *outTensor = nullptr;
        st = mApi->Run(mRecSess, nullptr, inNames, &inTensor, 1, outNames, 1, &outTensor);
        mApi->ReleaseValue(inTensor);
        if (st || !outTensor) {
            if (st) mApi->ReleaseStatus(st);
            return {"", 0.0f};
        }

        OrtTensorTypeAndShapeInfo *sh = nullptr;
        st = mApi->GetTensorTypeAndShape(outTensor, &sh);
        size_t ndims = 0;
        if (!st && sh) {
            OrtStatus *s2 = mApi->GetDimensionsCount(sh, &ndims);
            if (s2) mApi->ReleaseStatus(s2);
        } else if (st) {
            mApi->ReleaseStatus(st);
        }
        if (ndims < 3) {
            if (sh) mApi->ReleaseTensorTypeAndShapeInfo(sh);
            mApi->ReleaseValue(outTensor);
            return {"", 0.0f};
        }
        std::vector<int64_t> dims(ndims, 0);
        st = mApi->GetDimensions(sh, dims.data(), ndims);
        if (st) mApi->ReleaseStatus(st);
        mApi->ReleaseTensorTypeAndShapeInfo(sh);

        const int timeSteps = static_cast<int>(dims[1]);
        const int vocabDim = static_cast<int>(dims[2]);
        float *logits = nullptr;
        st = mApi->GetTensorMutableData(outTensor, reinterpret_cast<void **>(&logits));
        if (st || !logits || timeSteps <= 0 || vocabDim <= 1) {
            if (st) mApi->ReleaseStatus(st);
            mApi->ReleaseValue(outTensor);
            return {"", 0.0f};
        }

        std::string text;
        float probSum = 0.0f;
        int tokenCount = 0;
        int prevIdx = 0;

        for (int t = 0; t < timeSteps; ++t) {
            const float *row = logits + static_cast<size_t>(t) * vocabDim;
            int bestIdx = 0;
            float bestVal = row[0];
            for (int v = 1; v < vocabDim; ++v) {
                if (row[v] > bestVal) {
                    bestVal = row[v];
                    bestIdx = v;
                }
            }

            // Convert raw logit to probability if custom model omitted final Softmax
            float prob = bestVal;
            if (bestVal > 1.01f || bestVal < 0.0f) {
                double sumExp = 0.0;
                for (int v = 0; v < vocabDim; ++v) {
                    sumExp += std::exp(static_cast<double>(row[v] - bestVal));
                }
                prob = sumExp > 0.0 ? static_cast<float>(1.0 / sumExp) : 0.0f;
            }

            if (bestIdx > 0 && bestIdx != prevIdx) {
                if (static_cast<size_t>(bestIdx) < mVocab.size()) {
                    text += mVocab[bestIdx];
                } else if (bestIdx == vocabDim - 1) {
                    text += " ";
                }
                probSum += prob;
                ++tokenCount;
            }
            prevIdx = bestIdx;
        }

        mApi->ReleaseValue(outTensor);
        text = trimStr(text);
        float avgConf = tokenCount > 0 ? (probSum / tokenCount) : 0.0f;
        return {text, avgConf};
    }

    std::pair<std::string, float> recognizeSingleLineWithAutoFlip(const RgbImage &lineImg) {
        float p180 = classifyUpsideDownProb(lineImg);
        if (p180 >= 0.72f) {
            RgbImage rot = rotateRgb180(lineImg);
            auto rFlip = recognizeSingleLineRaw(rot);
            if (p180 >= 0.90f || rFlip.second >= 0.80f) return rFlip;
            auto rOrig = recognizeSingleLineRaw(lineImg);
            return (rFlip.second >= rOrig.second) ? rFlip : rOrig;
        }

        auto rOrig = recognizeSingleLineRaw(lineImg);
        // If confidence is ambiguous (e.g. reverse-swept pen scan), verify 180-deg candidate
        if ((rOrig.first.empty() || rOrig.second < 0.65f) && p180 >= 0.25f) {
            RgbImage rot = rotateRgb180(lineImg);
            auto rFlip = recognizeSingleLineRaw(rot);
            if (!rFlip.first.empty() && rFlip.second > rOrig.second + 0.12f) {
                return rFlip;
            }
        }
        return rOrig;
    }

    std::vector<DetBox> detectTextLines(const RgbImage &img) {
        std::vector<DetBox> boxes;
        if (!mDetSess || img.empty()) return boxes;

        constexpr int kMaxSide = 960;
        double scale = 1.0;
        int maxSide = std::max(img.width, img.height);
        if (maxSide > kMaxSide) scale = static_cast<double>(kMaxSide) / maxSide;
        int detW = std::max(32, static_cast<int>(std::lround(img.width * scale / 32.0)) * 32);
        int detH = std::max(32, static_cast<int>(std::lround(img.height * scale / 32.0)) * 32);

        RgbImage resized = resizeRgbBilinear(img, detW, detH);
        if (resized.empty()) return boxes;

        // ImageNet BGR normalization used by PaddleOCR DBNet:
        // R=(r/255 - 0.485)/0.229, G=(g/255 - 0.456)/0.224, B=(b/255 - 0.406)/0.225
        const size_t plane = static_cast<size_t>(detH) * detW;
        std::vector<float> input(3 * plane);
        for (size_t i = 0; i < plane; ++i) {
            float r = resized.data[i * 3 + 0] / 255.0f;
            float g = resized.data[i * 3 + 1] / 255.0f;
            float b = resized.data[i * 3 + 2] / 255.0f;
            input[0 * plane + i] = (b - 0.406f) / 0.225f;
            input[1 * plane + i] = (g - 0.456f) / 0.224f;
            input[2 * plane + i] = (r - 0.485f) / 0.229f;
        }

        int64_t inShape[4] = {1, 3, detH, detW};
        OrtValue *inTensor = nullptr;
        auto &rt = SharedOrtRuntime::instance();
        OrtStatus *st = mApi->CreateTensorWithDataAsOrtValue(
            rt.cpuMem, input.data(), input.size() * sizeof(float),
            inShape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &inTensor);
        if (st || !inTensor) {
            if (st) mApi->ReleaseStatus(st);
            return boxes;
        }

        const char *inNames[1] = {mDetInName.c_str()};
        const char *outNames[1] = {mDetOutName.c_str()};
        OrtValue *outTensor = nullptr;
        st = mApi->Run(mDetSess, nullptr, inNames, &inTensor, 1, outNames, 1, &outTensor);
        mApi->ReleaseValue(inTensor);
        if (st || !outTensor) {
            if (st) mApi->ReleaseStatus(st);
            return boxes;
        }

        float *probMap = nullptr;
        st = mApi->GetTensorMutableData(outTensor, reinterpret_cast<void **>(&probMap));
        if (st || !probMap) {
            if (st) mApi->ReleaseStatus(st);
            mApi->ReleaseValue(outTensor);
            return boxes;
        }

        // Connected-component labeling on thresholded DB probability map
        constexpr float kBinThresh = 0.30f;
        constexpr float kBoxScoreThresh = 0.48f;
        std::vector<uint8_t> visited(plane, 0);
        std::vector<int> queue;
        queue.reserve(1024);

        const double sx = static_cast<double>(img.width) / detW;
        const double sy = static_cast<double>(img.height) / detH;

        for (int y = 0; y < detH; ++y) {
            for (int x = 0; x < detW; ++x) {
                size_t idx = static_cast<size_t>(y) * detW + x;
                if (visited[idx] || probMap[idx] < kBinThresh) continue;

                visited[idx] = 1;
                queue.clear();
                queue.push_back(static_cast<int>(idx));
                int minX = x, maxX = x, minY = y, maxY = y;
                double sumProb = 0.0;

                for (size_t qi = 0; qi < queue.size(); ++qi) {
                    int cur = queue[qi];
                    int cy = cur / detW;
                    int cx = cur % detW;
                    sumProb += probMap[cur];
                    if (cx < minX) minX = cx;
                    if (cx > maxX) maxX = cx;
                    if (cy < minY) minY = cy;
                    if (cy > maxY) maxY = cy;

                    for (int dy = -1; dy <= 1; ++dy) {
                        int ny = cy + dy;
                        if (ny < 0 || ny >= detH) continue;
                        for (int dx = -1; dx <= 1; ++dx) {
                            int nx = cx + dx;
                            if (nx < 0 || nx >= detW) continue;
                            size_t nidx = static_cast<size_t>(ny) * detW + nx;
                            if (!visited[nidx] && probMap[nidx] >= kBinThresh) {
                                visited[nidx] = 1;
                                queue.push_back(static_cast<int>(nidx));
                            }
                        }
                    }
                }

                int area = static_cast<int>(queue.size());
                float meanScore = static_cast<float>(sumProb / std::max(1, area));
                int bw = maxX - minX + 1;
                int bh = maxY - minY + 1;
                if (area < 14 || meanScore < kBoxScoreThresh || (bw < 3 && bh < 3)) continue;

                // DBNet unclip expansion (~1.5 ratio along minor axis)
                int minorSide = std::min(bw, bh);
                int padX = std::max(3, static_cast<int>(std::lround(minorSide * 0.70)));
                int padY = std::max(3, static_cast<int>(std::lround(minorSide * 0.65)));

                int ox0 = std::max(0, static_cast<int>(std::floor((minX - padX) * sx)));
                int oy0 = std::max(0, static_cast<int>(std::floor((minY - padY) * sy)));
                int ox1 = std::min(img.width, static_cast<int>(std::ceil((maxX + 1 + padX) * sx)));
                int oy1 = std::min(img.height, static_cast<int>(std::ceil((maxY + 1 + padY) * sy)));
                if (ox1 - ox0 >= 8 && oy1 - oy0 >= 8) {
                    boxes.push_back({ox0, oy0, ox1, oy1, meanScore});
                }
            }
        }

        mApi->ReleaseValue(outTensor);

        // Sort top-to-bottom, then left-to-right within the same visual line
        std::sort(boxes.begin(), boxes.end(), [](const DetBox &a, const DetBox &b) {
            int acy = (a.y0 + a.y1) / 2;
            int bcy = (b.y0 + b.y1) / 2;
            int minH = std::min(a.y1 - a.y0, b.y1 - b.y0);
            if (std::abs(acy - bcy) <= std::max(8, minH / 2)) {
                return a.x0 < b.x0;
            }
            return acy < bcy;
        });

        // Merge horizontally adjacent word fragments on the same horizontal text line
        std::vector<DetBox> merged;
        for (const auto &b : boxes) {
            if (!merged.empty()) {
                auto &prev = merged.back();
                int pH = prev.y1 - prev.y0;
                int bH = b.y1 - b.y0;
                bool bothHorizontal = (prev.x1 - prev.x0 >= pH) && (b.x1 - b.x0 >= bH);
                int overlapY = std::min(prev.y1, b.y1) - std::max(prev.y0, b.y0);
                int gapX = b.x0 - prev.x1;
                int maxGap = std::max(pH, bH);
                if (bothHorizontal && overlapY > std::min(pH, bH) / 2 && gapX <= maxGap) {
                    prev.x0 = std::min(prev.x0, b.x0);
                    prev.y0 = std::min(prev.y0, b.y0);
                    prev.x1 = std::max(prev.x1, b.x1);
                    prev.y1 = std::max(prev.y1, b.y1);
                    prev.score = std::max(prev.score, b.score);
                    continue;
                }
            }
            merged.push_back(b);
        }
        return merged;
    }
};

} // namespace

std::unique_ptr<IOcrBackend> createOcrBackend(const ModelManifest &manifest, std::string &errOut) {
    std::string backend = toLowerAscii(manifest.backend.empty() ? "onnx" : manifest.backend);
    if (backend == "onnx") {
        auto eng = std::make_unique<OnnxPpOcrEngine>();
        if (!eng->load(manifest, errOut)) return nullptr;
        return eng;
    }
    errOut = "Unsupported OCR backend '" + manifest.backend + "' (registered: onnx)";
    return nullptr;
}

} // namespace openpen_ai
