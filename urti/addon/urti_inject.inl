// URTI: work of its own inside the game's frame, just before its temporal upscaler (TSR, DLSS, FSR, XeSS).
//
// Unreal Engine (Dawnwalker, frame map of 2026-11-29): the scene's colour is finished, translucency included, when a list holding only
// barriers makes it readable together with the depth and the motion vectors, while the upscaler's display-sized output becomes
// writable. Unreal Engine records its barriers in lists of their own: URTI's list is submitted on the game's queue just before that one
// (its submission split in two). Nothing of the game's state is touched (state does not carry from one list to the next), the colour is
// still a render target there, and whatever URTI adds goes through the upscaler, the tonemapping and the user interface like the game's own
// light: no interface in the reflections, the upscaler's temporal accumulation over URTI's noise, frame generation on a finished image.
// Checked in game on 2026-11-29 (inject_test=1): the tint went through DLSS, the user interface stayed untouched.
//
// Recognised in each list as it is recorded (barrier): a display-sized texture becoming unordered access, with in the same call a
// render-sized colour (R11G11B10 or R16G16B16A16 float) going from render target to shader resource, and the render-sized motion vectors
// (R16G16 float) becoming readable. First such list of each present only.
//
// urti.ini inject_test=1: the left half of that colour tinted red (inject_test.hlsl), to check the place.
// urti.ini inject=1: URTI's composite there (inject_composite.hlsl) instead of on the presented image: the colour and the motion vectors are
// copied, URTI's last computation (published by urti_live.inl into g_injIn) is brought onto this frame and applied in the scene's light.
// inject_mv=sx,sy: motion vector scale to pixels (default 1,1: previous position = pixel + vector).

#include "inject_test_vs.h"      // g_inject_vs
#include "inject_test_ps.h"      // g_inject_ps
#include "inject_composite_ps.h" // g_inject_composite_ps
#include "world_update_cs.h"     // g_world_update_cs

uint32_t g_injMode = 0; // 0 off, 1 test, 2 composite
float g_injMvScale[2] = { 1.0f, 1.0f };
uint32_t g_injFlags = 0; // inject_flags=: 8 surface cache colours in reflections, 16 URTI's layers only (red mask, green reflection weight, blue bounce)
float g_injOcclusion = 0.0f, g_injRefl = 0.0f; // (URTI's own rays: they see Unreal's characters only, and their shadows jumped) // inject_occlusion=, inject_refl=: multipliers of the shadow / occlusion and of the reflections
float g_injDarkMax = 0.5f;                      // inject_dark_max=: the most light the shadow / occlusion may remove
float g_injAo = 0.7f, g_injAoRadius = 1.0f, g_injAoFade[2] = { 10.0f, 35.0f }; // inject_ao=, inject_ao_radius= (m), inject_ao_fade=start,end (m): occlusion from the depth
float g_injSsr = 1.0f, g_injRoughMax = 0.5f; // inject_ssr=, inject_rough_max=: reflections traced in the depth (strength, roughest surface reflecting)
float g_injEnv = 0.8f, g_injEnvDist = 25.0f; // inject_env=, inject_env_dist= (m): the environment probe (strength of its reflections, 0 off; pixels further than this fill it)
float g_injGi = 0.5f, g_injGiRadius = 3.0f, g_injAoBounce = 1.0f; // inject_gi=, inject_gi_radius= (m), inject_ao_bounce=: light bounce, coloured occlusion
std::atomic<uint64_t> g_injGiUsed{ 0 };
// each effect on or off (URTI's menu, urti.ini inject_ao_on= ...), its strength kept
struct InjSwitches
{
    // (the environment probe off by default: cells filled from a frame that was not the game's view kept wrong colours, metal windows
    // facing the camera reflected them red and green)
    bool ao = true, aoBounce = true, gi = true, ssr = true, env = false;
} g_injSw;
inline float InjAo() { return g_injSw.ao ? g_injAo : 0.0f; }
inline float InjAoBounce() { return g_injSw.ao && g_injSw.aoBounce ? g_injAoBounce : 0.0f; }
inline float InjGi() { return g_injSw.gi ? g_injGi : 0.0f; }
inline float InjSsr() { return g_injSw.ssr ? g_injSsr : 0.0f; }
inline float InjEnv() { return g_injSw.ssr && g_injSw.env ? g_injEnv : 0.0f; }
FILETIME g_injIniSeen = {};
// the light bounce's counts over 300 frames (one pixel in 61): rays meeting a surface, colour, bounce, pixels; shown in the menu
uint64_t g_injGiSums[4] = {};
float g_injGiStats[3] = {}; // last: share of rays meeting a surface, mean colour, mean bounce
float g_injReflStats[3] = {};
float g_injGiMean[3] = {}; // the frame's mean bounce, averaged over frames // last: smooth enough %, reflection found %, from the probe %
float g_injWet = 0.0f;                        // inject_wet=: 0 dry, 1 soaked (surfaces facing up smoother, as after rain)
bool g_injWorld = false;                      // inject_world=1: the world map (world_update.hlsl), reflections the screen misses traced in it
// inject_light=1 (default): only what the injected composite uses (G-buffer copies, the passes from the depth, the world map); URTI's
// replayed draws and its own ray traced computation, unused with Unreal Engine 5 (its rays see the characters only), are skipped: 3 to 5 ms and
// the game's frame time with them (its swings made the shadows and reflections jump)
bool g_injLight = true;
inline bool InjLightActive() { return g_injMode == 2 && g_injLight; }
bool g_injHistory = true;                     // inject_history=0: no history of URTI's own (each frame alone, the upscaler averages)
bool g_injFrameCam = false;                   // inject_frame_cam=1: the frame's own camera for the occlusion and reflections too (test)
float g_injWorldDist = 150.0f;                // inject_world_dist=: surfaces written up to this distance (m)
std::atomic<uint64_t> g_injWorldUpdates{ 0 };
bool g_injOff = false;                        // inject_off=1: URTI's composite skipped (copies go on): before / after comparison
// the player's switch: ReShade's effects on, the URTI technique ticked, the "URTI" box of its menu (Ctrl+F7 too); set by urti_live.inl
std::atomic<bool> g_injUserOn{ true };
// present of the injection before this one: URTI's computation is used only if published since (that is, the previous game frame's).
// After a pause (Alt+Tab, loading) the computation can fall one frame behind: brought back by one frame of motion only, its mask
// was shifted
uint32_t g_injLastPresent = 0;
std::atomic<uint64_t> g_injStale{ 0 };
// why the passes from the depth ran or not (counted per injection with the composite on)
std::atomic<uint64_t> g_injDepthUsed{ 0 }, g_injSsrUsed{ 0 }, g_injNoDepthMark{ 0 }, g_injNoCam{ 0 }, g_injDepthSize{ 0 }, g_injNoMaterial{ 0 }, g_injNoNormals{ 0 },
    g_injGbufSize{ 0 };
// These five are read again while the game runs (urti.ini checked every 60 presents): tuned on a still image, without restarting
std::mutex g_injMutex;
struct InjMark
{
    uint64_t colour = 0, motion = 0, depth = 0;
    D3D12_RESOURCE_STATES motionState = D3D12_RESOURCE_STATE_COMMON, depthState = D3D12_RESOURCE_STATE_COMMON; // (depth: its depth plane's, the first one listed)
    // the image's state where URTI's list runs (just before the game's list with this barrier): a render target, unless it was made readable
    // in an earlier list
    D3D12_RESOURCE_STATES colourState = D3D12_RESOURCE_STATE_RENDER_TARGET;
    // the camera of this frame (Unreal Engine: the view most bound while the frame is recorded; the one published at the present is the
    // previous frame's: one frame of motion off, the world map smeared)
    float cam[32] = {};
    bool hasCam = false;
};
std::unordered_map<uint64_t, InjMark> g_injMarks; // native list -> what its barriers announce
// what a list's earlier barriers made readable (render-sized motion vectors, depth): some games hand them to their upscaler in another
// barrier than the colour's (Stellar Blade, Unreal Engine 4)
struct InjSeen
{
    uint64_t motion = 0, depth = 0, colour = 0; // (colour: the last render-sized image finished as a render target in this list)
    D3D12_RESOURCE_STATES motionState = D3D12_RESOURCE_STATE_COMMON, depthState = D3D12_RESOURCE_STATE_COMMON;
    bool composited = false; // (URTI's composite already recorded in this list since its reset)
};
std::unordered_map<uint64_t, InjSeen> g_injSeen;
// one composite per frame of the game. Stellar Blade (frame generation on): six real frames in ten had two, at the upscaler's barrier and
// again at a later output barrier of the same frame; the occlusion was laid twice and URTI's history moved twice, on those frames only:
// the effect jumped. A second one is refused in a list that already has one, or recorded sooner than half a present's interval after
// the last (two real frames are at least a present apart, frame generation or not)
std::chrono::steady_clock::time_point g_injClaimAt{};
double g_injPresentMs = 0.0; // (presents' interval, averaged)
std::atomic<uint64_t> g_injSecondList{ 0 }, g_injSecondTime{ 0 }, g_injSecondAtMark{ 0 };

