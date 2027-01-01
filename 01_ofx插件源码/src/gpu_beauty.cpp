// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 DaVinci Beauty contributors
// gpu_beauty.cpp —— D3D11 GPU 后端（P1：ROI 优先的传输管道）
//
// 设计理由见 gpu_beauty.h 文件头。这里只记实现层面必须知道的几个坑：
//
// 坑 1：DYNAMIC → STAGING 的 CopyResource 走驱动慢路径（P1 校准里实测把下载
//       测成 2.2 GB/s，真值 16.8 GB/s）。下载一律经 DEFAULT 中转。
//
// 坑 2：不能把 DYNAMIC 纹理直接当 SRV 让 CS 读。部分驱动对「可锁纹理被着色器
//       读取」会退化成每次 dispatch 前内部影子拷贝，实测把 1.84MP 的恒等拷贝
//       从 1ms 拖到 15ms。先 CopyResource 到 DEFAULT 再读。
//
// 坑 3：显式 fence 极贵。本机 End(QUERY)+Flush+GetData 自旋固定 11~15ms，
//       与帧大小无关 —— 那是 Optimus 的同步代价，不是 GPU 在算。
//       管道里只留 Map(READ) 一次自然阻塞。
//
// 坑 4：帧缓冲是 RGBA8，不是 float。按 float 读会 4 倍越界。
//       P1 第一版就这么崩过（access violation），根因是只看 process() 的
//       `unsigned char*` 参数就假定它是 float 位模式。

#include "gpu_beauty.h"
#include "beauty_pool.h"
#include "beauty_warp.h"
#include "beauty_hwprobe.h"
#include "beauty_log.h"
#include "beauty_freq.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>

#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

namespace {

// 引擎帧缓冲的像素格式。R8G8B8A8_UINT 而不是 _UNORM：UINT 读出来就是
// 0..255 的原始整数，不经过任何归一化，恒等拷贝天然逐字节精确。
const DXGI_FORMAT kFmt = DXGI_FORMAT_R8G8B8A8_UINT;

// ---------------------------------------------------------------- 全局状态

std::mutex           g_mtx;
ID3D11Device*        g_dev  = nullptr;
ID3D11DeviceContext* g_ctx  = nullptr;
ID3D11ComputeShader* g_cs[GPU_BEAUTY_STAGE_COUNT] = {nullptr, nullptr};
ID3D11ComputeShader* g_csWarp = nullptr;
ID3D11Buffer*        g_cbWarp = nullptr;

// 1.4.0.0 M3：GPU 色调（toneColor）着色器与常量缓冲
ID3D11ComputeShader* g_csBox  = nullptr;
ID3D11ComputeShader* g_csTone = nullptr;
ID3D11Buffer*        g_cbBox  = nullptr;   // 盒式滤波参数（bw,bh,R,dir）
ID3D11Buffer*        g_cbTone = nullptr;   // 色调参数（3×float4）
ID3D11Buffer*        g_cbLut  = nullptr;   // 560 个 float 的 LUT（静态）

ID3D11Texture2D*           g_texPack = nullptr;  // DYNAMIC，Map 写入（仅上传）
ID3D11Texture2D*           g_texA    = nullptr;  // DEFAULT，CS 输入
ID3D11Texture2D*           g_texB    = nullptr;  // DEFAULT，CS 输出
ID3D11Texture2D*           g_stage   = nullptr;  // STAGING，下载
ID3D11ShaderResourceView*  g_srvA    = nullptr;
ID3D11UnorderedAccessView* g_uavB    = nullptr;
int                        g_texW    = 0;
int                        g_texH    = 0;

// GPU 色调纹理池：尺寸一律 (ROI 宽+2) × (ROI 高+2)，外扩 1px 给 Sobel 提供邻域。
// T1 先当 R=24 H 结果、再当 R=3 H 结果、最后当最终输出；T2=wlong(T24) T3=wsmall(T3)。
ID3D11Texture2D*           g_tPack  = nullptr;  // DYNAMIC，上传
ID3D11Texture2D*           g_tMask  = nullptr;  // DEFAULT，掩码 ROI
ID3D11Texture2D*           g_tFrame = nullptr;  // DEFAULT，dst ROI 外扩 1px
ID3D11Texture2D*           g_tT1    = nullptr;  // DEFAULT，中间/输出
ID3D11Texture2D*           g_tT2    = nullptr;  // DEFAULT，wlong
ID3D11Texture2D*           g_tT3    = nullptr;  // DEFAULT，wsmall
ID3D11Texture2D*           g_tStage = nullptr;  // STAGING，下载
ID3D11ShaderResourceView*  g_srvMask  = nullptr;
ID3D11ShaderResourceView*  g_srvFrame = nullptr;
ID3D11ShaderResourceView*  g_srvT1    = nullptr;
ID3D11ShaderResourceView*  g_srvT2    = nullptr;
ID3D11ShaderResourceView*  g_srvT3    = nullptr;
ID3D11UnorderedAccessView* g_uavT1    = nullptr;
ID3D11UnorderedAccessView* g_uavT2    = nullptr;
ID3D11UnorderedAccessView* g_uavT3    = nullptr;
int                        g_toneW    = 0;
int                        g_toneH    = 0;

bool g_tried    = false;
bool g_ready    = false;
char g_err[512] = {0};

long long g_frames       = 0;
double    g_sumUpload    = 0.0;
double    g_sumSubmit    = 0.0;
double    g_sumDownload  = 0.0;
int       g_lastMismatch = -1;
int       g_lastMaxDiff  = 0;

// ---------------------------------------------------------------- 工具函数

double nowMsQpc() {
    static LARGE_INTEGER freq = [] {
        LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f;
    }();
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)freq.QuadPart;
}

void setErr(const char* what, HRESULT hr) {
    std::snprintf(g_err, sizeof(g_err), "%s (hr=0x%08lX)", what, (unsigned long)hr);
}

void releaseToneTextures() {
    if (g_srvMask)  { g_srvMask->Release();  g_srvMask  = nullptr; }
    if (g_srvFrame) { g_srvFrame->Release(); g_srvFrame = nullptr; }
    if (g_srvT1)    { g_srvT1->Release();    g_srvT1    = nullptr; }
    if (g_srvT2)    { g_srvT2->Release();    g_srvT2    = nullptr; }
    if (g_srvT3)    { g_srvT3->Release();    g_srvT3    = nullptr; }
    if (g_uavT1)    { g_uavT1->Release();    g_uavT1    = nullptr; }
    if (g_uavT2)    { g_uavT2->Release();    g_uavT2    = nullptr; }
    if (g_uavT3)    { g_uavT3->Release();    g_uavT3    = nullptr; }
    if (g_tPack)    { g_tPack->Release();    g_tPack    = nullptr; }
    if (g_tMask)    { g_tMask->Release();    g_tMask    = nullptr; }
    if (g_tFrame)   { g_tFrame->Release();   g_tFrame   = nullptr; }
    if (g_tT1)      { g_tT1->Release();      g_tT1      = nullptr; }
    if (g_tT2)      { g_tT2->Release();      g_tT2      = nullptr; }
    if (g_tT3)      { g_tT3->Release();      g_tT3      = nullptr; }
    if (g_tStage)   { g_tStage->Release();   g_tStage   = nullptr; }
    g_toneW = g_toneH = 0;
}

void releaseTextures() {
    if (g_srvA)    { g_srvA->Release();    g_srvA    = nullptr; }
    if (g_uavB)    { g_uavB->Release();    g_uavB    = nullptr; }
    if (g_texPack) { g_texPack->Release(); g_texPack = nullptr; }
    if (g_texA)    { g_texA->Release();    g_texA    = nullptr; }
    if (g_texB)    { g_texB->Release();    g_texB    = nullptr; }
    if (g_stage)   { g_stage->Release();   g_stage   = nullptr; }
    g_texW = g_texH = 0;
}

