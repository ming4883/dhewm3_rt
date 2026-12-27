#include "sys/platform.h"
#include "framework/Common.h"
#include "framework/Session.h"
#include "idlib/Str.h"

#ifdef D3_RTGL

#include "renderer/rtgl/rtgl_internal.h"

// ===========================================================================
// P2 - Geometry submission (+ camera) and P2.5 debug instrumentation
//
// Injection: R_IssueRenderCommands() (RenderSystem.cpp) calls
// RTGL_SubmitCommands( frameData->cmdHead ) in RT mode before the command
// chain is cleared. We walk RC_DRAW_VIEW commands: the first non-subview view
// supplies the camera, every view contributes viewDef->drawSurfs as RTGL1
// mesh primitives.
//
// Units: geometry is submitted in RAW Doom engine units. RTGL1 does NOT scale
// runtime vertices by worldScale (GLTF-only), so P4 lights use the same raw
// units. worldScale documents the physical unit for intensity semantics.
//
// ID stability: static world surfaces derive uniqueObjectID from their
// srfTriangles_t pointer (stable for the map's life). Dynamic entities derive
// it from renderWorld entityDef->index plus a FNV-1a hash of
// (srfTriangles_t*, idMaterial*), both stable for the map's life, so the ID
// does NOT change when culling reorders the per-frame drawSurf list.
// ===========================================================================

static idList<RgPrimitiveVertex> s_verts;
static idList<uint32_t>          s_indices;
static idList<uint64_t>          s_objectIDs;       // P2.5 rt_dbg_validateIDs
static bool                      s_submittedThisFrame = false;
static bool                      s_dumpSurfsThisFrame = false;

// 2026-12-05 (mirror reflection culling fix): srfTriangles_t pointers already
// uploaded this frame. The mirror subview's drawSurfs overlap the primary
// view's, and RTGL1's InsertPrimitiveInfo dedups by uniqueObjectID
// (Scene.cpp:769-790). Static surfaces use objectID = hash(tri), and dynamic
// ones = (entityIndex+1)<<32 | hash(tri, material); both are stable, so a
// second upload of the same surface is reliably rejected. Deduping by the tri
// pointer here keeps the union of the two culled sets stable.
static idList<const srfTriangles_t*> s_submittedGeom;

// Stable ID: FNV-1a hash of the drawSurf's IDENTITY, not its position in the
// culled drawSurf list. Both pointers are stable for the map's life:
//   surf->geo      -> idBlockAlloc<srfTriangles_t, 256> (tr_trisurf.cpp:127)
//   surf->material -> idMaterial decl in the decl manager
// surf->space (viewEntity_t*) is deliberately NOT included: it is
// R_ClearedFrameAlloc'd per view, so hashing it would reintroduce instability.
// R_AddAmbientDrawsurfs shares one srfTriangles_t across many drawSurfs with
// different materials, so (geo, material) distinguishes them.
static uint32_t RTGL_StableSurfHash( const void *geo, const void *material ) {
    uint64_t h = 1469598103934665603ULL;
    const uint64_t ptrs[ 2 ] = { (uint64_t)(uintptr_t)geo,
                                 (uint64_t)(uintptr_t)material };
    for ( int k = 0; k < 2; k++ ) {
        for ( int b = 0; b < 8; b++ ) {
            h ^= (uint8_t)( ptrs[ k ] >> ( b * 8 ) );
            h *= 1099511628211ULL;
        }
    }
    h ^= h >> 32;
    return (uint32_t)h;
}

static bool RTGL_WasGeomSubmitted( const srfTriangles_t *tri ) {
    for ( int i = 0; i < s_submittedGeom.Num(); i++ ) {
        if ( s_submittedGeom[i] == tri ) { return true; }
    }
    return false;
}

// P9: active "spectrum" (invisible-ink) light values collected from this
// frame's viewLights. Doom 3 spectrum values seen in the shipped materials are
// small integers (1, 2, 30, 31), so a fixed array + manual dedup is enough and
// avoids relying on idList member APIs.
static int                       s_activeSpectrums[ 64 ];
static int                       s_numActiveSpectrums = 0;

static idList<rtglDeferredPostSurf_t> g_deferredPostSurfs;

// Per-frame payload handed to RTGL1 through
// RgDrawFrameCustomPassParams.pUserData. Filled by RTGL_BuildHeatHazePayload()
// from the intercepted heat-haze quads; read by RTGL_EndFrame(). Kept as a
// plain POD so the DLL can reinterpret it without any ABI change.
static RgCustomPassHeatHazeFrame g_heatHazePayload = {};

RgCustomPassHeatHazeFrame * RTGL_GetHeatHazePayload( void ) {
    return &g_heatHazePayload;
}

// DIAG: decode RgMeshPrimitiveFlags into a compact readable string so a full
// surface dump can immediately reveal SKY_VISIBILITY / SKY / WATER / GLASS etc.
static void RTGL_FormatPrimFlags( RgMeshPrimitiveFlags f, char *out, int outSize ) {
    struct FlagName { RgMeshPrimitiveFlags bit; const char *name; };
    static const FlagName kFlags[] = {
        { RG_MESH_PRIMITIVE_ALPHA_TESTED,           "ALPHA_TESTED" },
        { RG_MESH_PRIMITIVE_TRANSLUCENT,            "TRANSLUCENT" },
        { RG_MESH_PRIMITIVE_SKY,                    "SKY" },
        { RG_MESH_PRIMITIVE_MIRROR,                 "MIRROR" },
        { RG_MESH_PRIMITIVE_GLASS,                  "GLASS" },
        { RG_MESH_PRIMITIVE_WATER,                  "WATER" },
        { RG_MESH_PRIMITIVE_DONT_GENERATE_NORMALS,  "DONT_GEN_NRM" },
        { RG_MESH_PRIMITIVE_FORCE_EXACT_NORMALS,    "EXACT_NRM" },
        { RG_MESH_PRIMITIVE_MIRROR_IF_SMOOTH,       "MIRROR_IF_SMOOTH" },
        { RG_MESH_PRIMITIVE_GLASS_IF_SMOOTH,        "GLASS_IF_SMOOTH" },
        { RG_MESH_PRIMITIVE_IGNORE_REFRACT_AFTER,   "IGNORE_REFRACT_AFTER" },
        { RG_MESH_PRIMITIVE_ACID,                   "ACID" },
        { RG_MESH_PRIMITIVE_THIN_MEDIA,             "THIN_MEDIA" },
        { RG_MESH_PRIMITIVE_SKY_VISIBILITY,         "SKY_VISIBILITY" },
        { RG_MESH_PRIMITIVE_DECAL,                  "DECAL" },
        { RG_MESH_PRIMITIVE_EXPORT_INVERT_NORMALS,  "INVERT_NRM" },
        { RG_MESH_PRIMITIVE_NO_SHADOW,              "NO_SHADOW" },
        { RG_MESH_PRIMITIVE_NO_MOTION_VECTORS,      "NO_MOTION" },
        { RG_MESH_PRIMITIVE_ADDITIVE_ONE_ONE,       "ONE_ONE" },
        { RG_MESH_PRIMITIVE_MULTIPLY_BLEND,         "MULTIPLY" },
    };
    if ( outSize <= 0 ) { return; }
    out[0] = 0;
    int len = 0;
    for ( int i = 0; i < (int)( sizeof( kFlags ) / sizeof( kFlags[0] ) ); i++ ) {
        if ( ( f & kFlags[i].bit ) == 0 ) { continue; }
        int n = idStr::snPrintf( out + len, outSize - len, "%s%s",
                                 len > 0 ? "|" : "", kFlags[i].name );
        if ( n < 0 || n >= outSize - len ) { break; }
        len += n;
    }
    if ( len == 0 ) {
        idStr::snPrintf( out, outSize, "NONE" );
    }
}

void RTGL_ClearDeferredPostSurfs( void ) {
    g_deferredPostSurfs.SetNum( 0, false );
}

bool RTGL_HasDeferredPostSurfs( void ) {
    return g_deferredPostSurfs.Num() > 0;
}

int RTGL_GetNumDeferredPostSurfs( void ) {
    return g_deferredPostSurfs.Num();
}

const rtglDeferredPostSurf_t * RTGL_GetDeferredPostSurf( int index ) {
    if ( index >= 0 && index < g_deferredPostSurfs.Num() ) {
        return &g_deferredPostSurfs[index];
    }
    return NULL;
}

static void RTGL_CollectDeferredPostSurf( const drawSurf_t *surf, const float *sregs, int ordinal ) {
    if ( !surf || !surf->material || !surf->geo ) {
        return;
    }
    rtglDeferredPostSurf_t defSurf;
    defSurf.material = surf->material;
    defSurf.geo = surf->geo;
    defSurf.space = surf->space;
    defSurf.sort = surf->sort;
    defSurf.numRegisters = 0;
    if ( sregs && surf->material ) {
        int nReg = surf->material->GetNumRegisters();
        if ( nReg > MAX_RTGL_DEFERRED_REGISTERS ) nReg = MAX_RTGL_DEFERRED_REGISTERS;
        defSurf.numRegisters = nReg;
        for ( int r = 0; r < nReg; r++ ) {
            defSurf.registers[r] = sregs[r];
        }
    }
    const char *nrm = RTGL_NormalMapName( surf->material );
    const char *msk = RTGL_HeatHazeMaskName( surf->material );
    defSurf.normalMapName = nrm ? nrm : "";
    defSurf.maskName = msk ? msk : "";
    defSurf.scroll[0] = 0.0f;
    defSurf.scroll[1] = 0.0f;
    defSurf.deformMag = 1.0f;

    for ( int i = 0; i < surf->material->GetNumStages(); i++ ) {
        const shaderStage_t *st = surf->material->GetStage( i );
        if ( st && st->newStage && sregs ) {
            if ( st->newStage->numVertexParms > 0 ) {
                defSurf.scroll[0] = sregs[ st->newStage->vertexParms[0][0] ];
                defSurf.scroll[1] = sregs[ st->newStage->vertexParms[0][1] ];
            }
            if ( st->newStage->numVertexParms > 1 ) {
                defSurf.deformMag = sregs[ st->newStage->vertexParms[1][0] ];
            }
            break;
        }
    }

    g_deferredPostSurfs.Append( defSurf );
}

