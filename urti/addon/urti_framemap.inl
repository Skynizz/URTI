// URTI: map of the game's frame (urti.ini frame_map=1), to find where its own lighting ends: the place where URTI must add its
// ray traced light, before the game's temporal upscaler (TSR, DLSS, FSR, XeSS all read the same render-resolution scene colour,
// with its depth and motion), before its post-processing and its user interface.
//
// Three frames (after 300, 3,000 and 6,000 presents with at least 1,500 draws and dispatches: in game) are written to frame_map/frameN.txt next to the add-on, in the order the GPU runs
// them: every command list as it is submitted, its queue, and in it, in recording order:
//   T  render targets bound (resource numbers), D depth;
//   B  barriers of big textures (number, old -> new state, ReShade resource_usage bits);
//   R  runs of draws or dispatches with the same pipeline and targets (count, last thread groups, pipeline number);
//   C  copies and resolves between big textures;
//   L  clears;
//   E  debug events the game names (begin "name", end, marker): pass names, when the build keeps them;
// and the groups of lists submitted together (== submit), the places where URTI can submit a list of its own between two of the game's.
// Followed by the table of the resources seen: size, format, usage, and the debug name the game gave them (Unreal Engine names
// its render graph textures when it builds them with names: "SceneColor", "TSR.Output"...; empty when the build strips them).

bool g_frameMap = false;
std::mutex g_fmMutex;
std::atomic<bool> g_fmArmed{ false }, g_fmCollecting{ false }; // armed: new lists recorded; collecting: until the file is written
uint32_t g_fmPresents = 0, g_fmIndex = 0, g_fmArmedAt = 0, g_fmBusy = 0;
std::atomic<uint32_t> g_fmWork{ 0 }; // draws and dispatches of the present: a busy present is a game frame (not a menu or a loading screen)
struct FmRun
{
    char kind = 0; // 'd' draws, 'i' indexed, 'x' dispatch, 'n' indirect, 'm' mesh
    uint64_t pipeline = 0;
    uint32_t count = 0, gx = 0, gy = 0, gz = 0;
};
struct FmList
{
    std::vector<std::string> lines;
    FmRun run;
    uint64_t gfxPipeline = 0, cmpPipeline = 0;
    bool armed = false;
};
std::unordered_map<uint64_t, FmList> g_fmLists;            // command list -> its events while armed
std::unordered_map<uint64_t, uint32_t> g_fmResIds, g_fmPsoIds; // numbering of resources and pipelines in the file
std::vector<uint64_t> g_fmResOrder;
std::vector<std::string> g_fmOut;
FILE* g_fmFile = nullptr;

// big texture (at least 256 pixels wide): its number, 0 otherwise (g_fmMutex held)
uint32_t FmRes(device* dev, resource r)
{
    if (!r.handle)
        return 0;
    if (const auto it = g_fmResIds.find(r.handle); it != g_fmResIds.end())
        return it->second;
    const resource_desc d = dev->get_resource_desc(r);
    if (d.type != resource_type::texture_2d || d.texture.width < 256)
        return 0;
    const uint32_t id = uint32_t(g_fmResIds.size()) + 1;
    g_fmResIds[r.handle] = id;
    g_fmResOrder.push_back(r.handle);
    return id;
}

uint32_t FmPso(uint64_t p)
{
    if (!p)
        return 0;
    const auto [it, added] = g_fmPsoIds.try_emplace(p, uint32_t(g_fmPsoIds.size()) + 1);
    return it->second;
}

void FmFlushRun(FmList& l)
{
    if (!l.run.count)
        return;
    char t[160];
    std::snprintf(t, sizeof(t), "R %c x%u pso%u%s", l.run.kind, l.run.count, FmPso(l.run.pipeline), "");
    std::string s = t;
    if (l.run.kind == 'x' || l.run.kind == 'm')
        std::snprintf(t, sizeof(t), " groups %ux%ux%u", l.run.gx, l.run.gy, l.run.gz), s += t;
    l.lines.push_back(s);
    l.run = {};
}

FmList* FmListOf(command_list* cmd) // g_fmMutex held
{
    auto it = g_fmLists.find(cmd->get_native());
    if (it == g_fmLists.end())
    {
        if (!g_fmArmed.load(std::memory_order_relaxed))
            return nullptr;
        it = g_fmLists.emplace(cmd->get_native(), FmList{}).first;
        it->second.armed = true;
    }
    return it->second.armed ? &it->second : nullptr;
}

