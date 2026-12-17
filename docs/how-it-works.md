# How it works

## Loading

Vodka loads every `.dll` and `.asi` in the `mods` folder beside `vodka.exe`
with `LoadLibraryW`, before the game image is mapped. The mod starts from
`DllMain` and then waits for a module named `larp-image-*` to appear.

That gets the mod running before the game initialises, and it needs no
injector and no administrator rights.

Fonts, `radio_style.ini`, `radio_config.ini` and `radio_mod_log.txt` are all
read and written beside the DLL, so they live in `mods` too.

## Rendering

The overlay hooks three functions with MinHook:

| Function | Why |
|---|---|
| `IDXGISwapChain::Present` | draw the overlay each frame |
| `IDXGIFactory::CreateSwapChain` | record the queue a swap chain is created on |
| `IDXGIFactory2::CreateSwapChainForHwnd` | the same, for the call Vodka and Streamline use |

The factory hooks are the awkward part. D3D12 only lets a command list write a
back buffer from the queue its swap chain was created on, and a swap chain
won't hand that queue over afterwards. With frame generation on, the swap
chain that reaches the real `Present` is one Streamline creates on its own
queue, so watching which queue the game submits to picks the wrong one and the
device is removed (`0x887A002B`). Recording the pair at creation is the only
reliable source, and a swap chain that was not seen at creation is never drawn
into.

The back buffer is fetched and released every frame, so the overlay holds no
reference that could block a resize or keep an old swap chain alive.

Vtable addresses come from a throwaway device and swap chain created on a
hidden window at startup; they're the same addresses the game's objects use,
since both come from the system DLLs.

Display size is taken from the back buffer rather than the window. The game
renders at a different resolution than its client rect — 3840×2160 against
2458×1353 in testing — and using the window size shrinks the overlay into a
corner.

## Volume

A plain write to the game's master media-volume value, an `int` from 0 to 10.

The settings screen keeps its own cached copy, which is *not* the master:
writing to that cache changes nothing audible, and opening the settings screen
overwrites it from the master anyway. The master is a static module address,
which is what makes it usable.

Because the mod writes the master and not the cache, the Media slider in
settings still reads whatever you last set it to, and the mod's changes don't
persist into your saved settings.

Each step reads the current value back before changing it, so adjusting the
volume in the settings menu and then nudging it in the car continues from where
the menu left it rather than snapping back.

## The gate

Two conditions together: the radio-wheel button is held, and a byte the game
sets while one of its selection wheels is open reads 1.

The byte alone is not enough, because the weapon wheel and character select
set it too. The button alone is not enough either, because `D-Pad Left` does
other things outside a vehicle. The button is read as the game sees it, so it
is `D-Pad Left` on a pad and whichever key `bindings.ini` maps to `DpadLeft`
(`Left` by default) on keyboard.

Controller buttons come from the pad state Vodka hands the game. Vodka merges
every pad it supports, and keyboard keys bound to pad buttons, into one
GameInput reading; the mod patches the `GetGamepadState` slot of Vodka's
reading table, which it finds by the table's shape rather than by an address.
While the wheel is open `Y` and `B` are removed from what the game sees, and
stay removed until released, so they adjust the volume without also leaving
the vehicle.

If that byte ever reads something other than 0 or 1, the offset no longer
points at the flag; the mod logs a warning and disables the gate rather than
locking you out of the controls entirely. The radio-wheel button alone then
acts as the modifier.
