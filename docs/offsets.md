# Offsets

All three are relative to the module whose name starts with `larp-image-`
(the translated game image; the hash in its name changes between builds, so
the mod matches on the prefix). They were found on loader build `amd-4.7.3`
and are data addresses in the game's own image, so they follow the game
build, not the loader. In `larp-image-b99f876b74d4a77f.dll`, the image Vodka
maps, both land in `.data` and are referenced from code: the volume as slot 1
of an `int32` table based at `0x9F15E94`, the wheel flag as a byte compared
against 0 and 1.

| Offset | Type | Meaning |
|---|---|---|
| `0x9F15E98` | `int32` | Master media volume, `0`–`10` |
| `0x9E2FF10` | `byte`  | `1` while a selection wheel is open (radio, weapon, character) |

Equivalent gate offsets, if the one above ever stops working —
all behave identically: `0xAA538C0`, `0xAB7955C`, `0x7BC8310`, `0x9189B90`.

## Re-finding the volume value

The settings screen's copy is **not** it. That one is a cache: writing to it
changes nothing audible, and opening the settings screen overwrites it from
the master. The master is a static address, which is what makes it usable.

With Cheat Engine attached to `vodka.exe`:

1. Set Media to `6`, leave the settings page. Scan `4 Bytes`, `Exact Value`, `6`.
2. Media `3`, leave. Next scan `3`.
3. Media `8`, leave. Next scan `8`.
4. Media `2`, leave. Next scan `2`.

Four passes leaves a handful. Take the one shown in **green** — a static module
address. Writing to it changes the radio volume immediately while the settings
slider carries on reading whatever it read before.

## Re-finding the radio-wheel flag

The trick is that you cannot alt-tab while holding a key, so bind
**Next Scan-Exact Value** to a hotkey in Cheat Engine's settings (Numpad 1
works) and fire it from inside the game.

1. Wheel closed. `Byte`, `Exact Value`, `0`, First Scan.
2. Set the value box to `1`. In a vehicle, hold the radio-wheel button, press
   the hotkey.
3. Set the box to `0`, wheel closed, Next Scan normally.
4. Repeat.

Mix in `0` passes **sitting in the vehicle without holding the button** — that
is what separates the wheel flag from the many values that only mean "in a
vehicle".

To check candidates, bind **Pause the selected process** to another hotkey:
hold the button, freeze the game, then alt-tab and read the values. The flag
reads `1` only with the wheel open; anything reading `1` while you hold the
button on foot is just key state.

## What didn't work

Worth recording, to save repeating it:

* **An "in vehicle" flag.** Hard to isolate — entering a car changes hundreds
  of values at once, and if you scan while driving, every speed, RPM and wheel
  value survives the filter too. Got stuck around 1,700 candidates.
* **The radio station index.** Findable, but it persists when the radio is off
  and when you leave the vehicle, so it can't gate anything.
* **The audio mixer gains.** There are several float mirrors of the media
  volume, and the one the mixer multiplies is not in the radio's signal path.
  Forcing it changes nothing audible.
