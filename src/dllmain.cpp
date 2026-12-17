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
//     Y / B (Triangle / Circle)          controller
//
// Controller buttons are read from the pad state Vodka hands the game, so any
// pad Vodka supports works, and Y / B are kept from the game while the wheel
// is open.
//
// Each step is one notch out of ten, i.e. 10%.
//
// The current value is read back from the game before every step, so if the
// volume is changed in the settings screen the mod continues from there
// instead of snapping back to its own last value.
// ---------------------------------------------------------------------------

#include <windows.h>
#include <tlhelp32.h>
#include <setupapi.h>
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

// --- input -----------------------------------------------------------------

// GameInput gamepad state, as Vodka's reading table returns it to the game.
struct PadState {
    uint32_t buttons;
    float    leftTrigger, rightTrigger;
    float    leftX, leftY, rightX, rightY;
};

static const uint32_t kPadB    = 0x008;
static const uint32_t kPadY    = 0x020;
static const uint32_t kPadLeft = 0x100;

typedef bool (WINAPI *PFN_GamepadState)(const void* reading, PadState* out);

static const int kReadingSlots    = 25;
static const int kGamepadStateSlot = 22;

static void**           g_ReadingTable = nullptr;
static PFN_GamepadState oGamepadState  = nullptr;

static std::atomic<uint32_t> g_PadButtons{ 0 };
static std::atomic<uint32_t> g_PadWithheld{ 0 };

// Whether volume input is live: the wheel flag when it is usable, else the
// wheel button itself.
static bool VolumeInputLive(uint32_t buttons) {
    if (g_GateEnabled && g_WheelAddr) return RadioWheelOpen();
    return (buttons & kPadLeft) != 0;
}

// Y and B stay hidden from the game until they are released, so closing the
// wheel with one still down does not fire its normal action.
static bool WINAPI hkGamepadState(const void* reading, PadState* out) {
    if (!oGamepadState(reading, out)) return false;

    const uint32_t buttons = out->buttons;
    uint32_t withheld = g_PadWithheld.load() & buttons;
    if (VolumeInputLive(buttons)) withheld |= buttons & (kPadY | kPadB);

    g_PadButtons  = buttons;
    g_PadWithheld = withheld;
    out->buttons  = buttons & ~withheld;
    return true;
}

// Vodka's reading table is the one run of 25 code pointers in its read-only
// data whose unsupported slots all share one stub. Finding it by that shape
// needs no offsets tied to a Vodka version.
static void** FindReadingTable() {
    static const int kStub[]  = { 7, 8, 9, 10, 11, 12, 13, 16, 17, 18, 19, 20, 21, 23, 24 };
    static const int kOwned[] = { 0, 1, 2, 3, 4, 5, 6, 14, 15, 22 };

    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(nt);
    const int count = nt->FileHeader.NumberOfSections;

    auto isCode = [&](void* p) {
        for (int i = 0; i < count; i++) {
            if (!(sections[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
            BYTE* start = base + sections[i].VirtualAddress;
            if ((BYTE*)p >= start && (BYTE*)p < start + sections[i].Misc.VirtualSize) return true;
        }
        return false;
    };

    void** found = nullptr;
    for (int i = 0; i < count; i++) {
        if (sections[i].Characteristics & (IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_WRITE)) continue;
        void** table = (void**)(base + sections[i].VirtualAddress);
        void** end   = table + sections[i].Misc.VirtualSize / sizeof(void*) - kReadingSlots;
        for (; table <= end; table++) {
            void* stub = table[kStub[0]];
            if (!isCode(stub)) continue;
            bool match = true;
            for (int s : kStub)  if (table[s] != stub) { match = false; break; }
            if (!match) continue;
            for (int s : kOwned) if (table[s] == stub || !isCode(table[s])) { match = false; break; }
            if (!match) continue;
            if (found) return nullptr;
            found = table;
        }
    }
    return found;
}

static void SetGamepadStateSlot(void* fn) {
    void** slot = &g_ReadingTable[kGamepadStateSlot];
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return;
    *slot = fn;
    VirtualProtect(slot, sizeof(void*), old, &old);
}

static void HookGameInput() {
    g_ReadingTable = FindReadingTable();
    if (!g_ReadingTable) {
        Log("FEJL: fandt ikke Vodkas input-tabel - controller-knapper virker ikke.");
        return;
    }
    oGamepadState = (PFN_GamepadState)g_ReadingTable[kGamepadStateSlot];
    SetGamepadStateSlot((void*)hkGamepadState);
    Log("Input-tabel fundet.");
}

static void UnhookGameInput() {
    if (g_ReadingTable && oGamepadState) SetGamepadStateSlot((void*)oGamepadState);
}

static bool KeyDown(int vk) {
    return GetAsyncKeyState(vk) < 0;
}

// The wheel is opened by a held key on keyboard, so any key being down while
// it is open means keyboard.
static bool AnyKeyboardKeyDown() {
    for (int vk = VK_BACK; vk <= VK_OEM_CLEAR; vk++)
        if (KeyDown(vk)) return true;
    return false;
}

// Vodka reports every pad to the game as one anonymous device, so the pad's
// make is taken from the HID devices present.
static bool SonyPadPresent() {
    static const GUID kHid = { 0x4D1E55B2, 0xF16F, 0x11CF, { 0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30 } };
    HDEVINFO set = SetupDiGetClassDevsW(&kHid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return false;

    bool found = false;
    SP_DEVICE_INTERFACE_DATA iface = { sizeof(iface) };
    for (DWORD i = 0; !found && SetupDiEnumDeviceInterfaces(set, nullptr, &kHid, i, &iface); i++) {
        union {
            SP_DEVICE_INTERFACE_DETAIL_DATA_W detail;
            wchar_t raw[1024];
        } buf;
        buf.detail.cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &iface, &buf.detail, sizeof(buf), nullptr, nullptr))
            continue;
        _wcslwr_s(buf.detail.DevicePath, wcslen(buf.detail.DevicePath) + 1);
        found = wcsstr(buf.detail.DevicePath, L"vid_054c") != nullptr       // USB
             || wcsstr(buf.detail.DevicePath, L"vid&0002054c") != nullptr;  // Bluetooth
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

// --- main loop -------------------------------------------------------------

static void ModThread() {
    LoadConfig();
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

    HookGameInput();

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

    bool wasHeld = false, sonyPad = false;

    while (g_Running) {
        const uint32_t buttons = g_PadButtons.load();
        const bool held = VolumeInputLive(buttons);
        const bool up   = (buttons & kPadY) != 0 || KeyDown(VK_UP);
        const bool down = (buttons & kPadB) != 0 || KeyDown(VK_DOWN);

        if (held) {
            if (!wasHeld) sonyPad = SonyPadPresent();
            Overlay::SetPrompt(AnyKeyboardKeyDown() ? Overlay::Prompt::Keyboard
                             : sonyPad              ? Overlay::Prompt::PlayStation
                                                    : Overlay::Prompt::Xbox);
        }
        wasHeld = held;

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
        UnhookGameInput();
        Overlay::Shutdown();
    }
    return TRUE;
}