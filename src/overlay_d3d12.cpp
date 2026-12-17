// ---------------------------------------------------------------------------
// overlay_d3d12.cpp
//
// Renders the radio overlay inside the game.
//
// How it works:
//   1. A throwaway device and swap chain are created on a hidden window, only
//      to read the vtable addresses of IDXGISwapChain::Present / ResizeBuffers
//      and ID3D12CommandQueue::ExecuteCommandLists. Those are the same
//      addresses the game's objects use, since they share the system DLLs.
//   2. MinHook detours all three.
//   3. ExecuteCommandLists is hooked purely to capture the game's direct
//      command queue — ImGui's D3D12 backend cannot be initialised without it,
//      and there is no way to ask a swap chain for the queue that drives it.
//   4. Present does the drawing, once the queue has turned up.
// ---------------------------------------------------------------------------

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <atomic>
#include <cstdio>
#include <cstdarg>
#include <cstring>

#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx12.h"
#include "MinHook.h"

#include "radio_overlay.h"
#include "radio_style_io.h"
#include "overlay_d3d12.h"

// --- state -----------------------------------------------------------------

namespace {

RadioOverlayState g_OverlayState;
RadioOverlayStyle g_OverlayStyle;

std::atomic<int>  g_PendingVolume{ -1 };
std::atomic<int>  g_PendingMax{ 10 };
std::atomic<bool> g_VolumeDirty{ false };
std::atomic<bool> g_Held{ false };
std::atomic<bool> g_UsingController{ false };

// PromptFont glyphs, UTF-8.
//   U+219E D-Pad Left   U+21D1 Xbox Y   U+21D2 Xbox B
//   U+23F6 Arrow Up     U+23F7 Arrow Down
const char* kPromptPad = "\xE2\x86\x9E  \xE2\x87\x91 / \xE2\x87\x92";
const char* kPromptKey = "\xE2\x8F\xB6 / \xE2\x8F\xB7";

const char* kPadUp     = "\xE2\x87\x91";   // Xbox Y
const char* kPadDown   = "\xE2\x87\x92";   // Xbox B
const char* kKeyUp     = "\xE2\x8F\xB6";   // Arrow Up
const char* kKeyDown   = "\xE2\x8F\xB7";   // Arrow Down
std::atomic<bool> g_Ready{ false };

HMODULE g_SelfModule = nullptr;

bool g_ImGuiInitialised = false;
bool g_InsideOurPresent = false;

ID3D12Device*              g_Device       = nullptr;
ID3D12CommandQueue*        g_Queue        = nullptr;
ID3D12GraphicsCommandList* g_CmdList      = nullptr;
ID3D12DescriptorHeap*      g_SrvHeap      = nullptr;
ID3D12DescriptorHeap*      g_RtvHeap      = nullptr;
HWND                       g_Hwnd         = nullptr;
UINT                       g_BufferCount  = 0;
UINT                       g_BackbufferW  = 0;
UINT                       g_BackbufferH  = 0;

struct FrameCtx {
    ID3D12CommandAllocator*     Allocator  = nullptr;
    ID3D12Resource*             Backbuffer = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE Rtv        = {};
};
FrameCtx* g_Frames = nullptr;

// Descriptor allocator for the font atlas textures. ImGui 1.92 can create and
// destroy font textures on the fly, so a single descriptor is not enough.
struct SrvHeapAllocator {
    ID3D12DescriptorHeap*       Heap = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE CpuStart = {};
    D3D12_GPU_DESCRIPTOR_HANDLE GpuStart = {};
    UINT                        Increment = 0;
    ImVector<int>               Free;

