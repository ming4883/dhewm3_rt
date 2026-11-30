// RsHeatHaze.frag
// App-side (dhewm3) screen-space refraction / heat-haze. Samples the copied
// color target with a procedural wave-perturbed UV and blends it over the
// current frame using an edge-feathered mask. The color target is a separate
// copy of the composited frame (see rtgl_heathaze.cpp), so there is no
// read/write feedback loop.

#version 460

struct HeatHaze_PushConst
{
    vec4  rect;        // x, y, w, h in normalized [0,1] screen coords
    vec4  anim;        // time, ior, waveSpeed, waveStrength
    vec4  quad;        // phase, strength, maskFeather, aspect
    vec4  misc;        // eyeDist(linear), distortScale, depthBias(world), cameraNear
};

layout(push_constant) uniform HeatHaze_PushConst_Block
{
    HeatHaze_PushConst pc;
};

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D uCurrentRender;
// Opaque-scene DEPTH_NDC (R32F Vulkan window depth [0,1], near=0, sky=1)
// supplied by RTGL1's custom-pass callback. We invert it back to LINEAR eye
// distance (Doom units) before comparing with the quad's linear eyeDist, so
// the bias has a constant world-unit meaning at every distance. Sampled in
// GENERAL layout (see rtgl_heathaze.cpp).
layout(set = 0, binding = 1) uniform sampler2D uSceneDepth;

void main()
{
    // Local quad coords in [0,1]; center at 0.5.
    vec2 q = vUV;

    // Build an animated pseudo-normal from layered sine waves. This mimics the
    // tangent-space normal map used by Doom 3's heatHazeWithMask.vfp without
    // needing to bind the original texture here.
    float t       = pc.anim.x * pc.anim.z + pc.quad.x;
    float strength = pc.quad.y * pc.anim.w;
    float w1 = sin( ( q.y * 14.0 + t * 1.7 ) ) * 0.5 + 0.5;
    float w2 = sin( ( q.x * 21.0 - t * 2.3 ) + q.y * 9.0 ) * 0.5 + 0.5;
    vec2  perturb = ( vec2( w1, w2 ) - 0.5 ) * 2.0;

    // Base refraction displacement scaled by (ior - 1); hot-air wobble is
    // subtle (ior ~ 1.06), glass-like distortion larger. pc.misc.y is a global
    // amplitude scale (rt_raster_distortScale, default 0.25) that shrinks the
    // whole displacement to 1/4 of the original strength, preserving the
    // original (0.5 + 0.5*strength) non-linear behaviour unchanged.
    float refr = max( pc.anim.y - 1.0, 0.0 );
    vec2  disp = perturb * ( 0.004 + refr * 0.02 ) * ( 0.5 + 0.5 * strength ) * pc.misc.y;

    // Undisturbed screen UV (before the wave displacement). Occlusion must use
    // this, not the displaced UV, otherwise hidden quads could leak distortion.
    vec2 baseUV = pc.rect.xy + q * pc.rect.zw;
    vec2 screenUV = baseUV + disp;
    vec3 refracted = texture( uCurrentRender, clamp( screenUV, 0.0, 1.0 ) ).rgb;

    // Occlusion against the opaque scene, in LINEAR eye-distance space.
    // RTGL1 stores a Vulkan finite-far window depth
    //   sd = f*(d-n)/((f-n)*d)   with n = cameraNear (pc.misc.w), f = 10000.
    // Invert it to the same linear Doom units the quad's eyeDist uses:
    //   d = n / ( 1 - sd*(f-n)/f ).
    // Doom 3's GL infinite-far projection and RTGL1's Vulkan projection differ
    // in window space but agree on linear eye distance, so this compare is
    // projection-independent; the bias (pc.misc.z) is a constant WORLD-unit
    // tolerance instead of a reciprocal-depth one whose meaning grew with d.
    // pc.misc.x < 0 (rt_raster_hazeOcclusion 0) disables occlusion entirely.
    if ( pc.misc.x >= 0.0 ) {
        float sceneDepth = texture( uSceneDepth, clamp( baseUV, 0.0, 1.0 ) ).r;
        float n = pc.misc.w;                      // RTGL_RT_CAMERA_NEAR (3.0)
        const float f = 10000.0;                 // RTGL_RT_CAMERA_FAR
        float denom = 1.0 - sceneDepth * ( f - n ) / f;
        float sceneEye = ( denom > 1e-5 ) ? ( n / denom ) : 1e9;
        if ( sceneEye < pc.misc.x - pc.misc.z ) {
            outColor = vec4( refracted, 0.0 );  // alpha 0 -> blend keeps dst
            return;
        }
    }

    // Edge feather mask so the quad blends smoothly into the world. Bright
    // interior = active distortion, dark corners/edges = no distortion.
    vec2 d = min( q, 1.0 - q );
    float edge = clamp( min( d.x, d.y ) / max( pc.quad.z, 1e-3 ), 0.0, 1.0 );
    edge = smoothstep( 0.0, 1.0, edge );
    float mask = edge * ( 0.6 + 0.4 * w1 );

    // Blend the refracted sample over the (already drawn) frame. Since the
    // render pass uses LOAD_OP_LOAD on the same attachment and this pipeline is
    // alpha-blended, dst is preserved where mask is low.
    outColor = vec4( refracted, mask );
}
