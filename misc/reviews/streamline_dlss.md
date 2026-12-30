# Streamline and DLSS review

Code review of the two latest commits on `world-infra-4.8-stable`, 2026-12-26:

- `fd5d8418d1`: add NVIDIA Streamline and DLSS Super Resolution.
- `d21f84087f`: limit the Vulkan device markers to the main device and add the Ultra Quality clamp.

The findings below describe the original source at `d21f84087f`. The initial review excluded vendored files.

## Follow-up to the fork review at ea17951a5d

The Windows Vulkan loader verifies the primary signature against the open file and checks
the verified signer's public key against the NVIDIA key from Streamline 2.14.16.
The SDK's secondary signature chains to a private root. The loader does not use
nested attributes to identify the publisher. The renderer uses frame-based resource
tags and the render thread's captured token. Driver callbacks declare their stages,
and fallback dispatches declare both reads and writes. Motion decoding and Streamline
use different depth conventions. Stereo and frame generation still need hardware
validation with a signed runtime.

## Earlier implementation notes

- **1–3, 5 and 10.** Forward+ queues a separate context per view. The graph tracks the output write. A failed
  evaluation dispatches a bilinear copy on the same command buffer and resets history on retry. Screen copies check
  texture allocation, while post-processing and SMAA check readiness. DLSS uses its own exposure.
- **4 and 11.** The Windows driver verifies the executable-local interposer before mapping it. Vulkan uses that same
  module. PCL latency pings use the registered window message, leaving F13 on the ordinary input path.
- **6–9 and 12–14.** Unsupported DLSS falls back to bilinear scaling. The owning viewport releases frame generation
  and its Reflex requirement. NIS uses linear HDR and the FSR sharpness direction. Motion decode rejects excess
  threads. Automatic presets defer to the SDK. The shared lossy policy retains hardware-tier PCF defaults.

