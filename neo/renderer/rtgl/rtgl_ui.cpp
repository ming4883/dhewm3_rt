#include "sys/platform.h"
#include "framework/Common.h"
#include "framework/Session.h"
#include "idlib/Str.h"

#ifdef D3_RTGL

#include "renderer/rtgl/rtgl_internal.h"

// ===========================================================================
// P-UI (Plan B, 2026-11-14) - in-game 2D GUI / console / HUD composition
//
// Why this file exists
// --------------------
// In the RTGL path R_IssueRenderCommands() takes an early return (RenderSystem
// .cpp) after RTGL_SubmitFrameCommands() and skips the entire GL back end
// (RB_ExecuteBackEndCommands). All of Doom 3's 2D rendering (console, HUD,
// menus, PDA) goes through idGuiModel -> DrawStretchPic -> a 2D viewDef
// (EmitFullScreen) -> GL 2D stretchPic commands. Those commands were simply
// discarded, so the in-game UI was invisible even though input and the
// separate Win32 console (win_viewlog) worked.
//
// The fix: walk the SAME command chain and re-emit the 2D views' drawSurfs as
// RTGL1 *swapchained* primitives (RgMeshPrimitiveSwapchainedEXT). RTGL1
// rasterizes those directly into the swapchain image after the path-traced
// frame (VulkanDevice.cpp DrawToSwapchain, LOAD_OP_LOAD so the 3D image is
// preserved), with alpha blending and no depth test. This is exactly the
// 2D/HUD overlay mechanism (see RTGL rasterizer / HUD composite).
//
// IMPORTANT: this is PORT-SIDE ONLY. The swapchain rasterizer pipelines and
// shaders (RsRasterizer.vert.spv / RsSwapchain.frag.spv) already ship inside
// the deployed RTGL1.dll + aligned spv set, so no DLL rebuild / no shader
// regen is needed -> the DLL/spv stay aligned (avoids the historical
// "all-black" layout-mismatch trap).
//
// Coordinate / color conventions
// ------------------------------
//  * Doom3 2D GUI is authored in a fixed 640x480 virtual screen
//    (SCREEN_WIDTH/HEIGHT, RenderSystem.h), origin top-left, +Y down.
//  * We emit vertex positions ALREADY in Vulkan clip space and pass an
//    identity pViewProjection (RsRasterizer.vert: gl_Position = viewProj *
//    position; mesh==NULL -> instance transform identity). Vulkan NDC:
//    x=-1 left..+1 right, y=-1 TOP..+1 bottom (positive-height viewport).
//    So: ndcX = 2*x/640 - 1, ndcY = 2*y/480 - 1. rt_ui_flipY inverts Y if
//    the runtime shows the UI upside down (visual check is left to the user;
//    we only compile here, per the standing "compile, don't launch" rule).
//  * Per-surface color comes from the material's evaluated shaderRegisters,
//    exactly like the GL backend (draw_common.cpp:1108-1111):
//    color[k] = regs[ stage0->color.registers[k] ]. We put it in
//    RgMeshPrimitiveInfo::color (the push-constant packedColor) and leave the
//    per-vertex color white, so the final fragment color is
//    unpack(packedColor) * white * texture.
//  * A NULL pTextureName -> RTGL1's 1x1 white texture -> solid color quads
//    (used by "_white" console bars / fills).
//  * RG_MESH_PRIMITIVE_TRANSLUCENT -> SRC_ALPHA / ONE_MINUS_SRC_ALPHA blend,
//    no depth test (SWAPCHAIN raster type), painter's order = submit order.
//
// Limitations (P-UI first pass, for later refinement):
//  * Only the first material stage is used (RTGL1 draws one texture per
//    swapchained primitive; multi-stage GUI materials are approximated).
//  * Offscreen 2D views (screenshot / remote render) are also drawn, since
//    this port has no separate render target for them.
//  * Font texture alpha / blend mode is taken as-is from the material.
//
// In-world interactive GUIs (terminals/keypads/screens) are NOT pure 2D
// views: they are injected into the 3D view as SS_GUI quads. They are
// handled by RTGL_SubmitWorldGuis() below, which by default submits them
// to the WORLD raster channel so they depth-test against the scene (the
// earlier swapchain approach drew them through characters/geometry).
// ===========================================================================

static idList<RgPrimitiveVertex> s_uiVerts;
static idList<uint32_t>          s_uiIndices;
// --- Option 1 (2026-12-17): flat-colour BLAS emit proxy per GUI panel --------
// In-world GUI panels are WORLD-rasterized (never in the BLAS), so the ray-traced
// mirror / indirect bounces / fog cannot see their emission. For each visible
// panel we upload ONE dynamic BLAS proxy quad carrying a constant colour sampled
// from the GUI's own stage registers (approximated by a 3x3 grid of the panel's
// drawSurfs). HitInfo.inl turns colorFactor_base into h.albedo, and emission =
// h.albedo * emissiveMult * emissiveRadiance reaches reflection/refraction rays,
// indirect bounces and volumetric surfels. The primary-ray screen emission is
// suppressed by RG_MESH_PRIMITIVE_NO_PRIMARY_EMISSION (RTGL1 shader change), so
// the on-screen WORLD-raster overlay is not brightened by the flat colour.
struct rtglGuiEmitPanel_t {
    uint64_t           key;      // quantized world-space panel origin
    float              mm[16];   // GUI local -> world (first drawSurf's)
    const srfTriangles_t *tri;   // geometry of the first drawSurf (proxy quad)
    float              cr, cg, cb;   // accumulated colour (linear)
    float              w;            // sample weight
    uint64_t           uid;
    idVec3             cam;          // camera world pos (for the depth push)
};
static idList<rtglGuiEmitPanel_t> s_guiEmitPanels;

// ---------------------------------------------------------------------------
// View-independent proxy source (2026-12-23).
//
// s_guiEmitPanels is rebuilt every frame from the current view's drawSurfs,
// which are frustum/PVS culled. A GUI panel therefore emits light only while
// the camera sees it: rotating away removes the proxy from the BLAS and the
// indirect illumination of nearby geometry drops (verified with
// rt_ui_guiEmit_enable 0/1 and the [RTGL GUI-EMIT] debug lines).
//
// Fix: keep a persistent union of every panel ever seen, keyed by the SAME
// stable uid (RTGL_GuiEmitKey of the panel's world-space modelMatrix). Frame
// data is only a REFRESH of colour/geometry; the cached copy owns view-
// independent vertex data so it stays valid after the frame allocator dies.
// Membership is view-independent, exactly like rt_light_stableSet, so a proxy
// is uploaded every frame regardless of frustum. A map change clears the union.
// The view-ray depthPush is intentionally NOT baked: it depends on camera
// position and would make proxy geometry (and thus lighting) view-dependent.
// ---------------------------------------------------------------------------
struct rtglCachedGuiPanel_t {
    uint64_t                uid;
    float                   mm[16];
    float                   cr, cg, cb, w;    // accumulated stage colour
    idList<RgPrimitiveVertex> verts;         // world-space, NO push applied
    idList<uint32_t>        idx;
    idVec3                  faceNormal;      // geometric normal, camera-independent
    int                     lastSeenFrame;   // debug / staleness bookkeeping
    // Phase 1: frozen linear GUI colour for stable analytic NEE lights.
    bool                    neeColorInit;
    float                   neeR, neeG, neeB;
};
static idList<rtglCachedGuiPanel_t> s_cachedGuiPanels;
static idStr                       s_guiEmitMapName;

