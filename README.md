# Compass — StarRupture Client Plugin

Adds a heads-up compass bar to the [StarRupture](https://store.steampowered.com/app/1631270/StarRupture/) game HUD showing nearby entities and points of interest in the direction you are facing.

**Target:** Game client only

---

## What It Shows

Each category can be toggled and distance-limited independently. When you join a server, Compass asks it for its map data itself (with Mod Loader 1.23.2 or newer), so player, base core and foundable markers show without you opening the map first. It stops asking when those markers or Compass are turned off, and never while your map is open.

| Category | Description |
|---|---|
| Players | Other players in the session |
| Base Cores | Player base cores |
| Map Markers | Antennas, abandoned bases, caves, obelisks |
| Foundables | Dead bodies and drones |
| Enemies | Hostile entities |
| Custom Pins | Player-placed map pins |

---

## Configuration

Config is stored in `Plugins\config\Compass.ini` and is generated on first launch.

| Setting | Description |
|---|---|
| `Enabled` | `0` or `1` — enables the plugin |
| Position, width, scale | Controls the compass bar placement and size |
| Line colour | HEX colour for the compass bar line |
| Per-category render distance | Distance in Unreal Units (`0` = unlimited) |

---

## Installation

You can install and update Compass from the mod loader's Browse list. To install by hand instead:

1. Download the latest release ZIP from the [Releases](../../releases) page:
   - `Compass_Plugin-Client-*.zip`

2. Extract into your game's `Binaries\Win64\` folder. The ZIP contains a `Plugins\` folder — it will sit alongside your existing `dwmapi.dll`.

3. After the first launch, edit `Plugins\config\Compass.ini` and set `Enabled=1`.

> **Requires [StarRupture-ModLoader](https://github.com/StarRupture-ModLoader/StarRupture-ModLoader) v1.23.0 or later** to be installed first. With an older loader whose version object map does not cover your game build, the compass, or some of its markers, stays off. Build 130045 needs v1.27.0 or later.

---

## Troubleshooting

Found a bug? [Report it on GitHub](https://github.com/StarRupture-ModLoader/StarRupture-Plugin-Compass/issues) and attach your `ModLoader.log` (in `<game>\StarRupture\Binaries\Win64\ModLoader\Logs\`).

| Problem | Solution |
|---|---|
| Compass not visible | Confirm `Enabled=1` is set in `Plugins\config\Compass.ini`. |
| Plugin not loading | Check `modloader.log` in `Binaries\Win64\` for errors. |
| Compass missing for a moment after loading, a resize or an alt-tab | Expected. Compass draws nothing until the game window's viewport has settled (about half a second), then resumes by itself. This keeps the game from crashing on the first frame after a load. |
| Game crashed a little after joining a server | Compass now holds its icon textures with the engine's own reference count instead of hand-written flag writes, and draws nothing from a texture it no longer holds. This should stop the crashes some players saw when joining a server. If it still happens, attach your `ModLoader.log` to a bug report. |

---

## Building from Source

Requires Visual Studio 2022 and the [StarRupture-Plugin-SDK](https://github.com/StarRupture-ModLoader/StarRupture-Plugin-SDK).

Clone the repo, open `Compass_Plugin.sln`, and build the `Client Release|x64` configuration. The output DLL will be placed in `build\Client Release\Plugins\`.

---

## Disclaimer

Use at your own risk. The authors are not responsible for any damage caused by using this software.

## Credits

Original mod by [@AlienXAXS](https://github.com/AlienXAXS).

Maintained by [@msantoro12](https://github.com/msantoro12).
