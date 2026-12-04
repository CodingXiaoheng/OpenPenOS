// SPDX-License-Identifier: MIT
#pragma once

#include "openpen_ai/common.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

namespace openpen_ai {

struct ScanCalibCrop {
    int top = 72;
    int left = 72;
    int width = 568;
    int height = 336;
    std::string source = "default";
};

struct ScanStitchResult {
    bool ok = false;
    GrayImage image;
    std::string savedPngPath;
    GripHand gripHand = GripHand::Right;
    int capturedFrames = 0;
    int stitchedKeyframes = 0;
    int64_t durationMs = 0;
    std::string trigger; // "pen_tip" or "api"
    std::string error;
};

class ScanStitcher {
public:
    using StartCallback = std::function<void(const std::string &trigger, GripHand grip)>;
    using CompleteCallback = std::function<void(const ScanStitchResult &result)>;

    ScanStitcher();
    ~ScanStitcher();

    void setCallbacks(StartCallback onStart, CompleteCallback onComplete);
    void startHardwareMonitor();
    void stopAll();

    // Software triggers (for CLI / IPC testing or buttonless trigger)
    bool startManualScan(std::string &errOut);
    bool stopManualScan();
    bool isScanning() const { return mScanning.load(); }

    const ScanCalibCrop &calibration() const { return mCalib; }
    static void forceLedOff();

    // Offline / post-capture stitcher exposed for deterministic torture testing & benchmarking
    static GrayImage stitchCapturedFrames(const std::vector<GrayImage> &croppedFrames,
                                          GripHand grip,
                                          int *outKeyframes = nullptr);

private:
    ScanCalibCrop mCalib;
    StartCallback mOnStart;
    CompleteCallback mOnComplete;

    std::atomic<bool> mRunning{false};
    std::atomic<bool> mScanning{false};
    std::atomic<bool> mStopRequested{false};
    std::mutex mScanMtx;
    std::condition_variable mScanCv;
    std::thread mEvdevThread;
    std::thread mCaptureThread;

    void loadVendorCalibration();
    void evdevLoop();
    void beginScanSession(const std::string &trigger);
    void runCaptureSession(const std::string &trigger);
    static void setScanLed(bool on);
};

} // namespace openpen_ai