// 拆设备（调用方必须持 g_mtx）。
//
// P1 修复（2026-11-06）：原先只有 gpuBeautyShutdown 里有一份内联的拆卸代码，
// 而 createDevice 在「设备建好了、着色器没编译过」时会直接 return false —— 
// 此时 g_dev/g_ctx 非空但 g_ready=false，g_tried 又已经置位，于是这个设备
// 永远不会被任何人释放，一直挂到进程退出。抽出来之后两条路径共用同一份逻辑。
void releaseDevice() {
    releaseTextures();
    releaseToneTextures();
    for (int i = 0; i < GPU_BEAUTY_STAGE_COUNT; ++i) {
        if (g_cs[i]) { g_cs[i]->Release(); g_cs[i] = nullptr; }
    }
    if (g_csWarp) { g_csWarp->Release(); g_csWarp = nullptr; }
    if (g_cbWarp) { g_cbWarp->Release(); g_cbWarp = nullptr; }
    if (g_csBox)  { g_csBox->Release();  g_csBox  = nullptr; }
    if (g_csTone) { g_csTone->Release(); g_csTone = nullptr; }
    if (g_cbBox)  { g_cbBox->Release();  g_cbBox  = nullptr; }
    if (g_cbTone) { g_cbTone->Release(); g_cbTone = nullptr; }
    if (g_cbLut)  { g_cbLut->Release();  g_cbLut  = nullptr; }
    if (g_ctx) { g_ctx->ClearState(); g_ctx->Flush(); g_ctx->Release(); g_ctx = nullptr; }
    if (g_dev) { g_dev->Release(); g_dev = nullptr; }
    g_texW = g_texH = 0;
}

// ---------------------------------------------------------------- 着色器

// 恒等拷贝。读 SRV 得 uint4(0..255)，写 UAV 存 uint4(0..255)，中间不做任何
// 归一化 —— 所以「逐字节一致」是构造保证，不是容差内相等。
//
// 注意 RWTexture2D 的下标必须写成 tid.xy（operator[] 只接受一个 uint2，
// 写成 [x, y] 会编译失败 —— P1 的基准里踩过）。
const char* kCsIdentity = R"HLSL(
Texture2D<uint4>    srcTex : register(t0);
RWTexture2D<uint4>  dstTex : register(u0);

[numthreads(8, 8, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID) {
    uint w, h;
    dstTex.GetDimensions(w, h);
    if (tid.x >= w || tid.y >= h) return;
    dstTex[tid.xy] = srcTex.Load(int3((int)tid.x, (int)tid.y, 0));
}
)HLSL";

// 交换 R/B。用途有两个：
//   1) 证明 dispatch 真的执行了（恒等全过也可能是 CS 根本没跑）；
//   2) 证明校验函数抓得住差异（若比对永远返回「一致」，P2 的对拍就毫无意义）。
const char* kCsSwapRb = R"HLSL(
Texture2D<uint4>    srcTex : register(t0);
RWTexture2D<uint4>  dstTex : register(u0);

[numthreads(8, 8, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID) {
    uint w, h;
    dstTex.GetDimensions(w, h);
    if (tid.x >= w || tid.y >= h) return;
    uint4 c = srcTex.Load(int3((int)tid.x, (int)tid.y, 0));
    dstTex[tid.xy] = uint4(c.z, c.y, c.x, c.w);
}
)HLSL";


// ---- 1.4.0.0 M3：美形（新 V 脸液化）compute shader ----------------------
// 与 CPU warpFaceV2 逐步对应（beauty_warp.cpp）；常量由 WarpPlan 打包进
// cbuffer 的 v[41]，索引与 gpuBeautyWarpV2Roi 的填充严格一致。
// 像素格式仍是 R8G8B8A8_UINT：读原始 0..255，双线性在 float 中做完后
// floor(c+0.5) 写回，与 CPU 的 (unsigned char)(...+0.5f) 截断口径一致。
const char* kCsWarpV2 = R"HLSL(
Texture2D<uint4>   srcTex : register(t0);
RWTexture2D<uint4> dstTex : register(u0);
cbuffer WarpCB : register(b0) { float4 v[11]; };
float vv(int i) { return v[i >> 2][i & 3]; }

