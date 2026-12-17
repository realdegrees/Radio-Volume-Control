// ---------------------------------------------------------------------------
// overlay_d3d12.h
//
// Draws radio_overlay.h inside the game by hooking its D3D12 swap chain.
// ---------------------------------------------------------------------------

#pragma once
#include <windows.h>

namespace Overlay {

// Installs the hooks. selfModule is the mod DLL's own handle, used to find
// Oswald-SemiBold.ttf next to the DLL. Safe to call once.
bool Init(HMODULE selfModule);

// Removes the hooks. Called on DLL_PROCESS_DETACH.
void Shutdown();

// True once the first frame has been rendered through our hook.
bool IsReady();

// Called from the mod thread when the volume changes. Thread safe; the value
// is picked up by the render thread on its next frame.
void SetVolume(int volume, int maxVolume);

// Called every tick with whether the game's radio wheel is currently open.
// The overlay stays up while it is true and closes as soon as
// it goes false.
void SetHeld(bool held);

// Which input device's button prompt the overlay shows: arrows for keyboard,
// D-Pad Left + Y / B for Xbox, D-Pad Left + Triangle / Circle for PlayStation.
enum class Prompt { Keyboard, Xbox, PlayStation };
void SetPrompt(Prompt prompt);

} // namespace Overlay
