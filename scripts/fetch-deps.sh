#!/usr/bin/env bash
#
# fetch-deps.sh -- 拉取 emacs-whispr 的固定版本 C/C++ 依赖到 third_party/
#
# 幂等：已存在且校验通过的文件会直接跳过；加 --force 可强制重新下载。
# 不做任何系统级安装，不修改 Homebrew / Nix 环境。
#
# 依赖清单（版本均已核实）：
#   miniaudio      0.11.26  单头文件（音频采集 + 状态化重采样）
#   yyjson         0.13.0   单头 + 单源（NDJSON 协议编解码）
#   sherpa-onnx    v1.13.8  macOS arm64 shared no-tts 预编译动态库
#   whisper.cpp    v1.9.6   源码（M3 的第二个 ASR 引擎，静态编入，Metal GPU）
#
# 说明：sherpa-onnx 官方 osx-arm64 shared 发布包只包含 lib/*.dylib，
# 不包含头文件；因此 C API 头（sherpa-onnx/c-api/c-api.h）按同一 v1.13.8
# tag 从源码仓库拉取并校验 SHA-256，放在 third_party/sherpa-onnx/include/ 下。
#
# whisper.cpp 是纯源码依赖：CMake 以 add_subdirectory 静态集成（见 CMakeLists.txt），
# 所以这里只需要把 tag tarball 解到 third_party/whisper.cpp/，不做任何系统安装。

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
TP_DIR="${ROOT_DIR}/third_party"
CACHE_DIR="${TP_DIR}/.cache"

FORCE=0
for arg in "$@"; do
  case "${arg}" in
    --force|-f) FORCE=1 ;;
    -h|--help)
      # 打印脚本头部注释块（到第一个非注释行为止），不用维护行号范围
      awk 'NR == 1 { next } /^#/ { sub(/^# ?/, ""); print; next } { exit }' "${BASH_SOURCE[0]}"
      exit 0
      ;;
    *)
      echo "fetch-deps: 未知参数 ${arg}" >&2
      exit 2
      ;;
  esac
done

# ---------------------------------------------------------------- 固定版本信息
MINIAUDIO_VERSION="0.11.26"
MINIAUDIO_URL="https://raw.githubusercontent.com/mackron/miniaudio/${MINIAUDIO_VERSION}/miniaudio.h"
MINIAUDIO_SHA="6b376c7fbb1352ba1e0e432ab66069b335ea9405e45cb6c30b97ef0f3c9c3e0e"

YYJSON_VERSION="0.13.0"
YYJSON_BASE_URL="https://raw.githubusercontent.com/ibireme/yyjson/${YYJSON_VERSION}/src"
YYJSON_H_SHA="ef803cda5c06b8962face6dfa39c3284b3bcf3e73f4d7317664690cc779679ca"
YYJSON_C_SHA="d2d58ef0a3b2267862dc363832c4f3185fd375aea933d5d3419d1a940d6ece2e"

SHERPA_VERSION="1.13.8"
SHERPA_ASSET="sherpa-onnx-v${SHERPA_VERSION}-osx-arm64-shared-no-tts-lib.tar.bz2"
SHERPA_URL="https://github.com/k2-fsa/sherpa-onnx/releases/download/v${SHERPA_VERSION}/${SHERPA_ASSET}"
SHERPA_SHA="f3e0cbd86cc3f38dad30c97921b40e9a8bcc6f2c943777eb76ad77176993e417"
SHERPA_CAPI_H_URL="https://raw.githubusercontent.com/k2-fsa/sherpa-onnx/v${SHERPA_VERSION}/sherpa-onnx/c-api/c-api.h"
SHERPA_CAPI_H_SHA="2a1b95084be8fd1deb3228fcad2fd3f7f0258b64582f7402281ec174c7b7f4ce"