float ss01(float t) {
    t = clamp(t, 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}
float ssab(float a, float b, float x) {
    float t = clamp((x - a) / (b - a), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}
float4 loadF(int x, int y) {
    uint4 c = srcTex.Load(int3(x, y, 0));
    return float4((float)c.x, (float)c.y, (float)c.z, (float)c.w);
}

[numthreads(8, 8, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID) {
    int rw = (int)vv(2), rh = (int)vv(3);
    if ((int)tid.x >= rw || (int)tid.y >= rh) return;
    int ix0 = (int)vv(0), iy0 = (int)vv(1);
    float ox = (float)(ix0 + (int)tid.x);
    float oy = (float)(iy0 + (int)tid.y);
    float sx = ox, sy = oy;

    float sgn = vv(14);
    float ux = vv(15), uy = vv(16);
    float vx = -sgn * uy, vy = sgn * ux;

    float edgeMx = vv(37), edgeMy = vv(38);
    float ex1 = ss01((float)tid.x / edgeMx);
    float ex2 = ss01((float)(rw - 1 - (int)tid.x) / edgeMx);
    float ey1 = ss01((float)tid.y / edgeMy);
    float ey2 = ss01((float)(rh - 1 - (int)tid.y) / edgeMy);
    float edgeFade = (ex1 * ex2) * (ey1 * ey2);

    // ① 大眼
    if (vv(10) > 0.5) {
        for (int e = 0; e < 2; e++) {
            float ex = (e == 0) ? vv(4) : vv(6);
            float ey = (e == 0) ? vv(5) : vv(7);
            float dx = sx - ex;
            float dy = sy - ey;
            float r2 = (dx * dx + dy * dy) / vv(8);
            if (r2 >= 1.0) continue;
            float q = 1.0 - r2;
            float fall = q * q;
            float m = 1.0 + vv(9) * fall;
            sx = ex + dx / m;
            sy = ey + dy / m;
        }
    }

    // ② 瘦脸
    if (vv(11) > 0.5) {
        float dx = sx - vv(20);
        float dy = sy - vv(21);
        float V = vx * dx + vy * dy;
        float vn = V / vv(22);
        if (vn > -0.45 && vn < 2.15) {
            float U = ux * dx + uy * dy;
            float u = U / vv(19);
            float vc = clamp(vn, 0.0, 1.15);
            float u0 = vv(26) * vc;
            float du = u - u0;
            float sideSign = (du >= 0.0) ? 1.0 : -1.0;
            float sd = abs(du);
            float wv = 1.0 - 0.24 * ss01((vn - 0.92) / 0.78);
            float sideBias = vv(29) * sideSign;
            float sideGain1 = clamp(1.0 - 0.35 * sideBias, 0.65, 1.25);
            float d = sd / (wv * sideGain1);
            if (d > 1e-4 && d < 1.65) {
                float ssA = ss01((vn + 0.35) / 0.60);
                float ssB = ss01((vn - 0.50) / 0.40);
                float ssC = ss01((d - 0.60) / 0.35);
                float baseShape = 0.15 * ssA * (1.0 - ssB) * ssC;
                float wVert1 = ss01((vn - 0.22) / 0.63);
                float ss_lo = ss01((vn - 1.48) / 0.40);
                float ss_hi = ss01((vn - 0.95) / 0.43);
                float lateFade = 1.0 - ss01((vn - 1.55) / 0.37);
                float lateFade2 = 1.0 - ss01((vn - 1.68) / 0.50);
                float shapeV = wVert1 * (1.0 + 0.22 * ss_hi * lateFade) *
                               (1.0 - 0.28 * ss_lo) * lateFade2;
                float vertAmp = max(baseShape, shapeV);
                if (vertAmp > 1e-4) {
                    float sinTheta = sin(clamp(d / 0.96, 0.0, 1.0) * 1.57079633);
                    float lateLat = 1.0 - ss01((d - 0.98) / 0.66);
                    float s1 = sinTheta * lateLat;
                    if (s1 > 1e-4) {
                        float x2 = (u - vv(27)) * vv(19) / vv(33);
                        float y2 = (vn - vv(28)) * vv(22) / vv(34);
                        float r2 = x2 * x2 + y2 * y2;
                        // 与 CPU 同步：保护窗中心衰减最大、边缘平滑回到 1
                        // （旧写法两端写反，椭圆边缘形成陡变环 → 嘴角折痕）。
                        float w2 = 1.0;
                        if (r2 < 1.0) w2 = 0.32 + 0.68 * ss01((r2 - 0.1) / 0.9);
                        float x3 = (u - vv(26)) * vv(19) / vv(35);
                        float y3 = (vn - 1.0) * vv(22) / vv(36);
                        float r3 = x3 * x3 + y3 * y3;
                        float w3 = 1.0;
                        if (r3 < 1.0) w3 = 0.28 + 0.72 * ss01((r3 - 0.1) / 0.9);
                        float sideGain2 = clamp(1.0 - 0.28 * sideBias, 0.68, 1.1);
                        float dispMag = vv(31) * vertAmp * s1 * w2 * w3 * edgeFade * sideGain2;
                        sx += sideSign * dispMag * ux;
                        sy += sideSign * dispMag * uy;
                    }
                }
            }
        }
    }

    // ③ 下巴
    if (vv(12) > 0.5) {
        float dxm = sx - vv(23);
        float dym = sy - vv(24);
        float Vm = vx * dxm + vy * dym;
        float t = (Vm - 0.06 * vv(22)) / vv(22);
        if (t > 0.0 && t < 2.15) {
            float Um = ux * dxm + uy * dym;
            float au = abs(Um / vv(19));
            float lat = 1.0 - ss01((au - 0.22) / 1.03);
            if (lat > 1e-4) {
                float wV = ss01(t / 0.85) * (1.0 - ss01((t - 1.0) / 1.10));
                float disp = vv(32) * wV * lat * edgeFade;
                sx += disp * vx;
                sy += disp * vy;
                if (vv(13) > 0.5) {
                    float latSide = ssab(0.25, 0.60, au) * (1.0 - ssab(0.85, 1.00, au));
                    float kH = 0.09 * vv(40) * wV * latSide;
                    if (kH > 1e-4) sx = vv(17) + (sx - vv(17)) * (1.0 + kH);
                }
            }
        }
    }

    // ④ 采样（与 CPU 相同的直拷阈值 + 双线性）
    float dxo = sx - ox, dyo = sy - oy;
    if (dxo > -0.02 && dxo < 0.02 && dyo > -0.02 && dyo < 0.02) {
        dstTex[tid.xy] = srcTex.Load(int3((int)tid.x, (int)tid.y, 0));
        return;
    }
    float lx = clamp(sx - vv(0), 0.0, (float)(rw - 1));
    float ly = clamp(sy - vv(1), 0.0, (float)(rh - 1));
    int ix = (int)lx, iy = (int)ly;
    int ix1 = min(ix + 1, rw - 1);
    int iy1 = min(iy + 1, rh - 1);
    float fx = lx - (float)ix, fy = ly - (float)iy;
    float4 p00 = loadF(ix, iy), p01 = loadF(ix1, iy);
    float4 p10 = loadF(ix, iy1), p11 = loadF(ix1, iy1);
    float4 a = p00 * (1.0 - fx) + p01 * fx;
    float4 b = p10 * (1.0 - fx) + p11 * fx;
    float4 c = a * (1.0 - fy) + b * fy;
    dstTex[tid.xy] = uint4(
        (uint)clamp(floor(c.x + 0.5), 0.0, 255.0),
        (uint)clamp(floor(c.y + 0.5), 0.0, 255.0),
        (uint)clamp(floor(c.z + 0.5), 0.0, 255.0),
        (uint)clamp(floor(c.w + 0.5), 0.0, 255.0));
}
)HLSL";

// ---- 1.4.0.0 M3：色调（toneColor）compute shader -------------------------
// 第一段：掩码权重的盒式均值单趟（dir=0 横向 H，dir=1 纵向 V）。
// 直接按窗口逐点求和再做整数除法（sum/cnt），与 CPU 的盒式滑动窗口逐位一致：
//   · 窗口 = [max(0, i-R), min(n-1, i+R)]，cnt 为实际元素个数（边界收窄）
//   · 中间结果是 uint8，纵趟读横趟已截断的结果
const char* kCsBox = R"HLSL(
Texture2D<uint4>   srcTex : register(t0);
RWTexture2D<uint4> dstTex : register(u0);
cbuffer BoxCB : register(b0) { uint4 p; };

[numthreads(16, 16, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID) {
    int bw = (int)p.x, bh = (int)p.y, R = (int)p.z, dir = (int)p.w;
    int ix = (int)tid.x, iy = (int)tid.y;
    if (ix >= bw || iy >= bh) return;
    uint sum = 0;
    int cnt = 0;
    if (dir == 0) {
        int lo = max(0, ix - R);
        int hi = min(bw - 1, ix + R);
        for (int xx = lo; xx <= hi; xx++) {
            sum += srcTex.Load(int3(xx, iy, 0)).x;
            cnt++;
        }
    } else {
        int lo = max(0, iy - R);
        int hi = min(bh - 1, iy + R);
        for (int yy = lo; yy <= hi; yy++) {
            sum += srcTex.Load(int3(ix, yy, 0)).x;
            cnt++;
        }
    }
    dstTex[tid.xy] = uint4(sum / (uint)cnt, 0, 0, 0);
}
)HLSL";

// 第二段：最终色调合成，与 CPU toneColor 逐行对应：
//   mv = doDither ? (wlong * min(255, wsmall*4)) / 255 : mask
//   edge = Sobel(dst.G)（frameTex 已按帧边界复制外扩 1px）
//   sk = mv/255 * (256-edge)/256
//   清晰 → 美白 → 红润（浮点 LUT 插值）→ Bayer4×4 抖动 → floor(c+0.5+dth)
// LUT 常量缓冲布局与 beauty_freq.cpp 的 toneLutPack 严格一致：
//   [0..254] 清晰 5 档表（a*51+c*17+k），[255..509] 美白表，
//   [510..526] 红润 G 增量，[527..543] 红润 B 增量，[544..559] Bayer。
const char* kCsTone = R"HLSL(
Texture2D<uint4>   frameTex  : register(t0);
Texture2D<uint4>   maskTex   : register(t1);
Texture2D<uint4>   wlongTex  : register(t2);
Texture2D<uint4>   wsmallTex : register(t3);
RWTexture2D<uint4> outTex    : register(u0);
cbuffer ToneCB : register(b0) {
    float4 p0;   // bw, bh, clarity, whiten
    float4 p1;   // rosy, doClar, doWhiten, doRosy
    float4 p2;   // doDither, roi.x0, roi.y0, unused
};
cbuffer ToneLut : register(b1) { float4 lut[140]; };

float L(int i) { return lut[i >> 2][i & 3]; }

float lut17At(int base, float v) {
    float p = v * (1.0f / 16.0f);
    if (p >= 16.0f) return L(base + 16);
    if (p <= 0.0f) return L(base);
    int i = (int)p;
    float f = p - (float)i;
    float a = L(base + i);
    float b = L(base + i + 1);
    return a + (b - a) * f;
}

float lut5At(int tableBase, int c, float a, float v) {
    float x = a * 4.0f;
    if (x < 0.0f) x = 0.0f;
    if (x > 3.999f) x = 3.999f;
    int i0 = (int)x;
    float f = x - (float)i0;
    float lo = lut17At(tableBase + i0 * 51 + c * 17, v);
    float hi = lut17At(tableBase + (i0 + 1) * 51 + c * 17, v);
    return lo + (hi - lo) * f;
}

[numthreads(8, 8, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID) {
    int bw = (int)p0.x, bh = (int)p0.y;
    int ix = (int)tid.x, iy = (int)tid.y;
    if (ix >= bw || iy >= bh) return;
    float clarity = p0.z, whiten = p0.w, rosy = p1.x;
    bool doClar = p1.y > 0.5f;
    bool doWhiten = p1.z > 0.5f;
    bool doRosy = p1.w > 0.5f;
    bool doDither = p2.x > 0.5f;
    int x0 = (int)p2.y, y0 = (int)p2.z;

    uint mv;
    if (doDither) {
        int wl = (int)wlongTex.Load(int3(ix, iy, 0)).x;
        int ws = (int)wsmallTex.Load(int3(ix, iy, 0)).x;
        int gate = ws * 4;
        if (gate > 255) gate = 255;
        mv = (uint)((wl * gate) / 255);
    } else {
        mv = maskTex.Load(int3(ix, iy, 0)).x;
    }
    // frameTex 的 (ix+1, iy+1) 就是当前像素；(ix..ix+2, iy..iy+2) 是 3×3 邻域。
    uint4 c = frameTex.Load(int3(ix + 1, iy + 1, 0));
    if (mv == 0) { outTex[tid.xy] = c; return; }

    int edge = 0;
    if (doDither) {
        int l00 = (int)frameTex.Load(int3(ix,     iy,     0)).y;
        int l01 = (int)frameTex.Load(int3(ix + 1, iy,     0)).y;
        int l02 = (int)frameTex.Load(int3(ix + 2, iy,     0)).y;
        int l10 = (int)frameTex.Load(int3(ix,     iy + 1, 0)).y;
        int l12 = (int)frameTex.Load(int3(ix + 2, iy + 1, 0)).y;
        int l20 = (int)frameTex.Load(int3(ix,     iy + 2, 0)).y;
        int l21 = (int)frameTex.Load(int3(ix + 1, iy + 2, 0)).y;
        int l22 = (int)frameTex.Load(int3(ix + 2, iy + 2, 0)).y;
        int gx = (l02 + 2 * l12 + l22) - (l00 + 2 * l10 + l20);
        int gy = (l20 + 2 * l21 + l22) - (l00 + 2 * l01 + l02);
        int mag = ((gx < 0 ? -gx : gx) + (gy < 0 ? -gy : gy)) / 2;
        if (mag >= 306) edge = 192;
        else if (mag > 102) edge = (mag - 102) * 192 / 204;
    }

    float sk = (float)mv * (1.0f / 255.0f) * (float)(256 - edge) * (1.0f / 256.0f);
    float r = (float)c.x;
    float g = (float)c.y;
    float b = (float)c.z;
    if (doClar) {
        r += (lut5At(0, 0, clarity, r) - r) * sk;
        g += (lut5At(0, 1, clarity, g) - g) * sk;
        b += (lut5At(0, 2, clarity, b) - b) * sk;
    }
    if (doWhiten) {
        r += (lut5At(255, 0, whiten, r) - r) * sk;
        g += (lut5At(255, 1, whiten, g) - g) * sk;
        b += (lut5At(255, 2, whiten, b) - b) * sk;
    }
    if (doRosy) {
        g += (lut17At(510, g) * rosy) * sk;
        b += (lut17At(527, b) * rosy) * sk;
    }
    float dth = 0.0f;
    if (doDither) {
        int fx = x0 + ix, fy = y0 + iy;
        int bi = ((fy & 3) << 2) | (fx & 3);
        dth = (L(544 + bi) + 0.5f) * (1.0f / 16.0f) - 0.5f;
    }
    float rq = r + 0.5f + dth;
    float gq = g + 0.5f + dth;
    float bq = b + 0.5f + dth;
    outTex[tid.xy] = uint4(
        (uint)clamp(floor(rq), 0.0f, 255.0f),
        (uint)clamp(floor(gq), 0.0f, 255.0f),
        (uint)clamp(floor(bq), 0.0f, 255.0f),
        c.w);
}
)HLSL";

bool compileCs(const char* src, const char* name, ID3D11ComputeShader** out) {
    ID3DBlob* code = nullptr;
    ID3DBlob* err  = nullptr;
    UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_ENABLE_STRICTNESS |
                 D3DCOMPILE_IEEE_STRICTNESS;
    HRESULT hr = D3DCompile(src, std::strlen(src), name, nullptr, nullptr,
                            "CSMain", "cs_5_0", flags, 0, &code, &err);
    if (FAILED(hr)) {
        std::snprintf(g_err, sizeof(g_err), "编译 %s 失败: %s", name,
                      err ? (const char*)err->GetBufferPointer() : "(无信息)");
        if (err)  err->Release();
        if (code) code->Release();
        return false;
    }
    hr = g_dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(),
                                    nullptr, out);
    code->Release();
    if (err) err->Release();
    if (FAILED(hr)) { setErr("CreateComputeShader", hr); return false; }
    return true;
}

// ---------------------------------------------------------------- 设备创建

// 与 beauty_hwprobe 的选法一致：排除软件渲染器（Basic Render Driver 也能建
// 设备，但比 CPU 还慢），独显优先，其次显存大者。本机是 RTX 5060 Laptop +
// Intel 核显双显卡，选错的后果是 4K 纹理在核显共享显存上分配失败。
IDXGIAdapter1* pickAdapter() {
    IDXGIFactory1* fac = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&fac)) || !fac)
        return nullptr;

    IDXGIAdapter1* best = nullptr;
    unsigned long long bestScore = 0;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* ad = nullptr;
        if (fac->EnumAdapters1(i, &ad) != S_OK || !ad) break;
        DXGI_ADAPTER_DESC1 d{};
        if (FAILED(ad->GetDesc1(&d))) { ad->Release(); continue; }
        if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) { ad->Release(); continue; }

        unsigned long long score = d.DedicatedVideoMemory / (1024ull * 1024ull) + 1;
        if (d.VendorId != 0x8086) score += 100000ull;   // 独显优先
        if (score > bestScore) {
            if (best) best->Release();
            best = ad;
            bestScore = score;
        } else {
            ad->Release();
        }
    }
    fac->Release();
    return best;
}

