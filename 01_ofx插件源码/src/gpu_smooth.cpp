// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 DaVinci Beauty contributors
// gpu_smooth.cpp —— 磨皮生产路径的 D3D11 Compute 实现（P2）
//
// 设计动机、ROI 相位约束、外扩推导见 gpu_smooth.h 头注释。这里只记实现要点：
//
//   · 5 个 kernel：CSDown / CSBoxH / CSBoxV / CSAmp / CSCompose
//   · 平面统一 R32G32B32A32_FLOAT + float4，B1 的 RGB 塞在同一张纹理，
//     三通道共用一次 dispatch
//   · box 累加器与合成表达式全部 `precise` —— 这是「逐字节一致」的唯一保障
//
// ## precise 为什么必须加
//
// CPU 侧 MSVC /fp:precise 默认**不**做 FMA 融合：`c + (even - c) * skin` 是
// 先减、再乘、再加，三步各自舍入。fxc 默认会把同一表达式收缩成 mad
// （中间结果不落盘、不做中间舍入），最后一位起就差 1 ULP，经 +0.5 取整后
// 可能翻成相邻灰阶。`precise` 明确禁止这类重写。
//
// ## 不支持的参数组合一律回落 CPU
//
// gwp != 2（要用 powf，GPU 与 CPU 的 pow 末位不同）、halfRes == 0（生产不走）、
// 画幅过小 —— 这些情况直接返回 false，由调用方走 CPU。宁可慢，不要静默错。

#include "gpu_smooth.h"
#include "beauty_pool.h"
#include "beauty_log.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace {

// 1.3.2 诊断（BEAUTY_GPU_PROFILE=1）：用 D3D11_QUERY_EVENT 把「GPU 执行完」和
// 「拷贝+回读」分开。提交侧已经量过是 0.50 ms，剩下 5.66 ms 到底花在执行还是
// 拷贝上，决定下一步是合并 pass 还是砍拷贝量 —— 两者改法完全不同。
static const bool   g_gpuProf = (getenv("BEAUTY_GPU_PROFILE") != nullptr);
// 1.3.3：H+V 合并成一趟（6 次 dispatch → 3 次）。默认关，A/B 用 BEAUTY_GPU_BOX2D=1。
static const bool   g_box2D = (getenv("BEAUTY_GPU_BOX2D") != nullptr);
static ID3D11Query* g_evt = nullptr;
static double       g_evtT0 = 0.0;

// ---------------------------------------------------------------------------
// HLSL
// ---------------------------------------------------------------------------
//
// 纹理寄存器布局（所有 kernel 共用一套）：
//   t0 uint4   src（RGBA8 上传矩形）
//   t1 uint    mask（R8_UINT，0=不磨皮 / 255=全量）
//   t2 uint    protect（R8_UINT，保护强度 0~255）
//   t3 float4  平面 A：box 的输入 / amp 的 C / compose 的 B1
//   t4 float4  平面 B：amp 的 B2 / compose 的 B2
//   t5 float4  平面 S：compose 的 amp
//   u0 float4  平面输出
//   u1 uint4   dst
// 1.0.7.0 之前 t1/t2 是同一张 uint4 的 r/g 两个通道，拆开是为了让上传退化成
// 整行 memcpy（见 gpuSmoothRgbBand 上传段的注释）。
const char* kHlsl = R"HLSL(
cbuffer P : register(b0)
{
    float g_inv, g_sxw, g_syw;
    float g_invT, g_I, g_e, g_eyeK, g_gain;
    int   g_imgRW, g_imgRH;
    int   g_pw, g_ph;
    int   g_planeW, g_planeH;
    int   g_planeX0, g_planeY0;
    int   g_r;
    int   g_gwpSq, g_halfRes;
    int   g_imgX0, g_imgY0;
};

Texture2D<uint4>    g_srcTex   : register(t0);
// 1.0.7.0：掩码与五官保护拆成两张 R8_UINT。
// 此前是一张 R8G8B8A8_UINT，只为塞两个字节，上传却要写 4 字节/像素、
// 而且是逐字节 store —— 台架实测 4K 15.6MB 花 2.73ms，比同样体积的
// 整行 memcpy 慢 2.4 倍。拆成单通道后上传退化成纯 memcpy，体积还只剩 1/4。
Texture2D<uint>     g_maskTex  : register(t1);
Texture2D<uint>     g_protTex  : register(t2);
Texture2D<float4>   g_pA       : register(t3);
Texture2D<float4>   g_pB       : register(t4);
Texture2D<float4>   g_pS       : register(t5);
RWTexture2D<float4> g_planeOut : register(u0);
RWTexture2D<uint4>  g_dstTex   : register(u1);

// ---------------------------------------------------------------- 下采样
// RGBA8 上传矩形 → 半分辨率 float 平面，取值 0..255（不是 0..1）。
// 与 CPU 同口径：四个整数先求和再乘 0.25；整数和 ≤1020，float 精确无舍入。
[numthreads(8, 8, 1)]
void CSDown(uint3 id : SV_DispatchThreadID)
{
    if ((int)id.x >= g_pw || (int)id.y >= g_ph) return;

    int i0x = (int)id.x * 2;
    int i0y = (int)id.y * 2;
    int i1x = min(i0x + 1, g_imgRW - 1);
    int i1y = min(i0y + 1, g_imgRH - 1);

    uint4 a = g_srcTex.Load(int3(i0x, i0y, 0));
    uint4 b = g_srcTex.Load(int3(i1x, i0y, 0));
    uint4 c = g_srcTex.Load(int3(i0x, i1y, 0));
    uint4 d = g_srcTex.Load(int3(i1x, i1y, 0));

    float4 o;
    o.x = (float)(a.x + b.x + c.x + d.x) * 0.25f;
    o.y = (float)(a.y + b.y + c.y + d.y) * 0.25f;
    o.z = (float)(a.z + b.z + c.z + d.z) * 0.25f;
    o.w = 1.0f;
    g_planeOut[id.xy] = o;
}

// ---------------------------------------------------------------- 水平盒式
// 一个线程负责 32 个连续像素。CPU 每 32 像素重算一次窗口和，块内状态不跨块，
// 所以一个 32 像素块可以交给一个线程独立算完，累加顺序与 CPU 完全相同。
[numthreads(1, 8, 1)]
void CSBoxH(uint3 id : SV_DispatchThreadID)
{
    int y  = (int)id.y;
    int xs = (int)id.x * 32;
    if (y >= g_ph || xs >= g_pw) return;

    int xe = min(xs + 31, g_pw - 1);
    precise float sr = 0.0f, sg = 0.0f, sb = 0.0f, sa = 0.0f;

    for (int x = xs; x <= xe; ++x)
    {
        if ((x & 31) == 0)
        {
            sr = 0.0f; sg = 0.0f; sb = 0.0f; sa = 0.0f;
            for (int k = -g_r; k <= g_r; ++k)
            {
                int xx = clamp(x + k, 0, g_pw - 1);
                float4 v = g_pA.Load(int3(xx, y, 0));
                sr = sr + v.x;  sg = sg + v.y;
                sb = sb + v.z;  sa = sa + v.w;
            }
        }
        float4 o;
        o.x = sr * g_inv; o.y = sg * g_inv;
        o.z = sb * g_inv; o.w = sa * g_inv;
        g_planeOut[int2(x, y)] = o;

        int xa = clamp(x + g_r + 1, 0, g_pw - 1);
        int xr = clamp(x - g_r,     0, g_pw - 1);
        float4 va = g_pA.Load(int3(xa, y, 0));
        float4 vr = g_pA.Load(int3(xr, y, 0));
        sr = sr + (va.x - vr.x);
        sg = sg + (va.y - vr.y);
        sb = sb + (va.z - vr.z);
        sa = sa + (va.w - vr.w);
    }
}

// ---------------------------------------------------------------- 垂直盒式
// 一个线程负责一列的 32 个连续行；flush 在 (y & 31) == 0，与 CPU 的 y % 32 一致。
[numthreads(8, 8, 1)]
void CSBoxV(uint3 id : SV_DispatchThreadID)
{
    int x  = (int)id.x;
    int ys = (int)id.y * 32;
    if (x >= g_pw || ys >= g_ph) return;

    int ye = min(ys + 31, g_ph - 1);
    precise float sr = 0.0f, sg = 0.0f, sb = 0.0f, sa = 0.0f;

    for (int y = ys; y <= ye; ++y)
    {
        if ((y & 31) == 0)
        {
            sr = 0.0f; sg = 0.0f; sb = 0.0f; sa = 0.0f;
            for (int k = -g_r; k <= g_r; ++k)
            {
                int yy = clamp(y + k, 0, g_ph - 1);
                float4 v = g_pA.Load(int3(x, yy, 0));
                sr = sr + v.x;  sg = sg + v.y;
                sb = sb + v.z;  sa = sa + v.w;
            }
        }
        float4 o;
        o.x = sr * g_inv; o.y = sg * g_inv;
        o.z = sb * g_inv; o.w = sa * g_inv;
        g_planeOut[int2(x, y)] = o;

        int ya = clamp(y + g_r + 1, 0, g_ph - 1);
        int yr = clamp(y - g_r,     0, g_ph - 1);
        float4 va = g_pA.Load(int3(x, ya, 0));
        float4 vr = g_pA.Load(int3(x, yr, 0));
        sr = sr + (va.x - vr.x);
        sg = sg + (va.y - vr.y);
        sb = sb + (va.z - vr.z);
        sa = sa + (va.w - vr.w);
    }
}

// ---------------------------------------------------------------- H+V 合并
// 1.3.3：一个 group 吃 32x32 的输出块，先算 (32+2r) 行的水平盒式存 groupshared，
// 再对每列做垂直窗口和。flush 语义与 CSBoxH/CSBoxV 完全一致（每 32 像素/行重算），
// 所以结果与两次 dispatch 逐值相同，只差浮点累加顺序。
#define BOX2D_T 32
groupshared float4 gsBox2D[(BOX2D_T + 12) * BOX2D_T];   // r<=6 → 44 行

[numthreads(32, 8, 1)]
void CSBox2D(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID)
{
    const int R = g_r;
    const int x0 = (int)gid.x * BOX2D_T;
    const int y0 = (int)gid.y * BOX2D_T;
    const int rows = BOX2D_T + 2 * R;

    // 阶段 A：rows 行 × 32 列的水平盒式
    for (int ry = (int)tid.y; ry < rows; ry += 8)
    {
        const int yy = clamp(y0 - R + ry, 0, g_ph - 1);
        precise float4 s = 0.0f;
        for (int k = -R; k <= R; ++k)
        {
            const int xx = clamp(x0 + k, 0, g_pw - 1);
            s += g_pA.Load(int3(xx, yy, 0));
        }
        gsBox2D[ry * BOX2D_T + 0] = s * g_inv;
        for (int i = 1; i < BOX2D_T; ++i)
        {
            const int xa = clamp(x0 + i + R, 0, g_pw - 1);
            const int xr = clamp(x0 + i - 1 - R, 0, g_pw - 1);
            s += g_pA.Load(int3(xa, yy, 0));
            s -= g_pA.Load(int3(xr, yy, 0));
            gsBox2D[ry * BOX2D_T + i] = s * g_inv;
        }
    }
    GroupMemoryBarrierWithGroupSync();

    // 阶段 B：**一列一个线程，用滑动窗**（不是每输出点重算 2R+1 次）。
    // 第一版按「每线程 4 行、每行重算 13 个 tap」写，结果比两次 dispatch 还慢
    // （执行 4.46 → 5.97 ms）—— 说明瓶颈是 tap 数不是 dispatch 数。
    // 改成滑动窗后每输出点只多 2 次 shared 读。
    if (tid.y != 0) return;
    const int c = (int)tid.x;
    if (x0 + c >= g_pw) return;
    precise float4 s = 0.0f;
    for (int k = 0; k <= 2 * R; ++k) s += gsBox2D[k * BOX2D_T + c];
    for (int j = 0; j < BOX2D_T; ++j)
    {
        const int y = y0 + j;
        if (y < g_ph) g_planeOut[int2(x0 + c, y)] = s * g_inv;
        const int add = j + 2 * R + 1;
        if (add < BOX2D_T + 2 * R)
        {
            s += gsBox2D[add * BOX2D_T + c];
            s -= gsBox2D[j * BOX2D_T + c];
        }
    }
}