    void Create(ID3D12Device* device, ID3D12DescriptorHeap* heap) {
        Heap = heap;
        D3D12_DESCRIPTOR_HEAP_DESC desc = heap->GetDesc();
        CpuStart  = heap->GetCPUDescriptorHandleForHeapStart();
        GpuStart  = heap->GetGPUDescriptorHandleForHeapStart();
        Increment = device->GetDescriptorHandleIncrementSize(desc.Type);
        Free.reserve((int)desc.NumDescriptors);
        for (int n = (int)desc.NumDescriptors; n > 0; n--) Free.push_back(n - 1);
    }
    void Destroy() { Heap = nullptr; Free.clear(); }
    void Alloc(D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu) {
        IM_ASSERT(Free.Size > 0);
        int idx = Free.back(); Free.pop_back();
        cpu->ptr = CpuStart.ptr + (SIZE_T)idx * Increment;
        gpu->ptr = GpuStart.ptr + (UINT64)idx * Increment;
    }
    void Release(D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE) {
        int idx = (int)((cpu.ptr - CpuStart.ptr) / Increment);
        Free.push_back(idx);
    }
};
SrvHeapAllocator g_SrvAlloc;

// --- hook plumbing ---------------------------------------------------------

typedef HRESULT (STDMETHODCALLTYPE* PresentFn)(IDXGISwapChain3*, UINT, UINT);
typedef HRESULT (STDMETHODCALLTYPE* ResizeBuffersFn)(IDXGISwapChain3*, UINT, UINT, UINT,
                                                     DXGI_FORMAT, UINT);
typedef void (STDMETHODCALLTYPE* ExecuteFn)(ID3D12CommandQueue*, UINT,
                                            ID3D12CommandList* const*);

PresentFn       oPresent       = nullptr;
ResizeBuffersFn oResizeBuffers = nullptr;
ExecuteFn       oExecute       = nullptr;

void Log(const char* fmt, ...) {
    char path[MAX_PATH] = {};
    if (g_SelfModule && GetModuleFileNameA(g_SelfModule, path, MAX_PATH)) {
        char* slash = strrchr(path, '\\');
        if (slash) { *(slash + 1) = 0; strcat(path, "radio_mod_log.txt"); }
    } else {
        strcpy(path, "radio_mod_log.txt");
    }
    FILE* f = fopen(path, "a");
    if (!f) return;
    va_list args; va_start(args, fmt);
    vfprintf(f, fmt, args);
    va_end(args);
    fprintf(f, "\n");
    fclose(f);
}

// --- renderer setup --------------------------------------------------------

void ReleaseRenderTargets() {
    if (!g_Frames) return;
    for (UINT i = 0; i < g_BufferCount; i++) {
        if (g_Frames[i].Backbuffer) { g_Frames[i].Backbuffer->Release(); g_Frames[i].Backbuffer = nullptr; }
    }
}

bool CreateRenderTargets(IDXGISwapChain3* swap) {
    if (!g_Device || !g_Frames) return false;
    const UINT inc = g_Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE handle = g_RtvHeap->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < g_BufferCount; i++) {
        ID3D12Resource* buffer = nullptr;
        if (FAILED(swap->GetBuffer(i, IID_PPV_ARGS(&buffer)))) return false;
        g_Device->CreateRenderTargetView(buffer, nullptr, handle);
        g_Frames[i].Backbuffer = buffer;
        g_Frames[i].Rtv = handle;
        handle.ptr += inc;

        if (i == 0) {
            D3D12_RESOURCE_DESC rd = buffer->GetDesc();
            g_BackbufferW = (UINT)rd.Width;
            g_BackbufferH = (UINT)rd.Height;
        }
    }
    return true;
}

// Merges the button-prompt glyphs into the current font, so they can be drawn
// inline in an ordinary string rather than needing a second font handle.
void LoadPromptGlyphs() {
    char path[MAX_PATH] = {};
    if (!g_SelfModule || !GetModuleFileNameA(g_SelfModule, path, MAX_PATH)) return;
    char* slash = strrchr(path, '\\');
    if (!slash) return;
    *(slash + 1) = 0;
    strcat(path, "promptfont.ttf");
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) {
        Log("ADVARSEL: promptfont.ttf mangler - knapsymboler vises ikke.");
        return;
    }

    static const ImWchar ranges[] = {
        0x219E, 0x219E,   // D-Pad Left
        0x21D1, 0x21D2,   // Xbox Y, B
        0x23F6, 0x23F7,   // Arrow Up, Down
        0
    };

    ImFontConfig cfg;
    cfg.MergeMode = true;
    if (ImGui::GetIO().Fonts->AddFontFromFileTTF(path, 40.0f, &cfg, ranges) != nullptr)
        Log("PromptFont merged: %s", path);
    else
        Log("ADVARSEL: PromptFont kunne ikke indlaeses.");
}

void LoadFont() {
    ImGuiIO& io = ImGui::GetIO();
    char path[MAX_PATH] = {};
    if (g_SelfModule && GetModuleFileNameA(g_SelfModule, path, MAX_PATH)) {
        char* slash = strrchr(path, '\\');
        if (slash) { *(slash + 1) = 0; strcat(path, "Oswald-SemiBold.ttf"); }
        if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) {
            if (io.Fonts->AddFontFromFileTTF(path, 48.0f) != nullptr) {
                Log("Font loaded: %s", path);
                LoadPromptGlyphs();
                return;
            }
        }
        Log("ADVARSEL: kunne ikke indlaese %s - bruger standardskrift.", path);
        LoadPromptGlyphs();
    }
}

