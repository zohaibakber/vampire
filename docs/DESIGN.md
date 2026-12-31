# Vampire design language

Vampire is a tiling desktop you drive from the keyboard. It looks like one dark sheet with a lamp behind it: near-black
surfaces, quiet type, one line of light on whatever you are using.

The look grew out of [Switchblade](https://anoma.ly/switchblade/), the launcher Vampire can run. Every Vampire surface is
built the way that panel is: something to type into, rows, and a foot that says what the keys do. The manners come from
macOS. Neither is copied. Vampire has no Dock, no title bars and no window buttons, and it draws its own icons and wallpaper.

## Five rules

1. **Type first.** Open a surface and start typing. The big line at the top filters, finds or goes there.
2. **One row, one foot.** Lists use the same row everywhere. The foot names the main act and its key, so nobody has to
   remember them.
3. **The accent is a pointer.** It marks where you type, what is chosen among equals, what is on, and what is unread.
   It never fills a surface or a button.
4. **Light, not lines.** Depth comes from shade, a lit edge and a soft shadow. A line only separates rows and columns.
5. **Never a spinner.** The old view stays until the new one is ready. A long wait is said in words, with how far it is.

## Type

[Inter](https://github.com/rsms/inter) in Regular, Medium and SemiBold, with Inter Display for the lock clock and the battery
figure. It is built into the program, under the SIL Open Font License.

| Role | Size | Weight | For |
|---|---|---|---|
| Typed | 18.5 | Regular | The line at the top of a surface, questions in dialogs |
| Title | 14.5 | SemiBold | Page and card titles |
| Text | 13.5 | Regular | Rows and everything else |
| Label | 12.5 | Medium | The bar, the foot, chips, headings of groups, counts |
| Small | 12 | Regular | Values, details, help |
| Key | 11 | Medium | Keycaps |
| Clock | 124 | Medium, Display | Lock and login |
| Figure | 52 | Light, Display | Battery |

Sizes are in design units. At a text size of 14, one unit is one pixel, and everything scales with that one setting.

## Colour

Seven colours make a theme and the rest are mixed from them (`src/style.blood`), so a theme of your own stays in tune.

| Token | Dark | Light |
|---|---|---|
| `background` | `#0F0F10` | `#FCFCFD` |
| `surface` | `#1A1A1B` | `#FFFFFF` |
| `raised` | `#272728` | `#EDEDF0` |
| `line` | `#222223` | `#E9E9EB` |
| `text` | `#E8E8EA` | `#1D1D20` |
| `muted` | `#8E8E93` | `#6E6E74` |
| `accent` | `#4C94FF` | `#1A73E8` |

- The chosen row is the background leaned 12% towards the text in dark, 9% in light. A row under the pointer is a third as strong,
  so the two are never taken for each other.
- A window without the keyboard steps back: its ground is a shade darker in dark, a shade greyer in light.
- Accents: blue, violet, pink, orange, green and graphite. Each has a deeper partner for light mode. Any other colour can be
  set in `vampire.toml`.
- What stands in the middle of the screen dims the rest: 34% in dark, 22% in light. Panels that hang from the bar don't dim.
- Red, amber and green ink are only for words that report trouble, a warning or success.

Settings written for the six colour themes Vampire once had still load. A shipped palette becomes today's dark or light, and
colours of your own are kept.

## Shape and space

| Thing | Radius | | Measure | Units |
|---|---|---|---|---|
| Launcher, panel, preview | 22 | | Bar | 36 |
| Card, lock field | 18 | | Header with the typed line | 56 |
| Window | 16 | | Foot | 44 |
| Row | 12 | | Row | 36, 40 in the launcher |
| Control | 8 | | Edge to row | 12 |
| Keycap | 5 | | Edge to words | 19 |

Bigger things are rounder, and a corner inside another is tighter than the one around it. Words, icons and values share one
left and one right edge in a surface.

Every surface has a hairline edge that is brightest at the top. The window in use has a stronger one and a deeper shadow.
That, and nothing in the accent, is how you see where the keyboard is.

## Motion

| Change | Time |
|---|---|
| Hover, press, choosing a row, typing | none |
| Panel in | 120 ms |
| Panel out | 90 ms |
| Tiles moving, opening and closing up | 180 ms, fast first |

Motion starts from whatever is on screen, so a second key press never waits for the first. The first frame after a key already
shows the answer. **Reduce motion** turns all of it off.

## The parts

**Bar.** Words and icons on the wallpaper, with no ground of its own. The mark, the workspaces, the window's name. Then
notifications, Bluetooth, network, brightness, sound, battery, date and time. What the computer doesn't have isn't there. Press the
name to fill the screen with the window, or the cross that appears beside it to close it.

**Tiles.** Windows tile with a gap of 8. The program gets the whole tile, cut to its corners.

**Launcher.** 750 wide, a little above the middle. The typed line, then rows with their shortcuts at the end.

**Panels.** 360 wide, under the bar's right end: sound, brightness and battery in one, network, Bluetooth, notifications.

**Quick panel.** The battery's figure with what the computer itself reports: time left, charging, capacity against new. When
the battery is full there is no time to give, so none is shown. Then a slider for brightness, one for volume, and the outputs.

**Notifications.** The app's icon, a title, one line, up to two acts. Opening the list puts the cards away.

**Dialogs.** The title is the question. The act is named for what it does. When it can't be undone, as in Files, Return
is on the safe one.

**Lock and login.** The time, the date, one field. Nothing else is on the screen.

**Files.** Type to filter. Places are chips, and the one you are in opens to show the folders down to here. Beside the list
is what you have chosen; Space fills the window with it.

**Settings.** Type to find a setting. Lists open in place of the page and filter as you type. Every change is saved at once and
can be undone.

## Words

Sentence case. Plain words: "This computer has no control for it", not "Backlight interface unavailable". An act is a verb. A
message says what happened and what to do next. Keys are shown as they are printed on the keyboard.

## What macOS 27 changed, and what Vampire took from it

Checked on 31 December 2026, when macOS 27.3.1 was current.

- **Windows of one shape.** macOS 27 gave every window the same, smaller corner. Vampire uses 16 for every tile.
- **Calmer glass.** Apple made its glass more opaque, so that what lies on it reads better. Vampire's surfaces are solid. Nothing is
  blurred live, which a small laptop would pay for on every frame.
- **A clearer active window.** Vampire marks it with light and shade.
- **Fewer icons in menus.** Vampire's menus have words and keys.
- **Even toolbars and sidebars that reach the edge.** Vampire's header, columns and foot run edge to edge.

Left out on purpose: the Dock, window buttons, floating windows, glass, and tinted icons.

Sources: Apple's own page for macOS 27; Apple's Human Interface Guidelines, with their change
logs of 28 October 2026 (Designing for macOS), 9 September 2026 (Layout), 8 June 2026 (Menus, Sidebars), 16 December 2025
(Toolbars, Buttons) and 9 September 2025 (Materials, Motion); WWDC26 sessions 250, 289 and 292; MacRumors, "All the Liquid
Glass Changes", 9 June 2026; Six Colors' review, September 2026. Switchblade's measures come from its MIT-licensed source.

## Before you change it

Take the size, colour and corner from `src/style.blood`. If a thing needs a new one, change it there for everything. Compare
the running screen with the one before at the same size, in dark and in light, at text sizes 14 and 19. How to keep it fast is in
[AGENTS.md](../AGENTS.md).
