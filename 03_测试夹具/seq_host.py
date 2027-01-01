# -*- coding: utf-8 -*-
# 多帧序列驱动：复用 mock_host 的 OFX 宿主实现，把一帧帧不同的 RGBA 喂给同一个实例。
# 用途：M1/M2 防抖、丢检速度外推、块匹配、歪头搜索、脸贴边防越界回归；
#       04_验收工具/bench_gpu.py 的静态多帧基准也复用本脚本。
#
# 环境变量：
#   M2_SEQ        static | shift | blank | occlude | roll | roll30 | edge_right_lost | edge_left_lost
#   M2_FRAMES     帧数（默认 30）
#   M2_W / M2_H   画幅（默认 640x394）
#   M2_BLUR / M2_CHEEK / M2_XPARAMS  面板参数（默认 62 / 100 / 空）
#   M2_GUARD=1    输出缓冲前后各放 16KB 0xA5 哨兵，逐帧检查插件没有越界写
#   M2_OUT=<dir>  可选：逐帧导出 PNG
import ctypes, os, sys, time
from ctypes import c_char_p, c_int, c_void_p, POINTER
import numpy as np
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
if HERE not in sys.path:
    sys.path.insert(0, HERE)
import mock_host as M

DLL = os.environ.get("BEAUTY_OFX_DLL") or os.path.join(
    REPO, "01_ofx插件源码", "out", "DaVinciBeauty.ofx")
W = int(os.environ.get("M2_W", "640"))
H = int(os.environ.get("M2_H", "394"))
PROBE = os.path.join(HERE, "probe_in.raw")


def load_base():
    a = np.fromfile(PROBE, dtype=np.uint8).reshape(394, 640, 4).copy()
    if (W, H) != (640, 394):
        im = Image.fromarray(a[:, :, :3]).resize((W, H), Image.LANCZOS)
        a = np.dstack([np.asarray(im), np.full((H, W), 255, np.uint8)]).astype(np.uint8)
    return a  # top-down RGBA


def frame_bytes(arr_td):
    # arr_td: top-down RGBA HxWx4 -> bottom-up bytes for OFX
    return arr_td[::-1].tobytes()


def shift_img(arr, dx, dy):
    # 平移（边缘复制），dx 向右为正、dy 向下为正
    out = np.empty_like(arr)
    ys = np.clip(np.arange(H) - dy, 0, H - 1)
    xs = np.clip(np.arange(W) - dx, 0, W - 1)
    out[:] = arr[np.ix_(ys, xs)]
    return out


def rot_img(arr, deg, cx, cy):
    # 绕 (cx, cy) 旋转（视觉坐标，y 向下），用于制造歪头画面
    im = Image.fromarray(arr[:, :, :3])
    rim = im.rotate(deg, resample=Image.BICUBIC, center=(cx, cy), fillcolor=(0, 0, 0))
    r = np.dstack([np.asarray(rim), np.full((H, W), 255, np.uint8)])
    return r.astype(np.uint8)


