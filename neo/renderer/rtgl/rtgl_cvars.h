#ifndef __D3_RTGL_CVARS_H__
#define __D3_RTGL_CVARS_H__

// All RTGL cvars are declared here, defined in rtgl_main.cpp.
// NONE carry CVAR_ARCHIVE: rt_* / r_rtgl_* values must never be persisted
// into the shared DoomConfig.cfg / dhewm.cfg (cross-backend pollution).
// They are CVAR_RENDERER only; pin them via +exec rtgl-debug.cfg if needed.

extern idCVar r_rtgl_enable;        // 0 = stock OpenGL/ARB2, 1 = RTGL1
extern idCVar r_rtgl_overridePath;  // runtime folder (RTGL1.dll, shaders, RTGL1.json)
extern idCVar r_rtgl_dxgi;          // 1 = DXGI/D3D12 swapchain present (default); 0 = native Vulkan present (for RenderDoc capture)

// P2.5 debug / visualization (non-ARCHIVE on purpose)
extern idCVar rt_dbg_colorMode;     // 0 normal, 1 objectID hash, 2 static/dyn, 3 primIdx, 4 entity, 5 material hash
extern idCVar rt_dbg_validateIDs;   // report duplicate uniqueObjectID per frame
extern idCVar rt_dbg_stats;         // throttled per-frame submission stats
extern idCVar rt_dbg_skipSubViews;  // skip mirror/camera/xray subviews
extern idCVar rt_dbg_maxSurfs;
extern idCVar rt_dbg_dumpSurfs;
extern idCVar rt_dbg_dumpMatFilter;      // per-frame surface budget (0 = unlimited)
extern idCVar rt_dbg_bounds;        // reserved: rasterized AABB/normal overlay (P5)
extern idCVar rt_dbg_dumpLights;  // per-light list every N frames (0 = off); view with win_viewlog 1
extern idCVar rt_dbg_printRepeat; // suppress repeated RTGL1 log messages (print 1st, then every N; 0 = off)
extern idCVar rt_dbg_lightViz; // 0 off, 1 solid sphere, 2 wireframe (A: in-scene light gizmos at true radius)
extern idCVar rt_refr_enable;
extern idCVar rt_refr_index;
extern idCVar rt_refr_depth;
extern idCVar rt_mirror_enable;   // 1 = upload SS_SUBVIEW mirror quads as RTGL1 MIRROR primitives (A/B switch)
extern idCVar rt_mirror_grime;    // 0 = clean white mirror, 1 = full grime TGA (LIVE, no restart needed)
extern idCVar rt_mirror_subviewGeom; // 1 = also upload mirror subview drawSurfs into the BLAS (correct reflection culling)
extern idCVar rt_mirror_playerViewer; // 1 = tag the 3rd-person player body as FIRST_PERSON_VIEWER (invisible to primary rays, visible in reflections)
extern idCVar rt_refr_waveSpeed;
extern idCVar rt_refr_waveStrength;
extern idCVar rt_raster_distortion;   // 1 = defer heat haze and air distortion for custom raster pass
extern idCVar rt_raster_distortScale; // global amplitude scale for the custom-pass heat-haze distortion (default 0.25 = 1/4 of the old strength)
extern idCVar rt_raster_distortDepthBias; // occlusion bias for heat-haze quads vs opaque scene (LINEAR eye-distance, world units)
extern idCVar rt_raster_hazeOcclusion;   // 1 = linear-space occlusion for heat haze (default); 0 = disable
extern idCVar rt_dbg_disableRaster;   // DIAG: set RgDrawFrameInfo.disableRasterization (kill RTGL1 rasterizer)
extern idCVar rt_dbg_resetHistory;    // DIAG: set RgDrawFrameInfo.resetHistory (drop temporal accumulation)
extern idCVar rt_dbg_disableRTGeom;   // DIAG: set RgDrawFrameInfo.disableRayTracedGeometry (kill BLAS/RT geometry)
extern idCVar rt_dbg_forceSkyColor;   // DIAG: force RG_SKY_TYPE_COLOR + magenta skyColorDefault (verify grey board == ray-miss background)
extern idCVar rt_decal_mode;         // multiply-blend decals: 0 legacy, 1 baked-alpha cutout, 2 skip, 3 DECAL overlay
extern idCVar rt_decal_multiply;     // 1 = dedicated gl_dst_color,gl_zero multiply-blend WORLD pipeline for `blend filter` decals (default); 0 = baked-alpha A/B
extern idCVar rt_emissive_enable;      // 1 = enable mesh light emission from blend-add surfaces (default 1, 2026-11-14 restored)
extern idCVar rt_emissive_mult;        // global intrinsic emissive radiance (Le) scale, via RgMeshPrimitiveEmissiveRadianceEXT (default 1.0)
extern idCVar rt_emissive_texture;     // 1 = bind additive-lit glow masks as _e texture (default 1)
extern idCVar rt_emissive_indirect;    // 1 = normal emissive meshes reach indirect bounces (default 0); 0 = NO_INDIRECT_EMISSION
extern idCVar rt_gi_twoLobe;          // 1 = Fresnel/metallic-weighted diffuse+GGX lobe split for indirect GI (two-lobe PBR)
extern idCVar rt_gi_specLobeMinProb;  // minimum probability of the specular bounce lobe in two-lobe mode
extern idCVar rt_gi_sampleRadianceClamp; // source energy clamp before ReSTIR (0 = off)
extern idCVar rt_denoiser;            // 0 = A-SVGF (default), 1 = vendored NRD REBLUR_DIFFUSE_SPECULAR
extern idCVar rt_nrdMethod;           // NRD denoiser method (reserved)
extern idCVar rt_nrdMaxHistory;       // NRD maxAccumulatedFrameNum (0 = library default)
extern idCVar rt_nrdHitDistScale;     // scale on NRD REBLUR hit-distance params
extern idCVar rt_nrdValidation;       // NRD OUT_VALIDATION overlay
extern idCVar rt_nrdDisocclusion;     // NRD CommonSettings::disocclusionThreshold (0 = default 0.01)
extern idCVar rt_nrdFastFrames;       // NRD maxFastAccumulatedFrameNum (0 = default 6)
extern idCVar rt_nrdFastClamp;        // NRD fastHistoryClampingSigmaScale (0 = default 2.0)
extern idCVar rt_nrdHistoryFix;       // NRD historyFixFrameNum (0 = default 3)
extern idCVar rt_nrdStabilizedFrames; // NRD maxStabilizedFrameNum (0 = default 63)
extern idCVar rt_nrdPrepassBlur;      // NRD diffusePrepassBlurRadius (0 = default 30 px)
extern idCVar rt_nrdMaxBlur;          // NRD maxBlurRadius (0 = default 30 px)
extern idCVar rt_nrdLobeAngle;        // NRD lobeAngleFraction (0 = default 0.15)
extern idCVar rt_nrdPlaneDist;        // NRD planeDistanceSensitivity (0 = default 0.02)
extern idCVar rt_nrdAntilagOff;       // 1 = inert NRD ReblurAntilagSettings (A/B)
extern idCVar rt_spectrum_mode;        // invisible-ink spectrum surface gate: 0 always show / 1 faithful (default) / 2 always hide
extern idCVar rt_spectrum_additive;    // 1 = additive blend for spectrum surfaces (default); 0 = legacy alpha blend
extern idCVar rt_normalmap_enable;   // 1 = bind Doom3 bump stages as in-memory normal maps (Plan B, default 1)
extern idCVar rt_ui_enable;          // 1 = compose in-game 2D GUI (console/menu/HUD) as RTGL1 swapchain overlays (default 1)
extern idCVar rt_ui_flipY;           // 1 = vertically flip the 2D overlay (if console/HUD renders upside down)
extern idCVar rt_ui_worldGuis;       // 1 = draw in-world interactive GUI surfaces (terminals/keypads/screens)
extern idCVar rt_ui_worldGuisFlipY;  // 1 = vertically flip in-world GUI overlay (safety net for Y convention)
extern idCVar rt_ui_worldGuisMode;   // 1 = WORLD raster (depth-tested vs scene); 0 = old swapchain (no depth)
extern idCVar rt_ui_worldGuisDepthBias; // pull GUI slightly toward camera to win depth test on coplanar wall
extern idCVar rt_ui_guiEmit_enable;   // 1 = upload a flat-colour BLAS proxy quad per GUI (reflections/GI/bounces see the screen emission)
extern idCVar rt_ui_guiEmit_radiance; // intrinsic radiance of the GUI emit proxy (shared by reflections/indirect/fog surfels)
extern idCVar rt_ui_guiEmit_depthPush; // world units to move the BLAS emit proxy toward the camera (avoids coplanar occlusion by the panel's opaque BLAS face)
extern idCVar rt_ui_guiEmit_pushMode; // 1 = along the geometric face normal (default, angle-independent depth advantage); 0 = along the view ray (screen proj unchanged)
extern idCVar rt_ui_guiEmit_debug;   // 1 = print per-panel proxy placement; 2 = also emit rt_dbg_lightViz gizmo; 0 = off
extern idCVar rt_ui_guiEmit_viewIndependent; // 1 = view-independent per-map proxy union; 0 = legacy visible-only (A/B)
extern idCVar rt_ui_guiEmit_nee;            // 1 = analytic light-grid/NEE lights for cached GUI panels
extern idCVar rt_ui_guiEmit_neeScale;       // scale on analytic GUI NEE light intensity
extern idCVar rt_ui_guiEmit_neeFreezeColor; // 1 = freeze analytic GUI light colour at first observation
extern idCVar rt_ui_guiEmit_neeMaxLights;   // max analytic GUI lights per frame
extern idCVar rt_ui_guiEmit_neeDepth;       // OBB depth in front of the panel for NEE
extern idCVar rt_ui_guiEmit_neeDisableBlas; // 1 = suppress BLAS indirect emission via NO_INDIRECT_EMISSION
extern idCVar rt_eye_worldRaster;    // 1 = route eyeball/iris materials through WORLD raster (alpha-tested, depth-tested) instead of ray-traced BLAS
extern idCVar rt_eye_depthPush;      // Doom-unit camera-ward push for coplanar iris quads (rt_eye_worldRaster only)
extern idCVar rt_pbr_enable;         // 1 = assign per-material PBR roughness/metallic from pbr_materials.cfg + heuristics
extern idCVar rt_pbr_roughnessScale; // global multiplier on per-material PBR roughness (default 1.0)
extern idCVar rt_pbr_metallicScale;  // global multiplier on per-material PBR metallic (default 1.0)

