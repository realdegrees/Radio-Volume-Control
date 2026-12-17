// ---------------------------------------------------------------------------
// overlay_d3d12.cpp
//
// Renders the radio overlay inside the game.
//
// How it works:
//   1. A throwaway device and swap chain are created on a hidden window, only
//      to read the vtable addresses of IDXGISwapChain::Present and
//      IDXGIFactory::CreateSwapChain / CreateSwapChainForHwnd. Those are the
//      same addresses the game's objects use, since they share the system DLLs.
//   2. MinHook detours all three.
//   3. The factory hooks record which command queue each swap chain is created
//      on. A command list that writes a back buffer may only run on that
//      queue, and there is no way to ask a swap chain for it afterwards.
//   4. Present does the drawing, and only for a swap chain whose queue was
//      recorded.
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
std::atomic<Overlay::Prompt> g_Prompt{ Overlay::Prompt::Keyboard };

// PromptFont glyphs, UTF-8.
//   U+219E D-Pad Left   U+21D1 Xbox Y   U+21D2 Xbox B
//   U+21E1 Triangle     U+21E2 Circle
//   U+23F6 Arrow Up     U+23F7 Arrow Down
const char* kPromptPad = "\xE2\x86\x9E  \xE2\x87\x91 / \xE2\x87\x92";
const char* kPromptSony = "\xE2\x86\x9E  \xE2\x87\xA1 / \xE2\x87\xA2";
const char* kPromptKey = "\xE2\x8F\xB6 / \xE2\x8F\xB7";

const char* kPadUp     = "\xE2\x87\x91";   // Xbox Y
const char* kPadDown   = "\xE2\x87\x92";   // Xbox B
const char* kKeyUp     = "\xE2\x8F\xB6";   // Arrow Up
const char* kKeyDown   = "\xE2\x8F\xB7";   // Arrow Down
std::atomic<bool> g_Ready{ false };

HMODULE g_SelfModule = nullptr;

bool g_ImGuiInitialised = false;

ID3D12Device*              g_Device       = nullptr;
ID3D12GraphicsCommandList* g_CmdList      = nullptr;
ID3D12DescriptorHeap*      g_SrvHeap      = nullptr;
ID3D12DescriptorHeap*      g_RtvHeap      = nullptr;
HWND                       g_Hwnd         = nullptr;
DXGI_FORMAT                g_RtvFormat    = DXGI_FORMAT_UNKNOWN;
UINT                       g_BackbufferW  = 0;
UINT                       g_BackbufferH  = 0;

// One allocator per back-buffer index, created on first use.
const UINT kMaxBuffers = 16;
ID3D12CommandAllocator* g_Allocators[kMaxBuffers] = {};

// Swap chains seen at creation, each with the queue it was created on. Under
// frame generation the swap chain that reaches the real Present belongs to
// Streamline's queue rather than the game's, and drawing into its buffers from
// any other queue removes the device.
struct SwapQueue {
    void*               Swap  = nullptr;
    ID3D12CommandQueue* Queue = nullptr;
};
const int kMaxSwapQueues = 8;
SwapQueue g_SwapQueues[kMaxSwapQueues];
int       g_NextSwapQueue = 0;
SRWLOCK   g_SwapQueueLock = SRWLOCK_INIT;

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
typedef HRESULT (STDMETHODCALLTYPE* CreateSwapChainFn)(IDXGIFactory*, IUnknown*,
                                                       DXGI_SWAP_CHAIN_DESC*,
                                                       IDXGISwapChain**);
typedef HRESULT (STDMETHODCALLTYPE* CreateSwapChainForHwndFn)(
    IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);

PresentFn                oPresent                = nullptr;
CreateSwapChainFn        oCreateSwapChain        = nullptr;
CreateSwapChainForHwndFn oCreateSwapChainForHwnd = nullptr;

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

