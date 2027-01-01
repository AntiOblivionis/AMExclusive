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

[中文](README.zh-CN.md)

[Website](https://amexclusive.tgwgroup.ltd/en/) · [Documentation](https://amexclusive.tgwgroup.ltd/en/docs/) · [Technical article (Chinese)](https://tgwgroup.ltd/2026/11/11/about-amexclusive/) · [Support the developer](https://tgwgroup.ltd/2025/10/19/support-me/)

## Description

AMExclusive (AME) is an open-source project designed specifically for Apple Music on Windows. It adds WASAPI exclusive audio output and forces Apple Music to use the highest available audio quality, with the goal of turning Apple Music into a more capable Hi-Fi player that can achieve bit-perfect output on supported hardware and configurations.

## Development and Test Environment

- Windows 11 x64
- Apple Music for Windows file version `1.6.4.90`
- Verified package/framework build `1.1540.23042.0` x64
- Apple Music for Windows file version `1.7.0.155`
- Verified package/framework build `1.1792.39682.0` x64
- Apple Music for Windows file version `1.7.3.57`
- Verified package/framework build `1.1795.14598.0` x64
- Apple Music for Windows file version `1.7.3.59`
- Verified package/framework build `1.1795.15106.0` x64

Starting from `1.93`, AMExclusive no longer embeds per-version Apple private offset tables or hardcoded WinRT IIDs; it resolves `AMP.Services` metadata from the installed `.winmd` at runtime and verifies the named-export CoreMedia quality lock with an install-time behavioral self-test. Behavior on future Apple Music releases still depends on Apple keeping those named exports and metadata contracts intact.

## Features

1. **WASAPI exclusive output**  
   Sends audio directly to the selected Windows output device in exclusive mode, avoiding the normal shared-mode Windows audio mixing path.

2. **Forced highest audio quality**  
   Removes Apple Music's native low-bandwidth quality downgrade behavior and keeps waiting for the highest available lossless stream instead of automatically falling back to a lower audio specification.

3. **Bit-perfect output**  
   Preserves the source sample format through the supported playback path and submits integer PCM directly to WASAPI, allowing bit-perfect playback when the source, device, and supported output format match.

4. **Optional sample-rate and bit-depth conversion for device compatibility**

   The optional compatibility switch first tries lossless output at the original rate, then permits up/downsampling, bit-depth conversion and float32 output while retaining WASAPI exclusive output and the existing quality lock. For example, both 44.1 kHz/24-bit and 96 kHz/24-bit sources can use a 48 kHz/16-bit-only endpoint. Each output format must pass the driver's exclusive support check and initialization; shared-mode output is never a fallback. The probe includes common integer containers, float32, alternate WAVEFORMATEX/EXTENSIBLE declarations and the device's mix rate as a candidate only.

   Among rates at or above 44.1 kHz (or the source rate if lower), source precision is preferred, then float32/24-bit, then 16-bit. Within each precision group, try the original rate, the nearest higher rates, then descending lower rates. Lower-bandwidth outputs are the last resort. Upsampling uses a band-limited interpolation filter to suppress spectral images; downsampling suppresses aliasing. Depth reduction uses TPDF dither and saturating rounding. Compatibility mode also accepts local int32 audio through Apple's decoded float32 stream without claiming original int32 bit-perfect recovery. Converted output is labelled explicitly. With the switch off, the existing lossless format policy and PCM path are unchanged.

## Recommended Settings

In Apple Music, open **Settings > Playback** and use the following settings:

- Turn **Crossfade** off.
- Turn **Sound Enhancer** off.
- Turn **Sound Check** off.
- Turn **Lossless Audio** on.
- Set both audio-quality selectors below Lossless Audio to **Hi-Res Lossless (ALAC)**.
- Turn **Dolby Atmos** off.
- Turn **Exclusive Mode** on.
- Under **Exclusive output device (DAC)**, select a Windows playback device or leave **Automatic (follow Apple Music)** selected. Your choice is saved immediately and takes effect the next time the audio stream opens, including when you seek within a track or switch tracks. This leaves the Windows default and shared playback unchanged.
- Select **Refresh** after connecting or disconnecting a DAC. If the saved device is unavailable, exclusive playback stops. Reconnect it and retry the song, or select another device.
- Enter an integer from `1` through `100` milliseconds in **Hardware buffer** field and select **Apply**. The setting is used when exclusive output opens for the next song. The default is `20` ms; try a higher value if encountering playback problems.
- If a driver accepts a format but playback sounds wrong, use the **16-bit** or **24-bit song output depth override**. Enter valid bits/container bits (e.g. `24/32`) and select **Apply**. Clear the field and select **Apply** to restore automatic selection. Valid bits must be at least the song’s bit depth. Overrides apply to all devices from the next song onward. Compatibility mode can still change the sample rate while retaining the selected bit depths.
- Enable **Allow compatible format conversion for unsupported formats** if your device cannot play the original format. The setting applies when the next song opens.
- Turn **Spatial sound** off.

With a separate DAC and amplifier, keep the Apple Music app volume, Windows output volume, and DAC output volume at maximum, and adjust listening volume only on the amplifier. With an integrated DAC/amp, keep the Apple Music app volume and Windows output volume at maximum, and adjust listening volume using the DAC/amp hardware control. Before applying these settings for the first time, lower the amplifier or DAC/amp hardware volume to avoid an unexpectedly high sound level.

## Build and Install

### Build with GitHub Actions

1. Open [Actions → Build Setup](https://github.com/AntiOblivionis/AMExclusive/actions/workflows/build-setup.yml). To build your own changes, fork the repository and enable Actions in your fork first.
2. Select **Run workflow**, choose the branch, and run it.
3. When the run succeeds, download **AMExclusive-Setup-x64** from **Artifacts** and unzip it to obtain `AMExclusive-Setup.exe`.

The workflow runs only when manually triggered. It builds Windows x64 Release and checks the embedded installer payload; it does not publish a GitHub Release. No Apple Music installation is needed on the runner: it downloads pinned Microsoft Windows App SDK / WinUI metadata packages from NuGet and verifies `Microsoft.UI.Xaml.winmd` against a pinned SHA-256 before building. Apple Music is still required on the PC where you install AMExclusive. Artifacts are retained for 14 days; downloading them requires signing in to GitHub.

### Build locally

To build from source, install Visual Studio 2022 or newer MSVC Build Tools, a Windows 11 SDK, CMake 3.24 or newer, and PowerShell. By default, the build script reads the required WinUI metadata from the locally installed Apple Music package:

```powershell
cd mod
.\scripts\Build-Mod.ps1 -Configuration Release
```

Apple Music does not need to be installed on the build machine if you provide standalone metadata instead:

```powershell
cd mod
.\scripts\Get-WinUIMetadata.ps1 -OutputDirectory .\build\winui-metadata
.\scripts\Build-Mod.ps1 -Configuration Release -WinUIMetadataDirectory .\build\winui-metadata
```

The installer will be generated at:

```text
mod\build\dist\AMExclusive-Setup.exe
```

To install or upgrade, run `AMExclusive-Setup.exe` and choose `1`. Then open Apple Music, go to **Settings > Playback**, and enable **Exclusive mode**.

To uninstall, run the same setup and choose `2`, or uninstall **AMExclusive** from **Windows Settings > Apps > Installed apps**.

## Code signing policy

This policy applies to AMExclusive releases signed through the SignPath Foundation program. Each release identifies the signing status of its installer.

Free code signing provided by [SignPath.io](https://signpath.io/), certificate by [SignPath Foundation](https://signpath.org/).

- Committer and reviewer — [AntiOblivionis](https://github.com/AntiOblivionis)
- Signing approver — [AntiOblivionis](https://github.com/AntiOblivionis)

AMExclusive operates locally and does not initiate network connections. Audio processing, communication between AMExclusive components, and diagnostic logging all take place on the device. Apple Music's own data handling is covered by the [Apple Privacy Policy](https://www.apple.com/legal/privacy/).

## Acknowledgements

Thanks to the [LINUX DO community](https://linux.do/) for the discussion, support, and feedback provided during the development and testing of this project.

This project uses the following open-source projects:

- [MinHook](https://github.com/TsudaKageyu/minhook) — provides the Windows x64/x86 API hooking foundation.
- [rigtorp/SPSCQueue](https://github.com/rigtorp/SPSCQueue) — provides the bounded single-producer, single-consumer queue used on the real-time audio path.

Thanks to these projects and their contributors. Complete version, copyright, and license information is available in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## License and Disclaimer

Project-authored source code is released under the [MIT License](LICENSE). Third-party components retain their respective upstream licenses; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

AMExclusive is an independent and unofficial open-source project. It is not affiliated with, endorsed by, or licensed by Apple Inc. Apple Music is a trademark of Apple Inc.

This project is not guaranteed to operate correctly across different software, hardware, driver, or audio-device configurations. Its use may cause unforeseen consequences, and users assume the associated risks.

This project does not distribute Apple software, Apple binaries, decrypted media, or DRM-free reference files, and it does not provide functionality intended to bypass DRM protection.
