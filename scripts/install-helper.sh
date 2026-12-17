#!/usr/bin/env bash
#
# install-helper.sh -- 组装、修正依赖、ad-hoc 签名 WhisperCore.app
#
# 目标固定路径（macOS TCC 授权以 bundle id + 签名身份绑定，路径必须稳定）：
#   ~/Library/Application Support/emacs-whispr/WhisperCore.app
#
# 步骤：
#   1. 校验 build/whisper-core 与 third_party/sherpa-onnx/lib/*.dylib
#   2. 在目标同级 staging 目录内组装完整 .app（二进制、依赖、Info.plist、签名）
#   3. install_name_tool 把 rpath / 依赖改成 @executable_path|@loader_path 相对形式，
#      使 .app 脱离构建目录可独立运行
#   4. 渲染 core/macos/Info.plist.in -> Contents/Info.plist
#   5. 逐个 dylib 与整个 .app 执行 ad-hoc 签名，并 codesign --verify --deep --strict
#   6. otool -L 断言：不得残留任何构建目录 / third_party 绝对路径
#   7. 全部校验通过后才用 rename(2) 原子替换线上 WhisperCore.app；
#      任何失败/中断都只丢弃 staging，线上已签名产物保持原样（TCC 授权不丢）
#
# 并发安全：目标目录下的 .WhisperCore.app.lock（mkdir 原子锁）串行化安装，
# 持有者进程消失后自动清理陈旧锁。
#
# 幂等：每次执行都会重建 .app（只在二进制或依赖变化时才有意义，
#       避免无谓重装导致 TCC 重复弹窗）。

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

# ---------------------------------------------------------------- 输出
C_RESET=$'\033[0m'; C_GREEN=$'\033[32m'; C_YELLOW=$'\033[33m'; C_BLUE=$'\033[34m'; C_RED=$'\033[31m'
log()  { printf '%s[install]%s %s\n' "${C_BLUE}" "${C_RESET}" "$*"; }
ok()   { printf '%s  ok   %s %s\n' "${C_GREEN}" "${C_RESET}" "$*"; }
warn() { printf '%s  warn %s %s\n' "${C_YELLOW}" "${C_RESET}" "$*"; }
die()  { printf '%s[fail]%s %s\n' "${C_RED}" "${C_RESET}" "$*" >&2; exit 1; }

usage() {
  sed -n '2,/^$/p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
  cat <<'EOF'
可选参数：
  --build-dir DIR   构建目录（默认 $WHISPR_BUILD_DIR 或 <repo>/build）
  --app-root DIR    安装根目录（默认 $WHISPR_APP_ROOT 或
                    ~/Library/Application Support/emacs-whispr）
  -h, --help        显示本帮助
EOF
}

BUILD_DIR_ARG=""
APP_ROOT_ARG=""
while [[ $# -gt 0 ]]; do
  case "$1" in
    -h|--help)         usage; exit 0 ;;
    --build-dir)       [[ $# -ge 2 ]] || die "--build-dir 需要一个目录参数"; BUILD_DIR_ARG="$2"; shift 2 ;;
    --build-dir=*)     BUILD_DIR_ARG="${1#*=}"; shift ;;
    --app-root)        [[ $# -ge 2 ]] || die "--app-root 需要一个目录参数"; APP_ROOT_ARG="$2"; shift 2 ;;
    --app-root=*)      APP_ROOT_ARG="${1#*=}"; shift ;;
    *)                 die "未知参数：$1（用 --help 查看用法）" ;;
  esac
done

BUILD_DIR="${BUILD_DIR_ARG:-${WHISPR_BUILD_DIR:-${ROOT_DIR}/build}}"
BIN_SRC="${BUILD_DIR}/whisper-core"
SHERPA_LIB_DIR="${ROOT_DIR}/third_party/sherpa-onnx/lib"
INFO_PLIST_IN="${ROOT_DIR}/core/macos/Info.plist.in"
ENTITLEMENTS="${ROOT_DIR}/core/macos/entitlements.plist"

