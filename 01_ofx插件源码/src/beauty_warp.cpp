// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 DaVinci Beauty contributors
// beauty_warp.cpp —— 美形三项（瘦脸 / 大眼 / 下巴）的位移场实现
//
// 1.4.0.0：移植 Mac 1.3.6.0 重写版 warpFace（V 脸液化新算法）：
//   · 以两眼连线为水平轴做旋转不变坐标 (U,V)，脸歪了也能沿轮廓压缩；
//   · 瘦脸改成围绕「眼-嘴-下颌」解析轮廓的多段 smoothstep 横向位移场，
//     带鼻尖偏航修正、嘴/鼻局部保护窗、ROI 边缘淡出；
//   · 下巴用独立的竖向位移场（不再是旧版的整体压缩）；
//   · 新算法强度映射：低档斜率放大（默认 2.8×，BEAUTY_WARP_SCALE / ini warp_scale），
//     并用饱和曲线压住高档（默认封顶 1.2×，BEAUTY_WARP_CAP / ini warp_cap），
//     避免满档 100 时线性 ×2.8 造成的夸张变形；
//   · 旧算法完整保留，BEAUTY_WARP_ALGO=old（或 ini warp_algo=old）一键回退；
//   · 下巴变尖（OBS 3.3.12 横向加分量为 BEAUTY_CHIN_SHARP 开关）。
//
// 旧算法实现要点（保留原注释）：
// 1) 反向映射：对每个输出像素求采样源坐标，再双线性取样。
// 2) ROI 外扩 + 权重归零：位移场只在脸框附近非零，ROI 边界位移必须归零。
// 3) 坐标钳在 ROI 内。
// 4) 位移接近 0 时直拷。
// 5) 没有关键点时用脸框比例兜底。
// 6) y 方向有语义，必须按行序取反（flipY）。

#include "beauty_warp.h"

#include <cmath>
#include <cstring>
#include <cstdlib>

#include "beauty_hwprobe.h"

