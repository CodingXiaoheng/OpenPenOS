// SPDX-License-Identifier: MIT
#pragma once

#include "openpen_ai/common.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace openpen_ai {

class IAsrBackend {
public:
    virtual ~IAsrBackend() = default;
    virtual bool load(const ModelManifest &manifest, std::string &errOut) = 0;
    virtual AsrOutput transcribeSamples(const float *samples, int32_t numSamples,
                                        int32_t sampleRate, const std::string &langHint = "") = 0;
    virtual AsrOutput transcribeWavFile(const std::string &wavPath, const std::string &langHint = "") = 0;
    virtual const ModelManifest &manifest() const = 0;
};

std::unique_ptr<IAsrBackend> createAsrBackend(const ModelManifest &manifest, std::string &errOut);

class AsrRecorder {
public:
    using StateCallback = std::function<void(const std::string &event, const std::string &source,
                                             double durationSec, float rmsLevel)>;
    using ResultCallback = std::function<void(const std::string &source, const std::vector<float> &samples,
                                              int sampleRate, const std::string &savedWav, const std::string &err)>;

    AsrRecorder();
    ~AsrRecorder();

    void setCallbacks(StateCallback onState, ResultCallback onComplete);

    bool start(const std::string &source, std::string &errOut);
    bool stop();   // Stops recording and triggers ResultCallback with captured samples
    bool cancel(); // Stops recording and discards samples
    bool isRecording() const { return mRecording.load(); }
    std::string currentSource() const;
    double currentDurationSec() const;

private:
    StateCallback mOnState;
    ResultCallback mOnComplete;

    mutable std::mutex mMtx;
    std::atomic<bool> mRecording{false};
    std::atomic<bool> mStopFlag{false};
    std::atomic<bool> mCancelFlag{false};
    std::string mSource;
    int64_t mStartMs = 0;
    std::thread mRecThread;

    void recordLoop(std::string source);
};

} // namespace openpen_ai