WHISPER_VERSION="1.9.6"
WHISPER_ASSET="whisper.cpp-v${WHISPER_VERSION}.tar.gz"
WHISPER_URL="https://github.com/ggml-org/whisper.cpp/archive/refs/tags/v${WHISPER_VERSION}.tar.gz"
WHISPER_SHA="7ab15dc88022d2425ad94dcffd8abbf1b6d7018089b4e48d6b40780738e0b445"
# 解压后的顶层目录名（GitHub 的 archive tarball 用 <repo>-<tag-without-v>）
WHISPER_TOPDIR="whisper.cpp-${WHISPER_VERSION}"

# ---------------------------------------------------------------- 工具函数
C_RESET=$'\033[0m'; C_GREEN=$'\033[32m'; C_YELLOW=$'\033[33m'; C_BLUE=$'\033[34m'; C_RED=$'\033[31m'

log()  { printf '%s[deps]%s %s\n' "${C_BLUE}" "${C_RESET}" "$*"; }
ok()   { printf '%s  ok  %s %s\n' "${C_GREEN}" "${C_RESET}" "$*"; }
skip() { printf '%s skip %s %s\n' "${C_YELLOW}" "${C_RESET}" "$*"; }
die()  { printf '%s[fail]%s %s\n' "${C_RED}" "${C_RESET}" "$*" >&2; exit 1; }

sha256_of() {
  # macOS: shasum；Linux: sha256sum
  if command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "$1" | awk '{print $1}'
  else
    sha256sum "$1" | awk '{print $1}'
  fi
}

# download <url> <dest> <expected-sha256> <label>
download() {
  local url="$1" dest="$2" sha="$3" label="$4"

  if [[ -f "${dest}" && "${FORCE}" -eq 0 ]]; then
    local have
    have="$(sha256_of "${dest}")"
    if [[ "${have}" == "${sha}" ]]; then
      skip "${label} (已存在, sha256 匹配)"
      return 0
    fi
    log "${label} 已存在但校验失败，重新下载"
  fi

  mkdir -p "$(dirname "${dest}")"
  local tmp="${dest}.part.$$"
  log "下载 ${label} <- ${url}"
  curl -fSL --retry 3 --retry-delay 2 --connect-timeout 20 \
       -o "${tmp}" "${url}" || { rm -f "${tmp}"; die "下载失败: ${url}"; }

  local have
  have="$(sha256_of "${tmp}")"
  if [[ "${have}" != "${sha}" ]]; then
    rm -f "${tmp}"
    die "${label} SHA-256 不匹配
      期望: ${sha}
      实际: ${have}
     (上游可能重新打 tag；请人工核实后更新脚本中的 SHA)"
  fi
  mv -f "${tmp}" "${dest}"
  ok "${label} ($(du -h "${dest}" | awk '{print $1}'))"
}

# ---------------------------------------------------------------- miniaudio
fetch_miniaudio() {
  download "${MINIAUDIO_URL}" "${TP_DIR}/miniaudio/miniaudio.h" \
           "${MINIAUDIO_SHA}" "miniaudio ${MINIAUDIO_VERSION}"
}

# ---------------------------------------------------------------- yyjson
fetch_yyjson() {
  download "${YYJSON_BASE_URL}/yyjson.h" "${TP_DIR}/yyjson/yyjson.h" \
           "${YYJSON_H_SHA}" "yyjson ${YYJSON_VERSION} (yyjson.h)"
  download "${YYJSON_BASE_URL}/yyjson.c" "${TP_DIR}/yyjson/yyjson.c" \
           "${YYJSON_C_SHA}" "yyjson ${YYJSON_VERSION} (yyjson.c)"
}

# ---------------------------------------------------------------- sherpa-onnx
sherpa_complete() {
  local d="${TP_DIR}/sherpa-onnx"
  [[ -f "${d}/include/sherpa-onnx/c-api/c-api.h" ]] || return 1
  [[ -f "${d}/lib/libsherpa-onnx-c-api.dylib" ]] || return 1
  compgen -G "${d}/lib/libonnxruntime*.dylib" >/dev/null || return 1
  return 0
}

