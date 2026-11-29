// URTI: work of its own inside the game's frame, just before its temporal upscaler (TSR, DLSS, FSR, XeSS).
//
// Unreal Engine (Dawnwalker, frame map of 2026-11-29): the scene's colour is finished, translucency included, when a list holding only
// barriers makes it readable together with the depth and the motion vectors, while the upscaler's display-sized output becomes
// writable. Unreal Engine records its barriers in lists of their own: URTI's list is submitted on the game's queue just before that one
// (its submission split in two). Nothing of the game's state is touched (state does not carry from one list to the next), the colour is
// still a render target there, and whatever URTI adds goes through the upscaler, the tonemapping and the user interface like the game's own
// light: no interface in the reflections, the upscaler's temporal accumulation over URTI's noise, frame generation on a finished image.
//
// Recognised in each list as it is recorded (barrier): a display-sized texture becoming unordered access, with in the same call a
// render-sized colour (R11G11B10 or R16G16B16A16 float) going from render target to shader resource. First such list of each present only.
// urti.ini inject_test=1: the left half of that colour tinted red (inject_test.hlsl), to check the place in game.

#include "inject_test_vs.h" // g_inject_vs
#include "inject_test_ps.h" // g_inject_ps

bool g_injTest = false;
std::mutex g_injMutex;
std::unordered_map<uint64_t, uint64_t> g_injMarks; // native list -> colour before the upscaler (ID3D12Resource*)
std::atomic<uint32_t> g_injScreenW{ 0 }, g_injScreenH{ 0 }, g_injPresent{ 0 };
uint32_t g_injDonePresent = ~0u;
std::atomic<uint64_t> g_injMarked{ 0 }, g_injDone{ 0 }, g_injBusy{ 0 }, g_injRefused{ 0 };
std::mutex g_injGpuMutex; // URTI's list and its allocators

struct InjGpu
{
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> rs;
    std::map<DXGI_FORMAT, ComPtr<ID3D12PipelineState>> pso;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    ComPtr<ID3D12CommandAllocator> alloc[3];
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    uint64_t fenceValue = 0, allocDone[3] = {};
    uint32_t next = 0;
    bool failed = false;
} g_inj;

bool InjColourFormat(format f) { return f == format::r11g11b10_float || f == format::r16g16b16a16_float || f == format::r16g16b16a16_typeless; }

void InjBarrier(command_list* cmd, uint32_t count, const resource* res, const resource_usage* before, const resource_usage* after)
{
    if (!g_injTest || g_engine.load(std::memory_order_relaxed) != Engine::unreal)
        return;
    const uint32_t sw = g_injScreenW.load(std::memory_order_relaxed), sh = g_injScreenH.load(std::memory_order_relaxed);
    if (!sw || count < 2)
        return;
    device* dev = cmd->get_device();
    bool output = false;
    uint64_t colour = 0;
    for (uint32_t i = 0; i < count; i++)
    {
        // (unordered access barriers with no resource: all of them; aliasing barriers)
        if (!res[i].handle || before[i] == after[i])
            continue;
        const bool toUav = after[i] == resource_usage::unordered_access;
        const bool rtToSrv = (before[i] & resource_usage::render_target) != 0 && (after[i] & resource_usage::shader_resource) != 0;
        if (!toUav && !rtToSrv)
            continue;
        const resource_desc d = dev->get_resource_desc(res[i]);
        if (d.type != resource_type::texture_2d)
            continue;
        if (toUav && d.texture.width == sw && d.texture.height == sh)
            output = true;
        else if (rtToSrv && d.texture.width < sw && d.texture.width * 2 >= sw / 2 && InjColourFormat(d.texture.format))
            colour = res[i].handle;
    }
    if (!output || !colour)
        return;
    std::lock_guard<std::mutex> lock(g_injMutex);
    g_injMarks[cmd->get_native()] = colour;
    g_injMarked++;
}

void InjReset(command_list* cmd)
{
    if (!g_injTest)
        return;
    std::lock_guard<std::mutex> lock(g_injMutex);
    g_injMarks.erase(cmd->get_native());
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
    D3D12_ROOT_PARAMETER p = {};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p.Constants.Num32BitValues = 4;
    p.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rd = { 1, &p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
    ComPtr<ID3DBlob> blob, error;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) ||
        FAILED(d->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g_inj.rs))))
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

ID3D12PipelineState* InjPso(DXGI_FORMAT f)
{
    if (const auto it = g_inj.pso.find(f); it != g_inj.pso.end())
        return it->second.Get();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = g_inj.rs.Get();
    pd.VS = { g_inject_vs, sizeof(g_inject_vs) };
    pd.PS = { g_inject_ps, sizeof(g_inject_ps) };
    D3D12_RENDER_TARGET_BLEND_DESC& b = pd.BlendState.RenderTarget[0];
    b.BlendEnable = TRUE;
    b.SrcBlend = D3D12_BLEND_ZERO, b.DestBlend = D3D12_BLEND_SRC_COLOR, b.BlendOp = D3D12_BLEND_OP_ADD; // destination times source
    b.SrcBlendAlpha = D3D12_BLEND_ZERO, b.DestBlendAlpha = D3D12_BLEND_ONE, b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID, pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE, pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1, pd.RTVFormats[0] = f;
    pd.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(g_inj.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso))))
    {
        Log("URTI inject: pipeline refused for format %d", int(f));
        g_inj.pso[f] = nullptr;
        return nullptr;
    }
    g_inj.pso[f] = pso;
    return pso.Get();
}

