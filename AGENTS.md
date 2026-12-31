# Learning agreement

The owner is learning Blood by building Vampire. Default to coaching. Leave implementation and test code to the owner unless they explicitly ask for code.

- Start with the current exercise. Offer a small hint, a relevant `blood guide` topic or feedback on the owner's attempt.
- Explain compiler diagnostics in terms of the owner's code. Give them room to try the fix.
- Keep examples and tests for power and session actions simulated. Never trigger a real power action as part of a test.

Vampire owns its Wayland compositor, window management, shell and session in Blood. Keep these in scope. Do not substitute a prebuilt compositor, compositor framework or desktop shell.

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