// P4 lights / sky / illumination (non-ARCHIVE on purpose)
extern idCVar rt_light_enable;          // master switch for viewLight -> RgLight upload
extern idCVar rt_light_intensity;       // global scale on imported (sphere/spot) light intensity
extern idCVar rt_light_dirIntensity; // dedicated illuminance (lux) for parallel/directional lights
extern idCVar rt_light_skipParallel; // default 0: import bounded p.parallel lights (2026-11-14 restored); 1 = skip (avoids global-sun view pop)
extern idCVar rt_light_radiusScale;     // scale on spherical/spot light radius
extern idCVar rt_light_sizeExponent;    // auto intensity *= (extent/refRadius)^sizeExponent; 0 = flat legacy (default 2)
extern idCVar rt_light_refRadius;       // extent normalization for sizeExponent (default 256)
extern idCVar rt_light_maxLights;       // budget cap (< 4096), 0 = unlimited
extern idCVar rt_light_spotAngle;       // outer cone angle (deg) for projected/cookie lights
extern idCVar rt_light_skipFog;         // skip fog lights (no direct RgLight equivalent)
extern idCVar rt_light_skipBlend;       // skip blend lights (subtractive, no RTGL1 equivalent)
extern idCVar rt_light_skipNoShadows;   // skip noShadow lights (or keep as unshadowed = all RT lights are shadowed)
extern idCVar rt_light_skipSkyLights;   // skip fake ambient sky point lights (lights/*sky*, e.g. light_4874 outside kitchen)
extern idCVar rt_light_skipNoInteractions; // 0 = keep lights without visible surface interactions (avoids view-edge popping)
extern idCVar rt_light_maxRadius;          // skip lights with raw radius > maxRadius (default 3500, culls sky domes >4800)
extern idCVar rt_light_cullFrustumBounds;  // 0 = off, let GPU OBB clipping handle light volume bounds (default 0)
extern idCVar rt_light_useBoundsAndCookie; // 1 = pass Doom 3 OBB/frustum lightProject + cookie/falloff textures to RTGL1
extern idCVar rt_light_stableSet;         // 1 = upload a view-independent union of all seen lights (decouple volumetric injection from per-view culled viewLights)
extern idCVar rt_light_worldSet;          // Tier C: 1 = upload authoritative tr.primaryWorld->lightDefs[]; 0 = legacy viewLights/stableSet
extern idCVar rt_sun_enable;            // inject one directional "sun" (debug / ambient fill)
extern idCVar rt_sun_intensity;         // sun illuminance (lux-like)
extern idCVar rt_sun_dirX;              // sun direction (from sun toward scene)
extern idCVar rt_sun_dirY;
extern idCVar rt_sun_dirZ;
extern idCVar rt_sky_colorR;            // sky backdrop + sky-light color (linear 0..1)
extern idCVar rt_sky_colorG;
extern idCVar rt_sky_colorB;
extern idCVar rt_sky_brightness;        // skyColorMultiplier (visible backdrop)
extern idCVar rt_sky_light;             // skyLightMultiplier (indirect/ambient fill)
extern idCVar rt_sky_lightScale;        // live skyLightScale
extern idCVar rt_bounce_enableSecond;   // enableSecondBounceForIndirect
extern idCVar rt_bounce_maxShadows;     // maxBounceShadows (shadow rays)
extern idCVar rt_gi_sensitivity;        // directDiffuseSensitivityToChange
extern idCVar rt_gi_specularSensitivity; // specularSensitivityToChange (0 = stable specular, no antilag history flush)