static void RTGL_GuiEmitMapCheck( void ) {
    const char *cur = ( session != NULL ) ? session->GetCurrentMapName() : "";
    if ( cur == NULL ) { cur = ""; }
    if ( s_guiEmitMapName.Cmp( cur ) != 0 ) {
        s_cachedGuiPanels.Clear();
        s_guiEmitMapName = cur;
    }
}

static uint64_t RTGL_GuiEmitKey( const float mm[16] ) {
    // All content quads of one physical panel share the same modelMatrix
    // translation (EmitToCurrentView passes the same matrix to every surf).
    // Quantize to 0.25 Doom units to get a stable per-panel key.
    uint64_t h = 1469598103934665603ULL;
    auto mix = [ &h ]( float f ) {
        uint32_t v = (uint32_t)(int)( f * 4.0f );
        h ^= v;
        h *= 1099511628211ULL;
    };
    mix( mm[12] ); mix( mm[13] ); mix( mm[14] );
    return h;
}

// Defined after RTGL_EvalGuiStage (which it uses).
static void RTGL_GuiEmitAccumulate( const drawSurf_t *surf, int surfIndex,
                                    const idVec3 &cam );

// Debug: placement log + optional rt_dbg_lightViz gizmo for each proxy panel.
static void RTGL_GuiEmitDebug( uint64_t uid, RgColor4DPacked32 color,
                               const idVec3 &center, float w, int nv, int dbg );

// Build world-space proxy geometry from a frame panel. applyPush=false is used
// by the view-independent cache: the view-ray push depends on camera position
// and must NOT be baked into cached geometry (that would reintroduce the exact
// view dependence we are removing).
static void RTGL_GuiEmitBuildVerts( const rtglGuiEmitPanel_t &p,
                                    idList<RgPrimitiveVertex> &verts,
                                    idList<uint32_t> &idx,
                                    const idVec3 &faceNormal,
                                    bool applyPush ) {
    const srfTriangles_t *tri = p.tri;
    const float push     = rt_ui_guiEmit_depthPush.GetFloat();
    const int   pushMode = rt_ui_guiEmit_pushMode.GetInteger();
    verts.Clear(); idx.Clear();
    verts.SetNum( tri->numVerts );
    for ( int k = 0; k < tri->numVerts; k++ ) {
        const idDrawVert &src = tri->verts[k];
        float x = src.xyz.x, y = src.xyz.y, z = src.xyz.z;
        // GUI local -> world (column-major, same as WORLD-raster path).
        float wx = p.mm[0]*x + p.mm[4]*y + p.mm[8] *z + p.mm[12];
        float wy = p.mm[1]*x + p.mm[5]*y + p.mm[9] *z + p.mm[13];
        float wz = p.mm[2]*x + p.mm[6]*y + p.mm[10]*z + p.mm[14];
        if ( applyPush && push > 0.0f ) {
            if ( pushMode == 1 ) {
                wx += faceNormal.x * push;
                wy += faceNormal.y * push;
                wz += faceNormal.z * push;
            } else {
                idVec3 d( p.cam.x - wx, p.cam.y - wy, p.cam.z - wz );
                const float len = d.Length();
                if ( len > 1e-4f ) {
                    const float s = push / len;
                    wx += d.x * s; wy += d.y * s; wz += d.z * s;
                }
            }
        }
        RgPrimitiveVertex &dst = verts[k];
        dst.position[0] = wx;
        dst.position[1] = wy;
        dst.position[2] = wz;
        dst.normalPacked = 0;
        dst.texCoord[0] = src.st.x;
        dst.texCoord[1] = src.st.y;
        dst.color = 0xFFFFFFFF;
        dst._pad0 = 0;
    }
    idx.SetNum( tri->numIndexes );
    for ( int k = 0; k < tri->numIndexes; k++ ) { idx[k] = (uint32_t)tri->indexes[k]; }
}

static idVec3 RTGL_GuiEmitFaceNormal( const rtglGuiEmitPanel_t &p ) {
    const srfTriangles_t *tri = p.tri;
    idVec3 n( 0.0f, 0.0f, 0.0f );
    if ( tri->numIndexes >= 3 && tri->indexes[0] < tri->numVerts &&
         tri->indexes[1] < tri->numVerts && tri->indexes[2] < tri->numVerts ) {
        auto ToWorld = [ &p ]( const idDrawVert &v ) -> idVec3 {
            return idVec3( p.mm[0]*v.xyz.x + p.mm[4]*v.xyz.y + p.mm[8] *v.xyz.z + p.mm[12],
                           p.mm[1]*v.xyz.x + p.mm[5]*v.xyz.y + p.mm[9] *v.xyz.z + p.mm[13],
                           p.mm[2]*v.xyz.x + p.mm[6]*v.xyz.y + p.mm[10]*v.xyz.z + p.mm[14] );
        };
        const idVec3 w0 = ToWorld( tri->verts[ tri->indexes[0] ] );
        const idVec3 w1 = ToWorld( tri->verts[ tri->indexes[1] ] );
        const idVec3 w2 = ToWorld( tri->verts[ tri->indexes[2] ] );
        n.Cross( w1 - w0, w2 - w0 );
        if ( n.Length() > 1e-6f ) {
            n.Normalize();
            // Camera-independent orientation is required for cached geometry;
            // pick a deterministic hemisphere from the panel's own basis.
            if ( n.z < 0.0f ) { n = -n; }
        } else {
            n.Set( 0.0f, 0.0f, 0.0f );
        }
    }
    return n;
}

