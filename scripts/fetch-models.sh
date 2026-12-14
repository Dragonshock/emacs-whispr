#!/usr/bin/env bash
#
# fetch-models.sh -- 下载 emacs-whispr 默认模型到 ~/.whispr/models/
#
#   silero_vad.onnx                  Silero VAD（语音活动检测）
#   sense-voice/                     sherpa-onnx SenseVoice-Small INT8（中英日韩粤）
#   whisper/ggml-*.bin               whisper.cpp 模型（仅 --whisper / --whisper-tiny 时）
#
# 幂等：文件已存在且校验通过即跳过；--force 强制重新下载。
# 全部模型落在用户目录，不进 git，不污染系统。
#
# 用法：
#   bash scripts/fetch-models.sh [--models-dir <dir>] [--force] [--whisper|--whisper-tiny]
#
#   --models-dir <dir>  模型根目录（默认 ~/.whispr/models 或 $WHISPR_MODELS_DIR）。
#                       下载缓存随之落到 <dir>/.cache/，方便完全隔离的离线/CI 场景。
#   --force, -f         忽略已有文件，强制重新下载。
#   --whisper           额外下载 whisper.cpp 高精度模型 ggml-large-v3-turbo-q8_0.bin
#                       （约 834 MB，放在 <models>/whisper/）。
#   --whisper-tiny      额外下载轻量模型 ggml-tiny.bin（约 75 MB），
#                       便于快速离线 CI / 单元测试验证 Whisper 引擎。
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
while [[ $# -gt 0 ]]; do
  case "$1" in
    --force|-f) FORCE=1; shift ;;
    --whisper)  FETCH_WHISPER_LARGE=1; shift ;;
    --whisper-tiny) FETCH_WHISPER_TINY=1; shift ;;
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
  local tmp="${dest}.part.$$"
  log "下载 ${label}"
  log "      <- ${url}"
  curl -fSL --retry 3 --retry-delay 2 --connect-timeout 20 -C - -o "${tmp}" "${url}" \
    || { rm -f "${tmp}"; die "下载失败: ${url}"; }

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
  echo
  log "sense-voice/ 目录内容："
  ( cd "${MODELS_DIR}/sense-voice" && ls -1 | sed 's/^/    /' ) || true
  echo
  log "可在配置中引用（whispr 默认即使用这些路径）："
  printf '  WHISPR_VAD_MODEL=%s\n'   "${MODELS_DIR}/silero_vad.onnx"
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
  report
  log "全部模型就绪 ${C_GREEN}✓${C_RESET}"
}

main "$@"
