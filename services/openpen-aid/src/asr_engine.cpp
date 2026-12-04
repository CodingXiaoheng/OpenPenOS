// SPDX-License-Identifier: MIT
#include "asr_engine.h"

#include <alsa/asoundlib.h>
#include <cmath>
#include <sherpa-onnx/c-api/c-api.h>

namespace openpen_ai {

namespace {

constexpr int kTargetSampleRate = 16000;
constexpr int kMaxRecordSeconds = 60;
constexpr const char *kLastAsrWavPath = "/tmp/openpen_last_asr.wav";

std::string stripSenseVoiceTags(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        if (i + 1 < s.size() && s[i] == '<' && s[i + 1] == '|') {
            size_t end = s.find("|>", i + 2);
            if (end != std::string::npos) {
                i = end + 2;
                continue;
            }
        }
        out.push_back(s[i++]);
    }
    return trimStr(out);
}

// Gentle automatic gain normalization + leading/trailing dead-air trim for PDM mic audio
std::vector<float> preprocessMicSamples(const std::vector<float> &inRaw, int sampleRate) {
    if (inRaw.empty()) return {};

    // 1. Remove PDM DC offset first (MEMS PDM mics on SDI1 have a slight DC bias ~+8..+15 LSB)
    double meanSum = 0.0;
    for (float v : inRaw) meanSum += v;
    const float dcMean = static_cast<float>(meanSum / inRaw.size());

    std::vector<float> in(inRaw.size());
    float peak = 0.0f;
    for (size_t i = 0; i < inRaw.size(); ++i) {
        float v = inRaw[i] - dcMean;
        in[i] = v;
        float av = std::fabs(v);
        if (av > peak) peak = av;
    }

    // RK3562 SDI1 MEMS PDM mic raw 16-bit ambient floor is ~0.0006; speech at 20-40cm is ~0.003..0.12
    if (peak < 0.0010f) {
        return {};
    }

    // Estimate 20th-percentile background noise floor across 20ms windows
    const int win = std::max(160, sampleRate / 50);
    std::vector<float> winRms;
    winRms.reserve(in.size() / win + 1);
    for (int i = 0; i + win <= static_cast<int>(in.size()); i += win) {
        double e = 0.0;
        for (int j = 0; j < win; ++j) e += static_cast<double>(in[i + j]) * in[i + j];
        winRms.push_back(static_cast<float>(std::sqrt(e / win)));
    }
    if (winRms.empty()) return {};

    std::vector<float> sortedRms = winRms;
    size_t p20Idx = sortedRms.size() / 5;
    std::nth_element(sortedRms.begin(), sortedRms.begin() + p20Idx, sortedRms.end());
    float noiseFloor = std::max(0.00025f, sortedRms[p20Idx]);
    float maxRms = *std::max_element(winRms.begin(), winRms.end());

    // Reject pure room noise only if max RMS barely exceeds noise floor AND absolute level is tiny
    if (maxRms < noiseFloor * 1.9f && maxRms < 0.0025f) {
        return {};
    }

    float gain = 1.0f;
    if (peak < 0.60f) {
        gain = std::min(64.0f, 0.75f / std::max(0.0015f, peak));
    }

    std::vector<float> norm(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        float v = in[i] * gain;
        norm[i] = std::max(-0.98f, std::min(0.98f, v));
    }

    // Adaptive speech boundary trim relative to scaled noise floor
    const float scaledThresh = std::max(0.015f, std::min(0.06f, noiseFloor * gain * 2.2f));
    int firstSpeech = -1;
    int lastSpeech = -1;
    for (size_t wi = 0; wi < winRms.size(); ++wi) {
        if (winRms[wi] * gain >= scaledThresh) {
            int pos = static_cast<int>(wi) * win;
            if (firstSpeech < 0) firstSpeech = pos;
            lastSpeech = pos + win;
        }
    }
    if (firstSpeech < 0) return {};

    int pad = (sampleRate * 25) / 100; // 250ms context pad on each end
    int s0 = std::max(0, firstSpeech - pad);
    int s1 = std::min(static_cast<int>(norm.size()), lastSpeech + pad);
    if (s1 - s0 < sampleRate / 8) return {};
    return std::vector<float>(norm.begin() + s0, norm.begin() + s1);
}

class SherpaAsrBackend final : public IAsrBackend {
public:
    ~SherpaAsrBackend() override {
        unload();
    }

