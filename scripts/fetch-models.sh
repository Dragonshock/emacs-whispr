#!/usr/bin/env bash
#
# fetch-models.sh -- 下载 emacs-whispr 默认模型到 ~/.whispr/models/
#
#   silero_vad.onnx                  Silero VAD（语音活动检测）
#   ten-vad.onnx                     TEN-VAD（可选 VAD，仅 --ten-vad 时）
#   sense-voice/                     sherpa-onnx SenseVoice-Small INT8（中英日韩粤）
#   whisper/ggml-*.bin               whisper.cpp 模型（仅 --whisper / --whisper-tiny 时）
#
# V2 模型（--v2 或各项单独开关）：
#   denoiser/gtcrn_simple.onnx       GTCRN 神经降噪（VAD 侧链）
#   streaming-zh-en/                 480 ms 真流式 Zipformer 中英预览
#   firered-asr2/                    FireRedASR-2 中英高精度定稿
#   punct-zh-en/                     CT-Transformer 中英标点恢复
#   speaker/campplus_zh_en.onnx      3D-Speaker CAM++ 声纹识别
#
# V5 模型（仅 --qwen3 时）：
#   qwen3-asr-0.6b-int8/             Qwen3-ASR-0.6B-INT8 第 5 引擎（conv_frontend +
#                                    encoder/decoder + tokenizer，官方包约 838 MB）
#
# 幂等：文件已存在且校验通过即跳过；--force 强制重新下载。
# 全部模型落在用户目录，不进 git，不污染系统。
#
# 用法：
#   bash scripts/fetch-models.sh [--models-dir <dir>] [--force] [--whisper|--whisper-tiny]
#                                [--ten-vad] [--v2] [--denoiser] [--streaming]
#                                [--firered] [--punct] [--speaker] [--qwen3]
#
#   --models-dir <dir>  模型根目录（默认 ~/.whispr/models 或 $WHISPR_MODELS_DIR）。
#                       下载缓存随之落到 <dir>/.cache/，方便完全隔离的离线/CI 场景。
#   --force, -f         忽略已有文件，强制重新下载。
#   --whisper           额外下载 whisper.cpp 高精度模型 ggml-large-v3-turbo-q8_0.bin
#                       （约 834 MB，放在 <models>/whisper/）。
#   --whisper-tiny      额外下载轻量模型 ggml-tiny.bin（约 75 MB），
#                       便于快速离线 CI / 单元测试验证 Whisper 引擎。
#   --ten-vad           额外下载官方 TEN-VAD 模型 ten-vad.onnx（约 324 KB），
#                       放到 <models>/ten-vad.onnx。默认仍用 silero_vad.onnx；
#                       启用需 WHISPR_VAD_BACKEND=ten 或 IPC 字段 "vad_backend":"ten"。
#   --qwen3             额外下载 Qwen3-ASR-0.6B-INT8（官方包约 838 MB），
#                       解压到 <models>/qwen3-asr-0.6b-int8/（第 5 引擎 "qwen3"）。
#                       也可用环境变量 WHISPR_QWEN3_DIR 指向任意已解压目录。
#
# Hugging Face 镜像：设置 HF_ENDPOINT（例如 https://hf-mirror.com）即走镜像；
# 未设置时用官方 https://huggingface.co。

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

MODELS_DIR="${WHISPR_MODELS_DIR:-${HOME}/.whispr/models}"
# CACHE_DIR 必须在解析完 --models-dir 之后才能展开（见下方，否则缓存会落到旧目录）
CACHE_DIR=""

