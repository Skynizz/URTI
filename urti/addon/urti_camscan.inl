// URTI: the game's camera, read from its upload memory (CPU-visible buffers), instead of being deduced from the geometry.
//
// Reader (urti.ini camera_cb=512, read when the add-on loads): the game tested writes, several times every frame,
// a 512-byte constant buffer describing its camera, before creating the view on it:
//   +240 projection, by columns: (p00 0 0 0) (0 p11 0 0) (jx jy a -1) (0 0 b 0), jx, jy: DLSS sub-pixel jitter;
//   +304 camera -> world, by columns: right, up, back, position.
// Every view creation of that size is read again; a new value gets a serial number. A captured draw records the
// current number, and the computation takes the most recent of its window's draws: the exact camera of the captured frame.
//
// That view can disappear: the game stops writing it if the player turns its reflections off in the options. No valid camera for 90
// presents: created views (one in two, 2 MB per present at most) and buffers bound directly to the root are searched. Two shapes:
// a projection as above followed by a camera -> world or world -> camera matrix, or a view-projection matrix with its view matrix
// (the main draws, bound to the root; projection, jitter and depth law follow from it). Non-zero and changing sub-pixel jitter, seen on
// at least 60 % of presents for at least thirty: it becomes the new source.
//
// Without those reflections, no safe source was found: only the draws' buffers remain (world-view-projection, world-view), where the true camera is
// just the most frequent value, and not every frame (it alternates with the frame of big objects: test of 2026-11-07). A camera that is sometimes wrong being worse than the
// witness measurement, the latter takes over (urti_live.inl). A camera does not teleport: a source that jumps is discarded, at adoption and afterwards.
//
// Search (urti_camscan file next to the add-on): at regular intervals, a separate thread walks these buffers looking
// for camera-shaped matrices, and links each find to its view: that is how the buffer above was
// found, and what will serve for other games.

struct GameCamera
{
    float p00 = 0, p11 = 0, jx = 0, jy = 0, a = 0, b = 0;
    float right[3] = {}, up[3] = {}, back[3] = {}, pos[3] = {};
};

struct CamBuffer
{
    ID3D12Resource* res;
    const uint8_t* ptr;
    uint64_t size;
};
struct CamBinding
{
    uint32_t param, kind; // kind 0: root, graphics; 1: root, compute; 2: created view
    uint64_t layout;
};

// lecteur
uint32_t g_camCbvSize = 0;
std::shared_mutex g_camVaMutex;
std::map<uint64_t, CamBuffer> g_camByVa;
std::unordered_map<uint64_t, uint64_t> g_camVaOfRes;
std::mutex g_camRingMutex;
GameCamera g_camRing[32];
alignas(16) float g_camLastRaw[32] = {};
std::atomic<uint32_t> g_camSerial{ 0 };
std::atomic<uint64_t> g_camRefused{ 0 }, g_camProbes{ 0 };
// current source: created view (size) or buffer bound to the root (parameter number); shape: projection + matrix, or view-projection + view
std::atomic<uint32_t> g_camSizeNow{ 0 }, g_camRootParam{ ~0u }, g_camOffA{ 240 }, g_camOffB{ 304 };
std::atomic<bool> g_camPairForm{ false }, g_camMatIsView{ false };
// search for another source, when there is no valid camera any more
std::atomic<uint32_t> g_camPresentIndex{ 0 }, g_camLastAccept{ 0 }, g_camViewCounter{ 0 };
std::atomic<bool> g_camSearching{ false };
std::atomic<int64_t> g_camSearchBudget{ 0 };
struct CamCandidate
{
    uint32_t count = 0, jitterChanges = 0, valueChanges = 0, jumps = 0, firstPresent = 0, lastPresent = 0, presents = 0;
    float lastJx = 0, lastJy = 0, lastPos[3] = {};
};
std::mutex g_camSearchMutex;
// root?, size or parameter, place A, place B, shape (0 projection + camera -> world, 1 projection + world -> camera, 2 view-projection + view)
std::map<std::tuple<bool, uint32_t, uint32_t, uint32_t, uint32_t>, CamCandidate> g_camCandidates;
std::map<std::pair<uint32_t, uint32_t>, uint32_t> g_camProjOnly;                         // projection without a matrix: size, place
std::set<std::tuple<bool, uint32_t, uint32_t, uint32_t, uint32_t>> g_camRejected;        // sources adopted then discarded (too many values)
std::tuple<bool, uint32_t, uint32_t, uint32_t, uint32_t> g_camAdopted;
uint32_t g_camCheckSerial = 0, g_camCheckPresent = 0;
std::atomic<uint32_t> g_camCheckJumps{ 0 }; // jumps of more than 10 m of the source adopted by the search
std::atomic<uint64_t> g_camSearchViews{ 0 };

// recherche
std::mutex g_camMutex;
std::vector<CamBuffer> g_camBuffers;
std::map<std::pair<uint64_t, uint64_t>, CamBinding> g_camBindings;
std::atomic<bool> g_camOn{ false }, g_camBusy{ false };
std::atomic<uint32_t> g_camPresents{ 0 }, g_camScanIndex{ 0 };
std::atomic<uint64_t> g_camRootBinds{ 0 }, g_camTableBinds{ 0 }, g_camViews{ 0 };

// read of write-combined memory, protected: the buffer may have disappeared
bool CamRead(const uint8_t* src, uint8_t* dst, size_t n)
{
    __try
    {
        for (size_t i = 0; i + 16 <= n; i += 16)
            _mm_store_si128(reinterpret_cast<__m128i*>(dst + i), _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<uint8_t*>(src + i))));
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
    return true;
}