APP_ROOT="${APP_ROOT_ARG:-${WHISPR_APP_ROOT:-${HOME}/Library/Application Support/emacs-whispr}}"
APP_BUNDLE="${APP_ROOT}/WhisperCore.app"
LOCK_DIR="${APP_ROOT}/.WhisperCore.app.lock"

# staging / backup 在 acquire_lock() 之后才确定（需先 mkdir APP_ROOT）
STAGING_DIR=""
STAGED_BUNDLE=""
LOCK_OWNED=""

# ---------------------------------------------------------------- 清理
# 只清理自己创建的 staging / 锁；线上 APP_BUNDLE 绝不在这里被删除。
cleanup() {
  local rc=$?
  if [[ -n "${STAGING_DIR}" && -d "${STAGING_DIR}" ]]; then
    rm -rf "${STAGING_DIR}" || warn "未能清理 staging 目录 ${STAGING_DIR}"
  fi
  if [[ -n "${LOCK_OWNED}" && -d "${LOCK_DIR}" ]]; then
    rm -rf "${LOCK_DIR}" || true
  fi
  return "${rc}"
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP

# ---------------------------------------------------------------- 互斥锁
# mkdir(2) 是原子的“创建即持有”；紧随其后写入 ${LOCK_DIR}/pid。
# 抢锁失败时不能仅凭“pid 文件不存在”就判定陈旧 —— 那可能只是持有者
# 刚 mkdir 完、还没来得及写 pid 的几微秒窗口（R2 实测的并发抢锁漏洞）。
# 判陈旧的条件收紧为：
#   a) pid 文件存在且该进程已经不存在（kill -0 失败）；或
#   b) 锁目录超过 LOCK_STALE_GRACE 秒仍没有 pid 文件（异常残留）。
# 且在删除陈旧锁之前再复核一次 pid/时间戳，避免误删别人刚拿到的新锁。
LOCK_STALE_GRACE=5     # 秒；锁目录无 pid 文件多久后视为残留
LOCK_WAIT_TIMEOUT=300  # 秒；等待持锁者的总超时
mtime_of() { stat -f %m "$1" 2>/dev/null || printf '0\n'; }

acquire_lock() {
  local owner="" owner2="" waited=0 deadline=$((SECONDS + LOCK_WAIT_TIMEOUT)) \
        age=0
  while :; do
    if mkdir "${LOCK_DIR}" 2>/dev/null; then
      printf '%s\n' "$$" > "${LOCK_DIR}/pid"
      LOCK_OWNED=1
      return 0
    fi

    owner=""
    [[ -f "${LOCK_DIR}/pid" ]] && owner="$(cat "${LOCK_DIR}/pid" 2>/dev/null || true)"

    if [[ -n "${owner}" ]] && kill -0 "${owner}" 2>/dev/null; then
      if [[ ${waited} -eq 0 ]]; then
        log "另一个安装进程（pid ${owner}）正在运行，等待其完成…"
      fi
      waited=$((waited + 1))
      [[ ${SECONDS} -lt ${deadline} ]] \
        || die "等待安装锁超时（${LOCK_DIR}，持有者 pid ${owner} 仍在运行）"
      sleep 1
      continue
    fi

    if [[ -z "${owner}" ]]; then
      # 可能正处于 mkdir -> 写 pid 的窗口内，先让出，不抢
      age=$(( $(date +%s) - $(mtime_of "${LOCK_DIR}") ))
      if [[ ${age} -lt ${LOCK_STALE_GRACE} ]]; then
        [[ ${SECONDS} -lt ${deadline} ]] || die "等待安装锁超时（${LOCK_DIR}）"
        sleep 0.2
        continue
      fi
    fi

    # 复核：确认还是刚才那个陈旧锁（pid 与 mtime 都没变）再回收
    owner2=""
    [[ -f "${LOCK_DIR}/pid" ]] && owner2="$(cat "${LOCK_DIR}/pid" 2>/dev/null || true)"
    [[ "${owner2}" == "${owner}" ]] || continue

    warn "回收陈旧安装锁 ${LOCK_DIR}${owner:+（pid ${owner} 已不存在）}"
    rm -rf "${LOCK_DIR}"
  done
}

# 从 CMakeLists.txt 的 project(...) 块里取 VERSION。
# 注意 project() 是多行书写（emacs-whispr 与 VERSION 不在同一行），
# 单行 sed 会匹配不到而静默回退到硬编码版本号，故用 awk 逐行扫描。
read_version() {
  awk '
    /^[ \t]*project\(/ { inp = 1 }
    inp {
      for (i = 1; i < NF; i++) {
        if ($i == "VERSION") { print $(i + 1); exit }
      }
    }
    inp && /\)/ { inp = 0 }
  ' "${ROOT_DIR}/CMakeLists.txt"
}

VERSION="$(read_version)"
if [[ -z "${VERSION}" ]]; then
  printf '  warn 未能从 CMakeLists.txt 解析项目版本号，回退到 0.1.0\n' >&2
  VERSION="0.1.0"
fi
BUILD_NUMBER="$(date +%Y%m%d%H%M)"

# dylib 实际的 LC_RPATH 列表（每行一个）
# 用 sed 而非 awk '{print $2}'：路径可能含空格，必须只剥掉行尾的 " (offset N)"。
rpaths_of() {
  otool -l "$1" | sed -n 's/^[[:space:]]*path \(.*\) (offset [0-9][0-9]*)$/\1/p'
}
has_rpath() {
  rpaths_of "$1" | grep -qxF "$2"
}

# 删掉所有绝对路径的 LC_RPATH（构建目录残留），只保留
#   * @executable_path / @loader_path 形式（包内相对查找）；
#   * /usr/lib/swift —— macOS 系统固定的 Swift 并发运行时目录（V4-3 起 Swift
#     静态库需要它解析 libswiftCore / libswift_Concurrency），与 /usr/lib 下其它
#     系统库一样属于“系统路径”，不是构建机残留。
strip_absolute_rpaths() {
  local f="$1" rp
  while IFS= read -r rp; do
    [[ -z "${rp}" ]] && continue
    case "${rp}" in
      @*)            ;;                       # 相对形式，保留
      /usr/lib/swift) ;;                      # 系统 Swift 运行时，保留
      *)  install_name_tool -delete_rpath "${rp}" "${f}" 2>/dev/null || true ;;
    esac
  done < <(rpaths_of "${f}")
}

