# Test app

A desktop harness for designing the overlay without launching the game. It
draws the same `radio_overlay.h` the mod does, with sliders for every value.

It's built on Dear ImGui's own D3D12 example, so it needs that sample's
scaffolding:

1. Clone [Dear ImGui](https://github.com/ocornut/imgui).
2. Copy `testapp/main.cpp` over `examples/example_win32_directx12/main.cpp`.
3. Copy `src/radio_overlay.h`, `src/radio_style_io.h`, `assets/radio_style.ini`
   and both `.ttf` files from `assets/fonts/` into that folder.
4. From an **x64 Native Tools Command Prompt**, in that folder: `build_win.bat`
5. Run `Debug\example_win32_directx12.exe`.

## Using it

* **Pinned** keeps both elements on screen while you work.
* **Controller prompt** flips the glyphs between pad and keyboard.
* **Volume** drives the popup.
* **Save to radio_style.ini** writes everything back out; drop that file into
  Vodka's `mods\` and the running game picks it up within half a second.

The app also watches `radio_style.ini` itself, so editing the file in a text
editor updates the view live.