    const ModelManifest &manifest() const override { return mManifest; }

    bool load(const ModelManifest &manifest, std::string &errOut) override {
        std::lock_guard<std::mutex> lk(mMtx);
        unload();
        mManifest = manifest;

        std::string engine = toLowerAscii(manifest.engine.empty() ? "sense_voice" : manifest.engine);
        bool isOnline = extractJsonBool(manifest.rawJson, "streaming", false) ||
                        engine == "online_transducer" || engine == "online_paraformer" ||
                        engine == "online_zipformer2_ctc";

        std::string tokensRel = extractJsonString(manifest.rawJson, "tokens", "tokens.txt");
        std::string tokensPath = manifest.dir + "/" + tokensRel;
        if (!fileExists(tokensPath)) {
            errOut = "Missing ASR tokens file: " + tokensPath;
            return false;
        }

        std::string provider = extractJsonString(manifest.rawJson, "provider", "cpu");
        int threads = std::max(1, std::min(4, extractJsonInt(manifest.rawJson, "num_threads", 4)));
        std::string lang = extractJsonString(manifest.rawJson, "language", "auto");
        bool useItn = extractJsonBool(manifest.rawJson, "use_itn", true);
        std::string decodingMethod = extractJsonString(manifest.rawJson, "decoding_method", "greedy_search");
        std::string modelType = extractJsonString(manifest.rawJson, "model_type", "");
        std::string modelingUnit = extractJsonString(manifest.rawJson, "modeling_unit", "");
        std::string bpeVocabRel = extractJsonString(manifest.rawJson, "bpe_vocab", "");
        std::string bpeVocabPath = bpeVocabRel.empty() ? "" : (manifest.dir + "/" + bpeVocabRel);
        std::string ruleFstsRel = extractJsonString(manifest.rawJson, "rule_fsts", "");
        std::string ruleFstsPath = ruleFstsRel.empty() ? "" : (manifest.dir + "/" + ruleFstsRel);

        auto relPath = [&](const char *key, const char *defName = "") -> std::string {
            std::string r = extractJsonString(manifest.rawJson, key, defName);
            return r.empty() ? "" : (manifest.dir + "/" + r);
        };

        if (isOnline) {
            SherpaOnnxOnlineRecognizerConfig cfg{};
            memset(&cfg, 0, sizeof(cfg));
            cfg.feat_config.sample_rate = kTargetSampleRate;
            cfg.feat_config.feature_dim = 80;
            cfg.model_config.tokens = tokensPath.c_str();
            cfg.model_config.num_threads = threads;
            cfg.model_config.provider = provider.c_str();
            if (!modelType.empty()) cfg.model_config.model_type = modelType.c_str();
            if (!modelingUnit.empty()) cfg.model_config.modeling_unit = modelingUnit.c_str();
            if (!bpeVocabPath.empty() && fileExists(bpeVocabPath)) cfg.model_config.bpe_vocab = bpeVocabPath.c_str();
            cfg.decoding_method = decodingMethod.c_str();
            if (!ruleFstsPath.empty() && fileExists(ruleFstsPath)) cfg.rule_fsts = ruleFstsPath.c_str();

            std::string enc = relPath("encoder");
            std::string dec = relPath("decoder");
            std::string join = relPath("joiner");
            std::string mod = relPath("model");

            if (engine.find("paraformer") != std::string::npos) {
                cfg.model_config.paraformer.encoder = enc.c_str();
                cfg.model_config.paraformer.decoder = dec.c_str();
            } else if (engine.find("ctc") != std::string::npos) {
                cfg.model_config.zipformer2_ctc.model = mod.c_str();
            } else {
                cfg.model_config.transducer.encoder = enc.c_str();
                cfg.model_config.transducer.decoder = dec.c_str();
                cfg.model_config.transducer.joiner = join.c_str();
            }

            mOnlineRec = SherpaOnnxCreateOnlineRecognizer(&cfg);
            if (!mOnlineRec) {
                errOut = "SherpaOnnxCreateOnlineRecognizer failed for " + manifest.id;
                return false;
            }
            return true;
        }

        SherpaOnnxOfflineRecognizerConfig cfg{};
        memset(&cfg, 0, sizeof(cfg));
        cfg.feat_config.sample_rate = kTargetSampleRate;
        cfg.feat_config.feature_dim = 80;
        cfg.model_config.tokens = tokensPath.c_str();
        cfg.model_config.num_threads = threads;
        cfg.model_config.provider = provider.c_str();
        if (!modelType.empty()) cfg.model_config.model_type = modelType.c_str();
        if (!modelingUnit.empty()) cfg.model_config.modeling_unit = modelingUnit.c_str();
        if (!bpeVocabPath.empty() && fileExists(bpeVocabPath)) cfg.model_config.bpe_vocab = bpeVocabPath.c_str();
        cfg.decoding_method = decodingMethod.c_str();
        if (!ruleFstsPath.empty() && fileExists(ruleFstsPath)) cfg.rule_fsts = ruleFstsPath.c_str();

        std::string mod = relPath("model", "model.int8.onnx");
        std::string enc = relPath("encoder");
        std::string dec = relPath("decoder");
        std::string join = relPath("joiner");
        std::string task = extractJsonString(manifest.rawJson, "whisper_task", "transcribe");

        if (engine == "sense_voice") {
            if (!fileExists(mod)) {
                std::string fallback = manifest.dir + "/model.onnx";
                if (fileExists(fallback)) mod = fallback;
            }
            if (!fileExists(mod)) {
                errOut = "Missing SenseVoice model file: " + mod;
                return false;
            }
            cfg.model_config.sense_voice.model = mod.c_str();
            cfg.model_config.sense_voice.language = lang.c_str();
            cfg.model_config.sense_voice.use_itn = useItn ? 1 : 0;
        } else if (engine == "paraformer") {
            if (!fileExists(mod)) { errOut = "Missing Paraformer model: " + mod; return false; }
            cfg.model_config.paraformer.model = mod.c_str();
        } else if (engine == "transducer") {
            cfg.model_config.transducer.encoder = enc.c_str();
            cfg.model_config.transducer.decoder = dec.c_str();
            cfg.model_config.transducer.joiner = join.c_str();
        } else if (engine == "whisper") {
            cfg.model_config.whisper.encoder = enc.c_str();
            cfg.model_config.whisper.decoder = dec.c_str();
            if (!lang.empty() && lang != "auto") cfg.model_config.whisper.language = lang.c_str();
            cfg.model_config.whisper.task = task.c_str();
        } else if (engine == "zipformer_ctc") {
            cfg.model_config.zipformer_ctc.model = mod.c_str();
        } else if (engine == "dolphin") {
            cfg.model_config.dolphin.model = mod.c_str();
        } else if (engine == "wenet_ctc") {
            cfg.model_config.wenet_ctc.model = mod.c_str();
        } else if (engine == "nemo_ctc") {
            cfg.model_config.nemo_ctc.model = mod.c_str();
        } else if (engine == "fire_red_asr") {
            cfg.model_config.fire_red_asr.encoder = enc.c_str();
            cfg.model_config.fire_red_asr.decoder = dec.c_str();
        } else if (engine == "fire_red_asr_ctc") {
            cfg.model_config.fire_red_asr_ctc.model = mod.c_str();
        } else {
            errOut = "Unknown sherpa-onnx ASR engine type: " + engine;
            return false;
        }

        mOfflineRec = SherpaOnnxCreateOfflineRecognizer(&cfg);
        if (!mOfflineRec) {
            errOut = "SherpaOnnxCreateOfflineRecognizer failed for " + manifest.id;
            return false;
        }
        return true;
    }