def make_seq(kind, n):
    base = load_base()
    frames = []
    if kind == "static":
        for i in range(n):
            frames.append(base)
    elif kind == "shift":
        sx = int(os.environ.get("M2_SHIFTX", "2"))
        sy = int(os.environ.get("M2_SHIFTY", "1"))
        for i in range(n):
            frames.append(shift_img(base, sx * i, sy * i))
    elif kind == "blank":
        # 前 6 帧以 (2,1) px/帧 匀速右移 → 检测帧产生非零速度；之后换成噪声帧
        # （YuNet 检不出、块匹配 SAD 超阈），验证「丢检速度外推」与掩码保持。
        n0 = 6
        noise = np.random.RandomState(7).randint(0, 256, (H, W, 4), dtype=np.uint8)
        noise[:, :, 3] = 255
        for i in range(n):
            frames.append(shift_img(base, 2 * i, 1 * i) if i < n0 else noise)
    elif kind == "occlude":
        # 只保留脸中心 80x80 的真实纹理，其余填黑，再整体平移 (3,4) px（top-down）。
        occ = np.full_like(base, 0)
        occ[:, :, 3] = 255
        cxv, cyv = 342, 164
        occ[cyv - 40:cyv + 40, cxv - 40:cxv + 40] = base[cyv - 40:cyv + 40, cxv - 40:cxv + 40]
        occ = shift_img(occ, 3, 4)
        for i in range(n):
            frames.append(base if i < 6 else occ)
    elif kind == "roll":
        rot = rot_img(base, 60.0, 320.0, 110.0)
        for i in range(n):
            frames.append(base if i < 6 else rot)
    elif kind == "roll30":
        rot = rot_img(base, -30.0, 320.0, 110.0)
        for i in range(n):
            frames.append(base if i < 6 else rot)
    elif kind in ("edge_right_lost", "edge_left_lost"):
        # 脸贴边移动（贴右/贴左边缘），若干帧后切噪声帧 → 检测丢失；丢检保持用速度
        # 继续外推脸框，bounds_ 被推出画幅，验证 onDetectFailed 的夹回逻辑是否生效。
        sign = 1 if kind == "edge_right_lost" else -1
        n0 = int(os.environ.get("M2_EDGE_N0", "6"))
        dx0 = int(os.environ.get("M2_EDGE_DX", "205" if sign > 0 else "225")) * sign
        vx = int(os.environ.get("M2_EDGE_VX", "4")) * sign
        vy = int(os.environ.get("M2_EDGE_VY", "0")) * sign
        noise = np.random.RandomState(11).randint(0, 256, (H, W, 4), dtype=np.uint8)
        noise[:, :, 3] = 255
        for i in range(n):
            if i < n0:
                frames.append(shift_img(base, dx0 + vx * i, vy * i))
            else:
                frames.append(noise)
    else:
        raise SystemExit("unknown seq " + kind)
    return frames