void FmAdd(command_list* cmd, const std::string& line)
{
    std::lock_guard<std::mutex> lock(g_fmMutex);
    if (FmList* l = FmListOf(cmd); l && l->lines.size() < 40000)
    {
        FmFlushRun(*l);
        l->lines.push_back(line);
    }
}

void FmCount(command_list* cmd, char kind, bool compute, uint32_t n, uint32_t gx = 0, uint32_t gy = 0, uint32_t gz = 0)
{
    g_fmWork.fetch_add(n, std::memory_order_relaxed);
    if (!g_fmCollecting.load(std::memory_order_relaxed))
        return;
    std::lock_guard<std::mutex> lock(g_fmMutex);
    FmList* l = FmListOf(cmd);
    if (!l || l->lines.size() >= 40000)
        return;
    const uint64_t p = l->gfxPipeline; // (Direct3D 12: one pipeline state for either kind)
    if (l->run.count && (l->run.kind != kind || l->run.pipeline != p))
        FmFlushRun(*l);
    l->run.kind = kind, l->run.pipeline = p, l->run.count += n, l->run.gx = gx, l->run.gy = gy, l->run.gz = gz;
}

void FmBindPipeline(command_list* cmd, pipeline_stage stages, pipeline p)
{
    if (!g_fmCollecting.load(std::memory_order_relaxed))
        return;
    std::lock_guard<std::mutex> lock(g_fmMutex);
    if (FmList* l = FmListOf(cmd))
    {
        l->gfxPipeline = p.handle, (void)stages;
    }
}

void FmTargets(command_list* cmd, uint32_t count, const resource_view* rtvs, resource_view dsv)
{
    if (!g_fmCollecting.load(std::memory_order_relaxed))
        return;
    device* dev = cmd->get_device();
    std::string s = "T";
    {
        std::lock_guard<std::mutex> lock(g_fmMutex);
        if (!FmListOf(cmd))
            return;
        for (uint32_t i = 0; i < count; i++)
            s += " " + std::to_string(rtvs[i].handle ? FmRes(dev, dev->get_resource_from_view(rtvs[i])) : 0);
        if (dsv.handle)
            s += " D " + std::to_string(FmRes(dev, dev->get_resource_from_view(dsv)));
    }
    FmAdd(cmd, s);
}

bool FmRenderPass(command_list* cmd, uint32_t count, const render_pass_render_target_desc* rts, const render_pass_depth_stencil_desc* ds, render_pass_flags)
{
    std::vector<resource_view> views(count);
    for (uint32_t i = 0; i < count; i++)
        views[i] = rts[i].view;
    FmTargets(cmd, count, views.data(), ds ? ds->view : resource_view{});
    return false;
}

void FmBarrier(command_list* cmd, uint32_t count, const resource* res, const resource_usage* before, const resource_usage* after)
{
    if (!g_fmCollecting.load(std::memory_order_relaxed))
        return;
    device* dev = cmd->get_device();
    std::string s;
    {
        std::lock_guard<std::mutex> lock(g_fmMutex);
        if (!FmListOf(cmd))
            return;
        for (uint32_t i = 0; i < count; i++)
            if (const uint32_t id = FmRes(dev, res[i]))
            {
                char t[64];
                std::snprintf(t, sizeof(t), " %u:%x>%x", id, unsigned(before[i]), unsigned(after[i]));
                s += t;
            }
    }
    if (!s.empty())
        FmAdd(cmd, "B" + s);
}

bool FmDraw(command_list* cmd, uint32_t, uint32_t, uint32_t, uint32_t) { return FmCount(cmd, 'd', false, 1), false; }
bool FmDrawIndexed(command_list* cmd, uint32_t, uint32_t, uint32_t, int32_t, uint32_t) { return FmCount(cmd, 'i', false, 1), false; }
bool FmDispatch(command_list* cmd, uint32_t x, uint32_t y, uint32_t z) { return FmCount(cmd, 'x', true, 1, x, y, z), false; }
bool FmMesh(command_list* cmd, uint32_t x, uint32_t y, uint32_t z) { return FmCount(cmd, 'm', false, 1, x, y, z), false; }
bool FmIndirect(command_list* cmd, indirect_command type, resource, uint64_t, uint32_t n, uint32_t)
{
    return FmCount(cmd, 'n', type == indirect_command::dispatch, n), false;
}

