# Atelier Sophie DX mods

In Steam, open the game's **Manage → Browse local files** menu to find the folder containing `Atelier_Sophie_DX.exe`.

1. Place this checkout at `Mods/` inside that folder. If you already have a `Mods` folder, merge the mod files into it and preserve your existing saves and configuration.
2. Copy [install/dinput8.dll](install/dinput8.dll) beside `Atelier_Sophie_DX.exe`. Back up any existing loader DLL before replacing it. The loader discovers mod DLLs directly under `Mods/`.
3. On Linux or Steam Deck with Proton, set the game's Steam launch options to `WINEDLLOVERRIDES="dinput8=n,b" %command%`. On Windows, launch normally through Steam.

The installed files should be arranged like this:

```text
Atelier Sophie DX/
  Atelier_Sophie_DX.exe
  dinput8.dll
  Mods/
    PlayableLogy.dll
    PlayableLogy.ini
    PlayableLogy/
    Flameu-Port.md
```

[Flameu-Port.md](Flameu-Port.md) is development documentation. Keep it in the checkout, or copy it beside the executable if you want the original workspace layout. The game only needs the loader DLL beside the executable.

See the [Playable Logy readme](PlayableLogy/README.txt) for mod controls and configuration.
