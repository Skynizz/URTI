// URTI world map (urti.ini inject_world=1, urti_inject.inl): what the camera has seen, kept in the world.
//
// Unreal Engine 5's scenery is drawn by Nanite, which the replayed draws never see; the depth sees everything on screen, but only on
// screen. Each frame, this frame's depth and colour (copied before the game's upscaler) and its exact camera write the surfaces into
// three nested grids of cells in world space around the camera (128 cells a side: 0.25 m, 1 m, 4 m: 32 m, 128 m, 512 m), each
// cell its colour (the scene's light, no user interface) and a tag of its place in the world (the grids wrap around: a cell
// written at another place is not read as this one). The cells crossed by the camera's rays before the surface are emptied little by
// little: a character that walks away leaves no ghost. Rays traced in it (inject_composite.hlsl) find what the screen does not show:
// what is behind the camera, beside it, hidden.
//
// Cell: uint2 (x: tag in the 24 upper bits, occupancy 0-255 in the 8 lower; y: colour, three 10-bit logarithms of the light).

ByteAddressBuffer depthBuf : register(t0);  // this frame's depth (32-bit float, reverse Z: near / distance)
ByteAddressBuffer colourBuf : register(t1); // this frame's colour (R11G11B10 or R16G16B16A16 float)
RWByteAddressBuffer grid : register(u0);    // 3 x 128^3 cells of 8 bytes

cbuffer Constants : register(b0)
{
    uint width;
    uint height;
    uint depthPitch;
    uint colourPitch;
    uint colourFormat; // 0 R11G11B10, 1 R16G16B16A16
    uint frameIndex;
    float nearM;       // distance (m) = nearM / depth
    float p00;
    float p11;
    float jx;
    float jy;
    float camX;        // the camera's place in the world (metres)
    float camY;
    float camZ;
    float rightX, rightY, rightZ;
    float upX, upY, upZ;
    float fwdX, fwdY, fwdZ;
    float maxDistance; // surfaces beyond are not written (sky, far haze)
    uint step;         // one pixel in step x step
};

static const uint kSide = 128;
static const float kCell[3] = { 0.25, 1.0, 4.0 };

float3 Unpack(uint2 p)
{
    if (colourFormat == 0)
    {
        const uint v = colourBuf.Load(p.y * colourPitch + p.x * 4);
        return float3(f16tof32((v & 0x7FF) << 4), f16tof32(((v >> 11) & 0x7FF) << 4), f16tof32(((v >> 22) & 0x3FF) << 5));
    }
    const uint2 v = colourBuf.Load2(p.y * colourPitch + p.x * 8);
    return float3(f16tof32(v.x), f16tof32(v.x >> 16), f16tof32(v.y));
}

// light as three 10-bit logarithms (from 1/4096 to 64: the scene's linear light, pre-exposed)
uint PackLight(float3 c)
{
    const float3 l = saturate((log2(max(c, 1.0 / 4096.0)) + 12.0) / 18.0) * 1023.0;
    return uint(l.r) | (uint(l.g) << 10) | (uint(l.b) << 20);
}
float3 UnpackLight(uint v) { return exp2(float3(v & 1023, (v >> 10) & 1023, (v >> 20) & 1023) / 1023.0 * 18.0 - 12.0); }

// cell of a world point in a level: its slot in the grid, its tag (place of its 128-cell block in the world)
void Cell(float3 w, uint level, out uint slot, out uint tag)
{
    const int3 c = int3(floor(w / kCell[level]));
    const uint3 m = uint3(c & int(kSide - 1));
    slot = level * kSide * kSide * kSide + m.x + m.y * kSide + m.z * kSide * kSide;
    const int3 b = c >> 7;
    tag = ((uint(b.x) * 73856093u) ^ (uint(b.y) * 19349663u) ^ (uint(b.z) * 83492791u) ^ (level * 2654435761u)) >> 8;
}

void Write(float3 w, float3 light, uint level)
{
    uint slot, tag;
    Cell(w, level, slot, tag);
    const uint2 old = grid.Load2(slot * 8);
    float3 c = light;
    if ((old.x >> 8) == tag && (old.x & 255) > 0)
        c = lerp(UnpackLight(old.y), light, 0.25); // (several frames averaged: the upscaler's jitter, noise)
    grid.Store2(slot * 8, uint2((tag << 8) | 255u, PackLight(c)));
}

void Carve(float3 w, uint level)
{
    uint slot, tag;
    Cell(w, level, slot, tag);
    const uint x = grid.Load(slot * 8);
    if ((x >> 8) == tag && (x & 255) > 0)
        grid.Store(slot * 8, (x & ~255u) | uint(max(int(x & 255) - 48, 0)));
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    // one pixel of each step x step block, a different one every frame
    const uint k = frameIndex % (step * step);
    const uint2 p = id.xy * step + uint2(k % step, k / step);
    if (p.x >= width || p.y >= height)
        return;
    const float d = asfloat(depthBuf.Load(p.y * depthPitch + p.x * 4));
    if (!(d > 1e-7))
        return; // sky
    const float z = nearM / d;
    if (z > maxDistance)
        return;
    const float2 ndc = float2((p.x + 0.5) / width * 2.0 - 1.0, 1.0 - (p.y + 0.5) / height * 2.0);
    const float3 v = float3((ndc.x - jx) * z / p00, (ndc.y - jy) * z / p11, z);
    const float3 R = float3(rightX, rightY, rightZ), U = float3(upX, upY, upZ), F = float3(fwdX, fwdY, fwdZ);
    const float3 cam = float3(camX, camY, camZ);
    const float3 w = cam + R * v.x + U * v.y + F * v.z;
    const float3 light = Unpack(p);
    if (any(!isfinite(light)))
        return;
    // the surface, in every level whose grid holds it
    for (uint level = 0; level < 3; level++)
        if (all(abs(w - cam) < kCell[level] * kSide * 0.5))
            Write(w, light, level);
    // the space in front of it is empty: a few points along the ray (not the last cell before the surface)
    const float3 dir = normalize(w - cam);
    const float dist = length(w - cam);
    for (uint s = 1; s <= 6; s++)
    {
        const float t = dist * (s / 7.0) - 0.6;
        if (t <= 0.3)
            continue;
        const float3 q = cam + dir * t;
        const uint level = t < 14.0 ? 0 : t < 56.0 ? 1 : 2;
        Carve(q, level);
    }
}