static uint32_t RTGL_HashPtr( const void *p ) {
    uint64_t v = (uint64_t)(uintptr_t)p;
    v ^= v >> 33; v *= 0xff51afd7ed558ccdULL;
    v ^= v >> 33; v *= 0xc4ceb9fe1a85ec53ULL;
    v ^= v >> 33;
    return (uint32_t)v;
}

static uint32_t RTGL_HashStr( const char *s ) {
    uint32_t h = 2166136261u;
    if ( s ) { for ( ; *s; s++ ) { h ^= (uint8_t)(*s); h *= 16777619u; } }
    return h;
}

RgColor4DPacked32 RTGL_DebugColor( int mode, uint64_t objectID, int ordinal,
                                    int entityIndex, const char *matName, bool isStatic ) {
    uint32_t h;
    switch ( mode ) {
        case 1:  h = (uint32_t)( objectID ^ (objectID >> 32) ); break;
        case 2:  return isStatic ? RTGL_PackColorF( 0.20f, 0.90f, 0.25f, 1.0f )
                                 : RTGL_PackColorF( 0.95f, 0.25f, 0.20f, 1.0f );
        case 3:  h = (uint32_t)ordinal * 2654435761u; break;
        case 4:  h = (uint32_t)(entityIndex + 1) * 2654435761u; break;
        case 5:  h = RTGL_HashStr( matName ); break;
        default: return RTGL_White();
    }
    float r = (float)( (h      ) & 0xFF ) / 255.0f * 0.8f + 0.2f;
    float g = (float)( (h >>  8) & 0xFF ) / 255.0f * 0.8f + 0.2f;
    float b = (float)( (h >> 16) & 0xFF ) / 255.0f * 0.8f + 0.2f;
    return RTGL_PackColorF( r, g, b, 1.0f );
}

void RTGL_SubmitBeginFrame( void ) {
    s_verts.Clear();
    s_indices.Clear();
    s_objectIDs.Clear();
    s_submittedGeom.Clear();
    s_submittedThisFrame = false;
    RTGL_ClearDeferredPostSurfs();
    memset( &g_heatHazePayload, 0, sizeof( g_heatHazePayload ) );
}

static void RTGL_UploadCamera( const viewDef_t *view ) {
    if ( !rg.rgUploadCamera ) {
        return;
    }
    const renderView_t &rv = view->renderView;

    RgCameraInfo cam = {};
    cam.sType = RG_STRUCTURE_TYPE_CAMERA_INFO;
    cam.pNext = NULL;
    cam.flags = 0;
    cam.position = RTGL_V3( rv.vieworg.x, rv.vieworg.y, rv.vieworg.z );
    // RTGL1 builds forward = cross( up, right ). For Doom's right-handed
    // viewaxis (axis[0]=forward, axis[1]=left, axis[2]=up),
    // cross( axis[2], -axis[1] ) = axis[0]. So up = axis[2], right = -axis[1].
    cam.up    = RTGL_V3(  rv.viewaxis[2].x, rv.viewaxis[2].y, rv.viewaxis[2].z );
    cam.right = RTGL_V3( -rv.viewaxis[1].x, -rv.viewaxis[1].y, -rv.viewaxis[1].z );
    float fovY = rv.fov_y;
    if ( fovY <= 0.0f ) { fovY = 74.0f; }
    cam.fovYRadians = fovY * ( 3.14159265358979323846f / 180.0f );
    float w = ( g_rtglWidth  > 0 ) ? (float)g_rtglWidth  : 640.0f;
    float h = ( g_rtglHeight > 0 ) ? (float)g_rtglHeight : 480.0f;
    cam.aspect = w / h;
    cam.cameraNear = r_znear.GetFloat();
    if ( cam.cameraNear <= 0.0f ) { cam.cameraNear = 3.0f; }
    cam.cameraFar = 10000.0f;
    cam.pView = NULL;

    RgResult r = rg.rgUploadCamera( &cam );
    if ( r != RG_RESULT_SUCCESS ) {
        common->Warning( "[RTGL] rgUploadCamera failed (%s)", RTGL_ResultString( r ) );
    }
}

// P9: reconstruct Doom 3's invisible-ink gate (Interaction.cpp:894:
// shader->Spectrum() == lightShader->Spectrum()) that RTGL's interaction-free
// submission bypassed. Geometry is submitted BEFORE lights in
// RTGL_SubmitFrameCommands, so scan the viewLights chains ourselves up front
// and remember which spectrum values are active this frame.
static void RTGL_ScanActiveSpectrums( const void *cmdHead ) {
    s_numActiveSpectrums = 0;
    const emptyCommand_t *cmd = (const emptyCommand_t *)cmdHead;
    for ( const emptyCommand_t *c = cmd; c; c = (const emptyCommand_t *)c->next ) {
        if ( c->commandId != RC_DRAW_VIEW ) { continue; }
        const drawSurfsCommand_t *dv = (const drawSurfsCommand_t *)c;
        const viewDef_t *v = dv->viewDef;
        if ( !v ) { continue; }
        // Match the geometry/light walkers' subview policy so the active set
        // corresponds to lights from the same views we render.
        if ( rt_dbg_skipSubViews.GetBool() &&
             ( v->isSubview || v->isMirror || v->isXraySubview ) ) {
            continue;
        }
        for ( const viewLight_t *vl = v->viewLights; vl; vl = vl->next ) {
            const idMaterial *ls = vl->lightShader;
            if ( !ls ) { continue; }
            int sp = ls->Spectrum();
            if ( sp == 0 ) { continue; }
            bool found = false;
            for ( int k = 0; k < s_numActiveSpectrums; k++ ) {
                if ( s_activeSpectrums[ k ] == sp ) { found = true; break; }
            }
            if ( !found && s_numActiveSpectrums < 64 ) {
                s_activeSpectrums[ s_numActiveSpectrums++ ] = sp;
            }
        }
    }
}

static bool RTGL_SpectrumVisible( const idMaterial *mat ) {
    int sp = mat ? mat->Spectrum() : 0;
    if ( sp == 0 ) { return true; }            // ordinary surface: unaffected
    int mode = rt_spectrum_mode.GetInteger();
    if ( mode == 0 ) { return true; }           // always show (legacy RTGL bug)
    if ( mode == 2 ) { return false; }          // always hide (kill switch)
    // mode 1 (default): faithful gate -- visible only where a light of the
    // same spectrum is active this frame.
    for ( int k = 0; k < s_numActiveSpectrums; k++ ) {
        if ( s_activeSpectrums[ k ] == sp ) { return true; }
    }
    return false;
}

// Mirror of RTGL1 VulkanDevice.cpp:IsRasterized() (VulkanDevice.cpp:1554).
// Primitives taking this path go straight into the WORLD raster pass with the
// PRIMARY camera's view/proj; they never enter the TLAS, so the
// FIRST_PERSON_VIEWER instance mask cannot hide them from the main view.
// Keep the two predicates in sync: adding a raster-only flag here without
// adding it in RTGL1 would reintroduce a leak.
static bool RTGL_WillBeRasterized( const RgMeshInfo &mesh,
                                   const RgMeshPrimitiveInfo &prim ) {
    if ( prim.flags & RG_MESH_PRIMITIVE_DECAL ) { return true; }
    if ( prim.flags & RG_MESH_PRIMITIVE_SKY ) { return true; }
    if ( !( prim.flags & RG_MESH_PRIMITIVE_GLASS ) &&
         !( mesh.flags & RG_MESH_FORCE_GLASS ) &&
         !( prim.flags & RG_MESH_PRIMITIVE_WATER ) &&
         !( mesh.flags & RG_MESH_FORCE_WATER ) &&
         !( prim.flags & RG_MESH_PRIMITIVE_ACID ) ) {
        if ( prim.flags & RG_MESH_PRIMITIVE_TRANSLUCENT ) { return true; }
        // MESH_TRANSLUCENT_ALPHA_THRESHOLD = 0.98f (RTGL/Source/Const.h:55);
        // alpha is the top byte of RgColor4DPacked32 (Utils.h:326).
        const float alpha = float( ( uint32_t( prim.color ) >> 24 ) & 255u ) / 255.0f;
        if ( alpha < 0.98f ) { return true; }
    }
    return false;
}

