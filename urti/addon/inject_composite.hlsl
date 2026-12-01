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
ByteAddressBuffer material : register(t8); // this frame's GBufferB (bytes: roughness, specular, metallic, shading model), copied after the G-buffer
ByteAddressBuffer gnormal : register(t9);  // this frame's GBufferA (world normals, R10G10B10A2: n * 0.5 + 0.5)
ByteAddressBuffer worldGrid : register(t10); // the world map (world_update.hlsl): 3 x 128^3 cells around the camera
RWByteAddressBuffer mvCheck : register(u1);
// URTI's own history (flag 8192: the previous one is valid): per pixel uint4 (occlusion, view distance, reflected light x weight in half
// floats, weight). Each frame alone is noisy on purpose (directions turned every frame); the upscaler averages that only while the
// camera stays still: in motion it drops its history and the noise showed (the occlusion jumped, the reflections trembled). Brought by the
// game's motion vectors, refused where the distance no longer matches (a newly uncovered point)
ByteAddressBuffer histPrev : register(t11);
RWByteAddressBuffer histOut : register(u2);
// environment probe (flag 16384): a panorama of what lies far from the camera, and of the sky, by world direction (256 x 128, uint2 per
// cell: red green, blue and filled in half floats). Filled a little every frame from the game's colour of far pixels, so it also holds
// what is behind the camera once it has been seen. Reflections the screen misses (a window seen from the front reflects what is behind
// the camera, a puddle the sky above the screen) take their colour there: the reflection probe engines place by hand, made as one plays
RWByteAddressBuffer envMap : register(u3);
// this frame's GBufferC (Unreal: base colour, sRGB, 8 bits a channel; flag 131072: blue first in memory), copied after the G-buffer
// (flag 65536: valid): the light bounce (flag 65536, giStrength) and the occlusion's bounces between bright surfaces (aoBounce)
ByteAddressBuffer gbAlbedo : register(t12);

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
                      // 32 URTI's computation present (mask, reflections, bounce), 64 occlusion from the depth, 128 reflections traced in the depth;
                      // views (inject_flags): 256 Unreal's material (red roughness, green metallic, blue shading model / 15), 512 normals in camera
                      // space, 1024 reflections found (green: how sure, red: smooth enough); 2048 world map: reflections the screen misses
                      // traced in it; view 4096: the world map seen from the camera; 8192 URTI's previous history valid; 16384 environment probe;
                      // view 32768: the probe from the camera; 65536 surfaces' own colour valid, 131072 in blue-green-red order; view 262144: the
                      // light bounce alone; view 524288: the surfaces' own colour; 1048576 no motion vectors from the game: the camera's own
                      // motion computed from the depth and the previous frame's camera (moving characters excepted); 2097152 the game's motion
                      // vectors copied (measured against the camera's own motion either way); 4194304 normals from the depth (the G-buffer's
                      // did not match it: another layout)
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
    uint matPitch;
    uint gnPitch;
    // the camera's axes in the world (Unreal's View uniform buffer): world normals -> camera space. Single numbers: an array in a
    // constant buffer puts each element on its own 16 bytes, the add-on writes them packed (the axes were read shifted)
    float camRightX, camRightY, camRightZ;
    float camUpX, camUpY, camUpZ;
    float camFwdX, camFwdY, camFwdZ;
    float roughMax;    // reflections only on surfaces smoother than this
    float ssrStrength;
    float wet;         // 0 dry, 1 soaked: surfaces facing up made smoother (rain), the world's up axis in camera space below
    float worldUpX;
    float worldUpY;
    float worldUpZ;
    float camX;        // the camera's place in the world (metres), for the world map
    float camY;
    float camZ;
    float envMinDist;  // metres: pixels further than this fill the environment probe
    float envStrength; // reflections taken from the probe (0: none)
    uint albPitch;     // gbAlbedo's rows (bytes)
    float giStrength;  // light bounce (0: none)
    float giRadius;    // metres a bounce ray goes (more far away)
    float aoBounce;    // 0 to 1: the occlusion lets bright surfaces keep the light they bounce among themselves (coloured, not grey)
    float giMeanR;     // the frame's mean bounce (a few frames' average): the bounce is added around it, the image's mean light unchanged
    float giMeanG;
    float giMeanB;
    // the previous frame's camera (the same form as this one's, without its jitter): motion computed when the game gives none
    float prevRightX, prevRightY, prevRightZ;
    float prevUpX, prevUpY, prevUpZ;
    float prevFwdX, prevFwdY, prevFwdZ;
    float prevCamX, prevCamY, prevCamZ;
    float prevP00, prevP11;
};

static const uint kEnvW = 256, kEnvH = 128;

uint EnvAddr(int2 c) { return (uint(c.y) * kEnvW + uint(c.x)) * 8; }