// (g_injMutex held)
bool InjClaim(uint64_t list)
{
    InjSeen& s = g_injSeen[list];
    if (s.composited)
    {
        g_injSecondList++;
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(now - g_injClaimAt).count();
    if (g_injPresentMs > 0.0 && ms < 0.5 * g_injPresentMs)
    {
        g_injSecondTime++;
        return false;
    }
    g_injClaimAt = now;
    s.composited = true;
    return true;
}
// the upscaler's own programs (DLSS, FSR, XeSS: pipelines created from their libraries), and the last render-sized image, depth and motion
// vectors made readable in the frame, with their current state: URTI then goes into the game's list itself, just before the upscaler's
// first pass, whatever barriers the game prepared it with (Clair Obscur)
std::unordered_set<uint64_t> g_injUpscalerPsos;
struct InjLast
{
    uint64_t colour = 0, depth = 0, motion = 0;
    D3D12_RESOURCE_STATES colourState = D3D12_RESOURCE_STATE_COMMON, depthState = D3D12_RESOURCE_STATE_COMMON, motionState = D3D12_RESOURCE_STATE_COMMON;
    uint32_t colourPresent = 0;
    // the last render-sized image a compute pass writes (made an unordered access view, not yet left): Clair Obscur's upscaler input, written
    // by the pass laying its translucency over the scene, read by DLSS in that state
    uint64_t written = 0;
    uint32_t writtenPresent = 0;
    // the same, drawn first as a render target (Clair Obscur's upscaler input: drawn, then the translucency laid over it by a compute pass).
    // Preferred: an image only ever written by compute passes is some other one of the game's
    uint64_t writtenDrawn = 0;
    uint32_t writtenDrawnPresent = 0;
    bool colourUsed = false; // (this colour already given URTI's composite: one frame, once)
    uint32_t depthPresent = 0, motionPresent = 0;
} g_injLast;
// the upscaler's outputs and inputs seen in barriers holding both (Unreal pools its images: a few of each). A later barrier with one of
// these outputs alone is that upscaler's, on a frame whose input was made readable before it, in another list (Stellar Blade: about one
// real frame in three; URTI missed them and the effect came and went)
uint64_t g_injKnownOut[4] = {}, g_injKnownIn[8] = {};
// URTI's composite inside the game's list at its upscaler's barrier (in place of a list of URTI's before the game's: there the image was
// not drawn yet when the game drew it in that same list), at its output's barrier alone, and outputs alone with no fresh input to take
std::atomic<uint64_t> g_injAtMark{ 0 }, g_injAtOutput{ 0 }, g_injOutputStale{ 0 }, g_injAtMarkFailed{ 0 };

void InjKnow(uint64_t* a, int n, uint64_t h)
{
    for (int i = 0; i < n; i++)
        if (a[i] == h)
            return;
    std::memmove(a + 1, a, sizeof(uint64_t) * (n - 1));
    a[0] = h;
}

bool InjKnown(const uint64_t* a, int n, uint64_t h)
{
    for (int i = 0; h && i < n; i++)
        if (a[i] == h)
            return true;
    return false;
}
uint32_t g_injInListPresent = ~0u, g_injBarrierPresent = 0;
std::atomic<uint64_t> g_injInList{ 0 }, g_injInListNoColour{ 0 }, g_injInListCompute{ 0 };
// the game's state in each of its lists (pipeline, graphics root signature and arguments, targets, viewports, scissors, topology): put back
// exactly after URTI records inside a game's list. Recorded at a barrier without it, Unreal's next pass ran with URTI's pipeline (Clair
// Obscur: Streamline, which follows the list's state to restore it after DLSS, restored URTI's; the GPU went down, 2026-12-01). Tracked only
// while the injection inside the game's lists is in use (the barrier shape found nothing for 120 presents), from a list's reset
struct InjRootArg
{
    uint8_t kind = 0; // 0 none, 1 constants, 2 a root descriptor, 3 a descriptor table
    descriptor_type type = descriptor_type::sampler;
    uint64_t mask = 0;
    uint8_t desc[24] = {};
    uint64_t table = 0;
    std::vector<uint32_t> consts;
};
struct InjListState
{
    bool valid = false;
    uint64_t pso = 0, gfxLayout = 0;
    InjRootArg args[64];
    bool rtSet = false;
    uint32_t rtCount = 0;
    resource_view rtv[8] = {}, dsv = { 0 };
    uint32_t vpCount = 0, scCount = 0, topology = 0;
    viewport vp[16] = {};
    rect sc[16] = {};
};
std::mutex g_injStatesMutex;
std::unordered_map<uint64_t, std::unique_ptr<InjListState>> g_injStates; // (never erased: a list's object is reused after each reset)
std::atomic<uint64_t> g_injStateUnknown{ 0 };
// frames whose upscaler input was finished in one barrier and its output made writable in a later one of the same list (no barrier with both:
// Stellar Blade, one real frame in four, the effect came and went): URTI recorded inside that list, at the output's barrier
std::atomic<uint64_t> g_injSplit{ 0 };
std::atomic<uint64_t> g_injFromEarlier{ 0 }, g_injOwnMotion{ 0 }, g_injOtherPass{ 0 }, g_injGbufOld{ 0 }, g_injColourEarlier{ 0 };
// adaptation to the game, measured in it: which motion and which normals are the more exact (urti.ini inject_motion_src=, inject_normal_src=:
// 0 measured, 1 the game's, 2 URTI's own)
int g_injMotionSrc = 0, g_injNormalSrc = 0;
bool g_injUseOwnMotion = false, g_injDepthNormals = false, g_injGameMvSeen = false;
uint64_t g_injOwnMvSum = 0, g_injNormalSums[2] = {};
float g_injMotionGaps[2] = { -1.0f, -1.0f }, g_injNormalAgree = -1.0f; // last measures: the game's best convention, the camera's own; the normals' agreement
std::atomic<uint32_t> g_injScreenW{ 0 }, g_injScreenH{ 0 }, g_injPresent{ 0 };
uint32_t g_injDonePresent = ~0u;
std::atomic<uint64_t> g_injMarked{ 0 }, g_injDone{ 0 }, g_injBusy{ 0 }, g_injRefused{ 0 }, g_injComposited{ 0 }, g_injNoInput{ 0 };
std::mutex g_injGpuMutex; // URTI's list and its allocators

// URTI's last computation, published by urti_live.inl (buffers left in the shader resource state)
struct InjInputs
{
    ComPtr<ID3D12Resource> mask, refl, bounce, albedo;
    uint64_t maskBytes = 0, reflBytes = 0, bounceBytes = 0, albedoBytes = 0;
    uint32_t maskWidth = 0, maskHeight = 0, maskPitch = 0, albedoPitch = 0;
    bool hasRefl = false, hasBounce = false;
    float occlusion = 0, reflStrength = 0, bounceStrength = 0;
    uint32_t present = 0; // present of the publication (0: never)
    // G-buffer copies made inside the game's frame (urti_live.inl, LiveCopyGbuffer), resting in the copy destination state: at the injection
    // they already hold this frame's material (GBufferB) and normals (GBufferA)
    ComPtr<ID3D12Resource> material, gnormal;
    uint32_t matPitch = 0, matWidth = 0, matHeight = 0, gnPitch = 0, gnWidth = 0, gnHeight = 0;
    // and the surfaces' own colour (GBufferC), light mode only (the full computation reads the same buffer on its own queue)
    ComPtr<ID3D12Resource> gbAlbedo;
    uint32_t gbAlbPitch = 0, gbAlbWidth = 0, gbAlbHeight = 0;
    bool gbAlbBgra = false;
    bool menuRefl = true;
} g_injIn;
std::mutex g_injInMutex;

// the ring of URTI's lists: 8 (with 3, a GPU three injections behind made a frame go without the composite: the effect blinked)
constexpr uint32_t kInjRing = 8;

struct InjGpu
{
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> rs, rsComposite;
    std::map<DXGI_FORMAT, ComPtr<ID3D12PipelineState>> pso, psoComposite;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    // URTI's own image to draw into when the game's cannot be (made for compute passes only), copied back after
    ComPtr<ID3D12Resource> drawTarget;
    D3D12_RESOURCE_DESC drawTargetDesc = {};
    D3D12_RESOURCE_STATES drawTargetState = D3D12_RESOURCE_STATE_COPY_DEST;
    ComPtr<ID3D12CommandAllocator> alloc[kInjRing];
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    uint64_t fenceValue = 0, allocDone[kInjRing] = {};
    uint32_t next = 0;
    bool failed = false;
    // copies of the colour (two: this frame's and the previous one's) and of the motion vectors
    ComPtr<ID3D12Resource> colour[2], motion;
    D3D12_RESOURCE_STATES colourState[2] = { D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_DEST }, motionState = D3D12_RESOURCE_STATE_COPY_DEST;
    uint64_t colourBytes = 0, motionBytes = 0;
    uint32_t motionPitch = 0, motionW = 0, motionH = 0, motionPresent = 0; // last copy of the motion vectors
    ComPtr<ID3D12Resource> depth; // this frame's depth plane
    D3D12_RESOURCE_STATES depthStateOwn = D3D12_RESOURCE_STATE_COPY_DEST;
    uint64_t depthBytes = 0;
    uint32_t frameIndex = 0;
    uint32_t colourW = 0, colourH = 0, cur = 0;
    bool prevValid = false;
    ComPtr<ID3D12Resource> mvCheck, mvZeros, mvReadback[kInjRing], constants[kInjRing];
    // the world map: 3 x 128^3 cells of 8 bytes, its pass and constants
    ComPtr<ID3D12RootSignature> rsWorld;
    ComPtr<ID3D12PipelineState> psoWorld;
    ComPtr<ID3D12Resource> world, worldConstants[kInjRing];
    GameCamera prevCam; // the camera of the previous composite (the camera's own motion, when the game gives no motion vectors)
    ComPtr<ID3D12Resource> envZero; // zeros copied into it once (cells never written by any frame stay "never seen")
    ComPtr<ID3D12Resource> env; // the environment probe (inject_composite.hlsl): 256 x 128 cells of 8 bytes, always in the unordered access state
    bool worldFailed = false;
    // URTI's own history (inject_composite.hlsl): 16 bytes per pixel, two, written in turn
    ComPtr<ID3D12Resource> hist[2];
    D3D12_RESOURCE_STATES histState[2] = { D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
    uint64_t histBytes = 0;
    uint32_t histCur = 0;
    bool histWritten = false; // the other one was written by the previous injection, at this size
    bool mvReadbackFull[kInjRing] = {};
    uint64_t mvSums[6] = {}; // accumulated over the frames where the camera moves
    uint64_t ssrSums[8] = {};
    uint32_t ssrFrames = 0;
    uint32_t mvFrames = 0;
} g_inj;
bool g_injMvFromIni = false; // inject_mv= given: no automatic choice

bool InjColourFormat(format f) { return f == format::r11g11b10_float || f == format::r16g16b16a16_float || f == format::r16g16b16a16_typeless; }

// ReShade's resource usage values are Direct3D 12's states, except "general"
D3D12_RESOURCE_STATES InjState(resource_usage u)
{
    return u == resource_usage::general ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATES(uint32_t(u) & 0x7FFFFFFF);
}

ID3D12CommandList* InjRecord(const InjMark& mark, ID3D12GraphicsCommandList* into = nullptr);
InjListState* InjStateFor(command_list* cmd);
void InjRestore(command_list* cmd, ID3D12GraphicsCommandList* l, const InjListState& s);

// ---------------------------------------------------------------------------------------------------------------------------------------
// DLSS itself: the game's call into NVIDIA's NGX (_nvngx.dll, NVSDK_NGX_D3D12_EvaluateFeature) intercepted. Its parameters name the
// upscaler's input colour, depth, motion vectors and output, and the call is made on the game's list exactly where DLSS runs: URTI's
// composite recorded there, every frame, whatever barriers the game prepared it with (Stellar Blade: its barriers showed the place on
// two real frames in three only, the effect came and went; frame generation on or off). DLSS's own commands are not seen through ReShade
// (NGX records them itself): the call reaches ReShade's view of the list through a barrier of URTI's own, on a buffer of its own, issued
// on that list just before DLSS; URTI records at that barrier (InjBarrier), then DLSS runs
struct ID3D11Resource;
struct NgxParameter // (NVIDIA's NVSDK_NGX_Parameter, declared as its header does: the same table of virtual functions)
{
    virtual void Set(const char*, unsigned long long) = 0;
    virtual void Set(const char*, float) = 0;
    virtual void Set(const char*, double) = 0;
    virtual void Set(const char*, unsigned int) = 0;
    virtual void Set(const char*, int) = 0;
    virtual void Set(const char*, ID3D11Resource*) = 0;
    virtual void Set(const char*, ID3D12Resource*) = 0;
    virtual void Set(const char*, void*) = 0;
    virtual int Get(const char*, unsigned long long*) const = 0;
    virtual int Get(const char*, float*) const = 0;
    virtual int Get(const char*, double*) const = 0;
    virtual int Get(const char*, unsigned int*) const = 0;
    virtual int Get(const char*, int*) const = 0;
    virtual int Get(const char*, ID3D11Resource**) const = 0;
    virtual int Get(const char*, ID3D12Resource**) const = 0;
    virtual int Get(const char*, void**) const = 0;
    virtual void Reset() = 0;
};
using PFN_NgxEvaluate = int(__cdecl*)(ID3D12GraphicsCommandList*, const void*, const void*, void*);
PFN_NgxEvaluate g_ngxEvaluate = nullptr; // (the original, through its copied first instructions)
bool g_ngxHooked = false, g_ngxFailed = false;
ID3D12Resource* g_ngxSentinel = nullptr; // URTI's buffer: its barrier is the call's sign
std::mutex g_ngxMutex;
std::atomic<uint32_t> g_injNgxPresent{ 0 }; // the last present with URTI's composite at DLSS's call
std::atomic<uint64_t> g_ngxCalls{ 0 }, g_ngxTaken{ 0 }, g_ngxOther{ 0 }, g_ngxUnseen{ 0 }, g_ngxNoState{ 0 }, g_injAtNgx{ 0 };
// the call being made on this thread (set while URTI's barrier goes through ReShade)
struct NgxCall
{
    bool on = false, seen = false;
    uint64_t colour = 0, depth = 0, motion = 0;
};
thread_local NgxCall t_ngx;
// every resource's state after the game's barriers (the call's images are in the states the game left them in)
std::unordered_map<uint64_t, D3D12_RESOURCE_STATES> g_injResState;

ID3D12Resource* NgxResource(const NgxParameter* p, const char* name)
{
    ID3D12Resource* r = nullptr;
    if (p->Get(name, &r) == 1 && r)
        return r;
    void* v = nullptr;
    if (p->Get(name, &v) == 1 && v)
        return static_cast<ID3D12Resource*>(v);
    return nullptr;
}

int __cdecl InjNgxEvaluate(ID3D12GraphicsCommandList* list, const void* handle, const void* params, void* callback)
{
    g_ngxCalls++;
    const uint32_t sw = g_injScreenW.load(std::memory_order_relaxed), sh = g_injScreenH.load(std::memory_order_relaxed);
    if (g_injMode == 2 && list && params && sw && g_ngxSentinel && list->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT)
    {
        const NgxParameter* p = static_cast<const NgxParameter*>(params);
        ID3D12Resource* colour = NgxResource(p, "Color");
        ID3D12Resource* output = NgxResource(p, "Output");
        if (colour && output)
        {
            const D3D12_RESOURCE_DESC c = colour->GetDesc(), o = output->GetDesc();
            // the upscaler's call (not frame generation's): an output of the screen's size, an input no larger
            if (o.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && o.Width == sw && o.Height == sh && c.Width <= o.Width && c.Height <= o.Height)
            {
                t_ngx.on = true, t_ngx.seen = false;
                t_ngx.colour = reinterpret_cast<uint64_t>(colour);
                t_ngx.depth = reinterpret_cast<uint64_t>(NgxResource(p, "Depth"));
                t_ngx.motion = reinterpret_cast<uint64_t>(NgxResource(p, "MotionVectors"));
                D3D12_RESOURCE_BARRIER b = {};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                b.UAV.pResource = g_ngxSentinel;
                list->ResourceBarrier(1, &b);
                if (!t_ngx.seen)
                    g_ngxUnseen++; // (a list ReShade does not wrap)
                t_ngx.on = false;
            }
            else
                g_ngxOther++;
        }
        else
            g_ngxOther++;
    }
    return g_ngxEvaluate(list, handle, params, callback);
}

// the length of one of the instructions a function's first bytes usually hold (saving registers, making room on the stack), 0 for any
// other: those are copied as they are, nothing in them depends on where they sit
size_t InjPrologueLength(const uint8_t* p)
{
    if ((p[0] == 0x48 || p[0] == 0x4C) && p[1] == 0x89 && (p[2] & 0xC7) == 0x44 && p[3] == 0x24)
        return 5; // mov [rsp+d8], reg
    if ((p[0] == 0x48 || p[0] == 0x4C) && (p[1] == 0x89 || p[1] == 0x8B) && (p[2] & 0xC0) == 0xC0)
        return 3; // mov reg, reg
    if (p[0] >= 0x50 && p[0] <= 0x57)
        return 1; // push
    if ((p[0] == 0x40 || p[0] == 0x41) && p[1] >= 0x50 && p[1] <= 0x57)
        return 2; // push (REX)
    if (p[0] == 0x48 && p[1] == 0x83 && p[2] == 0xEC)
        return 4; // sub rsp, imm8
    if (p[0] == 0x48 && p[1] == 0x81 && p[2] == 0xEC)
        return 7; // sub rsp, imm32
    return 0;
}

bool InjHookFunction(void* target, void* hook, void** original)
{
    uint8_t* t = static_cast<uint8_t*>(target);
    size_t n = 0;
    while (n < 14)
    {
        const size_t k = InjPrologueLength(t + n);
        if (!k)
        {
            Log("URTI inject: DLSS's call not intercepted: its first bytes %02x %02x %02x %02x %02x %02x %02x %02x at %zu", t[n], t[n + 1], t[n + 2], t[n + 3], t[n + 4], t[n + 5],
                t[n + 6], t[n + 7], n);
            return false;
        }
        n += k;
    }
    uint8_t* tramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp)
        return false;
    // (the copied instructions, then an absolute jump back after them)
    std::memcpy(tramp, t, n);
    const uint8_t jmp[6] = { 0xFF, 0x25, 0, 0, 0, 0 };
    std::memcpy(tramp + n, jmp, 6);
    const uint64_t back = reinterpret_cast<uint64_t>(t + n);
    std::memcpy(tramp + n + 6, &back, 8);
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);
    uint8_t patch[32];
    std::memset(patch, 0x90, sizeof(patch));
    std::memcpy(patch, jmp, 6);
    const uint64_t to = reinterpret_cast<uint64_t>(hook);
    std::memcpy(patch + 6, &to, 8);
    DWORD old = 0;
    if (!VirtualProtect(t, n, PAGE_EXECUTE_READWRITE, &old))
        return false;
    *original = tramp;
    std::memcpy(t, patch, n);
    VirtualProtect(t, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), t, n);
    return true;
}

// (once _nvngx.dll is loaded, and URTI's device objects are made: tried every 60 presents)
void InjNgxHook()
{
    std::lock_guard<std::mutex> lock(g_ngxMutex);
    if (g_ngxHooked || g_ngxFailed || !g_inj.device)
        return;
    HMODULE m = GetModuleHandleW(L"_nvngx.dll");
    if (!m)
        return;
    void* f = reinterpret_cast<void*>(GetProcAddress(m, "NVSDK_NGX_D3D12_EvaluateFeature"));
    if (!f)
    {
        g_ngxFailed = true;
        return;
    }
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = 256, rd.Height = 1, rd.DepthOrArraySize = 1, rd.MipLevels = 1, rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(g_inj.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_ngxSentinel))))
    {
        g_ngxFailed = true;
        return;
    }
    void* original = nullptr;
    if (!InjHookFunction(f, reinterpret_cast<void*>(&InjNgxEvaluate), &original))
    {
        g_ngxFailed = true;
        return;
    }
    g_ngxEvaluate = reinterpret_cast<PFN_NgxEvaluate>(original);
    g_ngxHooked = true;
    Log("URTI inject: DLSS's call intercepted (_nvngx.dll NVSDK_NGX_D3D12_EvaluateFeature): URTI's composite recorded where DLSS runs");
}

// URTI's barrier on the game's list, seen by ReShade: DLSS runs next. URTI's composite recorded here
void InjNgxInside(command_list* cmd)
{
    if (!t_ngx.on)
        return;
    t_ngx.seen = true;
    const uint32_t present = g_injPresent.load(std::memory_order_relaxed);
    InjMark m;
    {
        std::lock_guard<std::mutex> lock(g_injMutex);
        const auto state = [](uint64_t h, D3D12_RESOURCE_STATES& s) {
            const auto it = g_injResState.find(h);
            if (it == g_injResState.end())
                return false;
            s = it->second;
            return true;
        };
        if (!state(t_ngx.colour, m.colourState))
        {
            g_ngxNoState++;
            return;
        }
        m.colour = t_ngx.colour;
        if (t_ngx.depth && state(t_ngx.depth, m.depthState))
            m.depth = t_ngx.depth;
        if (t_ngx.motion && state(t_ngx.motion, m.motionState))
            m.motion = t_ngx.motion;
        if (!InjClaim(cmd->get_native()))
            return;
        g_injNgxPresent = present;
        g_injBarrierPresent = present;
    }
    InjListState* st = InjStateFor(cmd);
    if (!st->valid)
    {
        g_injStateUnknown++;
        return;
    }
    m.hasCam = UeCurrentView(m.cam);
    ID3D12GraphicsCommandList* l = reinterpret_cast<ID3D12GraphicsCommandList*>(cmd->get_native());
    bool done = false;
    {
        std::lock_guard<std::mutex> gpuLock(g_injGpuMutex);
        done = g_inj.list && InjRecord(m, l);
        InjRestore(cmd, l, *st);
    }
    if (done && g_injAtNgx.fetch_add(1) == 0)
        Log("URTI inject: composite recorded inside the game's list at DLSS's call; the game's state put back after it");
    g_ngxTaken++;
}