// P7 volumetric fog (non-ARCHIVE on purpose)
extern idCVar rt_volume_enable;          // 0 = none, 1 = volumetric, 2 = simple depth-based fog
extern idCVar rt_volume_scatter;         // scattering/density (=extinction proxy) for indoor default fog
extern idCVar rt_volume_ambient;         // constant ambient in-scatter; fallback when no portal-visible light
extern idCVar rt_volume_far;             // max volumetric distance in Doom units
extern idCVar rt_volume_assymetry;       // HG/Schlick phase g [-1..1]
extern idCVar rt_volume_lightMult;       // multiplier on the selected volumetric light
extern idCVar rt_volume_emissive;        // 1 = inject static emissive surfaces into volumetric fog (ILLUMINATION_VOLUME)
extern idCVar rt_volume_emissive_mult;   // intensity of the emissive-surface contribution to volumetric fog
extern idCVar rt_volumetric_select;      // 1 = pick portal-visible light with largest screen area
// All-light volumetric fog (P1): gate + independent injection intensity.
extern idCVar rt_volume_allLights;       // 1 = inject all lights into volumetric fog (P1 compute pass)
extern idCVar rt_volume_allLights_mult;  // intensity of the all-light injection (independent of other mults)
// P5: runtime tuning of the per-light volumetric fog shadow maps (P2/P3).
extern idCVar rt_volume_shadowMapSize;    // active octahedral shadow-map resolution (default 128)
extern idCVar rt_volume_shadowBias;       // constant depth bias in world units (default 2.0)
extern idCVar rt_volume_shadowBiasSlope;  // slope depth bias per world unit (default 0.01)
extern idCVar rt_volume_maxLightsPerCell; // per-froxel light cap (default 16)
extern idCVar rt_volume_pointShadows;     // 1 = trace/use point-light shadow maps; 0 = leaking (V=1)

#endif // __D3_RTGL_CVARS_H__
