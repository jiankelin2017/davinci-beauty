# DaVinci Beauty —— DaVinci Resolve 美颜滤镜（OFX）

> 当前版本：**1.4.0.0** ｜ 许可证：GPL-2.0-only

达芬奇 Resolve 的 OFX 美颜插件：自研美颜引擎 + ONNX 人脸检测，支持 **GPU 加速**（磨皮、美形、色调走 D3D11，失败自动回落 CPU，效果一致）。插件 ID：`com.nama.davinci.beauty`（保持不变，历史工程无需重挂）。

## 1.4.0.0 更新重点

- **美形与跟踪**：人脸框/关键点防抖；新版 V 脸算法与强度饱和曲线；丢检速度外推、块匹配跟踪、歪头搜索、下巴变尖。
- **GPU 加速**：美形、色调（清晰/美白/红润）支持 D3D11 Compute；CPU/GPU 输出逐字节或容差一致。
- **问题修复**：V 脸嘴角外露/脸颊折痕、美白 100 时颈部与胸口矩形色块、亮眼无效。
- **性能优化**：磨皮 `smoothGain` 融合进 GPU 合成、GPU 传输并行拷贝、色调权重门控并行；1080p 全链 GPU 色调 6.17→3.65 ms，4K 21.00→12.87 ms（输出逐字节不变）。

## 下载与安装

**安装包**：[Releases v1.4.0.0](https://github.com/jiankelin2017/davinci-beauty/releases/tag/v1.4.0.0) 或仓库 [`dist/DaVinciBeauty_Setup_v1.4.0.0.exe`](dist/DaVinciBeauty_Setup_v1.4.0.0.exe)

1. 完全退出 DaVinci Resolve
2. 运行安装包（静默安装加 `/S`），或运行 `01_ofx插件源码\install.bat`
3. 重启 Resolve → `Effects Library > OpenFX > DaVinci Beauty`

装完自检：`04_验收工具\verify.bat`，期望 `PASS 34 / FAIL 0`。

安装 / 升级 / 回滚 / 配置开关：[docs/guides/guide-install.md](docs/guides/guide-install.md)

## 功能一览

- **磨皮**：双边 / 高斯 / 弱磨皮；人像 / 清晰 / 精细 / 轻磨皮模式
- **色调**：清晰、美白、红润
- **美形**：瘦脸、大眼、下巴、立体、亮眼、去眼袋、去法令纹、祛斑
- **细节**：锐化、全局锐化
- **检测**：ONNX YuNet 人脸检测 + 防抖/丢检跟踪（推理当前 CPU）

## 文档

- [docs/INDEX.md](docs/INDEX.md) — 全部文档与状态
- [docs/CHANGELOG.md](docs/CHANGELOG.md) — 版本变化
- [docs/reference/reference-performance.md](docs/reference/reference-performance.md) — 性能实测
- [docs/guides/guide-dev-workflow.md](docs/guides/guide-dev-workflow.md) — 编译与开发流程
- [docs/guides/guide-acceptance.md](docs/guides/guide-acceptance.md) — 验收判据
- [docs/guides/guide-package.md](docs/guides/guide-package.md) — 安装包 / 整合包

## 仓库结构

| 目录 | 内容 |
|---|---|
| `01_ofx插件源码\` | C++ 源码 + build/install 脚本 |
| `02_引擎资产\` | onnxruntime.dll + yunet.onnx（不入库） |
| `03_测试夹具\` | mock host、自测夹具 |
| `04_验收工具\` | acceptance / baseline / gpu_parity / bench_gpu / verify.bat |
| `05_安装包\` | NSIS 安装包构建脚本 |
| `dist\` | 当前版本安装包 + SHA256SUMS.txt |
| `docs\` | 文档体系 |

## 许可

**GPL-2.0-only**（GNU General Public License version 2，仅第 2 版），Copyright (C) 2026 DaVinci Beauty contributors。

随分发请保留 [`LICENSE`](LICENSE)、[`COPYRIGHT`](COPYRIGHT)、[`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md)、[`THIRD-PARTY-NOTICES-ONNXRUNTIME.txt`](THIRD-PARTY-NOTICES-ONNXRUNTIME.txt)。