// ---------------------------------------------------------------- 振幅代理
// amp = |C.g − B2.g|，只测绿通道。存 .r，其余通道置 0（避免盒式把 NaN 放大）。
[numthreads(8, 8, 1)]
void CSAmp(uint3 id : SV_DispatchThreadID)
{
    if ((int)id.x >= g_pw || (int)id.y >= g_ph) return;
    float cg = g_pA.Load(int3((int)id.x, (int)id.y, 0)).y;   // t3 = C
    float bg = g_pB.Load(int3((int)id.x, (int)id.y, 0)).y;   // t4 = B2
    precise float d = cg - bg;
    float a = (d < 0.0f) ? -d : d;
    g_planeOut[id.xy] = float4(a, 0.0f, 0.0f, 0.0f);
}

// ---------------------------------------------------------------- 合成
// 双线性必须逐位复刻 planeBilinear：硬件采样器会差在插值精度上，不能用。
precise float bilinear(Texture2D<float4> t, precise float gx, precise float gy, int comp)
{
    precise float fx = gx - 0.5f;
    precise float fy = gy - 0.5f;
    int x0 = (int)floor(fx);
    int y0 = (int)floor(fy);
    precise float tx = fx - (float)x0;
    precise float ty = fy - (float)y0;
    int x1 = x0 + 1;
    int y1 = y0 + 1;

    x0 = clamp(x0, 0, g_planeW - 1);
    x1 = clamp(x1, 0, g_planeW - 1);
    y0 = clamp(y0, 0, g_planeH - 1);
    y1 = clamp(y1, 0, g_planeH - 1);

    // 全帧平面坐标 → ROI 局部。外扩保证合法输出像素的采样点不越界；
    // 越界只会落在不参与输出的外圈，clamp 一下不出错即可。
    x0 = clamp(x0 - g_planeX0, 0, g_pw - 1);
    x1 = clamp(x1 - g_planeX0, 0, g_pw - 1);
    y0 = clamp(y0 - g_planeY0, 0, g_ph - 1);
    y1 = clamp(y1 - g_planeY0, 0, g_ph - 1);

    precise float a = t.Load(int3(x0, y0, 0))[comp];
    precise float b = t.Load(int3(x1, y0, 0))[comp];
    precise float c = t.Load(int3(x0, y1, 0))[comp];
    precise float d = t.Load(int3(x1, y1, 0))[comp];

    precise float ab = a + (b - a) * tx;
    precise float cd = c + (d - c) * tx;
    return ab + (cd - ab) * ty;
}

[numthreads(8, 8, 1)]
void CSCompose(uint3 id : SV_DispatchThreadID)
{
    if ((int)id.x >= g_imgRW || (int)id.y >= g_imgRH) return;

    uint4 s  = g_srcTex.Load(int3((int)id.x, (int)id.y, 0));
    int m = (int)g_maskTex.Load(int3((int)id.x, (int)id.y, 0));
    if (m == 0)
    {
        g_dstTex[id.xy] = s;
        return;
    }

    int x = g_imgX0 + (int)id.x;
    int y = g_imgY0 + (int)id.y;

    precise float skin = (float)m * (1.0f / 255.0f);
    precise float eye = (float)g_protTex.Load(int3((int)id.x, (int)id.y, 0))
                        * (1.0f / 255.0f) * g_eyeK;
    precise float keepEye = 1.0f - eye;
    precise float se = skin * g_e;

    precise float vx = ((float)x + 0.5f) * g_sxw;
    precise float vy = ((float)y + 0.5f) * g_syw;

    precise float araw = bilinear(g_pS, vx, vy, 0) * g_invT;
    precise float ap = araw * araw;            // gwp == 2 时才走到这里，见调用方门禁
    // 1.0.4.0：修掉 churn 台架抓到的极罕见 1 灰阶残留（1.0.2.0 就有）。
    //
    // 【可验证事实】差异像素的 CPU 复算值恰好是 156.500000000，正压在
    // +0.5 取整边界；逐项 ±2 ULP 敏感度扫描里只有 gw 的 +1 ULP 会翻成 156，
    // ampB / ap / v1 / v2 / skin / se / keepEye 全都不翻。把 bucket64 改回
    // 精确尺寸，差异帧/像素/数值完全不变 → 与 1.0.3.0 的桶化无关。
    // fxc 反汇编确认这里生成的是 div [precise]（不是 rcp），所以早期
    // 「SM5 用 rcp 近似倒数」的猜测是错的。
    // 【推测，未直接证实】驱动把 div 展开成硬件倒数序列，极少数分母上
    // 与 x86 divss 的正确舍入差 1 ULP；没有做 GPU 中间量回读，只能靠
    // 「精化后差异归零」这个结果反推。
    //
    // 修法：用融合乘加算残差 e = 1 - den*y（避开 2-den*y 的灾难性抵消），
    // 两次 Newton 精化把相对误差压到 float 舍入之下；不动 CPU 基线。
    // 反汇编可见 div → mad/mul/add ×2，全程 [precise]。
    // 注意：早期试过一次 y←y·(2−den·y) 的 Newton，**无效**；残差写成
    // 2−den·y 会有抵消，必须写成 mad(-den, y, 1) 且做两次才够。
    precise float den = 1.0f + ap;
    precise float invD = 1.0f / den;
    float e = mad(-den, invD, 1.0f);
    invD = invD + invD * e;
    e = mad(-den, invD, 1.0f);
    invD = invD + invD * e;
    precise float gw = invD;

    precise float v1x = bilinear(g_pA, vx, vy, 0);
    precise float v1y = bilinear(g_pA, vx, vy, 1);
    precise float v1z = bilinear(g_pA, vx, vy, 2);
    precise float v2x = bilinear(g_pB, vx, vy, 0);
    precise float v2y = bilinear(g_pB, vx, vy, 1);
    precise float v2z = bilinear(g_pB, vx, vy, 2);

    uint4 o;
    o.w = s.w;

    {
        precise float c = (float)s.x;
        precise float even = c - v1x + v2x;
        even = c + (even - c) * skin;
        even = even + (v2x - even) * se;
        even = c + (even - c) * gw;
        precise float res = c + (even - c) * g_I;
        precise float outv = c + (res - c) * keepEye;
        outv = clamp(outv, 0.0f, 255.0f);
        precise float d = (float)((uint)(outv + 0.5f));
        precise float v = c + (d - c) * g_gain;
        v = clamp(v, 0.0f, 255.0f);
        o.x = (uint)(v + 0.5f);
    }
    {
        precise float c = (float)s.y;
        precise float even = c - v1y + v2y;
        even = c + (even - c) * skin;
        even = even + (v2y - even) * se;
        even = c + (even - c) * gw;
        precise float res = c + (even - c) * g_I;
        precise float outv = c + (res - c) * keepEye;
        outv = clamp(outv, 0.0f, 255.0f);
        precise float d = (float)((uint)(outv + 0.5f));
        precise float v = c + (d - c) * g_gain;
        v = clamp(v, 0.0f, 255.0f);
        o.y = (uint)(v + 0.5f);
    }
    {
        precise float c = (float)s.z;
        precise float even = c - v1z + v2z;
        even = c + (even - c) * skin;
        even = even + (v2z - even) * se;
        even = c + (even - c) * gw;
        precise float res = c + (even - c) * g_I;
        precise float outv = c + (res - c) * keepEye;
        outv = clamp(outv, 0.0f, 255.0f);
        precise float d = (float)((uint)(outv + 0.5f));
        precise float v = c + (d - c) * g_gain;
        v = clamp(v, 0.0f, 255.0f);
        o.z = (uint)(v + 0.5f);
    }

    g_dstTex[id.xy] = o;
}
)HLSL";

// ---------------------------------------------------------------------------
// 状态
// ---------------------------------------------------------------------------

enum { K_DOWN = 0, K_BOXH, K_BOXV, K_AMP, K_COMPOSE, K_BOX2D, K_COUNT };
static const char* kEntry[K_COUNT] = { "CSDown", "CSBoxH", "CSBoxV", "CSAmp", "CSCompose", "CSBox2D" };

enum { PL_C = 0, PL_B1, PL_B2, PL_AMP, PL_TMP, PL_COUNT };

struct Cb {
    float inv, sxw, syw;
    float invT, I, e, eyeK, gain;
    int   imgRW, imgRH;
    int   pw, ph;
    int   planeW, planeH;
    int   planeX0, planeY0;
    int   r;
    int   gwpSq, halfRes;
    int   imgX0, imgY0;
    float pad0, pad1, pad2;   // 尾部填充到 16 字节对齐（D3D11 常量缓冲要求）
};
static_assert(sizeof(Cb) == 96, "Cb 必须 16 字节对齐且字段偏移与 HLSL 一致");

std::mutex g_mtx;
bool  g_tried = false;
bool  g_ready = false;
// 初始化结果只播报一次。1.0.9.0 把这条日志写在 gpuSmoothInit() 里，而生产路径从不调用
// 它（走 gpuSmoothRgbBand 内的懒加载），整个函数连字符串一起被链接器当死代码丢掉，
// 日志里永远看不到适配器型号——1.0.10.0 把播报移到懒加载处，两处共用本标志避免重复。
bool  g_initLogged = false;
char  g_err[512] = {0};
// 最近一次 setErr 记下的 HRESULT。存在的唯一理由：ensureResources 的成败只在
// 函数内部知道，而「要不要拆设备重来」的判定在调用方（见 gpuSmoothRgbBand 里
// 那次 ensureResources 调用），中间又没有别的返回通道。
HRESULT g_lastErrHr = S_OK;

ID3D11Device*        g_dev = nullptr;
ID3D11DeviceContext* g_ctx = nullptr;
ID3D11ComputeShader* g_cs[K_COUNT] = {nullptr};
ID3D11Buffer*        g_cb = nullptr;

// 源图（RGBA8）与掩码/保护（各一张 R8）。每类三件套都按「DYNAMIC 上传 +
// DEFAULT 供 CS 读 + SRV」配：DYNAMIC 不能直接当 SRV（见上方的性能注释）。
//
// **1.0.11.0 起四张 DYNAMIC/STAGING 各做两份，轮流使用**（2c 延迟取回）：
//   · pack* 双份 —— 否则本帧 Map(WRITE_DISCARD) 要等 GPU 用完上一帧那张拷贝源；
//   · stage 双份 —— 否则没法一边取上一帧结果、一边提交本帧拷贝。
// 而 tex*/plane/texDst 仍单份：它们全程在 GPU 上串行，CPU 从不等它们，
// 做成双份只是白占显存与带宽。
ID3D11Texture2D*          g_packSrc[2]  = {nullptr, nullptr};
ID3D11Texture2D*          g_texSrc   = nullptr;
ID3D11ShaderResourceView* g_srvSrc   = nullptr;

ID3D11Texture2D*          g_packMask[2] = {nullptr, nullptr};
ID3D11Texture2D*          g_texMask  = nullptr;
ID3D11ShaderResourceView* g_srvMask  = nullptr;