void InjBarrier(command_list* cmd, uint32_t count, const resource* res, const resource_usage* before, const resource_usage* after)
{
    if (!g_injMode || g_engine.load(std::memory_order_relaxed) != Engine::unreal)
        return;
    if (count == 1 && g_ngxSentinel && res[0].handle == reinterpret_cast<uint64_t>(g_ngxSentinel))
    {
        InjNgxInside(cmd);
        return;
    }
    if (g_ngxHooked && count)
    {
        std::lock_guard<std::mutex> lock(g_injMutex);
        for (uint32_t i = 0; i < count; i++)
            if (res[i].handle && before[i] != after[i])
                g_injResState[res[i].handle] = InjState(after[i]);
    }
    // (DLSS's call found lately: the barriers' shape no longer places URTI; they are still followed)
    const bool atNgx = g_injPresent.load(std::memory_order_relaxed) <= g_injNgxPresent.load(std::memory_order_relaxed) + 120 && g_injNgxPresent.load() != 0;
    const uint32_t sw = g_injScreenW.load(std::memory_order_relaxed), sh = g_injScreenH.load(std::memory_order_relaxed);
    // (a barrier of one image counts: the upscaler's output is made writable alone on some frames)
    if (!sw || !count)
        return;
    device* dev = cmd->get_device();
    bool output = false;
    InjMark mark;
    uint64_t looseColour = 0, outHandle = 0;
    // the states after this barrier (the list goes on from here: URTI recorded inside it finds them so)
    D3D12_RESOURCE_STATES colourAfter = D3D12_RESOURCE_STATE_COMMON, looseAfter = D3D12_RESOURCE_STATE_COMMON, depthAfter = D3D12_RESOURCE_STATE_COMMON,
                          motionAfter = D3D12_RESOURCE_STATE_COMMON;
    bool outputColour = false; // the screen-sized image is a colour image (an upscaler's output)
    D3D12_RESOURCE_STATES looseState = D3D12_RESOURCE_STATE_COMMON;
    for (uint32_t i = 0; i < count; i++)
    {
        // (unordered access barriers with no resource: all of them; aliasing barriers)
        if (!res[i].handle || before[i] == after[i])
            continue;
        const bool toUav = after[i] == resource_usage::unordered_access;
        const bool toSrv = (after[i] & resource_usage::shader_resource) != 0;
        if (!toUav && !toSrv)
        {
            // (the images URTI may record with inside a list: their state followed through every transition, render target and depth
            // writes included)
            const uint64_t h = res[i].handle;
            if (h == g_injLast.colour || h == g_injLast.depth || h == g_injLast.motion)
            {
                std::lock_guard<std::mutex> lock(g_injMutex);
                const D3D12_RESOURCE_STATES st = InjState(after[i]);
                if (h == g_injLast.colour)
                    g_injLast.colourState = st;
                if (h == g_injLast.depth)
                    g_injLast.depthState = st;
                if (h == g_injLast.motion)
                    g_injLast.motionState = st;
            }
            continue;
        }
        const resource_desc d = dev->get_resource_desc(res[i]);
        if (d.type != resource_type::texture_2d)
            continue;
        const bool renderSized = d.texture.width < sw && d.texture.width * 4 >= sw;
        if (renderSized)
        {
            std::lock_guard<std::mutex> lock(g_injMutex);
            const uint64_t h = res[i].handle;
            const D3D12_RESOURCE_STATES st = InjState(after[i]);
            if (toSrv && (before[i] & resource_usage::render_target) != 0 && InjColourFormat(d.texture.format))
                g_injLast.colour = h, g_injLast.colourState = st, g_injLast.colourPresent = g_injPresent.load(std::memory_order_relaxed), g_injLast.colourUsed = false;
            else if (h == g_injLast.colour)
                g_injLast.colourState = st;
            if (toSrv && (d.texture.format == format::r32_g8_typeless || d.texture.format == format::d32_float_s8_uint || d.texture.format == format::r32_typeless ||
                          d.texture.format == format::d32_float))
                g_injLast.depth = h, g_injLast.depthState = st, g_injLast.depthPresent = g_injPresent.load(std::memory_order_relaxed);
            else if (h == g_injLast.depth)
                g_injLast.depthState = st;
            if (toUav && InjColourFormat(d.texture.format))
            {
                g_injLast.written = h, g_injLast.writtenPresent = g_injPresent.load(std::memory_order_relaxed);
                if ((before[i] & resource_usage::render_target) != 0)
                    g_injLast.writtenDrawn = h, g_injLast.writtenDrawnPresent = g_injLast.writtenPresent;
            }
            else
            {
                if (h == g_injLast.written)
                    g_injLast.written = 0;
                if (h == g_injLast.writtenDrawn)
                    g_injLast.writtenDrawn = 0;
            }
            if (toSrv && d.texture.format == format::r16g16_float)
                g_injLast.motion = h, g_injLast.motionState = st, g_injLast.motionPresent = g_injPresent.load(std::memory_order_relaxed);
            else if (h == g_injLast.motion)
                g_injLast.motionState = st;
        }
        if (toUav && d.texture.width == sw && d.texture.height == sh)
        {
            output = true;
            if (InjColourFormat(d.texture.format))
                outputColour = true, outHandle = res[i].handle;
        }
        else if (toSrv && renderSized && (before[i] & resource_usage::render_target) != 0 && InjColourFormat(d.texture.format))
            mark.colour = res[i].handle, colourAfter = InjState(after[i]);
        // (already readable before this barrier: the game used it in an earlier pass; taken only if nothing better comes)
        else if (toSrv && renderSized && InjColourFormat(d.texture.format) && !mark.colour && !looseColour)
            looseColour = res[i].handle, looseState = InjState(before[i]), looseAfter = InjState(after[i]);
        else if (toSrv && renderSized && d.texture.format == format::r16g16_float)
            mark.motion = res[i].handle, mark.motionState = InjState(before[i]), motionAfter = InjState(after[i]);
        // 32-bit depth (with or without stencil): its planes are listed one after the other, the depth's first
        else if (toSrv && renderSized && !mark.depth &&
                 (d.texture.format == format::r32_g8_typeless || d.texture.format == format::d32_float_s8_uint || d.texture.format == format::r32_typeless ||
                  d.texture.format == format::d32_float))
            mark.depth = res[i].handle, mark.depthState = InjState(before[i]), depthAfter = InjState(after[i]);
    }
    // (remembered for this list's later barriers)
    if (mark.motion || mark.depth || (mark.colour && !output))
    {
        std::lock_guard<std::mutex> lock(g_injMutex);
        InjSeen& seen = g_injSeen[cmd->get_native()];
        if (mark.colour && !output)
            seen.colour = mark.colour;
        if (mark.motion)
            seen.motion = mark.motion, seen.motionState = mark.motionState;
        if (mark.depth)
            seen.depth = mark.depth, seen.depthState = mark.depthState;
    }
    // the upscaler's output without an image finished in this barrier: one already readable here (made so by an earlier list: finished
    // before URTI's list runs, which goes just before this one). Not one finished earlier in this same list: at URTI's place it is not drawn yet
    if (output && !mark.colour && looseColour)
        mark.colour = looseColour, mark.colourState = looseState, colourAfter = looseAfter, g_injColourEarlier++;
    // an upscaler's output made writable alone, nothing render-sized with it (Clair Obscur: DLSS's inputs were made ready long before):
    // URTI's composite recorded here, in the game's list, over the last render-sized image a compute pass wrote (or else the last one
    // finished as a render target), then the game's own state put back. Only when the barrier shape found nothing lately, and in a list
    // whose state was followed from its reset (DLSS's own commands are not seen: Streamline records them under ReShade)
    if (atNgx)
        return;
    if (output && outputColour && !mark.colour && !looseColour && g_injMode == 2)
    {
        const uint32_t present = g_injPresent.load(std::memory_order_relaxed);
        InjMark lone;
        bool go = false, split = false, atOutput = false;
        {
            std::lock_guard<std::mutex> lock(g_injMutex);
            // an output of the upscaler alone (seen before in a barrier with its input): never taken. Stellar Blade: the image finished
            // before it is drawn on again before the barrier holding both; URTI's composite there was covered, and the frame's right one
            // refused as a second (the effect vanished). Counted: frames with only this are frames URTI misses
            if (InjKnown(g_injKnownOut, 4, outHandle))
                g_injOutputStale++;
            else if (g_injInListPresent != present && present >= g_injBarrierPresent + 120)
            {
                if (g_injLast.writtenDrawn && present <= g_injLast.writtenDrawnPresent + 1)
                    lone.colour = g_injLast.writtenDrawn, lone.colourState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, go = true;
                else if (g_injLast.written && present <= g_injLast.writtenPresent + 1)
                    lone.colour = g_injLast.written, lone.colourState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, go = true;
                else if (g_injLast.colour && present <= g_injLast.colourPresent + 1)
                    lone.colour = g_injLast.colour, lone.colourState = g_injLast.colourState, go = true;
                else
                    g_injInListNoColour++;
                if (go && !InjClaim(cmd->get_native()))
                    go = false;
                if (go)
                {
                    // (depth and motion vectors only made readable lately: an older one may have been released by the game since; Stellar
                    // Blade crashed in the driver after its pause menu opened)
                    g_injInListPresent = present;
                    if (present <= g_injLast.depthPresent + 1)
                        lone.depth = g_injLast.depth, lone.depthState = g_injLast.depthState;
                    if (present <= g_injLast.motionPresent + 1)
                        lone.motion = g_injLast.motion, lone.motionState = g_injLast.motionState;
                }
            }
        }
        ID3D12GraphicsCommandList* l = reinterpret_cast<ID3D12GraphicsCommandList*>(cmd->get_native());
        if (go && l->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT)
        {
            InjListState* st = InjStateFor(cmd);
            if (!st->valid)
                g_injStateUnknown++;
            else
            {
                lone.hasCam = UeCurrentView(lone.cam);
                std::lock_guard<std::mutex> gpuLock(g_injGpuMutex);
                // (with Direct3D's debug layer: its messages placed between these lines are URTI's)
                static std::atomic<int> marked{ 0 };
                const bool mark = g_d3dDebugOn && marked.fetch_add(1) < 3;
                if (mark)
                    Log("URTI inject: recording inside the game's list begins (colour %llx state 0x%x, depth %llx state 0x%x, motion %llx state 0x%x)", (unsigned long long)lone.colour,
                        unsigned(lone.colourState), (unsigned long long)lone.depth, unsigned(lone.depthState), (unsigned long long)lone.motion, unsigned(lone.motionState));
                const bool done = g_inj.list && InjRecord(lone, l);
                if (mark)
                    Log("URTI inject: URTI's commands recorded (%s); the game's state put back next", done ? "composite" : "given up");
                InjRestore(cmd, l, *st);
                if (mark)
                    Log("URTI inject: recording inside the game's list ends");
                if (done && split && g_injSplit.fetch_add(1) == 0)
                    Log("URTI inject: a frame whose upscaler input and output are made ready in two barriers of one list: composite recorded inside that list");
                if (done && atOutput && g_injAtOutput.fetch_add(1) == 0)
                    Log("URTI inject: a frame whose upscaler output is made writable alone, its input readable since another list: composite recorded there");
                if (done && !atOutput && g_injInList.fetch_add(1) == 0)
                    Log("URTI inject: composite recorded inside the game's list, where its upscaler's output is made writable alone; the game's state put back after it");
            }
        }
        return;
    }
    static std::atomic<uint32_t> outputsAlone{ 0 };
    if (output && !mark.colour && outputsAlone.fetch_add(1) < 3)
    {
        Log("URTI inject: a screen-sized image written by a compute pass, no render-sized image with it (screen %ux%u); its barrier list:", sw, sh);
        for (uint32_t i = 0; i < count; i++)
        {
            if (!res[i].handle)
                continue;
            const resource_desc d = dev->get_resource_desc(res[i]);
            Log("URTI inject:   %u: type %d, %ux%u, format %d, usage %#x -> %#x", i, int(d.type), d.texture.width, d.texture.height, int(d.texture.format), uint32_t(before[i]), uint32_t(after[i]));
        }
    }
    if (!output || !mark.colour)
        return;
    // (motion vectors or depth finished earlier in this same list are not taken: at URTI's place, just before this list, they still hold
    // the previous frame's; without motion vectors the camera's own motion is computed, without depth nothing is drawn)
    // (a game whose upscaler input lacks what is looked for: its barrier list written out, a few times, to learn its formats)
    static std::atomic<uint32_t> described{ 0 };
    if ((!mark.motion || !mark.depth) && described.fetch_add(1) < 4)
    {
        Log("URTI inject: upscaler input without %s%s; its barrier list (screen %ux%u):", mark.motion ? "" : "motion vectors ", mark.depth ? "" : "depth", sw, sh);
        for (uint32_t i = 0; i < count; i++)
        {
            if (!res[i].handle)
                continue;
            const resource_desc d = dev->get_resource_desc(res[i]);
            Log("URTI inject:   %u: type %d, %ux%u, format %d, usage %#x -> %#x%s", i, int(d.type), d.texture.width, d.texture.height, int(d.texture.format),
                uint32_t(before[i]), uint32_t(after[i]), res[i].handle == mark.colour ? " (the colour)" : "");
        }
    }
    mark.hasCam = UeCurrentView(mark.cam);
    bool claimed = false;
    {
        std::lock_guard<std::mutex> lock(g_injMutex);
        if (outHandle)
            InjKnow(g_injKnownOut, 4, outHandle);
        InjKnow(g_injKnownIn, 8, mark.colour);
        if (mark.colour == g_injLast.colour)
            g_injLast.colourUsed = true;
        claimed = g_injMode == 2 && InjClaim(cmd->get_native());
    }
    if (g_injMode == 2 && !claimed)
    {
        g_injSecondAtMark++;
        return; // (this frame has its composite)
    }
    // URTI's composite recorded here, inside the game's list, the game's state put back after it: the image is drawn by now whichever list
    // drew it. Recorded in a list of URTI's executed before the game's, it went in before the drawing when the game drew the image in that
    // same list (the frame then had no effect). The list before the game's stays for lists whose state URTI did not follow from their reset
    if (g_injMode == 2)
    {
        ID3D12GraphicsCommandList* l = reinterpret_cast<ID3D12GraphicsCommandList*>(cmd->get_native());
        InjListState* st = l->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT ? InjStateFor(cmd) : nullptr;
        if (st && st->valid)
        {
            InjMark in = mark;
            in.colourState = colourAfter;
            in.depthState = depthAfter;
            in.motionState = motionAfter;
            bool done = false;
            {
                std::lock_guard<std::mutex> gpuLock(g_injGpuMutex);
                done = g_inj.list && InjRecord(in, l);
                InjRestore(cmd, l, *st);
            }
            if (done)
            {
                g_injBarrierPresent = g_injPresent.load(std::memory_order_relaxed);
                if (g_injAtMark.fetch_add(1) == 0)
                    Log("URTI inject: composite recorded inside the game's list at its upscaler's barrier; the game's state put back after it");
            }
            else
                g_injAtMarkFailed++;
            return;
        }
    }
    std::lock_guard<std::mutex> lock(g_injMutex);
    g_injMarks[cmd->get_native()] = mark;
    g_injMarked++;
}

// the game's state followed only while the injection inside its lists is in use
// (always: a frame whose upscaler input and output are made ready in two barriers of one list takes URTI inside that list, in any game)
bool InjTracking()
{
    return g_injMode == 2;
}

InjListState* InjStateFor(command_list* cmd)
{
    thread_local uint64_t lastList = 0;
    thread_local InjListState* lastState = nullptr;
    const uint64_t n = cmd->get_native();
    if (n == lastList && lastState)
        return lastState;
    std::lock_guard<std::mutex> lock(g_injStatesMutex);
    auto& p = g_injStates[n];
    if (!p)
        p = std::make_unique<InjListState>();
    lastList = n, lastState = p.get();
    return lastState;
}

InjListState* InjTracked(command_list* cmd)
{
    if (!InjTracking())
        return nullptr;
    InjListState* st = InjStateFor(cmd);
    return st->valid ? st : nullptr;
}

void InjReset(command_list* cmd)
{
    if (!g_injMode)
        return;
    {
        std::lock_guard<std::mutex> lock(g_injMutex);
        g_injMarks.erase(cmd->get_native());
        g_injSeen.erase(cmd->get_native());
    }
    if (InjTracking())
    {
        InjListState* st = InjStateFor(cmd);
        st->pso = st->gfxLayout = 0;
        for (auto& a : st->args)
            a.kind = 0, a.mask = 0;
        st->rtSet = false, st->rtCount = 0, st->vpCount = st->scCount = st->topology = 0;
        st->valid = true;
    }
    else if (g_injMode == 2)
    {
        std::lock_guard<std::mutex> lock(g_injStatesMutex);
        if (const auto it = g_injStates.find(cmd->get_native()); it != g_injStates.end())
            it->second->valid = false;
    }
}

void InjStatePipeline(command_list* cmd, pipeline pipe)
{
    if (InjListState* st = InjTracked(cmd))
        st->pso = pipe.handle;
}

// a graphics root argument: a new root signature drops the others (the game sets them again)
InjRootArg* InjGfxArg(command_list* cmd, shader_stage stages, pipeline_layout layout, uint32_t param)
{
    if ((stages & shader_stage::all_graphics) == 0 || param >= 64)
        return nullptr;
    InjListState* st = InjTracked(cmd);
    if (!st)
        return nullptr;
    if (st->gfxLayout != layout.handle)
    {
        for (auto& a : st->args)
            a.kind = 0, a.mask = 0;
        st->gfxLayout = layout.handle;
    }
    return &st->args[param];
}

void InjStateConstants(command_list* cmd, shader_stage stages, pipeline_layout layout, uint32_t param, uint32_t first, uint32_t count, const void* values)
{
    InjRootArg* a = InjGfxArg(cmd, stages, layout, param);
    if (!a || first + count > 64 || !values)
        return;
    if (a->kind != 1)
        a->mask = 0;
    a->kind = 1;
    if (a->consts.size() < 64)
        a->consts.resize(64);
    std::memcpy(a->consts.data() + first, values, count * 4);
    for (uint32_t i = first; i < first + count; i++)
        a->mask |= 1ull << i;
}

void InjStateDescriptors(command_list* cmd, shader_stage stages, pipeline_layout layout, uint32_t param, const descriptor_table_update& u)
{
    InjRootArg* a = InjGfxArg(cmd, stages, layout, param);
    if (!a)
        return;
    if (u.count != 1 || !u.descriptors)
    {
        a->kind = 0; // (not a root descriptor: not put back)
        return;
    }
    // (Direct3D 12's root descriptors come as a buffer range; anything else is not a root descriptor)
    const bool buf = u.type == descriptor_type::constant_buffer || u.type == descriptor_type::buffer_shader_resource_view || u.type == descriptor_type::buffer_unordered_access_view;
    if (!buf)
    {
        a->kind = 0;
        return;
    }
    a->kind = 2, a->type = u.type;
    std::memcpy(a->desc, u.descriptors, sizeof(buffer_range));
}

void InjStateTables(command_list* cmd, shader_stage stages, pipeline_layout layout, uint32_t first, uint32_t count, const descriptor_table* tables, uint32_t, const uint32_t*)
{
    for (uint32_t i = 0; i < count && tables; i++)
        if (InjRootArg* a = InjGfxArg(cmd, stages, layout, first + i))
            a->kind = 3, a->table = tables[i].handle;
}

void InjStateTargets(command_list* cmd, uint32_t count, const resource_view* rtvs, resource_view dsv)
{
    if (InjListState* st = InjTracked(cmd))
    {
        st->rtSet = true, st->rtCount = std::min<uint32_t>(count, 8), st->dsv = dsv;
        for (uint32_t i = 0; i < st->rtCount; i++)
            st->rtv[i] = rtvs ? rtvs[i] : resource_view{ 0 };
    }
}

void InjStateViewports(command_list* cmd, uint32_t first, uint32_t count, const viewport* v)
{
    if (InjListState* st = InjTracked(cmd); st && first == 0 && v)
    {
        st->vpCount = std::min<uint32_t>(count, 16);
        std::memcpy(st->vp, v, st->vpCount * sizeof(viewport));
    }
}

void InjStateScissors(command_list* cmd, uint32_t first, uint32_t count, const rect* r)
{
    if (InjListState* st = InjTracked(cmd); st && first == 0 && r)
    {
        st->scCount = std::min<uint32_t>(count, 16);
        std::memcpy(st->sc, r, st->scCount * sizeof(rect));
    }
}

void InjStateDynamic(command_list* cmd, uint32_t count, const dynamic_state* states, const uint32_t* values)
{
    if (InjListState* st = InjTracked(cmd))
        for (uint32_t i = 0; i < count; i++)
            if (states[i] == dynamic_state::primitive_topology)
                st->topology = values[i];
}