bool createDevice() {
    IDXGIAdapter1* ad = pickAdapter();
    if (!ad) { std::snprintf(g_err, sizeof(g_err), "没有可用 D3D11 适配器"); return false; }

    DXGI_ADAPTER_DESC1 d{};
    ad->GetDesc1(&d);

    static const D3D_FEATURE_LEVEL want[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0
    };
    D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(ad, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                   want, 2, D3D11_SDK_VERSION,
                                   &g_dev, &got, &g_ctx);
    if (hr == E_INVALIDARG) {
        hr = D3D11CreateDevice(ad, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                               want + 1, 1, D3D11_SDK_VERSION,
                               &g_dev, &got, &g_ctx);
    }
    ad->Release();
    if (FAILED(hr) || !g_dev || !g_ctx) {
        setErr("D3D11CreateDevice", hr);
        releaseDevice();      // 半成功也要拆干净，见 releaseDevice 的注释
        return false;
    }

    if (!compileCs(kCsIdentity, "gpu_beauty_identity", &g_cs[GPU_BEAUTY_IDENTITY])) {
        releaseDevice();
        return false;
    }
    if (!compileCs(kCsSwapRb,   "gpu_beauty_swaprb",   &g_cs[GPU_BEAUTY_SWAP_RB])) {
        releaseDevice();
        return false;
    }
    if (!compileCs(kCsWarpV2,   "gpu_beauty_warpv2",   &g_csWarp)) {
        releaseDevice();
        return false;
    }
    {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(float) * 44;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        HRESULT hb = g_dev->CreateBuffer(&bd, nullptr, &g_cbWarp);
        if (FAILED(hb)) { setErr("CreateBuffer(warp cb)", hb); releaseDevice(); return false; }
    }

    // 1.4.0.0 M3：GPU 色调（盒式滤波 + LUT 合成）
    if (!compileCs(kCsBox,  "gpu_beauty_box",  &g_csBox)) {
        releaseDevice();
        return false;
    }
    if (!compileCs(kCsTone, "gpu_beauty_tone", &g_csTone)) {
        releaseDevice();
        return false;
    }
    {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 16;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        HRESULT hb = g_dev->CreateBuffer(&bd, nullptr, &g_cbBox);
        if (FAILED(hb)) { setErr("CreateBuffer(tone box cb)", hb); releaseDevice(); return false; }
        bd.ByteWidth = 48;
        hb = g_dev->CreateBuffer(&bd, nullptr, &g_cbTone);
        if (FAILED(hb)) { setErr("CreateBuffer(tone cb)", hb); releaseDevice(); return false; }
    }
    {
        // LUT 一次上传常驻：560 float 与 toneLutPack 一一对应
        float lut[560];
        beautycore::toneLutPack(lut);
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(lut);
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA sd{};
        sd.pSysMem = lut;
        HRESULT hb = g_dev->CreateBuffer(&bd, &sd, &g_cbLut);
        if (FAILED(hb)) { setErr("CreateBuffer(tone lut)", hb); releaseDevice(); return false; }
    }

    NALOG(BEAUTY_LOG_INFO,
          "GPU 后端已就绪：适配器=%ls 显存=%lluMB CS5.0 编译通过",
          d.Description, (unsigned long long)(d.DedicatedVideoMemory / (1024 * 1024)));
    return true;
}

// ---------------------------------------------------------------- 纹理池