def main():
    kind = os.environ.get("M2_SEQ", "static")
    n = int(os.environ.get("M2_FRAMES", "30"))
    blur = float(os.environ.get("M2_BLUR", "62"))
    cheek = float(os.environ.get("M2_CHEEK", "100"))
    guard = int(os.environ.get("M2_GUARD", "0"))
    dump_dir = os.environ.get("M2_OUT")
    if dump_dir:
        os.makedirs(dump_dir, exist_ok=True)

    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.LoadLibraryExW.argtypes = [ctypes.c_wchar_p, c_void_p, ctypes.c_uint32]
    k32.LoadLibraryExW.restype = c_void_p
    if not k32.LoadLibraryExW(DLL, None, 0x1100):
        print("FAIL load dll err=%d" % ctypes.get_last_error()); return 1
    lib = ctypes.WinDLL(DLL)
    lib.OfxGetNumberOfPlugins.restype = c_int
    lib.OfxGetNumberOfPlugins.argtypes = []
    lib.OfxGetPlugin.restype = POINTER(M.OfxPlugin)
    lib.OfxGetPlugin.argtypes = [c_int]
    if lib.OfxGetNumberOfPlugins() != 1:
        print("FAIL plugin count"); return 1
    p = lib.OfxGetPlugin(0).contents
    M.HOST.host = id(M.HOST)
    M.HOST.fetchSuite = ctypes.cast(
        ctypes.CFUNCTYPE(c_void_p, c_void_p, c_char_p, c_int)(M.safe(M.fetch_suite)), c_void_p)
    SETHOST = ctypes.CFUNCTYPE(None, POINTER(M.OfxHost))
    SETHOST(p.setHost)(ctypes.byref(M.HOST))
    MAIN = ctypes.CFUNCTYPE(c_int, c_char_p, c_void_p, c_void_p, c_void_p)
    main_fn = MAIN(p.mainEntry)
    if main_fn(b"OfxActionLoad", None, None, None) != 0:
        print("FAIL load action"); return 1
    eff = M.Effect(); eff_h = M.newh(eff)
    if main_fn(b"OfxActionDescribe", eff_h, None, None) != 0:
        print("FAIL describe"); return 1
    if main_fn(b"OfxImageEffectActionDescribeInContext", eff_h, None, None) != 0:
        print("FAIL describeInContext"); return 1
    st = main_fn(b"OfxActionCreateInstance", eff_h, None, None)
    if st != 0:
        print("FAIL createInstance %d" % st); return 1
    sclip = eff.clips.get("Source")
    sclip.props.set("OfxImageEffectPropRegionOfDefinition", 0, [0, 0, W, H])
    sclip.props.set("OfxImageEffectPropPixelDepth", 0, "OfxBitDepthByte")
    sclip.props.set("OfxImageEffectPropComponents", 0, "OfxImageComponentRGBA")
    sclip.props.set("OfxImagePropPixelAspectRatio", 0, 1.0)

    # 设参数：走 paramSetValue（和面板拖滑块等价）
    want = {"blur_level": blur, "cheek_thinning": cheek}
    xp = os.environ.get("M2_XPARAMS", "")
    for kv in xp.split(","):
        if "=" in kv:
            k, v = kv.split("=", 1)
            want[k.strip()] = float(v)
    for nm, pm in eff.params.items():
        if pm.ptype == "OfxParamTypePage":
            continue
        M.pset(pm, want.get(nm, 0.0))

    M.W, M.H, M.DEPTH = W, H, "OfxBitDepthByte"
    frames = make_seq(kind, n)
    sentinel = b"\x5a" * (W * H * 4)
    G = 16384
    keep = []
    t0 = time.perf_counter()
    for i, fr in enumerate(frames):
        raw = frame_bytes(fr)
        src_buf = ctypes.create_string_buffer(raw, len(raw))
        keep.append(src_buf)
        M.SRC_BUF = src_buf
        if guard:
            blob = b"\xA5" * G + sentinel + b"\xA5" * G
            big = ctypes.create_string_buffer(blob, len(blob))
            keep.append(big)
            M.DST_BUF = ctypes.cast(ctypes.addressof(big) + G, c_void_p)
            dst_raw = big.raw
        else:
            dst_buf = ctypes.create_string_buffer(sentinel, len(sentinel))
            keep.append(dst_buf)
            M.DST_BUF = dst_buf
        inargs = M.PropSet("in%d" % i)
        inargs.set("OfxImageEffectPropRenderWindow", 0, [0, 0, W, H])
        inargs.set("OfxPropTime", 0, 100.0 + i)
        inargs.set("OfxImageEffectPropRenderScale", 0, [1.0, 1.0])
        st = main_fn(b"OfxImageEffectActionRender", eff_h, M.newh(inargs), None)
        if guard:
            dst_raw = big.raw
            guard_ok = (dst_raw[:G] == b"\xA5" * G and
                        dst_raw[G + len(sentinel):] == b"\xA5" * G)
            data = dst_raw[G:G + len(sentinel)]
        else:
            guard_ok = None
            data = dst_buf.raw
        d = np.frombuffer(data, dtype=np.uint8).reshape(H, W, 4)
        du = d[::-1]          # bottom-up -> top-down，与 fr 同序
        diff = int(np.count_nonzero(du != fr))
        if dump_dir:
            Image.fromarray(du[:, :, :3]).save(os.path.join(dump_dir, "f%02d.png" % i))
        if guard:
            print("frame %2d st=%d changed_px=%d guard=%s" % (i, st, diff,
                  "ok" if guard_ok else "BAD"))
        else:
            print("frame %2d st=%d changed_px=%d" % (i, st, diff))
    print("elapsed=%.1f ms total, %.1f ms/frame" % ((time.perf_counter() - t0) * 1000.0,
          (time.perf_counter() - t0) * 1000.0 / n))
    main_fn(b"OfxActionDestroyInstance", eff_h, None, None)
    return 0


if __name__ == "__main__":
    sys.exit(main())