bool FmCopy(command_list* cmd, resource src, resource dst, const char* what)
{
    if (!g_fmCollecting.load(std::memory_order_relaxed))
        return false;
    device* dev = cmd->get_device();
    uint32_t a = 0, b = 0;
    {
        std::lock_guard<std::mutex> lock(g_fmMutex);
        if (!FmListOf(cmd))
            return false;
        a = FmRes(dev, src), b = FmRes(dev, dst);
    }
    if (a || b)
        FmAdd(cmd, std::string("C ") + what + " " + std::to_string(a) + " > " + std::to_string(b));
    return false;
}
bool FmCopyResource(command_list* cmd, resource src, resource dst) { return FmCopy(cmd, src, dst, "resource"); }
bool FmCopyRegion(command_list* cmd, resource src, uint32_t, const subresource_box*, resource dst, uint32_t, const subresource_box*, filter_mode) { return FmCopy(cmd, src, dst, "region"); }
bool FmResolve(command_list* cmd, resource src, uint32_t, const subresource_box*, resource dst, uint32_t, uint32_t, uint32_t, uint32_t, format) { return FmCopy(cmd, src, dst, "resolve"); }

bool FmClearRtv(command_list* cmd, resource_view v, const float*, uint32_t, const rect*)
{
    if (!g_fmCollecting.load(std::memory_order_relaxed))
        return false;
    device* dev = cmd->get_device();
    uint32_t id = 0;
    {
        std::lock_guard<std::mutex> lock(g_fmMutex);
        if (!FmListOf(cmd))
            return false;
        id = FmRes(dev, dev->get_resource_from_view(v));
    }
    if (id)
        FmAdd(cmd, "L rtv " + std::to_string(id));
    return false;
}

void FmReset(command_list* cmd)
{
    std::lock_guard<std::mutex> lock(g_fmMutex);
    // a list reset while armed starts again empty; outside, it is forgotten
    if (auto it = g_fmLists.find(cmd->get_native()); it != g_fmLists.end())
    {
        if (g_fmArmed.load(std::memory_order_relaxed))
            it->second = FmList{}, it->second.armed = true;
        else
            g_fmLists.erase(it);
    }
    else if (g_fmArmed.load(std::memory_order_relaxed))
        g_fmLists[cmd->get_native()].armed = true;
}

void FmExecute(command_queue* queue, command_list* cmd)
{
    std::lock_guard<std::mutex> lock(g_fmMutex);
    const auto it = g_fmLists.find(cmd->get_native());
    if (it == g_fmLists.end())
        return;
    FmFlushRun(it->second);
    char t[96];
    const D3D12_COMMAND_QUEUE_DESC qd = reinterpret_cast<ID3D12CommandQueue*>(queue->get_native())->GetDesc();
    std::snprintf(t, sizeof(t), "== list %llx on queue %llx (%s), %zu events", (unsigned long long)it->first, (unsigned long long)queue->get_native(),
                  qd.Type == D3D12_COMMAND_LIST_TYPE_DIRECT ? "graphics" : qd.Type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? "compute" : "copy", it->second.lines.size());
    g_fmOut.push_back(t);
    for (auto& line : it->second.lines)
        g_fmOut.push_back(std::move(line));
    g_fmLists.erase(it);
}

// debug events, on the native list (this ReShade has no event for them). Metadata 0: wide string, 1: narrow string, 2: PIX's own encoding
// (its text is read as the printable characters of the blob)
std::string FmEventText(UINT meta, const void* data, UINT size)
{
    std::string s;
    if (!data)
        return s;
    if (meta == 0)
        for (const wchar_t* w = static_cast<const wchar_t*>(data); size >= 2 && *w && s.size() < 100; w++, size -= 2)
            s += *w < 128 ? char(*w) : '?';
    else
        for (const char* c = static_cast<const char*>(data); size && s.size() < 100; c++, size--)
            if (*c >= 32 && *c < 127)
                s += *c;
    return s;
}