fetch_sherpa() {
  mkdir -p "${TP_DIR}/sherpa-onnx/lib" "${TP_DIR}/sherpa-onnx/include/sherpa-onnx/c-api" "${CACHE_DIR}"

  local tarball="${CACHE_DIR}/${SHERPA_ASSET}"
  if sherpa_complete && [[ "${FORCE}" -eq 0 ]]; then
    skip "sherpa-onnx ${SHERPA_VERSION} (include/ 与 lib/ 已完整)"
  else
    download "${SHERPA_URL}" "${tarball}" "${SHERPA_SHA}" "sherpa-onnx ${SHERPA_VERSION} 预编译包"

    log "解压 ${SHERPA_ASSET} -> third_party/sherpa-onnx/lib/"
    local stage
    stage="$(mktemp -d "${TMPDIR:-/tmp}/whispr-sherpa.XXXXXX")"
    trap 'rm -rf "${stage}"' RETURN
    tar -xjf "${tarball}" -C "${stage}"
    # 包内顶层目录形如 sherpa-onnx-v1.13.8-osx-arm64-shared-no-tts-lib/
    local src_lib
    src_lib="$(find "${stage}" -type d -name lib -maxdepth 2 | head -1)"
    [[ -n "${src_lib}" ]] || die "解压后未找到 lib/ 目录"
    rm -f "${TP_DIR}/sherpa-onnx/lib/"*.dylib
    cp -f "${src_lib}/"*.dylib "${TP_DIR}/sherpa-onnx/lib/"
    rm -rf "${stage}"
    trap - RETURN
    ok "已解压 dylib: $(cd "${TP_DIR}/sherpa-onnx/lib" && ls *.dylib | tr '\n' ' ')"
  fi

  # 头文件（发布包不含，从同 tag 源码拉取）
  download "${SHERPA_CAPI_H_URL}" \
           "${TP_DIR}/sherpa-onnx/include/sherpa-onnx/c-api/c-api.h" \
           "${SHERPA_CAPI_H_SHA}" "sherpa-onnx ${SHERPA_VERSION} (c-api.h)"
}

# ---------------------------------------------------------------- whisper.cpp
# 幂等判定不只看目录存在：解到一半的残留也必须能自愈。判据是
#   1) CMakeLists.txt 与 include/whisper.h 都在；
#   2) 版本标记文件与本次期望的 tag 一致。
# 版本标记由本脚本在解压成功后写入，手工 `git clone` 过来的目录也能靠
# CMakeLists.txt 里的版本号识别（见 whisper_version_of）。
whisper_version_of() {
  local f="${TP_DIR}/whisper.cpp/CMakeLists.txt"
  [[ -f "${f}" ]] || return 1
  local major minor patch
  major="$(sed -n 's/^set(WHISPER_VERSION_MAJOR \([0-9]*\)).*/\1/p' "${f}" | head -1)"
  minor="$(sed -n 's/^set(WHISPER_VERSION_MINOR \([0-9]*\)).*/\1/p' "${f}" | head -1)"
  patch="$(sed -n 's/^set(WHISPER_VERSION_PATCH \([0-9]*\)).*/\1/p' "${f}" | head -1)"
  [[ -n "${major}" && -n "${minor}" && -n "${patch}" ]] || return 1
  printf '%s.%s.%s\n' "${major}" "${minor}" "${patch}"
}

whisper_complete() {
  local d="${TP_DIR}/whisper.cpp"
  [[ -f "${d}/CMakeLists.txt" && -f "${d}/include/whisper.h" ]] || return 1
  [[ -f "${d}/src/whisper.cpp" ]] || return 1
  [[ -f "${d}/ggml/include/ggml.h" ]] || return 1
  local have
  have="$(whisper_version_of)" || return 1
  [[ "${have}" == "${WHISPER_VERSION}" ]] || return 1
  return 0
}

