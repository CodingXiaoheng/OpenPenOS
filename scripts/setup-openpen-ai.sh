#!/usr/bin/env bash
set -euo pipefail

# Reproducible fetcher for OpenPenOS AI SDK (sherpa-onnx + bundled libonnxruntime)
# and default v1 bilingual models (PP-OCRv5_mobile + SenseVoiceSmall INT8) via USTC & ModelScope.

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SDK_DIR="${ROOT_DIR}/build/ai-sdk"
MODELS_DIR="${ROOT_DIR}/build/ai-models"

USTC_PYPI="https://mirrors.ustc.edu.cn/pypi"
USTC_DEBIAN="https://mirrors.ustc.edu.cn/debian/pool/main/o/onnxruntime"
MS_OCR="https://www.modelscope.cn/models/RapidAI/RapidOCR/resolve/master"
MS_ASR="https://www.modelscope.cn/models/pengzhendong/sherpa-onnx-sense-voice-zh-en-ja-ko-yue/resolve/master"

SHERPA_AARCH64_WHL="${USTC_PYPI}/packages/c0/20/cff1fd963b27df73e7ebb7c40a5640d6932361b9223df6de72dffa637f44/sherpa_onnx_core-2.0.3-py3-none-manylinux2014_aarch64.whl"
SHERPA_X86_64_WHL="${USTC_PYPI}/packages/44/a8/339ae6e5edd700c0e3a5a5dbfa64136d186bf1c1c795295fab0df2b57bf7/sherpa_onnx_core-2.0.3-py3-none-manylinux2014_x86_64.whl"
ORT_DEV_DEB="${USTC_DEBIAN}/libonnxruntime-dev_1.27.1%2Bdfsg-1_arm64.deb"

mkdir -p "${SDK_DIR}/aarch64" "${SDK_DIR}/x86_64" "${SDK_DIR}/ort-headers"

download_if_missing() {
    local url="$1"
    local dst="$2"
    local min_bytes="${3:-100}"
    if [ -f "${dst}" ] && [ "$(stat -c%s "${dst}" 2>/dev/null || echo 0)" -ge "${min_bytes}" ]; then
        return 0
    fi
    mkdir -p "$(dirname "${dst}")"
    local tmp="${dst}.part.$$"
    echo "[ai-setup] Downloading $(basename "${dst}")..."
    curl -fL --retry 3 --connect-timeout 10 -o "${tmp}" "${url}"
    mv -f "${tmp}" "${dst}"
}

# 1. sherpa-onnx + bundled libonnxruntime.so (aarch64 & x86_64)
if [ ! -f "${SDK_DIR}/aarch64/sherpa_onnx/lib/libsherpa-onnx-c-api.so" ]; then
    download_if_missing "${SHERPA_AARCH64_WHL}" "${SDK_DIR}/sherpa_onnx_core_aarch64.whl" 10000000
    unzip -q -o "${SDK_DIR}/sherpa_onnx_core_aarch64.whl" -d "${SDK_DIR}/aarch64"
fi

if [ ! -f "${SDK_DIR}/x86_64/sherpa_onnx/lib/libsherpa-onnx-c-api.so" ]; then
    download_if_missing "${SHERPA_X86_64_WHL}" "${SDK_DIR}/sherpa_onnx_core_x86_64.whl" 10000000
    unzip -q -o "${SDK_DIR}/sherpa_onnx_core_x86_64.whl" -d "${SDK_DIR}/x86_64"
fi

# 2. ONNX Runtime C API headers from USTC Debian archive
if [ ! -f "${SDK_DIR}/ort-headers/onnxruntime_c_api.h" ]; then
    download_if_missing "${ORT_DEV_DEB}" "${SDK_DIR}/libonnxruntime-dev_arm64.deb" 50000
    TMP_ORT="$(mktemp -d)"
    if command -v dpkg-deb >/dev/null 2>&1; then
        dpkg-deb -x "${SDK_DIR}/libonnxruntime-dev_arm64.deb" "${TMP_ORT}"
    else
        (cd "${TMP_ORT}" && ar x "${SDK_DIR}/libonnxruntime-dev_arm64.deb" && tar -xf data.tar*)
    fi
    HDR_FOUND="$(find "${TMP_ORT}" -name "onnxruntime_c_api.h" | head -n 1)"
    if [ -z "${HDR_FOUND}" ]; then
        rm -rf "${TMP_ORT}"
        echo "ERROR: onnxruntime_c_api.h not found in libonnxruntime-dev deb" >&2
        exit 1
    fi
    cp -a "$(dirname "${HDR_FOUND}")"/* "${SDK_DIR}/ort-headers/"
    rm -rf "${TMP_ORT}"
fi

# 3. Default OCR model: PP-OCRv5_mobile (Chinese + English + Handwriting + Printed)
OCR_DIR="${MODELS_DIR}/ocr/ppocrv5-mobile"
mkdir -p "${OCR_DIR}"
download_if_missing "${MS_OCR}/onnx/PP-OCRv5/rec/ch_PP-OCRv5_rec_mobile.onnx" "${OCR_DIR}/rec.onnx" 10000000
download_if_missing "${MS_OCR}/onnx/PP-OCRv5/det/ch_PP-OCRv5_det_mobile.onnx" "${OCR_DIR}/det.onnx" 3000000
download_if_missing "${MS_OCR}/onnx/PP-OCRv5/cls/ch_PP-LCNet_x0_25_textline_ori_cls_mobile.onnx" "${OCR_DIR}/cls.onnx" 500000
download_if_missing "${MS_OCR}/paddle/PP-OCRv5/rec/ch_PP-OCRv5_rec_mobile/ppocrv5_dict.txt" "${OCR_DIR}/dict.txt" 50000

cat > "${OCR_DIR}/model.json" << 'EOF'
{
  "id": "ppocrv5-mobile",
  "name": "PP-OCRv5 Mobile (中英双语 · 印刷+手写)",
  "task": "ocr",
  "backend": "onnx",
  "engine": "ppocr_ctc",
  "rec": "rec.onnx",
  "det": "det.onnx",
  "cls": "cls.onnx",
  "dict": "dict.txt",
  "input_height": 48,
  "num_threads": 4,
  "languages": ["zh", "en"],
  "supports_handwriting": true
}
EOF

# 4. Default ASR model: SenseVoiceSmall INT8 (Chinese + English + Punctuation/ITN)
ASR_DIR="${MODELS_DIR}/asr/sense-voice-zh-en-ja-ko-yue"
mkdir -p "${ASR_DIR}"
download_if_missing "${MS_ASR}/tokens.txt" "${ASR_DIR}/tokens.txt" 100000
download_if_missing "${MS_ASR}/model.int8.onnx" "${ASR_DIR}/model.int8.onnx" 200000000

cat > "${ASR_DIR}/model.json" << 'EOF'
{
  "id": "sense-voice-zh-en-ja-ko-yue",
  "name": "SenseVoiceSmall INT8 (中英混说 + 标点规范化)",
  "task": "asr",
  "backend": "onnx",
  "engine": "sense_voice",
  "model": "model.int8.onnx",
  "tokens": "tokens.txt",
  "language": "auto",
  "use_itn": true,
  "provider": "cpu",
  "num_threads": 4
}
EOF

echo "[ai-setup] SDK and models ready:"
ls -lh "${SDK_DIR}/aarch64/sherpa_onnx/lib/" "${OCR_DIR}/" "${ASR_DIR}/"