// 纹理池尺寸上限：超过即回落 CPU（D3D11 纹理上限 16384，这里取 8192 留余量）
const int kMaxGpuTexDim = 8192;

bool ensureTextures(int w, int h) {
    // 容量缓存：>= 需求直接复用（EMA 防抖让脸框每帧微动，按精确尺寸会逐帧重建）；
    // 容量远超需求（缩分辨率/ROI 大幅收小）时收缩，避免显存长期停在历史峰值。
    if (g_texPack && g_texA && g_texB && g_stage && g_srvA && g_uavB &&
        g_texW >= w && g_texH >= h) {
        if ((long long)w * h * 4 >= (long long)g_texW * g_texH) return true;
        releaseTextures();               // 收缩到当前需求
    } else {
        if (w <= 0 || h <= 0 || w > kMaxGpuTexDim || h > kMaxGpuTexDim) {
            std::snprintf(g_err, sizeof(g_err), "ROI 尺寸非法或超上限 (%dx%d)", w, h);
            return false;
        }
        if (g_texW > w) w = g_texW;   // 两个方向都只增不减，避免宽高交替振荡
        if (g_texH > h) h = g_texH;
        releaseTextures();
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = (UINT)w; td.Height = (UINT)h;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = kFmt;
    td.SampleDesc.Count = 1;

    td.Usage = D3D11_USAGE_DYNAMIC;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    HRESULT hr = g_dev->CreateTexture2D(&td, nullptr, &g_texPack);
    if (FAILED(hr)) { setErr("CreateTexture2D(upload)", hr); return false; }

    // 两张 DEFAULT 做 ping-pong：P2 的 21 趟磨皮每趟换方向，P1 只用 A→B 一趟，
    // 但结构先摆好，P2 不用改分配。
    D3D11_TEXTURE2D_DESC ad = td;
    ad.Usage = D3D11_USAGE_DEFAULT;
    ad.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    ad.CPUAccessFlags = 0;
    hr = g_dev->CreateTexture2D(&ad, nullptr, &g_texA);
    if (FAILED(hr)) { setErr("CreateTexture2D(A)", hr); releaseTextures(); return false; }
    hr = g_dev->CreateTexture2D(&ad, nullptr, &g_texB);
    if (FAILED(hr)) { setErr("CreateTexture2D(B)", hr); releaseTextures(); return false; }

    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    hr = g_dev->CreateTexture2D(&sd, nullptr, &g_stage);
    if (FAILED(hr)) { setErr("CreateTexture2D(staging)", hr); releaseTextures(); return false; }

    hr = g_dev->CreateShaderResourceView(g_texA, nullptr, &g_srvA);
    if (FAILED(hr)) { setErr("CreateSRV", hr); releaseTextures(); return false; }
    hr = g_dev->CreateUnorderedAccessView(g_texB, nullptr, &g_uavB);
    if (FAILED(hr)) { setErr("CreateUAV", hr); releaseTextures(); return false; }

    g_texW = w; g_texH = h;
    return true;
}

// GPU 色调纹理池：全部按 (ROI+2) 的尺寸分配，场景不变就不重建。
bool ensureToneTextures(int w, int h) {
    // 同 ensureTextures：容量缓存 + 大幅缩小时收缩
    if (g_tPack && g_tMask && g_tFrame && g_tT1 && g_tT2 && g_tT3 && g_tStage &&
        g_srvMask && g_srvFrame && g_srvT1 && g_srvT2 && g_srvT3 &&
        g_uavT1 && g_uavT2 && g_uavT3 &&
        g_toneW >= w && g_toneH >= h) {
        if ((long long)w * h * 4 >= (long long)g_toneW * g_toneH) return true;
        releaseToneTextures();
    } else {
        if (w <= 0 || h <= 0 || w > kMaxGpuTexDim || h > kMaxGpuTexDim) {
            std::snprintf(g_err, sizeof(g_err), "色调 ROI 尺寸非法或超上限 (%dx%d)", w, h);
            return false;
        }
        if (g_toneW > w) w = g_toneW;
        if (g_toneH > h) h = g_toneH;
        releaseToneTextures();
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = (UINT)w; td.Height = (UINT)h;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = kFmt;
    td.SampleDesc.Count = 1;

    td.Usage = D3D11_USAGE_DYNAMIC;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    HRESULT hr = g_dev->CreateTexture2D(&td, nullptr, &g_tPack);
    if (FAILED(hr)) { setErr("CreateTexture2D(tone upload)", hr); return false; }

    D3D11_TEXTURE2D_DESC dd = td;
    dd.Usage = D3D11_USAGE_DEFAULT;
    dd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    dd.CPUAccessFlags = 0;
    hr = g_dev->CreateTexture2D(&dd, nullptr, &g_tMask);
    if (FAILED(hr)) { setErr("CreateTexture2D(tone mask)", hr); releaseToneTextures(); return false; }
    hr = g_dev->CreateTexture2D(&dd, nullptr, &g_tFrame);
    if (FAILED(hr)) { setErr("CreateTexture2D(tone frame)", hr); releaseToneTextures(); return false; }
    hr = g_dev->CreateTexture2D(&dd, nullptr, &g_tT1);
    if (FAILED(hr)) { setErr("CreateTexture2D(tone T1)", hr); releaseToneTextures(); return false; }
    hr = g_dev->CreateTexture2D(&dd, nullptr, &g_tT2);
    if (FAILED(hr)) { setErr("CreateTexture2D(tone T2)", hr); releaseToneTextures(); return false; }
    hr = g_dev->CreateTexture2D(&dd, nullptr, &g_tT3);
    if (FAILED(hr)) { setErr("CreateTexture2D(tone T3)", hr); releaseToneTextures(); return false; }

    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    hr = g_dev->CreateTexture2D(&sd, nullptr, &g_tStage);
    if (FAILED(hr)) { setErr("CreateTexture2D(tone staging)", hr); releaseToneTextures(); return false; }

    hr = g_dev->CreateShaderResourceView(g_tMask,  nullptr, &g_srvMask);
    if (FAILED(hr)) { setErr("CreateSRV(tone mask)", hr); releaseToneTextures(); return false; }
    hr = g_dev->CreateShaderResourceView(g_tFrame, nullptr, &g_srvFrame);
    if (FAILED(hr)) { setErr("CreateSRV(tone frame)", hr); releaseToneTextures(); return false; }
    hr = g_dev->CreateShaderResourceView(g_tT1, nullptr, &g_srvT1);
    if (FAILED(hr)) { setErr("CreateSRV(tone T1)", hr); releaseToneTextures(); return false; }
    hr = g_dev->CreateShaderResourceView(g_tT2, nullptr, &g_srvT2);
    if (FAILED(hr)) { setErr("CreateSRV(tone T2)", hr); releaseToneTextures(); return false; }
    hr = g_dev->CreateShaderResourceView(g_tT3, nullptr, &g_srvT3);
    if (FAILED(hr)) { setErr("CreateSRV(tone T3)", hr); releaseToneTextures(); return false; }
    hr = g_dev->CreateUnorderedAccessView(g_tT1, nullptr, &g_uavT1);
    if (FAILED(hr)) { setErr("CreateUAV(tone T1)", hr); releaseToneTextures(); return false; }
    hr = g_dev->CreateUnorderedAccessView(g_tT2, nullptr, &g_uavT2);
    if (FAILED(hr)) { setErr("CreateUAV(tone T2)", hr); releaseToneTextures(); return false; }
    hr = g_dev->CreateUnorderedAccessView(g_tT3, nullptr, &g_uavT3);
    if (FAILED(hr)) { setErr("CreateUAV(tone T3)", hr); releaseToneTextures(); return false; }

    g_toneW = w; g_toneH = h;
    return true;
}

// ROI 向外对齐到偶数：P2 的磨皮第一趟是 2×2 整数抽样下采样，
// 奇数宽高会让半分辨率层的边界与 CPU 参考版对不上。
GpuBeautyRoi alignRoi(GpuBeautyRoi r, int w, int h) {
    if (r.x0 < 0) r.x0 = 0;
    if (r.y0 < 0) r.y0 = 0;
    if (r.x1 > w) r.x1 = w;
    if (r.y1 > h) r.y1 = h;
    r.x0 &= ~1;
    r.y0 &= ~1;
    if (r.x1 < w) r.x1 = (r.x1 + 1) & ~1;
    if (r.y1 < h) r.y1 = (r.y1 + 1) & ~1;
    return r;
}

}  // namespace

// ---------------------------------------------------------------- 公开接口

bool gpuBeautyInit() {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_tried) return g_ready;
    g_tried = true;

    const BeautyHwInfo& hw = beautyHwProbe();
    if (hw.gpuTier == BEAUTY_GPU_NONE || !hw.gpuCs50Ok) {
        std::snprintf(g_err, sizeof(g_err), "硬件探测判定无可用 GPU（tier=%d cs5=%d）",
                      hw.gpuTier, hw.gpuCs50Ok ? 1 : 0);
        g_ready = false;
        return false;
    }
    g_ready = createDevice();
    if (!g_ready) NALOG(BEAUTY_LOG_WARNING, "GPU 后端初始化失败：%s（回退 CPU）", g_err);
    return g_ready;
}

