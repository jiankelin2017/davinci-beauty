# DaVinci Beauty —— DaVinci Resolve 美颜滤镜（OFX）

> 当前构建：**1.4.0.0（2027-01-01）** ｜ 状态：Active ｜ 最后更新：2027-01-01 ｜ 维护人：DaVinci Beauty 贡献者
> 文档总表：`docs/INDEX.md` ｜ 版本变化：`docs/CHANGELOG.md`

达芬奇 Resolve 的 OFX 美颜插件。**自研纯 CPU 美颜引擎**（移植自旧版引擎 3.1.x）+ **ONNX 人脸检测**（当前 bundle 的 `onnxruntime.dll` 为 CPU 构建，检测实际走 CPU；磨皮/美形/色调另有 D3D11 GPU 路径，锁冲突或失败时自动回落 CPU，效果一致）。插件 ID：`com.nama.davinci.beauty`（不要改，改了历史工程里已挂的效果会失效）。

**1.4.0.0 融合 Mac 1.3.6.0 的两项真实改动 + OBS 3.3.12 丢检跟踪 P0 项 + Windows GPU 美形**：① 人脸框/关键点 EMA 防抖（`stabilizeFaces`）；② 重写 V 脸液化 `warpFace`（新算法默认启用；强度映射为饱和曲线，低档斜率 2.8×、满档封顶 1.2×，`BEAUTY_WARP_CAP` 可调上限，`BEAUTY_WARP_ALGO=old` 可回退旧算法）；③ 丢检速度外推、32×32 块匹配跟踪、歪头 roll 搜索、下巴变尖；④ 新算法美形走 D3D11 Compute Shader（与 CPU 版几乎逐像素一致：shape 用例 1~2 个像素差 1 LSB；自测强制 CPU 保证基线可复现）；⑤ 色调（清晰/美白/红润）走 D3D11 Compute Shader，与 CPU **逐字节一致**（默认 auto，`BEAUTY_GPU_TONE=off` 可关；自测默认强制 CPU）。**GPU 掩码 / 局部细节（region/detail）仍是 CPU**（M3 剩余项：bundle 的 `onnxruntime.dll` 为 CPU 构建、无 DirectML EP 导出，需替换运行时后才可能启用 GPU 推理）。同版修复：诊断计数器原子化、GPU 纹理池上限/收缩、GPU 设备锁改 `try_lock` 冲突回落 CPU、掩码构建互斥修多实例并发检测竞争（偶发 21/23 已定性修复）。第三轮修复用户真机截图三项：V 脸保护窗公式写反导致嘴角留在轮廓外/脸颊折痕（CPU+GPU 同步改）；美白 100 时脖子掩码中心非肤色退回固定矩形导致颈部/胸口矩形未美白色块（改为整行肤色连续段）；亮眼增益被肤色掩码抵消（新增亮眼椭圆绕过掩码 + 亮度/彩度门控，增益 12→16）。第四轮性能优化（像素逐字节不变）：GPU 磨皮把 `smoothGain` 融合进合成着色器（跳过整帧 CPU 后处理），GPU 传输的 CPU 侧上传/补齐/回读改为持久线程池按行并行拷贝，色调权重门控并行化；1080p 全链 GPU 色调 6.17→3.65 ms、4K 全链 21.00→12.87 ms（`bench_gpu.py`，噪声约 5~15%）。细节见 `docs/CHANGELOG.md` 与 `docs/reference/reference-performance.md` §5.5/§5.6。

## 快速开始

```
1. 完全退出 DaVinci Resolve
2. 01_ofx插件源码\install.bat
   （也可双击发布安装包 dist\DaVinciBeauty_Setup_v1.4.0.0.exe；静默安装加 /S）
3. 重启 Resolve → Effects Library > OpenFX > DaVinci Beauty
```

装完自检：`04_验收工具\verify.bat`，期望 `PASS 34 / FAIL 0`。
安装 / 升级 / 回滚 / 配置开关 / 常见问题：`docs/guides/guide-install.md`。