    AsrOutput transcribeSamples(const float *samples, int32_t numSamples,
                                int32_t sampleRate, const std::string &langHint) override {
        std::lock_guard<std::mutex> lk(mMtx);
        AsrOutput out;
        out.modelId = mManifest.id;
        int64_t t0 = monotonicMs();

        if (!samples || numSamples <= 0 || sampleRate <= 0) {
            out.ok = true;
            out.text = "";
            return out;
        }
        out.durationSec = static_cast<double>(numSamples) / sampleRate;

        if (mOfflineRec) {
            const SherpaOnnxOfflineStream *stream = SherpaOnnxCreateOfflineStream(mOfflineRec);
            if (!stream) {
                out.error = "SherpaOnnxCreateOfflineStream failed";
                return out;
            }
            if (!langHint.empty()) {
                SherpaOnnxOfflineStreamSetOption(stream, "language", langHint.c_str());
            }
            SherpaOnnxAcceptWaveformOffline(stream, sampleRate, samples, numSamples);
            SherpaOnnxDecodeOfflineStream(mOfflineRec, stream);
            const SherpaOnnxOfflineRecognizerResult *r = SherpaOnnxGetOfflineStreamResult(stream);
            if (r) {
                out.ok = true;
                out.text = r->text ? stripSenseVoiceTags(r->text) : "";
                if (r->lang && r->lang[0]) {
                    out.lang = stripSenseVoiceTags(r->lang);
                }
                SherpaOnnxDestroyOfflineRecognizerResult(r);
            } else {
                out.error = "SherpaOnnxGetOfflineStreamResult returned null";
            }
            SherpaOnnxDestroyOfflineStream(stream);
            out.elapsedMs = monotonicMs() - t0;
            return out;
        }

        if (mOnlineRec) {
            const SherpaOnnxOnlineStream *stream = SherpaOnnxCreateOnlineStream(mOnlineRec);
            if (!stream) {
                out.error = "SherpaOnnxCreateOnlineStream failed";
                return out;
            }
            SherpaOnnxOnlineStreamAcceptWaveform(stream, sampleRate, samples, numSamples);
            float tailPad[4800] = {0.0f}; // 0.3s tail padding
            SherpaOnnxOnlineStreamAcceptWaveform(stream, sampleRate, tailPad, 4800);
            SherpaOnnxOnlineStreamInputFinished(stream);
            while (SherpaOnnxIsOnlineStreamReady(mOnlineRec, stream)) {
                SherpaOnnxDecodeOnlineStream(mOnlineRec, stream);
            }
            const SherpaOnnxOnlineRecognizerResult *r = SherpaOnnxGetOnlineStreamResult(mOnlineRec, stream);
            if (r) {
                out.ok = true;
                out.text = r->text ? trimStr(r->text) : "";
                SherpaOnnxDestroyOnlineRecognizerResult(r);
            } else {
                out.error = "SherpaOnnxGetOnlineStreamResult returned null";
            }
            SherpaOnnxDestroyOnlineStream(stream);
            out.elapsedMs = monotonicMs() - t0;
            return out;
        }

        out.error = "ASR model not loaded";
        return out;
    }