float2 EnvCoord(float3 d) // world direction (z up) -> probe cell coordinates
{
    return float2((atan2(d.y, d.x) / 6.2831853 + 0.5) * kEnvW, acos(clamp(d.z, -1.0, 1.0)) / 3.14159265 * kEnvH);
}

// the probe in a world direction, between its four nearest cells (w = 0: never seen)
float4 EnvSample(float3 d)
{
    const float2 m = EnvCoord(d) - 0.5;
    const int2 i = int2(floor(m));
    const float2 f = m - i;
    float4 s = 0;
    [unroll] for (uint k = 0; k < 4; k++)
    {
        const int2 o = int2(k & 1, k >> 1);
        const int2 c = int2((i.x + o.x + int(kEnvW)) % int(kEnvW), clamp(i.y + o.y, 0, int(kEnvH) - 1));
        const uint2 v = envMap.Load2(EnvAddr(c));
        // (filled: exactly the half float 1 the writes put there; a colour no write can give is refused too)
        const float3 col = float3(f16tof32(v.x), f16tof32(v.x >> 16), f16tof32(v.y));
        const float filled = (v.y >> 16) == 0x3C00u && all(col >= 0.0) && all(col <= 30000.0) ? 1.0 : 0.0;
        const float bw = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y) * filled;
        if (all(isfinite(col)))
            s += float4(col * bw, bw);
    }
    return s.w > 0.25 ? float4(s.rgb / s.w, 1) : 0;
}

static const uint kSide = 128;
static const float kCell[3] = { 0.25, 1.0, 4.0 };

void WorldCell(float3 w, uint level, out uint slot, out uint tag)
{
    const int3 c = int3(floor(w / kCell[level]));
    const uint3 m = uint3(c & int(kSide - 1));
    slot = level * kSide * kSide * kSide + m.x + m.y * kSide + m.z * kSide * kSide;
    const int3 b = c >> 7;
    tag = ((uint(b.x) * 73856093u) ^ (uint(b.y) * 19349663u) ^ (uint(b.z) * 83492791u) ^ (level * 2654435761u)) >> 8;
}

float3 WorldLight(uint v) { return exp2(float3(v & 1023, (v >> 10) & 1023, (v >> 20) & 1023) / 1023.0 * 18.0 - 12.0); }

// a ray in the world map: fine cells near, coarser further (steps of three quarters of a cell); w = 0: nothing met
float4 TraceWorld(float3 o, float3 d, float tStart)
{
    const float3 cam = float3(camX, camY, camZ);
    float t = tStart;
    [loop] for (uint i = 0; i < 112; i++)
    {
        const uint level = t < 6.0 ? 0 : t < 30.0 ? 1 : 2;
        const float3 q = o + d * t;
        if (any(abs(q - cam) >= kCell[level] * kSide * 0.5))
        {
            if (level == 2)
                break;
            t += kCell[level] * 0.75;
            continue;
        }
        uint slot, tag;
        WorldCell(q, level, slot, tag);
        const uint2 c = worldGrid.Load2(slot * 8);
        if ((c.x >> 8) == tag && (c.x & 255) >= 128)
        {
            // (the cell and its filled neighbours: a smoother colour than one block)
            float3 sum = WorldLight(c.y);
            float n = 1;
            const float3 offs[6] = { float3(1, 0, 0), float3(-1, 0, 0), float3(0, 1, 0), float3(0, -1, 0), float3(0, 0, 1), float3(0, 0, -1) };
            [unroll] for (uint j = 0; j < 6; j++)
            {
                uint s2, t2;
                WorldCell(q + offs[j] * kCell[level], level, s2, t2);
                const uint2 c2 = worldGrid.Load2(s2 * 8);
                if ((c2.x >> 8) == t2 && (c2.x & 255) >= 128)
                    sum += WorldLight(c2.y), n += 1;
            }
            return float4(sum / n, 1);
        }
        t += kCell[level] * 0.75;
        if (t > 150.0)
            break;
    }
    return 0;
}

float3 ToWorld(float3 v) // camera-space direction -> world
{
    return float3(camRightX, camRightY, camRightZ) * v.x + float3(camUpX, camUpY, camUpZ) * v.y + float3(camFwdX, camFwdY, camFwdZ) * v.z;
}

float3 ViewPos(int2 t);

float3 GbufferNormal(int2 t);

// the normal from the depth (the flatter side at silhouettes), facing the camera
float3 DepthNormal(int2 t)
{
    const float3 P = ViewPos(t), l = ViewPos(t - int2(1, 0)), r = ViewPos(t + int2(1, 0)), u = ViewPos(t - int2(0, 1)), d = ViewPos(t + int2(0, 1));
    const float3 dx = abs(r.z - P.z) < abs(P.z - l.z) ? r - P : P - l;
    const float3 dy = abs(d.z - P.z) < abs(P.z - u.z) ? d - P : P - u;
    float3 n = cross(dy, dx);
    n = dot(n, n) > 1e-12 ? normalize(n) : float3(0, 0, -1);
    return dot(n, P) > 0 ? -n : n;
}