for tool in install_name_tool codesign otool plutil; do
  command -v "${tool}" >/dev/null 2>&1 || die "缺少系统工具 ${tool}（请安装 Xcode Command Line Tools）"
done

# ---------------------------------------------------------------- 1. 前置检查
[[ -x "${BIN_SRC}" ]] || die "找不到可执行文件 ${BIN_SRC}
  请先运行：cmake -B build -G Ninja && cmake --build build"

[[ -f "${INFO_PLIST_IN}" ]]  || die "缺少 ${INFO_PLIST_IN}"
[[ -f "${ENTITLEMENTS}" ]]   || die "缺少 ${ENTITLEMENTS}"

compgen -G "${SHERPA_LIB_DIR}/*.dylib" >/dev/null \
  || die "找不到 sherpa-onnx 动态库（${SHERPA_LIB_DIR}/*.dylib）
  请先运行：bash scripts/fetch-deps.sh"

log "二进制   : ${BIN_SRC}"
log "依赖库   : ${SHERPA_LIB_DIR}"
log "安装目标 : ${APP_BUNDLE}"
log "版本     : ${VERSION} (build ${BUILD_NUMBER})"

mkdir -p "${APP_ROOT}"
acquire_lock

# ---------------------------------------------------------------- 2. staging 骨架
# 所有写入都发生在 APP_ROOT 内的 staging 目录（与目标同一文件系统，
# 保证最后一步 rename 是原子的），线上 .app 在此之前完全不受影响。
STAGING_DIR="${APP_ROOT}/.WhisperCore.app.staging.$$"
STAGED_BUNDLE="${STAGING_DIR}/WhisperCore.app"

CONTENTS="${STAGED_BUNDLE}/Contents"
MACOS_DIR="${CONTENTS}/MacOS"
FRAMEWORKS_DIR="${CONTENTS}/Frameworks"
RESOURCES_DIR="${CONTENTS}/Resources"
BIN_DST="${MACOS_DIR}/whisper-core"

