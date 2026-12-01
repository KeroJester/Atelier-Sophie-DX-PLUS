========================================================================
  Atelier Sophie DX - Playable Logy Mod (10th Party Member Restoration)
  Windows & Linux / Steam Deck (Proton) - Easy Drag-and-Drop Mod
========================================================================

Restores Logy (PARTY_LOGIX, slot 9) as a TRUE 10th playable party member
using the engine's existing 12-slot party roster & save structure:
  - Keeps ALL 9 vanilla party members untouched!
  - Uses Logy's native Atelier Sophie DX 3D model, skeleton & cloth physics
  - Uses Logy's authentic battle animations retargeted from Atelier Shallie DX
  - Uses Logy's native Sophie DX portraits, battle HUD icons, timecard,
    nameplate, and battle cut-in
  - Zero .PAK modifications on disk (virtual PAK overlay at runtime)
  - Zero save-file corruption (Logy the blacksmith NPC keeps working normally)

------------------------------------------------------------------------
  EASY DRAG-AND-DROP INSTALLATION
------------------------------------------------------------------------

1. Copy these files/folders into your Atelier Sophie DX game folder
   (the same folder as Atelier_Sophie_DX.exe):
     - dinput8.dll
     - Mods/

2. WINDOWS:
   Just launch the game normally through Steam!

3. LINUX / STEAM DECK (Proton):
   In Steam -> Right-click "Atelier Sophie: The Alchemist of the Mysterious Book DX"
   -> Properties -> General -> Launch Options, set:

       WINEDLLOVERRIDES="dinput8=n,b" %command%

   Then launch the game normally!

------------------------------------------------------------------------
  HOW TO USE IN-GAME
------------------------------------------------------------------------

- Load any save (or start a New Game). With AutoRecruit = 1 (default),
  Logy automatically joins your party roster as the 10th party member.
- You can also press F9 in-game to recruit Logy at any time.
- Open Menu -> Formation to add Logy to your active 4-member battle party!

------------------------------------------------------------------------
  CONFIGURATION (Mods/PlayableLogy.ini)
------------------------------------------------------------------------

  Enabled = 1            (set 0 to disable without deleting files)
  ReplaceSlot = SLOT10   (default: True 10th Party Member; or set JULIO,
                          HAROL, etc. for slot-swap mode)
  AutoRecruit = 1        (1 = auto-join on save load, 0 = manual F9 only)

------------------------------------------------------------------------
  UNINSTALL
------------------------------------------------------------------------

Delete dinput8.dll and the Mods/ folder. No vanilla game files are ever modified!
