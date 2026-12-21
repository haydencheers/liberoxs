# 0013: Linux windows as Mac windows

Date: 2026-12-19. Status: accepted. The owner: "I don't want the gui to be
half assed x11 forwarding - do the metal wayland proxy thing". It covers the
plan's B.3a and B.3b.

## Decision

`linoxs gui NAME PROGRAM` runs a graphical program of an environment, and each
of its windows, menus and dialogs is a window of the Mac. Nothing is installed
on the Mac; the environment needs the program itself and nothing else.

    program -- Wayland --> relay (guest/init/windows.c, in the machine)
                             | the session channel (decision 0008)
                             v
    the machine's memory --> linoxs-window (window/, on the Mac) --> Metal

- **linoxs-window is the Wayland compositor**, our own, with AppKit and Metal
  only. A toplevel is an NSWindow, a popup a borderless one. It is a separate
  program that links nothing of the kernel or the host.
- **The relay knows no Wayland.** It passes bytes on, and gives numbers to the
  file descriptors in them, which cannot cross. Shared memory, pipes, the
  keyboard layout.
- **Pictures do not cross the channel.** The machine's memory is one shared
  memory object on the Mac. A small driver, /dev/linoxs-share (os-linoxs/
  share.c), pins the pages of a program's shared memory and says where they are
  in it. linoxs-window maps those pages and copies what a program says has
  changed into a Metal texture. One copy, as every compositor makes for
  wl_shm; the program gets its buffer back at once.
- The memory's descriptor goes from linoxs-vm to the environment's keeper, and
  from it to `linoxs gui`, over Unix sockets that only the owner can open.

## What feels like the Mac

- Title bars: the Mac's, when the program agrees (GTK 3, Qt). Programs that
  draw their own (GNOME's) keep it, in a window with the Mac's shape, shadow
  and edges.
- Cmd is Control, so Cmd-C, Cmd-V, Cmd-W do what they should. The keyboard
  layout is the Mac's current one, with Option's characters and dead keys.
- One clipboard, for text and pictures. Drags between Linux windows. Retina.

## Measured

M4 Pro, macOS 26.7.3, the environment running, windows not shown (test mode,
a timer of 60 a second in place of the screen), one run of 3 s each:

| | windows drawn/s | copied | each copy | of a core |
|---|---|---|---|---|
| Thunar, 1200 x 800 at 2x, scrolling | 60 | 290 MB/s | 0.33 ms | 2.0% |
| foot, 1200 x 800 at 2x, printing | 60 | 912 MB/s | 0.69 ms | 4.1% |

60 is the timer's limit, not linoxs's. From the command to the first window:
Thunar 133 ms, PCManFM-Qt 169 ms, Nautilus 129 ms (one run each). As root,
Nautilus takes 7 s: it stops for that long to warn about it.

## A Mac app for each program

macOS takes a program's name in the Dock from an app bundle, and keeps only
apps there. So linoxs makes one for each program (`window/app.m`):

- The relay finds the `.desktop` file whose `Exec` is what was asked for and
  sends its name, command, actions and icon before anything else (`W_APP`,
  `W_ICON`). linoxs-window then writes `envs/NAME/apps/Name.app` if it is not
  there or differs, and becomes it (`execv`, same descriptors). A program
  without such a file has no app, and a window symbol as its icon.
- The app has a clone of linoxs-window, the icon as `.icns`, and in its
  `Info.plist` the command: `linoxs gui`'s options as they were given, and the
  file's `Exec`. So a value given with `-e` is in that file, in the owner's
  directory. The app is signed ad hoc with macOS's own `codesign`.
- Started from the Dock, it is the app that starts `linoxs gui`, with the
  channel's descriptors in `LINOXS_GUI_FDS`; the memory's comes back over a
  socket. The environment's name is read from the app's path, so `linoxs
  rename` does no harm. An app made by another build of linoxs-window takes
  the present one first. If the program fails before it has a window, an alert
  shows what linoxs said.
- The Dock's menu: macOS lists the windows; over them are "New Window" (`Exec`
  again) and the file's actions (`W_RUN`). They run in the same session, with
  the same D-Bus, so a running program opens the window itself. For that the
  relay starts `dbus-daemon` in place of `dbus-run-session`, which tells the
  address only to the one program.

