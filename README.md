# TruckSideload

An experimental Euro Truck Simulator 2 plugin that loads textures and sounds from `.scs` mods without enabling them in the in-game Mod Manager.
Made primarily to apply **PNG: PhotoRealistic** graphics to multiplayer clients. For use with **TruckersMP/HaulMP**.

> **Status: experimental.** Texture swapping has been confirmed in game. Sound redirection pairs events correctly in logs, but has had little listening testing. Expect bugs.

<img width="2560" height="1440" alt="image" src="https://i.imgur.com/BVXlJMz.jpeg"/>

## Features

- Reads ZIP and HashFS (`SCS#`) mods listed in a plain text file
- Swaps `.dds` textures at draw time, so size and format may differ from the originals
- Replaces FMOD sound banks that the game loads from memory
- Redirects truck sound events to a mod's new banks, paired through `.sui`, `.soundref` and `.guids` files
- Shows a console window and writes a log

## Limitations

- No support for models, maps, gameplay definitions or physics. Use the Mod Manager for those.
- Sound settings in a mod's definition files are not applied, and brand-new sound slots are not added.
- A redirected sound changes everywhere the game uses the original event.
- Large texture mods need a lot of video memory.
- Game updates may break it.

## Requirements

- Windows, 64-bit ETS2 running on DirectX 11
- [Extractor](https://github.com/sk-zk/Extractor) by sk-zk
- To build: Visual Studio C++ tools and [MinHook](https://github.com/TsudaKageyu/minhook)

## Building

1. Put MinHook's source in a folder named `minhook` next to `texmount.cpp`.
2. Open the **x64 Native Tools Command Prompt for VS**.
3. Run `build.bat`. This produces `texmount.dll`.

## Installing

Place the files in `<game folder>\bin\win_x64\plugins\`:

```
plugins\
├── texmount.dll
└── texmount\
    ├── mods.txt
    └── extractor.exe   (plus any files that ship with it)
```

## Usage

List one full mod path per line in `mods.txt`. The top line wins when two mods change the same file.

```
C:\mods\engine_sounds.scs
C:\mods\PNG_NORTH_EXPERIENCE.scs
C:\mods\PNG_PE_BASE_2.scs
C:\mods\PNG_PE_BASE_1.scs
```

Leave these mods disabled in the Mod Manager, then start the game. The first launch can take a while.

| Item in `plugins\texmount\` | Purpose |
|---|---|
| `texmount.log` | Logs from the last session |
| `originals\` | Game files extracted for matching. Delete after a game update or new DLC. |
| `cache\` | Unpacked HashFS mods. |
| `pink.txt` | Create this file to draw every recognised texture pink, used for testing purposes. |

To uninstall, delete `texmount.dll` and the `texmount` folder.

## Disclaimer

Do not commit or share extracted game files or other people's mods. This project is not affiliated with or endorsed by SCS Software.

## Credits

- [MinHook](https://github.com/TsudaKageyu/minhook) by Tsuda Kageyu
- [Extractor](https://github.com/sk-zk/Extractor) by sk-zk