FORCE=0
# whisper 模型选择：additive，可同时给两个（CI 只下载 tiny 即可）
FETCH_WHISPER_LARGE=0
FETCH_WHISPER_TINY=0
# 可选 VAD 后端：TEN-VAD（--ten-vad）
FETCH_TEN_VAD=0
# V5 第 5 引擎：Qwen3-ASR-0.6B-INT8（--qwen3）
FETCH_QWEN3=0
# V2 模型开关：--v2 一次性全选，也可单独指定
FETCH_V2_DENOISER=0
FETCH_V2_STREAMING=0
FETCH_V2_FIRERED=0
FETCH_V2_PUNCT=0
FETCH_V2_SPEAKER=0
while [[ $# -gt 0 ]]; do
  case "$1" in
    --force|-f) FORCE=1; shift ;;
    --whisper)  FETCH_WHISPER_LARGE=1; shift ;;
    --whisper-tiny) FETCH_WHISPER_TINY=1; shift ;;
    --ten-vad)  FETCH_TEN_VAD=1; shift ;;
    --qwen3)    FETCH_QWEN3=1; shift ;;
    --v2)
      FETCH_V2_DENOISER=1; FETCH_V2_STREAMING=1; FETCH_V2_FIRERED=1
      FETCH_V2_PUNCT=1; FETCH_V2_SPEAKER=1
      shift ;;
    --denoiser) FETCH_V2_DENOISER=1; shift ;;
    --streaming) FETCH_V2_STREAMING=1; shift ;;
    --firered) FETCH_V2_FIRERED=1; shift ;;
    --punct) FETCH_V2_PUNCT=1; shift ;;
    --speaker) FETCH_V2_SPEAKER=1; shift ;;
    --models-dir)
      [[ $# -ge 2 && -n "$2" ]] || { echo "fetch-models: --models-dir 需要一个目录参数" >&2; exit 2; }
      MODELS_DIR="$2"; shift 2 ;;
    --models-dir=*)
      MODELS_DIR="${1#--models-dir=}"
      [[ -n "${MODELS_DIR}" ]] || { echo "fetch-models: --models-dir 需要一个目录参数" >&2; exit 2; }
      shift ;;
    -h|--help)
      # 打印脚本头部注释块（到第一个非注释行为止），不用维护行号范围
      awk 'NR == 1 { next } /^#/ { sub(/^# ?/, ""); print; next } { exit }' "${BASH_SOURCE[0]}"
      exit 0
      ;;
    *) echo "fetch-models: 未知参数 $1" >&2; exit 2 ;;
  esac
done

# 参数确定后再固定缓存目录：缓存（.cache/）始终跟着模型目录走，
# 这样 --models-dir 才能真正做到完全隔离（可重复的离线/CI 场景）。
MODELS_DIR="${MODELS_DIR%/}"
[[ -n "${MODELS_DIR}" ]] || MODELS_DIR="/"   # 传入 "/" 时去掉尾斜杠别把自己清空
CACHE_DIR="${MODELS_DIR%/}/.cache"          # 避免 MODELS_DIR=/ 时拼出 //.cache

# ---------------------------------------------------------------- 固定版本信息
SILERO_URL="https://github.com/k2-fsa/sherpa-onnx/releases/download/asr-models/silero_vad.onnx"
# 首次下载后记录的 SHA-256（上游重新打包时会变，届时人工核实并更新）
SILERO_SHA="9e2449e1087496d8d4caba907f23e0bd3f78d91fa552479bb9c23ac09cbb1fd6"
# 可选 VAD：TEN-VAD（官方 Release，单文件 332 KB；与 Silero 同一套幂等下载/校验）
TEN_VAD_URL="https://github.com/k2-fsa/sherpa-onnx/releases/download/asr-models/ten-vad.onnx"
TEN_VAD_SHA="718cb7eef47e3cf5ddbe7e967a7503f46b8b469c0706872f494dfa921b486206"

SENSEVOICE_DIRNAME="sherpa-onnx-sense-voice-zh-en-ja-ko-yue-int8-2025-09-09"
SENSEVOICE_URL="https://github.com/k2-fsa/sherpa-onnx/releases/download/asr-models/${SENSEVOICE_DIRNAME}.tar.bz2"
SENSEVOICE_SHA="7305f7905bfcf77fa0b39388a313f3da35c68d971661a65475b56fb2162c8e63"

