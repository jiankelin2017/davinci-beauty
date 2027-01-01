#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""多分辨率 GPU 性能基准（色调 / 全链）。

用法
----
    python bench_gpu.py                         # 1920x1080, 60 帧, tone + full
    set BENCH_W=3840 BENCH_H=2160 BENCH_FRAMES=30
    python bench_gpu.py                         # 4K

走 03_测试夹具/seq_host.py（mock OFX 宿主，静态多帧、关异步检测与检测复用），
从 BEAUTY_OFX_LOG 的「帧分解」行取中位数，并校验 GPU 计数没有回落。
"""
import os
import re
import statistics
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
PROBE = os.path.join(REPO, "03_测试夹具")
HOST = os.path.join(PROBE, "seq_host.py")
DLL = os.environ.get("BEAUTY_OFX_DLL") or os.path.join(
    REPO, "01_ofx插件源码", "out", "DaVinciBeauty.ofx")

RE_FRAME = re.compile(
    r"帧分解 ([0-9]+)x([0-9]+) 掩码=([0-9.]+) 磨皮=([0-9.]+) 色调=([0-9.]+)"
    r" 回填=([0-9.]+) 美形=([0-9.]+) 合计=([0-9.]+)")
RE_GPU_TONE = re.compile(r"GPU调=([0-9]+)/([0-9]+)")
RE_GPU_WARP = re.compile(r"GPU形=([0-9]+)/([0-9]+)")


def run(name, extra, w, h, frames, expect_tone, expect_warp):
    stage = tempfile.mkdtemp(prefix="bench_")
    log = os.path.join(stage, "ofx.log")
    env = {k: v for k, v in os.environ.items() if not k.startswith("BEAUTY_")}
    env.update({
        "PYTHONUTF8": "1",
        "BEAUTY_OFX_DLL": DLL,
        "BEAUTY_OFX_LOG": log,
        "M2_SEQ": "static", "M2_FRAMES": str(frames),
        "M2_W": str(w), "M2_H": str(h),
        "M2_BLUR": os.environ.get("B_BLUR", "0"),
        "M2_CHEEK": os.environ.get("B_CHEEK", "0"),
        "M2_XPARAMS": os.environ.get("B_XP", ""),
        "BEAUTY_ASYNC_DETECT": "0", "BEAUTY_DET_REUSE": "0",
    })
    env.update(extra)
    r = subprocess.run([sys.executable, "-P", HOST], cwd=PROBE, env=env,
                       capture_output=True, text=True, encoding="utf-8",
                       errors="replace", timeout=600)
    out = r.stdout or ""
    lines = [x for x in out.splitlines() if x.startswith("frame ")]
    bad = [x for x in lines if not re.search(r"st=0\b", x)]
    wall = None
    m = re.search(r"elapsed=([0-9.]+) ms total, ([0-9.]+) ms/frame", out)
    if m:
        wall = float(m.group(2))
    txt = ""
    if os.path.isfile(log):
        with open(log, encoding="utf-8", errors="replace") as f:
            txt = f.read()
    cols = {k: [] for k in ("mask", "smooth", "tone", "detail", "shape", "total")}
    tone_cnt = (0, 0)
    warp_cnt = (0, 0)
    for line in txt.splitlines():
        m = RE_FRAME.search(line)
        if m:
            cols["mask"].append(float(m.group(3)))
            cols["smooth"].append(float(m.group(4)))
            cols["tone"].append(float(m.group(5)))
            cols["detail"].append(float(m.group(6)))
            cols["shape"].append(float(m.group(7)))
            cols["total"].append(float(m.group(8)))
        g = RE_GPU_TONE.search(line)
        if g:
            tone_cnt = (int(g.group(1)), int(g.group(2)))
        g = RE_GPU_WARP.search(line)
        if g:
            warp_cnt = (int(g.group(1)), int(g.group(2)))
    med = lambda a: statistics.median(a) if a else float("nan")
    ok = (r.returncode == 0 and len(lines) == frames and not bad)
    if expect_tone:
        ok = ok and tone_cnt[0] == tone_cnt[1] and tone_cnt[0] >= 1
    if expect_warp:
        ok = ok and warp_cnt[0] == warp_cnt[1] and warp_cnt[0] >= 1
    print("%-14s %dx%d f=%d %s wall=%.2f ms/帧 | 掩码=%.2f 磨皮=%.2f 色调=%.2f "
          "回填=%.2f 美形=%.2f 合计=%.2f | GPU形=%d/%d GPU调=%d/%d" %
          (name, w, h, frames, "OK" if ok else "FAIL",
           wall if wall is not None else -1.0,
           med(cols["mask"]), med(cols["smooth"]), med(cols["tone"]),
           med(cols["detail"]), med(cols["shape"]), med(cols["total"]),
           warp_cnt[0], warp_cnt[1], tone_cnt[0], tone_cnt[1]))
    if r.returncode != 0:
        print((out or "")[-800:], (r.stderr or "")[-400:])
    return ok


def main():
    w = int(os.environ.get("BENCH_W", "1920"))
    h = int(os.environ.get("BENCH_H", "1080"))
    frames = int(os.environ.get("BENCH_FRAMES", "60"))
    cases = os.environ.get("BENCH_CASES", "tone,full")
    ok = True
    if "tone" in cases:
        os.environ["B_BLUR"] = "0"
        os.environ["B_CHEEK"] = "0"
        os.environ["B_XP"] = "color_level=60,clarity=50,red_level=40"
        ok = run("tone CPU", {"BEAUTY_GPU_TONE": "off", "BEAUTY_GPU_WARP": "off"},
                 w, h, frames, False, False) and ok
        ok = run("tone GPU", {"BEAUTY_GPU_TONE": "on", "BEAUTY_GPU_WARP": "off"},
                 w, h, frames, True, False) and ok
    if "full" in cases:
        os.environ["B_BLUR"] = "60"
        os.environ["B_CHEEK"] = "40"
        os.environ["B_XP"] = ("color_level=30,clarity=20,red_level=20,"
                              "eye_enlarging=30,intensity_chin=20")
        ok = run("full CPUtone", {"BEAUTY_GPU_TONE": "off", "BEAUTY_GPU_WARP": "on"},
                 w, h, frames, False, True) and ok
        ok = run("full GPUtone", {"BEAUTY_GPU_TONE": "on", "BEAUTY_GPU_WARP": "on"},
                 w, h, frames, True, True) and ok
    print("RESULT", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