ID3D11Texture2D*          g_packProt[2] = {nullptr, nullptr};
ID3D11Texture2D*          g_texProt  = nullptr;
ID3D11ShaderResourceView* g_srvProt  = nullptr;

ID3D11Texture2D*           g_plane[PL_COUNT]    = {nullptr};
ID3D11ShaderResourceView*  g_planeSrv[PL_COUNT] = {nullptr};
ID3D11UnorderedAccessView* g_planeUav[PL_COUNT] = {nullptr};

ID3D11Texture2D*           g_texDst = nullptr;
ID3D11UnorderedAccessView* g_uavDst = nullptr;
ID3D11Texture2D*           g_stage[2] = {nullptr, nullptr};

// ---- 延迟取回（2c）的状态机 ----
//
// 为什么需要它：实测 36 个样本里 18% 的帧超预算，超出的 6~14ms 全部落在两个
// GPU 同步点（写侧 Map 0.02→3.60、读侧等GPU 1.23→3.48），而 CPU 侧三项
// （拷/补齐/算）在掉帧时纹丝不动。也就是说卡的不是算力，是「算完之前不许取」。
// 延迟取回把这条依赖放宽到一帧：第 N 帧只提交，第 N+1 帧回来取 N 的结果，
// 中间隔着一个完整帧间隔（41ms），等 GPU 自然归零。
//
// 代价是**画面晚一帧**：dst 的 ROI 内是上一帧的成品，ROI 外仍是本帧的 src。
//
// ★★ 1.1.0.0 的翻车（必读，别再犯）★★
// 1.1.0.0 只要求「参数一致」就放行，**没要求 ROI 内的画面本身没变**。真机上于是出现：
// 矩形内贴的是上一帧那一大块内容，人物一动就跟当前帧对不上，表现为「以脸为中心的长方形
// 透明遮罩、闪烁、像放大」。ROI 实测 1418×952（1920×1080 画面的 74%×88%），错位一眼可见。
// 更糟的是台架当时没拦住：pipelineCase 的期望值是「本帧 src + 上一帧矩形填上一帧 CPU 结果」，
// 等于把错误行为定义成了正确输出 —— 7 行全 0 差异、逐字节 18/18 全是真数字，验的却是错的设计。
// 教训：判据必须以「本帧的正确输出」为准，不能以「实现怎么拼」为准。
//
// 正确的充分条件（磨皮是确定性的）：**矩形内的 src 与 mask 与上一帧完全相同**，
// 且参数相同 → 上一帧那份结果就恒等于本帧应有的结果，贴回去零误差。
// 所以判据落在「输入是否相同」，而不是「输出看起来像不像」。
//
// 五个必须同时满足的前提，缺一个就退回同步路径：
//   ① 同一实例（owner）—— 多实例交替渲染时状态是共用的，串了就写错帧；
//   ② 帧号连续（serial 相差 1）—— 跳帧/重渲染说明不是流式播放；
//   ③ 两次调用间隔 ≤ kPipeGapMs —— 拖动播放头、静止单帧渲染都会超过这个间隔；
//   ④ 参数一致 —— 否则上一帧那份是用**旧参数**算的，等于把滑块拖动退后一格。
//      这条是 mock_host「亮度不变」用例逼出来的：它先渲染 blur=0、再改 blur=100
//      渲染一次，两者间隔极短且帧号连续，前三条全过，于是第二次拿到的是
//      blur=0 的结果，判据直接掉到阈值外。
//   ⑤ ROI 矩形完全一致 + 矩形内画面判定为静止（1.1.1.0 加）—— 见上。
//      矩形必须先一致：采样点是按矩形相对网格取的，矩形一换，点就对不上号。
// 五条任一不满足就当场同步算完，宁可慢一帧，也不把上一帧的画面写进这一帧。
struct PendingResult {
    bool      valid  = false;
    int       slot   = 0;
    int       ox0 = 0, oy0 = 0, ox1 = 0, oy1 = 0;   // 输出矩形（属于上一帧的 ROI）
    long long serial = -1;
    const void* owner = nullptr;
    // 参数指纹（1.1.0.0）：浮点直接按位比 —— 同一组参数两次调用得到的是同样的位，
    // 用 == 已经足够，且不会因为 eps 选大选小放走真正的变化。
    // 只放**用户可调的标量**，不放 bbox：真人脸框每帧都会动，放进去流水线就永不触发。
    float     T = 0, I = 0, e = 0, protectK = 0, gwp = 0, f1 = 0, f2 = 0, fa = 0;
    float     gain = 1.0f;
    int       passes = 0;
    bool      halfRes = false;
};
PendingResult g_pend;
int       g_slot = 0;          // 本帧使用哪一组 DYNAMIC/STAGING
const double kPipeGapMs = 150.0;   // 两次调用间隔超过它就当成「非流式」
double    g_lastEndMs = 0.0;   // 上一次 gpuSmoothRgbBand 返回的时刻

// ---- 矩形内「画面静止」判据（1.1.1.0）----
//
// 存储：上一帧 ROI 内按网格采到的 R,G,B,mask 四个字节/点。用独立 buffer 而不是
// 塞进 PendingResult，是因为 PendingResult 会被整结构体赋值（g_pend = PendingResult{}）
// 几十次，里面挂个 vector 会反复申请释放几十 KB。
std::vector<unsigned char> g_pendSig;
int  g_pendSigStep = 0;        // 采样步长（像素）；0 表示没有可用签名
std::vector<unsigned char> g_curSig;   // 本帧临时采样（帧头采、帧尾换给 g_pendSig）
// 采样点上限：超过就自动把步长翻倍。4K 全屏矩形 + 步长 8 会有 12.9 万点（518KB），
// 稀有但真会出现（人脸框异常大时），必须封顶。
const int kSigMaxPoints = 40000;
// 判据阈值。用「平均差 + 超阈值点占比」而不是「最大差」：视频压缩噪声会让
// 完全静止的相邻帧同位置像素差 1~3，用最大值判定会被噪声直接击穿、永不触发。
const float kSigAvgLimit  = 1.5f;      // 四点最大差 的平均，超过就算动了
const float kSigBadDelta  = 8.0f;      // 单点差异超过它算一个「坏点」
const float kSigBadRatio  = 0.005f;    // 坏点占比上限（0.5%）

// 流水线被阻断的原因（1.1.1.0）。只进日志，不参与判定逻辑。
enum PipeBlock {
    PB_NONE = 0,    // 走成了
    PB_NO_PREV,     // 没有待取回结果（首帧 / 刚落回同步）
    PB_SERIAL,      // 帧号不连续、间隔超时、或换了实例
    PB_PARAMS,      // 参数变了
    PB_RECT,        // ROI 矩形变了
    PB_MOTION,      // 矩形内画面在动
};
int g_pipeBlock = PB_NONE;

// 真实尺寸（本帧逻辑边界）与分配尺寸（纹理实际大小）必须分开存：
// 桶化之后纹理比真实矩形大一圈，shader 的 clamp / dispatch 用的是真实值，
// 而 CreateTexture2D / CopyResource / RowPitch 用的是分配值。混用会静默算错。
int g_imgRW = 0, g_imgRH = 0, g_pw = 0, g_ph = 0;
int g_allocImgW = 0, g_allocImgH = 0, g_allocPw = 0, g_allocPh = 0;

long long g_frames = 0;
double g_sumTotal = 0.0, g_sumPlane = 0.0;
long long g_rebuilds = 0;        // 纹理组重建次数（诊断 churn，台架断言用）
long long g_deviceCreates = 0;   // 设备创建次数（应为 1；多于此值说明生命周期有 bug）

#ifdef BEAUTY_TEST_HOOKS
// growP 消融用。生产构建里这个符号不存在（见 gpu_smooth.h 的说明）：
// 它直接决定搬运矩形，设小了输出会在 ROI 边缘少算，属于不能常开的口子。
int g_growPForTest = -1;
#endif

// 适配器身份（1.0.9.0 加）。为什么值得单独存一份并打进日志：
// 本模块选卡只排除 DXGI_ADAPTER_FLAG_SOFTWARE（WARP 软件渲染），**不按厂商过滤**，
// 所以 AMD / Intel 核显同样会走 GPU 路径。而这两家的浮点末位与 Map 读回性能都没有实测过。
// 一旦用户报「GPU 磨皮画面不对」或「比 CPU 还慢」，日志里有型号与厂商，
// 才能一眼分清是硬件差异还是插件缺陷 —— 否则只能远程猜。
char g_adapterInfo[256] = {0};

double nowMsQpc() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER v; QueryPerformanceFrequency(&v); return v; }();
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

void setErr(const char* what, HRESULT hr) {
    std::snprintf(g_err, sizeof(g_err), "%s (hr=0x%08lX)", what, (unsigned long)hr);
    g_lastErrHr = hr;
}

// 只释放「按尺寸分配」的资源（纹理 / SRV / UAV / staging）。
// 故意不碰 shader 与常量缓冲：它们是设备级的，一次编译终身受用。
// 早期版本把 g_cb 也在这里释放，导致首次分配纹理后再 UpdateSubresource 空指针崩溃 ——
// 分配纹理 happens 在首次调用时，而 shader 在 createDevice 时已建好。
void releaseTextures() {
    auto rel = [](auto*& p) { if (p) { p->Release(); p = nullptr; } };
    for (int i = 0; i < PL_COUNT; ++i) { rel(g_plane[i]); rel(g_planeSrv[i]); rel(g_planeUav[i]); }
    rel(g_texSrc); rel(g_srvSrc);
    rel(g_texMask); rel(g_srvMask);
    rel(g_texProt); rel(g_srvProt);
    rel(g_texDst);  rel(g_uavDst);
    for (int i = 0; i < 2; ++i) {
        rel(g_packSrc[i]); rel(g_packMask[i]); rel(g_packProt[i]); rel(g_stage[i]);
    }
    // 纹理没了，上一帧那份待取回的结果也就没了 —— 不清会把野指针当索引用
    g_pend = PendingResult{};
    g_slot = 0;
    // 签名与 g_pend 同生共死：尺寸/矩形一变，上一帧的采样点就对不上号了，
    // 留着只会让 compareSig 拿错位的点去比（这正是 1.1.0.0 真机闪烁的同类错误）。
    g_pendSigStep = 0;
    g_pendSig.clear();
    g_imgRW = g_imgRH = g_pw = g_ph = 0;
    g_allocImgW = g_allocImgH = g_allocPw = g_allocPh = 0;
}

// 设备级资源（shader / 常量缓冲）：只在设备销毁时释放
void releaseDeviceObjects() {
    auto rel = [](auto*& p) { if (p) { p->Release(); p = nullptr; } };
    rel(g_cb);
    for (auto& p : g_cs) rel(p);
}

bool compileOne(const char* entry, ID3D11ComputeShader** out) {
    UINT flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
    if (const char* od = getenv("BEAUTY_SMOOTH_OD")) { if (od[0] && od[0] != '0') flags = D3DCOMPILE_SKIP_OPTIMIZATION; }
    ID3DBlob* code = nullptr;
    ID3DBlob* err  = nullptr;
    HRESULT hr = D3DCompile(kHlsl, std::strlen(kHlsl), "gpu_smooth", nullptr, nullptr,
                            entry, "cs_5_0", flags, 0, &code, &err);
    if (FAILED(hr)) {
        std::snprintf(g_err, sizeof(g_err), "编译 %s 失败: %.300s", entry,
                      err ? (const char*)err->GetBufferPointer() : "(no message)");
        if (err) err->Release();
        return false;
    }
    if (err) err->Release();
    hr = g_dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(),
                                    nullptr, out);
    code->Release();
    if (FAILED(hr)) { setErr("CreateComputeShader", hr); return false; }
    return true;
}

