#!/usr/bin/env python3
"""gate-v4-farfield.py -- 单次远场门禁统计（唯一口径，见 gate-v4-farfield.sh 头注释）.

用法：
    gate-v4-farfield.py <core> <wav> <farfield:true|false> <lang>
输出一行：finals=N valid=N art=M
退出码：0 正常；2 参数/执行错误。
"""
import json
import subprocess
import sys

FILLERS = {
    "嗯", "嗯嗯", "好的", "好", "对", "啊", "哦",
    "嗯，好的", "嗯，好的。", "嗯好的", "嗯好的。", "嗯，好吧", "那个", "呃",
}


def main(argv):
    if len(argv) != 5:
        print(__doc__, file=sys.stderr)
        return 2
    core, wav, farfield, lang = argv[1:5]
    req = json.dumps({
        "cmd": "transcribe_file",
        "path": wav,
        "engine": "firered",
        "lang": lang,
        "farfield_agc": farfield == "true",
    }) + "\n"
    proc = subprocess.run([core, "--stdio"], input=req.encode(),
                          stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    finals = []
    for line in proc.stdout.decode("utf-8", "replace").splitlines():
        line = line.strip()
        if not line:
            continue
        try:
            event = json.loads(line)
        except Exception:
            continue
        if event.get("ev") == "final":
            finals.append(event.get("text") or "")
    valid = [t for t in finals if len(t) >= 4 and t.strip() not in FILLERS]
    artifacts = [t for t in finals if "嗯，好的" in t or "嗯好的" in t]
    print("finals=%d valid=%d art=%d" % (len(finals), len(valid), len(artifacts)))
    for t in artifacts:
        print("  art: %s" % t, file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
