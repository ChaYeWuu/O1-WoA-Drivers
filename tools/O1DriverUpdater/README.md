# O1 驱动更新工具（O1DriverUpdater）

面向 **小米玄戒 XRING O1 Windows 11 ARM64** 设备（小米平板 7 Ultra `jinghu` / 小米 15S Pro `dijun` / 小米平板 7S Pro `violin`）的独立原生驱动更新工具（单文件 EXE，零运行时依赖）。

## 核心功能

1. **上游 Release 一键拉取**：
   - 直连或通过可自定义镜像前缀从 [`ayyy7128/O1-WoA-Drivers`](https://github.com/ayyy7128/O1-WoA-Drivers/releases) 拉取最新正式版 / 预发布版驱动包。
   - 自动下载并比对 Release `SHA256SUMS.txt` / GitHub Asset Digest，支持本地缓存复用与断点取消。
2. **本地驱动包导入 & 拖放**：
   - 支持点击导入或直接将本地 `O1-WoA-DriverPack-*.zip` 拖放进窗口。
3. **严格遵循 `o1_woa_driverpack_v1` 规范与安全红线**：
   - 全量逐文件校验 `SHA256SUMS.txt`，防止残包或路径穿越。
   - **红线 6 硬拦截**：严禁包内包含或覆写任何 `storufs.sys`，完整保护本机动态补丁版存储驱动。
   - 按本机 SMBIOS / ACPI 自动识别机型，过滤全机型通用包与单机型包。
4. **智能在线热更新**：
   - 自动扫描本机 `oem*.inf` 版本，直观对比「本机版本 vs 驱动包版本」（标记 `可升级` / `未安装` / `已是同版` / `需清理降级`）。
   - 支持全选或按需单选驱动安装；遇到降级（如 `o1disp 2.5.0.3 → 1.0.0.8`）或 `o1audio` 时自动清理旧版 `oem*.inf` 后干净重装。
   - **合规闭源固件自动保全**：自动从本机 `System32\drivers\`、`C:\O1DriversPack\firmware\`、`C:\Windows\O1Drivers\o1audio\fw\` 补齐 INF 依赖固件；缺失的外部 `.bin` 在临时 INF 安全跳过并给出提示，避免 `pnputil Error 2`。
   - `o1dpu.sys` / 被占用的 Mesa GPU 运行时 DLL 支持备份 + 重启时原子替换（`MoveFileExW`），并刷新 Vulkan ICD 与 OpenGL 注册表。
   - 在线注册表导入严格过滤 `storufs` / `DriverDatabase` / `OOBE` 等离线装机专用键。

## 构建产物

- `dist/release/O1DriverUpdater-v1.0.0-arm64.exe`：**玄戒 O1 设备端运行（原生 ARM64，推荐）**
- `dist/release/O1DriverUpdater-v1.0.0-x64.exe`：普通 x64 电脑预览/调试用