# whisper.cpp 模型（Hugging Face 上的 ggml 量化格式），支持 HF_ENDPOINT 镜像
HF_ENDPOINT_BASE="${HF_ENDPOINT:-https://huggingface.co}"
HF_ENDPOINT_BASE="${HF_ENDPOINT_BASE%/}"
WHISPER_HF_REPO="ggerganov/whisper.cpp"

# 文件名 / 体积 / SHA-256（sha256 与 HF 的 LFS ETag 一致）
WHISPER_LARGE_FILE="ggml-large-v3-turbo-q8_0.bin"
WHISPER_LARGE_SHA="317eb69c11673c9de1e1f0d459b253999804ec71ac4c23c17ecf5fbe24e259a1"
WHISPER_TINY_FILE="ggml-tiny.bin"
WHISPER_TINY_SHA="be07e048e1e599ad46341c8d2a135645097a538221678b7acdd1b1919c6e1b21"

# ---- V2 模型（官方 k2-fsa/sherpa-onnx Release）----
GTCRN_URL="https://github.com/k2-fsa/sherpa-onnx/releases/download/speech-enhancement-models/gtcrn_simple.onnx"
GTCRN_SHA="e77603ac0c23dac3227dd2d7135b3a585cbee2679048aecfa886657d3ae1b534"

STREAMING_DIRNAME="sherpa-onnx-x-asr-480ms-streaming-zipformer-transducer-zh-en-punct-int8-2026-06-05"
STREAMING_URL="https://github.com/k2-fsa/sherpa-onnx/releases/download/asr-models/${STREAMING_DIRNAME}.tar.bz2"
STREAMING_SHA="fa5f63d618e5a01526e275a358bb7772e403f84808a4769fba52cffd8160bf74"

FIRERED_DIRNAME="sherpa-onnx-fire-red-asr2-zh_en-int8-2026-02-26"
FIRERED_URL="https://github.com/k2-fsa/sherpa-onnx/releases/download/asr-models/${FIRERED_DIRNAME}.tar.bz2"
FIRERED_SHA="43015b3f1643a5688b4821e8ed323473d38b798c4ec291471fe00df1bcfc4f1c"

PUNCT_DIRNAME="sherpa-onnx-punct-ct-transformer-zh-en-vocab272727-2024-04-12-int8"
PUNCT_URL="https://github.com/k2-fsa/sherpa-onnx/releases/download/punctuation-models/${PUNCT_DIRNAME}.tar.bz2"
PUNCT_SHA="c0d5aa5f8eeb686032345e180bedf39319dc2e0556781c6264bcadba8328a6e1"

SPEAKER_URL="https://github.com/k2-fsa/sherpa-onnx/releases/download/speaker-recongition-models/3dspeaker_speech_campplus_sv_zh_en_16k-common_advanced.onnx"
SPEAKER_SHA="53cab20ba8f2eb2f6e2d89ecc18e88ef3222169b61b4419cbc13666744a4574b"

# V5：第 5 引擎 Qwen3-ASR-0.6B-INT8（官方分类包，约 838 MB）
# SHA-256 为 2026-03 版官方包实测值；上游重打包时会变，届时人工核实并更新。
QWEN3_DIRNAME="sherpa-onnx-qwen3-asr-0.6B-int8-2026-03-25"
QWEN3_URL="https://github.com/k2-fsa/sherpa-onnx/releases/download/asr-models/${QWEN3_DIRNAME}.tar.bz2"
QWEN3_SHA="393f8a14e2f5fb96746aaab342997a40641001fbd5bf9592a080a8329178ee96"

# ---------------------------------------------------------------- 工具函数
C_RESET=$'\033[0m'; C_GREEN=$'\033[32m'; C_YELLOW=$'\033[33m'; C_BLUE=$'\033[34m'; C_RED=$'\033[31m'
log()  { printf '%s[models]%s %s\n' "${C_BLUE}" "${C_RESET}" "$*"; }
ok()   { printf '%s  ok  %s %s\n' "${C_GREEN}" "${C_RESET}" "$*"; }
skip() { printf '%s skip %s %s\n' "${C_YELLOW}" "${C_RESET}" "$*"; }
die()  { printf '%s[fail]%s %s\n' "${C_RED}" "${C_RESET}" "$*" >&2; exit 1; }