static void RTGL_SubmitSurf( const drawSurf_t *surf, int ordinal,
                             const idVec3 &camPos, bool firstPersonViewer ) {
    g_rtglStats.drawSurfsSeen++;

    if ( !surf || !surf->geo || !surf->material ) {
        g_rtglStats.skippedSurfs++; g_rtglStats.skippedNoGeo++; return;
    }

    if ( s_dumpSurfsThisFrame ) {
        const char *filter = rt_dbg_dumpMatFilter.GetString();
        const char *mName = surf->material ? surf->material->GetName() : "<null>";
        bool match = true;
        if ( filter && filter[0] != '\0' ) {
            match = ( idStr::FindText( mName, filter, false ) >= 0 );
        } else {
            // DIAG: FULL dump (no default filter). The grey-board source is a
            // sky/ray-miss region whose brush is MC_OPAQUE + sort=0 + DFRM_NONE,
            // which the old default filter excluded. Dump EVERY surface so the
            // culprit can be identified by its classification tags below.
            match = true;
        }
        if ( match ) {
            const viewEntity_t *sp = surf->space;
            const char *modelName = ( sp && sp->entityDef && sp->entityDef->parms.hModel )
                                    ? sp->entityDef->parms.hModel->Name() : "world";
            const bool dSky  = RTGL_IsSkySurface( surf->material );
            const bool dHaze = RTGL_IsHeatHazeOrPostProcess( surf->material );
            const bool dPost = ( surf->material->GetSort() >= SS_POST_PROCESS );
            common->Printf( "[RTGL_SURF_DUMP] #%03d model='%s' mat='%s' matPtr=0x%p cov=%d sort=%.1f deform=%d stages=%d verts=%d idx=%d [sky=%d haze=%d post=%d]\n",
                            ordinal, modelName, mName, (void*)surf->material,
                            (int)surf->material->Coverage(), surf->material->GetSort(),
                            (int)surf->material->Deform(), surf->material->GetNumStages(),
                            surf->geo ? surf->geo->numVerts : 0, surf->geo ? surf->geo->numIndexes : 0,
                            dSky ? 1 : 0, dHaze ? 1 : 0, dPost ? 1 : 0 );
            for ( int s = 0; s < surf->material->GetNumStages(); s++ ) {
                const shaderStage_t *st = surf->material->GetStage( s );
                if ( !st ) continue;
                const char *imgName = ( st->texture.image ) ? st->texture.image->imgName.c_str() : "<none>";
                common->Printf( "    stage %d: light=%d srcB=0x%x dstB=0x%x tex='%s'\n",
                                s, st->lighting, ( st->drawStateBits & GLS_SRCBLEND_BITS ),
                                ( st->drawStateBits & GLS_DSTBLEND_BITS ), imgName );
                if ( st->newStage ) {
                    for ( int fp = 0; fp < st->newStage->numFragmentProgramImages; fp++ ) {
                        const idImage *fpi = st->newStage->fragmentProgramImages[fp];
                        common->Printf( "        fragmentMap %d: '%s'\n", fp, fpi ? fpi->imgName.c_str() : "<null>" );
                    }
                }
            }
        }
    }
    // P9: invisible-ink spectrum gate. Restore Doom 3's Interaction.cpp:894
    // rule (surface spectrum must equal the illuminating light's spectrum)
    // that RTGL's interaction-free submission bypassed. Drop a Spectrum()!=0
    // surface unless a matching spectrum light is active this frame. Placed
    // after the dump block so rt_dbg_dumpSurfs still reports these surfaces.
    if ( !RTGL_SpectrumVisible( surf->material ) ) {
        if ( s_dumpSurfsThisFrame ) {
            common->Printf( "[RTGL_SPECTRUM_DROP] #%03d mat='%s' spectrum=%d activeSpectrums=%d -> NOT uploaded\n",
                            ordinal, surf->material->GetName(),
                            surf->material->Spectrum(), s_numActiveSpectrums );
        }
        g_rtglStats.skippedSurfs++;
        return;
    }
    // --- P3 material classification (needed early: the effect/vertex-color
    //     path below consults primFlags for the true ONE,ONE additive flag) ---
    RgMeshPrimitiveFlags primFlags = 0;
    float emissive = 0.0f;
    RTGL_ClassifyMaterial( surf->material, &primFlags, &emissive );

    const srfTriangles_t *tri = surf->geo;
    if ( tri->numVerts <= 0 || tri->numIndexes <= 0 || !tri->verts || !tri->indexes ) {
        g_rtglStats.skippedSurfs++; g_rtglStats.skippedNoVerts++; return;
    }
    const float *sregs = surf->shaderRegisters;
    if ( !sregs && surf->material ) {
        sregs = surf->material->ConstantRegisters();
    }
    float sort = surf->material->GetSort();
    // Post-process / heat-haze surfaces carry NO diffuse texture (stage 0
    // tex='<none>'); if uploaded to RTGL1 world rasterizer or BLAS they fall
    // back to the white 1x1 texture and become a solid grey quad (the classic
    // func_static_52844 / textures/sfx/vp1 artifact). Drop them UNCONDITIONALLY.
    // Gate on the engine semantic (sort >= SS_POST_PROCESS) as a hard floor in
    // addition to the shader-semantic detector, so no single detector can leak.
    const bool isPostProcess = ( sort >= SS_POST_PROCESS );
    const bool isHeatHaze = RTGL_IsHeatHazeOrPostProcess( surf->material );
    if ( isPostProcess || isHeatHaze ) {
        if ( s_dumpSurfsThisFrame ) {
            common->Printf( "[RTGL_HAZE_DROP] #%03d mat='%s' sort=%.1f deform=%d "
                            "byPostProcess=%d byDetector=%d deferred=%d -> NOT uploaded\n",
                            ordinal, surf->material->GetName(), sort,
                            (int)surf->material->Deform(),
                            isPostProcess ? 1 : 0, isHeatHaze ? 1 : 0,
                            rt_raster_distortion.GetBool() ? 1 : 0 );
        }
        if ( rt_raster_distortion.GetBool() ) {
            RTGL_CollectDeferredPostSurf( surf, sregs, ordinal );
        }
        g_rtglStats.skippedSurfs++;
        return;
    }
    // SS_SUBVIEW (sort=-3) mirror quads: RTGL_ClassifyMaterial tagged them
    // RG_MESH_PRIMITIVE_MIRROR. Do NOT drop them -- upload as reflective
    // geometry (RTGL1 reflect loop). Other negative-sort subviews (GUI /
    // viewscreen / remote render) stay dropped.
    const bool isMirror = ( primFlags & RG_MESH_PRIMITIVE_MIRROR ) != 0;
    if ( ( sort < 0.0f && !isMirror ) || sort >= SS_POST_PROCESS ) {
        if ( s_dumpSurfsThisFrame && sort < 0.0f ) {
            common->Printf( "[RTGL_SUBVIEW_DROP] #%03d mat='%s' sort=%.1f -> NOT uploaded (non-mirror subview)\n",
                            ordinal, surf->material->GetName(), sort );
        }
        g_rtglStats.skippedSurfs++; return;
    }
    if ( isMirror && s_dumpSurfsThisFrame ) {
        common->Printf( "[RTGL_MIRROR] #%03d mat='%s' sort=%.1f -> uploaded as ray-traced MIRROR\n",
                        ordinal, surf->material->GetName(), sort );
    }
    // Carrier surfaces such as textures/common/entityGui have 0 shader stages
    // (IsDrawn() is true only because entityGui != 0) and sort == SS_MEDIUM.
    // In the GL backend they execute 0 stage passes; uploading them here with
    // texName == NULL would draw an opaque white rectangle over the GUI panel.
    if ( surf->material->GetNumStages() <= 0 ) {
        g_rtglStats.skippedSurfs++; return;
    }

    // Drop 2004 legacy polygonal flashlight beam quads (`models/items/flashlight/beam1`
    // and `beam2`). In Doom 3 these were flat billboard quads designed for two-pass
    // destination-alpha masking with dust.tga. In RTGL1 path tracing they render as
    // giant opaque/glowing white sheets covering half the screen, while real 3D
    // spotlight volumetrics and cookie lighting replace them.
    if ( idStr::FindText( surf->material->GetName(), "flashlight/beam", false ) >= 0 ) {
        g_rtglStats.skippedSurfs++;
        return;
    }

    // When refraction is disabled via cvar, drop heat haze / post-process surfaces
    // to prevent fallback to untextured gray quads.
    if ( !rt_refr_enable.GetBool() && RTGL_IsHeatHazeOrPostProcess( surf->material ) ) {
        g_rtglStats.skippedSurfs++;
        return;
    }

    // P3: decal skip mode (rt_decal_mode == 2): guaranteed removal of the
    // transparent/bright decal quads, as a clean fallback / comparison.
    if ( rt_decal_mode.GetInteger() == 2 && RTGL_IsDecal( surf->material ) ) {
        g_rtglStats.skippedSurfs++;
        return;
    }

    // --- stable object id ---
    // The low 32 bits MUST be stable from frame to frame: RTGL1's
    // GeomInfoManager::FindPrevFrameData matches previous-frame geometry by
    // (uniqueObjectID, primitiveIndexInMesh) and only checks vertexCount /
    // indexCount. The old `+ ordinal` used a per-frame drawSurf walk counter,
    // so camera rotation / culling changes shifted every ID onto a DIFFERENT
    // primitive. When vertex/index counts coincidentally matched, prevPositions
    // was read from the wrong primitive's vertex range -> huge bogus motion
    // vectors (isolated bright squares in the motion-vector debug view) and
    // forced SVGF history resets. Confirmed by the rt_dbg_dumpGeomPrev
    // instrumentation: 176/198 IDs changed geometry across two consecutive
    // frames, with prevBase pointing to the preceding ID's curBase.
    // srfTriangles_t* is stable for the map's life (same source as the static
    // branch's HashPtr(tri)); RTGL_StableSurfHash is 32-bit, so this fits the
    // existing layout with no ABI change.
    const viewEntity_t *space = surf->space;
    bool isStatic = ( space == NULL ) || ( space->entityDef == NULL );
    int  entityIndex = isStatic ? -1 : space->entityDef->index;
    uint64_t objectID;
    if ( isStatic ) {
        objectID = 1ULL + (uint64_t)RTGL_HashPtr( tri );
    } else {
        objectID = 0x100000000ULL + ( (uint64_t)( entityIndex + 1 ) << 32 )
                 + (uint64_t)RTGL_StableSurfHash( tri, surf->material );
    }

    // P2.5: uniqueness check across this frame
    if ( rt_dbg_validateIDs.GetBool() ) {
        for ( int k = 0; k < s_objectIDs.Num(); k++ ) {
            if ( s_objectIDs[k] == objectID ) { g_rtglStats.idCollisions++; break; }
        }
        s_objectIDs.Append( objectID );
    }

    // --- idDrawVert -> RgPrimitiveVertex ---
    int nv = tri->numVerts;
    int ni = tri->numIndexes;
    s_verts.SetNum( nv );
    memset( s_verts.Ptr(), 0, nv * sizeof( RgPrimitiveVertex ) );
    // --- Align uploaded vertex normals to RTGL1's geometric hemisphere ----
    // HitInfo.inl flips h.normal / exactNormal together to face the viewer and
    // then calls sanitizeNormal(); BOTH assume the smoothed vertex normal agrees
    // with the geometric face normal cross(e1,e2). Doom3 uses clockwise winding
    // and inward-facing vertex normals (see R_ReverseTriangles in tr_trisurf.cpp,
    // which negates verts[].normal when flipping a two-sided surface), so
    // idDrawVert.normal is systematically OPPOSITE to RTGL1's cross(e1,e2).
    // FORCE_EXACT_NORMALS ignored the uploaded normal (correct lighting); once we
    // enabled smoothed vertex normals (DONT_GENERATE_NORMALS), they landed in the
    // wrong hemisphere -> sanitizeNormal bent them into arbitrary directions
    // (the whole normal field looked "rotated") and dot(n,light)<0 -> black.
    //
    // Do NOT hardcode a negation: derive the sign from the SAME positions we are
    // about to upload, so this is correct regardless of winding convention. Sum
    // dot(faceNormal, sum(vertexNormals)) over all triangles; if negative, flip
    // every uploaded normal into the geometric hemisphere. This keeps smoothness
    // (interpolated vertex normals) while guaranteeing agreement with cross().
    // Computed in object space: RTGL1 applies the same orthonormal instance
    // rotation to both positions and normals, which preserves the dot sign.
    float align = 0.0f;
    for ( int t = 0; t + 2 < ni; t += 3 ) {
        const idDrawVert &A = tri->verts[ tri->indexes[ t + 0 ] ];
        const idDrawVert &B = tri->verts[ tri->indexes[ t + 1 ] ];
        const idDrawVert &C = tri->verts[ tri->indexes[ t + 2 ] ];
        float e1x = B.xyz.x - A.xyz.x, e1y = B.xyz.y - A.xyz.y, e1z = B.xyz.z - A.xyz.z;
        float e2x = C.xyz.x - A.xyz.x, e2y = C.xyz.y - A.xyz.y, e2z = C.xyz.z - A.xyz.z;
        float gx = e1y * e2z - e1z * e2y;
        float gy = e1z * e2x - e1x * e2z;
        float gz = e1x * e2y - e1y * e2x;
        float vx = A.normal.x + B.normal.x + C.normal.x;
        float vy = A.normal.y + B.normal.y + C.normal.y;
        float vz = A.normal.z + B.normal.z + C.normal.z;
        align += gx * vx + gy * vy + gz * vz;
    }
    const float nsign = ( align < 0.0f ) ? -1.0f : 1.0f;

    // (2026-11-14 fix) Coplanar iris quads: when RTGL_ClassifyMaterial
    // routes an eyeball material to the WORLD raster channel (depth-tested),
    // nudge each vertex a fraction of a Doom unit toward the camera so the
    // iris wins LESS_OR_EQUAL against the eyeball mesh it sits on. Vertices
    // are uploaded in OBJECT space with mesh.transform = modelMatrix (the
    // proven P2 path), so convert the world-space camera-ward push into
    // object space via A^T (modelMatrix 3x3 is an orthonormal rotation for
    // Doom entities). Only active when rt_eye_worldRaster is on.
    const bool  isEyeRaster = rt_eye_worldRaster.GetBool() &&
                              surf->material->Deform() == DFRM_EYEBALL;
    const bool  isLitDecalCutout = !isEyeRaster &&
                                   RTGL_IsDecal( surf->material ) &&
                                   surf->material->ReceivesLighting();
    const bool  isDecalRaster = !isEyeRaster &&
                                !isLitDecalCutout &&
                                ( rt_decal_mode.GetInteger() == 1 ) &&
                                RTGL_IsDecal( surf->material );
    const float eyePush = isEyeRaster ? rt_eye_depthPush.GetFloat()
                        : ( isDecalRaster ? 0.15f : ( isLitDecalCutout ? 0.05f : 0.0f ) );
    const float *emm = surf->space ? surf->space->modelMatrix : NULL;

    // sregs already declared and evaluated at top of RTGL_SubmitSurf

    // Locate the primary active stage so we can apply its texture matrix,
    // conditionRegister, stage color registers, and vertexColor mode (needed
    // by translucent effects: deform flare, deform sprite, smoke/dust/beam
    // particles, and DFRM_EYEBALL iris materials).
    const shaderStage_t *texStage = NULL;
    bool anyActiveStage = false;
    for ( int s = 0; s < surf->material->GetNumStages(); s++ ) {
        const shaderStage_t *st = surf->material->GetStage( s );
        if ( !st ) { continue; }
        if ( sregs && st->conditionRegister >= 0 && sregs[ st->conditionRegister ] == 0.0f ) {
            continue;
        }
        anyActiveStage = true;
    }
    if ( !anyActiveStage ) {
        g_rtglStats.skippedSurfs++;
        return;
    }
    const int maskColorBits = ( GLS_REDMASK | GLS_GREENMASK | GLS_BLUEMASK );
    for ( int pass = 0; pass < 3 && !texStage; pass++ ) {
        for ( int s = 0; s < surf->material->GetNumStages(); s++ ) {
            const shaderStage_t *st = surf->material->GetStage( s );
            if ( !st || !st->texture.image || st->texture.image->type != TT_2D ) { continue; }
            if ( st->lighting == SL_BUMP ) { continue; }
            if ( ( st->drawStateBits & maskColorBits ) == maskColorBits ) { continue; }
            if ( sregs && st->conditionRegister >= 0 && sregs[ st->conditionRegister ] == 0.0f ) {
                continue;
            }
            if ( ( pass == 0 && st->lighting == SL_DIFFUSE ) ||
                 ( pass == 1 && st->lighting == SL_AMBIENT ) ||
                 ( pass == 2 && st->lighting == SL_SPECULAR ) ) {
                texStage = st;
                break;
            }
        }
    }
    const bool hasTexMat = ( texStage != NULL && texStage->texture.hasMatrix && sregs != NULL );

    // Evaluate stage color & vertexColor mode for pure ambient/translucent
    // effects (flares, sprites, particles/smoke). Standard lit diffuse/bump
    // surfaces use interaction lighting and keep neutral white vertex/prim color.
    const bool isSkySurf = RTGL_IsSkySurface( surf->material );
    const bool isEffectSurf =
        !isEyeRaster &&
        !isSkySurf &&
        !isHeatHaze &&
        ( isDecalRaster ||
          isLitDecalCutout ||
          surf->material->Coverage() == MC_TRANSLUCENT ||
          ( surf->material->Deform() != DFRM_NONE && surf->material->Deform() != DFRM_EYEBALL ) ||
          ( !surf->material->ReceivesLighting() ) );

    stageVertexColor_t vcMode = SVC_IGNORE;
    bool isOneOneAdd = false;
    RgColor4DPacked32 stageColorPacked = RTGL_White();
    if ( isEffectSurf && texStage ) {
        vcMode = texStage->vertexColor;
        int srcB = texStage->drawStateBits & GLS_SRCBLEND_BITS;
        int dstB = texStage->drawStateBits & GLS_DSTBLEND_BITS;
        isOneOneAdd = ( srcB == GLS_SRCBLEND_ONE && dstB == GLS_DSTBLEND_ONE &&
                        !texStage->hasAlphaTest );
        float cr = 1.0f, cg = 1.0f, cb = 1.0f, ca = 1.0f;
        if ( sregs ) {
            cr = sregs[ texStage->color.registers[0] ];
            cg = sregs[ texStage->color.registers[1] ];
            cb = sregs[ texStage->color.registers[2] ];
            ca = sregs[ texStage->color.registers[3] ];
            if ( cr < 0.0f ) { cr = 0.0f; } else if ( cr > 1.0f ) { cr = 1.0f; }
            if ( cg < 0.0f ) { cg = 0.0f; } else if ( cg > 1.0f ) { cg = 1.0f; }
            if ( cb < 0.0f ) { cb = 0.0f; } else if ( cb > 1.0f ) { cb = 1.0f; }
            if ( ca < 0.0f ) { ca = 0.0f; } else if ( ca > 1.0f ) { ca = 1.0f; }
        }
        if ( isLitDecalCutout ) {
            ca = 1.0f; // Keep alpha=1.0 so RtAlphaTest.rahit uses baked texel alpha
        }
        // True GL_ONE,GL_ONE additive surfaces (blend add particles / flares):
        // alpha is NOT a blend factor, so the per-vertex color carries the
        // entire effect strength (particle fade-in/out, flare view-angle
        // attenuation, entity tint) and MUST be uploaded. These materials all
        // declare `vertexcolor` (-> SVC_MODULATE already); this guard also
        // covers any blend-add effect that omitted the keyword. Spectrum
        // ("invisible ink") surfaces are static world geometry without
        // meaningful vertex colors, so leave their mode as declared.
        // NOTE: no `ca` opacity scaling here anymore. Under a true ONE,ONE
        // blend `ca` (packed stage alpha) only drives outColor.a, which is NOT
        // used for the RGB blend -- scaling it was a no-op hack. The old
        // rt_flare_opacity attenuation is removed; vertex color is now the
        // sole, correct strength control.
        if ( ( primFlags & RG_MESH_PRIMITIVE_ADDITIVE_ONE_ONE ) &&
             vcMode == SVC_IGNORE &&
             surf->material->Spectrum() == 0 ) {
            vcMode = SVC_MODULATE;
        }
        // Attenuate oversized ambient dust clouds (`textures/particles/dust`,
        // a `blend blend` ALPHA-BLENDED material, NOT a ONE,ONE additive
        // surface) so RTGL1's auto-exposure does not turn them into thick grey
        // sheets. Kept: it applies to the alpha-blend pipeline where SRC_ALPHA
        // (and therefore `ca`) still matters -- out of scope for the ONE,ONE fix.
        if ( idStr::Icmp( surf->material->GetName(), "textures/particles/dust" ) == 0 ) {
            ca *= 0.20f;
        }
        // Skip effect stage if its evaluated contribution is completely zero
        if ( ca <= 0.0f || ( isOneOneAdd && cr <= 0.0f && cg <= 0.0f && cb <= 0.0f ) ) {
            g_rtglStats.skippedSurfs++;
            return;
        }
        stageColorPacked = RTGL_PackColorF( cr, cg, cb, ca );
    }

    RgColor4DPacked32 vcolor = RTGL_White();
    for ( int i = 0; i < nv; i++ ) {
        const idDrawVert &src = tri->verts[i];
        RgPrimitiveVertex &dst = s_verts[i];
        dst.position[0]  = src.xyz.x;
        dst.position[1]  = src.xyz.y;
        dst.position[2]  = src.xyz.z;
        if ( eyePush > 0.0f ) {
            float ax = src.xyz.x, ay = src.xyz.y, az = src.xyz.z;
            float wx = ax, wy = ay, wz = az;
            if ( emm ) {
                wx = emm[0]*ax + emm[4]*ay + emm[8]*az  + emm[12];
                wy = emm[1]*ax + emm[5]*ay + emm[9]*az  + emm[13];
                wz = emm[2]*ax + emm[6]*ay + emm[10]*az + emm[14];
            }
            idVec3 toCam( camPos.x - wx, camPos.y - wy, camPos.z - wz );
            float dist = toCam.Length();
            if ( dist > 1e-4f ) {
                float s = eyePush / dist;
                float pdx = toCam.x * s, pdy = toCam.y * s, pdz = toCam.z * s;
                if ( emm ) {
                    dst.position[0] = ax + (emm[0]*pdx + emm[1]*pdy + emm[2]*pdz);
                    dst.position[1] = ay + (emm[4]*pdx + emm[5]*pdy + emm[6]*pdz);
                    dst.position[2] = az + (emm[8]*pdx + emm[9]*pdy + emm[10]*pdz);
                } else {
                    dst.position[0] = ax + pdx;
                    dst.position[1] = ay + pdy;
                    dst.position[2] = az + pdz;
                }
            }
        }
        // Upload in entity/object space (nsign aligns hemisphere; see above).
        // RTGL1 getTriangle() (VertexData.inl:526-531) transforms decoded normals
        // to world space with the instance matrix (w=0), just like positions --
        // do NOT pre-rotate on the CPU (double transform -> black characters).
        dst.normalPacked = RTGL_PackNormal( nsign * src.normal.x,
                                           nsign * src.normal.y,
                                           nsign * src.normal.z );
        float u = src.st.x;
        float v = src.st.y;
        if ( hasTexMat ) {
            const int (&tm)[2][3] = texStage->texture.matrix;
            float nu = u * sregs[ tm[0][0] ] + v * sregs[ tm[0][1] ] + sregs[ tm[0][2] ];
            float nv_uv = u * sregs[ tm[1][0] ] + v * sregs[ tm[1][1] ] + sregs[ tm[1][2] ];
            u = nu;
            v = nv_uv;
        }
        if ( isEyeRaster ) {
            if ( u < 0.01f ) { u = 0.01f; } else if ( u > 0.99f ) { u = 0.99f; }
            if ( v < 0.01f ) { v = 0.01f; } else if ( v > 0.99f ) { v = 0.99f; }
        }
        dst.texCoord[0]  = u;
        dst.texCoord[1]  = v;
        if ( vcMode == SVC_MODULATE ) {
            dst.color = RTGL_PackColorB( src.color[0], src.color[1], src.color[2], src.color[3] );
        } else if ( vcMode == SVC_INVERSE_MODULATE ) {
            dst.color = RTGL_PackColorB( (uint8_t)( 255 - src.color[0] ),
                                         (uint8_t)( 255 - src.color[1] ),
                                         (uint8_t)( 255 - src.color[2] ), src.color[3] );
        } else {
            dst.color = vcolor;
        }
        dst._pad0        = 0;
    }

    // --- glIndex_t (int) -> uint32_t ---
    s_indices.SetNum( ni );
    for ( int i = 0; i < ni; i++ ) {
        s_indices[i] = (uint32_t)tri->indexes[i];
    }

    // --- P3 material classification + primary albedo ---
    // (RTGL_ClassifyMaterial now runs at the top of RTGL_SubmitSurf so the
    //  effect/vertex-color path above can consult primFlags / emissive.)
    // P2 fix (2026-11-14): use SMOOTH per-vertex normals from idDrawVert.
    // RTGL1 defaults to GENERATE_NORMALS (overwrites uploaded vertex normals
    // with face normals in CmVertexPreprocess), and FORCE_EXACT_NORMALS makes
    // HitInfo.inl use cross(edge1,edge2) directly -> both give flat shading.
    // Setting DONT_GENERATE_NORMALS preserves the uploaded (already-smoothed)
    // normals; omitting FORCE_EXACT_NORMALS selects the interpolated vertex
    // normal in HitInfo.inl:319-322 (RTGL1 transforms them to world space).
    primFlags |= RG_MESH_PRIMITIVE_DONT_GENERATE_NORMALS;
    const char *texName = RTGL_PrimaryTexture( surf->material, sregs );

    // For opaque/alpha-tested surfaces with a `blend add` glow stage, evaluate
    // the additive stage's conditionRegister and RGB registers against `sregs`:
    //   1) If the stage is disabled or its RGB is 0 (e.g. switched-off light
    //      fixture or unpowered panel), or it has no 2D `_add` mask texture,
    //      force `emissive = 0.0f` so HitInfo.inl never falls back to making the
    //      entire diffuse surface (`h.albedo * tr.emissiveMult`) glow.
    //   2) Otherwise scale `emissive` by the stage's peak RGB channel, while
    //      keeping `stageColorPacked` (diffuse albedo) untouched.
    if ( !isEffectSurf && emissive > 0.0f ) {
        float activeGlow = 0.0f;
        const int numRegs = surf->material->GetNumRegisters();
        for ( int s = 0; s < surf->material->GetNumStages(); s++ ) {
            const shaderStage_t *st = surf->material->GetStage( s );
            if ( !st || st->lighting != SL_AMBIENT || st->hasAlphaTest ) { continue; }
            if ( sregs && st->conditionRegister >= 0 && st->conditionRegister < numRegs &&
                 sregs[ st->conditionRegister ] == 0.0f ) {
                continue;
            }
            int dstB = st->drawStateBits & GLS_DSTBLEND_BITS;
            int srcB = st->drawStateBits & GLS_SRCBLEND_BITS;
            if ( dstB == GLS_DSTBLEND_ONE && srcB != GLS_SRCBLEND_ZERO &&
                 st->texture.image && st->texture.image->type == TT_2D &&
                 st->texture.image->imgName.Length() > 0 &&
                 st->texture.image->imgName[0] != '_' ) {
                float cr = 1.0f, cg = 1.0f, cb = 1.0f;
                if ( sregs ) {
                    int r0 = st->color.registers[0];
                    int r1 = st->color.registers[1];
                    int r2 = st->color.registers[2];
                    if ( r0 >= 0 && r0 < numRegs ) { cr = sregs[r0]; }
                    if ( r1 >= 0 && r1 < numRegs ) { cg = sregs[r1]; }
                    if ( r2 >= 0 && r2 < numRegs ) { cb = sregs[r2]; }
                }
                float maxC = cr;
                if ( cg > maxC ) { maxC = cg; }
                if ( cb > maxC ) { maxC = cb; }
                if ( maxC > activeGlow ) { activeGlow = maxC; }
            }
        }
        if ( activeGlow <= 0.0f ) {
            emissive = 0.0f;
        } else {
            if ( activeGlow > 1.0f ) { activeGlow = 1.0f; }
            emissive *= activeGlow;
        }
    }

    int colorMode = rt_dbg_colorMode.GetInteger();
    RgColor4DPacked32 primColor = ( colorMode != 0 )
        ? RTGL_DebugColor( colorMode, objectID, ordinal, entityIndex,
                           surf->material->GetName(), isStatic )
        : stageColorPacked;

    // --- mesh (one per drawSurf) ---
    RgMeshInfo mesh = {};
    mesh.sType = RG_STRUCTURE_TYPE_MESH_INFO;
    mesh.pNext = NULL;
    mesh.flags = 0;
    if ( space && space->weaponDepthHack ) {
        mesh.flags |= RG_MESH_FIRST_PERSON;
    }
    // 2026-12-05 (3rd-person player body blocks the camera): the mirror
    // subview view has renderView.viewID = 0 (R_MirrorViewBySurface,
    // tr_subview.cpp:220) so Doom 3 UN-suppresses the player's body there --
    // RenderWorld_portals.cpp:614 skips the entity only when
    // `suppressSurfaceInViewID == viewID`, and Player.cpp:1504/1511 set it to
    // entityNumber+1 for the player body + head. That is exactly why the body
    // shows up in the mirror reflection (correct) but, once pass 2 uploads the
    // mirror subview's drawSurfs into the SHARED BLAS, also sits at the camera
    // and blocks primary rays (huge black blob, bug6.png).
    //
    // RTGL1 has a purpose-built mechanism for this: RG_MESH_FIRST_PERSON_VIEWER
    // maps to PV_FIRST_PERSON_VIEWER (VertexCollectorFilterType.cpp:102-104) ->
    // INSTANCE_MASK_FIRST_PERSON_VIEWER (ASManager.cpp:1070-1073). The primary
    // ray mask is `rayCullMaskWorld | INSTANCE_MASK_REFRACT |
    // INSTANCE_MASK_FIRST_PERSON` (RaygenCommon.h:105), so it is INVISIBLE to
    // primary rays; getReflectionRefractionCullMask returns
    // `world | INSTANCE_MASK_FIRST_PERSON_VIEWER` for reflections
    // (RaygenCommon.h:132-134), so it stays VISIBLE in the mirror. Using the
    // engine's own suppressSurfaceInViewID as the detector means only
    // the player's own body/head is tagged -- no hardcoded model names.
    //
    // 2026-12-08 (bug4): the mask above is a TLAS INSTANCE mask ONLY. Eye/iris
    // materials are DFRM_EYEBALL + blend filter, classified TRANSLUCENT, and
    // RTGL1 routes TRANSLUCENT to the WORLD rasterizer, which draws into the
    // primary framebuffer with the primary camera -- no TLAS, no mask. So the
    // player's iris quads (models/characters/common/{left,right}player) still
    // show up in the main view even though viewer=1 is logged. Drop those
    // raster-only viewer surfaces BEFORE upload; all other viewer geometry
    // stays in the BLAS so the mirror reflection is unchanged.
    if ( firstPersonViewer && rt_mirror_playerViewer.GetBool() &&
         space && space->entityDef &&
         space->entityDef->parms.suppressSurfaceInViewID != 0 ) {
        RgMeshPrimitiveInfo probe = {};
        probe.flags = primFlags;
        probe.color = primColor;
        if ( RTGL_WillBeRasterized( mesh, probe ) ) {
            if ( s_dumpSurfsThisFrame ) {
                common->Printf( "[RTGL_VIEWER_RASTER_DROP] #%03d mat='%s' "
                                "flags=0x%x -> NOT uploaded (WORLD raster bypasses FIRST_PERSON_VIEWER)\n",
                                ordinal, surf->material->GetName(), (int)primFlags );
            }
            g_rtglStats.skippedSurfs++;
            return;
        }
        mesh.flags |= RG_MESH_FIRST_PERSON_VIEWER;
    }
    mesh.uniqueObjectID = objectID;
    mesh.pMeshName = NULL;
    RTGL_IdentityTransform( &mesh.transform );
    if ( space ) {
        RTGL_ModelMatrixToTransform( space->modelMatrix, &mesh.transform );
    }
    mesh.isExportable = 0;
    mesh.animationTime = 0.0f;
    mesh.localLightsIntensity = 1.0f;

    float pbrRoughness = 1.0f;
    float pbrMetallic  = 0.0f;
    RTGL_GetMaterialPBR( surf->material, &pbrRoughness, &pbrMetallic );

    RgMeshPrimitivePBREXT pbrExt = {};
    pbrExt.sType = RG_STRUCTURE_TYPE_MESH_PRIMITIVE_PBR_EXT;
    pbrExt.pNext = NULL;
    pbrExt.metallicDefault  = pbrMetallic;
    pbrExt.roughnessDefault = pbrRoughness;

    // Single intrinsic emissive radiance (Le) for this primitive. emissive
    // (prim.emissive, 0..1) remains the "is emissive" / pipeline selector;
    // radiance is the unbounded physical scale shared by screen emission,
    // bounces and fog. Gate by the enable cvar and by the classified emissive.
    RgMeshPrimitiveEmissiveRadianceEXT radianceExt = {};
    radianceExt.sType = RG_STRUCTURE_TYPE_MESH_PRIMITIVE_EMISSIVE_RADIANCE_EXT;
    radianceExt.pNext = NULL;
    radianceExt.radiance = ( emissive > 0.0f && rt_emissive_enable.GetBool() )
                               ? rt_emissive_mult.GetFloat() : 0.0f;
    pbrExt.pNext = &radianceExt;

    RgMeshPrimitiveInfo prim = {};
    prim.sType = RG_STRUCTURE_TYPE_MESH_PRIMITIVE_INFO;
    prim.pNext = &pbrExt;
    prim.flags = primFlags;
    if ( !rt_emissive_indirect.GetBool() && emissive > 0.0f ) {
        prim.flags |= RG_MESH_PRIMITIVE_NO_INDIRECT_EMISSION;
    }
    prim.primitiveIndexInMesh = 0;
    prim.pVertices = s_verts.Ptr();
    prim.vertexCount = (uint32_t)nv;
    prim.pIndices = s_indices.Ptr();
    prim.indexCount = (uint32_t)ni;
    prim.pTextureName = texName;
    prim.textureFrame = 0;
    prim.color = primColor;
    prim.emissive = emissive;
    prim.classicLight = 1.0f;

    // Dump-time outcome marker: for the effect/deform surfaces that the dump
    // filter selects, print that they ACTUALLY reached the upload (so a grey
    // quad can be attributed unambiguously). Pairs with [RTGL_HAZE_DROP].
    if ( s_dumpSurfsThisFrame ) {
        char flagStr[256];
        RTGL_FormatPrimFlags( primFlags, flagStr, sizeof( flagStr ) );

        // DIAG (2026-12-01, liquid-drops opacity): a true GL_ONE,GL_ONE blend
        // is now selected by the explicit RG_MESH_PRIMITIVE_ADDITIVE_ONE_ONE
        // flag (not by an emissive epsilon). Log the decisive values: emissive
        // should be 0 for these surfaces, the packed color's decoded alpha
        // (bits 24..31) is informational only (alpha is NOT a blend factor for
        // ONE,ONE), and the per-vertex RGB fade is what actually drives the
        // additive strength. Also log the predicted pipeline:
        //   ONE_ONE flag -> ADDITIVE_ONE_ONE (ONE, ONE)
        //   emissive>eps -> ADDITIVE        (SRC_ALPHA, ONE)  [legacy/GUI]
        //   else         -> BLEND / OPAQUE
        const float primAlpha = float( ( (uint32_t)prim.color >> 24 ) & 255u ) / 255.0f;
        const bool  isTranslucent = ( primFlags & RG_MESH_PRIMITIVE_TRANSLUCENT ) != 0 ||
                                    ( primAlpha < 0.98f );
        const bool  isMultiply  = ( primFlags & RG_MESH_PRIMITIVE_MULTIPLY_BLEND ) != 0;
        const bool  isOneOne = ( primFlags & RG_MESH_PRIMITIVE_ADDITIVE_ONE_ONE ) != 0;
        const bool  isAdditive = isTranslucent && ( emissive > 1.0e-7f ) && !isOneOne && !isMultiply;
        const char *blendPred  = isMultiply ? "MULTIPLY(DST_COLOR,ZERO)"
                               : ( isOneOne  ? "ADDITIVE_ONE_ONE(ONE,ONE)"
                               : ( isAdditive   ? "ADDITIVE(SRC_ALPHA,ONE)"
                               : ( isTranslucent ? "BLEND(SRC_ALPHA,INV_SRC_ALPHA)"
                                                 : "OPAQUE" ) ) );
        int vAlphaMin = 255, vAlphaMax = 0;
        int vRGBMin = 255, vRGBMax = 0;
        if ( isEffectSurf && vcMode != SVC_IGNORE && nv > 0 ) {
            for ( int i = 0; i < nv; i++ ) {
                const uint32_t c = (uint32_t)s_verts[i].color;
                const int a = (int)( ( c >> 24 ) & 255u );
                // packed32 = A<<24 | B<<16 | G<<8 | R ; use peak RGB channel as
                // a compact proxy for the particle fade encoded in vertex color.
                const int r = (int)( c & 255u ), g = (int)( ( c >> 8 ) & 255u ), b = (int)( ( c >> 16 ) & 255u );
                const int mx = r > g ? ( r > b ? r : b ) : ( g > b ? g : b );
                if ( a < vAlphaMin ) { vAlphaMin = a; }
                if ( a > vAlphaMax ) { vAlphaMax = a; }
                if ( mx < vRGBMin ) { vRGBMin = mx; }
                if ( mx > vRGBMax ) { vRGBMax = mx; }
            }
        }
        common->Printf( "[RTGL_SURF_UPLOAD] #%03d mat='%s' matPtr=0x%p sort=%.1f deform=%d "
                        "tex='%s' flags=0x%x [%s] emissive=%.6f primColor=0x%08x primAlpha=%.3f "
                        "blend=%s effect=%d oneOne=%d multiply=%d isOneOneAdd=%d stageCA=%.3f vcMode=%d "
                        "vAlpha=[%d..%d] vRGB=[%d..%d] objID=0x%llx viewer=%d -> uploaded\n",
                        ordinal, surf->material->GetName(), (void*)surf->material, sort,
                        (int)surf->material->Deform(),
                        texName ? texName : "<none>", (int)primFlags, flagStr,
                        emissive, (uint32_t)prim.color, primAlpha,
                        blendPred, isEffectSurf ? 1 : 0, isOneOne ? 1 : 0, isMultiply ? 1 : 0, isOneOneAdd ? 1 : 0,
                        isEffectSurf ? float( ( (uint32_t)stageColorPacked >> 24 ) & 255u ) / 255.0f : 1.0f,
                        (int)vcMode, vAlphaMin, vAlphaMax, vRGBMin, vRGBMax,
                        (unsigned long long)mesh.uniqueObjectID,
                        ( mesh.flags & RG_MESH_FIRST_PERSON_VIEWER ) ? 1 : 0 );
    }

    RgResult r = rg.rgUploadMeshPrimitive( &mesh, &prim );
    if ( r == RG_RESULT_SUCCESS || r == RG_RESULT_SUCCESS_FOUND_MESH ) {
        g_rtglStats.meshes++;
        g_rtglStats.primitives++;
        g_rtglStats.vertices += nv;
        g_rtglStats.indices += ni;
        if ( isStatic ) { g_rtglStats.staticPrimitives++; }
        else            { g_rtglStats.dynamicPrimitives++; }
    } else {
        g_rtglStats.skippedSurfs++;
    }
}

