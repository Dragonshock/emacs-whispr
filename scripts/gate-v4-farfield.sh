#!/usr/bin/env bash
#
# gate-v4-farfield.sh -- V4 远场召回门禁（蓝图 §4.1）的可复现脚本
#
# 统计口径（**唯一口径**，报告里必须用这个，不许临场改）：
#   * 一次 final = 核心 JSON 流里 ev == "final" 的一条事件；
#   * **有效 final** = 文本长度 >= 4 个字符，且文本（去掉首尾空白后）不在
#     下面的精确填充集合里：
#        嗯 / 嗯嗯 / 好的 / 好 / 对 / 啊 / 哦 / 嗯，好的 / 嗯，好的。 / 嗯好的 /
#        嗯好的。 / 嗯，好吧 / 那个 / 呃
#   * **抽吸伪影** = 文本里包含子串「嗯，好的」或「嗯好的」（独立统计，
#     门禁要求为 0）；
#   * 每条用例跑 --runs 次（默认 2），取**最差一次**（有效最少 / 伪影最多）
#     作为上报证据。
#
# 失败模式（**不允许静默跳过**：换台机器就“恒真”的门禁没有意义）
#   * 源录音 `20261217_084431.wav` 不存在        → FAIL（打印缺失路径）
#   * 历史录音 `20261215_*.wav` 不存在           → FAIL（打印缺失路径）
#   * 65 s / 60 s 远场最差一轮：有效 < 7 或伪影 > 0 → FAIL
#   * 30 s 静音/底噪切片 finals != 0             → FAIL
#   * 历史录音低于基线（有效 final / 总数）        → FAIL
#       102114（中文会议 408.5 s）：基线 55 finals / 53 valid
#       223505（英文演讲 224.6 s）：基线 26 finals / 26 valid
#     （基线取自 V4-5 R3 的两次最差实测；DSP 改动后若确实变好，请连同基线
#      一起更新并写明理由，不允许只降门槛。）
#
# 用法：
#   bash scripts/gate-v4-farfield.sh [--build-dir DIR] [--runs N]
#
# 依赖：ffmpeg（切切片）、构建好的 whisper-core、firered 模型与真实录音。

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${WHISPR_BUILD_DIR:-${ROOT_DIR}/build}"
CORE="${BUILD_DIR}/whisper-core"
AUDIO_DIR="${WHISPR_AUDIO_DIR:-$HOME/.whispr/audio}"
RUNS=2
TMP="${TMPDIR:-/tmp}/whispr-gate-v4"
PYTHON="${PYTHON:-python3}"
STAT="${SCRIPT_DIR}/gate-v4-farfield.py"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --build-dir) BUILD_DIR="$2"; CORE="${BUILD_DIR}/whisper-core"; shift 2 ;;
    --build-dir=*) BUILD_DIR="${1#*=}"; CORE="${BUILD_DIR}/whisper-core"; shift ;;
    --runs) RUNS="$2"; shift 2 ;;
    -h|--help) sed -n '2,26p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "未知参数：$1" >&2; exit 2 ;;
  esac
done

[[ -x "${CORE}" ]] || { echo "找不到 ${CORE}（先 cmake --build ${BUILD_DIR}）" >&2; exit 2; }
command -v ffmpeg >/dev/null || { echo "需要 ffmpeg 切测试切片" >&2; exit 2; }
mkdir -p "${TMP}"

log() { printf '\033[34m[gate]\033[0m %s\n' "$*"; }
slice() { ffmpeg -hide_banner -loglevel error -y -ss "$2" -t "$3" -i "$1" \
            -c:a pcm_s16le -ar 16000 -ac 1 "$4"; }

# measure <wav> <true|false> <lang> -> 打印一句统计，并在全局变量里留下数值
measure() {
  local out
  out="$("${PYTHON}" "${STAT}" "${CORE}" "$1" "$2" "$3")"
  echo "    $(basename "${1}") farfield=$2 → ${out}"
  M_FINALS=$(sed -n 's/.*finals=\([0-9]*\).*/\1/p' <<< "${out}")
  M_VALID=$(sed -n 's/.*valid=\([0-9]*\).*/\1/p' <<< "${out}")
  M_ART=$(sed -n 's/.*art=\([0-9]*\).*/\1/p' <<< "${out}")
}

