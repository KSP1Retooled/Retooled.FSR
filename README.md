# FSR

AMD FSR upscaling and native anti-aliasing for Unity's built-in render pipeline on Windows x64 and Linux x64 (Vulkan).

The package calls FSR through AMD's FSR API, from the FSR SDK 2.4.0. FSR records its work with objects of the graphics
API, which C# can't reach, so the package includes a small native plugin (`Retooled.FSR.Native.dll` on Windows,
`Retooled.FSR.Native.so` on Linux) that Unity calls on the render thread. On Windows the plugin loads AMD's
`amd_fidelityfx_loader_dx12.dll`, or `amd_fidelityfx_loader_vk.dll` on Vulkan, from the plugin's folder and makes every
SDK call there. On Linux Vulkan the plugin loads `amd_fidelityfx_upscaler_vk.so` (or `amd_fidelityfx_loader_vk.so` when
present) from the plugin's folder. `FsrContext` is the C# side.

The FSR API picks the FSR version for the GPU. On Windows, recent AMD GPUs get FSR 4, which uses machine learning, and
every other GPU gets FSR 3.1. On Linux, the bundled `amd_fidelityfx_upscaler_vk.so` is built from AMD's MIT-licensed
FidelityFX SDK 2.4.0 source and provides FSR 3.1.6 across AMD (including GCN/Vega), NVIDIA and Intel Vulkan GPUs.
`context.Status.Version` says which one is running, and `context.Versions` lists every version the API offers for the
GPU. A newer AMD graphics driver on Windows can also replace the version in this package with a version from the driver.

To show the version before FSR runs, such as in a settings screen, call `FsrContext.QueryVersions()` and
read `FsrContext.DefaultVersion` once `FsrContext.OfferedVersions` is no longer null. The query creates no context, so
it allocates none of FSR's resources.

## Requirements

- Direct3D 12 (Windows x64), on a Unity version that has the `IUnityGraphicsD3D12v8` plugin interface. Any GPU vendor works.
- Direct3D 11 (Windows x64) also works on Windows 10 or later, through a Direct3D 12 device next to Unity's. See below.
- Vulkan (Windows x64 and Linux x64). FSR 3.1 runs on Unity's Vulkan device as it is. FSR 4 also needs cooperative
  matrices and 8-bit floats, and the plugin turns them on when Unity creates its Vulkan device (if the GPU supports
  them). So the plugin has to load before the device exists. Its import settings mark it to load on startup, and players
  load such plugins before they create the device. Leave that setting on.
- Known limits on Linux:
  - OpenGL and macOS/Metal are not supported.
  - Bundled Linux builds provide FSR 3.1.6 only (AMD does not ship signed Linux FSR 4 binaries; GCN/Vega GPUs also lack
    the cooperative-matrix/FP8 features FSR 4 requires). Replacing `amd_fidelityfx_upscaler_vk.so` with a compatible
    Linux `ffx_api` provider `.so` on a capable GPU uses the same version-query and device-feature hook automatically.
  - Frame generation (`Retooled.FrameGeneration.Native`) is Windows-only for now.

On anything else a context fails, and `context.Status` says why.

## Use

```csharp
// Native anti-aliasing: the render size equals the output size.
var flags = FsrContextFlags.DepthInverted | FsrContextFlags.DepthInfinite;
var context = new FsrContext(size, size, flags);

// Each frame, once context.Status.Stage is Ready:
commands.Clear();
context.Evaluate(commands, frame);

// When done:
context.Dispose();
```

Calls are queued to the render thread and return at once. `context.Status` shows how far the render thread has got.
`Evaluate` records one frame into a command buffer. The recorded commands hold that frame's inputs, so record them
again every frame.

To upscale, pass a render size below the output size. AMD's quality modes are render sizes of 1/1.5, 1/1.7, 1/2 and
1/3 of the output size on each axis.

### Inputs