// Upload one proxy mesh. Shared by the legacy visible-only path and the
// view-independent cached path so the flags/mask semantics stay identical.
static void RTGL_GuiEmitUpload( uint64_t uid, RgColor4DPacked32 color,
                                const idList<RgPrimitiveVertex> &verts,
                                const idList<uint32_t> &idx,
                                float w, int nv ) {
    const float radiance = rt_ui_guiEmit_radiance.GetFloat();

    RgMeshInfo mesh = {};
    mesh.sType = RG_STRUCTURE_TYPE_MESH_INFO;
    mesh.pNext = NULL;
    mesh.flags = 0;
    mesh.uniqueObjectID = uid;
    mesh.pMeshName = NULL;
    RTGL_IdentityTransform( &mesh.transform );  // verts already in world
    mesh.isExportable = 0;
    mesh.animationTime = 0.0f;
    mesh.localLightsIntensity = 1.0f;

    RgMeshPrimitiveEmissiveRadianceEXT radianceExt = {};
    radianceExt.sType = RG_STRUCTURE_TYPE_MESH_PRIMITIVE_EMISSIVE_RADIANCE_EXT;
    radianceExt.pNext = NULL;
    radianceExt.radiance = radiance;

    RgMeshPrimitiveInfo prim = {};
    prim.sType = RG_STRUCTURE_TYPE_MESH_PRIMITIVE_INFO;
    prim.pNext = &radianceExt;
    prim.flags = RG_MESH_PRIMITIVE_NO_SHADOW |
                 RG_MESH_PRIMITIVE_NO_PRIMARY_EMISSION |
                 RG_MESH_PRIMITIVE_NO_PRIMARY_VISIBILITY |
                 RG_MESH_PRIMITIVE_FORCE_EXACT_NORMALS;
    if ( rt_ui_guiEmit_nee.GetBool() && rt_ui_guiEmit_neeDisableBlas.GetBool() ) {
        prim.flags |= RG_MESH_PRIMITIVE_NO_INDIRECT_EMISSION;
    }
    prim.primitiveIndexInMesh = 0;
    prim.pVertices = verts.Ptr();
    prim.vertexCount = (uint32_t)verts.Num();
    prim.pIndices = idx.Ptr();
    prim.indexCount = (uint32_t)idx.Num();
    prim.pTextureName = NULL;
    prim.textureFrame = 0;
    prim.color = color;
    prim.emissive = 1.0f;
    prim.classicLight = 1.0f;

    idVec3 center( 0.0f, 0.0f, 0.0f );
    for ( int k = 0; k < verts.Num(); k++ ) {
        center.x += verts[k].position[0];
        center.y += verts[k].position[1];
        center.z += verts[k].position[2];
    }
    if ( verts.Num() > 0 ) {
        const float inv = 1.0f / (float)verts.Num();
        center.x *= inv; center.y *= inv; center.z *= inv;
    }
    const int emDbg = rt_ui_guiEmit_debug.GetInteger();
    if ( emDbg > 0 ) { RTGL_GuiEmitDebug( uid, color, center, w, nv, emDbg ); }

    RgResult upRes = rg.rgUploadMeshPrimitive( &mesh, &prim );
    if ( upRes == RG_RESULT_SUCCESS || upRes == RG_RESULT_SUCCESS_FOUND_MESH ) {
        g_rtglStats.guiEmitPanels++;
    }
}

static RgColor4DPacked32 RTGL_GuiEmitColor( float cr, float cg, float cb, float w ) {
    float r = cr / w, g = cg / w, b = cb / w;
    float peak = r;
    if ( g > peak ) { peak = g; }
    if ( b > peak ) { peak = b; }
    if ( peak > 0.0f ) { const float s = 1.0f / peak; r *= s; g *= s; b *= s; }
    return RTGL_PackColorF( r, g, b, 1.0f );
}

// Flush one flat-colour BLAS proxy primitive per accumulated panel.
static void RTGL_GuiEmitFlush( void ) {
    if ( !rg.rgUploadMeshPrimitive ) { return; }
    if ( rt_ui_guiEmit_radiance.GetFloat() <= 0.0f ) { return; }
    static idList<RgPrimitiveVertex> verts;
    static idList<uint32_t>          idx;

    for ( int i = 0; i < s_guiEmitPanels.Num(); i++ ) {
        const rtglGuiEmitPanel_t &p = s_guiEmitPanels[i];
        if ( p.w <= 0.0f || !p.tri || p.tri->numVerts <= 0 ) { continue; }
        const RgColor4DPacked32 color = RTGL_GuiEmitColor( p.cr, p.cg, p.cb, p.w );
        const idVec3 faceNormal = ( rt_ui_guiEmit_depthPush.GetFloat() > 0.0f &&
                                    rt_ui_guiEmit_pushMode.GetInteger() == 1 )
                                  ? RTGL_GuiEmitFaceNormal( p ) : idVec3( 0, 0, 0 );
        RTGL_GuiEmitBuildVerts( p, verts, idx, faceNormal, true );
        RTGL_GuiEmitUpload( p.uid, color, verts, idx, p.w, p.tri->numVerts );
    }
}

// ---------------------------------------------------------------------------
// View-independent path: refresh the persistent union from this frame's
// visible panels (capture only), then upload EVERY cached panel every frame.
// ---------------------------------------------------------------------------
static void RTGL_GuiEmitCacheRefresh( void ) {
    static idList<RgPrimitiveVertex> verts;
    static idList<uint32_t>          idx;
    for ( int i = 0; i < s_guiEmitPanels.Num(); i++ ) {
        const rtglGuiEmitPanel_t &p = s_guiEmitPanels[i];
        if ( p.w <= 0.0f || !p.tri || p.tri->numVerts <= 0 ) { continue; }
        rtglCachedGuiPanel_t *c = NULL;
        for ( int j = 0; j < s_cachedGuiPanels.Num(); j++ ) {
            if ( s_cachedGuiPanels[j].uid == p.uid ) { c = &s_cachedGuiPanels[j]; break; }
        }
        if ( !c ) {
            rtglCachedGuiPanel_t fresh;
            memset( &fresh, 0, sizeof( fresh ) );
            fresh.uid = p.uid;
            s_cachedGuiPanels.Append( fresh );
            c = &s_cachedGuiPanels[ s_cachedGuiPanels.Num() - 1 ];
        }
        memcpy( c->mm, p.mm, sizeof( c->mm ) );
        c->cr = p.cr; c->cg = p.cg; c->cb = p.cb; c->w = p.w;
        c->lastSeenFrame = g_rtglFrameIndex;
        c->faceNormal = RTGL_GuiEmitFaceNormal( p );
        // Phase 0: cached verts are normally UNPUSHED (view-ray push is camera
        // dependent and would reintroduce view dependence). With pushMode=1 the
        // push is along the panel's own geometric face normal, which is camera-
        // independent, so bake it into the cached union exactly once.
        const bool bakeFaceNormalPush =
            ( rt_ui_guiEmit_pushMode.GetInteger() == 1 ) &&
            ( rt_ui_guiEmit_depthPush.GetFloat() > 0.0f );
        RTGL_GuiEmitBuildVerts( p, verts, idx, c->faceNormal, bakeFaceNormalPush );
        c->verts = verts;
        c->idx = idx;
        // Phase 1: freeze analytic NEE light colour at first observation (or
        // follow live GUI stage colour when neeFreezeColor=0).
        if ( !c->neeColorInit || !rt_ui_guiEmit_neeFreezeColor.GetBool() ) {
            const float invW = 1.0f / p.w;
            c->neeR = p.cr * invW;
            c->neeG = p.cg * invW;
            c->neeB = p.cb * invW;
            c->neeColorInit = true;
        }
    }
}

static void RTGL_GuiEmitCachedFlush( void ) {
    if ( !rg.rgUploadMeshPrimitive ) { return; }
    if ( rt_ui_guiEmit_radiance.GetFloat() <= 0.0f ) { return; }
    for ( int i = 0; i < s_cachedGuiPanels.Num(); i++ ) {
        const rtglCachedGuiPanel_t &c = s_cachedGuiPanels[i];
        if ( c.w <= 0.0f || c.verts.Num() <= 0 || c.idx.Num() <= 0 ) { continue; }
        const RgColor4DPacked32 color = RTGL_GuiEmitColor( c.cr, c.cg, c.cb, c.w );
        RTGL_GuiEmitUpload( c.uid, color, c.verts, c.idx, c.w, c.verts.Num() );
    }
}

