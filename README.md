# hypr-edgescale

A [Hyprland](https://hypr.land) layout plugin that parks windows at the left and right screen edges
as small **live** miniatures, without the apps noticing.

![Windows parked at both edges](screenshot.png)

Windows tile as usual (the plugin embeds Hyprland's own dwindle layout). Any of them can be sent to
an edge, where it joins a single column of miniatures. The app is never resized and does not
re-layout; the compositor only draws it smaller, and it keeps updating.

## Use

- **◀ ▶ above a window** (and below it, at the bottom of the screen): send it to that edge.
- **½ ¼ ⅛ above a column**: scale of that side.
- **Click a miniature or its label**: tile it again with the others.
- **Shift+click a miniature or its label**: swap it with the closest tiled window. That window is
  highlighted while you hold shift.
- **Ctrl+click, or the corners icon on a label**: fullscreen. It goes back to its place at the edge when it leaves fullscreen.
- **Alt+click**: pop it out, floating above everything and on all workspaces (as Omarchy's Super+O does).
- **Magnifier on a label**: peek at the window larger, until the pointer leaves the miniature.

Parked windows stay parked when the config or the plugin is reloaded, but not across logins.

Pointing at a miniature lists these below the column, if there is room.

With no gaps the buttons lie on the window itself. Special workspaces have none.

## Install

Written for Hyprland 0.57 with the Lua config. Needs the Hyprland headers and a C++26 compiler.

```sh
git clone https://github.com/alstrup/hypr-edgescale
cd hypr-edgescale
make
hyprctl plugin load $PWD/edgescale.so
```

Then use the layout everywhere, or on one workspace:

```lua
hl.config({ general = { layout = "edgescale" } })
hl.workspace_rule({ workspace = "5", layout = "edgescale" })
```

Rebuild after every Hyprland update; a build for another version refuses to load. Keep the checkout:
the labels are read from it. Unload the plugin before loading a new build.

To load it at login, and use the layout only when it did load:

```lua
hl.on("hyprland.start", function()
  hl.exec_cmd("hyprctl plugin load ~/path/to/hypr-edgescale/edgescale.so")
end)

for _, plugin in ipairs(hl.get_loaded_plugins()) do
  if plugin.name == "edgescale" then
    hl.config({ general = { layout = "edgescale" } })
  end
end
```

## Keys

```lua
hl.bind("SUPER + CTRL + LEFT", hl.dsp.layout("left"))
hl.bind("SUPER + CTRL + RIGHT", hl.dsp.layout("right"))
hl.bind("SUPER + CTRL + DOWN", hl.dsp.layout("restore"))
```

| Message | |
|---|---|
| `left`, `right` | send the focused window to that edge |
| `restore`, `restore all` | tile the last one, or all, again |
| `scale left 0.5` | scale of a column, 0.05 to 1 |

Anything else goes to dwindle (`togglesplit`, ...). The initial scale is
`hl.config({ plugin = { edgescale = { scale = "0.25" } } })`.

## Labels

Each miniature has a readable label: what it is, some context, and an unread count if the title has
one. The rules are in [`labels.conf`](labels.conf), and edits apply within seconds. For terminals they
can also use the program running inside and its folder.

To try rules out, pipe lines of `class<TAB>title<TAB>pid` to the test program:

```sh
g++ -std=c++23 test-labels.cpp -o /tmp/test-labels
hyprctl clients -j | jq -r '.[]|[.class,.title,.pid]|join("\t")' | /tmp/test-labels labels.conf
```

### AI agents

The label of a parked terminal shows what the agent in it is doing: *working*, *ready*, *needs you* or
*failed*.

- **Claude Code**: working and ready come from `~/.claude/sessions`. The other two need hooks that
  create and remove `~/.claude/agent-states/<pid>.blocked` and `<pid>.failed`.
- **agy**: needs hooks that keep `<conversation id>.prompted`, `.idle`, `.blocked` and `.failed` in
  `~/.gemini/antigravity-cli/agent-states`.

These are internal files of those programs, so an update may break this.

## Status

Young, and it uses Hyprland internals (`-fno-access-control`), so expect to fix it for new Hyprland
versions. A bug in a plugin can crash the compositor. XWayland windows, and popups of miniatures,
are little tested.

## License

BSD 3-Clause, see [LICENSE](LICENSE).
