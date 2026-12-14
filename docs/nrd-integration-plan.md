# Plan: Replace RTGL's A-SVGF denoiser with vendored NRD v4.18 (AMD / cross-platform)

## Decision & constraints
- Route: **full vendored NRD** (not Streamline NRD), because Streamline is NVIDIA-only.
  NRD is graphics-API-free and its vendored SPIR-V is vendor-neutral Vulkan 1.2.
- All work lives in the **RTGL submodule** (`dhewm3_rt/RTGL`, branch `doom3`), built into
  `RTGL1.dll`. The app side (`dhewm3.exe`) has no `VkDevice` to give an integration layer.
- Preserve the existing SVGF path behind a cvar (e.g. `rt_denoiser 0/1`) for A/B and fallback.
- Do NOT touch: ReSTIR reservoirs, light grid, the two-lobe indirect split, shaders unrelated
  to denoise. Tier A gradient passes become dead weight under NRD but stay orthogonal.

## Stage 0 — portability gate (DO THIS FIRST, it can change the vendor set)
Verified by parsing all 31 `*.cs.spirv.h` blobs (ShaderMake NVSP header + SPIR-V):
- Capabilities: `Shader` (1), `StorageImageWriteWithoutFormat` (56) in ALL 31;
  `GroupNonUniformQuad` (68) + `ComputeDerivativeGroupQuadsKHR` (5288) in 3
  (REBLUR_Blur / HistoryFix / PostBlur); assorted `StorageImageExtendedFormats` (49),
  `ImageQuery` (50), `StorageImageReadWithoutFormat` (55).
- `REBLUR_Blur` uses `OpGroupNonUniformQuadSwap` (2) -> quad intrinsics are real, not dead code.
- No `Int16` (22) capability and no 16-bit OpTypeInt were found in the sampled blob;
  the `shaderInt16` claim in dude's doc is not confirmed for this vendored set (dude enables
  it anyway at VulkanDevice_Init.cpp:967). Keep `shaderInt16 = VK_TRUE`; it is harmless.
- `NRDConfig.hlsli` bakes `NRD_SUPPORTS_QUAD_INTRINSICS=1`, `NORMAL_ENCODING=2`,
  `ROUGHNESS_ENCODING=1`. So the device MUST enable:
  1. `VK_KHR_compute_shader_derivatives` (currently NOT in RTGL's device extension list,
     VulkanDevice_Init.cpp:1054-1073) with `VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR`
     `.computeDerivativeGroupQuads = VK_TRUE` in the pNext chain.
  2. `VkPhysicalDeviceVulkan12Features::storageImageWriteWithoutFormat` (or the
     `VK_KHR_formatless_storage` equivalent) — check RTGL already requests this.
  3. `shaderInt16` (already `= 1` at VulkanDevice_Init.cpp:967).
- AMD reality check: `VK_KHR_compute_shader_derivatives` is widely supported on AMD
  (RADV / AMDVLK / Windows driver), but verify on the target card. If unavailable, the
  vendored SPIR-V **cannot be used as-is**: either regenerate all 31 blobs with
  `NRD_SUPPORTS_QUAD_INTRINSICS=0` (needs DXC + ShaderMake; see README-DUDE.md) and ship a
  second blob set, or gate NRD off there. Decide before Stage 1.
- Cross-platform note: SPIR-V is Vulkan-only. A DX12 backend would need HLSL/DXC blobs too;
  Linux/mac need the Vulkan + surface extension paths that RTGL already has.

## Stage 1 — vendor the SDK
- Copy `dude/neo/libs/nrd` (MIT, v4.18.0, pristine upstream) -> `RTGL/Source/NRD/`
  (129 files: `Include/`, `Source/`, `Resources/`, `Shaders/*.cs.spirv.h` + `*.hlsli`,
  `MathLib/`, `ShaderMake/ShaderBlob.{h,cpp}`, `LICENSE.txt`, `README-DUDE.md`).
- Add an `nrd` STATIC CMake target in `RTGL/CMakeLists.txt` (pattern: `GlazeWrapper`,
  `ImGui`) linked into `RayTracedGL1`; compile definitions MUST match the baked shader
  config: `NRD_NORMAL_ENCODING=2`, `NRD_ROUGHNESS_ENCODING=1`, `NRD_SUPPORTS_QUAD_INTRINSICS=1`.
  Do not leak them to the rest of the build.
- Link `ShaderBlob` for parsing the `--headerBlob` arrays (or port the ~9 KB parser).

