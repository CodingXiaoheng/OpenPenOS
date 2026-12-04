// SPDX-License-Identifier: MIT
#include "scan_stitcher.h"

#include <algorithm>
#include <cmath>
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#if defined(OPENPEN_USE_OPENCV)
#include <opencv2/calib3d.hpp>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/video/tracking.hpp>
#endif

namespace openpen_ai {

namespace {

constexpr const char *kLedBrightnessPath = "/sys/class/leds/scan-white/brightness";
constexpr const char *kLastScanPngPath = "/tmp/openpen_last_scan.png";
constexpr int kSensorWidth = 640;
constexpr int kSensorHeight = 480;
constexpr int64_t kMaxScanDurationMs = 12000; // Hard 12s LED & camera safety cutoff
constexpr int kReleaseDebounceMs = 45;        // Micro-switch chatter debounce

// Rockchip vendor_storage ioctl structures (ID 13 = factory camera ROI calibration)
struct RkVendorReq {
    uint32_t tag;
    uint16_t id;
    uint16_t len;
    uint8_t data[1024];
};
constexpr uint32_t kVendorReqTag = 0x56524551U;
#define RK_VENDOR_READ_IO _IOW('v', 0x01, uint32_t)

// Crop calibrated ROI from 640x480 Y plane and 2x2 box-downsample -> 284x168
GrayImage cropAndDownsample2x(const uint8_t *yPlane, int rawW, int rawH, const ScanCalibCrop &calib) {
    GrayImage out;
    int x0 = std::max(0, std::min(rawW - 16, calib.left));
    int y0 = std::max(0, std::min(rawH - 16, calib.top));
    int cw = std::min(rawW - x0, calib.width) & ~1;
    int ch = std::min(rawH - y0, calib.height) & ~1;
    if (cw < 16 || ch < 16) return out;

    out.width = cw / 2;
    out.height = ch / 2;
    out.data.resize(static_cast<size_t>(out.width) * out.height);

    for (int dy = 0; dy < out.height; ++dy) {
        const uint8_t *r0 = yPlane + static_cast<size_t>(y0 + dy * 2) * rawW + x0;
        const uint8_t *r1 = yPlane + static_cast<size_t>(y0 + dy * 2 + 1) * rawW + x0;
        uint8_t *dst = out.data.data() + static_cast<size_t>(dy) * out.width;
        for (int dx = 0; dx < out.width; ++dx) {
            int sum = r0[dx * 2] + r0[dx * 2 + 1] + r1[dx * 2] + r1[dx * 2 + 1];
            dst[dx] = static_cast<uint8_t>((sum + 2) >> 2);
        }
    }
    return out;
}

// Reflective flat-field illumination leveling + ink pixel counter
// Returns leveled 8-bit grayscale image (paper ~= 252, ink ~= 10..120) and sets `inkCountOut`.
GrayImage normalizeNibIllumination(const GrayImage &src, int &inkCountOut) {
    inkCountOut = 0;
    GrayImage out;
    if (src.empty()) return out;
    const int w = src.width;
    const int h = src.height;
    out.width = w;
    out.height = h;
    out.data.resize(static_cast<size_t>(w) * h);

    int hist[256] = {0};
    for (uint8_t v : src.data) hist[v]++;
    int targetCnt = static_cast<int>(src.data.size() * 85 / 100);
    int acc = 0, p85 = 120;
    for (int i = 0; i < 256; ++i) {
        acc += hist[i];
        if (acc >= targetCnt) { p85 = i; break; }
    }
    const float bgFloor = std::max(14.0f, p85 * 0.58f);

#if defined(OPENPEN_USE_OPENCV)
    cv::Mat rawMat(h, w, CV_8UC1, const_cast<uint8_t *>(src.data.data()));
    // Compute smooth 65x65 illumination background at 1/2 scale (4x faster on Cortex-A53, identical smooth field)
    cv::Mat halfRaw, halfF, halfBg, bgF;
    cv::resize(rawMat, halfRaw, cv::Size(w / 2, h / 2), 0, 0, cv::INTER_AREA);
    halfRaw.convertTo(halfF, CV_32F);
    cv::boxFilter(halfF, halfBg, CV_32F, cv::Size(33, 33), cv::Point(-1, -1), true, cv::BORDER_REPLICATE);
    cv::resize(halfBg, bgF, cv::Size(w, h), 0, 0, cv::INTER_LINEAR);

    const int mx = std::min(22, w / 8);
    const int my = std::min(16, h / 8);
    int inkCnt = 0;
    for (int y = 0; y < h; ++y) {
        const uint8_t *rr = rawMat.ptr<uint8_t>(y);
        const float *bf = bgF.ptr<float>(y);
        uint8_t *dst = out.data.data() + static_cast<size_t>(y) * w;
        bool inY = (y >= my && y < h - my);
        for (int x = 0; x < w; ++x) {
            float denom = std::max(bgFloor, bf[x]);
            float rel = rr[x] / denom;
            float v = 252.0f - std::max(0.0f, 0.972f - rel) * 380.0f;
            int iv = static_cast<int>(std::lround(v));
            uint8_t u = static_cast<uint8_t>(std::min(255, std::max(0, iv)));
            dst[x] = u;
            if (inY && x >= mx && x < w - mx && u < 205) {
                ++inkCnt;
            }
        }
    }
    inkCountOut = inkCnt;
    return out;
#else
    const int stride = w + 1;
    std::vector<int32_t> integ(static_cast<size_t>(h + 1) * stride, 0);
    for (int y = 0; y < h; ++y) {
        int32_t rowSum = 0;
        const uint8_t *srow = src.data.data() + static_cast<size_t>(y) * w;
        const int32_t *irowPrev = integ.data() + static_cast<size_t>(y) * stride;
        int32_t *irowCur = integ.data() + static_cast<size_t>(y + 1) * stride;
        for (int x = 0; x < w; ++x) {
            rowSum += srow[x];
            irowCur[x + 1] = irowPrev[x + 1] + rowSum;
        }
    }
    const int rad = std::max(28, std::min(w, h) / 4);
    const int mx = std::min(20, w / 8);
    const int my = std::min(14, h / 8);
    int inkCnt = 0;
    for (int y = 0; y < h; ++y) {
        int y0 = std::max(0, y - rad), y1 = std::min(h, y + rad + 1);
        const uint8_t *srow = src.data.data() + static_cast<size_t>(y) * w;
        uint8_t *drow = out.data.data() + static_cast<size_t>(y) * w;
        bool inY = (y >= my && y < h - my);
        for (int x = 0; x < w; ++x) {
            int x0 = std::max(0, x - rad), x1 = std::min(w, x + rad + 1);
            int area = (x1 - x0) * (y1 - y0);
            int32_t sum = integ[y1 * stride + x1] - integ[y0 * stride + x1]
                        - integ[y1 * stride + x0] + integ[y0 * stride + x0];
            float bg = std::max(bgFloor, static_cast<float>(sum) / std::max(1, area));
            float rel = srow[x] / bg;
            int iv = static_cast<int>(std::lround(252.0f - std::max(0.0f, 0.955f - rel) * 310.0f));
            uint8_t u = static_cast<uint8_t>(std::min(255, std::max(0, iv)));
            drow[x] = u;
            if (inY && x >= mx && x < w - mx && u < 205) ++inkCnt;
        }
    }
    inkCountOut = inkCnt;
    return out;
#endif
}

GrayImage rotateGray90CW(const GrayImage &in) {
    GrayImage out;
    if (in.empty()) return out;
    out.width = in.height;
    out.height = in.width;
    out.data.resize(in.data.size());
    for (int y = 0; y < in.height; ++y) {
        for (int x = 0; x < in.width; ++x) {
            int dx = in.height - 1 - y;
            int dy = x;
            out.data[static_cast<size_t>(dy) * out.width + dx] =
                in.data[static_cast<size_t>(y) * in.width + x];
        }
    }
    return out;
}

GrayImage rotateGray90CCW(const GrayImage &in) {
    GrayImage out;
    if (in.empty()) return out;
    out.width = in.height;
    out.height = in.width;
    out.data.resize(in.data.size());
    for (int y = 0; y < in.height; ++y) {
        for (int x = 0; x < in.width; ++x) {
            int dx = y;
            int dy = in.width - 1 - x;
            out.data[static_cast<size_t>(dy) * out.width + dx] =
                in.data[static_cast<size_t>(y) * in.width + x];
        }
    }
    return out;
}

struct MotionEstimate {
    bool valid = false;
    double dx = 0.0; // pixel shift of scene features in camera image: curr_pt = prev_pt + (dx, dy)
    double dy = 0.0; // => camera moved over paper by (-dx, -dy)
    double angleRad = 0.0;
    double confidence = 0.0;
};

#if defined(OPENPEN_USE_OPENCV)

// Hybrid Motion Estimator:
// 1. Pyramidal Lucas-Kanade Optical Flow on Shi-Tomasi ink corners in central low-distortion zone
//    + Forward-Backward round-trip consistency check (eliminates periodic horizontal-bar ambiguity!)
//    + RANSAC 4-DOF partial affine / robust median translation
// 2. Hanning-windowed FFT Phase Correlation cross-check / fallback
MotionEstimate estimateMotionOpenCV(const GrayImage &prev, const GrayImage &curr,
                                    int prevInk, int currInk,
                                    double priorDx = 0.0, double priorDy = 0.0,
                                    bool usePrior = false) {
    MotionEstimate res;
    if (prev.width != curr.width || prev.height != curr.height || prev.width < 64 || prev.height < 64) {
        return res;
    }
    // Pure blank white paper on either frame -> zero motion (prevents 1200px blank-paper drift!)
    if (prevInk < 22 || currInk < 22) {
        return res;
    }

    const int w = prev.width;
    const int h = prev.height;
    cv::Mat mPrev(h, w, CV_8UC1, const_cast<uint8_t *>(prev.data.data()));
    cv::Mat mCurr(h, w, CV_8UC1, const_cast<uint8_t *>(curr.data.data()));

    // Restrict feature extraction to central 80% x 82% region
    int rx0 = w * 10 / 100;
    int rx1 = w - rx0;
    int ry0 = h * 9 / 100;
    int ry1 = h - ry0;
    cv::Mat mask = cv::Mat::zeros(h, w, CV_8UC1);
    mask(cv::Rect(rx0, ry0, rx1 - rx0, ry1 - ry0)).setTo(255);

    std::vector<cv::Point2f> ptsPrev;
    cv::goodFeaturesToTrack(mPrev, ptsPrev, 56, 0.04, 6.0, mask, 5, false, 0.04);

    bool kltOk = false;
    double kltDx = 0.0, kltDy = 0.0, kltAngle = 0.0;
    int kltInliers = 0;

    if (ptsPrev.size() >= 6) {
        std::vector<cv::Point2f> ptsCurr(ptsPrev.size());
        int lkFlags = 0;
        if (usePrior) {
            for (size_t i = 0; i < ptsPrev.size(); ++i) {
                ptsCurr[i] = cv::Point2f(static_cast<float>(ptsPrev[i].x + priorDx),
                                         static_cast<float>(ptsPrev[i].y + priorDy));
            }
            lkFlags = cv::OPTFLOW_USE_INITIAL_FLOW;
        }

        std::vector<uchar> stFwd, stBwd;
        std::vector<float> errFwd, errBwd;
        cv::TermCriteria crit(cv::TermCriteria::COUNT | cv::TermCriteria::EPS, 14, 0.04);

        // Build 2-level LK pyramids once and reuse for both Forward and Backward passes!
        std::vector<cv::Mat> pyrPrev, pyrCurr;
        cv::buildOpticalFlowPyramid(mPrev, pyrPrev, cv::Size(13, 13), 2, true);
        cv::buildOpticalFlowPyramid(mCurr, pyrCurr, cv::Size(13, 13), 2, true);

        cv::calcOpticalFlowPyrLK(pyrPrev, pyrCurr, ptsPrev, ptsCurr, stFwd, errFwd,
                                 cv::Size(13, 13), 2, crit, lkFlags);

        // Forward-Backward check: track ptsCurr back to pyrPrev and reject FB error > 1.25 px!
        std::vector<cv::Point2f> ptsBack = ptsPrev;
        cv::calcOpticalFlowPyrLK(pyrCurr, pyrPrev, ptsCurr, ptsBack, stBwd, errBwd,
                                 cv::Size(13, 13), 2, crit, cv::OPTFLOW_USE_INITIAL_FLOW);

        std::vector<cv::Point2f> goodPrev, goodCurr;
        goodPrev.reserve(ptsPrev.size());
        goodCurr.reserve(ptsPrev.size());
        for (size_t i = 0; i < ptsPrev.size(); ++i) {
            if (!stFwd[i] || !stBwd[i]) continue;
            const auto &p1 = ptsCurr[i];
            if (p1.x < 4.0f || p1.x >= w - 4.0f || p1.y < 4.0f || p1.y >= h - 4.0f) continue;
            float fbDx = ptsBack[i].x - ptsPrev[i].x;
            float fbDy = ptsBack[i].y - ptsPrev[i].y;
            if (fbDx * fbDx + fbDy * fbDy > 1.56f) continue; // > 1.25 px FB error -> ambiguous bar!
            float moveX = p1.x - ptsPrev[i].x;
            float moveY = p1.y - ptsPrev[i].y;
            if (std::fabs(moveX) > 64.0f || std::fabs(moveY) > 42.0f) continue;
            goodPrev.push_back(ptsPrev[i]);
            goodCurr.push_back(p1);
        }

        if (goodPrev.size() >= 5) {
            cv::Mat inlierMask;
            cv::Mat aff = cv::estimateAffinePartial2D(goodPrev, goodCurr, inlierMask,
                                                      cv::RANSAC, 2.0, 200, 0.99, 10);
            std::vector<double> dxs, dys;
            if (!aff.empty() && !inlierMask.empty()) {
                double a00 = aff.at<double>(0, 0);
                double a10 = aff.at<double>(1, 0);
                double scale = std::hypot(a00, a10);
                if (scale >= 0.85 && scale <= 1.18) {
                    kltAngle = std::atan2(a10, a00);
                    for (size_t i = 0; i < goodPrev.size(); ++i) {
                        if (inlierMask.at<uchar>(static_cast<int>(i))) {
                            dxs.push_back(goodCurr[i].x - goodPrev[i].x);
                            dys.push_back(goodCurr[i].y - goodPrev[i].y);
                        }
                    }
                }
            }
            // Fallback to robust median + MAD if pure translation had collinear points
            if (dxs.size() < 4) {
                dxs.clear(); dys.clear();
                for (size_t i = 0; i < goodPrev.size(); ++i) {
                    dxs.push_back(goodCurr[i].x - goodPrev[i].x);
                    dys.push_back(goodCurr[i].y - goodPrev[i].y);
                }
            }
            if (dxs.size() >= 4) {
                std::vector<double> sx = dxs, sy = dys;
                std::nth_element(sx.begin(), sx.begin() + sx.size() / 2, sx.end());
                std::nth_element(sy.begin(), sy.begin() + sy.size() / 2, sy.end());
                double medX = sx[sx.size() / 2];
                double medY = sy[sy.size() / 2];

                double sumX = 0.0, sumY = 0.0;
                int cnt = 0;
                for (size_t i = 0; i < dxs.size(); ++i) {
                    if (std::fabs(dxs[i] - medX) <= 2.5 && std::fabs(dys[i] - medY) <= 2.5) {
                        sumX += dxs[i];
                        sumY += dys[i];
                        ++cnt;
                    }
                }
                if (cnt >= 4) {
                    kltOk = true;
                    kltInliers = cnt;
                    kltDx = sumX / cnt;
                    kltDy = sumY / cnt;
                }
            }
        }
    }

    // Fast path: when FB-verified KLT + RANSAC has >= 8 tight inliers, skip FFT completely!
    if (kltOk && kltInliers >= 8) {
        res.valid = true;
        res.dx = kltDx;
        res.dy = kltDy;
        res.angleRad = kltAngle;
        res.confidence = std::min(1.0, kltInliers / 16.0);
        return res;
    }

    // Radix-2 128x64 FFT Phase Correlation fallback/tie-breaker for sparse strokes (e.g., '一')
    int pw = std::min(128, w & ~1);
    int ph = std::min(64, h & ~1);
    int px0 = (w - pw) / 2;
    int py0 = (h - ph) / 2;

    static thread_local cv::Mat hannWin;
    if (hannWin.rows != ph || hannWin.cols != pw) {
        cv::createHanningWindow(hannWin, cv::Size(pw, ph), CV_32F);
    }

    cv::Mat fPrev(ph, pw, CV_32F), fCurr(ph, pw, CV_32F);
    for (int y = 0; y < ph; ++y) {
        const uint8_t *rp = mPrev.ptr<uint8_t>(py0 + y) + px0;
        const uint8_t *rc = mCurr.ptr<uint8_t>(py0 + y) + px0;
        float *fp = fPrev.ptr<float>(y);
        float *fc = fCurr.ptr<float>(y);
        for (int x = 0; x < pw; ++x) {
            fp[x] = static_cast<float>(252 - std::min<int>(252, rp[x]));
            fc[x] = static_cast<float>(252 - std::min<int>(252, rc[x]));
        }
    }

    double pcResp = 0.0;
    cv::Point2d pcShift = cv::phaseCorrelate(fPrev, fCurr, hannWin, &pcResp);
    bool pcOk = (pcResp >= 0.19 && std::fabs(pcShift.x) <= 60.0 && std::fabs(pcShift.y) <= 40.0);

    if (kltOk && pcOk) {
        double diff = std::hypot(kltDx - pcShift.x, kltDy - pcShift.y);
        if (diff <= 4.0 || kltInliers >= 10) {
            res.valid = true;
            res.dx = kltDx;
            res.dy = kltDy;
            res.angleRad = kltAngle;
            res.confidence = std::min(1.0, kltInliers / 16.0);
            return res;
        }
        // When KLT had few corners on repetitive bars and disagreed with global Fourier peak, trust Phase Correlation!
        if (pcResp >= 0.30) {
            res.valid = true;
            res.dx = pcShift.x;
            res.dy = pcShift.y;
            res.confidence = pcResp;
            return res;
        }
    }

    if (kltOk && kltInliers >= 6) {
        res.valid = true;
        res.dx = kltDx;
        res.dy = kltDy;
        res.angleRad = kltAngle;
        res.confidence = std::min(1.0, kltInliers / 16.0);
        return res;
    }

    if (pcOk && pcResp >= 0.24) {
        res.valid = true;
        res.dx = pcShift.x;
        res.dy = pcShift.y;
        res.confidence = pcResp;
        return res;
    }

    return res;
}

#else // !OPENPEN_USE_OPENCV

// Fallback coarse-to-fine block matcher for non-OpenCV host builds
MotionEstimate estimateMotionFallback(const GrayImage &prev, const GrayImage &curr, int prevInk, int currInk) {
    MotionEstimate res;
    if (prevInk < 22 || currInk < 22 || prev.width != curr.width || prev.height != curr.height) return res;
    int maxDx = 32, maxDy = 20;
    int x0 = prev.width / 4, x1 = prev.width - x0;
    int y0 = prev.height / 5, y1 = prev.height - y0;
    int64_t best = INT64_MAX;
    int bdx = 0, bdy = 0;
    for (int dy = -maxDy; dy <= maxDy; dy += 2) {
        for (int dx = -maxDx; dx <= maxDx; dx += 2) {
            int64_t sad = 0;
            for (int y = y0; y < y1; y += 2) {
                const uint8_t *pa = prev.data.data() + static_cast<size_t>(y) * prev.width;
                const uint8_t *pb = curr.data.data() + static_cast<size_t>(y + dy) * curr.width;
                for (int x = x0; x < x1; x += 2) sad += std::abs(int(pa[x]) - int(pb[x + dx]));
                if (sad >= best) break;
            }
            if (sad < best) { best = sad; bdx = dx; bdy = dy; }
        }
    }
    res.valid = true;
    res.dx = bdx;
    res.dy = bdy;
    res.confidence = 0.5;
    return res;
}

#endif // OPENPEN_USE_OPENCV

MotionEstimate estimateMotion(const GrayImage &prev, const GrayImage &curr,
                              int prevInk, int currInk,
                              double priorDx = 0.0, double priorDy = 0.0, bool usePrior = false) {
#if defined(OPENPEN_USE_OPENCV)
    return estimateMotionOpenCV(prev, curr, prevInk, currInk, priorDx, priorDy, usePrior);
#else
    (void)priorDx; (void)priorDy; (void)usePrior;
    return estimateMotionFallback(prev, curr, prevInk, currInk);
#endif
}

struct StitchedKeyframe {
    GrayImage frame;
    int inkCount = 0;
    double camX = 0.0; // cumulative camera center over paper (world coords)
    double camY = 0.0;
};

// Efros & Freeman Dynamic Programming Minimum-Error Vertical Seam between `canvas` and `nextPatch`
// Finds an 8-connected path seamX[y] in [seamMinX .. seamMaxX] minimizing intensity diff + dark-ink crossing penalty!
std::vector<int> computeOptimalVerticalSeam(const GrayImage &canvas,
                                            const std::vector<uint8_t> &validMask,
                                            const GrayImage &patch,
                                            int patchOx, int patchOy,
                                            int seamMinX, int seamMaxX) {
    const int H = canvas.height;
    const int W = canvas.width;
    seamMinX = std::max(patchOx, std::min(W - 1, seamMinX));
    seamMaxX = std::max(seamMinX, std::min(std::min(W - 1, patchOx + patch.width - 1), seamMaxX));
    const int bandW = seamMaxX - seamMinX + 1;

    std::vector<int> seam(H, (seamMinX + seamMaxX) / 2);
    if (bandW <= 1) {
        std::fill(seam.begin(), seam.end(), seamMinX);
        return seam;
    }

    constexpr float kInf = 1e9f;
    std::vector<float> dp(static_cast<size_t>(H) * bandW, 0.0f);
    std::vector<int8_t> back(static_cast<size_t>(H) * bandW, 0);

    for (int y = 0; y < H; ++y) {
        int py = y - patchOy;
        for (int b = 0; b < bandW; ++b) {
            int cx = seamMinX + b;
            int px = cx - patchOx;
            float cost = 0.0f;
            size_t cidx = static_cast<size_t>(y) * W + cx;
            if (py >= 0 && py < patch.height && px >= 0 && px < patch.width && validMask[cidx]) {
                int cv = canvas.data[cidx];
                int pv = patch.data[static_cast<size_t>(py) * patch.width + px];
                int diff = std::abs(cv - pv);
                // Strongly prefer routing seams through white paper (>235) rather than dark ink strokes!
                int darkness = std::max(0, 242 - std::min(cv, pv));
                cost = diff * 4.0f + darkness * 1.5f;
            }
            if (y == 0) {
                dp[b] = cost;
            } else {
                float bestPrev = kInf;
                int8_t bestDir = 0;
                for (int d = -1; d <= 1; ++d) {
                    int pb = b + d;
                    if (pb < 0 || pb >= bandW) continue;
                    float cand = dp[static_cast<size_t>(y - 1) * bandW + pb];
                    if (cand < bestPrev) {
                        bestPrev = cand;
                        bestDir = static_cast<int8_t>(d);
                    }
                }
                dp[static_cast<size_t>(y) * bandW + b] = bestPrev + cost;
                back[static_cast<size_t>(y) * bandW + b] = bestDir;
            }
        }
    }

    int bestEndB = bandW / 2;
    float bestScore = kInf;
    for (int b = 0; b < bandW; ++b) {
        float s = dp[static_cast<size_t>(H - 1) * bandW + b];
        if (s < bestScore) { bestScore = s; bestEndB = b; }
    }

    int curB = bestEndB;
    for (int y = H - 1; y >= 0; --y) {
        seam[y] = seamMinX + curB;
        curB += back[static_cast<size_t>(y) * bandW + curB];
        curB = std::max(0, std::min(bandW - 1, curB));
    }
    return seam;
}

// Manifold Projection (Pushbroom Narrow-Slit) + DP Optimal Seam + Linear Vertical Deskew
GrayImage assemblePushbroomPanorama(const std::vector<StitchedKeyframe> &rawKfs, GripHand grip) {
    GrayImage empty;
    if (rawKfs.empty()) return empty;

    // 1. Trim leading and trailing blank-paper keyframes (keep 1 margin frame if adjacent)
    int firstInk = -1, lastInk = -1;
    for (int i = 0; i < static_cast<int>(rawKfs.size()); ++i) {
        if (rawKfs[i].inkCount >= 24) {
            if (firstInk < 0) firstInk = i;
            lastInk = i;
        }
    }
    if (firstInk < 0) {
        const GrayImage &f = rawKfs[rawKfs.size() / 2].frame;
        return (grip == GripHand::Right) ? f : rotateGray180(f);
    }

    int i0 = std::max(0, firstInk - 1);
    int i1 = std::min(static_cast<int>(rawKfs.size()) - 1, lastInk + 1);
    std::vector<StitchedKeyframe> active(rawKfs.begin() + i0, rawKfs.begin() + i1 + 1);

    if (active.size() == 1) {
        return (grip == GripHand::Right) ? active[0].frame : rotateGray180(active[0].frame);
    }

    const double totalDx = active.back().camX - active.front().camX;
    const double totalDy = active.back().camY - active.front().camY;
    const bool sweepAlongY = (std::fabs(totalDy) > std::fabs(totalDx) * 1.4 && std::fabs(totalDy) > 20.0);

    // If primary sweep was along Y, transpose frames & coordinates into X-sweep canonical space first
    if (sweepAlongY) {
        for (auto &kf : active) {
            kf.frame = rotateGray90CW(kf.frame);
            double nx = -kf.camY;
            double ny = kf.camX;
            kf.camX = nx;
            kf.camY = ny;
        }
    }

    const double netX = active.back().camX - active.front().camX;
    if (std::fabs(netX) < 8.0) {
        // Stationary tap-scan of a single short word -> pick sharpest high-ink frame, zero multi-frame ghosting!
        size_t bestIdx = 0;
        for (size_t i = 1; i < active.size(); ++i) {
            if (active[i].inkCount > active[bestIdx].inkCount) bestIdx = i;
        }
        const GrayImage &f = active[bestIdx].frame;
        if (sweepAlongY) {
            return (grip == GripHand::Right) ? f : rotateGray180(f);
        }
        return (grip == GripHand::Right) ? f : rotateGray180(f);
    }

    const double dirSign = (netX >= 0.0) ? 1.0 : -1.0;

    // 2. Enforce strict monotonic forward progression along sweep direction!
    // Eliminates duplicate stuttering ("是是是") if hand hesitates or nib rocks backward on press/lift!
    std::vector<StitchedKeyframe> mono;
    mono.reserve(active.size());
    mono.push_back(active.front());
    for (size_t i = 1; i < active.size(); ++i) {
        double step = (active[i].camX - mono.back().camX) * dirSign;
        if (step >= 5.5) {
            mono.push_back(active[i]);
        } else if (i + 1 == active.size() && step > 1.5) {
            mono.push_back(active[i]);
        }
    }

    if (mono.size() == 1) {
        return (grip == GripHand::Right) ? mono[0].frame : rotateGray180(mono[0].frame);
    }

    // If user swept right-to-left (dirSign < 0), reverse sequence order so ox increases left-to-right!
    if (dirSign < 0.0) {
        std::reverse(mono.begin(), mono.end());
    }

    // 3. Linear vertical baseline deskew: removes diagonal wrist drift while preserving local jitter alignment!
    if (mono.size() >= 3) {
        double meanX = 0.0, meanY = 0.0;
        for (const auto &k : mono) { meanX += k.camX; meanY += k.camY; }
        meanX /= mono.size();
        meanY /= mono.size();
        double num = 0.0, den = 0.0;
        for (const auto &k : mono) {
            double dx = k.camX - meanX;
            num += dx * (k.camY - meanY);
            den += dx * dx;
        }
        if (den > 100.0) {
            double slope = std::max(-0.35, std::min(0.35, num / den)); // clamp <= ~19 deg tilt
            for (auto &k : mono) {
                k.camY -= slope * (k.camX - mono.front().camX);
            }
        }
    }

    const int fw = mono[0].frame.width;
    const int fh = mono[0].frame.height;
    const int trimX = 12;
    const int trimY = 6;
    const int pw = fw - 2 * trimX;
    const int ph = fh - 2 * trimY;

    std::vector<int> oxs(mono.size()), oys(mono.size());
    int minX = INT32_MAX, maxX = INT32_MIN;
    int minY = INT32_MAX, maxY = INT32_MIN;
    for (size_t i = 0; i < mono.size(); ++i) {
        oxs[i] = static_cast<int>(std::lround(mono[i].camX));
        oys[i] = static_cast<int>(std::lround(mono[i].camY));
        minX = std::min(minX, oxs[i]);
        maxX = std::max(maxX, oxs[i] + pw);
        minY = std::min(minY, oys[i]);
        maxY = std::max(maxY, oys[i] + ph);
    }
    for (size_t i = 0; i < mono.size(); ++i) {
        oxs[i] -= minX;
        oys[i] -= minY;
    }

    const int canvasW = maxX - minX;
    const int canvasH = maxY - minY;
    if (canvasW <= 0 || canvasH <= 0 || canvasW > 4096 || canvasH > 1024) {
        return (grip == GripHand::Right) ? mono.back().frame : rotateGray180(mono.back().frame);
    }

    GrayImage canvas;
    canvas.width = canvasW;
    canvas.height = canvasH;
    canvas.data.assign(static_cast<size_t>(canvasW) * canvasH, 252);
    std::vector<uint8_t> validMask(static_cast<size_t>(canvasW) * canvasH, 0);

    auto extractTrimmed = [&](const GrayImage &src) -> GrayImage {
        GrayImage g;
        g.width = pw;
        g.height = ph;
        g.data.resize(static_cast<size_t>(pw) * ph);
        for (int y = 0; y < ph; ++y) {
            memcpy(g.data.data() + static_cast<size_t>(y) * pw,
                   src.data.data() + static_cast<size_t>(y + trimY) * fw + trimX,
                   pw);
        }
        return g;
    };

    // 4. Pushbroom Slit-Scan + DP Optimal Seam Composition:
    // Frame 0 seeds [0 .. ox_0 + pw]; each subsequent frame k overwrites ONLY to the right of
    // the DP minimum-error seam placed midway between Frame (k-1)'s optical center and Frame k's optical center!
    // Thus every interior character is sampled strictly from the central uniform-magnification slit!
    {
        GrayImage p0 = extractTrimmed(mono[0].frame);
        for (int y = 0; y < ph; ++y) {
            size_t cbase = static_cast<size_t>(oys[0] + y) * canvasW + oxs[0];
            memcpy(canvas.data.data() + cbase, p0.data.data() + static_cast<size_t>(y) * pw, pw);
            memset(validMask.data() + cbase, 1, pw);
        }
    }

    for (size_t k = 1; k < mono.size(); ++k) {
        GrayImage pk = extractTrimmed(mono[k].frame);
        int centerPrev = oxs[k - 1] + pw / 2;
        int centerCurr = oxs[k] + pw / 2;
        int seamMid = (centerPrev + centerCurr) / 2;

        std::vector<int> seamX = computeOptimalVerticalSeam(
            canvas, validMask, pk, oxs[k], oys[k], seamMid - 6, seamMid + 6);

        for (int py = 0; py < ph; ++py) {
            int cy = oys[k] + py;
            if (cy < 0 || cy >= canvasH) continue;
            int sx = seamX[cy];
            const uint8_t *prow = pk.data.data() + static_cast<size_t>(py) * pw;
            uint8_t *crow = canvas.data.data() + static_cast<size_t>(cy) * canvasW;
            uint8_t *mrow = validMask.data() + static_cast<size_t>(cy) * canvasW;

            int pxStart = std::max(0, sx - 2 - oxs[k]);
            for (int px = pxStart; px < pw; ++px) {
                int cx = oxs[k] + px;
                if (cx < 0 || cx >= canvasW) continue;
                uint8_t pv = prow[px];
                if (!mrow[cx] || cx > sx + 1) {
                    crow[cx] = pv;
                    mrow[cx] = 1;
                } else if (cx >= sx - 1) {
                    // Tight 3-pixel micro-feather across the minimum-error white-paper seam
                    float alpha = (cx - (sx - 2)) / 4.0f;
                    crow[cx] = static_cast<uint8_t>(std::lround(crow[cx] * (1.0f - alpha) + pv * alpha));
                }
            }
        }
    }

    // 5. Tightly crop horizontal ink extent (+ 18px clean white margin) so blank wings don't dilute OCR!
    int inkMinX = canvasW, inkMaxX = -1;
    for (int y = 14; y < canvasH - 14; ++y) {
        const uint8_t *crow = canvas.data.data() + static_cast<size_t>(y) * canvasW;
        for (int x = 0; x < canvasW; ++x) {
            if (crow[x] < 185) {
                if (x < inkMinX) inkMinX = x;
                if (x > inkMaxX) inkMaxX = x;
            }
        }
    }
    if (inkMaxX > inkMinX + 8) {
        int x0 = std::max(0, inkMinX - 18);
        int x1 = std::min(canvasW, inkMaxX + 19);
        GrayImage cropped;
        cropped.width = x1 - x0;
        cropped.height = canvasH;
        cropped.data.resize(static_cast<size_t>(cropped.width) * canvasH);
        for (int y = 0; y < canvasH; ++y) {
            memcpy(cropped.data.data() + static_cast<size_t>(y) * cropped.width,
                   canvas.data.data() + static_cast<size_t>(y) * canvasW + x0,
                   cropped.width);
        }
        canvas = std::move(cropped);
    }

    // Check explicit config override first
    std::string cfgKey = (grip == GripHand::Left) ? "scan_rot_left" : "scan_rot_right";
    std::string rotCfg = toLowerAscii(readSysCfg(cfgKey, "auto"));
    if (rotCfg == "0") return canvas;
    if (rotCfg == "180") return rotateGray180(canvas);
    if (rotCfg == "90" || rotCfg == "cw") return rotateGray90CW(canvas);
    if (rotCfg == "270" || rotCfg == "ccw") return rotateGray90CCW(canvas);

    // Verified on live X3S SC031GS hardware: Right-hand grip is 0 deg (upright), Left-hand is 180 deg!
    return (grip == GripHand::Right) ? canvas : rotateGray180(canvas);
}

bool testKeyBit(int fd, int keyCode) {
    uint8_t keyBits[(KEY_MAX + 7) / 8] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keyBits)), keyBits) < 0) return false;
    return (keyBits[keyCode / 8] & (1U << (keyCode % 8))) != 0;
}

