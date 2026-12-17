// ---------------------------------------------------------------------------
// RadioVolumeMod
//
// Controls the in-car radio volume by writing the game's master media-volume
// value directly:
//
//     larp-image-<hash>.dll + 0x9F15E98      (int32, range 0..10)
//
// The hash in the module name changes between game builds, so the module is
// located by prefix rather than by its full name.
//
// Loaded by Vodka as a native mod: any .dll in the mods folder beside
// vodka.exe is loaded before the game image is mapped.
//
// Controls, live while the game's radio wheel is open:
//     Arrow Up / Arrow Down              keyboard
//     D-Pad Left + Y / B                 controller (SDL3)
//
// Each step is one notch out of ten, i.e. 10%.
//
// The current value is read back from the game before every step, so if the
// volume is changed in the settings screen the mod continues from there
// instead of snapping back to its own last value.
// ---------------------------------------------------------------------------

#include <windows.h>
#include <tlhelp32.h>
#include <fstream>
#include <string>
#include <thread>
#include <atomic>
#include <algorithm>
#include <cstdlib>
#include <cstdio>

#include "overlay_d3d12.h"

static const wchar_t* kModulePrefix  = L"larp-image-";
static const uintptr_t kVolumeOffset = 0x9F15E98;

// Byte flag, 1 while the game's own radio wheel is open. The wheel only opens
// in a vehicle, so this gates the mod to exactly the moments the wheel is up.
// On keyboard the flag is the modifier itself: Vodka opens the wheel with
// whichever key bindings.ini maps to DpadLeft, and the flag follows that key
// through any rebinding. Several other offsets behave identically if this one
// ever breaks: 0xAA538C0, 0xAB7955C, 0x7BC8310.
static const uintptr_t kWheelOffset = 0x9E2FF10;

// Keyboard modifier used only when the wheel flag is unusable: Vodka's default
// DpadLeft binding.
static const DWORD kFallbackHoldKey = VK_LEFT;

static const int kVolumeMin = 0;
static const int kVolumeMax = 10;

// Config and log live next to the DLL, so the mod is self-contained wherever
// it is dropped.
static const char* kConfigName = "radio_config.ini";
static const char* kLogName    = "radio_mod_log.txt";

// Write our stored volume once when the mod loads. Set to false if you would
// rather the game keep whatever the settings screen last applied.
static const bool kApplySavedVolumeOnLoad = true;

// Re-assert our volume every tick. Leave false unless you find the game
// overwriting the value; true means the in-game Media slider can no longer
// change the radio volume, because the mod keeps winning.
static const bool kEnforceEveryTick = false;

static HMODULE           g_SelfModule = nullptr;
static std::atomic<int>  g_RadioVolume{ 5 };   // 0..10
static std::atomic<bool> g_Running{ true };

static std::atomic<bool> g_KeyHold{ false };
static std::atomic<bool> g_KeyUp{ false };
static std::atomic<bool> g_KeyDown{ false };
static HHOOK g_KeyboardHook = nullptr;

static volatile int* g_VolumeAddr = nullptr;
static volatile unsigned char* g_WheelAddr = nullptr;
static bool g_GateEnabled = true;

static int ClampVolume(int v) {
    if (v < kVolumeMin) return kVolumeMin;
    if (v > kVolumeMax) return kVolumeMax;
    return v;
}

// --- paths -----------------------------------------------------------------

// Builds a path to a file sitting beside this DLL.
static std::string ModPath(const char* file) {
    char buf[MAX_PATH] = {};
    if (g_SelfModule && GetModuleFileNameA(g_SelfModule, buf, MAX_PATH)) {
        std::string p(buf);
        size_t slash = p.find_last_of('\\');
        if (slash != std::string::npos) return p.substr(0, slash + 1) + file;
    }
    return std::string(file);
}

// --- logging ---------------------------------------------------------------

static void Log(const char* msg) {
    std::ofstream log(ModPath(kLogName), std::ios::app);
    if (log) log << msg << "\n";
}

// --- config ----------------------------------------------------------------

static void SaveConfig() {
    std::ofstream cfg(ModPath(kConfigName));
    if (cfg) cfg << "CarRadioVolume=" << g_RadioVolume.load() << "\n";
}

static void LoadConfig() {
    std::ifstream cfg(ModPath(kConfigName));
    if (!cfg) { SaveConfig(); return; }
    std::string line;
    while (std::getline(cfg, line)) {
        if (line.rfind("CarRadioVolume=", 0) == 0) {
            g_RadioVolume = ClampVolume(std::atoi(line.substr(15).c_str()));
        }
    }
}

// --- keyboard --------------------------------------------------------------