Two `linoxs gui` of one program are two processes, and two icons in the Dock
(plan S.4: one session for all).

### In Spotlight and the Apps view (20 Dec 2026)

`linoxs apps NAME` makes the app for every program of an environment that has
windows, run before or not, in `~/Applications/Linux/NAME`, where Spotlight
looks (`cli/apps.c`). The hidden ones in `envs/NAME/apps` are then not used any
more, but stay, as one may be in the Dock.

- **Which programs:** the relay goes through the `.desktop` files, a user's own
  before the system's. Left out are those that are hidden, for a terminal, for
  one desktop only (`OnlyShowIn`), or whose program is not there. Programs that
  know only X11 cannot be told apart: they get an app, which needs Xwayland in
  the environment (below).
- **Options** given to `linoxs apps` (`-u`, `-e`) are kept for all its apps. A
  later `linoxs gui` with others does not change them.
- **Which environment:** each app has a random key, and so has the
  environment's file `mac-apps`. So `linoxs rename` does no harm; it renames the
  folder too. `linoxs rm` and `linoxs apps --rm` delete only apps with the key,
  and the folder if nothing else is in it. An app that is left over says that
  its environment has gone.
- **Two environments with the same program:** Spotlight shows no folder, so the
  second one's is "Files (NAME)".