    AsrOutput transcribeWavFile(const std::string &wavPath, const std::string &langHint) override {
        AsrOutput out;
        out.wavPath = wavPath;
        if (!fileExists(wavPath)) {
            out.error = "WAV file not found: " + wavPath;
            return out;
        }
        const SherpaOnnxWave *wave = SherpaOnnxReadWave(wavPath.c_str());
        if (!wave || !wave->samples || wave->num_samples <= 0) {
            if (wave) SherpaOnnxFreeWave(wave);
            out.error = "Invalid or unsupported WAV file (must be 16-bit PCM mono WAV): " + wavPath;
            return out;
        }
        out = transcribeSamples(wave->samples, wave->num_samples, wave->sample_rate, langHint);
        out.wavPath = wavPath;
        SherpaOnnxFreeWave(wave);
        return out;
    }

private:
    std::mutex mMtx;
    ModelManifest mManifest;
    const SherpaOnnxOfflineRecognizer *mOfflineRec = nullptr;
    const SherpaOnnxOnlineRecognizer *mOnlineRec = nullptr;

    void unload() {
        if (mOfflineRec) {
            SherpaOnnxDestroyOfflineRecognizer(mOfflineRec);
            mOfflineRec = nullptr;
        }
        if (mOnlineRec) {
            SherpaOnnxDestroyOnlineRecognizer(mOnlineRec);
            mOnlineRec = nullptr;
        }
    }
};

} // namespace