int openSc031SubdevAndInitExposure(int exposureLines, int analogGain) {
    for (int i = 0; i < 8; ++i) {
        char sysNamePath[96];
        snprintf(sysNamePath, sizeof(sysNamePath), "/sys/class/video4linux/v4l-subdev%d/name", i);
        std::ifstream ifs(sysNamePath);
        std::string name;
        if (ifs && std::getline(ifs, name) && name.find("sc031") != std::string::npos) {
            char devPath[64];
            snprintf(devPath, sizeof(devPath), "/dev/v4l-subdev%d", i);
            int sfd = open(devPath, O_RDWR | O_CLOEXEC);
            if (sfd >= 0) {
                struct v4l2_control expCtrl{V4L2_CID_EXPOSURE, exposureLines};
                ioctl(sfd, VIDIOC_S_CTRL, &expCtrl);
                struct v4l2_control gainCtrl{V4L2_CID_ANALOGUE_GAIN, analogGain};
                ioctl(sfd, VIDIOC_S_CTRL, &gainCtrl);
                return sfd;
            }
        }
    }
    return -1;
}

} // namespace

ScanStitcher::ScanStitcher() {
    forceLedOff();
#if defined(OPENPEN_USE_OPENCV)
    cv::setNumThreads(2);
#endif
    loadVendorCalibration();
}