void FmAddNative(uint64_t list, const std::string& line)
{
    if (!g_fmCollecting.load(std::memory_order_relaxed))
        return;
    std::lock_guard<std::mutex> lock(g_fmMutex);
    auto it = g_fmLists.find(list);
    if (it == g_fmLists.end())
    {
        if (!g_fmArmed.load(std::memory_order_relaxed))
            return;
        it = g_fmLists.emplace(list, FmList{}).first;
        it->second.armed = true;
    }
    if (it->second.armed && it->second.lines.size() < 40000)
    {
        FmFlushRun(it->second);
        it->second.lines.push_back(line);
    }
}

using PFN_BeginEvent = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const void*, UINT);
using PFN_EndEvent = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*);
PFN_BeginEvent g_fmBeginEvent = nullptr, g_fmSetMarker = nullptr;
PFN_EndEvent g_fmEndEvent = nullptr;
void STDMETHODCALLTYPE FmHookBeginEvent(ID3D12GraphicsCommandList* list, UINT meta, const void* data, UINT size)
{
    FmAddNative(reinterpret_cast<uint64_t>(list), "E begin \"" + FmEventText(meta, data, size) + "\"");
    g_fmBeginEvent(list, meta, data, size);
}
void STDMETHODCALLTYPE FmHookSetMarker(ID3D12GraphicsCommandList* list, UINT meta, const void* data, UINT size)
{
    FmAddNative(reinterpret_cast<uint64_t>(list), "E marker \"" + FmEventText(meta, data, size) + "\"");
    g_fmSetMarker(list, meta, data, size);
}
void STDMETHODCALLTYPE FmHookEndEvent(ID3D12GraphicsCommandList* list)
{
    FmAddNative(reinterpret_cast<uint64_t>(list), "E end");
    g_fmEndEvent(list);
}

void FmInitList(command_list* cmd)
{
    static std::atomic<bool> done{ false };
    if (!g_frameMap || cmd->get_device()->get_api() != device_api::d3d12 || done.exchange(true))
        return;
    void* list = reinterpret_cast<void*>(cmd->get_native());
    PatchVtable(list, 56, reinterpret_cast<void*>(&FmHookSetMarker), reinterpret_cast<void**>(&g_fmSetMarker), "SetMarker");
    PatchVtable(list, 57, reinterpret_cast<void*>(&FmHookBeginEvent), reinterpret_cast<void**>(&g_fmBeginEvent), "BeginEvent");
    PatchVtable(list, 58, reinterpret_cast<void*>(&FmHookEndEvent), reinterpret_cast<void**>(&g_fmEndEvent), "EndEvent");
}

// groups of lists submitted in one call (the native queue's ExecuteCommandLists, under ReShade's: the lists' events come first)
using PFN_Execute = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
PFN_Execute g_fmExecute = nullptr;
void STDMETHODCALLTYPE FmHookExecute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
    if (g_fmCollecting.load(std::memory_order_relaxed))
    {
        std::string s = "== submit " + std::to_string(count) + " lists on queue";
        char t[32];
        std::snprintf(t, sizeof(t), " %llx:", (unsigned long long)queue);
        s += t;
        for (UINT i = 0; i < count && i < 64; i++)
            std::snprintf(t, sizeof(t), " %llx", (unsigned long long)lists[i]), s += t;
        std::lock_guard<std::mutex> lock(g_fmMutex);
        g_fmOut.push_back(s);
    }
    g_fmExecute(queue, count, lists);
}

void FmInitQueue(command_queue* queue)
{
    static std::atomic<bool> done{ false };
    if (!g_frameMap || queue->get_device()->get_api() != device_api::d3d12 || done.exchange(true))
        return;
    PatchVtable(reinterpret_cast<void*>(queue->get_native()), 10, reinterpret_cast<void*>(&FmHookExecute), reinterpret_cast<void**>(&g_fmExecute), "ExecuteCommandLists");
}

std::string FmName(uint64_t handle)
{
    ID3D12Resource* r = reinterpret_cast<ID3D12Resource*>(handle);
    wchar_t w[128] = {};
    UINT size = sizeof(w) - sizeof(wchar_t);
    if (FAILED(r->GetPrivateData(WKPDID_D3DDebugObjectNameW, &size, w)))
        return "";
    std::string s;
    for (const wchar_t* p = w; *p && s.size() < 120; p++)
        s += *p < 128 ? char(*p) : '?';
    return s;
}