**获取安装包**：使用项目发布渠道提供的安装包，或从当前仓库的 `dist\` 目录获取（安装见 `docs/guides/guide-install.md`）。

## 文档在哪

| 想知道 | 看这里 |
|---|---|
| 全部文档与状态 | `docs/INDEX.md` |
| 每个版本用户能看出来什么 | `docs/CHANGELOG.md` |
| 怎么装、怎么退 | `docs/guides/guide-install.md` |
| 怎么改代码、发版流程 | `docs/guides/guide-dev-workflow.md` |
| 怎么验收、判据是什么 | `docs/guides/guide-acceptance.md` |
| 怎么出安装包 | `docs/guides/guide-package.md` |
| 架构、关键事实、排错 | `docs/reference/reference-architecture.md` |
| 性能实测、被证伪的猜想 | `docs/reference/reference-performance.md` |
| 当时的完整过程 | `docs/history/history-progress-1x.md` |

## 目录形态

```
01_ofx插件源码\   C++ 源码 + build.ps1 / build.bat / install.bat
02_引擎资产\      onnxruntime.dll + yunet.onnx（不入库，从交付包或已装机 bundle 取回）
03_测试夹具\      mock host、自测链路、探针脚本（运行记录见 RUNS.md）
04_验收工具\      acceptance.py / baseline.py / gpu_parity.py / edge_regression.py / bench_gpu.py / verify.bat / package.py
05_安装包\        NSIS 构建脚本（build_nsis.py）
dist\             发布产物：当前版本安装包 + SHA256SUMS.txt（唯一入库的 exe）
docs\             文档体系（总表见 docs/INDEX.md）
LICENSE / COPYRIGHT / THIRD-PARTY-NOTICES.md / THIRD-PARTY-NOTICES-ONNXRUNTIME.txt   许可、版权与第三方声明
FILELIST.txt      已跟踪文件的 sha256 清单（gen_filelist.py 生成）
```

`安装说明.txt` 由 `package.py` 在**包内**生成，仓库里不留副本 —— 留一份就一定会过期。
**仓库里没有**：推理运行时与模型副本、构建中间产物（`out/ obj/ bundle/ 05_安装包/build/`）、本地归档 `_archive/`。`dist\` 只放**当前版本**的发布安装包，历史版本另行归档；`.gitignore` 对此开了白名单（`!dist/*.exe`），别把它当构建输出目录用。
`package.py` 有防呆：目标目录 == 本仓库时直接拒绝，避免把 `.git` 哈希进清单或 `--force` 删库重来。

## 引擎与硬件

引擎已从早期外部引擎整体替换为自研 CoreEngine，公开接口不变，宿主层（`ofx_plugin.cpp`）无需改动。人脸推理预留了 GPU 加速接口（需把 `onnxruntime.dll` 换成带 DirectML EP 的构建版才启用；当前 bundle 的 CPU 版无 `OrtSessionOptionsAppendExecutionProvider_DirectML` 导出，实际仍走 CPU）；磨皮、美形、色调各有 D3D11 compute 管线（锁冲突/失败回落 CPU），见 `docs/design/design-gpu-smooth.md` 与 `docs/CHANGELOG.md`。

## 恢复方法

仓库是源码状态的唯一可信来源。换机器或误删后：

1. clone 本仓库（代码、脚本、文档、测试夹具都在）；
2. 从交付包或已装机 bundle 取回 `onnxruntime.dll` 与 `yunet.onnx`，放进 `02_引擎资产\`；
3. 跑 `01_ofx插件源码\build.bat` 重编译，再 `install.bat` 装机；
4. `04_验收工具\verify.bat` 复核 34 项。

## 许可（License）

本项目以 **GNU General Public License version 2（仅第 2 版，GPL-2.0-only）** 发布，Copyright (C) 2026 DaVinci Beauty contributors。

- 版权与授权声明：根目录 [`COPYRIGHT`](COPYRIGHT)
- 许可全文（GPL v2 原文，未作任何修改）：[`LICENSE`](LICENSE)
- 第三方组件许可声明：[`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md)
- ONNX Runtime 官方第三方依赖声明：[`THIRD-PARTY-NOTICES-ONNXRUNTIME.txt`](THIRD-PARTY-NOTICES-ONNXRUNTIME.txt)
- 每个源文件首行都有 `SPDX-License-Identifier: GPL-2.0-only`，机器可识别

三点需要说清楚：

1. **「仅第 2 版」不是笔误**。声明里没有 "or (at your option) any later version"，所以下游不能自行按 GPLv3 使用。将来要改成「或更高版本」，只需改 `COPYRIGHT` 里那一句，`LICENSE` 正文一个字都不用动 —— GPL 第 2 版明文禁止修改许可证文本，所以版权声明全部放在 `COPYRIGHT`，不往 `LICENSE` 里插。
2. **GPL-2.0 与 Apache-2.0 不兼容**，与 MIT、BSD-3-Clause 兼容。现有三个第三方组件都是 MIT/BSD-3，所以这个组合成立；将来若引入 Apache-2.0 组件（例如某个模型仓库的 `models/` 目录），整个授权结构必须重做。
3. **MIT 上游只在合规文件里标注，不散落在注释中**。随包分发的第三方组件（ONNX Runtime、YuNet、OpenFX）版权行与许可全文集中在 `THIRD-PARTY-NOTICES.md`，ONNX Runtime 官方的第三方依赖声明全文另存为 `THIRD-PARTY-NOTICES-ONNXRUNTIME.txt`；仅公式参考、未分发代码或二进制的上游不列具名出处。
