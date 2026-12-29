# Power exercise · Should Sleep be available?

**Outcome** · A terminal preview of one menu item and tests for its behavior. Everything runs on invented data. Leave the machine awake.

## Build it yourself

1. In [power.blood](../src/power.blood), start with a function that returns the label for an available Sleep action. Keep printing out of this function.
2. In [power_tests.blood](../src/power_tests.blood), write one test for the label. Run `blood test`. Change the expected label once, read the failure, then fix it.
3. Extend your model to cover the cases below. Pick a Blood type that can express each case clearly. Add a test per row.
4. In [main.blood](../src/main.blood), add a way to preview each simulated case without starting a desktop session. See `blood guide effects` for how a function declares access to output and handles errors.

| Simulated situation | What the user sees | Selectable? |
| --- | --- | --- |
| Suspend supported and allowed | Sleep | Yes |
| Hardware lacks support | Sleep (unsupported) | No |
| Permission denied | Sleep (permission denied) | No |
| No reply from the service | Sleep (status unknown) | No |

These are practice scenarios. Real service responses come later. Even the selectable case only prints text.

## Check your work

```sh
blood check
blood test
```

Keep the layout tests passing as you add power behavior.

**Before moving on** · Could a panel and a launcher use your decision without either one parsing a printed string? What would you change if a fifth case required authentication?

## From preview to suspend

Model lock confirmation, suspend and wake as simulated events. If locking fails, skip suspend. If suspend fails, remain locked and make the error available after unlock. Repeated clicks should produce one request.

When the simulation works, read `CanSuspend` from [systemd-logind](https://www.freedesktop.org/software/systemd/man/latest/org.freedesktop.login1.html). Distinguish a request for authentication from denial. Respect sleep inhibitors. Test that the desktop remains locked across resume before relying on it for everyday use.

[Return to the roadmap](roadmap.md)
