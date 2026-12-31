# First session · Place two windows

**Outcome** · Given a screen size and a window count, print the rectangles Vampire would draw. No graphics setup is needed.

## Get oriented

The exercise is implemented. Install the [pinned Blood version and build dependencies](../README.md#try-it-in-a-window). Predict the rectangles for each case below before you run the example.

```sh
make prepare
blood run -- --layout
blood guide
blood guide language
blood guide testing
```

[package.blood](../package.blood) sets the entry point to `vampire.main`. Use the `vampire` namespace in all three files for now.

## Define the behavior

Use whole pixels. The origin is the top left. A rectangle is written as `(x, y, width, height)`. Ignore borders, gaps and the future panel. Assume a screen at least two pixels wide and one pixel high. Handle only zero, one or two windows.

| Screen | Windows | Expected rectangles, left to right |
| --- | --- | --- |
| 800 × 600 | 0 | None |
| 800 × 600 | 1 | `(0, 0, 800, 600)` |
| 800 × 600 | 2 | `(0, 0, 400, 600)` and `(400, 0, 400, 600)` |
| 801 × 600 | 2 | `(0, 0, 400, 600)` and `(400, 0, 401, 600)` |

## Trace a window

1. In [layout.blood](../src/layout.blood), follow the one-window case in `tile`. Why does an empty workspace make zero calls to this function?
2. In [layout_tests.blood](../src/layout_tests.blood), find the odd-width test. Try changing the expected width once. Run `blood test`, read the failure and restore it.
3. Run `blood run -- --preview` and press **N**. Trace the third tile from [main.blood](../src/main.blood) through [desktop.blood](../src/desktop.blood) to [shell.blood](../src/shell.blood). The preview reports the content size after borders and the title bar.
4. Try adding a test for four windows on an 801 × 601 screen. Which window gets the extra row?

**Explain it back** · When the width is odd, how do you know every pixel belongs to exactly one window? What keeps the same window focused after a resize?

[Continue to the roadmap](roadmap.md)