| Input | What FSR expects |
| --- | --- |
| Color | The jittered image. Linear values by default. For sRGB-encoded values, set `FsrContextFlags.NonLinearColorSpace` on the context and `FsrFrameFlags.NonLinearColorSrgb` on each frame. Set `FsrContextFlags.HighDynamicRange` if values exceed one. |
| Depth | A one-channel float texture. Set `FsrContextFlags.DepthInverted` if nearer surfaces have larger values, and `FsrContextFlags.DepthInfinite` if the projection has no far plane. |
| Camera | The near plane, far plane and vertical field of view that the depth was rendered with. FSR turns depth back into distances with them. Pass `float.MaxValue` as an infinitely far plane. |
| Motion | Two-channel float vectors. `FsrFrame.MotionScale` turns them into the offset from a pixel to its previous position, as a fraction of the image. Unity's motion vectors need a scale of (-1, -1). |
| Jitter | The distance that the projection jitter moved the image, in render pixels, between -0.5 and 0.5, in a Halton sequence. AMD asks for 8 samples at native resolution and `ceil(8 * scale²)` when upscaling. The two components must never both be zero. |
| Output | A texture with `enableRandomWrite`. |

Pixel coordinates have their origin at the top left of the texture. A Unity render texture's rows run the same way as
its UV coordinates, so Unity's jitter and motion vectors need no vertical flip.

FSR 3.1 can also use a reactive mask and a transparency mask to reduce ghosting behind particles. The package doesn't
pass them yet.

## How it works with Unity

- The plugin asks Unity to move the input textures into the shader-resource state and the output into the
  unordered-access state. On Vulkan it asks for the matching image layouts. Unity then adds the barriers and keeps
  tracking the states. FSR binds its descriptors and pipeline, and Unity restores the state that it had set after the
  plugin event.
- FSR frees a context's textures as soon as the context is destroyed, even if the GPU is still running that
  context's last frames. So the plugin keeps a disposed context until those frames are done, and frees it then. On
  Direct3D 12 it learns that from Unity's frame fence, and on Vulkan from Unity's frame numbers.
- The FSR DLLs load when the first context is created. A game that never creates a context never loads them.
- The FSR API has no Direct3D 11 backend. On Direct3D 11 the plugin creates a Direct3D 12 device on the same GPU
  with the first context. Each frame it copies the inputs into textures that both devices share and signals a shared
  fence. The Direct3D 12 queue waits for that fence, runs FSR and signals again. Unity's Direct3D 11 context waits
  for that signal on the GPU, then copies the result back. The CPU waits for neither device, but the copies cost
  some GPU time and four textures of video memory.
- Unity 6000.7 ships older copies of `amd_fidelityfx_loader_dx12.dll` and `amd_fidelityfx_upscaler_dx12.dll` next to
  the editor and player executables. AMD's loader looks next to the executable before it looks in the loader's folder,
  so it would pair this package's loader with Unity's upscaler. The plugin loads this package's upscaler DLL first,
  and the loader then uses that one. If Unity's built-in FSR support has already loaded its upscaler DLL, the loader uses
  Unity's.

## Frame generation

`Retooled.FrameGeneration.Native.dll` adds AMD FSR frame generation 3.1.6 to Windows x64 players on Direct3D 12 and
Vulkan. It inserts one interpolated frame between two rendered frames, through AMD's frame-generation swapchain in its
compatibility mode: the game captures its 3D image before the UI, and AMD's swapchain keeps the UI of the presented
frame. AMD's effects, `amd_fidelityfx_framegeneration_dx12.dll` and `amd_fidelityfx_framegeneration_vk.dll`, come from
the SDK's `signedbin` folder like the other AMD DLLs.

- The swapchain has to be replaced as Unity creates it, so the plugin loads at startup and reads its setting before any
  managed code runs: `FRAME_GENERATION_MODE = 1` at the top level of `settings.cfg` next to the player executable.
  `-retooled-fg=on` or `-retooled-fg=off` on the command line overrides the file. Off leaves Unity's presentation
  alone, as if the setting were unset. On Vulkan, `-retooled-fg=proxy` presents through AMD's swapchain without
  interpolation. A changed setting takes effect at the next start.
- With frame generation on, a Vulkan device that can host AMD's swapchain doesn't offer Unity the present ID, present
  wait or present timing extensions, because AMD's swapchain can't pass them on.
- The plugin asks AMD's loader for frame generation 3.1.6 and the swapchain 3.1.7 by name. With AMD DLLs from an SDK
  that doesn't provide those versions, the game presents conventionally and logs which provider is missing.