bool InitImGui(IDXGISwapChain3* swap) {
    if (FAILED(swap->GetDevice(IID_PPV_ARGS(&g_Device)))) {
        Log("FEJL: swapchain GetDevice fejlede.");
        return false;
    }

    DXGI_SWAP_CHAIN_DESC desc = {};
    if (FAILED(swap->GetDesc(&desc))) { Log("FEJL: GetDesc fejlede."); return false; }

    g_Hwnd        = desc.OutputWindow;
    g_BufferCount = desc.BufferCount;
    if (g_BufferCount == 0 || g_BufferCount > 16) {
        Log("FEJL: uventet BufferCount=%u", g_BufferCount);
        return false;
    }

    g_Frames = new FrameCtx[g_BufferCount];

    D3D12_DESCRIPTOR_HEAP_DESC rtv = {};
    rtv.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv.NumDescriptors = g_BufferCount;
    rtv.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(g_Device->CreateDescriptorHeap(&rtv, IID_PPV_ARGS(&g_RtvHeap)))) {
        Log("FEJL: RTV heap fejlede."); return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC srv = {};
    srv.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srv.NumDescriptors = 64;
    srv.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(g_Device->CreateDescriptorHeap(&srv, IID_PPV_ARGS(&g_SrvHeap)))) {
        Log("FEJL: SRV heap fejlede."); return false;
    }
    g_SrvAlloc.Create(g_Device, g_SrvHeap);

    for (UINT i = 0; i < g_BufferCount; i++) {
        if (FAILED(g_Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                    IID_PPV_ARGS(&g_Frames[i].Allocator)))) {
            Log("FEJL: CommandAllocator %u fejlede.", i); return false;
        }
    }

    if (FAILED(g_Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                           g_Frames[0].Allocator, nullptr,
                                           IID_PPV_ARGS(&g_CmdList)))) {
        Log("FEJL: CreateCommandList fejlede."); return false;
    }
    g_CmdList->Close();

    if (!CreateRenderTargets(swap)) { Log("FEJL: render targets fejlede."); return false; }

    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;             // don't litter the game folder
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;

    // Optional: a radio_style.ini beside the DLL overrides the built-in look,
    // so the overlay can be retuned without rebuilding.
    {
        char sp[MAX_PATH] = {};
        if (g_SelfModule && GetModuleFileNameA(g_SelfModule, sp, MAX_PATH)) {
            char* sl = strrchr(sp, '\\');
            if (sl) {
                *(sl + 1) = 0;
                strcat(sp, "radio_style.ini");
                if (RadioStyle_Load(sp, g_OverlayStyle))
                    Log("Style loaded: %s", sp);
            }
        }
    }

    LoadFont();

    ImGui_ImplWin32_Init(g_Hwnd);

    ImGui_ImplDX12_InitInfo info = {};
    info.Device               = g_Device;
    info.CommandQueue         = g_Queue;
    info.NumFramesInFlight    = (int)g_BufferCount;
    info.RTVFormat            = desc.BufferDesc.Format;
    info.DSVFormat            = DXGI_FORMAT_UNKNOWN;
    info.SrvDescriptorHeap    = g_SrvHeap;
    info.SrvDescriptorAllocFn = [](ImGui_ImplDX12_InitInfo*,
                                   D3D12_CPU_DESCRIPTOR_HANDLE* cpu,
                                   D3D12_GPU_DESCRIPTOR_HANDLE* gpu) {
        g_SrvAlloc.Alloc(cpu, gpu);
    };
    info.SrvDescriptorFreeFn  = [](ImGui_ImplDX12_InitInfo*,
                                   D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                                   D3D12_GPU_DESCRIPTOR_HANDLE gpu) {
        g_SrvAlloc.Release(cpu, gpu);
    };

    if (!ImGui_ImplDX12_Init(&info)) { Log("FEJL: ImGui_ImplDX12_Init fejlede."); return false; }

    RECT rc = {};
    GetClientRect(g_Hwnd, &rc);
    Log("Overlay klar. Buffers=%u, format=%d, hwnd=%p, backbuffer=%ux%u, klientrect=%ldx%ld",
        g_BufferCount, (int)desc.BufferDesc.Format, (void*)g_Hwnd,
        g_BackbufferW, g_BackbufferH, rc.right - rc.left, rc.bottom - rc.top);
    return true;
}

