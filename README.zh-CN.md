<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/ame-logo-dark.svg">
    <source media="(prefers-color-scheme: light)" srcset="assets/ame-logo.svg">
    <img src="assets/ame-logo.svg" alt="AME." width="480">
  </picture>
</p>

# AMExclusive

### Make Apple Music on Windows a “Pro” Hi-Fi Player

<p align="left">
  <a href="https://ko-fi.com/J1F02AL174"><img src="https://ko-fi.com/img/githubbutton_sm.svg" alt="ko-fi"></a>
</p>

[English](README.md)

[官网](https://amexclusive.tgwgroup.ltd/zh/) · [使用文档](https://amexclusive.tgwgroup.ltd/zh/docs/) · [技术文章](https://tgwgroup.ltd/2026/11/11/about-amexclusive/) · [支持开发者](https://tgwgroup.ltd/2025/10/19/support-me/)

## 描述

AMExclusive（AME）是一个专为 Windows 版 Apple Music 设计的开源项目，旨在为 Apple Music 提供 WASAPI 独占音频输出以及强制最高音频规格输出的能力，并以此将 Apple Music 优化为一款在受支持硬件与配置下可实现 bit-perfect 输出的“专业”Hi-Fi 音乐播放器。

## 开发与测试环境

- Windows 11 x64
- Windows 版 Apple Music 文件版本 `1.6.4.90`
- 已验证包/框架版本 `1.1540.23042.0` x64
- Windows 版 Apple Music 文件版本 `1.7.0.155`
- 已验证包/框架版本 `1.1792.39682.0` x64
- Windows 版 Apple Music 文件版本 `1.7.3.57`
- 已验证包/框架版本 `1.1795.14598.0` x64
- Windows 版 Apple Music 文件版本 `1.7.3.59`
- 已验证包/框架版本 `1.1795.15106.0` x64

从 `1.93` 起，AMExclusive 不再内嵌逐版本维护的私有地址偏移表或硬编码 WinRT IID，而是运行时从已安装的 `.winmd` 动态解析 `AMP.Services` 元数据，并通过安装期行为自检验证纯命名导出音质锁；但在未来 Apple Music 版本上的兼容性仍取决于苹果保留对应命名导出与元数据契约。

## 特性

1. **WASAPI 独占输出**  
   以独占模式直接向所选 DAC 或其他 Windows 播放设备提交音频，绕过常规共享模式下的 Windows 音频混音路径。

2. **强制最高音频规格**  
   去除 Apple Music 原生“低带宽自动降低音频规格”的逻辑，在最高可用无损规格尚未就绪时继续加载等待，而不是自动回退到更低音频规格。

3. **Bit-perfect 输出**  
   在受支持的播放路径中保持源音频规格，并将整数 PCM 直接提交给 WASAPI；当音源、输出设备与目标格式匹配时，可实现 bit-perfect 播放。

4. **可选采样率与位深转换以兼容设备**

   开启兼容开关后，先尝试原采样率的无损输出；设备不支持时，允许升／降采样、位深转换及 float32 输出，保留 WASAPI 独占和现有音质锁定。例如，44.1 kHz/24-bit 和 96 kHz/24-bit 音源都可转换至仅支持 48 kHz/16-bit 的设备。每个输出格式都必须通过驱动的独占支持检查与初始化，不回退到共享模式。探测覆盖常见整数容器、float32、WAVEFORMATEX／EXTENSIBLE 格式声明；设备的混音采样率也会作为候选，不能直接当作独占支持的证据。

   在 44.1 kHz 及以上（音源更低时以原采样率为准），优先保留音源精度，再尝试 float32／24-bit、16-bit；同一精度组先原采样率，再从最近的更高采样率尝试，最后从高到低尝试更低采样率。更低带宽的输出作为最后选择。升采样使用带限插值抑制频谱镜像，降采样抑制混叠；降低位深使用 TPDF 抖动和饱和舍入。兼容模式也允许本地 int32 音频通过 Apple 解码后的 float32 数据播放，不宣称恢复原始 int32 的 bit-perfect。转换后的输出会明确标注。关闭开关时保留现有无损格式策略与 PCM 路径。

## 推荐设置

在 Apple Music 的 **设置 > 播放** 中：

- 关闭 **交叉渐入渐出**。
- 关闭 **声音增强器**。
- 关闭 **音量平衡**。
- 开启 **无损音频**。
- 将无损音频下方的两项音频规格均设为 **高解析度无损（ALAC）**。
- 关闭 **杜比全景声**。
- 开启 **独占模式**。
- 在 **独占输出设备（DAC）** 中选择播放设备，或保留 **自动（跟随 Apple Music）**。选择会立即保存，在下次打开音频流时生效。播放中可切换歌曲或拖动当前歌曲的进度条来启用新设备。Windows 默认设备和共享模式的输出不受影响。
- 插拔 DAC 后点击 **刷新** 更新列表。如果所选设备不可用，独占播放会停止。重新连接设备后重试歌曲，或改选其他设备。
- 在 **硬件缓冲区** 中输入 `1`–`100` 毫秒的整数并点击 **确定**。该数值会在下一首歌曲打开独占输出时应用。默认值为 `20` 毫秒，遇到播放问题时可尝试增加数值。
- 如果驱动报告支持某个格式，播放却异常，可分别为 **16bit 歌曲** 和 **24bit 歌曲** 覆写输出位深。输入“有效位数/容器位数”（例如 `24/32`）并点击 **确定**，留空并确定可恢复自动选择。有效位数不能低于歌曲位深。设置从下次打开歌曲起生效，对所有设备适用。兼容模式仍可调整采样率，但会保留指定的位深组合。
- 设备无法播放原规格时，可开启 **设备不支持原规格时允许兼容格式转换**，下次打开歌曲时生效。
- 关闭 **空间音效**。

使用独立 DAC 和放大器时，将 Apple Music 应用内音量、Windows 输出音量和 DAC 输出音量保持在最大值，只通过放大器调整实际播放音量。使用 DAC/AMP 一体机时，将 Apple Music 应用内音量和 Windows 输出音量保持在最大值，通过 DAC/AMP 一体机的硬件音量控制调整实际播放音量。首次应用这些设置前，请先降低放大器或 DAC/AMP 一体机的硬件音量，避免突然出现过高声压。

## 编译与安装

### 使用 GitHub Actions 编译

1. 打开 [Actions → Build Setup](https://github.com/AntiOblivionis/AMExclusive/actions/workflows/build-setup.yml)。编译自己的修改时，先 Fork 仓库，并在自己的仓库中启用 Actions。
2. 点击 **Run workflow**，选择分支并运行。
3. 成功后，在该次运行的 **Artifacts** 中下载 **AMExclusive-Setup-x64**，解压得到 `AMExclusive-Setup.exe`。

工作流仅手动触发，编译 Windows x64 Release 并检查安装器内嵌文件，不自动发布 Release。构建机不需要安装 Apple Music：工作流会从 NuGet 下载固定版本的 Microsoft Windows App SDK / WinUI 元数据包，并在编译前使用固定 SHA-256 校验 `Microsoft.UI.Xaml.winmd`。安装 AMExclusive 的电脑仍需安装 Apple Music。构建产物保留 14 天，下载需登录 GitHub。

### 本地编译

从源码编译需要 Visual Studio 2022 或更新版本的 MSVC Build Tools、Windows 11 SDK、CMake 3.24 或更新版本和 PowerShell。默认情况下，构建脚本会从本机安装的 Windows 版 Apple Music 中读取所需 WinUI 元数据：

```powershell
cd mod
.\scripts\Build-Mod.ps1 -Configuration Release
```

构建机没有安装 Apple Music 时，也可以先准备独立元数据目录再编译：

```powershell
cd mod
.\scripts\Get-WinUIMetadata.ps1 -OutputDirectory .\build\winui-metadata
.\scripts\Build-Mod.ps1 -Configuration Release -WinUIMetadataDirectory .\build\winui-metadata
```

安装器输出位置：

```text
mod\build\dist\AMExclusive-Setup.exe
```

安装或升级时，运行 `AMExclusive-Setup.exe` 并选择 `1`。随后打开 Apple Music，进入 **设置 > 播放**，开启 **独占模式**。

卸载时，运行同一个 Setup 并选择 `2`，或在 **Windows 设置 > 应用 > 已安装的应用** 中卸载 **AMExclusive**。

## Code signing policy

AMExclusive 的音频处理、组件间通信和诊断日志均在本机完成，程序本身不会发起网络连接。签名职责和隐私说明见 [代码签名政策](README.md#code-signing-policy)。

## 致谢

感谢 [LINUX DO 社区](https://linux.do/) 在项目开发与测试过程中提供的交流、支持与反馈。

本项目使用了以下开源项目：

- [MinHook](https://github.com/TsudaKageyu/minhook) — 提供 Windows x64/x86 API Hook 基础能力。
- [rigtorp/SPSCQueue](https://github.com/rigtorp/SPSCQueue) — 提供音频实时路径使用的单生产者、单消费者有界队列。

感谢上述项目及其贡献者。完整版本、版权和许可证信息见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。

## 协议与声明

项目自行编写的源码使用 [MIT License](LICENSE)。第三方组件继续遵循其各自的上游许可证，详见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。

AMExclusive 是一个独立且非官方的开源项目，与 Apple Inc. 没有任何关联，也未获得其许可或背书。Apple Music 是 Apple Inc. 的商标。

本项目不保证在不同软件、硬件、驱动程序或音频设备条件下能够正常运行。使用本项目可能造成不可预知的后果，使用者应自行承担相关风险。

本项目不分发 Apple 软件、Apple 二进制文件、解密后的媒体或 DRM-free 参考文件，也不提供用于绕过 DRM 保护的功能。