// Debug helper for the GUI emit proxy: throttled placement line + optional
// rt_dbg_lightViz gizmo showing WHERE the proxy quad sits in the world.
static void RTGL_GuiEmitDebug( uint64_t uid, RgColor4DPacked32 color,
                               const idVec3 &center, float w, int nv, int dbg ) {
    static int s_emitPrintCount = 0;
    const int rep = rt_dbg_printRepeat.GetInteger();
    const bool print = ( rep <= 0 ) || ( ( s_emitPrintCount++ % rep ) == 0 );
    if ( print ) {
        common->Printf( "[RTGL GUI-EMIT] f=%d uid=0x%llX pos=(%8.1f %8.1f %8.1f) "
                        "col=#%08X rgb=(%.2f %.2f %.2f) w=%.1f push=%.2f mode=%d nv=%d\n",
                        g_rtglFrameIndex, (unsigned long long)uid,
                        center.x, center.y, center.z, (unsigned int)color,
                        float( color & 255u ) / 255.0f,
                        float( ( color >> 8 ) & 255u ) / 255.0f,
                        float( ( color >> 16 ) & 255u ) / 255.0f,
                        w, rt_ui_guiEmit_depthPush.GetFloat(),
                        rt_ui_guiEmit_pushMode.GetInteger(),
                        nv );
    }
    if ( dbg >= 2 ) {
        const int vizMode = rt_dbg_lightViz.GetInteger();
        if ( vizMode > 0 ) {
            RTGL_EmitLightViz( center, 8.0f, color, vizMode, uid );
        }
    }
}

// Identity matrix, valid for the whole call (rgUploadMeshPrimitive copies the
// 16 floats into the collector; see RasterizedDataCollector.cpp:286).
static const float kUI_IdentityVP[16] = {
    1.0f, 0.0f, 0.0f, 0.0f,
    0.0f, 1.0f, 0.0f, 0.0f,
    0.0f, 0.0f, 1.0f, 0.0f,
    0.0f, 0.0f, 0.0f, 1.0f,
};

static void RTGL_UIVertex( RgPrimitiveVertex *dst, const idDrawVert *src,
                           float sx, float sy, bool flipY ) {
    float ny = src->xyz.y * sy - 1.0f;      // Vulkan: y=0 (top) -> -1
    if ( flipY ) { ny = -ny; }
    dst->position[0] = src->xyz.x * sx - 1.0f;
    dst->position[1] = ny;
    dst->position[2] = 0.0f;
    dst->normalPacked = 0;                  // unused by the rasterizer VS
    dst->texCoord[0]  = src->st.x;
    dst->texCoord[1]  = src->st.y;
    dst->color        = 0xFFFFFFFF;         // color lives in prim.color
    dst->_pad0        = 0;
}

struct rtglGuiStageDraw_t {
    const char        *textureName;
    RgColor4DPacked32  color;
    float              emissive;
    bool               hasTexMat;
    float              texMat[2][3];
};

static void RTGL_ApplyGuiTexMat( RgPrimitiveVertex *verts, const idDrawVert *srcVerts,
                                 int numVerts, const rtglGuiStageDraw_t &st ) {
    if ( !st.hasTexMat ) {
        for ( int k = 0; k < numVerts; k++ ) {
            verts[k].texCoord[0] = srcVerts[k].st.x;
            verts[k].texCoord[1] = srcVerts[k].st.y;
        }
        return;
    }
    for ( int k = 0; k < numVerts; k++ ) {
        float u = srcVerts[k].st.x;
        float v = srcVerts[k].st.y;
        verts[k].texCoord[0] = u * st.texMat[0][0] + v * st.texMat[0][1] + st.texMat[0][2];
        verts[k].texCoord[1] = u * st.texMat[1][0] + v * st.texMat[1][1] + st.texMat[1][2];
    }
}

// Mirror of draw_common.cpp:1017-1124 (RB_T_RenderShaderPasses).
// Evaluates conditionRegister, blend mode (blend add -> ADDITIVE via
// emissive > FLT_EPSILON; blend blend -> standard SRC_ALPHA/ONE_MINUS_SRC_ALPHA;
// maskcolor / GL_DST_ALPHA skipped), stage color, and 2x3 texture matrix.
static bool RTGL_EvalGuiStage( const drawSurf_t *surf, int stageIndex,
                               rtglGuiStageDraw_t *out ) {
    const idMaterial *mat = surf ? surf->material : NULL;
    if ( !mat || stageIndex < 0 || stageIndex >= mat->GetNumStages() ) {
        return false;
    }
    const shaderStage_t *stage = mat->GetStage( stageIndex );
    if ( !stage ) { return false; }

    const float *regs = surf->shaderRegisters;
    if ( regs && !regs[ stage->conditionRegister ] ) {
        return false;
    }
    if ( stage->lighting != SL_AMBIENT ) {
        return false;
    }
    if ( ( stage->drawStateBits & ( GLS_REDMASK | GLS_GREENMASK | GLS_BLUEMASK ) ) ==
         ( GLS_REDMASK | GLS_GREENMASK | GLS_BLUEMASK ) ) {
        return false; // maskcolor-only stage
    }

    int srcBlend = stage->drawStateBits & GLS_SRCBLEND_BITS;
    int dstBlend = stage->drawStateBits & GLS_DSTBLEND_BITS;
    if ( srcBlend == GLS_SRCBLEND_DST_ALPHA ||
         srcBlend == GLS_SRCBLEND_ONE_MINUS_DST_ALPHA ||
         dstBlend == GLS_DSTBLEND_DST_ALPHA ||
         dstBlend == GLS_DSTBLEND_ONE_MINUS_DST_ALPHA ) {
        return false; // relies on prior maskcolor pass into dest alpha
    }

    float cr = 1.0f, cg = 1.0f, cb = 1.0f, ca = 1.0f;
    if ( regs ) {
        cr = regs[ stage->color.registers[0] ];
        cg = regs[ stage->color.registers[1] ];
        cb = regs[ stage->color.registers[2] ];
        ca = regs[ stage->color.registers[3] ];
    }

    int bakeMode = 0;
    float emissive = 0.0f;
    if ( dstBlend == GLS_DSTBLEND_ONE ) {
        // Additive stage (e.g. gui/addhighlight, gui/test/gui_scanlines,
        // gui/outerglowbar, gui/addlogo). Without ADDITIVE blend, these
        // full-screen 24-bit black-background TGAs (alpha=1) overwrite the
        // entire door/computer screen with opaque black.
        if ( cr <= 0.0f && cg <= 0.0f && cb <= 0.0f ) {
            return false;
        }
        if ( srcBlend == GLS_SRCBLEND_ONE ) {
            ca = 1.0f;
        } else if ( ca <= 0.0f ) {
            return false;
        }
        emissive = 1e-4f; // > FLT_EPSILON -> PipelineStateFlagBits::ADDITIVE
    } else if ( srcBlend == GLS_SRCBLEND_DST_COLOR && dstBlend == GLS_DSTBLEND_ZERO ) {
        bakeMode = 1;
        ca = 1.0f;
    } else if ( srcBlend == GLS_SRCBLEND_ZERO && dstBlend == GLS_DSTBLEND_ONE_MINUS_SRC_COLOR ) {
        bakeMode = 2;
        ca = 1.0f;
    } else if ( srcBlend == GLS_SRCBLEND_ONE && dstBlend == GLS_DSTBLEND_ZERO ) {
        ca = 1.0f;
    } else {
        if ( ca <= 0.0f ) {
            return false;
        }
    }

    out->textureName = RTGL_GuiStageTexture( stage, bakeMode );
    out->color       = RTGL_PackColorF( cr, cg, cb, ca );
    out->emissive    = emissive;
    out->hasTexMat   = ( stage->texture.hasMatrix && regs != NULL );
    if ( out->hasTexMat ) {
        out->texMat[0][0] = regs[ stage->texture.matrix[0][0] ];
        out->texMat[0][1] = regs[ stage->texture.matrix[0][1] ];
        out->texMat[0][2] = regs[ stage->texture.matrix[0][2] ];
        out->texMat[1][0] = regs[ stage->texture.matrix[1][0] ];
        out->texMat[1][1] = regs[ stage->texture.matrix[1][1] ];
        out->texMat[1][2] = regs[ stage->texture.matrix[1][2] ];
    }
    return true;
}