FAIL=0
SRC="${AUDIO_DIR}/20261217_084431.wav"
if [[ -r "${SRC}" ]]; then
  log "切片 ${SRC}"
  slice "${SRC}" 380 65 "${TMP}/ff_380_445.wav"
  slice "${SRC}" 380 60 "${TMP}/ff_380_440.wav"
  slice "${SRC}" 3980 30 "${TMP}/ff_silence30.wav"
  slice "${SRC}" 1400 30 "${TMP}/ff_roomtone30.wav"
  ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i "anoisesrc=d=30:c=pink:a=0.004:seed=42" \
    -f lavfi -i "sine=frequency=50:duration=30:sample_rate=16000" \
    -filter_complex "[0:a]volume=1.0[p];[1:a]volume=0.002[h];[p][h]amix=inputs=2:duration=first:weights=1 1,pan=mono|c0=c0[a]" \
    -map "[a]" -ar 16000 -ac 1 -c:a pcm_s16le "${TMP}/ff_acnoise30.wav"

  for spec in "ff_380_445.wav:65s" "ff_380_440.wav:60s"; do
    wav="${TMP}/${spec%%:*}"; tag="${spec##*:}"
    log "${tag} 远场 ≥7 有效且 0 伪影（取 ${RUNS} 次最差）"
    worst_valid=9999; worst_art=0
    for _ in $(seq 1 "${RUNS}"); do
      measure "${wav}" true zh
      (( M_VALID < worst_valid )) && worst_valid="${M_VALID}"
      (( M_ART > worst_art )) && worst_art="${M_ART}"
    done
    echo "  → ${tag} farfield=true 最差：有效=${worst_valid} 伪影=${worst_art}"
    if (( worst_valid < 7 || worst_art > 0 )); then
      echo "  ✗ ${tag} 未达标（要求 有效>=7 且 伪影=0）" >&2
      FAIL=1
    fi
    log "${tag} 对照 farfield=false（只记录，不设门槛）"
    for _ in $(seq 1 "${RUNS}"); do measure "${wav}" false zh; done
  done

  log "30 s 静音 / 底噪：必须 0 finals"
  for f in ff_silence30 ff_acnoise30 ff_roomtone30; do
    measure "${TMP}/${f}.wav" true zh
    if [[ "${M_FINALS}" != "0" ]]; then
      echo "  ✗ ${f} 期望 0 finals，实际 ${M_FINALS}" >&2
      FAIL=1
    fi
  done
else
  echo "  ✗ 找不到源录音：${SRC}" >&2
  echo "    门禁不允许静默跳过（换机器就恒真）。请设置 WHISPR_AUDIO_DIR 指向真实录音目录。" >&2
  FAIL=1
fi

log "历史录音不退化（V4-5 R3 基线；低于基线即 FAIL）"
# check_history <wav> <lang> <baseline_finals> <baseline_valid>
check_history() {
  local wav="$1" lang="$2" base_f="$3" base_v="$4"
  local worst_f=9999 worst_v=9999
  for _ in $(seq 1 "${RUNS}"); do
    measure "${wav}" true "${lang}"
    (( M_FINALS < worst_f )) && worst_f="${M_FINALS}"
    (( M_VALID < worst_v )) && worst_v="${M_VALID}"
  done
  echo "  → $(basename "${wav}") farfield=true 最差：finals=${worst_f} valid=${worst_v}（基线 finals=${base_f} valid=${base_v}）"
  for _ in $(seq 1 "${RUNS}"); do measure "${wav}" false "${lang}"; done
  if (( worst_f < base_f || worst_v < base_v )); then
    echo "  ✗ $(basename "${wav}") 低于基线（finals ${worst_f}<${base_f} 或 valid ${worst_v}<${base_v}）" >&2
    FAIL=1
  fi
}
for pair in "20261215_102114.wav:zh:55:53" "20261215_223505.wav:en:26:26"; do
  IFS=: read -r name lang base_f base_v <<< "${pair}"
  wav="${AUDIO_DIR}/${name}"
  if [[ ! -r "${wav}" ]]; then
    echo "  ✗ 找不到历史录音：${wav}（门禁不允许跳过）" >&2
    FAIL=1
    continue
  fi
  check_history "${wav}" "${lang}" "${base_f}" "${base_v}"
done

if [[ "${FAIL}" -ne 0 ]]; then
  echo "门禁 FAIL" >&2
  exit 1
fi
echo "门禁 PASS"
