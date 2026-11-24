---
title: Theming
description: Customize the visual appearance of borders, colors, and the cursor.
---

## Dimensions

Control the sizing of window borders and gaps.

| Setting | Default | Description |
| :--- | :--- | :--- |
| `border_px` | `4` | Border width in pixels. |
| `gap_inner_horizontal` | `5` | Horizontal inner gap (between windows). |
| `gap_inner_vertical` | `5` | Vertical inner gap. |
| `gap_outer_horizontal` | `10` | Horizontal outer gap (between windows and screen edges). |
| `gap_outer_vertical` | `10` | Vertical outer gap. |

## Colors

Colors are defined in `0xRRGGBBAA` hex format.

```ini
# Background color of the root window
root_color=0x323232ff

# Inactive window border
border_color=0x444444ff

drop_color=0x8FBA7C55

# Split window border color in manual dwindle layout
split_color=0xEB441EFF

# Active window border
focus_color=0xc66b25ff

# Urgent window border (alerts)
urgent_color=0xad401fff
```

### State-Specific Colors

You can also color-code windows based on their state:

| State | Config Key | Default Color |
| :--- | :--- | :--- |
| Maximized | `maximized_screen_color` | `0x89aa61ff` |
| Scratchpad | `scratchpad_color` | `0x516c93ff` |
| Global | `global_color` | `0xb153a7ff` |
| Overlay | `overlay_color` | `0x14a57cff` |

> **Tip:** For scratchpad window sizing, see [Scratchpad](/wm/window-management/scratchpad) configuration.

### Overview Jump Mode
| Setting | Default | Description |
| :--- | :--- | :--- |
| `jump_label_decorate_fg_color` | `0xc4939dff` | text color. |
| `jump_label_decorate_bg_color` | `0x323232ff` | background color.|
| `jump_label_decorate_focus_fg_color` | `0xeda6b4ff` |  text color for focus. |
| `jump_label_decorate_focus_bg_color` | `0x4e453cff` | background color for focus.|
| `jump_label_decorate_border_color` | `0x8BAA9Bff` | border color.|
| `jump_label_decorate_border_width` | `4` | border width.|
| `jump_label_decorate_corner_radius` | `5` | corner radius.|
| `jump_label_decorate_padding_x` | `10` | horizontal padding.|
| `jump_label_decorate_padding_y` | `10` | vertical padding.|
| `jump_label_decorate_font_desc` | `monospace Bold 16` | font set.|

### Group Bar
| Setting | Default | Description |
| :--- | :--- | :--- |
| `always_show_group_bar` | `0` | Show the title bar on every window the compositor decorates (and on every grouped window). |
| `group_bar_height` | `33` | Title bar height. The top `group_bar_height` of the window frame is the bar; the app surface sits below it. |
| `group_bar_close_button_enable` | `0` | Show the close button in the title bar. |
| `group_bar_buttons_enable` | `1` | Show the minimize and maximize/restore buttons at the right end of the bar. |
| `group_bar_button_size` | `24` | Button hit circle in px. Glyphs are drawn at about `0.58 * size`. |
| `group_bar_button_margin` | `4` | Inset of the button row from the right edge in px. |
| `group_bar_button_color` | `0x00000000` | Close button hover circle colour. Fully transparent (the default) means "follow `urgent_color`". |
| `group_bar_opacity` | `0.85` | Opacity of the `root_color` tint over the bar's blur. With `blur=0` this is a flat tint. |
| `group_bar_title_font` | `sans Bold 11` | Title font. |
| `group_bar_double_click_ms` | `400` | Two presses within this time and 5 px on the same bar toggle maximize. |
| `group_drop_hover_ms` | `1500` | Rest this long over another window while dragging to arm grouping (`0` disables it; clamped 300–5000). |
| `group_bar_autohide` | `1` | Hide each bar after the pointer leaves; `0` keeps every bar shown. |
| `group_bar_autohide_ms` | `1500` | Delay before a bar hides (clamped 300–10000). |
| `group_bar_reveal_delay_ms` | `150` | How long the pointer must rest at the window's top before the bar appears. |
| `group_bar_reveal_px` | `6` | Height of the app surface top edge that counts as the reveal zone, below the border. |
| `group_bar_slide_ms` | `150` | Show/hide slide duration. |
| `group_bar_decorate_fg_color` | `0xc0caf5ff` | Title text colour; unfocused titles use 60% alpha. |
| `group_bar_decorate_padding_x` | `0` | Extra horizontal padding around the title. |
| `group_bar_decorate_bg_color` | `0x1d2021ff` | No longer used by the title bar (see `group_bar_opacity`). |
| `group_bar_decorate_focus_fg_color` | `0x9ece6aff` | No longer used by the title bar. |
| `group_bar_decorate_focus_bg_color` | `0x3c3836ff` | No longer used by the title bar; focus is the frame border plus the title alpha. |
| `group_bar_decorate_border_color` | `0x3b4261ff` | No longer used; the bar has no outline. |
| `group_bar_decorate_border_width` | `4` | No longer used; the bar has no outline. |
| `group_bar_decorate_corner_radius` | `5` | No longer used; the bar follows `border_radius`. |
| `group_bar_decorate_padding_y` | `0` | No longer used; the title is centred vertically. |
| `group_bar_decorate_font_desc` | `monospace Bold 13` | No longer used by the title bar; see `group_bar_title_font`. |