- **Packages:** at the end of each session the machine's init says what state
  the system's folders of `.desktop` files are in. If that has changed, `linoxs
  shell`, `run`, `exec` and `gui` bring the apps up to date when they end. A
  program that a user installs for themself only needs `linoxs apps NAME` again.
- 12 programs take 0.5 s the first time (one run, the environment stopped).
  Spotlight had them about a second later.

## The menu bar

Linux programs share their menus over D-Bus, in two ways, and hide their own
menu bar if somebody shows it:

- **Qt** (`com.canonical.dbusmenu`) looks when it starts whether the name
  `com.canonical.AppMenu.Registrar` has an owner.
- **GTK** (`org.gtk.Menus`, `org.gtk.Actions`) is told by the Wayland
  extension `gtk_shell1`, which also names the window's menus. Few programs use
  it: Mousepad does. For others, such as Thunar and Geany, Debian's
  `appmenu-gtk3-module` reads the menus out of the window; the relay sets
  `GTK_MODULES` if it is installed.

The relay joins the session's D-Bus and takes the registrar's name before the
program starts, then only passes bytes (`W_BUS`). `window/bus.m` speaks D-Bus
and `window/menus.m` builds the menus, so that nothing more is needed in the
environment. GNOME's programs (Nautilus) share no menu bar, as they have none.

- Qt on Wayland and the GTK module do not say which window a menu bar is for.
  Menu bars of a process go to its windows in the order in which both were
  made, without dialogs. A program with a window without menus before one with
  menus would get them wrong; none seen so far.
- Shortcuts in these menus are only shown. The keys go to the program, which
  knows what they mean where the keyboard is.
- Without menus of the program's own there is Edit, whose items are keys
  (Control-Z, -X, -C, -V, -A). In a terminal (`Categories` has
  `TerminalEmulator`) Cmd-C and Cmd-V are Control-Shift-C and -V, so that Copy
  does not interrupt; Control-C does, as ever.
- A program that puts itself in the background before it has a window (Kate)
  is waited for, up to 100 turns of the relay's loop, as long as a process of
  its is there.

## Links and notifications

Plan S.5. `window/notify.m`, `start_links` in `guest/init/windows.c`.

- **Links.** A web or mail address that a program in a window opens, with
  `xdg-open`, GLib, Qt or `$BROWSER`, opens in the Mac's browser or mail program.
  For this the programs find a handler of ours before others; if the user has
  chosen a browser in Linux (`xdg-settings`), that one wins. The Mac takes only
  `http`, `https` and `mailto`, and no more than 5 in 10 seconds: a program in
  Linux shall not be able to start others on the Mac or to flood it.
- **Notifications.** The window program is `org.freedesktop.Notifications` on the
  D-Bus of the session and shows them as macOS's, with the program's own icon, as
  it is a Mac app. Buttons and clicks go back to the program. macOS asks the user
  once for each app whether it may, at its first notification. Pictures in a
  notification, urgency and how long it stays are not passed on.
- Where windows share a D-Bus (`--init systemd`, decision 0016), the first window
  program shows the notifications of all; the line below the title names the
  program if it is another. They share one pipe for links too, in the login's own
  directory: what D-Bus has started, such as a portal, outlives the window for
  which it was.

Programs without a window (`linoxs shell`, `linoxs run ENVIRONMENT`) reach the Mac's
browser too, through `$BROWSER`, which is what `xdg-open`, Python's `webbrowser`, npm
and `gh` use there. It is a small program that writes to a pipe of our process 1
(`/dev/linoxs`), which hands the link to the latest `linoxs` in a terminal; that
opens it, under the same two limits. With no such terminal open, the link is
dropped. A `$BROWSER` of the user's own stays. Not for containers, whose environment
is docker's, and no notifications: those need a window program.

A page that sends the browser back to a port of the program (as sign-ins do) finds
it only if that port is published (`-p`).

## Programs that know only X11

(Plan G.8, 20 Dec 2026.) The environment needs its distribution's `xwayland`;
the rest comes by itself.

- The relay makes the two sockets of a display and sets `DISPLAY`. Only when a
  program connects does it ask the Mac for `x11.tar` (`W_X11`, 10 MB), and
  starts the `xwayland-satellite` in it. That starts Xwayland, is its window
  manager, and shows each X11 window as a Wayland window of ours. So titles,
  pop-up menus, dialogs and the clipboard work as for other programs, and a
  program for Wayland costs nothing more.
- **Why this one:** tried in Fedora first, it needed nothing new of
  `window/server.m`. But Debian 13, Ubuntu 26.04 and Debian's unstable version
  do not have it (Fedora 43 and Alpine do). So `tools/guest/x11.sh` builds it
  from Fedora's source package, with the loader and libraries that it needs to
  run anywhere, and with a patch for two bugs: one ended all X11
  programs, the other left Java dialogs without keyboard (docs/upstream-bugs.md,
  20 and 21). It is under MPL-2.0 and a separate program; the
  `PACKAGES` file in the archive lists all parts with their licences.
- **Sizes:** the satellite shows X11 windows in real pixels, so they are sharp,
  and says what the scale is (`Xft.dpi`). GTK 2 follows for text. Java is told
  with `J2D_UISCALE`, from the last screen that linoxs-window saw (the store's
  file `scale`). xterm gets a font that can be scaled, in a file of X resources
  that the user's own `.Xresources` come after.
- Java also needs `_JAVA_AWT_WM_NONREPARENTING=1`, or it does not hear of a new
  size.
- Surfaces are now told their screen before their first picture. Before, some
  windows opened at twice their size and then shrank.
- Without Xwayland a program that ends with an error and without a window gets
  a line that names the package.
- `LINOXS_X11_LOG=1` (with `-e`) shows what the satellite and Xwayland say.

From the command to xterm's window, Xwayland's start included: 144 ms (140 to
161); a small Swing program: 245 ms (234 to 536). Median of seven runs on the M4
Pro with macOS 26.7.3, environment running, files read before.

## Not chosen

- **X11 over the network, XQuartz, VNC**: a first version with VNC was written
  and deleted the same day. One window for all, no sharp text without tricks,
  more to install, pictures through a pipe.
- **Textures directly on the program's memory** (no copy at all): then the
  program has to wait for the GPU before it draws again, and toolkits make a
  copy instead. The copy costs 2 to 4% of a core.

## Limits

- Programs draw with the CPU; no OpenGL or Vulkan on the GPU (plan B.3c).
- X11 programs draw with the CPU: Xwayland wants a `/dev/dri` for the GPU. Those
  that know nothing of scaling (xclock, xeyes) are sharp but half as large on a
  Retina screen.
- No input methods (Chinese, Japanese), no touch, no sound, no drags between
  Linux windows and the Mac's. A window
  cannot be wider or higher than 16384 pixels (Metal's limit).
- linoxs-window can read all of its machine's memory. It is ours and runs as
  the owner, as the machine itself does.
- Seen on the real screen: opening, coming to the front, menus, sizes, 60
  frames a second (180 in 3 s, foot at 1200 x 800 at 2x, a 60 Hz display). Not
  tried there yet: the Mac's own mouse and keyboard, moving and resizing by
  hand, full screen, the pointer's shapes. The tests call the functions that
  those events call.