## Stage 2 — host-side translation layer (new `NRDIntegration.cpp/.h` in RTGL/Source)
Model on dude's H2b/H2d (`VulkanBackend.cpp` ~7625-8474) but against RTGL's own
`Framebuffers`/`CommandBufferManager`/`ShaderManager` machinery:
- `CreateInstance`: `nrd::DenoiserDesc` table for REBLUR_DIFFUSE_SPECULAR (or two instances
  REBLUR_DIFFUSE + REBLUR_SPECULAR), `InstanceCreationDesc`, `nrd::CreateInstance`.
- From `InstanceDesc`: build one `VkComputePipeline` per `PipelineDesc` from embedded
  SPIR-V; one descriptor-set layout per pipeline from `DescriptorRangeDesc`s; a shared
  CB/samplers set layout (space 1: CB b2, samplers s0+) plus per-pipeline resource layouts
  (space 0: textures t20+, storage u3+); 2 immutable samplers; 960 B x 35-set CB ring.
- Permanent + transient pool textures via RTGL's image allocator, sized as fractions of
  render resolution, `nrd::Format` -> `VkFormat` switch; recreate on resolution change.
- `RecordDispatches`: per frame `nrd::SetCommonSettings` + per-denoiser settings, then
  `nrd::GetComputeDispatches(ids[])`; for each `DispatchDesc` memcpy CB data at
  256-aligned ring offset, bind 2 sets, `vkCmdBindPipeline`, `vkCmdDispatch`,
  compute->compute barrier on written resources. Descriptor pool reset per recorded frame.
- Validator (`r_nrdTest`-equivalent, but as an RTGL cvar + devmode command): synthetic
  flat-plane noisy signal, N frames, readback, assert variance drop / mean / no NaN.

## Stage 3 — guide-buffer production (the real work, not the SDK)

### Layout decision: NO change to the G-buffer / framebuffer array
RTGL has no classical MRT G-buffer; it has a flat `Framebuffers` array of 78 images
(`ShFramebuffers_Count = 78`) generated from `FRAMEBUFFERS` in
`Source/Generated/GenerateShaderCommon.py` into `ShaderCommonCFramebuf.{h,cpp}` (enum,
`ShFramebuffers_Formats[]`, bindings, samplers) and `ShaderCommonGLSL.h`. Appending an entry
renumbers indices, adds bindings/samplers, regenerates ~70 `.spv` and changes the C++/GLSL
headers. **Do not do this.** Two options were considered:

- Option A (RTGL-native): append the 4 guide images to the `FRAMEBUFFERS` dict. This *does*
  change the layout (78 -> 82), forces a generator run + full shader regeneration, and
  couples NRD to RTGL's descriptor-set machinery. Rejected: needless ABI/struct churn.