// P2.5 + P4: throttled per-frame submission stats. Called from
// RTGL_SubmitFrameCommands() AFTER RTGL_SubmitLights() so light counters are
// included. (Not static: exposed via rtgl_internal.h.)
void RTGL_ReportStats( void ) {
    int interval = rt_dbg_stats.GetInteger();
    if ( interval <= 0 ) { return; }
    if ( ( g_rtglFrameIndex % interval ) != 0 ) { return; }
    common->Printf(
        "[RTGL] frame %d | geo drawSurfs=%d meshes=%d prims=%d verts=%d idx=%d "
        "static=%d dynamic=%d tex=%d skipSurf=%d(noGeo=%d noVerts=%d) idColl=%d | "
        "lights seen=%d up=%d (sph=%d spot=%d dir=%d) skip=%d(fog=%d blend=%d noSh=%d dup=%d fail=%d)\n",
        g_rtglFrameIndex, g_rtglStats.drawSurfsSeen, g_rtglStats.meshes,
        g_rtglStats.primitives, g_rtglStats.vertices, g_rtglStats.indices,
        g_rtglStats.staticPrimitives, g_rtglStats.dynamicPrimitives,
        g_rtglStats.texturesProvided, g_rtglStats.skippedSurfs,
        g_rtglStats.skippedNoGeo, g_rtglStats.skippedNoVerts,
        g_rtglStats.idCollisions,
        g_rtglStats.lightsSeen, g_rtglStats.lightsUploaded,
        g_rtglStats.sphereLights, g_rtglStats.spotLights,
        g_rtglStats.directionalLights, g_rtglStats.skippedLights,
        g_rtglStats.skippedFog, g_rtglStats.skippedBlend,
        g_rtglStats.skippedNoShadow, g_rtglStats.lightDuplicates,
        g_rtglStats.failedLightUploads );
    common->Printf( "[RTGL] frame %d | ui surfs=%d prims=%d verts=%d | "
        "worldGui(mode=%d) surfs=%d prims=%d verts=%d guiEmit=%d\n",
        g_rtglFrameIndex, g_rtglStats.uiSurfs, g_rtglStats.uiPrims,
        g_rtglStats.uiVerts, rt_ui_worldGuisMode.GetInteger(),
        g_rtglStats.worldGuiSurfs, g_rtglStats.worldGuiPrims,
        g_rtglStats.worldGuiVerts, g_rtglStats.guiEmitPanels );
}