// the game's state put back after URTI's commands in its list: its pipeline, its graphics root signature and arguments (through ReShade, which
// turns its handles back into Direct3D's), its targets, viewports, scissors and topology
void InjRestore(command_list* cmd, ID3D12GraphicsCommandList* l, const InjListState& s)
{
    if (s.pso)
        l->SetPipelineState(reinterpret_cast<ID3D12PipelineState*>(s.pso));
    if (s.gfxLayout)
    {
        l->SetGraphicsRootSignature(reinterpret_cast<ID3D12RootSignature*>(s.gfxLayout));
        const pipeline_layout layout = { s.gfxLayout };
        for (uint32_t p = 0; p < 64; p++)
        {
            const InjRootArg& a = s.args[p];
            if (a.kind == 1)
            {
                for (uint32_t i = 0; i < 64;)
                {
                    if (!(a.mask >> i & 1))
                    {
                        i++;
                        continue;
                    }
                    uint32_t j = i;
                    while (j < 64 && (a.mask >> j & 1))
                        j++;
                    l->SetGraphicsRoot32BitConstants(p, j - i, a.consts.data() + i, i);
                    i = j;
                }
            }
            else if (a.kind == 2)
            {
                // a root descriptor: its buffer and offset back to the GPU address (no buffer: the address itself)
                buffer_range b = {};
                std::memcpy(&b, a.desc, sizeof(b));
                const D3D12_GPU_VIRTUAL_ADDRESS va = b.buffer.handle ? reinterpret_cast<ID3D12Resource*>(b.buffer.handle)->GetGPUVirtualAddress() + b.offset : b.offset;
                if (a.type == descriptor_type::constant_buffer)
                    l->SetGraphicsRootConstantBufferView(p, va);
                else if (a.type == descriptor_type::buffer_shader_resource_view || a.type == descriptor_type::shader_resource_view)
                    l->SetGraphicsRootShaderResourceView(p, va);
                else if (a.type == descriptor_type::buffer_unordered_access_view || a.type == descriptor_type::unordered_access_view)
                    l->SetGraphicsRootUnorderedAccessView(p, va);
            }
            else if (a.kind == 3)
            {
                const descriptor_table t = { a.table };
                cmd->bind_descriptor_tables(shader_stage::all_graphics, layout, p, 1, &t);
            }
        }
    }
    if (s.rtSet)
        cmd->bind_render_targets_and_depth_stencil(s.rtCount, s.rtv, s.dsv);
    else
        l->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
    if (s.vpCount)
        cmd->bind_viewports(0, s.vpCount, s.vp);
    if (s.scCount)
        cmd->bind_scissor_rects(0, s.scCount, s.sc);
    if (s.topology)
    {
        const dynamic_state d = dynamic_state::primitive_topology;
        cmd->bind_pipeline_states(1, &d, &s.topology);
    }
}

void InjTransition(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b, UINT sub = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
{
    if (a == b)
        return;
    D3D12_RESOURCE_BARRIER x = {};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition.pResource = r, x.Transition.Subresource = sub, x.Transition.StateBefore = a, x.Transition.StateAfter = b;
    l->ResourceBarrier(1, &x);
}

// constants: root constants (count), or a constant buffer bound at the root (cbv: no 64-value limit)
ComPtr<ID3D12RootSignature> InjRootSignature(ID3D12Device* d, uint32_t srvs, uint32_t constants, uint32_t uavs = 0, bool cbv = false)
{
    std::vector<D3D12_ROOT_PARAMETER> ps(srvs + 1 + uavs);
    for (uint32_t i = 0; i < srvs; i++)
        ps[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV, ps[i].Descriptor.ShaderRegister = i, ps[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    // (u0: the render target; the unordered access views from u1)
    for (uint32_t i = 0; i < uavs; i++)
        ps[srvs + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV, ps[srvs + i].Descriptor.ShaderRegister = 1 + i, ps[srvs + i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_PARAMETER& c = ps.back();
    if (cbv)
        c.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV, c.Descriptor.ShaderRegister = 0, c.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    else
        c.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, c.Constants.Num32BitValues = constants, c.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rd = { UINT(ps.size()), ps.data(), 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
    ComPtr<ID3DBlob> blob, error;
    ComPtr<ID3D12RootSignature> rs;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) ||
        FAILED(d->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs))))
        return nullptr;
    return rs;
}

bool InjCreate(ID3D12CommandQueue* queue)
{
    if (g_inj.failed)
        return false;
    if (g_inj.list)
        return true;
    g_inj.failed = true;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&g_inj.device))))
        return false;
    ID3D12Device* d = g_inj.device.Get();
    g_inj.rs = InjRootSignature(d, 0, 4);
    g_inj.rsComposite = InjRootSignature(d, 13, 0, 3, true); // t0-t12, u1 (check), u2 (history), u3 (environment probe), b0
    // the composite's constants: one upload buffer per allocator (written when its list is recorded, read by the GPU until its fence passes)
    for (auto& cb : g_inj.constants)
    {
        cb = MakeBuffer(d, 512, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!cb)
            return false;
    }
    // motion vector check: sums on the GPU (UAV), zeros to restart them, read back three injections later
    {
        D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, bd.Width = 256, bd.Height = 1, bd.DepthOrArraySize = 1, bd.MipLevels = 1, bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&g_inj.mvCheck))))
            return false;
        g_inj.mvZeros = MakeBuffer(d, 256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* z = nullptr;
        if (!g_inj.mvZeros || FAILED(g_inj.mvZeros->Map(0, nullptr, &z)))
            return false;
        std::memset(z, 0, 256);
        g_inj.mvZeros->Unmap(0, nullptr);
        for (auto& r : g_inj.mvReadback)
            if (!(r = MakeBuffer(d, 256, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST)))
                return false;
    }
    if (!g_inj.rs || !g_inj.rsComposite)
        return false;
    D3D12_DESCRIPTOR_HEAP_DESC hd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
    if (FAILED(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_inj.rtvHeap))))
        return false;
    for (auto& a : g_inj.alloc)
        if (FAILED(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a))))
            return false;
    if (FAILED(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_inj.alloc[0].Get(), nullptr, IID_PPV_ARGS(&g_inj.list))) || FAILED(g_inj.list->Close()) ||
        FAILED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_inj.fence))))
        return false;
    g_inj.list->SetName(L"URTI injected list");
    g_inj.failed = false;
    Log("URTI inject: own list ready on the game's queue");
    return true;
}

// test: destination times source (left half tinted); composite: replaces the colour
ID3D12PipelineState* InjPso(DXGI_FORMAT f, bool composite)
{
    auto& cache = composite ? g_inj.psoComposite : g_inj.pso;
    if (const auto it = cache.find(f); it != cache.end())
        return it->second.Get();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = composite ? g_inj.rsComposite.Get() : g_inj.rs.Get();
    pd.VS = { g_inject_vs, sizeof(g_inject_vs) };
    pd.PS = composite ? D3D12_SHADER_BYTECODE{ g_inject_composite_ps, sizeof(g_inject_composite_ps) } : D3D12_SHADER_BYTECODE{ g_inject_ps, sizeof(g_inject_ps) };
    D3D12_RENDER_TARGET_BLEND_DESC& b = pd.BlendState.RenderTarget[0];
    b.BlendEnable = composite ? FALSE : TRUE;
    b.SrcBlend = D3D12_BLEND_ZERO, b.DestBlend = D3D12_BLEND_SRC_COLOR, b.BlendOp = D3D12_BLEND_OP_ADD;
    b.SrcBlendAlpha = D3D12_BLEND_ZERO, b.DestBlendAlpha = D3D12_BLEND_ONE, b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID, pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE, pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1, pd.RTVFormats[0] = f;
    pd.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(g_inj.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso))))
        Log("URTI inject: pipeline refused for format %d", int(f));
    cache[f] = pso;
    return pso.Get();
}

// a resource of URTI's replaced (another size): kept 120 presents before its release, the GPU may still run lists using it (Clair Obscur:
// its image went from 1488x836 to 1280x720, URTI's own image to draw into was released while the game's list still held it, the GPU hung)
std::vector<std::pair<uint32_t, ComPtr<ID3D12Resource>>> g_injRetired;
void InjRetire(ComPtr<ID3D12Resource>& r)
{
    if (r)
        g_injRetired.emplace_back(g_injPresent.load(), r);
    r.Reset();
}
void InjRetirePurge()
{
    const uint32_t now = g_injPresent.load();
    g_injRetired.erase(std::remove_if(g_injRetired.begin(), g_injRetired.end(), [now](const auto& e) { return now > e.first + 120; }), g_injRetired.end());
}

// buffer copy of a texture (footprint of subresource 0); false if it cannot be made
bool InjCopyTarget(ComPtr<ID3D12Resource>& buf, uint64_t& bytes, D3D12_RESOURCE_STATES& state, ID3D12Resource* tex, D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp)
{
    const D3D12_RESOURCE_DESC rd = tex->GetDesc();
    UINT64 total = 0;
    g_inj.device->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total);
    if (!buf || bytes < total)
    {
        InjRetire(buf);
        buf = MakeBuffer(g_inj.device.Get(), total, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
        bytes = buf ? total : 0, state = D3D12_RESOURCE_STATE_COPY_DEST;
    }
    return buf != nullptr;
}