// Sample the evaluated GUI stage colour of one drawSurf and fold it into the
// panel's accumulated colour. Every drawSurf of a panel is a "sample point"
// (a 3x3 grid is a good mental model): average the visible stages' register
// colours, normalized per panel, so major colour changes (red->green animation)
// are captured while per-element detail is intentionally not.
static void RTGL_GuiEmitAccumulate( const drawSurf_t *surf, int surfIndex,
                                    const idVec3 &cam ) {
    if ( !surf->space ) { return; }
    const float *mm = surf->space->modelMatrix;
    uint64_t key = RTGL_GuiEmitKey( mm );

    rtglGuiEmitPanel_t *p = NULL;
    for ( int i = 0; i < s_guiEmitPanels.Num(); i++ ) {
        if ( s_guiEmitPanels[i].key == key ) { p = &s_guiEmitPanels[i]; break; }
    }
    if ( !p ) {
        rtglGuiEmitPanel_t np;
        memset( &np, 0, sizeof( np ) );
        np.key = key;
        memcpy( np.mm, mm, sizeof( np.mm ) );
        np.tri = surf->geo;
        np.cr = np.cg = np.cb = 0.0f;
        np.w = 0.0f;
        np.uid = 0x9000000000000000ULL | ( key & 0x0FFFFFFFFFFFFFFFULL );
        np.cam = cam;
        s_guiEmitPanels.Append( np );
        p = &s_guiEmitPanels[ s_guiEmitPanels.Num() - 1 ];
    }

    // Average the evaluated stage register colours, weighted by luminance so
    // bright (coloured) elements dominate over dim/black backgrounds.
    const int nStages = surf->material->GetNumStages();
    for ( int st = 0; st < nStages; st++ ) {
        rtglGuiStageDraw_t s;
        if ( !RTGL_EvalGuiStage( surf, st, &s ) ) { continue; }
        const float *regs = surf->shaderRegisters;
        const shaderStage_t *stage = surf->material->GetStage( st );
        float r = 1.0f, g = 1.0f, b = 1.0f;
        if ( regs && stage ) {
            r = regs[ stage->color.registers[0] ];
            g = regs[ stage->color.registers[1] ];
            b = regs[ stage->color.registers[2] ];
        }
        const float lum = r + g + b;
        if ( lum <= 0.0f ) { continue; }
        p->cr += r; p->cg += g; p->cb += b;
        p->w += 1.0f;
    }
}

void RTGL_SubmitUI( const void *cmdHead ) {
    if ( !rt_ui_enable.GetBool() ) { return; }
    if ( !RTGL_FrameActive() ) { return; }
    if ( !rg.rgUploadMeshPrimitive ) { return; }
    const emptyCommand_t *cmd = (const emptyCommand_t *)cmdHead;
    if ( !cmd ) { return; }

    const bool flipY = rt_ui_flipY.GetBool();
    // Doom3 GUI virtual screen is a fixed 640x480 (SCREEN_WIDTH/HEIGHT in
    // RenderSystem.h). Use literals so this file has no extra include deps.
    const float sx = 2.0f / 640.0f;
    const float sy = 2.0f / 480.0f;

    for ( const emptyCommand_t *c = cmd; c; c = (const emptyCommand_t *)c->next ) {
        if ( c->commandId != RC_DRAW_VIEW ) { continue; }
        const drawSurfsCommand_t *dv = (const drawSurfsCommand_t *)c;
        const viewDef_t *v = dv->viewDef;
        if ( !v ) { continue; }
        // 2D / GUI view: no viewEntitys (same test the GL backend uses at
        // tr_backend.cpp:666 to count a "2D" view). 3D views have entitys and
        // are handled by RTGL_SubmitCommands (world geometry) instead.
        if ( v->viewEntitys ) { continue; }

        for ( int i = 0; i < v->numDrawSurfs; i++ ) {
            const drawSurf_t *surf = v->drawSurfs[i];
            g_rtglStats.uiSurfs++;
            if ( !surf || !surf->geo || !surf->material ) { continue; }
            const srfTriangles_t *tri = surf->geo;
            if ( tri->numVerts <= 0 || tri->numIndexes <= 0 ||
                 !tri->verts || !tri->indexes ) { continue; }

            s_uiVerts.SetNum( tri->numVerts );
            for ( int k = 0; k < tri->numVerts; k++ ) {
                RTGL_UIVertex( &s_uiVerts[k], &tri->verts[k], sx, sy, flipY );
            }
            s_uiIndices.SetNum( tri->numIndexes );
            for ( int k = 0; k < tri->numIndexes; k++ ) {
                s_uiIndices[k] = (uint32_t)tri->indexes[k];
            }

            RgMeshPrimitiveSwapchainedEXT sw = {};
            sw.sType           = RG_STRUCTURE_TYPE_MESH_PRIMITIVE_SWAPCHAINED_EXT;
            sw.pNext           = NULL;
            sw.flags           = 0;
            sw.pViewport       = NULL;             // full swapchain viewport
            sw.pView           = NULL;
            sw.pProjection     = NULL;
            sw.pViewProjection = kUI_IdentityVP;  // positions are already NDC

            const int nStages = surf->material->GetNumStages();
            for ( int stIdx = 0; stIdx < nStages; stIdx++ ) {
                rtglGuiStageDraw_t st;
                if ( !RTGL_EvalGuiStage( surf, stIdx, &st ) ) { continue; }
                RTGL_ApplyGuiTexMat( s_uiVerts.Ptr(), tri->verts, tri->numVerts, st );

                RgMeshPrimitiveInfo prim = {};
                prim.sType                = RG_STRUCTURE_TYPE_MESH_PRIMITIVE_INFO;
                prim.pNext                = &sw;
                prim.flags                = RG_MESH_PRIMITIVE_TRANSLUCENT;
                prim.primitiveIndexInMesh = (uint32_t)stIdx;
                prim.pVertices            = s_uiVerts.Ptr();
                prim.vertexCount          = (uint32_t)tri->numVerts;
                prim.pIndices             = s_uiIndices.Ptr();
                prim.indexCount           = (uint32_t)tri->numIndexes;
                prim.pTextureName         = st.textureName;
                prim.textureFrame         = 0;
                prim.color                = st.color;
                prim.emissive             = st.emissive;
                prim.classicLight         = 1.0f;

                RgResult r = rg.rgUploadMeshPrimitive( NULL, &prim );
                if ( r == RG_RESULT_SUCCESS || r == RG_RESULT_SUCCESS_FOUND_MESH ) {
                    g_rtglStats.uiPrims++;
                    g_rtglStats.uiVerts += tri->numVerts;
                }
            }
        }
    }
}