Pair this engine with [Hakurei #10](https://github.com/Magma-magma/hakurei-asset-stream/pull/10). The application
uses 2.0 to disable sharpening and can leave DLSS without waiting for a later DLSS callback.

Findings 11 to 14, and the corrected fix for finding 5, come from the owner's review of this document. Each was checked
against the source before it was added.

## 1. The DLSS output is declared to the render graph as read-only

`servers/rendering/renderer_rd/effects/dlss.cpp:295`

Every callback resource, including the output, is declared `CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE`. The render graph
records no write, so the tonemapper gets no dependency on the DLSS pass.

**How it fails:** with glow and auto exposure off and no GPU timestamps, nothing else orders the passes. Tonemapping may
run before or alongside DLSS and show the previous frame's image or a partly written one.

**Fix:** declare the output as `CALLBACK_RESOURCE_USAGE_STORAGE_IMAGE_READ_WRITE`, as `metal_fx.cpp` does for its
destination, and tag it for Streamline with the matching layout.

## 2. Screen copies use a wrong-sized texture until the upscaler is ready

`servers/rendering/renderer_rd/storage_rd/render_scene_buffers_rd.h:319`

`has_upscaled_texture()` now also needs `upscaler_ready`. The screen texture copy in `renderer_scene_render_rd.cpp` uses
it to choose a dedicated internal-size texture. While it is false, the copy goes to the output-sized blur texture.

**How it fails:** use FSR2 or DLSS below 100% scale with a screen-reading material in view. On the first FSR2 frame,
during the DLSS warmup, or while the DLSS mode is off, the image fills only a corner of the copy and the material samples
the wrong area.

**Fix:** keep the plain existence check for the copy decision, and test readiness separately in post-processing. Make the
same split in the two SMAA readers (`smaa.cpp:150` and `172`). They have no effect today, because post-processing turns
SMAA off for temporal upscalers.

## 3. DLSS auto exposure is disabled with no exposure supplied

`servers/rendering/renderer_rd/effects/dlss.cpp:389`

A valid `p_params.exposure` sets `useAutoExposure` to false, but the exposure texture is never tagged for Streamline.
Only color, output, depth and velocity are.

**How it fails:** a camera uses auto exposure together with DLSS. DLSS is told that the application supplies exposure and
receives none, which can cause ghosting or unstable brightness.

**Fix:** tag the texture as `kBufferTypeExposure` and add it to the callback resources, or leave DLSS auto exposure on.

## 4. The Streamline DLL is loaded by bare name (security)

`drivers/streamline/streamline_context.cpp:74` and `drivers/vulkan/rendering_context_driver_vulkan.cpp:914`

`sl.interposer.dll` is loaded by name alone, and no signature check was found. Its Vulkan entry points are then used for
the whole renderer.

**How it fails:** the DLL is missing beside the executable, and a file with that name sits in another folder that Windows
searches. That file is loaded and runs with the user's rights.

**Fix:** load it by absolute path from beside the executable and verify its signature first.

## 5. A failed DLSS evaluation still counts as ready

`servers/rendering/renderer_rd/effects/dlss.cpp:599`

`is_ready()` checks only the mode and the warmup delay. Failures of `slDLSSSetOptions`, `slSetTag` or
`slEvaluateFeature` log an error and return, and post-processing still uses the upscaled texture.

**How it fails:** `slEvaluateFeature` returns an error. The output is never written but is still shown, so the screen has a
stale or unfilled image.

A missing frame token has a similar result: `upscale()` returns before it adds the callback, but readiness is already
set.

**Fix:** a failure flag read by `is_ready()` is not enough. `render_forward_clustered.cpp:2952` chooses readiness before
the deferred callback runs, so the flag would only protect the next frame. Mark the output ready only when the callback
was added. If evaluation then fails, fill the output from the current internal image inside the callback, and reset the
DLSS history on the next attempt.

## 6. Unsupported DLSS leaves a jittering image

`servers/rendering/renderer_viewport.cpp:1042`

`dlss_enabled` is true for every Forward+ viewport, whatever Streamline reports. The viewport keeps the DLSS mode, turns
TAA off and jitters the camera, although nothing resolves the jitter.

**How it fails:** select DLSS at 0.67 scale on an AMD GPU, on Linux, or without the Streamline DLLs. The low-resolution
image is stretched to the window and shimmers.

**Fix:** take availability from `streamline_capabilities.dlss_available`, check it for the DLSS mode specifically, and
fall back when it is false.

## 7. DLSS reads `fsr_sharpness` the wrong way round

`servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.cpp:2925`

The property is documented as 0.0 for the sharpest image and 2.0 for the least sharp. FSR2 passes `1 - value / 2`, but
DLSS passes `value / 2` to the NIS sharpener.

**How it fails:** a project sets 2.0 for no sharpening with FSR2, then switches to DLSS. NIS runs at full strength.

**Fix:** use the same inversion as FSR2, or give DLSS its own property. Callers that pass 0.0 to turn DLSS sharpening off
must change at the same time.

## 8. Sharpening treats the linear HDR image as SDR

`servers/rendering/renderer_rd/effects/dlss.cpp:564`

NIS runs on the upscaled scene color before tonemapping but is given `NISHDR::eNone`. `sl_nis.h` offers `eLinear`.

**How it fails:** with the default `fsr_sharpness` of 0.2, NIS is active. Lamps, sky and highlights far above 1.0 can get
wrong contrast or halos.

**Fix:** use `eLinear` and check the result on bright highlights.

## 9. Frame generation stays on after leaving DLSS mode

`servers/rendering/renderer_rd/effects/dlss.cpp:503`

The code that stops frame generation for a viewport runs inside the DLSS callback, which no longer runs once the scaling
mode changes. The only other stop is a swap chain resize.

**How it fails:** turn on `frame_generation` with DLSS, then switch the viewport to FSR2 or bilinear. Frame generation
stays active without new constants or buffers. This driver's own status report says that missing constants produce
magenta frames.

**Fix:** disable it when the DLSS context is destroyed and when the scaling mode or `frame_generation` changes.

## 10. In stereo, only the last eye is upscaled

`servers/rendering/renderer_rd/effects/dlss.cpp:229`

`upscale()` is called once per view with the same context, and each call overwrites `last_parameters`. The callbacks run
later, so both use the last view's textures.

**How it fails:** render an XR viewport with DLSS. The second eye is evaluated twice, and the first eye's output is never
written although it is shown.

**Fix:** keep one context, with its own Streamline viewport, per view.

## 11. F13 loses its logical key state

`core/input/input.cpp:898`

The Streamline latency ping takes over the F13 branch, so press and release never reach `keys_pressed`. The branch is not
limited to builds or systems with Streamline. Physical key and key label states still change.

**How it fails:** hold F13 and call `Input.is_key_pressed(KEY_F13)`. It returns false, while the physical key query
returns true.

**Fix:** restore the normal key path for F13 and handle the latency ping in the driver, for example through the PCL window
message in `sl_pcl.h`. Check all three queries on press and release without the Streamline DLL.

## 12. A second DLSS viewport can turn off Reflex for the first

`servers/rendering/renderer_rd/effects/dlss.cpp:500`

Every DLSS viewport writes the same process-wide Reflex requirement, whether or not it owns frame generation.

**How it fails:** viewport A uses frame generation and viewport B uses only super resolution. B sets the requirement to
false, and the ownership check below it leaves A generating frames. Unless the application requested Reflex itself, it is
switched off when B is processed last.

**Fix:** let only the viewport that owns frame generation change the requirement, including on teardown and failed
activation.

## 13. The motion decode shader does not check image bounds

`servers/rendering/renderer_rd/shaders/effects/motion_vector_decode.glsl:24`

The dispatch rounds up to 8x8 groups, and the shader reads and writes without comparing the position to the image size.

**How it fails:** at a size such as 1287x724, the last groups access texels outside the velocity and depth images. No
visible effect has been established.

**Fix:** return before the first image access when either coordinate is outside `params.resolution`, as
`taa_resolve.glsl` does.

## 14. The lossy optimization policy is duplicated, and one automatic preset is overridden

`servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.cpp:58`,
`servers/rendering/renderer_rd/renderer_scene_render_rd.cpp:1182` and
`servers/rendering/renderer_rd/effects/dlss.cpp:400`

Two helpers repeat the same environment policy: a per-feature variable wins, then the shared lossy variable, and the
optimizations are on when neither is set. The owner confirmed that this default is intentional in this fork. The helpers
predate the two reviewed commits.

Separately, an automatic DLSS preset selects K for the Ultra Quality mode, while every other mode uses the SDK default.

**How it fails:** a later change to one helper leaves the other behind, and the same variables then mean different things
for shadows and depth. For the preset, a project that asks for the SDK default gets K in Ultra Quality mode.

**Fix:** share one helper and keep the current precedence and default. Use the SDK default for every automatic preset.