IDXGIAdapter1* pickAdapter() {
    IDXGIFactory1* f = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&f))) return nullptr;
    IDXGIAdapter1* best = nullptr;
    SIZE_T bestScore = 0;
    for (UINT i = 0; ; ++i) {
        IDXGIAdapter1* a = nullptr;
        if (f->EnumAdapters1(i, &a) != S_OK) break;
        DXGI_ADAPTER_DESC1 d{};
        const bool ok = SUCCEEDED(a->GetDesc1(&d)) &&
                        (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0;
        const SIZE_T score = d.DedicatedVideoMemory;
        if (ok && (!best || score > bestScore)) {
            if (best) best->Release();
            best = a;
            bestScore = score;
            continue;
        }
        a->Release();
    }
    f->Release();
    return best;
}

// 整套拆掉（纹理 + 设备级对象 + 设备本身）。设备丢失后的自愈、以及 shutdown 都走这里。
// 为什么必须成组拆：纹理属于某个具体设备，只换 g_dev 不拆纹理的话，
// 新设备 Map 旧纹理会返回 DXGI_ERROR_DEVICE_REMOVED（0x887A0005）——
// 报错是「设备已移除」，实际是「资源不属于这个设备」，极其容易误判成驱动崩了。
void teardownDevice() {
    releaseTextures();
    releaseDeviceObjects();
    if (g_ctx) { g_ctx->ClearState(); g_ctx->Flush(); g_ctx->Release(); g_ctx = nullptr; }
    if (g_dev) { g_dev->Release(); g_dev = nullptr; }
    g_ready = false;
    g_tried = false;
    // 设备重建后重新播报一次适配器（1.0.10.0）：驱动重置往往伴随换卡或换驱动版本，
    // 日志里留两行比只留首行更有诊断价值。
    g_initLogged = false;
}

// 「设备级失败」的统一判据。只认这两个：其它 hr（尺寸、用法、显存不足里的
// 单次分配失败）拆设备重来没有意义，反而把已经建好的资源全扔了。
bool isDeviceLost(HRESULT hr) {
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET;
}

bool createDevice() {
    // 已经建过就先拆干净：直接覆盖 g_dev 会泄漏旧设备，且旧设备建的纹理还在，
    // 新上下文一碰就返回 DEVICE_REMOVED。这条在 mock_host 的多实例序列里必现。
    if (g_dev) teardownDevice();

    IDXGIAdapter1* ad = pickAdapter();
    if (!ad) { std::snprintf(g_err, sizeof(g_err), "找不到硬件适配器"); return false; }

    // 在 Release 之前把身份记下来 —— 这里是全流程唯一还持有 ad 的地方。
    DXGI_ADAPTER_DESC1 adDesc{};
    if (SUCCEEDED(ad->GetDesc1(&adDesc))) {
        char nameUtf8[192] = {0};
        WideCharToMultiByte(CP_UTF8, 0, adDesc.Description, -1,
                            nameUtf8, (int)sizeof(nameUtf8) - 1, nullptr, nullptr);
        std::snprintf(g_adapterInfo, sizeof(g_adapterInfo),
                      "%s [厂商 0x%04X，显存 %.1f GB]",
                      nameUtf8[0] ? nameUtf8 : "型号未知", adDesc.VendorId,
                      (double)adDesc.DedicatedVideoMemory / 1073741824.0);
    } else {
        std::snprintf(g_adapterInfo, sizeof(g_adapterInfo), "型号未知");
    }

    // Flags 必须是 0。
    // 1.0.2.0 曾传 D3D11_CREATE_DEVICE_DISABLE_GPU_TIMEOUT：它**关掉 TDR**，
    // GPU 一旦卡住不会被超时重置，而 Resolve 与本插件共用同一块 GPU，
    // 卡住的后果是宿主一起被拖死。06:15 的闪退没有 dump，这条只是疑似诱因，
    // 但「插件不该改变宿主的 GPU 超时策略」本身是无争议的，所以直接去掉。
    // 同时删掉「失败后去掉该 flag 重试」的兜底：首选已经不带 flag，兜底没有意义。
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(ad, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                   0, nullptr, 0, D3D11_SDK_VERSION,
                                   &g_dev, &fl, &g_ctx);
    ad->Release();
    if (FAILED(hr)) { setErr("D3D11CreateDevice", hr); return false; }

    // 特性等级必须显式挡（1.0.9.0 加）。pFeatureLevels 传 nullptr 时，D3D11 的默认
    // 列表里含 10.0 / 9.x，DX10 老卡会「创建设备成功、直到编译算着色器才失败」。
    // 两条路最终都回落 CPU，但后者报的是 CreateComputeShader 失败，极易被误判成驱动坏了。
    // 这里只释放刚建的两个对象：shader / 纹理都还没建，不必走 teardownDevice
    // （它会把 g_tried 清回 false，导致每帧重试创建）。
    if (fl < D3D_FEATURE_LEVEL_11_0) {
        std::snprintf(g_err, sizeof(g_err),
                      "显卡特性等级 %.1f 低于 11.0，不支持 Compute Shader 5.0：%s",
                      (double)fl / 4096.0, g_adapterInfo);
        if (g_ctx) { g_ctx->Release(); g_ctx = nullptr; }
        if (g_dev) { g_dev->Release(); g_dev = nullptr; }
        return false;
    }
    ++g_deviceCreates;

    for (int i = 0; i < K_COUNT; ++i)
        if (!compileOne(kEntry[i], &g_cs[i])) return false;

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(Cb);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    hr = g_dev->CreateBuffer(&bd, nullptr, &g_cb);
    if (FAILED(hr)) { setErr("CreateBuffer(cb)", hr); return false; }
    return true;
}

// 纹理按 64 像素向上取整分桶，且**始终多留一档**。
//
// 旧实现直接比真实 pw/ph：真机人脸框每帧抖 1~3 像素 → 每帧 release +
// Create 一整套 24 个 D3D11 对象。实测 GPU 磨皮 6.41ms 里 96% 是搬运
// （读回 3.9MB 花 3.48ms ≈ 1.1GB/s，而带宽标定是 20.4GB/s），根因就在这里；
// 1138 帧累计约 2.7 万次创建销毁，也是 06:15 闪退的疑似诱因之一。
//
// 为什么是「(v/64 + 1)*64」而不是标准的 ceil：标准 ceil 对正好整除的值
// 余量为 0（例如 640 → 640），抖动到 641 就跨桶重建一次，来回抖就每帧重建。
// 强制多留一档后每个尺寸都有 1~64 像素余量。
//
// 判重再叠一层「容量式复用」：只要现有纹理装得下就复用，不要求桶完全相等。
// 这一点是台架的多实例用例逼出来的 —— 两个画幅略有不同的实例交替渲染，
// 或尺寸在桶边界两侧来回抖，精确匹配都会退化成每帧重建。
// 但也不能无限复用大纹理：超过需求 2 倍就收缩，否则 4K 切回 640 小图后
// 每帧还在 CopyResource 一整张 4K 纹理，反而更慢、更占显存。
//
// 桶外的多余像素不参与任何计算：所有 kernel 的边界检查都用 cbuffer 里的真实
// pw/ph/imgRW/imgRH，只有 CreateTexture2D / CopyResource / Map 的 RowPitch
// 用分配尺寸。这两套尺寸绝不能混。
inline int bucket64(int v) { return (v > 0) ? (((v / 64) + 1) * 64) : 0; }

bool ensureResources(int imgRW, int imgRH, int pw, int ph) {
    g_lastErrHr = S_OK;   // 清掉上一次的残留：下面调用方要据此判断「是不是设备级失败」
    const int aImgW = bucket64(imgRW), aImgH = bucket64(imgRH);
    const int aPw   = bucket64(pw),   aPh   = bucket64(ph);
    // D3D11 11.0 的 2D 纹理上限 16384：超了就回落 CPU，别让 CreateTexture2D
    // 返回失败后再被误判成「设备丢了」。
    if (aImgW > 16384 || aImgH > 16384 || aPw > 16384 || aPh > 16384) {
        std::snprintf(g_err, sizeof(g_err), "桶化尺寸越界 %dx%d / %dx%d",
                      aImgW, aImgH, aPw, aPh);
        return false;
    }
    const bool fits = g_texDst && g_allocImgW >= aImgW && g_allocImgH >= aImgH &&
                      g_allocPw >= aPw && g_allocPh >= aPh;
    const bool tooLarge = g_texDst &&
        (g_allocImgW > aImgW * 2 || g_allocImgH > aImgH * 2 ||
         g_allocPw > aPw * 2 || g_allocPh > aPh * 2);
    if (fits && !tooLarge) {
        // 只刷新逻辑尺寸，纹理复用。debugPlane / 日志读的是这四个真实值。
        g_imgRW = imgRW; g_imgRH = imgRH; g_pw = pw; g_ph = ph;
        return true;
    }
    releaseTextures();

    HRESULT hr;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = (UINT)aImgW; td.Height = (UINT)aImgH;
    td.MipLevels = 1; td.ArraySize = 1; td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UINT;

    D3D11_TEXTURE2D_DESC up = td;
    up.Usage = D3D11_USAGE_DYNAMIC;
    up.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    up.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    for (int i = 0; i < 2; ++i) {
        if (FAILED(hr = g_dev->CreateTexture2D(&up, nullptr, &g_packSrc[i]))) { setErr("packSrc", hr); return false; }
    }

    D3D11_TEXTURE2D_DESC dv = td;
    dv.Usage = D3D11_USAGE_DEFAULT;
    dv.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(hr = g_dev->CreateTexture2D(&dv, nullptr, &g_texSrc))) { setErr("texSrc", hr); return false; }
    if (FAILED(hr = g_dev->CreateShaderResourceView(g_texSrc, nullptr, &g_srvSrc))) { setErr("srvSrc", hr); return false; }

    // 掩码 / 保护：单通道 R8_UINT。用 UINT 而不是 UNORM 是为了逐字节精确 ——
    // UNORM 读出来是 value/255 的浮点，再乘回 255 不保证回到原整数。
    D3D11_TEXTURE2D_DESC u8 = td;
    u8.Format = DXGI_FORMAT_R8_UINT;
    D3D11_TEXTURE2D_DESC u8pack = u8, u8def = u8;
    u8pack.Usage = D3D11_USAGE_DYNAMIC;
    u8pack.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    u8pack.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    u8def.Usage = D3D11_USAGE_DEFAULT;
    u8def.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    struct Mono { ID3D11Texture2D** pack; ID3D11Texture2D** tex;
                  ID3D11ShaderResourceView** srv; const char* name; };
    const Mono monos[2] = {
        { g_packMask, &g_texMask, &g_srvMask, "mask" },
        { g_packProt, &g_texProt, &g_srvProt, "prot" },
    };
    for (int i = 0; i < 2; ++i) {
        for (int b = 0; b < 2; ++b) {
            if (FAILED(hr = g_dev->CreateTexture2D(&u8pack, nullptr, &monos[i].pack[b]))) {
                setErr(monos[i].name, hr); return false;
            }
        }
        if (FAILED(hr = g_dev->CreateTexture2D(&u8def, nullptr, monos[i].tex))) {
            setErr(monos[i].name, hr); return false;
        }
        if (FAILED(hr = g_dev->CreateShaderResourceView(*monos[i].tex, nullptr, monos[i].srv))) {
            setErr(monos[i].name, hr); return false;
        }
    }

    D3D11_TEXTURE2D_DESC pd{};
    pd.Width = (UINT)aPw; pd.Height = (UINT)aPh;
    pd.MipLevels = 1; pd.ArraySize = 1; pd.SampleDesc.Count = 1;
    pd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    pd.Usage = D3D11_USAGE_DEFAULT;
    pd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    for (int i = 0; i < PL_COUNT; ++i) {
        if (FAILED(hr = g_dev->CreateTexture2D(&pd, nullptr, &g_plane[i]))) { setErr("plane", hr); return false; }
        if (FAILED(hr = g_dev->CreateShaderResourceView(g_plane[i], nullptr, &g_planeSrv[i]))) { setErr("planeSrv", hr); return false; }
        if (FAILED(hr = g_dev->CreateUnorderedAccessView(g_plane[i], nullptr, &g_planeUav[i]))) { setErr("planeUav", hr); return false; }
    }

    D3D11_TEXTURE2D_DESC dd = td;
    dd.Usage = D3D11_USAGE_DEFAULT;
    dd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(hr = g_dev->CreateTexture2D(&dd, nullptr, &g_texDst))) { setErr("texDst", hr); return false; }
    if (FAILED(hr = g_dev->CreateUnorderedAccessView(g_texDst, nullptr, &g_uavDst))) { setErr("uavDst", hr); return false; }

    D3D11_TEXTURE2D_DESC st = td;
    st.Usage = D3D11_USAGE_STAGING;
    st.BindFlags = 0;
    st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (int i = 0; i < 2; ++i) {
        if (FAILED(hr = g_dev->CreateTexture2D(&st, nullptr, &g_stage[i]))) { setErr("stage", hr); return false; }
    }

    // 重建意味着尺寸/设备变了，上一帧的待取回结果作废（releaseTextures 已清，这里再保险一次）
    g_pend = PendingResult{};
    g_slot = 0;
    // 签名与 g_pend 同生共死：尺寸/矩形一变，上一帧的采样点就对不上号了，
    // 留着只会让 compareSig 拿错位的点去比（这正是 1.1.0.0 真机闪烁的同类错误）。
    g_pendSigStep = 0;
    g_pendSig.clear();

    g_imgRW = imgRW; g_imgRH = imgRH; g_pw = pw; g_ph = ph;
    g_allocImgW = aImgW; g_allocImgH = aImgH;
    g_allocPw = aPw;     g_allocPh = aPh;
    ++g_rebuilds;
    return true;
}