// URTI's list, on the colour (in the render target state)
ID3D12CommandList* InjRecord(const InjMark& mark, ID3D12GraphicsCommandList* into)
{
    const uint32_t k = g_inj.next % kInjRing;
    // (into: recorded in the game's own list, which it executes itself; the ring of 8 is far ahead of the GPU)
    if (!into && g_inj.fence->GetCompletedValue() < g_inj.allocDone[k])
    {
        g_injBusy++;
        return nullptr; // the GPU is three injections behind: none this time, never a wait
    }
    if (g_inj.mvReadbackFull[k])
    {
        g_inj.mvReadbackFull[k] = false;
        const uint32_t* v = nullptr;
        const D3D12_RANGE range = { 0, 96 };
        if (SUCCEEDED(g_inj.mvReadback[k]->Map(0, &range, (void**)&v)) && v)
        {
            // only frames where the camera moves tell the conventions apart: there, the previous colour without motion differs
            // reflections from the depth: counted every frame
            for (int i = 6; i < 14; i++)
                g_inj.ssrSums[i - 6] += v[i];
            for (int i = 14; i < 18; i++)
                g_injGiSums[i - 14] += v[i];
            if (v[17] > 100)
                for (int c = 0; c < 3; c++)
                    g_injGiMean[c] = 0.9f * g_injGiMean[c] + 0.1f * float(v[18 + c]) / float(v[17]) / 1000.0f;
            if (++g_inj.ssrFrames >= 300)
            {
                const double n = double(std::max<uint64_t>(g_inj.ssrSums[0], 1));
                Log("URTI inject: reflections over 300 frames (one pixel in 61): %llu examined, %.1f %% lit models, %.1f %% facing up, %.1f %% smooth enough, %.1f %% with a reflection found, %.1f %% from the environment probe; "
                    "mean roughness byte %.3f, mean up of the normal %.3f",
                    (unsigned long long)g_inj.ssrSums[0], 100.0 * g_inj.ssrSums[1] / n, 100.0 * g_inj.ssrSums[2] / n, 100.0 * g_inj.ssrSums[3] / n, 100.0 * g_inj.ssrSums[4] / n, 100.0 * g_inj.ssrSums[7] / n,
                    g_inj.ssrSums[5] / n / 1000.0, g_inj.ssrSums[6] / n / 1000.0 * 2.0 - 1.0);
                g_injReflStats[0] = float(100.0 * g_inj.ssrSums[3] / n), g_injReflStats[1] = float(100.0 * g_inj.ssrSums[4] / n), g_injReflStats[2] = float(100.0 * g_inj.ssrSums[7] / n);
                const double gp = double(std::max<uint64_t>(g_injGiSums[3], 1));
                g_injGiStats[0] = float(g_injGiSums[0] / gp / 2.0), g_injGiStats[1] = float(g_injGiSums[1] / gp / 1000.0), g_injGiStats[2] = float(g_injGiSums[2] / gp / 1000.0);
                Log("URTI inject: light bounce over 300 frames: %llu pixels counted, %.1f %% of rays meet a surface, mean colour %.3f, mean bounce %.4f", (unsigned long long)g_injGiSums[3],
                    100.0 * g_injGiStats[0], g_injGiStats[1], g_injGiStats[2]);
                std::memset(g_injGiSums, 0, sizeof(g_injGiSums));
                std::memset(g_inj.ssrSums, 0, sizeof(g_inj.ssrSums)), g_inj.ssrFrames = 0;
            }
            if (v[5] > 100 && v[0] > v[5] * 20)
            {
                for (int i = 0; i < 6; i++)
                    g_inj.mvSums[i] += v[i];
                g_injOwnMvSum += v[21];
                g_inj.mvFrames++;
            }
            g_injNormalSums[0] += v[22], g_injNormalSums[1] += v[23];
            if (g_injNormalSums[1] >= 3000)
            {
                // the G-buffer's normals against the depth's: below half agreement they are laid out another way than Unreal's usual one
                g_injNormalAgree = float(double(g_injNormalSums[0]) / double(g_injNormalSums[1]) / 1000.0);
                const bool depthNormals = g_injNormalSrc == 2 || (g_injNormalSrc == 0 && g_injNormalAgree < 0.55f);
                if (depthNormals != g_injDepthNormals)
                    Log("URTI inject: normals %s (agreement of the G-buffer's with the depth's %.2f)", depthNormals ? "from the depth" : "from the G-buffer", g_injNormalAgree);
                g_injDepthNormals = depthNormals;
                g_injNormalSums[0] = g_injNormalSums[1] = 0;
            }
            const D3D12_RANGE none = { 0, 0 };
            g_inj.mvReadback[k]->Unmap(0, &none);
        }
        if (g_inj.mvFrames >= 60)
        {
            static const char* const kNames[5] = { "no motion", "pixels", "pixels reversed", "half-screen units, y down", "half-screen units reversed" };
            double e[5];
            int best = 1;
            for (int i = 0; i < 5; i++)
                e[i] = double(g_inj.mvSums[i]) / double(std::max<uint64_t>(g_inj.mvSums[5], 1)) / 1000.0;
            for (int i = 2; i < 5; i++)
                if (e[i] < e[best])
                    best = i;
            const double own = double(g_injOwnMvSum) / double(std::max<uint64_t>(g_inj.mvSums[5], 1)) / 1000.0;
            Log("URTI inject: motion vector check over %u moving frames (mean relative gap): no motion %.3f, pixels %.3f, pixels reversed %.3f, half-screen %.3f, half-screen reversed %.3f; "
                "the camera's own motion %.3f",
                g_inj.mvFrames, e[0], e[1], e[2], e[3], e[4], own);
            // the game's vectors in their best convention against the camera's own motion: the game's kept when as exact (they follow the
            // characters too), the camera's own otherwise (vectors in a form not understood, or none)
            // Decided only on windows that tell them apart (the image moved: one source clearly better than no motion), and changed after two
            // such windows in a row. A window where the camera barely moved (Dawnwalker's cutscenes: game 0.081, own 0.083, none 0.087) had
            // switched to the camera's own: the characters left trails and the occlusion, its history refused on them, showed as dots
            static int against = 0;
            bool useOwn = g_injUseOwnMotion;
            if (g_injMotionSrc == 2)
                useOwn = true;
            else if (g_injMotionSrc == 1)
                useOwn = false;
            else if (!g_injGameMvSeen)
                useOwn = true, against = 0;
            else if (std::min(e[best], own) < 0.85 * e[0])
            {
                const bool gameBetter = e[best] < 0.8 * e[0] && e[best] <= own * 1.15;
                if (gameBetter != useOwn)
                    against = 0; // (the current choice confirmed)
                else if (++against >= 2)
                    useOwn = !gameBetter, against = 0;
            }
            if (useOwn != g_injUseOwnMotion)
                Log("URTI inject: motion: %s", useOwn ? "the camera's own (more exact than the game's vectors, or none)" : "the game's motion vectors");
            g_injUseOwnMotion = useOwn;
            g_injMotionGaps[0] = g_injGameMvSeen ? float(e[best]) : -1.0f, g_injMotionGaps[1] = float(own);
            g_injOwnMvSum = 0;
            if (!g_injMvFromIni && e[best] < 0.8 * e[0])
            {
                const float scales[5][2] = { { 0, 0 }, { 1, 1 }, { -1, -1 }, { 0.5f, -0.5f }, { -0.5f, 0.5f } };
                const float sx = scales[best][0] * (best >= 3 ? float(g_inj.colourW) : 1.0f), sy = scales[best][1] * (best >= 3 ? float(g_inj.colourH) : 1.0f);
                if (sx != g_injMvScale[0] || sy != g_injMvScale[1])
                    Log("URTI inject: motion vectors taken as %s (scale %.4g, %.4g)", kNames[best], sx, sy);
                g_injMvScale[0] = sx, g_injMvScale[1] = sy;
            }
            std::memset(g_inj.mvSums, 0, sizeof(g_inj.mvSums)), g_inj.mvFrames = 0;
        }
    }
    InjRetirePurge();
    ID3D12Resource* colour = reinterpret_cast<ID3D12Resource*>(mark.colour);
    const D3D12_RESOURCE_DESC rd = colour->GetDesc();
    const DXGI_FORMAT f = rd.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS ? DXGI_FORMAT_R16G16B16A16_FLOAT : rd.Format;
    const bool composite = g_injMode == 2;
    ID3D12PipelineState* pso = InjPso(f, composite);
    if (!pso)
        return nullptr;
    // URTI's last computation
    InjInputs in;
    {
        std::lock_guard<std::mutex> lock(g_injInMutex);
        in = g_injIn;
    }
    // a pass whose image is not the G-buffer's size: another of the game's passes with the same barrier shape, not its upscaler's input
    // (Stellar Blade: one present in four; composited there, the effects vanished for that frame and URTI's history started again)
    if (composite && in.matWidth && (uint32_t(rd.Width) != in.matWidth || rd.Height > in.matHeight))
    {
        if (g_injOtherPass.fetch_add(1) < 4)
            Log("URTI inject: a pass of %llux%u (format %d) left alone: the G-buffer is %ux%u", (unsigned long long)rd.Width, rd.Height, int(rd.Format), in.matWidth, in.matHeight);
        return nullptr;
    }
    if (composite && in.material && g_injPresent.load() > in.present + 8)
        g_injGbufOld++;
    const bool fresh = in.present > g_injLastPresent;
    const bool inputs = composite && !g_injOff && in.present && fresh && g_injPresent.load() <= in.present + 8 && in.mask && mark.motion;
    if (composite && !inputs)
        g_injNoInput++;
    if (composite && in.present && !fresh)
        g_injStale++;
    g_injLastPresent = g_injPresent.load();
    // the camera of the frame (Unreal Engine's View uniform buffer, urti_camscan.inl): projection and depth law in metres; this frame's own
    // when it was taken as the frame was recorded, otherwise the last published
    GameCamera cam = CamGet(g_camSerial.load(std::memory_order_acquire));
    // (the frame's own camera only with the world map on: taken for the occlusion and the reflections from the depth, it made the
    // occlusion jump in all directions, 2026-11-29; those keep the published camera, as validated in game)
    // (the frame's own camera only on request: with the world map it was taken for the occlusion too, and the occlusion jumped again
    // every few frames, 2026-11-29; the world map's own pass takes it separately)
    // (inside the game's list: always the frame's own. The one published at the present is the previous frame's there, recorded mid-frame:
    // Clair Obscur's motion from it was worse than none, 0.40 against 0.29, and the G-buffer's normals turned with it disagreed with the
    // depth's from 0.08 to 0.96, 2026-12-01)
    if (mark.hasCam && (g_injFrameCam || into))
    {
        const float* mc = mark.cam;
        cam.p00 = mc[0], cam.p11 = mc[5], cam.jx = mc[8], cam.jy = mc[9], cam.a = mc[10], cam.b = mc[14];
        std::memcpy(cam.right, mc + 16, 12), std::memcpy(cam.up, mc + 20, 12), std::memcpy(cam.back, mc + 24, 12), std::memcpy(cam.pos, mc + 28, 12);
    }
    const float unit = g_engine.load() == Engine::unreal ? 0.01f : 1.0f;
    const bool camOk = cam.p00 > 0 && cam.b > 0;
    // an image the game made for compute passes only (no render target flag: Clair Obscur): URTI draws into its own image of the same kind,
    // filled from the game's first and copied back into it after (a view of a render target on it took the device down, 2026-12-01)
    const bool drawable = (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
    if (!drawable)
    {
        if (!composite)
            return nullptr;
        if (!g_inj.drawTarget || g_inj.drawTargetDesc.Width != rd.Width || g_inj.drawTargetDesc.Height != rd.Height || g_inj.drawTargetDesc.Format != rd.Format ||
            g_inj.drawTargetDesc.MipLevels != rd.MipLevels)
        {
            D3D12_RESOURCE_DESC td = rd;
            td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, td.Alignment = 0;
            D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT };
            InjRetire(g_inj.drawTarget);
            if (FAILED(g_inj.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_inj.drawTarget))))
            {
                Log("URTI inject: no image of URTI's own to draw into (%llux%u format %d)", (unsigned long long)rd.Width, rd.Height, int(rd.Format));
                return nullptr;
            }
            g_inj.drawTargetDesc = rd, g_inj.drawTargetState = D3D12_RESOURCE_STATE_COPY_DEST;
            Log("URTI inject: the game's image cannot be drawn into (compute passes only): URTI draws into its own %llux%u and copies it back",
                (unsigned long long)rd.Width, rd.Height);
        }
    }
    ID3D12Resource* target = drawable ? colour : g_inj.drawTarget.Get();
    D3D12_RENDER_TARGET_VIEW_DESC vd = {};
    vd.Format = f, vd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_inj.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    g_inj.device->CreateRenderTargetView(target, &vd, rtv);
    if (!into && (FAILED(g_inj.alloc[k]->Reset()) || FAILED(g_inj.list->Reset(g_inj.alloc[k].Get(), pso))))
        return nullptr;
    ID3D12GraphicsCommandList* l = into ? into : g_inj.list.Get();
    if (into)
        l->SetPipelineState(pso);
    const D3D12_VIEWPORT vp = { 0, 0, float(rd.Width), float(rd.Height), 0, 1 };
    const D3D12_RECT sc = { 0, 0, LONG(rd.Width), LONG(rd.Height) };
    if (!composite)
    {
        l->SetGraphicsRootSignature(g_inj.rs.Get());
        const float c[4] = { float(rd.Width), float(rd.Height), 1.0f, 0.0f };
        l->SetGraphicsRoot32BitConstants(0, 4, c, 0);
        l->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        l->RSSetViewports(1, &vp), l->RSSetScissorRects(1, &sc);
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        l->DrawInstanced(3, 1, 0, 0);
    }
    else
    {
        if (drawable)
            InjTransition(l, colour, mark.colourState, D3D12_RESOURCE_STATE_RENDER_TARGET);
        else
        {
            // the game's image into URTI's own (alpha included: the composite writes colour only)
            InjTransition(l, colour, mark.colourState, D3D12_RESOURCE_STATE_COPY_SOURCE);
            InjTransition(l, target, g_inj.drawTargetState, D3D12_RESOURCE_STATE_COPY_DEST);
            l->CopyResource(target, colour);
            InjTransition(l, target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        // 1. copies: this frame's colour (the source of the next frame's reflections, and this pass's input) and the motion vectors
        if (g_inj.colourW != rd.Width || g_inj.colourH != rd.Height)
            g_inj.prevValid = false, g_inj.colourW = uint32_t(rd.Width), g_inj.colourH = rd.Height;
        const uint32_t cur = g_inj.cur;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT cfp = {}, mfp = {};
        ID3D12Resource* motion = reinterpret_cast<ID3D12Resource*>(mark.motion);
        // both colour copies the same size (the previous one is read with this frame's layout: a smaller one read past its end brings the GPU down)
        UINT64 colourTotal = 0;
        g_inj.device->GetCopyableFootprints(&rd, 0, 1, 0, &cfp, nullptr, nullptr, &colourTotal);
        if (g_inj.colourBytes < colourTotal)
        {
            for (int k2 = 0; k2 < 2; k2++)
                InjRetire(g_inj.colour[k2]), g_inj.colour[k2] = MakeBuffer(g_inj.device.Get(), colourTotal, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST), g_inj.colourState[k2] = D3D12_RESOURCE_STATE_COPY_DEST;
            g_inj.colourBytes = g_inj.colour[0] && g_inj.colour[1] ? colourTotal : 0;
            g_inj.prevValid = false;
        }
        // (no motion vectors from the game: the composite computes the camera's own motion from the depth)
        const bool motionOk = motion && InjCopyTarget(g_inj.motion, g_inj.motionBytes, g_inj.motionState, motion, mfp);
        const bool copies = g_inj.colourBytes >= colourTotal;
        if (copies && !motionOk)
            g_injOwnMotion++;
        g_injGameMvSeen = motionOk;
        if (!motionOk)
            mfp.Footprint.Width = mfp.Footprint.Height = 1, mfp.Footprint.RowPitch = 0; // (the shader reads no motion buffer then: a single texel)
        if (copies)
        {
            InjTransition(l, g_inj.colour[cur].Get(), g_inj.colourState[cur], D3D12_RESOURCE_STATE_COPY_DEST);
            InjTransition(l, target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
            dst.pResource = g_inj.colour[cur].Get(), dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, dst.PlacedFootprint = cfp;
            src.pResource = target, src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, src.SubresourceIndex = 0;
            l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            InjTransition(l, target, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
            const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            InjTransition(l, g_inj.colour[cur].Get(), D3D12_RESOURCE_STATE_COPY_DEST, read);
            g_inj.colourState[cur] = read;
            if (motionOk)
            {
                InjTransition(l, g_inj.motion.Get(), g_inj.motionState, D3D12_RESOURCE_STATE_COPY_DEST);
                InjTransition(l, motion, mark.motionState, D3D12_RESOURCE_STATE_COPY_SOURCE);
                dst.pResource = g_inj.motion.Get(), dst.PlacedFootprint = mfp;
                src.pResource = motion;
                l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                InjTransition(l, motion, D3D12_RESOURCE_STATE_COPY_SOURCE, mark.motionState);
                InjTransition(l, g_inj.motion.Get(), D3D12_RESOURCE_STATE_COPY_DEST, read);
                g_inj.motionState = read;
                g_inj.motionPitch = mfp.Footprint.RowPitch, g_inj.motionW = mfp.Footprint.Width, g_inj.motionH = mfp.Footprint.Height, g_inj.motionPresent = g_injPresent.load();
            }
            // 1b. this frame's depth (its depth plane: occlusion from the depth, everything on screen, Nanite's scenery included)
            bool depthOk = false;
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT dfp = {};
            if (!mark.depth)
                g_injNoDepthMark++;
            else if (!camOk)
                g_injNoCam++;
            if (ID3D12Resource* depth = reinterpret_cast<ID3D12Resource*>(mark.depth); depth && camOk && (InjAo() > 0 || InjSsr() > 0 || InjGi() > 0))
            {
                const D3D12_RESOURCE_DESC dd = depth->GetDesc();
                UINT64 total = 0;
                g_inj.device->GetCopyableFootprints(&dd, 0, 1, 0, &dfp, nullptr, nullptr, &total);
                if (!g_inj.depth || g_inj.depthBytes < total)
                {
                    InjRetire(g_inj.depth);
                    g_inj.depth = MakeBuffer(g_inj.device.Get(), total, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
                    g_inj.depthBytes = g_inj.depth ? total : 0, g_inj.depthStateOwn = D3D12_RESOURCE_STATE_COPY_DEST;
                }
                if (g_inj.depth && dfp.Footprint.Width == rd.Width && dfp.Footprint.Height >= rd.Height)
                {
                    InjTransition(l, g_inj.depth.Get(), g_inj.depthStateOwn, D3D12_RESOURCE_STATE_COPY_DEST);
                    InjTransition(l, depth, mark.depthState, D3D12_RESOURCE_STATE_COPY_SOURCE, 0);
                    dst.pResource = g_inj.depth.Get(), dst.PlacedFootprint = dfp;
                    src.pResource = depth, src.SubresourceIndex = 0;
                    l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                    InjTransition(l, depth, D3D12_RESOURCE_STATE_COPY_SOURCE, mark.depthState, 0);
                    InjTransition(l, g_inj.depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, read);
                    g_inj.depthStateOwn = read;
                    depthOk = true;
                }
                else
                    g_injDepthSize++;
            }
            // 1b'. the world map: this frame's surfaces written into it (its exact camera)
            bool worldOk = false;
            // (not inside the game's list: its compute root signature, the upscaler's, would be replaced)
            if (!into && g_injWorld && depthOk && mark.hasCam && !g_inj.worldFailed && g_injUserOn.load(std::memory_order_relaxed))
            {
                if (!g_inj.world)
                {
                    g_inj.worldFailed = true;
                    D3D12_ROOT_PARAMETER wp[4] = {};
                    wp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV, wp[0].Descriptor.ShaderRegister = 0;
                    wp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV, wp[1].Descriptor.ShaderRegister = 1;
                    wp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV, wp[2].Descriptor.ShaderRegister = 0;
                    wp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV, wp[3].Descriptor.ShaderRegister = 0;
                    D3D12_ROOT_SIGNATURE_DESC wd = { 4, wp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
                    ComPtr<ID3DBlob> blob, error;
                    D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
                    D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT };
                    D3D12_RESOURCE_DESC bd = {};
                    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, bd.Width = 3ull * 128 * 128 * 128 * 8, bd.Height = 1, bd.DepthOrArraySize = 1, bd.MipLevels = 1;
                    bd.SampleDesc.Count = 1, bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    if (SUCCEEDED(D3D12SerializeRootSignature(&wd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) &&
                        SUCCEEDED(g_inj.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g_inj.rsWorld))))
                    {
                        cd.pRootSignature = g_inj.rsWorld.Get(), cd.CS = { g_world_update_cs, sizeof(g_world_update_cs) };
                        if (SUCCEEDED(g_inj.device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&g_inj.psoWorld))) &&
                            SUCCEEDED(g_inj.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&g_inj.world))))
                        {
                            g_inj.worldFailed = false;
                            for (auto& cb : g_inj.worldConstants)
                                if (!(cb = MakeBuffer(g_inj.device.Get(), 256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ)))
                                    g_inj.worldFailed = true;
                        }
                    }
                    Log("URTI inject: world map %s (3 x 128^3 cells, %.0f MB)", g_inj.worldFailed ? "refused" : "ready", double(bd.Width) / 1048576.0);
                }
                if (!g_inj.worldFailed)
                {
                    const float* mc = mark.cam;
                    const float unitW = g_engine.load() == Engine::unreal ? 0.01f : 1.0f;
                    const uint32_t step = 2;
                    struct
                    {
                        uint32_t width, height, depthPitch, colourPitch, colourFormat, frameIndex;
                        float nearM, p00, p11, jx, jy, camX, camY, camZ, right[3], up[3], fwd[3], maxDistance;
                        uint32_t step;
                    } wc = { uint32_t(rd.Width), rd.Height, dfp.Footprint.RowPitch, cfp.Footprint.RowPitch, rd.Format == DXGI_FORMAT_R11G11B10_FLOAT ? 0u : 1u,
                             g_inj.frameIndex, mc[14] * unitW, mc[0], mc[5], -mc[8], -mc[9], mc[28] * unitW, mc[29] * unitW, mc[30] * unitW, { mc[16], mc[17], mc[18] },
                             { mc[20], mc[21], mc[22] }, { -mc[24], -mc[25], -mc[26] }, g_injWorldDist, step };
                    void* cbData = nullptr;
                    if (SUCCEEDED(g_inj.worldConstants[k]->Map(0, nullptr, &cbData)) && cbData)
                    {
                        std::memcpy(cbData, &wc, sizeof(wc));
                        g_inj.worldConstants[k]->Unmap(0, nullptr);
                        l->SetComputeRootSignature(g_inj.rsWorld.Get());
                        l->SetPipelineState(g_inj.psoWorld.Get());
                        l->SetComputeRootShaderResourceView(0, g_inj.depth->GetGPUVirtualAddress());
                        l->SetComputeRootShaderResourceView(1, g_inj.colour[cur]->GetGPUVirtualAddress());
                        l->SetComputeRootUnorderedAccessView(2, g_inj.world->GetGPUVirtualAddress());
                        l->SetComputeRootConstantBufferView(3, g_inj.worldConstants[k]->GetGPUVirtualAddress());
                        l->Dispatch(UINT((rd.Width / step + 7) / 8), UINT((rd.Height / step + 7) / 8), 1);
                        l->SetPipelineState(pso); // (back to the composite's)
                        InjTransition(l, g_inj.world.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read);
                        worldOk = true;
                        g_injWorldUpdates++;
                    }
                }
            }
            // 1c. this frame's material and normals, for the reflections traced in the depth
            const bool ssrOk = depthOk && (InjSsr() > 0 || InjGi() > 0) && in.menuRefl && in.material && in.gnormal && in.matWidth == rd.Width && in.matHeight >= rd.Height &&
                               in.gnWidth == rd.Width && in.gnHeight >= rd.Height && g_injPresent.load() <= in.present + 8;
            if (depthOk)
            {
                g_injDepthUsed++;
                if (!in.material)
                    g_injNoMaterial++;
                else if (!in.gnormal)
                    g_injNoNormals++;
                else if (!ssrOk)
                    g_injGbufSize++;
            }
            // 1c'. the surfaces' own colour, this frame's
            const bool albOk = depthOk && (InjGi() > 0 || InjAoBounce() > 0 || (g_injFlags & 524288u)) && in.gbAlbedo && in.gbAlbWidth == rd.Width && in.gbAlbHeight >= rd.Height &&
                               g_injPresent.load() <= in.present + 8;
            if (albOk)
            {
                g_injGiUsed++;
                InjTransition(l, in.gbAlbedo.Get(), D3D12_RESOURCE_STATE_COPY_DEST, read);
            }
            if (ssrOk)
            {
                g_injSsrUsed++;
                InjTransition(l, in.material.Get(), D3D12_RESOURCE_STATE_COPY_DEST, read);
                InjTransition(l, in.gnormal.Get(), D3D12_RESOURCE_STATE_COPY_DEST, read);
            }
            // 1d. URTI's history: the previous one read, this one written (16 bytes per pixel)
            const uint64_t histNeed = uint64_t(rd.Width) * rd.Height * 32;
            if (g_inj.histBytes != histNeed)
            {
                D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT };
                D3D12_RESOURCE_DESC bd = {};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, bd.Width = histNeed, bd.Height = 1, bd.DepthOrArraySize = 1, bd.MipLevels = 1;
                bd.SampleDesc.Count = 1, bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                for (int h = 0; h < 2; h++)
                {
                    InjRetire(g_inj.hist[h]);
                    if (FAILED(g_inj.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&g_inj.hist[h]))))
                        g_inj.hist[h] = nullptr;
                    g_inj.histState[h] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                }
                g_inj.histBytes = g_inj.hist[0] && g_inj.hist[1] ? histNeed : 0;
                g_inj.histWritten = false;
            }
            const bool histOk = g_inj.histBytes == histNeed;
            if (!g_inj.env)
            {
                D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT };
                D3D12_RESOURCE_DESC bd = {};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, bd.Width = 256 * 128 * 8, bd.Height = 1, bd.DepthOrArraySize = 1, bd.MipLevels = 1;
                bd.SampleDesc.Count = 1, bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                if (FAILED(g_inj.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&g_inj.env))))
                    g_inj.env = nullptr;
                else
                {
                    // cleared once: the cells looking down (never written: no far pixel there) held other colours, and metal windows facing
                    // the camera reflected them red and green
                    void* z = nullptr;
                    g_inj.envZero = MakeBuffer(g_inj.device.Get(), bd.Width, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
                    if (g_inj.envZero && SUCCEEDED(g_inj.envZero->Map(0, nullptr, &z)) && z)
                    {
                        std::memset(z, 0, size_t(bd.Width));
                        g_inj.envZero->Unmap(0, nullptr);
                        InjTransition(l, g_inj.env.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                        l->CopyBufferRegion(g_inj.env.Get(), 0, g_inj.envZero.Get(), 0, bd.Width);
                        InjTransition(l, g_inj.env.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        Log("URTI inject: environment probe 256x128 (reflections the screen misses)");
                    }
                    else
                        g_inj.env = nullptr;
                }
            }
            const bool envOk = g_inj.env && depthOk && InjEnv() > 0;
            const uint32_t hOut = g_inj.histCur, hIn = hOut ^ 1;
            const bool histPrevOk = histOk && g_inj.histWritten && g_injHistory;
            bool histDone = false;
            // 2. URTI's composite over the colour
            if (histOk && composite && !g_injOff && g_injUserOn.load(std::memory_order_relaxed) && (inputs || depthOk))
            {
                InjTransition(l, g_inj.hist[hOut].Get(), g_inj.histState[hOut], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                g_inj.histState[hOut] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                InjTransition(l, g_inj.hist[hIn].Get(), g_inj.histState[hIn], read);
                g_inj.histState[hIn] = read;
                const bool prev = g_inj.prevValid && g_inj.colour[cur ^ 1] && g_inj.colourState[cur ^ 1] == read;
                const bool refl = inputs && in.hasRefl && in.refl && in.reflStrength > 0;
                const bool bounce = inputs && in.hasBounce && in.bounce && in.albedo && in.bounceStrength > 0;
                ID3D12Resource* any = g_inj.colour[cur].Get();
                l->SetGraphicsRootSignature(g_inj.rsComposite.Get());
                l->SetGraphicsRootShaderResourceView(0, g_inj.colour[cur]->GetGPUVirtualAddress());
                l->SetGraphicsRootShaderResourceView(1, (prev ? g_inj.colour[cur ^ 1] : g_inj.colour[cur])->GetGPUVirtualAddress());
                l->SetGraphicsRootShaderResourceView(2, (motionOk ? g_inj.motion.Get() : any)->GetGPUVirtualAddress());
                l->SetGraphicsRootShaderResourceView(3, (inputs ? in.mask.Get() : any)->GetGPUVirtualAddress());
                l->SetGraphicsRootShaderResourceView(4, (refl ? in.refl.Get() : any)->GetGPUVirtualAddress());
                l->SetGraphicsRootShaderResourceView(5, (bounce ? in.bounce.Get() : any)->GetGPUVirtualAddress());
                l->SetGraphicsRootShaderResourceView(6, (bounce ? in.albedo.Get() : any)->GetGPUVirtualAddress());
                l->SetGraphicsRootShaderResourceView(7, (depthOk ? g_inj.depth.Get() : any)->GetGPUVirtualAddress());
                l->SetGraphicsRootShaderResourceView(8, (ssrOk ? in.material.Get() : any)->GetGPUVirtualAddress());
                l->SetGraphicsRootShaderResourceView(9, (ssrOk ? in.gnormal.Get() : any)->GetGPUVirtualAddress());
                l->SetGraphicsRootShaderResourceView(10, (worldOk ? g_inj.world.Get() : any)->GetGPUVirtualAddress());
                l->SetGraphicsRootShaderResourceView(11, g_inj.hist[hIn]->GetGPUVirtualAddress());
                l->SetGraphicsRootShaderResourceView(12, (albOk ? in.gbAlbedo.Get() : any)->GetGPUVirtualAddress());
                struct
                {
                    uint32_t width, height, curPitch, colourFormat, mvPitch, mvWidth, mvHeight, maskWidth, maskHeight, maskPitch, albedoPitch, flags;
                    float occlusion, reflStrength, bounceStrength, mvScaleX, mvScaleY, darkMax;
                    uint32_t depthPitch, frameIndex;
                    float nearM, p00, p11, jx, jy, aoRadius, aoStrength, aoFadeStart, aoFadeEnd;
                    uint32_t matPitch, gnPitch;
                    float right[3], up[3], fwd[3], roughMax, ssrStrength, wet, worldUp[3], camPos[3], envMinDist, envStrength;
                    uint32_t albPitch;
                    float giStrength, giRadius, aoBounce, giMean[3];
                    float prevRight[3], prevUp[3], prevFwd[3], prevPos[3], prevP00, prevP11;
                } cc = { uint32_t(rd.Width), rd.Height, cfp.Footprint.RowPitch, f == DXGI_FORMAT_R11G11B10_FLOAT ? 0u : 1u, mfp.Footprint.RowPitch, mfp.Footprint.Width,
                         mfp.Footprint.Height, inputs ? in.maskWidth : 1u, inputs ? in.maskHeight : 1u, in.maskPitch, in.albedoPitch,
                         (prev ? 1u : 0u) | (refl ? 2u : 0u) | (bounce ? 4u : 0u) | (g_injFlags & (8u | 16u | 256u | 512u | 1024u | (worldOk ? 4096u : 0u) | (g_inj.env ? 32768u : 0u) | 262144u | 524288u)) | (inputs ? 32u : 0u) | (depthOk ? 64u : 0u) | (ssrOk ? 128u : 0u) |
                             (worldOk ? 2048u : 0u) | (histPrevOk ? 8192u : 0u) | (envOk ? 16384u : 0u) | (albOk ? 65536u : 0u) | (albOk && in.gbAlbBgra ? 131072u : 0u) | (motionOk && !g_injUseOwnMotion ? 0u : 1048576u) | (motionOk ? 2097152u : 0u) | (g_injDepthNormals ? 4194304u : 0u),
                         inputs ? in.occlusion * g_injOcclusion : 0.0f, inputs ? in.reflStrength * g_injRefl : 0.0f, inputs ? in.bounceStrength : 0.0f,
                         g_injMvScale[0], g_injMvScale[1], g_injDarkMax, dfp.Footprint.RowPitch, g_inj.frameIndex++,
                         // (URTI's camera form: jitter of opposite sign to Unreal's)
                         cam.b * unit, cam.p00, cam.p11, -cam.jx, -cam.jy, g_injAoRadius, InjAo(), g_injAoFade[0], g_injAoFade[1],
                         in.matPitch, in.gnPitch, { cam.right[0], cam.right[1], cam.right[2] }, { cam.up[0], cam.up[1], cam.up[2] },
                         { -cam.back[0], -cam.back[1], -cam.back[2] }, g_injRoughMax, InjSsr(), g_injWet,
                         // (Unreal's world: z up; in camera space, its components along the camera's axes)
                         { cam.right[2], cam.up[2], -cam.back[2] }, { cam.pos[0] * unit, cam.pos[1] * unit, cam.pos[2] * unit }, g_injEnvDist, InjEnv(), in.gbAlbPitch, InjGi(), g_injGiRadius, InjAoBounce(), { g_injGiMean[0], g_injGiMean[1], g_injGiMean[2] },
                         { g_inj.prevCam.right[0], g_inj.prevCam.right[1], g_inj.prevCam.right[2] }, { g_inj.prevCam.up[0], g_inj.prevCam.up[1], g_inj.prevCam.up[2] },
                         { -g_inj.prevCam.back[0], -g_inj.prevCam.back[1], -g_inj.prevCam.back[2] },
                         { g_inj.prevCam.pos[0] * unit, g_inj.prevCam.pos[1] * unit, g_inj.prevCam.pos[2] * unit }, g_inj.prevCam.p00, g_inj.prevCam.p11 };
                g_inj.prevCam = cam;
                void* cbData = nullptr;
                if (FAILED(g_inj.constants[k]->Map(0, nullptr, &cbData)) || !cbData)
                    return nullptr;
                std::memcpy(cbData, &cc, sizeof(cc));
                g_inj.constants[k]->Unmap(0, nullptr);
                InjTransition(l, g_inj.mvCheck.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                l->CopyBufferRegion(g_inj.mvCheck.Get(), 0, g_inj.mvZeros.Get(), 0, 256);
                InjTransition(l, g_inj.mvCheck.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                l->SetGraphicsRootUnorderedAccessView(13, g_inj.mvCheck->GetGPUVirtualAddress());
                l->SetGraphicsRootUnorderedAccessView(14, g_inj.hist[hOut]->GetGPUVirtualAddress());
                l->SetGraphicsRootUnorderedAccessView(15, (g_inj.env ? g_inj.env : g_inj.hist[hOut])->GetGPUVirtualAddress());
                l->SetGraphicsRootConstantBufferView(16, g_inj.constants[k]->GetGPUVirtualAddress());
                if (g_inj.env)
                {
                    // (the previous frame's writes finished before this one reads)
                    D3D12_RESOURCE_BARRIER ub = {};
                    ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV, ub.UAV.pResource = g_inj.env.Get();
                    l->ResourceBarrier(1, &ub);
                }
                l->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                l->RSSetViewports(1, &vp), l->RSSetScissorRects(1, &sc);
                l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                l->DrawInstanced(3, 1, 0, 0);
                InjTransition(l, g_inj.mvCheck.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                l->CopyBufferRegion(g_inj.mvReadback[k].Get(), 0, g_inj.mvCheck.Get(), 0, 256);
                InjTransition(l, g_inj.mvCheck.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                g_inj.mvReadbackFull[k] = true;
                g_injComposited++;
                histDone = true;
            }
            if (albOk)
                InjTransition(l, in.gbAlbedo.Get(), read, D3D12_RESOURCE_STATE_COPY_DEST);
            if (ssrOk)
            {
                InjTransition(l, in.material.Get(), read, D3D12_RESOURCE_STATE_COPY_DEST);
                InjTransition(l, in.gnormal.Get(), read, D3D12_RESOURCE_STATE_COPY_DEST);
            }
            if (worldOk)
                InjTransition(l, g_inj.world.Get(), read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            // (a frame without the composite: the next one starts its history again)
            g_inj.histWritten = histDone;
            if (histDone)
                g_inj.histCur ^= 1;
            g_inj.prevValid = true, g_inj.cur ^= 1;
        }
        if (drawable)
            InjTransition(l, colour, D3D12_RESOURCE_STATE_RENDER_TARGET, mark.colourState);
        else
        {
            // URTI's image back into the game's
            InjTransition(l, target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
            InjTransition(l, colour, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            l->CopyResource(colour, target);
            InjTransition(l, colour, D3D12_RESOURCE_STATE_COPY_DEST, mark.colourState);
            g_inj.drawTargetState = D3D12_RESOURCE_STATE_COPY_SOURCE;
        }
    }
    if (!into && FAILED(l->Close()))
        return nullptr;
    g_inj.next++;
    return l;
}

// the game's motion vectors of this frame (those it gives its upscaler: exact, moving characters included), for URTI's computation:
// buffer in the shader resource state, rows of *pitch bytes, *rows rows (false: none recent, or another size)
bool InjMotion(uint32_t width, uint32_t height, ComPtr<ID3D12Resource>& res, uint32_t& pitch, uint32_t& rows)
{
    if (g_injMode != 2)
        return false;
    std::lock_guard<std::mutex> lock(g_injGpuMutex);
    if (!g_inj.motion || g_inj.motionW != width || g_inj.motionH > height || g_inj.motionH + 8 < height || g_injPresent.load() > g_inj.motionPresent + 2)
        return false;
    res = g_inj.motion, pitch = g_inj.motionPitch, rows = g_inj.motionH;
    return true;
}

using PFN_InjExecute = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
PFN_InjExecute g_injExecute = nullptr;
void STDMETHODCALLTYPE InjHookExecute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
    UINT at = count;
    InjMark mark;
    // (URTI's device objects made on the first graphics queue: the injection inside the game's lists needs them too)
    if (g_injMode == 2 && !g_inj.list && !g_inj.failed && queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT)
    {
        std::lock_guard<std::mutex> gl(g_injGpuMutex);
        InjCreate(queue);
    }
    if (g_injMode && count)
    {
        std::lock_guard<std::mutex> lock(g_injMutex);
        if (!g_injMarks.empty())
            for (UINT i = 0; i < count && at == count; i++)
                if (const auto it = g_injMarks.find(reinterpret_cast<uint64_t>(lists[i])); it != g_injMarks.end())
                {
                    mark = it->second, at = i;
                    g_injMarks.erase(it);
                }
        // once per present, on the graphics queue
        if (at < count && (g_injDonePresent == g_injPresent.load() || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT))
            at = count, g_injRefused++;
        if (at < count)
            g_injDonePresent = g_injPresent.load();
    }
    std::unique_lock<std::mutex> gpuLock(g_injGpuMutex, std::defer_lock);
    if (at < count)
        gpuLock.lock();
    if (at == count || !InjCreate(queue))
    {
        g_injExecute(queue, count, lists);
        return;
    }
    ID3D12CommandList* ours = InjRecord(mark);
    if (!ours)
    {
        g_injExecute(queue, count, lists);
        return;
    }
    if (at > 0)
        g_injExecute(queue, at, lists);
    g_injExecute(queue, 1, &ours);
    queue->Signal(g_inj.fence.Get(), ++g_inj.fenceValue);
    g_inj.allocDone[(g_inj.next - 1) % kInjRing] = g_inj.fenceValue;
    g_injExecute(queue, count - at, lists + at);
    g_injDone++;
    g_injBarrierPresent = g_injPresent.load();
}

void InjInitQueue(command_queue* queue)
{
    static std::atomic<bool> done{ false };
    if (!g_injMode || queue->get_device()->get_api() != device_api::d3d12 || done.exchange(true))
        return;
    PatchVtable(reinterpret_cast<void*>(queue->get_native()), 10, reinterpret_cast<void*>(&InjHookExecute), reinterpret_cast<void**>(&g_injExecute), "ExecuteCommandLists (injection)");
}

// the player's keys (URTI's menu, section Keys; urti.ini inject_key_<name>=<virtual key>,<modifiers: 1 Ctrl, 2 Shift, 4 Alt>): each turns one
// switch on or off, at the moment its key goes down with exactly its modifiers, while the game's window is in front
struct InjBind
{
    const char* name;  // in the menu
    const char* key;   // in urti.ini
    bool* target;
    bool invert;       // (URTI's own switch is "off")
    int vk, mods;
};
InjBind g_injBinds[] = {
    { "URTI on / off (before / after)", "inject_key_urti=", &g_injOff, true, VK_F7, 1 },
    { "Ambient occlusion", "inject_key_ao=", &g_injSw.ao, false, 0, 0 },
    { "Coloured occlusion", "inject_key_ao_bounce=", &g_injSw.aoBounce, false, 0, 0 },
    { "Reflections", "inject_key_ssr=", &g_injSw.ssr, false, 0, 0 },
    { "Light bounce", "inject_key_gi=", &g_injSw.gi, false, 0, 0 },
};
constexpr int kInjBinds = int(sizeof(g_injBinds) / sizeof(g_injBinds[0]));
int g_injCapture = -1; // the key being chosen in the menu (-1: none)
uint64_t g_injOverlayTime = 0; // when URTI's menu was last drawn (ms): a choice left waiting half a second after the menu closed is cancelled
// (counted in presents, two of them, frame generation's presents between two drawings of the menu cancelled every choice at once)

int InjMods()
{
    return ((GetAsyncKeyState(VK_CONTROL) & 0x8000) ? 1 : 0) | ((GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 2 : 0) | ((GetAsyncKeyState(VK_MENU) & 0x8000) ? 4 : 0);
}

std::string InjKeyName(int vk, int mods)
{
    if (!vk)
        return "none";
    std::string s = std::string(mods & 1 ? "Ctrl+" : "") + (mods & 2 ? "Shift+" : "") + (mods & 4 ? "Alt+" : "");
    char name[64] = {};
    LONG scan = LONG(MapVirtualKeyA(UINT(vk), MAPVK_VK_TO_VSC)) << 16;
    // (keys of the extended block: arrows, Insert, Delete, Home, End, page keys)
    if ((vk >= VK_PRIOR && vk <= VK_DOWN) || vk == VK_INSERT || vk == VK_DELETE || vk == VK_DIVIDE || vk == VK_NUMLOCK)
        scan |= 1 << 24;
    if (GetKeyNameTextA(scan, name, sizeof(name)) > 0)
        return s + name;
    std::snprintf(name, sizeof(name), "key %d", vk);
    return s + name;
}

// ReShade's own keys (ReShade.ini beside the game: KeyOverlay, KeyEffects, KeyScreenshot, as virtual key and Ctrl, Shift, Alt): never one of
// URTI's. Stellar Blade: the key pressed to close the menu was taken for URTI's, which then went off every time the menu closed
bool InjReshadeKey(int vk, int mods)
{
    static std::vector<std::pair<int, int>> keys;
    static bool read = false;
    if (!read)
    {
        read = true;
        std::ifstream ini(g_dir + "\\ReShade.ini");
        for (std::string line; std::getline(ini, line);)
            for (const char* k : { "KeyOverlay=", "KeyEffects=", "KeyScreenshot=", "KeyReload=", "KeyNextPreset=", "KeyPreviousPreset=" })
                if (line.rfind(k, 0) == 0)
                {
                    int v = 0, c = 0, s = 0, a = 0;
                    if (std::sscanf(line.c_str() + std::strlen(k), "%d,%d,%d,%d", &v, &c, &s, &a) >= 1 && v)
                        keys.emplace_back(v, (c ? 1 : 0) | (s ? 2 : 0) | (a ? 4 : 0));
                }
        if (keys.empty())
            keys.emplace_back(VK_HOME, 0); // (ReShade's default menu key)
    }
    for (const auto& [v, m] : keys)
        if (v == vk && m == mods)
            return true;
    return false;
}

// ImGui's key -> Windows' virtual key (0: not one URTI takes). While its menu is open ReShade keeps the keyboard from the game, and
// GetAsyncKeyState answers nothing then: the key chosen in the menu is read from ImGui, which ReShade feeds
int InjVkOf(int k)
{
    if (k >= ImGuiKey_0 && k <= ImGuiKey_9)
        return '0' + (k - ImGuiKey_0);
    if (k >= ImGuiKey_A && k <= ImGuiKey_Z)
        return 'A' + (k - ImGuiKey_A);
    if (k >= ImGuiKey_F1 && k <= ImGuiKey_F24)
        return VK_F1 + (k - ImGuiKey_F1);
    if (k >= ImGuiKey_Keypad0 && k <= ImGuiKey_Keypad9)
        return VK_NUMPAD0 + (k - ImGuiKey_Keypad0);
    switch (k)
    {
    case ImGuiKey_Tab: return VK_TAB;
    case ImGuiKey_LeftArrow: return VK_LEFT;
    case ImGuiKey_RightArrow: return VK_RIGHT;
    case ImGuiKey_UpArrow: return VK_UP;
    case ImGuiKey_DownArrow: return VK_DOWN;
    case ImGuiKey_PageUp: return VK_PRIOR;
    case ImGuiKey_PageDown: return VK_NEXT;
    case ImGuiKey_Home: return VK_HOME;
    case ImGuiKey_End: return VK_END;
    case ImGuiKey_Insert: return VK_INSERT;
    case ImGuiKey_Delete: return VK_DELETE;
    case ImGuiKey_Backspace: return VK_BACK;
    case ImGuiKey_Space: return VK_SPACE;
    case ImGuiKey_Enter: return VK_RETURN;
    case ImGuiKey_Escape: return VK_ESCAPE;
    case ImGuiKey_Menu: return VK_APPS;
    case ImGuiKey_Apostrophe: return VK_OEM_7;
    case ImGuiKey_Comma: return VK_OEM_COMMA;
    case ImGuiKey_Minus: return VK_OEM_MINUS;
    case ImGuiKey_Period: return VK_OEM_PERIOD;
    case ImGuiKey_Slash: return VK_OEM_2;
    case ImGuiKey_Semicolon: return VK_OEM_1;
    case ImGuiKey_Equal: return VK_OEM_PLUS;
    case ImGuiKey_LeftBracket: return VK_OEM_4;
    case ImGuiKey_Backslash: return VK_OEM_5;
    case ImGuiKey_RightBracket: return VK_OEM_6;
    case ImGuiKey_GraveAccent: return VK_OEM_3;
    case ImGuiKey_ScrollLock: return VK_SCROLL;
    case ImGuiKey_Pause: return VK_PAUSE;
    case ImGuiKey_KeypadDecimal: return VK_DECIMAL;
    case ImGuiKey_KeypadDivide: return VK_DIVIDE;
    case ImGuiKey_KeypadMultiply: return VK_MULTIPLY;
    case ImGuiKey_KeypadSubtract: return VK_SUBTRACT;
    case ImGuiKey_KeypadAdd: return VK_ADD;
    case ImGuiKey_Oem102: return VK_OEM_102;
    default: return 0;
    }
}

void InjKeys()
{
    static bool was[kInjBinds] = {};
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    const bool front = pid == GetCurrentProcessId();
    const int mods = InjMods();
    if (g_injCapture >= 0 && GetTickCount64() > g_injOverlayTime + 500)
        g_injCapture = -1;
    for (int i = 0; i < kInjBinds; i++)
    {
        InjBind& b = g_injBinds[i];
        const bool down = b.vk && (GetAsyncKeyState(b.vk) & 0x8000) != 0;
        if (down && !was[i] && front && mods == b.mods && g_injCapture < 0 && !InjReshadeKey(b.vk, b.mods))
        {
            *b.target = !*b.target;
            Log("URTI inject: %s %s (%s)", b.name, (*b.target != b.invert) ? "on" : "off", InjKeyName(b.vk, b.mods).c_str());
        }
        was[i] = down;
    }
}

void InjReadIni(bool first)
{
    FILETIME& seen = g_injIniSeen;
    WIN32_FILE_ATTRIBUTE_DATA a = {};
    const std::string path = g_dir + "\\urti.ini";
    if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &a) || (!first && CompareFileTime(&a.ftLastWriteTime, &seen) == 0))
        return;
    seen = a.ftLastWriteTime;
    uint32_t flags = 0;
    // (inject_refl: URTI's own ray traced reflections, 0 by default: its rays see the characters only in Unreal Engine 5)
    float mv[2] = { 1.0f, 1.0f }, occ = 0.0f, refl = 0.0f, dark = 0.5f, ao = 0.7f, aoRadius = 1.0f, fade[2] = { 10.0f, 35.0f }, ssr = 1.0f, roughMax = 0.5f, wet = 0.0f,
          worldDist = 150.0f, env = 0.8f, envDist = 25.0f, gi = 0.5f, giRadius = 3.0f, aoBounce = 1.0f;
    bool world = false, frameCam = false, history = true, light = true;
    InjSwitches sw;
    int motionSrc = 0, normalSrc = 0;
    bool off = false, mvGiven = false;
    std::ifstream ini(path);
    for (std::string line; std::getline(ini, line);)
    {
        if (first && line.rfind("inject_test=", 0) == 0 && std::atoi(line.c_str() + 12) != 0)
            g_injMode = 1;
        if (first && line.rfind("inject=", 0) == 0 && std::atoi(line.c_str() + 7) != 0)
            g_injMode = 2;
        if (line.rfind("inject_mv=", 0) == 0)
            mvGiven = std::sscanf(line.c_str() + 10, "%f,%f", &mv[0], &mv[1]) == 2;
        if (line.rfind("inject_flags=", 0) == 0)
            flags = uint32_t(std::atoi(line.c_str() + 13));
        if (line.rfind("inject_occlusion=", 0) == 0)
            occ = float(std::atof(line.c_str() + 17));
        if (line.rfind("inject_refl=", 0) == 0)
            refl = float(std::atof(line.c_str() + 12));
        if (line.rfind("inject_light=", 0) == 0)
            light = std::atoi(line.c_str() + 13) != 0;
        if (line.rfind("inject_history=", 0) == 0)
            history = std::atoi(line.c_str() + 15) != 0;
        if (line.rfind("inject_frame_cam=", 0) == 0)
            frameCam = std::atoi(line.c_str() + 17) != 0;
        if (line.rfind("inject_world=", 0) == 0)
            world = std::atoi(line.c_str() + 13) != 0;
        if (line.rfind("inject_world_dist=", 0) == 0)
            worldDist = float(std::atof(line.c_str() + 18));
        if (line.rfind("inject_motion_src=", 0) == 0)
            motionSrc = std::atoi(line.c_str() + 18);
        if (line.rfind("inject_normal_src=", 0) == 0)
            normalSrc = std::atoi(line.c_str() + 18);
        if (line.rfind("inject_ao_on=", 0) == 0)
            sw.ao = std::atoi(line.c_str() + 13) != 0;
        if (line.rfind("inject_ao_bounce_on=", 0) == 0)
            sw.aoBounce = std::atoi(line.c_str() + 20) != 0;
        if (line.rfind("inject_gi_on=", 0) == 0)
            sw.gi = std::atoi(line.c_str() + 13) != 0;
        if (line.rfind("inject_ssr_on=", 0) == 0)
            sw.ssr = std::atoi(line.c_str() + 14) != 0;
        if (line.rfind("inject_env_on=", 0) == 0)
            sw.env = std::atoi(line.c_str() + 14) != 0;
        if (line.rfind("inject_gi=", 0) == 0)
            gi = float(std::atof(line.c_str() + 10));
        if (line.rfind("inject_gi_radius=", 0) == 0)
            giRadius = float(std::atof(line.c_str() + 17));
        if (line.rfind("inject_ao_bounce=", 0) == 0)
            aoBounce = float(std::atof(line.c_str() + 17));
        if (line.rfind("inject_env=", 0) == 0)
            env = float(std::atof(line.c_str() + 11));
        if (line.rfind("inject_env_dist=", 0) == 0)
            envDist = float(std::atof(line.c_str() + 16));
        if (line.rfind("inject_wet=", 0) == 0)
            wet = float(std::atof(line.c_str() + 11));
        if (line.rfind("inject_ssr=", 0) == 0)
            ssr = float(std::atof(line.c_str() + 11));
        if (line.rfind("inject_rough_max=", 0) == 0)
            roughMax = float(std::atof(line.c_str() + 17));
        if (line.rfind("inject_ao=", 0) == 0)
            ao = float(std::atof(line.c_str() + 10));
        if (line.rfind("inject_ao_radius=", 0) == 0)
            aoRadius = float(std::atof(line.c_str() + 17));
        if (line.rfind("inject_ao_fade=", 0) == 0)
            std::sscanf(line.c_str() + 15, "%f,%f", &fade[0], &fade[1]);
        if (line.rfind("inject_dark_max=", 0) == 0)
            dark = float(std::atof(line.c_str() + 16));
        if (line.rfind("inject_off=", 0) == 0)
            off = std::atoi(line.c_str() + 11) != 0;
        for (InjBind& b : g_injBinds)
            if (line.rfind(b.key, 0) == 0)
            {
                int vk = 0, mods = 0;
                if (std::sscanf(line.c_str() + std::strlen(b.key), "%d,%d", &vk, &mods) >= 1)
                    b.vk = std::clamp(vk, 0, 254), b.mods = mods & 7;
            }
    }
    g_injFlags = flags, g_injOcclusion = occ, g_injRefl = refl, g_injOff = off, g_injDarkMax = std::clamp(dark, 0.0f, 1.0f);
    if (world != g_injWorld)
        Log("URTI inject: world map %s", world ? "on" : "off");
    if (light != g_injLight)
        Log("URTI inject: light mode %s", light ? "on (URTI's own computation skipped)" : "off");
    g_injFrameCam = frameCam, g_injHistory = history, g_injLight = light, g_injSw = sw;
    g_injMotionSrc = std::clamp(motionSrc, 0, 2), g_injNormalSrc = std::clamp(normalSrc, 0, 2);
    if (g_injMotionSrc)
        g_injUseOwnMotion = g_injMotionSrc == 2;
    if (g_injNormalSrc)
        g_injDepthNormals = g_injNormalSrc == 2;
    g_injGi = std::clamp(gi, 0.0f, 4.0f), g_injGiRadius = std::clamp(giRadius, 0.25f, 20.0f), g_injAoBounce = std::clamp(aoBounce, 0.0f, 1.0f);
    g_injEnv = std::clamp(env, 0.0f, 2.0f), g_injEnvDist = std::clamp(envDist, 2.0f, 500.0f);
    g_injWorld = world, g_injWorldDist = std::clamp(worldDist, 10.0f, 500.0f);
    g_injSsr = std::clamp(ssr, 0.0f, 2.0f), g_injRoughMax = std::clamp(roughMax, 0.05f, 1.0f), g_injWet = std::clamp(wet, 0.0f, 1.0f);
    g_injAo = std::clamp(ao, 0.0f, 2.0f), g_injAoRadius = std::clamp(aoRadius, 0.1f, 5.0f), g_injAoFade[0] = std::max(fade[0], 0.0f), g_injAoFade[1] = std::max(fade[1], fade[0] + 1.0f);
    if (mvGiven || g_injMvFromIni)
        g_injMvScale[0] = mv[0], g_injMvScale[1] = mv[1];
    g_injMvFromIni = mvGiven;
    if (!first && g_injMode)
        Log("URTI inject: settings read again: %s, flags %u, motion vector scale %.3g, %.3g, occlusion x%.2f, reflections x%.2f", off ? "composite off" : "composite on", flags, mv[0],
            mv[1], occ, refl);
}

void InjPresent(swapchain* swap)
{
    if (!g_injMode)
        return;
    if (g_injPresent.load() % 60 == 0)
        InjReadIni(false);
    if (g_injMode == 2)
        InjKeys();
    if (g_injMode == 2 && !g_ngxHooked && g_injPresent.load() % 60 == 0)
        InjNgxHook();
    const resource_desc d = swap->get_device()->get_resource_desc(swap->get_current_back_buffer());
    g_injScreenW = d.texture.width, g_injScreenH = d.texture.height;
    const uint32_t p = g_injPresent.fetch_add(1) + 1;
    {
        static auto lastAt = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(now - lastAt).count();
        lastAt = now;
        if (ms > 0.5 && ms < 100.0)
        {
            std::lock_guard<std::mutex> lock(g_injMutex);
            g_injPresentMs = g_injPresentMs > 0.0 ? 0.95 * g_injPresentMs + 0.05 * ms : ms;
        }
    }
    // per present: B the barrier shape (URTI's list before the game's), L inside the game's list, . nothing (64 kept, logged with the counts)
    {
        static uint64_t last[5] = {}, lastStale = 0;
        static char seq[65] = {};
        static uint32_t at = 0;
        const uint64_t now[5] = { g_injAtMark.load(), g_injAtOutput.load(), g_injDone.load(), g_injInList.load(), g_injAtNgx.load() };
        const uint64_t stale = g_injOutputStale.load();
        int n = 0;
        char c = '.';
        for (int k = 0; k < 5; k++)
            if (now[k] > last[k])
                n += int(now[k] - last[k]), c = "IFBLN"[k], last[k] = now[k];
        if (n >= 2)
            c = n > 9 ? '+' : char('0' + n);
        else if (!n && stale > lastStale)
            c = 'o';
        lastStale = stale;
        std::memmove(seq, seq + 1, 63), seq[63] = c, seq[64] = 0;
        if (p % 600 == 0)
            Log("URTI inject: DLSS's calls %llu: taken %llu, others (frame generation...) %llu, on a list ReShade does not see %llu, images of unknown state %llu",
                (unsigned long long)g_ngxCalls.load(), (unsigned long long)g_ngxTaken.load(), (unsigned long long)g_ngxOther.load(), (unsigned long long)g_ngxUnseen.load(),
                (unsigned long long)g_ngxNoState.load());
        if (++at >= 64 && p % 600 == 0)
            Log("URTI inject: last 64 presents (N at DLSS's call, I inside the game's list at its upscaler's barrier, B before the game's list, L inside it at a lone "
                "output, o the upscaler's output alone not taken, . nothing, a digit: that many): %s; at the barrier %llu (given up %llu), at the output alone %llu, "
                "no fresh input %llu, input and output in two barriers %llu; a second composite refused in a frame: in its list %llu, too soon %llu, of which at the upscaler's barrier %llu (presents every %.2f ms)",
                seq, (unsigned long long)now[0], (unsigned long long)g_injAtMarkFailed.load(), (unsigned long long)now[1], (unsigned long long)stale,
                (unsigned long long)g_injSplit.load(), (unsigned long long)g_injSecondList.load(), (unsigned long long)g_injSecondTime.load(), (unsigned long long)g_injSecondAtMark.load(), g_injPresentMs);
    }
    if (p % 600 == 0)
        Log("URTI inject: from the depth: %llu injections with it, %llu with reflections; without depth announced %llu, without camera %llu, depth of another size %llu; "
            "reflections: no material copy %llu, no normals copy %llu, another size or old %llu; with the surfaces' colour (bounce, coloured occlusion) %llu; "
            "motion vectors or depth from an earlier barrier %llu, the camera's own motion (no motion vectors) %llu; other passes left alone %llu, G-buffer copies too old %llu; "
            "image from an earlier barrier %llu; inside the game's list before its upscaler %llu (no recent image %llu, upscaler on a compute queue %llu; in a list begun before its state was followed %llu)",
            (unsigned long long)g_injDepthUsed.load(), (unsigned long long)g_injSsrUsed.load(), (unsigned long long)g_injNoDepthMark.load(), (unsigned long long)g_injNoCam.load(),
            (unsigned long long)g_injDepthSize.load(), (unsigned long long)g_injNoMaterial.load(), (unsigned long long)g_injNoNormals.load(), (unsigned long long)g_injGbufSize.load(),
            (unsigned long long)g_injGiUsed.load(), (unsigned long long)g_injFromEarlier.load(), (unsigned long long)g_injOwnMotion.load(),
            (unsigned long long)g_injOtherPass.load(), (unsigned long long)g_injGbufOld.load(), (unsigned long long)g_injColourEarlier.load(),
            (unsigned long long)g_injInList.load(), (unsigned long long)g_injInListNoColour.load(), (unsigned long long)g_injInListCompute.load(),
            (unsigned long long)g_injStateUnknown.load());
    if (p % 600 == 0)
        Log("URTI inject: %llu lists marked, %llu injections (%llu with URTI's composite, %llu without a recent computation of which %llu a frame behind), %llu skipped (GPU behind), %llu refused (twice in a present or another queue)",
            (unsigned long long)g_injMarked.load(), (unsigned long long)g_injDone.load(), (unsigned long long)g_injComposited.load(), (unsigned long long)g_injNoInput.load(),
            (unsigned long long)g_injStale.load(),
            (unsigned long long)g_injBusy.load(), (unsigned long long)g_injRefused.load());
}

// URTI's menu (a tab of ReShade's overlay): every effect on or off at once, its strength, presets, a view of each layer, saved into urti.ini
void InjSaveIni()
{
    const std::string path = g_dir + "\\urti.ini";
    std::vector<std::string> keep;
    {
        std::ifstream in(path);
        for (std::string line; std::getline(in, line);)
        {
            static const char* managed[] = { "inject_off=", "inject_ao=", "inject_ao_radius=", "inject_dark_max=", "inject_ao_bounce=", "inject_gi=", "inject_gi_radius=",
                                             "inject_ssr=", "inject_rough_max=", "inject_env=", "inject_wet=", "inject_flags=", "inject_ao_on=", "inject_ao_bounce_on=",
                                             "inject_gi_on=", "inject_ssr_on=", "inject_env_on=", "inject_motion_src=", "inject_normal_src=" };
            bool ours = line.rfind("inject_key_", 0) == 0;
            for (const char* k : managed)
                ours |= line.rfind(k, 0) == 0;
            if (!ours && !line.empty())
                keep.push_back(line);
        }
    }
    std::ofstream out(path, std::ios::trunc);
    for (const auto& l : keep)
        out << l << "\n";
    char b[1024];
    std::snprintf(b, sizeof(b),
                  "inject_off=%d\ninject_ao_on=%d\ninject_ao=%.3f\ninject_ao_radius=%.3f\ninject_dark_max=%.3f\ninject_ao_bounce_on=%d\ninject_ao_bounce=%.3f\n"
                  "inject_gi_on=%d\ninject_gi=%.3f\ninject_gi_radius=%.3f\ninject_ssr_on=%d\ninject_ssr=%.3f\ninject_rough_max=%.3f\ninject_env_on=%d\ninject_env=%.3f\n"
                  "inject_wet=%.3f\ninject_flags=0\ninject_motion_src=%d\ninject_normal_src=%d\n",
                  g_injOff ? 1 : 0, g_injSw.ao ? 1 : 0, g_injAo, g_injAoRadius, g_injDarkMax, g_injSw.aoBounce ? 1 : 0, g_injAoBounce, g_injSw.gi ? 1 : 0, g_injGi,
                  g_injGiRadius, g_injSw.ssr ? 1 : 0, g_injSsr, g_injRoughMax, g_injSw.env ? 1 : 0, g_injEnv, g_injWet, g_injMotionSrc, g_injNormalSrc);
    out << b;
    for (const InjBind& k : g_injBinds)
        out << k.key << k.vk << "," << k.mods << "\n";
    out.close();
    // (read back at once: the file's new time, so the next periodic read does not undo anything)
    InjReadIni(false);
    Log("URTI inject: menu settings saved into urti.ini");
}

void InjPreset(int k)
{
    struct P { float ao, aoRadius, dark, gi, giRadius, ssr, rough, env; bool giOn; };
    static const P presets[] = {
        { 0.7f, 1.0f, 0.5f, 0.0f, 3.0f, 1.0f, 0.5f, 0.8f, false }, // performance: no light bounce
        { 0.7f, 1.0f, 0.5f, 0.8f, 3.0f, 1.0f, 0.5f, 0.8f, true },  // balanced
        { 0.8f, 1.2f, 0.55f, 1.2f, 4.0f, 1.2f, 0.55f, 1.0f, true }, // quality
        { 1.0f, 1.5f, 0.6f, 1.6f, 5.0f, 1.4f, 0.6f, 1.0f, true },   // cinematic
    };
    const P& p = presets[std::clamp(k, 0, 3)];
    g_injOff = false;
    // (the light bounce left as it is: without its denoiser it makes dots, and around the frame's mean it pumps as the camera turns; a preset
    // turned it on in Stellar Blade, where the effect seemed to come and go)
    g_injSw.ao = g_injSw.aoBounce = g_injSw.ssr = true;
    g_injAo = p.ao, g_injAoRadius = p.aoRadius, g_injDarkMax = p.dark, g_injAoBounce = 1.0f;
    g_injGi = std::max(p.gi, g_injSw.gi ? 0.1f : 0.0f), g_injGiRadius = p.giRadius, g_injSsr = p.ssr, g_injRoughMax = p.rough, g_injEnv = p.env, g_injWet = 0.0f;
}

void InjOverlay(effect_runtime*)
{
    if (g_injMode != 2)
    {
        ImGui::TextWrapped("URTI's injection is off (urti.ini: inject=1, then restart the game).");
        return;
    }
    ImGui::TextUnformatted("URTI: lighting traced in the game's own frame, before its upscaler");
    bool on = !g_injOff;
    if (ImGui::Checkbox("URTI on", &on))
        g_injOff = !on;
    ImGui::SameLine();
    ImGui::TextDisabled("(%s)", InjKeyName(g_injBinds[0].vk, g_injBinds[0].mods).c_str());
    g_injOverlayTime = GetTickCount64();
    if (ImGui::CollapsingHeader("Keys"))
    {
        // a key chosen: the button clicked, then the key pressed (with Ctrl, Shift or Alt if wanted); Escape cancels, Backspace removes it
        static bool refused = false;
        for (int i = 0; i < kInjBinds; i++)
        {
            InjBind& b = g_injBinds[i];
            ImGui::PushID(i);
            const std::string label = g_injCapture == i ? "press a key... (Esc: cancel, Backspace: none)" : InjKeyName(b.vk, b.mods);
            if (ImGui::Button(label.c_str(), ImVec2(280, 0)) && g_injCapture < 0)
                g_injCapture = i, refused = false;
            ImGui::SameLine();
            ImGui::TextUnformatted(b.name);
            ImGui::PopID();
        }
        if (refused)
            ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f), "That key is ReShade's own: choose another.");
        if (g_injCapture >= 0)
            for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END; k++)
            {
                const int vk = InjVkOf(k);
                if (!vk || !ImGui::IsKeyPressed(ImGuiKey(k), false))
                    continue;
                const ImGuiIO& io = ImGui::GetIO();
                const int mods = (io.KeyCtrl ? 1 : 0) | (io.KeyShift ? 2 : 0) | (io.KeyAlt ? 4 : 0);
                InjBind& b = g_injBinds[g_injCapture];
                refused = vk != VK_ESCAPE && vk != VK_BACK && InjReshadeKey(vk, mods);
                if (refused)
                    break; // (still waiting for another key)
                if (vk == VK_BACK)
                    b.vk = 0, b.mods = 0;
                else if (vk != VK_ESCAPE)
                    b.vk = vk, b.mods = mods;
                Log("URTI inject: key for %s: %s", b.name, InjKeyName(b.vk, b.mods).c_str());
                g_injCapture = -1;
                InjSaveIni();
                break;
            }
    }
    ImGui::SeparatorText("Presets");
    static const char* names[] = { "Performance", "Balanced", "Quality", "Cinematic" };
    for (int k = 0; k < 4; k++)
    {
        if (k)
            ImGui::SameLine();
        if (ImGui::Button(names[k]))
            InjPreset(k);
    }
    ImGui::BeginDisabled(g_injOff);
    ImGui::SeparatorText("Ambient occlusion");
    ImGui::Checkbox("On##ao", &g_injSw.ao);
    ImGui::BeginDisabled(!g_injSw.ao);
    ImGui::SliderFloat("Strength##ao", &g_injAo, 0.0f, 1.5f, "%.2f");
    ImGui::SliderFloat("Radius (m)##ao", &g_injAoRadius, 0.25f, 3.0f, "%.2f");
    ImGui::SliderFloat("Darkest##ao", &g_injDarkMax, 0.2f, 0.9f, "%.2f");
    ImGui::Checkbox("Coloured (light kept between bright surfaces)##aob", &g_injSw.aoBounce);
    ImGui::EndDisabled();
    ImGui::SeparatorText("Global illumination (light bounce, test: noisy, its brightness follows the image's)");
    ImGui::Checkbox("On##gi", &g_injSw.gi);
    ImGui::BeginDisabled(!g_injSw.gi);
    ImGui::SliderFloat("Strength##gi", &g_injGi, 0.0f, 4.0f, "%.2f");
    ImGui::SliderFloat("Reach (m)##gi", &g_injGiRadius, 1.0f, 8.0f, "%.1f");
    ImGui::EndDisabled();
    ImGui::TextDisabled("rays meeting a surface %.0f %%, mean colour %.2f, mean bounce %.4f", 100.0f * g_injGiStats[0], g_injGiStats[1], g_injGiStats[2]);
    ImGui::SeparatorText("Reflections");
    ImGui::Checkbox("On##ssr", &g_injSw.ssr);
    ImGui::BeginDisabled(!g_injSw.ssr);
    ImGui::SliderFloat("Strength##ssr", &g_injSsr, 0.0f, 2.0f, "%.2f");
    ImGui::SliderFloat("Roughest surface reflecting##ssr", &g_injRoughMax, 0.1f, 0.8f, "%.2f");
    ImGui::Checkbox("Environment probe (what the screen does not show; test)##env", &g_injSw.env);
    ImGui::BeginDisabled(!g_injSw.env);
    ImGui::SliderFloat("Probe strength##env", &g_injEnv, 0.0f, 1.5f, "%.2f");
    ImGui::EndDisabled();
    ImGui::SliderFloat("Rain (wet ground, puddles)##wet", &g_injWet, 0.0f, 1.0f, "%.2f");
    ImGui::EndDisabled();
    ImGui::TextDisabled("smooth enough %.0f %%, reflection found %.0f %%, from the probe %.0f %%", g_injReflStats[0], g_injReflStats[1], g_injReflStats[2]);
    ImGui::EndDisabled();
    ImGui::SeparatorText("Adaptation to this game (measured while playing)");
    ImGui::Text("Pass before the upscaler: %ux%u%s", g_inj.colourW, g_inj.colourH, g_inj.colourW ? "" : " (not found yet)");
    if (g_injMotionGaps[1] < 0)
        ImGui::TextUnformatted("Motion: being measured (move the camera)");
    else
        ImGui::Text("Motion: %s (gap: game's %s, camera's own %.3f)", g_injUseOwnMotion ? "camera's own" : "game's vectors",
                    g_injMotionGaps[0] < 0 ? "none" : (std::to_string(g_injMotionGaps[0]).substr(0, 5)).c_str(), g_injMotionGaps[1]);
    if (g_injNormalAgree < 0)
        ImGui::TextUnformatted("Normals: being measured");
    else
        ImGui::Text("Normals: %s (agreement with the depth %.2f)", g_injDepthNormals ? "from the depth" : "game's G-buffer", g_injNormalAgree);
    static const char* srcs[] = { "Measured", "Game's", "URTI's own" };
    ImGui::Combo("Motion source##msrc", &g_injMotionSrc, srcs, 3);
    ImGui::Combo("Normal source##nsrc", &g_injNormalSrc, srcs, 3);
    if (g_injMotionSrc)
        g_injUseOwnMotion = g_injMotionSrc == 2;
    if (g_injNormalSrc)
        g_injDepthNormals = g_injNormalSrc == 2;
    ImGui::SeparatorText("View");
    static const char* views[] = { "Final image", "Bounce light alone", "Surfaces' colour", "Material (roughness, metal)", "Normals", "Reflections found", "Environment probe" };
    static const uint32_t viewFlags[] = { 0u, 262144u, 524288u, 256u, 512u, 1024u, 32768u };
    int view = 0;
    for (int k = 0; k < 7; k++)
        if ((g_injFlags & ~8u) == viewFlags[k])
            view = k;
    if (ImGui::Combo("##view", &view, views, 7))
        g_injFlags = (g_injFlags & 8u) | viewFlags[view];
    ImGui::Separator();
    if (ImGui::Button("Save into urti.ini"))
        InjSaveIni();
    ImGui::SameLine();
    if (ImGui::Button("Reload urti.ini"))
        g_injIniSeen = {}, InjReadIni(false);
}

// the upscaler's pipelines: created from DLSS's, FSR's or XeSS's library (its frames in the call stack). Not frame generation's
std::wstring InjModuleName(HMODULE m)
{
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(m, path, MAX_PATH);
    std::wstring name = path;
    name = name.substr(name.find_last_of(L"\\/") + 1);
    for (auto& ch : name)
        ch = wchar_t(towlower(ch));
    return name;
}

bool InjUpscalerModule(HMODULE m)
{
    static std::mutex mutex;
    static std::unordered_map<HMODULE, bool> known;
    std::lock_guard<std::mutex> lock(mutex);
    if (const auto it = known.find(m); it != known.end())
        return it->second;
    const std::wstring name = InjModuleName(m);
    // (sl.dlss.dll: Streamline's DLSS, which drives nvngx_dlss.dll; never sl.dlss_g, frame generation)
    const bool up = (name == L"nvngx_dlss.dll" || name == L"nvngx_dlssd.dll" || name == L"sl.dlss.dll" || name.find(L"fidelityfx_upscaler") != std::wstring::npos ||
                     name.find(L"ffx_fsr") != std::wstring::npos || name == L"libxess.dll");
    known[m] = up;
    if (up)
        Log("URTI inject: the upscaler's library %ls: its pipelines recognised", name.c_str());
    return up;
}



void InjInitPipeline(device*, pipeline_layout, uint32_t, const pipeline_subobject*, pipeline pipe)
{
    if (!g_injMode || !pipe.handle)
        return;
    void* frames[48] = {};
    const USHORT n = RtlCaptureStackBackTrace(1, 48, frames, nullptr);
    for (USHORT i = 0; i < n; i++)
    {
        HMODULE m = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(frames[i]), &m) && m &&
            InjUpscalerModule(m))
        {
            std::lock_guard<std::mutex> lock(g_injMutex);
            g_injUpscalerPsos.insert(pipe.handle);
            return;
        }
    }
}