namespace beautycore {

namespace {

inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

inline float smoothstep01(float a, float b, float x) {
    if (b <= a) return x >= b ? 1.0f : 0.0f;
    const float t = clampf((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// t 已经在 0..1 内的 smoothstep，省掉 a/b 分支（新算法热循环里用）。
inline float ss01(float t) {
    if (t <= 0.0f) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    return t * t * (3.0f - 2.0f * t);
}


struct WarpCfg {
    int algo = 1;          // 1 = 新 V 脸液化算法（默认），0 = 旧算法
    float scale = 2.8f;    // 强度曲线在 0 处的斜率（低档放大倍数）
    float cap = 1.2f;      // 强度曲线渐近上限（满档 100 的有效强度）
    bool chinSharp = true; // OBS 3.3.12 下巴变尖（横向加分）
};

WarpCfg readWarpCfg() {
    WarpCfg c;
    const char* a = getenv("BEAUTY_WARP_ALGO");
    if (!a || !*a) a = beautyCfgStr("warp_algo", nullptr);
    if (a && (!_stricmp(a, "old") || !strcmp(a, "0"))) c.algo = 0;
    const char* s = getenv("BEAUTY_WARP_SCALE");
    if (!s || !*s) s = beautyCfgStr("warp_scale", nullptr);
    if (s && *s) {
        const float v = (float)atof(s);
        if (v > 0.05f && v < 8.0f) c.scale = v;
    }
    const char* cp = getenv("BEAUTY_WARP_CAP");
    if (!cp || !*cp) cp = beautyCfgStr("warp_cap", nullptr);
    if (cp && *cp) {
        const float v = (float)atof(cp);
        if (v > 0.05f && v <= 3.2f) c.cap = v;
    }
    const char* cs = getenv("BEAUTY_CHIN_SHARP");
    if (!cs || !*cs) cs = beautyCfgStr("chin_sharp", nullptr);
    if (cs && *cs) c.chinSharp = (cs[0] != '0');
    return c;
}

const WarpCfg& warpCfg() {
    static const WarpCfg c = readWarpCfg();
    return c;
}

// ===========================================================================
// 旧算法（1.3.6.0 及以前；BEAUTY_WARP_ALGO=old 回退）
// ===========================================================================
struct GeomOld {
    float cx = 0, cy = 0;
    float fw = 0, fh = 0;
    float eyeRx = 0, eyeRy = 0;
    float eyeLx = 0, eyeLy = 0;
    float eyeY = 0;
    float eyeDist = 0;
    float mouthY = 0;
    float chinY = 0;
    bool hasEyes = false;
};

GeomOld makeGeomOld(const FaceBox& f, bool flipY) {
    GeomOld g;
    g.cx = f.x + f.w * 0.5f;
    g.cy = f.y + f.h * 0.5f;
    g.fw = f.w;
    g.fh = f.h;
    g.chinY = f.y + (flipY ? 0.0f : f.h);
    const float sgn = flipY ? -1.0f : 1.0f;
    g.eyeY = f.y + (flipY ? 0.62f : 0.38f) * f.h;
    g.eyeRx = g.cx - 0.22f * f.w;
    g.eyeRy = g.eyeY;
    g.eyeLx = g.cx + 0.22f * f.w;
    g.eyeLy = g.eyeY;
    g.eyeDist = 0.44f * f.w;
    g.mouthY = f.y + (flipY ? 0.28f : 0.72f) * f.h;

    if (f.hasKps) {
        const float r0x = f.kps[0], r0y = f.kps[1];
        const float l1x = f.kps[2], l1y = f.kps[3];
        const float d = sqrtf((l1x - r0x) * (l1x - r0x) + (l1y - r0y) * (l1y - r0y));
        if (d > 4.0f && d < 3.0f * f.w) {
            g.eyeRx = r0x;
            g.eyeRy = r0y;
            g.eyeLx = l1x;
            g.eyeLy = l1y;
            g.eyeDist = d;
            g.eyeY = (r0y + l1y) * 0.5f;
            g.hasEyes = true;
        }
        const float my = (f.kps[7] + f.kps[9]) * 0.5f;
        if ((my - g.eyeY) * sgn > 0.05f * f.h && (g.chinY - my) * sgn > 0.0f)
            g.mouthY = my;
    }
    return g;
}

void warpFaceOld(unsigned char* rgba, int w, int h, const FaceBox& f,
                 const WarpParams& p, std::vector<unsigned char>& scratch,
                 bool flipY) {
    if (!rgba || w <= 0 || h <= 0) return;
    if (p.thin <= 0.0f && p.eye <= 0.0f && p.chin <= 0.0f) return;
    if (!(f.w > 8.0f) || !(f.h > 8.0f)) return;

    const GeomOld g = makeGeomOld(f, flipY);
    const float sgn = flipY ? -1.0f : 1.0f;

    const float mx = 0.30f * g.fw;
    const float my = 0.18f * g.fh;
    int x0 = (int)floorf(f.x - mx);
    int x1 = (int)ceilf(f.x + f.w + mx);
    int y0 = (int)floorf(f.y - my);
    int y1 = (int)ceilf(f.y + f.h + my);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    const int rw = x1 - x0;
    const int rh = y1 - y0;
    if (rw <= 2 || rh <= 2) return;

    const size_t rowBytes = (size_t)rw * 4;
    const size_t needBytes = rowBytes * (size_t)rh;
    if (scratch.size() < needBytes) scratch.resize(needBytes);
    unsigned char* src = &scratch[0];
    for (int y = 0; y < rh; y++)
        memcpy(src + (size_t)y * rowBytes,
               rgba + ((size_t)(y0 + y) * (size_t)w + (size_t)x0) * 4, rowBytes);

    float eyeR = 0.52f * g.eyeDist;
    const float eyeMin = 0.10f * g.fw;
    const float eyeMax = 0.35f * g.fw;
    if (eyeR < eyeMin) eyeR = eyeMin;
    if (eyeR > eyeMax) eyeR = eyeMax;
    const float eyeAmp = p.eye * 0.55f;
    const bool doEye = (p.eye > 0.0f) && (eyeR > 1.0f);

    const float thinYc = g.eyeY + 0.62f * (g.mouthY - g.eyeY);
    const float thinSig = 0.24f * g.fh;
    const float thinK = p.thin * 0.24f;
    const bool doThin = (p.thin > 0.0f) && (thinSig > 0.5f);

    const float chinYm = g.mouthY + sgn * 0.02f * g.fh;
    const float chinSpan = (g.chinY - chinYm) * sgn;
    const float chinK = p.chin * 0.18f;
    const bool doChin = (p.chin > 0.0f) && (chinSpan > 1.0f);

    const float halfW = 0.5f * g.fw;

    for (int y = 0; y < rh; y++) {
        const float oy = (float)(y0 + y);
        unsigned char* out = rgba + ((size_t)(y0 + y) * (size_t)w + (size_t)x0) * 4;
        const unsigned char* srow = src + (size_t)y * rowBytes;

        for (int x = 0; x < rw; x++) {
            const float ox = (float)(x0 + x);
            float sx = ox;
            float sy = oy;

            if (doEye && g.hasEyes) {
                for (int e = 0; e < 2; e++) {
                    const float ex = e ? g.eyeLx : g.eyeRx;
                    const float ey = e ? g.eyeLy : g.eyeRy;
                    const float dx = sx - ex;
                    const float dy = sy - ey;
                    const float r2 = (dx * dx + dy * dy) / (eyeR * eyeR);
                    if (r2 >= 1.0f) continue;
                    const float q = 1.0f - r2;
                    const float fall = q * q;
                    const float m = 1.0f + eyeAmp * fall;
                    sx = ex + dx / m;
                    sy = ey + dy / m;
                }
            }

            if (doThin) {
                const float dyv = (oy - thinYc) / thinSig;
                const float wv = expf(-0.5f * dyv * dyv);
                if (wv > 1e-4f) {
                    const float u = (sx - g.cx) / halfW;
                    const float au = fabsf(u);
                    const float lat = smoothstep01(0.10f, 0.80f, au) *
                                      (1.0f - smoothstep01(0.95f, 1.55f, au));
                    const float k = thinK * wv * lat;
                    if (k > 1e-4f) sx = g.cx + (sx - g.cx) * (1.0f + k);
                }
            }

            if (doChin && (sy - chinYm) * sgn > 0.0f) {
                const float t = (sy - chinYm) * sgn / chinSpan;
                const float wv = smoothstep01(0.0f, 0.45f, t) *
                                 (1.0f - smoothstep01(0.92f, 1.10f, t));
                if (wv > 1e-4f) {
                    const float u = fabsf((sx - g.cx) / halfW);
                    const float lat = 1.0f - 0.60f * smoothstep01(0.20f, 1.0f, u);
                    const float k = chinK * wv * lat;
                    if (k > 1e-4f) sy = chinYm + (sy - chinYm) * (1.0f + k);
                }
            }

            const float dxo = sx - ox;
            const float dyo = sy - oy;
            unsigned char* dstp = out + (size_t)x * 4;

            if (dxo > -0.02f && dxo < 0.02f && dyo > -0.02f && dyo < 0.02f) {
                memcpy(dstp, srow + (size_t)x * 4, 4);
                continue;
            }
            float lx = clampf(sx - (float)x0, 0.0f, (float)(rw - 1));
            float ly = clampf(sy - (float)y0, 0.0f, (float)(rh - 1));
            int ix = (int)lx;
            int iy = (int)ly;
            int ix1 = ix + 1;
            int iy1 = iy + 1;
            if (ix1 > rw - 1) ix1 = rw - 1;
            if (iy1 > rh - 1) iy1 = rh - 1;
            const float fx = lx - (float)ix;
            const float fy = ly - (float)iy;
            const unsigned char* p00 = src + (size_t)iy * rowBytes + (size_t)ix * 4;
            const unsigned char* p01 = src + (size_t)iy * rowBytes + (size_t)ix1 * 4;
            const unsigned char* p10 = src + (size_t)iy1 * rowBytes + (size_t)ix * 4;
            const unsigned char* p11 = src + (size_t)iy1 * rowBytes + (size_t)ix1 * 4;
            for (int c = 0; c < 4; c++) {
                const float a = (float)p00[c] * (1.0f - fx) + (float)p01[c] * fx;
                const float b = (float)p10[c] * (1.0f - fx) + (float)p11[c] * fx;
                dstp[c] = (unsigned char)(a * (1.0f - fy) + b * fy + 0.5f);
            }
        }
    }
}

// ===========================================================================
// 新算法（Mac 1.3.6.0 warpFace 解码实现 + 饱和强度曲线 + OBS 下巴变尖）
// ===========================================================================
void warpFaceV2(unsigned char* rgba, int w, int h, const FaceBox& f,
                const WarpParams& p, std::vector<unsigned char>& scratch,
                bool flipY) {
    if (!rgba || w <= 0 || h <= 0) return;
    if (p.thin <= 0.0f && p.eye <= 0.0f && p.chin <= 0.0f) return;
    WarpPlan g;
    if (!buildWarpPlan(f, p, w, h, flipY, g)) return;

    const int rw = g.rw, rh = g.rh;
    const int x0 = g.x0, y0 = g.y0;
    const size_t rowBytes = (size_t)rw * 4;
    const size_t needBytes = rowBytes * (size_t)rh;
    if (scratch.size() < needBytes) scratch.resize(needBytes);
    unsigned char* src = &scratch[0];
    for (int y = 0; y < rh; y++)
        memcpy(src + (size_t)y * rowBytes,
               rgba + ((size_t)(y0 + y) * (size_t)w + (size_t)x0) * 4, rowBytes);

    const float ux = g.cosA, uy = g.sinA;
    const float vx = -g.sgn * g.sinA, vy = g.sgn * g.cosA;

    const float edgeMx = g.edgeMx, edgeMy = g.edgeMy;
    std::vector<float> edgeX((size_t)rw), edgeY((size_t)rh);
    for (int x = 0; x < rw; x++) {
        const float a = ss01(clampf((float)x / edgeMx, 0.0f, 1.0f));
        const float b = ss01(clampf((float)(rw - 1 - x) / edgeMx, 0.0f, 1.0f));
        edgeX[(size_t)x] = a * b;
    }
    for (int y = 0; y < rh; y++) {
        const float a = ss01(clampf((float)y / edgeMy, 0.0f, 1.0f));
        const float b = ss01(clampf((float)(rh - 1 - y) / edgeMy, 0.0f, 1.0f));
        edgeY[(size_t)y] = a * b;
    }

    for (int y = 0; y < rh; y++) {
        const float oy = (float)(y0 + y);
        unsigned char* out = rgba + ((size_t)(y0 + y) * (size_t)w + (size_t)x0) * 4;
        const unsigned char* srow = src + (size_t)y * rowBytes;
        const float edgeYf = edgeY[(size_t)y];

        for (int x = 0; x < rw; x++) {
            const float ox = (float)(x0 + x);
            float sx = ox;
            float sy = oy;

            if (g.doEye) {
                for (int e = 0; e < 2; e++) {
                    const float ex = e ? g.eyeLx : g.eyeRx;
                    const float ey = e ? g.eyeLy : g.eyeRy;
                    const float dx = sx - ex;
                    const float dy = sy - ey;
                    const float r2 = (dx * dx + dy * dy) / g.eyeR2;
                    if (r2 >= 1.0f) continue;
                    const float q = 1.0f - r2;
                    const float fall = q * q;
                    const float m = 1.0f + g.eyeAmp * fall;
                    sx = ex + dx / m;
                    sy = ey + dy / m;
                }
            }

            const float edgeFade = edgeX[(size_t)x] * edgeYf;

            if (g.doThin) {
                const float dx = sx - g.eyeMidX;
                const float dy = sy - g.eyeMidY;
                const float V = vx * dx + vy * dy;
                const float v = V / g.L;
                if (v > -0.45f && v < 2.15f) {
                    const float U = ux * dx + uy * dy;
                    const float u = U / g.halfW;
                    const float vc = clampf(v, 0.0f, 1.15f);
                    const float u0 = g.uMouth * vc;
                    const float du = u - u0;
                    const float sideSign = (du >= 0.0f) ? 1.0f : -1.0f;
                    const float sd = fabsf(du);
                    const float wv = 1.0f - 0.24f * ss01(clampf((v - 0.92f) / 0.78f, 0.0f, 1.0f));
                    const float sideBias = g.bias * sideSign;
                    const float sideGain1 = clampf(1.0f - 0.35f * sideBias, 0.65f, 1.25f);
                    const float d = sd / (wv * sideGain1);
                    if (d > 1e-4f && d < 1.65f) {
                        const float ssA = ss01(clampf((v + 0.35f) / 0.60f, 0.0f, 1.0f));
                        const float ssB = ss01(clampf((v - 0.50f) / 0.40f, 0.0f, 1.0f));
                        const float ssC = ss01(clampf((d - 0.60f) / 0.35f, 0.0f, 1.0f));
                        const float baseShape = 0.15f * ssA * (1.0f - ssB) * ssC;
                        const float wVert1 = ss01(clampf((v - 0.22f) / 0.63f, 0.0f, 1.0f));
                        const float ss_lo = ss01(clampf((v - 1.48f) / 0.40f, 0.0f, 1.0f));
                        const float ss_hi = ss01(clampf((v - 0.95f) / 0.43f, 0.0f, 1.0f));
                        const float lateFade = 1.0f - ss01(clampf((v - 1.55f) / 0.37f, 0.0f, 1.0f));
                        const float lateFade2 = 1.0f - ss01(clampf((v - 1.68f) / 0.50f, 0.0f, 1.0f));
                        const float shapeV = wVert1 * (1.0f + 0.22f * ss_hi * lateFade) *
                                             (1.0f - 0.28f * ss_lo) * lateFade2;
                        const float vertAmp = baseShape > shapeV ? baseShape : shapeV;
                        if (vertAmp > 1e-4f) {
                            const float sinTheta = sinf(clampf(d / 0.96f, 0.0f, 1.0f) * 1.57079633f);
                            const float lateLat = 1.0f - ss01(clampf((d - 0.98f) / 0.66f, 0.0f, 1.0f));
                            const float s1 = sinTheta * lateLat;
                            if (s1 > 1e-4f) {
                                // 鼻/嘴保护窗：椭圆**中心衰减最大**（w=0.32/0.28），
                                // 向外平滑升到 1（r>=1 不再保护）。
                                // 旧写法是 1 - k*ss01(...) —— 两端写反：中心 w=1（不保护），
                                // 椭圆边缘 w=1-k（保护最强），椭圆外又跳回 1，形成一圈
                                // 宽度只有几个像素的陡变环。落在嘴部椭圆边缘的嘴角
                                // 因此被钉住位移、紧邻的脸颊却被大幅向内拉，观感就是
                                // 「嘴角留在收缩后的面部轮廓外」（1.4.0.0 用户截图复现）。
                                const float x2 = (u - g.yaw) * g.halfW / g.norm1;
                                const float y2 = (v - g.pitch) * g.L / g.norm2;
                                const float r2 = x2 * x2 + y2 * y2;
                                float w2 = 1.0f;
                                if (r2 < 1.0f)
                                    w2 = 0.32f + 0.68f * ss01(clampf((r2 - 0.1f) / 0.9f, 0.0f, 1.0f));
                                const float x3 = (u - g.uMouth) * g.halfW / g.mouthDenX;
                                const float y3 = (v - 1.0f) * g.L / g.mouthDenY;
                                const float r3 = x3 * x3 + y3 * y3;
                                float w3 = 1.0f;
                                if (r3 < 1.0f)
                                    w3 = 0.28f + 0.72f * ss01(clampf((r3 - 0.1f) / 0.9f, 0.0f, 1.0f));
                                const float sideGain2 = clampf(1.0f - 0.28f * sideBias, 0.68f, 1.1f);
                                const float dispMag = g.thinAmpBase * vertAmp * s1 * w2 * w3 *
                                                      edgeFade * sideGain2;
                                sx += sideSign * dispMag * ux;
                                sy += sideSign * dispMag * uy;
                            }
                        }
                    }
                }
            }

            if (g.doChin) {
                const float dxm = sx - g.mouthCX;
                const float dym = sy - g.mouthCY;
                const float Vm = vx * dxm + vy * dym;
                const float t = (Vm - 0.06f * g.L) / g.L;
                if (t > 0.0f && t < 2.15f) {
                    const float Um = ux * dxm + uy * dym;
                    const float au = fabsf(Um / g.halfW);
                    const float lat = 1.0f - ss01(clampf((au - 0.22f) / 1.03f, 0.0f, 1.0f));
                    if (lat > 1e-4f) {
                        const float wV = ss01(clampf(t / 0.85f, 0.0f, 1.0f)) *
                                         (1.0f - ss01(clampf((t - 1.0f) / 1.10f, 0.0f, 1.0f)));
                        const float disp = g.chinAmpBase * wV * lat * edgeFade;
                        sx += disp * vx;
                        sy += disp * vy;
                        if (g.chinSharp) {
                            const float latSide =
                                smoothstep01(0.25f, 0.60f, au) *
                                (1.0f - smoothstep01(0.85f, 1.00f, au));
                            const float kH = 0.09f * g.chinS * wV * latSide;
                            if (kH > 1e-4f) sx = g.cx + (sx - g.cx) * (1.0f + kH);
                        }
                    }
                }
            }

            const float dxo = sx - ox;
            const float dyo = sy - oy;
            unsigned char* dstp = out + (size_t)x * 4;
            if (dxo > -0.02f && dxo < 0.02f && dyo > -0.02f && dyo < 0.02f) {
                memcpy(dstp, srow + (size_t)x * 4, 4);
                continue;
            }
            float lx = clampf(sx - (float)x0, 0.0f, (float)(rw - 1));
            float ly = clampf(sy - (float)y0, 0.0f, (float)(rh - 1));
            int ix = (int)lx;
            int iy = (int)ly;
            int ix1 = ix + 1;
            int iy1 = iy + 1;
            if (ix1 > rw - 1) ix1 = rw - 1;
            if (iy1 > rh - 1) iy1 = rh - 1;
            const float fx = lx - (float)ix;
            const float fy = ly - (float)iy;
            const unsigned char* p00 = src + (size_t)iy * rowBytes + (size_t)ix * 4;
            const unsigned char* p01 = src + (size_t)iy * rowBytes + (size_t)ix1 * 4;
            const unsigned char* p10 = src + (size_t)iy1 * rowBytes + (size_t)ix * 4;
            const unsigned char* p11 = src + (size_t)iy1 * rowBytes + (size_t)ix1 * 4;
            for (int c = 0; c < 4; c++) {
                const float a = (float)p00[c] * (1.0f - fx) + (float)p01[c] * fx;
                const float b = (float)p10[c] * (1.0f - fx) + (float)p11[c] * fx;
                dstp[c] = (unsigned char)(a * (1.0f - fy) + b * fy + 0.5f);
            }
        }
    }
}

}  // namespace

bool warpAlgoIsNew() { return warpCfg().algo != 0; }

// 由脸框 + 强度 + 画面宽高构造计划；CPU 与 GPU 共用。几何常量严格对齐 Mac 1.3.6.0。
bool buildWarpPlan(const FaceBox& f, const WarpParams& p, int frameW, int frameH,
                   bool flipY, WarpPlan& g) {
    if (!(f.w > 8.0f) || !(f.h > 8.0f)) return false;
    const WarpCfg& cfg = warpCfg();
    const float scale = cfg.scale;
    g = WarpPlan();
    g.sgn = flipY ? -1.0f : 1.0f;
    const float cx = f.x + f.w * 0.5f;
    g.cx = cx;
    g.fw = f.w;
    g.halfW = 0.5f * f.w;
    const float chinY = f.y + (flipY ? 0.0f : f.h);
    const float eyeYfb = f.y + (flipY ? 0.62f : 0.38f) * f.h;
    const float mouthYfb = f.y + (flipY ? 0.28f : 0.72f) * f.h;
    const float noseYfb = f.y + (flipY ? 0.44f : 0.56f) * f.h;
    float eyeRx = cx - 0.22f * f.w, eyeRy = eyeYfb;
    float eyeLx = cx + 0.22f * f.w, eyeLy = eyeYfb;
    float eyeDist = 0.44f * f.w;
    float eyeMidX = cx, eyeMidY = eyeYfb;
    float cosA = 1.0f, sinA = 0.0f;
    float noseX = cx, noseY = noseYfb;
    float mouthCX = cx, mouthCY = mouthYfb, mouthHalfW = 0.19f * f.w;
    bool hasEyes = false;

    if (f.hasKps) {
        const float r0x = f.kps[0], r0y = f.kps[1];
        const float l1x = f.kps[2], l1y = f.kps[3];
        float dx = l1x - r0x, dy = l1y - r0y;
        const float d = sqrtf(dx * dx + dy * dy);
        if (d > 4.0f && d < 3.0f * f.w) {
            eyeRx = r0x; eyeRy = r0y;
            eyeLx = l1x; eyeLy = l1y;
            eyeMidX = (r0x + l1x) * 0.5f;
            eyeMidY = (r0y + l1y) * 0.5f;
            eyeDist = d;
            hasEyes = true;
            if (dx < 0.0f) { dx = -dx; dy = -dy; }
            cosA = dx / d;
            sinA = dy / d;
        }
        const float nx = f.kps[4], ny = f.kps[5];
        if (nx > f.x - 0.3f * f.w && nx < f.x + 1.3f * f.w &&
            ny > f.y - 0.3f * f.h && ny < f.y + 1.3f * f.h) {
            noseX = nx;
            noseY = ny;
        }
        const float mcx = (f.kps[6] + f.kps[8]) * 0.5f;
        const float mcy = (f.kps[7] + f.kps[9]) * 0.5f;
        const float vx0 = -g.sgn * sinA;
        const float vy0 = g.sgn * cosA;
        const float vm = (mcx - eyeMidX) * vx0 + (mcy - eyeMidY) * vy0;
        bool mouthOk = false;
        if (vm > 0.08f * f.h && (chinY - mcy) * g.sgn > 0.0f) {
            const float mw = 0.5f * sqrtf((f.kps[8] - f.kps[6]) * (f.kps[8] - f.kps[6]) +
                                          (f.kps[9] - f.kps[7]) * (f.kps[9] - f.kps[7]));
            if (mw > 0.06f * f.h && mw < 0.45f * f.h) {
                mouthCX = mcx; mouthCY = mcy; mouthHalfW = mw;
                mouthOk = true;
            }
        }
        if (!mouthOk) {
            mouthCX = cx; mouthCY = mouthYfb; mouthHalfW = 0.19f * f.w;
        }
    }

    const float vx = -g.sgn * sinA;
    const float vy = g.sgn * cosA;
    const float ux = cosA;
    const float uy = sinA;

    const float vMouth = (mouthCX - eyeMidX) * vx + (mouthCY - eyeMidY) * vy;
    const float L = (vMouth > 0.18f * f.h && vMouth < 0.65f * f.h) ? vMouth : 0.34f * f.h;
    float dChin = (cx - eyeMidX) * vx + (chinY - eyeMidY) * vy;
    const float dLo = 1.45f * L, dHi = 2.15f * L;
    if (dChin < dLo) dChin = dLo;
    if (dChin > dHi) dChin = dHi;
    const float biasNum = (noseX - eyeMidX) * ux + (noseY - eyeMidY) * uy;
    const float bias = clampf(biasNum / (g.halfW + 1e-4f), -0.45f, 0.45f);
    const float uMouth = ((mouthCX - eyeMidX) * ux + (mouthCY - eyeMidY) * uy) / g.halfW;
    const float yaw = biasNum / g.halfW;
    const float pitch = ((noseX - eyeMidX) * vx + (noseY - eyeMidY) * vy) / L;
    const float raw = 0.35f * (dChin - L > 0.35f * L ? dChin - L : 0.35f * L) + 0.468f * L;
    const float chinCurve = clampf(raw, 0.50f * L, 0.98f * L);

    // 强度曲线：f(t) = cap * (1 - (1 - t)^(scale/cap))，t∈[0,1]。
    //   · t→0 时斜率 = scale（保留低档 2.5~3× 的放大手感，轻推滑块就有效果）；
    //   · t→1 时收敛到 cap（满档不再线性冲到 scale 倍，避免 2.8× 那种夸张变形）；
    //   · 单调递增、无折点，0 → 0（面板 0 逐字节透传）。
    auto curve = [&](float t) -> float {
        if (t <= 0.0f) return 0.0f;
        if (t > 1.0f) t = 1.0f;
        const float k = (cfg.cap > 1e-4f) ? (scale / cfg.cap) : 1.0f;
        return clampf(cfg.cap * (1.0f - powf(1.0f - t, k)), 0.0f, 3.2f);
    };
    const float thinS = curve(p.thin);
    const float eyeS = curve(p.eye);
    const float chinS = curve(p.chin);

    // ROI：脸框外扩 0.40w / 0.24h（视觉上方）与 0.48h（视觉下方）
    const float mx = 0.40f * g.fw;
    const float mTop = (flipY ? 0.24f : 0.48f) * f.h;
    const float mBot = (flipY ? 0.48f : 0.24f) * f.h;
    int x0 = (int)floorf(f.x - mx);
    int x1 = (int)ceilf(f.x + f.w + mx);
    int y0 = (int)floorf(f.y - (flipY ? mBot : mTop));
    int y1 = (int)ceilf(f.y + f.h + (flipY ? mTop : mBot));
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > frameW) x1 = frameW;
    if (y1 > frameH) y1 = frameH;
    const int rw = x1 - x0;
    const int rh = y1 - y0;
    if (rw <= 2 || rh <= 2) return false;

    // 大眼
    float eyeR = 0.52f * eyeDist;
    const float eyeMin = 0.10f * f.w;
    const float eyeMax = 0.35f * f.w;
    if (eyeR < eyeMin) eyeR = eyeMin;
    if (eyeR > eyeMax) eyeR = eyeMax;

    g.x0 = x0; g.y0 = y0; g.rw = rw; g.rh = rh;
    g.cosA = cosA; g.sinA = sinA;
    g.eyeRx = eyeRx; g.eyeRy = eyeRy; g.eyeLx = eyeLx; g.eyeLy = eyeLy;
    g.eyeMidX = eyeMidX; g.eyeMidY = eyeMidY;
    g.eyeR2 = eyeR * eyeR;
    g.eyeAmp = 0.55f * eyeS;
    g.doEye = (p.eye > 0.0f && hasEyes && eyeR > 1.0f) ? 1 : 0;
    g.doThin = (p.thin > 0.0f && g.halfW > 4.0f && L > 4.0f) ? 1 : 0;
    g.doChin = (p.chin > 0.0f && chinCurve > 4.0f) ? 1 : 0;
    g.chinSharp = cfg.chinSharp ? 1 : 0;
    g.L = L;
    g.mouthCX = mouthCX; g.mouthCY = mouthCY; g.mouthHalfW = mouthHalfW;
    g.uMouth = uMouth; g.yaw = yaw; g.pitch = pitch; g.bias = bias;
    g.chinCurve = chinCurve;
    g.thinAmpBase = 0.16f * thinS * g.halfW;
    g.chinAmpBase = 0.16f * chinS * chinCurve;
    g.norm1 = (0.15f * g.fw > 6.0f) ? 0.15f * g.fw : 6.0f;
    g.norm2 = (0.22f * L > 6.0f) ? 0.22f * L : 6.0f;
    g.mouthDenX = (1.08f * mouthHalfW > 0.17f * f.w) ? 1.08f * mouthHalfW : 0.17f * f.w;
    g.mouthDenY = (0.25f * L > 6.0f) ? 0.25f * L : 6.0f;
    g.edgeMx = (0.08f * (float)rw > 4.0f) ? 0.08f * (float)rw : 4.0f;
    g.edgeMy = (0.08f * (float)rh > 4.0f) ? 0.08f * (float)rh : 4.0f;
    g.thinS = thinS;
    g.chinS = chinS;
    return true;
}

void warpFace(unsigned char* rgba, int w, int h, const FaceBox& f,
              const WarpParams& p, std::vector<unsigned char>& scratch,
              bool flipY) {
    if (warpCfg().algo == 0) {
        warpFaceOld(rgba, w, h, f, p, scratch, flipY);
    } else {
        warpFaceV2(rgba, w, h, f, p, scratch, flipY);
    }
}

}  // namespace beautycore
