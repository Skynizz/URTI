// URTI composite inside the game's frame, just before its temporal upscaler (urti.ini inject=1, urti_inject.inl).
//
// Drawn over the game's colour at render resolution, in its linear light (before exposure-independent tonemapping and before the user
// interface). URTI's last computation (shadow and occlusion mask, reflections, light bounce: the previous game frame, render
// resolution) is brought onto this frame by the motion vectors the game gives its upscaler; reflections take their colour
// from the previous frame's colour at the reflected point (copied here, before the upscaler: no user interface in it, the same light
// as the scene's). The upscaler then accumulates the result over time with the rest of the image.
//
// Occlusion from the depth (flag 64): Unreal Engine 5 draws its scenery with Nanite, which never goes through the draws URTI replays: its rays
// saw the characters only. This frame's depth (copied here) sees everything on screen: around each pixel, eight directions of six steps
// within about a metre of the world, the horizon each one meets; the directions turn every frame and the upscaler averages them.

ByteAddressBuffer cur : register(t0);    // this frame's colour, copied before this pass (rows of curPitch bytes)
ByteAddressBuffer prev : register(t1);   // the previous frame's colour (same layout)
ByteAddressBuffer motion : register(t2); // the game's motion vectors for its upscaler, R16G16 float (rows of mvPitch bytes)
ByteAddressBuffer mask : register(t3);   // URTI: 1 lit, 0 shadowed or occluded (float, rows of maskPitch bytes)
ByteAddressBuffer refl : register(t4);   // URTI: float4 per pixel: u, v, weight, smoothness (u < -0.5: colour of the surface cache; u = -0.25: none)
ByteAddressBuffer bounce : register(t5); // URTI: light bounce, planes R, G, B (float, rows of maskPitch bytes)
ByteAddressBuffer albedo : register(t6); // the surfaces' own colour, RGBA8 sRGB (rows of albedoPitch bytes)
// motion vector check: on one pixel in 61, the previous colour brought by each convention of the vectors against this frame's colour
// (sums of the luminance gap x 1000: 0 none, 1 pixels, 2 pixels reversed, 3 half-screen units with y down, 4 the same reversed; 5: pixels counted)
ByteAddressBuffer depthBuf : register(t7); // this frame's depth (32-bit float, rows of depthPitch bytes; reverse Z: near / distance)
RWByteAddressBuffer mvCheck : register(u1);

cbuffer Constants : register(b0)
{
    uint width;       // colour size
    uint height;
    uint curPitch;
    uint colourFormat; // 0 R11G11B10 float, 1 R16G16B16A16 float
    uint mvPitch;
    uint mvWidth;
    uint mvHeight;
    uint maskWidth;   // URTI's computation size
    uint maskHeight;
    uint maskPitch;
    uint albedoPitch;
    uint flags;       // 1 previous colour valid, 2 reflections, 4 bounce, 8 surface cache colours, 16 debug: URTI's layers only,
                      // 32 URTI's computation present (mask, reflections, bounce), 64 occlusion from the depth
    float occlusion;  // share of the mask applied
    float reflStrength;
    float bounceStrength;
    float mvScaleX;   // motion vector -> previous position in pixels: previous = pixel + mv * scale
    float mvScaleY;
    float darkMax;    // the most light the mask may remove (0.5: half): less light in the shadow, never a black hole
    uint depthPitch;
    uint frameIndex;
    float nearM;      // depth law: distance (metres) = nearM / depth
    float p00;        // projection (Unreal's: x_ndc = p00 x / z + jx)
    float p11;
    float jx;
    float jy;
    float aoRadius;   // metres
    float aoStrength; // share of the occlusion from the depth
    float aoFadeStart; // metres: beyond, less and less (fog, haze: the light there is mostly the air's)
    float aoFadeEnd;
    float pad3;
};

// position seen from the camera (metres; x right, y up, z forward), 0 depth: sky
float3 ViewPos(int2 t)
{
    t = clamp(t, int2(0, 0), int2(width - 1, height - 1));
    const float d = asfloat(depthBuf.Load(t.y * depthPitch + t.x * 4));
    const float z = d > 1e-7 ? nearM / d : 1e6;
    const float2 ndc = float2((t.x + 0.5) / width * 2.0 - 1.0, 1.0 - (t.y + 0.5) / height * 2.0);
    return float3((ndc.x - jx) * z / p00, (ndc.y - jy) * z / p11, z);
}

