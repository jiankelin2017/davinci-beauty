#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""脸贴边 + 丢检保持边界回归（2027-01-01）。

背景：丢检保持（BEAUTY_MASK_VEL/MASK_TRK）会把旧脸框与 bounds_ 按速度继续平移；
脸本来就贴着画幅边缘时，平移后的 bounds_ 会越出帧。2026-12-31 审查发现
onDetectFailed 只平移不夹取，CPU toneColor 按 bounds_ 直接逐行索引会读写到缓冲外。
修复后在平移后夹回帧内（空框置空）并计数「夹框」。

本回归用 640x394 实测画幅驱动 mock OFX 宿主：前 6 帧脸贴边匀速移动建立速度，
之后切噪声帧制造连续丢检；检查
  1) 32 帧全部 st=0，不崩；
  2) 输出缓冲前后 16KB 0xA5 哨兵逐帧完好（无越界写）；
  3) 引擎日志确认丢检保持真的触发（外推>0）且夹取分支命中（夹框>0）；
  4) 贴边帧检测成功（脸=1 掩码=1），掩码诊断 ROI 坐标全在帧内；
  5) 每帧改动像素数合理（>0 且不超过半帧，排除整帧写坏）。
"""
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
PROBE = os.path.join(REPO, "03_测试夹具")
HOST = os.path.join(PROBE, "seq_host.py")
DLL = os.environ.get("BEAUTY_OFX_DLL") or os.path.join(
    REPO, "01_ofx插件源码", "out", "DaVinciBeauty.ofx")
W, H, FRAMES = 640, 394, 32


def run_one(seq, stage):
    log = os.path.join(stage, seq + ".log")
    env = {k: v for k, v in os.environ.items()
           if not k.startswith("BEAUTY_") and not k.startswith("M2_")}
    env.update({
        "PYTHONUTF8": "1",
        "BEAUTY_OFX_DLL": DLL,
        "BEAUTY_OFX_LOG": log,
        "M2_SEQ": seq, "M2_FRAMES": str(FRAMES), "M2_GUARD": "1",
        "M2_BLUR": "45", "M2_CHEEK": "50",
        "M2_XPARAMS": "color_level=60,clarity=40,red_level=40",
        "BEAUTY_GPU_TONE": "off", "BEAUTY_GPU_WARP": "off",
        "BEAUTY_ASYNC_DETECT": "0", "BEAUTY_STABILIZE": "1",
        "BEAUTY_MASK_VEL": "1", "BEAUTY_MASK_TRK": "1",
    })
    r = subprocess.run([sys.executable, "-P", HOST], cwd=PROBE, env=env,
                       capture_output=True, text=True, encoding="utf-8",
                       errors="replace", timeout=300)
    out = r.stdout or ""
    frames = re.findall(
        r"frame\s+[0-9]+\s+st=([0-9]+)\s+changed_px=([0-9]+)\s+guard=([A-Za-z]+)", out)
    n_ok = sum(1 for st, _c, _g in frames if st == "0")
    n_guard = sum(1 for st, _c, g in frames if g == "ok")
    changed = [int(c) for _st, c, _g in frames]
    bad_change = [c for c in changed if c <= 0 or c > W * H // 2]

    txt = ""
    if os.path.isfile(log):
        with open(log, encoding="utf-8", errors="replace") as f:
            txt = f.read()
    frame_lines = [ln for ln in txt.splitlines() if "帧分解" in ln]
    last = frame_lines[-1] if frame_lines else ""

    def num(key):
        m = re.search(key + r"=([0-9]+)", last)
        return int(m.group(1)) if m else -1

    holds = num("外推")
    clamps = num("夹框")
    seen_face = bool(re.search(r"脸=1 掩码=1", txt))
    roi_ok = True
    roi_n = 0
    for m in re.finditer(r"掩码诊断 roi=([0-9]+)x([0-9]+)@(-?[0-9]+),(-?[0-9]+)", txt):
        rw, rh, x, y = map(int, m.groups())
        roi_n += 1
        if x < 0 or y < 0 or x + rw > W or y + rh > H:
            roi_ok = False

    ok = (r.returncode == 0 and len(frames) == FRAMES and n_ok == FRAMES and
          n_guard == FRAMES and holds > 0 and clamps > 0 and seen_face and
          roi_ok and not bad_change)
    detail = ("rc=%d 帧=%d/%d guard=%d 外推=%d 夹框=%d 贴边检测=%s roi=%d%s"
              % (r.returncode, n_ok, len(frames), n_guard, holds, clamps,
                 "是" if seen_face else "否", roi_n, "" if roi_ok else " 越界"))
    if bad_change:
        detail += " 改动异常=%s" % bad_change[:4]
    if not ok:
        detail += " | tail=" + " / ".join(out.strip().splitlines()[-2:])[:200]
    return ok, detail


def main():
    stage = tempfile.mkdtemp(prefix="edge_")
    allok = True
    for seq in ("edge_right_lost", "edge_left_lost"):
        ok, detail = run_one(seq, stage)
        print("%-16s %s  %s" % (seq, "PASS" if ok else "FAIL", detail))
        allok = allok and ok
    print("RESULT", "PASS" if allok else "FAIL")
    return 0 if allok else 1


if __name__ == "__main__":
    sys.exit(main())