// URTI's list, on the colour (in the render target state)
ID3D12CommandList* InjRecord(ID3D12Resource* colour)
{
    const uint32_t k = g_inj.next % 3;
    if (g_inj.fence->GetCompletedValue() < g_inj.allocDone[k])
    {
        g_injBusy++;
        return nullptr; // the GPU is three injections behind: none this time, never a wait
    }
    const D3D12_RESOURCE_DESC rd = colour->GetDesc();
    const DXGI_FORMAT f = rd.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS ? DXGI_FORMAT_R16G16B16A16_FLOAT : rd.Format;
    ID3D12PipelineState* pso = InjPso(f);
    if (!pso)
        return nullptr;
    D3D12_RENDER_TARGET_VIEW_DESC vd = {};
    vd.Format = f, vd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_inj.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    g_inj.device->CreateRenderTargetView(colour, &vd, rtv);
    if (FAILED(g_inj.alloc[k]->Reset()) || FAILED(g_inj.list->Reset(g_inj.alloc[k].Get(), pso)))
        return nullptr;
    ID3D12GraphicsCommandList* l = g_inj.list.Get();
    l->SetGraphicsRootSignature(g_inj.rs.Get());
    const float c[4] = { float(rd.Width), float(rd.Height), 1.0f, 0.0f };
    l->SetGraphicsRoot32BitConstants(0, 4, c, 0);
    l->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    const D3D12_VIEWPORT vp = { 0, 0, float(rd.Width), float(rd.Height), 0, 1 };
    const D3D12_RECT sc = { 0, 0, LONG(rd.Width), LONG(rd.Height) };
    l->RSSetViewports(1, &vp), l->RSSetScissorRects(1, &sc);
    l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    l->DrawInstanced(3, 1, 0, 0);
    if (FAILED(l->Close()))
        return nullptr;
    g_inj.next++;
    return l;
}

using PFN_InjExecute = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
PFN_InjExecute g_injExecute = nullptr;
void STDMETHODCALLTYPE InjHookExecute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
    UINT at = count;
    uint64_t colour = 0;
    if (g_injTest && count)
    {
        std::lock_guard<std::mutex> lock(g_injMutex);
        if (!g_injMarks.empty())
            for (UINT i = 0; i < count && at == count; i++)
                if (const auto it = g_injMarks.find(reinterpret_cast<uint64_t>(lists[i])); it != g_injMarks.end())
                {
                    colour = it->second, at = i;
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
    ID3D12CommandList* ours = InjRecord(reinterpret_cast<ID3D12Resource*>(colour));
    if (!ours)
    {
        g_injExecute(queue, count, lists);
        return;
    }
    if (at > 0)
        g_injExecute(queue, at, lists);
    g_injExecute(queue, 1, &ours);
    queue->Signal(g_inj.fence.Get(), ++g_inj.fenceValue);
    g_inj.allocDone[(g_inj.next - 1) % 3] = g_inj.fenceValue;
    g_injExecute(queue, count - at, lists + at);
    g_injDone++;
}

void InjInitQueue(command_queue* queue)
{
    static std::atomic<bool> done{ false };
    if (!g_injTest || queue->get_device()->get_api() != device_api::d3d12 || done.exchange(true))
        return;
    PatchVtable(reinterpret_cast<void*>(queue->get_native()), 10, reinterpret_cast<void*>(&InjHookExecute), reinterpret_cast<void**>(&g_injExecute), "ExecuteCommandLists (injection)");
}

void InjPresent(swapchain* swap)
{
    if (!g_injTest)
        return;
    const resource_desc d = swap->get_device()->get_resource_desc(swap->get_current_back_buffer());
    g_injScreenW = d.texture.width, g_injScreenH = d.texture.height;
    const uint32_t p = g_injPresent.fetch_add(1) + 1;
    if (p % 600 == 0)
        Log("URTI inject: %llu lists marked, %llu injections, %llu skipped (GPU behind), %llu refused (twice in a present or another queue)", (unsigned long long)g_injMarked.load(),
            (unsigned long long)g_injDone.load(), (unsigned long long)g_injBusy.load(), (unsigned long long)g_injRefused.load());
}

void InjRegister()
{
    std::ifstream ini(g_dir + "\\urti.ini");
    for (std::string line; std::getline(ini, line);)
        if (line.rfind("inject_test=", 0) == 0)
            g_injTest = std::atoi(line.c_str() + 12) != 0;
    if (!g_injTest)
        return;
    reshade::register_event<reshade::addon_event::barrier>(InjBarrier);
    reshade::register_event<reshade::addon_event::reset_command_list>(InjReset);
    reshade::register_event<reshade::addon_event::init_command_queue>(InjInitQueue);
    Log("URTI inject: test on (left half of the colour before the upscaler tinted red)");
}