// Project one local-space vertex to normalized [0,1] screen coordinates using
// the view's modelViewMatrix (local->eye) and projectionMatrix (eye->clip).
// Returns false if the vertex is behind the camera (w <= 0).
static bool RTGL_ProjectVertexToScreen( const idVec3 &v,
                                        const float mv[16], const float proj[16],
                                        float &outX, float &outY, float &outZ ) {
    // eye = modelViewMatrix * (v, 1)   (column-major OpenGL layout)
    float ex = mv[0]*v.x + mv[4]*v.y + mv[8]*v.z  + mv[12];
    float ey = mv[1]*v.x + mv[5]*v.y + mv[9]*v.z  + mv[13];
    float ez = mv[2]*v.x + mv[6]*v.y + mv[10]*v.z + mv[14];
    float ew = mv[3]*v.x + mv[7]*v.y + mv[11]*v.z + mv[15];
    // clip = projectionMatrix * eye
    float cx = proj[0]*ex + proj[4]*ey + proj[8]*ez  + proj[12]*ew;
    float cy = proj[1]*ex + proj[5]*ey + proj[9]*ez  + proj[13]*ew;
    float cz = proj[2]*ex + proj[6]*ey + proj[10]*ez + proj[14]*ew;
    float cw = proj[3]*ex + proj[7]*ey + proj[11]*ez + proj[15]*ew;
    if ( cw <= 0.0001f ) { return false; }
    (void)cz;
    float ndcX = cx / cw;   // [-1,1]
    float ndcY = cy / cw;   // [-1,1], +Y up
    // LINEAR eye distance in Doom world units. Doom 3's modelViewMatrix has
    // w=1 and view-space z = -distance, so -ez IS the eye distance. Unlike
    // window depth it is projection-independent: Doom uses an infinite-far GL
    // projection while RTGL1 uses a finite-far Vulkan one, but both agree on
    // this linear value. The frag shader inverts RTGL1's window depth back to
    // the same linear space before comparing (RsHeatHaze.frag). outZ now
    // carries this linear distance, NOT a [0,1] window depth.
    outZ = -ez;
    outX = ( ndcX + 1.0f ) * 0.5f;        // [0,1] left->right
    outY = 1.0f - ( ndcY + 1.0f ) * 0.5f; // [0,1] top->bottom
    return true;
}

