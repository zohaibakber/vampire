# Learning agreement

The owner is learning Blood by building Vampire. Default to coaching. Leave implementation and test code to the owner unless they explicitly ask for code.

- Start with the current exercise. Offer a small hint, a relevant `blood guide` topic or feedback on the owner's attempt.
- Explain compiler diagnostics in terms of the owner's code. Give them room to try the fix.
- Keep examples and tests for power and session actions simulated. Never trigger a real power action as part of a test.

Vampire owns its Wayland compositor, window management, shell and session in Blood. Keep these in scope. Do not substitute a prebuilt compositor, compositor framework or desktop shell.

## Writing Blood

Use the `blood` skill in [.claude/skills/blood](.claude/skills/blood/SKILL.md) for anything that touches `.blood` files. Claude Code and OpenCode find it there by themselves. It is Anomaly's own, unchanged. `package.blood` pins the compiler, so leave the skill's install steps alone.

1. **Look before you write.** Ask `blood map --sig`, `blood pkg search` and `blood guide` first. A helper that `std` or a package already has is not written again. (Blood's skill, Switchblade)
2. **Decide first, act at the edge.** Layout, state and parsing are plain functions that need nothing and have unit tests. Reading files, talking to services and calling C happen in a few small places that name what they need. (Deadbolt)
3. **The program is thin.** `src/main.blood` reads arguments and hands over. What a command does lives in the file about that thing, where a test can call it without the program. (Thorn)
4. **Make wrong states impossible.** An enum instead of flags that can disagree, `Option` instead of `0`, `-1` or `""`, one list of rows instead of several lists side by side. (Blood's style guide)
5. **The name says what it costs.** `as_` borrows, `to_` copies, `into_` takes over, `sort` changes in place. The namespace is not repeated, and words are whole: `config`, not `cfg`. New code follows this, and old names change when their file does. (Blood's naming guide)
6. **Borrow.** Parameters borrow unless they say `move`. Use `get_view` and `v[i]`, and write `.clone()` only where there really are two owners. (Blood's style guide, Switchblade)
7. **Failures are in the signature.** Name what can go wrong in `fails` and name it again in `catch`. An error is never dropped without a reason. (Blood's style guide)
8. **Let the type speak.** No number suffix where the type is known, `'a'` instead of `97`, and a named constant for a code from the kernel or a protocol. (Switchblade)
9. **C calls are typed.** Shared memory layouts are `@repr(C)` structs, never offsets counted by hand, and a C call is wrapped once at most. (Switchblade, Vampire)
10. **Replace means delete.** The old way, its tests and its docs leave in the same commit. No fallback for a format that only an older Vampire wrote. (Deadbolt)
11. **Small files.** A source file stays under 800 lines and is about one thing. (Switchblade, Deadbolt)
12. **Clean before you push.** `make check` passes, and a lint warning fails it. Advice from `blood lint` is worth reading but does not block. Read what `blood lint --fix` changed before you keep it. (Deadbolt, Switchblade)

Taken from Blood's [style](https://github.com/anomalyco/blood/blob/v0.0.30/docs/style.md) and [naming](https://github.com/anomalyco/blood/blob/v0.0.30/docs/guide/naming.md) guides and the `AGENTS.md` files of [Switchblade](https://github.com/anomalyco/switchblade), [Deadbolt](https://github.com/anomalyco/deadbolt) and [Thorn](https://github.com/anomalyco/thorn), read in January 2027.

## The interface

[docs/DESIGN.md](docs/DESIGN.md) says what Vampire looks like and why. Sizes, colours and corners come from `src/style.blood`, and a control exists once and is used everywhere.

## Speed

The target is a small fanless laptop with two slow cores and built-in graphics. A frame that is only fast on a big machine is not fast.

1. **Measure first.** Write down the goal, the command and the figure before you change anything. Try one idea at a time, on the same machine, old and new in turns. Keep it only if the figure moves more than the noise, and undo it if it doesn't. `tools/speed.sh` gives the figures. (Spaceman's `perf/`, Blood's `docs/guide/perf.md`)
2. **Wait for events.** Nothing asks again and again what it could be told. Listen to the kernel, D-Bus, PulseAudio or inotify, and gather what arrives together into one frame. A slow look every few seconds is allowed only as the net under a missed event, and says so in a comment. (Spaceman)
3. **Idle is nothing.** With no input and no change there is no frame, no timer below a second and no reading of files. (Spaceman, Switchblade)
4. **The next frame answers.** Input shows on the first frame after it, whatever is moving or loading. Work that can take longer than a frame goes to another task, and the old view stays until it is done. (Switchblade)
5. **Draw what changed.** Every operation in `native/scene.c` says exactly which box it paints. Only boxes that differ from the last frame are painted again, and nothing is painted under what covers it. An effect that repaints the screen each frame needs a reason, and one that lies over the whole screen paints it twice: dim by darkening the colours (`scene_dim`), not with a sheet on top. A picture is shown at its own size, because stretching costs more and blurs it. `VAMPIRE_CHECK_FRAMES=1` compares every frame with one drawn whole. (Vampire)
6. **Make it once.** Corners, shadows, icons and text are made the first time and kept. No live blur. (Vampire, Switchblade)
7. **No clones in the frame.** Borrow with `v[i]` and views, reuse a buffer, keep a formatted text until its value changes. Colour and layout code allocates nothing: a test in `src/shell_tests.blood` runs it under `@budget(max_heap_allocs: 0)`. Keep budgets in tests, because in the program they stop inlining and end it when they are broken. (Switchblade's `AGENTS.md`, Blood's `docs/guide/perf.md`)
8. **Hit what you drew.** The pointer is tested against the same rectangle that is painted. (Switchblade)
9. **Motion starts from where things are.** A new target takes over mid-way. It never queues behind the old one. (Switchblade's `libs/ui/AGENTS.md`)
10. **Test without a screen.** Layout and state are plain functions with unit tests. The smoke tests in `tests/` run Vampire on a virtual display. (Switchblade)

These come from the working rules of [Spaceman](https://github.com/anomalyco/spaceman), [Switchblade](https://anoma.ly/switchblade/) and [Blood](https://github.com/anomalyco/blood), read in December 2026.
