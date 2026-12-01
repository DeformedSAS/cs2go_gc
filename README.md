# csgo_gc

> [!CAUTION]
> This project is incomplete and not ready for general use.

In Valve games, the Game Coordinator (GC) is a backend service most notably responsible for matchmaking and inventory management (like loadouts and skins). This project redirects the GC traffic to a custom, in-process implementation, eliminating the need for a separate GC server.

## Features

- **Inventory:** Editing, equipping, case opening, stickers, patches, graffiti, StatTrak, storage units, name tags, music kits and the in-game store
- **Multiplayer:** Lobbies, dedicated servers and a functional server browser
- Steam P2P networking for inventory data
- Live inventory editing via a WebSocket server
- Discord Rich Presence (lobby, map, mode, score)
- [Multi-version support](docs/versions.md) (experimental)
- Full Windows, Linux and macOS support
- Works without full Steam API emulation

Missing inventory features (trade ups, souvenirs, StatTrak swaps, etc.) are planned. Operation-related features are not currently planned. Matchmaking is not planned, as a proper implementation would require a centralized server, which this project intentionally avoids.

## cs2go layout

This fork is built for the cs2go mod only. The launchers are named `cs2go` and `cs2go_srcds`, always append `-game cs2go/csgo -language cs2go -steam` to the command line, and the GC reads its files relative to the game directory:

- `cs2go/gc/config.txt`, `inventory.txt`, `price_sheet.txt`, `items_extra.txt`
- `cs2go/csgo/scripts/items/items_game.txt` (plus optional `cs2go.txt`, `pro.txt` and `cs2/*.txt`, merged on top)

The continuous build workflow packages these example files into `cs2go/gc/` for you.

### Mod dlls in `cs2go/bin` (Windows)

Custom engine dlls (the PBR shaders, a patched `panorama.dll`) go in `cs2go/bin`, so nothing in the game's own `bin` folder has to be replaced or renamed. The launcher hooks `LoadLibraryExW` at startup: whenever the engine asks for `bin/foo.dll`, and `cs2go/bin/foo.dll` exists, that one is loaded instead. If `cs2go/bin` doesn't exist, nothing is hooked.

- `cs2go/bin/stdshader_dx9.dll`: your custom shader dll, loaded in place of the game's.
- `stdshader_dx9_5.dll` (the original the custom dll loads): either put a copy in `cs2go/bin`, or leave it out and the game's untouched `bin/stdshader_dx9.dll` is used for it.
- `panorama.dll` is also preloaded from `cs2go/bin`, because other dlls can import it statically and the loader never asks `LoadLibrary` about those.

Redirects are logged as `Redirected '...' to '...'` (see `log_output` in config.txt).

## Installation

- Download [CS:GO from Steam](steam://install/4465480)
- Download the latest release for your platform from the [releases page](https://github.com/mikkokko/csgo_gc/releases/latest)
- Navigate to the game's installation directory
- Back up your existing launcher executables as they'll be overwritten (i.e. csgo.exe, srcds.exe, csgo_linux64, etc.)
- Extract the contents of the downloaded archive to your game directory, replace the executables when prompted
- Launch the game. If you get the annoying VAC message box, launch the game with the -steam argument
- macOS users: The release binaries are not notarized, so if you're using them, you'll have to deal with that somehow

## Discord Rich Presence

The client can show what you're doing on your Discord profile: **In Lobby**, or the **game mode, map, round score and elapsed time** while in a match (plus Warmup / Spectating / final result).

Setup:

1. Create an application at the [Discord Developer Portal](https://discord.com/developers/applications) (its name is what shows up as "Playing ...").
2. Copy its **Application ID** into the `discord_rpc` section of `cs2go/gc/config.txt` (see [examples/config.txt](examples/config.txt)).
3. Optional: under *Rich Presence > Art Assets* upload a default image (key `logo`), and images named after maps (`de_dust2`, `de_mirage`, ...) and modes (`competitive`, `casual`, `scrimcomp2v2`, `deathmatch`, ...). Missing assets are simply not shown.
4. Launch the game with Discord running. Discord can be started before or after the game.

How it works: the game's built-in Game State Integration posts its state to a loopback-only listener inside the GC (`127.0.0.1:13002` by default), which publishes it to Discord over its local IPC pipe/socket, so no extra dependencies or DLLs are needed. The GSI cfg file (`cs2go/csgo/cfg/gamestate_integration_cs2go_discord.cfg`) is written automatically on startup. Presence updates are rate limited to stay under Discord's limits, so changes can take a few seconds to appear.

## Inventory editing

### Realtime editing

The GC exposes a local WebSocket API for inventory editors. An editor can read the inventory and send changes while the game is running. Changes appear in-game immediately and are saved to inventory.txt. In-game inventory changes are also sent to the connected editor.

A web-based realtime editor is available [here](https://github.com/mikkokko/csgo_invedit). The default `inventory_editor_origin` in `csgo_gc/config.txt` allows connections from its site. To use another editor, set it to the `Origin` that editor provides.

### Offline editing

See [available GUI editors](https://github.com/mikkokko/csgo_gc/issues/82). There is also a guide for editing inventory.txt by hand [here](https://gist.github.com/dricotec/1ae3deb06c42012970c00df914348e76) if you want to do that for some reason.

## Configuration

See [csgo_gc/config.txt](examples/config.txt) for available options.

## Bug reports and support

Report bugs by opening an issue and following the instructions. If the issue doesn't appear to be strictly GC related, verify that it doesn't happen on a clean game (no csgo_gc installed).

For support, ideas, and general discussion, use [Discussions](https://github.com/mikkokko/csgo_gc/discussions).

## Building

Requires Git, vcpkg, CMake 3.20+, and a compiler with C++20 support. See [the continuous build workflow](.github/workflows/build.yml) for details.

## License

[2-Clause BSD](LICENSE)

## Credits
* **Mikko Kokko** - Author
* **Theeto** - Code reused from the predecessor project, unusual loot lists