bool gpuBeautyReady() {
    std::lock_guard<std::mutex> lk(g_mtx);
    return g_ready;
}

void gpuBeautyShutdown() {
    std::lock_guard<std::mutex> lk(g_mtx);
    // 2026-11-06：这个函数以前是死代码（零调用点），设备与纹理留到进程退出。
    // 现在由 ofx_plugin.cpp 的 onUnload 调用；g_tried 复位后，重载插件还能重建。
    releaseDevice();
    g_ready = false;
    g_tried = false;
    g_frames = 0;
    g_sumUpload = g_sumSubmit = g_sumDownload = 0.0;
}

bool gpuBeautyApplyRoi(const unsigned char* src, unsigned char* dst,
                       int w, int h, int rowPixels,
                       GpuBeautyRoi roi, int stage, GpuBeautyTiming* timing) {
    if (!src || !dst || w <= 0 || h <= 0 || rowPixels < w) return false;
    if (stage < 0 || stage >= GPU_BEAUTY_STAGE_COUNT) return false;
    roi = alignRoi(roi, w, h);
    if (roi.empty()) return false;

    // 2d（2027-01-01）：全局设备锁改 try_lock。另一个实例正在渲染时不阻塞本线程，
    // 直接返回 false 让调用方回落 CPU；CPU/GPU 输出等价，避免多片段并发时串行排队。
    std::unique_lock<std::mutex> lk(g_mtx, std::try_to_lock);
    if (!lk.owns_lock()) return false;
    if (!g_ready) return false;
    const int rw = roi.x1 - roi.x0, rh = roi.y1 - roi.y0;
    if (!ensureTextures(rw, rh)) return false;

    const size_t rowBytes = (size_t)rw * 4;

    // ---- 1. 上传：只搬 ROI 行 ----
    double t0 = nowMsQpc();
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(g_ctx->Map(g_texPack, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        std::snprintf(g_err, sizeof(g_err), "Map(upload) 失败");
        return false;
    }
    beautycore::parallelCopyRect(
        (unsigned char*)m.pData, m.RowPitch,
        src + ((size_t)roi.y0 * rowPixels + roi.x0) * 4,
        (size_t)rowPixels * 4, rowBytes, rh);
    g_ctx->Unmap(g_texPack, 0);
    // 坑 2：DYNAMIC 不直接当 SRV，先设备内拷到 DEFAULT。
    g_ctx->CopyResource(g_texA, g_texPack);
    double t1 = nowMsQpc();

    // ---- 2. 计算 ----
    ID3D11ShaderResourceView*  srv = g_srvA;
    ID3D11UnorderedAccessView* uav = g_uavB;
    g_ctx->CSSetShader(g_cs[stage], nullptr, 0);
    g_ctx->CSSetShaderResources(0, 1, &srv);
    g_ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    g_ctx->Dispatch((UINT)((rw + 7) / 8), (UINT)((rh + 7) / 8), 1);

    ID3D11ShaderResourceView*  nullSrv = nullptr;
    ID3D11UnorderedAccessView* nullUav = nullptr;
    g_ctx->CSSetShaderResources(0, 1, &nullSrv);
    g_ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
    g_ctx->CSSetShader(nullptr, nullptr, 0);

    // 坑 1：下载经 DEFAULT 中转。坑 3：不插 fence，靠 Map(READ) 自然阻塞。
    g_ctx->CopyResource(g_stage, g_texB);
    double t2 = nowMsQpc();

    // ---- 3. 下载：只写回 ROI 行 ----
    D3D11_MAPPED_SUBRESOURCE md{};
    if (FAILED(g_ctx->Map(g_stage, 0, D3D11_MAP_READ, 0, &md))) {
        std::snprintf(g_err, sizeof(g_err), "Map(download) 失败");
        return false;
    }
    beautycore::parallelCopyRect(
        dst + ((size_t)roi.y0 * rowPixels + roi.x0) * 4,
        (size_t)rowPixels * 4,
        (const unsigned char*)md.pData, md.RowPitch, rowBytes, rh);
    g_ctx->Unmap(g_stage, 0);
    double t3 = nowMsQpc();

    if (timing) {
        timing->uploadMs   = t1 - t0;
        timing->submitMs   = t2 - t1;
        timing->downloadMs = t3 - t2;   // 含 GPU 执行
        timing->totalMs    = t3 - t0;
        timing->roiW = rw;
        timing->roiH = rh;
    }
    g_frames++;
    g_sumUpload   += (t1 - t0);
    g_sumSubmit   += (t2 - t1);
    g_sumDownload += (t3 - t2);
    return true;
}

bool gpuBeautyVerifyRoi(const unsigned char* src, int w, int h, int rowPixels,
                        GpuBeautyRoi roi, int stage,
                        GpuBeautyTiming* timing,
                        int* outMismatch, int* outMaxDiff) {
    if (outMismatch) *outMismatch = -1;
    if (outMaxDiff)  *outMaxDiff = 0;

    GpuBeautyRoi r = alignRoi(roi, w, h);
    if (r.empty()) return false;
    const int rw = r.x1 - r.x0, rh = r.y1 - r.y0;

    // ROI 大小的临时缓冲：4K 全帧 8.3MP 的 RGBA8 是 33MB，按人脸 ROI 只要 7.4MB。
    // thread_local 而不是 static：Resolve 可能多线程并发 render 多个实例。
    const size_t n = (size_t)rw * (size_t)rh * 4;
    static thread_local std::vector<unsigned char> tmp;
    if (tmp.size() < n) tmp.resize(n);

    for (int y = 0; y < rh; ++y) {
        const unsigned char* s = src + ((size_t)(r.y0 + y) * rowPixels + r.x0) * 4;
        std::memcpy(&tmp[(size_t)y * rw * 4], s, (size_t)rw * 4);
    }

    GpuBeautyRoi local{0, 0, rw, rh};
    if (!gpuBeautyApplyRoi(&tmp[0], &tmp[0], rw, rh, rw, local, stage, timing))
        return false;

    int mism = 0, maxd = 0;
    for (int y = 0; y < rh; ++y) {
        const unsigned char* a = src + ((size_t)(r.y0 + y) * rowPixels + r.x0) * 4;
        const unsigned char* b = &tmp[(size_t)y * rw * 4];
        const size_t len = (size_t)rw * 4;
        if (std::memcmp(a, b, len) != 0) {
            for (size_t i = 0; i < len; ++i) {
                const int d = (int)a[i] - (int)b[i];
                if (d != 0) {
                    ++mism;
                    const int ad = (d < 0) ? -d : d;
                    if (ad > maxd) maxd = ad;
                }
            }
        }
    }
    if (outMismatch) *outMismatch = mism;
    if (outMaxDiff)  *outMaxDiff = maxd;

    {
        std::lock_guard<std::mutex> lk(g_mtx);
        g_lastMismatch = mism;
        g_lastMaxDiff  = maxd;
    }
    return mism == 0;
}

void gpuBeautyStats(long long* frames, double* avgUpload, double* avgSubmit,
                    double* avgDownload, int* lastMismatch, int* lastMaxDiff) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (frames)       *frames       = g_frames;
    if (avgUpload)    *avgUpload    = g_frames ? g_sumUpload / g_frames : 0.0;
    if (avgSubmit)    *avgSubmit    = g_frames ? g_sumSubmit / g_frames : 0.0;
    if (avgDownload)  *avgDownload  = g_frames ? g_sumDownload / g_frames : 0.0;
    if (lastMismatch) *lastMismatch = g_lastMismatch;
    if (lastMaxDiff)  *lastMaxDiff  = g_lastMaxDiff;
}