static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION) {
        KBDLLHOOKSTRUCT* kb = (KBDLLHOOKSTRUCT*)lParam;
        bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
        bool isUp   = (wParam == WM_KEYUP   || wParam == WM_SYSKEYUP);

        if (isDown) {
            if      (kb->vkCode == kFallbackHoldKey) g_KeyHold = true;
            else if (kb->vkCode == VK_UP)           g_KeyUp   = true;
            else if (kb->vkCode == VK_DOWN)         g_KeyDown = true;
        } else if (isUp) {
            if      (kb->vkCode == kFallbackHoldKey) g_KeyHold = false;
            else if (kb->vkCode == VK_UP)           g_KeyUp   = false;
            else if (kb->vkCode == VK_DOWN)         g_KeyDown = false;
        }
    }
    return CallNextHookEx(g_KeyboardHook, nCode, wParam, lParam);
}

static void HookThread() {
    g_KeyboardHook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc,
                                       GetModuleHandle(nullptr), 0);
    MSG msg;
    while (g_Running && GetMessage(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }
    if (g_KeyboardHook) UnhookWindowsHookEx(g_KeyboardHook);
}

// --- SDL3 controller -------------------------------------------------------

typedef void*    SDL_Gamepad;
typedef uint32_t SDL_JoystickID;
typedef SDL_JoystickID* (*PFN_SDL_GetGamepads)(int* count);
typedef SDL_Gamepad*    (*PFN_SDL_OpenGamepad)(SDL_JoystickID instance_id);
typedef bool            (*PFN_SDL_GetGamepadButton)(SDL_Gamepad* gamepad, int button);
typedef void            (*PFN_SDL_free)(void* mem);

static PFN_SDL_GetGamepads      pSDL_GetGamepads      = nullptr;
static PFN_SDL_OpenGamepad      pSDL_OpenGamepad      = nullptr;
static PFN_SDL_GetGamepadButton pSDL_GetGamepadButton = nullptr;
static PFN_SDL_free             pSDL_free             = nullptr;
static SDL_Gamepad*             g_Gamepad             = nullptr;

// SDL3 gamepad button indices
static const int SDL_GAMEPAD_BUTTON_EAST      = 1;    // B  = volume down
static const int SDL_GAMEPAD_BUTTON_NORTH     = 3;    // Y  = volume up
static const int SDL_GAMEPAD_BUTTON_DPAD_LEFT = 13;   // held = radio wheel

static void InitSDL3Controller() {
    HMODULE hSDL = GetModuleHandleA("SDL3.dll");
    if (!hSDL) return;
    pSDL_GetGamepads      = (PFN_SDL_GetGamepads)     GetProcAddress(hSDL, "SDL_GetGamepads");
    pSDL_OpenGamepad      = (PFN_SDL_OpenGamepad)     GetProcAddress(hSDL, "SDL_OpenGamepad");
    pSDL_GetGamepadButton = (PFN_SDL_GetGamepadButton)GetProcAddress(hSDL, "SDL_GetGamepadButton");
    pSDL_free             = (PFN_SDL_free)            GetProcAddress(hSDL, "SDL_free");
}

// As a proxy DLL the mod starts before SDL3.dll is loaded, so binding once at
// startup finds nothing. Keep looking until it shows up.
static void EnsureSDL3Bound() {
    if (pSDL_GetGamepads) return;
    static int ticks = 0;
    if (++ticks < 30) return;      // roughly twice a second
    ticks = 0;
    InitSDL3Controller();
}

static void UpdateGamepadHandle() {
    if (!pSDL_GetGamepads || !pSDL_OpenGamepad || g_Gamepad != nullptr) return;
    int count = 0;
    SDL_JoystickID* ids = pSDL_GetGamepads(&count);
    if (ids && count > 0) g_Gamepad = pSDL_OpenGamepad(ids[0]);
    if (ids && pSDL_free) pSDL_free(ids);
}

// --- game memory -----------------------------------------------------------

