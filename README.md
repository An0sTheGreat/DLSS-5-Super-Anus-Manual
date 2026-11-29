# DLSS 5 Super Anus

An experimental 64-bit ReShade add-on that extends RenoDX DLSS with practical
DLSS 5 Neural Rendering controls, cost scaling, presets, DX11 compatibility,
and PNG screenshot pairs.

The current standalone release is **v1.1.5.35**. Download the loose `.addon64`
file from the [Releases](https://github.com/An0sTheGreat/DLSS-5-Super-Anus-Manual/releases)
page for manual installation.

> This is an unofficial community project. It is not affiliated with or
> endorsed by NVIDIA, RenoDX, ReShade, or any game developer.

> [!IMPORTANT]
> **You must supply your own `nvngx_dlss.dll` and `nvngx_dlssnr.dll`.** These
> NVIDIA runtime files are required but are not included or redistributed by
> this project. Obtain them from a legitimate game, driver, or software
> installation for which you have permission to use the files.
>
> On NVIDIA driver 617.42 use `nvngx_dlssnr.dll` 310.9.16 (RTX 50 series): every
> 310.8 build runs about 40x slower there with a much weaker neural result.

## Release channels

- This repository publishes the addon source and one loose
  `renodx-dlss5-super-anus.addon64` asset per release for manual installation.
- [`DLAssAss-5-Tool`](https://github.com/An0sTheGreat/DLAssAss-5-Tool)
  publishes the complete manager application with the matching validated addon.

Future releases update both repositories. See
[Release channels](docs/RELEASE_CHANNELS.md) for versions and checksums.

## Features

- One add-on containing the RenoDX DLSS interface and Neural Rendering controls.
- Neural Rendering resolution from 25% to 150%, staged behind an Apply button.
- Matched Residual and Direct Reconstruction modes.
- Adjustable neural transfer and color strength from 0–200%, plus reconstruction
  sharpness. Color defaults to 100%; values above 100% may oversaturate, produce
  out-of-gamut color, or strengthen haloing.
- Right-click any native RenoDX or custom Neural Rendering slider and choose
  **Reset** to restore only that slider to its authoritative default. Resolution
  returns to a staged 100% and still requires **Apply**.
- Encoding and Neural Detail and Colour values are saved independently per preset.
- Choose whether Neural Rendering starts enabled or disabled on the next launch.
- Chained Temporal History is the recommended/default multipass motion mode for
  new configurations; existing saved selections remain unchanged.
- Multipass edge protection offers preset-scoped strength, thickness, softness,
  inward/outward shift, and mask visualization for Pass 2 and later, plus a
  master switch that fully bypasses the masking path.
- Saved presets and rebindable controls.
- Automatic recovery when a game temporarily stops submitting a usable native
  DLSS input.
- Full controls for supported DX11 games without requiring the external
  DLSS 5 Bridge.
- Safe live DX11 multipass reduction by retaining same-generation working
  resources and valid host-owned native features while Neural Rendering remains active.
- Adaptive working-cache growth from 512 MiB to 1 GiB only when DXGI confirms
  sufficient safe VRAM headroom.
- Experimental native Vulkan post-DLSS Neural Rendering at 100% and one pass.
- F5 NR ON/OFF PNG pairs with SDR and HDR-aware capture modes.
- Bounded resource caching, GPU-fence retirement, and guarded recreation.

## Compatibility

| Runtime | Status | Notes |
| --- | --- | --- |
| DirectX 12 | Supported | Primary path; requires a compatible native DLSS SR/NR setup. |
| DirectX 11 | Experimental | Requires usable native DLSS inputs; the external DLSS 5 Bridge is not required. |
| Vulkan | Experimental | Native post-DLSS path; currently limited to 100% resolution and one NR pass. Unsupported settings preserve native output. |
| DirectX 9 / OpenGL | Not supported | No Neural Rendering backend is present. |

OptiScaler and the external DX11 Bridge are optional, not required. Games
without native DLSS inputs may need a separate DLSS feeder and motion-estimation
solution; those tools are not bundled here.

## Installation

1. Close the game.
2. Install a 64-bit ReShade build with add-on support.
3. Supply compatible copies of `nvngx_dlss.dll` and `nvngx_dlssnr.dll`; they are
   required and are not provided by this project.
4. Back up and remove any older or standalone version of this add-on.
5. Extract `renodx-dlss5-super-anus.addon64` beside the game's ReShade DLL, or
   into the add-on search directory configured by ReShade.
6. Do not stack the standalone DLSSNR Cost Scaler proxy or companion with this
   build. If one replaced NVIDIA's DLL, restore the genuine DLL first.
7. Launch the game and open the **RenoDX DLSS_A** tab.

See [Installation](docs/INSTALLATION.md) for upgrade and troubleshooting notes.

## Quick usage

- Start with **Matched Residual**, **75%**, transfer/color at **100%**, and
  sharpness at **0%**, then press **Apply**.
- At **100%**, the first pass uses the original Neural Rendering path. Later-pass
  motion can use recommended Chained Temporal History, reuse game motion, use
  zero motion, or use zero motion with a history reset.
- Lower values change the internal Neural Rendering workload only; they do not
  change the game's output resolution or its DLSS Super Resolution setting.
- Values above 100% supersample only the internal Neural Rendering evaluation,
  then reconstruct it to the game's unchanged output resolution.

Default controls:

| Key | Action |
| --- | --- |
| F5 | Capture an NR ON/OFF PNG pair |
| F6 | Toggle Neural Rendering |
| F7 | Cycle Preset 1 → 2 → 3 → 1 |
| = / + | Increase Neural Rendering pass count |
| - / _ | Decrease Neural Rendering pass count |

All five keys can be rebound in the existing Controls section. See
[Usage and configuration](docs/USAGE.md) for every setting and capture behavior.

## Known limitations

- Compatibility varies by game, DLSS integration, driver, and ReShade build.
- Lower Neural Rendering resolution necessarily reduces neural detail.
- Values above 100% increase GPU workload and working-texture memory use.
- Performance gains must be measured in-game; reconstruction and snapshot work
  have their own cost.
- HDR screenshots are SDR-rendered PNGs intended to resemble the displayed
  image, not lossless HDR masters.
- Frame-generation observations in the tests do not certify generated frames.
- DX11 Present-hook motion-related flickering remains under investigation.

## Source and development

The repository includes the add-on source, shaders, focused tests, fixtures,
patch/build tools, and development scripts. Large SDK/runtime payloads, local
reverse-engineering databases, generated objects, test logs, and release
binaries are intentionally excluded from Git.

The current implementation notes and validation record are in
[Cost Scaler v1](docs/NR_COST_SCALER_1.md). Build scripts are Windows developer
harnesses and expect Visual Studio Build Tools, the Windows SDK, ReShade headers,
Dear ImGui headers, the NVIDIA NGX/DLSS SDK, and MinHook. See
[Building](docs/BUILDING.md) and the [scripts index](scripts/README.md).

## Credits and licensing

- [RenoDX](https://github.com/clshortfuse/renodx) by Carlos Lopez Jr.
- [DLSSNR Cost Scaler](https://github.com/xenmods/DLSSNR-Cost-Scaler) by xen.
- [MinHook](https://github.com/TsudaKageyu/minhook) by Tsuda Kageyu and contributors.
- [ReShade](https://github.com/crosire/reshade) by crosire and contributors.

No project-wide license has been declared for original modifications. Included
third-party material remains subject to its respective license; see
[Third-party notices](THIRD_PARTY_NOTICES.md) and the `licenses` directory.
