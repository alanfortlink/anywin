# AnyWin

Opens the apps and windows of your other computers as normal windows here, with sound, mouse, keyboard and clipboard.
Linux computers and Macs can share their apps; Linux, macOS and Android can use them. Every client works with every
server, and with several at once.

- **Linux server** (`server/`): a compositor with no screen, built on wlroots. It draws each window on its own, at the
  size of its window here, and encodes it on the GPU (NVENC, HEVC with full colour). Menus are sent as exact pictures.
- **Mac app** (`mac/`): client and server in one. Each remote window is a real window, so AeroSpace tiles it. As a server
  it shares the Mac's own windows.
- **Linux client** (`linux/`): the same in GTK 4. Hyprland tiles its windows; their class is `anywin-APP`.
- **Android client** (`android/`): the same list. It shows one window at a time, full screen.
- `shared/`: the network side of both servers.
- `site/`: a web page about AnyWin. Static files: serve the folder as it is.

Apps belong to the server. If a client quits, crashes or loses the network, they keep running, and it attaches to them
again when it is back.

## The launcher

Open AnyWin (from Spotlight, Raycast or the Linux app launcher) and type. It lists open windows and installed apps, asked
from each computer every time. All, or one computer's name, filters the list: Tab goes to the next, Cmd+1, 2… (Ctrl on
Linux) to a certain one. Enter opens; if the app has several windows, it asks which. Cmd+Enter opens all of them and Cmd+N
a new one (Ctrl on Linux).

## Install

Every device needs [Tailscale](https://tailscale.com/download), signed in to the same account. On each Mac or Linux
computer:

    curl -fsSL https://raw.githubusercontent.com/alanfortlink/anywin/main/install.sh | sh

- **Mac** (14.2 or newer): puts AnyWin.app in `~/Applications`. The same app opens other computers' windows and shares
  this one's.
- **Linux**: builds AnyWin for your system into `~/.local`, and asks before installing packages it needs. Arch, Fedora,
  Debian and Ubuntu can open other computers' apps. Sharing their own needs wlroots 0.20 (Arch and Fedora have it) and an
  NVIDIA card with NVIDIA's driver; where that is there, it starts by itself from then on. On Fedora, FFmpeg has to be
  the full one from [RPM Fusion](https://rpmfusion.org/Howto/Multimedia).
- **Android** (10 or newer): [AnyWin.apk](https://github.com/alanfortlink/anywin/releases/latest/download/AnyWin.apk).

Run it again to update; on Linux, apps that are open stay open until you restart the service. Options go after
`sh -s --`: `--client` doesn't share this computer's apps, `--uninstall` removes AnyWin.

**Connect a computer.** Open AnyWin on the one you sit at, choose Add a Computer and paste the other one's code. Linux
shows it when you run `anywin-pair`; on a Mac it is under Connect a Phone, Copy Code. If you use SSH between them, the name
from `~/.ssh/config` works instead of a code.

**Connect a phone.** Choose Connect a Phone in AnyWin on a computer and scan the code in the app, once. It has all the
computers that one knows, and itself. On Linux without a screen, `anywin-pair` shows the code in the terminal.

**Share a Mac's windows** (beta). Choose Share This Mac's Windows there and allow Screen Recording, Accessibility and audio
recording. AnyWin has to be running, and the Mac awake and unlocked. Accessibility is also what lets Ctrl+arrows and the
locked keyboard get past macOS.

## Keys on the Mac

- Control is Ctrl and Command is Alt. Option stays on the Mac, for AeroSpace.
- In browser windows, web apps included, Command is Ctrl and Option is Alt. Shortcuts AeroSpace uses still go to it, and
  Cmd+Q still quits (below). Cmd+W closes the tab, and with the last one the window; in web apps, which have no tabs, it
  closes the window only here. The red button always closes only here.
- Ctrl+Cmd+Shift+Z locks the keyboard to the server: the Mac's own shortcuts go there too, and Option is Super.
- Ctrl+Cmd+Shift+S shows delay and other statistics.
- Cmd+Q quits the app on the server: all its windows close, and if it stays on without one it is ended after 5 seconds.
  An app that asks about unsaved work gets its answer first. Whatever was left running in a terminal's background stays.
- Cmd+W and the red button only close the window here; opening the app again brings the same window back.
- With another Mac as the server, keys are the same as here.
- A paste typed by another program, such as dictation or Raycast, arrives as Shift+Insert.

## Keys on Linux

- To a Linux server keys go as they are. To a Mac, Ctrl is Control, Alt is Cmd, and Super is Option.
- Super stays with the local desktop. Ctrl+Alt+Shift+Z locks the keyboard to the server, Super included.

## On the phone

- Tap to click, hold for a right click, drag to scroll. Tap, then press and drag to select or move things.
- Pinch to make everything bigger or smaller. Each app remembers its size.
- Ctrl, Alt, Shift and Super (Cmd and Option for a Mac) in the key bar apply to the next key. A real keyboard and mouse work too.
- Entire Screen is different: two fingers zoom into the desktop and move around it. One finger works as in other apps.
  Turned on its side, the phone gives it the whole screen; the small button in the corner shows the keys.
- Back goes to the list and the app keeps running. ✕ at the end of the key bar asks: Stop Streaming closes it on the phone
  only, Quit App ends it on its computer. With several windows it can also close just this one. Open windows in the list
  have ✕ too. Hold an app to open a new window.

## The whole desktop

"Entire Screen" in the list shows the server's Hyprland desktop in one window (`server/screen.c`). It is an app like the
others, so Cmd+W, Cmd+Q and coming back work the same; quitting it leaves the desktop as it is.

- It shows the screen that has the focus, and follows when the focus moves to another one.
- Super shortcuts need the keyboard locked to the server: Ctrl+Cmd+Shift+Z, then Option is Super.
- The clipboard is shared with the desktop. Its sound comes along too.
- While it is open, the desktop's own cursor is invisible (theme `anywin-none`); it comes back when the window is quit.
- It is only in the list while Hyprland is running.

## Good to know

- A window is on one device at a time. Opening it on another moves it there; the launcher says which are elsewhere.
- Restarting the `anywin` user service on the server closes the apps in it. Deploying does not restart it.
- A Mac or Linux client that uses SSH can start the server's service; a phone can't, so the installer has it start by itself.
- The list is what the system has installed: desktop entries on Linux, the Applications folders on a Mac.
- It listens only on the Tailscale address, and only to a viewer that has its key: computers get it over
  SSH or from the code, a phone from the QR code. To lock every phone out, delete `~/.local/state/anywin/key` there and restart the service.
- Up to six devices at a time. Sound goes to the one used last.
- Sound: apps play into their own silent output on the server, called AnyWin, and the client plays it. While sound
  plays, the picture is held back to match it, except just after a key, click or scroll. No microphone yet.
- Not there yet: images and files on the clipboard, iPad.

## Building it

    ./build-mac.sh --install [HOST]  # build, sign and install the Mac app; needs Xcode
    ./deploy-server.sh HOST          # build and install this copy's server on a Linux computer, over SSH
    ./install-linux.sh [HOST…]       # build and install this copy's client on the Linux computer it runs on
    ./release.sh                     # what install.sh downloads, for all three; needs a JDK (17 or 21) and the Android SDK

`HOST` is a name in `~/.ssh/config`. The version is in `VERSION`; the Android app's `versionCode` goes up with it.

## License

[MIT](LICENSE)