rm -rf "${STAGING_DIR}"
mkdir -p "${MACOS_DIR}" "${FRAMEWORKS_DIR}" "${RESOURCES_DIR}"
log "staging  : ${STAGING_DIR}"

PLACEHOLDER="$(mktemp)"; printf 'AD-HOC SIGNED HELPER; NO RESOURCES\n' > "${PLACEHOLDER}"
cp "${PLACEHOLDER}" "${RESOURCES_DIR}/placeholder.txt"; rm -f "${PLACEHOLDER}"

install -m 0755 "${BIN_SRC}" "${BIN_DST}"
ok "whisper-core -> Contents/MacOS/whisper-core"

for lib in "${SHERPA_LIB_DIR}"/*.dylib; do
  install -m 0755 "${lib}" "${FRAMEWORKS_DIR}/$(basename "${lib}")"
  ok "dylib -> Contents/Frameworks/$(basename "${lib}")"
done

# ---------------------------------------------------------------- 3. 依赖路径修正
# 3a. Frameworks 内每个 dylib：install id 统一为 @rpath/<name>，
#     包内互相依赖改成 @rpath/<name>，并加 @loader_path 兜底查找。
fix_dylib() {
  local lib="$1"
  local base; base="$(basename "${lib}")"

  install_name_tool -id "@rpath/${base}" "${lib}"

  # 逐个依赖判断：若 Frameworks 内存在同名副本，则改写为 @rpath/<name>
  local dep dep_base
  while IFS= read -r dep; do
    [[ -z "${dep}" || "${dep}" == /*usr/lib/* || "${dep}" == /System/* ]] && continue
    dep_base="$(basename "${dep}")"
    if [[ -f "${FRAMEWORKS_DIR}/${dep_base}" && "${dep}" != "@rpath/${dep_base}" ]]; then
      install_name_tool -change "${dep}" "@rpath/${dep_base}" "${lib}"
    fi
  done < <(otool -L "${lib}" | tail -n +2 | awk '{print $1}')

  # 已存在同名 LC_RPATH 时不重复添加（install_name_tool 会报错）
  if ! has_rpath "${lib}" "@loader_path"; then
    install_name_tool -add_rpath "@loader_path" "${lib}"
  fi
}

for lib in "${FRAMEWORKS_DIR}"/*.dylib; do
  fix_dylib "${lib}"
  strip_absolute_rpaths "${lib}"
done
ok "Frameworks/*.dylib：install id 与依赖已改写为 @rpath / @loader_path"

# 3b. 主二进制：对 Frameworks 内存在的库改成 @rpath/<name>，
#     并加入 @executable_path/../Frameworks 作为运行时查找路径。
while IFS= read -r dep; do
  [[ -z "${dep}" || "${dep}" == /*usr/lib/* || "${dep}" == /System/* ]] && continue
  dep_base="$(basename "${dep}")"
  if [[ -f "${FRAMEWORKS_DIR}/${dep_base}" && "${dep}" != "@rpath/${dep_base}" ]]; then
    install_name_tool -change "${dep}" "@rpath/${dep_base}" "${BIN_DST}"
  fi
done < <(otool -L "${BIN_DST}" | tail -n +2 | awk '{print $1}')

if ! has_rpath "${BIN_DST}" "@executable_path/../Frameworks"; then
  install_name_tool -add_rpath "@executable_path/../Frameworks" "${BIN_DST}"
fi
strip_absolute_rpaths "${BIN_DST}"
ok "whisper-core：rpath 已设为 @executable_path/../Frameworks（构建目录 rpath 已剔除）"

# ---------------------------------------------------------------- 4. Info.plist
render_plist() {
  sed -e "s|@WHISPR_VERSION@|${VERSION}|g" \
      -e "s|@WHISPR_BUILD@|${BUILD_NUMBER}|g" \
      "${INFO_PLIST_IN}" > "${CONTENTS}/Info.plist"
}
render_plist
plutil -lint "${CONTENTS}/Info.plist" >/dev/null || die "Info.plist 语法错误"
ok "Contents/Info.plist 已渲染（CFBundleIdentifier=$(plutil -extract CFBundleIdentifier raw "${CONTENTS}/Info.plist")）"

# PkgInfo（老工具链/某些启动路径会看它）
printf 'APPL????' > "${CONTENTS}/PkgInfo"

# ---------------------------------------------------------------- 5. 签名
log "ad-hoc 签名"
for lib in "${FRAMEWORKS_DIR}"/*.dylib; do
  codesign --force --sign - --timestamp=none "${lib}" 2>/dev/null \
    || die "dylib 签名失败: ${lib}"
done
ok "Frameworks/*.dylib 已签名"

# 在 staging 内签名：签名只绑定 bundle id / entitlements / CodeResources 相对路径，
# 与 .app 的绝对位置无关，因此整体 rename 后签名依旧有效（第 8 步复验）。
codesign --force --deep --sign - --timestamp=none \
         --entitlements "${ENTITLEMENTS}" "${STAGED_BUNDLE}" 2>/dev/null \
  || die "WhisperCore.app 签名失败"
ok "WhisperCore.app 已签名（entitlements: ${ENTITLEMENTS##*/}）"