void RememberSwapQueue(void* swap, IUnknown* device) {
    ID3D12CommandQueue* queue = nullptr;
    if (!swap || !device || FAILED(device->QueryInterface(IID_PPV_ARGS(&queue)))) return;

    AcquireSRWLockExclusive(&g_SwapQueueLock);
    int slot = -1;
    for (int i = 0; i < kMaxSwapQueues; i++)
        if (g_SwapQueues[i].Swap == swap) { slot = i; break; }
    if (slot < 0) {
        slot = g_NextSwapQueue;
        g_NextSwapQueue = (g_NextSwapQueue + 1) % kMaxSwapQueues;
    }
    if (g_SwapQueues[slot].Queue) g_SwapQueues[slot].Queue->Release();
    g_SwapQueues[slot].Swap  = swap;
    g_SwapQueues[slot].Queue = queue;
    ReleaseSRWLockExclusive(&g_SwapQueueLock);

    Log("Swapchain %p oprettet paa queue %p.", swap, (void*)queue);
}

// Returns the queue the swap chain was created on with a reference held, or
// null for a swap chain that was not seen at creation.
ID3D12CommandQueue* AcquireQueueFor(void* swap) {
    ID3D12CommandQueue* queue = nullptr;
    AcquireSRWLockShared(&g_SwapQueueLock);
    for (int i = 0; i < kMaxSwapQueues; i++) {
        if (g_SwapQueues[i].Swap == swap) {
            queue = g_SwapQueues[i].Queue;
            if (queue) queue->AddRef();
            break;
        }
    }
    ReleaseSRWLockShared(&g_SwapQueueLock);
    return queue;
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
        0x21E1, 0x21E2,   // Triangle, Circle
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

bool InitImGui(IDXGISwapChain3* swap, ID3D12CommandQueue* queue) {
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&g_Device)))) {
        Log("FEJL: queue GetDevice fejlede.");
        return false;
    }

    DXGI_SWAP_CHAIN_DESC desc = {};
    if (FAILED(swap->GetDesc(&desc))) { Log("FEJL: GetDesc fejlede."); return false; }

    g_Hwnd      = desc.OutputWindow;
    g_RtvFormat = desc.BufferDesc.Format;
    if (desc.BufferCount == 0 || desc.BufferCount > kMaxBuffers) {
        Log("FEJL: uventet BufferCount=%u", desc.BufferCount);
        return false;
    }

    // A single slot is enough: OMSetRenderTargets copies the descriptor when
    // the command is recorded, so it can be rewritten for the next frame.
    D3D12_DESCRIPTOR_HEAP_DESC rtv = {};
    rtv.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv.NumDescriptors = 1;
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

    if (FAILED(g_Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                IID_PPV_ARGS(&g_Allocators[0])))) {
        Log("FEJL: CommandAllocator fejlede."); return false;
    }

    if (FAILED(g_Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                           g_Allocators[0], nullptr,
                                           IID_PPV_ARGS(&g_CmdList)))) {
        Log("FEJL: CreateCommandList fejlede."); return false;
    }
    g_CmdList->Close();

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
    queue->AddRef();   // the backend keeps this pointer for its texture uploads
    info.CommandQueue         = queue;
    info.NumFramesInFlight    = (int)desc.BufferCount;
    info.RTVFormat            = g_RtvFormat;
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
    Log("Overlay klar. Swapchain=%p, queue=%p, buffers=%u, format=%d, hwnd=%p, "
        "backbuffer=%ux%u, klientrect=%ldx%ld",
        (void*)swap, (void*)queue, desc.BufferCount, (int)g_RtvFormat, (void*)g_Hwnd,
        desc.BufferDesc.Width, desc.BufferDesc.Height,
        rc.right - rc.left, rc.bottom - rc.top);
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