// this pixel's normal in camera space: the G-buffer's, or the depth's when the game's G-buffer is laid out another way
float3 ViewNormal(int2 t)
{
    return (flags & 4194304) ? DepthNormal(t) : GbufferNormal(t);
}

// Unreal's world normal of this pixel, in camera space (x right, y up, z forward)
float3 GbufferNormal(int2 t)
{
    const uint v = gnormal.Load(t.y * gnPitch + t.x * 4);
    const float3 n = normalize(float3(v & 1023, (v >> 10) & 1023, (v >> 20) & 1023) / 1023.0 * 2.0 - 1.0);
    return float3(dot(n, float3(camRightX, camRightY, camRightZ)), dot(n, float3(camUpX, camUpY, camUpZ)), dot(n, float3(camFwdX, camFwdY, camFwdZ)));
}

float2 ScreenOf(float3 v) // pixel position of a camera-space point
{
    const float2 ndc = float2(p00 * v.x / v.z + jx, p11 * v.y / v.z + jy);
    return float2((ndc.x * 0.5 + 0.5) * width, (0.5 - ndc.y * 0.5) * height);
}

// reflection traced in this frame's depth: the reflected direction drawn in the roughness lobe (GGX, turned every frame: the upscaler
// averages the lobe), marched toward the far end, the first point behind the depth surface. Weight 0: nothing found (off screen, hidden)
float4 TraceReflection(int2 p, float3 P, float3 N, float rough, float noise, out float3 R)
{
    const float3 V = normalize(P);
    // half vector drawn around the normal (GGX, alpha = roughness squared)
    // (half the lobe's width: the upscaler and URTI's history average fewer directions, armour and metal reflections were noisy)
    const float a = rough * rough * 0.5;
    const float u1 = frac(noise * 1.618034), u2 = frac(noise * 2.718282 + 0.31);
    const float cosT = sqrt((1.0 - u1) / (1.0 + (a * a - 1.0) * u1)), sinT = sqrt(1.0 - cosT * cosT), ph = 6.2831853 * u2;
    const float3 up = abs(N.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
    const float3 tx = normalize(cross(up, N)), ty = cross(N, tx);
    const float3 H = normalize(tx * (sinT * cos(ph)) + ty * (sinT * sin(ph)) + N * cosT);
    R = reflect(V, H);
    if (dot(R, N) <= 0.0)
        R = reflect(V, N);
    // (toward the camera: the screen does not hold what is behind it)
    if (R.z < -0.3)
        return 0;
    const float maxDist = min(60.0, P.z * 4.0 + 5.0);
    float3 prevRay = P + N * (0.02 + 0.002 * P.z);
    float tPrev = 0;
    [loop] for (uint k = 1; k <= 28; k++)
    {
        const float t = maxDist * pow(k / 28.0, 2.0) + 0.05 * k * (0.5 + noise);
        const float3 ray = P + N * (0.02 + 0.002 * P.z) + R * t;
        if (ray.z <= 0.05)
            return 0;
        const float2 s = ScreenOf(ray);
        if (any(s < 0.0) || any(s >= float2(width, height)))
            return 0;
        const float sceneZ = ViewPos(int2(s)).z;
        const float thick = 0.15 + 0.03 * ray.z + (t - tPrev) * 0.6;
        if (ray.z > sceneZ + 0.01 && ray.z - sceneZ < thick)
        {
            // refined between the last two points
            float lo = tPrev, hi = t;
            [unroll] for (uint r = 0; r < 4; r++)
            {
                const float mid = 0.5 * (lo + hi);
                const float3 m = P + N * (0.02 + 0.002 * P.z) + R * mid;
                if (m.z > ViewPos(int2(ScreenOf(m))).z + 0.01)
                    hi = mid;
                else
                    lo = mid;
            }
            const float2 hs = ScreenOf(P + N * (0.02 + 0.002 * P.z) + R * hi);
            // fading at the screen's edges, and for rays that go back toward the camera
            const float2 e = min(hs, float2(width, height) - hs) / (0.08 * float2(width, height));
            const float conf = saturate(min(e.x, e.y)) * saturate(1.0 + R.z * 3.0);
            return float4(hs, 0, conf);
        }
        prevRay = ray, tPrev = t;
    }
    return 0;
}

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

// light averaged over rays and frames in a compressed form (x / (1 + luminance)), expanded after: one ray meeting the sun or a lamp
// counts for little instead of making a bright dot that flies from frame to frame (the upscaler takes it for a particle, and the game's
// exposure jumped with it)
float3 Compress(float3 x) { return x / (1.0 + dot(x, float3(0.2126, 0.7152, 0.0722))); }
float3 Expand(float3 x) { return x / max(1.0 - dot(x, float3(0.2126, 0.7152, 0.0722)), 0.05); }

float3 AlbedoAt(int2 p) // the surface's own colour (linear)
{
    const uint v = gbAlbedo.Load(p.y * albPitch + p.x * 4);
    float3 s = float3(v & 255, (v >> 8) & 255, (v >> 16) & 255) / 255.0;
    if (flags & 131072)
        s = s.bgr;
    return SrgbToLinear(s);
}

// light bounce gathered in this frame's depth (the one-bounce global illumination engines trace on screen): two directions of the cosine
// lobe around the normal, turned every frame, marched up to giRadius metres; a surface met gives its light (this frame's colour, its own
// light and the game's), as much as it faces the point. Mean over the directions; a direction meeting nothing gives nothing (the sky
// and the far are already in the game's own ambient light)
float3 GatherBounce(float3 P, float3 N, float noise, out uint hits)
{
    hits = 0;
    const float3 up = abs(N.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
    const float3 tx = normalize(cross(up, N)), ty = cross(N, tx);
    const float3 o = P + N * (0.03 + 0.002 * P.z);
    const float radius = giRadius * (1.0 + P.z * 0.02);
    float3 sum = 0;
    [loop] for (uint k = 0; k < 2; k++)
    {
        const float u1 = frac(noise * 1.618034 + k * 0.5), u2 = frac(noise * 2.718282 + k * 0.381966 + 0.13);
        const float r = sqrt(u1), ph = 6.2831853 * u2;
        const float3 d = normalize(tx * (r * cos(ph)) + ty * (r * sin(ph)) + N * sqrt(max(1.0 - u1, 0.0)));
        float tPrev = 0;
        [loop] for (uint s = 1; s <= 10; s++)
        {
            const float t = radius * pow((s - 0.5 + 0.5 * noise) / 10.0, 1.6);
            const float3 q = o + d * t;
            if (q.z <= 0.05)
                break;
            const float2 sc = ScreenOf(q);
            if (any(sc < 0.0) || any(sc >= float2(width, height)))
                break;
            const float sceneZ = ViewPos(int2(sc)).z;
            if (q.z > sceneZ + 0.02 && q.z - sceneZ < 0.2 + 0.03 * q.z + (t - tPrev))
            {
                const float facing = saturate(dot(ViewNormal(int2(sc)), -d) * 2.0 + 0.1);
                const float3 L = Unpack(cur, int2(sc));
                if (all(isfinite(L)))
                    sum += Compress(min(max(L, 0.0), 1000.0)) * facing, hits++;
                break;
            }
            tPrev = t;
        }
    }
    return sum * 0.5;
}

// where this pixel's point was on the previous frame's screen, minus where it is (pixels): the camera's motion alone
float2 CameraMotion(int2 p)
{
    const float3 P = ViewPos(p);
    const float3 w = ToWorld(P) + float3(camX - prevCamX, camY - prevCamY, camZ - prevCamZ);
    const float3 v = float3(dot(w, float3(prevRightX, prevRightY, prevRightZ)), dot(w, float3(prevUpX, prevUpY, prevUpZ)), dot(w, float3(prevFwdX, prevFwdY, prevFwdZ)));
    if (v.z <= 0.01 || prevP00 <= 0)
        return 0;
    const float2 ndc = float2(prevP00 * v.x / v.z, prevP11 * v.y / v.z);
    const float2 here = float2(((p.x + 0.5) / width * 2.0 - 1.0 - jx), (1.0 - (p.y + 0.5) / height * 2.0 - jy));
    return (ndc - here) * float2(0.5 * width, -0.5 * height);
}

// this point's distance along the previous frame's camera axis (the camera's motion only: what a still surface had there), or its own
float PrevViewZ(float3 P)
{
    const float3 w = ToWorld(P) + float3(camX - prevCamX, camY - prevCamY, camZ - prevCamZ);
    const float z = dot(w, float3(prevFwdX, prevFwdY, prevFwdZ));
    return prevP00 > 0 && z > 0.01 ? z : P.z;
}

// one pixel of URTI's history, kept when it was this same surface (its distance then, against what this point had: the camera's motion
// counted, or unchanged for what moves with the camera)
struct HistTap
{
    float dark, w, len;
    float3 cw, gi;
};
bool HistLoad(int2 q, float zNow, float zPrev, out HistTap t)
{
    t = (HistTap)0;
    if (any(q < 0) || any(q >= int2(width, height)))
        return false;
    const uint4 h = histPrev.Load4((q.y * width + q.x) * 32);
    const uint2 h2 = histPrev.Load2((q.y * width + q.x) * 32 + 16);
    const float hz = asfloat(h.y);
    const float tolPrev = 0.03 * zPrev + 0.05, tolNow = 0.05 * zNow + 0.1;
    if (!isfinite(hz) || (abs(hz - zPrev) > tolPrev && abs(hz - zNow) > tolNow))
        return false;
    t.dark = asfloat(h.x);
    t.cw = float3(f16tof32(h.z), f16tof32(h.z >> 16), f16tof32(h.w));
    t.w = f16tof32(h.w >> 16);
    t.gi = float3(f16tof32(h2.x), f16tof32(h2.x >> 16), f16tof32(h2.y));
    t.len = f16tof32(h2.y >> 16);
    if (!isfinite(t.dark) || !all(isfinite(t.cw)) || !isfinite(t.w) || !isfinite(t.len))
        return false;
    if (!all(isfinite(t.gi)))
        t.gi = 0;
    return true;
}

void vs(uint id : SV_VertexID, out float4 position : SV_Position)
{
    const float2 uv = float2((id << 1) & 2, id & 2);
    position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float Luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

float Hash2(int2 q)
{
    uint h = uint(q.x) * 73856093u ^ uint(q.y) * 19349663u;
    h ^= h >> 13, h *= 0x5bd1e995u, h ^= h >> 15;
    return float(h & 0xFFFF) / 65535.0;
}

float ValueNoise(float2 x) // smooth noise, one value per unit cell
{
    const int2 i = int2(floor(x));
    float2 f = frac(x);
    f = f * f * (3.0 - 2.0 * f);
    return lerp(lerp(Hash2(i), Hash2(i + int2(1, 0)), f.x), lerp(Hash2(i + int2(0, 1)), Hash2(i + int2(1, 1)), f.x), f.y);
}

float4 ps(float4 position : SV_Position) : SV_Target
{
    const int2 p = int2(position.xy);
    float3 c = Unpack(cur, p);
    // where this pixel was in the previous frame (URTI's computation)
    const int2 mp = clamp(int2(float2(p) * float2(mvWidth, mvHeight) / float2(width, height)), int2(0, 0), int2(mvWidth - 1, mvHeight - 1));
    const uint mvv = motion.Load(mp.y * mvPitch + mp.x * 4);
    const bool ownMotion = (flags & 1048576) != 0;
    const float2 gmv = (flags & 2097152) ? float2(f16tof32(mvv), f16tof32(mvv >> 16)) : 0;
    const float2 mv = ownMotion ? CameraMotion(p) : gmv;
    const float2 mvs = ownMotion ? float2(1, 1) : float2(mvScaleX, mvScaleY);
    // (both measured on the same pixels: the game's vectors in each convention, and the camera's own motion at byte 84)
    if ((flags & 1) && uint(p.x + p.y * 7) % 61 == 0)
    {
        {
            const float2 at = float2(p) + 0.5 + CameraMotion(p);
            const float g = all(at >= 0.0) && all(at < float2(width, height)) ? min(abs(Luma(SampleColour(prev, at)) - Luma(c)) / (Luma(c) + 0.02), 1.0) : 1.0;
            mvCheck.InterlockedAdd(84, uint(g * 1000.0));
        }
        const float2 scales[5] = { float2(0, 0), float2(1, 1), float2(-1, -1), float2(0.5 * width, -0.5 * height), float2(-0.5 * width, 0.5 * height) };
        const float l = Luma(c);
        // (relative gap, bright and dark areas alike; capped: a disocclusion counts as one)
        [unroll] for (uint k = 0; k < 5; k++)
        {
            const float2 at = float2(p) + 0.5 + gmv * scales[k];
            const float g = all(at >= 0.0) && all(at < float2(width, height)) ? min(abs(Luma(SampleColour(prev, at)) - l) / (l + 0.02), 1.0) : 1.0;
            mvCheck.InterlockedAdd(k * 4, uint(g * 1000.0));
        }
        mvCheck.InterlockedAdd(20, 1);
    }
    const float3 game = c;
    float3 layers = 0;
    // environment probe: one pixel in 16 each frame (turning), the far ones and the sky, blended slowly into the panorama
    if (flags & 16384)
    {
        const uint ph = frameIndex & 15;
        if ((uint(p.x) & 3) == (ph & 3) && (uint(p.y) & 3) == (ph >> 2))
        {
            const float3 Pe = ViewPos(p);
            const float3 de = normalize(ToWorld(Pe));
            // (the sky, depth 0, only above the horizon: a pixel without depth below it is not sky)
            const bool sky = Pe.z > 1e5;
            if (Pe.z > envMinDist && (!sky || de.z > -0.02) && all(isfinite(game)) && all(isfinite(de)))
            {
                const uint a = EnvAddr(clamp(int2(EnvCoord(de)), int2(0, 0), int2(kEnvW - 1, kEnvH - 1)));
                const uint2 o = envMap.Load2(a);
                const float3 oc = float3(f16tof32(o.x), f16tof32(o.x >> 16), f16tof32(o.y));
                const float3 nc = min(max(game, 0.0), 30000.0);
                const float3 m = f16tof32(o.y >> 16) > 0.5 && all(isfinite(oc)) ? lerp(oc, nc, 0.06) : nc;
                envMap.Store2(a, uint2(f32tof16(m.r) | (f32tof16(m.g) << 16), f32tof16(m.b) | (f32tof16(1.0) << 16)));
            }
        }
    }
    // view: the world map seen from the camera (blocks of the scene, kept where the screen no longer shows them)
    if (flags & 4096)
    {
        const float2 ndc = float2((p.x + 0.5) / width * 2.0 - 1.0, 1.0 - (p.y + 0.5) / height * 2.0);
        const float3 dv = normalize(float3((ndc.x - jx) / p00, (ndc.y - jy) / p11, 1.0));
        const float4 w = TraceWorld(float3(camX, camY, camZ), ToWorld(dv), 0.5);
        return float4(w.w > 0 ? w.rgb : float3(0.02, 0.0, 0.04), 1);
    }
    // view: the environment probe seen from the camera (purple: never seen)
    if (flags & 32768)
    {
        const float2 ndc = float2((p.x + 0.5) / width * 2.0 - 1.0, 1.0 - (p.y + 0.5) / height * 2.0);
        const float4 e = EnvSample(normalize(ToWorld(normalize(float3((ndc.x - jx) / p00, (ndc.y - jy) / p11, 1.0)))));
        return float4(e.w > 0 ? e.rgb : float3(0.04, 0.0, 0.04), 1);
    }
    // URTI's history at this point's place in the previous frame
    // (read between the four pixels around its previous place, each kept when it was this surface; none of them: its neighbours there of the
    // same surface, a place just uncovered taking its surroundings' history rather than one frame's noise. Read at the nearest pixel alone
    // and compared with this frame's distance, the history was dropped at every edge and on every surface the camera came closer to: the
    // occlusion and the reflections showed their raw noise as dots while moving, Dawnwalker 2026-12-01)
    const float viewZ = ViewPos(p).z;
    const float viewZPrev = PrevViewZ(ViewPos(p));
    bool histOk = false;
    float hDark = 0, hW = 0, hLen = 0;
    float3 hCW = 0, hGI = 0;
    if (flags & 8192)
    {
        const float2 hpf = float2(p) + mv * mvs; // (the previous place of this pixel's centre, in pixel-centre coordinates)
        const int2 b = int2(floor(hpf));
        const float2 f = hpf - b;
        float wt = 0;
        [unroll] for (uint k = 0; k < 4; k++)
        {
            const int2 o = int2(k & 1, k >> 1);
            HistTap t;
            if (HistLoad(b + o, viewZ, viewZPrev, t))
            {
                const float wb = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y) + 1e-3;
                hDark += t.dark * wb, hCW += t.cw * wb, hW += t.w * wb, hGI += t.gi * wb, hLen += t.len * wb, wt += wb;
            }
        }
        if (wt <= 0)
        {
            [unroll] for (int y = -1; y <= 2; y++)
                [unroll] for (int x = -1; x <= 2; x++)
                {
                    HistTap t;
                    if ((x < 0 || x > 1 || y < 0 || y > 1) && HistLoad(b + int2(x, y), viewZ, viewZPrev, t))
                        hDark += t.dark, hCW += t.cw, hW += t.w, hGI += t.gi, hLen += min(t.len, 3.0), wt += 1.0;
                }
        }
        if (wt > 0)
        {
            hDark /= wt, hCW /= wt, hW /= wt, hGI /= wt, hLen /= wt;
            histOk = true;
        }
    }
    // the weight of this frame: an average over the frames gathered so far (a young place converges in a few frames, not keeping its first
    // noisy value for long), then the usual share
    const float young = histOk ? 1.0 / (hLen + 1.0) : 1.0;
    const float newLen = histOk ? min(hLen + 1.0, 64.0) : 1.0;
    // occlusion from this frame's depth (everything on screen, Nanite's scenery included), averaged with the history
    float dark = 0;
    if (flags & 64)
    {
        const float ao = DepthOcclusion(p);
        dark = isfinite(ao) ? aoStrength * (1.0 - saturate(ao)) : 0.0;
        if (histOk)
            dark = lerp(hDark, dark, max(0.15, young));
    }
    const float darkAo = dark;
    // URTI's computation, brought from the previous frame
    const float2 q = (float2(p) + 0.5 + mv * mvs) * float2(maskWidth, maskHeight) / float2(width, height);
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
    {
        // (with the surfaces' own colour: what a bright surface loses comes partly back from its bright surroundings, in its colour;
        // the occlusion's polynomial fit of those bounces, Jimenez et al. 2016)
        const float vis = 1.0 - min(dark, darkMax);
        float3 visC = vis;
        if ((flags & 65536) && aoBounce > 0)
        {
            const float3 a = AlbedoAt(p);
            const float3 A = 2.0404 * a - 0.3324, B = -4.7951 * a + 0.6417, C = 2.7552 * a + 0.6903;
            visC = lerp(vis, max(vis, ((vis * A + B) * vis + C) * vis), aoBounce);
        }
        c *= visC;
    }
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
    // reflection traced in this frame's depth: Unreal's own roughness and normals, the colour of this frame before its user interface.
    // Where nothing is found, the game's reflection stays (never worse than the game)
    if (flags & 128)
    {
        const uint mv8 = material.Load(p.y * matPitch + p.x * 4);
        float rough = float(mv8 & 255) / 255.0;
        const float specular = float((mv8 >> 8) & 255) / 255.0, metal = float((mv8 >> 16) & 255) / 255.0;
        const uint model = (mv8 >> 24) & 15;
        const float3 P = ViewPos(p);
        const float3 N = ViewNormal(p);
        // rain (inject_wet): what faces the sky is damp (darker, smoother) and puddles lie in patches fixed in the world (a noise of the
        // ground's place, metres: they stay where they are when the camera moves). In a puddle the water hides the ground (much darker) and
        // reflects like a mirror: what makes a puddle visible is the contrast, water's own reflectance (2 %) alone changed nothing seen.
        // Unreal's default lit surfaces only (model 1: not the characters' skin, hair, cloth or foliage)
        const float facingUp = saturate((dot(N, float3(worldUpX, worldUpY, worldUpZ)) - 0.6) / 0.35);
        const float damp = model == 1 ? wet * facingUp : 0.0;
        float puddle = 0;
        if (damp > 0)
        {
            const float2 g = float3(camX, camY, camZ).xy + ToWorld(P).xy;
            const float n = 0.65 * ValueNoise(g * 0.22) + 0.35 * ValueNoise(g * 0.8 + 17.0);
            puddle = saturate((n - (1.0 - 0.5 * wet)) * 7.0) * facingUp;
        }
        rough = lerp(lerp(rough, min(rough, 0.3), damp), 0.03, puddle);
        c *= lerp(1.0, 0.72, damp * (1.0 - puddle)) * lerp(1.0, 0.35, puddle);
        // counts on one pixel in 61 (bytes 24 on: examined, lit model, facing up, smooth enough, a reflection found; sums x 1000 of roughness and normal's up)
        const bool counted = uint(p.x + p.y * 7) % 61 == 0;
        if (counted)
        {
            mvCheck.InterlockedAdd(24, 1);
            mvCheck.InterlockedAdd(28, model != 0 ? 1u : 0u);
            mvCheck.InterlockedAdd(32, facingUp > 0.5 ? 1u : 0u);
            mvCheck.InterlockedAdd(36, model != 0 && rough < roughMax ? 1u : 0u);
            mvCheck.InterlockedAdd(44, uint(saturate(float(mv8 & 255) / 255.0) * 1000.0));
            mvCheck.InterlockedAdd(48, uint(saturate(dot(N, float3(worldUpX, worldUpY, worldUpZ)) * 0.5 + 0.5) * 1000.0));
            // the G-buffer's normal against the depth's, on flat places only (bytes 88: agreement x 1000, 92: places)
            const float3 l = ViewPos(p - int2(1, 0)), r = ViewPos(p + int2(1, 0)), u = ViewPos(p - int2(0, 1)), d = ViewPos(p + int2(0, 1));
            if (model != 0 && P.z < 60.0 && abs(l.z + r.z - 2.0 * P.z) < 0.002 * P.z && abs(u.z + d.z - 2.0 * P.z) < 0.002 * P.z)
            {
                mvCheck.InterlockedAdd(88, uint(saturate(dot(GbufferNormal(p), DepthNormal(p))) * 1000.0));
                mvCheck.InterlockedAdd(92, 1);
            }
        }
        if (flags & 256)
            return float4(rough, metal, model / 15.0, 1);
        if ((flags & 524288) && (flags & 65536))
            return float4(AlbedoAt(p), 1);
        if (flags & 512)
            return float4(N * 0.5 + 0.5, 1);
        // light bounce
        float3 gi = 0;
        if ((flags & 65536) && giStrength > 0 && model != 0 && P.z < 80.0)
        {
            const float gnoise = frac(52.9829189 * frac(dot(float2(p) + float(frameIndex % 64) * float2(3.31, 5.17), float2(0.06711056, 0.00583715))));
            uint hits;
            gi = GatherBounce(P, N, gnoise, hits);
            if (histOk)
                gi = lerp(hGI, gi, max(0.1, young));
            const float3 alb = AlbedoAt(p);
            // (around the frame's mean: light added near what lights the point, taken from where nothing does. Added alone, the game's
            // exposure took it back over the whole image: nothing seen, and the brightness pumped as the camera moved)
            const float3 E = Expand(gi);
            const float3 bounceLight = alb * (1.0 - metal) * (E - float3(giMeanR, giMeanG, giMeanB)) * giStrength * 3.0 * saturate((80.0 - P.z) / 30.0);
            if (counted)
            {
                mvCheck.InterlockedAdd(72, uint(min(E.r, 50.0) * 1000.0));
                mvCheck.InterlockedAdd(76, uint(min(E.g, 50.0) * 1000.0));
                mvCheck.InterlockedAdd(80, uint(min(E.b, 50.0) * 1000.0));
            }
            // counts (bytes 56 on: rays meeting a surface, the colour's luminance x 1000, the bounce's x 1000, pixels)
            if (counted)
            {
                mvCheck.InterlockedAdd(56, hits);
                mvCheck.InterlockedAdd(60, uint(saturate(Luma(alb)) * 1000.0));
                mvCheck.InterlockedAdd(64, uint(min(abs(Luma(bounceLight)), 4.0) * 1000.0));
                mvCheck.InterlockedAdd(68, 1);
            }
            if (flags & 262144)
                return float4(max(bounceLight, 0.0) + float3(0, 0, max(-Luma(bounceLight), 0.0)), 1); // (blue: light taken)
            if (all(isfinite(bounceLight)))
                c = max(c + bounceLight, c * 0.6);
        }
        float3 cwRaw = 0; // reflected light x weight, this frame
        float wRaw = 0;
        if (ssrStrength > 0 && model != 0 && rough < roughMax && P.z < 200.0)
        {
            const float noise = frac(52.9829189 * frac(dot(float2(p) + float(frameIndex % 64) * float2(7.13, 3.71), float2(0.06711056, 0.00583715))));
            float3 Rv;
            float4 hit = TraceReflection(p, P, N, rough, noise, Rv);
            if (counted && hit.w > 0)
                mvCheck.InterlockedAdd(40, 1);
            if (flags & 1024)
                return float4(1, hit.w, 0, 1);
            float3 reflected = 0;
            if (hit.w > 0)
                reflected = SampleColour(cur, hit.xy);
            else if (flags & 2048)
            {
                // not on screen: the world map (what was seen before, behind the camera, beside it)
                const float3 o = float3(camX, camY, camZ) + ToWorld(P + N * (0.05 + 0.002 * P.z));
                const float4 w = TraceWorld(o, normalize(ToWorld(Rv)), 0.35);
                if (w.w > 0)
                    reflected = w.rgb, hit.w = 0.5; // (coarse: a hint of what is there, not a mirror)
            }
            // still nothing: the environment probe in the reflected direction (less where the point is enclosed: indoors, under a roof)
            // (smooth surfaces only: on rough ones a probe colour per ray made bright dots the upscaler kept; and never more than a few
            // times the surface's own light: the sky seen from a dark alley gave fireflies)
            if (hit.w <= 0 && (flags & 16384) && envStrength > 0 && rough < roughMax * 0.6)
            {
                float4 e = EnvSample(normalize(ToWorld(Rv)));
                const float le = Luma(e.rgb), cap = Luma(game) * 4.0 + 0.01;
                if (le > cap)
                    e.rgb *= cap / le;
                if (e.w > 0 && all(isfinite(e.rgb)))
                {
                    reflected = e.rgb, hit.w = envStrength * saturate(1.0 - darkAo * 1.5) * saturate(1.0 - rough / (roughMax * 0.6));
                    if (counted)
                        mvCheck.InterlockedAdd(52, 1);
                }
            }
            if (hit.w > 0)
            {
                // (wet: water's own reflectance, 0.02, over the surface's)
                const float f0 = lerp(lerp(0.08 * specular, 0.9, metal), 0.02, wet * facingUp * (1.0 - metal));
                const float cosV = saturate(dot(-normalize(P), N));
                const float fresnel = f0 + (1.0 - f0) * pow(1.0 - cosV, 5.0);
                float w = saturate(fresnel * hit.w * (1.0 - rough / roughMax) * ssrStrength);
                w = lerp(w, max(w, 0.75 * hit.w), puddle); // (a puddle: the reflection over a ground the water darkened)
                if (all(isfinite(reflected)))
                    cwRaw = Compress(max(reflected, 0.0)) * w, wRaw = w;
            }
        }
        // averaged with the history (weighted: a frame without a hit lowers the weight, not the colour)
        float3 cw = cwRaw;
        float wSum = wRaw;
        if (histOk)
            cw = lerp(hCW, cwRaw, max(0.12, young)), wSum = lerp(hW, wRaw, max(0.12, young));
        if (wSum > 1e-4)
            c = lerp(c, Expand(cw / wSum), saturate(wSum));
        layers.g = max(layers.g, wSum);
        histOut.Store4((p.y * width + p.x) * 32, uint4(asuint(darkAo), asuint(viewZ), f32tof16(cw.r) | (f32tof16(cw.g) << 16), f32tof16(cw.b) | (f32tof16(wSum) << 16)));
        histOut.Store2((p.y * width + p.x) * 32 + 16, uint2(f32tof16(gi.r) | (f32tof16(gi.g) << 16), f32tof16(gi.b) | (f32tof16(newLen) << 16)));
    }
    else
    {
        histOut.Store4((p.y * width + p.x) * 32, uint4(asuint(darkAo), asuint(viewZ), 0, 0));
        histOut.Store2((p.y * width + p.x) * 32 + 16, uint2(0, f32tof16(newLen) << 16));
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