// the upscaler's first pipeline bound in a present: URTI's composite recorded right there, into the game's list, then the upscaler's
// pipeline bound again. Only when the barrier shape found nothing lately (the games where it works keep it)
void InjBindPipeline(command_list* cmd, pipeline_stage, pipeline pipe)
{
    if (g_injMode != 2 || g_engine.load(std::memory_order_relaxed) != Engine::unreal || !pipe.handle)
        return;
    InjStatePipeline(cmd, pipe);
    const uint32_t present = g_injPresent.load(std::memory_order_relaxed);
    InjMark mark;
    {
        std::lock_guard<std::mutex> lock(g_injMutex);
        if (!g_injUpscalerPsos.count(pipe.handle) || g_injInListPresent == present || present < g_injBarrierPresent + 120)
            return;
        g_injInListPresent = present;
        if (!g_injLast.colour || present > g_injLast.colourPresent + 1)
        {
            g_injInListNoColour++;
            return;
        }
        mark.colour = g_injLast.colour, mark.colourState = g_injLast.colourState;
        mark.depth = g_injLast.depth, mark.depthState = g_injLast.depthState;
        mark.motion = g_injLast.motion, mark.motionState = g_injLast.motionState;
    }
    ID3D12GraphicsCommandList* l = reinterpret_cast<ID3D12GraphicsCommandList*>(cmd->get_native());
    if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
    {
        g_injInListCompute++; // (an upscaler on a compute queue: a draw cannot go there)
        return;
    }
    InjListState* st = InjStateFor(cmd);
    if (!st->valid)
    {
        g_injStateUnknown++;
        return;
    }
    mark.hasCam = UeCurrentView(mark.cam);
    std::lock_guard<std::mutex> gpuLock(g_injGpuMutex);
    if (!g_inj.list)
        return;
    const bool done = InjRecord(mark, l) != nullptr;
    InjRestore(cmd, l, *st); // (its pipeline, the upscaler's, among it)
    if (done)
    {
        if (g_injInList.fetch_add(1) == 0)
            Log("URTI inject: composite recorded inside the game's list, just before its upscaler (its barriers did not show the image)");
    }
}

