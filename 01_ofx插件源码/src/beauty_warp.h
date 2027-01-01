// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 DaVinci Beauty contributors
#pragma once
// ---------------------------------------------------------------------------
// beauty_warp —— 美形三项的几何变形（瘦脸 / 大眼 / 下巴）
//
// 与前面十个效果的根本区别：那十项都是**逐像素颜色变换**（查表、混合、
// 局部椭圆增益），输出像素位置与输入一一对应；这三项改的是**像素位置**，
// 必须做「反向映射 + 重采样」，因此单独成模块、单独在管线末端跑一趟。
//
// 为什么用反向映射：正向映射（把源像素推到目标位置）会在目标画布上留下
// 空洞，得再补洞；反向映射对每个输出像素问「你该从哪来」，天然无空洞、
// 且天然可并行。代价是每个像素要做一次双线性采样（4 次读 + 4 次乘加）。
//
// 精度边界（必须写清楚，别让人误以为是网格变形）：
//   我们只有 YuNet 的 **5 个关键点**（左右眼、鼻尖、左右嘴角）+ 人脸框，
//   没有 106/468 点稠密网格。所以这三项是**解析位移场近似**：
//     · 大眼 = 以眼心为中心的径向放大，衰减用 (1−r²)²
//     · 瘦脸 = 向面中线的水平压缩，权重 = 垂直高斯 × 侧向 smoothstep
//     · 下巴 = 下半脸相对嘴线的纵向压缩，中线强、两侧弱
//   形状方向是对的，但做不到稠密网格变形那种「沿真实轮廓贴合」的精度 ——
//   网格变形能保住下颌骨的转折，解析场只能给出平滑的鼓包。
// ---------------------------------------------------------------------------

#include <vector>

#include "beauty_face.h"

namespace beautycore {

// 三项强度，都是 0..1（面板 0..100 除以 100）。
struct WarpParams {
    float thin = 0.0f;   // 瘦脸
    float eye = 0.0f;    // 大眼
    float chin = 0.0f;   // 下巴
};

// 就地修改 rgba（RGBA8，紧凑 stride = w*4）里属于这张脸的那一块。
//
// 只处理「人脸框外扩 30%×宽 / 18%×高」的 ROI：三项的位移权重都在 ROI
// 边界归零，所以 ROI 内外的像素不会出现错位接缝。
// scratch 是调用方持有的复用缓冲（避免每帧 malloc），函数内部按需扩容。
//
// flipY（v3.0.5，必须与 detect() 收到的一致）：源缓冲第 0 行是不是画面
// **最下面**一行。OFX/Resolve 是 true。三项里「上/下」是有语义的
// （嘴线在眼线之下、下巴在嘴线之下），方向搞反会让瘦脸压到眉眼、
// 下巴压到发际线 —— 而大眼是径向各向同性，反了也看不出来。
//
// 三项全 0 或脸框太小（< 8px）时直接返回，逐字节不动。
void warpFace(unsigned char* rgba, int w, int h, const FaceBox& f,
              const WarpParams& p, std::vector<unsigned char>& scratch,
              bool flipY = true);

// ---- 1.4.0.0：新算法的几何/强度计划（CPU 与 GPU 共用）-------------------
// M3：GPU warp 的 compute shader 需要与 CPU 完全相同的几何量，因此把
// 眼/嘴/鼻关键点解析、旋转基、局部高度 L、ROI、强度放大系数统一算进
// 这个纯 POD 结构；CPU 路径与 D3D11 常量缓冲都只读它，避免两套公式漂移。
struct WarpPlan {
    int x0 = 0, y0 = 0, rw = 0, rh = 0;
    float sgn = 1.0f, cosA = 1.0f, sinA = 0.0f;
    float cx = 0;
    float eyeRx = 0, eyeRy = 0, eyeLx = 0, eyeLy = 0, eyeMidX = 0, eyeMidY = 0;
    float eyeR2 = 0, eyeAmp = 0;
    int doEye = 0, doThin = 0, doChin = 0, chinSharp = 0;
    float fw = 0, halfW = 0, L = 0;
    float mouthCX = 0, mouthCY = 0, mouthHalfW = 0, uMouth = 0, yaw = 0, pitch = 0, bias = 0;
    float chinCurve = 0, thinAmpBase = 0, chinAmpBase = 0;
    float norm1 = 0, norm2 = 0, mouthDenX = 0, mouthDenY = 0, edgeMx = 0, edgeMy = 0;
    float thinS = 0, chinS = 0;
};

// 当前是否走新算法（BEAUTY_WARP_ALGO=old / ini warp_algo=old 时返回 false）。
bool warpAlgoIsNew();

// 由脸框 + 强度 + 画面宽高构造计划；脸太小或 ROI 无效返回 false。
bool buildWarpPlan(const FaceBox& f, const WarpParams& p, int frameW, int frameH,
                   bool flipY, WarpPlan& out);

}  // namespace beautycore