// ===========================================================================
// P-UI / world GUIs - depth-tested against the scene (2026-11-14 fix #2)
//
// In-world interactive GUI surfaces (terminals, keypads, security monitors,
// PDA panels) reach us as SS_GUI (sort -2) drawSurfs inside the 3D view
// (tr_light.cpp:1339 R_RenderGuiSurf -> EmitToCurrentView -> EmitSurface).
// gui->Redraw() rebuilds these quads every frame -> the "animated" content.
//
// History:
//  * first pass: submitted them as SWAPCHAIN overlays (mesh==NULL +
//    RgMeshPrimitiveSwapchainedEXT). That drew them, but the SWAPCHAIN raster
//    pass has NO depth attachment: RasterizedDataCollector.cpp ToPipelineState
//    only adds DEPTH_TEST when rasterType != SWAPCHAIN. Result: the GUI drew on
//    top of everything -> a screen floating through a character's back.
//
// This fix (mode 1, default): submit them through the WORLD raster channel so
// they are depth-tested against the ray-traced scene:
//   * RasterPass::CreateWorldRenderPass depth attachment LOADs the depth that
//     DepthCopying::Process(false) copies from FB_IMAGE_INDEX_DEPTH_NDC (the
//     real primary-hit depth written by RaygenPrimary.inl:129/442). The port
//     runs full ray tracing (RG_EndFrame -> rgDrawFrame, no disable* flags),
//     so that depth is genuine.
//   * ToPipelineState gives WORLD primitives DEPTH_TEST (LESS_OR_EQUAL),
//     pipeline depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL.
//   * DrawToFinalImage runs AFTER denoiser->Denoise (VulkanDevice.cpp:738/750),
//     so the crisp GUI is not blurred; illumVolumeEnable=0 so RsWorld.inl
//     only multiplies by max(1, avgLuminance) - no darkening.
//
// Geometry convention (mirrors the proven P2 world path in rtgl_geometry.cpp):
// vertices are transformed to WORLD space by the surface's guiSpace->
// modelMatrix (Doom column-major), mesh.transform = identity, and NO
// SwapchainedEXT chain. RG_MESH_PRIMITIVE_TRANSLUCENT makes IsRasterized()
// route it to GeometryRasterType::WORLD; RTGL1 projects with its own
// cameraInfo view/proj - the SAME camera used for the ray-traced walls, so the
// GUI lands exactly on its panel and its depth is comparable to the scene.
//
// Coplanar z-fighting: Doom walls are zero-thickness plane sheets and the GUI
// quad sits exactly on the panel surface. We push each vertex a tiny fraction
// of the way toward the camera (rt_ui_worldGuisDepthBias, default 0.002):
//     p += (camPos - p) * bias
// Because the offset is along the view ray, the perspective-projected screen
// position is UNCHANGED while NDC depth is pulled slightly closer, so the GUI
// wins the LESS_OR_EQUAL test against the wall without visibly floating.
//
// PORT-SIDE ONLY: reuses the already-deployed WORLD rasterizer + shaders; no
// DLL/spv rebuild, so they stay aligned (no "all-black" layout-mismatch trap).
// rt_ui_worldGuisMode 0 restores the old swapchain (no depth) path as a
// fallback if runtime validation shows a problem (we compile but don't run).
// ===========================================================================

static idList<RgPrimitiveVertex> s_wgVerts;
static idList<uint32_t>          s_wgIndices;

// Doom column-major 4x4 transform of an in-place vec4 (m[col*4+row]).
static void RTGL_Transform4( const float m[16], float v[4] ) {
    float o[4];
    for ( int r = 0; r < 4; r++ ) {
        o[r] = m[r] * v[0] + m[4 + r] * v[1] + m[8 + r] * v[2] + m[12 + r] * v[3];
    }
    v[0] = o[0]; v[1] = o[1]; v[2] = o[2]; v[3] = o[3];
}

// Old (mode 0) swapchain path: GUI vertices baked to NDC, drawn with no
// depth test. Kept only as a runtime fallback; see the mode-1 path below.
static RgResult RTGL_SubmitWorldGui_Swapchain( const drawSurf_t *surf,
                                               const srfTriangles_t *tri,
                                               const viewDef_t *v,
                                               bool flipY ) {
    static const float kIdentityVP[16] = {
        1,0,0,0,  0,1,0,0,  0,0,1,0,  0,0,0,1,
    };
    const float *mv   = surf->space->modelViewMatrix;
    const float *proj = v->projectionMatrix;
    s_wgVerts.SetNum( tri->numVerts );
    for ( int k = 0; k < tri->numVerts; k++ ) {
        const idDrawVert *src = &tri->verts[k];
        float p[4] = { src->xyz.x, src->xyz.y, src->xyz.z, 1.0f };
        RTGL_Transform4( mv, p );
        RTGL_Transform4( proj, p );
        if ( p[3] <= 1e-4f ) { return RG_RESULT_WRONG_FUNCTION_ARGUMENT; }
        float invw = 1.0f / p[3];
        float ny = -( p[1] * invw );
        if ( flipY ) { ny = -ny; }
        RgPrimitiveVertex *dst = &s_wgVerts[k];
        dst->position[0] = p[0] * invw;
        dst->position[1] = ny;
        dst->position[2] = 0.0f;
        dst->normalPacked = 0;
        dst->texCoord[0]  = src->st.x;
        dst->texCoord[1]  = src->st.y;
        dst->color        = 0xFFFFFFFF;
        dst->_pad0        = 0;
    }
    s_wgIndices.SetNum( tri->numIndexes );
    for ( int k = 0; k < tri->numIndexes; k++ ) { s_wgIndices[k] = (uint32_t)tri->indexes[k]; }

    RgMeshPrimitiveSwapchainedEXT sw = {};
    sw.sType           = RG_STRUCTURE_TYPE_MESH_PRIMITIVE_SWAPCHAINED_EXT;
    sw.pViewProjection = kIdentityVP;

    RgResult lastRes = RG_RESULT_SUCCESS;
    const int nStages = surf->material->GetNumStages();
    for ( int stIdx = 0; stIdx < nStages; stIdx++ ) {
        rtglGuiStageDraw_t st;
        if ( !RTGL_EvalGuiStage( surf, stIdx, &st ) ) { continue; }
        RTGL_ApplyGuiTexMat( s_wgVerts.Ptr(), tri->verts, tri->numVerts, st );

        RgMeshPrimitiveInfo prim = {};
        prim.sType                = RG_STRUCTURE_TYPE_MESH_PRIMITIVE_INFO;
        prim.pNext                = &sw;
        prim.flags                = RG_MESH_PRIMITIVE_TRANSLUCENT;
        prim.primitiveIndexInMesh = (uint32_t)stIdx;
        prim.pVertices            = s_wgVerts.Ptr();
        prim.vertexCount          = (uint32_t)tri->numVerts;
        prim.pIndices             = s_wgIndices.Ptr();
        prim.indexCount           = (uint32_t)tri->numIndexes;
        prim.pTextureName         = st.textureName;
        prim.color                = st.color;
        prim.emissive             = st.emissive;
        prim.classicLight         = 1.0f;
        lastRes = rg.rgUploadMeshPrimitive( NULL, &prim );
    }
    return lastRes;
}

