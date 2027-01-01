#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""GPU/CPU 输出对拍（色调 + 美形）。

用法
----
    python gpu_parity.py          # 色调 + 美形都跑
    python gpu_parity.py tone     # 只跑色调
    python gpu_parity.py warp     # 只跑美形

判据（2027-01-01 定）
--------------------
* 色调：全图 / 裁切两种布局 × 6 组参数，CPU(tone=off) 与 GPU(tone=on)
  **逐字节一致**，且子进程 stderr 必须出现 GPU调=x/y 且 x==y>=1
  （证明真的走了 GPU，而不是静默回落 CPU）。
* 美形：shape_all / eye_only / chin_only 要求逐字节一致；
  thin_only / shape_half 允许已知残差：maxdiff<=1 且差异像素<=4
  （HLSL sin 与 CPU sinf 的末位差，见 docs/CHANGELOG.md 1.4.0.0）。
  同样要求日志出现 GPU形=x/y 且 x==y>=1。
"""
import ctypes
import hashlib
import os
import re
import subprocess
import sys
import tempfile

import numpy as np
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
DLL = os.environ.get("BEAUTY_OFX_DLL") or os.path.join(
    REPO, "01_ofx插件源码", "bundle", "DaVinciBeauty.ofx.bundle",
    "Contents", "Win64", "DaVinciBeauty.ofx")
ENGINE = os.environ.get("BEAUTY_ENGINE_DIR") or os.path.dirname(DLL)
SRC = os.path.join(HERE, "input_face.png")
W, H = 1074, 604

CLEAR_PREFIX = ("BEAUTY_ST_", "BEAUTY_WARP", "BEAUTY_GPU")
CLEAR_KEYS = ("BEAUTY_STABILIZE", "BEAUTY_MASK_VEL", "BEAUTY_MASK_TRK",
              "BEAUTY_ROLL_SEARCH", "BEAUTY_CHIN_SHARP", "BEAUTY_WARP_ALGO",
              "BEAUTY_WARP_CAP", "BEAUTY_WARP_SCALE")


def make_input(path, crop=None):
    im = Image.open(SRC).convert("RGB")
    if crop:
        im = im.crop(crop)
    a = np.asarray(im.resize((W, H), Image.LANCZOS))
    rgba = np.dstack([a[:, :, 0], a[:, :, 1], a[:, :, 2],
                      np.full(a.shape[:2], 255, np.uint8)])
    with open(path, "wb") as f:
        f.write(rgba.tobytes())


def child(inp, out, blur, whiten):
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.LoadLibraryExW.argtypes = [ctypes.c_wchar_p, ctypes.c_void_p, ctypes.c_uint32]
    k32.LoadLibraryExW.restype = ctypes.c_void_p
    # LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | SEARCH_DEFAULT_DIRS
    if not k32.LoadLibraryExW(DLL, None, 0x1100):
        print("loadfail", ctypes.get_last_error())
        return 1
    lib = ctypes.WinDLL(DLL)
    lib.BeautySelfTest.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p,
                                   ctypes.c_int, ctypes.c_int, ctypes.c_double,
                                   ctypes.c_double, ctypes.c_char_p, ctypes.c_int]
    lib.BeautySelfTest.restype = ctypes.c_int
    buf = ctypes.create_string_buffer(4096)
    rc = lib.BeautySelfTest(ENGINE.encode("utf-8"), inp.encode("utf-8"),
                            out.encode("utf-8"), W, H, blur, whiten, buf, 4096)
    if rc != 0:
        print("selftest fail rc=%d %s" % (rc, buf.value.decode("utf-8", "ignore")))
        return 1
    return 0


def run(inp, out, extra, blur, whiten):
    env = os.environ.copy()
    for k in list(env.keys()):
        if k.startswith(CLEAR_PREFIX) or k in CLEAR_KEYS:
            env.pop(k, None)
    env["PYTHONUTF8"] = "1"
    env["BEAUTY_ENGINE_ASSET_DIR"] = ENGINE
    env.update(extra)
    if os.path.isfile(out):
        os.remove(out)
    r = subprocess.run([sys.executable, "-P", os.path.abspath(__file__),
                        "--child", inp, out, str(blur), str(whiten)],
                       env=env, capture_output=True, text=True,
                       encoding="utf-8", errors="replace")
    if r.returncode != 0 or not os.path.isfile(out):
        print("RUN FAIL", extra, (r.stdout or "")[-600:], (r.stderr or "")[-600:])
        return None, ""
    # 独立自测进程的日志走 stderr（无 OFX 钩子时 beauty_log 打到 stderr）
    return np.fromfile(out, dtype=np.uint8).reshape(H, W, 4), \
        (r.stderr or "") + (r.stdout or "")


def gpu_confirmed(log, tag):
    """检查日志里 tag=x/y 全部 x==y>=1（真走 GPU，非静默回落）。"""
    cnt = [tuple(map(int, m)) for m in re.findall(tag + r"=([0-9]+)/([0-9]+)", log)]
    return bool(cnt) and all(x == y and y >= 1 for x, y in cnt), cnt


def run_tone(stage):
    layouts = [("full", None), ("crop", (180, 40, 900, 580))]
    cases = [
        ("whiten_only", 0.0, 100.0, {"BEAUTY_ST_CLARITY": "0", "BEAUTY_ST_RED": "0"}),
        ("clarity_only", 0.0, 0.0, {"BEAUTY_ST_CLARITY": "100", "BEAUTY_ST_RED": "0"}),
        ("rosy_only", 0.0, 0.0, {"BEAUTY_ST_CLARITY": "0", "BEAUTY_ST_RED": "100"}),
        ("tone_all", 0.0, 60.0, {"BEAUTY_ST_CLARITY": "40", "BEAUTY_ST_RED": "50"}),
        ("blur_whiten", 62.0, 30.0, {"BEAUTY_ST_CLARITY": "0", "BEAUTY_ST_RED": "0"}),
        ("blur_tone", 62.0, 70.0, {"BEAUTY_ST_CLARITY": "60", "BEAUTY_ST_RED": "40"}),
    ]
    allok = True
    for lname, crop in layouts:
        inp = os.path.join(stage, "in_%s.raw" % lname)
        make_input(inp, crop)
        src = np.fromfile(inp, dtype=np.uint8).reshape(H, W, 4)
        for name, blur, whiten, envp in cases:
            o = {}
            gpu_ran = False
            for mode, gpu in [("cpu", "off"), ("gpu", "on")]:
                e = {"BEAUTY_GPU_TONE": gpu, "BEAUTY_GPU_WARP": "off"}
                e.update(envp)
                a, logp = run(inp, os.path.join(stage, "%s_%s_%s.raw" % (lname, mode, name)),
                              e, blur, whiten)
                if a is None:
                    allok = False
                    break
                o[mode] = a
                if mode == "gpu":
                    gpu_ran, cnt = gpu_confirmed(logp, "GPU调")
                    if not gpu_ran:
                        print("  GPU tone path NOT confirmed:", cnt)
                        allok = False
            if len(o) < 2:
                continue
            d = np.abs(o["gpu"].astype(np.int32) - o["cpu"].astype(np.int32))
            nd = int(np.count_nonzero(d != 0))
            chg = int(np.count_nonzero(o["cpu"] != src))
            print("%-4s %-12s chg_px=%-7d max=%d ndiff=%d gpu_ran=%s" %
                  (lname, name, chg, int(d.max()), nd, gpu_ran))
            if nd != 0:
                allok = False
            if chg == 0:
                print("  用例未改动任何像素（掩码/参数是否生效？）")
                allok = False
    print("TONE", "PASS" if allok else "FAIL")
    return allok


def run_warp(stage):
    inp = os.path.join(stage, "in_warp.raw")
    make_input(inp, None)
    src = np.fromfile(inp, dtype=np.uint8).reshape(H, W, 4)
    # (name, env, strict_zero)
    cases = [
        ("shape_all", {"BEAUTY_ST_CHEEK": "100", "BEAUTY_ST_EYE": "60",
                       "BEAUTY_ST_CHIN": "40"}, True),
        ("thin_only", {"BEAUTY_ST_CHEEK": "100"}, False),
        ("eye_only", {"BEAUTY_ST_EYE": "100"}, True),
        ("chin_only", {"BEAUTY_ST_CHIN": "100"}, True),
        ("shape_half", {"BEAUTY_ST_CHEEK": "50", "BEAUTY_ST_EYE": "30",
                        "BEAUTY_ST_CHIN": "20"}, False),
    ]
    allok = True
    for name, base, strict in cases:
        outs = {}
        gpu_ran = False
        for mode, extra in [("cpu", {"BEAUTY_GPU_WARP": "off", "BEAUTY_GPU_TONE": "off"}),
                            ("gpu", {"BEAUTY_GPU_WARP": "on", "BEAUTY_GPU_TONE": "off"})]:
            e = dict(base)
            e.update(extra)
            a, logp = run(inp, os.path.join(stage, "%s_%s.raw" % (mode, name)),
                          e, 62.0, 30.0)
            if a is None:
                allok = False
                break
            outs[mode] = a
            if mode == "gpu":
                gpu_ran, cnt = gpu_confirmed(logp, "GPU形")
                if not gpu_ran:
                    print("  GPU warp path NOT confirmed:", cnt)
                    allok = False
        if len(outs) < 2:
            continue
        d = np.abs(outs["gpu"].astype(np.int32) - outs["cpu"].astype(np.int32))
        nd = int(np.count_nonzero(d != 0))
        md = int(d.max())
        chg = int(np.count_nonzero(outs["cpu"] != src))
        if strict:
            ok = (nd == 0)
            lim = "strict ndiff=0"
        else:
            ok = (md <= 1 and nd <= 4)
            lim = "tol max<=1 ndiff<=4"
        print("%-10s chg_px=%-7d max=%d ndiff=%d gpu_ran=%s (%s)" %
              (name, chg, md, nd, gpu_ran, lim))
        if not ok or chg == 0:
            allok = False
    print("WARP", "PASS" if allok else "FAIL")
    return allok


def main():
    if len(sys.argv) >= 6 and sys.argv[1] == "--child":
        return child(sys.argv[2], sys.argv[3], float(sys.argv[4]), float(sys.argv[5]))
    stage = tempfile.mkdtemp(prefix="gpuparity_")
    parts = sys.argv[1:] or ["all"]
    ok = True
    if "tone" in parts or "all" in parts:
        ok = run_tone(stage) and ok
    if "warp" in parts or "all" in parts:
        ok = run_warp(stage) and ok
    print("RESULT", "PASS" if ok else "FAIL", "stage=" + stage)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