// Build the RgCustomPassHeatHazeFrame POD from the heat-haze quads that were
// intercepted this frame. Each quad becomes a screen-space rectangle (the AABB
// of its projected vertices). Called once per frame at the end of
// RTGL_SubmitCommands(), while camView->projectionMatrix is still valid.
static void RTGL_BuildHeatHazePayload( const viewDef_t *camView ) {
    RgCustomPassHeatHazeFrame &f = g_heatHazePayload;
    memset( &f, 0, sizeof( f ) );
    f.magic   = RG_CUSTOM_PASS_HEATHAZE_MAGIC;
    f.version = RG_CUSTOM_PASS_HEATHAZE_VERSION;
    f.time    = (float)( g_rtglFrameIndex ) * ( 1.0f / 60.0f );
    f.ior           = rt_refr_index.GetFloat();
    f.waveSpeed     = rt_refr_waveSpeed.GetFloat();
    f.waveStrength  = rt_refr_waveStrength.GetFloat();
    f.targetWidth   = (float)( g_rtglWidth  > 0 ? g_rtglWidth  : 640 );
    f.targetHeight  = (float)( g_rtglHeight > 0 ? g_rtglHeight : 480 );

    if ( !camView ) { return; }
    const float *proj = camView->projectionMatrix;

    int n = g_deferredPostSurfs.Num();
    for ( int i = 0; i < n && f.quadCount < RG_CUSTOM_PASS_HEATHAZE_MAX_QUADS; i++ ) {
        const rtglDeferredPostSurf_t &ds = g_deferredPostSurfs[i];
        if ( !ds.geo || !ds.space || !ds.geo->verts || ds.geo->numVerts <= 0 ) { continue; }
        const float *mv = ds.space->modelViewMatrix;

        float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
        float minZ = 1e9f;  // nearest (smallest LINEAR eye distance) of the quad's verts
        int visible = 0;
        for ( int k = 0; k < ds.geo->numVerts; k++ ) {
            float sx, sy, sz;
            if ( !RTGL_ProjectVertexToScreen( ds.geo->verts[k].xyz, mv, proj, sx, sy, sz ) ) { continue; }
            if ( sx < minX ) minX = sx;  if ( sx > maxX ) maxX = sx;
            if ( sy < minY ) minY = sy;  if ( sy > maxY ) maxY = sy;
            if ( sz < minZ ) minZ = sz;
            visible++;
        }
        if ( visible == 0 ) { continue; }

        RgCustomPassHeatHazeQuad &q = f.quads[ f.quadCount++ ];
        q.rectX = minX;
        q.rectY = minY;
        q.rectW = maxX - minX;
        q.rectH = maxY - minY;
        q.phase = ds.scroll[0] + ds.scroll[1];
        // deformMag is the vertexParm[1] wave magnitude; clamp to a sane range.
        q.strength = ds.deformMag;
        if ( q.strength <= 0.0f || q.strength > 8.0f ) { q.strength = 1.0f; }
        q.maskFeather = 0.12f;
        // Representative LINEAR eye distance of the haze quad (Doom units).
        // The nearest vertex is used so a quad that straddles an occluder is
        // (conservatively) not drawn in front of it. Compared against the scene
        // DEPTH_NDC inverted to linear distance in the fragment shader.
        q.eyeDist = ( minZ < 1e8f ) ? minZ : 0.0f;
    }
}

