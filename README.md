# DX11 screen-space lighting proxy

An experimental x64 proxy for The Witcher 3 in DirectX 11 mode. It forwards the two standard D3D11 device-creation exports to Windows, hooks swap-chain Present, and tracks depth views bound through the immediate context. A fullscreen HLSL pass estimates diffuse bounce, occlusion and soft contact shadows from the visible color and depth. Press F2 during gameplay to toggle it.

## What to upload

Keep these files at the repository root:

    dllmain.cpp
    SSRT.hlsl
    SSRT.ini
    proxy.def
    proxy.rc
    shadercheck.cpp
    .github/workflows/build.yml

The shader is embedded in the DLL as a Windows resource. The DLL compiles it at runtime with the system d3dcompiler_47.dll. The cloud workflow also compiles both shader entry points as a build check. No compiler installation is needed on your PC.

## Build with GitHub

1. Sign in at [GitHub](https://github.com/) and create a new repository. A free account is sufficient for this workflow, subject to GitHub Actions usage limits.
2. Choose a repository name and initialize it with a README so the web editor is available. Public or private is your choice.
3. Open the repository, choose **Add file → Upload files**, and upload the contents of this project folder. Preserve the directory structure, especially `.github/workflows/build.yml`. Upload the files themselves, not the ZIP archive. If the browser omits the hidden folder, use **Add file → Create new file**, enter `.github/workflows/build.yml` as the filename, and paste the contents of the included workflow file. Commit the changes.
4. Open **Actions**. If GitHub asks you to enable Actions, enable it for this repository. A push to main or master starts the build. You can also select **Build DX11 proxy → Run workflow**.
5. Open the completed run. The **Compile x64 release** step must succeed. If it fails, open the step to see the compiler output.
6. Under **Artifacts**, download **SSRT-DX11-x64**. GitHub downloads a ZIP. Extract it to a temporary folder. It contains `d3d11.dll` and `SSRT.ini`.

## Install and remove

1. Close the game. Locate its installation folder and open `The Witcher 3\bin\x64` for DX11. The DX12 executable and folder are separate.
2. If a `d3d11.dll` already exists there, back it up outside the game folder first. Other graphics injectors may use that filename and cannot automatically be chained.
3. Copy the downloaded `d3d11.dll` and `SSRT.ini` into `bin\x64`, beside the DX11 executable. Launch the game explicitly in DX11 mode.
4. Press F2 to toggle the effect. The proxy writes `SSRT.log` beside the DLL if the folder is writable. A successful pass reports “Screen-space pass submitted.”
5. To uninstall, close the game, remove the proxy DLL and its INI/log, and restore any backed-up DLL.

## Settings and troubleshooting

Edit `SSRT.ini` and restart the game after changing settings.

| Setting | Meaning |
| --- | --- |
| Near, Far | Assumed camera clipping distances in game units |
| VerticalFov | Assumed vertical field of view in degrees |
| ReverseZ | Set to 1 for reversed depth, 0 for conventional depth |
| Strength | Effect intensity, from 0 to 3 |
| Radius | Ray reach in assumed view-space units |

The defaults are estimates. Incorrect depth parameters can cause missing lighting, excessive shadows or artifacts. Try changing ReverseZ if the effect appears inverted, then adjust Radius and Strength. Camera settings must match the actual projection for accurate reconstruction.

If the game fails to start, remove the proxy and confirm the game launches normally. If the log reports no matching depth texture, the game may use a different depth resolution, deferred contexts, or a rendering path this proxy does not capture. The proxy supports single-sample, single-layer depth and common 8-bit RGBA/BGRA backbuffers. It hooks Present, not Present1. Check for other injectors and try without them after backing up their files.

This is a screen-space approximation. Off-screen and occluded geometry are unavailable, the light direction is fixed in view space, and the pass can affect UI already drawn into the backbuffer. It has no motion-vector history or access to the game's material buffers. The 48 bounce rays and 8 shadow rays, each with up to 40 steps, are expensive. Use it for screenshots and allow for very low frame rates. No CUDA or hardware ray tracing is used.

The project has not been verified in The Witcher 3. The GitHub build checks compilation and shader syntax, and game compatibility still depends on the rendering path and system configuration.