// New (mode 1) WORLD path: world-space vertices + depth test against scene.
static RgResult RTGL_SubmitWorldGui_World( const drawSurf_t *surf,
                                           const srfTriangles_t *tri,
                                           const viewDef_t *v,
                                           float bias ) {
    const float *mm = surf->space->modelMatrix;       // GUI local -> world
    const idVec3 &cam = v->renderView.vieworg;         // camera world position
    s_wgVerts.SetNum( tri->numVerts );
    for ( int k = 0; k < tri->numVerts; k++ ) {
        const idDrawVert *src = &tri->verts[k];
        float p[4] = { src->xyz.x, src->xyz.y, src->xyz.z, 1.0f };
        RTGL_Transform4( mm, p );                     // -> world space
        if ( bias > 0.0f ) {
            p[0] += ( cam.x - p[0] ) * bias;
            p[1] += ( cam.y - p[1] ) * bias;
            p[2] += ( cam.z - p[2] ) * bias;
        }
        RgPrimitiveVertex *dst = &s_wgVerts[k];
        dst->position[0] = p[0];
        dst->position[1] = p[1];
        dst->position[2] = p[2];
        dst->normalPacked = 0;                        // rasterizer ignores
        dst->texCoord[0]  = src->st.x;
        dst->texCoord[1]  = src->st.y;
        dst->color        = 0xFFFFFFFF;               // color in prim.color
        dst->_pad0        = 0;
    }
    s_wgIndices.SetNum( tri->numIndexes );
    for ( int k = 0; k < tri->numIndexes; k++ ) { s_wgIndices[k] = (uint32_t)tri->indexes[k]; }

    static uint64_t s_worldGuiId = 0;
    RgResult lastRes = RG_RESULT_SUCCESS;
    const int nStages = surf->material->GetNumStages();
    for ( int stIdx = 0; stIdx < nStages; stIdx++ ) {
        rtglGuiStageDraw_t st;
        if ( !RTGL_EvalGuiStage( surf, stIdx, &st ) ) { continue; }
        RTGL_ApplyGuiTexMat( s_wgVerts.Ptr(), tri->verts, tri->numVerts, st );

        RgMeshInfo mesh = {};
        mesh.sType = RG_STRUCTURE_TYPE_MESH_INFO;
        mesh.pNext = NULL;
        mesh.flags = 0;
        mesh.uniqueObjectID = 0x200000000ULL + ( ++s_worldGuiId );
        mesh.pMeshName = NULL;
        RTGL_IdentityTransform( &mesh.transform );   // verts already in world
        mesh.isExportable = 0;
        mesh.animationTime = 0.0f;
        mesh.localLightsIntensity = 1.0f;

        RgMeshPrimitiveInfo prim = {};
        prim.sType                = RG_STRUCTURE_TYPE_MESH_PRIMITIVE_INFO;
        prim.pNext                = NULL;
        prim.flags                = RG_MESH_PRIMITIVE_TRANSLUCENT;
        prim.primitiveIndexInMesh = (uint32_t)stIdx;
        prim.pVertices            = s_wgVerts.Ptr();
        prim.vertexCount          = (uint32_t)tri->numVerts;
        prim.pIndices             = s_wgIndices.Ptr();
        prim.indexCount           = (uint32_t)tri->numIndexes;
        prim.pTextureName         = st.textureName;
        prim.textureFrame         = 0;
        prim.color                = st.color;
        prim.emissive             = st.emissive;
        prim.classicLight         = 1.0f;
        lastRes = rg.rgUploadMeshPrimitive( &mesh, &prim );
    }
    return lastRes;
}

// Phase 1: upload one bounded analytic light per cached GUI panel so the
// deterministic light-grid/NEE estimator replaces the high-variance 1-spp
// indirect BLAS emission hit. Keeps the existing light-grid shortlist stable
// (uid-derived light IDs, frozen colours by default) and clips light to a
// panel-aligned OBB via RgLightBoundsAndCookieEXT.
static void RTGL_GuiEmitNeeFlush( void ) {
    if ( !rg.rgUploadLight ) { return; }
    if ( !rt_ui_guiEmit_nee.GetBool() ) { return; }
    const float radiance = rt_ui_guiEmit_radiance.GetFloat();
    if ( radiance <= 0.0f ) { return; }

    const float scale = idMath::ClampFloat( 0.0f, 100.0f, rt_ui_guiEmit_neeScale.GetFloat() );
    const float obbDepth = idMath::ClampFloat( 1.0f, 256.0f, rt_ui_guiEmit_neeDepth.GetFloat() );
    const int   maxLights = rt_ui_guiEmit_neeMaxLights.GetInteger();
    int         uploaded = 0;

    for ( int i = 0; i < s_cachedGuiPanels.Num(); i++ ) {
        const rtglCachedGuiPanel_t &c = s_cachedGuiPanels[i];
        if ( !c.neeColorInit || c.w <= 0.0f || c.verts.Num() < 3 || c.idx.Num() < 3 ) { continue; }
        if ( maxLights > 0 && uploaded >= maxLights ) { break; }

        idVec3 center( 0.0f, 0.0f, 0.0f );
        for ( int k = 0; k < c.verts.Num(); k++ ) {
            center.x += c.verts[k].position[0];
            center.y += c.verts[k].position[1];
            center.z += c.verts[k].position[2];
        }
        center *= ( 1.0f / (float)c.verts.Num() );

        // Build a stable orthonormal basis on the panel: u along the first
        // non-degenerate edge, v = faceNormal x u. Compute the projected half
        // extents so the OBB covers the whole quad.
        idVec3 normal = c.faceNormal;
        if ( normal.Length() < 0.1f ) { normal.Set( 0.0f, 0.0f, 1.0f ); }
        normal.Normalize();

        idVec3 u( 0.0f, 0.0f, 0.0f );
        for ( int k = 0; k < c.idx.Num() && u.Length() < 0.1f; k += 3 ) {
            const float *a = c.verts[ c.idx[k] ].position;
            const float *b = c.verts[ c.idx[k + 1] ].position;
            u.Set( b[0] - a[0], b[1] - a[1], b[2] - a[2] );
            u -= normal * ( u * normal );
        }
        if ( u.Length() < 0.1f ) { continue; }
        u.Normalize();
        idVec3 v = normal.Cross( u );
        v.Normalize();

        float minU = 1e30f, maxU = -1e30f, minV = 1e30f, maxV = -1e30f;
        for ( int k = 0; k < c.verts.Num(); k++ ) {
            const float *p = c.verts[k].position;
            idVec3 d( p[0] - center.x, p[1] - center.y, p[2] - center.z );
            const float du = d * u, dv = d * v;
            minU = Min( minU, du ); maxU = Max( maxU, du );
            minV = Min( minV, dv ); maxV = Max( maxV, dv );
        }
        const float width  = Max( 0.01f, maxU - minU );
        const float height = Max( 0.01f, maxV - minV );
        const float area   = width * height;
        const float radius = idMath::ClampFloat( 0.5f, 128.0f, idMath::Sqrt( area / idMath::PI ) );
        center += u * ( 0.5f * ( minU + maxU ) ) + v * ( 0.5f * ( minV + maxV ) );

        float r = c.neeR, g = c.neeG, b = c.neeB;
        const float peak = Max( r, Max( g, b ) );
        if ( peak > 0.0f ) { const float s = 1.0f / peak; r *= s; g *= s; b *= s; }

        RgLightInfo base;
        memset( &base, 0, sizeof( base ) );
        base.sType = RG_STRUCTURE_TYPE_LIGHT_INFO;
        base.pNext = NULL;
        base.uniqueID = 0xA000000000000000ULL | ( c.uid & 0x0FFFFFFFFFFFFFFFULL );
        base.isExportable = 0;

        RgLightSphericalEXT sph;
        memset( &sph, 0, sizeof( sph ) );
        sph.sType = RG_STRUCTURE_TYPE_LIGHT_SPHERICAL_EXT;
        sph.pNext = NULL;
        sph.color = RTGL_PackColorF( r, g, b, 1.0f );
        // EncodeAsSphereLight divides intensity by (PI * radius^2). A disk of
        // radiance L has flux L * PI * area_disk = L * PI^2 * radius^2, so pass
        // intensity = L * PI^2 * radius^2 to reproduce radiance L at the disk.
        sph.intensity = radiance * scale * peak * idMath::PI * idMath::PI * radius * radius;
        sph.position = RTGL_V3( center.x + normal.x * 1.0f,
                                center.y + normal.y * 1.0f,
                                center.z + normal.z * 1.0f );
        sph.radius = radius;

        // OBB aligned with the panel: S/T in [0,1] across width/height,
        // F in [0,1] over obbDepth in front of the panel. Matches
        // Light.h:evalLightBoundsAndCookie (projQ = 1, 10% border fade).
        RgLightBoundsAndCookieEXT bc;
        memset( &bc, 0, sizeof( bc ) );
        bc.sType = RG_STRUCTURE_TYPE_LIGHT_BOUNDS_AND_COOKIE_EXT;
        bc.pNext = NULL;
        bc.flags = 1u;
        idVec3 origin = center - u * ( 0.5f * width ) - v * ( 0.5f * height ) - normal;
        bc.lightProject[0][0] = u.x / width;  bc.lightProject[0][1] = u.y / width;  bc.lightProject[0][2] = u.z / width;  bc.lightProject[0][3] = -( origin * u ) / width;
        bc.lightProject[1][0] = v.x / height; bc.lightProject[1][1] = v.y / height; bc.lightProject[1][2] = v.z / height; bc.lightProject[1][3] = -( origin * v ) / height;
        bc.lightProject[2][0] = 0.0f; bc.lightProject[2][1] = 0.0f; bc.lightProject[2][2] = 0.0f; bc.lightProject[2][3] = 1.0f;
        bc.lightProject[3][0] = normal.x / obbDepth; bc.lightProject[3][1] = normal.y / obbDepth; bc.lightProject[3][2] = normal.z / obbDepth; bc.lightProject[3][3] = -( origin * normal ) / obbDepth;
        sph.pNext = &bc;
        base.pNext = &sph;

        if ( rg.rgUploadLight( &base ) == RG_RESULT_SUCCESS ) {
            uploaded++;
            g_rtglStats.lightsUploaded++;
            g_rtglStats.sphereLights++;
        }
    }
}