fetch_whisper_cpp() {
  local dest="${TP_DIR}/whisper.cpp"

  if whisper_complete && [[ "${FORCE}" -eq 0 ]]; then
    skip "whisper.cpp v${WHISPER_VERSION} (third_party/whisper.cpp 已就绪)"
    return 0
  fi

  mkdir -p "${CACHE_DIR}"
  local tarball="${CACHE_DIR}/${WHISPER_ASSET}"
  download "${WHISPER_URL}" "${tarball}" "${WHISPER_SHA}" "whisper.cpp v${WHISPER_VERSION} 源码包"

  log "解压 ${WHISPER_ASSET} -> third_party/whisper.cpp/"
  local stage
  stage="$(mktemp -d "${TMPDIR:-/tmp}/whispr-whisper.XXXXXX")"
  trap 'rm -rf "${stage}"' RETURN
  tar -xzf "${tarball}" -C "${stage}"

  local src_dir=""
  if [[ -d "${stage}/${WHISPER_TOPDIR}" ]]; then
    src_dir="${stage}/${WHISPER_TOPDIR}"
  else
    # 上游改了 tag 命名规则时的兜底：取唯一的顶层目录
    src_dir="$(find "${stage}" -mindepth 1 -maxdepth 1 -type d | head -1)"
  fi
  [[ -n "${src_dir}" && -f "${src_dir}/CMakeLists.txt" ]] \
    || die "解压后未找到 whisper.cpp 源码目录（顶层: $(ls -1 "${stage}")）"

  # 先删后拷：避免旧版本残留文件参与构建（add_subdirectory 会全量接管该目录）
  rm -rf "${dest}"
  mv "${src_dir}" "${dest}"
  printf 'v%s\n' "${WHISPER_VERSION}" > "${dest}/.whispr-version"
  rm -rf "${stage}"
  trap - RETURN
  ok "whisper.cpp v${WHISPER_VERSION}（$(du -sh "${dest}" | awk '{print $1}')）"
}

# ---------------------------------------------------------------- 校验汇总
verify_all() {
  local fail=0
  check_file() { [[ -f "$1" ]] && ok "$2" || { printf '%s  MISSING %s %s\n' "${C_RED}" "${C_RESET}" "$2"; fail=1; }; }

  log "校验 third_party/ 目录结构"
  check_file "${TP_DIR}/miniaudio/miniaudio.h"                          "third_party/miniaudio/miniaudio.h"
  check_file "${TP_DIR}/yyjson/yyjson.h"                                "third_party/yyjson/yyjson.h"
  check_file "${TP_DIR}/yyjson/yyjson.c"                                "third_party/yyjson/yyjson.c"
  check_file "${TP_DIR}/sherpa-onnx/include/sherpa-onnx/c-api/c-api.h"  "sherpa-onnx/include/sherpa-onnx/c-api/c-api.h"
  check_file "${TP_DIR}/sherpa-onnx/lib/libsherpa-onnx-c-api.dylib"     "sherpa-onnx/lib/libsherpa-onnx-c-api.dylib"
  compgen -G "${TP_DIR}/sherpa-onnx/lib/libonnxruntime*.dylib" >/dev/null \
    && ok "sherpa-onnx/lib/libonnxruntime*.dylib" \
    || { printf '%s  MISSING %s %s\n' "${C_RED}" "${C_RESET}" "libonnxruntime*.dylib"; fail=1; }
  if whisper_complete; then
    ok "whisper.cpp/include/whisper.h (v$(whisper_version_of))"
  else
    # 缺失不致命：CMakeLists.txt 会在没有 whisper.cpp 时跳过 Whisper 引擎（WHISPR_HAS_WHISPER_CPP=0）
    printf '%s  warn %s %s\n' "${C_YELLOW}" "${C_RESET}" "whisper.cpp 不完整（Whisper 引擎将不可用）"
  fi

  [[ "${fail}" -eq 0 ]] || die "依赖不完整，见上方 MISSING 标记"
}

# ---------------------------------------------------------------- main
main() {
  mkdir -p "${TP_DIR}"
  log "依赖目录: ${TP_DIR}"
  fetch_miniaudio
  fetch_yyjson
  fetch_sherpa
  fetch_whisper_cpp
  verify_all
  log "全部依赖就绪 ${C_GREEN}✓${C_RESET}"
  log "下一步: cmake -B build -G Ninja && cmake --build build"
}

main "$@"