// Draws into the buffer about to be presented. The buffer is fetched and
// released each frame, so the overlay never holds a reference that would keep a
// swap chain alive across a resize or a re-creation.
void RenderOverlay(IDXGISwapChain3* swap, ID3D12CommandQueue* queue) {
    const UINT idx = swap->GetCurrentBackBufferIndex();
    if (idx >= kMaxBuffers) return;

    ID3D12Resource* buffer = nullptr;
    if (FAILED(swap->GetBuffer(idx, IID_PPV_ARGS(&buffer)))) return;

    // The ImGui pipeline is built for one device and one target format.
    const D3D12_RESOURCE_DESC rd = buffer->GetDesc();
    ID3D12Device* device = nullptr;
    buffer->GetDevice(IID_PPV_ARGS(&device));
    const bool usable = (device == g_Device) && (rd.Format == g_RtvFormat);
    if (device) device->Release();

    ID3D12CommandAllocator*& allocator = g_Allocators[idx];
    if (usable && !allocator)
        g_Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                         IID_PPV_ARGS(&allocator));

    if (!usable || !allocator || FAILED(allocator->Reset())) {
        buffer->Release();
        return;
    }

    g_BackbufferW = (UINT)rd.Width;
    g_BackbufferH = (UINT)rd.Height;

    HotReloadStyle();

    g_OverlayState.held   = g_Held.load();
    const Overlay::Prompt prompt = g_Prompt.load();
    g_OverlayState.prompt     = prompt == Overlay::Prompt::PlayStation ? kPromptSony
                              : prompt == Overlay::Prompt::Xbox        ? kPromptPad
                                                              : kPromptKey;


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

    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_RtvHeap->GetCPUDescriptorHandleForHeapStart();
    g_Device->CreateRenderTargetView(buffer, nullptr, rtv);

    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags                  = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource   = buffer;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;

    g_CmdList->Reset(allocator, nullptr);
    g_CmdList->ResourceBarrier(1, &barrier);
    g_CmdList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    g_CmdList->SetDescriptorHeaps(1, &g_SrvHeap);

    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), g_CmdList);

    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
    g_CmdList->ResourceBarrier(1, &barrier);
    g_CmdList->Close();

    ID3D12CommandList* lists[] = { g_CmdList };
    queue->ExecuteCommandLists(1, lists);
    buffer->Release();
}

// --- hooks -----------------------------------------------------------------

HRESULT STDMETHODCALLTYPE hkCreateSwapChain(IDXGIFactory* factory, IUnknown* device,
                                            DXGI_SWAP_CHAIN_DESC* desc,
                                            IDXGISwapChain** out) {
    const HRESULT hr = oCreateSwapChain(factory, device, desc, out);
    if (SUCCEEDED(hr) && out) RememberSwapQueue(*out, device);
    return hr;
}

HRESULT STDMETHODCALLTYPE hkCreateSwapChainForHwnd(
    IDXGIFactory2* factory, IUnknown* device, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput* output,
    IDXGISwapChain1** out) {
    const HRESULT hr = oCreateSwapChainForHwnd(factory, device, hwnd, desc, fullscreen,
                                               output, out);
    if (SUCCEEDED(hr) && out) RememberSwapQueue(*out, device);
    return hr;
}

HRESULT STDMETHODCALLTYPE hkPresent(IDXGISwapChain3* swap, UINT interval, UINT flags) {
    if (!(flags & DXGI_PRESENT_TEST)) {
        if (ID3D12CommandQueue* queue = AcquireQueueFor(swap)) {
            if (!g_ImGuiInitialised) {
                // Don't retry forever on a swap chain we can't handle.
                g_ImGuiInitialised = true;
                if (InitImGui(swap, queue)) g_Ready = true;
                else Log("Overlay deaktiveret: opsaetning fejlede.");
            }
            if (g_Ready) RenderOverlay(swap, queue);
            queue->Release();
        }
    }

    return oPresent(swap, interval, flags);
}

// --- vtable discovery ------------------------------------------------------

bool GetVTables(void**& swapVT, void**& factoryVT) {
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
                swapVT    = *reinterpret_cast<void***>(swap);
                factoryVT = *reinterpret_cast<void***>(factory);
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

    void** swapVT    = nullptr;
    void** factoryVT = nullptr;
    if (!GetVTables(swapVT, factoryVT)) {
        Log("FEJL: kunne ikke laese D3D12 vtables - overlay deaktiveret.");
        return false;
    }

    if (MH_Initialize() != MH_OK) { Log("FEJL: MH_Initialize."); return false; }

    // IDXGISwapChain: Present = 8
    // IDXGIFactory: CreateSwapChain = 10, IDXGIFactory2: CreateSwapChainForHwnd = 15
    bool ok = true;
    ok &= (MH_CreateHook(swapVT[8], &hkPresent,
                         reinterpret_cast<void**>(&oPresent)) == MH_OK);
    ok &= (MH_CreateHook(factoryVT[10], &hkCreateSwapChain,
                         reinterpret_cast<void**>(&oCreateSwapChain)) == MH_OK);
    ok &= (MH_CreateHook(factoryVT[15], &hkCreateSwapChainForHwnd,
                         reinterpret_cast<void**>(&oCreateSwapChainForHwnd)) == MH_OK);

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

void SetPrompt(Prompt prompt) {
    g_Prompt = prompt;
}

} // namespace Overlay