// visibility of the sky dome over this point (1: open, 0: closed), from the depth alone
float DepthOcclusion(int2 p)
{
    const float3 P = ViewPos(p);
    if (P.z > aoFadeEnd)
        return 1.0;
    // normal from the nearest neighbours (the side with the smaller jump: no seam at silhouettes)
    const float3 l = ViewPos(p - int2(1, 0)), r = ViewPos(p + int2(1, 0)), u = ViewPos(p - int2(0, 1)), dn = ViewPos(p + int2(0, 1));
    const float3 dx = abs(r.z - P.z) < abs(P.z - l.z) ? r - P : P - l;
    const float3 dy = abs(dn.z - P.z) < abs(P.z - u.z) ? dn - P : P - u;
    float3 N = normalize(cross(dy, dx));
    if (dot(N, P) > 0)
        N = -N; // facing the camera
    // a metre of the world in pixels at this distance
    const float pxPerM = 0.5 * width * p00 / P.z;
    const float radiusPx = clamp(aoRadius * pxPerM, 3.0, 96.0);
    // interleaved gradient noise, turned every frame: the upscaler averages the directions over time
    const float noise = frac(52.9829189 * frac(dot(float2(p) + float(frameIndex % 64) * float2(5.588238, 5.588238), float2(0.06711056, 0.00583715))));
    float occ = 0, n = 0;
    [unroll] for (uint k = 0; k < 8; k++)
    {
        const float a = (k + noise) * (6.2831853 / 8.0);
        const float2 dir = float2(cos(a), sin(a));
        [unroll] for (uint s = 1; s <= 6; s++)
        {
            const float step = (s - 0.5 + 0.5 * frac(noise * 7.0 + s * 0.37)) / 6.0;
            const int2 q = p + int2(round(dir * step * radiusPx));
            const float3 v = ViewPos(q) - P;
            const float d2 = dot(v, v);
            if (d2 < aoRadius * aoRadius && d2 > 1e-6)
            {
                const float cosA = dot(N, v) * rsqrt(d2);
                occ += saturate(cosA - 0.15) * (1.0 - d2 / (aoRadius * aoRadius));
            }
            n += 1;
        }
    }
    const float ao = 1.0 - saturate(occ / n * 2.5);
    // fog and distance: the light of a far point is mostly the air's
    return lerp(ao, 1.0, saturate((P.z - aoFadeStart) / max(aoFadeEnd - aoFadeStart, 1e-3)));
}

float3 Unpack(ByteAddressBuffer b, int2 p)
{
    p = clamp(p, int2(0, 0), int2(width - 1, height - 1));
    if (colourFormat == 0)
    {
        const uint v = b.Load(p.y * curPitch + p.x * 4);
        return float3(f16tof32((v & 0x7FF) << 4), f16tof32(((v >> 11) & 0x7FF) << 4), f16tof32(((v >> 22) & 0x3FF) << 5));
    }
    const uint2 v = b.Load2(p.y * curPitch + p.x * 8);
    return float3(f16tof32(v.x), f16tof32(v.x >> 16), f16tof32(v.y));
}

float3 SampleColour(ByteAddressBuffer b, float2 px)
{
    const float2 m = px - 0.5;
    const int2 i = int2(floor(m));
    const float2 f = m - i;
    return lerp(lerp(Unpack(b, i), Unpack(b, i + int2(1, 0)), f.x), lerp(Unpack(b, i + int2(0, 1)), Unpack(b, i + int2(1, 1)), f.x), f.y);
}

float MaskAt(int2 t)
{
    t = clamp(t, int2(0, 0), int2(maskWidth - 1, maskHeight - 1));
    return asfloat(mask.Load(t.y * maskPitch + t.x * 4));
}

float3 SrgbToLinear(float3 c) { return select(c <= 0.04045, c / 12.92, pow((c + 0.055) / 1.055, 2.4)); }