inline int alignDown32(int v) { return (v > 0) ? ((v / 32) * 32) : 0; }
inline int clampi(int v, int lo, int hi) { return (v < lo) ? lo : ((v > hi) ? hi : v); }

// bandBoxW 是磨皮半径的唯一出处，必须与 CPU 调同一个函数（见 beauty_smooth.h）。
inline int boxW(int ww, float frac, int minW) { return beautycore::bandBoxW(ww, frac, minW); }

void setConst(const Cb& cb) {
    g_ctx->UpdateSubresource(g_cb, 0, nullptr, &cb, 0, 0);
    g_ctx->CSSetConstantBuffers(0, 1, &g_cb);
}

// 解绑全部 SRV/UAV 槽位。
// 不解绑会踩 D3D11 的读写冲突：同一张纹理上一次当 SRV、这一次当 UAV，
// 驱动会自己把 SRV 槽置空并打警告，但实际行为按驱动而异 —— 显式清干净最稳。
void unbindAll() {
    ID3D11ShaderResourceView*  nullSrv[6] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    ID3D11UnorderedAccessView* nullUav[2] = {nullptr, nullptr};
    g_ctx->CSSetShaderResources(0, 6, nullSrv);
    g_ctx->CSSetUnorderedAccessViews(0, 2, nullUav, nullptr);
}

// 一次 dispatch：srvs 按 t0..t5 顺序给（nullptr = 该槽不绑），uav 给 u0/u1。
// dispX/dispY 是线程组数。
void dispatchOne(int kernel, ID3D11ShaderResourceView* const* srvs, int nSrv,
                 ID3D11UnorderedAccessView* uav0, ID3D11UnorderedAccessView* uav1,
                 UINT dispX, UINT dispY) {
    unbindAll();
    g_ctx->CSSetShader(g_cs[kernel], nullptr, 0);
    if (nSrv > 0) g_ctx->CSSetShaderResources(0, (UINT)nSrv, srvs);
    if (uav0 || uav1) {
        ID3D11UnorderedAccessView* u[2] = { uav0, uav1 };
        g_ctx->CSSetUnorderedAccessViews(0, (uav1 ? 2u : 1u), u, nullptr);
    }
    g_ctx->Dispatch(dispX, dispY, 1);
}

// 一组 (H, V) 盒式。in 是输入也是最终结果，out 只是中转：
//   H: in → out
//   V: out → in
// 与 CPU 的 bandBoxH/bandBoxV 一一对应。
void runBox(int inIdx, int outIdx, int r, int pw, int ph) {
    Cb cb{};
    cb.pw = pw; cb.ph = ph; cb.r = r;
    cb.inv = 1.0f / (float)(2 * r + 1);
    setConst(cb);

    ID3D11ShaderResourceView* sH[6] = { nullptr, nullptr, nullptr, g_planeSrv[inIdx],  nullptr, nullptr };
    dispatchOne(K_BOXH, sH, 4, g_planeUav[outIdx], nullptr,
                (UINT)((pw + 31) / 32), (UINT)((ph + 7) / 8));

    ID3D11ShaderResourceView* sV[6] = { nullptr, nullptr, nullptr, g_planeSrv[outIdx], nullptr, nullptr };
    const int chunks = (ph + 31) / 32;
    dispatchOne(K_BOXV, sV, 4, g_planeUav[inIdx], nullptr,
                (UINT)((pw + 7) / 8), (UINT)((chunks + 7) / 8));
}

// 1.3.3：合并版盒式。一次 dispatch 完成 H+V，读写不同平面。
void runBox2D(int inIdx, int outIdx, int r, int pw, int ph) {
    Cb cb{};
    cb.pw = pw; cb.ph = ph; cb.r = r;
    cb.inv = 1.0f / (float)(2 * r + 1);
    setConst(cb);
    ID3D11ShaderResourceView* s[6] = { nullptr, nullptr, nullptr, g_planeSrv[inIdx], nullptr, nullptr };
    dispatchOne(K_BOX2D, s, 4, g_planeUav[outIdx], nullptr,
                (UINT)((pw + 31) / 32), (UINT)((ph + 31) / 32));
}

// 连跑 passes 趟，结果一定落回 a（趟数为奇数时补一次 GPU 内 CopyResource，
// 比多一次 dispatch 便宜得多）。
void runBoxN2D(int a, int b, int r, int pw, int ph, int passes) {
    int cur = a, oth = b;
    for (int i = 0; i < passes; ++i) { runBox2D(cur, oth, r, pw, ph); int t2 = cur; cur = oth; oth = t2; }
    if (cur != a && g_plane[a] && g_plane[cur]) g_ctx->CopyResource(g_plane[a], g_plane[cur]);
}

}  // namespace

// ---------------------------------------------------------------- 公开接口

bool gpuSmoothInit() {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_tried) return g_ready;
    g_tried = true;
    g_ready = createDevice();
    // 播报与首帧懒加载共用 g_initLogged：台架先调 gpuSmoothInit()、再进 RgbBand 时，
    // 只会在前者打一行，不会重复。（1.0.10.0）
    if (!g_initLogged) {
        g_initLogged = true;
        if (!g_ready)
            NALOG(BEAUTY_LOG_WARNING, "GPU 磨皮初始化失败：%s（回退 CPU，适配器 %s）",
                  g_err, g_adapterInfo[0] ? g_adapterInfo : "未选定");
        else
            NALOG(BEAUTY_LOG_INFO, "GPU 磨皮后端已就绪：%s", g_adapterInfo);
    }
    return g_ready;
}

bool gpuSmoothReady() {
    std::lock_guard<std::mutex> lk(g_mtx);
    return g_ready;
}

void gpuSmoothShutdown() {
    std::lock_guard<std::mutex> lk(g_mtx);
    teardownDevice();
    g_frames = 0;
    g_sumTotal = g_sumPlane = 0.0;
}

const char* gpuSmoothLastError() { return g_err; }

void gpuSmoothStats(long long* frames, double* avgTotal, double* avgPlane) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (frames)   *frames   = g_frames;
    if (avgTotal) *avgTotal = g_frames ? (g_sumTotal / (double)g_frames) : 0.0;
    if (avgPlane) *avgPlane = g_frames ? (g_sumPlane / (double)g_frames) : 0.0;
}

// 资源生命周期诊断（台架断言用，生产不调用）。
// rebuilds 应该远小于 frames：真机上 ROI 每帧抖动，桶化前两者基本 1:1。
// deviceCreates 应该恒为 1；>1 说明设备被反复重建（1.0.2.0 的 g_ready bug）。
void gpuSmoothResourceStats(long long* rebuilds, long long* deviceCreates,
                            int* allocImgW, int* allocImgH,
                            int* allocPw, int* allocPh) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (rebuilds)      *rebuilds      = g_rebuilds;
    if (deviceCreates) *deviceCreates = g_deviceCreates;
    if (allocImgW)     *allocImgW     = g_allocImgW;
    if (allocImgH)     *allocImgH     = g_allocImgH;
    if (allocPw)       *allocPw       = g_allocPw;
    if (allocPh)       *allocPh       = g_allocPh;
}

// ---------------------------------------------------------------- 矩形内静止判定
// 见上方「1.1.0.0 的翻车」：延迟取回只有在**输入没变**时才等价于同步计算。
// 这里用稀疏网格近似「逐字节相同」，代价约 0.1ms，远小于它要省的 2ms。
//
// 为什么不能逐字节比：ROI 常到 1400×950 = 135 万像素 × 4 字节 = 5.4MB，
// 每帧读两遍再比，单这一项就要 1ms 以上，把收益吃掉一半。
int sigStepFor(int rw, int rh) {
    int step = 8;
    while (((rw + step - 1) / step) * ((rh + step - 1) / step) > kSigMaxPoints)
        step *= 2;
    return step;
}

// 把矩形内网格点采成 R,G,B,mask 四字节/点。取格子中心（+step/2），
// 避免采样点总压在矩形左/上边界 —— 那里通常是包围盒外扩出来的空白，判不出东西。
// mask 可以为空，此时该通道恒填 0（不会因为「没掩码」而被当成「掩码变了」）。
void takeSig(const unsigned char* src, const unsigned char* mask,
             int w, int ox0, int oy0, int ox1, int oy1, int step,
             std::vector<unsigned char>& out) {
    out.clear();
    if (!src || step <= 0 || ox1 <= ox0 || oy1 <= oy0) return;
    const int half = step / 2;
    for (int y = oy0 + half; y < oy1; y += step) {
        const size_t row = (size_t)y * (size_t)w;
        for (int x = ox0 + half; x < ox1; x += step) {
            const unsigned char* p = src + (row + (size_t)x) * 4;
            out.push_back(p[0]);
            out.push_back(p[1]);
            out.push_back(p[2]);
            out.push_back(mask ? mask[row + (size_t)x] : 0);
        }
    }
}

// 比较两帧采样。返回 true = 判定为静止，可以延迟取回。
// 同时看平均差与坏点占比：压缩噪声（相邻帧同点差 1~3）会抬高平均但几乎不产生坏点；
// 真实运动会同时抬高两者。只用其中一个都会误判 —— 只用平均差，慢速运镜能蒙混过关；
// 只用最大值，静止画面也会被噪声判成运动，流水线永不触发（1.1.0.0 就栽在这附近）。
bool compareSig(const std::vector<unsigned char>& a,
                const std::vector<unsigned char>& b,
                float* outAvg, float* outBadRatio) {
    if (outAvg)      *outAvg = 0.0f;
    if (outBadRatio) *outBadRatio = 0.0f;
    if (a.empty() || a.size() != b.size()) return false;
    const size_t pts = a.size() / 4;
    if (pts == 0) return false;
    double sum = 0.0;
    size_t bad = 0;
    for (size_t i = 0; i < a.size(); i += 4) {
        int d = std::abs((int)a[i] - (int)b[i]);
        const int d1 = std::abs((int)a[i + 1] - (int)b[i + 1]);
        const int d2 = std::abs((int)a[i + 2] - (int)b[i + 2]);
        const int d3 = std::abs((int)a[i + 3] - (int)b[i + 3]);
        if (d1 > d) d = d1;
        if (d2 > d) d = d2;
        if (d3 > d) d = d3;
        sum += (double)d;
        if ((float)d > kSigBadDelta) ++bad;
    }
    const float avg = (float)(sum / (double)pts);
    const float badRatio = (float)bad / (float)pts;
    if (outAvg)      *outAvg = avg;
    if (outBadRatio) *outBadRatio = badRatio;
    return avg <= kSigAvgLimit && badRatio <= kSigBadRatio;
}