void RTGL_SubmitWorldGuis( const void *cmdHead ) {
    if ( !rt_ui_enable.GetBool() || !rt_ui_worldGuis.GetBool() ) { return; }
    if ( !RTGL_FrameActive() ) { return; }
    if ( !rg.rgUploadMeshPrimitive ) { return; }
    const emptyCommand_t *cmd = (const emptyCommand_t *)cmdHead;
    if ( !cmd ) { return; }

    s_guiEmitPanels.Clear();
    const bool guiEmit = rt_ui_guiEmit_enable.GetBool();
    const bool viewIndependent = rt_ui_guiEmit_viewIndependent.GetBool();
    if ( guiEmit && viewIndependent ) { RTGL_GuiEmitMapCheck(); }

    const int   mode  = rt_ui_worldGuisMode.GetInteger();  // 0=swapchain, 1=world
    const bool  flipY = rt_ui_worldGuisFlipY.GetBool();
    const float bias  = rt_ui_worldGuisDepthBias.GetFloat();

    for ( const emptyCommand_t *c = cmd; c; c = (const emptyCommand_t *)c->next ) {
        if ( c->commandId != RC_DRAW_VIEW ) { continue; }
        const drawSurfsCommand_t *dv = (const drawSurfsCommand_t *)c;
        const viewDef_t *v = dv->viewDef;
        if ( !v ) { continue; }
        if ( !v->viewEntitys ) { continue; }          // 3D views only
        if ( v->isSubview || v->isMirror || v->isXraySubview ) { continue; }

        for ( int i = 0; i < v->numDrawSurfs; i++ ) {
            const drawSurf_t *surf = v->drawSurfs[i];
            if ( !surf || !surf->geo || !surf->material ) { continue; }
            // 2026-12-05 (mirror grime fix): this pass is for in-world SS_GUI
            // panels ONLY. The old `sort >= 0` test admitted EVERY negative-sort
            // surface, including SS_SUBVIEW (-3) mirror quads. Result: the
            // mirror's own `blend gl_dst_color,gl_zero  map mirror.tga` multiply
            // stage was rasterized a SECOND time (WORLD, depth bias 0.002) on
            // top of the BLAS ray-traced MIRROR reflection -> coplanar z-fight
            // (sharp diagonal) and the raw grime TGA painting over the clean
            // reflection, which also made rt_mirror_grime inert (its F0 lives on
            // the occluded BLAS surface). Verified A/B: `set rt_ui_worldGuis 0`
            // removes the grime entirely. Keep the explicit mirror guard as a
            // second line of defence so no SS_SUBVIEW material can leak in.
            const float sort = surf->material->GetSort();
            if ( sort != (float)SS_GUI || RTGL_IsMirrorSurface( surf->material ) ) {
                continue;
            }
            if ( !surf->space ) { continue; }
            const srfTriangles_t *tri = surf->geo;
            if ( tri->numVerts <= 0 || tri->numIndexes <= 0 ||
                 !tri->verts || !tri->indexes ) { continue; }

            g_rtglStats.worldGuiSurfs++;

            RgResult r = ( mode == 0 )
                ? RTGL_SubmitWorldGui_Swapchain( surf, tri, v, flipY )
                : RTGL_SubmitWorldGui_World( surf, tri, v, bias );

            if ( r == RG_RESULT_SUCCESS || r == RG_RESULT_SUCCESS_FOUND_MESH ) {
                g_rtglStats.worldGuiPrims++;
                g_rtglStats.worldGuiVerts += tri->numVerts;
                // Option 1 (flat-colour BLAS emit proxy): accumulate the GUI
                // stage colour of this panel; one proxy quad is flushed below.
                if ( guiEmit ) {
                    RTGL_GuiEmitAccumulate( surf, i, v->renderView.vieworg );
                }
            }
        }
    }
    if ( guiEmit ) {
        if ( viewIndependent ) {
            // Phase 1: refresh the union from this frame's visible panels
            // (capture only). Phase 2: upload the whole union every frame, so
            // proxy membership no longer follows the frustum.
            RTGL_GuiEmitCacheRefresh();
            RTGL_GuiEmitCachedFlush();
            RTGL_GuiEmitNeeFlush();
        } else {
            RTGL_GuiEmitFlush();   // legacy: visible panels only (A/B baseline)
        }
    }
}

#endif // D3_RTGL
