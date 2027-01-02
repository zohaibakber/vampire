# Vampire design language

Vampire is a tiling desktop you drive from the keyboard. It looks like a dark room with one lamp: near-black surfaces, quiet
type, and light only on what you are using.

The manners come from macOS and the first look grew out of [Switchblade](https://anoma.ly/switchblade/), the launcher bundled
with Vampire. Neither is copied. Vampire has no Dock, no title bars and no window buttons, and it draws its own icons, mark
and wallpaper.

## Five rules

1. **Layers, not outlines.** Every surface has a place in depth, and its tone says which: canvas, far tile, tile, tray, float.
   An edge is lit from above, as an object's would be, and never drawn all round in one colour.
2. **Controls are made of something.** What you press or have chosen is a key that stands up. What slides or takes typing is a
   well cut in. Nothing is a tinted rectangle.
3. **One thing per screen that matters.** The battery's day, the small desktop in Settings, the clock on the lock screen. The
   rest steps back.
4. **The accent is a pointer.** It marks the caret, the keyboard's place among controls and what is unread. What is on or
   filled is ink: nearly white on dark, nearly black on light. Red belongs to the one lined fold in the wallpaper.
5. **Never a spinner.** The old view stays until the new one is ready. A long wait is said in words, with how far it is.

## Type

[Inter](https://github.com/rsms/inter) in Regular, Medium and SemiBold, with Inter Display SemiBold for page titles and large
figures. It is built into the program, under the SIL Open Font License.

| Role | Size | Weight | For |
|---|---|---|---|
| Clock | 138 | SemiBold, Display | Lock and login |
| Sum | 44 | SemiBold, Display | Calculator |
| Figure | 30 | SemiBold, Display | Battery |
| Page | 21 | SemiBold, Display | Titles of pages, panels and dialogs, the date on the lock screen |
| Typed | 17 | Regular | Calculator keys |
| Title | 13.5 | SemiBold | The open app, the time, headings in a tile |
| Text | 13.5 | Regular | Rows and everything else |
| Label | 13 | Medium | What stands beside text: values, the document, the date |
| Small | 12 | Regular | Help and details |
| Key | 10.5 | Medium | Keycaps |

Sizes are in design units. At a text size of 14, one unit is one pixel, and everything scales with that one setting. Figures
in large type sit closer together than words, and large type stands on an edge by its ink, not by its box.

## Colour

Seven colours make a theme and the rest are mixed from them (`src/style.blood`), so a theme of your own stays in tune.

| Token | Dark | Light |
|---|---|---|
| `background` | `#131314` | `#FAFAFB` |
| `surface` | `#1E1E20` | `#FCFCFD` |
| `raised` | `#343438` | `#FFFFFF` |
| `line` | `#2A2A2D` | `#E4E4E8` |
| `text` | `#F1F1F3` | `#17171A` |
| `muted` | `#98989F` | `#66666E` |
| `accent` | `#A9BEF5` | `#3F5FC4` |

From back to front: **canvas** under everything and under lists that choose what a window shows, **far** for a tile without the
keyboard, **background** for the tile with it, **tray** for rows that belong together, **surface** for what floats, **raised**
for a key. In dark each is lighter than the one behind it. In light the same order runs up to white.

- Accents: blue, violet, pink, orange, green and graphite. Each has a deeper partner for light mode. Any other colour can be
  set in `vampire.toml`.
- What stands in the middle of the screen dims the rest: 34% in dark, 22% in light. Panels that hang from the bar don't dim.
- Red, amber and green ink are only for words that report trouble, a warning or success.

Settings written for any look Vampire had before still load. A shipped palette becomes today's dark or light, and colours of
your own are kept.

## Shape and space

| Thing | Radius | | Measure | Units |
|---|---|---|---|---|
| Panel, dialog | 18 | | Bar | 34 |
| Notification | 16 | | Gap between tiles | 8 |
| Tile | 12 | | Panel header | 52 |
| Tray, well in a panel | 11 | | Row in a list | 36 |
| Key, field, bar button | 8 | | Row in a tray | 46 |
| Keycap | 5 | | Edge to row, edge to words | 8, 18 |

Bigger things are rounder, and a corner inside another is tighter than the one around it. Words, icons and values share one
left and one right edge in a surface. Every slider on a page begins and ends at the same place.

## Materials

`src/style.blood` has one function for each, and everything on screen is made of these.

| Material | What it is |
|---|---|
| `key` | A step lighter at the top, a lit top edge, a short shadow. Chosen, held or ready to press |
| `well` | Darker than its ground, shaded at the top, light on the lower edge. Slides, fields, lists of choices |
| `tray` | One tone up with a hairline. Rows that belong together |
| `floating`, `card` | Opaque, two shadows, a lit top edge. Panels, dialogs, notifications, levels |
| `primary` | Solid ink. The one act a dialog is about |

The tile in use has a brighter top edge and a deeper shadow, and the others sit a shade back. That, and nothing in the accent,
is how you see where the keyboard is.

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

**Wallpaper.** A black cape falling in pleats, lit from the upper left, with one fold turned to its red lining. In light it is
the same cloth in bone. It is worked out once for each screen size, on every core of the processor, so showing it is one copy.

**Bar.** On the wallpaper, with a shade behind it so words read. The mark opens Switchblade. Each desktop is a map of its
tiles, the one in use brightest. Then the focused app's icon and name, and what is open in it. The icon comes from the app's
desktop entry. If it can't be loaded, use a picture of the app's kind or its initials. Press the name to fill the screen with
the window, or the cross beside it to close it. On the right are notifications, Bluetooth, network, brightness, sound, battery,
date and time. The battery's figure stands close to the battery and away from the speaker, so nobody reads it as the volume.
What the computer doesn't have isn't there.

**Quick panel.** The battery: its figure, the time left and until when, and the day drawn as a line with the rest of it dashed.
Only the minute and the percentage are kept, for one day, in `~/.local/state/vampire/battery`. Then brightness and volume as
keys in wells, the outputs, a key for each radio and for alerts, and lock, sleep and shut down. On a small screen with large
text the later parts give way first.

**Lists in panels.** Network, Bluetooth, notifications and power share one row. The chosen row is a key. What can be on or off
has a switch.

**Notifications.** One card shows, the newest. Those before it peep out from behind it and come forward as it leaves. Opening
the list puts them away.

**Dialogs.** The title is the question. The act is named for what it does, and it is the only solid thing there.

**Lock and login.** The date, the time and one field, at the lower left, on one edge. The wallpaper has the rest.

**Settings.** The page's name is the title, and the bar says which page is open. Appearance, Windows and Top bar open on a small
desktop drawn from the settings as they stand, so a change shows at once. A mark under a slider shows where it usually stands.
Lists open in place of the page and filter as you type. Every change is saved at once and can be undone.

**System Monitor.** The processor's last minutes as a line, memory shared out among what holds the most, disk and network in
words, and the busiest apps. A browser's helpers count as the browser.

## Words

Sentence case. Plain words: "This computer has no control for it", not "Backlight interface unavailable". An act is a verb. A
message says what happened and what to do next. Keys are shown as they are printed on the keyboard.

## What macOS 27 changed, and what Vampire took from it

Checked on 31 December 2026, when macOS 27.3.1 was current.

- **Windows of one shape.** macOS 27 gave every window the same, smaller corner. Vampire uses 12 for every tile.
- **Calmer glass.** Apple made its glass more opaque, so that what lies on it reads better. Vampire's surfaces are solid. Nothing is
  blurred live, which a small laptop would pay for on every frame.
- **A clearer active window.** Vampire marks it with light and shade.
- **Fewer icons in menus.** Vampire's menus have words and keys.
- **Even toolbars and sidebars that reach the edge.** Vampire's list of pages runs edge to edge.

Left out on purpose: the Dock, window buttons, floating windows, glass, and tinted icons.

Sources: Apple's own page for macOS 27; Apple's Human Interface Guidelines, with their change
logs of 28 October 2026 (Designing for macOS), 9 September 2026 (Layout), 8 June 2026 (Menus, Sidebars), 16 December 2025
(Toolbars, Buttons) and 9 September 2025 (Materials, Motion); WWDC26 sessions 250, 289 and 292; MacRumors, "All the Liquid
Glass Changes", 9 June 2026; Six Colors' review, September 2026. Switchblade's measures come from its MIT-licensed source.

## Before you change it

Take the size, colour and corner from `src/style.blood`. If a thing needs a new one, change it there for everything. Compare
the running screen with the one before at the same size, in dark and in light, at text sizes 14 and 19. How to keep it fast is in
[AGENTS.md](../AGENTS.md).