void vs(uint id : SV_VertexID, out float4 position : SV_Position)
{
    const float2 uv = float2((id << 1) & 2, id & 2);
    position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float Luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

float4 ps(float4 position : SV_Position) : SV_Target
{
    const int2 p = int2(position.xy);
    float3 c = Unpack(cur, p);
    // where this pixel was in the previous frame (URTI's computation)
    const int2 mp = clamp(int2(float2(p) * float2(mvWidth, mvHeight) / float2(width, height)), int2(0, 0), int2(mvWidth - 1, mvHeight - 1));
    const uint mvv = motion.Load(mp.y * mvPitch + mp.x * 4);
    const float2 mv = float2(f16tof32(mvv), f16tof32(mvv >> 16));
    if ((flags & 1) && uint(p.x + p.y * 7) % 61 == 0)
    {
        const float2 scales[5] = { float2(0, 0), float2(1, 1), float2(-1, -1), float2(0.5 * width, -0.5 * height), float2(-0.5 * width, 0.5 * height) };
        const float l = Luma(c);
        // (relative gap, bright and dark areas alike; capped: a disocclusion counts as one)
        [unroll] for (uint k = 0; k < 5; k++)
        {
            const float2 at = float2(p) + 0.5 + mv * scales[k];
            const float g = all(at >= 0.0) && all(at < float2(width, height)) ? min(abs(Luma(SampleColour(prev, at)) - l) / (l + 0.02), 1.0) : 1.0;
            mvCheck.InterlockedAdd(k * 4, uint(g * 1000.0));
        }
        mvCheck.InterlockedAdd(20, 1);
    }
    const float3 game = c;
    float3 layers = 0;
    // occlusion from this frame's depth (everything on screen, Nanite's scenery included)
    float dark = 0;
    if (flags & 64)
    {
        const float ao = DepthOcclusion(p);
        dark = isfinite(ao) ? aoStrength * (1.0 - saturate(ao)) : 0.0;
    }
    // URTI's computation, brought from the previous frame
    const float2 q = (float2(p) + 0.5 + mv * float2(mvScaleX, mvScaleY)) * float2(maskWidth, maskHeight) / float2(width, height);
    const bool inside = (flags & 32) && all(q >= 0.0) && all(q < float2(maskWidth, maskHeight));
    const int2 t = clamp(int2(q), int2(0, 0), int2(maskWidth - 1, maskHeight - 1));
    float lit = 1.0;
    if (inside)
    {
        const float2 m = q - 0.5;
        const int2 b = int2(floor(m));
        const float2 f = m - b;
        lit = lerp(lerp(MaskAt(b), MaskAt(b + int2(1, 0)), f.x), lerp(MaskAt(b + int2(0, 1)), MaskAt(b + int2(1, 1)), f.x), f.y);
        lit = isfinite(lit) ? saturate(lit) : 1.0; // (a value that is not a number, given to the upscaler, spreads into black squares)
    }
    // shadow and occlusion: the light this point does not receive (both sources: the stronger counts)
    // (the same factor on the three channels: the scene's colours kept, only less light)
    dark = max(dark, occlusion * (1.0 - lit));
    c *= 1.0 - min(dark, darkMax);
    layers.r = 1.0 - dark;
    // light bounce: received according to the surface's own colour
    if (inside && (flags & 4))
    {
        const uint plane = maskPitch * maskHeight, a = t.y * maskPitch + t.x * 4;
        float3 g = float3(asfloat(bounce.Load(a)), asfloat(bounce.Load(plane + a)), asfloat(bounce.Load(2 * plane + a)));
        g = all(isfinite(g)) ? g : 0.0;
        const uint ra = albedo.Load(t.y * albedoPitch + t.x * 4);
        const float3 alb = SrgbToLinear(float3(ra & 255, (ra >> 8) & 255, (ra >> 16) & 255) / 255.0);
        c += alb * max(g, 0.0) * bounceStrength;
        layers.b = dot(g, 0.333);
    }
    // reflection: the reflected point's colour in the previous frame's image (its own light, no user interface)
    if (inside && (flags & 2))
    {
        const float4 rf = asfloat(refl.Load4((t.y * maskWidth + t.x) * 16));
        if (rf.z > 0 && rf.x != -0.25)
        {
            float3 reflected = 0;
            bool have = false;
            if (rf.x < -0.5)
                reflected = float3(-rf.x - 1.0, rf.y, rf.w), have = (flags & 8) != 0;
            else if (flags & 1)
                reflected = SampleColour(prev, rf.xy * float2(width, height)), have = true;
            if (have && all(isfinite(reflected)) && isfinite(rf.z))
                c = lerp(c, max(reflected, 0.0), saturate(rf.z * reflStrength));
            layers.g = rf.z;
        }
    }
    if (flags & 16)
        return float4(layers, 1);
    return float4(all(isfinite(c)) ? max(c, 0.0) : game, 1);
}