// ---------------------------------------------------------------- 取回一段结果
// 把 g_stage[slot] 里已经提交的那块输出矩形搬进 dst，并把矩形**之外**从 src 补齐。
//
// 这段逻辑原来内联在 gpuSmoothRgbBand 的「3b + 3c」里；1.0.11.0 加了延迟取回之后
// 它要被两种矩形调用（本帧的 / 上一帧的），不抽出来必然写歪一处。
//
// **矩形必须与当初 CopySubresourceRegion 的区域一致**：staging 的 (0,0) 就是那块
// 矩形的左上角，行取 (y - oy0)、列从 0 起。1.0.7.0 第一版在这两处照抄了整块拷贝的
// 偏移，横向整体错位，台架立刻报 maxdiff=255 —— 差异集中在 ROI，正好是错位的量。
//
// 返回 false 表示 Map 失败（g_err 已填），调用方必须回落 CPU：那时 dst 的矩形外
// 已经被填过本帧 src，但 CPU 路径是整帧重算，会全量覆盖，不会留残影。
bool blitStageToDst(int slot, int ox0, int oy0, int ox1, int oy1,
                    const unsigned char* src, unsigned char* dst, int w, int h,
                    double* fillOut, double* waitOut, double* copyOut,
                    const char* which) {
    // ---- a. 矩形外补齐（放在 Map 之前，见下方「3b」的原始推理）----
    const double tf0 = nowMsQpc();
    if (dst != src) {
        const size_t stride = (size_t)w * 4;
        if (oy0 > 0)
            beautycore::parallelCopyRect(dst, stride, src, stride, stride, oy0);
        if (oy1 < h)
            beautycore::parallelCopyRect(dst + (size_t)oy1 * stride, stride,
                                         src + (size_t)oy1 * stride, stride,
                                         stride, h - oy1);
        const int midRows = oy1 - oy0;
        if (ox0 > 0)
            beautycore::parallelCopyRect(dst + (size_t)oy0 * stride, stride,
                                         src + (size_t)oy0 * stride, stride,
                                         (size_t)ox0 * 4, midRows);
        if (ox1 < w)
            beautycore::parallelCopyRect(dst + (size_t)oy0 * stride + (size_t)ox1 * 4,
                                         stride,
                                         src + (size_t)oy0 * stride + (size_t)ox1 * 4,
                                         stride,
                                         (size_t)(w - ox1) * 4, midRows);
    }
    *fillOut = nowMsQpc() - tf0;

    // ---- b. 等 GPU + 读 staging ----
    D3D11_MAPPED_SUBRESOURCE m{};
    double execMs = -1.0;
    if (g_gpuProf && g_evt) {
        const double t0 = nowMsQpc();
        for (;;) {
            const HRESULT q = g_ctx->GetData(g_evt, nullptr, 0, 0);
            if (q == S_OK) { execMs = nowMsQpc() - g_evtT0; break; }
            if (q != S_FALSE) { execMs = -1.0; break; }        // 设备错误
            if (nowMsQpc() - t0 > 200.0) { execMs = -2.0; break; }
            _mm_pause();
        }
    }
    const double tm0 = nowMsQpc();
    const HRESULT hrMap = g_ctx->Map(g_stage[slot], 0, D3D11_MAP_READ, 0, &m);
    *waitOut = nowMsQpc() - tm0;
    if (g_gpuProf && execMs >= 0.0) {
        std::fprintf(stderr, "[beauty] GPU 提交分解 执行=%.2f 拷贝+回读=%.2f\n",
                     execMs, *waitOut);
    }
    if (FAILED(hrMap)) {
        // 带 HRESULT 与资源尺寸：只写「Map(stage) 失败」的话，
        // 分不清是设备丢了、资源尺寸不对、还是上一次没 Unmap。
        std::snprintf(g_err, sizeof(g_err),
                      "Map(stage%s) 失败 hr=0x%08X slot=%d stage=%p real=%dx%d pw=%d ph=%d alloc=%dx%d/%dx%d",
                      which, (unsigned)hrMap, slot, (void*)g_stage[slot],
                      g_imgRW, g_imgRH, g_pw, g_ph,
                      g_allocImgW, g_allocImgH, g_allocPw, g_allocPh);
        // 设备真丢了（驱动更新 / TDR / 独显休眠）就整套拆掉，下一帧重建。
        // 不拆的话会一直失败到进程结束，而日志里只见「Map 失败」，
        // 看不出设备已经没了 —— 真实环境里这条迟早会遇到。
        if (isDeviceLost(hrMap)) {
            NALOG(BEAUTY_LOG_WARNING, "GPU 磨皮：设备已移除（读回 Map，hr=0x%08X），下次调用重建",
                  (unsigned)hrMap);
            teardownDevice();
        }
        return false;
    }
    beautycore::parallelCopyRect(dst + ((size_t)oy0 * (size_t)w + (size_t)ox0) * 4,
                                 (size_t)w * 4,
                                 (const unsigned char*)m.pData, m.RowPitch,
                                 (size_t)(ox1 - ox0) * 4, oy1 - oy0);
    g_ctx->Unmap(g_stage[slot], 0);
    *copyOut = (nowMsQpc() - tm0) - *waitOut;
    return true;
}