// Re-reads radio_style.ini when its timestamp changes, so the look can be
// retuned while the game is running.
void HotReloadStyle() {
    static char  path[MAX_PATH] = {};
    static bool  resolved = false;
    static FILETIME lastWrite = {};
    static int   ticks = 0;

    if (++ticks < 30) return;        // about twice a second
    ticks = 0;

    if (!resolved) {
        resolved = true;
        if (!g_SelfModule || !GetModuleFileNameA(g_SelfModule, path, MAX_PATH)) { path[0] = 0; return; }
        char* sl = strrchr(path, '\\');
        if (!sl) { path[0] = 0; return; }
        *(sl + 1) = 0;
        strcat(path, "radio_style.ini");
    }
    if (!path[0]) return;

    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) return;
    if (fad.ftLastWriteTime.dwLowDateTime  == lastWrite.dwLowDateTime &&
        fad.ftLastWriteTime.dwHighDateTime == lastWrite.dwHighDateTime) return;

    lastWrite = fad.ftLastWriteTime;
    RadioStyle_Load(path, g_OverlayStyle);
}

void RenderOverlay(IDXGISwapChain3* swap) {
    HotReloadStyle();

    g_OverlayState.held   = g_Held.load();
    const bool pad = g_UsingController.load();
    g_OverlayState.prompt     = pad ? kPromptPad : kPromptKey;


    if (g_VolumeDirty.exchange(false)) {
        int v = g_PendingVolume.load();
        if (v >= 0) {
            g_OverlayState.volume    = v;
            g_OverlayState.maxVolume = g_PendingMax.load();
            RadioOverlay_Show(g_OverlayState);
        }
    }

    ImGui_ImplDX12_NewFrame();
    ImGui_ImplWin32_NewFrame();

    // The Win32 backend measures the window's client rect, which is not always
    // the size of the thing we are drawing into — render scaling and DPI both
    // break that assumption. Drive the UI from the back buffer instead.
    if (g_BackbufferW && g_BackbufferH) {
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2((float)g_BackbufferW, (float)g_BackbufferH);
        io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
    }

    ImGui::NewFrame();

    RadioOverlay_Draw(g_OverlayState, g_OverlayStyle, ImGui::GetIO().DeltaTime);

    ImGui::Render();

    const UINT idx = swap->GetCurrentBackBufferIndex();
    if (idx >= g_BufferCount) return;
    FrameCtx& frame = g_Frames[idx];
    if (!frame.Allocator || !frame.Backbuffer) return;

    frame.Allocator->Reset();

    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags                  = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource   = frame.Backbuffer;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;

    g_CmdList->Reset(frame.Allocator, nullptr);
    g_CmdList->ResourceBarrier(1, &barrier);
    g_CmdList->OMSetRenderTargets(1, &frame.Rtv, FALSE, nullptr);
    g_CmdList->SetDescriptorHeaps(1, &g_SrvHeap);

    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), g_CmdList);

    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
    g_CmdList->ResourceBarrier(1, &barrier);
    g_CmdList->Close();

    ID3D12CommandList* lists[] = { g_CmdList };
    g_InsideOurPresent = true;
    g_Queue->ExecuteCommandLists(1, lists);
    g_InsideOurPresent = false;
}

// --- hooks -----------------------------------------------------------------

void STDMETHODCALLTYPE hkExecuteCommandLists(ID3D12CommandQueue* queue, UINT count,
                                             ID3D12CommandList* const* lists) {
    if (!g_Queue && !g_InsideOurPresent && queue) {
        D3D12_COMMAND_QUEUE_DESC desc = queue->GetDesc();
        if (desc.Type == D3D12_COMMAND_LIST_TYPE_DIRECT)
            g_Queue = queue;
    }
    oExecute(queue, count, lists);
}

HRESULT STDMETHODCALLTYPE hkPresent(IDXGISwapChain3* swap, UINT interval, UINT flags) {
    if (!g_ImGuiInitialised && g_Queue) {
        if (InitImGui(swap)) {
            g_ImGuiInitialised = true;
            g_Ready = true;
        } else {
            // Don't retry forever on a swap chain we can't handle.
            g_ImGuiInitialised = true;
            Log("Overlay deaktiveret: opsaetning fejlede.");
        }
    }

    if (g_Ready) RenderOverlay(swap);

    return oPresent(swap, interval, flags);
}