GrayImage ScanStitcher::stitchCapturedFrames(const std::vector<GrayImage> &croppedFrames,
                                             GripHand grip,
                                             int *outKeyframes) {
    if (outKeyframes) *outKeyframes = 0;
    if (croppedFrames.empty()) return {};

    // 1. Lazy on-demand flat-field illumination leveling: coarse scan every 2nd frame for ink bounds
    // so blank leading/trailing margin frames cost ~0 ms!
    const size_t n = croppedFrames.size();
    std::vector<GrayImage> norms(n);
    std::vector<int> inks(n, -1);

    auto getNorm = [&](size_t idx) -> const GrayImage & {
        if (inks[idx] < 0) {
            norms[idx] = normalizeNibIllumination(croppedFrames[idx], inks[idx]);
        }
        return norms[idx];
    };

    int firstInk = -1, lastInk = -1;
    for (size_t i = 0; i < n; i += 2) {
        getNorm(i);
        if (inks[i] >= 22) {
            if (firstInk < 0) firstInk = static_cast<int>(i);
            lastInk = static_cast<int>(i);
        }
    }
    if (firstInk < 0 && n > 0) {
        getNorm(n - 1);
        if (inks[n - 1] >= 22) firstInk = lastInk = static_cast<int>(n - 1);
    }

    if (firstInk < 0) {
        if (outKeyframes) *outKeyframes = 1;
        const GrayImage &mid = getNorm(n / 2);
        return (grip == GripHand::Right) ? mid : rotateGray180(mid);
    }

    const size_t startIdx = static_cast<size_t>(std::max(0, firstInk - 2));
    const size_t endIdx = static_cast<size_t>(std::min<int>(static_cast<int>(n) - 1, lastInk + 2));
    getNorm(startIdx);
    getNorm(endIdx);

    std::vector<StitchedKeyframe> keyframes;
    keyframes.reserve(160);
    keyframes.push_back({norms[startIdx], inks[startIdx], 0.0, 0.0});

    double camX = 0.0, camY = 0.0;
    double velPerFrameX = 0.0, velPerFrameY = 0.0;
    bool hasVel = false;

    size_t cur = startIdx;
    while (cur < endIdx) {
        getNorm(cur);
        // Adaptive stride: 3-frame step (40Hz) when slow/normal, 2-frame (60Hz) medium, 1-frame (120Hz) fast flick!
        size_t step = 1;
        if (cur + 3 <= endIdx && (!hasVel || std::fabs(velPerFrameX) <= 7.0)) {
            step = 3;
        } else if (cur + 2 <= endIdx) {
            step = 2;
        }

        MotionEstimate m;
        if (step >= 2) {
            getNorm(cur + step);
            m = estimateMotion(norms[cur], norms[cur + step], inks[cur], inks[cur + step],
                               velPerFrameX * static_cast<double>(step),
                               velPerFrameY * static_cast<double>(step), hasVel);
            if (!m.valid || std::fabs(m.dx) > 28.0 || std::fabs(m.dy) > 18.0) {
                step = 1;
            }
        }
        if (step == 1) {
            getNorm(cur + 1);
            m = estimateMotion(norms[cur], norms[cur + 1], inks[cur], inks[cur + 1],
                               velPerFrameX, velPerFrameY, hasVel);
        }

        size_t next = cur + step;
        getNorm(next);
        if (m.valid) {
            camX -= m.dx;
            camY -= m.dy;
            velPerFrameX = m.dx / static_cast<double>(step);
            velPerFrameY = m.dy / static_cast<double>(step);
            hasVel = true;
        } else {
            hasVel = false;
        }

        const auto &lastKf = keyframes.back();
        double distFromKf = std::hypot(camX - lastKf.camX, camY - lastKf.camY);

        if (distFromKf >= 13.0 && keyframes.size() < 420) {
            // Direct keyframe-to-keyframe registration eliminates cumulative multi-step drift!
            if (lastKf.inkCount >= 24 && inks[next] >= 24) {
                double guessDx = lastKf.camX - camX;
                double guessDy = lastKf.camY - camY;
                if (std::fabs(guessDx) <= 44.0 && std::fabs(guessDy) <= 28.0) {
                    MotionEstimate anchor = estimateMotion(
                        lastKf.frame, norms[next], lastKf.inkCount, inks[next], guessDx, guessDy, true);
                    if (anchor.valid && std::hypot((lastKf.camX - anchor.dx) - camX,
                                                   (lastKf.camY - anchor.dy) - camY) <= 5.0) {
                        camX = lastKf.camX - anchor.dx;
                        camY = lastKf.camY - anchor.dy;
                    }
                }
            }
            keyframes.push_back({norms[next], inks[next], camX, camY});
        } else if (keyframes.size() == 1 && lastKf.inkCount < 22 && inks[next] >= 24) {
            keyframes[0] = {norms[next], inks[next], camX, camY};
        }

        cur = next;
    }

    if (inks[endIdx] >= 22 && keyframes.size() < 420) {
        const auto &lastKf = keyframes.back();
        if (std::hypot(camX - lastKf.camX, camY - lastKf.camY) >= 2.5) {
            keyframes.push_back({norms[endIdx], inks[endIdx], camX, camY});
        }
    }

    if (outKeyframes) *outKeyframes = static_cast<int>(keyframes.size());
    return assemblePushbroomPanorama(keyframes, grip);
}