// an image the game releases: forgotten everywhere URTI keeps one of its images (recorded later, it crashed the driver)
void InjDestroy(device*, resource r)
{
    const uint64_t h = r.handle;
    if (!h)
        return;
    std::lock_guard<std::mutex> lock(g_injMutex);
    g_injResState.erase(h);
    if (g_injLast.colour == h)
        g_injLast.colour = 0;
    if (g_injLast.depth == h)
        g_injLast.depth = 0;
    if (g_injLast.motion == h)
        g_injLast.motion = 0;
    if (g_injLast.written == h)
        g_injLast.written = 0;
    if (g_injLast.writtenDrawn == h)
        g_injLast.writtenDrawn = 0;
    for (uint64_t& k : g_injKnownOut)
        if (k == h)
            k = 0;
    for (uint64_t& k : g_injKnownIn)
        if (k == h)
            k = 0;
    for (auto it = g_injMarks.begin(); it != g_injMarks.end();)
        if (it->second.colour == h || it->second.depth == h || it->second.motion == h)
            it = g_injMarks.erase(it);
        else
            ++it;
    for (auto& [list, s] : g_injSeen)
    {
        if (s.colour == h)
            s.colour = 0;
        if (s.depth == h)
            s.depth = 0;
        if (s.motion == h)
            s.motion = 0;
    }
}