void FmPresent(device* dev)
{
    if (!g_frameMap)
        return;
    std::lock_guard<std::mutex> lock(g_fmMutex);
    g_fmPresents++;
    // after 300, 3000 and 6000 busy presents (at least 1,500 draws and dispatches: in game, not in a menu)
    if (g_fmWork.exchange(0, std::memory_order_relaxed) >= 1500)
        g_fmBusy++;
    const uint32_t at[3] = { 300, 3000, 6000 };
    if (!g_fmCollecting && g_fmIndex < 3 && g_fmBusy == at[g_fmIndex])
    {
        g_fmOut.clear(), g_fmResIds.clear(), g_fmResOrder.clear(), g_fmPsoIds.clear(), g_fmLists.clear();
        g_fmArmed = true, g_fmCollecting = true, g_fmArmedAt = g_fmPresents;
        g_fmOut.push_back("== present " + std::to_string(g_fmPresents) + " (recording starts, busy present " + std::to_string(g_fmBusy) + ")");
        return;
    }
    if (!g_fmCollecting)
        return;
    if (g_fmPresents == g_fmArmedAt + 2)
        g_fmArmed = false; // lists recorded over two presents; their execution may come a present later
    if (g_fmPresents < g_fmArmedAt + 4)
    {
        g_fmOut.push_back("== present " + std::to_string(g_fmPresents));
        return;
    }
    const std::string dir = g_dir + "\\frame_map";
    CreateDirectoryA(dir.c_str(), nullptr);
    const std::string path = dir + "\\frame" + std::to_string(g_fmIndex) + ".txt";
    if (FILE* f = std::fopen(path.c_str(), "w"))
    {
        for (const std::string& line : g_fmOut)
            std::fprintf(f, "%s\n", line.c_str());
        std::fprintf(f, "== resources\n");
        for (size_t i = 0; i < g_fmResOrder.size(); i++)
        {
            const resource_desc d = dev->get_resource_desc(resource{ g_fmResOrder[i] });
            std::fprintf(f, "%zu %ux%u format %d mips %u samples %u usage 0x%x name '%s'\n", i + 1, d.texture.width, d.texture.height, int(d.texture.format), unsigned(d.texture.levels),
                         unsigned(d.texture.samples), unsigned(d.usage), FmName(g_fmResOrder[i]).c_str());
        }
        std::fclose(f);
        Log("URTI frame map: %s written (%zu lines, %zu resources, %zu pipelines)", path.c_str(), g_fmOut.size(), g_fmResOrder.size(), g_fmPsoIds.size());
    }
    g_fmOut.clear(), g_fmLists.clear();
    g_fmCollecting = false;
    g_fmIndex++;
}

void FrameMapRegister()
{
    std::ifstream ini(g_dir + "\\urti.ini");
    for (std::string line; std::getline(ini, line);)
        if (line.rfind("frame_map=", 0) == 0)
            g_frameMap = std::atoi(line.c_str() + 10) != 0;
    if (!g_frameMap)
        return;
    reshade::register_event<reshade::addon_event::bind_pipeline>(FmBindPipeline);
    reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(FmTargets);
    reshade::register_event<reshade::addon_event::begin_render_pass>(FmRenderPass);
    reshade::register_event<reshade::addon_event::barrier>(FmBarrier);
    reshade::register_event<reshade::addon_event::draw>(FmDraw);
    reshade::register_event<reshade::addon_event::draw_indexed>(FmDrawIndexed);
    reshade::register_event<reshade::addon_event::dispatch>(FmDispatch);
    reshade::register_event<reshade::addon_event::dispatch_mesh>(FmMesh);
    reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(FmIndirect);
    reshade::register_event<reshade::addon_event::copy_resource>(FmCopyResource);
    reshade::register_event<reshade::addon_event::copy_texture_region>(FmCopyRegion);
    reshade::register_event<reshade::addon_event::resolve_texture_region>(FmResolve);
    reshade::register_event<reshade::addon_event::clear_render_target_view>(FmClearRtv);
    reshade::register_event<reshade::addon_event::reset_command_list>(FmReset);
    reshade::register_event<reshade::addon_event::execute_command_list>(FmExecute);
    reshade::register_event<reshade::addon_event::init_command_list>(FmInitList);
    reshade::register_event<reshade::addon_event::init_command_queue>(FmInitQueue);
    Log("URTI frame map: on (three frames written to frame_map\\)");
}