- The editor doesn't load the plugin.
- The game calls the plugin's C exports (`FgGetAbiVersion`, `FgGetStartupSelection`, `FgGetAvailability`,
  `FgCanCapture`, `FgQueueFrame`, `FgGetPrepareCallback`, `FgTrackRealFrame`) and passes each frame's color, depth, motion vectors and
  camera in `Native~/src/FrameData.h`. `FgGetAbiVersion` changes whenever that layout does.
- `-retooled-fg-trace=<path>` writes a CSV of presented and interpolated frames.

## Debugging

- The FSR API's errors and warnings go to the Unity log with an `[FSR]` prefix. `FsrContext.LogLevel` sets which.
- `FsrContextFlags.DebugChecking` makes FSR check every frame's inputs and warn about problems, such as a frame time
  that is not in milliseconds. It always warns about a missing exposure texture when automatic exposure is off.
- `FsrContextFlags.DebugVisualization` with `FsrFrameFlags.DrawDebugView` draws FSR's motion vectors and other
  internal images over the output.

## Building the plugin

### Windows

Needs CMake, Ninja, LLVM's `clang-cl`, the Windows SDK and the Vulkan SDK's headers. The plugins need these headers
from the SDK's `Kits/FidelityFX` folder, at the same paths under `Native~/fidelityfx`:

- `api/include/ffx_api.h`
- `api/include/ffx_api_types.h`
- `api/include/dx12/ffx_api_dx12.h`
- `api/include/vk/ffx_api_vk.h`
- `upscalers/include/ffx_upscale.h`
- `framegeneration/include/ffx_framegeneration.h`
- `framegeneration/include/ffx_framegeneration_api_types.h`
- `framegeneration/include/dx12/ffx_api_framegeneration_dx12.h`
- `framegeneration/include/vk/ffx_api_framegeneration_vk.h`

```powershell
Native~/build.ps1 -Test
```

The script copies `Retooled.FSR.Native.dll` and `Retooled.FrameGeneration.Native.dll` into `Plugins/x86_64`. Close
the Unity editor first if it has loaded the FSR plugin, because it keeps the DLL open.

`-Test` also runs `FsrHarness.exe`, which evaluates FSR at native resolution on a separate device, without Unity:
once on Direct3D 12, and once on Direct3D 11 through the second device.

### Linux

Needs CMake, Ninja, `clang++` (or `g++`), Python 3 and Vulkan headers (`libvulkan-dev` or a `Vulkan-Headers` checkout
passed via `--vulkan-include`).

```bash
Native~/build.sh --test
```

The script downloads the MIT-licensed FSR 3.1.6 sources from AMD FidelityFX SDK `v2.4.0` and Microsoft's Linux `dxc`
shader compiler into `Native~/build/deps/` (unless `--sdk-dir` / `--dxc` are provided), compiles the FSR 3.1.6 HLSL
shaders to SPIR-V, builds `Retooled.FSR.Native.so`, `amd_fidelityfx_upscaler_vk.so` and `FsrHarness`, and copies both
`.so` files into `Plugins/x86_64`. Both shared libraries link `libstdc++` statically with hidden visibility so they add
no runtime dependencies beyond Unity's Linux player baseline (`libc`, `libm`, `libgcc_s`).

`--test` runs the headless Vulkan `FsrHarness` (`native AA`, `quality upscale (1/1.5x)`, and missing-library error
handling) on the system's Vulkan device (including Mesa Lavapipe on headless machines).

## Licenses

- On Windows, the `amd_fidelityfx_loader`, `amd_fidelityfx_upscaler` and `amd_fidelityfx_framegeneration` DLLs in
  `Plugins/x86_64`, for Direct3D 12 and Vulkan, are AMD's signed builds from the SDK's `Kits/FidelityFX/signedbin`
  folder. On Windows, AMD requires applications to call the FSR API through its signed DLLs (including for FSR 4 and
  driver-provided upgrades).
- On Linux, AMD does not distribute pre-built `.so` binaries in FidelityFX SDK 2.4.0. `amd_fidelityfx_upscaler_vk.so`
  is compiled from the MIT-licensed FSR 3.1.6 upscaler, FFX API and Vulkan backend sources in FidelityFX SDK 2.4.0.
  Those sources and the headers in `Native~/fidelityfx` are under the MIT license in `Native~/fidelityfx/license.md`.
- The headers in `Native~/unity` are Unity's, under the Unity Companion License in `Native~/unity/LICENSE.md`.