void InjRegister()
{
    InjReadIni(true);
    if (!g_injMode)
        return;
    reshade::register_event<reshade::addon_event::barrier>(InjBarrier);
    reshade::register_event<reshade::addon_event::destroy_resource>(InjDestroy);
    reshade::register_event<reshade::addon_event::reset_command_list>(InjReset);
    reshade::register_event<reshade::addon_event::init_command_queue>(InjInitQueue);
    reshade::register_event<reshade::addon_event::init_pipeline>(InjInitPipeline);
    reshade::register_event<reshade::addon_event::bind_pipeline>(InjBindPipeline);
    reshade::register_event<reshade::addon_event::push_constants>(InjStateConstants);
    reshade::register_event<reshade::addon_event::push_descriptors>(InjStateDescriptors);
    reshade::register_event<reshade::addon_event::bind_descriptor_tables>(InjStateTables);
    reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(InjStateTargets);
    reshade::register_event<reshade::addon_event::bind_viewports>(InjStateViewports);
    reshade::register_event<reshade::addon_event::bind_scissor_rects>(InjStateScissors);
    reshade::register_event<reshade::addon_event::bind_pipeline_states>(InjStateDynamic);
    reshade::register_overlay("URTI", InjOverlay);
    Log("URTI inject: %s before the game's upscaler (motion vector scale %.3g, %.3g)", g_injMode == 1 ? "test (left half tinted red)" : "URTI's composite", g_injMvScale[0], g_injMvScale[1]);
}