sha256_of() {
  if command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "$1" | awk '{print $1}'
  else
    sha256sum "$1" | awk '{print $1}'
  fi
}

# download <url> <dest> <sha-or-empty> <label>
download() {
  local url="$1" dest="$2" sha="$3" label="$4"

  if [[ -f "${dest}" && "${FORCE}" -eq 0 ]]; then
    if [[ -z "${sha}" ]]; then
      skip "${label} (已存在, 未固定 SHA)"
      return 0
    fi
    if [[ "$(sha256_of "${dest}")" == "${sha}" ]]; then
      skip "${label} (已存在, sha256 匹配)"
      return 0
    fi
    log "${label} 校验失败，重新下载"
  fi

  mkdir -p "$(dirname "${dest}")"
  local tmp="${dest}.part"
  log "下载 ${label}"
  log "      <- ${url}"
  local attempt=1 have_all=0 crc=0
  while [[ ${attempt} -le 8 ]]; do
    if curl -fSL --retry 3 --retry-delay 2 --connect-timeout 20 -C - \
         -o "${tmp}" "${url}"; then
      have_all=1
      break
    else
      crc=$?
    fi
    # 416 往往说明 .part 已经完整（上次连接在收尾时断了），交给后续校验判断
    if [[ ${crc} -eq 33 ]]; then
      have_all=1
      break
    fi
    log "下载中断 (rc=${crc})，续传重试 ${attempt}/8"
    sleep 2
    attempt=$((attempt + 1))
  done
  if [[ ${have_all} -eq 0 || ! -s "${tmp}" ]]; then
    die "下载失败: ${url}"
  fi

  if [[ -n "${sha}" ]]; then
    local have; have="$(sha256_of "${tmp}")"
    [[ "${have}" == "${sha}" ]] || { rm -f "${tmp}"; die "${label} SHA-256 不匹配 (期望 ${sha}, 实际 ${have})"; }
  fi
  mv -f "${tmp}" "${dest}"
  ok "${label} ($(du -h "${dest}" | awk '{print $1}'))"
}

# ---------------------------------------------------------------- silero VAD
fetch_silero() {
  download "${SILERO_URL}" "${MODELS_DIR}/silero_vad.onnx" "${SILERO_SHA}" "silero_vad.onnx"
}

# ---------------------------------------------------------------- ten-vad（可选）
fetch_ten_vad() {
  download "${TEN_VAD_URL}" "${MODELS_DIR}/ten-vad.onnx" "${TEN_VAD_SHA}" "ten-vad.onnx"
}

# ---------------------------------------------------------------- sense-voice
sensevoice_complete() {
  local d="${MODELS_DIR}/sense-voice"
  compgen -G "${d}/*.onnx" >/dev/null 2>&1 || return 1
  [[ -f "${d}/tokens.txt" ]] || return 1
  return 0
}

fetch_sensevoice() {
  if sensevoice_complete && [[ "${FORCE}" -eq 0 ]]; then
    skip "SenseVoice INT8 (sense-voice/ 已完整)"
    return 0
  fi

  mkdir -p "${CACHE_DIR}" "${MODELS_DIR}"
  local tarball="${CACHE_DIR}/${SENSEVOICE_DIRNAME}.tar.bz2"
  download "${SENSEVOICE_URL}" "${tarball}" "${SENSEVOICE_SHA}" "${SENSEVOICE_DIRNAME}.tar.bz2"

  log "解压到 ${MODELS_DIR}/sense-voice/"
  local stage; stage="$(mktemp -d "${TMPDIR:-/tmp}/whispr-models.XXXXXX")"
  tar -xjf "${tarball}" -C "${stage}"

  # 包内顶层是 ${SENSEVOICE_DIRNAME}/，剥掉该层，落成扁平的 sense-voice/
  rm -rf "${MODELS_DIR}/sense-voice"
  mkdir -p "${MODELS_DIR}/sense-voice"
  if [[ -d "${stage}/${SENSEVOICE_DIRNAME}" ]]; then
    cp -R "${stage}/${SENSEVOICE_DIRNAME}/." "${MODELS_DIR}/sense-voice/"
  else
    cp -R "${stage}/." "${MODELS_DIR}/sense-voice/"
  fi
  rm -rf "${stage}"
  ok "SenseVoice 解压完成"
}