HRESULT STDMETHODCALLTYPE hkResizeBuffers(IDXGISwapChain3* swap, UINT count, UINT w, UINT h,
                                          DXGI_FORMAT format, UINT flags) {
    if (g_Ready) ReleaseRenderTargets();
    HRESULT hr = oResizeBuffers(swap, count, w, h, format, flags);
    if (g_Ready && SUCCEEDED(hr)) {
        DXGI_SWAP_CHAIN_DESC desc = {};
        if (SUCCEEDED(swap->GetDesc(&desc)) && desc.BufferCount == g_BufferCount)
            CreateRenderTargets(swap);
        else
            Log("ADVARSEL: BufferCount aendrede sig ved ResizeBuffers.");
    }
    return hr;
}

// --- vtable discovery ------------------------------------------------------

bool GetVTables(void**& swapVT, void**& queueVT) {
    WNDCLASSEXA wc = { sizeof(wc) };
    wc.lpfnWndProc   = DefWindowProcA;
    wc.hInstance     = GetModuleHandleA(nullptr);
    wc.lpszClassName = "RadioVolumeModDummy";
    if (!RegisterClassExA(&wc)) return false;

    HWND hwnd = CreateWindowA(wc.lpszClassName, "", WS_OVERLAPPEDWINDOW,
                              0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) { UnregisterClassA(wc.lpszClassName, wc.hInstance); return false; }

    bool ok = false;
    ID3D12Device*       device  = nullptr;
    ID3D12CommandQueue* queue   = nullptr;
    IDXGIFactory4*      factory = nullptr;
    IDXGISwapChain1*    swap    = nullptr;

    if (SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
        D3D12_COMMAND_QUEUE_DESC qd = {};
        qd.Type  = D3D12_COMMAND_LIST_TYPE_DIRECT;
        qd.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        if (SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) &&
            SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {

            DXGI_SWAP_CHAIN_DESC1 sd = {};
            sd.BufferCount      = 2;
            sd.Width            = 64;
            sd.Height           = 64;
            sd.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
            sd.BufferUsage      = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sd.SwapEffect       = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            sd.SampleDesc.Count = 1;

            if (SUCCEEDED(factory->CreateSwapChainForHwnd(queue, hwnd, &sd, nullptr,
                                                          nullptr, &swap))) {
                swapVT  = *reinterpret_cast<void***>(swap);
                queueVT = *reinterpret_cast<void***>(queue);
                ok = true;
            }
        }
    }

    if (swap)    swap->Release();
    if (factory) factory->Release();
    if (queue)   queue->Release();
    if (device)  device->Release();
    DestroyWindow(hwnd);
    UnregisterClassA(wc.lpszClassName, wc.hInstance);
    return ok;
}

} // namespace

// --- public API ------------------------------------------------------------

namespace Overlay {

bool Init(HMODULE selfModule) {
    g_SelfModule = selfModule;

    void** swapVT  = nullptr;
    void** queueVT = nullptr;
    if (!GetVTables(swapVT, queueVT)) {
        Log("FEJL: kunne ikke laese D3D12 vtables - overlay deaktiveret.");
        return false;
    }

    if (MH_Initialize() != MH_OK) { Log("FEJL: MH_Initialize."); return false; }

    // IDXGISwapChain: Present = 8, ResizeBuffers = 13
    // ID3D12CommandQueue: ExecuteCommandLists = 10
    bool ok = true;
    ok &= (MH_CreateHook(swapVT[8],  &hkPresent,
                         reinterpret_cast<void**>(&oPresent)) == MH_OK);
    ok &= (MH_CreateHook(swapVT[13], &hkResizeBuffers,
                         reinterpret_cast<void**>(&oResizeBuffers)) == MH_OK);
    ok &= (MH_CreateHook(queueVT[10], &hkExecuteCommandLists,
                         reinterpret_cast<void**>(&oExecute)) == MH_OK);

    if (!ok) { Log("FEJL: MH_CreateHook."); MH_Uninitialize(); return false; }

    if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
        Log("FEJL: MH_EnableHook."); MH_Uninitialize(); return false;
    }

    Log("Hooks installeret.");
    return true;
}

void Shutdown() {
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
    g_Ready = false;
}

bool IsReady() { return g_Ready.load(); }

void SetVolume(int volume, int maxVolume) {
    g_PendingVolume = volume;
    g_PendingMax    = maxVolume;
    g_VolumeDirty   = true;
}

void SetHeld(bool held) {
    g_Held = held;
}

void SetController(bool usingController) {
    g_UsingController = usingController;
}

} // namespace Overlay