The title bar is a top inset of the window frame: the border goes around the
bar and the app together, and showing or hiding the bar never moves the frame
or its neighbours. It appears on windows whose decorations the compositor
owns (an X11 window that asks for decorations, or a Wayland window that
negotiates server-side xdg-decoration / KDE server_decoration), and on every
grouped window. Windows that draw their own title bar (for example GTK4
apps with an xdg-decoration object in client mode, or no object at all) get
none. Use the `group_bar` window rule to force it on or off per window.

The right end of the bar holds minimize, maximize/restore and close, in that
order from left to right; each can be switched off with
`group_bar_buttons_enable` / `group_bar_close_button_enable`. A grouped strip
is split into one segment per member, each with its own close button, and the
focused segment gets a subtle overlay in the text colour.

Grouping is armed by hovering, not by dropping on a bar. While a window is
dragged by its bar or with `Super`, rest the pointer over another window
(its body, border or bar) for `group_drop_hover_ms`; the candidate fills with
`drop_color` and shows a centred **Group** label, and releasing there joins
the two as tabs. Moving off the candidate cancels the arm. A quick drag never
groups, and a `traditional` snap strip or corner always wins over the dwell.

### Auto Tab Bar
| Setting | Default | Description |
| :--- | :--- | :--- |
| `tab_bar_height` | `33` | Height of the auto tab bar. |
| `tab_bar_decorate_fg_color` | `0xc0caf5ff` | text color.
| `tab_bar_decorate_bg_color` | `0x1d2021ff` | background color.|
| `tab_bar_decorate_focus_fg_color` | `0x7aa2f7ff` | text color for focus. |
| `tab_bar_decorate_focus_bg_color` | `0x3c3836ff` | background color for focus.|
| `tab_bar_decorate_border_color` | `0x3b4261ff` | border color.|
| `tab_bar_decorate_border_width` | `4` | border width.|
| `tab_bar_decorate_corner_radius` | `5` | corner radius.|
| `tab_bar_decorate_padding_x` | `0` | horizontal padding.|
| `tab_bar_decorate_padding_y` | `0` | vertical padding.|
| `tab_bar_decorate_font_desc` | `monospace Bold 13` | font set.|

### Title Message Bar

Shown below the focused window in `overcircle` mode and below the switcher
panel, using the highlighted window's title and app id on two lines. The width
follows the focused overview card or the switcher panel.

| Setting | Default | Description |
| :--- | :--- | :--- |
| `title_message_bar_height` | `52` | Title message bar height. Set to `0` to disable it. |
| `title_message_bar_gap` | `20` | Gap between the bar and the focused overview card or switcher panel. |
| `title_message_bar_decorate_fg_color` | `0xc0caf5ff` | Text color. |
| `title_message_bar_decorate_bg_color` | `0x1d2021ff` | Background color. |
| `title_message_bar_decorate_focus_fg_color` | `0x9ece6aff` | Text color while focused. |
| `title_message_bar_decorate_focus_bg_color` | `0x3c3836ff` | Background color while focused. |
| `title_message_bar_decorate_border_color` | `0x3b4261ff` | Border color. |
| `title_message_bar_decorate_border_width` | `0` | Border width. |
| `title_message_bar_decorate_corner_radius` | `15` | Corner radius. |
| `title_message_bar_decorate_padding_x` | `0` | Horizontal padding. |
| `title_message_bar_decorate_padding_y` | `0` | Vertical padding. |
| `title_message_bar_decorate_font_desc` | `monospace Bold 13` | Font description. |

## Borders

Control the appearance of window borders.

## Cursor Theme

Set the size and theme of your mouse cursor.

```ini
cursor_size=24
cursor_theme=Adwaita
```
