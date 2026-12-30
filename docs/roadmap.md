# From rectangles to a desktop

Each milestone ends with a demonstration. Keep one Blood package until you have a reason to split it. Start with one display and native Wayland apps.

## 1. Window management

- [x] **Layout** · Learn structs, functions and tests. [Place two windows](first-session.md) and account for every pixel on an odd-width screen.
- [x] **Focus and workspaces** · Learn collections, ownership and pattern matching. Open, focus, move and close windows in the preview. Show that closing a window never leaves focus pointing at it.

## 2. A compositor inside a window

- [x] **Draw a frame** · Learn buffers and resource lifetimes. Open one host window in your current desktop and paint your layout into a pixel buffer. Resize it and verify that both tiles redraw.
- [x] **Accept a client** · Learn sockets and event loops. Give Vampire its own Wayland socket. Connect a test client to it and list the interfaces Vampire advertises. The host sees one window. The test client sees Vampire as its display server.
- [x] **Show real content** · Learn protocol state and buffer ownership. Support shared-memory surfaces and the [xdg-shell](https://wayland.app/protocols/xdg-shell) toplevel lifecycle. Display two simple clients, resize them and close one without losing the other.
- [x] **Route input** · Learn event dispatch. Click between clients and type into each. Implement a Wayland seat, keymap, pointer coordinates and focus transitions. Verify only the focused client receives keystrokes and a workspace switch hides the previous workspace.

- [x] **Run real apps** · Learn protocol roles and process launching. Add popups, window geometry, subsurfaces, input methods, the clipboard and server-side title bars. Launch installed apps by name. Dolphin, Ark, System Settings, Ghostty and Foot open and take input.
- [x] **Accept GPU buffers** · Learn buffer sharing between processes. Import `linux-dmabuf` buffers so browsers, video and games can use the GPU.

## 3. A standalone Arch session

- [x] **Own the display** · Learn Linux device access and cleanup. Drive the screen through DRM/KMS and read input through libinput, with devices from logind. Switch virtual terminals and come back.
- [x] **Settings file** · One [vampire.toml](../packaging/vampire.toml) with live reload, clear errors and one command language for keys, launchers and scripts.
- [x] **Network and Bluetooth** · Learn asynchronous D-Bus. Join, leave and forget networks. Pair, connect and remove devices.
- [x] **Log in, lock and sleep** · Learn state transitions and failure handling. A helper process checks passwords, so a broken PAM module cannot take the desktop down. The lock is on screen before the computer sleeps. The [power exercise](sleep.md) covers the rules.
- [x] **Finish the shell** · Volume, brightness, battery, notifications, media keys and screenshots. The idle lock waits for video playback.
- [x] **Files and Settings** · Learn immediate-mode drawing and background work. Both are separate processes, so a slow disk or a crash never touches the desktop. Files drags and drops, between its windows and with other apps.
- [x] **Use several displays** · Drive each one at its own rate, with its own workspace. Plug one in or out while a window, a drag or the lock screen is up.
- [x] **Scale apps** · Change the shared scale while apps are open. Check a one-pixel pattern, pointer positions and integer-only clients.
- [ ] **Support more hardware** · Several graphics cards.
- [ ] **Release** · Run the [first release walkthrough](../README.md#first-release) from a fresh account on real machines with Intel, AMD and NVIDIA graphics.