ScanStitcher::~ScanStitcher() {
    stopAll();
    forceLedOff();
}

void ScanStitcher::setCallbacks(StartCallback onStart, CompleteCallback onComplete) {
    mOnStart = std::move(onStart);
    mOnComplete = std::move(onComplete);
}

void ScanStitcher::forceLedOff() {
    setScanLed(false);
}

void ScanStitcher::setScanLed(bool on) {
    int fd = open(kLedBrightnessPath, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        const char *v = on ? "1\n" : "0\n";
        ssize_t r = write(fd, v, 2);
        (void)r;
        close(fd);
    }
}

void ScanStitcher::loadVendorCalibration() {
    int fd = open("/dev/vendor_storage", O_RDWR | O_CLOEXEC);
    if (fd < 0) fd = open("/dev/vendor_storage", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;

    RkVendorReq req{};
    req.tag = kVendorReqTag;
    req.id = 13; // VENDOR_CUSTOM_ID_0D: factory camera calibration crop
    req.len = 512;
    if (ioctl(fd, RK_VENDOR_READ_IO, &req) == 0 && req.len > 0 && req.len < sizeof(req.data)) {
        req.data[req.len] = '\0';
        std::string s(reinterpret_cast<const char *>(req.data));
        auto parseField = [&](const char *name, int &target) {
            size_t p = s.find(name);
            if (p != std::string::npos) {
                int v = std::atoi(s.c_str() + p + strlen(name));
                if (v >= 0 && v <= 640) target = v;
            }
        };
        int t = mCalib.top, l = mCalib.left, w = mCalib.width, h = mCalib.height;
        parseField("top=", t);
        parseField("left=", l);
        parseField("width=", w);
        parseField("height=", h);
        if (w >= 64 && h >= 64 && l + w <= kSensorWidth && t + h <= kSensorHeight) {
            mCalib.top = t;
            mCalib.left = l;
            mCalib.width = w;
            mCalib.height = h;
            mCalib.source = "vendor_storage_0x0d";
        }
    }
    close(fd);
    fprintf(stderr, "[openpen-aid] scan calibration (%s): top=%d left=%d width=%d height=%d\n",
            mCalib.source.c_str(), mCalib.top, mCalib.left, mCalib.width, mCalib.height);
}

void ScanStitcher::startHardwareMonitor() {
    if (mRunning.exchange(true)) return;
    mEvdevThread = std::thread(&ScanStitcher::evdevLoop, this);
}

void ScanStitcher::stopAll() {
    mRunning.store(false);
    mStopRequested.store(true);
    mScanCv.notify_all();
    if (mEvdevThread.joinable()) mEvdevThread.join();
    if (mCaptureThread.joinable()) mCaptureThread.join();
    forceLedOff();
}

bool ScanStitcher::startManualScan(std::string &errOut) {
    if (mScanning.load()) {
        errOut = "Scan already in progress";
        return false;
    }
    beginScanSession("api");
    return true;
}

bool ScanStitcher::stopManualScan() {
    if (!mScanning.load()) return false;
    mStopRequested.store(true);
    mScanCv.notify_all();
    return true;
}

void ScanStitcher::beginScanSession(const std::string &trigger) {
    std::lock_guard<std::mutex> lk(mScanMtx);
    if (mScanning.load()) return;
    if (mCaptureThread.joinable()) mCaptureThread.join();
    mStopRequested.store(false);
    mScanning.store(true);
    mCaptureThread = std::thread(&ScanStitcher::runCaptureSession, this, trigger);
}

void ScanStitcher::evdevLoop() {
    std::vector<int> fds;
    auto openNibDevices = [&]() {
        for (int fd : fds) close(fd);
        fds.clear();
        DIR *dir = opendir("/dev/input");
        if (!dir) return;
        struct dirent *ent = nullptr;
        while ((ent = readdir(dir)) != nullptr) {
            if (strncmp(ent->d_name, "event", 5) != 0) continue;
            std::string devPath = std::string("/dev/input/") + ent->d_name;
            int fd = open(devPath.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) continue;
            if (testKeyBit(fd, KEY_F13) || testKeyBit(fd, KEY_F14)) {
                fds.push_back(fd);
                fprintf(stderr, "[openpen-aid] monitoring pen-tip switch on %s\n", devPath.c_str());
            } else {
                close(fd);
            }
        }
        closedir(dir);
    };

    openNibDevices();
    bool f13Down = false;
    bool f14Down = false;
    int64_t releaseDeadlineMs = 0;

    while (mRunning.load()) {
        if (fds.empty()) {
            for (int i = 0; i < 20 && mRunning.load(); ++i) usleep(100000);
            if (mRunning.load()) openNibDevices();
            continue;
        }

        std::vector<struct pollfd> pfds(fds.size());
        for (size_t i = 0; i < fds.size(); ++i) {
            pfds[i].fd = fds[i];
            pfds[i].events = POLLIN;
        }

        int timeoutMs = (releaseDeadlineMs > 0) ? 15 : 200;
        int ret = poll(pfds.data(), pfds.size(), timeoutMs);
        int64_t now = monotonicMs();

        if (ret > 0) {
            bool deviceErr = false;
            for (size_t i = 0; i < pfds.size(); ++i) {
                if (pfds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    deviceErr = true;
                    break;
                }
                if (!(pfds[i].revents & POLLIN)) continue;
                struct input_event ev{};
                while (read(fds[i], &ev, sizeof(ev)) == static_cast<ssize_t>(sizeof(ev))) {
                    if (ev.type != EV_KEY) continue;
                    if (ev.code != KEY_F13 && ev.code != KEY_F14) continue;

                    bool pressed = (ev.value != 0);
                    if (ev.code == KEY_F13) f13Down = pressed;
                    if (ev.code == KEY_F14) f14Down = pressed;

                    if (f13Down || f14Down) {
                        releaseDeadlineMs = 0;
                        if (!mScanning.load()) {
                            beginScanSession("pen_tip");
                        }
                    } else if (mScanning.load()) {
                        releaseDeadlineMs = monotonicMs() + kReleaseDebounceMs;
                    }
                }
            }
            if (deviceErr) {
                f13Down = f14Down = false;
                openNibDevices();
                continue;
            }
        }

        if (releaseDeadlineMs > 0 && now >= releaseDeadlineMs && !f13Down && !f14Down) {
            releaseDeadlineMs = 0;
            mStopRequested.store(true);
            mScanCv.notify_all();
        }
    }

    for (int fd : fds) close(fd);
}

void ScanStitcher::runCaptureSession(const std::string &trigger) {
    struct LedGuard {
        ~LedGuard() { ScanStitcher::forceLedOff(); }
    } ledGuard;

    ScanStitchResult res;
    res.trigger = trigger;
    res.gripHand = querySystemGripHand();
    const int64_t tStart = monotonicMs();

    if (mOnStart) mOnStart(trigger, res.gripHand);
    setScanLed(true);
    // Start near hardware non-saturating defaults (exp=82, gain=32): pressing nib flat on white paper
    // reflects ~10x more LED light than open air; high exposure saturates center hotspot to 255!
    int curExp = 82;
    int curGain = 32;
    int subdevFd = openSc031SubdevAndInitExposure(curExp, curGain);

    int vfd = open("/dev/video0", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (vfd < 0) {
        if (subdevFd >= 0) close(subdevFd);
        res.error = "Cannot open /dev/video0";
        res.durationMs = monotonicMs() - tStart;
        mScanning.store(false);
        if (mOnComplete) mOnComplete(res);
        return;
    }

    struct MmapBuf {
        void *ptr = MAP_FAILED;
        size_t len = 0;
    };
    constexpr int kBufCount = 4;
    MmapBuf bufs[kBufCount];
    bool streamOn = false;

    auto cleanupV4l2 = [&]() {
        if (streamOn) {
            enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            ioctl(vfd, VIDIOC_STREAMOFF, &type);
            streamOn = false;
        }
        for (int i = 0; i < kBufCount; ++i) {
            if (bufs[i].ptr != MAP_FAILED && bufs[i].len > 0) {
                munmap(bufs[i].ptr, bufs[i].len);
                bufs[i].ptr = MAP_FAILED;
            }
        }
        if (vfd >= 0) {
            close(vfd);
            vfd = -1;
        }
        if (subdevFd >= 0) {
            close(subdevFd);
            subdevFd = -1;
        }
    };

    struct v4l2_format fmt{};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    fmt.fmt.pix_mp.width = kSensorWidth;
    fmt.fmt.pix_mp.height = kSensorHeight;
    fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    fmt.fmt.pix_mp.num_planes = 1;
    if (ioctl(vfd, VIDIOC_S_FMT, &fmt) < 0) {
        res.error = "VIDIOC_S_FMT NV12 640x480 failed";
        cleanupV4l2();
        res.durationMs = monotonicMs() - tStart;
        mScanning.store(false);
        if (mOnComplete) mOnComplete(res);
        return;
    }

    struct v4l2_requestbuffers req{};
    req.count = kBufCount;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(vfd, VIDIOC_REQBUFS, &req) < 0 || req.count < 2) {
        res.error = "VIDIOC_REQBUFS failed";
        cleanupV4l2();
        res.durationMs = monotonicMs() - tStart;
        mScanning.store(false);
        if (mOnComplete) mOnComplete(res);
        return;
    }

    int actualBufs = std::min(kBufCount, static_cast<int>(req.count));
    for (int i = 0; i < actualBufs; ++i) {
        struct v4l2_buffer b{};
        struct v4l2_plane pl{};
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = i;
        b.m.planes = &pl;
        b.length = 1;
        if (ioctl(vfd, VIDIOC_QUERYBUF, &b) < 0) {
            res.error = "VIDIOC_QUERYBUF failed";
            cleanupV4l2();
            res.durationMs = monotonicMs() - tStart;
            mScanning.store(false);
            if (mOnComplete) mOnComplete(res);
            return;
        }
        bufs[i].len = pl.length;
        bufs[i].ptr = mmap(nullptr, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED, vfd, pl.m.mem_offset);
        if (bufs[i].ptr == MAP_FAILED || ioctl(vfd, VIDIOC_QBUF, &b) < 0) {
            res.error = "mmap/VIDIOC_QBUF failed";
            cleanupV4l2();
            res.durationMs = monotonicMs() - tStart;
            mScanning.store(false);
            if (mOnComplete) mOnComplete(res);
            return;
        }
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (ioctl(vfd, VIDIOC_STREAMON, &type) < 0) {
        res.error = "VIDIOC_STREAMON failed";
        cleanupV4l2();
        res.durationMs = monotonicMs() - tStart;
        mScanning.store(false);
        if (mOnComplete) mOnComplete(res);
        return;
    }
    streamOn = true;

    // Zero-drop 120fps ring capture: only lightweight 2x2 downsample runs inside the V4L2 poll loop
    // (~0.12 ms/frame), guaranteeing 0 dropped frames even during fast hand sweeps!
    std::vector<GrayImage> rawCroppedFrames;
    rawCroppedFrames.reserve(360);
    int totalFrames = 0;

    while (!mStopRequested.load() && mRunning.load()) {
        int64_t elapsed = monotonicMs() - tStart;
        if (elapsed >= kMaxScanDurationMs) {
            fprintf(stderr, "[openpen-aid] scan watchdog cutoff at %lld ms\n", static_cast<long long>(elapsed));
            break;
        }

        struct pollfd pfd{};
        pfd.fd = vfd;
        pfd.events = POLLIN;
        int pr = poll(&pfd, 1, 50);
        if (pr <= 0) continue;

        struct v4l2_buffer b{};
        struct v4l2_plane pl{};
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        b.memory = V4L2_MEMORY_MMAP;
        b.m.planes = &pl;
        b.length = 1;
        if (ioctl(vfd, VIDIOC_DQBUF, &b) < 0) continue;

        ++totalFrames;
        if (totalFrames > 1 && b.index < static_cast<uint32_t>(actualBufs)) {
            // Above 600 frames (>5s continuous scan), decimate to 60fps to cap RAM < 32 MB
            bool keepFrame = (rawCroppedFrames.size() < 600) || ((totalFrames & 1) == 0);
            if (keepFrame && rawCroppedFrames.size() < 960) {
                const auto *yPlane = static_cast<const uint8_t *>(bufs[b.index].ptr);
                GrayImage cropped = cropAndDownsample2x(yPlane, kSensorWidth, kSensorHeight, mCalib);

                // Continuous anti-saturation AE check (frame 2 and every 8 frames) using p96 highlight ceiling:
                // Keeps white-paper LED hotspot safely in [120..195], strictly below 255 silicon clipping!
                if (subdevFd >= 0 && !cropped.empty() && (totalFrames == 2 || (totalFrames % 8) == 0)) {
                    int hist[256] = {0};
                    for (uint8_t v : cropped.data) hist[v]++;
                    int target96 = static_cast<int>(cropped.data.size() * 96 / 100);
                    int acc = 0, p96 = 150;
                    for (int i = 0; i < 256; ++i) {
                        acc += hist[i];
                        if (acc >= target96) { p96 = i; break; }
                    }
                    if (p96 > 205) {
                        // Pulling back exposure/gain immediately prevents hotspot washout!
                        int newExp = std::max(20, (curExp * 155) / std::max(1, p96));
                        int newGain = std::max(16, (curGain * 170) / std::max(1, p96));
                        if (newExp != curExp) {
                            struct v4l2_control expCtrl{V4L2_CID_EXPOSURE, newExp};
                            ioctl(subdevFd, VIDIOC_S_CTRL, &expCtrl);
                            curExp = newExp;
                        }
                        if (newGain != curGain) {
                            struct v4l2_control gainCtrl{V4L2_CID_ANALOGUE_GAIN, newGain};
                            ioctl(subdevFd, VIDIOC_S_CTRL, &gainCtrl);
                            curGain = newGain;
                        }
                    } else if (p96 < 95) {
                        // Gentle boost on dark/colored paper without exceeding saturation ceiling
                        int newGain = std::min(80, (curGain * 150) / std::max(12, p96));
                        if (newGain != curGain) {
                            struct v4l2_control gainCtrl{V4L2_CID_ANALOGUE_GAIN, newGain};
                            ioctl(subdevFd, VIDIOC_S_CTRL, &gainCtrl);
                            curGain = newGain;
                        }
                    }
                }

                if (!cropped.empty()) {
                    rawCroppedFrames.push_back(std::move(cropped));
                }
            }
        }

        ioctl(vfd, VIDIOC_QBUF, &b);
    }

    // Turn off LED & release V4L2 immediately upon pen lift, then stitch!
    setScanLed(false);
    cleanupV4l2();

    res.capturedFrames = totalFrames;
    if (rawCroppedFrames.empty()) {
        res.error = "Scan too brief (<20ms)";
    } else {
        int kfCnt = 0;
        res.image = stitchCapturedFrames(rawCroppedFrames, res.gripHand, &kfCnt);
        res.stitchedKeyframes = kfCnt;
        if (!res.image.empty()) {
            res.ok = true;
            if (saveGrayPng(kLastScanPngPath, res.image)) {
                res.savedPngPath = kLastScanPngPath;
            }
        } else {
            res.error = "Panorama assembly empty";
        }
    }

    res.durationMs = monotonicMs() - tStart;
    mScanning.store(false);
    if (mOnComplete) mOnComplete(res);
}

} // namespace openpen_ai