void RTGL_SubmitCommands( const void *cmdHead ) {
    if ( s_submittedThisFrame || !RTGL_FrameActive() ) {
        return;
    }
    const emptyCommand_t *cmd = (const emptyCommand_t *)cmdHead;
    if ( !cmd ) {
        return;
    }

    // P9: collect active spectrum values from this frame's viewLights BEFORE
    // any geometry is submitted (geometry runs before lights in
    // RTGL_SubmitFrameCommands), so the per-surface gate can consult them.
    RTGL_ScanActiveSpectrums( cmd );

    int dumpN = rt_dbg_dumpSurfs.GetInteger();
    if ( dumpN == 1 ) {
        s_dumpSurfsThisFrame = true;
        rt_dbg_dumpSurfs.SetInteger( 0 ); // one-shot dump
    } else if ( dumpN > 1 ) {
        s_dumpSurfsThisFrame = ( g_rtglFrameIndex % dumpN == 0 );
    } else {
        s_dumpSurfsThisFrame = false;
    }

    // Camera: first non-subview RC_DRAW_VIEW.
    const viewDef_t *camView = NULL;
    for ( const emptyCommand_t *c = cmd; c; c = (const emptyCommand_t *)c->next ) {
        if ( c->commandId == RC_DRAW_VIEW ) {
            const drawSurfsCommand_t *dv = (const drawSurfsCommand_t *)c;
            // P-UI: 2D/GUI views (viewEntitys==NULL) are pure overlays and
            // carry no usable camera; only a real 3D view may supply one.
            if ( dv->viewDef && dv->viewDef->viewEntitys &&
                 !dv->viewDef->isSubview && !dv->viewDef->isMirror ) {
                camView = dv->viewDef;
                break;
            }
        }
    }
    if ( camView ) {
        RTGL_UploadCamera( camView );
        g_rtglCameraUploaded = true;
    }

    // Dump header: one line per one-shot dump, so every [RTGL_SURF_DUMP]
    // / [RTGL_HAZE_DROP] / [RTGL_SURF_UPLOAD] below can be tied to an exact
    // level + frame + camera pose. Heat-haze quads are `deform sprite`
    // billboards (always face the camera), so without the camera pose a dump
    // cannot be correlated with a screenshot / viewpoint.
    if ( s_dumpSurfsThisFrame ) {
        // The authoritative CURRENT map name is idSessionLocal::currentMapName,
        // built by Session.cpp:1584-1596 from mapSpawnData.serverInfo (the dict
        // actually used to load the world), exposed via session->GetCurrentMapName().
        // Do NOT use the global "si_map" cvar here: it is CVAR_ARCHIVE with a
        // hardcoded default "game/mp/d3dm1" (SysCvar.cpp:71) and means "map to
        // be played NEXT"; +map / console map switches never update it, so it
        // stays stale and mislabels the dump (e.g. showing d3dm1 while the
        // player is actually in game/mc_underground). Print si_map separately
        // as a reference so the two are never confused again.
        const char *curMap = session ? session->GetCurrentMapName() : NULL;
        if ( !curMap || !curMap[0] ) { curMap = "<unknown>"; }
        const char *siMap = cvarSystem->GetCVarString( "si_map" );
        if ( !siMap || !siMap[0] ) { siMap = "<unset>"; }
        if ( camView ) {
            const renderView_t &rv = camView->renderView;
            const idVec3 &fwd = rv.viewaxis[0];
            common->Printf( "[RTGL_DUMP_HEADER] map='%s' si_map='%s' frame=%d "
                            "camPos=(%.1f, %.1f, %.1f) "
                            "camFwd=(%.3f, %.3f, %.3f) fovY=%.1f\n",
                            curMap, siMap, g_rtglFrameIndex,
                            rv.vieworg.x, rv.vieworg.y, rv.vieworg.z,
                            fwd.x, fwd.y, fwd.z, rv.fov_y );
        } else {
            common->Printf( "[RTGL_DUMP_HEADER] map='%s' si_map='%s' frame=%d "
                            "camPos=<none> camFwd=<none> fovY=<none>\n",
                            curMap, siMap, g_rtglFrameIndex );
        }
    }

    // Geometry from every RC_DRAW_VIEW (two passes, 2026-12-05).
    //
    // Mirror reflection culling fix: the BLAS is what RTGL1's reflect loop
    // (RaygenPrimary.inl:528-560) traces through. Uploading ONLY the primary
    // view's frustum/PVS-culled drawSurfs leaves out geometry visible in the
    // mirror but outside the primary frustum, so reflected contents pop
    // in/out as the camera moves. Doom 3 already emits a mirror subview
    // RC_DRAW_VIEW (R_MirrorRender -> R_MirrorViewBySurface -> R_RenderView,
    // tr_main.cpp:1159) whose drawSurfs were culled with the REFLECTED camera
    // and mirror clip plane. With rt_mirror_subviewGeom on, we upload the
    // UNION of both culled sets, deduped by srfTriangles_t pointer.
    //
    // Why two passes: R_GenerateSubViews() is called before R_AddDrawViewCmd
    // in R_RenderView, so the mirror subview's RC_DRAW_VIEW sits EARLIER in
    // the command chain than the primary view's. A single in-order pass would
    // therefore process mirror geometry first. Pass 1 reproduces the original
    // primary-only behaviour EXACTLY (same ordering, same ordinals, same
    // camPos); ordinal is now only a dump/log label, since objectID uses a
    // stable hash of (tri, material). Pass 2 appends only the mirror subview's
    // surfaces that were not already uploaded.
    //
    // Camera (camView above) and lights (rtgl_light.cpp) still come from the
    // first non-subview view, so the reflected viewOrg/axis never leaks into
    // RTGL_UploadCamera. Xray / remote / viewscreen subviews stay skipped.
    const bool addMirrorView = rt_mirror_subviewGeom.GetBool() && rt_mirror_enable.GetBool();
    int budget = rt_dbg_maxSurfs.GetInteger();
    int ordinal = 0;
    idVec3 submitCamPos = camView ? camView->renderView.vieworg : vec3_origin;

    for ( int pass = 0; pass < ( addMirrorView ? 2 : 1 ); pass++ ) {
        for ( const emptyCommand_t *c = cmd; c; c = (const emptyCommand_t *)c->next ) {
            if ( c->commandId != RC_DRAW_VIEW ) { continue; }
            const drawSurfsCommand_t *dv = (const drawSurfsCommand_t *)c;
            const viewDef_t *v = dv->viewDef;
            if ( !v ) { continue; }
            // P-UI: 2D/GUI views are handled by RTGL_SubmitUI (swapchain
            // overlays), not by the world-geometry path.
            if ( !v->viewEntitys ) { continue; }
            const bool isMirrorView = v->isMirror && !v->isXraySubview;
            const bool isSubView = v->isSubview || isMirrorView || v->isXraySubview;
            if ( pass == 0 ) {
                // Primary (and any explicitly allowed non-subview) views only.
                if ( rt_dbg_skipSubViews.GetBool() && isSubView ) { continue; }
            } else {
                // Mirror subview exclusively. rt_dbg_skipSubViews is about
                // skipping subview *renders*, not about BLAS geometry, so the
                // dedicated rt_mirror_subviewGeom cvar (addMirrorView, which
                // gated the existence of this pass) is the only gate here.
                if ( !isMirrorView ) { continue; }
            }
            for ( int i = 0; i < v->numDrawSurfs; i++ ) {
                if ( budget > 0 && g_rtglStats.primitives >= budget ) { break; }
                const drawSurf_t *ds = v->drawSurfs[i];
                if ( !ds || !ds->geo ) { continue; }
                // Cross-pass dedup is ONLY for the mirror subview (pass 1):
                // skip tris that pass 0 actually uploaded, so the mirror union
                // contains each geometry instance exactly once. Pass 0 must
                // reproduce the pre-mirror-fix walker exactly -- submit EVERY
                // drawSurf and let RTGL1 dedup by uniqueObjectID (stable hash).
                // R_AddAmbientDrawsurfs shares one srfTriangles_t across many
                // drawSurfs (different materials/transforms), so deduping the
                // primary pass by tri pointer silently drops valid geometry.
                if ( pass == 1 && RTGL_WasGeomSubmitted( ds->geo ) ) { continue; }
                if ( ds->material && RTGL_IsSkySurface( ds->material ) ) {
                    RTGL_ObserveSkySurface( ds, v->floatTime );
                }
                const int before = g_rtglStats.primitives;
                RTGL_SubmitSurf( ds, ordinal++, submitCamPos, pass == 1 );
                // Record ONLY geometry that reached RTGL1. Appending before the
                // upload decision (f59b5a9) let a DROPPED first occurrence
                // suppress a later drawable drawSurf sharing the same tri.
                // g_rtglStats.primitives increments only on RG_RESULT_SUCCESS.
                if ( g_rtglStats.primitives > before ) {
                    s_submittedGeom.Append( ds->geo );
                }
            }
        }
    }

    // Pack the intercepted heat-haze quads into the custom-pass payload while
    // the primary view (camera + projectionMatrix) is still in scope.
    RTGL_BuildHeatHazePayload( camView );

    s_submittedThisFrame = true;
    // NOTE: RTGL_ReportStats() is now called by RTGL_SubmitFrameCommands()
    // after RTGL_SubmitLights(), so P4 light counters are included.
}

#endif // D3_RTGL