std::unique_ptr<IAsrBackend> createAsrBackend(const ModelManifest &manifest, std::string &errOut) {
    std::string backend = toLowerAscii(manifest.backend.empty() ? "onnx" : manifest.backend);
    if (backend == "onnx" || backend == "sherpa-onnx") {
        auto eng = std::make_unique<SherpaAsrBackend>();
        if (!eng->load(manifest, errOut)) return nullptr;
        return eng;
    }
    errOut = "Unsupported ASR backend '" + manifest.backend + "' (registered: onnx)";
    return nullptr;
}

// ============================================================================
// AsrRecorder (ALSA PDM Microphone Capture)
// ============================================================================

AsrRecorder::AsrRecorder() {
    // Ensure RK3562 PDM PATH0 is routed to physical SDI1 dual MEMS microphones (SDI0 is RK817 AEC loopback)
    snd_ctl_t *ctl = nullptr;
    if (snd_ctl_open(&ctl, "hw:0", 0) >= 0 && ctl) {
        snd_ctl_elem_value_t *val = nullptr;
        snd_ctl_elem_value_alloca(&val);
        snd_ctl_elem_value_set_interface(val, SND_CTL_ELEM_IFACE_MIXER);
        snd_ctl_elem_value_set_name(val, "PDM Receive PATH0 Source Select");
        if (snd_ctl_elem_read(ctl, val) >= 0) {
            snd_ctl_elem_value_set_enumerated(val, 0, 1); // 1 = 'From SDI1'
            snd_ctl_elem_write(ctl, val);
        }
        snd_ctl_close(ctl);
    }
}

AsrRecorder::~AsrRecorder() {
    cancel();
    if (mRecThread.joinable()) mRecThread.join();
}

void AsrRecorder::setCallbacks(StateCallback onState, ResultCallback onComplete) {
    std::lock_guard<std::mutex> lk(mMtx);
    mOnState = std::move(onState);
    mOnComplete = std::move(onComplete);
}

std::string AsrRecorder::currentSource() const {
    std::lock_guard<std::mutex> lk(mMtx);
    return mSource;
}

double AsrRecorder::currentDurationSec() const {
    if (!mRecording.load()) return 0.0;
    std::lock_guard<std::mutex> lk(mMtx);
    return std::max(0.0, (monotonicMs() - mStartMs) / 1000.0);
}

bool AsrRecorder::start(const std::string &source, std::string &errOut) {
    std::lock_guard<std::mutex> lk(mMtx);
    if (mRecording.load()) {
        errOut = "Already recording";
        return false;
    }
    if (mRecThread.joinable()) mRecThread.join();

    mSource = source.empty() ? "api" : source;
    mStopFlag.store(false);
    mCancelFlag.store(false);
    mStartMs = monotonicMs();
    mRecording.store(true);
    mRecThread = std::thread(&AsrRecorder::recordLoop, this, mSource);
    return true;
}

bool AsrRecorder::stop() {
    if (!mRecording.load()) return false;
    mStopFlag.store(true);
    return true;
}

bool AsrRecorder::cancel() {
    if (!mRecording.load()) return false;
    mCancelFlag.store(true);
    mStopFlag.store(true);
    return true;
}