bool gpuSmoothRgbBand(const unsigned char* src, unsigned char* dst,                      int w, int h,
                      const unsigned char* mask, const unsigned char* protect,
                      const beautycore::BandParams& p,
                      const beautycore::RoiRect& bbox,
                      GpuSmoothTiming* timing,
                      const void* owner,
                      long long frameSerial,
                      bool allowPipeline) {
    if (!src || !dst || w <= 0 || h <= 0 || bbox.empty()) return false;

    // ---- 门禁：不支持的参数直接回落 CPU，不静默算错 ----
    if (!p.halfRes) return false;                       // 生产不走，且平面换算出入口不同
    const float gwp = (p.gwp < 1.0f) ? 1.0f : ((p.gwp > 8.0f) ? 8.0f : p.gwp);
    if (!(gwp > 1.99f && gwp < 2.01f)) return false;    // 非 2 次幂要 powf，GPU/CPU 末位不同

    int ww = (w + 1) / 2;
    int wh = (h + 1) / 2;
    if (ww < 8 || wh < 8) return false;                 // CPU 侧同样退回全分辨率

    const int w1 = boxW(ww, p.f1, 3);
    int       w2 = boxW(ww, p.f2, 5);
    if (w2 <= w1 + 1) w2 = w1 + 2;
    const int wa = boxW(ww, p.fa, 3);
    const int r1 = (w1 - 1) / 2;
    const int r2 = (w2 - 1) / 2;
    const int ra = (wa - 1) / 2;
    const int passes = (p.passes < 1) ? 1 : ((p.passes > 6) ? 6 : p.passes);

    const float sxw = (float)ww / (float)w;
    const float syw = (float)wh / (float)h;

    // ---- 输出矩形 = 掩码包围盒外扩 8（掩码在包围盒外应恒为 0）----
    const int outGrow = 8;
    const int ox0 = clampi(bbox.x0 - outGrow, 0, w);
    const int oy0 = clampi(bbox.y0 - outGrow, 0, h);
    const int ox1 = clampi(bbox.x1 + outGrow, 0, w);
    const int oy1 = clampi(bbox.y1 + outGrow, 0, h);
    if (ox1 <= ox0 || oy1 <= oy0) return false;

    // ---- 合成要用到的平面范围 ----
    // 平面坐标 ≈ (图像坐标 + 0.5) × sxw − 0.5，双线性足迹再 ±1
    const int pxLo = (int)std::floor(((float)ox0 + 0.5f) * sxw - 0.5f) - 1;
    const int pxHi = (int)std::floor(((float)(ox1 - 1) + 0.5f) * sxw - 0.5f) + 2;
    const int pyLo = (int)std::floor(((float)oy0 + 0.5f) * syw - 0.5f) - 1;
    const int pyHi = (int)std::floor(((float)(oy1 - 1) + 0.5f) * syw - 0.5f) + 2;

    // amp 那一路要先经 B2 再经 ra，所以外扩取 passes×(r2+ra)；+2 给双线性。
    //
    // 还要再加 passes×32 —— 这不是保守估计，是硬需求：
    //   bandBoxH/V 每 32 像素用「从头重算窗口」纠正累积误差（kFlush=32）。
    //   ROI 的最外一块（局部 x=0）重算时左边没有数据，只能 clamp 到自身，
    //   而整帧版那一处读到的是真实邻居 → 该块整块值不同。下一块重算时要读
    //   左邻 r 个像素，于是污染向内容方向传染一块，一共传递 passes 次。
    //   实测：ROI 与整帧的 B1 差异在内缩 64 处还剩 1613 字节、96 处归零，
    //   与 32×passes = 96 完全吻合。少这一项会稳定差出 1~2 灰阶。
    //
    // 【1.1.2.0 撤回】曾按「台架 growp 消融」把常数项改成 32（不乘 passes），
    //   理由是 1080p 首个零差异档只到 8。那个结论是**夹具假象**：那几组合成
    //   蒙版的包围盒贴着画幅边缘，plx0 被 clamp 到 0，局部 x=0 恰好就是整帧
    //   的边界，clamp 与真值相同 → 边距再小也不出错。换成 1074×604 的真实
    //   素材跑黄金基线，growP≤52 稳定在 blur100 差 1 字节，64 才归零；而
    //   blur100 的门控阈值 T 最大、磨皮权重最满，正是最能把 1 LSB 放大的档。
    //   32×passes 是「污染传染 passes 块」的结构性下界，只有改 flush 方案
    //   （让首块读到真邻居）才能去掉，压常数项做不到。
    int growP = passes * 32 + passes * (r2 + ra) + 2;
#ifdef BEAUTY_TEST_HOOKS
    // 消融实验专用（台架 growp 子命令）。生产构建里没有这一段。
    if (g_growPForTest >= 0) growP = g_growPForTest;
#endif

    const int plx0 = alignDown32(clampi(pxLo - growP, 0, ww - 1));
    const int ply0 = alignDown32(clampi(pyLo - growP, 0, wh - 1));
    const int plx1 = clampi(pxHi + growP, 0, ww);
    const int ply1 = clampi(pyHi + growP, 0, wh);
    const int pw = plx1 - plx0;
    const int ph = ply1 - ply0;
    if (pw <= 0 || ph <= 0 || pw > ww || ph > wh) return false;

    // ---- 上传矩形（图像坐标）----
    const int imgX0 = 2 * plx0;
    const int imgY0 = 2 * ply0;
    const int imgX1 = (std::min)(w, 2 * plx1);
    const int imgY1 = (std::min)(h, 2 * ply1);
    const int imgRW = imgX1 - imgX0;
    const int imgRH = imgY1 - imgY0;
    if (imgRW <= 0 || imgRH <= 0) return false;

    // 2d：并发争用不排队，拿不到锁直接回落 CPU（surface3RgbBand 与 GPU 版逐字节等价）。
    std::unique_lock<std::mutex> lk(g_mtx, std::try_to_lock);
    if (!lk.owns_lock()) return false;
    // 注意 g_ready 必须在这里赋值：早期写成 `if (!g_ready && !createDevice()) return false;`
    // —— createDevice 成功了但 g_ready 仍是 false，于是**每次调用都重建一个设备**，
    // 覆盖 g_dev 的同时 ensureResources 因「尺寸没变」直接返回，留下一批属于旧设备的
    // 纹理。第二次 Map 就返回 DEVICE_REMOVED，表现成「首帧好用、之后每帧都回退 CPU」。
    if (!g_ready) {
        if (!createDevice()) {
            // 失败只播报一次：这里每帧都会被重试（设备可能因驱动重置而恢复），
            // 但日志不能每帧刷一行。
            if (!g_initLogged) {
                g_initLogged = true;
                NALOG(BEAUTY_LOG_WARNING, "GPU 磨皮初始化失败：%s（回退 CPU，适配器 %s）",
                      g_err, g_adapterInfo[0] ? g_adapterInfo : "未选定");
            }
            return false;
        }
        g_ready = true;
        // 生产路径的适配器播报点（1.0.10.0 起）。台架走 gpuSmoothInit()，两处共用标志。
        if (!g_initLogged) {
            g_initLogged = true;
            NALOG(BEAUTY_LOG_INFO, "GPU 磨皮后端已就绪：%s", g_adapterInfo);
        }
    }
    if (!ensureResources(imgRW, imgRH, pw, ph)) {
        // CreateTexture2D / SRV / UAV 失败也可能是设备已经没了。这条出口以前直接
        // return：而上传失败会让 g_pend.valid 一直停在 false，读回那处检测点再也
        // 走不到，于是 g_ready 永远是 true —— GPU 静默停用到进程结束。
        if (isDeviceLost(g_lastErrHr)) {
            NALOG(BEAUTY_LOG_WARNING, "GPU 磨皮：设备已移除（分配资源，hr=0x%08X），下次调用重建",
                  (unsigned)g_lastErrHr);
            teardownDevice();
        }
        return false;
    }

    const double tStart = nowMsQpc();

    // 跨块使用的分步时间戳（块内声明会超出作用域）
    double ta = tStart, tb = tStart, td = tStart;
    // 上传段三次 Map(WRITE_DISCARD) 的累计耗时。块内声明就传不出去，
    // 而它正是「uploadMs 为什么 2.9ms 却只搬 2.3MB」这个问题的答案所在。
    double upMapMs = 0.0;
    // 取回段（补齐 + 等 GPU + 读 staging）。同步路径在帧尾填，延迟路径在帧头填。
    double fillMs = 0.0, waitMs = 0.0, copyMs = 0.0;
    double submitMs = 0.0;
    int    retrieved = 0;

    // ---- 0. 判定能否取回上一帧（2c）----
    // 五条前提见 PendingResult 上方注释。按「从便宜到贵」短路：采样要 0.1ms，
    // 只在前面几条全过时才做 —— 掉帧、拖播放头那些帧不该再添负担。
    const bool pipeOk = allowPipeline && owner != nullptr && frameSerial >= 0;
    const double gapMs = (g_lastEndMs > 0.0) ? (tStart - g_lastEndMs) : 1e9;
    // 参数指纹一致才复用上一帧那份（理由见 ④）。
    // bbox 不进指纹，改由下面的 sameRect 直接比输出矩形 —— 是同一份信息，但语义更准：
    // ox0..oy1 是外扩 8 并 clamp 之后的实际矩形，正是 blit 要用的那一块。
    const bool sameParams = g_pend.T == p.T && g_pend.I == p.I && g_pend.e == p.e &&
                            g_pend.protectK == p.protectK && g_pend.gwp == p.gwp &&
                            g_pend.f1 == p.f1 && g_pend.f2 == p.f2 && g_pend.fa == p.fa &&
                            g_pend.gain == p.gain &&
                            g_pend.passes == passes && g_pend.halfRes == (p.halfRes != 0);
    const bool sameRect = g_pend.ox0 == ox0 && g_pend.oy0 == oy0 &&
                          g_pend.ox1 == ox1 && g_pend.oy1 == oy1;
    const bool baseOk = pipeOk && g_pend.valid && g_pend.owner == owner;
    const bool seqOk  = baseOk && g_pend.serial + 1 == frameSerial && gapMs <= kPipeGapMs;

    // ⑤ 矩形内画面静止（1.1.1.0）。磨皮是确定性的：只要 src/mask 与上一帧一样，
    // 上一帧那份结果就恒等于本帧应有的结果 —— 这是延迟取回唯一站得住脚的依据。
    bool  sigFresh = false;
    bool  stillOk  = false;
    float sigAvg = 0.0f, sigBad = 0.0f;
    if (seqOk && sameParams && sameRect && !g_pendSig.empty()) {
        takeSig(src, mask, w, ox0, oy0, ox1, oy1, g_pendSigStep, g_curSig);
        sigFresh = true;
        stillOk  = compareSig(g_pendSig, g_curSig, &sigAvg, &sigBad);
    }

    const bool adjacent = seqOk && sameParams && sameRect && stillOk;

    // 阻断原因只进日志：真机上一眼看出流水线为什么没跑，省得远程猜。
    if (adjacent)         g_pipeBlock = PB_NONE;
    else if (!baseOk)     g_pipeBlock = PB_NO_PREV;
    else if (!seqOk)      g_pipeBlock = PB_SERIAL;
    else if (!sameParams) g_pipeBlock = PB_PARAMS;
    else if (!sameRect)   g_pipeBlock = PB_RECT;
    else                  g_pipeBlock = PB_MOTION;

    if (!adjacent) g_pend.valid = false;

    if (adjacent) {
        if (!blitStageToDst(g_pend.slot, g_pend.ox0, g_pend.oy0, g_pend.ox1, g_pend.oy1,
                            src, dst, w, h, &fillMs, &waitMs, &copyMs, "-上一帧"))
            return false;
        retrieved = 1;
        g_pend.valid = false;
    }
    // 上传起点：延迟路径要排在取回之后，否则 dst 上「矩形外」会被本帧 src 再盖一次
    // （结果一样，但那段 memcpy 白做一遍）。
    const double t0 = nowMsQpc();

    // ---- 1. 上传 ----
    // 一律写 g_slot 那一组：延迟取回时，另一组可能还被 GPU 拿去做上一帧的拷贝源，
    // 写它就得等（这正是 1.0.11.0 之前 Map 偶尔阻塞 2~14ms 的原因）。
    {
        D3D11_MAPPED_SUBRESOURCE m{};
        double tm = nowMsQpc();
        const HRESULT hrUp = g_ctx->Map(g_packSrc[g_slot], 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
        if (FAILED(hrUp)) {
            // 带 hr：以前只写「Map(packSrc) 失败」，分不清是设备丢了还是尺寸/用法不对。
            std::snprintf(g_err, sizeof(g_err), "Map(packSrc) 失败 hr=0x%08X", (unsigned)hrUp);
            if (isDeviceLost(hrUp)) {
                NALOG(BEAUTY_LOG_WARNING, "GPU 磨皮：设备已移除（上传 Map，hr=0x%08X），下次调用重建",
                      (unsigned)hrUp);
                teardownDevice();
            }
            return false;
        }
        upMapMs += nowMsQpc() - tm;
        {
            const unsigned char* s =
                src + ((size_t)imgY0 * (size_t)w + (size_t)imgX0) * 4;
            beautycore::parallelCopyRect((unsigned char*)m.pData, m.RowPitch,
                                         s, (size_t)w * 4,
                                         (size_t)imgRW * 4, imgRH);
        }
        g_ctx->Unmap(g_packSrc[g_slot], 0);
        ta = nowMsQpc();                // 源图搬运结束（掩码打包开始）

        // 掩码 / 保护：各 1 字节/像素，纯整行 memcpy。
        // 旧实现是一张 RGBA8 里逐像素写 4 个字节（其中 2 个是常量），
        // 台架实测同体积比整行 memcpy 慢 2.4 倍，且多传 2 倍数据。
        for (int k = 0; k < 2; ++k) {
            ID3D11Texture2D* tex = (k == 0) ? g_packMask[g_slot] : g_packProt[g_slot];
            const unsigned char* srcPlane = (k == 0) ? mask : protect;
            const unsigned char fill = (k == 0) ? 255 : 0;   // 与旧写法同义
            double tm2 = nowMsQpc();
            const HRESULT hrUp2 = g_ctx->Map(tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
            if (FAILED(hrUp2)) {
                std::snprintf(g_err, sizeof(g_err), "Map(%s) 失败 hr=0x%08X",
                              (k == 0) ? "mask" : "prot", (unsigned)hrUp2);
                if (isDeviceLost(hrUp2)) {
                    NALOG(BEAUTY_LOG_WARNING,
                          "GPU 磨皮：设备已移除（上传 Map，hr=0x%08X），下次调用重建",
                          (unsigned)hrUp2);
                    teardownDevice();
                }
                return false;
            }
            upMapMs += nowMsQpc() - tm2;
            if (srcPlane) {
                const unsigned char* s =
                    srcPlane + (size_t)imgY0 * (size_t)w + (size_t)imgX0;
                beautycore::parallelCopyRect((unsigned char*)m.pData, m.RowPitch,
                                             s, (size_t)w,
                                             (size_t)imgRW, imgRH);
            } else {
                beautycore::parallelFillRect((unsigned char*)m.pData, m.RowPitch,
                                             fill, (size_t)imgRW, imgRH);
            }
            g_ctx->Unmap(tex, 0);
        }
        tb = nowMsQpc();                // 掩码打包结束（GPU 内部拷贝开始）

        // DYNAMIC 不能直当 SRV：拷进 DEFAULT 再用（P1 实测直用会从 1ms 变 15ms）
        g_ctx->CopyResource(g_texSrc,  g_packSrc[g_slot]);
        g_ctx->CopyResource(g_texMask, g_packMask[g_slot]);
        g_ctx->CopyResource(g_texProt, g_packProt[g_slot]);
    }
    const double t1 = nowMsQpc();
    const double tc = t1;               // DYNAMIC→DEFAULT 两次内部拷贝结束

    // ---- 2. 计算 ----
    {
        Cb cb{};
        cb.sxw = sxw; cb.syw = syw;
        cb.invT = (p.T > 1e-3f) ? (1.0f / p.T) : 0.0f;
        cb.I = (p.I < 0.0f) ? 0.0f : ((p.I > 1.0f) ? 1.0f : p.I);
        cb.e = (p.e < 0.0f) ? 0.0f : ((p.e > 1.0f) ? 1.0f : p.e);
        cb.eyeK = (p.protectK < 0.0f) ? 0.0f : ((p.protectK > 100.0f) ? 1.0f : p.protectK / 100.0f);
        cb.gain = p.gain;
        cb.imgRW = imgRW; cb.imgRH = imgRH;
        cb.pw = pw; cb.ph = ph;
        cb.planeW = ww; cb.planeH = wh;
        cb.planeX0 = plx0; cb.planeY0 = ply0;
        cb.gwpSq = 1; cb.halfRes = 1;
        cb.imgX0 = imgX0; cb.imgY0 = imgY0;
        setConst(cb);

        // 下采样
        {
            ID3D11ShaderResourceView* s[6] = { g_srvSrc, nullptr, nullptr, nullptr, nullptr, nullptr };
            dispatchOne(K_DOWN, s, 1, g_planeUav[PL_C], nullptr,
                        (UINT)((pw + 7) / 8), (UINT)((ph + 7) / 8));
        }

        // B1 / B2 起点都是 C
        g_ctx->CopyResource(g_plane[PL_B1], g_plane[PL_C]);
        g_ctx->CopyResource(g_plane[PL_B2], g_plane[PL_C]);

        // runBox 本身 = 一趟 H+V（结果回到起点纹理），所以一个 i 就是一趟。
        // 早期写成每轮调两次，等于把 passes=3 跑成 6 趟 —— 模糊半径翻倍，
        // 画面差异到 9~14 灰阶。这个错在离线台上一次就对出来了。
        if (g_box2D) runBoxN2D(PL_B1, PL_TMP, r1, pw, ph, passes);
        else for (int i = 0; i < passes; ++i) runBox(PL_B1, PL_TMP, r1, pw, ph);
        if (g_box2D) runBoxN2D(PL_B2, PL_TMP, r2, pw, ph, passes);
        else for (int i = 0; i < passes; ++i) runBox(PL_B2, PL_TMP, r2, pw, ph);

        // amp = |C.g − B2.g|（t3 = C，t4 = B2）
        // 注意 runBox 里 setConst 只填了 box 需要的字段，这里要重新填全量。
        setConst(cb);
        {
            ID3D11ShaderResourceView* s[6] = { nullptr, nullptr, nullptr,
                                               g_planeSrv[PL_C], g_planeSrv[PL_B2], nullptr };
            dispatchOne(K_AMP, s, 5, g_planeUav[PL_AMP], nullptr,
                        (UINT)((pw + 7) / 8), (UINT)((ph + 7) / 8));
        }
        if (g_box2D) runBoxN2D(PL_AMP, PL_TMP, ra, pw, ph, passes);
        else for (int i = 0; i < passes; ++i) runBox(PL_AMP, PL_TMP, ra, pw, ph);

        // 合成：t0 src / t1 mp / t3 B1 / t4 B2 / t5 amp
        setConst(cb);
        {
            ID3D11ShaderResourceView* s[6] = { g_srvSrc, g_srvMask, g_srvProt,
                                               g_planeSrv[PL_B1], g_planeSrv[PL_B2], g_planeSrv[PL_AMP] };
            dispatchOne(K_COMPOSE, s, 6, nullptr, g_uavDst,
                        (UINT)((imgRW + 7) / 8), (UINT)((imgRH + 7) / 8));
        }
    }
    unbindAll();
    g_ctx->Flush();
    // 1.3.2 诊断：用 D3D11_QUERY_EVENT 把「GPU 执行完」和「拷贝回读」分开。
    // 背景：真机 steady state 是 算=0.50 ms、等GPU=5.66 ms，提交侧已经排除，
    // 但「5.66 是执行慢还是拷贝慢」一直分不清 —— 这两条对应的改法完全不同
    // （合并 pass vs 砍拷贝量）。BEAUTY_GPU_PROFILE=1 时每帧打一行。
    const bool gpuProf = g_gpuProf;
    if (gpuProf) {
        if (!g_evt) {
            D3D11_QUERY_DESC qd{};
            qd.Query = D3D11_QUERY_EVENT;
            if (FAILED(g_dev->CreateQuery(&qd, &g_evt))) g_evt = nullptr;
        }
        if (g_evt) { g_ctx->End(g_evt); g_evtT0 = nowMsQpc(); }
    }
    const double t2 = nowMsQpc();

    // ---- 3. 提交读回（只提交，不当场取）----
    // 只把**输出矩形**拷进 staging，而不是整块桶化尺寸的纹理。
    // 两者能差一倍以上：4K 典型人脸时输出 1353×1753（9.1MB），
    // 上传矩形是 1918×2130（15.6MB）—— 多拷的 6.5MB 一个像素都用不上。
    // staging 仍是上传矩形那么大（CopySubresourceRegion 允许目标更小区域），
    // 所以 RowPitch 与纹理尺寸不变，读回时按 (y - oy0) 取行即可。
    {
        D3D11_BOX box;
        box.left   = (UINT)(ox0 - imgX0);
        box.top    = (UINT)(oy0 - imgY0);
        box.front  = 0;
        box.right  = (UINT)(ox1 - imgX0);
        box.bottom = (UINT)(oy1 - imgY0);
        box.back   = 1;
        const double ts0 = nowMsQpc();
        g_ctx->CopySubresourceRegion(g_stage[g_slot], 0, 0, 0, 0, g_texDst, 0, &box);
        submitMs = nowMsQpc() - ts0;    // 提交本身（进队列，不等 GPU）
        td = nowMsQpc();
    }

    // ---- 4. 取回：延迟路径留给下一帧，同步路径当场取 ----
    //
    // 语义保证：无论走哪条路，本函数返回时 dst 全帧都是有效内容。
    //   · 延迟路径且本帧已取回上一帧 → dst 的矩形内是上一帧的成品（迟一帧）
    //   · 其余情况（首次 / 跳帧 / 拖动播放头 / 未开流水线）→ 当场取，迟零帧
    // CPU 版 surface3RgbBand 是整帧逐像素写 dst（mask=0 处写 src），所以这里
    // 也必须把矩形外补齐 —— 生产调用点进来之前**不保证** dst 已拷过 src。
    if (pipeOk) {
        const int slot = g_slot;
        g_pend.valid  = true;
        g_pend.slot   = slot;
        g_pend.ox0 = ox0; g_pend.oy0 = oy0; g_pend.ox1 = ox1; g_pend.oy1 = oy1;
        g_pend.serial = frameSerial;
        g_pend.owner  = owner;
        g_pend.T = p.T; g_pend.I = p.I; g_pend.e = p.e; g_pend.protectK = p.protectK;
        g_pend.gwp = p.gwp; g_pend.f1 = p.f1; g_pend.f2 = p.f2; g_pend.fa = p.fa;
        g_pend.gain = p.gain;
        g_pend.passes = passes; g_pend.halfRes = (p.halfRes != 0);

        // ⑤ 的采样签名。帧头若已按「同一个矩形」采过，直接换过去 —— 省掉每帧一次
        // 0.1ms 遍历。sigFresh 为真即代表本帧矩形 == 上一帧矩形，而步长只由矩形
        // 尺寸决定，所以换过去之后 g_pendSigStep 仍然与 g_pendSig 自洽。
        if (sigFresh) {
            g_pendSig.swap(g_curSig);
        } else {
            g_pendSigStep = sigStepFor(ox1 - ox0, oy1 - oy0);
            takeSig(src, mask, w, ox0, oy0, ox1, oy1, g_pendSigStep, g_pendSig);
        }

        g_slot ^= 1;                    // 下一帧换那一组，写侧就不必等这一帧的拷贝
        if (!retrieved) {
            if (!blitStageToDst(slot, ox0, oy0, ox1, oy1, src, dst, w, h,
                                &fillMs, &waitMs, &copyMs, ""))
                return false;
        }
    } else if (!retrieved) {
        if (!blitStageToDst(g_slot, ox0, oy0, ox1, oy1, src, dst, w, h,
                            &fillMs, &waitMs, &copyMs, ""))
            return false;
    }

    const double tEnd = nowMsQpc();
    g_lastEndMs = tEnd;

    if (timing) {
        timing->uploadMs   = t1 - t0;
        timing->computeMs  = t2 - t1;
        // downloadMs = 本帧提交拷贝 + 取回（等 GPU + 读 staging）。
        // 延迟路径下这两段属于不同的帧（提交是这帧、取回是上帧），但都是本函数的
        // 实际开销，合在一起才与「合计 = 上传+算+读回+补齐」的闭合关系对得上。
        timing->downloadMs = submitMs + waitMs + copyMs;
        timing->totalMs    = tEnd - tStart;
        timing->packMs     = ta - t0;
        timing->maskMs     = tb - ta;
        timing->copyUpMs   = tc - tb;
        timing->copyDnMs   = submitMs;
        timing->mapMs      = waitMs + copyMs;
        timing->mapWaitMs  = waitMs;
        timing->mapCopyMs  = copyMs;
        // 上传侧的同一套拆分：upMapMs 是三次 Map 本身，剩下的是纯 memcpy/memset。
        // upMemMs 用 tb-t0 减而不是另取时间戳，这样两者相加恒等于「源图+掩码」段，
        // 不会因为多插几对 QPC 调用把测量本身算成开销。
        timing->upMapMs    = upMapMs;
        timing->upMemMs    = (tb - t0) - upMapMs;
        timing->fillMs     = fillMs;
        timing->submitMs   = submitMs;
        timing->pipeRetrieved = retrieved;
        timing->pipeDeferred  = pipeOk ? 1 : 0;
        timing->pipeBlock     = g_pipeBlock;
        timing->pipeSigAvg    = sigAvg;
        timing->pipeSigBad    = sigBad;
        timing->imgX0 = imgX0; timing->imgY0 = imgY0;
        timing->imgW = imgRW;  timing->imgH = imgRH;
        timing->planeX0 = plx0; timing->planeY0 = ply0;
        timing->planeW = ww;    timing->planeH = wh;
        timing->pw = pw;        timing->ph = ph;
        timing->r1 = r1; timing->r2 = r2; timing->ra = ra; timing->passes = passes;
    }
    g_frames += 1;
    g_sumTotal += tEnd - tStart;
    g_sumPlane += (double)pw * (double)ph;
    return true;
}

// ---------------------------------------------------------------- 调试回读
// 离线台架用它逐段核对：C 对了再看 B1，B1 对了再看 B2、amp。
// 生产路径不调用，但保持零副作用（不改任何状态）。
bool gpuSmoothDebugPlane(int which, float* out, int capacity, int* pw, int* ph) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (!g_ready || !out || which < 0 || which >= PL_COUNT) return false;
    if (g_pw <= 0 || g_ph <= 0) return false;
    if (g_allocPw < g_pw || g_allocPh < g_ph) return false;
    if ((long long)capacity < (long long)g_pw * g_ph * 4) return false;

    // staging 必须和平面纹理一样大（CopyResource 要求尺寸完全一致），
    // 但只把左上角真实 pw×ph 拷给调用方 —— 桶外的填充像素不是逻辑数据。
    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = (UINT)g_allocPw; sd.Height = (UINT)g_allocPh;
    sd.MipLevels = 1; sd.ArraySize = 1; sd.SampleDesc.Count = 1;
    sd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ID3D11Texture2D* stg = nullptr;
    if (FAILED(g_dev->CreateTexture2D(&sd, nullptr, &stg))) return false;
    g_ctx->CopyResource(stg, g_plane[which]);

    D3D11_MAPPED_SUBRESOURCE m{};
    bool ok = false;
    if (SUCCEEDED(g_ctx->Map(stg, 0, D3D11_MAP_READ, 0, &m))) {
        for (int y = 0; y < g_ph; ++y) {
            std::memcpy(out + (size_t)y * g_pw * 4,
                        (const unsigned char*)m.pData + (size_t)y * m.RowPitch,
                        (size_t)g_pw * 16);
        }
        g_ctx->Unmap(stg, 0);
        ok = true;
    }
    stg->Release();
    if (ok) { if (pw) *pw = g_pw; if (ph) *ph = g_ph; }
    return ok;
}

#ifdef BEAUTY_TEST_HOOKS
// 只给台架用：改之前请先读 gpu_smooth.h 里为什么这个口子要放进 #ifdef。
// 设成 -1 恢复生产公式；任何 >= 0 的值都会直接顶替 growP（平面像素）。
void gpuSmoothSetGrowPForTest(int planePx) {
    std::lock_guard<std::mutex> lk(g_mtx);
    g_growPForTest = (planePx < 0) ? -1 : planePx;
}

int gpuSmoothGetGrowPForTest() {
    std::lock_guard<std::mutex> lk(g_mtx);
    return g_growPForTest;
}
#endif