static uintptr_t FindGameModuleBase() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return 0;

    MODULEENTRY32W me = { sizeof(me) };
    uintptr_t base = 0;
    const size_t prefixLen = wcslen(kModulePrefix);

    if (Module32FirstW(snap, &me)) {
        do {
            if (_wcsnicmp(me.szModule, kModulePrefix, prefixLen) == 0) {
                base = (uintptr_t)me.modBaseAddr;
                break;
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return base;
}

static bool ReadVolume(int& out) {
    if (!g_VolumeAddr) return false;
    __try {
        out = *g_VolumeAddr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_VolumeAddr = nullptr;
        return false;
    }
}

// Reads the radio-wheel flag. Returns true if the gate is off or unreadable,
// so a wrong offset after a game update degrades to the old behaviour rather
// than breaking the mod outright.
// Separate function so the __try has no C++ objects to unwind.
static bool ProbeWheelByte(unsigned char& out) {
    __try {
        out = *g_WheelAddr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool RadioWheelOpen() {
    if (!g_GateEnabled || !g_WheelAddr) return true;
    __try {
        return *g_WheelAddr != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_WheelAddr = nullptr;
        return true;
    }
}

static void WriteVolume(int v) {
    if (!g_VolumeAddr) return;
    __try {
        *g_VolumeAddr = v;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_VolumeAddr = nullptr;
        Log("FEJL: skrivning til volumen-adressen fejlede.");
    }
}

// Steps the volume one notch, starting from whatever the game currently holds
// rather than from our own last value. That keeps the mod in sync with changes
// made in the settings screen.
static void StepVolume(int delta) {
    int current = 0;
    if (!ReadVolume(current)) return;

    current = ClampVolume(current);
    int next = ClampVolume(current + delta);
    if (next == current) {
        g_RadioVolume = current;
        Overlay::SetVolume(current, kVolumeMax);
        return;
    }

    WriteVolume(next);
    g_RadioVolume = next;
    SaveConfig();
    Overlay::SetVolume(next, kVolumeMax);
}

// --- main loop -------------------------------------------------------------

static void ModThread() {
    LoadConfig();
    std::thread(HookThread).detach();
    InitSDL3Controller();

    // The game module may not be mapped yet when we are injected.
    uintptr_t base = 0;
    for (int i = 0; i < 120 && g_Running && base == 0; i++) {
        base = FindGameModuleBase();
        if (!base) Sleep(500);
    }

    if (!base) {
        Log("FEJL: fandt ikke et modul der starter med 'larp-image-'.");
        Beep(400, 400);
        return;
    }

    g_VolumeAddr = (volatile int*)(base + kVolumeOffset);
    g_WheelAddr  = (volatile unsigned char*)(base + kWheelOffset);

    // If that byte is anything other than 0 or 1, the offset no longer points
    // at the flag. Turn the gate off rather than locking the mod out.
    {
        unsigned char probe = 0;
        if (!ProbeWheelByte(probe)) {
            g_GateEnabled = false;
            Log("ADVARSEL: kunne ikke laese radiohjul-flag - gate slaaet fra.");
        } else if (probe > 1) {
            g_GateEnabled = false;
            char buf[160];
            sprintf_s(buf, "ADVARSEL: radiohjul-flag paa +0x%llX er %u - gate slaaet fra.",
                      (unsigned long long)kWheelOffset, (unsigned)probe);
            Log(buf);
        }
    }

    if (!Overlay::Init(g_SelfModule))
        Log("ADVARSEL: overlay kunne ikke starte - moddet virker stadig uden.");

    // Sanity check: the value should be a volume step, 0..10.
    int current = -1;
    if (!ReadVolume(current) || current < kVolumeMin || current > kVolumeMax) {
        char buf[192];
        sprintf_s(buf, "ADVARSEL: vaerdien paa +0x%llX er %d, ikke %d-%d. "
                       "Offset passer maaske ikke til denne spilversion.",
                  (unsigned long long)kVolumeOffset, current, kVolumeMin, kVolumeMax);
        Log(buf);
        Beep(500, 300);
    }

    if (kApplySavedVolumeOnLoad) WriteVolume(g_RadioVolume.load());

    while (g_Running) {
        bool held = false, up = false, down = false;

        EnsureSDL3Bound();
        UpdateGamepadHandle();
        if (g_Gamepad && pSDL_GetGamepadButton) {
            if (pSDL_GetGamepadButton(g_Gamepad, SDL_GAMEPAD_BUTTON_DPAD_LEFT)) {
                held = true;
                if (pSDL_GetGamepadButton(g_Gamepad, SDL_GAMEPAD_BUTTON_NORTH)) up   = true;
                if (pSDL_GetGamepadButton(g_Gamepad, SDL_GAMEPAD_BUTTON_EAST))  down = true;
            }
        }

        bool padHeld = held;

        const bool gateUsable = g_GateEnabled && g_WheelAddr;
        const bool wheelOpen  = RadioWheelOpen();

        if (gateUsable ? wheelOpen : g_KeyHold.load()) {
            held = true;
            if (g_KeyUp.load())   up   = true;
            if (g_KeyDown.load()) down = true;
        }

        // Only act while the game's radio wheel is actually up.
        if (!wheelOpen) held = false;

        if (held) Overlay::SetController(padHeld);

        Overlay::SetHeld(held);

        if (held && (up || down)) {
            StepVolume(up ? 1 : -1);
            Sleep(160);   // repeat rate while held
        } else if (kEnforceEveryTick) {
            WriteVolume(g_RadioVolume.load());
        }

        Sleep(16);
    }
}

// --- entry point -----------------------------------------------------------

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        g_SelfModule = hModule;
        std::thread(ModThread).detach();
    } else if (reason == DLL_PROCESS_DETACH) {
        g_Running = false;
        Overlay::Shutdown();
    }
    return TRUE;
}