void AsrRecorder::recordLoop(std::string source) {
    StateCallback stateCb;
    ResultCallback resultCb;
    {
        std::lock_guard<std::mutex> lk(mMtx);
        stateCb = mOnState;
        resultCb = mOnComplete;
    }

    // Open ALSA capture device (prefer X3S PDM mic dsnoop plug:mic_pdm)
    std::string preferredDev = readSysCfg("mic_device", "");
    if (const char *envDev = getenv("OPENPEN_MIC_DEV")) {
        if (envDev[0]) preferredDev = envDev;
    }

    std::vector<std::string> candidates;
    if (!preferredDev.empty()) candidates.push_back(preferredDev);
    candidates.emplace_back("plug:mic_pdm");
    candidates.emplace_back("plughw:0,1");
    candidates.emplace_back("default");

    snd_pcm_t *pcm = nullptr;
    std::string openErr;
    for (const auto &dev : candidates) {
        int rc = snd_pcm_open(&pcm, dev.c_str(), SND_PCM_STREAM_CAPTURE, 0);
        if (rc >= 0 && pcm) {
            fprintf(stderr, "[openpen-aid] opened ALSA mic '%s'\n", dev.c_str());
            break;
        }
        if (openErr.empty()) openErr = std::string(snd_strerror(rc)) + " (" + dev + ")";
        pcm = nullptr;
    }

    if (!pcm) {
        mRecording.store(false);
        if (resultCb) resultCb(source, {}, kTargetSampleRate, "", "ALSA mic open failed: " + openErr);
        return;
    }

    // Capture 2 channels directly when supported (taking Channel 0 = primary front MEMS mic)
    // to prevent ALSA plug stereo->mono downmix from cancelling anti-phase differential channels!
    int capChannels = 2;
    int rc = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
                                capChannels, kTargetSampleRate, 1, 100000 /* 100ms latency */);
    if (rc < 0) {
        capChannels = 1;
        rc = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
                                capChannels, kTargetSampleRate, 1, 100000);
    }
    if (rc < 0) {
        std::string err = std::string("snd_pcm_set_params failed: ") + snd_strerror(rc);
        snd_pcm_close(pcm);
        mRecording.store(false);
        if (resultCb) resultCb(source, {}, kTargetSampleRate, "", err);
        return;
    }

    if (stateCb) stateCb("asr_start", source, 0.0, 0.0f);

    constexpr int kChunkFrames = 1600; // 100 ms @ 16 kHz
    std::vector<int16_t> chunk(kChunkFrames * capChannels);
    std::vector<float> rawSamples;
    rawSamples.reserve(kTargetSampleRate * 12);

    const int64_t t0 = monotonicMs();
    int64_t lastLevelEmitMs = t0;

    while (!mStopFlag.load()) {
        int64_t now = monotonicMs();
        if ((now - t0) >= kMaxRecordSeconds * 1000LL) {
            break;
        }

        snd_pcm_sframes_t got = snd_pcm_readi(pcm, chunk.data(), kChunkFrames);
        if (got < 0) {
            got = snd_pcm_recover(pcm, static_cast<int>(got), 1);
            if (got < 0) {
                usleep(10000);
                continue;
            }
            continue;
        }
        if (got == 0) continue;

        double sumSq = 0.0;
        for (snd_pcm_sframes_t i = 0; i < got; ++i) {
            float s = chunk[i * capChannels] / 32768.0f; // Primary MEMS mic (Channel 0)
            rawSamples.push_back(s);
            sumSq += static_cast<double>(s) * s;
        }

        now = monotonicMs();
        if (stateCb && (now - lastLevelEmitMs) >= 250) {
            lastLevelEmitMs = now;
            float rms = static_cast<float>(std::sqrt(sumSq / std::max<snd_pcm_sframes_t>(1, got)));
            stateCb("asr_level", source, (now - t0) / 1000.0, std::min(1.0f, rms * 4.0f));
        }
    }

    snd_pcm_close(pcm);
    const double durSec = (monotonicMs() - t0) / 1000.0;
    const bool cancelled = mCancelFlag.load();
    mRecording.store(false);

    if (cancelled) {
        if (stateCb) stateCb("asr_cancel", source, durSec, 0.0f);
        return;
    }

    if (stateCb) stateCb("asr_stop", source, durSec, 0.0f);

    // Discard first 60 ms of ALSA PDM filter startup pop if utterance > 200 ms
    const size_t popSamples = (kTargetSampleRate * 6) / 100;
    if (rawSamples.size() > popSamples * 3) {
        rawSamples.erase(rawSamples.begin(), rawSamples.begin() + popSamples);
    }

    std::vector<float> cleaned = preprocessMicSamples(rawSamples, kTargetSampleRate);
    std::string savedWav;
    if (!cleaned.empty()) {
        if (SherpaOnnxWriteWave(cleaned.data(), static_cast<int32_t>(cleaned.size()),
                                kTargetSampleRate, kLastAsrWavPath)) {
            savedWav = kLastAsrWavPath;
        }
    }

    if (resultCb) {
        resultCb(source, cleaned, kTargetSampleRate, savedWav, "");
    }
}

} // namespace openpen_ai
