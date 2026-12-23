# Gimbal Mango

**A personal fork of [Mango](https://github.com/mangowm/mango), the Wayland
compositor by DreamMaoMao and its contributors.**

Gimbal Mango is Mango with a few changes I wanted for my own desktop. It
couldn't exist without Mango, which does all of the hard work: the
compositor itself, its layouts, animations, effects, input handling and
protocol support. This fork isn't a replacement for Mango and isn't
affiliated with the Mango project.

Looking for Mango itself? Go to **https://github.com/mangowm/mango**.

## Why a fork

Mango's defaults are good, and they're a tiling-first take on a desktop. I
wanted something that behaves more like a traditional desktop, with windows
you drag, snap and stack, while keeping all of Mango's tiling layouts. I
also wanted a few behaviours that are matters of taste rather than bugs.
Those changes make more sense as opinions than as upstream patches, so they
live here instead.

I deliberately make each change in a way that keeps merging Mango's updates
fairly straightforward. This fork isn't about adding a ton of new
features. It's an additional layout and a user experience I personally
prefer and think makes tiling window managers easier to use. Most of the
changes serve that traditional-desktop feel: the traditional layout itself, title bars, a window menu and grouping, and the
last three work in every layout. Other things may well change over time.
The specific differences are always kept up to date in
[What's different from Mango](#whats-different-from-mango).

> **Important:** this will likely work on other distributions, but I only
> use it on [Gimbal OS](https://github.com/Kcanady21/gimbal-nix), an
> opinionated NixOS-based desktop.

## What's different from Mango

- **Traditional layout** (`traditional`), an extra layout next to Mango's
  own:
  - Drag a window to a screen edge to snap it to a half, or to a corner for a
    quarter.
  - Drag the shared edge between snapped windows to resize both.
  - A drop with no room minimizes the window it pushed out, which comes back
    when its space frees.
  - Snapping a window moves the other windows on that screen into the space
    left; a maximized one shrinks into it.
  - A window squeezed into a smaller space (or a maximized one that shrank)
    grows back when that space frees again.
  - Switching a tag into `traditional` snaps the windows already there.
- **Title bars.** Mango's group bar becomes a full title bar: the window's
  name, minimize/maximize/close buttons, and tabs when windows are grouped.
  It can hide and slide back in. Turn it on for every window with
  `always_show_group_bar=1`.
- **Window menu.** Right-click a title bar (or an app's own title bar) for
  Close, Maximize, Minimize, Float and Tile.
- **Grouping by hovering.** Hold a dragged window over another for a moment
  to group them; right-drag a title bar to move a whole group.
- **Focus that stays put.** With focus following the mouse, a window you just
  opened or picked keeps focus until the pointer actually moves onto another
  window. Closing a menu or tooltip never pulls a window to the front.
- **Dialogs stay with their window.** A dialog or sign-in prompt opens on top
  and stays above the window it belongs to, also when you click that window
  or it shows a menu.
- **Drags that leave a window.** Hold a button and move out of a window: the
  app still knows exactly where the pointer is, so a text selection doesn't
  jump at the edge and starts scrolling at once.
- **Games keep their direct way to the screen.** A notification or the volume
  display over a fullscreen game no longer makes Mango draw every picture of
  the game itself until you click into it.
- **Gentler maximize.** Picking a window from a dock brings it to the front
  instead of un-maximizing the others. In tiling layouts a maximized window
  still steps aside if it would hide the one you picked.
- **Workspace overview** (`toggleworkspaceoverview`):
  - opens on every monitor at once and closes them all together;
  - shows every window of a tabbed group side by side, under its tab;
  - opens while you're moving a window, so you can drop it on any
    workspace.
- **Workspaces from the bar.** With Gimbal's bar widget: drop a window you're
  moving on a workspace number to send it there, and rest on a number to see
  a picture of that workspace (`mmsg watch drag`, `dragtarget`,
  `tagpreview`).
- **Room apps.** Apps started by Gimbal OS's rooms through the Wayland
  security context protocol can't type into other windows, capture the
  screen, list other windows or read the clipboard in the background unless
  allowed; ordinary copy and paste keep working (`mmsg watch rooms`).
  Flatpak apps stay unchanged.
- **Shake the pointer to find it**, and **separate outer gaps for each screen
  edge**.
- **Smaller fixes and behaviours:**
  - X11 apps moving and resizing their own windows;
  - dragging maximized windows;
  - popups drawn above neighbouring windows;
  - minimized windows shown in the overview;
  - nested test sessions that leave the real session alone;
  - started apps don't inherit the compositor's extra privileges.

Options this fork adds (everything else is Mango's, see below):

| Option | Default | What it does |
| --- | --- | --- |
| `traditional_snap_edge` | `24` | How close to an edge (px) a drag must get to snap. |
| `traditional_corner_size` | `80` | Size (px) of the corner areas that snap to a quarter. |
| `traditional_auto_fill` | `1` | `0` stops other windows moving into the free space when one snaps. The window rule `no_auto_fill:1` exempts one app. |
| `group_drop_hover_ms` | `1500` | How long to hold a dragged window over another to group them. |
| `cursor_shake` | `0` | `1` grows the pointer for a moment when you shake the mouse. |
| `cursor_shake_scale` | `3.0` | How much it grows. |
| `gap_outer_top`, `gap_outer_bottom`, `gap_outer_left`, `gap_outer_right` | `-1` | One outer gap per screen edge; `-1` uses Mango's `gap_outer_vertical` / `gap_outer_horizontal`. |
| `workspace_overview_all_monitors` | `1` | The workspace overview opens and closes on every monitor together; `0` opens it only on the monitor under the pointer. |
| `tag_preview` | `1` | Bars can show a picture of a workspace (`tagpreview,<tag>`); `0` turns it and the pictures off. |
| `tag_preview_scale` | `0.25` | Size of those pictures and of their card, as a share of the screen (0.1–0.5). |
| `group_bar_*` options and the `group_bar` window rule | | The title bar; see [docs/visuals/theming.md](docs/visuals/theming.md). |

Each change is a separate `local/*` branch on top of a Mango release, so you
can see exactly what differs: compare this branch with the Mango tag it's
based on.

## Based on

Mango **0.19.23**. The fork follows Mango's releases and re-applies these
changes on each one.

## From Mango: everything else

Everything below is Mango's work and behaves here as it does in Mango. The
list is from Mango's own README:

- **Lightweight & fast**, no functionality compromised.
- **Excellent XWayland support**: run X11 apps without friction, scaled
  without blurring.
- **Tags, not workspaces**: each tag keeps its own independent window layout.
- **Smooth animations**: window open/move/close, tag transitions, layer
  surfaces.
- **Flexible layouts**: scroller, vertical scroller, master-stack, monocle,
  dwindle and more.
- **Rich window states**: swallow, group, minimize, maximize, global,
  overlay, fake fullscreen.
- **Window effects**: blur, shadow, corner radius, opacity (via scenefx).
- **Input methods**: text-input v2/v3.
- **Scratchpads**: sway-style scratchpad, special workspace and named
  scratchpads.
- **Overviews**: a label-jump overview of all windows, and a draggable
  workspace overview.
- **Application switcher**, GNOME-style.
- **IPC** to send and receive messages from other programs (`mmsg`).
- **Hot-reloaded config**, no restart for keybinding changes.

It's still Mango underneath: the program is `mango`, its config is
`~/.config/mango`, and Mango's documentation applies:

- **[mangowm.github.io](https://mangowm.github.io/)**: configuration
  reference, keybindings, layouts, IPC and more (Mango's documentation).
- **[Mango's wiki](https://github.com/mangowm/mango/wiki/)**, maintained by
  Mango's community.

## Installing

- **Gimbal OS:** already included.
- **Other distributions:** build it from source the way you'd build Mango.
  See Mango's [installation guide](https://mangowm.github.io/docs/wm/installation)
  for the dependencies and the meson build, and use this repository instead
  of Mango's.
- **Nix:** this repository is a flake, as Mango's is. Use
  `github:Kcanady21/gimbal-mango/gimbal` as the input.

Packages called `mangowm` (the AUR, distribution repositories) install
Mango, not this fork.

## How this fork is made

Mango's README asks that pull requests to Mango not be AI-generated. The changes in this fork are built with AI coding assistance and reviewed, tested and used daily by me on both my desktop and laptop. That's one more reason
they live in a fork and aren't sent to Mango as pull requests.

## Problems and questions

If something goes wrong **because of one of the changes above**, please open
an issue here, not on Mango. If it also happens with plain Mango, it belongs
to Mango.

## Acknowledgements

- **[Mango](https://github.com/mangowm/mango)** by DreamMaoMao and its
  contributors, which this fork is.
- Through Mango (from Mango's README):
  - [wlroots](https://gitlab.freedesktop.org/wlroots/wlroots), the Wayland
    protocol implementation;
  - [dwl](https://codeberg.org/dwl/dwl), the foundation Mango builds on;
  - [scenefx](https://github.com/wlrfx/scenefx), the window effects library;
  - [owl](https://github.com/dqrk0jeste/owl), animation groundwork;
  - [sway](https://github.com/swaywm/sway), the protocol reference.

If this fork is useful to you, consider supporting Mango's development: see
[Sponsor on Mango's page](https://github.com/mangowm/mango#sponsor).

## License

GPL-3.0-or-later, like Mango (see `LICENSE`, plus `LICENSE.dwl`,
`LICENSE.tinywl`, `LICENSE.dwm` and `LICENSE.sway`). Mango is copyright
DreamMaoMao and its contributors. The changes here are under the same
license.