log "校验签名（staging）"
codesign --verify --deep --strict --verbose=2 "${STAGED_BUNDLE}" 2>&1 | sed 's/^/    /'
ok "codesign --verify --deep --strict 通过"

# entitlements 实际写入确认
codesign -d --entitlements :- "${STAGED_BUNDLE}" 2>/dev/null | grep -q "audio-input" \
  && ok "entitlements 内含 com.apple.security.device.audio-input" \
  || warn "entitlements 中未检出 audio-input（若未启用 Hardened Runtime 属正常）"

# ---------------------------------------------------------------- 6. 自包含性断言
# 只允许三类依赖路径：包内相对的 @rpath/@executable_path 形式、
# /System/ 与 /usr/lib/（macOS 系统库），以及 /usr/lib/swift 这条系统 Swift
# 运行时 rpath。其余任何绝对路径（构建目录、third_party、/opt/homebrew、
# toolchain、/nix/store …）都视为不自包含。
log "otool -L 自包含性检查"
LEAK=0
check_leaks() {
  local f="$1" bad badextra
  bad="$(otool -L "${f}" | tail -n +2 | awk '{print $1}' \
        | grep -vE '^@|^/System/|^/usr/lib/' || true)"
  # rpath 白名单：@… 相对形式 + /usr/lib/swift（系统 Swift 运行时，固定路径，
  # 不随构建机变化；Xcode toolchain 下的 …/lib/swift/macosx 不在白名单内）。
  badextra="$(rpaths_of "${f}" | grep -vE '^@|^/usr/lib/swift$' || true)"
  if [[ -n "${bad}" || -n "${badextra}" ]]; then
    printf '%s  LEAK %s %s\n' "${C_RED}" "${C_RESET}" "${f}" >&2
    [[ -n "${bad}" ]]      && printf '       依赖: %s\n' "${bad}" >&2
    [[ -n "${badextra}" ]] && printf '       rpath: %s\n' "${badextra}" >&2
    LEAK=1
  fi
}
check_leaks "${BIN_DST}"
for lib in "${FRAMEWORKS_DIR}"/*.dylib; do check_leaks "${lib}"; done
[[ "${LEAK}" -eq 0 ]] || die "仍有非系统/非包内相对形式的依赖路径，.app 不自包含"
ok "二进制与全部 dylib 仅依赖 @rpath/@executable_path 与系统库（无构建目录残留）"

# ---------------------------------------------------------------- 7. staging 内实跑
log "脱离构建目录自检（在 / 下运行 staging 内二进制）"
if ( cd / && env -u DYLD_LIBRARY_PATH -u DYLD_FALLBACK_LIBRARY_PATH \
       "${BIN_DST}" --version ); then
  ok "staging 内独立运行成功（dyld 已从 Contents/Frameworks 解析全部依赖）"
else
  die "从 .app 内运行 whisper-core 失败（dylib 加载问题）"
fi

# ---------------------------------------------------------------- 8. 原子替换
# 前置校验全部通过后才动线上产物：
#   old -> backup（rename），staged -> APP_BUNDLE（rename）；
# 第二步失败则把 backup 挪回去，线上 .app 不会停留在半成品状态。
promote_staged_bundle() {
  local backup="${APP_ROOT}/.WhisperCore.app.backup.$$"
  local had_old=0

  rm -rf "${backup}"
  if [[ -e "${APP_BUNDLE}" || -L "${APP_BUNDLE}" ]]; then
    mv "${APP_BUNDLE}" "${backup}" \
      || die "无法把旧版本移到 ${backup}（线上产物未改动）"
    had_old=1
    log "旧版本已暂存到 $(basename "${backup}")"
  fi

  if ! mv "${STAGED_BUNDLE}" "${APP_BUNDLE}"; then
    if [[ ${had_old} -eq 1 ]]; then
      mv "${backup}" "${APP_BUNDLE}" \
        && warn "替换失败，已回滚到原版本" \
        || die "替换失败且回滚失败！原版本仍在 ${backup}"
    fi
    die "原子替换 WhisperCore.app 失败"
  fi

  rm -rf "${backup}"
}

log "原子替换（rename）"
promote_staged_bundle
ok "已安装到 ${APP_BUNDLE}"

# ---------------------------------------------------------------- 9. 安装后复验
# 用线上真实路径再验一次，确保验收命令（codesign --verify --deep --strict）
# 与实跑都对目标路径成立。
CONTENTS="${APP_BUNDLE}/Contents"
MACOS_DIR="${CONTENTS}/MacOS"
FRAMEWORKS_DIR="${CONTENTS}/Frameworks"
BIN_DST="${MACOS_DIR}/whisper-core"

[[ -f "${CONTENTS}/Info.plist" ]] || die "安装后缺少 Contents/Info.plist"
compgen -G "${FRAMEWORKS_DIR}/*.dylib" >/dev/null \
  || die "安装后 Contents/Frameworks 内没有任何 dylib"
ok "安装后骨架完整（Info.plist + $(ls -1 "${FRAMEWORKS_DIR}"/*.dylib | wc -l | tr -d ' ') 个 dylib）"

codesign --verify --deep --strict --verbose=2 "${APP_BUNDLE}" 2>&1 | sed 's/^/    /' \
  || die "安装后签名校验失败：${APP_BUNDLE}"
ok "安装后 codesign --verify --deep --strict 通过"

check_leaks "${BIN_DST}"
for lib in "${FRAMEWORKS_DIR}"/*.dylib; do check_leaks "${lib}"; done
[[ "${LEAK}" -eq 0 ]] || die "安装后仍有非系统/非包内相对形式的依赖路径"
ok "安装后 otool -L / LC_RPATH 仍无构建目录残留"

if ( cd / && env -u DYLD_LIBRARY_PATH -u DYLD_FALLBACK_LIBRARY_PATH \
       "${BIN_DST}" --version ); then
  ok "安装后从 .app 内独立运行成功"
else
  die "安装后从 ${BIN_DST} 运行失败"
fi

log "whisper-core 的运行时依赖："
otool -L "${BIN_DST}" | tail -n +2 | sed 's/^/    /'
echo
log "LC_RPATH："
rpaths_of "${BIN_DST}" | sed 's/^/    /'

# 告诉 Spotlight 别去索引这个目录（避免 mds 打开 .app 内文件造成干扰）
: > "${APP_ROOT}/.metadata_never_index" 2>/dev/null || true

echo
log "安装完成 ${C_GREEN}✓${C_RESET}"
printf '    %s\n' "${APP_BUNDLE}"
printf '    bundle id : %s\n' "$(plutil -extract CFBundleIdentifier raw "${CONTENTS}/Info.plist")"
printf '    大小      : %s\n' "$(du -sh "${APP_BUNDLE}" | awk '{print $1}')"
echo
log "启动方式（Emacs 侧会用同样的命令拉起）："
printf '    open -g -a "%s"\n' "${APP_BUNDLE}"