const char* gpuBeautyLastError() { return g_err; }

// ---- 1.4.0.0 M3：GPU 美形（新 V 脸液化）-------------------------------
bool gpuBeautyWarpV2Roi(const beautycore::WarpPlan& plan, unsigned char* rgba, int rowPixels,
                        GpuBeautyTiming* timing) {
    if (!rgba || rowPixels <= 0) return false;
    const int rw = plan.rw, rh = plan.rh;
    if (rw <= 2 || rh <= 2 || plan.x0 < 0 || plan.y0 < 0) return false;

    // 2d：并发争用不排队，拿不到锁直接回落 CPU（差异上限 1~2 像素 1 LSB）。
    std::unique_lock<std::mutex> lk(g_mtx, std::try_to_lock);
    if (!lk.owns_lock()) return false;
    if (!g_ready || !g_csWarp || !g_cbWarp) return false;
    if (!ensureTextures(rw, rh)) return false;

    const size_t rowBytes = (size_t)rw * 4;

    // 1) 上传 ROI
    double t0 = nowMsQpc();
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(g_ctx->Map(g_texPack, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        std::snprintf(g_err, sizeof(g_err), "Map(warp upload) 失败");
        return false;
    }
    beautycore::parallelCopyRect(
        (unsigned char*)m.pData, m.RowPitch,
        rgba + ((size_t)plan.y0 * rowPixels + plan.x0) * 4,
        (size_t)rowPixels * 4, rowBytes, rh);
    g_ctx->Unmap(g_texPack, 0);
    g_ctx->CopyResource(g_texA, g_texPack);

    // 2) 常量缓冲（索引与 kCsWarpV2 的注释一一对应）
    float cb[44] = {0};
    cb[0] = (float)plan.x0;   cb[1] = (float)plan.y0;
    cb[2] = (float)rw;        cb[3] = (float)rh;
    cb[4] = plan.eyeRx;       cb[5] = plan.eyeRy;
    cb[6] = plan.eyeLx;       cb[7] = plan.eyeLy;
    cb[8] = plan.eyeR2;       cb[9] = plan.eyeAmp;
    cb[10] = (float)plan.doEye; cb[11] = (float)plan.doThin;
    cb[12] = (float)plan.doChin; cb[13] = (float)plan.chinSharp;
    cb[14] = plan.sgn;        cb[15] = plan.cosA; cb[16] = plan.sinA;
    cb[17] = plan.cx;         cb[18] = plan.fw;   cb[19] = plan.halfW;
    cb[20] = plan.eyeMidX;    cb[21] = plan.eyeMidY; cb[22] = plan.L;
    cb[23] = plan.mouthCX;    cb[24] = plan.mouthCY;
    cb[25] = plan.mouthHalfW; cb[26] = plan.uMouth;
    cb[27] = plan.yaw;        cb[28] = plan.pitch; cb[29] = plan.bias;
    cb[30] = plan.chinCurve;  cb[31] = plan.thinAmpBase;
    cb[32] = plan.chinAmpBase; cb[33] = plan.norm1; cb[34] = plan.norm2;
    cb[35] = plan.mouthDenX;  cb[36] = plan.mouthDenY;
    cb[37] = plan.edgeMx;     cb[38] = plan.edgeMy;
    cb[39] = plan.thinS;      cb[40] = plan.chinS;
    {
        D3D11_MAPPED_SUBRESOURCE mc{};
        if (FAILED(g_ctx->Map(g_cbWarp, 0, D3D11_MAP_WRITE_DISCARD, 0, &mc))) {
            std::snprintf(g_err, sizeof(g_err), "Map(warp cb) 失败");
            return false;
        }
        std::memcpy(mc.pData, cb, sizeof(cb));
        g_ctx->Unmap(g_cbWarp, 0);
    }
    double t1 = nowMsQpc();

    // 3) dispatch
    ID3D11ShaderResourceView* srv = g_srvA;
    ID3D11UnorderedAccessView* uav = g_uavB;
    ID3D11Buffer* cbs = g_cbWarp;
    g_ctx->CSSetShader(g_csWarp, nullptr, 0);
    g_ctx->CSSetShaderResources(0, 1, &srv);
    g_ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    g_ctx->CSSetConstantBuffers(0, 1, &cbs);
    g_ctx->Dispatch((UINT)((rw + 7) / 8), (UINT)((rh + 7) / 8), 1);

    ID3D11ShaderResourceView* nullSrv = nullptr;
    ID3D11UnorderedAccessView* nullUav = nullptr;
    ID3D11Buffer* nullCb = nullptr;
    g_ctx->CSSetShaderResources(0, 1, &nullSrv);
    g_ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
    g_ctx->CSSetConstantBuffers(0, 1, &nullCb);
    g_ctx->CSSetShader(nullptr, nullptr, 0);

    g_ctx->CopyResource(g_stage, g_texB);
    double t2 = nowMsQpc();

    // 4) 下载写回 ROI
    D3D11_MAPPED_SUBRESOURCE md{};
    if (FAILED(g_ctx->Map(g_stage, 0, D3D11_MAP_READ, 0, &md))) {
        std::snprintf(g_err, sizeof(g_err), "Map(warp download) 失败");
        return false;
    }
    beautycore::parallelCopyRect(
        rgba + ((size_t)plan.y0 * rowPixels + plan.x0) * 4,
        (size_t)rowPixels * 4,
        (const unsigned char*)md.pData, md.RowPitch, rowBytes, rh);
    g_ctx->Unmap(g_stage, 0);
    double t3 = nowMsQpc();

    if (timing) {
        timing->uploadMs   = t1 - t0;
        timing->submitMs   = t2 - t1;
        timing->downloadMs = t3 - t2;
        timing->totalMs    = t3 - t0;
        timing->roiW = rw;
        timing->roiH = rh;
    }
    g_frames++;
    g_sumUpload   += (t1 - t0);
    g_sumSubmit   += (t2 - t1);
    g_sumDownload += (t3 - t2);
    return true;
}

// ---- 1.4.0.0 M3：GPU 色调（toneColor）-----------------------------------
bool gpuBeautyToneRoi(unsigned char* rgba, const unsigned char* mask,
                      int w, int h, GpuBeautyRoi roi,
                      float clarity, float whiten, float rosy,
                      GpuBeautyTiming* timing) {
    if (!rgba || !mask || w <= 0 || h <= 0) return false;
    if (clarity < 0.0f) clarity = 0.0f;
    if (clarity > 1.0f) clarity = 1.0f;
    if (whiten < 0.0f) whiten = 0.0f;
    if (whiten > 1.0f) whiten = 1.0f;
    if (rosy < 0.0f) rosy = 0.0f;
    if (rosy > 1.0f) rosy = 1.0f;
    if (clarity <= 0.0f && whiten <= 0.0f && rosy <= 0.0f) return false;
    if (roi.x0 < 0) roi.x0 = 0;
    if (roi.y0 < 0) roi.y0 = 0;
    if (roi.x1 > w) roi.x1 = w;
    if (roi.y1 > h) roi.y1 = h;
    if (roi.empty()) return false;
    const int bw = roi.x1 - roi.x0, bh = roi.y1 - roi.y0;
    if (bw < 1 || bh < 1) return false;
    const int Wt = bw + 2, Ht = bh + 2;

    // 2d：并发争用不排队，拿不到锁直接回落 CPU（色调 CPU/GPU 逐字节一致）。
    std::unique_lock<std::mutex> lk(g_mtx, std::try_to_lock);
    if (!lk.owns_lock()) return false;
    if (!g_ready || !g_csBox || !g_csTone || !g_cbBox || !g_cbTone || !g_cbLut)
        return false;
    if (!ensureToneTextures(Wt, Ht)) return false;

    const bool doClar = (clarity > 0.0f);
    const bool doWhiten = (whiten > 0.0f);
    const bool doRosy = (rosy > 0.0f);
    const bool doDither = doWhiten || doClar;

    double t0 = nowMsQpc();

    // 1) 上传掩码 ROI（展开成 RGBA8_UINT 的 .x）
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(g_ctx->Map(g_tPack, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        std::snprintf(g_err, sizeof(g_err), "Map(tone mask upload) 失败");
        return false;
    }
    {
        const int mt = beautycore::parallelIoThreads(bh, (size_t)bw * (size_t)bh * 4);
        auto expandRows = [&](int yb, int ye) {
            for (int y = yb; y < ye; ++y) {
                const unsigned char* s = mask + (size_t)(roi.y0 + y) * w + roi.x0;
                unsigned int* d =
                    (unsigned int*)((unsigned char*)m.pData + (size_t)y * m.RowPitch);
                for (int x = 0; x < bw; ++x) d[x] = (unsigned int)s[x];
            }
        };
        if (mt <= 1) expandRows(0, bh);
        else beautycore::parallelRows(0, bh, mt, expandRows);
    }
    g_ctx->Unmap(g_tPack, 0);
    g_ctx->CopyResource(g_tMask, g_tPack);

    // 2) 上传 dst 外扩 1px（帧边界复制）：
    //    纹理 u 列对应帧坐标 clamp(roi.x0 + u - 1, 0, w-1)，v 行同理。
    //    这样最终着色器里 (ix..ix+2, iy..iy+2) 恰好是 CPU Sobel 的 3×3 邻域。
    if (FAILED(g_ctx->Map(g_tPack, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        std::snprintf(g_err, sizeof(g_err), "Map(tone frame upload) 失败");
        return false;
    }
    {
        const int ft = beautycore::parallelIoThreads(Ht, (size_t)Wt * (size_t)Ht * 4);
        auto frameRows = [&](int vb, int ve) {
            for (int v = vb; v < ve; ++v) {
                int fy = roi.y0 + v - 1;
                if (fy < 0) fy = 0;
                if (fy >= h) fy = h - 1;
                const unsigned char* srow = rgba + (size_t)fy * w * 4;
                unsigned char* drow = (unsigned char*)m.pData + (size_t)v * m.RowPitch;
                const int fxLead = (roi.x0 == 0) ? 1 : 0;
                const int fxStart = roi.x0 - 1 + fxLead;
                const int copyLen = Wt - fxLead;
                const int maxLen = w - fxStart;
                if (copyLen > maxLen) {
                    std::memcpy(drow + (size_t)fxLead * 4, srow + (size_t)fxStart * 4,
                                (size_t)maxLen * 4);
                    for (int u = fxLead + maxLen; u < Wt; ++u)
                        std::memcpy(drow + (size_t)u * 4, srow + (size_t)(w - 1) * 4, 4);
                } else {
                    std::memcpy(drow + (size_t)fxLead * 4, srow + (size_t)fxStart * 4,
                                (size_t)copyLen * 4);
                }
                for (int u = 0; u < fxLead; ++u)
                    std::memcpy(drow + (size_t)u * 4, srow, 4);
            }
        };
        if (ft <= 1) frameRows(0, Ht);
        else beautycore::parallelRows(0, Ht, ft, frameRows);
    }
    g_ctx->Unmap(g_tPack, 0);
    g_ctx->CopyResource(g_tFrame, g_tPack);
    double t1 = nowMsQpc();

    // 盒式滤波单趟（dir 0=横向，1=纵向）
    auto runBox = [&](ID3D11ShaderResourceView* src, ID3D11UnorderedAccessView* dst,
                      int R, int dir) -> bool {
        unsigned int bp[4] = {(unsigned int)bw, (unsigned int)bh,
                              (unsigned int)R, (unsigned int)dir};
        D3D11_MAPPED_SUBRESOURCE mc{};
        if (FAILED(g_ctx->Map(g_cbBox, 0, D3D11_MAP_WRITE_DISCARD, 0, &mc))) return false;
        std::memcpy(mc.pData, bp, sizeof(bp));
        g_ctx->Unmap(g_cbBox, 0);
        ID3D11Buffer* cbs = g_cbBox;
        g_ctx->CSSetShader(g_csBox, nullptr, 0);
        g_ctx->CSSetConstantBuffers(0, 1, &cbs);
        g_ctx->CSSetShaderResources(0, 1, &src);
        g_ctx->CSSetUnorderedAccessViews(0, 1, &dst, nullptr);
        g_ctx->Dispatch((UINT)((bw + 15) / 16), (UINT)((bh + 15) / 16), 1);
        ID3D11ShaderResourceView* ns = nullptr;
        ID3D11UnorderedAccessView* nu = nullptr;
        ID3D11Buffer* nb = nullptr;
        g_ctx->CSSetShaderResources(0, 1, &ns);
        g_ctx->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
        g_ctx->CSSetConstantBuffers(0, 1, &nb);
        g_ctx->CSSetShader(nullptr, nullptr, 0);
        return true;
    };
    // wlong = V24(H24(mask))，wsmall = V3(H3(mask))
    // 只开红润时 CPU 不做低通/抖动/边缘门控（直接用 mask、edge=0），这里同样跳过。
    if (doDither) {
        if (!runBox(g_srvMask, g_uavT1, 24, 0)) return false;
        if (!runBox(g_srvT1,   g_uavT2, 24, 1)) return false;
        if (!runBox(g_srvMask, g_uavT1, 3,  0)) return false;
        if (!runBox(g_srvT1,   g_uavT3, 3,  1)) return false;
    }

    // 最终合成（输出写回 T1）
    float params[12] = {
        (float)bw, (float)bh, clarity, whiten,
        rosy, doClar ? 1.0f : 0.0f, doWhiten ? 1.0f : 0.0f, doRosy ? 1.0f : 0.0f,
        doDither ? 1.0f : 0.0f, (float)roi.x0, (float)roi.y0, 0.0f
    };
    {
        D3D11_MAPPED_SUBRESOURCE mc{};
        if (FAILED(g_ctx->Map(g_cbTone, 0, D3D11_MAP_WRITE_DISCARD, 0, &mc))) {
            std::snprintf(g_err, sizeof(g_err), "Map(tone cb) 失败");
            return false;
        }
        std::memcpy(mc.pData, params, sizeof(params));
        g_ctx->Unmap(g_cbTone, 0);
    }
    ID3D11ShaderResourceView* srvs[4] = {g_srvFrame, g_srvMask, g_srvT2, g_srvT3};
    ID3D11UnorderedAccessView* uav = g_uavT1;
    ID3D11Buffer* cbs[2] = {g_cbTone, g_cbLut};
    g_ctx->CSSetShader(g_csTone, nullptr, 0);
    g_ctx->CSSetConstantBuffers(0, 2, cbs);
    g_ctx->CSSetShaderResources(0, 4, srvs);
    g_ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    g_ctx->Dispatch((UINT)((bw + 7) / 8), (UINT)((bh + 7) / 8), 1);
    ID3D11ShaderResourceView* nullSrvs[4] = {nullptr, nullptr, nullptr, nullptr};
    ID3D11UnorderedAccessView* nullUav = nullptr;
    ID3D11Buffer* nullCbs[2] = {nullptr, nullptr};
    g_ctx->CSSetShaderResources(0, 4, nullSrvs);
    g_ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
    g_ctx->CSSetConstantBuffers(0, 2, nullCbs);
    g_ctx->CSSetShader(nullptr, nullptr, 0);

    g_ctx->CopyResource(g_tStage, g_tT1);
    double t2 = nowMsQpc();

    // 3) 下载写回 ROI 的 bw×bh 区域
    D3D11_MAPPED_SUBRESOURCE md{};
    if (FAILED(g_ctx->Map(g_tStage, 0, D3D11_MAP_READ, 0, &md))) {
        std::snprintf(g_err, sizeof(g_err), "Map(tone download) 失败");
        return false;
    }
    beautycore::parallelCopyRect(
        rgba + ((size_t)roi.y0 * w + roi.x0) * 4, (size_t)w * 4,
        (const unsigned char*)md.pData, md.RowPitch, (size_t)bw * 4, bh);
    g_ctx->Unmap(g_tStage, 0);
    double t3 = nowMsQpc();

    if (timing) {
        timing->uploadMs   = t1 - t0;
        timing->submitMs   = t2 - t1;
        timing->downloadMs = t3 - t2;
        timing->totalMs    = t3 - t0;
        timing->roiW = bw;
        timing->roiH = bh;
    }
    g_frames++;
    g_sumUpload   += (t1 - t0);
    g_sumSubmit   += (t2 - t1);
    g_sumDownload += (t3 - t2);
    return true;
}