- **Option B (dude's approach, chosen):** allocate the 4 guides as standalone
  `VkImage`/`VkImageView` inside `NRDIntegration.cpp`, held as "user (non-pool) resources"
  indexed by `nrd::ResourceType` (exactly dude's `nrdUserViews[ResourceType::MAX_NUM]`),
  bound into the per-dispatch resource descriptor set. The prepass compute shaders READ the
  existing `FB_IMAGE_INDEX_*` images via their usual samplers and WRITE these standalone
  images. Zero change to `ShaderCommonCFramebuf.*`, zero renumbering, zero generator run;
  NRD stays self-contained and the `r_nrdTest`-style validator can just allocate synthetic
  guide images. `IN_MV` may be bound directly from `FB_IMAGE_INDEX_MOTION` (see below) or
  copied into a standalone image for uniform handling.

### Why binding existing images directly does not work (encoding mismatches)
| NRD input (wants) | RTGL image (has) | Gap |
|---|---|---|
| `IN_MV`: RG16f+/RGBA16f, non-jittered, `previous - current`, scaled by `motionVectorScale` | `MOTION` (14) `R16G16B16A16_SFLOAT` | format OK; verify sign/convention, set `CommonSettings::motionVectorScale`; optional `.z` 2.5D = `viewZprev - viewZ` |
| `IN_NORMAL_ROUGHNESS`: world-space octahedral `R10G10B10A2_UNORM` (encoding 2), linear roughness (1), materialID in `.w` | `NORMAL` (2) `R32_UINT` packed **view-space** normal; `METALLIC_ROUGHNESS` (4) `R8G8_UNORM` | unpack -> inverse view rotation -> repack via `NRD_FrontEnd_PackNormalAndRoughness` |
| `IN_VIEWZ`: positive linear **viewZ**, R16f+ | `DEPTH_WORLD` (6) `R16_SFLOAT` stores **ray/path length** (`firstHitDepthLinear`, `fullPathLength` in `RaygenPrimary.inl`), not Z-depth | recompute `viewZ = depth * dot(rayDir, forward)` (rayDir from `VIEW_DIRECTION` (22, .xyz = -toViewerDir)); do not feed the raw value |
| `IN_DIFF_RADIANCE_HITDIST` / `IN_SPEC_RADIANCE_HITDIST`: `RGBA16f+`, radiance in .rgb + normalized hitT in .a | `UNFILTERED_DIRECT/SPECULAR/INDIR` (15/16/17), all `R32_UINT` E5B9G9R9-packed RGB (no alpha); demodulated channels | recombine + pack `normHitDist` into .a |

### The 4 standalone guide images (full render resolution)
1. `NRD_IN_NORMAL_ROUGHNESS` — `VK_FORMAT_A2B10G10R10_UNORM_PACK32` (or RGBA8 if encoding
   changed), written by prepass A.
2. `NRD_IN_VIEWZ` — `VK_FORMAT_R16_SFLOAT` (or R32F), written by prepass A.
3. `NRD_IN_DIFF_RADIANCE_HITDIST` — `VK_FORMAT_R16G16B16A16_SFLOAT`, written by prepass B.
4. `NRD_IN_SPEC_RADIANCE_HITDIST` — `VK_FORMAT_R16G16B16A16_SFLOAT`, written by prepass B.
Plus Stage 2's permanent/transient pool textures (also standalone, separate from these).

### Prepass A: normal/roughness + viewZ (fullscreen compute)
- `N = decodeNormal(texelFetch(framebufNormal_Sampler, pix, 0).r)` (view-space,
  `ShaderCommonGLSLFunc.h:438`) -> transform to world by the inverse of the view rotation
  (from `GlobalUniform`; check `viewToWorld` / `worldToView` availability in
  `ShaderCommonC.h`, otherwise derive from `projection`/camera basis).
- `roughness = texelFetch(framebufMetallicRoughness_Sampler, pix, 0).g` (already linear if the
  material table stores linear roughness; verify vs `NRD_ROUGHNESS_ENCODING=1`).
- `materialID = 0` for now (the two-lobe `sampleId` lobe bit is NOT the NRD material ID —
  it lives inside ReSTIR reservoirs, not the G-buffer); NRD's optional material test stays off.
- `imageStore(NRD_IN_NORMAL_ROUGHNESS, pix, NRD_FrontEnd_PackNormalAndRoughness(Nworld, roughness, 0))`.
- `float depth = texelFetch(framebufDepthWorld_Sampler, pix, 0).r;`
  `float viewZ = max(depth * dot(-texelFetch(framebufViewDirection_Sampler, pix, 0).xyz, cameraForward), eps);`
  `imageStore(NRD_IN_VIEWZ, pix, vec4(viewZ));` — clamp/scale Doom units against NRD's
  meter-based `denoisingRange` (max = `NRD_FP16_MAX / NRD_FP16_VIEWZ_SCALE - 1 = 524031`)
  and the hit-dist parameters below.

### Prepass B: radiance + normalized hitT (fullscreen compute) — highest-risk item
The two-lobe FINAL pass (`RtRaygenIndirect.inl:672-736`) writes **demodulated, disjoint**
channels: `specChannel` samples go to `UNFILTERED_SPECULAR` (as `direct + demodulateSpecular(
indirRadiance, surf.specularColor)` clamped by `clampSpecular`), diffuse-lobe samples go to
`UNFILTERED_INDIR` (`indirRadiance`, zeroed for spec-lobe samples), and `UNFILTERED_DIRECT`
holds direct diffuse. NRD expects radiance, not demodulated radiance, and a hit distance.
- Decode the E5B9G9R9 channels (the inverse of `encodeE5B9G9R9`, `TYPE_PACK_E5`).
- Recombine into the same illuminated radiance the SVGF composite produces
  (`CmSVGFAtrous.comp:307-313`): `ro_s = getSpecularColor(albedo, metallic)`,
  `ro_d = albedo * (1.0 - metallic)`;
  `diffuseRadiance = (direct + indirect) * ro_d` (direct diffuse + indirect diffuse),
  `specularRadiance = specular * ro_s` (demodulated direct+indirect specular re-modulated).
  NOTE: this recombine is the whole point — it undoes the demodulation SVGF needed, so NRD
  sees real radiance. `albedo` from `FB_IMAGE_INDEX_ALBEDO` (0, B10G11R11), `metallic` from
  `METALLIC_ROUGHNESS` (4) `.r`.
- HitT: `framebufViewDirection.w` (22, RGBA16F) holds `length(surfToHitPoint)` but only where
  the indirect is brighter than the direct term (`RtRaygenIndirect.inl:704`); elsewhere there
  is no valid hitT. Either (a) add a companion full-res R16F hitT image written
  unconditionally in the FINAL pass (a 5th standalone image, small RTGL shader change, no
  framebuffer-array change), or (b) reconstruct hitT from `SURFACE_POSITION` (18,
  RGBA32F) minus the reprojected reservoir position. Option (a) is simpler and more accurate.
- `float normHitDist = REBLUR_FrontEnd_GetNormHitDist(hitT, viewZ, hitDistParams, roughness)`
  with `NRDHitDistanceParameters {A=3, B=0.1, C=10, D=-25}` (sl_NRD.h / NRD.hlsli) scaled
  for Doom units; `REBLUR_FrontEnd_GetNormHitDist` uses
  `f = (A + viewZ * B) * lerp(1, C, exp2(D * roughness^2))`.
- `imageStore(NRD_IN_DIFF_RADIANCE_HITDIST, pix,
   REBLUR_FrontEnd_PackRadianceAndNormHitDist(diffuseRadiance, normHitDist, true))` and the
  specular equivalent. Sanitize NaN/Inf (`sanitize=true`) — the source clamp
  `rt_gi_sampleRadianceClamp` already helps but is not a substitute.
- If `REBLUR_DIFFUSE_SPECULAR` is used, NRD internally expects the noisy inputs packed to the
  LEFT HALF in checkerboard mode; if that mode is off, both inputs are full-res. Decide the
  checkerboard choice together with the denoiser in Stage 2 — it changes these writes.

### CommonSettings (host side, no images — DEFERRED to Stage 4)
From `GlobalUniform` (`Generated/ShaderCommonC.h`): `projection` (239), `projectionPrev` (241),
`jitterX/Y` (303-304), `frameId` (251), `timeDelta` (252), `renderWidth/Height` (249-250);
plus `view` / `viewPrev` / `invView` / `projection` / `projectionPrev` matrices (all already
present in `ShGlobalUniform`, so no generated-header change is needed). Set
`motionVectorScale`, `cameraJitter`, `denoisingRange`, `disocclusionThreshold`, `frameIndex`,
`accumulationMode`, and `resourceSize`/`rectSize` for `r_renderscale`. Wiring these into
`NRDIntegration::RecordDispatches` is part of Stage 4 (frame re-plumbing), since it needs the
per-frame `CommonSettings`/`ReblurSettings` filled from `GlobalUniform` at the call site.

### Implementation status (Stage 3 landed)
- `Source/Shaders/NRDFrontEnd.glsl`: exact GLSL ports of
  `NRD_FrontEnd_PackNormalAndRoughness`, `NRD_EncodeNormalRoughness101010`,
  `REBLUR_FrontEnd_GetNormHitDist` (`_REBLUR_GetHitDistanceNormalization`,
  `NRD_GetSpecMagicCurve`), and `REBLUR_FrontEnd_PackRadianceAndNormHitDist`
  (YCoCg + sanitize). Config-locked to `NORMAL_ENCODING=2`, `ROUGHNESS_ENCODING=1`.
- `Source/Shaders/CmNRDGuides.comp` (Prepass A): `decodeNormal` -> `mat3(globalUniform.invView)`
  world rotation -> pack; `viewZ = t * abs(dot(rayDir, forward))` reconstructed from
  `DEPTH_WORLD` (ray length) and `VIEW_DIRECTION`, capped at `NRD_FP16_MAX`.
- `Source/Shaders/CmNRDRadiance.comp` (Prepass B): E5B9G9R9 decode of the three
  `UNFILTERED_*` channels, re-modulate with `ro_d`/`ro_s` (undo demodulation),
  `REBLUR_FrontEnd_PackRadianceAndNormHitDist` into the two RGBA16F inputs.
- CORRECTED IN STAGE 4: RTGL's G-buffer / FINAL-pass channels (normal, metallicRoughness,
  depthWorld, viewDirection, motion, throughput, unfiltered radiance, isSky) are stored
  in a CHECKERBOARD-PACKED layout inside renderWidth x renderHeight images: the data for
  full-res logical pixel P lives at `getCheckerboardPix(P)` (RaygenPrimary.inl:347-348,
  424-435; RtRaygenIndirect.inl:728-734). Only albedo / preFinal / final are at the regular
  (full-res) coordinate. The prepasses and composite now read packed channels at cbPix and
  albedo at pix, writing their full-res logical NRD images at pix (checkerboardMode = OFF).
- `Source/NRDGuideBuffers.{h,cpp}`: owns the standalone images
  (`A2B10G10R10_UNORM_PACK32`, `R16_SFLOAT`, 3x `R16G16B16A16_SFLOAT` incl. IN_MV), a dedicated
  `DESC_SET_NRD_GUIDES = 2` storage-image set (bindings 0..4), and 2 compute pipelines reusing
  `Framebuffers`/`GlobalUniform` desc-set layouts. `PrepareForSize` recreates on resize,
  `Record` does the first-use UNDEFINED->GENERAL transition + both dispatches, `GetView`
  maps `nrd::ResourceType` -> `VkImageView` for `NRDIntegration::SetUserView` (Stage 4).
- GLSL `rgb10_a2` is the valid qualifier for the 1010102 packed format (verified in the
  compiled SPIR-V as `Rgba10A2`); `rgba10_a2` / `a2b10g10r10_unorm_pack32` are not valid.
- Known limitation: `framebufViewDirection.w` hitT is partial (written only where indirect
  outranks direct, `RtRaygenIndirect.inl:704`). The plan's option (a) — a companion full-res
  hitT image written unconditionally in the FINAL pass — is NOT implemented; Prepass B reads
  `.w` directly and treats 0/NaN as an invalid (0) normalized hit distance. This is the
  highest-risk quality item and the natural first thing to fix once Stage 4 enables A/B.
- `checkerboardMode` stays OFF (ReblurSettings default), so inputs are full-res; NRD's
  LEFT-HALF packed-input mode is not used.

## Stage 4 — re-plumb the frame
- In `VulkanDevice.cpp:782`, branch `denoiser->Denoise(...)` vs `nrd->RecordDispatches(...)`
  on `rt_denoiser`. Keep volumetric scattering / tonemapping / image composition order.
- Rewrite the final composite (`CmSVGFAtrous.comp` currently produces the ro_d/ro_s mix) and
  `CmPrepareFinal.comp` consumers to read NRD's `OUT_DIFF_RADIANCE_HITDIST` /
  `OUT_SPEC_RADIANCE_HITDIST`.
- Cvars (default = existing SVGF, so nothing moves until A/B): `rt_denoiser`,
  `rt_nrdMethod`, `rt_nrdMaxHistory`, `rt_nrdHitDistScale`, `rt_nrdValidation`, plus
  devmode debug views reusing `debugShowFlags`.
- Keep ASVGF gradient/atrous/antifirefly shaders in the tree (unused under NRD) for fallback.

### Implementation status (Stage 4 landed)
- **A/B gate via the existing `RgDrawFrameIlluminationParams` pNext struct** (avoids a new
  pNext type): added `enableNrdDenoiser`, `nrdMaxAccumulatedFrameNum`, `nrdHitDistanceScale`,
  `nrdEnableValidation` to `Include/RTGL1/RTGL1.h` + `DefaultParams` in `DrawFrameInfo.h`.
  App cvars in `neo/renderer/rtgl/rtgl_main.cpp` / `rtgl_cvars.h`: `rt_denoiser` (0 = A-SVGF,
  default), `rt_nrdMethod` (reserved), `rt_nrdMaxHistory`, `rt_nrdHitDistScale`,
  `rt_nrdValidation`, wired into `illum` in `RTGL_EndFrame`.
- `NRDIntegration`: added `FrameSettings` + `UpdateSettings()` (fills `nrd::CommonSettings`
  from GlobalUniform matrices/jitter/frameId/rayLength and `nrd::ReblurSettings`, then
  `SetCommonSettings` / `SetDenoiserSettings` before `GetComputeDispatches`). Uses the
  monotonic `gu->frameId` for `CommonSettings::frameIndex`, `CLEAR_AND_RESTART` on
  first frame / `resetHistory`, and scales ReblurHitDistanceParameters A/B/C by the cvar.
- `NRDDenoiser.{h,cpp}` (new orchestration): owns 3 standalone OUT images (DIFF/SPEC radiance
  + VALIDATION, RGBA16F, STORAGE|SAMPLED), a composite sampled-image set, and the
  `CmNRDComposite.comp` pipeline. `PrepareForSize` drives `NRDGuideBuffers::PrepareForSize`,
  `NRDIntegration::Create`, and registers ALL user views (IN_MV, 4 IN guides, 2 OUT,
  OUT_VALIDATION). `Record` = G-buffer barrier -> guide prepasses -> UpdateSettings ->
  OUT GENERAL transition -> RecordDispatches -> composite -> framebufPreFinal.
- `CmNRDComposite.comp` (new): YCoCg->linear, diffuse + specular, `* throughput *
  getMaterialAmbient` (sky = albedo*throughput), writes `framebufPreFinal` at full-res pix;
  mirrors the `CmSVGFAtrous.comp` composite tail so downstream checkerboard resolve /
  exposure / tonemapping / image composition order is unchanged. `DEBUG_SHOW_FLAG_NRD_VALIDATION`
  (bit 12, generator + generated headers + devmode UI) shows NRD's OUT_VALIDATION overlay.
- IN_MV is NOT bound directly from `framebufMotion`: that image is checkerboard-packed, so
  Prepass A writes an unpacked full-res logical IN_MV guide (binding 4, `nrdInMV`) with
  `motionCurToPrev` in [0;1] UV (NRD's 2D convention), .z = 0.
- `VulkanDevice`: instantiate `NRDIntegration` / `NRDGuideBuffers` / `NRDDenoiser` in Init;
  drive `PrepareForSize` at StartFrame; branch `denoiser->Denoise` vs `nrdDenoiser->Record`
  in Render on the gate, falling back to A-SVGF if NRD is unavailable. Default is
  byte-identical (nothing moves until `rt_denoiser 1`). ASVGF shaders stay in the tree.
- Verified: all GLSL compiles via GenerateShaders.py; SPIR-V decorations confirmed
  (prepass set 2 bindings 0/1/4 and 2/3; composite set 2 bindings 0/1/2; framebuffer set 0,
  uniform set 1); `RTGL1.dll` + `dhewm3.exe` both build and deploy.
- Known limitations / tuning: `cameraJitterPrev` is set equal to current jitter (GlobalUniform
  has no jitterPrev) -> de-jitter quality; hitT still partial (Stage 3); `rt_nrdMethod` is a
  reserved no-op (single REBLUR_DIFFUSE_SPECULAR instance); `rt_nrdHitDistScale` and the
  `denoisingRange = rayLength` / `viewZScale` Doom-unit conversion need A/B tuning in
  mc_underground before NRD can be judged stable (no ghosting/fireflies). Stage 5 validation.

## Stage 5 — build, deploy, validate
- CMake re-configure; rebuild `RayTracedGL1` (RTGL1.dll); the `rt_denoiser` cvar gate is
  app-side so `dhewm3.exe` also needs a rebuild.
- No `GenerateShaderCommon.py` / framebuffer-array regeneration (Option B leaves
  `ShaderCommonCFramebuf.*` and the 78-image layout untouched). Only the NEW prepass shaders
  and any changed GLSL (final composite, optional hitT write in `RtRaygenIndirect.inl`)
  regenerate `.spv` via the existing CMake `GenerateShaders.py` hook; the vendored NRD SPIR-V
  blobs are compiled into the DLL and need no shader-generation step.
  A `GlobalUniform` struct extension for the extra matrices (Stage 3) WOULD run the header
  generator and refresh shaders, but not change framebuffer indices.
- Deploy DLL to `build/rtgl-runtime/bin`, verify hash; A/B same-view screenshots + GPU timing.
- Acceptance: byte-identical at defaults; NRD output stable (no ghosting/fireflies) in
  mc_underground; AMD card passes the Stage-0 feature check and validator.

## Risks / open questions
- Highest risk: Stage 3 Prepass B — undoing the demodulation (recombine `ro_d`/`ro_s`),
  obtaining a valid full-res hitT (`framebufViewDirection.w` is only partial), and scaling
  Doom units vs NRD's meter-based `denoisingRange` / hit-dist A,B,C,D. The two-lobe
  disjoint channels help here (clean diffuse/specular split), so keep `rt_gi_twoLobe 1`.
- `VK_KHR_compute_shader_derivatives` gate may exclude some hardware; decide blob policy.
- NRD_REBLUR_DIFFUSE_SPECULAR may not cleanly express our separate diffuse/specular/indirect
  channel structure; two instances cost more but map better.
- Everything is in the RTGL submodule => commit there and bump the gitlink in the parent,
  as with prior RTGL changes. Nothing pushed without approval.