inline float CamDot(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

// camera value (projection by columns, then camera -> world by columns): kept if it really has that shape and if it is new
void CamAccept(const float* f)
{
    constexpr float kZero = 1e-4f;
    const float p00 = f[0], p11 = f[5];
    const float* right = f + 16;
    const float* up = f + 20;
    const float* back = f + 24;
    const bool shape = p00 > 0.3f && p00 < 8.0f && p11 > 0.3f && p11 < 8.0f && p11 / p00 > 1.2f && p11 / p00 < 3.8f && std::fabs(f[1]) < kZero && std::fabs(f[2]) < kZero &&
                       std::fabs(f[3]) < kZero && std::fabs(f[4]) < kZero && std::fabs(f[6]) < kZero && std::fabs(f[7]) < kZero &&
                       f[11] == -1.0f && std::fabs(f[12]) < kZero && std::fabs(f[13]) < kZero && f[14] > 0.0f && std::fabs(f[15]) < kZero && std::fabs(f[19]) < kZero &&
                       std::fabs(f[23]) < kZero && std::fabs(f[27]) < kZero && f[31] == 1.0f && std::fabs(CamDot(right, right) - 1.0f) < 0.002f && std::fabs(CamDot(up, up) - 1.0f) < 0.002f &&
                       std::fabs(CamDot(back, back) - 1.0f) < 0.002f && std::fabs(CamDot(right, up)) < 0.002f && std::fabs(CamDot(right, back)) < 0.002f && std::fabs(CamDot(up, back)) < 0.002f;
    if (!shape)
    {
        g_camRefused.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    std::lock_guard<std::mutex> lock(g_camRingMutex);
    if (std::memcmp(f, g_camLastRaw, sizeof(g_camLastRaw)) == 0)
        return;
    {
        const float dx = f[28] - g_camLastRaw[28], dy = f[29] - g_camLastRaw[29], dz = f[30] - g_camLastRaw[30];
        if (dx * dx + dy * dy + dz * dz > 100.0f)
            g_camCheckJumps.fetch_add(1, std::memory_order_relaxed);
    }
    std::memcpy(g_camLastRaw, f, sizeof(g_camLastRaw));
    const uint32_t serial = g_camSerial.load(std::memory_order_relaxed) + 1;
    GameCamera& c = g_camRing[serial % 32];
    c.p00 = p00, c.p11 = p11, c.jx = f[8], c.jy = f[9], c.a = f[10], c.b = f[14];
    std::memcpy(c.right, right, 12), std::memcpy(c.up, up, 12), std::memcpy(c.back, back, 12), std::memcpy(c.pos, f + 28, 12);
    g_camSerial.store(serial, std::memory_order_release);
    g_camLastAccept.store(g_camPresentIndex.load(std::memory_order_relaxed), std::memory_order_relaxed);
}

// view-projection and view, in memory by columns -> projection and camera -> world. Clip = P V: x = p00 right + jx back, y = p11 up + jy back, z = a back + (0, 0, 0, b),
// w = -back. False if the first is not the product of a game projection by the second (objects' matrices look the same, but not their view next to them)
bool CamFromPair(const float* vp, const float* v, float* f)
{
    const float right[3] = { v[0], v[4], v[8] }, up[3] = { v[1], v[5], v[9] }, back[3] = { v[2], v[6], v[10] };
    const float r0[3] = { vp[0], vp[4], vp[8] }, r1[3] = { vp[1], vp[5], vp[9] }, r2[3] = { vp[2], vp[6], vp[10] }, r3[3] = { vp[3], vp[7], vp[11] };
    if (std::fabs(v[3]) > 1e-4f || std::fabs(v[7]) > 1e-4f || std::fabs(v[11]) > 1e-4f || v[15] != 1.0f)
        return false;
    if (std::fabs(CamDot(right, right) - 1.0f) > 0.002f || std::fabs(CamDot(up, up) - 1.0f) > 0.002f || std::fabs(CamDot(back, back) - 1.0f) > 0.002f ||
        std::fabs(CamDot(right, up)) > 0.002f || std::fabs(CamDot(right, back)) > 0.002f || std::fabs(CamDot(up, back)) > 0.002f)
        return false;
    // fourth row: -back, translation included
    if (std::fabs(r3[0] + back[0]) > 2e-3f || std::fabs(r3[1] + back[1]) > 2e-3f || std::fabs(r3[2] + back[2]) > 2e-3f || std::fabs(vp[15] + v[14]) > 0.01f + 1e-3f * std::fabs(v[14]))
        return false;
    const float p00 = CamDot(r0, right), p11 = CamDot(r1, up), jx = CamDot(r0, back), jy = CamDot(r1, back), a = CamDot(r2, back);
    if (!(p00 > 0.3f && p00 < 8.0f && p11 > 0.3f && p11 < 8.0f && p11 / p00 > 1.2f && p11 / p00 < 3.8f) || std::fabs(jx) > 0.02f || std::fabs(jy) > 0.02f)
        return false;
    // (the other two components of each row are zero: no extra rotation)
    if (std::fabs(CamDot(r0, up)) > 1e-3f || std::fabs(CamDot(r1, right)) > 1e-3f)
        return false;
    std::memset(f, 0, sizeof(float) * 32);
    f[0] = p00, f[5] = p11, f[8] = jx, f[9] = jy, f[10] = a, f[11] = -1.0f, f[14] = vp[14] - a * v[14];
    std::memcpy(f + 16, right, 12), std::memcpy(f + 20, up, 12), std::memcpy(f + 24, back, 12);
    f[28] = -(right[0] * v[12] + up[0] * v[13] + back[0] * v[14]);
    f[29] = -(right[1] * v[12] + up[1] * v[13] + back[1] * v[14]);
    f[30] = -(right[2] * v[12] + up[2] * v[13] + back[2] * v[14]);
    f[31] = 1.0f;
    return true;
}

// CPU-visible memory at this GPU address, n readable bytes
const uint8_t* CamCpuOfVa(uint64_t va, uint64_t n)
{
    std::shared_lock<std::shared_mutex> lock(g_camVaMutex);
    auto it = g_camByVa.upper_bound(va);
    if (it == g_camByVa.begin())
        return nullptr;
    --it;
    if (va + n > it->first + it->second.size)
        return nullptr;
    return it->second.ptr + (va - it->first);
}

// read of the current source
void CamProbeCpu(const uint8_t* cpu)
{
    alignas(16) float r[32];
    if (!CamRead(cpu + g_camOffA.load(std::memory_order_relaxed), reinterpret_cast<uint8_t*>(r), 64) || !CamRead(cpu + g_camOffB.load(std::memory_order_relaxed), reinterpret_cast<uint8_t*>(r + 16), 64))
        return;
    g_camProbes.fetch_add(1, std::memory_order_relaxed);
    if (g_camPairForm.load(std::memory_order_relaxed))
    {
        alignas(16) float f[32];
        if (CamFromPair(r, r + 16, f))
            CamAccept(f);
        else
            g_camRefused.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // world -> camera matrix: inverted (transposed rotation, position)
    if (g_camMatIsView.load(std::memory_order_relaxed))
    {
        const float m[16] = { r[16], r[17], r[18], r[19], r[20], r[21], r[22], r[23], r[24], r[25], r[26], r[27], r[28], r[29], r[30], r[31] };
        r[16] = m[0], r[17] = m[4], r[18] = m[8];
        r[20] = m[1], r[21] = m[5], r[22] = m[9];
        r[24] = m[2], r[25] = m[6], r[26] = m[10];
        r[28] = -(r[16] * m[12] + r[20] * m[13] + r[24] * m[14]);
        r[29] = -(r[17] * m[12] + r[21] * m[13] + r[25] * m[14]);
        r[30] = -(r[18] * m[12] + r[22] * m[13] + r[26] * m[14]);
    }
    CamAccept(r);
}

void CamReaderProbe(uint64_t va)
{
    if (const uint8_t* cpu = CamCpuOfVa(va, g_camSizeNow.load(std::memory_order_relaxed)))
        CamProbeCpu(cpu);
}

// camera of this number (or the most recent, if it is too old)
GameCamera CamGet(uint32_t serial)
{
    std::lock_guard<std::mutex> lock(g_camRingMutex);
    const uint32_t last = g_camSerial.load(std::memory_order_relaxed);
    return g_camRing[(last - serial >= 24 ? last : serial) % 32];
}

// one more presence for a found shape; often enough, for long enough, with a changing jitter: it becomes the source (called under g_camSearchMutex)
// Objects' buffers look the same when the object is only rotated; but a camera does not teleport: from one value to the next, a few centimetres,
// and very few values per frame, even when bound dozens of times
bool CamCandidateSeen(bool root, uint32_t key, uint32_t a, uint32_t b, uint32_t form, float jx, float jy, const float* pos)
{
    if (g_camRejected.count({ root, key, a, b, form }))
        return false;
    CamCandidate& c = g_camCandidates[{ root, key, a, b, form }];
    const uint32_t now = g_camPresentIndex.load(std::memory_order_relaxed);
    if (!c.count)
        c.firstPresent = now, c.lastPresent = now - 1;
    c.count++;
    if (jx != c.lastJx || jy != c.lastJy)
        c.jitterChanges++;
    c.lastJx = jx, c.lastJy = jy;
    if (pos[0] != c.lastPos[0] || pos[1] != c.lastPos[1] || pos[2] != c.lastPos[2])
    {
        const float dx = pos[0] - c.lastPos[0], dy = pos[1] - c.lastPos[1], dz = pos[2] - c.lastPos[2];
        if (c.count > 1 && dx * dx + dy * dy + dz * dz > 25.0f)
            c.jumps++;
        c.valueChanges++;
        c.lastPos[0] = pos[0], c.lastPos[1] = pos[1], c.lastPos[2] = pos[2];
    }
    if (c.lastPresent != now)
        c.presents++, c.lastPresent = now;
    if (c.presents < 30 || c.jitterChanges < 10 || c.presents * 10 < (now - c.firstPresent + 1) * 6 || c.valueChanges > c.presents * 4 || c.jumps > c.valueChanges / 50)
        return false;
    g_camAdopted = { root, key, a, b, form };
    g_camCheckSerial = g_camSerial.load(std::memory_order_relaxed), g_camCheckPresent = now, g_camCheckJumps.store(0, std::memory_order_relaxed);
    g_camOffA.store(a, std::memory_order_relaxed), g_camOffB.store(b, std::memory_order_relaxed);
    g_camPairForm.store(form == 2, std::memory_order_relaxed), g_camMatIsView.store(form == 1, std::memory_order_relaxed);
    g_camSizeNow.store(root ? 0 : key, std::memory_order_relaxed), g_camRootParam.store(root ? key : ~0u, std::memory_order_relaxed);
    g_camLastAccept.store(now, std::memory_order_relaxed);
    g_camSearching.store(false, std::memory_order_relaxed);
    static const char* const kForm[3] = { "projection + camera -> world", "projection + world -> camera", "view-projection + view" };
    Log("URTI: game camera found again: %s %u, %s, +%u and +%u (seen %u times, %u presents)", root ? "root-bound buffer, parameter" : "views of size", key, kForm[form], a, b, c.count, c.presents);
    g_camCandidates.clear();
    return true;
}

// any buffer, when the camera is lost
void CamSearchMemory(const uint8_t* cpu, uint32_t size, bool root, uint32_t key)
{
    size = std::min<uint32_t>(size, 16384) & ~15u;
    if (size < 64 || g_camSearchBudget.fetch_sub(size, std::memory_order_relaxed) < int64_t(size))
        return;
    alignas(16) thread_local uint8_t buf[16384];
    if (!CamRead(cpu, buf, size))
        return;
    g_camSearchViews.fetch_add(1, std::memory_order_relaxed);
    const float* f = reinterpret_cast<const float*>(buf);
    const uint32_t count = size / 4;
    constexpr float kZero = 1e-4f;
    for (uint32_t i = 0; i + 16 <= count; i += 4)
    {
        const float* g = f + i;
        // view-projection and its view, close by (before or after)
        if (g[3] != 0.0f || g[7] != 0.0f || g[11] != 0.0f)
        {
            for (int d = -64; d <= 64; d += 128)
            {
                const int j = int(i) + d / 4;
                if (j < 0 || uint32_t(j) + 16 > count)
                    continue;
                alignas(16) float cam[32];
                if (!CamFromPair(g, f + j, cam) || (cam[8] == 0.0f && cam[9] == 0.0f))
                    continue;
                std::lock_guard<std::mutex> lock(g_camSearchMutex);
                if (CamCandidateSeen(root, key, i * 4, uint32_t(j) * 4, 2, cam[8], cam[9], cam + 28))
                    return;
            }
        }
        const float p00 = g[0], p11 = g[5];
        if (!(p00 > 0.3f && p00 < 8.0f && p11 > 0.3f && p11 < 8.0f && p11 / p00 > 1.2f && p11 / p00 < 3.8f) || g[11] != -1.0f || !(g[14] > 0.0f) ||
            std::fabs(g[1]) > kZero || std::fabs(g[2]) > kZero || std::fabs(g[3]) > kZero || std::fabs(g[4]) > kZero || std::fabs(g[6]) > kZero || std::fabs(g[7]) > kZero ||
            std::fabs(g[12]) > kZero || std::fabs(g[13]) > kZero || std::fabs(g[15]) > kZero)
            continue;
        const float jx = g[8], jy = g[9];
        if ((jx == 0.0f && jy == 0.0f) || std::fabs(jx) > 0.02f || std::fabs(jy) > 0.02f)
            continue; // not the game's view shifted by anti-aliasing
        // matrix: first after the projection, otherwise before
        int mat = -1;
        bool isView = false;
        auto test = [&](uint32_t j) {
            const float* m = f + j;
            if (std::fabs(m[3]) > kZero || std::fabs(m[7]) > kZero || std::fabs(m[11]) > kZero || m[15] != 1.0f)
                return false;
            const float* a = m, *b = m + 4, *c = m + 8;
            if (std::fabs(CamDot(a, a) - 1.0f) > 0.002f || std::fabs(CamDot(b, b) - 1.0f) > 0.002f || std::fabs(CamDot(c, c) - 1.0f) > 0.002f ||
                std::fabs(CamDot(a, b)) > 0.002f || std::fabs(CamDot(a, c)) > 0.002f || std::fabs(CamDot(b, c)) > 0.002f)
                return false;
            if (std::fabs(m[0]) > 0.9999f && std::fabs(m[5]) > 0.9999f)
                return false; // identity
            // the camera's right is horizontal: one of its components is zero (columns: camera -> world; rows: world -> camera)
            const float byCol = std::min({ std::fabs(m[0]), std::fabs(m[1]), std::fabs(m[2]) }), byRow = std::min({ std::fabs(m[0]), std::fabs(m[4]), std::fabs(m[8]) });
            isView = byRow < byCol;
            return true;
        };
        for (uint32_t j = i + 16; j + 16 <= count && mat < 0; j += 4)
            if (test(j))
                mat = int(j);
        for (int j = int(i) - 16; j >= 0 && mat < 0; j -= 4)
            if (test(uint32_t(j)))
                mat = j;
        std::lock_guard<std::mutex> lock(g_camSearchMutex);
        if (mat < 0)
        {
            g_camProjOnly[{ size, i * 4 }]++;
            continue;
        }
        float pos[3] = { f[mat + 12], f[mat + 13], f[mat + 14] };
        if (isView)
        {
            const float* m = f + mat;
            pos[0] = -(m[0] * m[12] + m[1] * m[13] + m[2] * m[14]);
            pos[1] = -(m[4] * m[12] + m[5] * m[13] + m[6] * m[14]);
            pos[2] = -(m[8] * m[12] + m[9] * m[13] + m[10] * m[14]);
        }
        if (CamCandidateSeen(root, key, i * 4, uint32_t(mat) * 4, isView ? 1 : 0, jx, jy, pos))
            return;
    }
}

using PFN_CreateCbv = void(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
PFN_CreateCbv g_createCbv = nullptr;
void STDMETHODCALLTYPE HookCreateCbv(ID3D12Device* device, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    g_createCbv(device, desc, dest);
    if (!desc)
        return;
    if (desc->SizeInBytes == g_camSizeNow.load(std::memory_order_relaxed))
        CamReaderProbe(desc->BufferLocation);
    // camera lost: one view in two searched, the other half on the next present
    if (g_camSearching.load(std::memory_order_relaxed) && desc->SizeInBytes >= 128 && desc->SizeInBytes <= 65536 &&
        ((g_camViewCounter.fetch_add(1, std::memory_order_relaxed) ^ g_camPresentIndex.load(std::memory_order_relaxed)) & 1) == 0)
        if (const uint8_t* cpu = CamCpuOfVa(desc->BufferLocation, std::min<uint32_t>(desc->SizeInBytes, 16384)))
            CamSearchMemory(cpu, desc->SizeInBytes, false, desc->SizeInBytes);
}

void CamReaderInstall(void* device)
{
    if (g_camCbvSize)
        PatchVtable(device, 17, reinterpret_cast<void*>(&HookCreateCbv), reinterpret_cast<void**>(&g_createCbv), "CreateConstantBufferView");
}

// Unreal Engine's camera: its View uniform buffer (FViewUniformShaderParameters), bound directly to the root by almost
// every pass, once per frame (Dawnwalker, Unreal Engine 5, study of 2026-11-29: in 40 root parameters of graphics and compute
// pipelines, 90 bindings in 90 presents). Matrices row by row for row vectors (clip = position * matrix):
//   +192 TranslatedWorldToView, +256 ViewToTranslatedWorld (rows: right, up, forward; no translation, the translated world is centred on the camera),
//   +448 ViewToClip, reverse-Z and infinite: (p00 0 0 0) (0 p11 0 0) (jx jy 0 1) (0 0 near 0), jx, jy: the sub-pixel jitter;
//   +1152 ViewOriginHigh, then ViewForward, ViewUp, ViewRight (+1168, +1184, +1200); +1344 PreViewTranslationHigh = -ViewOriginHigh,
//   +1360 PreViewTranslationLow = -ViewOriginLow (the world position is the sum of high and low, in centimetres).
// The places differ between versions of the engine: learnt on the first buffer that has the projection, an orthonormal
// matrix whose rows come back further on as forward, up and right (the camera's axes), the position just before them and its negation further on.
// Given as URTI's camera (projection by columns, camera -> world by columns) in the game's units: x = right, y = up, depth along forward
// (Unreal's world is left-handed: kept as it is, URTI only uses poses relative to one another, and the G-buffer's world normals are in that same world)
std::atomic<uint32_t> g_ueProj{ 0 }, g_ueRot{ 0 }, g_ueHigh{ 0 }, g_ueNegHigh{ 0 }; // places in the buffer (0: not learnt yet)
std::atomic<uint32_t> g_ueLearnBudget{ 0 };
std::atomic<uint64_t> g_ueReads{ 0 }, g_ueAccepted{ 0 }, g_ueNoJitter{ 0 };
std::atomic<uint32_t> g_uePresent{ 0 }, g_ueLogLeft{ 0 }; // views logged one by one over two presents, now and then (which views are jittered)
std::mutex g_ueVaMutex;
std::unordered_set<uint64_t> g_ueNotView; // buffers of this present that are not a view (read once)
// views of this present: several are bound (the main one by hundreds of passes, others once or twice: previous frame, secondary views with
// another jitter); the most bound is the frame's camera, published once at the present (alternating between them made URTI's camera
// jump four times per frame: shadows shaking, a grid on the screen, 2026-11-29)
struct UeView
{
    uint32_t binds = 0;
    alignas(16) float f[32];
};
std::unordered_map<uint64_t, UeView> g_ueViews;
std::atomic<uint64_t> g_ueSecondary{ 0 };

bool UeProjection(const float* m)
{
    constexpr float kZero = 1e-5f;
    const float p00 = m[0], p11 = m[5];
    return p00 > 0.3f && p00 < 8.0f && p11 > 0.3f && p11 < 8.0f && p11 / p00 > 1.2f && p11 / p00 < 3.8f && std::fabs(m[1]) < kZero && std::fabs(m[2]) < kZero &&
           std::fabs(m[3]) < kZero && std::fabs(m[4]) < kZero && std::fabs(m[6]) < kZero && std::fabs(m[7]) < kZero && std::fabs(m[10]) < 1e-3f && m[11] == 1.0f &&
           std::fabs(m[12]) < kZero && std::fabs(m[13]) < kZero && m[14] > 0.0f && m[14] < 1000.0f && std::fabs(m[15]) < kZero && std::fabs(m[8]) < 0.02f && std::fabs(m[9]) < 0.02f;
}

// rotation only: three orthonormal rows, no translation
bool UeRotation(const float* m)
{
    if (std::fabs(m[3]) > 1e-5f || std::fabs(m[7]) > 1e-5f || std::fabs(m[11]) > 1e-5f || std::fabs(m[12]) > 1e-3f || std::fabs(m[13]) > 1e-3f || std::fabs(m[14]) > 1e-3f ||
        m[15] != 1.0f)
        return false;
    const float *a = m, *b = m + 4, *c = m + 8;
    return std::fabs(CamDot(a, a) - 1.0f) < 0.002f && std::fabs(CamDot(b, b) - 1.0f) < 0.002f && std::fabs(CamDot(c, c) - 1.0f) < 0.002f && std::fabs(CamDot(a, b)) < 0.002f &&
           std::fabs(CamDot(a, c)) < 0.002f && std::fabs(CamDot(b, c)) < 0.002f && !(std::fabs(m[0]) > 0.9999f && std::fabs(m[5]) > 0.9999f);
}

inline bool UeSame3(const float* a, const float* b, float tol) { return std::fabs(a[0] - b[0]) < tol && std::fabs(a[1] - b[1]) < tol && std::fabs(a[2] - b[2]) < tol; }

// places of the camera in a buffer that holds its projection (once)
void UeLearn(const uint8_t* cpu)
{
    constexpr uint32_t kSpan = 4096;
    alignas(16) static thread_local float f[kSpan / 4];
    if (!CamRead(cpu, reinterpret_cast<uint8_t*>(f), kSpan))
        return;
    for (uint32_t p = 0; p + 16 <= 2048 / 4; p += 4)
    {
        if (!UeProjection(f + p) || (f[p + 8] == 0.0f && f[p + 9] == 0.0f))
            continue;
        for (uint32_t r = 0; r + 16 <= p; r += 4)
        {
            if (!UeRotation(f + r))
                continue;
            const float *right = f + r, *up = f + r + 4, *fwd = f + r + 8;
            for (uint32_t k = p + 16; k + 12 <= kSpan / 4; k += 4)
            {
                if (!UeSame3(f + k, fwd, 1e-4f) || !UeSame3(f + k + 4, up, 1e-4f) || !UeSame3(f + k + 8, right, 1e-4f))
                    continue;
                const float* high = f + k - 4;
                if (CamDot(high, high) < 1.0f)
                    return; // camera at the world's origin: nothing to tell its position from, next buffer
                for (uint32_t q = k + 12; q + 8 <= kSpan / 4 && q < k + 256; q += 4)
                    if (f[q] == -high[0] && f[q + 1] == -high[1] && f[q + 2] == -high[2])
                    {
                        g_ueRot = r * 4, g_ueHigh = (k - 4) * 4, g_ueNegHigh = q * 4;
                        g_ueProj.store(p * 4, std::memory_order_release);
                        Log("URTI ue: camera in the View uniform buffer: projection at +%u (p00 %.4f, p11 %.4f, near %.3f), view -> world at +%u, position at +%u (%.1f, %.1f, %.1f), its negation at +%u",
                            p * 4, f[p], f[p + 5], f[p + 14], r * 4, (k - 4) * 4, high[0], high[1], high[2], q * 4);
                        return;
                    }
            }
        }
    }
}

// one read: URTI's camera, or nothing if the buffer is not the main view (another layout, no sub-pixel jitter: a view without anti-aliasing)
bool UeRead(const uint8_t* cpu, float* f)
{
    const uint32_t P = g_ueProj.load(std::memory_order_acquire), R = g_ueRot.load(std::memory_order_relaxed), H = g_ueHigh.load(std::memory_order_relaxed),
                   N = g_ueNegHigh.load(std::memory_order_relaxed);
    alignas(16) float proj[16], rot[16], high[16], neg[8];
    if (!CamRead(cpu + P, reinterpret_cast<uint8_t*>(proj), 64))
        return false;
    g_ueReads.fetch_add(1, std::memory_order_relaxed);
    if (!UeProjection(proj))
        return false;
    if (proj[8] == 0.0f && proj[9] == 0.0f)
    {
        g_ueNoJitter.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!CamRead(cpu + R, reinterpret_cast<uint8_t*>(rot), 64) || !CamRead(cpu + H, reinterpret_cast<uint8_t*>(high), 64) || !CamRead(cpu + N, reinterpret_cast<uint8_t*>(neg), 32))
        return false;
    // the same view's axes, the position and its negation: otherwise another buffer that happens to hold a projection there
    if (!UeRotation(rot) || !UeSame3(high + 4, rot + 8, 1e-4f) || !UeSame3(high + 8, rot + 4, 1e-4f) || !UeSame3(high + 12, rot, 1e-4f) || neg[0] != -high[0] ||
        neg[1] != -high[1] || neg[2] != -high[2])
        return false;
    std::memset(f, 0, sizeof(float) * 32);
    f[0] = proj[0], f[5] = proj[5];
    // URTI: x = p00 x - jx' w (its camera looks down -z); Unreal: x = p00 x + jx w
    f[8] = -proj[8], f[9] = -proj[9], f[10] = 0.0f, f[11] = -1.0f, f[14] = proj[14];
    std::memcpy(f + 16, rot, 12), std::memcpy(f + 20, rot + 4, 12);
    f[24] = -rot[8], f[25] = -rot[9], f[26] = -rot[10];
    // high + low (low = -PreViewTranslationLow)
    f[28] = high[0] - neg[4], f[29] = high[1] - neg[5], f[30] = high[2] - neg[6], f[31] = 1.0f;
    g_ueAccepted.fetch_add(1, std::memory_order_relaxed);
    if (g_ueLogLeft.load(std::memory_order_relaxed) && g_ueLogLeft.fetch_sub(1) > 0)
        Log("URTI ue: view at present %u: buffer %p, p00 %.5f p11 %.5f jitter (%.6f, %.6f) near %.3f forward (%.4f %.4f %.4f) position (%.2f %.2f %.2f)", g_uePresent.load(),
            static_cast<const void*>(cpu), proj[0], proj[5], proj[8], proj[9], proj[14], rot[8], rot[9], rot[10], f[28], f[29], f[30]);
    return true;
}

// a constant buffer bound by the game in memory URTI did not note at its creation (another heap: Unreal Engine 5's GPU upload heap with
// resizable BAR, a custom heap; a buffer made before the engine was recognised): mapped on its first binding when the CPU can read it.
// Without it, Clair Obscur's camera was only ever read in the title screen's buffers, frozen there (the same place for four minutes of play)
std::atomic<uint64_t> g_ueLateMapped{ 0 }, g_ueUnreadable{ 0 };
bool UeMapLate(uint64_t handle)
{
    static std::mutex mutex;
    static std::unordered_set<uint64_t> refused;
    std::lock_guard<std::mutex> lock(mutex);
    if (refused.count(handle))
        return false;
    ID3D12Resource* r = reinterpret_cast<ID3D12Resource*>(handle);
    D3D12_HEAP_PROPERTIES hp = {};
    D3D12_HEAP_FLAGS hf = {};
    const D3D12_RESOURCE_DESC d = r->GetDesc();
    // (reserved resources have no heap of their own: never asked)
    bool readable = d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && SUCCEEDED(r->GetHeapProperties(&hp, &hf)) &&
                    (hp.Type == D3D12_HEAP_TYPE_UPLOAD || hp.Type == D3D12_HEAP_TYPE(5) /* GPU upload */ ||
                     (hp.Type == D3D12_HEAP_TYPE_CUSTOM && hp.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE));
    void* p = nullptr;
    if (readable && (FAILED(r->Map(0, nullptr, &p)) || !p))
        readable = false;
    if (!readable)
    {
        if (refused.size() < 65536)
            refused.insert(handle);
        g_ueUnreadable.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    {
        const uint64_t va = r->GetGPUVirtualAddress();
        std::unique_lock<std::shared_mutex> vaLock(g_camVaMutex);
        g_camByVa[va] = { r, static_cast<const uint8_t*>(p), d.Width };
        g_camVaOfRes[handle] = va;
    }
    if (g_ueLateMapped.fetch_add(1) < 6)
        Log("URTI ue: constant buffer of %llu bytes mapped when first bound (heap type %d, CPU page %d): it was not noted at its creation",
            (unsigned long long)d.Width, int(hp.Type), int(hp.CPUPageProperty));
    return true;
}

void OnUeCamPush(command_list*, shader_stage, pipeline_layout, uint32_t, const descriptor_table_update& u)
{
    if (g_engine.load(std::memory_order_relaxed) != Engine::unreal || u.type != descriptor_type::constant_buffer || !u.count)
        return;
    const buffer_range& b = *static_cast<const buffer_range*>(u.descriptors);
    if (!b.buffer.handle)
        return;
    uint64_t va = 0;
    for (int attempt = 0; attempt < 2 && !va; attempt++)
    {
        {
            std::shared_lock<std::shared_mutex> lock(g_camVaMutex);
            if (const auto it = g_camVaOfRes.find(b.buffer.handle); it != g_camVaOfRes.end())
                va = it->second + b.offset;
        }
        if (!va && (attempt || !UeMapLate(b.buffer.handle)))
            return;
    }
    // the same buffer is bound again by most passes: read once, then counted
    {
        std::lock_guard<std::mutex> lock(g_ueVaMutex);
        if (const auto it = g_ueViews.find(va); it != g_ueViews.end())
        {
            it->second.binds++;
            return;
        }
        if (g_ueNotView.count(va))
            return;
    }
    if (!g_ueProj.load(std::memory_order_acquire))
    {
        if (g_ueLearnBudget.fetch_sub(1, std::memory_order_relaxed) > 0)
            if (const uint8_t* cpu = CamCpuOfVa(va, 4096))
                UeLearn(cpu);
        return;
    }
    const uint32_t span = std::max({ g_ueProj.load(), g_ueRot.load(), g_ueHigh.load(), g_ueNegHigh.load() }) + 64;
    alignas(16) float f[32];
    const uint8_t* cpu = CamCpuOfVa(va, span);
    const bool view = cpu && UeRead(cpu, f);
    std::lock_guard<std::mutex> lock(g_ueVaMutex);
    if (!view)
    {
        if (g_ueNotView.size() < 65536)
            g_ueNotView.insert(va);
    }
    else if (g_ueViews.size() < 64)
    {
        UeView& v = g_ueViews[va];
        v.binds++;
        std::memcpy(v.f, f, sizeof(f));
    }
}

// the view most bound so far in this present: the camera of the frame being recorded now (urti_inject.inl takes it when the game's
// upscaler pass is recorded: the camera published at the present is the previous frame's)
bool UeCurrentView(float* f)
{
    std::lock_guard<std::mutex> lock(g_ueVaMutex);
    const UeView* best = nullptr;
    for (const auto& [va, v] : g_ueViews)
        if (!best || v.binds > best->binds)
            best = &v;
    if (!best)
        return false;
    std::memcpy(f, best->f, sizeof(best->f));
    return true;
}

void UeCamPresent()
{
    g_ueLearnBudget.store(64, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_ueVaMutex);
        g_ueNotView.clear();
        const UeView* best = nullptr;
        for (const auto& [va, v] : g_ueViews)
            if (!best || v.binds > best->binds)
                best = &v;
        if (best)
        {
            g_ueSecondary.fetch_add(g_ueViews.size() - 1, std::memory_order_relaxed);
            CamAccept(best->f);
        }
        g_ueViews.clear();
    }
    static uint32_t presents = 0;
    g_uePresent.store(presents + 1, std::memory_order_relaxed);
    if (presents % 6000 == 600)
        g_ueLogLeft.store(24, std::memory_order_relaxed);
    else if (presents % 6000 == 603)
        g_ueLogLeft.store(0, std::memory_order_relaxed);
    if (g_engine.load(std::memory_order_relaxed) == Engine::unreal && ++presents % 1800 == 0)
        Log("URTI ue: camera reads %llu, views %llu, secondary views set aside %llu, without jitter %llu; places %s; constant buffers mapped when first bound %llu, "
            "not readable by the CPU %llu", (unsigned long long)g_ueReads.load(), (unsigned long long)g_ueAccepted.load(), (unsigned long long)g_ueSecondary.load(),
            (unsigned long long)g_ueNoJitter.load(), g_ueProj.load() ? "learnt" : "not found yet", (unsigned long long)g_ueLateMapped.load(), (unsigned long long)g_ueUnreadable.load());
}

// a camera is read from the game's memory (fixed buffer of urti.ini camera_cb, or Unreal Engine's View uniform buffer)
bool CamReaderOn() { return g_camCbvSize != 0 || g_engine.load(std::memory_order_relaxed) == Engine::unreal; }

// Unreal Engine study (urti.ini ue_dump=1): four bursts of 90 presents, a minute apart, in which every constant buffer bound
// directly to the root is saved (first binding of each root parameter per present: the View uniform buffer holds the camera, the
// world origin, the sun, the global distance field's clipmaps); and the big textures created (3D volumes, square atlases from 2048):
// the global distance field and Lumen's surface cache. Files in ue_dump/ next to the add-on (tools/analyse/ue_dump.py)
bool g_ueDump = false;
std::mutex g_ueDumpMutex;
uint32_t g_ueDumpPresent = 0, g_ueDumpBurst = 0;
bool g_ueDumpActive = false;
std::map<std::tuple<uint32_t, uint64_t, uint32_t>, FILE*> g_ueDumpFiles;   // (kind, layout, parameter) -> file of the burst
std::set<std::tuple<uint32_t, uint64_t, uint32_t>> g_ueDumpDoneThisPresent;
std::set<std::string> g_ueTexturesSeen;
std::atomic<uint32_t> g_ueDumpPushes{ 0 }; // root constant buffer bindings in the present: few in menus

void UeDumpTexture(const resource_desc& desc)
{
    if (!g_ueDump || (desc.type != resource_type::texture_3d && !(desc.type == resource_type::texture_2d && desc.texture.width >= 2048 && desc.texture.width == desc.texture.height)))
        return;
    char key[160];
    std::snprintf(key, sizeof(key), "%s %ux%ux%u format %d mips %u usage 0x%x", desc.type == resource_type::texture_3d ? "3D" : "2D", desc.texture.width, desc.texture.height,
                  unsigned(desc.texture.depth_or_layers), int(desc.texture.format), unsigned(desc.texture.levels), unsigned(desc.usage));
    std::lock_guard<std::mutex> lock(g_ueDumpMutex);
    if (g_ueTexturesSeen.size() < 300 && g_ueTexturesSeen.insert(key).second)
        Log("URTI ue: texture %s", key);
}

void UeDumpPresent()
{
    if (!g_ueDump)
        return;
    std::lock_guard<std::mutex> lock(g_ueDumpMutex);
    // (only presents of the game itself count: a menu binds few constant buffers)
    if (g_ueDumpPushes.exchange(0) >= 500)
        g_ueDumpPresent++;
    g_ueDumpDoneThisPresent.clear();
    // bursts at 3,000, 6,000, 9,000 and 12,000 presents (about half a minute apart at 90 per second), 90 presents each
    const uint32_t at = g_ueDumpPresent % 3000;
    const bool active = g_ueDumpPresent >= 3000 && g_ueDumpBurst < 4 && at < 90;
    if (g_ueDumpActive && !active)
    {
        Log("URTI ue: burst %u done: %zu root parameters saved", g_ueDumpBurst, g_ueDumpFiles.size());
        for (auto& [k, f] : g_ueDumpFiles)
            std::fclose(f);
        g_ueDumpFiles.clear();
        g_ueDumpBurst++;
    }
    g_ueDumpActive = active;
}

void OnUeDumpPush(command_list*, shader_stage stages, pipeline_layout layout, uint32_t param, const descriptor_table_update& u)
{
    if (u.type != descriptor_type::constant_buffer || !u.count)
        return;
    g_ueDumpPushes.fetch_add(1, std::memory_order_relaxed);
    if (!g_ueDumpActive)
        return;
    const buffer_range& b = *static_cast<const buffer_range*>(u.descriptors);
    const uint32_t kind = (stages & shader_stage::all_compute) != 0 ? 1u : 0u;
    const auto key = std::make_tuple(kind, layout.handle, param);
    {
        std::lock_guard<std::mutex> lock(g_ueDumpMutex);
        if (!g_ueDumpActive || !g_ueDumpDoneThisPresent.insert(key).second || g_ueDumpDoneThisPresent.size() > 400)
            return;
    }
    uint64_t va = 0;
    {
        std::shared_lock<std::shared_mutex> lock(g_camVaMutex);
        const auto it = g_camVaOfRes.find(b.buffer.handle);
        if (it == g_camVaOfRes.end())
            return;
        va = it->second + b.offset;
    }
    // as much as the buffer holds, up to 16 KB
    uint32_t size = 0;
    const uint8_t* cpu = nullptr;
    {
        std::shared_lock<std::shared_mutex> lock(g_camVaMutex);
        auto it = g_camByVa.upper_bound(va);
        if (it == g_camByVa.begin())
            return;
        --it;
        if (va >= it->first + it->second.size)
            return;
        size = uint32_t(std::min<uint64_t>(it->first + it->second.size - va, 16384));
        if (b.size != UINT64_MAX && b.size)
            size = uint32_t(std::min<uint64_t>(size, b.size));
        cpu = it->second.ptr + (va - it->first);
    }
    alignas(16) static thread_local uint8_t buf[16384];
    if (size < 16 || !CamRead(cpu, buf, size))
        return;
    std::lock_guard<std::mutex> lock(g_ueDumpMutex);
    FILE*& f = g_ueDumpFiles[key];
    if (!f)
    {
        const std::string dir = g_dir + "\\ue_dump";
        CreateDirectoryA(dir.c_str(), nullptr);
        char name[128];
        std::snprintf(name, sizeof(name), "\\burst%u_%s_l%llx_p%u.bin", g_ueDumpBurst, kind ? "compute" : "graphics", (unsigned long long)layout.handle, param);
        f = std::fopen((dir + name).c_str(), "wb");
        if (!f)
            return;
    }
    const uint32_t header[2] = { g_ueDumpPresent, size };
    std::fwrite(header, 4, 2, f);
    std::fwrite(buf, 1, size, f);
}

void CamScanNoteResource(const resource_desc& desc, resource res)
{
    UeDumpTexture(desc);
    if (desc.type != resource_type::buffer || desc.buffer.size < 4096)
        return;
    if (desc.heap != memory_heap::upload && desc.heap != memory_heap::custom && desc.heap != memory_heap::scratch)
        return;
    void* p = nullptr;
    ID3D12Resource* r = reinterpret_cast<ID3D12Resource*>(res.handle);
    if (FAILED(r->Map(0, nullptr, &p)) || !p)
        return;
    const CamBuffer entry = { r, static_cast<const uint8_t*>(p), desc.buffer.size };
    // (always: Unreal Engine is recognised from its pipelines, after its first upload buffers were created)
    {
        const uint64_t va = r->GetGPUVirtualAddress();
        std::unique_lock<std::shared_mutex> lock(g_camVaMutex);
        g_camByVa[va] = entry;
        g_camVaOfRes[res.handle] = va;
    }
    if (g_camOn.load(std::memory_order_relaxed))
    {
        std::lock_guard<std::mutex> lock(g_camMutex);
        g_camBuffers.push_back(entry);
    }
}

// constant buffer bound directly to the root (no created view): the current source, or the search
void OnCamRootBind(command_list*, shader_stage, pipeline_layout, uint32_t param, const descriptor_table_update& u)
{
    if (u.type != descriptor_type::constant_buffer || !u.count)
        return;
    const bool searching = g_camSearching.load(std::memory_order_relaxed);
    if (!searching && g_camRootParam.load(std::memory_order_relaxed) != param)
        return;
    const buffer_range& b = *static_cast<const buffer_range*>(u.descriptors);
    uint64_t va = 0;
    {
        std::shared_lock<std::shared_mutex> lock(g_camVaMutex);
        const auto it = g_camVaOfRes.find(b.buffer.handle);
        if (it == g_camVaOfRes.end())
            return;
        va = it->second + b.offset;
    }
    if (g_camRootParam.load(std::memory_order_relaxed) == param)
        if (const uint8_t* cpu = CamCpuOfVa(va, 512))
            CamProbeCpu(cpu);
    if (searching)
    {
        const uint32_t size = b.size == UINT64_MAX ? 1024u : uint32_t(std::min<uint64_t>(b.size, 4096));
        if (const uint8_t* cpu = CamCpuOfVa(va, size))
            CamSearchMemory(cpu, size, true, param);
    }
}

void OnCamDestroyResource(device*, resource res)
{
    std::unique_lock<std::shared_mutex> lock(g_camVaMutex);
    if (const auto it = g_camVaOfRes.find(res.handle); it != g_camVaOfRes.end())
    {
        if (const auto b = g_camByVa.find(it->second); b != g_camByVa.end() && reinterpret_cast<uint64_t>(b->second.res) == res.handle)
            g_camByVa.erase(b);
        g_camVaOfRes.erase(it);
    }
}

void OnCamPush(command_list*, shader_stage stages, pipeline_layout layout, uint32_t param, const descriptor_table_update& u)
{
    if (u.type != descriptor_type::constant_buffer || !u.count)
        return;
    g_camRootBinds.fetch_add(1, std::memory_order_relaxed);
    const buffer_range& b = *static_cast<const buffer_range*>(u.descriptors);
    const uint32_t kind = (stages & shader_stage::all_compute) != 0 ? 1u : 0u;
    std::lock_guard<std::mutex> lock(g_camMutex);
    g_camBindings[{ b.buffer.handle, b.offset }] = { param, kind, layout.handle };
}

bool OnCamUpdate(device*, uint32_t count, const descriptor_table_update* updates)
{
    for (uint32_t i = 0; i < count; i++)
        if (updates[i].type == descriptor_type::constant_buffer && updates[i].count)
        {
            g_camViews.fetch_add(updates[i].count, std::memory_order_relaxed);
            const buffer_range* b = static_cast<const buffer_range*>(updates[i].descriptors);
            std::lock_guard<std::mutex> lock(g_camMutex);
            for (uint32_t k = 0; k < updates[i].count; k++)
                g_camBindings[{ b[k].buffer.handle, b[k].offset }] = { 0, 2, 0 };
        }
    return false;
}

void OnCamTables(command_list*, shader_stage, pipeline_layout, uint32_t, uint32_t count, const descriptor_table*, uint32_t, const uint32_t*)
{
    g_camTableBinds.fetch_add(count, std::memory_order_relaxed);
}

// 0: nothing; 1: view-projection; 2: view; 3: projection. r: the four rows, each of four numbers
int CamClassify(const float r[4][4], float& p00, float& p11)
{
    const float n0 = CamDot(r[0], r[0]), n1 = CamDot(r[1], r[1]), n2 = CamDot(r[2], r[2]), n3 = CamDot(r[3], r[3]);
    if (!(n0 < 100.0f) || !(n1 < 100.0f) || !(n3 < 100.0f))
        return 0;
    // view-projection: fourth row = camera axis (norm 1), first two orthogonal, with the screen's aspect ratio
    if (std::fabs(n3 - 1.0f) < 0.02f && n0 > 0.09f && n1 > 0.09f)
    {
        const float l0 = std::sqrt(n0), l1 = std::sqrt(n1), ratio = l1 / l0;
        if (ratio > 1.5f && ratio < 2.0f && std::fabs(CamDot(r[0], r[1])) < 0.02f * l0 * l1 && std::fabs(CamDot(r[0], r[3])) < 0.02f * l0 &&
            std::fabs(CamDot(r[1], r[3])) < 0.02f * l1 && std::fabs(r[3][0]) < 0.9999f && std::fabs(r[3][1]) < 0.9999f && std::fabs(r[3][2]) < 0.9999f)
        {
            p00 = l0, p11 = l1;
            return 1;
        }
    }
    // view: pure rotation, axes not aligned, no roll (one component of the first row zero)
    if (std::fabs(n0 - 1.0f) < 0.004f && std::fabs(n1 - 1.0f) < 0.004f && std::fabs(n2 - 1.0f) < 0.004f && std::fabs(CamDot(r[0], r[1])) < 0.002f &&
        std::fabs(CamDot(r[0], r[2])) < 0.002f && std::fabs(CamDot(r[1], r[2])) < 0.002f)
    {
        float big = 0;
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++)
                big = std::max(big, std::fabs(r[i][j]));
        const float small0 = std::min({ std::fabs(r[0][0]), std::fabs(r[0][1]), std::fabs(r[0][2]) });
        if (big < 0.999f && small0 < 0.01f)
            return 2;
    }
    // projection only: diagonal, the screen's aspect ratio, 1 or -1 in the last row
    if (r[0][0] > 0.3f && r[1][1] > 0.3f && r[1][1] / r[0][0] > 1.5f && r[1][1] / r[0][0] < 2.0f && std::fabs(r[0][1]) < 1e-5f && std::fabs(r[1][0]) < 1e-5f &&
        std::fabs(r[0][3]) < 1e-5f && std::fabs(r[1][3]) < 1e-5f && std::fabs(std::fabs(r[3][2]) - 1.0f) < 1e-4f && std::fabs(r[3][3]) < 1e-4f)
    {
        p00 = r[0][0], p11 = r[1][1];
        return 3;
    }
    return 0;
}

void CamScanThread(uint32_t index, uint32_t present)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    std::vector<CamBuffer> buffers;
    {
        std::lock_guard<std::mutex> lock(g_camMutex);
        buffers = g_camBuffers;
    }
    const DWORD t0 = GetTickCount();
    constexpr size_t kChunk = 1u << 20;
    void* raw = _aligned_malloc(kChunk + 64, 64);
    uint8_t* chunk = static_cast<uint8_t*>(raw);
    uint64_t total = 0;
    uint32_t found[4] = {}, logged = 0;
    for (size_t bi = 0; bi < buffers.size(); bi++)
    {
        const CamBuffer& b = buffers[bi];
        total += b.size;
        for (uint64_t off = 0; off < b.size; off += kChunk)
        {
            const size_t n = size_t(std::min<uint64_t>(kChunk + 64, b.size - off)) & ~size_t(15);
            if (n < 64 || !CamRead(b.ptr + off, chunk, n))
                continue;
            for (size_t i = 0; i + 64 <= n; i += 16)
            {
                const float* m = reinterpret_cast<const float*>(chunk + i);
                for (int layout = 0; layout < 2; layout++)
                {
                    float r[4][4];
                    for (int a = 0; a < 4; a++)
                        for (int c = 0; c < 4; c++)
                            r[a][c] = layout == 0 ? m[a * 4 + c] : m[c * 4 + a];
                    float p00 = 0, p11 = 0;
                    const int kind = CamClassify(r, p00, p11);
                    if (!kind)
                        continue;
                    found[kind]++;
                    if (logged >= 160)
                        continue;
                    logged++;
                    long param = -1, kindB = -1;
                    int64_t dist = -1;
                    {
                        std::lock_guard<std::mutex> lock(g_camMutex);
                        auto it = g_camBindings.upper_bound({ uint64_t(reinterpret_cast<uintptr_t>(b.res)), off + i });
                        if (it != g_camBindings.begin())
                        {
                            --it;
                            if (it->first.first == uint64_t(reinterpret_cast<uintptr_t>(b.res)) && off + i - it->first.second < 65536)
                                param = long(it->second.param), kindB = long(it->second.kind), dist = int64_t(off + i - it->first.second);
                        }
                    }
                    Log("CAMSCAN %u pres=%u %s rang=%d tampon=%zu (%.0f Mo) pos=0x%llx lien=%ld/%ld+%lld p00=%.4f p11=%.4f champ=%.1f | %.4f %.4f %.4f %.3f | %.4f %.4f %.4f %.3f | %.4f %.4f %.4f %.3f | %.4f %.4f %.4f %.3f",
                        index, present, kind == 1 ? "VP" : kind == 2 ? "VUE" : "PROJ", layout, bi, b.size / 1048576.0, (unsigned long long)(off + i), kindB, param, (long long)dist,
                        p00, p11, p11 > 0 ? 2.0 * std::atan(1.0 / p11) * 57.29578 : 0.0, r[0][0], r[0][1], r[0][2], r[0][3], r[1][0], r[1][1], r[1][2], r[1][3], r[2][0], r[2][1], r[2][2],
                        r[2][3], r[3][0], r[3][1], r[3][2], r[3][3]);
                }
            }
        }
    }
    _aligned_free(raw);
    size_t bindings;
    {
        std::lock_guard<std::mutex> lock(g_camMutex);
        bindings = g_camBindings.size();
        g_camBindings.clear();
    }
    Log("CAMSCAN %u done: %zu buffers, %.0f MB, %.1f s; VP %u, VIEW %u, PROJ %u; bindings recorded %zu; since the start: root %llu, tables %llu, created views %llu", index, buffers.size(),
        total / 1048576.0, (GetTickCount() - t0) / 1000.0, found[1], found[2], found[3], bindings, (unsigned long long)g_camRootBinds.load(), (unsigned long long)g_camTableBinds.load(),
        (unsigned long long)g_camViews.load());
    g_camBusy.store(false);
}

void CamScanPresent()
{
    UeDumpPresent();
    UeCamPresent();
    if (g_camCbvSize)
    {
        const uint32_t now = g_camPresentIndex.fetch_add(1, std::memory_order_relaxed) + 1;
        const bool lost = now - g_camLastAccept.load(std::memory_order_relaxed) > 90;
        if (lost != g_camSearching.load(std::memory_order_relaxed))
        {
            Log("URTI: game camera %s", lost ? "lost: searching for another view" : "read again");
            g_camSearching.store(lost, std::memory_order_relaxed);
        }
        // (few: in menus too, the camera is "lost", and the menu runs at 300 frames per second)
        g_camSearchBudget.store(512 * 1024, std::memory_order_relaxed);
        // source adopted by the search: more than six cameras per present, that is not a camera
        {
            std::lock_guard<std::mutex> lock(g_camSearchMutex);
            if (std::get<1>(g_camAdopted) && now - g_camCheckPresent >= 60)
            {
                const uint32_t serial = g_camSerial.load(std::memory_order_relaxed);
                const uint32_t jumps = g_camCheckJumps.exchange(0, std::memory_order_relaxed);
                if (serial - g_camCheckSerial > (now - g_camCheckPresent) * 6 || jumps > 3)
                {
                    Log("URTI: camera source discarded (%u values, %u jumps in %u presents): buffer %u, +%u and +%u", serial - g_camCheckSerial, jumps, now - g_camCheckPresent, std::get<1>(g_camAdopted),
                        std::get<2>(g_camAdopted), std::get<3>(g_camAdopted));
                    g_camRejected.insert(g_camAdopted);
                    g_camAdopted = {};
                    g_camSizeNow.store(0, std::memory_order_relaxed), g_camRootParam.store(~0u, std::memory_order_relaxed);
                    g_camLastAccept.store(now - 1000, std::memory_order_relaxed);
                }
                g_camCheckSerial = serial, g_camCheckPresent = now;
            }
        }
        // search summary, to understand whether it finds nothing
        if (lost && now % 600 == 0)
        {
            std::lock_guard<std::mutex> lock(g_camSearchMutex);
            char text[400] = "";
            size_t n = 0;
            for (const auto& [key, c] : g_camProjOnly)
                if (n < sizeof(text) - 48)
                    n += std::snprintf(text + n, sizeof(text) - n, " %u+%u:%u", key.first, key.second, c);
            Log("URTI: camera search: %llu views read; projections without a matrix (size+place:times)%s; %zu candidates", (unsigned long long)g_camSearchViews.load(), text, g_camCandidates.size());
            g_camProjOnly.clear();
            // the most frequent
            std::vector<std::pair<uint32_t, const decltype(g_camCandidates)::value_type*>> top;
            for (const auto& e : g_camCandidates)
                top.push_back({ e.second.presents, &e });
            std::sort(top.begin(), top.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
            uint32_t shown = 0, shownRoot = 0;
            for (size_t k = 0; k < top.size(); k++)
            {
                const auto& [key, c] = *top[k].second;
                uint32_t& quota = std::get<0>(key) ? shownRoot : shown;
                if (quota >= 8)
                    continue;
                quota++;
                Log("URTI: candidate %s %u, +%u and +%u, shape %u: %u times, %u presents out of %u, %u values, %u jumps", std::get<0>(key) ? "root" : "views", std::get<1>(key), std::get<2>(key), std::get<3>(key),
                    std::get<4>(key), c.count, c.presents, now - c.firstPresent + 1, c.valueChanges, c.jumps);
            }
        }
    }
    if (!g_camOn.load(std::memory_order_relaxed))
        return;
    const uint32_t p = g_camPresents.fetch_add(1, std::memory_order_relaxed);
    if (p % 1200 != 1199 || g_camBusy.exchange(true))
        return;
    std::thread(CamScanThread, g_camScanIndex.fetch_add(1), p).detach();
}

void CamScanRegister()
{
    // the reader: setting read here, the game's upload buffers are created from its start
    std::ifstream ini(g_dir + "\\urti.ini");
    for (std::string line; std::getline(ini, line);)
    {
        if (line.rfind("camera_cb=", 0) == 0)
            g_camCbvSize = uint32_t(std::strtoul(line.c_str() + 10, nullptr, 10));
        if (line.rfind("ue_dump=", 0) == 0)
            g_ueDump = std::atoi(line.c_str() + 8) != 0;
    }
    // upload buffers known by their GPU address (the readers), Unreal Engine's camera (checked only once the engine is recognised)
    reshade::register_event<reshade::addon_event::destroy_resource>(OnCamDestroyResource);
    reshade::register_event<reshade::addon_event::push_descriptors>(OnUeCamPush);
    if (g_ueDump)
    {
        reshade::register_event<reshade::addon_event::push_descriptors>(OnUeDumpPush);
        Log("URTI ue: Unreal Engine study on (constant buffers in four bursts, big textures)");
    }
    g_camSizeNow.store(g_camCbvSize);
    if (g_camCbvSize)
    {
        reshade::register_event<reshade::addon_event::push_descriptors>(OnCamRootBind);
        Log("URTI: the game's camera read from its %u-byte buffers", g_camCbvSize);
    }
    if (GetFileAttributesA((g_dir + "\\urti_camscan").c_str()) == INVALID_FILE_ATTRIBUTES)
        return;
    g_camOn.store(true);
    reshade::register_event<reshade::addon_event::push_descriptors>(OnCamPush);
    reshade::register_event<reshade::addon_event::update_descriptor_tables>(OnCamUpdate);
    reshade::register_event<reshade::addon_event::bind_descriptor_tables>(OnCamTables);
    Log("CAMSCAN: search for the game's camera active");
}