# ---------------------------------------------------------------- V2 模型
# 通用 tar.bz2 模型下载：包内顶层通常是一个 <name>/ 目录，解压后剥掉该层，
# 落成扁平的 <models>/<dest_name>/。完整性校验以“目标文件存在 + 缓存档案可读”
# 为准；FORCE=1 时强制重下重解。
fetch_v2_tar() {
  local dirname="$1" url="$2" sha="$3" dest_name="$4" label="$5" marker="$6"

  local dest="${MODELS_DIR}/${dest_name}"
  if [[ -f "${dest}/${marker}" && "${FORCE}" -eq 0 ]] \
     && compgen -G "${dest}/*.onnx" >/dev/null 2>&1; then
    skip "${label} (${dest_name}/ 已完整)"
    return 0
  fi

  mkdir -p "${CACHE_DIR}" "${MODELS_DIR}"
  local tarball="${CACHE_DIR}/${dirname}.tar.bz2"

  # 已存在的缓存档案先做一次可读性校验，坏了就删掉重下
  if [[ -f "${tarball}" && "${FORCE}" -eq 0 ]]; then
    if ! tar -tjf "${tarball}" >/dev/null 2>&1; then
      log "${label} 缓存档案损坏，重新下载"
      rm -f "${tarball}"
    fi
  fi
  download "${url}" "${tarball}" "${sha}" "${dirname}.tar.bz2"

  log "解压到 ${dest}/"
  local stage; stage="$(mktemp -d "${TMPDIR:-/tmp}/whispr-models.XXXXXX")"
  tar -xjf "${tarball}" -C "${stage}" || { rm -rf "${stage}"; die "解压失败: ${tarball}"; }

  rm -rf "${dest}"
  mkdir -p "${dest}"
  if [[ -d "${stage}/${dirname}" ]]; then
    cp -R "${stage}/${dirname}/." "${dest}/"
  else
    # 兜底：若只有一个顶层目录就剥掉它，否则直接拷贝
    local tops=("${stage}"/*)
    if [[ ${#tops[@]} -eq 1 && -d "${tops[0]}" ]]; then
      cp -R "${tops[0]}/." "${dest}/"
    else
      cp -R "${stage}/." "${dest}/"
    fi
  fi
  rm -rf "${stage}"
  [[ -f "${dest}/${marker}" ]] || die "${label} 解压后缺少 ${marker}"
  compgen -G "${dest}/*.onnx" >/dev/null 2>&1 \
    || die "${label} 解压后缺少 .onnx 模型文件"
  ok "${label} 解压完成"
}

fetch_v2_denoiser() {
  download "${GTCRN_URL}" "${MODELS_DIR}/denoiser/gtcrn_simple.onnx" \
    "${GTCRN_SHA}" "GTCRN gtcrn_simple.onnx"
}

fetch_v2_streaming() {
  fetch_v2_tar "${STREAMING_DIRNAME}" "${STREAMING_URL}" "${STREAMING_SHA}" \
    "streaming-zh-en" "流式 Zipformer 中英预览" "tokens.txt"
}

fetch_v2_firered() {
  fetch_v2_tar "${FIRERED_DIRNAME}" "${FIRERED_URL}" "${FIRERED_SHA}" \
    "firered-asr2" "FireRedASR-2 中英定稿" "tokens.txt"
}

fetch_v2_punct() {
  # punct 模型包只有 model.int8.onnx / tokens.json（没有 tokens.txt）
  fetch_v2_tar "${PUNCT_DIRNAME}" "${PUNCT_URL}" "${PUNCT_SHA}" \
    "punct-zh-en" "CT-Transformer 中英标点" "model.int8.onnx"
}

fetch_v2_speaker() {
  download "${SPEAKER_URL}" "${MODELS_DIR}/speaker/campplus_zh_en.onnx" \
    "${SPEAKER_SHA}" "CAM++ 声纹 campplus_zh_en.onnx"
}

# ---------------------------------------------------------------- V5 qwen3
# 包内结构：<QWEN3_DIRNAME>/{conv_frontend.onnx,encoder.int8.onnx,
#            decoder.int8.onnx,tokenizer/{vocab.json,merges.txt,...}}
# 解压后如果缺四件套（旧版包名/结构变动）直接失败，不留半截目录。
qwen3_complete() {
  local d="${MODELS_DIR}/qwen3-asr-0.6b-int8"
  [[ -f "${d}/conv_frontend.onnx" ]] || return 1
  [[ -f "${d}/encoder.int8.onnx" || -f "${d}/encoder.onnx" ]] || return 1
  [[ -f "${d}/decoder.int8.onnx" || -f "${d}/decoder.onnx" ]] || return 1
  [[ -f "${d}/tokenizer/vocab.json" ]] || return 1
  [[ -f "${d}/tokenizer/merges.txt" ]] || return 1
  [[ -f "${d}/tokenizer/tokenizer_config.json" ]] || return 1
  return 0
}

fetch_qwen3() {
  local d="${MODELS_DIR}/qwen3-asr-0.6b-int8"
  if [[ -d "${d}" ]] && ! qwen3_complete && [[ "${FORCE}" -eq 0 ]]; then
    # 半截目录（上次解压被中断 / 老包结构）：清掉重建，但保留已下的缓存包
    log "qwen3-asr-0.6b-int8/ 不完整，重新解压"
    rm -rf "${d}"
  fi
  if qwen3_complete && [[ "${FORCE}" -eq 0 ]]; then
    skip "Qwen3-ASR-0.6B-INT8 (qwen3-asr-0.6b-int8/ 已完整)"
    return 0
  fi

  fetch_v2_tar "${QWEN3_DIRNAME}" "${QWEN3_URL}" "${QWEN3_SHA}" \
    "qwen3-asr-0.6b-int8" "Qwen3-ASR-0.6B-INT8" "conv_frontend.onnx"
  qwen3_complete || die "Qwen3-ASR 解压后缺少 conv_frontend/encoder/decoder/tokenizer 四件套"
  ok "Qwen3-ASR 就绪（设 WHISPR_QWEN3_DIR 可指向别处）"
}

fetch_v2() {
  if [[ "${FETCH_V2_DENOISER}" -eq 1 ]]; then fetch_v2_denoiser; fi
  if [[ "${FETCH_V2_STREAMING}" -eq 1 ]]; then fetch_v2_streaming; fi
  if [[ "${FETCH_V2_FIRERED}" -eq 1 ]]; then fetch_v2_firered; fi
  if [[ "${FETCH_V2_PUNCT}" -eq 1 ]]; then fetch_v2_punct; fi
  if [[ "${FETCH_V2_SPEAKER}" -eq 1 ]]; then fetch_v2_speaker; fi
}

# ---------------------------------------------------------------- whisper.cpp
# 模型是单文件 ggml 量化格式，直接下到 <models>/whisper/。
# curl -C - 断点续传对 800MB+ 的大模型很有用（下载节点偶尔 429/超时）。
fetch_whisper_model() {
  local file="$1" sha="$2" label="$3"
  local url="${HF_ENDPOINT_BASE}/${WHISPER_HF_REPO}/resolve/main/${file}"
  download "${url}" "${MODELS_DIR}/whisper/${file}" "${sha}" "${label}"
}

fetch_whisper() {
  mkdir -p "${MODELS_DIR}/whisper"
  if [[ "${FETCH_WHISPER_LARGE}" -eq 1 ]]; then
    fetch_whisper_model "${WHISPER_LARGE_FILE}" "${WHISPER_LARGE_SHA}" \
      "whisper ${WHISPER_LARGE_FILE}（高精度，约 834 MB）"
  fi
  if [[ "${FETCH_WHISPER_TINY}" -eq 1 ]]; then
    fetch_whisper_model "${WHISPER_TINY_FILE}" "${WHISPER_TINY_SHA}" \
      "whisper ${WHISPER_TINY_FILE}（轻量，约 75 MB）"
  fi
}

# ---------------------------------------------------------------- 汇总
report() {
  echo
  log "模型文件路径："
  local f
  for f in "${MODELS_DIR}/silero_vad.onnx" \
           "${MODELS_DIR}/ten-vad.onnx" \
           "${MODELS_DIR}/sense-voice/model.int8.onnx" \
           "${MODELS_DIR}/sense-voice/tokens.txt"; do
    if [[ -f "${f}" ]]; then
      printf '  %-52s %8s\n' "${f}" "$(du -h "${f}" | awk '{print $1}')"
    fi
  done
  if [[ -d "${MODELS_DIR}/whisper" ]]; then
    local w
    for w in "${MODELS_DIR}"/whisper/ggml-*.bin; do
      [[ -f "${w}" ]] || continue
      printf '  %-52s %8s\n' "${w}" "$(du -h "${w}" | awk '{print $1}')"
    done
  fi
  local v2f
  for v2f in "${MODELS_DIR}/denoiser/gtcrn_simple.onnx" \
             "${MODELS_DIR}/speaker/campplus_zh_en.onnx" \
             "${MODELS_DIR}/qwen3-asr-0.6b-int8/conv_frontend.onnx"; do
    if [[ -f "${v2f}" ]]; then
      printf '  %-52s %8s\n' "${v2f}" "$(du -h "${v2f}" | awk '{print $1}')"
    fi
  done
  echo
  log "sense-voice/ 目录内容："
  ( cd "${MODELS_DIR}/sense-voice" && ls -1 | sed 's/^/    /' ) || true
  local v2d
  for v2d in streaming-zh-en firered-asr2 punct-zh-en qwen3-asr-0.6b-int8; do
    if [[ -d "${MODELS_DIR}/${v2d}" ]]; then
      echo
      log "${v2d}/ 目录内容："
      ( cd "${MODELS_DIR}/${v2d}" && ls -1 | sed 's/^/    /' ) || true
    fi
  done
  echo
  log "可在配置中引用（whispr 默认即使用这些路径）："
  printf '  WHISPR_VAD_MODEL=%s\n'   "${MODELS_DIR}/silero_vad.onnx"
  if [[ -f "${MODELS_DIR}/ten-vad.onnx" ]]; then
    printf '  （可选 TEN-VAD：WHISPR_VAD_BACKEND=ten 或 IPC "vad_backend":"ten"）\n'
  fi
  printf '  WHISPR_ASR_MODEL_DIR=%s\n' "${MODELS_DIR}/sense-voice"
  if [[ -f "${MODELS_DIR}/whisper/${WHISPER_TINY_FILE}" ]]; then
    printf '  WHISPR_WHISPER_MODEL=%s\n' "${MODELS_DIR}/whisper/${WHISPER_TINY_FILE}"
  fi
  if [[ -f "${MODELS_DIR}/whisper/${WHISPER_LARGE_FILE}" ]]; then
    printf '  WHISPR_WHISPER_MODEL=%s\n' "${MODELS_DIR}/whisper/${WHISPER_LARGE_FILE}"
  fi
}

main() {
  log "模型目录: ${MODELS_DIR}"
  mkdir -p "${MODELS_DIR}"
  fetch_silero
  fetch_sensevoice
  fetch_whisper
  if [[ "${FETCH_TEN_VAD}" -eq 1 ]]; then fetch_ten_vad; fi
  fetch_v2
  if [[ "${FETCH_QWEN3}" -eq 1 ]]; then fetch_qwen3; fi
  report
  log "全部模型就绪 ${C_GREEN}✓${C_RESET}"
}

main "$@"
